// Included by gx.cpp inside its anonymous namespace. Hands batches and other graphics work to the render thread, in
// order (see wp/render_queue.h). Without a render thread, everything runs at once in the thread that calls.

struct RenderJob {
    // A task, or a batch when it is empty.
    std::function<void()> task;
#ifdef WP_SPLIT_DRAWS
    render::BatchState state;
    VertexSetup setup;
    std::vector<RawVertex, UninitializedAllocator<RawVertex>> raw;
    std::vector<ScreenVertex, UninitializedAllocator<ScreenVertex>> prepared;  // instead of raw, for lines and points
    std::vector<uint32_t, UninitializedAllocator<uint32_t>> indices;
    uint32_t count = 0;
    bool grouped = false;
#endif
};

constexpr uint32_t kRenderSlots = 4096;
constexpr size_t kMaxWaitingVertices = 400000;
constexpr size_t kKeptVertices = 200000;
constexpr int kMaxRenderFrames = 2;
constexpr uint32_t kWakeJobs = 8;
constexpr std::chrono::microseconds kRenderSpin(60);

struct RenderQueue {
    RenderJob* slots[kRenderSlots] = {};
    alignas(64) std::atomic<uint32_t> posted{0};
    alignas(64) std::atomic<uint32_t> done{0};
    alignas(64) std::atomic<bool> asleep{false};
    std::atomic<size_t> waiting_vertices{0};
    std::atomic<int> frames{0};
    uint32_t unannounced = 0;
    bool started = false;
    std::mutex lock;
    std::condition_variable wake;

    // Used jobs keep their memory. The last one used comes back first, so few are in turn and they are in the cache.
    std::atomic_flag pool_lock = ATOMIC_FLAG_INIT;
    std::vector<RenderJob*> pool;
    size_t pooled_vertices = 0;
};

RenderQueue g_render_queue;
std::atomic<bool> g_render_clock_known{false};
ThreadClock g_render_clock{};

const bool g_render_threaded = [] {
#ifdef WP_SPLIT_DRAWS
    const char* setting = std::getenv("WP_RENDER_THREAD");
    const int mode = setting ? std::atoi(setting) : 1;
    if (mode == 0 || (vclock::deterministic() && !vclock::online() && mode != 2)) {
        return false;
    }
    return mode == 2 || std::thread::hardware_concurrency() >= 4;
#else
    return false;
#endif
}();

inline void relax() {
#ifdef __SSE2__
    _mm_pause();
#endif
}

struct PoolGuard {
    PoolGuard() {
        while (g_render_queue.pool_lock.test_and_set(std::memory_order_acquire)) {
            relax();
        }
    }
    ~PoolGuard() { g_render_queue.pool_lock.clear(std::memory_order_release); }
};

RenderJob* take_job() {
    RenderQueue& queue = g_render_queue;
    {
        PoolGuard guard;
        if (!queue.pool.empty()) {
            RenderJob* job = queue.pool.back();
            queue.pool.pop_back();
#ifdef WP_SPLIT_DRAWS
            queue.pooled_vertices -= job->raw.capacity();
#endif
            return job;
        }
    }
    return new RenderJob;
}

void give_job(RenderJob* job) {
    RenderQueue& queue = g_render_queue;
    bool keep = true;
    {
        PoolGuard guard;
#ifdef WP_SPLIT_DRAWS
        keep = queue.pooled_vertices + job->raw.capacity() <= kKeptVertices;
#endif
        if (keep) {
#ifdef WP_SPLIT_DRAWS
            queue.pooled_vertices += job->raw.capacity();
#endif
            queue.pool.push_back(job);
        }
    }
    if (!keep) {
        delete job;
    }
}

void run_job(RenderJob& job) {
    if (job.task) {
        job.task();
        job.task = nullptr;
        return;
    }
#ifdef WP_SPLIT_DRAWS
    const ScreenVertex* vertices = job.prepared.data();
    if (job.grouped) {
        prepare_raw_vertices(job.setup, job.raw.data(), job.count);
        cull_raw_triangles(job.setup, job.indices);
        vertices = g_group_work.vertices.data();
    }
    render::draw_state(job.state, vertices, job.count, job.indices.data(), static_cast<uint32_t>(job.indices.size()));
    job.indices.clear();
#endif
}

// Tells a sleeping render thread that there is work.
void announce_jobs() {
    RenderQueue& queue = g_render_queue;
    queue.unannounced = 0;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (queue.asleep.load(std::memory_order_relaxed)) {
        {
            std::lock_guard<std::mutex> hold(queue.lock);
            queue.asleep = false;
        }
        queue.wake.notify_one();
    }
}

template <typename Ready>
void wait_for_render(Ready ready) {
    if (ready()) {
        return;
    }
    announce_jobs();
    for (int turn = 0; !ready(); turn++) {
        if (turn < 2000) {
            relax();
        } else {
            std::this_thread::yield();
        }
    }
}

void settle_finish();

void render_thread() {
    g_render_clock = current_thread_clock();
    g_render_clock_known = true;
    RenderQueue& queue = g_render_queue;
    uint32_t next = 0;
    while (true) {
        if (queue.posted.load(std::memory_order_acquire) == next) {
            // Batches come in bursts, and waking a thread takes longer than most of them.
            const auto until = std::chrono::steady_clock::now() + kRenderSpin;
            do {
                for (int i = 0; i < 32; i++) {
                    relax();
                }
            } while (queue.posted.load(std::memory_order_acquire) == next && std::chrono::steady_clock::now() < until);
        }
        while (queue.posted.load(std::memory_order_acquire) == next) {
            render::poll_copies();
            settle_finish();
            std::unique_lock<std::mutex> hold(queue.lock);
            // Marked again before every wait: an announcement clears the mark, also one that comes when all is done.
            auto awake = [&] {
                queue.asleep = true;
                std::atomic_thread_fence(std::memory_order_seq_cst);
                return queue.posted.load(std::memory_order_acquire) != next;
            };
            if (render::copies_pending() || g_finish_deferred) {
                // Copies are still in flight: check on them again shortly instead of blocking on the GPU.
                queue.wake.wait_for(hold, std::chrono::milliseconds(1), awake);
            } else {
                queue.wake.wait(hold, awake);
            }
            queue.asleep = false;
        }
        RenderJob* job = queue.slots[next % kRenderSlots];
#ifdef WP_SPLIT_DRAWS
        const size_t vertices = job->task ? 0 : job->count;
#else
        const size_t vertices = 0;
#endif
        run_job(*job);
        give_job(job);
        next++;
        if (vertices != 0) {
            queue.waiting_vertices.fetch_sub(vertices, std::memory_order_relaxed);
        }
        queue.done.store(next, std::memory_order_release);
    }
}

void post_job(RenderJob* job) {
    RenderQueue& queue = g_render_queue;
    if (!g_render_threaded) {
        run_job(*job);
        give_job(job);
        return;
    }
    if (!queue.started) {
        queue.started = true;
        std::thread(render_thread).detach();
    }
    const uint32_t position = queue.posted.load(std::memory_order_relaxed);
    wait_for_render([&] {
        return position - queue.done.load(std::memory_order_acquire) < kRenderSlots && queue.waiting_vertices.load(std::memory_order_relaxed) < kMaxWaitingVertices;
    });
#ifdef WP_SPLIT_DRAWS
    if (!job->task) {
        queue.waiting_vertices.fetch_add(job->count, std::memory_order_relaxed);
    }
#endif
    queue.slots[position % kRenderSlots] = job;
    queue.posted.store(position + 1, std::memory_order_release);
    if (++queue.unannounced >= kWakeJobs) {
        announce_jobs();
    }
}

void post_task(std::function<void()> task) {
    if (!g_render_threaded) {
        task();
        return;
    }
    RenderJob* job = take_job();
    job->task = std::move(task);
    post_job(job);
}

void drain_jobs() {
    if (g_render_threaded) {
        RenderQueue& queue = g_render_queue;
        wait_for_render([&] { return queue.done.load(std::memory_order_acquire) == queue.posted.load(std::memory_order_relaxed); });
    }
}

// Keeps the render thread at most one whole frame behind.
void post_frame_end() {
    if (!g_render_threaded) {
        return;
    }
    RenderQueue& queue = g_render_queue;
    wait_for_render([&] { return queue.frames.load(std::memory_order_acquire) < kMaxRenderFrames; });
    queue.frames++;
    post_task([] { g_render_queue.frames--; });
}
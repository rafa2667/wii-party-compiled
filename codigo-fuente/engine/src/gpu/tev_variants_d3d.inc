// Included by gx_render.cpp inside its anonymous namespace. The Direct3D 11 counterpart of tev_variants.inc.
//
// kShaderSource interprets the TEV registers for every pixel. A variant is the same source with the
// registers that select code paths written in as constants, so the compiler removes the unused paths.
// Colours, matrices, fog parameters and alpha references stay in the constant buffer. Variants are
// compiled on worker threads (a D3D11 device creates shaders from any thread); until one is ready the
// interpreting shader draws the batch.
// WP_TEV_VARIANTS: 0 = never, 1 = worker threads (default), 2 = compile in place (for comparing images).

constexpr auto kLongestPreparation = std::chrono::seconds(12);

struct Variants {
    int mode = 0;
    std::unordered_map<VariantKey, ID3D11PixelShader*, VariantHash> programs;
    VariantKey last_key{};
    ID3D11PixelShader* last_program = nullptr;
    std::mutex lock;
    std::condition_variable wake;
    std::deque<VariantKey> requests;
    std::deque<VariantKey> known;
    size_t known_left = 0;
    std::condition_variable known_ready;
    std::vector<std::pair<VariantKey, ID3D11PixelShader*>> finished;
    std::atomic<bool> has_finished{false};
};

Variants& variants() {
    static Variants* const value = new Variants;
    return *value;
}

std::string variant_source(const VariantKey& key) {
    char text[256];
    std::string state = "static const uint4 stage[16] = {";
    for (uint32_t i = 0; i < 16; i++) {
        std::snprintf(text, sizeof text, "%suint4(%uu, %uu, %uu, %uu)", i ? ", " : "", key.stage[i][0], key.stage[i][1], key.stage[i][2], key.stage[i][3]);
        state += text;
    }
    state += "};\nstatic const uint4 tevind[16] = {";
    for (uint32_t i = 0; i < 16; i++) {
        std::snprintf(text, sizeof text, "%suint4(%uu, 0u, 0u, 0u)", i ? ", " : "", key.tevind[i]);
        state += text;
    }
    std::snprintf(text, sizeof text, "};\nstatic const uint4 swaps = uint4(%uu, %uu, %uu, %uu);\n", key.swaps[0], key.swaps[1], key.swaps[2], key.swaps[3]);
    state += text;
    std::snprintf(text, sizeof text, "static const uint4 indirect = uint4(%uu, %uu, %uu, %uu);\n", key.indirect[0], key.indirect[1], key.indirect[2], key.indirect[3]);
    state += text;
    std::snprintf(text, sizeof text, "#define header uint4(%uu, (u_header.y & 0xFFFFu) | %uu, (u_header.z & 0xFFu) | %uu, %uu)\n", key.count, key.compare_modes, key.constant_alpha, key.output);
    state += text;
    std::snprintf(text, sizeof text, "#define fog_integer int4(%d, u_fog_integer.yzw)\n", static_cast<int>(key.fog));
    state += text;
    std::string stages;
    for (uint32_t j = 0; j < std::min(key.indirect[0] & 7u, 4u); j++) {
        stages += "    run_indirect(p, " + std::to_string(j) + "u);\n";
    }
    for (uint32_t i = 0; i < key.count; i++) {
        stages += "    run_stage(p, " + std::to_string(i) + "u);\n";
    }
    std::string source = kShaderSource;
    auto replace = [&source](const std::string& name, const std::string& value) { source.replace(source.find(name), name.size(), value); };
    replace("WP_VARIANT_STATE\n", state);
    replace("    WP_VARIANT_STAGES\n", stages);
    if (key.early) {
        replace("PixelOutput pixel_main(", "[earlydepthstencil] PixelOutput pixel_main(");
    }
    return "#define WP_VARIANT 1\n" + source;
}

ID3D11PixelShader* build_variant(const VariantKey& key) {
    ID3DBlob* code = nullptr;
    if (!compile(variant_source(key).c_str(), "pixel_main", "ps_5_0", &code)) {
        return nullptr;
    }
    ID3D11PixelShader* shader = nullptr;
    g_device.device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader);
    release(code);
    return shader;
}

void known_built(Variants& v, const VariantKey& key, ID3D11PixelShader* program) {
    std::lock_guard<std::mutex> hold(v.lock);
    v.finished.emplace_back(key, program);
    v.has_finished = true;
    if (--v.known_left == 0) {
        v.known_ready.notify_all();
    }
}

// Only at the start of the game, while it waits for the known variants.
void known_variant_helper() {
    Variants& v = variants();
    while (true) {
        VariantKey key;
        {
            std::lock_guard<std::mutex> hold(v.lock);
            if (v.known.empty()) {
                return;
            }
            key = v.known.front();
            v.known.pop_front();
        }
        known_built(v, key, build_variant(key));
    }
}

void variant_worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    Variants& v = variants();
    while (true) {
        VariantKey key;
        bool requested = true;
        {
            std::unique_lock<std::mutex> hold(v.lock);
            v.wake.wait(hold, [&v] { return !v.requests.empty() || !v.known.empty(); });
            requested = !v.requests.empty();
            std::deque<VariantKey>& queue = requested ? v.requests : v.known;
            key = queue.front();
            queue.pop_front();
        }
        if (!requested) {
            known_built(v, key, build_variant(key));
            continue;
        }
        auto started = std::chrono::steady_clock::now();
        ID3D11PixelShader* program = build_variant(key);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        size_t waiting = 0;
        {
            std::lock_guard<std::mutex> hold(v.lock);
            v.finished.emplace_back(key, program);
            v.has_finished = true;
            waiting = v.requests.size();
        }
        if (program) {
            remember_variant(key);
        }
        log::write("shader", "TEV variant with %u stages compiled in %.1f ms, %u waiting%s", key.count, ms, static_cast<unsigned>(waiting), program ? "" : " (failed)");
    }
}

void start_variants() {
    Variants& v = variants();
    const char* setting = std::getenv("WP_TEV_VARIANTS");
    v.mode = setting ? std::atoi(setting) : 1;
    if (v.mode == 1) {
        for (const VariantKey& key : load_variant_list()) {
            v.known.push_back(key);
        }
        const size_t count = v.known_left = v.known.size();
        const auto started = std::chrono::steady_clock::now();
        const unsigned workers = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 3u);
        for (unsigned i = 0; i < workers; i++) {
            std::thread(variant_worker).detach();
        }
        // Until they are ready the scenes are drawn with the slow shader, just when the game loads most. So it starts a
        // little later instead, with every core working on them.
        for (unsigned i = workers + 1; i < std::thread::hardware_concurrency(); i++) {
            std::thread(known_variant_helper).detach();
        }
        std::unique_lock<std::mutex> hold(v.lock);
        v.known_ready.wait_for(hold, kLongestPreparation, [&v] { return v.known_left == 0; });
        log::write("shader", "%u known TEV variants, %u not ready after %.0f ms", static_cast<unsigned>(count), static_cast<unsigned>(v.known_left),
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    }
}

ID3D11PixelShader* variant_for(const Constants& constants, bool early) {
    Variants& v = variants();
    if (v.mode == 0) {
        return nullptr;
    }
    if (v.has_finished.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> hold(v.lock);
        for (const auto& [key, program] : v.finished) {
            ID3D11PixelShader*& slot = v.programs[key];
            if (slot) {
                // Built twice: asked for while the list of known variants was being worked through.
                if (program) {
                    program->Release();
                }
            } else {
                slot = program;
            }
        }
        v.finished.clear();
        v.has_finished = false;
        v.last_program = nullptr;
    }
    VariantKey key = variant_key(constants, early);
    if (v.last_program && key == v.last_key) {
        return v.last_program;
    }
    auto found = v.programs.find(key);
    if (found == v.programs.end()) {
        if (v.programs.size() >= kMaxVariants) {
            return nullptr;
        }
        found = v.programs.emplace(key, v.mode == 2 ? build_variant(key) : nullptr).first;
        if (v.mode == 1) {
            std::lock_guard<std::mutex> hold(v.lock);
            v.requests.push_back(key);
            v.wake.notify_one();
        }
    }
    v.last_key = key;
    v.last_program = found->second;
    return found->second;
}

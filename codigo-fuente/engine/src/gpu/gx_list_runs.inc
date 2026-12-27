// Included by gx.cpp inside its anonymous namespace. Models are display lists that stay the same from frame to
// frame. For each run of draw commands in a list this remembers which vertices are distinct and how the triangles
// refer to them. A run is only reused while its bytes are the same, so a list the game rewrites is read again.
// The vertex data itself (positions, colours, matrices) is not remembered: it is read from memory every time.
// WP_LIST_RUNS=0 turns this off.

struct ListRun {
    const uint8_t* address = nullptr;
    uint32_t vertex_size = 0;
    uint32_t draws = 0;
    uint32_t vertices = 0;  // before sharing
    uint32_t changes = 0;   // consecutive times the bytes were different
    std::vector<uint8_t> bytes;
    std::vector<uint32_t> streams;  // offset of the data of each distinct vertex
    std::vector<uint32_t> indices;
};

constexpr uint32_t kListRuns = 8192;
constexpr uint32_t kRunVertices = 16000;
constexpr uint32_t kRunIndices = 60000;
constexpr uint32_t kRunChanges = 4;

ListRun g_list_runs[kListRuns];

// memcmp of the C library is a slow loop on Windows.
inline bool same_bytes(const uint8_t* a, const uint8_t* b, size_t size) {
    size_t i = 0;
    for (; i + 64 <= size; i += 64) {
        auto equal = [&](size_t at) { return _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i + at)), _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i + at))); };
        if (_mm_movemask_epi8(_mm_and_si128(_mm_and_si128(equal(0), equal(16)), _mm_and_si128(equal(32), equal(48)))) != 0xFFFF) {
            return false;
        }
    }
    return std::memcmp(a + i, b + i, size - i) == 0;
}

// Fills a run with the draw commands at data that share one vertex format. False when the list ends too early.
bool record_run(ListRun& run, const uint8_t* data, size_t size, uint32_t vertex_size) {
    static CacheEntry cache[kCacheEntries];
    static uint32_t number = 0;
    static std::vector<uint32_t> order;
    number++;
    run.vertex_size = vertex_size;
    run.draws = 0;
    run.vertices = 0;
    run.streams.clear();
    run.indices.clear();
    const uint32_t bits = vertex_size * 8;
    const uint64_t low_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
    const uint64_t high_mask = bits >= 128 ? ~0ull : bits <= 64 ? 0 : (1ull << (bits - 64)) - 1;
    const uint8_t format = data[0] & 7;
    size_t offset = 0;
    while (offset < size) {
        const uint8_t command = data[offset];
        if (command == kCommandNop && run.draws != 0) {
            offset++;
            continue;
        }
        const uint32_t primitive = (command >> 3) & 7;
        if (!(command & kCommandDrawMask) || (command & 7) != format || primitive >= 5 || size - offset < 3) {
            break;
        }
        const uint32_t count = be16(data + offset + 1);
        const size_t total = 3 + static_cast<size_t>(count) * vertex_size;
        if (size - offset < total) {
            break;
        }
        if (run.draws != 0 && (run.streams.size() + count > kRunVertices || run.indices.size() + 3 * static_cast<size_t>(count) > kRunIndices)) {
            break;
        }
        order.resize(count);
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t stream = static_cast<uint32_t>(offset + 3 + static_cast<size_t>(i) * vertex_size);
            uint64_t key[2] = {0, 0};
            if (size - stream >= sizeof key) {
                std::memcpy(key, data + stream, sizeof key);
                key[0] &= low_mask;
                key[1] &= high_mask;
            } else {
                std::memcpy(key, data + stream, vertex_size);
            }
            uint64_t hash = (key[0] ^ (key[1] * 0x9E3779B97F4A7C15ull)) * 0xD6E8FEB86659FD93ull;
            CacheEntry& entry = cache[hash >> 54];
            if (entry.batch != number || entry.key[0] != key[0] || entry.key[1] != key[1]) {
                entry = CacheEntry{{key[0], key[1]}, number, static_cast<uint32_t>(run.streams.size())};
                run.streams.push_back(stream);
            }
            order[i] = entry.index;
        }
        append_triangles(run.indices, primitive, order.data(), count);
        run.draws++;
        run.vertices += count;
        offset += total;
    }
    if (run.draws == 0) {
        return false;
    }
    run.address = data;
    run.bytes.assign(data, data + offset);
    return true;
}

// Draws the run at the start of data. Returns the bytes it covers, or 0 to draw command by command.
size_t draw_run(const uint8_t* data, size_t size) {
    static const bool enabled = [] {
        const char* setting = std::getenv("WP_LIST_RUNS");
        const char* cache = std::getenv("WP_VERTEX_CACHE");
        const char* groups = std::getenv("WP_VERTEX_GROUPS");
        return !(setting && std::atoi(setting) == 0) && !(cache && std::atoi(cache) == 0) && !(groups && std::atoi(groups) == 0);
    }();
    if (!enabled || !g_render_enabled || g_capture || g_log_draws || ((data[0] >> 3) & 7) >= 5) {
        return 0;
    }
    const uint32_t vat = data[0] & 7;
    const Layout& layout = make_layout(vat);
    if (layout.size == 0 || layout.size > kCacheKeySize) {
        return 0;
    }
    ListRun& run = g_list_runs[(reinterpret_cast<uintptr_t>(data) * 0x9E3779B97F4A7C15ull) >> 51];
    const bool known = run.address == data && run.vertex_size == layout.size;
    if (!known || run.bytes.size() > size || !same_bytes(run.bytes.data(), data, run.bytes.size())) {
        // A list that keeps changing is drawn command by command, with a new try now and then.
        if (known && run.changes >= kRunChanges && (++run.changes & 63) != 0) {
            return 0;
        }
        const uint32_t changes = known ? run.changes + 1 : 0;
        if (!record_run(run, data, size, layout.size)) {
            run.address = nullptr;
            return 0;
        }
        run.changes = changes;
    } else {
        run.changes = 0;
    }
    if (g_batch.open && (g_batch.vat != vat || batched_vertices() + run.streams.size() > kBatchVertices || g_batch.mesh.indices.size() + run.indices.size() > kBatchIndices)) {
        end_batch();
    }
    if (!g_batch.open) {
        begin_batch(vat);
    }
    const uint32_t first = g_raw.count;
    const uint32_t count = static_cast<uint32_t>(run.streams.size());
    reserve_raw(count);
    const Layout& batch_layout = *g_batch.layout;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* stream = data + run.streams[i];
        decode_raw(batch_layout, g_batch.has_textures, stream, g_raw.vertices[first + i]);
    }
    g_raw.count = first + count;
    auto& indices = g_batch.mesh.indices;
    const size_t start = indices.size();
    const size_t added = run.indices.size();
    indices.resize(start + added);
    uint32_t* out = indices.data() + start;
    const uint32_t* in = run.indices.data();
    for (size_t i = 0; i < added; i++) {
        out[i] = in[i] + first;
    }
    g_stats.draws += run.draws;
    g_stats.vertices += run.vertices;
    return run.bytes.size();
}
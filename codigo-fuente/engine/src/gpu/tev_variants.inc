// Included by gx_render_gl.cpp inside its anonymous namespace.
//
// kTevFragment interprets the TEV registers for every pixel. A variant is the same source with the
// registers that select code paths written in as constants, so the driver removes the unused paths.
// Colours, matrices, fog parameters and alpha references stay in the uniform block. Variants are linked
// on a worker thread; until one is ready the interpreting program draws the batch.
// WP_TEV_VARIANTS: 0 = never, 1 = worker thread (default), 2 = link in place (for comparing images).

struct Variants {
    int mode = 0;
    bool clip_control = false;
    bool early_supported = false;
    std::unordered_map<VariantKey, GLuint, VariantHash> programs;
    VariantKey last_key{};
    GLuint last_program = 0;
    std::mutex lock;
    std::condition_variable wake;
    std::deque<VariantKey> requests;
    std::vector<std::pair<VariantKey, GLuint>> finished;
    std::atomic<bool> has_finished{false};
    uint32_t drawn = 0;
    uint32_t interpreted = 0;
};

Variants& variants() {
    static Variants* const value = new Variants;
    return *value;
}

std::string variant_source(const VariantKey& key) {
    char text[256];
    std::string state = "const uvec4 stage[16] = uvec4[16](";
    for (uint32_t i = 0; i < 16; i++) {
        std::snprintf(text, sizeof text, "%suvec4(%uu, %uu, %uu, %uu)", i ? ", " : "", key.stage[i][0], key.stage[i][1], key.stage[i][2], key.stage[i][3]);
        state += text;
    }
    state += ");\nconst uvec4 tevind[16] = uvec4[16](";
    for (uint32_t i = 0; i < 16; i++) {
        std::snprintf(text, sizeof text, "%suvec4(%uu, 0u, 0u, 0u)", i ? ", " : "", key.tevind[i]);
        state += text;
    }
    std::snprintf(text, sizeof text, ");\nconst uvec4 swaps = uvec4(%uu, %uu, %uu, %uu);\n", key.swaps[0], key.swaps[1], key.swaps[2], key.swaps[3]);
    state += text;
    std::snprintf(text, sizeof text, "const uvec4 indirect = uvec4(%uu, %uu, %uu, %uu);\n", key.indirect[0], key.indirect[1], key.indirect[2], key.indirect[3]);
    state += text;
    std::snprintf(text, sizeof text, "#define header uvec4(%uu, (u_header.y & 0xFFFFu) | %uu, (u_header.z & 0xFFu) | %uu, %uu)\n", key.count, key.compare_modes, key.constant_alpha, key.output);
    state += text;
    std::snprintf(text, sizeof text, "#define fog_integer ivec4(%d, u_fog_integer.yzw)\n", static_cast<int>(key.fog));
    state += text;
    std::string stages;
    for (uint32_t j = 0; j < std::min(key.indirect[0] & 7u, 4u); j++) {
        stages += "    run_indirect(" + std::to_string(j) + "u);\n";
    }
    for (uint32_t i = 0; i < key.count; i++) {
        stages += "    run_stage(" + std::to_string(i) + "u);\n";
    }
    std::string source = kTevFragment;
    auto replace = [&source](const std::string& name, const std::string& value) { source.replace(source.find(name), name.size(), value); };
    replace("WP_VARIANT_STATE\n", state);
    replace("    WP_VARIANT_STAGES\n", stages);
    std::string head = "#version 410 core\n#define WP_VARIANT 1\n";
    if (key.early) {
        head = "#version 410 core\n#extension GL_ARB_shader_image_load_store : require\n#define WP_VARIANT 1\nlayout(early_fragment_tests) in;\n";
    }
    return head + source;
}

GLuint build_variant(const VariantKey& key) {
    Program program;
    if (!link(program, kTevVertex, variant_source(key))) {
        return 0;
    }
    bind_samplers(program.id, {"t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7"});
    gl.Uniform1i(gl.GetUniformLocation(program.id, "depth_zero_to_one"), variants().clip_control ? 1 : 0);
    gl.UniformBlockBinding(program.id, gl.GetUniformBlockIndex(program.id, "Constants"), 0);
    return program.id;
}

void variant_worker() {
    Variants& v = variants();
    if (!video::make_worker_gl_current()) {
        log::write("video", "no shared OpenGL context: the TEV is interpreted by one shader");
        return;
    }
    while (true) {
        VariantKey key;
        {
            std::unique_lock<std::mutex> hold(v.lock);
            v.wake.wait(hold, [&v] { return !v.requests.empty(); });
            key = v.requests.front();
            v.requests.pop_front();
        }
        auto started = std::chrono::steady_clock::now();
        GLuint program = build_variant(key);
        gl.UseProgram(0);
        gl.Finish();
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        std::lock_guard<std::mutex> hold(v.lock);
        v.finished.emplace_back(key, program);
        v.has_finished = true;
        log::write("shader", "TEV variant with %u stages linked in %.1f ms, %zu waiting", key.count, ms, v.requests.size());
    }
}

void start_variants(bool clip_control, bool early_supported) {
    Variants& v = variants();
    const char* setting = std::getenv("WP_TEV_VARIANTS");
    v.mode = setting ? std::atoi(setting) : 1;
    v.clip_control = clip_control;
    v.early_supported = early_supported;
    if (v.mode == 1) {
        std::thread(variant_worker).detach();
    }
}

GLuint variant_for(const Constants& constants, bool early) {
    Variants& v = variants();
    if (v.mode == 0) {
        return 0;
    }
    if (v.has_finished.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> hold(v.lock);
        for (const auto& [key, program] : v.finished) {
            v.programs[key] = program;
        }
        v.finished.clear();
        v.has_finished = false;
        v.last_program = 0;
    }
    VariantKey key = variant_key(constants, early && v.early_supported);
    if (v.last_program && key == v.last_key) {
        return v.last_program;
    }
    auto found = v.programs.find(key);
    if (found == v.programs.end()) {
        if (v.programs.size() >= kMaxVariants) {
            return 0;
        }
        GLuint program = 0;
        if (v.mode == 2) {
            program = build_variant(key);
        }
        found = v.programs.emplace(key, program).first;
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

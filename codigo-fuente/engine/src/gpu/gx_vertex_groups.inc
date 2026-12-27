// Included by gx.cpp inside its anonymous namespace. Prepares the vertices of a batch four at a time.
//
// draw_primitive only decodes: raw vertices and triangle indices pile up in g_raw until the batch ends. Then every
// vertex goes through the same operations, in the same order, as prepare() in gx.cpp, so both give the same bits.
// WP_VERTEX_GROUPS=0 selects prepare(), for comparing.

struct alignas(16) RawVertex {
    float position[4];
    float normal[4];
    float texture[kTexCoordCount][2];
    uint8_t color[2][4];
    uint8_t position_matrix;
    uint8_t texture_matrix[kTexCoordCount];
};

struct alignas(16) CullVertex {
    float x, y, w;
    uint32_t valid;
};

struct RawBatch {
    std::vector<RawVertex, UninitializedAllocator<RawVertex>> vertices;
    uint32_t count = 0;
};

// The registers a batch of raw vertices depends on, copied when the batch ends: the vertices may be prepared by the
// render thread, after the game has changed them.
constexpr uint32_t kPositionMatrixWords = 63 * 4 + 12;

struct VertexSetup {
    uint32_t position_matrices[kPositionMatrixWords];
    uint32_t normal_matrices[lighting::kNormalMatrixWords];
    uint32_t material[2];
    uint32_t default_matrix;
    uint32_t default_texture_matrix[kTexCoordCount];
    uint32_t cull_mode;
    TexGenState texgen;
    ProjectionState projection;
    lighting::State lights;
    Layout layout;
};

void capture_setup(VertexSetup& setup) {
    std::memcpy(setup.position_matrices, g_xf, sizeof setup.position_matrices);
    std::memcpy(setup.normal_matrices, g_xf + 0x400, sizeof setup.normal_matrices);
    std::memcpy(setup.material, g_xf + 0x100C, sizeof setup.material);
    setup.default_matrix = g_xf[0x1018] & 0x3F;
    std::memcpy(setup.default_texture_matrix, g_default_texture_matrix, sizeof setup.default_texture_matrix);
    setup.cull_mode = (g_bp[0x00] >> 14) & 3;
    setup.texgen = g_texgen;
    setup.projection = g_projection;
    setup.lights = lighting::state();
    setup.layout = *g_batch.layout;
}

// Belongs to the thread that prepares the vertices.
struct GroupWork {
    std::vector<CullVertex, UninitializedAllocator<CullVertex>> culling;
    std::vector<ScreenVertex, UninitializedAllocator<ScreenVertex>> vertices;
    Columns position[64];
    uint32_t position_draw[64] = {};
    uint32_t draw = 0;
    lighting::NormalMatrices normals;
    const VertexSetup* setup = nullptr;
};

GroupWork g_group_work;

inline const Columns& group_columns(uint32_t matrix) {
    GroupWork& work = g_group_work;
    if (work.position_draw[matrix] != work.draw) {
        work.position_draw[matrix] = work.draw;
        const uint32_t* words = work.setup->position_matrices + matrix * 4;
        for (uint32_t i = 0; i < 4; i++) {
            work.position[matrix].c[i] = Lane{bits_to_float(words[i]), bits_to_float(words[4 + i]), bits_to_float(words[8 + i]), 0.0f};
        }
    }
    return work.position[matrix];
}

RawBatch g_raw;

inline __m128i swap_halves(__m128i value) {
    return _mm_or_si128(_mm_slli_epi16(value, 8), _mm_srli_epi16(value, 8));
}

// Three numbers of a position or normal. Reads no byte past them, because they can end the command buffer.
inline __m128 load_three(const uint8_t* p, uint32_t format, float scale) {
    const __m128i zero = _mm_setzero_si128();
    __m128i integers;
    switch (format) {
    case 0:
    case 1: {
        __m128i bytes = _mm_cvtsi32_si128(static_cast<int>(p[0] | (p[1] << 8) | (static_cast<uint32_t>(p[2]) << 16)));
        if (format == 0) {
            integers = _mm_unpacklo_epi16(_mm_unpacklo_epi8(bytes, zero), zero);
        } else {
            integers = _mm_srai_epi32(_mm_unpacklo_epi16(zero, _mm_unpacklo_epi8(zero, bytes)), 24);
        }
        break;
    }
    case 2:
    case 3: {
        uint32_t low;
        uint16_t high;
        std::memcpy(&low, p, sizeof low);
        std::memcpy(&high, p + 4, sizeof high);
        __m128i halves = swap_halves(_mm_cvtsi64_si128(static_cast<long long>(low | (static_cast<uint64_t>(high) << 32))));
        integers = format == 2 ? _mm_unpacklo_epi16(halves, zero) : _mm_srai_epi32(_mm_unpacklo_epi16(zero, halves), 16);
        break;
    }
    default:
        return _mm_setr_ps(bits_to_float(be32(p)), bits_to_float(be32(p + 4)), bits_to_float(be32(p + 8)), 0.0f);
    }
    return _mm_mul_ps(_mm_cvtepi32_ps(integers), _mm_set1_ps(scale));
}

inline void load_color(const uint8_t* p, uint32_t format, uint8_t* out) {
    if (format >= 5) {
        std::memcpy(out, p, 4);
    } else if (format == 1 || format == 2) {
        out[0] = p[0];
        out[1] = p[1];
        out[2] = p[2];
        out[3] = 255;
    } else {
        float color[4];
        read_color(p, format, color);
        for (uint32_t i = 0; i < 4; i++) {
            out[i] = color_byte(color[i]);
        }
    }
}

void decode_raw(const Layout& layout, bool has_textures, const uint8_t*& stream, RawVertex& vertex) {
    static constexpr float kNormalScale[5] = {1.0f / 128.0f, 1.0f / 64.0f, 1.0f / 32768.0f, 1.0f / 16384.0f, 1.0f};
    if (layout.position_matrix) {
        vertex.position_matrix = *stream++ & 0x3F;
    }
    for (uint32_t mask = layout.texture_matrices; mask != 0; mask &= mask - 1) {
        vertex.texture_matrix[__builtin_ctz(mask)] = *stream++ & 0x3F;
    }
    if (layout.position.mode == kNone) {
        _mm_store_ps(vertex.position, _mm_setzero_ps());
    } else {
        const Element& element = layout.position;
        const uint8_t* p = fetch(element, 0, stream);
        if (element.components == 3) {
            _mm_store_ps(vertex.position, load_three(p, element.format, kShiftScale[element.shift]));
        } else {
            uint32_t step = component_size(element.format);
            _mm_store_ps(vertex.position, _mm_setr_ps(read_number(p, element.format, element.shift), read_number(p + step, element.format, element.shift), 0.0f, 0.0f));
        }
    }
    if (layout.normal.mode == kNone) {
        _mm_store_ps(vertex.normal, _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f));
    } else {
        const uint8_t* p = fetch(layout.normal, 1, stream);
        _mm_store_ps(vertex.normal, load_three(p, layout.normal.format, kNormalScale[std::min(layout.normal.format, 4u)]));
    }
    for (uint32_t k = 0; k < 2; k++) {
        if (layout.color[k].mode != kNone) {
            load_color(fetch(layout.color[k], 2 + k, stream), layout.color[k].format, vertex.color[k]);
        }
    }
    if (!has_textures) {
        return;
    }
    for (uint32_t k = 0; k < kTexCoordCount; k++) {
        const Element& element = layout.texture[k];
        if (element.mode == kNone) {
            continue;
        }
        const uint8_t* p = fetch(element, 4 + k, stream);
        vertex.texture[k][0] = read_number(p, element.format, element.shift);
        vertex.texture[k][1] = element.components > 1 ? read_number(p + component_size(element.format), element.format, element.shift) : 0.0f;
    }
}

// Where a texture coordinate comes from, resolved once per batch.
struct TexGenInput {
    uint32_t offset;     // of the floats in a RawVertex
    bool constant;       // no vertex data: (0, 0)
    bool third;          // the third number is used instead of 1
    bool vertex_matrix;  // the matrix number is in the vertex
};

inline void generate_group_coordinates(const VertexSetup& setup, const TexGenInput* inputs, const RawVertex& vertex, ScreenVertex& out) {
    static const float kNothing[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    for (uint32_t i = 0; i < setup.texgen.count; i++) {
        const TexGenUnit& unit = setup.texgen.unit[i];
        const TexGenInput& input = inputs[i];
        const float* source = input.constant ? kNothing : reinterpret_cast<const float*>(reinterpret_cast<const char*>(&vertex) + input.offset);
        uint32_t matrix = input.vertex_matrix ? vertex.texture_matrix[i] : setup.default_texture_matrix[i];
        Lane coord = transform(group_columns(matrix), source[0], source[1], input.third ? source[2] : 1.0f);
        if (!unit.projected) {
            coord[2] = 1.0f;
        }
        if (setup.texgen.dual) {
            if (unit.normalize) {
                Lane square = coord * coord;
                float length = std::sqrt(square[0] + square[1] + square[2]);
                if (length > 0.0f) {
                    coord = coord / (Lane{} + length);
                }
            }
            coord = transform(unit.post, coord[0], coord[1], coord[2]);
        }
        if (coord[2] == 0.0f) {
            coord[0] = std::clamp(coord[0] / 2.0f, -1.0f, 1.0f);
            coord[1] = std::clamp(coord[1] / 2.0f, -1.0f, 1.0f);
            coord[2] = 1.0f;
        }
        __m128 value = coord;
        _mm_storel_pi(reinterpret_cast<__m64*>(out.uv[i]), value);
        _mm_store_ss(&out.uv[i][2], _mm_movehl_ps(value, value));
    }
}

// Leaves the result in g_group_work.vertices. raw has room for the copies that fill the last group.
void prepare_raw_vertices(const VertexSetup& setup, RawVertex* raw_vertices, uint32_t count) {
    GroupWork& work = g_group_work;
    work.setup = &setup;
    work.draw++;
    work.normals.draw = work.draw;
    work.normals.words = setup.normal_matrices;
    const uint32_t padded = (count + 3) & ~3u;
    for (uint32_t i = count; i < padded; i++) {
        raw_vertices[i] = raw_vertices[count - 1];
    }
    if (work.vertices.size() < padded) {
        work.vertices.resize(padded);
    }
    if (work.culling.size() < padded) {
        work.culling.resize(padded);
    }
    CullVertex* culling = work.culling.data();
    const Layout& layout = setup.layout;
    const uint32_t default_matrix = setup.default_matrix;
    const bool lit = lighting::needs_normals(setup.lights);
    __m128i fixed_colors[2];
    for (uint32_t k = 0; k < 2; k++) {
        fixed_colors[k] = _mm_set1_epi32(static_cast<int>(__builtin_bswap32(setup.material[k])));
    }
    TexGenInput inputs[kTexCoordCount];
    for (uint32_t i = 0; i < setup.texgen.count; i++) {
        uint32_t source = setup.texgen.unit[i].source;
        bool texture = source >= 5 && source < 13;
        inputs[i].constant = source > 1 && !(texture && layout.texture[source - 5].mode != kNone);
        inputs[i].offset = static_cast<uint32_t>(source == 0 ? offsetof(RawVertex, position) : source == 1 ? offsetof(RawVertex, normal) : offsetof(RawVertex, texture) + (texture ? (source - 5) * 8 : 0));
        inputs[i].third = source <= 1 && setup.texgen.unit[i].abc1;
        inputs[i].vertex_matrix = (layout.texture_matrices >> i) & 1;
    }
    const ProjectionState& p = setup.projection;
    const __m128 zero = _mm_setzero_ps();
    auto all = [](float value) { return _mm_set1_ps(value); };
    for (uint32_t first = 0; first < padded; first += 4) {
        const RawVertex* raw = raw_vertices + first;
        ScreenVertex* out = work.vertices.data() + first;
        uint32_t matrices[4];
        __m128 eye[4];
        for (uint32_t j = 0; j < 4; j++) {
            matrices[j] = layout.position_matrix ? raw[j].position_matrix : default_matrix;
            eye[j] = transform(group_columns(matrices[j]), raw[j].position[0], raw[j].position[1], raw[j].position[2]);
        }
        _MM_TRANSPOSE4_PS(eye[0], eye[1], eye[2], eye[3]);
        __m128 x, y, z, w;
        if (p.orthographic) {
            x = _mm_add_ps(_mm_mul_ps(all(p.a), eye[0]), all(p.b));
            y = _mm_add_ps(_mm_mul_ps(all(p.c), eye[1]), all(p.d));
            w = all(1.0f);
        } else {
            x = _mm_add_ps(_mm_mul_ps(all(p.a), eye[0]), _mm_mul_ps(all(p.b), eye[2]));
            y = _mm_add_ps(_mm_mul_ps(all(p.c), eye[1]), _mm_mul_ps(all(p.d), eye[2]));
            w = _mm_xor_ps(eye[2], all(-0.0f));
        }
        z = _mm_add_ps(_mm_mul_ps(all(p.e), eye[2]), all(p.f));
        x = _mm_add_ps(_mm_mul_ps(x, all(p.x_scale)), _mm_mul_ps(w, all(p.x_offset)));
        y = _mm_add_ps(_mm_mul_ps(y, all(p.y_scale)), _mm_mul_ps(w, all(p.y_offset)));
        z = _mm_div_ps(_mm_add_ps(_mm_mul_ps(z, all(p.z_scale)), _mm_mul_ps(w, all(p.z_offset))), all(kDepthRange));
        // Infinities and NaNs times zero are NaN, which is not equal to itself.
        __m128 finite = _mm_and_ps(_mm_and_ps(_mm_cmpeq_ps(_mm_mul_ps(x, zero), zero), _mm_cmpeq_ps(_mm_mul_ps(y, zero), zero)),
                                   _mm_and_ps(_mm_cmpeq_ps(_mm_mul_ps(z, zero), zero), _mm_cmpeq_ps(_mm_mul_ps(w, zero), zero)));

        lighting::Group group;
        group.position[0] = eye[0];
        group.position[1] = eye[1];
        group.position[2] = eye[2];
        if (lit) {
            const float* normals[4] = {raw[0].normal, raw[1].normal, raw[2].normal, raw[3].normal};
            lighting::transform_normals(work.normals, matrices, normals, group);
        } else {
            group.normal[0] = group.normal[1] = zero;
            group.normal[2] = all(1.0f);
        }
        __m128i colors[2];
        for (uint32_t k = 0; k < 2; k++) {
            if (layout.color[k].mode != kNone) {
                int packed[4];
                for (uint32_t j = 0; j < 4; j++) {
                    std::memcpy(&packed[j], raw[j].color[k], 4);
                }
                colors[k] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(packed));
            } else {
                colors[k] = fixed_colors[k];
            }
        }
        __m128 shaded[2][4];
        lighting::light_group(setup.lights, group, colors, shaded);

        __m128 cull[4] = {x, y, w, finite};
        _MM_TRANSPOSE4_PS(cull[0], cull[1], cull[2], cull[3]);
        _MM_TRANSPOSE4_PS(x, y, z, w);
        const __m128 screen[4] = {x, y, z, w};
        _MM_TRANSPOSE4_PS(shaded[0][0], shaded[0][1], shaded[0][2], shaded[0][3]);
        _MM_TRANSPOSE4_PS(shaded[1][0], shaded[1][1], shaded[1][2], shaded[1][3]);
        for (uint32_t j = 0; j < 4; j++) {
            _mm_store_ps(&culling[first + j].x, cull[j]);
            _mm_storeu_ps(&out[j].x, screen[j]);
            _mm_storeu_ps(out[j].color[0], shaded[0][j]);
            _mm_storeu_ps(out[j].color[1], shaded[1][j]);
            generate_group_coordinates(setup, inputs, raw[j], out[j]);
        }
    }
}

// Drops the triangles that face away or have an invalid corner, keeping the order of the rest.
template <typename Indices>
void cull_raw_triangles(const VertexSetup& setup, Indices& triangles) {
    const uint32_t mode = setup.cull_mode;
    uint32_t* indices = triangles.data();
    const size_t size = triangles.size();
    if (mode == 3) {
        triangles.clear();
        return;
    }
    const CullVertex* vertices = g_group_work.culling.data();
    size_t kept = 0;
    for (size_t i = 0; i < size; i += 3) {
        const uint32_t ia = indices[i], ib = indices[i + 1], ic = indices[i + 2];
        const CullVertex& a = vertices[ia];
        const CullVertex& b = vertices[ib];
        const CullVertex& c = vertices[ic];
        bool keep = (a.valid & b.valid & c.valid) != 0;
        if (mode != 0) {
            float area = a.x * (b.y * c.w - c.y * b.w) - a.y * (b.x * c.w - c.x * b.w) + a.w * (b.x * c.y - c.x * b.y);
            bool front = area < 0.0f;
            keep &= front == (mode == 1);
        }
        indices[kept] = ia;
        indices[kept + 1] = ib;
        indices[kept + 2] = ic;
        kept += keep ? 3 : 0;
    }
    triangles.resize(kept);
}
// Copyright 2009 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "wp/gx_lighting.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace wp::gx::lighting {

namespace {

constexpr uint32_t kNormalMatrices = 0x400;
constexpr uint32_t kLights = 0x600;
constexpr uint32_t kLightSize = 16;
constexpr uint32_t kAmbientColor = 0x100A;
constexpr uint32_t kMaterialColor = 0x100C;
constexpr uint32_t kColorControl = 0x100E;
constexpr uint32_t kAlphaControl = 0x1010;

enum AttenuationFunc : uint32_t { kAttenuationNone = 0, kAttenuationSpec = 1, kAttenuationDir = 2, kAttenuationSpot = 3 };
enum DiffuseFunc : uint32_t { kDiffuseNone = 0, kDiffuseSign = 1, kDiffuseClamp = 2 };

Vec3 operator-(const Vec3& a, const Vec3& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

Vec3 operator/(const Vec3& a, float d) {
    return {a.x / d, a.y / d, a.z / d};
}

float dot(const Vec3& a, const Vec3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

float length_squared(const Vec3& a) {
    return dot(a, a);
}

Vec3 normalized(const Vec3& a) {
    float length = std::sqrt(length_squared(a));
    if (length == 0.0f) {
        return a;
    }
    return a / length;
}

Channel decode_channel(uint32_t hex) {
    Channel channel;
    channel.material_from_vertex = (hex & 1) != 0;
    channel.enable_lighting = ((hex >> 1) & 1) != 0;
    channel.ambient_from_vertex = ((hex >> 6) & 1) != 0;
    channel.diffuse = (hex >> 7) & 3;
    channel.attenuation = (hex >> 9) & 3;
    channel.mask = channel.enable_lighting ? (((hex >> 2) & 15) | (((hex >> 11) & 15) << 4)) : 0;
    return channel;
}

float word_float(const uint32_t* xf, uint32_t index) {
    float value;
    std::memcpy(&value, &xf[index], sizeof value);
    return value;
}

Vec3 word_vec3(const uint32_t* xf, uint32_t index) {
    return {word_float(xf, index), word_float(xf, index + 1), word_float(xf, index + 2)};
}

void word_rgba(uint32_t value, uint8_t* out) {
    out[0] = static_cast<uint8_t>(value >> 24);
    out[1] = static_cast<uint8_t>(value >> 16);
    out[2] = static_cast<uint8_t>(value >> 8);
    out[3] = static_cast<uint8_t>(value);
}

Light read_light(const uint32_t* xf, uint32_t number) {
    uint32_t base = kLights + number * kLightSize;
    Light light;
    word_rgba(xf[base + 3], light.color);
    light.cosatt = word_vec3(xf, base + 4);
    light.distatt = word_vec3(xf, base + 7);
    light.pos = word_vec3(xf, base + 10);
    light.dir = word_vec3(xf, base + 13);
    return light;
}

float safe_divide(float n, float d) {
    return (d == 0) ? (n > 0 ? 1 : 0) : n / d;
}

float light_attenuation(const Light& light, Vec3& ldir, const Vec3& normal, const Channel& channel) {
    float attn = 1.0f;
    switch (channel.attenuation) {
    case kAttenuationNone:
    case kAttenuationDir:
        ldir = normalized(ldir);
        if (ldir.x == 0.0f && ldir.y == 0.0f && ldir.z == 0.0f) {
            ldir = normal;
        }
        break;
    case kAttenuationSpec: {
        ldir = normalized(ldir);
        attn = dot(ldir, normal) >= 0.0f ? std::max(0.0f, dot(light.dir, normal)) : 0.0f;
        Vec3 att_len{1.0f, attn, attn * attn};
        Vec3 cos_attn = light.cosatt;
        Vec3 dist_attn = light.distatt;
        if (channel.diffuse != kDiffuseNone) {
            dist_attn = normalized(dist_attn);
        }
        attn = safe_divide(std::max(0.0f, dot(att_len, cos_attn)), dot(att_len, dist_attn));
        break;
    }
    case kAttenuationSpot: {
        float dist2 = length_squared(ldir);
        float dist = std::sqrt(dist2);
        ldir = ldir / dist;
        attn = std::max(0.0f, dot(ldir, light.dir));
        float cos_att = light.cosatt.x + (light.cosatt.y * attn) + (light.cosatt.z * attn * attn);
        float dist_att = light.distatt.x + (light.distatt.y * dist) + (light.distatt.z * dist2);
        attn = safe_divide(std::max(0.0f, cos_att), dist_att);
        break;
    }
    }
    return attn;
}

float light_factor(const Light& light, const Vec3& position, const Vec3& normal, const Channel& channel) {
    Vec3 ldir = light.pos - position;
    float attn = light_attenuation(light, ldir, normal, channel);
    float dif_attn = dot(ldir, normal);
    switch (channel.diffuse) {
    case kDiffuseSign:
        return attn * dif_attn;
    case kDiffuseClamp:
        return attn * std::max(0.0f, dif_attn);
    default:
        return attn;
    }
}

uint8_t modulate(uint8_t material, float light) {
    int value = std::clamp(static_cast<int>(light), 0, 255);
    return static_cast<uint8_t>((material * (value + (value >> 7))) >> 8);
}

}

namespace {

using Lane = float __attribute__((vector_size(16)));

struct Matrix {
    Lane c[3];
    uint32_t draw;
};

Matrix g_matrices[32] = {};
uint32_t g_draw = 1;

}

void transform_normal(const uint32_t* xf, uint32_t position_matrix, const float* normal, float* out) {
    uint32_t number = position_matrix & 31;
    Matrix& m = g_matrices[number];
    if (m.draw != g_draw) {
        m.draw = g_draw;
        uint32_t base = kNormalMatrices + number * 3;
        for (uint32_t i = 0; i < 3; i++) {
            m.c[i] = Lane{word_float(xf, base + i), word_float(xf, base + 3 + i), word_float(xf, base + 6 + i), 0.0f};
        }
    }
    Lane result = m.c[0] * (Lane{} + normal[0]) + m.c[1] * (Lane{} + normal[1]) + m.c[2] * (Lane{} + normal[2]);
    Lane square = result * result;
    float length = std::sqrt(square[0] + square[1] + square[2]);
    if (length != 0.0f) {
        result = result / (Lane{} + length);
    }
    out[0] = result[0];
    out[1] = result[1];
    out[2] = result[2];
}

namespace {

State g_state;

}

const State& state() {
    return g_state;
}

void begin(const uint32_t* xf) {
    g_draw++;
    uint32_t used = 0;
    for (uint32_t k = 0; k < 2; k++) {
        word_rgba(xf[kMaterialColor + k], g_state.material[k]);
        word_rgba(xf[kAmbientColor + k], g_state.ambient[k]);
        g_state.color[k] = decode_channel(xf[kColorControl + k]);
        g_state.alpha[k] = decode_channel(xf[kAlphaControl + k]);
        used |= g_state.color[k].mask | g_state.alpha[k].mask;
    }
    for (uint32_t i = 0; i < 8; i++) {
        if (used & (1u << i)) {
            g_state.lights[i] = read_light(xf, i);
        }
    }
}

void light_channels(const float* position, const float* normal, const uint8_t vertex_color[2][4], uint8_t out[2][4]) {
    Vec3 pos{position[0], position[1], position[2]};
    Vec3 nrm{normal[0], normal[1], normal[2]};
    float factors[8] = {};
    for (uint32_t k = 0; k < 2; k++) {
        const uint8_t* material = g_state.material[k];
        const uint8_t* ambient = g_state.ambient[k];

        const Channel& color = g_state.color[k];
        const uint8_t* color_material = color.material_from_vertex ? vertex_color[k] : material;
        if (color.enable_lighting) {
            const uint8_t* base = color.ambient_from_vertex ? vertex_color[k] : ambient;
            float light[3] = {static_cast<float>(base[0]), static_cast<float>(base[1]), static_cast<float>(base[2])};
            for (uint32_t i = 0; i < 8; i++) {
                if (color.mask & (1u << i)) {
                    const Light& source = g_state.lights[i];
                    float factor = light_factor(source, pos, nrm, color);
                    factors[i] = factor;
                    for (uint32_t c = 0; c < 3; c++) {
                        light[c] += source.color[c] * factor;
                    }
                }
            }
            for (uint32_t c = 0; c < 3; c++) {
                out[k][c] = modulate(color_material[c], light[c]);
            }
        } else {
            for (uint32_t c = 0; c < 3; c++) {
                out[k][c] = color_material[c];
            }
        }

        const Channel& alpha = g_state.alpha[k];
        uint8_t alpha_material = alpha.material_from_vertex ? vertex_color[k][3] : material[3];
        if (alpha.enable_lighting) {
            bool same = color.diffuse == alpha.diffuse && color.attenuation == alpha.attenuation;
            float light = alpha.ambient_from_vertex ? vertex_color[k][3] : ambient[3];
            for (uint32_t i = 0; i < 8; i++) {
                if (alpha.mask & (1u << i)) {
                    const Light& source = g_state.lights[i];
                    light += source.color[3] * (same && (color.mask & (1u << i)) ? factors[i] : light_factor(source, pos, nrm, alpha));
                }
            }
            out[k][3] = modulate(alpha_material, light);
        } else {
            out[k][3] = alpha_material;
        }
    }
}

#ifdef __SSE2__

namespace {

struct Vec3x4 {
    __m128 x, y, z;
};

inline __m128 select(__m128 mask, __m128 yes, __m128 no) {
    return _mm_or_ps(_mm_and_ps(mask, yes), _mm_andnot_ps(mask, no));
}

inline __m128 dot4(const Vec3x4& a, const Vec3x4& b) {
    return _mm_add_ps(_mm_add_ps(_mm_mul_ps(a.x, b.x), _mm_mul_ps(a.y, b.y)), _mm_mul_ps(a.z, b.z));
}

inline Vec3x4 spread(const Vec3& v) {
    return {_mm_set1_ps(v.x), _mm_set1_ps(v.y), _mm_set1_ps(v.z)};
}

inline Vec3x4 divide(const Vec3x4& a, __m128 d) {
    return {_mm_div_ps(a.x, d), _mm_div_ps(a.y, d), _mm_div_ps(a.z, d)};
}

// A vector of length zero stays as it is.
inline Vec3x4 normalized4(const Vec3x4& a) {
    __m128 length = _mm_sqrt_ps(dot4(a, a));
    return divide(a, select(_mm_cmpeq_ps(length, _mm_setzero_ps()), _mm_set1_ps(1.0f), length));
}

// std::max(0.0f, value): zero for a NaN.
inline __m128 positive(__m128 value) {
    return _mm_max_ps(value, _mm_setzero_ps());
}

inline __m128 safe_divide4(__m128 n, __m128 d) {
    const __m128 zero = _mm_setzero_ps();
    __m128 by_zero = _mm_and_ps(_mm_cmpgt_ps(n, zero), _mm_set1_ps(1.0f));
    return select(_mm_cmpeq_ps(d, zero), by_zero, _mm_div_ps(n, d));
}

__m128 light_factor4(const Light& light, const Vec3x4& position, const Vec3x4& normal, const Channel& channel) {
    const __m128 zero = _mm_setzero_ps();
    Vec3x4 ldir{_mm_sub_ps(_mm_set1_ps(light.pos.x), position.x), _mm_sub_ps(_mm_set1_ps(light.pos.y), position.y), _mm_sub_ps(_mm_set1_ps(light.pos.z), position.z)};
    __m128 attn = _mm_set1_ps(1.0f);
    switch (channel.attenuation) {
    case kAttenuationNone:
    case kAttenuationDir: {
        ldir = normalized4(ldir);
        __m128 none = _mm_and_ps(_mm_and_ps(_mm_cmpeq_ps(ldir.x, zero), _mm_cmpeq_ps(ldir.y, zero)), _mm_cmpeq_ps(ldir.z, zero));
        ldir = {select(none, normal.x, ldir.x), select(none, normal.y, ldir.y), select(none, normal.z, ldir.z)};
        break;
    }
    case kAttenuationSpec: {
        ldir = normalized4(ldir);
        attn = _mm_and_ps(_mm_cmpge_ps(dot4(ldir, normal), zero), positive(dot4(spread(light.dir), normal)));
        Vec3x4 att_len{_mm_set1_ps(1.0f), attn, _mm_mul_ps(attn, attn)};
        Vec3 dist_attn = light.distatt;
        if (channel.diffuse != kDiffuseNone) {
            dist_attn = normalized(dist_attn);
        }
        attn = safe_divide4(positive(dot4(att_len, spread(light.cosatt))), dot4(att_len, spread(dist_attn)));
        break;
    }
    case kAttenuationSpot: {
        __m128 dist2 = dot4(ldir, ldir);
        __m128 dist = _mm_sqrt_ps(dist2);
        ldir = divide(ldir, dist);
        attn = positive(dot4(ldir, spread(light.dir)));
        const Vec3x4 cosatt = spread(light.cosatt);
        const Vec3x4 distatt = spread(light.distatt);
        __m128 cos_att = _mm_add_ps(_mm_add_ps(cosatt.x, _mm_mul_ps(cosatt.y, attn)), _mm_mul_ps(_mm_mul_ps(cosatt.z, attn), attn));
        __m128 dist_att = _mm_add_ps(_mm_add_ps(distatt.x, _mm_mul_ps(distatt.y, dist)), _mm_mul_ps(distatt.z, dist2));
        attn = safe_divide4(positive(cos_att), dist_att);
        break;
    }
    }
    switch (channel.diffuse) {
    case kDiffuseSign:
        return _mm_mul_ps(attn, dot4(ldir, normal));
    case kDiffuseClamp:
        return _mm_mul_ps(attn, positive(dot4(ldir, normal)));
    default:
        return attn;
    }
}

// Component c of four RGBA byte groups, as integers.
inline __m128i component(__m128i colors, int c) {
    return _mm_and_si128(_mm_srl_epi32(colors, _mm_cvtsi32_si128(8 * c)), _mm_set1_epi32(255));
}

inline __m128i modulate4(__m128i material, __m128 light) {
    // The conversion gives INT_MIN outside the integer range, as it does for one value. The packs clamp to 0..255.
    __m128i value = _mm_cvttps_epi32(light);
    value = _mm_packs_epi32(value, value);
    value = _mm_packus_epi16(value, value);
    value = _mm_unpacklo_epi16(_mm_unpacklo_epi8(value, _mm_setzero_si128()), _mm_setzero_si128());
    value = _mm_add_epi32(value, _mm_srli_epi32(value, 7));
    return _mm_srli_epi32(_mm_mullo_epi16(material, value), 8);
}

inline __m128 unit(__m128i value) {
    return _mm_div_ps(_mm_cvtepi32_ps(value), _mm_set1_ps(255.0f));
}

}

bool needs_normals(const State& state) {
    return state.color[0].enable_lighting || state.color[1].enable_lighting || state.alpha[0].enable_lighting || state.alpha[1].enable_lighting;
}

void transform_normals(NormalMatrices& loaded, const uint32_t matrices[4], const float* const normals[4], Group& group) {
    __m128 rows[4];
    for (uint32_t j = 0; j < 4; j++) {
        uint32_t number = matrices[j] & 31;
        NormalMatrix& m = loaded.matrix[number];
        if (m.draw != loaded.draw) {
            m.draw = loaded.draw;
            const uint32_t* xf = loaded.words;
            uint32_t base = number * 3;
            for (uint32_t i = 0; i < 3; i++) {
                m.c[i] = Lane{word_float(xf, base + i), word_float(xf, base + 3 + i), word_float(xf, base + 6 + i), 0.0f};
            }
        }
        rows[j] = m.c[0] * (Lane{} + normals[j][0]) + m.c[1] * (Lane{} + normals[j][1]) + m.c[2] * (Lane{} + normals[j][2]);
    }
    _MM_TRANSPOSE4_PS(rows[0], rows[1], rows[2], rows[3]);
    Vec3x4 result = normalized4({rows[0], rows[1], rows[2]});
    group.normal[0] = result.x;
    group.normal[1] = result.y;
    group.normal[2] = result.z;
}

void light_group(const State& state, const Group& group, const __m128i colors[2], __m128 out[2][4]) {
    const Vec3x4 position{group.position[0], group.position[1], group.position[2]};
    const Vec3x4 normal{group.normal[0], group.normal[1], group.normal[2]};
    __m128 factors[8];
    for (uint32_t k = 0; k < 2; k++) {
        const uint8_t* material = state.material[k];
        const uint8_t* ambient = state.ambient[k];
        const Channel& color = state.color[k];
        auto material_component = [&](bool from_vertex, int c) { return from_vertex ? component(colors[k], c) : _mm_set1_epi32(material[c]); };
        auto ambient_component = [&](bool from_vertex, int c) { return from_vertex ? _mm_cvtepi32_ps(component(colors[k], c)) : _mm_set1_ps(static_cast<float>(ambient[c])); };
        if (color.enable_lighting) {
            __m128 light[3] = {ambient_component(color.ambient_from_vertex, 0), ambient_component(color.ambient_from_vertex, 1), ambient_component(color.ambient_from_vertex, 2)};
            for (uint32_t mask = color.mask; mask != 0; mask &= mask - 1) {
                uint32_t i = static_cast<uint32_t>(__builtin_ctz(mask));
                const Light& source = state.lights[i];
                factors[i] = light_factor4(source, position, normal, color);
                for (uint32_t c = 0; c < 3; c++) {
                    light[c] = _mm_add_ps(light[c], _mm_mul_ps(_mm_set1_ps(static_cast<float>(source.color[c])), factors[i]));
                }
            }
            for (int c = 0; c < 3; c++) {
                out[k][c] = unit(modulate4(material_component(color.material_from_vertex, c), light[c]));
            }
        } else {
            for (int c = 0; c < 3; c++) {
                out[k][c] = unit(material_component(color.material_from_vertex, c));
            }
        }
        const Channel& alpha = state.alpha[k];
        if (alpha.enable_lighting) {
            bool same = color.diffuse == alpha.diffuse && color.attenuation == alpha.attenuation;
            __m128 light = ambient_component(alpha.ambient_from_vertex, 3);
            for (uint32_t mask = alpha.mask; mask != 0; mask &= mask - 1) {
                uint32_t i = static_cast<uint32_t>(__builtin_ctz(mask));
                const Light& source = state.lights[i];
                __m128 factor = same && (color.mask & (1u << i)) ? factors[i] : light_factor4(source, position, normal, alpha);
                light = _mm_add_ps(light, _mm_mul_ps(_mm_set1_ps(static_cast<float>(source.color[3])), factor));
            }
            out[k][3] = unit(modulate4(material_component(alpha.material_from_vertex, 3), light));
        } else {
            out[k][3] = unit(material_component(alpha.material_from_vertex, 3));
        }
    }
}

#endif

}
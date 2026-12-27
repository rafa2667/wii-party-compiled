// Copyright 2009 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

#ifdef __SSE2__
#include <emmintrin.h>
#endif

namespace wp::gx::lighting {

void transform_normal(const uint32_t* xf, uint32_t position_matrix, const float* normal, float* out);
void begin(const uint32_t* xf);

struct Vec3 {
    float x = 0;
    float y = 0;
    float z = 0;
};

struct Channel {
    bool material_from_vertex;
    bool enable_lighting;
    bool ambient_from_vertex;
    uint32_t diffuse;
    uint32_t attenuation;
    uint32_t mask;
};

struct Light {
    uint8_t color[4];
    Vec3 cosatt;
    Vec3 distatt;
    Vec3 pos;
    Vec3 dir;
};

struct State {
    Channel color[2];
    Channel alpha[2];
    uint8_t material[2][4];
    uint8_t ambient[2][4];
    Light lights[8];
};

// What the last begin() read. The functions for four vertices take a copy, so they can run on another thread.
const State& state();
#ifdef __SSE2__
// Four vertices at once, with the same operations in the same order as the functions below, so the results are the same bits.
// position and normal hold one coordinate per element (x of the four vertices, then y, then z).
struct Group {
    __m128 position[3];
    __m128 normal[3];
};

struct NormalMatrix {
    __m128 c[3];
    uint32_t draw;
};

constexpr uint32_t kNormalMatrixWords = 0x60 + 6;

// The normal matrices of one draw, loaded when they are first used. words points to XF memory from 0x400 on.
struct NormalMatrices {
    NormalMatrix matrix[32] = {};
    uint32_t draw = 0;
    const uint32_t* words = nullptr;
};

bool needs_normals(const State& state);
void transform_normals(NormalMatrices& loaded, const uint32_t matrices[4], const float* const normals[4], Group& group);
// colors[k] are the vertex colours of channel k as four RGBA byte groups. out[k][c] receives component c of channel k, from 0 to 1.
void light_group(const State& state, const Group& group, const __m128i colors[2], __m128 out[2][4]);
#endif

void light_channels(const float* position, const float* normal, const uint8_t vertex_color[2][4], uint8_t out[2][4]);

}

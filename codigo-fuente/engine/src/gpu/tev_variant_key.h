#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "gx_render_common.h"

// The registers that select code paths in the TEV pixel shader. Both renderers build one specialized
// shader per key (tev_variants.inc for OpenGL, tev_variants_d3d.inc for Direct3D 11).

namespace wp::gx::render {

struct VariantKey {
    uint32_t stage[kMaxStages][4];
    uint32_t tevind[kMaxStages];
    uint32_t swaps[4];
    uint32_t indirect[4];
    uint32_t count;
    uint32_t compare_modes;
    uint32_t constant_alpha;
    uint32_t output;
    uint32_t fog;
    uint32_t early;

    bool operator==(const VariantKey& other) const { return std::memcmp(this, &other, sizeof other) == 0; }
};

struct VariantHash {
    size_t operator()(const VariantKey& key) const {
        uint32_t words[sizeof(VariantKey) / 4];
        std::memcpy(words, &key, sizeof key);
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t word : words) {
            hash = (hash ^ word) * 1099511628211ull;
        }
        return static_cast<size_t>(hash ^ (hash >> 32));
    }
};

constexpr uint32_t kCompareModes = 0x00FF0000u;
constexpr size_t kMaxVariants = 4096;

inline VariantKey variant_key(const Constants& constants, bool early) {
    VariantKey key;
    std::memset(&key, 0, sizeof key);
    key.count = std::min<uint32_t>(constants.header[0], kMaxStages);
    for (uint32_t i = 0; i < key.count; i++) {
        std::memcpy(key.stage[i], constants.stage[i], sizeof key.stage[i]);
        key.tevind[i] = constants.tevind[i][0];
    }
    std::memcpy(key.swaps, constants.swaps, sizeof key.swaps);
    std::memcpy(key.indirect, constants.indirect, sizeof key.indirect);
    key.compare_modes = constants.header[1] & kCompareModes;
    key.constant_alpha = constants.header[2] & 0x100u;
    key.output = constants.header[3];
    key.fog = static_cast<uint32_t>(constants.fog_integer[0]);
    key.early = early ? 1u : 0u;
    return key;
}

}

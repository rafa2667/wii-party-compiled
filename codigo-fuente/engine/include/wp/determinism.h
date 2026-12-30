#pragma once

#include <cstdint>

namespace wp::determinism {

void retrace(uint64_t index);
void note_dsp_write(uint32_t physical_offset, uint32_t size);

// The memory of the game is hashed in parts, one per frame: all of it at once takes longer than a frame.
constexpr uint32_t kStateParts = 88;
constexpr uint64_t kStateSeed = 0xCBF29CE484222325ull;
uint64_t mix_state_part(uint64_t total, uint32_t part);

}

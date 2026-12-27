// Copyright 2010 Dolphin Emulator Project
// Copyright 2019 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "wp/input.h"

namespace wp::wiimote {

using Sender = std::function<void(const std::vector<uint8_t>&)>;

void reset(uint32_t index);
void output_report(uint32_t index, const uint8_t* data, uint32_t size, const Sender& send);
void update(uint32_t index, const Sender& send);
// How far the center of a remote's camera is from the emulated one: each remote keeps its own in its memory.
struct CameraCalibration {
    float x = 0.0f;
    float y = 0.0f;
};

bool read_camera_calibration(const uint8_t* block, CameraCalibration& calibration);
void camera_objects(uint8_t mode, const input::Sample& sample, uint8_t* data, const CameraCalibration& calibration = {});

struct SpeakerDecoder {
    int predictor = 0;
    int step = 127;
    uint32_t decode(bool pcm, const uint8_t* data, uint32_t size, int16_t* out);
};

uint32_t speaker_rate(bool pcm, uint16_t divisor);

}

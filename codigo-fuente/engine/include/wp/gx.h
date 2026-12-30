#pragma once

#include <cstdint>
#include <functional>

namespace wp::gx {

void push(uint64_t value, unsigned bytes);
void process();
bool take_finish_interrupt();
// True when take_finish_interrupt would return true.
bool finish_waiting();
void write_pixel_engine_control(uint16_t value);
void request_capture();
uint64_t frames_drawn();
// True while the graphics thread still has commands of the game to go through.
bool commands_pending();
void run_frame_task(std::function<void()> task);

}

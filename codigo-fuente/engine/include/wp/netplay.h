#pragma once

#include <chrono>
#include <cstdint>

#include "wp/frame_input.h"

namespace wp::netplay {

// Exit codes of the game that the launcher explains (session_notice in app_lan.cpp).
constexpr int kExitPlayerLeft = 20;
constexpr int kExitConnectionLost = 21;

bool configured();
void start();
// Tells the other players that this one closes the game.
void leave();
bool active();
uint32_t slot();
uint32_t players();
void publish(uint64_t frame, const frame_input::Packed& input);
// Sends what was published without waiting for the network thread.
void send_now();
// How many frames ahead this player sends its inputs now. Call it once per frame.
uint32_t choose_delay(uint64_t frame);
// What each frame must last longer, for the others to catch up.
std::chrono::nanoseconds slowdown();
void wait_remote(uint64_t frame, uint32_t channel, frame_input::Packed& out);
void frame_done(uint64_t frame);

}

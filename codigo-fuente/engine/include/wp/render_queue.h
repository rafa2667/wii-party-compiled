#pragma once

#include <functional>

// The graphics work is split in two threads. The first one goes through the commands of the game and reads its memory:
// once it is past a command, the game may change that memory. The second one, the render thread, prepares the
// vertices and is the only one that uses the Direct3D context. It runs what it is given in the same order.
//
// The game stops at the end of every frame until its commands have been read, so everything the render thread does
// is time the game no longer waits for.
// WP_RENDER_THREAD: 0 = one graphics thread, 1 = two (default, with four or more processors), 2 = two also in the
// deterministic mode, for comparing images.
namespace wp::gx::render_queue {

bool threaded();

// Runs the task after everything given before. Without a render thread it runs here, at once.
void post(std::function<void()> task);

// Waits until the render thread has nothing left to do. Only for the thread that reads the commands.
void drain();

}
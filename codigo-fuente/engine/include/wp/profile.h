#pragma once

namespace wp {

double idle_share();
// The part of that idle time in which the graphics thread still had work, so the game may have been waiting for it.
double graphics_wait_share();

}

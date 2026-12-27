#pragma once

namespace wp::video {

bool make_gl_current();

// Makes a second context, which shares objects with the first, current on the calling thread.
bool make_worker_gl_current();

}

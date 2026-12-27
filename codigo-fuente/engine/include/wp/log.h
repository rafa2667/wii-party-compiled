#pragma once

namespace wp::log {

bool enabled();
void write(const char* category, const char* format, ...) __attribute__((format(printf, 2, 3)));
// Waits, for a short time, until the lines written so far are in the file.
void flush();
void watch_modules();

}

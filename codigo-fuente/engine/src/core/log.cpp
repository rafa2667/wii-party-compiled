#include "wp/log.h"

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

namespace wp::log {

namespace {

using Clock = std::chrono::steady_clock;

// Lines are written by their own thread: a write waits when the disk is busy, sometimes for hundreds of milliseconds,
// and the game must not wait with it.
struct LogFile {
    std::FILE* file = nullptr;
    Clock::time_point origin = Clock::now();
    std::timed_mutex mutex;
    std::condition_variable_any changed;
    std::string pending;
    uint64_t queued = 0;
    uint64_t written = 0;

    LogFile() {
        if (const char* path = std::getenv("WP_LOG_FILE")) {
            file = std::fopen(path, "w");
        }
        if (file) {
            std::thread([this] { write_lines(); }).detach();
            std::atexit([] { flush(); });
        }
    }

    void write_lines() {
        std::string lines;
        std::unique_lock<std::timed_mutex> lock(mutex);
        for (;;) {
            changed.wait(lock, [this] { return !pending.empty(); });
            lines.clear();
            lines.swap(pending);
            const uint64_t last = queued;
            lock.unlock();
            std::fwrite(lines.data(), 1, lines.size(), file);
            std::fflush(file);
            lock.lock();
            written = last;
            changed.notify_all();
        }
    }
};

// Never destroyed: its thread and other threads may still use it while the program ends.
LogFile& instance() {
    static LogFile* log_file = new LogFile;
    return *log_file;
}

}

bool enabled() {
    return instance().file != nullptr;
}

void write(const char* category, const char* format, ...) {
    LogFile& log_file = instance();
    if (!log_file.file) {
        return;
    }
    double seconds = std::chrono::duration<double>(Clock::now() - log_file.origin).count();
    char message[512];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(message, sizeof message, format, arguments);
    va_end(arguments);
    char line[560];
    std::snprintf(line, sizeof line, "[%10.3f] %-7s %s\n", seconds, category, message);
    {
        std::lock_guard<std::timed_mutex> lock(log_file.mutex);
        log_file.pending += line;
        log_file.queued++;
    }
    log_file.changed.notify_all();
}

void flush() {
    LogFile& log_file = instance();
    if (!log_file.file) {
        return;
    }
    // Also called after a crash, when another thread may hold the lock for good, so it does not wait forever.
    std::unique_lock<std::timed_mutex> lock(log_file.mutex, std::chrono::milliseconds(500));
    if (lock.owns_lock()) {
        const uint64_t last = log_file.queued;
        log_file.changed.wait_for(lock, std::chrono::seconds(2), [&] { return log_file.written >= last; });
    }
}

}

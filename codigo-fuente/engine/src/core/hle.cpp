#include "wp/hle.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "wp/format.h"
#include "wp/vclock.h"
#include "wp/threads.h"
#include "wp/runtime.h"

namespace wp {

namespace {

constexpr const char* kSilentPrefix = "HleZero_";

struct Replacement {
    const char* name;
    HleFunction function;
};

std::string read_guest_string(uint32_t address) {
    std::string text;
    for (char ch; (ch = static_cast<char>(rd8(address))) != 0 && text.size() < 256; address++) {
        text.push_back(ch);
    }
    return text;
}

void do_nothing(Cpu&) {}

void return_zero(Cpu& c) {
    c.r[3] = 0;
}

void os_panic(Cpu& c) {
    std::string message = "PANIC in " + read_guest_string(c.r[3]) + " on line " + std::to_string(c.r[4]) + ": " +
                          format_guest(c, c.r[5], 6);
    fatal_error(message.c_str());
}

void switch_fiber(Cpu& c) {
    uint32_t function = c.r[3];
    c.r[1] = c.r[4];
    call(c, function);
}

// The console library function that unpacks the .lz files, which took a fifth of every loading pause. It reads and
// writes in the same order as the original, because the packed data often sits at the end of its own output buffer.
void uncompress_lz(Cpu& c) {
    constexpr uint32_t kPollBytes = 8192;
    const uint8_t* source = host(c.r[3]);
    uint8_t* output = host(c.r[4]);
    auto little_endian = [&] {
        uint32_t value;
        std::memcpy(&value, source, sizeof value);
        source += sizeof value;
        return value;
    };
    const uint32_t header = little_endian();
    const bool extended = (header & 0xF) != 0;
    uint32_t left = header >> 8;
    if (left == 0) {
        left = little_endian();
    }
    uint32_t next_poll = left > kPollBytes ? left - kPollBytes : 0;
    while (left != 0) {
        uint32_t flags = *source++;
        for (int i = 0; i < 8 && left != 0; i++, flags <<= 1) {
            if (!(flags & 0x80)) {
                *output++ = *source++;
                left--;
                continue;
            }
            uint32_t first = *source;
            uint32_t length = first >> 4;
            if (!extended) {
                length += 3;
            } else if (length == 1) {
                length = (((first & 0xF) << 12) | (static_cast<uint32_t>(source[1]) << 4) | (source[2] >> 4)) + 0x111;
                source += 2;
            } else if (length == 0) {
                length = (((first & 0xF) << 4) | (source[1] >> 4)) + 0x11;
                source += 1;
            } else {
                length += 1;
            }
            const uint32_t distance = (((source[0] & 0xFu) << 8) | source[1]) + 1;
            source += 2;
            length = std::min(length, left);
            left -= length;
            const uint8_t* from = output - distance;
            if (distance >= length) {
                std::memcpy(output, from, length);
                output += length;
            } else {
                for (; length != 0; length--) {
                    *output++ = *from++;
                }
            }
        }
        if (left < next_poll) {
            // Sound and picture go on while a big file is unpacked.
            next_poll = left > kPollBytes ? left - kPollBytes : 0;
            poll_interrupts(c);
        }
    }
}

// Functions that also have their translated version. The recorded sessions use that one, since their clock
// counts its loops. In an online match every computer runs the same build, so the clock counts the same in all of them.
const Replacement kNatives[] = {
    {"native:CXUncompressLZ", uncompress_lz},
};

const Replacement kReplacements[] = {
    {"OSRealModeCall", do_nothing},
    {"OSPanic", os_panic},
    {"OSLoadContext", load_context},
    {"OSSwitchFiber", switch_fiber},
    {"longjmp", long_jump},
};

}

HleFunction find_replacement(const char* name) {
    if (std::strncmp(name, kSilentPrefix, std::strlen(kSilentPrefix)) == 0) {
        return return_zero;
    }
    for (const Replacement& native : kNatives) {
        if (std::strcmp(native.name, name) == 0) {
            const char* setting = std::getenv("WP_NATIVE");
            return (vclock::deterministic() && !vclock::online()) || (setting && std::strcmp(setting, "0") == 0) ? nullptr : native.function;
        }
    }
    for (const Replacement& replacement : kReplacements) {
        if (std::strcmp(replacement.name, name) == 0) {
            return replacement.function;
        }
    }
    std::fprintf(stderr, "no runtime handler for replaced function %s\n", name);
    std::abort();
}

}

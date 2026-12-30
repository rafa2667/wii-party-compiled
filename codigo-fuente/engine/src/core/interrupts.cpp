#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "wp/audio.h"
#include "wp/cpu.h"
#include "wp/determinism.h"
#include "wp/dsp.h"
#include "wp/exi.h"
#include "wp/frame_input.h"
#include "wp/gx.h"
#include "wp/log.h"
#include "wp/netplay.h"
#include "wp/hle.h"
#include "wp/ipc.h"
#include "wp/memory.h"
#include "wp/profile.h"
#include "wp/runtime.h"
#include "wp/si.h"
#include "wp/threads.h"
#include "wp/vclock.h"
#include "wp/video.h"

#ifdef _WIN32
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace wp {

uint32_t g_poll_counter = 1u << 10;

namespace {

constexpr uint32_t kMsrExternalInterrupt = 0x8000;
constexpr uint32_t kInterruptTable = 0x80003040;
constexpr uint32_t kVideoInterrupt = 24;
constexpr uint32_t kFinishInterrupt = 19;
constexpr uint32_t kSerialInterrupt = 20;
constexpr uint32_t kVideoInterruptRegisters[] = {0xCC002030, 0xCC002034};
constexpr uint16_t kVideoInterruptEnable = 0x1000;
constexpr uint16_t kVideoInterruptFlag = 0x8000;
constexpr uint32_t kCurrentContext = 0x800000D4;
constexpr uint32_t kExceptionTable = 0x80003000;
constexpr uint32_t kDecrementerException = 8;
constexpr uint32_t kDisplayConfig = 0xCC002002;
constexpr uint16_t kFormatMask = 0x0300;
constexpr uint16_t kFormatPal = 0x0100;
constexpr std::chrono::microseconds kPalPeriod(20000);
constexpr std::chrono::microseconds kNtscPeriod(16683);
constexpr std::chrono::microseconds kBusyStep(5);
constexpr int64_t kOnlineIdleStepNs = 100000;
constexpr std::chrono::milliseconds kForgivenDelay(50);

using Clock = std::chrono::steady_clock;
constexpr uint32_t kCurrentThread = 0x800000E4;
std::atomic<int64_t> g_idle_nanoseconds{0};
std::atomic<int64_t> g_graphics_wait_nanoseconds{0};
double g_graphics_wait_share = 0.0;

std::chrono::microseconds retrace_period() {
    return (rd16(kDisplayConfig) & kFormatMask) == kFormatPal ? kPalPeriod : kNtscPeriod;
}

Clock::time_point g_next_retrace = vclock::now() + kPalPeriod;
bool g_in_interrupt = false;
uint64_t g_retraces = 0;

// When every guest thread waits, the guest runs an empty loop until the next interrupt. The host thread sleeps
// through it in short steps instead of using a whole core. A step is short enough for the audio DMA, and ends
// early when the graphics thread raises an interrupt. The last stretch before a retrace or an IPC event is still
// polled, because the timer may be late by about half a millisecond. Alarms (the decrementer) may be that late: the
// ones that are always running belong to the Bluetooth library, every 1, 2 and 10 ms, and drive its state machines.
#ifdef _WIN32
constexpr int64_t kIdleStepNs = 100000;
constexpr int64_t kIdleMarginNs = 700000;
constexpr int64_t kIdleAlarmMarginNs = 100000;
constexpr int64_t kIdleShortestNs = 0;

HANDLE idle_event() {
    static const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return event;
}

// A core that sleeps often runs at a low clock, and then a heavy scene no longer fits in its frame. So the wait is
// only for scenes with time to spare: it stops when the guest needs much of a frame, and returns after a calm second.
constexpr double kIdleBusyLimit = 0.55;
constexpr int kIdleCalmFrames = 60;
int g_calm_frames = 0;
int64_t g_frame_idle_ns = 0;

void judge_frame(int64_t period_ns, bool overrun) {
    double busy = 1.0 - static_cast<double>(g_frame_idle_ns) / static_cast<double>(period_ns);
    g_frame_idle_ns = 0;
    if (overrun || busy > kIdleBusyLimit) {
        g_calm_frames = 0;
    } else if (g_calm_frames < kIdleCalmFrames) {
        g_calm_frames++;
    }
}

void prefer_speed() {
    // Windows 11 slows down windows it thinks nobody is looking at, and makes their timers coarse.
    struct {
        ULONG version, control, state;
    } throttling{1, 1 | 4, 0};
    using SetInformation = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
    if (HMODULE kernel = GetModuleHandleW(L"kernel32.dll")) {
        if (auto set = reinterpret_cast<SetInformation>(reinterpret_cast<void*>(GetProcAddress(kernel, "SetProcessInformation")))) {
            constexpr int kProcessPowerThrottling = 4;
            if (!set(GetCurrentProcess(), kProcessPowerThrottling, &throttling, sizeof throttling)) {
                throttling.control = 1;
                set(GetCurrentProcess(), kProcessPowerThrottling, &throttling, sizeof throttling);
            }
        }
    }
}

void wait_while_idle(Clock::time_point now) {
    // WP_IDLE_WAIT: 0 = never, 1 = when there is time to spare (default), 2 = always.
    static const int mode = [] {
        const char* setting = std::getenv("WP_IDLE_WAIT");
        return setting ? std::atoi(setting) : 1;
    }();
    if (mode == 0) {
        return;
    }
    if (mode == 1 && g_calm_frames < kIdleCalmFrames) {
        // Keeps the clock up, but uses less power than the guest loop and leaves the core to its other hardware thread.
        const Clock::time_point until = std::min(now + std::chrono::microseconds(15), g_next_retrace);
        while (Clock::now() < until) {
            for (int i = 0; i < 16; i++) {
                __builtin_ia32_pause();
            }
        }
        return;
    }
    // Missing before Windows 10 1803. The normal timer is too coarse, so the guest loop spins there.
    static const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) {
        return;
    }
    int64_t left = std::chrono::duration_cast<std::chrono::nanoseconds>(g_next_retrace - now).count();
    const int64_t elapsed = vclock::elapsed_ns();
    if (uint64_t event = ipc::next_event_ticks(); event != UINT64_MAX) {
        left = std::min(left, time_base_to_ns(event) - elapsed);
    }
    left -= kIdleMarginNs;
    if (uint64_t alarm = decrementer_deadline_ticks(); alarm != UINT64_MAX) {
        left = std::min(left, time_base_to_ns(alarm) - elapsed - kIdleAlarmMarginNs);
    }
    int64_t step = std::min(left, kIdleStepNs);
    if (step < kIdleShortestNs) {
        return;
    }
    LARGE_INTEGER due;
    due.QuadPart = -(step / 100);
    if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        const HANDLE handles[2] = {idle_event(), timer};
        WaitForMultipleObjects(2, handles, FALSE, 20);
    }
}
#else
int64_t g_frame_idle_ns = 0;
void wait_while_idle(Clock::time_point) {}
void judge_frame(int64_t, bool) { g_frame_idle_ns = 0; }
void prefer_speed() {}
#endif

// An interrupt the guest has not been given yet. The clock must not jump over it: the game would lose the frame.
bool interrupt_waiting() {
    return gx::finish_waiting() || ipc::interrupt_pending() || dsp::pending_interrupt() != 0 || exi::pending_interrupt() != 0 || si::interrupt_pending();
}

void sleep_until(Clock::time_point due) {
#ifdef _WIN32
    static const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer) {
        const int64_t left = std::chrono::duration_cast<std::chrono::nanoseconds>(due - Clock::now()).count();
        if (left < 100) {
            return;
        }
        LARGE_INTEGER wait;
        wait.QuadPart = -(left / 100);
        if (SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, 100);
            return;
        }
    }
#endif
    std::this_thread::sleep_until(due);
}

// Keeps the deterministic mode at the speed of the console. A short delay is made up for. After a long one, such as a
// load or a pause of the network, the game goes on from there instead of running fast until it has caught up.
void pace_retrace(std::chrono::microseconds period) {
    static Clock::time_point due = Clock::now();
    due += period + netplay::slowdown();
    const Clock::time_point now = Clock::now();
    if (now > due + kForgivenDelay) {
        due = now;
        return;
    }
    sleep_until(due);
}

bool arm_video_interrupt() {
    bool armed = false;
    for (uint32_t address : kVideoInterruptRegisters) {
        uint16_t value = rd16(address);
        if (value & kVideoInterruptEnable) {
            wr16(address, value | kVideoInterruptFlag);
            armed = true;
        }
    }
    return armed;
}

void deliver_decrementer(Cpu& c) {
    decrementer_fired();
    static const bool log_interrupts = std::getenv("WP_LOG_IRQ") != nullptr;
    if (log_interrupts) {
        std::fprintf(stderr, "IRQ decrementer at tick %llu", static_cast<unsigned long long>(time_base()));
        std::fputc(10, stderr);
    }
    uint32_t handler = rd32(kExceptionTable + 4 * kDecrementerException);
    uint32_t context = rd32(kCurrentContext);
    if (handler == 0 || context == 0) {
        return;
    }
    Cpu interrupted = c;
#ifdef WP_TRACE
    size_t trace_depth = g_call_depth;
#endif
    std::jmp_buf point;
    c.r[3] = context;
    save_context(c, &point);
    enter_exception_context(context);
    if (setjmp(point) == 0) {
        c = interrupted;
        c.spr[26] = interrupted.lr;
        c.spr[27] = interrupted.msr;
        c.msr &= ~kMsrExternalInterrupt;
        c.r[3] = kDecrementerException;
        c.r[4] = context;
        g_in_interrupt = true;
        call(c, handler);
    }
    forget_saved_context(context, &point);
    c = interrupted;
#ifdef WP_TRACE
    g_call_depth = trace_depth;
#endif
    g_in_interrupt = false;
}

void deliver_external_interrupt(Cpu& c, uint32_t index) {
    uint32_t handler = rd32(kInterruptTable + 4 * index);
    if (handler == 0) {
        return;
    }
    Cpu saved = c;
    g_in_interrupt = true;
    c.msr &= ~kMsrExternalInterrupt;
    c.r[3] = index;
    c.r[4] = rd32(kCurrentContext);
    call(c, handler);
    c = saved;
    g_in_interrupt = false;
    c.r[3] = 0;
    call(c, symbol_address("OSSelectThread"));
    c = saved;
}

void deliver_video_interrupt(Cpu& c) {
    uint32_t handler = rd32(kInterruptTable + 4 * kVideoInterrupt);
    if (handler == 0 || !arm_video_interrupt()) {
        return;
    }
    Cpu saved = c;
    g_in_interrupt = true;
    c.msr &= ~kMsrExternalInterrupt;
    c.r[3] = kVideoInterrupt;
    c.r[4] = rd32(kCurrentContext);
    call(c, handler);
    c = saved;
    video::present();
    g_in_interrupt = false;
    c.r[3] = 0;
    call(c, symbol_address("OSSelectThread"));
    c = saved;
}

}

double idle_share() {
    static Clock::time_point previous = Clock::now();
    Clock::time_point now = Clock::now();
    double elapsed = std::chrono::duration<double, std::nano>(now - previous).count();
    previous = now;
    double idle = static_cast<double>(g_idle_nanoseconds.exchange(0));
    double graphics = static_cast<double>(g_graphics_wait_nanoseconds.exchange(0));
    g_graphics_wait_share = elapsed > 0.0 ? std::min(1.0, graphics / elapsed) : 0.0;
    return elapsed > 0.0 ? std::min(1.0, idle / elapsed) : -1.0;
}

double graphics_wait_share() {
    return g_graphics_wait_share;
}

void wake_idle_guest() {
#ifdef _WIN32
    SetEvent(idle_event());
#endif
}

void interrupt_left() {
    g_in_interrupt = false;
}

void poll_interrupts(Cpu& c) {
    static const bool prepared = [] {
        prefer_speed();
        return true;
    }();
    static_cast<void>(prepared);
    static const uint32_t interval = [] {
        const char* setting = std::getenv("WP_POLL_INTERVAL");
        uint32_t value = setting ? static_cast<uint32_t>(std::strtoul(setting, nullptr, 10)) : 0;
        return value ? value : 1u << 10;
    }();
    g_poll_counter = interval;
    if (vclock::deterministic()) {
        if (rd32(kCurrentThread) == 0) {
            int64_t target = vclock::ns_of(g_next_retrace);
            uint64_t event = std::min(ipc::next_event_ticks(), decrementer_deadline_ticks());
            if (event != UINT64_MAX) {
                target = std::min(target, std::max(time_base_to_ns(event), vclock::now_ns()));
            }
            if (!vclock::online()) {
                vclock::jump_to_ns(target);
            } else {
                // The empty loop of the game has nothing to count: with interrupts on, every turn of it is a step.
                if (!g_in_interrupt && (c.msr & kMsrExternalInterrupt)) {
                    g_poll_counter = 1;
                }
                gx::process();
                if (interrupt_waiting()) {
                    vclock::advance(kBusyStep);
                } else {
                    vclock::jump_to_ns(std::min(target, vclock::now_ns() + kOnlineIdleStepNs));
                }
            }
        } else {
            vclock::advance(kBusyStep);
        }
    }
    audio::update();
    dsp::update();
    log::watch_modules();
    ipc::update();
    if (g_in_interrupt || !(c.msr & kMsrExternalInterrupt)) {
        gx::process();
        return;
    }
    if (decrementer_due()) {
        deliver_decrementer(c);
    }
    if (ipc::interrupt_pending()) {
        deliver_external_interrupt(c, ipc::kInterrupt);
    }
    for (int delivered = 0; delivered < 3; delivered++) {
        uint32_t index = dsp::pending_interrupt();
        if (index == 0) {
            break;
        }
        deliver_external_interrupt(c, index);
    }
    if (gx::take_finish_interrupt()) {
        deliver_external_interrupt(c, kFinishInterrupt);
    }
    for (int delivered = 0; delivered < 3; delivered++) {
        uint32_t index = exi::pending_interrupt();
        if (index == 0) {
            break;
        }
        deliver_external_interrupt(c, index);
    }
    if (si::interrupt_pending()) {
        deliver_external_interrupt(c, kSerialInterrupt);
    }
    gx::process();
    Clock::time_point now = vclock::now();
    static Clock::time_point previous_poll = now;
    static bool previous_idle = false;
    bool idle = rd32(kCurrentThread) == 0;
    bool settled = idle && previous_idle;
    if (settled) {
        const int64_t waited = std::chrono::duration_cast<std::chrono::nanoseconds>(now - previous_poll).count();
        g_idle_nanoseconds += waited;
        if (gx::commands_pending()) {
            g_graphics_wait_nanoseconds += waited;
        }
        g_frame_idle_ns += waited;
    }
    previous_poll = now;
    previous_idle = idle;
    if (now < g_next_retrace) {
        if (settled && !vclock::deterministic()) {
            wait_while_idle(now);
        }
        return;
    }
    std::chrono::microseconds period = retrace_period();
    judge_frame(std::chrono::duration_cast<std::chrono::nanoseconds>(period).count(), !idle);
    g_next_retrace += period;
    if (g_next_retrace < now) {
        g_next_retrace = now + period;
    }
    if (vclock::deterministic()) {
        g_retraces++;
        if (!vclock::turbo()) {
            // Before the inputs are read, so that they are as recent as possible.
            pace_retrace(period);
        }
        frame_input::begin_frame(g_retraces);
    }
    si::poll();
    deliver_video_interrupt(c);
    if (vclock::deterministic()) {
        dsp::settle();
        determinism::retrace(g_retraces);
        netplay::frame_done(g_retraces);
    }
}

}

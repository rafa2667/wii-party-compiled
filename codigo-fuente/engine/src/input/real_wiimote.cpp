#include "wp/real_wiimote.h"

#include <SDL3/SDL.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bthdef.h>
#include <bluetoothapis.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "wp/input.h"
#include "wp/log.h"
#include "wp/netplay.h"
#include "wp/settings.h"
#include "wp/vclock.h"
#include "wp/wiimote.h"

namespace wp::real_wiimote {

namespace {

constexpr uint16_t kNintendo = 0x057e;
constexpr uint16_t kRemote = 0x0306;
constexpr uint16_t kRemotePlus = 0x0330;
constexpr uint32_t kSlots = 4;
constexpr size_t kLongestReport = 22;
constexpr size_t kQueueLimit = 256;
constexpr auto kSampleInterval = std::chrono::milliseconds(5);
constexpr uint8_t kHidDataInput = 0xA1;
constexpr uint8_t kStatusRequest = 0x15;
constexpr uint16_t kButtonMask = 0x9F1F;
constexpr uint8_t kReportRumble = 0x10;
constexpr uint8_t kRumbleBit = 0x01;
constexpr uint8_t kReportIrEnable = 0x13;
constexpr uint8_t kReportWriteMemory = 0x16;
constexpr uint32_t kCameraModeAddress = 0xB00033;
constexpr uint8_t kRegisterSpace = 0x04;
constexpr size_t kCalibrationSize = 42;
constexpr auto kSetupStep = std::chrono::milliseconds(25);
constexpr auto kSilence = std::chrono::milliseconds(1500);
constexpr auto kStale = std::chrono::milliseconds(300);  // a button must not stay down when the remote goes away

struct Remote {
    std::mutex mutex;
    SDL_hid_device* device = nullptr;
    std::string path;
    std::wstring serial;
    std::atomic<bool> present{false};
    std::atomic<bool> woke{false};
    std::deque<std::vector<uint8_t>> input;
    std::deque<std::vector<uint8_t>> output;
    bool camera_on = false;
    uint8_t camera_mode = 0;
    std::atomic<bool> rumbling{false};
    std::atomic<bool> has_input{false};
    // Only the game thread uses these.
    wiimote::CameraCalibration calibration;
    std::vector<uint8_t> last;
    uint16_t buttons = 0;
    input::Sample sample;
    std::chrono::steady_clock::time_point next_sample{};
    // In an online match (see direct) the thread that reads the remote uses these, and the mutex guards them.
    std::deque<std::vector<uint8_t>> setup;
    std::chrono::steady_clock::time_point next_step{};
    std::chrono::steady_clock::time_point last_data{};
    std::array<uint8_t, kCalibrationSize> memory{};
    uint32_t memory_read = 0;
    wiimote::CameraCalibration center;
    float zero[3] = {512.0f, 512.0f, 512.0f};
    float gravity[3] = {104.0f, 104.0f, 104.0f};
    float bar[2] = {180.0f, 0.0f};
    input::Sample state;
    bool ready = false;
    uint8_t shown_outputs = 0;
};

std::array<Remote, kSlots> g_remotes;
std::once_flag g_started;
std::atomic<bool> g_running{false};
std::atomic<bool> g_stopping{false};

// The game talks to the remote itself, and reads and writes its memory. In an online match the other computers would not
// see any of that, and the games would no longer be the same. There the remote is read here and is one more controller:
// its buttons, motion and pointer travel with those of the keyboard and mouse.
bool direct() {
    return !vclock::deterministic();
}

// Bit 0 is the rumble and bits 4 to 7 the lights, as in the reports.
std::atomic<uint8_t> g_outputs{0};

bool rumble_allowed() {
    static const settings::LiveFlag allowed("input.rumble", "WP_RUMBLE");
    return allowed();
}

size_t payload_size(uint8_t id) {
    switch (id) {
    case 0x20:
        return 6;
    case 0x22:
        return 4;
    case 0x30:
        return 2;
    case 0x31:
        return 5;
    case 0x32:
        return 10;
    case 0x33:
        return 17;
    case 0x21:
    case 0x34:
    case 0x35:
    case 0x36:
    case 0x37:
    case 0x3d:
    case 0x3e:
    case 0x3f:
        return 21;
    default:
        return 0;
    }
}

bool pressed(const uint8_t* report, size_t size) {
    if (size < 3 || report[0] == 0x3d) {
        return false;
    }
    uint16_t buttons = static_cast<uint16_t>((report[2] << 8) | report[1]);
    return (buttons & kButtonMask) != 0;
}

std::vector<uint8_t> write_register(uint8_t address, std::initializer_list<uint8_t> data) {
    std::array<uint8_t, kLongestReport> report{kReportWriteMemory, kRegisterSpace, 0xB0, 0x00, address, static_cast<uint8_t>(data.size())};
    std::copy(data.begin(), data.end(), report.begin() + 6);
    return {report.begin(), report.end()};
}

const std::vector<uint8_t> kDataMode = {0x12, 0x04, 0x33};

// What a game does when a remote connects: read its calibration, turn on the camera and ask for buttons, motion and camera.
void begin_setup(Remote& remote) {
    remote.memory_read = 0;
    remote.state = {};
    remote.ready = false;
    remote.setup = {
        {0x17, 0x00, 0x00, 0x00, 0x00, 0x00, static_cast<uint8_t>(kCalibrationSize)},
        {kReportIrEnable, 0x04},
        {0x1a, 0x04},
        write_register(0x30, {0x08}),
        write_register(0x00, {0x02, 0x00, 0x00, 0x71, 0x01, 0x00, 0xaa, 0x00, 0x64}),
        write_register(0x1a, {0x63, 0x03}),
        write_register(0x33, {0x03}),
        write_register(0x30, {0x08}),
        kDataMode,
    };
    remote.last_data = std::chrono::steady_clock::now() + kSetupStep * static_cast<int>(remote.setup.size());
}

void read_memory_reply(Remote& remote, const uint8_t* report) {
    const size_t address = static_cast<size_t>((report[4] << 8) | report[5]);
    const size_t count = static_cast<size_t>(report[3] >> 4) + 1;
    if ((report[3] & 0x0F) != 0 || address + count > kCalibrationSize) {
        return;
    }
    std::copy(report + 6, report + 6 + count, remote.memory.begin() + static_cast<std::ptrdiff_t>(address));
    remote.memory_read += static_cast<uint32_t>(count);
    if (remote.memory_read < kCalibrationSize) {
        return;
    }
    if (!wiimote::read_camera_calibration(remote.memory.data(), remote.center)) {
        wiimote::read_camera_calibration(remote.memory.data() + 11, remote.center);
    }
    for (size_t block : {22, 32}) {
        const uint8_t* data = remote.memory.data() + block;
        uint8_t sum = 0x55;
        for (int i = 0; i < 9; i++) {
            sum = static_cast<uint8_t>(sum + data[i]);
        }
        bool good = sum == data[9];
        float zero[3];
        float gravity[3];
        for (int i = 0; i < 3; i++) {
            const int shift = 4 - 2 * i;
            zero[i] = static_cast<float>((data[i] << 2) | ((data[3] >> shift) & 3));
            gravity[i] = static_cast<float>((data[4 + i] << 2) | ((data[7] >> shift) & 3)) - zero[i];
            good = good && gravity[i] > 40.0f && gravity[i] < 250.0f;
        }
        if (good) {
            std::copy(zero, zero + 3, remote.zero);
            std::copy(gravity, gravity + 3, remote.gravity);
            break;
        }
    }
}

// The remote sees the two ends of the sensor bar. The pointer is where the middle of both is once the turn of the hand
// is undone, as the game does.
void read_camera(Remote& remote, const uint8_t* data) {
    float x[2];
    float y[2];
    int seen = 0;
    for (int i = 0; i < 4 && seen < 2; i++) {
        const uint8_t* object = data + i * 3;
        if (object[0] == 0xFF && object[1] == 0xFF && object[2] == 0xFF) {
            continue;
        }
        x[seen] = static_cast<float>(object[0] | ((object[2] & 0x30) << 4));
        y[seen] = static_cast<float>(object[1] | ((object[2] & 0xC0) << 2));
        seen++;
    }
    input::Sample& state = remote.state;
    if (seen == 0) {
        state.pointer_valid = false;
        return;
    }
    const float center_x = 512.0f + remote.center.x;
    const float center_y = 384.0f + remote.center.y;
    float middle_x;
    float middle_y;
    if (seen == 2) {
        remote.bar[0] = x[1] - x[0];
        remote.bar[1] = y[1] - y[0];
        if (remote.bar[0] < 0.0f) {
            remote.bar[0] = -remote.bar[0];
            remote.bar[1] = -remote.bar[1];
        }
        middle_x = (x[0] + x[1]) / 2.0f;
        middle_y = (y[0] + y[1]) / 2.0f;
    } else {
        // The other end is out of sight, on the side of the nearest edge.
        const float side = x[0] < center_x ? -0.5f : 0.5f;
        middle_x = x[0] + side * remote.bar[0];
        middle_y = y[0] + side * remote.bar[1];
    }
    const float length = std::max(1.0f, std::hypot(remote.bar[0], remote.bar[1]));
    const float cosine = remote.bar[0] / length;
    const float sine = remote.bar[1] / length;
    const float dx = middle_x - center_x;
    const float dy = middle_y - center_y;
    wiimote::pointer_from_camera(dx * cosine + dy * sine, dy * cosine - dx * sine, state.pointer_x, state.pointer_y);
    state.pointer_valid = true;
}

// report[0] is its number.
void read_as_controller(Remote& remote, const uint8_t* report) {
    std::lock_guard<std::mutex> lock(remote.mutex);
    const uint8_t id = report[0];
    if (id != 0x3d) {
        remote.state.buttons = static_cast<uint32_t>((report[2] << 8) | report[1]) & kButtonMask;
    }
    if (id == 0x20) {
        // After this one the remote says nothing until it is asked again.
        remote.setup.push_back(kDataMode);
    } else if (id == 0x21) {
        read_memory_reply(remote, report);
    } else if (id == 0x33) {
        const int raw[3] = {(report[3] << 2) | ((report[1] >> 5) & 3), (report[4] << 2) | ((report[2] >> 4) & 2), (report[5] << 2) | ((report[2] >> 5) & 2)};
        for (int i = 0; i < 3; i++) {
            remote.state.accel[i] = (static_cast<float>(raw[i]) - remote.zero[i]) / remote.gravity[i];
        }
        remote.state.motion_valid = true;
        read_camera(remote, report + 6);
        remote.last_data = std::chrono::steady_clock::now();
        if (!remote.ready) {
            remote.ready = true;
            log::write("wiimote", "real remote in use for the online match, camera off by %.1f, %.1f", remote.center.x, remote.center.y);
        }
    }
}

// Sends the next step of the setup and the changes of rumble and lights.
void drive_controller(Remote& remote) {
    std::lock_guard<std::mutex> lock(remote.mutex);
    const auto now = std::chrono::steady_clock::now();
    if (now > remote.last_data + kSilence) {
        begin_setup(remote);
    }
    uint8_t outputs = g_outputs;
    if (!rumble_allowed()) {
        outputs = static_cast<uint8_t>(outputs & ~kRumbleBit);
    }
    if (outputs != remote.shown_outputs) {
        remote.shown_outputs = outputs;
        remote.output.push_back({0x11, outputs});
    }
    if (!remote.setup.empty() && now >= remote.next_step) {
        remote.next_step = now + kSetupStep;
        std::vector<uint8_t> report = std::move(remote.setup.front());
        remote.setup.pop_front();
        report[1] = static_cast<uint8_t>(report[1] | (outputs & kRumbleBit));
        remote.output.push_back(std::move(report));
    }
}

void clear_controller(Remote& remote) {
    remote.setup.clear();
    remote.next_step = {};
    remote.last_data = {};
    remote.center = {};
    remote.state = {};
    remote.ready = false;
    remote.shown_outputs = 0;
}

void close_remote(uint32_t slot) {
    Remote& remote = g_remotes[slot];
    std::lock_guard<std::mutex> lock(remote.mutex);
    if (remote.device) {
        SDL_hid_close(remote.device);
    }
    std::fprintf(stderr, "real wiimote %u disconnected\n", slot + 1);
    remote.device = nullptr;
    remote.path.clear();
    remote.input.clear();
    remote.output.clear();
    clear_controller(remote);
    remote.woke = false;
    remote.present = false;
}

void open_new(std::set<std::string>& refused) {
    SDL_hid_device_info* list = SDL_hid_enumerate(kNintendo, 0);
    for (SDL_hid_device_info* info = list; info; info = info->next) {
        if ((info->product_id != kRemote && info->product_id != kRemotePlus) || !info->path) {
            continue;
        }
        std::string path = info->path;
        bool known = false;
        uint32_t free_slot = kSlots;
        for (uint32_t i = 0; i < kSlots; i++) {
            if (g_remotes[i].present && g_remotes[i].path == path) {
                known = true;
            }
            if (!g_remotes[i].present && free_slot == kSlots) {
                free_slot = i;
            }
        }
        if (known || free_slot == kSlots) {
            continue;
        }
        SDL_hid_device* device = SDL_hid_open_path(info->path);
        if (!device) {
            continue;
        }
        const uint8_t probe[] = {kStatusRequest, 0x00};
        if (SDL_hid_write(device, probe, sizeof(probe)) < 0) {
            SDL_hid_close(device);
            if (refused.insert(path).second) {
                std::fprintf(stderr, "real wiimote at %s is paired but not connected\n", path.c_str());
            }
            continue;
        }
        // A remote left on by an earlier session never stops sending, so the wait for silence has an end.
        uint8_t buffer[kLongestReport];
        auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
        while (SDL_hid_read_timeout(device, buffer, sizeof(buffer), 50) > 0 && std::chrono::steady_clock::now() < limit) {
        }
        refused.erase(path);
        Remote& remote = g_remotes[free_slot];
        std::lock_guard<std::mutex> lock(remote.mutex);
        remote.device = device;
        remote.path = path;
        remote.serial = info->serial_number ? info->serial_number : L"";
        remote.rumbling = false;
        remote.input.clear();
        remote.output.clear();
        clear_controller(remote);
        remote.woke = true;
        remote.present = true;
        std::fprintf(stderr, "real wiimote %u connected (%04x)\n", free_slot + 1, info->product_id);
    }
    SDL_hid_free_enumeration(list);
}

bool service(uint32_t slot) {
    Remote& remote = g_remotes[slot];
    if (!remote.present) {
        return false;
    }
    if (!direct()) {
        drive_controller(remote);
    }
    std::deque<std::vector<uint8_t>> pending;
    SDL_hid_device* device;
    {
        std::lock_guard<std::mutex> lock(remote.mutex);
        pending.swap(remote.output);
        device = remote.device;
    }
    for (const std::vector<uint8_t>& report : pending) {
        if (SDL_hid_write(device, report.data(), report.size()) < 0) {
            close_remote(slot);
            return false;
        }
    }
    bool busy = !pending.empty();
    uint8_t buffer[kLongestReport];
    while (true) {
        int count = SDL_hid_read_timeout(device, buffer, sizeof(buffer), 0);
        if (count < 0) {
            close_remote(slot);
            return false;
        }
        if (count == 0) {
            break;
        }
        busy = true;
        size_t size = payload_size(buffer[0]);
        if (size == 0 || static_cast<size_t>(count) < size + 1) {
            continue;
        }
        if (!direct()) {
            read_as_controller(remote, buffer);
            continue;
        }
        std::vector<uint8_t> frame;
        frame.reserve(size + 2);
        frame.push_back(kHidDataInput);
        frame.insert(frame.end(), buffer, buffer + size + 1);
        if (pressed(buffer, size + 1)) {
            remote.woke = true;
        }
        std::lock_guard<std::mutex> lock(remote.mutex);
        remote.input.push_back(std::move(frame));
        remote.has_input = true;
        if (remote.input.size() > kQueueLimit) {
            remote.input.pop_front();
        }
    }
    return busy;
}

bool has_buttons(uint8_t id) {
    return (id >= 0x20 && id <= 0x22) || (id >= 0x30 && id <= 0x37);
}

// The game reads the calibration, at the start of the remote's memory, when the remote connects.
void note_calibration(const std::vector<uint8_t>& frame, wiimote::CameraCalibration& calibration) {
    constexpr size_t kData = 7;
    if (frame[1] != 0x21 || frame.size() < kData + 16 || frame[4] != 0xF0 || frame[5] != 0 || frame[6] != 0) {
        return;
    }
    if (wiimote::read_camera_calibration(frame.data() + kData, calibration)) {
        log::write("wiimote", "camera of the real remote off by %.1f, %.1f", calibration.x, calibration.y);
    }
}

void aim_with_mouse(std::vector<uint8_t>& frame, uint8_t mode, const input::Sample& sample, const wiimote::CameraCalibration& calibration) {
    size_t offset = 0;
    size_t size = 0;
    switch (frame[1]) {
    case 0x33:
        offset = 7;
        size = 12;
        break;
    case 0x36:
        offset = 4;
        size = 10;
        break;
    case 0x37:
        offset = 7;
        size = 10;
        break;
    default:
        return;
    }
    if (frame.size() < offset + size) {
        return;
    }
    for (size_t i = 0; i < size; i++) {
        if (frame[offset + i] != 0xFF) {
            return;
        }
    }
    uint8_t objects[36];
    wiimote::camera_objects(mode, sample, objects, calibration);
    std::copy(objects, objects + size, frame.begin() + static_cast<long>(offset));
}

// WP_TEST_REAL_WIIMOTE=1, for tests without a remote: moves, points and presses A, and goes away for 3 of every 12 seconds.
void imitate_remote() {
    Remote& remote = g_remotes[0];
    const auto origin = std::chrono::steady_clock::now();
    while (!g_stopping) {
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - origin).count();
        const bool here = std::fmod(t, 12.0) < 9.0;
        if (here) {
            uint8_t report[18] = {0x33, 0, static_cast<uint8_t>(std::fmod(t, 3.0) < 0.1 ? 0x08 : 0)};
            const double turn = std::sin(t * 2.0) * 0.5;
            const double accel[3] = {std::sin(turn), 0.0, std::cos(turn)};
            for (int i = 0; i < 3; i++) {
                report[3 + i] = static_cast<uint8_t>(128.0 + 26.0 * accel[i]);
            }
            std::fill(report + 6, report + 18, static_cast<uint8_t>(0xFF));
            for (int i = 0; i < 2; i++) {
                const double side = i == 0 ? -90.0 : 90.0;
                const int x = static_cast<int>(512.0 + 100.0 * std::cos(t) + side * std::cos(turn));
                const int y = static_cast<int>(486.0 + 60.0 * std::sin(t) + side * std::sin(turn));
                report[6 + 3 * i] = static_cast<uint8_t>(x);
                report[7 + 3 * i] = static_cast<uint8_t>(y);
                report[8 + 3 * i] = static_cast<uint8_t>(((y >> 8) << 6) | ((x >> 8) << 4) | 3);
            }
            read_as_controller(remote, report);
        }
        remote.present = here;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    g_running = false;
}

void run() {
    if (!direct() && std::getenv("WP_TEST_REAL_WIIMOTE")) {
        imitate_remote();
        return;
    }
    std::set<std::string> refused;
    auto next_scan = std::chrono::steady_clock::now();
    Uint32 changes = 0;
    while (!g_stopping) {
        auto now = std::chrono::steady_clock::now();
        Uint32 count = SDL_hid_device_change_count();
        if (now >= next_scan || count != changes) {
            changes = count;
            open_new(refused);
            next_scan = now + std::chrono::seconds(2);
        }
        bool busy = false;
        bool connected = false;
        for (uint32_t i = 0; i < kSlots; i++) {
            busy = service(i) || busy;
            connected = connected || g_remotes[i].present;
        }
        if (!busy) {
            // Without a remote there is nothing to read, only new devices to notice.
            std::this_thread::sleep_for(std::chrono::milliseconds(connected ? 1 : 50));
        }
    }
    g_running = false;
}

#ifdef _WIN32

// A remote turns itself off when the computer closes the Bluetooth link. The library is loaded only here, for computers without Bluetooth.
void close_links(const std::vector<std::wstring>& serials) {
    constexpr DWORD kDisconnectDevice = 0x41000C;
    HMODULE library = LoadLibraryExA("bthprops.cpl", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) {
        return;
    }
    auto find_first = reinterpret_cast<decltype(&BluetoothFindFirstRadio)>(reinterpret_cast<void*>(GetProcAddress(library, "BluetoothFindFirstRadio")));
    auto find_next = reinterpret_cast<decltype(&BluetoothFindNextRadio)>(reinterpret_cast<void*>(GetProcAddress(library, "BluetoothFindNextRadio")));
    auto find_close = reinterpret_cast<decltype(&BluetoothFindRadioClose)>(reinterpret_cast<void*>(GetProcAddress(library, "BluetoothFindRadioClose")));
    if (!find_first || !find_next || !find_close) {
        return;
    }
    BLUETOOTH_FIND_RADIO_PARAMS parameters{};
    parameters.dwSize = sizeof(parameters);
    HANDLE radio = nullptr;
    HBLUETOOTH_RADIO_FIND radios = find_first(&parameters, &radio);
    if (!radios) {
        return;
    }
    do {
        for (const std::wstring& serial : serials) {
            wchar_t* end = nullptr;
            ULONGLONG address = std::wcstoull(serial.c_str(), &end, 16);
            DWORD size = 0;
            bool done = serial.size() == 12 && *end == 0 && DeviceIoControl(radio, kDisconnectDevice, &address, sizeof(address), nullptr, 0, &size, nullptr);
            log::write("wiimote", done ? "real remote turned off" : "real remote not turned off (error %lu)", GetLastError());
        }
        CloseHandle(radio);
    } while (find_next(radios, &radio));
    find_close(radios);
}

#endif

}

void start() {
    std::call_once(g_started, [] {
        // A recorded session must not depend on the remotes that are on.
        if (!direct() && !netplay::configured()) {
            return;
        }
        if (!settings::flag("input.real_wiimotes", "WP_REAL_WIIMOTES") || SDL_hid_init() != 0) {
            return;
        }
        g_running = true;
        std::thread(run).detach();
    });
}

bool present(uint32_t slot) {
    return direct() && slot < kSlots && g_remotes[slot].present;
}

bool take_wake(uint32_t slot) {
    return slot < kSlots && g_remotes[slot].woke.exchange(false);
}

void reset(uint32_t slot) {
    if (slot >= kSlots || !direct()) {
        return;
    }
    Remote& remote = g_remotes[slot];
    std::lock_guard<std::mutex> lock(remote.mutex);
    remote.input.clear();
    remote.calibration = {};
    remote.last.clear();
    remote.buttons = 0;
}

void output_report(uint32_t slot, const uint8_t* data, uint32_t size) {
    if (slot >= kSlots || size == 0) {
        return;
    }
    Remote& remote = g_remotes[slot];
    std::lock_guard<std::mutex> lock(remote.mutex);
    if (!remote.present) {
        return;
    }
    if (data[0] == kReportIrEnable && size >= 2) {
        remote.camera_on = (data[1] & 0x04) != 0;
    } else if (data[0] == kReportWriteMemory && size >= 7 && (data[1] & kRegisterSpace)) {
        uint32_t address = static_cast<uint32_t>((data[2] << 16) | (data[3] << 8) | data[4]);
        uint8_t length = data[5];
        if (address <= kCameraModeAddress && kCameraModeAddress < address + length && 6 + (kCameraModeAddress - address) < size) {
            remote.camera_mode = data[6 + (kCameraModeAddress - address)];
        }
    }
    std::vector<uint8_t> report(data, data + size);
    if (size >= 2) {
        // Every report to the remote carries the vibration in this bit.
        if (!rumble_allowed()) {
            report[1] = static_cast<uint8_t>(report[1] & ~kRumbleBit);
        }
        remote.rumbling = (report[1] & kRumbleBit) != 0;
    }
    remote.output.push_back(std::move(report));
}

void update(uint32_t slot, const Sender& send) {
    if (slot >= kSlots) {
        return;
    }
    static const settings::LiveFlag mouse_pointer("input.real_wiimote_mouse", "WP_REAL_WIIMOTE_MOUSE");
    bool mouse = slot == 0 && mouse_pointer();
    Remote& remote = g_remotes[slot];
    // The game calls this thousands of times a second and reading the keyboard and mouse is slow.
    auto now = std::chrono::steady_clock::now();
    if (!mouse) {
        remote.sample = {};
    } else if (now >= remote.next_sample) {
        remote.next_sample = now + kSampleInterval;
        remote.sample = input::sample(0);
    }
    const input::Sample& sample = remote.sample;
    uint16_t buttons = static_cast<uint16_t>(sample.buttons & kButtonMask);
    if (!remote.has_input && !remote.rumbling && (buttons == remote.buttons || remote.last.empty())) {
        return;
    }
    std::deque<std::vector<uint8_t>> reports;
    bool camera_on;
    uint8_t camera_mode;
    {
        std::lock_guard<std::mutex> lock(remote.mutex);
        reports.swap(remote.input);
        remote.has_input = false;
        camera_on = remote.camera_on;
        camera_mode = remote.camera_mode;
        if (remote.rumbling && !rumble_allowed()) {
            remote.rumbling = false;
            remote.output.push_back({kReportRumble, 0x00});
        }
    }
    if (reports.empty() && buttons != remote.buttons && !remote.last.empty()) {
        // A remote lying still may send nothing, and a click must not wait for it.
        reports.push_back(remote.last);
    }
    for (std::vector<uint8_t>& report : reports) {
        note_calibration(report, remote.calibration);
        if (report[1] >= 0x30 && report[1] <= 0x37) {
            remote.last = report;
            remote.buttons = buttons;
        }
        if (mouse && camera_on) {
            aim_with_mouse(report, camera_mode, sample, remote.calibration);
        }
        if (has_buttons(report[1])) {
            report[2] = static_cast<uint8_t>(report[2] | (buttons & 0xFF));
            report[3] = static_cast<uint8_t>(report[3] | (buttons >> 8));
        }
        send(report);
    }
}

void add_to_sample(input::Sample& sample) {
    if (direct()) {
        return;
    }
    static const settings::LiveFlag mouse_pointer("input.real_wiimote_mouse", "WP_REAL_WIIMOTE_MOUSE");
    for (Remote& remote : g_remotes) {
        if (!remote.present) {
            continue;
        }
        std::lock_guard<std::mutex> lock(remote.mutex);
        if (!remote.ready || std::chrono::steady_clock::now() > remote.last_data + kStale) {
            continue;
        }
        sample.buttons |= remote.state.buttons;
        sample.motion_valid = true;
        std::copy(remote.state.accel, remote.state.accel + 3, sample.accel);
        if (remote.state.pointer_valid) {
            sample.pointer_valid = true;
            sample.pointer_x = remote.state.pointer_x;
            sample.pointer_y = remote.state.pointer_y;
        } else if (!mouse_pointer()) {
            sample.pointer_valid = false;
        }
        return;
    }
}

void set_outputs(bool rumble, uint8_t leds) {
    g_outputs = static_cast<uint8_t>((leds << 4) | (rumble ? kRumbleBit : 0));
}

void turn_off() {
    g_stopping = true;
    auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (g_running && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#ifdef _WIN32
    std::vector<std::wstring> serials;
    for (Remote& remote : g_remotes) {
        if (remote.present) {
            serials.push_back(remote.serial);
        }
    }
    if (serials.empty() || g_running) {
        return;
    }
    // Leaving the game must not depend on the Bluetooth driver.
    static std::atomic<bool> done{false};
    std::thread([serials] {
        close_links(serials);
        done = true;
    }).detach();
    limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
#endif
}

}

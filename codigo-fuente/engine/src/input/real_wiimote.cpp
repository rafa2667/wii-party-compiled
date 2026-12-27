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
#include <cstdio>
#include <cwchar>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "wp/input.h"
#include "wp/log.h"
#include "wp/settings.h"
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
};

std::array<Remote, kSlots> g_remotes;
std::once_flag g_started;
std::atomic<bool> g_running{false};
std::atomic<bool> g_stopping{false};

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
    uint16_t buttons = static_cast<uint16_t>((report[1] << 8) | report[2]);
    return (buttons & kButtonMask) != 0;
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

void run() {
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
        if (!settings::flag("input.real_wiimotes", "WP_REAL_WIIMOTES") || SDL_hid_init() != 0) {
            return;
        }
        g_running = true;
        std::thread(run).detach();
    });
}

bool present(uint32_t slot) {
    return slot < kSlots && g_remotes[slot].present;
}

bool take_wake(uint32_t slot) {
    return slot < kSlots && g_remotes[slot].woke.exchange(false);
}

void reset(uint32_t slot) {
    if (slot >= kSlots) {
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

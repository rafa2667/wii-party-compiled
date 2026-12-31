#include "vpn.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <vector>

#include "lan_lobby.h"
#include "sha256.h"
#include "subprocess.h"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace vpn {

namespace {

// From the server of its makers. The hash is that of the entry Famatech.RadminVPN of the Windows package catalogue.
constexpr const char* kInstallerUrl = "https://download.radmin-vpn.com/download/files/Radmin_VPN_2.1.4952.2.exe";
constexpr const char* kInstallerHash = "717a87141fd703bb58bb730d3282e31055bf4ea9c319177ade9b793974a7d5a4";

#ifdef _WIN32

std::filesystem::path program() {
    const std::string folder = environment_value("ProgramFiles(x86)");
    return path_from(folder.empty() ? "C:\\Program Files (x86)" : folder) / "Radmin VPN" / "RvRvpnGui.exe";
}

struct Settings {
    bool on = true;
    bool in_network = true;
};

// What cannot be read is taken as right: the player can still use the room.
Settings read_settings() {
    Settings settings;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Famatech\\RadminVPN\\1.0", 0, KEY_READ | KEY_WOW64_32KEY, &key) != ERROR_SUCCESS) {
        return settings;
    }
    DWORD value = 0;
    DWORD size = sizeof value;
    if (RegQueryValueExW(key, L"PowerOn", nullptr, nullptr, reinterpret_cast<BYTE*>(&value), &size) == ERROR_SUCCESS) {
        settings.on = value != 0;
    }
    HKEY networks = nullptr;
    const LSTATUS opened = RegOpenKeyExW(key, L"Networks", 0, KEY_READ | KEY_WOW64_32KEY, &networks);
    if (opened == ERROR_SUCCESS) {
        DWORD count = 0;
        if (RegQueryInfoKeyW(networks, nullptr, nullptr, nullptr, &count, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            settings.in_network = count > 0;
        }
        RegCloseKey(networks);
    } else if (opened == ERROR_FILE_NOT_FOUND) {
        settings.in_network = false;
    }
    RegCloseKey(key);
    return settings;
}

#endif

bool starts_with(const std::string& text, const char* start) {
    return text.rfind(start, 0) == 0;
}

}

bool is_radmin(const std::string& ip) {
    return starts_with(ip, "26.");
}

bool is_vpn(const std::string& ip) {
    unsigned first = 0;
    unsigned second = 0;
    std::sscanf(ip.c_str(), "%u.%u", &first, &second);
    return first == 26 || first == 25 || (first == 100 && second >= 64 && second <= 127);
}

State state() {
    // WP_TEST_VPN: for tests, missing, off, network or ready.
    if (const char* test = std::getenv("WP_TEST_VPN")) {
        const std::string wanted = test;
        return wanted == "missing" ? State::Missing : wanted == "off" ? State::Off : wanted == "network" ? State::NoNetwork : State::Ready;
    }
#ifdef _WIN32
    const std::vector<std::string> addresses = lan_lobby::local_addresses();
    if (std::any_of(addresses.begin(), addresses.end(), [](const std::string& ip) { return is_vpn(ip) && !is_radmin(ip); })) {
        return State::Ready;
    }
    std::error_code error;
    if (!std::filesystem::exists(program(), error)) {
        return State::Missing;
    }
    const Settings settings = read_settings();
    if (!settings.on || std::none_of(addresses.begin(), addresses.end(), is_radmin)) {
        return State::Off;
    }
    return settings.in_network ? State::Ready : State::NoNetwork;
#else
    return State::Ready;
#endif
}

bool open() {
#ifdef _WIN32
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", program().c_str(), L"/show", nullptr, SW_SHOWNORMAL)) > 32;
#else
    return false;
#endif
}

Network new_network() {
    // Without the characters that are easy to mistake for others.
    constexpr char kLetters[] = "abcdefghjkmnpqrstuvwxyz23456789";
    std::random_device random;
    std::uniform_int_distribution<size_t> pick(0, sizeof kLetters - 2);
    auto text = [&](size_t length) {
        std::string result;
        for (size_t i = 0; i < length; i++) {
            result += kLetters[pick(random)];
        }
        return result;
    };
    return {"WiiParty-" + text(8), text(12)};
}

Installer::~Installer() {
    cancelled_ = true;
    if (thread_.joinable()) {
        thread_.join();
    }
}

Progress Installer::progress() const {
    return progress_;
}

bool Installer::running() const {
    return progress_ == Progress::Downloading || progress_ == Progress::Installing;
}

void Installer::start(std::function<void()> wake) {
    if (running()) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    wake_ = std::move(wake);
    progress_ = Progress::Downloading;
    thread_ = std::thread([this] {
        run();
        wake_();
    });
}

void Installer::run() {
#ifdef _WIN32
    std::error_code error;
    const std::filesystem::path folder = std::filesystem::temp_directory_path(error) / ("wii-party-compiled-" + std::to_string(GetCurrentProcessId()));
    std::filesystem::create_directories(folder, error);
    const std::filesystem::path file = folder / "Radmin_VPN.exe";
    const std::string curl = utf8_of(path_from(environment_value("SystemRoot")) / "System32" / "curl.exe");
    Progress result = Progress::Failed;
    {
        Process download;
        std::string message;
        if (download.start(curl, {"-L", "--fail", "--silent", "--show-error", "--connect-timeout", "20", "--speed-limit", "10000", "--speed-time", "30", "--retry", "2", "-o",
                                  utf8_of(file), kInstallerUrl},
                           folder, false, message)) {
            std::thread watch([&, this] {
                while (!cancelled_ && progress_ == Progress::Downloading) {
                    Sleep(100);
                }
                if (cancelled_) {
                    download.kill();
                }
            });
            char buffer[512];
            while (download.read(buffer, sizeof buffer) > 0) {
            }
            const bool downloaded = download.wait() == 0;
            progress_ = Progress::Installing;
            watch.join();
            // Kept open without letting others write, so that what is checked is what gets installed.
            HANDLE guard = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (downloaded && !cancelled_ && guard != INVALID_HANDLE_VALUE && sha256_of(file) == kInstallerHash) {
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                SHELLEXECUTEINFOW run{};
                run.cbSize = sizeof run;
                run.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
                run.lpVerb = L"runas";
                run.lpFile = file.c_str();
                run.lpParameters = L"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART";
                run.nShow = SW_SHOWNORMAL;
                if (ShellExecuteExW(&run) && run.hProcess) {
                    while (!cancelled_ && WaitForSingleObject(run.hProcess, 200) == WAIT_TIMEOUT) {
                    }
                    DWORD code = 1;
                    GetExitCodeProcess(run.hProcess, &code);
                    CloseHandle(run.hProcess);
                    result = code == 0 ? Progress::Idle : Progress::Failed;
                } else if (GetLastError() == ERROR_CANCELLED) {
                    result = Progress::Cancelled;
                }
                CoUninitialize();
            }
            if (guard != INVALID_HANDLE_VALUE) {
                CloseHandle(guard);
            }
        }
    }
    std::filesystem::remove(file, error);
    std::filesystem::remove(folder, error);
    progress_ = result;
#else
    progress_ = Progress::Failed;
#endif
}

}

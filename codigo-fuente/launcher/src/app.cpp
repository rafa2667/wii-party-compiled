#include "app.h"
#include "titlebar.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <memory>

#include "embedded.h"
#include "keys.h"
#include "layout.h"
#include "party.h"
#include "payload.h"
#include "prefs.h"
#include "disc_id.h"
#include "sha256.h"
#include "shortcut.h"
#include "uninstall_tool.h"
#include "wp/screenshot.h"
#include "subprocess.h"
#include "texts.h"
#include "wiimote_pairing.h"
#include "wp/discord_presence.h"
#include "wp/keymap.h"
#include "wp/options.h"
#include "wp/padmap.h"
#include "wp/settings.h"
#include "wp/ui_text.h"

#ifdef _WIN32
#include <dwmapi.h>
#include <windows.h>
#include <shellapi.h>
#endif

using ui::Font;
using ui::Kind;
using ui::px;

namespace {

struct Background {
    std::mutex mutex;
    Release release;
    Release current;
    bool found = false;
    std::atomic<bool> estimating{false};
    std::atomic<int> minutes{0};
    std::atomic<bool> full{false};
};

const char* region_name(const std::string& id) {
    const Texts& t = texts();
    char region = id.size() >= 4 ? id[3] : 'P';
    return region == 'E' ? t.region_usa : region == 'J' ? t.region_japan : region == 'K' ? t.region_korea : t.region_pal;
}

std::string read_disc_id(const std::filesystem::path& extracted) {
    std::ifstream file(extracted / "sys" / "boot.bin", std::ios::binary);
    char id[6] = {};
    file.read(id, sizeof(id));
    std::string text(id, sizeof(id));
    return file && valid_disc_id(text) ? text : std::string();
}

std::set<std::string> supported_dol_hashes(const std::filesystem::path& root) {
    std::set<std::string> hashes;
    std::ifstream file(root / "games" / kGame / "game.toml", std::ios::binary);
    const std::string prefix = "[versions.";
    for (std::string line; std::getline(file, line);) {
        if (line.compare(0, prefix.size(), prefix) == 0 && line.size() >= prefix.size() + 64) {
            hashes.insert(line.substr(prefix.size(), 64));
        }
    }
    return hashes;
}

std::string tail_of(const std::filesystem::path& path, size_t lines) {
    std::ifstream file(path, std::ios::binary);
    std::vector<std::string> kept;
    for (std::string line; std::getline(file, line);) {
        kept.push_back(line);
        if (kept.size() > lines) {
            kept.erase(kept.begin());
        }
    }
    std::string text;
    for (const std::string& line : kept) {
        text += line + "\n";
    }
    return text.empty() ? "(none)\n" : text;
}

std::string first_errors_of(const std::filesystem::path& path) {
    constexpr size_t kRegions = 3;
    constexpr size_t kRegionLines = 25;
    constexpr const char* kMarks[] = {"failed:", "error", "fatal", "undefined reference", "killed", "no space left", "cannot", "could not", "unable to", "terminated"};
    std::ifstream file(path, std::ios::binary);
    std::vector<std::string> lines;
    for (std::string line; std::getline(file, line);) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    auto marked = [&](const std::string& line) {
        std::string low = line;
        for (char& letter : low) {
            if (letter >= 'A' && letter <= 'Z') {
                letter = static_cast<char>(letter - 'A' + 'a');
            }
        }
        for (const char* mark : kMarks) {
            if (low.find(mark) != std::string::npos) {
                return true;
            }
        }
        return false;
    };
    std::string text;
    size_t regions = 0;
    for (size_t i = 0; i < lines.size() && regions < kRegions;) {
        if (!marked(lines[i])) {
            i++;
            continue;
        }
        size_t end = std::min(lines.size(), i + kRegionLines);
        for (size_t j = i; j < end; j++) {
            text += lines[j] + "\n";
        }
        text += "...\n";
        regions++;
        i = end;
    }
    return text.empty() ? "(none)\n" : text;
}

std::string lowered(std::string text) {
    for (char& letter : text) {
        if (letter >= 'A' && letter <= 'Z') {
            letter = static_cast<char>(letter - 'A' + 'a');
        }
    }
    return text;
}

bool is_word_character(char letter) {
    return (letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z') || (letter >= '0' && letter <= '9') || letter == '_' ||
           static_cast<unsigned char>(letter) >= 0x80;
}

int replace_all_ignoring_case(std::string& text, const std::string& what, const std::string& with, bool whole_word = false) {
    if (what.empty()) {
        return 0;
    }
    int count = 0;
    std::string haystack = lowered(text);
    std::string needle = lowered(what);
    std::string result;
    size_t position = 0;
    for (size_t found = haystack.find(needle); found != std::string::npos; found = haystack.find(needle, position)) {
        size_t end = found + needle.size();
        bool inside_word = whole_word && ((found > 0 && is_word_character(text[found - 1])) || (end < text.size() && is_word_character(text[end])));
        if (inside_word) {
            result.append(text, position, end - position);
            position = end;
            continue;
        }
        result.append(text, position, found - position);
        result += with;
        position = end;
        count++;
    }
    result.append(text, position, std::string::npos);
    text = result;
    return count;
}

struct Redaction {
    int install = 0;
    int profile = 0;
    int user_name = 0;
    int short_form = 0;
};

#ifdef _WIN32
std::string short_form_of(const std::string& utf8_path) {
    int wide_size = MultiByteToWideChar(CP_UTF8, 0, utf8_path.c_str(), -1, nullptr, 0);
    if (wide_size <= 1) {
        return "";
    }
    std::wstring wide(static_cast<size_t>(wide_size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8_path.c_str(), -1, wide.data(), wide_size);
    wchar_t buffer[MAX_PATH * 2];
    DWORD length = GetShortPathNameW(wide.c_str(), buffer, MAX_PATH * 2);
    if (length == 0 || length >= MAX_PATH * 2) {
        return "";
    }
    int utf8_size = WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(utf8_size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(length), result.data(), utf8_size, nullptr, nullptr);
    return result;
}
#else
std::string short_form_of(const std::string&) {
    return "";
}
#endif

std::string without_trailing_separators(std::string path) {
    while (!path.empty() && (path.back() == '\\' || path.back() == '/')) {
        path.pop_back();
    }
    return path;
}

std::string last_component(const std::string& path) {
    size_t separator = path.find_last_of("\\/");
    return separator == std::string::npos ? path : path.substr(separator + 1);
}

int replace_path(std::string& text, const std::string& path, const std::string& with) {
    if (path.size() <= 3) {
        return 0;
    }
    std::string slashed = path;
    std::replace(slashed.begin(), slashed.end(), '\\', '/');
    std::string doubled;
    for (char letter : path) {
        doubled += letter;
        if (letter == '\\') {
            doubled += '\\';
        }
    }
    int count = replace_all_ignoring_case(text, doubled, with);
    count += replace_all_ignoring_case(text, path, with);
    count += replace_all_ignoring_case(text, slashed, with);
    return count;
}

Redaction redact_personal_data(std::string& text, const std::string& install_folder) {
    Redaction counts;
    counts.install = replace_path(text, without_trailing_separators(install_folder), "<install>");
    const char* home_folder = SDL_GetUserFolder(SDL_FOLDER_HOME);
    std::string home = without_trailing_separators(home_folder ? home_folder : "");
    if (home.size() <= 3) {
        return counts;
    }
    std::string short_home = without_trailing_separators(short_form_of(home));
    counts.profile = replace_path(text, home, "%USERPROFILE%");
    if (!short_home.empty()) {
        counts.short_form = replace_path(text, short_home, "%USERPROFILE%");
    }
    std::string name = last_component(home);
    if (name.size() >= 3) {
        counts.user_name = replace_all_ignoring_case(text, name, "<user>", true);
    }
    std::string short_name = last_component(short_home);
    if (short_name.size() >= 3 && lowered(short_name) != lowered(name)) {
        counts.short_form += replace_all_ignoring_case(text, short_name, "<user>", true);
    }
    return counts;
}

std::string folder_url(const std::filesystem::path& folder) {
    std::string url = "file:///" + utf8_of(folder.lexically_normal());
    std::replace(url.begin(), url.end(), '\\', '/');
    return url;
}

Background& background() {
    static Background* state = new Background;
    return *state;
}

constexpr float kPagePaddingX = 48.0f;
constexpr float kPagePaddingTop = 18.0f;
constexpr float kContentMaxWidth = 720.0f;
constexpr float kControlsMaxWidth = 960.0f;
constexpr size_t kLogLimit = 6000;
constexpr size_t kLongestRoot = 100;

std::atomic<bool> g_wake_pending{false};
Uint32 g_wake_event = 0;

struct License {
    const char* blob;
    const char* name;
};

std::string first_disc(const std::filesystem::path& folder) {
    std::error_code error;
    std::vector<std::string> found;
    for (const auto& entry : std::filesystem::directory_iterator(folder, error)) {
        std::string extension = entry.path().extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (extension == ".iso" || extension == ".wbfs" || extension == ".rvz" || extension == ".ciso" || extension == ".wia" || extension == ".gcm") {
            found.push_back(utf8_of(entry.path()));
        }
    }
    std::sort(found.begin(), found.end());
    return found.empty() ? std::string() : found.front();
}

std::string backup_date(const std::string& name) {
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    if (std::sscanf(name.c_str(), "%4d-%2d-%2d_%2d-%2d", &year, &month, &day, &hour, &minute) != 5 || month < 1 || month > 12) {
        return name;
    }
    static const char* english[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
    static const char* galician[] = {"xaneiro", "febreiro", "marzo", "abril", "maio", "xuño", "xullo", "agosto", "setembro", "outubro", "novembro", "decembro"};
    static const char* spanish[] = {"enero", "febrero", "marzo", "abril", "mayo", "junio", "julio", "agosto", "septiembre", "octubre", "noviembre", "diciembre"};
    static const char* turkish[] = {"Ocak", "Şubat", "Mart", "Nisan", "Mayıs", "Haziran", "Temmuz", "Ağustos", "Eylül", "Ekim", "Kasım", "Aralık"};
    char buffer[96];
    if (language_is("es") || language_is("gl")) {
        std::snprintf(buffer, sizeof(buffer), "%d de %s de %d, %02d:%02d", day, language_is("es") ? spanish[month - 1] : galician[month - 1], year, hour, minute);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%d %s %d, %02d:%02d", day, (language_is("tr") ? turkish : english)[month - 1], year, hour, minute);
    }
    return buffer;
}

std::string folder_kilobytes(const std::filesystem::path& folder) {
    std::error_code error;
    uintmax_t total = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(folder, error)) {
        if (entry.is_regular_file(error)) {
            total += entry.file_size(error);
        }
    }
    return std::to_string((total + 1023) / 1024);
}

std::string gigabytes(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.0f", value);
    return buffer;
}

int compile_jobs() {
    int cores = std::max(1, SDL_GetNumLogicalCPUCores());
    int memory = SDL_GetSystemRAM();
    int by_memory = memory > 0 ? (memory - 1536) / 640 : cores;
    return std::clamp(by_memory, 1, cores);
}

std::string system_language() {
    std::string language = "en";
    int count = 0;
    if (SDL_Locale** locales = SDL_GetPreferredLocales(&count)) {
        if (count > 0 && locales[0]->language) {
            const std::string first = locales[0]->language;
            if (first == "es" || first == "gl" || first == "tr") {
                language = first;
            }
        }
        SDL_free(locales);
    }
    return language;
}

void apply_interface_language(const std::string& value) {
    use_language(value);
    wp::ui::set_language(value);
}

void state_icon(StepState state, ImVec2 center) {
    const ui::Palette& p = ui::palette();
    float size = px(12);
    switch (state) {
    case StepState::Running:
        ui::spinner(center, px(6.5f), p.accent);
        break;
    case StepState::Done:
        ui::check_mark(center, size, p.text);
        break;
    case StepState::Failed:
        ui::cross_mark(center, size, p.danger);
        break;
    case StepState::Skipped:
        ImGui::GetWindowDrawList()->AddLine(center - ImVec2(px(4), 0), center + ImVec2(px(4), 0), p.tertiary, px(1.8f));
        break;
    case StepState::Waiting:
        ImGui::GetWindowDrawList()->AddCircleFilled(center, px(2.5f), p.tertiary, 12);
        break;
    }
}

}

void wake_main_loop() {
    if (g_wake_event == 0) {
        g_wake_event = SDL_RegisterEvents(1);
    }
    if (!g_wake_pending.exchange(true)) {
        SDL_Event event{};
        event.type = g_wake_event;
        SDL_PushEvent(&event);
    }
}

SDL_JoystickID* gamepads(int& count) {
    if (!(SDL_WasInit(SDL_INIT_GAMEPAD) & SDL_INIT_GAMEPAD)) {
        SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    }
    return SDL_GetGamepads(&count);
}

App::App(SDL_Window* window, Project project, bool install_mode)
    : window_(window), project_(std::move(project)), toolchain_(project_.root / "build" / "deps" / "toolchain", launcher_path().parent_path() / "tools"), install_mode_(install_mode) {
    use_root(project_.root);
    disc_ = pref("disc");
    if (disc_.empty()) {
        disc_ = first_disc(project_.game_folder() / "disc");
    }
    remove_old_launcher();
    if (wp::keymap::legacy_directions([this](const std::string& key) { return value(key); })) {
        for (size_t i = 0; i < wp::keymap::kActionCount; i++) {
            if (wp::keymap::direction(i)) {
                store(wp::keymap::setting_key(i), wp::keymap::action(i).defaults);
            }
        }
    }
    if (pref("seen_version").empty()) {
        set_pref("seen_version", WP_LAUNCHER_VERSION);
    }
    start_update_check();
    start_estimate();
    wake_main_loop();
}

App::~App() {
    check_cancel_ = true;
    if (check_thread_.joinable()) {
        check_thread_.join();
    }
    wp::discord::stop();
    if (download_thread_.joinable()) {
        download_thread_.join();
    }
    if (pair_thread_.joinable()) {
        pair_thread_.join();
    }
    if (task_thread_.joinable()) {
        task_thread_.join();
    }
    release_captures();
    pad_svg_.release();
}

void App::release_textures() {
    party::release_textures();
    release_captures();
    pad_svg_.release();
}

// This is a modified version: the releases of the original project would replace it, so they are not looked up.
constexpr bool kChecksUpdates = false;

void App::start_update_check() {
    if (!kChecksUpdates || pref("check_updates") == "0" || pref("offline") == "1") {
        return;
    }
    std::thread([] {
        Release release;
        Release current;
        std::string error;
        bool listed = latest_release(release, current, WP_LAUNCHER_VERSION, error);
        std::lock_guard<std::mutex> lock(background().mutex);
        background().current = current;
        if (listed && newer_version(release.version, WP_LAUNCHER_VERSION)) {
            background().release = release;
            background().found = true;
        }
        wake_main_loop();
    }).detach();
}

void App::start_estimate() {
    if (!project_.outdated() || background().estimating.exchange(true)) {
        return;
    }
    std::filesystem::path root = project_.root;
    int jobs = compile_jobs();
    std::thread([root, jobs] {
        std::string message;
        if (stage_payload(root, message)) {
            PayloadChanges changes = payload_changes(root);
            background().full = changes.full_rebuild;
            background().minutes = changes.full_rebuild ? std::max(5, (620 + jobs - 1) / std::max(jobs, 1)) : 2;
        }
        background().estimating = false;
        wake_main_loop();
    }).detach();
}

void App::update_launcher() {
    Release release;
    {
        std::lock_guard<std::mutex> lock(background().mutex);
        release = background().release;
    }
    if (download_thread_.joinable()) {
        download_thread_.join();
    }
    launcher_state_ = 1;
    launcher_error_.clear();
    download_thread_ = std::thread([this, release] {
        std::filesystem::path target = launcher_path();
        target += ".download";
        std::string error;
        bool ok = download(release.url, target, error);
        if (ok && sha256_of(target) != release.sha256) {
            error = texts().hash_mismatch;
            ok = false;
        }
        if (ok) {
            ok = replace_launcher(target, error);
        }
        if (!ok) {
            std::error_code ignored;
            std::filesystem::remove(target, ignored);
            std::lock_guard<std::mutex> lock(background().mutex);
            launcher_error_ = error;
        }
        launcher_state_ = ok ? 3 : 2;
        wake_main_loop();
    });
}

void App::use_root(const std::filesystem::path& root) {
    project_.root = root;
    disc_line_.clear();
    std::error_code error;
    std::filesystem::create_directories(project_.game_folder(), error);
    std::filesystem::current_path(root, error);
    toolchain_ = Toolchain(root / "build" / "deps" / "toolchain", launcher_path().parent_path() / "tools");
    toolchain_.add_to_path();
    const bool first_time = !std::filesystem::exists(project_.settings_file(), error);
    wp::settings::load(project_.settings_file());
    if (first_time) {
        store("system.interface_language", system_language());
    }
    apply_interface_language(value("system.interface_language"));
}

void App::apply_theme() {
    ui::set_dark(false);
    ui::apply_style(SDL_GetWindowDisplayScale(window_));
#ifdef _WIN32
    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (hwnd) {
        int corners = 2;
        DwmSetWindowAttribute(hwnd, 33, &corners, sizeof(corners));
        MARGINS shadow = {0, 0, 1, 0};
        DwmExtendFrameIntoClientArea(hwnd, &shadow);
    }
#endif
    ui::request_frames(2);
}

void App::store(const std::string& key, const std::string& text) {
    std::error_code error;
    std::filesystem::create_directories(project_.game_folder(), error);
    wp::settings::store(key.c_str(), text);
    if (key == "system.interface_language") {
        apply_interface_language(text);
    }
}

std::string App::value(const std::string& key) const {
    return wp::settings::text(key.c_str(), nullptr);
}

void App::wake() {
    wake_main_loop();
}

bool App::busy() const {
    return runner_.running() || capturing_ >= 0 || lan_active();
}

bool App::quit() const {
    return quit_;
}

int App::exit_code() const {
    return exit_code_;
}

bool App::online_enabled() const {
    return wp::settings::flag("online.enabled", nullptr);
}

void App::set_page(Page page) {
    if (page == page_) {
        return;
    }
    stop_capture();
    page_ = page;
    ui::set_value(ImHashStr("page-transition"), 0.0f);
    if (page == Page::Saves) {
        refresh_backups();
        dolphin_.scanned = false;
    }
    release_captures();
    system_ready_ = false;
    diagnostics_copied_ = false;
}

bool App::consume(const SDL_Event& event) {
    track_held(event);
    if (event.type == g_wake_event) {
        g_wake_pending = false;
        return true;
    }
    if (event.type == SDL_EVENT_DROP_FILE && page_ == Page::Miis && event.drop.data) {
        std::lock_guard<std::mutex> lock(picked_mutex_);
        picked_mii_ = event.drop.data;
        ui::request_frames(2);
        return true;
    }
    if (event.type == SDL_EVENT_SYSTEM_THEME_CHANGED || event.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
        apply_theme();
        return false;
    }
    if (capturing_ < 0) {
        if (swallow_release_ && event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
            swallow_release_ = false;
            return true;
        }
        return false;
    }
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN: {
        if (event.key.repeat) {
            return true;
        }
        if (event.key.scancode == SDL_SCANCODE_ESCAPE) {
            stop_capture();
            return true;
        }
        std::string name = key_event_name(event.key);
        if (name.empty()) {
            return true;
        }
        if (wp::keymap::reserved(wp::keymap::key_code(name))) {
            capture_reserved_ = true;
            return true;
        }
        bind(static_cast<size_t>(capturing_), name);
        return true;
    }
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT:
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        if (!capture_rect_.Contains(ImVec2(event.button.x, event.button.y))) {
            stop_capture();
            return false;
        }
        std::string name = mouse_button_name(event.button.button);
        if (!name.empty()) {
            swallow_release_ = true;
            bind(static_cast<size_t>(capturing_), name);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        float x = 0;
        float y = 0;
        SDL_GetMouseState(&x, &y);
        if (event.wheel.y != 0.0f && capture_rect_.Contains(ImVec2(x, y))) {
            bind(static_cast<size_t>(capturing_), event.wheel.y > 0.0f ? "WheelUp" : "WheelDown");
            return true;
        }
        return false;
    }
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        stop_capture();
        return false;
    default:
        return false;
    }
}

void App::bind(size_t action, const std::string& name) {
    std::string key = wp::keymap::setting_key(action);
    std::vector<int> codes = wp::keymap::parse(value(key)).codes;
    int code = wp::keymap::key_code(name);
    if (std::find(codes.begin(), codes.end(), code) == codes.end()) {
        codes.push_back(code);
    }
    store(key, wp::keymap::format(codes));
    stop_capture();
}

void App::stop_capture() {
    capturing_ = -1;
    capture_reserved_ = false;
}

void App::update_presence() {
    static const char* const application = WP_DISCORD_APP_ID;
    if (!*application) {
        return;
    }
    uint64_t now = SDL_GetTicks();
    if (presence_checked_ != 0 && now - presence_checked_ < 1000) {
        return;
    }
    presence_checked_ = now;
    if (!wp::settings::flag("system.discord_presence", "WP_DISCORD_PRESENCE")) {
        if (presence_on_) {
            wp::discord::stop();
            presence_on_ = false;
        }
        return;
    }
    if (!presence_on_) {
        presence_started_ = static_cast<int64_t>(std::time(nullptr));
        wp::discord::start(application);
        presence_on_ = true;
        presence_state_.clear();
    }
    const Texts& t = texts();
    std::string state = runner_.running() ? format(t.presence_installing, std::to_string(task_percent_.load())) : t.presence_launcher;
    if (state == presence_state_) {
        return;
    }
    presence_state_ = state;
    wp::discord::Activity activity;
    activity.details = party::kName;
    activity.state = state;
    activity.large_image = "logo";
    activity.large_text = party::kName;
    activity.start = presence_started_;
    activity.first_label = "Wii Party Recomp";
    activity.first_url = "https://github.com/arelkair/wiiparty-recomp";
    wp::discord::update(activity);
}

void App::update() {
    update_presence();
    {
        std::lock_guard<std::mutex> lock(picked_mutex_);
        if (!picked_disc_.empty()) {
            disc_ = picked_disc_;
            set_pref("disc", disc_);
            picked_disc_.clear();
            result_.clear();
        }
        if (!picked_added_disc_.empty()) {
            add_disc_ = picked_added_disc_;
            picked_added_disc_.clear();
            install(true);
        }
        if (!picked_folder_.empty()) {
            std::filesystem::path folder = path_from(picked_folder_);
            if (folder.filename() != kInstallFolderName) {
                folder /= kInstallFolderName;
            }
            set_pref("root", utf8_of(folder));
            use_root(folder);
            picked_folder_.clear();
        }
    }
    runner_.take_output(log_);
    if (log_.size() > kLogLimit) {
        log_.erase(log_.begin(), log_.begin() + static_cast<long>(log_.size() - kLogLimit));
    }
    bool running = runner_.running();
    if (was_running_ && !running) {
        finish_install();
    }
    was_running_ = running;
    if (launcher_state_ == 3) {
        quit_ = true;
    }
    if (install_mode_ && !started_) {
        started_ = true;
        install();
        if (!runner_.running()) {
            quit_ = true;
            exit_code_ = 2;
        }
    }
}

void App::frame() {
    update();
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->Pos);
    ImGui::SetNextWindowSize(viewport->Size);
    ImGui::Begin("##root", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    float bar = titlebar::height();
    ImVec2 origin = viewport->Pos + ImVec2(0, bar);
    ImVec2 room(viewport->Size.x, viewport->Size.y - bar);
    party::background(viewport->Pos, viewport->Size, viewport->Pos + ImVec2(viewport->Size.x * 0.76f, viewport->Size.y * 0.42f));
    if (page_ == Page::Game && !progress_view_) {
        home_page(origin, room.x, room.y);
    } else {
        page(origin, room.x, room.y);
    }
    titlebar::draw(window_, viewport->Pos, viewport->Size.x);
    restore_modal();
    delete_modal();
    repair_modal();
    if (online_enabled()) {
        lan_update();
    } else if (lan_active()) {
        lan_lobby_.cancel();
        lan_copied_ = false;
    }
    ImGui::End();
}

namespace {

bool begin_dialog(const char* name, bool wanted) {
    ImGuiID fade = ImHashStr(name, 0, ImHashStr("dialog-fade"));
    if (wanted && !ImGui::IsPopupOpen(name)) {
        ImGui::OpenPopup(name);
        ui::set_value(fade, 0.0f);
    }
    if (!ImGui::IsPopupOpen(name)) {
        return false;
    }
    float shown = ui::ease_out(ui::animate(fade, 1.0f, 14.0f));
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(ImVec2(center.x, center.y + px(14) * (1.0f - shown)), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(px(440), 0));
    ImVec4 dim = ImGui::GetStyleColorVec4(ImGuiCol_ModalWindowDimBg);
    dim.w *= shown;
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, dim);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::max(0.01f, shown));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(24), px(22)));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, px(16));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(16));
    if (ImGui::BeginPopupModal(name, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings)) {
        return true;
    }
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor();
    return false;
}

void end_dialog() {
    ImGui::EndPopup();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor();
}

int dialog_buttons(const char* cancel, const char* confirm, Kind kind) {
    float inner = px(440) - px(48);
    ImVec2 at = ImGui::GetCursorScreenPos();
    int choice = 0;
    ImGui::SetCursorScreenPos(ImVec2(at.x + inner - px(110) - px(10) - px(110), at.y));
    if (ui::button(cancel, Kind::Ghost, 110.0f) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        choice = 1;
    }
    ImGui::SetCursorScreenPos(ImVec2(at.x + inner - px(110), at.y));
    if (ui::button(confirm, kind, 110.0f)) {
        choice = 2;
    }
    return choice;
}

bool discard(const std::filesystem::path& path) {
#ifdef _WIN32
    std::wstring list = std::filesystem::absolute(path).make_preferred().wstring();
    list.push_back(L'\0');
    SHFILEOPSTRUCTW operation{};
    operation.wFunc = FO_DELETE;
    operation.pFrom = list.c_str();
    operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    return SHFileOperationW(&operation) == 0 && !operation.fAnyOperationsAborted;
#else
    std::error_code error;
    return std::filesystem::remove_all(path, error) > 0 && !error;
#endif
}

struct Section {
    Page page;
    party::Icon icon;
    ImU32 color;
};

constexpr Section kSections[] = {
    {Page::Settings, party::Icon::Settings, IM_COL32(28, 112, 214, 255)},  {Page::Controls, party::Icon::Controls, IM_COL32(204, 82, 8, 255)},
    {Page::Miis, party::Icon::Miis, IM_COL32(222, 20, 128, 255)},          {Page::Saves, party::Icon::Saves, IM_COL32(20, 128, 66, 255)},
    {Page::Textures, party::Icon::Textures, IM_COL32(124, 76, 212, 255)},  {Page::Captures, party::Icon::Captures, IM_COL32(8, 126, 146, 255)},
    {Page::System, party::Icon::System, IM_COL32(80, 98, 134, 255)},       {Page::Licenses, party::Icon::Licenses, IM_COL32(150, 98, 10, 255)},
};

const char* section_name(Page page) {
    const Texts& t = texts();
    switch (page) {
    case Page::Multiplayer: return "Online";
    case Page::Mods: return "Mods";
    case Page::Settings: return t.settings;
    case Page::Saves: return t.saves;
    case Page::Controls: return t.controls;
    case Page::Textures: return t.page_textures;
    case Page::Miis: return wp::ui::label("mii.title");
    case Page::Captures: return t.page_captures;
    case Page::System: return t.page_system;
    case Page::Licenses: return t.licenses;
    default: return party::pick("Home", "Inicio", "Inicio", "Ana sayfa");
    }
}

ImTextureRef texture_ref(SDL_Texture* texture) {
    return ImTextureRef(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(texture)));
}

}

// The home screen: the three ways to play, the tools below and the host at the right.
void App::home_page(ImVec2 origin, float width, float height) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    SDL_Renderer* renderer = SDL_GetRenderer(window_);
    ImDrawList* list = ImGui::GetWindowDrawList();
    float shown = ui::ease_out(ui::animate(ImHashStr("page-transition"), 1.0f, 7.0f));
    bool compact = height < px(620);
    bool ready = project_.built() && project_.extracted();
    float margin = px(40);
    float footer = px(34);
    float dock_height = px(92);
    float dock_top = origin.y + height - footer - dock_height;
    float left = origin.x + px(52);
    float column = std::min(px(520), width * 0.56f);

    ImVec2 picture;
    if (SDL_Texture* host = party::mascot(renderer, picture)) {
        float tall = dock_top + px(5) - origin.y;
        float wide = tall * picture.x / picture.y;
        float center = left + column + (origin.x + width - left - column) * 0.5f;
        ImVec2 at(std::round(center - wide * 0.5f + (1.0f - shown) * px(60)), std::round(origin.y));
        list->AddImage(texture_ref(host), at, at + ImVec2(wide, tall), ImVec2(0, 0), ImVec2(1, 1), ui::fade(IM_COL32(255, 255, 255, 255), shown));
    }

    float title_size = compact ? 50.0f : 66.0f;
    party::title(ImVec2(left, origin.y + px(compact ? 0 : 6)), title_size);
    float top = origin.y + px(compact ? 86 : 122);
    if (ready) {
        float y = top;
        auto place = [&](float tall) {
            ImGui::SetCursorScreenPos(ImVec2(left, y));
            y += px(tall) + px(compact ? 9 : 14);
            return ImVec2(column, px(tall));
        };
        const char* soon = party::pick("SOON", "PRONTO", "PRONTO", "YAKINDA");
        if (party::big_button("play", t.play, party::pick("The original game, without mods", "El juego original, sin mods", "O xogo orixinal, sen mods", "Orijinal oyun, modsuz"), nullptr,
                              party::Icon::Play, party::kPink, place(compact ? 88 : 108))) {
            play();
        }
        if (party::big_button("online", "Online", party::pick("Play with friends over the internet", "Juega con amigos por internet", "Xoga con amizades por internet", "Arkadaşlarınla internetten oyna"),
                              online_enabled() ? nullptr : soon, party::Icon::Online, party::kBlue, place(compact ? 62 : 76))) {
            set_page(Page::Multiplayer);
        }
        if (party::big_button("mods", "Mods", party::pick("Your folders, your own party", "Tus carpetas, tu propia fiesta", "Os teus cartafoles, a túa propia festa", "Senin klasörlerin, senin partin"), soon,
                              party::Icon::Mods, party::kGreen, place(compact ? 62 : 76))) {
            set_page(Page::Mods);
        }
        if (disc_line_.empty()) {
            std::string id = project_.disc_id();
            disc_line_ = id + "  ·  " + region_name(id);
        }
        ImGui::SetCursorScreenPos(ImVec2(left + px(6), y));
        if (project_.outdated()) {
            float strip = px(44);
            float room = column - px(6);
            ImVec2 at = ImGui::GetCursorScreenPos();
            list->AddRectFilled(at, at + ImVec2(room, strip), IM_COL32(255, 255, 255, 235), strip * 0.5f);
            std::string text = t.update_title;
            if (background().minutes > 0) {
                text += "  ·  ~" + std::to_string(background().minutes.load()) + " min";
            }
            text = ui::fit_start(text, Font::Semibold, ui::size::kDetail, room - px(150));
            ImVec2 size = ui::text_size(text.c_str(), Font::Semibold, ui::size::kDetail);
            ImGui::SetCursorScreenPos(at + ImVec2(px(18), std::round((strip - size.y) * 0.5f)));
            ui::text(text.c_str(), Font::Semibold, ui::size::kDetail, p.text);
            ImGui::SetCursorScreenPos(at + ImVec2(room - px(114), px(6)));
            if (ui::button(t.update, Kind::Primary, 108.0f, true, 32.0f)) {
                install();
            }
        } else if (!result_.empty()) {
            ui::text(result_.c_str(), Font::Semibold, ui::size::kBody, outcome_ == Outcome::Success ? p.text : p.danger, column);
        } else {
            ui::text(disc_line_.c_str(), Font::Semibold, ui::size::kDetail, p.text, column);
        }
    } else {
        ImVec2 start(left - px(12), top);
        ImVec2 box(column + px(24), std::min(dock_top - px(14) - top, px(result_.empty() ? 344 : 400)));
        list->AddRectFilled(start, start + box, p.background, px(24));
        ImGui::SetCursorScreenPos(start);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(22), px(18)));
        ImGui::BeginChild("install", box, ImGuiChildFlags_AlwaysUseWindowPadding);
        install_panel(ImGui::GetContentRegionAvail().x);
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    ImVec2 dock(origin.x + margin, dock_top);
    ImVec2 dock_size(width - margin * 2, dock_height);
    list->AddRectFilled(dock + ImVec2(0, px(4)), dock + dock_size + ImVec2(0, px(4)), IM_COL32(20, 84, 150, 60), px(28));
    list->AddRectFilled(dock, dock + dock_size, p.background, px(28));
    float step = (dock_size.x - px(20)) / static_cast<float>(std::size(kSections));
    for (size_t i = 0; i < std::size(kSections); i++) {
        const Section& section = kSections[i];
        ImGui::SetCursorScreenPos(dock + ImVec2(px(10) + step * static_cast<float>(i), 0));
        ImGui::PushID(static_cast<int>(i));
        if (party::tile("tile", section_name(section.page), section.icon, section.color, ImVec2(step, dock_height))) {
            set_page(section.page);
        }
        ImGui::PopID();
    }
    std::string signature = std::string(party::pick("Launcher by ", "Lanzador por ", "Lanzador por ", "Başlatıcı: ")) + party::kAuthor;
    std::string credit = std::string(party::pick("Based on Wii Party Recomp, by Arel Kair", "Basado en Wii Party Recomp, de Arel Kair", "Baseado en Wii Party Recomp, de Arel Kair",
                                                 "Arel Kair'in Wii Party Recomp projesine dayanır")) + "  ·  " + WP_LAUNCHER_VERSION;
    float line = origin.y + height - px(24);
    ImGui::SetCursorScreenPos(ImVec2(dock.x + px(14), line));
    ui::text(signature.c_str(), Font::Semibold, ui::size::kBody, p.text);
    ImVec2 size = ui::text_size(credit.c_str(), Font::Regular, ui::size::kSmall);
    ImGui::SetCursorScreenPos(ImVec2(dock.x + dock_size.x - px(14) - size.x, line + px(2)));
    ui::text(credit.c_str(), Font::Regular, ui::size::kSmall, p.text);
}

void App::header(ImVec2 origin, float width) {
    float x = origin.x + px(24);
    auto add = [&](Page page, party::Icon icon, ImU32 color) {
        float used = 0;
        ImGui::SetCursorScreenPos(ImVec2(x, origin.y + px(4)));
        ImGui::PushID(static_cast<int>(page));
        if (party::tab("tab", section_name(page), icon, color, page_ == page, used)) {
            set_page(page);
        }
        ImGui::PopID();
        x += used + px(8);
    };
    add(Page::Game, party::Icon::Home, IM_COL32(222, 20, 128, 255));
    x += px(10);
    add(Page::Multiplayer, party::Icon::Online, party::kBlue.bottom);
    add(Page::Mods, party::Icon::Mods, party::kGreen.bottom);
    x += px(10);
    for (const Section& section : kSections) {
        add(section.page, section.icon, section.color);
    }
    float side = px(40);
    if (SDL_Texture* logo = party::logo(SDL_GetRenderer(window_)); logo && x + side + px(24) < origin.x + width) {
        ImVec2 at(origin.x + width - px(24) - side, origin.y + px(4));
        ImGui::GetWindowDrawList()->AddImage(texture_ref(logo), at, at + ImVec2(side, side));
    }
}

void App::soon_page(float width, bool mods) {
    const ui::Palette& p = ui::palette();
    const party::Skin& skin = mods ? party::kGreen : party::kBlue;
    ImVec2 start = ImGui::GetCursorScreenPos();
    float radius = px(44);
    ImVec2 center = start + ImVec2(radius, radius);
    ImGui::GetWindowDrawList()->AddCircleFilled(center, radius, skin.bottom, 64);
    party::icon(mods ? party::Icon::Mods : party::Icon::Online, center, px(48), IM_COL32(255, 255, 255, 255), skin.bottom);
    ImGui::SetCursorScreenPos(start + ImVec2(radius * 2 + px(24), px(12)));
    ui::text(mods ? "Mods" : "Online", Font::Display, 40.0f, p.text);
    ImGui::SetCursorScreenPos(start + ImVec2(radius * 2 + px(25), px(60)));
    ui::text(party::pick("Coming soon", "Próximamente", "Proximamente", "Yakında"), Font::Semibold, ui::size::kLead, skin.bottom);
    ImGui::SetCursorScreenPos(start + ImVec2(0, radius * 2 + px(26)));
    const char* online_plan[][2] = {
        {party::pick("Play with friends", "Jugar con amigos", "Xogar con amizades", "Arkadaşlarınla oyna"),
         party::pick("Create a room or join one from here.", "Crear una sala o unirse a otra desde aquí.", "Crear unha sala ou unirse a outra desde aquí.", "Buradan oda kur veya bir odaya katıl.")},
        {party::pick("Your own Miis", "Con tus propios Miis", "Cos teus propios Miis", "Kendi Mii'lerin"),
         party::pick("Every player brings theirs to the party.", "Que cada jugador traiga los suyos a la fiesta.", "Que cada xogador traia os seus á festa.", "Her oyuncu kendi Mii'sini getirir.")},
    };
    const char* mods_plan[][2] = {
        {party::pick("Mod folders", "Carpetas de mods", "Cartafoles de mods", "Mod klasörleri"),
         party::pick("Add a folder for each mod and see them in a list.", "Añadir una carpeta por cada mod y verlas en una lista.", "Engadir un cartafol por cada mod e velos nunha lista.", "Her mod için bir klasör ekle ve listede gör.")},
        {party::pick("Turn them on and off", "Activar y desactivar", "Activar e desactivar", "Aç ve kapat"),
         party::pick("Choose which ones to play with before starting.", "Elegir con cuáles jugar antes de empezar.", "Elixir con cales xogar antes de comezar.", "Başlamadan önce hangileriyle oynayacağını seç.")},
        {party::pick("The original stays apart", "El original, aparte", "O orixinal, á parte", "Orijinal ayrı kalır"),
         party::pick("Play on the home screen will keep starting the game without mods.", "Jugar, en Inicio, seguirá abriendo el juego sin mods.", "Xogar, en Inicio, seguirá abrindo o xogo sen mods.",
                     "Ana sayfadaki Oyna, oyunu modsuz başlatmaya devam eder.")},
    };
    ui::text(party::pick("The idea for this section", "La idea para este apartado", "A idea para este apartado", "Bu bölüm için plan"), Font::Semibold, ui::size::kDetail, p.secondary);
    ui::gap(10);
    Card card(width);
    size_t count = mods ? std::size(mods_plan) : std::size(online_plan);
    for (size_t i = 0; i < count; i++) {
        if (i > 0) {
            inset_separator(width);
        }
        const char* const* item = mods ? mods_plan[i] : online_plan[i];
        row(width, item[0], item[1], 0.0f, 36.0f, [] {});
    }
    card.end();
}

void App::page(ImVec2 origin, float width, float height) {
    header(origin, width);
    float shown = ui::ease_out(ui::animate(ImHashStr("page-transition"), 1.0f, 9.0f));
    ImU32 color = ui::palette().background;
    ImVec2 min = origin + ImVec2(px(20), px(56));
    ImVec2 max = origin + ImVec2(width - px(20), height - px(18));
    ImDrawList* list = ImGui::GetWindowDrawList();
    list->AddRectFilled(min + ImVec2(0, px(4)), max + ImVec2(0, px(4)), IM_COL32(20, 84, 150, 60), px(26));
    list->AddRectFilled(min, max, color, px(26));
    // The inner area is shorter than the panel, so that what scrolls never reaches its round corners.
    ImVec2 inside = min + ImVec2(0, px(14));
    ImVec2 room(max.x - min.x - px(6), max.y - min.y - px(28));
    float limit = px(page_ == Page::Controls ? kControlsMaxWidth : kContentMaxWidth);
    float side = std::max(px(kPagePaddingX), std::round((room.x - limit) * 0.5f));
    float content = room.x - side * 2;
    float available = room.y - px(kPagePaddingTop) * 2;
    bool scrolls = page_ != Page::Game && page_ != Page::Licenses;
    ImGui::SetCursorScreenPos(inside);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(side, px(kPagePaddingTop) + std::round((1.0f - shown) * px(10))));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32_BLACK_TRANS);
    ImGui::BeginChild(static_cast<int>(page_) + 100, room, ImGuiChildFlags_AlwaysUseWindowPadding,
                      scrolls ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    switch (page_) {
    case Page::Game:
        progress_panel(content, available);
        break;
    case Page::Multiplayer:
        if (online_enabled()) {
            multiplayer_page(content);
        } else {
            soon_page(content, false);
        }
        break;
    case Page::Mods:
        soon_page(content, true);
        break;
    case Page::Settings:
        settings_page(content);
        break;
    case Page::Saves:
        saves_page(content);
        break;
    case Page::Controls:
        controls_page(content);
        break;
    case Page::Textures:
        textures_page(content);
        break;
    case Page::Miis:
        miis_page(content);
        break;
    case Page::Captures:
        captures_page(content);
        break;
    case Page::System:
        system_page(content);
        break;
    case Page::Licenses:
        licenses_page(content, available);
        break;
    case Page::Count:
        break;
    }
    if (scrolls) {
        ui::gap(24);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (shown < 1.0f) {
        ImGui::GetForegroundDrawList()->AddRectFilled(inside, inside + room, ui::fade(color, 1.0f - shown), px(14));
    }
}

void App::heading(const char* title, const char* intro, float width) {
    const ui::Palette& p = ui::palette();
    ui::text(title, Font::Display, ui::size::kHeading + 4.0f, p.text);
    if (intro) {
        ui::gap(6);
        ui::text(intro, Font::Regular, ui::size::kLead, p.secondary, std::min(width, px(620)));
    }
    ui::gap(24);
}

void App::install_panel(float width) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    ui::text(t.status_install, Font::Display, 21.0f, p.text, width);
    ui::gap(12);
    Card card(width);
    auto line = [&](const char* label, const std::string& shown, bool muted, const char* action, bool enabled, auto on_click) {
        ImVec2 top = ImGui::GetCursorScreenPos();
        float pad = px(18);
        ImGui::SetCursorScreenPos(top + ImVec2(pad, px(16)));
        ImGui::BeginGroup();
        ui::text(label, Font::Semibold, ui::size::kDetail, p.secondary);
        ui::gap(4);
        std::string fitted = ui::fit_start(shown, Font::Regular, ui::size::kBody, width - pad * 2 - px(130));
        ui::text(fitted.c_str(), Font::Regular, ui::size::kBody, muted ? p.tertiary : p.text);
        ImGui::EndGroup();
        float bottom = ImGui::GetItemRectMax().y + px(16);
        ImGui::SetCursorScreenPos(ImVec2(top.x + width - pad - px(100), top.y + std::round((bottom - top.y - px(36)) * 0.5f)));
        ImGui::PushID(label);
        if (ui::button(action, Kind::Secondary, 100.0f, enabled)) {
            on_click();
        }
        ImGui::PopID();
        ImGui::SetCursorScreenPos(ImVec2(top.x, bottom));
        ImGui::Dummy(ImVec2(width, 0));
    };
    if (project_.packaged) {
        line(t.install_folder, utf8_of(project_.root.lexically_normal().make_preferred()), false, t.change, true, [this] { choose_folder(); });
        inset_separator(width);
    }
    if (project_.extracted()) {
        line(t.disc, t.disc_extracted, false, t.choose, false, [] {});
    } else {
        std::string name = disc_.empty() ? t.disc_none : utf8_of(path_from(disc_).filename());
        line(t.disc, name, disc_.empty(), t.choose, true, [this] { choose_disc(); });
    }
    card.end();
    ui::gap(16);
    double free = project_.free_gigabytes();
    if (free >= 0.0) {
        bool enough = free >= project_.needed_gigabytes();
        std::string space = format(enough ? t.space_needed : t.space_short, gigabytes(project_.needed_gigabytes()), gigabytes(free));
        ui::text(space.c_str(), Font::Semibold, ui::size::kDetail, enough ? p.text : p.danger, std::min(width, px(620)));
        ui::gap(6);
    }
    ui::text(t.install_intro, Font::Regular, ui::size::kDetail, p.secondary, std::min(width, px(620)));
    ui::gap(16);
    if (ui::button(t.install, Kind::Primary, 200.0f, true, 50.0f)) {
        install();
    }
    if (!result_.empty()) {
        ui::gap(14);
        ui::text(result_.c_str(), Font::Regular, ui::size::kDetail, p.danger, width);
    }
}

void App::progress_panel(float width, float height) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    RunnerView view = runner_.view();
    bool running = runner_.running();
    ImVec2 start = ImGui::GetCursorScreenPos();
    const char* title = running ? t.installing : outcome_ == Outcome::Cancelled ? t.build_cancelled : t.build_failed;
    ui::text(running ? t.installing : t.install, Font::Semibold, ui::size::kHeading, p.text);
    ui::gap(8);
    std::string status;
    if (running && view.current >= 0 && view.current < static_cast<int>(view.titles.size())) {
        status = view.titles[static_cast<size_t>(view.current)];
    } else if (!running) {
        status = title;
    }
    ui::text(status.c_str(), Font::Regular, ui::size::kLead, running ? p.secondary : (outcome_ == Outcome::Failure ? p.danger : p.secondary), width);
    ui::gap(20);
    ImGuiID bar = ImHashStr("install-progress");
    ui::progress_bar(bar, view.progress, width / ui::scale(), 6.0f);
    ui::gap(10);
    char percent[16];
    std::snprintf(percent, sizeof(percent), "%d%%", static_cast<int>(std::round(view.progress * 100.0f)));
    ImVec2 under = ImGui::GetCursorScreenPos();
    ui::text(percent, Font::Semibold, ui::size::kDetail, p.text);
    if (running && view.remaining_seconds > 0.0) {
        int minutes = static_cast<int>(std::ceil(view.remaining_seconds / 60.0));
        std::string left = minutes <= 1 ? t.minute_left : format(t.minutes_left, std::to_string(minutes));
        ImVec2 size = ui::text_size(left.c_str(), Font::Regular, ui::size::kDetail);
        ImGui::SetCursorScreenPos(ImVec2(under.x + width - size.x, under.y));
        ui::text(left.c_str(), Font::Regular, ui::size::kDetail, p.secondary);
    }
    ui::gap(24);

    float footer = px(36) + px(24);
    float top = ImGui::GetCursorScreenPos().y;
    float room = start.y + height - footer - top;
    float steps_height = std::min(show_details_ ? std::max(px(120), room * 0.42f) : room, px(30) * static_cast<float>(view.titles.size()) + px(16));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(8), px(8)));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.surface);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(14));
    ImGui::BeginChild("steps", ImVec2(width, steps_height), ImGuiChildFlags_AlwaysUseWindowPadding);
    for (size_t i = 0; i < view.titles.size(); i++) {
        ImVec2 at = ImGui::GetCursorScreenPos();
        float line_height = px(30);
        StepState state = view.states[i];
        if (state == StepState::Running) {
            ImGui::GetWindowDrawList()->AddRectFilled(at, at + ImVec2(ImGui::GetContentRegionAvail().x, line_height), p.control, px(8));
        }
        state_icon(state, at + ImVec2(px(18), line_height * 0.5f));
        ImU32 ink = state == StepState::Waiting || state == StepState::Skipped ? p.tertiary : state == StepState::Failed ? p.danger : p.text;
        ui::push_font(state == StepState::Running ? Font::Semibold : Font::Regular, ui::size::kBody - 0.5f);
        float font_height = ImGui::GetFontSize();
        ImGui::GetWindowDrawList()->AddText(at + ImVec2(px(36), std::round((line_height - font_height) * 0.5f)), ink, view.titles[i].c_str());
        ui::pop_font();
        ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, line_height));
        if (state == StepState::Running && last_step_ != static_cast<int>(i)) {
            last_step_ = static_cast<int>(i);
            ImGui::SetScrollHereY(0.5f);
        }
    }
    ImGui::EndChild();
    if (show_details_) {
        ui::gap(12);
        ImGui::BeginChild("log", ImVec2(width, std::max(px(80), room - steps_height - px(12))), ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_HorizontalScrollbar);
        bool at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - px(4);
        ui::push_font(Font::Regular, ui::size::kDetail);
        ImGui::PushStyleColor(ImGuiCol_Text, p.secondary);
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(log_.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
                ImGui::TextUnformatted(log_[static_cast<size_t>(i)].c_str());
            }
        }
        ImGui::PopStyleColor();
        ui::pop_font();
        if (at_bottom) {
            ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + height - px(36)));
    if (ui::button(show_details_ ? t.hide_details : t.show_details, Kind::Ghost, 0.0f)) {
        show_details_ = !show_details_;
    }
    if (running) {
        std::error_code error;
        if (project_.packaged && std::filesystem::exists(project_.installed_executable(), error)) {
            ImGui::SetCursorScreenPos(ImVec2(start.x + width - px(120) - px(10) - px(230), start.y + height - px(36)));
            if (ui::button(t.play_current, Kind::Secondary, 230.0f)) {
                play();
            }
        }
        ImGui::SetCursorScreenPos(ImVec2(start.x + width - px(120), start.y + height - px(36)));
        if (ui::button(t.cancel, Kind::Secondary, 120.0f)) {
            runner_.cancel();
        }
    } else {
        ImGui::SetCursorScreenPos(ImVec2(start.x + width - px(120) - px(10) - px(110), start.y + height - px(36)));
        if (ui::button(t.back, Kind::Ghost, 110.0f)) {
            progress_view_ = false;
            result_.clear();
        }
        ImGui::SetCursorScreenPos(ImVec2(start.x + width - px(120), start.y + height - px(36)));
        if (ui::button(t.try_again, Kind::Primary, 120.0f)) {
            install();
        }
    }
}

void App::settings_page(float width) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    heading(t.settings, t.settings_intro, width);
    std::vector<std::string> keys = wp::settings::keys();
    size_t i = 0;
    while (i < keys.size()) {
        std::string group = keys[i].substr(0, keys[i].find('.'));
        ui::text(group_name(keys[i]), Font::Semibold, ui::size::kDetail, p.secondary);
        ui::gap(10);
        Card card(width);
        bool first = true;
        for (; i < keys.size() && keys[i].rfind(group + ".", 0) == 0; i++) {
            const std::string& key = keys[i];
            if (!first) {
                inset_separator(width);
            }
            first = false;
            std::vector<std::string> choices = wp::options::choices(key);
            std::string current = value(key);
            bool binary = choices.size() == 2 && choices[0] == "0" && choices[1] == "1";
            ImGui::PushID(key.c_str());
            if (binary) {
                row(width, wp::ui::label(key.c_str()), option_detail(key), 42.0f, 24.0f, [&] {
                    bool on = !(current == "0" || current == "false" || current == "off" || current == "no");
                    if (ui::toggle("toggle", on)) {
                        store(key, on ? "0" : "1");
                    }
                });
            } else {
                std::vector<std::string> labels;
                int index = -1;
                for (size_t c = 0; c < choices.size(); c++) {
                    labels.push_back(wp::options::shown_value(key, choices[c]));
                    if (choices[c] == current) {
                        index = static_cast<int>(c);
                    }
                }
                if (index < 0) {
                    labels.push_back(current);
                    choices.push_back(current);
                    index = static_cast<int>(choices.size()) - 1;
                }
                row(width, wp::ui::label(key.c_str()), option_detail(key), 200.0f, 36.0f, [&] {
                    if (ui::dropdown("choice", labels, index, 200.0f)) {
                        store(key, choices[static_cast<size_t>(index)]);
                    }
                });
            }
            ImGui::PopID();
        }
        card.end();
        ui::gap(28);
    }
    versions_section(width);
    ui::text(t.group_launcher, Font::Semibold, ui::size::kDetail, p.secondary);
    ui::gap(10);
    Card card(width);
    ImGui::PushID("launcher");
    row(width, t.online_enabled, t.online_enabled_detail, 42.0f, 24.0f, [&] {
        bool on = online_enabled();
        if (ui::toggle("online", on)) {
            store("online.enabled", on ? "0" : "1");
        }
    });
    inset_separator(width);
    row(width, t.offline_mode, t.offline_mode_detail, 42.0f, 24.0f, [&] {
        bool on = pref("offline") == "1";
        if (ui::toggle("offline", on)) {
            set_pref("offline", on ? "0" : "1");
        }
    });
    inset_separator(width);
    row(width, t.shortcut_label, t.shortcut_detail, 230.0f, 36.0f, [&] {
        ImVec2 at = ImGui::GetCursorScreenPos();
        std::error_code missing;
        std::filesystem::path icon = std::filesystem::absolute(project_.root / "games" / kGame / "res" / (std::string(kGame) + ".svg"), missing);
        if (ui::button(t.shortcut_launcher, Kind::Secondary, 110.0f)) {
            std::string error;
            launcher_message_failed_ = !create_desktop_shortcut(launcher_path(), launcher_path().parent_path(), icon, party::kName, error);
            launcher_message_ = launcher_message_failed_ ? format(t.shortcut_failed, error) : std::string(t.shortcut_done);
        }
        ImGui::SetCursorScreenPos(ImVec2(at.x + px(120), at.y));
        if (ui::button(t.shortcut_game, Kind::Secondary, 110.0f, std::filesystem::exists(project_.executable(), missing))) {
            std::string error;
            launcher_message_failed_ = !create_desktop_shortcut(std::filesystem::absolute(project_.executable(), missing),
                                                                std::filesystem::absolute(project_.root, missing), icon, "Wii Party", error);
            launcher_message_ = launcher_message_failed_ ? format(t.shortcut_failed, error) : std::string(t.shortcut_done);
        }
    });
    inset_separator(width);
    row(width, t.screenshots_label, t.screenshots_detail, 140.0f, 36.0f, [&] {
        if (ui::button(t.open_folder, Kind::Secondary, 140.0f)) {
            std::filesystem::path folder = project_.root / wp::screenshot::kFolder;
            std::error_code error;
            std::filesystem::create_directories(folder, error);
            std::string url = "file:///" + utf8_of(folder.lexically_normal());
            std::replace(url.begin(), url.end(), '\\', '/');
            SDL_OpenURL(url.c_str());
        }
    });
    inset_separator(width);
    row(width, t.report_label, t.report_detail, 140.0f, 36.0f, [&] {
        if (ui::button(t.report_create, Kind::Secondary, 140.0f)) {
            create_report();
        }
    });
    if (project_.built() && project_.extracted()) {
        inset_separator(width);
        row(width, t.repair_label, t.repair_detail, 110.0f, 36.0f, [&] {
            if (ui::button(t.repair, Kind::Secondary, 110.0f, !runner_.running())) {
                repair_confirm_ = true;
            }
        });
    }
    ImGui::PopID();
    card.end();
    if (!launcher_message_.empty()) {
        ui::gap(10);
        ui::text(launcher_message_.c_str(), Font::Regular, ui::size::kDetail, launcher_message_failed_ ? p.danger : p.secondary, width);
    }
    ui::gap(28);
}

void App::repair() {
    std::error_code error;
    std::filesystem::remove_all(project_.root / "build" / "out", error);
    std::filesystem::remove_all(project_.root / "build" / kGame, error);
    set_page(Page::Game);
    install();
}

void App::repair_modal() {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    if (begin_dialog("repair", repair_confirm_)) {
        float inner = px(440) - px(48);
        int jobs = compile_jobs();
        std::string minutes = std::to_string(std::max(5, (620 + jobs - 1) / std::max(jobs, 1)));
        ui::text(t.repair_title, Font::Semibold, 17.0f, p.text);
        ui::gap(8);
        ui::text(t.repair_question, Font::Regular, ui::size::kBody, p.secondary, inner);
        ui::gap(16);
        std::string time = format(t.repair_time, minutes);
        const char* facts[] = {time.c_str(), t.repair_keeps, t.repair_playable};
        ImVec2 start = ImGui::GetCursorScreenPos();
        ImDrawList* list = ImGui::GetWindowDrawList();
        ImVec2 sizes[3];
        float height = px(14);
        for (int i = 0; i < 3; i++) {
            sizes[i] = ui::text_size(facts[i], Font::Regular, ui::size::kDetail, inner - px(52));
            height += sizes[i].y + px(14);
        }
        list->AddRectFilled(start, start + ImVec2(inner, height), p.control, px(10));
        float y = start.y + px(14);
        for (int i = 0; i < 3; i++) {
            list->AddCircleFilled(ImVec2(start.x + px(18), y + px(8)), px(3), p.accent);
            ImGui::SetCursorScreenPos(ImVec2(start.x + px(34), y));
            ui::text(facts[i], Font::Regular, ui::size::kDetail, p.text, inner - px(52));
            y += sizes[i].y + px(14);
        }
        ImGui::SetCursorScreenPos(start);
        ImGui::Dummy(ImVec2(inner, height));
        ui::gap(22);
        int choice = dialog_buttons(t.cancel, t.repair, Kind::Primary);
        if (choice != 0) {
            repair_confirm_ = false;
            ImGui::CloseCurrentPopup();
        }
        end_dialog();
        if (choice == 2) {
            repair();
        }
    }
}

void App::refresh_backups() {
    backups_ = wp::saves::list(project_.backups_folder());
    backup_sizes_.clear();
    for (const wp::saves::Backup& backup : backups_) {
        backup_sizes_.push_back(format(texts().backup_size, folder_kilobytes(backup.path)));
    }
}

void App::saves_page(float width) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    ImVec2 top = ImGui::GetCursorScreenPos();
    heading(t.saves, t.saves_intro, width - px(150));
    ImVec2 after = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(top.x + width - px(140), top.y));
    if (ui::button(t.open_folder, Kind::Secondary, 140.0f)) {
        std::error_code error;
        std::filesystem::create_directories(project_.backups_folder(), error);
        std::string url = "file:///" + utf8_of(project_.backups_folder().lexically_normal());
        std::replace(url.begin(), url.end(), '\\', '/');
        SDL_OpenURL(url.c_str());
    }
    ImGui::SetCursorScreenPos(after);
    dolphin_section(width);
    Card card(width);
    if (backups_.empty()) {
        bool disabled = value("saves.backups") == "0";
        ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(at + ImVec2(px(18), px(18)));
        ui::text(disabled ? t.saves_disabled : t.saves_empty, Font::Regular, ui::size::kBody, p.secondary, width - px(36));
        ui::gap(18);
    }
    for (size_t i = 0; i < backups_.size(); i++) {
        if (i > 0) {
            inset_separator(width);
        }
        ImGui::PushID(static_cast<int>(i));
        std::string date = backup_date(backups_[i].name);
        row(width, date.c_str(), backup_sizes_[i].c_str(), 154.0f, 36.0f, [&] {
            TrashIcon icon = trash_icon(SDL_GetRenderer(window_), static_cast<int>(px(20)));
            auto texture = [](SDL_Texture* value) { return ImTextureRef(static_cast<ImTextureID>(reinterpret_cast<intptr_t>(value))); };
            if (icon.lid && icon.body && ui::trash_button("delete", texture(icon.lid), texture(icon.body))) {
                delete_index_ = static_cast<int>(i);
            }
            ImGui::SameLine(0.0f, px(8));
            if (ui::button(t.restore, Kind::Secondary, 110.0f)) {
                restore_index_ = static_cast<int>(i);
            }
        });
        ImGui::PopID();
    }
    card.end();
    if (!saves_message_.empty()) {
        ui::gap(14);
        ui::text(saves_message_.c_str(), Font::Regular, ui::size::kDetail, p.secondary, width);
    }
}

void App::restore_modal() {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    if (begin_dialog("restore", restore_index_ >= 0)) {
        if (restore_index_ < 0 || restore_index_ >= static_cast<int>(backups_.size())) {
            restore_index_ = -1;
            ImGui::CloseCurrentPopup();
        } else {
            const wp::saves::Backup backup = backups_[static_cast<size_t>(restore_index_)];
            std::string date = backup_date(backup.name);
            float inner = px(440) - px(48);
            ui::text(t.restore_title, Font::Semibold, 17.0f, p.text);
            ui::gap(8);
            ui::text(format(t.restore_question, date).c_str(), Font::Regular, ui::size::kBody, p.secondary, inner);
            ui::gap(24);
            int choice = dialog_buttons(t.cancel, t.restore, Kind::Primary);
            if (choice == 1) {
                restore_index_ = -1;
                ImGui::CloseCurrentPopup();
            }
            if (choice == 2) {
                int keep = std::atoi(value("saves.backups").c_str());
                wp::saves::Outcome outcome = wp::saves::restore(project_.nand_folder(), project_.backups_folder(), backup, keep, std::time(nullptr));
                switch (outcome.result) {
                case wp::saves::Result::Created:
                    saves_message_ = format(t.restore_done, date);
                    break;
                case wp::saves::Result::Unchanged:
                    saves_message_ = format(t.restore_unchanged, date);
                    break;
                default:
                    saves_message_ = format(t.restore_failed, outcome.message);
                    break;
                }
                restore_index_ = -1;
                refresh_backups();
                ImGui::CloseCurrentPopup();
            }
        }
        end_dialog();
    }
}

void App::delete_modal() {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    if (begin_dialog("delete_backup", delete_index_ >= 0)) {
        if (delete_index_ < 0 || delete_index_ >= static_cast<int>(backups_.size())) {
            delete_index_ = -1;
            ImGui::CloseCurrentPopup();
        } else {
            const wp::saves::Backup backup = backups_[static_cast<size_t>(delete_index_)];
            std::string date = backup_date(backup.name);
#ifdef _WIN32
            const char* question = t.saves_delete_question;
#else
            const char* question = t.saves_delete_permanent;
#endif
            ui::text(t.saves_delete_title, Font::Semibold, 17.0f, p.text);
            ui::gap(8);
            ui::text(format(question, date).c_str(), Font::Regular, ui::size::kBody, p.secondary, px(440) - px(48));
            ui::gap(24);
            int choice = dialog_buttons(t.cancel, t.saves_delete, Kind::Accent);
            if (choice == 2) {
                saves_message_ = format(discard(backup.path) ? t.saves_deleted : t.saves_delete_failed, date);
                refresh_backups();
            }
            if (choice != 0) {
                delete_index_ = -1;
                ImGui::CloseCurrentPopup();
            }
        }
        end_dialog();
    }
}

void App::controls_page(float width) {
    const Texts& t = texts();
    ImVec2 top = ImGui::GetCursorScreenPos();
    heading(t.controls, t.bindings_summary, width - px(180));
    ImVec2 after = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(top.x + width - px(170), top.y));
    if (ui::button(t.controls_reset, Kind::Secondary, 170.0f)) {
        reset_bindings();
    }
    ImGui::SetCursorScreenPos(after);
    bindings_section(width);
    if (bindings_device_ == 1) {
        other_keys_section(width);
    }
    gamepads_section(width);
    tester_section(width);
    wiimotes_section(width);
}

namespace {

std::string plain_markdown(const std::string& line) {
    std::string out;
    for (size_t i = 0; i < line.size(); i++) {
        if (line.compare(i, 2, "**") == 0) {
            i++;
        } else if (line[i] == '`') {
        } else if (line[i] == '[' && line.find("](", i) != std::string::npos && line.find(')', line.find("](", i)) != std::string::npos) {
            size_t middle = line.find("](", i);
            out += line.substr(i + 1, middle - i - 1);
            i = line.find(')', middle);
        } else {
            out += line[i];
        }
    }
    return out;
}

void markdown_body(std::string_view body, float width) {
    const ui::Palette& p = ui::palette();
    size_t position = 0;
    bool blank = true;
    while (position < body.size()) {
        size_t end = body.find('\n', position);
        std::string line(body.substr(position, end == std::string_view::npos ? std::string_view::npos : end - position));
        position = end == std::string_view::npos ? body.size() : end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        if (line.empty()) {
            if (!blank) {
                ui::gap(6);
            }
            blank = true;
            continue;
        }
        blank = false;
        if (line == "---") {
            ui::gap(4);
            ui::separator(width);
            ui::gap(8);
            continue;
        }
        size_t level = 0;
        while (level < line.size() && line[level] == '#') {
            level++;
        }
        if (level > 0 && level < line.size() && line[level] == ' ') {
            ui::gap(level == 1 ? 6 : 4);
            ui::text(plain_markdown(line.substr(level + 1)).c_str(), Font::Semibold, level == 1 ? ui::size::kLead : ui::size::kBody, p.text, width);
            ui::gap(4);
            continue;
        }
        float indent = 0.0f;
        std::string text = line;
        if (text.rfind("> ", 0) == 0) {
            text = text.substr(2);
            if (text.rfind("[!", 0) == 0) {
                continue;
            }
            indent = 14.0f;
        }
        size_t spaces = text.find_first_not_of(' ');
        if (spaces != std::string::npos && text.compare(spaces, 2, "- ") == 0) {
            indent += 14.0f + static_cast<float>(spaces) * 5.0f;
            text = "\xE2\x80\xA2 " + text.substr(spaces + 2);
        }
        text = plain_markdown(text);
        if (indent > 0.0f) {
            ImGui::Indent(px(indent));
        }
        ui::text(text.c_str(), Font::Regular, ui::size::kDetail, p.text, width - px(indent));
        if (indent > 0.0f) {
            ImGui::Unindent(px(indent));
        }
        ui::gap(2);
    }
}

}

void App::licenses_page(float width, float height) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    ImVec2 start = ImGui::GetCursorScreenPos();
    heading(t.licenses, t.licenses_intro, width);
    const License licenses[] = {
        {"license_project", t.license_project}, {"license_notices", t.license_notices}, {"license_sdl", "SDL 3"},
        {"license_imgui", "Dear ImGui"},        {"license_nunito", "Nunito"},            {"license_fredoka", "Fredoka"},
        {"license_winpthreads", "mingw-w64 winpthreads"},
        {"license_gcc", t.license_runtime},
    };
    float list_width = 210.0f;
    float room = start.y + height - ImGui::GetCursorScreenPos().y;
    ImGui::BeginGroup();
    for (int i = 0; i < static_cast<int>(std::size(licenses)); i++) {
        ImGui::PushID(i);
        if (ui::list_item(licenses[i].name, license_ == i, list_width)) {
            license_ = i;
        }
        ImGui::PopID();
        ui::gap(2);
    }
    ImGui::EndGroup();
    ImGui::SameLine(0, px(20));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(20), px(18)));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(14));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.surface);
    ImGui::BeginChild(license_ + 500, ImVec2(width - px(list_width) - px(20), room), ImGuiChildFlags_AlwaysUseWindowPadding);
    std::string_view body = blob(licenses[license_].blob);
    if (std::strcmp(licenses[license_].blob, "license_notices") == 0) {
        markdown_body(body, width - px(list_width) - px(60));
    } else {
        ui::push_font(Font::Regular, ui::size::kDetail);
        ImGui::PushStyleColor(ImGuiCol_Text, p.text);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(body.data(), body.data() + body.size());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ui::pop_font();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
}

void App::choose_disc() {
    static const SDL_DialogFileFilter filter[] = {{nullptr, "iso;wbfs;rvz;ciso;wia;gcm"}};
    static std::string name;
    name = texts().disc_filter;
    SDL_DialogFileFilter filters[] = {{name.c_str(), filter[0].pattern}};
    std::string start = disc_.empty() ? utf8_of(project_.game_folder()) : utf8_of(path_from(disc_).parent_path());
    SDL_ShowOpenFileDialog(
        [](void* self, const char* const* files, int) {
            if (files && files[0]) {
                App* app = static_cast<App*>(self);
                std::lock_guard<std::mutex> lock(app->picked_mutex_);
                app->picked_disc_ = files[0];
            }
            wake_main_loop();
        },
        this, window_, filters, 1, start.c_str(), false);
}

bool App::use_version_now(const std::string& id) {
    return project_.switch_version(id);
}

void App::add_on_start(const std::string& disc) {
    started_ = true;
    std::lock_guard<std::mutex> lock(picked_mutex_);
    picked_added_disc_ = disc;
}

void App::choose_added_disc() {
    static const SDL_DialogFileFilter filter[] = {{nullptr, "iso;wbfs;rvz;ciso;wia;gcm"}};
    static std::string name;
    name = texts().disc_filter;
    SDL_DialogFileFilter filters[] = {{name.c_str(), filter[0].pattern}};
    std::string start = disc_.empty() ? utf8_of(project_.game_folder()) : utf8_of(path_from(disc_).parent_path());
    SDL_ShowOpenFileDialog(
        [](void* self, const char* const* files, int) {
            if (files && files[0]) {
                App* app = static_cast<App*>(self);
                std::lock_guard<std::mutex> lock(app->picked_mutex_);
                app->picked_added_disc_ = files[0];
            }
            wake_main_loop();
        },
        this, window_, filters, 1, start.c_str(), false);
}

void App::switch_version(const std::string& id) {
    if (runner_.running()) {
        return;
    }
    versions_failed_ = !project_.switch_version(id);
    versions_message_ = versions_failed_ ? texts().version_switch_failed : "";
    disc_line_.clear();
    std::error_code error;
    if (!versions_failed_ && (!project_.packaged || !std::filesystem::exists(project_.installed_executable(), error))) {
        set_page(Page::Game);
        install();
    }
}

void App::versions_section(float width) {
    if (!project_.extracted()) {
        return;
    }
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    ui::text(t.versions_title, Font::Semibold, ui::size::kDetail, p.secondary);
    ui::gap(10);
    Card card(width);
    std::string active = project_.disc_id();
    std::string active_label = active + "  ·  " + region_name(active);
    row(width, active_label.c_str(), t.versions_detail, 110.0f, 20.0f, [&] {
        ImVec2 size = ui::text_size(t.version_active, Font::Semibold, ui::size::kDetail, px(110));
        ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() + ImVec2(std::round((px(110) - size.x) * 0.5f), std::round((px(20) - size.y) * 0.5f)));
        ui::text(t.version_active, Font::Semibold, ui::size::kDetail, p.secondary);
    });
    for (const std::string& id : project_.stored_versions()) {
        inset_separator(width);
        std::string label = id + "  ·  " + region_name(id);
        std::error_code error;
        bool built = std::filesystem::exists(project_.versions_folder() / id / "bin", error);
        ImGui::PushID(id.c_str());
        row(width, label.c_str(), built ? "" : t.version_needs_build, 110.0f, 36.0f, [&] {
            if (ui::button(t.version_use, Kind::Secondary, 110.0f, !runner_.running())) {
                switch_version(id);
            }
        });
        ImGui::PopID();
    }
    inset_separator(width);
    row(width, t.version_add, t.version_add_detail, 110.0f, 36.0f, [&] {
        if (ui::button(t.choose, Kind::Secondary, 110.0f, !runner_.running())) {
            choose_added_disc();
        }
    });
    card.end();
    if (!versions_message_.empty()) {
        ui::gap(10);
        ui::text(versions_message_.c_str(), Font::Regular, ui::size::kDetail, versions_failed_ ? p.danger : p.secondary, width);
    }
    ui::gap(28);
}

void App::gamepads_section(float width) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    ui::text(t.gamepads_title, Font::Semibold, ui::size::kDetail, p.secondary);
    ui::gap(10);
    Card card(width);
    int count = 0;
    SDL_JoystickID* pads = gamepads(count);
    if (count == 0) {
        row(width, t.gamepads_none, "", 0.0f, 0.0f, [] {});
    }
    std::string ignored = value("input.ignored_gamepads");
    std::string players = value("input.gamepad_players");
    std::vector<std::string> keys;
    for (int i = 0; i < count && i < 8; i++) {
        const char* name = SDL_GetGamepadNameForID(pads[i]);
        int ordinal = 0;
        for (int earlier = 0; earlier < i; earlier++) {
            const char* other = SDL_GetGamepadNameForID(pads[earlier]);
            if (name && other && std::strcmp(name, other) == 0) {
                ordinal++;
            }
        }
        keys.push_back(wp::padmap::device_key(name ? name : "?", ordinal));
    }
    std::vector<int> plan = wp::padmap::plan_slots(keys, std::vector<int>(keys.size(), -1), ignored, players, value("input.player1_keyboard_only") == "1");
    for (int i = 0; i < count && i < 8; i++) {
        if (i > 0) {
            inset_separator(width);
        }
        const char* name = SDL_GetGamepadNameForID(pads[i]);
        const std::string& key = keys[static_cast<size_t>(i)];
        bool used = !wp::padmap::listed(ignored, key);
        int wanted = wp::padmap::assigned(players, key);
        int slot = plan[static_cast<size_t>(i)] + 1;
        std::string player = std::string(wp::ui::label("pad.player")) + " " + std::to_string(slot);
        std::string choice = !used ? std::string() : wanted > 0 ? player : std::string(wp::ui::label("pad.player_auto")) + (slot > 0 ? " (" + std::to_string(slot) + ")" : std::string());
        ImGui::PushID(i);
        row(width, name ? name : "?", wp::ui::label("pad.use"), 204.0f, 36.0f, [&] {
            if (used) {
                if (ui::button(choice.c_str(), Kind::Secondary, 150.0f, true)) {
                    store("input.gamepad_players", wp::padmap::assign(players, key, wanted >= 4 ? 0 : wanted + 1));
                }
            } else {
                ImGui::Dummy(ImVec2(px(150), 1.0f));
            }
            ImGui::SameLine(0.0f, px(12));
            ImGui::SetCursorScreenPos(ImGui::GetCursorScreenPos() + ImVec2(0, px(6)));
            if (ui::toggle("use", used)) {
                store("input.ignored_gamepads", wp::padmap::toggled(ignored, key));
            }
        });
        ImGui::PopID();
    }
    SDL_free(pads);
    card.end();
    ui::gap(28);
}

void App::wiimotes_section(float width) {
    static const bool supported = wiimote_pairing_supported();
    if (!supported) {
        return;
    }
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    ui::text(t.wiimotes_title, Font::Semibold, ui::size::kDetail, p.secondary);
    ui::gap(10);
    Card card(width);
    int state = pair_state_;
    row(width, t.wiimote_pair_label, t.wiimote_pair_detail, 150.0f, 36.0f, [&] {
        if (ui::button(state == 1 ? t.wiimote_searching : t.wiimote_pair, Kind::Secondary, 150.0f, state != 1)) {
            if (pair_thread_.joinable()) {
                pair_thread_.join();
            }
            pair_state_ = 1;
            pair_thread_ = std::thread([this] {
                pair_count_ = pair_wiimotes();
                pair_state_ = 2;
                wake_main_loop();
            });
        }
    });
    if (state == 2) {
        inset_separator(width);
        std::string result = pair_count_ > 0 ? format(t.wiimote_paired, std::to_string(pair_count_.load())) : std::string(t.wiimote_none);
        row(width, result.c_str(), "", 0.0f, 0.0f, [] {});
    }
    static const bool access = wiimote_access_supported();
    if (access) {
        inset_separator(width);
        row(width, t.wiimote_access_label, access_result_ == 0 ? t.wiimote_access_detail : access_result_ == 1 ? t.wiimote_access_done : t.wiimote_access_failed,
            150.0f, 36.0f, [&] {
                if (ui::button(t.wiimote_access, Kind::Secondary, 150.0f)) {
                    access_result_ = grant_wiimote_access() ? 1 : 2;
                }
            });
    }
    card.end();
    ui::gap(28);
}

std::string App::report_text() {
    std::ostringstream out;
    std::string id = project_.disc_id();
    out << "Wii Party Recomp report\n\n";
    out << "Launcher: " << WP_LAUNCHER_VERSION << " (build " << WP_LAUNCHER_BUILD << "), files " << stored_revision(project_.root) << "\n";
    out << "Platform: " << SDL_GetPlatform() << ", " << SDL_GetNumLogicalCPUCores() << " logical cores, " << SDL_GetSystemRAM() << " MB RAM\n";
    out << "Disc: " << (id.empty() ? "(not extracted)" : id + " " + region_name(id)) << "\n";
    for (const std::string& stored : project_.stored_versions()) {
        out << "Other disc version: " << stored << "\n";
    }
    out << "Install folder: " << utf8_of(project_.root) << "\n";
    out << "Game built: " << (project_.built() ? "yes" : "no") << "\n";
    if (project_.built()) {
        out << "Game files: " << (project_.outdated() ? "outdated, the game must be rebuilt" : "up to date") << " (built from " << stored_revision(project_.root) << ")\n";
    }
    int count = 0;
    SDL_JoystickID* pads = gamepads(count);
    for (int i = 0; i < count; i++) {
        const char* name = SDL_GetGamepadNameForID(pads[i]);
        out << "Gamepad " << i + 1 << ": " << (name ? name : "?") << "\n";
    }
    SDL_free(pads);
    out << "\n--- system ---\n";
    for (const auto& line : diagnostics()) {
        out << line.first << ": " << line.second << "\n";
    }
    out << "\n--- settings ---\n" << tail_of(project_.game_folder() / "settings.ini", 400);
    out << "\n--- first errors of the last install ---\n" << first_errors_of(project_.root / "build" / "install.log");
    out << "\n--- last install (end) ---\n" << tail_of(project_.root / "build" / "install.log", 200);
    out << "\n--- last game session (end) ---\n" << tail_of(project_.root / "logs" / "game.log", 400);
    std::string text = out.str();
    Redaction counts = redact_personal_data(text, utf8_of(project_.root));
    text += "\n--- privacy ---\n";
    text += "Replaced in this report: the install folder by <install> (" + std::to_string(counts.install) + "), the Windows profile folder by %USERPROFILE% (" +
            std::to_string(counts.profile) + "), the Windows user name by <user> (" + std::to_string(counts.user_name) + "), the short 8.3 form of the profile folder and user name (" +
            std::to_string(counts.short_form) + ").\n";
    text += "Not replaced: the computer name, Mii names, gamepad names, the names of folders inside the install (texture packs, backups), any other folder you chose, and the "
            "hardware names. Read the report before sharing it.\n";
    return text;
}

bool App::write_report(std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::path folder = project_.root / "reports";
    std::filesystem::create_directories(folder, error);
    std::time_t now = std::time(nullptr);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", std::localtime(&now));
    path = folder / (std::string("report-") + stamp + ".txt");
    std::ofstream out(path, std::ios::binary);
    out << report_text();
    out.close();
    return static_cast<bool>(out);
}

std::string App::determinism_summary(const DeterminismResult& result) {
    const Texts& t = texts();
    switch (result.status) {
    case DeterminismResult::Status::Match:
        return format(t.det_match, std::to_string(result.compared));
    case DeterminismResult::Status::Diverged:
        return format(t.det_diverged, std::to_string(result.diverged_index), std::to_string(result.diverged_retrace));
    case DeterminismResult::Status::NoReference:
        return t.det_none;
    case DeterminismResult::Status::Error:
        break;
    }
    return format(t.det_error, result.detail);
}

std::string App::determinism_report(const DeterminismResult& result) {
    std::ostringstream out;
    const char* names[] = {"match", "diverged", "no reference", "error"};
    out << "Wii Party Recomp determinism check\n\n";
    out << "Result: " << names[static_cast<int>(result.status)] << "\n";
    out << "Launcher: " << WP_LAUNCHER_VERSION << " (build " << WP_LAUNCHER_BUILD << "), files " << stored_revision(project_.root) << "\n";
    out << "Platform: " << SDL_GetPlatform() << ", " << SDL_GetNumLogicalCPUCores() << " logical cores, " << SDL_GetSystemRAM() << " MB RAM\n";
    out << "Disc: " << result.disc_id << ", profile hash " << result.disc_hash << "\n";
    out << "Game build: " << result.fingerprint << "\n";
    if (!result.reference_fingerprint.empty()) {
        out << "Reference build: " << result.reference_fingerprint << "\n";
    }
    out << "Exit code: " << result.exit_code << ", " << static_cast<int>(result.seconds) << " seconds\n";
    if (result.status == DeterminismResult::Status::Diverged) {
        out << "First difference: checkpoint " << result.diverged_index << " of " << result.expected << ", retrace " << result.diverged_retrace << ", expected " << result.expected_hash
            << ", got " << result.actual_hash << "\n";
    } else if (result.status == DeterminismResult::Status::Match) {
        out << "Compared: " << result.compared << " of " << result.expected << " checkpoints\n";
    }
    if (!result.detail.empty()) {
        out << "Detail: " << result.detail << "\n";
    }
    out << "\n--- checkpoints (retrace, hash) ---\n" << determinism_samples_text(result);
    out << "\n--- end of the game log ---\n" << result.log_tail;
    std::string text = out.str();
    Redaction counts = redact_personal_data(text, utf8_of(project_.root));
    text += "\n--- privacy ---\nReplaced in this report: the install folder by <install> (" + std::to_string(counts.install) + "), the Windows profile folder by %USERPROFILE% (" +
            std::to_string(counts.profile) + "), the Windows user name by <user> (" + std::to_string(counts.user_name) + "). Read it before sharing it.\n";
    return text;
}

bool App::write_determinism_report(const DeterminismResult& result, std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::path folder = project_.root / "reports";
    std::filesystem::create_directories(folder, error);
    std::time_t now = std::time(nullptr);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", std::localtime(&now));
    path = folder / (std::string("determinism-") + stamp + ".txt");
    std::ofstream out(path, std::ios::binary);
    out << determinism_report(result);
    out.close();
    return static_cast<bool>(out);
}

void App::start_determinism_check() {
    if (check_state_ != 0 && check_state_ != 2) {
        return;
    }
    if (check_thread_.joinable()) {
        check_thread_.join();
    }
    check_state_ = 1;
    check_percent_ = 0;
    check_cancel_ = false;
    check_copied_ = false;
    std::filesystem::path root = project_.root;
    std::filesystem::path executable = project_.executable();
    std::string disc = project_.disc_id();
    check_thread_ = std::thread([this, root, executable, disc] {
        DeterminismResult result = run_determinism_check(root, executable, disc, check_percent_, check_cancel_);
        {
            std::lock_guard<std::mutex> lock(check_mutex_);
            check_result_ = result;
        }
        check_state_ = 2;
        wake_main_loop();
    });
}

int App::determinism_check_cli() {
    std::atomic<int> percent{0};
    std::atomic<bool> cancel{false};
    DeterminismResult result = run_determinism_check(project_.root, project_.executable(), project_.disc_id(), percent, cancel);
    std::filesystem::path path;
    bool written = write_determinism_report(result, path);
    std::puts(determinism_summary(result).c_str());
    if (written) {
        std::puts(utf8_of(path).c_str());
    }
    switch (result.status) {
    case DeterminismResult::Status::Match:
        return 0;
    case DeterminismResult::Status::Diverged:
        return 1;
    case DeterminismResult::Status::NoReference:
        return 3;
    case DeterminismResult::Status::Error:
        break;
    }
    return 2;
}

int App::write_diagnostics() {
    std::filesystem::path path;
    bool written = write_report(path);
    std::puts(written ? utf8_of(path).c_str() : "the report could not be written");
    return written ? 0 : 1;
}

void App::create_report() {
    const Texts& t = texts();
    std::filesystem::path path;
    std::filesystem::path folder = project_.root / "reports";
    launcher_message_failed_ = !write_report(path);
    launcher_message_ = format(t.report_done, utf8_of(path.filename()));
    SDL_OpenURL(folder_url(folder).c_str());
}

void App::textures_page(float width) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    std::filesystem::path load = project_.game_folder() / "textures" / "load";
    std::filesystem::path off = project_.game_folder() / "textures" / "disabled";
    ImVec2 top = ImGui::GetCursorScreenPos();
    heading(t.page_textures, t.textures_intro, width - px(150));
    ImVec2 after = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(top.x + width - px(140), top.y));
    if (ui::button(t.open_folder, Kind::Secondary, 140.0f)) {
        std::error_code error;
        std::filesystem::create_directories(load, error);
        SDL_OpenURL(folder_url(load).c_str());
        packs_dirty_ = true;
    }
    ImGui::SetCursorScreenPos(after);
    if (packs_dirty_) {
        packs_dirty_ = false;
        packs_.clear();
        std::error_code error;
        for (const auto& [folder, enabled] : {std::pair{load, true}, std::pair{off, false}}) {
            for (const auto& entry : std::filesystem::directory_iterator(folder, error)) {
                if (!entry.is_directory(error)) {
                    continue;
                }
                TexturePack pack;
                pack.name = utf8_of(entry.path().filename());
                pack.enabled = enabled;
                for (auto it = std::filesystem::recursive_directory_iterator(entry.path(), error); !error && it != std::filesystem::recursive_directory_iterator();
                     it.increment(error)) {
                    if (it->is_regular_file(error)) {
                        pack.files++;
                        pack.bytes += it->file_size(error);
                    }
                }
                packs_.push_back(pack);
            }
        }
        std::sort(packs_.begin(), packs_.end(), [](const TexturePack& a, const TexturePack& b) { return a.name < b.name; });
    }
    if (value("video.custom_textures") == "0") {
        ui::text(t.textures_off, Font::Regular, ui::size::kDetail, p.secondary, width);
        ui::gap(14);
    }
    if (packs_.empty()) {
        empty_card(width, t.textures_empty);
        return;
    }
    Card card(width);
    for (size_t i = 0; i < packs_.size(); i++) {
        if (i > 0) {
            inset_separator(width);
        }
        TexturePack& pack = packs_[i];
        char size[32];
        std::snprintf(size, sizeof(size), "%.1f MB", static_cast<double>(pack.bytes) / (1024.0 * 1024.0));
        std::string detail = format(t.textures_files, std::to_string(pack.files), size);
        ImGui::PushID(static_cast<int>(i));
        row(width, pack.name.c_str(), detail.c_str(), 42.0f, 24.0f, [&] {
            if (ui::toggle("toggle", pack.enabled)) {
                std::error_code error;
                std::filesystem::path from = (pack.enabled ? load : off) / path_from(pack.name);
                std::filesystem::path to = (pack.enabled ? off : load) / path_from(pack.name);
                std::filesystem::create_directories(to.parent_path(), error);
                std::filesystem::rename(from, to, error);
                packs_dirty_ = true;
            }
        });
        ImGui::PopID();
    }
    card.end();
}

void App::choose_folder() {
    std::string start = utf8_of(project_.root.parent_path());
    SDL_ShowOpenFolderDialog(
        [](void* self, const char* const* files, int) {
            if (files && files[0]) {
                App* app = static_cast<App*>(self);
                std::lock_guard<std::mutex> lock(app->picked_mutex_);
                app->picked_folder_ = files[0];
            }
            wake_main_loop();
        },
        this, window_, start.c_str(), false);
}

void App::install(bool adding) {
    const Texts& t = texts();
    if (runner_.running()) {
        return;
    }
    if (!project_.extracted() && disc_.empty()) {
        result_ = t.choose_disc_first;
        return;
    }
    if (adding && add_disc_.empty()) {
        return;
    }
    if (project_.root.native().size() > kLongestRoot) {
        result_ = t.path_too_long;
        return;
    }
    double free = project_.free_gigabytes();
    if (free >= 0.0 && free < project_.needed_gigabytes()) {
        result_ = format(t.space_short, gigabytes(project_.needed_gigabytes()), gigabytes(free));
        return;
    }
    while (background().estimating) {
        SDL_Delay(20);
    }
    log_.clear();
    result_.clear();
    outcome_ = Outcome::None;
    last_step_ = -1;
    std::error_code error;
    std::filesystem::create_directories(project_.root, error);
    if (project_.packaged) {
        // From the start, so that a half-done install can be removed too.
        place_uninstaller(project_.root);
    }
    std::vector<ToolStatus> tools = toolchain_.inspect();
    for (const ToolStatus& tool : tools) {
        log_.push_back(tool.bundled  ? format(t.tool_bundled, tool.program, tool.version)
                       : tool.usable ? format(t.tool_ready, tool.program, tool.version)
                                     : format(t.tool_to_download, tool.program));
    }
    int jobs = compile_jobs();
    log_.push_back(format(t.compile_jobs, std::to_string(jobs)));
    std::vector<Step> steps;
    if (project_.packaged) {
        Step prepare;
        prepare.title = t.step_prepare;
        std::filesystem::path root = project_.root;
        prepare.action = [root](std::string& message) { return extract_payload(root, message); };
        steps.push_back(prepare);
    }
    for (Step& step : toolchain_.preparation(tools, pref("offline") == "1")) {
        steps.push_back(std::move(step));
    }
    std::string python = toolchain_.python();
    Project project = project_;
    auto program = [&](const char* title, std::string name, std::vector<std::string> arguments, float weight) {
        Step step;
        step.title = title;
        step.program = std::move(name);
        step.arguments = std::move(arguments);
        step.weight = weight;
        steps.push_back(step);
    };
    std::string disc = adding ? add_disc_ : disc_;
    Step verify;
    verify.title = t.step_verify_disc;
    verify.skip = [project, adding] { return !adding && project.extracted(); };
    verify.action = [disc](std::string& message) {
        std::string output = capture("nodtool", {"--no-color", "verify", disc});
        if (output.find("\xE2\x9D\x8C") != std::string::npos) {
            message = texts().disc_damaged;
            return false;
        }
        size_t found = output.find("Redump: ");
        if (found == std::string::npos) {
            message = texts().disc_unknown;
        } else {
            size_t end = output.find_first_of("\r\n", found);
            message = format(texts().disc_verified, output.substr(found + 8, end == std::string::npos ? std::string::npos : end - found - 8));
        }
        return true;
    };
    steps.push_back(verify);
    std::string incoming = std::string("games/") + kGame + "/versions/incoming";
    program(t.step_extract, "nodtool", {"extract", disc, adding ? incoming : std::string("games/") + kGame + "/extracted"}, 2.0f);
    steps.back().skip = [project, adding] { return !adding && project.extracted(); };
    Step supported;
    supported.title = t.step_verify_disc;
    supported.action = [project, adding](std::string& message) {
        std::filesystem::path folder = adding ? project.versions_folder() / "incoming" : project.extracted_folder();
        std::set<std::string> supported_hashes = supported_dol_hashes(project.root);
        std::error_code missing;
        if (read_disc_id(folder).empty()) {
            if (adding) {
                std::error_code removed;
                std::filesystem::remove_all(project.versions_folder() / "incoming", removed);
            }
            message = texts().disc_id_invalid;
            return false;
        }
        if (supported_hashes.empty() || !std::filesystem::exists(folder / "sys" / "main.dol", missing) || supported_hashes.count(sha256_of(folder / "sys" / "main.dol")) != 0) {
            return true;
        }
        std::error_code error;
        if (adding) {
            std::filesystem::remove_all(project.versions_folder() / "incoming", error);
        }
        message = format(texts().disc_unsupported, read_disc_id(folder));
        return false;
    };
    steps.push_back(supported);
    if (adding) {
        std::error_code stale;
        std::filesystem::remove_all(project_.versions_folder() / "incoming", stale);
        Step change;
        change.title = t.step_switch_version;
        change.action = [project](std::string& message) {
            std::filesystem::path incoming_folder = project.versions_folder() / "incoming";
            std::string id = read_disc_id(incoming_folder);
            std::error_code error;
            if (id.empty()) {
                std::filesystem::remove_all(incoming_folder, error);
                message = texts().disc_id_invalid;
                return false;
            }
            if (id == project.disc_id()) {
                std::filesystem::remove_all(incoming_folder, error);
                message = texts().version_already;
                return true;
            }
            std::filesystem::path target = project.versions_folder() / id;
            if (std::filesystem::exists(target / "extracted", error)) {
                std::filesystem::remove_all(incoming_folder, error);
            } else {
                std::filesystem::create_directories(target, error);
                std::filesystem::rename(incoming_folder, target / "extracted", error);
            }
            if (!project.switch_version(id)) {
                message = texts().version_switch_failed;
                return false;
            }
            return true;
        };
        steps.push_back(change);
    }
    std::vector<std::string> sdl_arguments = {"tools/fetch_sdl.py"};
    std::filesystem::path sdl_archive = launcher_path().parent_path() / "tools" / "sdl3" / "SDL3-devel-3.4.16-mingw.tar.gz";
    std::error_code absent;
    if (std::filesystem::exists(sdl_archive, absent)) {
        sdl_arguments.push_back("--archive");
        sdl_arguments.push_back(utf8_of(sdl_archive));
    }
    if (pref("offline") == "1") {
        sdl_arguments.push_back("--offline");
    }
    program(t.step_sdl, python, sdl_arguments, 1.0f);
    program(t.step_unpack, python, {"recompiler/unpack_rels.py"}, 1.0f);
    program(t.step_dol, python, {"recompiler/recomp.py"}, 1.0f);
    program(t.step_modules, python, {"recompiler/recomp_rel.py", "--all"}, 3.0f);
    program(t.step_links, python, {"recompiler/recomp.py"}, 1.0f);
    program(t.step_module_calls, python, {"recompiler/recomp_rel.py", "--all"}, 3.0f);
    program(t.step_dsp, python, {"recompiler/dsp/recomp_dsp.py"}, 1.0f);
    auto translated = std::make_shared<int>(-1);
    for (size_t i = steps.size() - 6; i < steps.size(); i++) {
        steps[i].skip = [project, translated] {
            if (*translated < 0) {
                *translated = project.translation_current() ? 1 : 0;
            }
            return *translated == 1;
        };
    }
    std::vector<std::string> configure = {"-S", ".", "-B", "build/out", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", std::string("-DWP_GAME=") + kGame};
#ifndef _WIN32
    configure.push_back("-DWP_REQUIRE_SDL3=ON");
    configure.push_back(pref("offline") == "1" ? "-DWP_FETCH_SDL3=OFF" : "-DWP_FETCH_SDL3=ON");
#endif
    program(t.step_configure, "cmake", configure, 1.0f);
    program(t.step_compile, "cmake", {"--build", "build/out", "--parallel", std::to_string(jobs), "--target", kGame}, 24.0f);
    progress_view_ = true;
    show_details_ = false;
    ui::set_value(ImHashStr("install-progress"), 0.0f);
    runner_.start(std::move(steps), project_.root, [] { wake_main_loop(); });
    was_running_ = true;
}

void App::finish_install() {
    const Texts& t = texts();
    RunnerView view = runner_.view();
    outcome_ = view.outcome;
    runner_.take_output(log_);
    if (outcome_ == Outcome::Success) {
        std::error_code error;
        for (const char* test : {"lifted_tests", "runtime_tests", "translator_tests"}) {
            std::filesystem::path built = project_.root / "build" / "out" / test;
            std::filesystem::remove(built, error);
            std::filesystem::remove(built.concat(".exe"), error);
        }
        progress_view_ = false;
        result_ = t.build_finished;
        background().minutes = 0;
        disc_line_.clear();
        project_.store_translation_stamp();
        if (project_.packaged) {
            std::string message;
            swap_pending_ = !project_.install_game(message);
            if (swap_pending_) {
                result_ = t.swap_pending;
            }
        }
    } else {
        show_details_ = outcome_ == Outcome::Failure;
        result_ = outcome_ == Outcome::Cancelled ? t.build_cancelled : t.build_failed;
    }
    std::error_code log_error;
    std::filesystem::create_directories(project_.root / "build", log_error);
    std::ofstream file(project_.root / "build" / "install.log", std::ios::binary | std::ios::trunc);
    for (const std::string& line : log_) {
        file << line << '\n';
    }
    file.close();
    if (install_mode_) {
        quit_ = true;
        exit_code_ = outcome_ == Outcome::Success ? 0 : 1;
    }
}

void App::play() {
    bool building = runner_.running();
    std::error_code logs;
    std::filesystem::create_directories(project_.root / "logs", logs);
    SDL_setenv_unsafe("WP_LOG_FILE", "logs/game.log", 1);
    if (swap_pending_ && !building) {
        std::string error;
        swap_pending_ = !project_.install_game(error);
    }
#ifndef _WIN32
    std::filesystem::permissions(project_.executable(), std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec | std::filesystem::perms::others_exec,
                                 std::filesystem::perm_options::add, logs);
#endif
    if (!start_detached(utf8_of(project_.executable()), project_.root)) {
        result_ = texts().start_failed;
        outcome_ = Outcome::Failure;
        return;
    }
    if (!building) {
        quit_ = true;
    }
}

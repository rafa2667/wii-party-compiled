// Uninstaller of Wii Party Compiled (Windows only).
//
// It removes what the launcher creates: the install folder, its settings, the shortcuts, the firewall rules and the launcher.
// Folders are only touched if they carry the marks of an install, inside them only the names the launcher uses are deleted,
// links are never followed and disc images are never deleted.
//
//   --dry-run <file>   writes what would be deleted, and deletes nothing
//   --quiet            no questions (tests); the firewall rules are left alone
//   --keep             with --quiet: keeps the saves, Miis, settings and screenshots
// WP_UNINSTALL_SANDBOX=<folder> replaces AppData, the desktop and the start menu by folders inside that one (tests).

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

using Paths = std::vector<std::wstring>;

constexpr const wchar_t* kLauncherDescription = L"Wii Party Compiled";
constexpr const wchar_t* kUninstallerDescription = L"Desinstalar Wii Party Compiled";
constexpr const wchar_t* kInstallName = L"WiiPartyCompiled";
constexpr const wchar_t* kTempPrefix = L"WiiPartyCompiled-desinstalar-";
constexpr const wchar_t* kRegistryKey = L"Software\\wiiparty-compiled";

// Everything the launcher and the game create in the install folder. Anything else there belongs to the user.
constexpr const wchar_t* kInstallEntries[] = {
    L"bin", L"build", L"engine", L"games", L"launcher", L"logs", L"recompiler", L"reports", L"screenshots", L"captures", L"shader_cache",
    L"tests", L"third_party", L"tools", L"CAMBIOS.txt", L"CMakeLists.txt", L"LICENSE", L"THIRD_PARTY_NOTICES.md",
    L".launcher-files", L".launcher-revision", L".launcher-staging", L".launcher-payload.tar.gz"};
// What "keep my saves" leaves, the same as the Uninstall button of the launcher.
constexpr const wchar_t* kUserData[] = {L"games\\wiiparty\\nand", L"games\\wiiparty\\backups", L"games\\wiiparty\\settings.ini",
                                        L"games\\wiiparty\\textures", L"screenshots"};
constexpr const wchar_t* kDiscImages[] = {L".iso", L".wbfs", L".rvz", L".wia", L".gcz", L".ciso", L".nkit"};

bool g_spanish = true;

const wchar_t* say(const wchar_t* spanish, const wchar_t* english) {
    return g_spanish ? spanish : english;
}

std::wstring lower(std::wstring text) {
    if (!text.empty()) {
        CharLowerBuffW(&text[0], static_cast<DWORD>(text.size()));
    }
    return text;
}

bool same(const std::wstring& a, const std::wstring& b) {
    return lower(a) == lower(b);
}

bool inside(const std::wstring& path, const std::wstring& folder) {
    std::wstring prefix = lower(folder) + L"\\";
    return lower(path).compare(0, prefix.size(), prefix) == 0;
}

std::wstring parent_of(const std::wstring& path) {
    size_t slash = path.rfind(L'\\');
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

std::wstring name_of(const std::wstring& path) {
    return path.substr(path.rfind(L'\\') + 1);
}

std::wstring full_path(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }
    std::vector<wchar_t> buffer(32768);
    DWORD size = GetFullPathNameW(path.c_str(), static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    std::wstring result(buffer.data(), size < buffer.size() ? size : 0);
    while (!result.empty() && result.back() == L'\\') {
        result.pop_back();
    }
    return result;
}

// The build folders can go over 260 characters.
std::wstring extended(const std::wstring& path) {
    if (path.compare(0, 4, L"\\\\?\\") == 0) {
        return path;
    }
    return path.compare(0, 2, L"\\\\") == 0 ? L"\\\\?\\UNC\\" + path.substr(2) : L"\\\\?\\" + path;
}

bool exists(const std::wstring& path) {
    return !path.empty() && GetFileAttributesW(extended(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool is_folder(const std::wstring& path) {
    DWORD attributes = path.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(extended(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

void add_unique(Paths& list, const std::wstring& path) {
    if (!path.empty() && std::none_of(list.begin(), list.end(), [&](const std::wstring& known) { return same(known, path); })) {
        list.push_back(path);
    }
}

std::wstring environment(const wchar_t* name) {
    std::vector<wchar_t> buffer(32768);
    DWORD size = GetEnvironmentVariableW(name, buffer.data(), static_cast<DWORD>(buffer.size()));
    return std::wstring(buffer.data(), size < buffer.size() ? size : 0);
}

const std::wstring& sandbox() {
    static const std::wstring folder = full_path(environment(L"WP_UNINSTALL_SANDBOX"));
    return folder;
}

std::wstring known_folder(REFKNOWNFOLDERID id, const wchar_t* sandbox_name) {
    if (!sandbox().empty()) {
        return sandbox() + L"\\" + sandbox_name;
    }
    PWSTR path = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path))) {
        result = full_path(path);
    }
    CoTaskMemFree(path);
    return result;
}

std::string read_file(const std::wstring& path, size_t limit) {
    std::string text;
    HANDLE file = CreateFileW(extended(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        text.resize(limit);
        DWORD size = 0;
        ReadFile(file, &text[0], static_cast<DWORD>(limit), &size, nullptr);
        text.resize(size);
        CloseHandle(file);
    }
    return text;
}

std::wstring from_utf8(const std::string& text) {
    int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &result[0], size);
    return result;
}

std::string to_utf8(const std::wstring& text) {
    int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &result[0], size, nullptr, nullptr);
    return result;
}

std::map<std::wstring, std::wstring> read_ini(const std::wstring& path) {
    std::map<std::wstring, std::wstring> values;
    std::wstring text = from_utf8(read_file(path, 1 << 20));
    for (size_t at = 0; at < text.size();) {
        size_t end = std::min(text.find(L'\n', at), text.size());
        std::wstring line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        size_t equals = line.find(L'=');
        if (equals != std::wstring::npos) {
            values[line.substr(0, equals)] = line.substr(equals + 1);
        }
    }
    return values;
}

std::wstring file_description(const std::wstring& path) {
    DWORD ignored = 0;
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    std::vector<char> data(size);
    wchar_t* text = nullptr;
    UINT length = 0;
    if (size == 0 || !GetFileVersionInfoW(path.c_str(), 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\StringFileInfo\\040904b0\\FileDescription", reinterpret_cast<void**>(&text), &length) || length == 0) {
        return {};
    }
    return text;
}

struct Entry {
    std::wstring name;
    bool folder;
    bool link;
};

std::vector<Entry> list_folder(const std::wstring& folder) {
    std::vector<Entry> entries;
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW((extended(folder) + L"\\*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return entries;
    }
    do {
        if (std::wcscmp(data.cFileName, L".") != 0 && std::wcscmp(data.cFileName, L"..") != 0) {
            // OneDrive folders are reparse points too, but not links.
            bool link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                        (data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT || data.dwReserved0 == IO_REPARSE_TAG_SYMLINK);
            entries.push_back({data.cFileName, (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, link});
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return entries;
}

// ---- What there is to delete

struct Plan {
    Paths roots;
    Paths executables;
    Paths files;
    Paths launcher_folders;
    Paths shortcuts;
    Paths firewall;
    std::wstring settings_folder;
    bool registry = false;

    bool empty() const {
        return roots.empty() && executables.empty() && files.empty() && shortcuts.empty() && settings_folder.empty() && !registry;
    }
    bool owns(const std::wstring& path) const {
        return std::any_of(roots.begin(), roots.end(), [&](const std::wstring& root) { return inside(path, root); }) ||
               std::any_of(executables.begin(), executables.end(), [&](const std::wstring& file) { return same(path, file); });
    }
};

bool is_install(const std::wstring& root) {
    if (root.size() < 4 || !is_folder(root)) {
        return false;
    }
    for (const wchar_t* mark : {L"\\.launcher-files", L"\\.launcher-revision", L"\\.launcher-staging"}) {
        if (exists(root + mark)) {
            return true;
        }
    }
    // Opening the launcher, or uninstalling and keeping the saves, leaves only this folder.
    bool named = same(name_of(root), kInstallName) || (same(name_of(root), L"game") && exists(parent_of(root) + L"\\portable.txt"));
    return named && is_folder(root + L"\\games\\wiiparty");
}

void add_root(Plan& plan, const std::wstring& path) {
    std::wstring root = full_path(path);
    if (is_install(root)) {
        add_unique(plan.roots, root);
    }
}

std::map<std::wstring, std::wstring> add_roots_of(Plan& plan, const std::wstring& ini) {
    std::map<std::wstring, std::wstring> values = read_ini(ini);
    add_root(plan, values[L"root"]);
    std::wstring roots = values[L"roots"];
    for (size_t at = 0; at < roots.size();) {
        size_t end = std::min(roots.find(L'|', at), roots.size());
        add_root(plan, roots.substr(at, end - at));
        at = end + 1;
    }
    return values;
}

void add_launcher_folder(Plan& plan, const std::wstring& folder) {
    if (folder.empty() || !is_folder(folder)) {
        return;
    }
    bool portable = exists(folder + L"\\portable.txt");
    // The folder where the project itself is developed is not an install.
    if (!portable && exists(parent_of(folder) + L"\\codigo-fuente\\launcher\\CMakeLists.txt")) {
        return;
    }
    Paths executables;
    for (const Entry& entry : list_folder(folder)) {
        std::wstring name = lower(entry.name);
        if (entry.folder || entry.link || name.find(L".exe") == std::wstring::npos) {
            continue;
        }
        std::wstring path = folder + L"\\" + entry.name;
        std::wstring description = file_description(path);
        if (description == kLauncherDescription || description == kUninstallerDescription) {
            executables.push_back(path);
        }
    }
    if (executables.empty()) {
        return;
    }
    add_unique(plan.launcher_folders, folder);
    for (const std::wstring& path : executables) {
        add_unique(plan.executables, path);
    }
    if (read_file(folder + L"\\LEEME.txt", 200).find("WII PARTY COMPILED (para Windows)") != std::string::npos) {
        add_unique(plan.files, folder + L"\\LEEME.txt");
        if (exists(folder + L"\\codigo-fuente.zip")) {
            add_unique(plan.files, folder + L"\\codigo-fuente.zip");
        }
    }
    if (portable) {
        add_root(plan, folder + L"\\game");
        add_roots_of(plan, folder + L"\\launcher.ini");
        add_unique(plan.files, folder + L"\\portable.txt");
        if (exists(folder + L"\\launcher.ini")) {
            add_unique(plan.files, folder + L"\\launcher.ini");
        }
    }
}

std::wstring shortcut_target(const std::wstring& shortcut) {
    std::wstring target;
    IShellLinkW* link = nullptr;
    IPersistFile* file = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&link)))) {
        if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file)))) {
            wchar_t path[MAX_PATH * 4] = {};
            if (SUCCEEDED(file->Load(shortcut.c_str(), STGM_READ)) && SUCCEEDED(link->GetPath(path, static_cast<int>(std::size(path)), nullptr, 0))) {
                target = path;
            }
            file->Release();
        }
        link->Release();
    }
    return target;
}

// Windows creates these rules when it asks whether the online game may use the network.
Paths firewall_programs(const Plan& plan) {
    Paths programs;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\SharedAccess\\Parameters\\FirewallPolicy\\FirewallRules", 0, KEY_READ,
                      &key) != ERROR_SUCCESS) {
        return programs;
    }
    std::vector<wchar_t> name(16384);
    std::vector<wchar_t> data(32768);
    for (DWORD index = 0;; index++) {
        DWORD name_size = static_cast<DWORD>(name.size());
        DWORD data_size = static_cast<DWORD>((data.size() - 1) * sizeof(wchar_t));
        DWORD type = 0;
        LSTATUS status = RegEnumValueW(key, index, name.data(), &name_size, nullptr, &type, reinterpret_cast<BYTE*>(data.data()), &data_size);
        if (status == ERROR_MORE_DATA) {
            continue;
        }
        if (status != ERROR_SUCCESS) {
            break;
        }
        std::wstring rule(data.data(), data_size / sizeof(wchar_t));
        size_t app = rule.find(L"|App=");
        if (type != REG_SZ || app == std::wstring::npos) {
            continue;
        }
        app += 5;
        std::wstring program = rule.substr(app, rule.find(L'|', app) - app);
        if (plan.owns(program)) {
            add_unique(programs, program);
        }
    }
    RegCloseKey(key);
    return programs;
}

Plan make_plan(const std::wstring& original) {
    Plan plan;
    std::wstring settings = known_folder(FOLDERID_RoamingAppData, L"Roaming") + L"\\wiiparty-compiled";
    std::map<std::wstring, std::wstring> values = add_roots_of(plan, settings + L"\\launcher\\launcher.ini");
    add_root(plan, known_folder(FOLDERID_LocalAppData, L"Local") + L"\\" + kInstallName);
    std::wstring own = parent_of(original);
    add_launcher_folder(plan, own);
    // When the launcher cannot write beside itself, the uninstaller is in the install folder.
    add_root(plan, own);
    if (exists(parent_of(own) + L"\\portable.txt")) {
        add_launcher_folder(plan, parent_of(own));
    }
    add_launcher_folder(plan, parent_of(full_path(values[L"launcher"])));
    if (is_folder(settings)) {
        plan.settings_folder = settings;
    }
    HKEY key = nullptr;
    if (sandbox().empty() && RegOpenKeyExW(HKEY_CURRENT_USER, kRegistryKey, 0, KEY_READ, &key) == ERROR_SUCCESS) {
        RegCloseKey(key);
        plan.registry = true;
    }
    for (const std::wstring& folder : {known_folder(FOLDERID_Desktop, L"Desktop"), known_folder(FOLDERID_Programs, L"Programs")}) {
        for (const Entry& entry : list_folder(folder)) {
            std::wstring path = folder + L"\\" + entry.name;
            if (!entry.folder && entry.name.size() > 4 && same(entry.name.substr(entry.name.size() - 4), L".lnk") && plan.owns(full_path(shortcut_target(path)))) {
                plan.shortcuts.push_back(path);
            }
        }
    }
    plan.firewall = firewall_programs(plan);
    return plan;
}

// ---- Deleting

struct Result {
    std::atomic<unsigned> deleted{0};
    Paths failed;
    Paths left;
};

bool remove_one(const std::wstring& path, bool folder, Result& result) {
    std::wstring target = extended(path);
    DWORD error = 0;
    for (int attempt = 0; attempt < 8; attempt++) {
        DWORD attributes = GetFileAttributesW(target.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES && GetLastError() != ERROR_ACCESS_DENIED) {
            return true;
        }
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY)) {
            SetFileAttributesW(target.c_str(), attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
        }
        if (folder ? RemoveDirectoryW(target.c_str()) : DeleteFileW(target.c_str())) {
            result.deleted++;
            return true;
        }
        error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED && error != ERROR_DIR_NOT_EMPTY) {
            break;
        }
        // An antivirus or the indexer may hold a file for a moment. With many failures, waiting for each one is pointless.
        if (result.failed.size() > 20) {
            break;
        }
        Sleep(100);
    }
    result.failed.push_back(path);
    return false;
}

bool is_disc_image(const std::wstring& path) {
    std::wstring name = lower(name_of(path));
    return std::any_of(std::begin(kDiscImages), std::end(kDiscImages), [&](const wchar_t* extension) {
        size_t size = std::wcslen(extension);
        return name.size() > size && name.compare(name.size() - size, size, extension) == 0;
    });
}

// Returns whether the folder is gone.
bool remove_tree(const std::wstring& path, bool link, const Paths& keep, Result& result) {
    if (std::any_of(keep.begin(), keep.end(), [&](const std::wstring& kept) { return same(kept, path); })) {
        return false;
    }
    bool emptied = true;
    if (!link) {
        for (const Entry& entry : list_folder(path)) {
            std::wstring child = path + L"\\" + entry.name;
            if (entry.folder) {
                emptied = remove_tree(child, entry.link, keep, result) && emptied;
            } else if (std::any_of(keep.begin(), keep.end(), [&](const std::wstring& kept) { return same(kept, child); })) {
                emptied = false;
            } else if (!entry.link && is_disc_image(child)) {
                result.left.push_back(child);
                emptied = false;
            } else {
                emptied = remove_one(child, false, result) && emptied;
            }
        }
    }
    return emptied && remove_one(path, true, result);
}

void remove_root(const std::wstring& root, bool keep_data, Result& result) {
    Paths keep;
    if (keep_data) {
        for (const wchar_t* path : kUserData) {
            keep.push_back(root + L"\\" + path);
        }
    }
    bool emptied = true;
    for (const Entry& entry : list_folder(root)) {
        std::wstring path = root + L"\\" + entry.name;
        bool ours = std::any_of(std::begin(kInstallEntries), std::end(kInstallEntries), [&](const wchar_t* name) { return same(entry.name, name); });
        if (!ours) {
            // The uninstaller itself may be here.
            if (!entry.folder && file_description(path) == kUninstallerDescription) {
                emptied = remove_one(path, false, result) && emptied;
                continue;
            }
            result.left.push_back(path);
            emptied = false;
        } else if (entry.folder) {
            emptied = remove_tree(path, entry.link, keep, result) && emptied;
        } else {
            emptied = remove_one(path, false, result) && emptied;
        }
    }
    if (emptied) {
        remove_one(root, true, result);
    }
}

void carry_out(const Plan& plan, bool keep_data, Result& result) {
    for (const std::wstring& path : plan.shortcuts) {
        remove_one(path, false, result);
    }
    for (const std::wstring& root : plan.roots) {
        remove_root(root, keep_data, result);
    }
    for (const std::wstring& path : plan.files) {
        // With the saves kept, these say where they are.
        if (!keep_data || !(same(name_of(path), L"portable.txt") || same(name_of(path), L"launcher.ini"))) {
            remove_one(path, false, result);
        }
    }
    for (const std::wstring& path : plan.executables) {
        remove_one(path, false, result);
    }
    if (!keep_data) {
        if (!plan.settings_folder.empty()) {
            remove_tree(plan.settings_folder, false, {}, result);
        }
        if (plan.registry) {
            RegDeleteTreeW(HKEY_CURRENT_USER, kRegistryKey);
        }
    }
    // The folder of the ZIP, sometimes twice (one made by the unpacker). Any other folder is the user's.
    for (std::wstring folder : plan.launcher_folders) {
        while (lower(name_of(folder)).compare(0, 18, L"wii party compiled") == 0 && RemoveDirectoryW(extended(folder).c_str())) {
            folder = parent_of(folder);
        }
    }
    if (sandbox().empty()) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
}

// ---- Programs

Paths running_programs(const Plan& plan, const std::wstring& original) {
    Paths programs;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof entry;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (!process) {
            continue;
        }
        std::vector<wchar_t> path(32768);
        DWORD size = static_cast<DWORD>(path.size());
        if (QueryFullProcessImageNameW(process, 0, path.data(), &size)) {
            std::wstring program(path.data(), size);
            if (plan.owns(program) && !same(program, original)) {
                add_unique(programs, program);
            }
        }
        CloseHandle(process);
    }
    CloseHandle(snapshot);
    return programs;
}

std::wstring system_program(const wchar_t* name) {
    wchar_t folder[MAX_PATH] = {};
    GetSystemDirectoryW(folder, MAX_PATH);
    return std::wstring(folder) + L"\\" + name;
}

bool launch(const std::wstring& program, const std::wstring& arguments, const std::wstring& folder, bool wait, DWORD* code = nullptr) {
    std::wstring line = L"\"" + program + L"\" " + arguments;
    STARTUPINFOW startup = {};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(program.c_str(), &line[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, folder.empty() ? nullptr : folder.c_str(), &startup,
                        &process)) {
        return false;
    }
    if (wait) {
        WaitForSingleObject(process.hProcess, INFINITE);
        if (code) {
            GetExitCodeProcess(process.hProcess, code);
        }
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

std::wstring own_path() {
    std::vector<wchar_t> buffer(32768);
    DWORD size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    return std::wstring(buffer.data(), size);
}

// Runs with administrator permission, and only for this.
int delete_firewall_rules(const Paths& programs) {
    int failures = 0;
    for (const std::wstring& program : programs) {
        DWORD code = 1;
        if (!launch(system_program(L"netsh.exe"), L"advfirewall firewall delete rule name=all program=\"" + program + L"\"", {}, true, &code) || code != 0) {
            failures++;
        }
    }
    return failures;
}

bool ask_for_firewall(const Paths& programs) {
    std::wstring self = own_path();
    std::wstring arguments = L"--firewall";
    for (const std::wstring& program : programs) {
        arguments += L" \"" + program + L"\"";
    }
    SHELLEXECUTEINFOW info = {};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    info.lpFile = self.c_str();
    info.lpParameters = arguments.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess) {
        return false;
    }
    WaitForSingleObject(info.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    return code == 0;
}

// ---- Windows

std::wstring path_lines(const Paths& paths, size_t limit) {
    std::wstring text;
    for (size_t i = 0; i < paths.size() && i < limit; i++) {
        text += L"\n" + paths[i];
    }
    if (paths.size() > limit) {
        text += L"\n... (" + std::to_wstring(paths.size()) + L")";
    }
    return text;
}

int dialog(const std::wstring& title, const std::wstring& text, PCWSTR icon, const std::vector<TASKDIALOG_BUTTON>& buttons, int preferred,
           const wchar_t* check = nullptr, BOOL* checked = nullptr) {
    TASKDIALOGCONFIG config = {};
    config.cbSize = sizeof config;
    config.hInstance = GetModuleHandleW(nullptr);
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    config.pszWindowTitle = say(L"Desinstalar Wii Party Compiled", L"Uninstall Wii Party Compiled");
    config.pszMainIcon = icon;
    config.pszMainInstruction = title.c_str();
    config.pszContent = text.c_str();
    config.cButtons = static_cast<UINT>(buttons.size());
    config.pButtons = buttons.data();
    config.nDefaultButton = preferred;
    config.pszVerificationText = check;
    int pressed = IDCANCEL;
    TaskDialogIndirect(&config, &pressed, nullptr, checked);
    return pressed;
}

struct Work {
    const Plan& plan;
    bool keep_data;
    Result& result;
    std::atomic<bool> done{false};
};

HRESULT CALLBACK progress_callback(HWND window, UINT message, WPARAM, LPARAM, LONG_PTR data) {
    Work& work = *reinterpret_cast<Work*>(data);
    if (message == TDN_CREATED) {
        SendMessageW(window, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
        SendMessageW(window, TDM_ENABLE_BUTTON, IDCANCEL, FALSE);
    } else if (message == TDN_TIMER) {
        std::wstring text = std::to_wstring(work.result.deleted.load()) + say(L" elementos borrados", L" items deleted");
        SendMessageW(window, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(text.c_str()));
        if (work.done) {
            SendMessageW(window, TDM_ENABLE_BUTTON, IDCANCEL, TRUE);
            SendMessageW(window, TDM_CLICK_BUTTON, IDCANCEL, 0);
        }
    } else if (message == TDN_BUTTON_CLICKED && !work.done) {
        return S_FALSE;
    }
    return S_OK;
}

void carry_out_with_progress(const Plan& plan, bool keep_data, Result& result) {
    Work work{plan, keep_data, result};
    std::thread thread([&work] {
        carry_out(work.plan, work.keep_data, work.result);
        work.done = true;
    });
    TASKDIALOGCONFIG config = {};
    config.cbSize = sizeof config;
    config.dwFlags = TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_CALLBACK_TIMER;
    config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    config.pszWindowTitle = say(L"Desinstalar Wii Party Compiled", L"Uninstall Wii Party Compiled");
    config.pszMainInstruction = say(L"Desinstalando...", L"Uninstalling...");
    config.pszContent = L" ";
    config.pfCallback = progress_callback;
    config.lpCallbackData = reinterpret_cast<LONG_PTR>(&work);
    TaskDialogIndirect(&config, nullptr, nullptr, nullptr);
    thread.join();
}

int uninstall(const std::wstring& original, bool quiet, bool keep_data) {
    Plan plan = make_plan(original);
    const std::vector<TASKDIALOG_BUTTON> close = {{IDOK, say(L"Cerrar", L"Close")}};
    if (plan.empty()) {
        if (!quiet) {
            dialog(say(L"No hay nada que desinstalar", L"There is nothing to uninstall"),
                   say(L"No se ha encontrado ninguna instalación de Wii Party Compiled en este usuario de Windows.",
                       L"No install of Wii Party Compiled was found for this Windows user."),
                   TD_INFORMATION_ICON, close, IDOK);
        }
        return 0;
    }
    if (!quiet) {
        Paths items = plan.roots;
        items.insert(items.end(), plan.executables.begin(), plan.executables.end());
        items.insert(items.end(), plan.files.begin(), plan.files.end());
        items.insert(items.end(), plan.shortcuts.begin(), plan.shortcuts.end());
        if (!plan.settings_folder.empty()) {
            items.push_back(plan.settings_folder);
        }
        std::wstring text = say(L"Se borrará para siempre, incluidas las partidas guardadas, los Miis y las capturas:",
                                L"This will be deleted for good, including the saves, the Miis and the screenshots:");
        text += path_lines(items, 14);
        if (!plan.firewall.empty()) {
            text += say(L"\n\nTambién se quitarán sus permisos del cortafuegos. Para eso, Windows pedirá permiso de administrador.",
                        L"\n\nIts firewall permissions will be removed too. Windows will ask for administrator permission for that.");
        }
        text += say(L"\n\nTu ISO no se toca.", L"\n\nYour ISO is not touched.");
        BOOL keep = FALSE;
        int pressed = dialog(say(L"¿Desinstalar Wii Party Compiled?", L"Uninstall Wii Party Compiled?"), text, TD_WARNING_ICON,
                             {{IDYES, say(L"Desinstalar", L"Uninstall")}, {IDCANCEL, say(L"Cancelar", L"Cancel")}}, IDCANCEL,
                             say(L"Conservar mis partidas, Miis, ajustes y capturas", L"Keep my saves, Miis, settings and screenshots"), &keep);
        if (pressed != IDYES) {
            return 1;
        }
        keep_data = keep != FALSE;
    }
    for (Paths running = running_programs(plan, original); !running.empty(); running = running_programs(plan, original)) {
        if (quiet || dialog(say(L"Cierra el juego y el lanzador", L"Close the game and the launcher"),
                            say(L"Siguen abiertos:", L"These are still open:") + path_lines(running, 8), TD_WARNING_ICON,
                            {{IDRETRY, say(L"Ya está, seguir", L"Done, continue")}, {IDCANCEL, say(L"Cancelar", L"Cancel")}}, IDRETRY) != IDRETRY) {
            return 2;
        }
    }
    Result result;
    if (quiet) {
        carry_out(plan, keep_data, result);
        return result.failed.empty() ? 0 : 3;
    }
    bool firewall_left = !plan.firewall.empty() && !ask_for_firewall(plan.firewall);
    carry_out_with_progress(plan, keep_data, result);
    std::wstring text;
    if (!result.failed.empty()) {
        text += say(L"No se pudo borrar (quizá otro programa lo está usando):", L"Could not be deleted (another program may be using it):") +
                path_lines(result.failed, 8) + L"\n\n";
    }
    if (!result.left.empty()) {
        text += say(L"No se ha tocado, porque no es del programa:", L"Left alone, because it does not belong to the program:") + path_lines(result.left, 8) + L"\n\n";
    }
    if (keep_data) {
        text += say(L"Tus partidas, Miis, ajustes y capturas siguen en:", L"Your saves, Miis, settings and screenshots are still in:") + path_lines(plan.roots, 4) +
                L"\n\n";
    }
    if (firewall_left) {
        text += say(L"Los permisos del cortafuegos siguen ahí, porque no se dio permiso de administrador. No molestan.\n\n",
                    L"The firewall permissions are still there, because administrator permission was not given. They do no harm.\n\n");
    }
    if (text.empty()) {
        text = say(L"No queda nada del programa en este PC, salvo el ZIP descargado si lo guardaste.",
                   L"Nothing of the program is left on this PC, except the downloaded ZIP if you kept it.");
    }
    dialog(result.failed.empty() ? say(L"Wii Party Compiled se ha desinstalado", L"Wii Party Compiled was uninstalled")
                                 : say(L"Ha quedado algo sin borrar", L"Something could not be deleted"),
           text, result.failed.empty() ? TD_INFORMATION_ICON : TD_WARNING_ICON, close, IDOK);
    return result.failed.empty() ? 0 : 3;
}

bool write_plan(const std::wstring& original, const std::wstring& file) {
    Plan plan = make_plan(original);
    std::wstring text;
    auto section = [&](const wchar_t* title, const Paths& paths) {
        for (const std::wstring& path : paths) {
            text += std::wstring(title) + L": " + path + L"\r\n";
        }
    };
    section(L"install", plan.roots);
    section(L"program", plan.executables);
    section(L"file", plan.files);
    section(L"shortcut", plan.shortcuts);
    section(L"firewall", plan.firewall);
    section(L"running", running_programs(plan, original));
    if (!plan.settings_folder.empty()) {
        section(L"settings", {plan.settings_folder});
    }
    if (plan.registry) {
        text += L"registry: HKCU\\" + std::wstring(kRegistryKey) + L"\r\n";
    }
    HANDLE out = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::string bytes = to_utf8(text);
    DWORD written = 0;
    bool ok = WriteFile(out, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(out);
    return ok;
}

}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    LANGID language = PRIMARYLANGID(GetUserDefaultUILanguage());
    g_spanish = language == LANG_SPANISH || language == LANG_GALICIAN || language == LANG_CATALAN || language == LANG_BASQUE;
    int count = 0;
    wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    bool quiet = false;
    bool keep_data = false;
    std::wstring original;
    std::wstring plan_file;
    for (int i = 1; i < count; i++) {
        std::wstring argument = arguments[i];
        if (argument == L"--firewall") {
            return delete_firewall_rules(Paths(arguments + i + 1, arguments + count));
        } else if (argument == L"--quiet") {
            quiet = true;
        } else if (argument == L"--keep") {
            keep_data = true;
        } else if (argument == L"--dry-run" && i + 1 < count) {
            plan_file = full_path(arguments[++i]);
        } else if (argument == L"--from" && i + 1 < count) {
            original = arguments[++i];
        }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    std::wstring self = own_path();
    if (!plan_file.empty()) {
        return write_plan(self, plan_file) ? 0 : 1;
    }
    wchar_t temporary[MAX_PATH + 1] = {};
    GetTempPathW(MAX_PATH + 1, temporary);
    if (original.empty()) {
        // A program cannot delete itself or its folder: a copy in the temporary folder does the work.
        std::wstring folder = full_path(temporary) + L"\\" + kTempPrefix + std::to_wstring(GetCurrentProcessId());
        std::wstring copy = folder + L"\\Desinstalar Wii Party Compiled.exe";
        CreateDirectoryW(folder.c_str(), nullptr);
        std::wstring options = L"--from \"" + self + L"\"" + (quiet ? L" --quiet" : L"") + (keep_data ? L" --keep" : L"");
        if (!CopyFileW(self.c_str(), copy.c_str(), FALSE) || !launch(copy, options, folder, false)) {
            if (!quiet) {
                dialog(say(L"No se pudo empezar", L"Could not start"), say(L"No se pudo escribir en la carpeta temporal:", L"Could not write in the temporary folder:") + path_lines({folder}, 1),
                       TD_ERROR_ICON, {{IDOK, say(L"Cerrar", L"Close")}}, IDOK);
            }
            return 1;
        }
        return 0;
    }
    int code = uninstall(original, quiet, keep_data);
    std::wstring folder = parent_of(self);
    if (name_of(folder).compare(0, std::wcslen(kTempPrefix), kTempPrefix) == 0) {
        // The name has no spaces or special characters. It waits for this program to end.
        launch(system_program(L"cmd.exe"), L"/d /c ping -n 3 127.0.0.1 >nul & rd /s /q " + name_of(folder), parent_of(folder), false);
    }
    return code;
}

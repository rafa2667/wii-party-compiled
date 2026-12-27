#include "wp/disc.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "wp/log.h"
#include "wp/memory.h"

namespace wp::disc {

namespace {

constexpr size_t kEntrySize = 12;
constexpr uint32_t kOffsetShift = 2;
constexpr uint64_t kBootOffset = 0;
constexpr uint64_t kBi2Offset = 0x440;
constexpr uint64_t kApploaderOffset = 0x2440;
constexpr uint32_t kDolOffsetField = 0x420;
constexpr uint32_t kFstOffsetField = 0x424;

struct FileEntry {
    uint64_t offset;
    uint64_t size;
    std::string path;
};

std::vector<FileEntry> g_files;
std::string g_root;

bool ends_with(const std::string& text, const char* ending) {
    const std::string tail(ending);
    return text.size() >= tail.size() && text.compare(text.size() - tail.size(), tail.size(), tail) == 0;
}

uint64_t read_into_cache(const std::string& path, std::vector<char>& buffer) {
    uint64_t total = 0;
    if (std::FILE* file = std::fopen(path.c_str(), "rb")) {
        std::setvbuf(file, nullptr, _IONBF, 0);
        while (size_t count = std::fread(buffer.data(), 1, buffer.size(), file)) {
            total += count;
        }
        std::fclose(file);
    }
    return total;
}

bool prefetching() {
    static const bool on = [] {
        const char* setting = std::getenv("WP_PREFETCH");
        return !setting || std::atoi(setting) != 0;
    }();
    return on;
}

// The game reads a file in many small pieces. Opening it is slower than the read itself, so the last few stay open.
std::FILE* open_file(const std::string& path) {
    struct Open {
        std::string path;
        std::FILE* file = nullptr;
        uint64_t used = 0;
    };
    static Open open[16];
    static uint64_t uses = 0;
    Open* oldest = &open[0];
    for (Open& entry : open) {
        if (entry.file && entry.path == path) {
            entry.used = ++uses;
            return entry.file;
        }
        if (entry.used < oldest->used) {
            oldest = &entry;
        }
    }
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file) {
        if (oldest->file) {
            std::fclose(oldest->file);
        }
        *oldest = {path, file, ++uses};
        // Music is read a piece at a time while it plays, so the rest is brought in now: a busy disk would stop the game.
        if (prefetching() && ends_with(path, ".brstm")) {
            std::thread([path] {
                std::vector<char> buffer(1 << 18);
                read_into_cache(path, buffer);
            }).detach();
        }
    }
    return file;
}

uint32_t be32(const std::vector<uint8_t>& data, size_t offset) {
    return (static_cast<uint32_t>(data[offset]) << 24) | (static_cast<uint32_t>(data[offset + 1]) << 16) |
           (static_cast<uint32_t>(data[offset + 2]) << 8) | data[offset + 3];
}

bool read_file(const std::string& path, std::vector<uint8_t>& data) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return false;
    }
    uint8_t buffer[65536];
    size_t count;
    while ((count = std::fread(buffer, 1, sizeof buffer, file)) > 0) {
        data.insert(data.end(), buffer, buffer + count);
    }
    std::fclose(file);
    return true;
}

uint64_t file_size(const std::string& path) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) {
        return 0;
    }
    std::fseek(file, 0, SEEK_END);
    uint64_t size = static_cast<uint64_t>(std::ftell(file));
    std::fclose(file);
    return size;
}

void add_system_file(const std::string& name, uint64_t offset) {
    std::string path = g_root + "/sys/" + name;
    g_files.push_back({offset, file_size(path), path});
}

bool add_files(const std::vector<uint8_t>& fst) {
    if (fst.size() < kEntrySize) {
        return false;
    }
    uint32_t count = be32(fst, 8);
    size_t names = static_cast<size_t>(count) * kEntrySize;
    if (names > fst.size()) {
        return false;
    }
    std::vector<std::pair<std::string, uint32_t>> directories;
    directories.push_back({"", count});
    for (uint32_t index = 1; index < count; index++) {
        while (directories.size() > 1 && index >= directories.back().second) {
            directories.pop_back();
        }
        size_t entry = index * kEntrySize;
        bool is_directory = fst[entry] != 0;
        uint32_t name_offset = be32(fst, entry) & 0x00FFFFFF;
        std::string name(reinterpret_cast<const char*>(&fst[names + name_offset]));
        std::string parent;
        for (const auto& directory : directories) {
            parent += directory.first;
        }
        if (is_directory) {
            directories.push_back({name + "/", be32(fst, entry + 8)});
        } else {
            uint64_t offset = static_cast<uint64_t>(be32(fst, entry + 4)) << kOffsetShift;
            g_files.push_back({offset, be32(fst, entry + 8), g_root + "/files/" + parent + name});
        }
    }
    return true;
}

// The program holds the code of every board and minigame, and the system reads each page of it from the disk the first
// time it runs, with the game waiting. This brings all of it into memory, where the system may still drop it if needed.
void prefetch_code() {
#ifdef _WIN32
    const auto began = std::chrono::steady_clock::now();
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const size_t size = headers->OptionalHeader.SizeOfImage;
    constexpr size_t kStep = 1 << 21;
    for (size_t at = 0; at < size; at += kStep) {
        WIN32_MEMORY_RANGE_ENTRY range{base + at, std::min(kStep, size - at)};
        const auto start = std::chrono::steady_clock::now();
        if (!PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0)) {
            log::write("disc", "the code could not be prefetched (error %lu)", GetLastError());
            return;
        }
        std::this_thread::sleep_for(std::max<std::chrono::steady_clock::duration>(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(1)));
    }
    log::write("disc", "prefetched %u MB of code in %.1f s", static_cast<unsigned>(size >> 20),
               std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
#endif
}

// The guest waits for its reads, and the first time a small file is opened can take tens of milliseconds (disk plus
// antivirus). So a low priority thread reads every file once, for the system to keep in its
// file cache. Music goes last; videos are left out, because they are big. WP_PREFETCH=0 turns it off.
void prefetch_files() {
    if (!prefetching()) {
        return;
    }
    std::vector<std::string> paths;
    for (const FileEntry& entry : g_files) {
        if (entry.size && !ends_with(entry.path, ".mv")) {
            paths.push_back(entry.path);
        }
    }
    std::stable_partition(paths.begin(), paths.end(), [](const std::string& path) { return !ends_with(path, ".brstm"); });
    std::thread([paths = std::move(paths)] {
#ifdef _WIN32
        // Not the background mode of Windows: there the reads can wait for minutes behind any other disk use.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
        prefetch_code();
        const auto began = std::chrono::steady_clock::now();
        std::vector<char> buffer(1 << 18);
        uint64_t total = 0;
        for (const std::string& path : paths) {
            const auto start = std::chrono::steady_clock::now();
            total += read_into_cache(path, buffer);
            // Leaves the disk free half of the time.
            const auto spent = std::chrono::steady_clock::now() - start;
            if (spent > std::chrono::milliseconds(1)) {
                std::this_thread::sleep_for(spent);
            }
        }
        log::write("disc", "prefetched %u files, %u MB in %.1f s", static_cast<unsigned>(paths.size()), static_cast<unsigned>(total >> 20),
                   std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
    }).detach();
}

}

bool mount(const std::string& extracted_directory) {
    g_root = extracted_directory;
    g_files.clear();
    std::vector<uint8_t> boot;
    std::vector<uint8_t> fst;
    if (!read_file(g_root + "/sys/boot.bin", boot) || !read_file(g_root + "/sys/fst.bin", fst) || boot.size() < 0x440) {
        return false;
    }
    add_system_file("boot.bin", kBootOffset);
    add_system_file("bi2.bin", kBi2Offset);
    add_system_file("apploader.img", kApploaderOffset);
    add_system_file("main.dol", static_cast<uint64_t>(be32(boot, kDolOffsetField)) << kOffsetShift);
    add_system_file("fst.bin", static_cast<uint64_t>(be32(boot, kFstOffsetField)) << kOffsetShift);
    if (!add_files(fst)) {
        return false;
    }
    std::sort(g_files.begin(), g_files.end(), [](const FileEntry& a, const FileEntry& b) { return a.offset < b.offset; });
    prefetch_files();
    return true;
}

void read(uint64_t offset, uint32_t length, uint32_t destination) {
    static const bool logging = std::getenv("WP_LOG_DISC") != nullptr;
    uint8_t* output = host(destination);
    std::fill(output, output + length, 0);
    uint64_t end = offset + length;
    auto it = std::upper_bound(g_files.begin(), g_files.end(), offset,
                               [](uint64_t value, const FileEntry& entry) { return value < entry.offset; });
    if (it != g_files.begin()) {
        --it;
    }
    for (; it != g_files.end() && it->offset < end; ++it) {
        uint64_t file_end = it->offset + it->size;
        if (file_end <= offset) {
            continue;
        }
        uint64_t start = std::max(offset, it->offset);
        uint64_t stop = std::min(end, file_end);
        auto began = std::chrono::steady_clock::now();
        std::FILE* file = open_file(it->path);
        if (logging) {
            std::fprintf(stderr, "disc read %llx+%x -> %08x from %s%s\n", static_cast<unsigned long long>(offset), length,
                         destination, it->path.c_str(), file ? "" : " (missing)");
        }
        if (file) {
            std::fseek(file, static_cast<long>(start - it->offset), SEEK_SET);
            std::fread(output + (start - offset), 1, static_cast<size_t>(stop - start), file);
        }
        double spent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        log::write("disc", "read %u bytes from %s%s in %.2f ms", static_cast<uint32_t>(stop - start), it->path.c_str(), file ? "" : " (missing)", spent);
    }
}

}

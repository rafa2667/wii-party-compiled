#include "wp/modules.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "wp/game_presence.h"
#include "wp/log.h"
#include "wp/runtime.h"

namespace wp {

namespace {

constexpr uint32_t kModuleListHead = 0x800030C8;
constexpr uint32_t kInfoNext = 0x04;
constexpr uint32_t kInfoIdentifier = 0x00;
constexpr uint32_t kInfoSectionCount = 0x0C;
constexpr uint32_t kInfoSectionTable = 0x10;
constexpr uint32_t kHeaderBssSize = 0x20;
constexpr uint32_t kSectionEntrySize = 8;
constexpr uint32_t kMaxModules = 64;
constexpr uint32_t kFnvOffset = 2166136261u;
constexpr uint32_t kFnvPrime = 16777619u;

uint32_t mix(uint32_t hash, uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        hash = (hash ^ ((value >> shift) & 0xFF)) * kFnvPrime;
    }
    return hash;
}

uint32_t section_table(uint32_t info) {
    uint32_t table = rd32(info + kInfoSectionTable);
    return table < 0x80000000 ? info + table : table;
}

uint32_t signature_of(uint32_t info) {
    uint32_t count = rd32(info + kInfoSectionCount);
    uint32_t table = section_table(info);
    uint32_t hash = mix(kFnvOffset, rd32(info + kInfoIdentifier));
    hash = mix(hash, count);
    for (uint32_t i = 0; i < count; i++) {
        hash = mix(hash, rd32(table + i * kSectionEntrySize + 4));
    }
    return mix(hash, rd32(info + kHeaderBssSize));
}

const ModuleDescriptor* find_descriptor(uint32_t signature) {
    for (size_t i = 0; i < g_module_count; i++) {
        if (g_module_table[i]->signature == signature) {
            return g_module_table[i];
        }
    }
    return nullptr;
}

void update_bases(const ModuleDescriptor& descriptor, uint32_t info) {
    uint32_t table = section_table(info);
    for (uint32_t i = 0; i < descriptor.section_count; i++) {
        descriptor.bases[i] = rd32(table + i * kSectionEntrySize) & ~1u;
    }
}

struct LoadedModule {
    uint32_t info = 0;
    uint32_t identifier = 0;
    const ModuleDescriptor* descriptor = nullptr;
};

std::vector<LoadedModule> g_loaded;

const ModuleDescriptor* descriptor_at(uint32_t info) {
    uint32_t identifier = rd32(info + kInfoIdentifier);
    for (LoadedModule& loaded : g_loaded) {
        if (loaded.info == info) {
            if (loaded.identifier != identifier || !loaded.descriptor) {
                loaded.identifier = identifier;
                loaded.descriptor = find_descriptor(signature_of(info));
            }
            return loaded.descriptor;
        }
    }
    g_loaded.push_back({info, identifier, find_descriptor(signature_of(info))});
    return g_loaded.back().descriptor;
}

const ModuleFunction* find_function(const ModuleDescriptor& descriptor, uint32_t section, uint32_t offset) {
    const ModuleFunction* end = descriptor.functions + descriptor.function_count;
    const ModuleFunction* found = std::lower_bound(descriptor.functions, end, std::make_pair(section, offset), [](const ModuleFunction& function, const std::pair<uint32_t, uint32_t>& key) {
        return function.section != key.first ? function.section < key.first : function.offset < key.second;
    });
    return found != end && found->section == section && found->offset == offset ? found : nullptr;
}

}

namespace {

// The search below, remembered. It depends on the list of loaded modules and on their section tables, all in
// guest memory, so every call compares what the search read with a copy before it uses the remembered result.
struct SeenModule {
    uint32_t info;
    uint32_t words[3];  // identifier, next and section table, as stored
    uint32_t table;
    uint32_t table_size;
    uint8_t sections[64 * kSectionEntrySize];
};

struct SeenCall {
    uint32_t address = 0;
    uint32_t modules = 0;  // how many modules the search visited
    void (*function)(Cpu&) = nullptr;
};

constexpr uint32_t kSeenCalls = 4096;
std::vector<SeenModule> g_seen_modules;
SeenCall g_seen_calls[kSeenCalls];

const uint8_t* raw(uint32_t address) {
    return g_memory + (address & kAddressMask);
}

void read_words(uint32_t info, uint32_t words[3]) {
    std::memcpy(&words[0], raw(info + kInfoIdentifier), 4);
    std::memcpy(&words[1], raw(info + kInfoNext), 4);
    std::memcpy(&words[2], raw(info + kInfoSectionTable), 4);
}

bool unchanged(const SeenModule& seen) {
    uint32_t words[3];
    read_words(seen.info, words);
    return std::memcmp(words, seen.words, sizeof words) == 0 && std::memcmp(raw(seen.table), seen.sections, seen.table_size) == 0;
}

SeenCall& seen_call(uint32_t address) {
    return g_seen_calls[(address >> 2) * 0x9E3779B1u >> 20];
}

void forget_calls() {
    g_seen_modules.clear();
    std::fill(std::begin(g_seen_calls), std::end(g_seen_calls), SeenCall{});
}

void (*find_seen(uint32_t address))(Cpu&) {
    const SeenCall& call = seen_call(address);
    if (call.function == nullptr || call.address != address) {
        return nullptr;
    }
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t i = 0; i < call.modules; i++) {
        const SeenModule& seen = g_seen_modules[i];
        if (seen.info != info || !unchanged(seen)) {
            forget_calls();
            return nullptr;
        }
        info = __builtin_bswap32(seen.words[1]);
    }
    return call.function;
}

// modules: the infos the search went through, the last one holding the function.
void remember_call(uint32_t address, void (*function)(Cpu&), const uint32_t* modules, uint32_t count) {
    bool same = g_seen_modules.size() <= kMaxModules;
    for (uint32_t i = 0; i < count && i < g_seen_modules.size(); i++) {
        same = same && g_seen_modules[i].info == modules[i] && unchanged(g_seen_modules[i]);
    }
    if (!same) {
        forget_calls();
    }
    for (uint32_t i = static_cast<uint32_t>(g_seen_modules.size()); i < count; i++) {
        SeenModule seen{};
        seen.info = modules[i];
        read_words(modules[i], seen.words);
        seen.table = section_table(modules[i]);
        const ModuleDescriptor* descriptor = descriptor_at(modules[i]);
        seen.table_size = (descriptor ? descriptor->section_count : 0) * kSectionEntrySize;
        bool usable = seen.table_size <= sizeof seen.sections;
        for (const SeenModule& other : g_seen_modules) {
            // Two copies of one module share their table of bases, which only the full search sets right.
            usable = usable && other.words[0] != seen.words[0];
        }
        if (!usable) {
            forget_calls();
            return;
        }
        std::memcpy(seen.sections, raw(seen.table), seen.table_size);
        g_seen_modules.push_back(seen);
    }
    seen_call(address) = {address, count, function};
}

}

bool call_module_function(Cpu& c, uint32_t address) {
    if (void (*function)(Cpu&) = find_seen(address)) {
        function(c);
        return true;
    }
    uint32_t visited[kMaxModules];
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t guard = 0; info != 0 && guard < kMaxModules; guard++, info = rd32(info + kInfoNext)) {
        visited[guard] = info;
        const ModuleDescriptor* descriptor = descriptor_at(info);
        if (!descriptor) {
            continue;
        }
        update_bases(*descriptor, info);
        for (uint32_t section = 1; section < descriptor->section_count; section++) {
            uint32_t size = rd32(section_table(info) + section * kSectionEntrySize + 4);
            uint32_t base = descriptor->bases[section];
            if (base != 0 && address >= base && address < base + size) {
                const ModuleFunction* function = find_function(*descriptor, section, address - base);
                if (function) {
                    remember_call(address, function->function, visited, guard + 1);
                    function->function(c);
                    return true;
                }
            }
        }
    }
    return false;
}

void (*find_module_resume(uint32_t address))(Cpu&) {
    uint32_t section = address >> 24;
    uint32_t offset = address & 0xFFFFFF;
    void (*found)(Cpu&) = nullptr;
    int matches = 0;
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t guard = 0; info != 0 && guard < kMaxModules; guard++, info = rd32(info + kInfoNext)) {
        const ModuleDescriptor* descriptor = descriptor_at(info);
        if (!descriptor) {
            continue;
        }
        update_bases(*descriptor, info);
        for (size_t i = 0; i < descriptor->resume_count; i++) {
            if (descriptor->resumes[i].section == section && descriptor->resumes[i].offset == offset) {
                found = descriptor->resumes[i].function;
                matches++;
                break;
            }
        }
    }
    if (matches > 1) {
        std::fprintf(stderr, "resume address %08x matches %d loaded modules", address, matches);
        std::fputc(10, stderr);
        return nullptr;
    }
    return found;
}

uint32_t external_address(uint32_t module_identifier, uint32_t section, uint32_t offset) {
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t guard = 0; info != 0 && guard < kMaxModules; guard++, info = rd32(info + kInfoNext)) {
        if (rd32(info + kInfoIdentifier) == module_identifier) {
            return (rd32(section_table(info) + section * kSectionEntrySize) & ~1u) + offset;
        }
    }
    return 0;
}

void describe_loaded_modules(uint32_t address) {
    std::fprintf(stderr, "address %08x, loaded modules:\n", address);
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t guard = 0; info != 0 && guard < kMaxModules; guard++, info = rd32(info + kInfoNext)) {
        uint32_t count = rd32(info + kInfoSectionCount);
        uint32_t table = section_table(info);
        const char* name = "?";
        for (size_t m = 0; m < g_module_count; m++) {
            if (g_module_table[m]->identifier == rd32(info + kInfoIdentifier)) {
                name = g_module_table[m]->name;
            }
        }
        std::fprintf(stderr, "  module %s id %u at %08x signature %08x, %u sections:", name, rd32(info + kInfoIdentifier), info,
                     signature_of(info), count);
        for (uint32_t i = 0; i < count; i++) {
            uint32_t base = rd32(table + i * kSectionEntrySize) & ~1u;
            uint32_t size = rd32(table + i * kSectionEntrySize + 4);
            std::fprintf(stderr, " [%u]%08x+%x", i, base, size);
            if (address >= base && address < base + size) {
                std::fprintf(stderr, "<-contains %08x (section %u offset %x)", address, i, address - base);
            }
        }
        std::fputc(10, stderr);
    }
}

namespace log {

void watch_modules() {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point next = Clock::now();
    static std::string previous;
    Clock::time_point now = Clock::now();
    if (now < next) {
        return;
    }
    next = now + std::chrono::milliseconds(100);
    std::string current;
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t guard = 0; info != 0 && guard < kMaxModules; guard++, info = rd32(info + kInfoNext)) {
        const char* name = "unknown";
        for (size_t m = 0; m < g_module_count; m++) {
            if (g_module_table[m]->identifier == rd32(info + kInfoIdentifier)) {
                name = g_module_table[m]->name;
            }
        }
        current += current.empty() ? "" : " ";
        current += name;
    }
    if (current != previous) {
        if (enabled()) {
            write("module", "loaded modules: %s", current.empty() ? "(none)" : current.c_str());
        }
        previous = current;
        presence::modules_changed(current);
    }
    presence::poll();
}

}

const char* module_name_at(uint32_t address) {
    if (address >= 0x80000000u) {
        return "dol";
    }
    const char* found = nullptr;
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t guard = 0; info != 0 && guard < kMaxModules; guard++, info = rd32(info + kInfoNext)) {
        const char* name = "?";
        for (size_t m = 0; m < g_module_count; m++) {
            if (g_module_table[m]->identifier == rd32(info + kInfoIdentifier)) {
                name = g_module_table[m]->name;
            }
        }
        if (found != nullptr) {
            return "?";
        }
        found = name;
    }
    return found != nullptr ? found : "?";
}


std::vector<std::string> loaded_module_names() {
    std::vector<std::string> names;
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t guard = 0; info != 0 && guard < kMaxModules; guard++, info = rd32(info + kInfoNext)) {
        uint32_t identifier = rd32(info + kInfoIdentifier);
        for (size_t m = 0; m < g_module_count; m++) {
            if (g_module_table[m]->identifier == identifier) {
                names.push_back(g_module_table[m]->name);
                break;
            }
        }
    }
    return names;
}

bool module_loaded(const char* name) {
    uint32_t info = rd32(kModuleListHead);
    for (uint32_t guard = 0; info != 0 && guard < kMaxModules; guard++, info = rd32(info + kInfoNext)) {
        uint32_t identifier = rd32(info + kInfoIdentifier);
        for (size_t m = 0; m < g_module_count; m++) {
            if (g_module_table[m]->identifier == identifier && std::strcmp(g_module_table[m]->name, name) == 0) {
                return true;
            }
        }
    }
    return false;
}
}

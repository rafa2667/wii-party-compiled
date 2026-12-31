// Included by gx_render.cpp inside its anonymous namespace. Keeps compiled shader bytecode on disk, so the
// HLSL compiler runs once per shader and computer instead of once per run.
//
// Files are named after a hash of everything that decides the bytecode (source, entry point, profile and
// compiler), so a changed shader never finds an old file. A damaged file fails its checksum and is compiled again.
// WP_SHADER_CACHE: 0 = off, otherwise the folder to use (default: shader_cache in the working directory).

struct ShaderFileHeader {
    uint32_t magic;
    uint32_t size;
    uint64_t source[2];
    uint64_t checksum;
};

constexpr uint32_t kShaderFileMagic = 0x31435357;
constexpr uint32_t kVariantListMagic = 0x314C5657;
constexpr uint32_t kLargestShader = 16u << 20;

uint64_t hash_bytes(const void* data, size_t size, uint64_t hash, uint64_t factor) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; i++) {
        hash = (hash ^ bytes[i]) * factor;
        hash ^= hash >> 47;
    }
    return hash;
}

uint64_t shader_checksum(const void* data, size_t size) {
    return hash_bytes(data, size, 1469598103934665603ull, 1099511628211ull);
}

// Empty when the cache is off or the folder cannot be created.
const std::filesystem::path& shader_cache_folder() {
    static const std::filesystem::path folder = [] {
        const char* setting = std::getenv("WP_SHADER_CACHE");
        if (setting && std::strcmp(setting, "0") == 0) {
            return std::filesystem::path();
        }
        std::error_code error;
        std::filesystem::path path = std::filesystem::absolute(setting && *setting ? setting : "shader_cache", error);
        std::filesystem::create_directories(path, error);
        return std::filesystem::is_directory(path, error) ? path : std::filesystem::path();
    }();
    return folder;
}

struct ShaderIdentity {
    uint64_t hash[2];

    ShaderIdentity(const char* source, const char* entry, const char* profile) {
        const uint64_t factors[2] = {1099511628211ull, 0x9E3779B97F4A7C15ull};
        const uint32_t compiler = D3D_COMPILER_VERSION;
        for (int i = 0; i < 2; i++) {
            uint64_t value = hash_bytes(&compiler, sizeof compiler, 1469598103934665603ull + static_cast<uint64_t>(i), factors[i]);
            for (const char* text : {profile, entry, source}) {
                value = hash_bytes(text, std::strlen(text) + 1, value, factors[i]);
            }
            hash[i] = value;
        }
    }

    std::filesystem::path path() const {
        char name[48];
        std::snprintf(name, sizeof name, "%016llx%016llx.cso", static_cast<unsigned long long>(hash[0]), static_cast<unsigned long long>(hash[1]));
        return shader_cache_folder() / name;
    }
};

bool load_shader(const ShaderIdentity& identity, ID3DBlob** blob) {
    std::FILE* file = _wfopen(identity.path().c_str(), L"rb");
    if (!file) {
        return false;
    }
    ShaderFileHeader header{};
    bool ok = std::fread(&header, sizeof header, 1, file) == 1 && header.magic == kShaderFileMagic && header.source[0] == identity.hash[0] &&
              header.source[1] == identity.hash[1] && header.size > 0 && header.size <= kLargestShader && SUCCEEDED(D3DCreateBlob(header.size, blob));
    if (ok && (std::fread((*blob)->GetBufferPointer(), 1, header.size, file) != header.size ||
               shader_checksum((*blob)->GetBufferPointer(), header.size) != header.checksum)) {
        release(*blob);
        ok = false;
    }
    std::fclose(file);
    return ok;
}

// Written under a private name and then renamed, so another copy of the game never reads half a file.
void save_shader(const ShaderIdentity& identity, ID3DBlob* blob) {
    std::filesystem::path path = identity.path();
    std::filesystem::path temporary = path;
    temporary += "." + std::to_string(GetCurrentProcessId()) + "." + std::to_string(GetCurrentThreadId());
    std::FILE* file = _wfopen(temporary.c_str(), L"wb");
    if (!file) {
        return;
    }
    uint32_t size = static_cast<uint32_t>(blob->GetBufferSize());
    ShaderFileHeader header{kShaderFileMagic, size, {identity.hash[0], identity.hash[1]}, shader_checksum(blob->GetBufferPointer(), size)};
    bool ok = std::fwrite(&header, sizeof header, 1, file) == 1 && std::fwrite(blob->GetBufferPointer(), 1, size, file) == size;
    ok = std::fclose(file) == 0 && ok;
    if (!ok || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temporary.c_str());
    }
}

bool compile(const char* source, const char* entry, const char* profile, ID3DBlob** blob) {
    const bool cached = !shader_cache_folder().empty();
    const ShaderIdentity identity(source, entry, profile);
    if (cached && load_shader(identity, blob)) {
        return true;
    }
    ID3DBlob* errors = nullptr;
    HRESULT result = D3DCompile(source, std::strlen(source), "gx", nullptr, nullptr, entry, profile, 0, 0, blob, &errors);
    if (FAILED(result)) {
        if (errors) {
            std::fprintf(stderr, "shader compile error: %s\n", static_cast<const char*>(errors->GetBufferPointer()));
            errors->Release();
        }
        return false;
    }
    release(errors);
    if (cached) {
        save_shader(identity, *blob);
    }
    return true;
}

// The variants the game has used so far. They are built in the background at startup, before a scene asks for them.
std::filesystem::path variant_list_path() {
    return shader_cache_folder() / "variants.bin";
}

constexpr size_t kMaxKnownVariants = kMaxVariants * 3 / 4;

void read_variants(const std::filesystem::path& path, std::vector<VariantKey>& keys, std::unordered_map<VariantKey, bool, VariantHash>& seen) {
    std::FILE* file = _wfopen(path.c_str(), L"rb");
    if (!file) {
        return;
    }
    struct Record {
        uint32_t magic;
        VariantKey key;
        uint32_t check;
    } record;
    while (keys.size() < kMaxKnownVariants && std::fread(&record, sizeof record, 1, file) == 1) {
        if (record.magic != kVariantListMagic || record.check != static_cast<uint32_t>(shader_checksum(&record.key, sizeof record.key))) {
            break;
        }
        if (seen.emplace(record.key, true).second) {
            keys.push_back(record.key);
        }
    }
    std::fclose(file);
}

// Those seen in this computer, and then the ones that come with the game: they were seen in others.
std::vector<VariantKey> load_variant_list() {
    std::vector<VariantKey> keys;
    if (shader_cache_folder().empty()) {
        return keys;
    }
    std::unordered_map<VariantKey, bool, VariantHash> seen;
    read_variants(variant_list_path(), keys, seen);
    read_variants(std::filesystem::path("engine") / "data" / "tev_variants.bin", keys, seen);
    return keys;
}

void remember_variant(const VariantKey& key) {
    if (shader_cache_folder().empty()) {
        return;
    }
    struct {
        uint32_t magic;
        VariantKey key;
        uint32_t check;
    } record{kVariantListMagic, key, static_cast<uint32_t>(shader_checksum(&key, sizeof key))};
    static std::mutex lock;
    std::lock_guard<std::mutex> hold(lock);
    if (std::FILE* file = _wfopen(variant_list_path().c_str(), L"ab")) {
        std::fwrite(&record, sizeof record, 1, file);
        std::fclose(file);
    }
}

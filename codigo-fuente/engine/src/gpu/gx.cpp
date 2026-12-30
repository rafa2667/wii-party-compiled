#include "wp/gx.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "wp/gx_lighting.h"
#include "wp/gx_render.h"
#include "wp/gx_state.h"
#include "wp/input.h"
#include "wp/log.h"
#include "wp/memory.h"
#include "wp/profile.h"
#include "wp/render_queue.h"
#include "wp/runtime.h"
#include "wp/settings.h"
#include "wp/vclock.h"
#include "wp/video.h"

#include "gx_render_common.h"

// The Direct3D renderer can capture the state of a batch in one thread and draw it in another.
#if defined(_WIN32) && defined(__SSE2__)
#define WP_SPLIT_DRAWS
#endif

#ifdef _WIN32
#define PSAPI_VERSION 2
#include <psapi.h>
#endif

namespace wp::gx {

namespace {

constexpr size_t kFlushThreshold = 1u << 20;
constexpr size_t kMaxQueuedBytes = size_t{64} << 20;
std::atomic<size_t> g_queued_bytes{0};
std::atomic<int> g_unfinished_items{0};

size_t private_memory_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof counters;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof counters)) {
        return counters.PrivateUsage >> 20;
    }
    return 0;
#else
    std::FILE* file = std::fopen("/proc/self/statm", "r");
    unsigned long long pages = 0;
    unsigned long long resident = 0;
    if (file) {
        if (std::fscanf(file, "%llu %llu", &pages, &resident) != 2) {
            resident = 0;
        }
        std::fclose(file);
    }
    return static_cast<size_t>(resident * 4096ull >> 20);
#endif
}
constexpr uint8_t kCommandNop = 0x00;
constexpr uint8_t kCommandLoadCp = 0x08;
constexpr uint8_t kCommandLoadXf = 0x10;
constexpr uint8_t kCommandCallList = 0x40;
constexpr uint8_t kCommandMetrics = 0x44;
constexpr uint8_t kCommandInvalidate = 0x48;
constexpr uint8_t kCommandLoadBp = 0x61;
constexpr uint8_t kCommandDrawMask = 0x80;
constexpr uint32_t kBpMask = 0xFE;
constexpr uint32_t kBpCopyExecute = 0x52;
constexpr uint32_t kBpLoadTlut = 0x65;
constexpr uint32_t kBpInvalidateTexture = 0x66;
constexpr uint32_t kCpFifoBaseLow = 0xCC000020;
constexpr uint32_t kCpFifoBaseHigh = 0xCC000022;
constexpr uint32_t kPiFifoBase = 0xCC00300C;
constexpr uint32_t kPiFifoEnd = 0xCC003010;
constexpr uint32_t kPiFifoWritePointer = 0xCC003014;
constexpr uint32_t kCpControl = 0xCC000002;
constexpr uint32_t kPeControl = 0xCC00100A;
constexpr uint16_t kPeTokenEnable = 0x0001;
constexpr uint16_t kPeFinishEnable = 0x0002;
constexpr uint16_t kPeFinishClear = 0x0008;
constexpr uint32_t kCpFifoEndLow = 0xCC000024;
constexpr uint32_t kCpDistanceLow = 0xCC000030;
constexpr uint32_t kCpWritePointerLow = 0xCC000034;
constexpr uint32_t kCpReadPointerLow = 0xCC000038;
constexpr uint16_t kCpReadEnable = 0x0001;
constexpr uint16_t kCpLinkEnable = 0x0010;
constexpr unsigned kGatherPipeSize = 32;
constexpr uint32_t kFifoPointerMask = 0x03FFFFE0;
constexpr uint32_t kFifoPhysicalMask = 0x03FFFFFF;
constexpr uint32_t kCopyToFramebuffer = 1u << 14;
constexpr uint32_t kBpDrawDone = 0x45;
constexpr uint32_t kCopyClear = 1u << 11;
constexpr uint32_t kPixelFormatRgba6Z24 = 1;
constexpr uint32_t kPixelFormatZ24 = 3;
constexpr uint32_t kXfSize = 0x1100;
constexpr uint32_t kArrayCount = 16;
constexpr uint32_t kRamBase = 0x80000000;
constexpr uint32_t kArrayAddressMask = 0x1FFFFFFF;
constexpr float kViewportOffset = 342.0f;
constexpr float kEfbWidth = 640.0f;
constexpr float kEfbHeight = 528.0f;
constexpr float kDepthRange = 16777215.0f;
constexpr int kMaxLoggedCopies = 60;
constexpr uint32_t kTexCoordCount = 8;
constexpr size_t kArrayReadMargin = 256;
constexpr double kSlowFrameMs = 40.0;

enum Attribute : uint32_t { kNone = 0, kDirect = 1, kIndex8 = 2, kIndex16 = 3 };

struct Statistics {
    uint32_t draws = 0;
    uint32_t vertices = 0;
    uint32_t bp_writes = 0;
    uint32_t cp_writes = 0;
    uint32_t xf_words = 0;
    uint32_t lists = 0;
    uint32_t unknown = 0;
};

struct Element {
    uint32_t mode = kNone;
    uint32_t components = 0;
    uint32_t format = 0;
    uint32_t shift = 0;
    uint32_t direct_size = 0;
};

struct Layout {
    bool position_matrix = false;
    uint32_t texture_matrices = 0;
    Element position;
    Element normal;
    Element color[2];
    Element texture[kTexCoordCount];
    uint32_t size = 0;
};

struct Vertex {
    float position[3] = {0, 0, 0};
    float normal[3] = {0, 0, 1};
    float color[2][4] = {{1, 1, 1, 1}, {1, 1, 1, 1}};
    float texture[kTexCoordCount][2] = {};
    uint32_t position_matrix = 0;
    uint32_t texture_matrix[kTexCoordCount] = {};
    bool has_color[2] = {false, false};
};

std::vector<uint8_t> g_fifo;
uint32_t g_vcd_low = 0;
uint32_t g_vcd_high = 0;
uint32_t g_vat[3][8] = {};
uint32_t g_array_base[kArrayCount] = {};
uint32_t g_array_stride[kArrayCount] = {};
uint32_t g_bp[256] = {};
uint32_t g_konst[8] = {};
uint32_t g_bp_mask = 0xFFFFFF;
uint32_t g_xf[kXfSize] = {};
Statistics g_stats;
int g_logged_copies = 0;
int g_copy_total = 0;
std::atomic<uint64_t> g_frames_drawn{0};
int g_log_from = std::getenv("WP_LOG_FROM") ? std::atoi(std::getenv("WP_LOG_FROM")) : 0;
const char* g_log_level = std::getenv("WP_LOG_GX");
bool g_log = g_log_level != nullptr;
bool g_seen_register[3][0x1100] = {};

void note_register(int kind, uint32_t index, uint32_t value) {
    if (g_log && index < 0x1100 && !g_seen_register[kind][index]) {
        g_seen_register[kind][index] = true;
        log::write("gx", "register %s %04x first value %08x", kind == 0 ? "bp" : (kind == 1 ? "cp" : "xf"), index, value);
    }
}

bool g_log_draws = g_log_level != nullptr && g_log_level[0] == '2';
int g_logged_draws = 0;
int g_logged_prepared = 0;
bool g_render_enabled = std::getenv("WP_NO_RENDER") == nullptr;
bool g_log_fps = std::getenv("WP_LOG_FPS") != nullptr;
int g_frames = 0;
std::chrono::steady_clock::time_point g_fps_start = std::chrono::steady_clock::now();
std::atomic<bool> g_capture_requested{false};
FILE* g_capture = nullptr;
int g_capture_index = 0;
int g_capture_draws = 0;
bool g_capture_first = true;
uint32_t g_captured_bp[256] = {};
uint32_t g_captured_konst[8] = {};
uint32_t g_captured_xf[kXfSize] = {};
char g_capture_name[64] = {};

uint32_t be32(const uint8_t* data) {
    return (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
           (static_cast<uint32_t>(data[2]) << 8) | data[3];
}

uint32_t be16(const uint8_t* data) {
    return (static_cast<uint32_t>(data[0]) << 8) | data[1];
}

float bits_to_float(uint32_t bits) {
    float value;
    std::memcpy(&value, &bits, sizeof value);
    return value;
}

float xf_float(uint32_t index) {
    return bits_to_float(g_xf[index]);
}

uint32_t component_size(uint32_t format) {
    switch (format) {
    case 0:
    case 1:
        return 1;
    case 2:
    case 3:
        return 2;
    default:
        return 4;
    }
}

uint32_t color_size(uint32_t format) {
    static const uint32_t kSizes[] = {2, 3, 4, 2, 3, 4, 4, 4};
    return kSizes[format & 7];
}

uint32_t element_size(const Element& element) {
    switch (element.mode) {
    case kDirect:
        return element.direct_size;
    case kIndex8:
        return 1;
    case kIndex16:
        return 2;
    default:
        return 0;
    }
}

Layout build_layout(uint32_t vat) {
    Layout layout;
    uint32_t a = g_vat[0][vat];
    uint32_t b = g_vat[1][vat];
    uint32_t c = g_vat[2][vat];
    layout.position_matrix = (g_vcd_low & 1) != 0;
    layout.texture_matrices = (g_vcd_low >> 1) & 0xFF;
    layout.position.mode = (g_vcd_low >> 9) & 3;
    layout.position.components = (a & 1) ? 3 : 2;
    layout.position.format = (a >> 1) & 7;
    layout.position.shift = (a >> 4) & 31;
    layout.position.direct_size = layout.position.components * component_size(layout.position.format);
    layout.normal.mode = (g_vcd_low >> 11) & 3;
    layout.normal.components = (a & 0x200) ? 9 : 3;
    layout.normal.format = (a >> 10) & 7;
    layout.normal.direct_size = layout.normal.components * component_size(layout.normal.format);
    layout.color[0].mode = (g_vcd_low >> 13) & 3;
    layout.color[0].components = ((a >> 13) & 1) ? 4 : 3;
    layout.color[0].format = (a >> 14) & 7;
    layout.color[0].direct_size = color_size(layout.color[0].format);
    layout.color[1].mode = (g_vcd_low >> 15) & 3;
    layout.color[1].components = ((a >> 17) & 1) ? 4 : 3;
    layout.color[1].format = (a >> 18) & 7;
    layout.color[1].direct_size = color_size(layout.color[1].format);
    uint32_t counts[8] = {(a >> 21) & 1, b & 1, (b >> 9) & 1, (b >> 18) & 1, (b >> 27) & 1, (c >> 5) & 1, (c >> 14) & 1, (c >> 23) & 1};
    uint32_t formats[8] = {(a >> 22) & 7, (b >> 1) & 7, (b >> 10) & 7, (b >> 19) & 7, (b >> 28) & 7, (c >> 6) & 7, (c >> 15) & 7, (c >> 24) & 7};
    uint32_t shifts[8] = {(a >> 25) & 31, (b >> 4) & 31, (b >> 13) & 31, (b >> 22) & 31, c & 31, (c >> 9) & 31, (c >> 18) & 31, (c >> 27) & 31};
    for (uint32_t i = 0; i < kTexCoordCount; i++) {
        Element& element = layout.texture[i];
        element.mode = (g_vcd_high >> (2 * i)) & 3;
        element.components = counts[i] + 1;
        element.format = formats[i];
        element.shift = shifts[i];
        element.direct_size = element.components * component_size(element.format);
    }
    uint32_t size = layout.position_matrix ? 1 : 0;
    size += __builtin_popcount(layout.texture_matrices);
    size += element_size(layout.position);
    size += element_size(layout.normal);
    size += element_size(layout.color[0]);
    size += element_size(layout.color[1]);
    for (const Element& element : layout.texture) {
        size += element_size(element);
    }
    layout.size = size;
    return layout;
}

const std::array<float, 32> kShiftScale = [] {
    std::array<float, 32> scale{};
    for (int i = 0; i < 32; i++) {
        scale[i] = std::ldexp(1.0f, -i);
    }
    return scale;
}();

struct CachedLayout {
    uint32_t key[5] = {};
    bool valid = false;
    Layout layout;
};

const Layout& make_layout(uint32_t vat) {
    static CachedLayout cache[8];
    CachedLayout& entry = cache[vat];
    uint32_t key[5] = {g_vat[0][vat], g_vat[1][vat], g_vat[2][vat], g_vcd_low, g_vcd_high};
    if (!entry.valid || std::memcmp(entry.key, key, sizeof key) != 0) {
        std::memcpy(entry.key, key, sizeof key);
        entry.layout = build_layout(vat);
        entry.valid = true;
    }
    return entry.layout;
}

float read_number(const uint8_t* p, uint32_t format, uint32_t shift) {
    float value;
    switch (format) {
    case 0:
        value = static_cast<float>(p[0]);
        break;
    case 1:
        value = static_cast<float>(static_cast<int8_t>(p[0]));
        break;
    case 2:
        value = static_cast<float>(be16(p));
        break;
    case 3:
        value = static_cast<float>(static_cast<int16_t>(be16(p)));
        break;
    default:
        return bits_to_float(be32(p));
    }
    return value * kShiftScale[shift];
}

float read_normal_component(const uint8_t* p, uint32_t format) {
    switch (format) {
    case 0:
        return static_cast<float>(p[0]) * kShiftScale[7];
    case 1:
        return static_cast<float>(static_cast<int8_t>(p[0])) * kShiftScale[6];
    case 2:
        return static_cast<float>(be16(p)) * kShiftScale[15];
    case 3:
        return static_cast<float>(static_cast<int16_t>(be16(p))) * kShiftScale[14];
    default:
        return bits_to_float(be32(p));
    }
}

void read_color(const uint8_t* p, uint32_t format, float* out) {
    float r = 1, g = 1, b = 1, a = 1;
    switch (format) {
    case 0: {
        uint32_t v = be16(p);
        r = ((v >> 11) & 31) / 31.0f;
        g = ((v >> 5) & 63) / 63.0f;
        b = (v & 31) / 31.0f;
        break;
    }
    case 1:
    case 2:
        r = p[0] / 255.0f;
        g = p[1] / 255.0f;
        b = p[2] / 255.0f;
        break;
    case 3: {
        uint32_t v = be16(p);
        r = ((v >> 12) & 15) / 15.0f;
        g = ((v >> 8) & 15) / 15.0f;
        b = ((v >> 4) & 15) / 15.0f;
        a = (v & 15) / 15.0f;
        break;
    }
    case 4: {
        uint32_t v = (static_cast<uint32_t>(p[0]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[2];
        r = ((v >> 18) & 63) / 63.0f;
        g = ((v >> 12) & 63) / 63.0f;
        b = ((v >> 6) & 63) / 63.0f;
        a = (v & 63) / 63.0f;
        break;
    }
    default:
        r = p[0] / 255.0f;
        g = p[1] / 255.0f;
        b = p[2] / 255.0f;
        a = p[3] / 255.0f;
        break;
    }
    out[0] = r;
    out[1] = g;
    out[2] = b;
    out[3] = a;
}

// Matrix columns, so the three rows are computed together. The products and sums happen in the same
// order as row by row, so the results are the same bits.
using Lane = float __attribute__((vector_size(16)));

struct Columns {
    Lane c[4];
};

Columns load_columns(uint32_t base) {
    Columns m;
    for (uint32_t i = 0; i < 4; i++) {
        m.c[i] = Lane{xf_float(base + i), xf_float(base + 4 + i), xf_float(base + 8 + i), 0.0f};
    }
    return m;
}

inline Lane transform(const Columns& m, float x, float y, float z) {
    return m.c[0] * (Lane{} + x) + m.c[1] * (Lane{} + y) + m.c[2] * (Lane{} + z) + m.c[3];
}

Columns g_position_columns[64];
uint32_t g_position_columns_draw[64] = {};
uint32_t g_draw_number = 0;

// XF memory does not change inside a draw, so each matrix is loaded once per draw.
inline const Columns& position_columns(uint32_t matrix) {
    if (g_position_columns_draw[matrix] != g_draw_number) {
        g_position_columns_draw[matrix] = g_draw_number;
        g_position_columns[matrix] = load_columns(matrix * 4);
    }
    return g_position_columns[matrix];
}

const std::array<float, 256> kByteToUnit = [] {
    std::array<float, 256> table{};
    for (int i = 0; i < 256; i++) {
        table[i] = static_cast<float>(i) / 255.0f;
    }
    return table;
}();

struct ArrayState {
    uint32_t address;
    size_t stride;
    const uint8_t* base;
};

ArrayState g_arrays[kArrayCount];
uint32_t g_default_texture_matrix[kTexCoordCount];

void begin_vertex_arrays() {
    for (uint32_t i = 0; i < kArrayCount; i++) {
        uint32_t address = kRamBase | (g_array_base[i] & kArrayAddressMask);
        g_arrays[i].address = address;
        g_arrays[i].stride = g_array_stride[i];
        g_arrays[i].base = host(address);
    }
    for (uint32_t i = 0; i < kTexCoordCount; i++) {
        g_default_texture_matrix[i] = i < 4 ? (g_xf[0x1018] >> (6 + 6 * i)) & 0x3F : (g_xf[0x1019] >> (6 * (i - 4))) & 0x3F;
    }
}

const uint8_t* array_element_live(uint32_t array, uint32_t index) {
    uint32_t address = kRamBase | (g_array_base[array] & kArrayAddressMask);
    size_t offset = static_cast<size_t>(index) * g_array_stride[array];
    if (!render::guest_range_valid(address + offset, kArrayReadMargin)) {
        static const uint8_t zeros[kArrayReadMargin] = {};
        return zeros;
    }
    return host(address) + offset;
}

const uint8_t* array_element(uint32_t array, uint32_t index) {
    const ArrayState& state = g_arrays[array];
    size_t offset = static_cast<size_t>(index) * state.stride;
    if (static_cast<size_t>((state.address + offset) & kAddressMask) + kArrayReadMargin > kPhysicalSize) {
        static const uint8_t zeros[kArrayReadMargin] = {};
        return zeros;
    }
    return state.base + offset;
}

const uint8_t* fetch(const Element& element, uint32_t array, const uint8_t*& stream) {
    if (element.mode == kDirect) {
        const uint8_t* p = stream;
        stream += element.direct_size;
        return p;
    }
    uint32_t index;
    if (element.mode == kIndex8) {
        index = stream[0];
        stream += 1;
    } else {
        index = be16(stream);
        stream += 2;
    }
    return array_element(array, index);
}

// The caller keeps one vertex per draw: every vertex of a draw sets the same fields, the rest keep their defaults.
Vertex default_vertex() {
    Vertex vertex;
    vertex.position_matrix = g_xf[0x1018] & 0x3F;
    for (uint32_t i = 0; i < kTexCoordCount; i++) {
        vertex.texture_matrix[i] = g_default_texture_matrix[i];
    }
    return vertex;
}

void decode_vertex(const Layout& layout, bool has_textures, const uint8_t*& stream, Vertex& vertex) {
    if (layout.position_matrix) {
        vertex.position_matrix = stream[0] & 0x3F;
        stream++;
    }
    for (uint32_t mask = layout.texture_matrices; mask != 0; mask &= mask - 1) {
        vertex.texture_matrix[__builtin_ctz(mask)] = stream[0] & 0x3F;
        stream++;
    }
    if (layout.position.mode != kNone) {
        const uint8_t* p = fetch(layout.position, 0, stream);
        uint32_t step = component_size(layout.position.format);
        for (uint32_t i = 0; i < layout.position.components; i++) {
            vertex.position[i] = read_number(p + i * step, layout.position.format, layout.position.shift);
        }
    }
    if (layout.normal.mode != kNone) {
        const uint8_t* p = fetch(layout.normal, 1, stream);
        uint32_t step = component_size(layout.normal.format);
        vertex.normal[0] = read_normal_component(p, layout.normal.format);
        vertex.normal[1] = read_normal_component(p + step, layout.normal.format);
        vertex.normal[2] = read_normal_component(p + 2 * step, layout.normal.format);
    }
    for (uint32_t k = 0; k < 2; k++) {
        if (layout.color[k].mode != kNone) {
            const uint8_t* p = fetch(layout.color[k], 2 + k, stream);
            read_color(p, layout.color[k].format, vertex.color[k]);
            vertex.has_color[k] = true;
        }
    }
    if (!has_textures) {
        return;
    }
    for (uint32_t k = 0; k < kTexCoordCount; k++) {
        const Element& element = layout.texture[k];
        if (element.mode != kNone) {
            const uint8_t* p = fetch(element, 4 + k, stream);
            uint32_t step = component_size(element.format);
            for (uint32_t i = 0; i < element.components && i < 2; i++) {
                vertex.texture[k][i] = read_number(p + i * step, element.format, element.shift);
            }
        }
    }
}

uint8_t color_byte(float value) {
    return static_cast<uint8_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
}

void rasterize_colors(const Vertex& vertex, const float* eye, float out[2][4]) {
    uint8_t vertex_color[2][4];
    for (uint32_t k = 0; k < 2; k++) {
        uint32_t material = g_xf[0x100C + k];
        for (uint32_t i = 0; i < 4; i++) {
            vertex_color[k][i] = vertex.has_color[k] ? color_byte(vertex.color[k][i]) : static_cast<uint8_t>(material >> (24 - 8 * i));
        }
    }
    float normal[3] = {0, 0, 1};
    if ((g_xf[0x100E] | g_xf[0x100F] | g_xf[0x1010] | g_xf[0x1011]) & 2) {
        lighting::transform_normal(g_xf, vertex.position_matrix, vertex.normal, normal);
    }
    uint8_t result[2][4];
    lighting::light_channels(eye, normal, vertex_color, result);
    for (uint32_t k = 0; k < 2; k++) {
        for (uint32_t i = 0; i < 4; i++) {
            out[k][i] = kByteToUnit[result[k][i]];
        }
    }
}

void transform_position(const Vertex& vertex, float* eye) {
    Lane result = transform(position_columns(vertex.position_matrix), vertex.position[0], vertex.position[1], vertex.position[2]);
    eye[0] = result[0];
    eye[1] = result[1];
    eye[2] = result[2];
}

struct TexGenUnit {
    uint32_t source;
    bool projected;
    bool abc1;
    bool normalize;
    Columns post;
};

struct TexGenState {
    uint32_t count;
    bool dual;
    TexGenUnit unit[kTexCoordCount];
};

TexGenState g_texgen;

void begin_texture_coordinates() {
    g_texgen.count = std::min<uint32_t>(g_bp[0x00] & 15, kTexCoordCount);
    g_texgen.dual = (g_xf[0x1012] & 1) != 0;
    for (uint32_t i = 0; i < g_texgen.count; i++) {
        uint32_t info = g_xf[0x1040 + i];
        g_texgen.unit[i].source = (info >> 7) & 31;
        g_texgen.unit[i].projected = ((info >> 1) & 1) != 0;
        g_texgen.unit[i].abc1 = ((info >> 2) & 1) != 0;
        if (g_texgen.dual) {
            uint32_t post = g_xf[0x1050 + i];
            g_texgen.unit[i].normalize = ((post >> 8) & 1) != 0;
            g_texgen.unit[i].post = load_columns(0x500 + (post & 0x3F) * 4);
        }
    }
}

void generate_texture_coordinates(const Vertex& vertex, float out[8][3]) {
    const bool dual = g_texgen.dual;
    for (uint32_t i = 0; i < g_texgen.count; i++) {
        const TexGenUnit& unit = g_texgen.unit[i];
        uint32_t source = unit.source;
        float input[3] = {0, 0, 1};
        if (source == 0) {
            input[0] = vertex.position[0];
            input[1] = vertex.position[1];
            input[2] = vertex.position[2];
        } else if (source == 1) {
            input[0] = vertex.normal[0];
            input[1] = vertex.normal[1];
            input[2] = vertex.normal[2];
        } else if (source >= 5 && source < 13) {
            input[0] = vertex.texture[source - 5][0];
            input[1] = vertex.texture[source - 5][1];
        }
        if (!unit.abc1) {
            input[2] = 1.0f;
        }
        Lane coord = transform(position_columns(vertex.texture_matrix[i]), input[0], input[1], input[2]);
        if (!unit.projected) {
            coord[2] = 1.0f;
        }
        if (dual) {
            if (unit.normalize) {
                Lane square = coord * coord;
                float length = std::sqrt(square[0] + square[1] + square[2]);
                if (length > 0.0f) {
                    coord = coord / (Lane{} + length);
                }
            }
            coord = transform(unit.post, coord[0], coord[1], coord[2]);
        }
        if (coord[2] == 0.0f) {
            coord[0] = std::clamp(coord[0] / 2.0f, -1.0f, 1.0f);
            coord[1] = std::clamp(coord[1] / 2.0f, -1.0f, 1.0f);
            coord[2] = 1.0f;
        }
        out[i][0] = coord[0];
        out[i][1] = coord[1];
        out[i][2] = coord[2];
    }
}

struct ProjectionState {
    float a, b, c, d, e, f;
    bool orthographic;
    float x_scale, x_offset, y_scale, y_offset, z_scale, z_offset;
};

ProjectionState g_projection;

void begin_projection() {
    g_projection.a = xf_float(0x1020);
    g_projection.b = xf_float(0x1021);
    g_projection.c = xf_float(0x1022);
    g_projection.d = xf_float(0x1023);
    g_projection.e = xf_float(0x1024);
    g_projection.f = xf_float(0x1025);
    g_projection.orthographic = g_xf[0x1026] != 0;
    g_projection.x_scale = 2.0f * xf_float(0x101A) / kEfbWidth;
    g_projection.x_offset = 2.0f * (xf_float(0x101D) - kViewportOffset) / kEfbWidth - 1.0f;
    g_projection.y_scale = -2.0f * xf_float(0x101B) / kEfbHeight;
    g_projection.y_offset = 1.0f - 2.0f * (xf_float(0x101E) - kViewportOffset) / kEfbHeight;
    g_projection.z_scale = xf_float(0x101C);
    g_projection.z_offset = xf_float(0x101F);
}

bool project(const float* eye, float* screen) {
    const ProjectionState& p = g_projection;
    float x, y, z, w;
    if (p.orthographic) {
        x = p.a * eye[0] + p.b;
        y = p.c * eye[1] + p.d;
        z = p.e * eye[2] + p.f;
        w = 1.0f;
    } else {
        x = p.a * eye[0] + p.b * eye[2];
        y = p.c * eye[1] + p.d * eye[2];
        z = p.e * eye[2] + p.f;
        w = -eye[2];
    }
    screen[0] = x * p.x_scale + w * p.x_offset;
    screen[1] = y * p.y_scale + w * p.y_offset;
    screen[2] = (z * p.z_scale + w * p.z_offset) / kDepthRange;
    screen[3] = w;
    return std::isfinite(screen[0]) && std::isfinite(screen[1]) && std::isfinite(screen[2]) && std::isfinite(w);
}

struct Prepared {
    ScreenVertex vertex;
    bool valid;
};

bool prepare(const Vertex& vertex, ScreenVertex& out) {
    // Written as vector stores: a memset of this size becomes a string instruction with a high fixed cost.
    static_assert(sizeof(ScreenVertex) == 9 * sizeof(Lane));
    const Lane zero{};
    auto clear = [&](uint32_t i) { std::memcpy(reinterpret_cast<char*>(&out) + i * sizeof(Lane), &zero, sizeof zero); };
    clear(0), clear(1), clear(2), clear(3), clear(4), clear(5), clear(6), clear(7), clear(8);
    float eye[3];
    transform_position(vertex, eye);
    float screen[4] = {0, 0, 0, 1};
    bool valid = project(eye, screen);
    out.x = screen[0];
    out.y = screen[1];
    out.z = screen[2];
    out.w = screen[3];
    rasterize_colors(vertex, eye, out.color);
    generate_texture_coordinates(vertex, out.uv);
    return valid;
}

bool culled(const ScreenVertex& a, const ScreenVertex& b, const ScreenVertex& c) {
    uint32_t mode = (g_bp[0x00] >> 14) & 3;
    if (mode == 0) {
        return false;
    }
    if (mode == 3) {
        return true;
    }
    float area = a.x * (b.y * c.w - c.y * b.w) - a.y * (b.x * c.w - c.x * b.w) + a.w * (b.x * c.y - c.x * b.y);
    bool front = area < 0.0f;
    return mode == 1 ? !front : front;
}

// Triangles refer to the prepared vertices by index, so a shared vertex is copied and uploaded once.
struct Mesh {
    std::vector<ScreenVertex, UninitializedAllocator<ScreenVertex>> vertices;
    std::vector<uint8_t> valid;
    std::vector<uint32_t, UninitializedAllocator<uint32_t>> indices;
};

void emit_triangle(Mesh& mesh, uint32_t a, uint32_t b, uint32_t c) {
    if (!mesh.valid[a] || !mesh.valid[b] || !mesh.valid[c] || culled(mesh.vertices[a], mesh.vertices[b], mesh.vertices[c])) {
        return;
    }
    mesh.indices.push_back(a);
    mesh.indices.push_back(b);
    mesh.indices.push_back(c);
}

uint32_t g_indirect_draws = 0;
uint32_t g_coordinate_draws = 0;
std::atomic<uint32_t> g_skipped_presents{0};
#ifdef _WIN32
using ThreadClock = HANDLE;

ThreadClock current_thread_clock() {
    HANDLE thread = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread, THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0);
    return thread;
}

double thread_seconds(ThreadClock thread) {
    FILETIME created, exited, kernel, user;
    if (!thread || !GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
        return 0.0;
    }
    auto ticks = [](const FILETIME& time) { return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime; };
    return static_cast<double>(ticks(kernel) + ticks(user)) * 1e-7;
}
#else
using ThreadClock = clockid_t;

ThreadClock current_thread_clock() {
    clockid_t clock = CLOCK_THREAD_CPUTIME_ID;
    pthread_getcpuclockid(pthread_self(), &clock);
    return clock;
}

double thread_seconds(ThreadClock clock) {
    timespec time{};
    if (clock_gettime(clock, &time) != 0) {
        return 0.0;
    }
    return static_cast<double>(time.tv_sec) + static_cast<double>(time.tv_nsec) * 1e-9;
}
#endif

std::atomic<bool> g_cpu_clock_known{false};
ThreadClock g_cpu_clock{};

void count_indirect() {
    uint32_t stages = ((g_bp[0x00] >> 10) & 15) + 1;
    bool indirect = false;
    bool coordinates = false;
    for (uint32_t i = 0; i < stages; i++) {
        uint32_t stage = g_bp[0x10 + i];
        indirect |= (stage & (3u << 7)) != 0 || (stage & (3u << 9)) != 0;
        coordinates |= (stage & ((63u << 13) | (1u << 20))) != 0;
    }
    g_indirect_draws += indirect;
    g_coordinate_draws += coordinates && !indirect;
}

void emit_unculled(std::vector<ScreenVertex>& out, const ScreenVertex& a, const ScreenVertex& b, const ScreenVertex& c) {
    out.push_back(a);
    out.push_back(b);
    out.push_back(c);
}

ScreenVertex shifted(const ScreenVertex& vertex, float dx, float dy) {
    ScreenVertex result = vertex;
    result.x += dx * vertex.w;
    result.y += dy * vertex.w;
    return result;
}

void emit_line(std::vector<ScreenVertex>& out, const Prepared& a, const Prepared& b) {
    if (!a.valid || !b.valid || a.vertex.w <= 0.0f || b.vertex.w <= 0.0f) {
        return;
    }
    float width = static_cast<float>(g_bp[0x22] & 0xFF) / 6.0f;
    float sx = b.vertex.x / b.vertex.w - a.vertex.x / a.vertex.w;
    float sy = b.vertex.y / b.vertex.w - a.vertex.y / a.vertex.w;
    float dx = std::fabs(sx) * kEfbWidth;
    float dy = std::fabs(sy) * kEfbHeight;
    float ox = 0.0f;
    float oy = 0.0f;
    if (dy > dx) {
        ox = width / kEfbWidth;
    } else {
        oy = width / kEfbHeight;
    }
    ScreenVertex a0 = shifted(a.vertex, -ox, -oy);
    ScreenVertex a1 = shifted(a.vertex, ox, oy);
    ScreenVertex b0 = shifted(b.vertex, -ox, -oy);
    ScreenVertex b1 = shifted(b.vertex, ox, oy);
    LinePointOffsets offsets = line_point_offsets(g_bp);
    if (offsets.line_coordinates != 0) {
        bool negative = line_offset_negative_side(sx, sy, dy > dx);
        offset_texture_coordinates(negative ? a0 : a1, offsets.line_coordinates, offsets.line, 0.0f);
        offset_texture_coordinates(negative ? b0 : b1, offsets.line_coordinates, offsets.line, 0.0f);
    }
    emit_unculled(out, a0, a1, b1);
    emit_unculled(out, a0, b1, b0);
}

void emit_point(std::vector<ScreenVertex>& out, const Prepared& a) {
    if (!a.valid || a.vertex.w <= 0.0f) {
        return;
    }
    float size = static_cast<float>((g_bp[0x22] >> 8) & 0xFF) / 6.0f;
    float ox = size / kEfbWidth;
    float oy = size / kEfbHeight;
    ScreenVertex v0 = shifted(a.vertex, -ox, -oy);
    ScreenVertex v1 = shifted(a.vertex, ox, -oy);
    ScreenVertex v2 = shifted(a.vertex, ox, oy);
    ScreenVertex v3 = shifted(a.vertex, -ox, oy);
    LinePointOffsets offsets = line_point_offsets(g_bp);
    if (offsets.point_coordinates != 0) {
        offset_texture_coordinates(v0, offsets.point_coordinates, 0.0f, offsets.point);
        offset_texture_coordinates(v1, offsets.point_coordinates, offsets.point, offsets.point);
        offset_texture_coordinates(v2, offsets.point_coordinates, offsets.point, 0.0f);
    }
    emit_unculled(out, v0, v1, v2);
    emit_unculled(out, v0, v2, v3);
}

void capture_registers() {
    int written = 0;
    auto field = [&](const char* format, uint32_t index, uint32_t value) {
        std::fprintf(g_capture, format, index, value);
        if (++written % 8 == 0) {
            std::fputc(10, g_capture);
        }
    };
    for (uint32_t i = 0; i < 256; i++) {
        if (g_capture_first || g_bp[i] != g_captured_bp[i]) {
            field(" bp%02x=%06x", i, g_bp[i]);
            g_captured_bp[i] = g_bp[i];
        }
    }
    for (uint32_t i = 0; i < 8; i++) {
        if (g_capture_first || g_konst[i] != g_captured_konst[i]) {
            field(" konst%u=%06x", i, g_konst[i]);
            g_captured_konst[i] = g_konst[i];
        }
    }
    for (uint32_t i = 0; i < kXfSize; i++) {
        if ((g_capture_first && g_xf[i] != 0) || g_xf[i] != g_captured_xf[i]) {
            field(" xf%04x=%08x", i, g_xf[i]);
            g_captured_xf[i] = g_xf[i];
        }
    }
    g_capture_first = false;
    std::fputc(10, g_capture);
}

void capture_draw(uint8_t command, uint32_t count, size_t triangles, const Layout& layout, const Vertex* raw, const std::vector<Prepared>& vertices) {
    uint32_t vat = command & 7;
    std::fprintf(g_capture, "draw %d primitive=%u vat=%u vertices=%u triangles=%zu vcd=%08x %08x vat=%08x %08x %08x size=%u\n", g_capture_draws++,
                 (command >> 3) & 7, vat, count, triangles, g_vcd_low, g_vcd_high, g_vat[0][vat], g_vat[1][vat], g_vat[2][vat], layout.size);
    std::fprintf(g_capture, " arrays");
    for (uint32_t i = 0; i < kArrayCount; i++) {
        if (g_array_base[i] != 0) {
            std::fprintf(g_capture, " %u=%08x/%u", i, g_array_base[i], g_array_stride[i]);
        }
    }
    std::fputc(10, g_capture);
    capture_registers();
    uint32_t texgens = g_bp[0x00] & 15;
    for (uint32_t i = 0; i < count && i < 3; i++) {
        const Vertex& v = raw[i];
        const ScreenVertex& s = vertices[i].vertex;
        std::fprintf(g_capture, "  v%u pos=(%g %g %g) normal=(%g %g %g) pnmtx=%u screen=(%g %g %g %g)%s", i, v.position[0], v.position[1], v.position[2], v.normal[0],
                     v.normal[1], v.normal[2], v.position_matrix, s.x, s.y, s.z, s.w, vertices[i].valid ? "" : " invalid");
        for (uint32_t t = 0; t < kTexCoordCount; t++) {
            if (layout.texture[t].mode != 0) {
                std::fprintf(g_capture, " tex%u=(%g %g)", t, v.texture[t][0], v.texture[t][1]);
            }
        }
        for (uint32_t t = 0; t < texgens && t < kTexCoordCount; t++) {
            std::fprintf(g_capture, " uv%u=(%g %g %g) mtx%u=%u", t, s.uv[t][0], s.uv[t][1], s.uv[t][2], t, v.texture_matrix[t]);
        }
        std::fputc(10, g_capture);
    }
}

// Consecutive draws with no register write between them form one batch: the per-draw setup runs once and a
// vertex with the same stream bytes (the same direct data and array indices) is prepared once, as the vertex
// cache of the console does. The batch is handed to the renderer before the next register write.
constexpr uint32_t kCacheEntries = 1024;
constexpr uint32_t kCacheKeySize = 16;
constexpr uint32_t kBatchVertices = 48000;
constexpr uint32_t kBatchIndices = 180000;

struct CacheEntry {
    uint64_t key[2];
    uint32_t batch;
    uint32_t index;
};

struct Batch {
    Mesh mesh;
    Vertex vertex;
    const Layout* layout = nullptr;
    uint32_t vat = 0;
    uint32_t number = 0;
    bool open = false;
    bool has_textures = false;
    CacheEntry cache[kCacheEntries] = {};
    std::vector<uint32_t> order;
};

Batch g_batch;

#ifdef __SSE2__
#include "gx_vertex_groups.inc"
#endif

bool g_finish_deferred = false;

#include "gx_render_jobs.inc"

#ifdef WP_SPLIT_DRAWS
void submit_prepared(const ScreenVertex* vertices, uint32_t count, const uint32_t* indices, uint32_t index_count) {
    RenderJob* job = take_job();
    if (!render::capture_state(job->state)) {
        give_job(job);
        return;
    }
    job->grouped = false;
    job->count = count;
    job->prepared.assign(vertices, vertices + count);
    job->indices.assign(indices, indices + index_count);
    post_job(job);
}

// Triangles without shared vertices.
void submit_prepared(const std::vector<ScreenVertex>& vertices) {
    constexpr size_t kPart = 65535;
    std::vector<uint32_t> indices;
    for (size_t offset = 0; offset < vertices.size(); offset += kPart) {
        const uint32_t part = static_cast<uint32_t>(std::min(vertices.size() - offset, kPart));
        while (indices.size() < part) {
            indices.push_back(static_cast<uint32_t>(indices.size()));
        }
        submit_prepared(vertices.data() + offset, part, indices.data(), part);
    }
}
#endif

void end_batch() {
    if (!g_batch.open) {
        return;
    }
    g_batch.open = false;
    Mesh& mesh = g_batch.mesh;
#ifdef WP_SPLIT_DRAWS
    if (g_raw.count != 0) {
        if (!mesh.indices.empty() && ((g_bp[0x00] >> 14) & 3) != 3) {
            RenderJob* job = take_job();
            if (render::capture_state(job->state)) {
                capture_setup(job->setup);
                job->grouped = true;
                job->count = g_raw.count;
                job->raw.swap(g_raw.vertices);
                job->indices.swap(mesh.indices);
                post_job(job);
            } else {
                give_job(job);
            }
        }
        g_raw.count = 0;
    } else if (!mesh.indices.empty()) {
        submit_prepared(mesh.vertices.data(), static_cast<uint32_t>(mesh.vertices.size()), mesh.indices.data(), static_cast<uint32_t>(mesh.indices.size()));
    }
#else
#ifdef __SSE2__
    const ScreenVertex* vertices = mesh.vertices.data();
    uint32_t count = static_cast<uint32_t>(mesh.vertices.size());
    if (g_raw.count != 0) {
        if (!mesh.indices.empty()) {
            static VertexSetup setup;
            capture_setup(setup);
            prepare_raw_vertices(setup, g_raw.vertices.data(), g_raw.count);
            cull_raw_triangles(setup, mesh.indices);
            vertices = g_group_work.vertices.data();
            count = g_raw.count;
        }
        g_raw.count = 0;
    }
#else
    const ScreenVertex* vertices = mesh.vertices.data();
    uint32_t count = static_cast<uint32_t>(mesh.vertices.size());
#endif
    if (!mesh.indices.empty()) {
        render::draw_indexed(vertices, count, mesh.indices.data(), static_cast<uint32_t>(mesh.indices.size()));
    }
#endif
    mesh.vertices.clear();
    mesh.valid.clear();
    mesh.indices.clear();
}

void begin_batch(uint32_t vat) {
    count_indirect();
    g_draw_number++;
    begin_vertex_arrays();
    lighting::begin(g_xf);
    begin_texture_coordinates();
    begin_projection();
    g_batch.open = true;
    g_batch.number++;
    g_batch.vat = vat;
    g_batch.layout = &make_layout(vat);
    g_batch.vertex = default_vertex();
    g_batch.has_textures = false;
    for (const Element& element : g_batch.layout->texture) {
        g_batch.has_textures |= element.mode != kNone;
    }
}

uint32_t add_vertex(const uint8_t*& stream) {
    Mesh& mesh = g_batch.mesh;
    uint32_t index = static_cast<uint32_t>(mesh.vertices.size());
    decode_vertex(*g_batch.layout, g_batch.has_textures, stream, g_batch.vertex);
    mesh.vertices.emplace_back();
    mesh.valid.push_back(prepare(g_batch.vertex, mesh.vertices.back()));
    return index;
}

size_t batched_vertices() {
#ifdef __SSE2__
    return g_batch.mesh.vertices.size() + g_raw.count;
#else
    return g_batch.mesh.vertices.size();
#endif
}

#ifdef __SSE2__
// Room for the new vertices and for the copies that fill the last group of four.
void reserve_raw(uint32_t count) {
    size_t needed = g_raw.count + static_cast<size_t>(count) + 4;
    if (g_raw.vertices.size() < needed) {
        g_raw.vertices.resize(std::max(2 * g_raw.vertices.size(), needed));
    }
}

template <typename Indices>
void append_triangles(Indices& indices, uint32_t primitive, const uint32_t* vertices, uint32_t count) {
    uint32_t triangles = primitive <= 1 ? count / 4 * 2 : primitive == 2 ? count / 3 : count > 2 ? count - 2 : 0;
    size_t start = indices.size();
    indices.resize(start + 3 * static_cast<size_t>(triangles));
    uint32_t* out = indices.data() + start;
    auto emit = [&out](uint32_t a, uint32_t b, uint32_t c) {
        out[0] = a;
        out[1] = b;
        out[2] = c;
        out += 3;
    };
    if (primitive <= 1) {
        for (uint32_t i = 0; i + 3 < count; i += 4) {
            emit(vertices[i], vertices[i + 1], vertices[i + 2]);
            emit(vertices[i], vertices[i + 2], vertices[i + 3]);
        }
    } else if (primitive == 2) {
        for (uint32_t i = 0; i + 2 < count; i += 3) {
            emit(vertices[i], vertices[i + 1], vertices[i + 2]);
        }
    } else if (primitive == 3) {
        for (uint32_t i = 0; i + 2 < count; i++) {
            emit(vertices[i + (i & 1)], vertices[i + 1 - (i & 1)], vertices[i + 2]);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) {
            emit(vertices[0], vertices[i], vertices[i + 1]);
        }
    }
}

// Quads, triangles, strips and fans, whose vertices are prepared together when the batch ends.
void draw_grouped(uint32_t primitive, const uint8_t* stream, uint32_t count) {
    const Layout& layout = *g_batch.layout;
    reserve_raw(count);
    std::vector<uint32_t>& order = g_batch.order;
    if (order.size() < count) {
        order.resize(count);
    }
    uint32_t* vertices = order.data();
    const uint32_t size = layout.size;
    const uint8_t* end = stream + static_cast<size_t>(count) * size;
    if (size > kCacheKeySize) {
        for (uint32_t i = 0; i < count; i++) {
            vertices[i] = g_raw.count;
            decode_raw(layout, g_batch.has_textures, stream, g_raw.vertices[g_raw.count++]);
        }
    } else {
        const uint32_t bits = size * 8;
        const uint64_t low_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
        const uint64_t high_mask = bits >= 128 ? ~0ull : bits <= 64 ? 0 : (1ull << (bits - 64)) - 1;
        const uint32_t number = g_batch.number;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t key[2] = {0, 0};
            if (static_cast<size_t>(end - stream) >= sizeof key) {
                std::memcpy(key, stream, sizeof key);
                key[0] &= low_mask;
                key[1] &= high_mask;
            } else {
                std::memcpy(key, stream, size);
            }
            uint64_t hash = (key[0] ^ (key[1] * 0x9E3779B97F4A7C15ull)) * 0xD6E8FEB86659FD93ull;
            CacheEntry& entry = g_batch.cache[hash >> 54];
            if (entry.batch == number && ((entry.key[0] ^ key[0]) | (entry.key[1] ^ key[1])) == 0) {
                vertices[i] = entry.index;
                stream += size;
                continue;
            }
            uint32_t index = g_raw.count++;
            vertices[i] = index;
            decode_raw(layout, g_batch.has_textures, stream, g_raw.vertices[index]);
            entry = CacheEntry{{key[0], key[1]}, number, index};
        }
    }
    append_triangles(g_batch.mesh.indices, primitive, vertices, count);
}

#include "gx_list_runs.inc"
#endif

void draw_primitive(uint8_t command, const uint8_t* data, uint32_t count) {
    if (!g_render_enabled) {
        return;
    }
    static const bool batching = [] {
        const char* setting = std::getenv("WP_VERTEX_CACHE");
        return !setting || std::atoi(setting) != 0;
    }();
    bool single = !batching || g_capture || g_log_draws || ((command >> 3) & 7) >= 5;
    if (single || g_batch.vat != (command & 7u) || batched_vertices() + count > kBatchVertices || g_batch.mesh.indices.size() + 3 * static_cast<size_t>(count) > kBatchIndices) {
        end_batch();
    }
    if (!g_batch.open) {
        begin_batch(command & 7);
    }
#ifdef __SSE2__
    static const bool grouped = [] {
        const char* setting = std::getenv("WP_VERTEX_GROUPS");
        return !setting || std::atoi(setting) != 0;
    }();
    if (grouped && !single) {
        draw_grouped((command >> 3) & 7, data, count);
        return;
    }
#endif
    const Layout& layout = *g_batch.layout;
    Mesh& mesh = g_batch.mesh;
    size_t first_index = mesh.indices.size();
    std::vector<uint32_t>& vertices = g_batch.order;
    vertices.resize(count);
    const uint8_t* stream = data;
    static Vertex raw[3];
    if (single || layout.size > kCacheKeySize) {
        for (uint32_t i = 0; i < count; i++) {
            vertices[i] = add_vertex(stream);
            if (i < 3) {
                raw[i] = g_batch.vertex;
            }
        }
    } else {
        const uint32_t bits = layout.size * 8;
        const uint64_t low_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
        const uint64_t high_mask = bits >= 128 ? ~0ull : bits <= 64 ? 0 : (1ull << (bits - 64)) - 1;
        for (uint32_t i = 0; i < count; i++) {
            uint64_t key[2];
            if ((count - i) * static_cast<size_t>(layout.size) >= sizeof key) {
                std::memcpy(key, stream, sizeof key);
                key[0] &= low_mask;
                key[1] &= high_mask;
            } else {
                key[0] = key[1] = 0;
                std::memcpy(key, stream, layout.size);
            }
            uint64_t hash = (key[0] ^ (key[1] * 0x9E3779B97F4A7C15ull)) * 0xD6E8FEB86659FD93ull;
            CacheEntry& entry = g_batch.cache[hash >> 54];
            if (entry.batch == g_batch.number && entry.key[0] == key[0] && entry.key[1] == key[1]) {
                vertices[i] = entry.index;
                stream += layout.size;
                continue;
            }
            vertices[i] = add_vertex(stream);
            entry = CacheEntry{{key[0], key[1]}, g_batch.number, vertices[i]};
        }
    }
    uint32_t primitive = (command >> 3) & 7;
    static std::vector<ScreenVertex> triangles;
    triangles.clear();
    auto prepared = [&](uint32_t i) { return Prepared{mesh.vertices[vertices[i]], mesh.valid[vertices[i]] != 0}; };
    switch (primitive) {
    case 0:
    case 1:
        for (uint32_t i = 0; i + 3 < count; i += 4) {
            emit_triangle(mesh, vertices[i], vertices[i + 1], vertices[i + 2]);
            emit_triangle(mesh, vertices[i], vertices[i + 2], vertices[i + 3]);
        }
        break;
    case 2:
        for (uint32_t i = 0; i + 2 < count; i += 3) {
            emit_triangle(mesh, vertices[i], vertices[i + 1], vertices[i + 2]);
        }
        break;
    case 3:
        for (uint32_t i = 0; i + 2 < count; i++) {
            if (i & 1) {
                emit_triangle(mesh, vertices[i + 1], vertices[i], vertices[i + 2]);
            } else {
                emit_triangle(mesh, vertices[i], vertices[i + 1], vertices[i + 2]);
            }
        }
        break;
    case 4:
        for (uint32_t i = 1; i + 1 < count; i++) {
            emit_triangle(mesh, vertices[0], vertices[i], vertices[i + 1]);
        }
        break;
    case 5:
        for (uint32_t i = 0; i + 1 < count; i += 2) {
            emit_line(triangles, prepared(i), prepared(i + 1));
        }
        break;
    case 6:
        for (uint32_t i = 0; i + 1 < count; i++) {
            emit_line(triangles, prepared(i), prepared(i + 1));
        }
        break;
    default:
        for (uint32_t i = 0; i < count; i++) {
            emit_point(triangles, prepared(i));
        }
        break;
    }
    size_t triangle_count = (primitive < 5 ? mesh.indices.size() - first_index : triangles.size()) / 3;
    if (g_log_draws && g_copy_total >= g_log_from && g_logged_prepared < 4000) {
        g_logged_prepared++;
        uint32_t image0 = g_bp[0x88];
        const ScreenVertex& v0 = mesh.vertices[0];
        std::fprintf(stderr, "P copy=%d cmd=%02x n=%u tri=%zu stg=%u tg=%u cull=%u blend=%06x z=%06x map0=%u/%ux%u v0=(%.2f %.2f %.2f)%s tev0=%06x/%06x\n",
                     g_copy_total, command, count, triangle_count, ((g_bp[0x00] >> 10) & 15) + 1, g_bp[0x00] & 15, (g_bp[0x00] >> 14) & 3,
                     g_bp[0x41], g_bp[0x40], (image0 >> 20) & 15, (image0 & 0x3FF) + 1, ((image0 >> 10) & 0x3FF) + 1, v0.x, v0.y, v0.z,
                     mesh.valid[0] ? "" : " INVALID", g_bp[0xC0], g_bp[0xC1]);
        std::fprintf(stderr, "  regs=%06x %06x %06x %06x %06x %06x %06x %06x konst=%06x %06x %06x %06x order=%06x ksel=%06x c0=(%.2f %.2f %.2f %.2f) mat=%08x ctl=%08x\n",
                     g_bp[0xE0], g_bp[0xE1], g_bp[0xE2], g_bp[0xE3], g_bp[0xE4], g_bp[0xE5], g_bp[0xE6], g_bp[0xE7], g_konst[0], g_konst[1], g_konst[2],
                     g_konst[3], g_bp[0x28], g_bp[0xF6], mesh.vertices[0].color[0][0], mesh.vertices[0].color[0][1], mesh.vertices[0].color[0][2],
                     mesh.vertices[0].color[0][3], g_xf[0x100C], g_xf[0x100E]);
    }
    if (g_capture) {
        std::vector<Prepared> shown;
        for (uint32_t i = 0; i < count && i < 3; i++) {
            shown.push_back(prepared(i));
        }
        capture_draw(command, count, triangle_count, layout, raw, shown);
    }
    if (primitive >= 5) {
#ifdef WP_SPLIT_DRAWS
        submit_prepared(triangles);
#else
        render::draw(triangles.data(), static_cast<uint32_t>(triangles.size()));
#endif
    }
    if (single) {
        end_batch();
    }
}

void report_copy() {
    if (!g_log || g_logged_copies >= kMaxLoggedCopies) {
        return;
    }
    g_logged_copies++;
    std::fprintf(stderr, "GX copy: draws=%u vertices=%u bp=%u cp=%u xf=%u lists=%u unknown=%u\n", g_stats.draws,
                 g_stats.vertices, g_stats.bp_writes, g_stats.cp_writes, g_stats.xf_words, g_stats.lists,
                 g_stats.unknown);
    g_stats = Statistics{};
}

void capture_frame_boundary() {
    if (g_capture) {
        std::fprintf(g_capture, "end of frame, %d draws\n", g_capture_draws);
        std::fclose(g_capture);
        g_capture = nullptr;
        drain_jobs();
        render::dump_copies(nullptr);
        char image[80];
        std::snprintf(image, sizeof image, "%s.png", g_capture_name);
        video::save_next_frame(image);
        std::fprintf(stderr, "GX capture saved to %s.txt and %s.png", g_capture_name, g_capture_name);
        std::fputc(10, stderr);
        log::write("gx", "capture saved to %s.txt and %s.png", g_capture_name, g_capture_name);
        return;
    }
    static const char* scheduled = std::getenv("WP_CAPTURE_AT");
    static const auto start = std::chrono::steady_clock::now();
    bool due = false;
    if (scheduled) {
        static const char* next = scheduled;
        if (*next && std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() >= std::atof(next)) {
            due = true;
            const char* comma = std::strchr(next, ',');
            next = comma ? comma + 1 : next + std::strlen(next);
        }
    }
    if (!g_capture_requested.exchange(false) && !due) {
        return;
    }
    std::error_code created;
    std::filesystem::create_directories("captures", created);
    char path[80];
    while (true) {
        std::snprintf(g_capture_name, sizeof g_capture_name, "captures/gx_capture_%03d", ++g_capture_index);
        std::snprintf(path, sizeof path, "%s.txt", g_capture_name);
        FILE* existing = std::fopen(path, "rb");
        if (!existing) {
            break;
        }
        std::fclose(existing);
    }
    g_capture = std::fopen(path, "w");
    drain_jobs();
    render::dump_copies(g_capture_name);
    g_capture_draws = 0;
    g_capture_first = true;
}

render::CopyFilter copy_filter(uint32_t control) {
    static constexpr float kGamma[4] = {1.0f, 1.7f, 2.2f, 2.2f};
    uint64_t bits = g_bp[0x53] | (static_cast<uint64_t>(g_bp[0x54]) << 24);
    uint32_t weights[7];
    for (int i = 0; i < 7; i++) {
        weights[i] = static_cast<uint32_t>((bits >> (6 * i)) & 0x3F);
    }
    render::CopyFilter filter;
    filter.coefficients[0] = weights[0] + weights[1];
    filter.coefficients[1] = weights[2] + weights[3] + weights[4];
    filter.coefficients[2] = weights[5] + weights[6];
    static const settings::LiveFlag filter_enabled("video.copy_filter", "WP_COPY_FILTER");
    if (!filter_enabled()) {
        filter.coefficients[1] += filter.coefficients[0] + filter.coefficients[2];
        filter.coefficients[0] = 0;
        filter.coefficients[2] = 0;
    }
    filter.gamma = kGamma[(control >> 7) & 3];
    filter.clamp_top = (control & 1) != 0;
    filter.clamp_bottom = (control & 2) != 0;
    return filter;
}

void execute_copy(uint32_t value) {
    g_copy_total++;
    report_copy();
    if (!g_render_enabled) {
        return;
    }
    if (g_capture && !(value & kCopyToFramebuffer)) {
        std::fprintf(g_capture, "copy to texture at %06x, source %06x size %06x, control %06x, pixel format %06x\n", g_bp[0x4B] << 5, g_bp[0x49], g_bp[0x4A], value, g_bp[0x43]);
    }
    if (value & kCopyToFramebuffer) {
        capture_frame_boundary();
        uint32_t source = g_bp[0x49];
        uint32_t size = g_bp[0x4A];
        int x = static_cast<int>(source & 0x3FF);
        int y = static_cast<int>((source >> 10) & 0x3FF);
        int width = static_cast<int>(size & 0x3FF) + 1;
        int height = static_cast<int>((size >> 10) & 0x3FF) + 1;
        {
            g_frames++;
            g_frames_drawn++;
            auto now = std::chrono::steady_clock::now();
            static auto previous_frame = now;
            double frame_ms = std::chrono::duration<double>(now - previous_frame).count() * 1000.0;
            previous_frame = now;
            if (frame_ms > kSlowFrameMs) {
                log::write("frame", "slow frame: %.0f ms", frame_ms);
            }
            double seconds = std::chrono::duration<double>(now - g_fps_start).count();
            if (seconds >= 1.0) {
                uint32_t batches = 0;
                uint32_t vertices = 0;
                double batch_seconds = 0.0;
                render::take_statistics(batches, vertices, batch_seconds);
                uint32_t write_backs = 0;
                double write_back_seconds = 0.0;
                render::take_copy_statistics(write_backs, write_back_seconds);
                if (g_log_fps) {
                    std::fprintf(stderr, "fps %.1f batches %u vertices %u cpu-side draw time %.0f ms", g_frames / seconds, batches, vertices, batch_seconds * 1000.0);
                    std::fputc(10, stderr);
                }
                log::write("fps", "%.1f fps, %u draw batches, %u vertices, %.0f ms drawing, %u draws with indirect texturing, %u with wrapped coordinates, %u presents skipped", g_frames / seconds, batches,
                           vertices, batch_seconds * 1000.0, g_indirect_draws, g_coordinate_draws, g_skipped_presents.exchange(0));
                static double previous_cpu = 0.0;
                static double previous_gpu = 0.0;
                double cpu = g_cpu_clock_known.load() ? thread_seconds(g_cpu_clock) : 0.0;
                static const ThreadClock gpu_clock = current_thread_clock();
                double gpu = thread_seconds(gpu_clock);
                static double previous_render = 0.0;
                double drawing = g_render_clock_known.load() ? thread_seconds(g_render_clock) : 0.0;
                log::write("copies", "%u EFB copies written back to RAM, %.1f ms waiting for the GPU", write_backs, write_back_seconds * 1000.0);
                log::write("memory", "%llu MB private memory, %llu KB of graphics commands queued", static_cast<unsigned long long>(private_memory_mb()),
                           static_cast<unsigned long long>(g_queued_bytes.load() >> 10));
                uint32_t input_calls = 0;
                double input_seconds = input::take_sample_seconds(input_calls);
                log::write("input", "%u input reads, %.2f ms in total", input_calls, input_seconds * 1000.0);
                double idle = idle_share();
                if (idle >= 0.0) {
                    log::write("threads", "CPU thread busy %.0f%% (guest idle %.0f%%, %.0f%% waiting for graphics), GPU thread busy %.0f%%, render thread busy %.0f%%", (cpu - previous_cpu) * 100.0 / seconds, idle * 100.0, graphics_wait_share() * 100.0, (gpu - previous_gpu) * 100.0 / seconds, (drawing - previous_render) * 100.0 / seconds);
                } else {
                    log::write("threads", "CPU thread busy %.0f%%, GPU thread busy %.0f%%", (cpu - previous_cpu) * 100.0 / seconds, (gpu - previous_gpu) * 100.0 / seconds);
                }
                previous_cpu = cpu;
                previous_gpu = gpu;
                previous_render = drawing;
                g_indirect_draws = 0;
                g_coordinate_draws = 0;
                video::update_statistics(g_frames / seconds);
                g_frames = 0;
                g_fps_start = now;
            }
        }
        render::copy_to_framebuffer(x, y, width, height, (g_bp[0x43] & 7) == kPixelFormatZ24, copy_filter(value));
        post_frame_end();
    } else {
        uint32_t source = g_bp[0x49];
        uint32_t size = g_bp[0x4A];
        int x = static_cast<int>(source & 0x3FF);
        int y = static_cast<int>((source >> 10) & 0x3FF);
        int width = static_cast<int>(size & 0x3FF) + 1;
        int height = static_cast<int>((size >> 10) & 0x3FF) + 1;
        uint32_t address = kRamBase | ((g_bp[0x4B] & 0xFFFFFF) << 5);
        uint32_t coded = (value >> 3) & 15;
        uint32_t format = coded / 2 + (coded & 1) * 8;
        render::copy_to_texture(address, g_bp[0x4D] & 0x3FF, x, y, width, height, (value & (1u << 9)) != 0, format, (value & (1u << 15)) != 0, (g_bp[0x43] & 7) == kPixelFormatZ24,
                                (g_bp[0x43] & 7) == kPixelFormatRgba6Z24, copy_filter(value));
    }
    if (value & kCopyClear) {
        uint32_t source = g_bp[0x49];
        uint32_t size = g_bp[0x4A];
        render::clear(static_cast<int>(source & 0x3FF), static_cast<int>((source >> 10) & 0x3FF), static_cast<int>(size & 0x3FF) + 1,
                      static_cast<int>((size >> 10) & 0x3FF) + 1);
    }
}

std::atomic<bool> g_finish_pending{false};
// In an online match the draw done interrupt must reach the game at the same moment in every computer, however long each
// one takes to draw. So it comes a fixed time of the virtual clock after its command was sent, and the game waits then
// if the graphics thread is not that far yet. Nothing else that thread does can be seen by the game.
const bool g_timed_finish = vclock::online();
uint64_t g_finishes_parsed = 0;  // graphics thread

const bool g_threaded = [] {
    if (vclock::deterministic() && !vclock::online()) {
        return false;
    }
    const char* setting = std::getenv("WP_GPU_THREAD");
    return !setting || std::atoi(setting) != 0;
}();

// The guest expects every EFB copy to be in RAM when the draw done interrupt fires. Waiting for the GPU
// here would stall the whole command thread, so the interrupt is held back until the copies have landed.
void settle_finish() {
    if (!g_finish_deferred) {
        return;
    }
    render::poll_copies();
    if (!render::copies_pending()) {
        g_finish_deferred = false;
        g_finish_pending = true;
        wake_idle_guest();
    }
}

void load_bp(uint32_t word) {
    uint32_t reg = word >> 24;
    uint32_t value = word & 0xFFFFFF;
    g_stats.bp_writes++;
    note_register(0, reg, value);
    if (reg == kBpMask) {
        g_bp_mask = value;
        return;
    }
    uint32_t mask = g_bp_mask;
    g_bp_mask = 0xFFFFFF;
    if (reg >= 0xE0 && reg <= 0xE7 && (value & (1u << 23))) {
        g_konst[reg - 0xE0] = (g_konst[reg - 0xE0] & ~mask) | (value & mask);
        return;
    }
    g_bp[reg] = (g_bp[reg] & ~mask) | (value & mask);
    if (reg == kBpDrawDone && (value & 2)) {
        static const settings::LiveFlag wait_for_copies("video.copy_wait", "WP_COPY_WAIT");
        if (g_timed_finish) {
            g_finishes_parsed++;
        } else if (g_threaded && !wait_for_copies()) {
            g_finish_pending = true;
            wake_idle_guest();
        } else if (g_threaded) {
            post_task([] {
                g_finish_deferred = true;
                settle_finish();
            });
        } else {
            render::finish_copies();
            g_finish_pending = true;
        }
    } else if (reg == kBpCopyExecute) {
        execute_copy(g_bp[reg]);
    } else if (reg == kBpInvalidateTexture) {
        render::invalidate_textures();
    } else if (reg == kBpLoadTlut) {
        uint32_t address = kRamBase | ((g_bp[0x64] & 0xFFFFFF) << 5);
        render::load_tlut(address, (g_bp[reg] & 0x3FF) << 9, ((g_bp[reg] >> 10) & 0x7FF) << 5);
    }
}

void load_cp(uint8_t reg, uint32_t value) {
    g_stats.cp_writes++;
    note_register(1, reg, value);
    if (reg == 0x50) {
        g_vcd_low = value;
    } else if (reg == 0x60) {
        g_vcd_high = value;
    } else if (reg >= 0x70 && reg < 0x98) {
        g_vat[(reg >> 4) - 7][reg & 7] = value;
    } else if (reg >= 0xA0 && reg < 0xB0) {
        g_array_base[reg - 0xA0] = value;
    } else if (reg >= 0xB0 && reg < 0xC0) {
        g_array_stride[reg - 0xB0] = value & 0xFF;
    }
}

void write_xf(uint32_t address, uint32_t value) {
    if (address < kXfSize) {
        if (address >= 0x1000) {
            note_register(2, address, value);
        }
        g_xf[address] = value;
    }
}

void indexed_xf_load(uint8_t command, uint32_t word) {
    uint32_t array = 12 + ((command >> 3) & 3);
    uint32_t index = word >> 16;
    uint32_t count = ((word >> 12) & 15) + 1;
    uint32_t address = word & 0xFFF;
    const uint8_t* source = array_element_live(array, index);
    for (uint32_t i = 0; i < count; i++) {
        write_xf(address + i, be32(source + 4 * i));
    }
}

size_t parse(const uint8_t* data, size_t size, bool list);

size_t parse_one(const uint8_t* data, size_t size, bool list) {
    uint8_t command = data[0];
    if (!(command & kCommandDrawMask) && command != kCommandNop && command != kCommandMetrics && command != kCommandCallList) {
        end_batch();
    }
    if (command == kCommandNop || command == kCommandMetrics || command == kCommandInvalidate) {
        return 1;
    }
    if (command == kCommandLoadCp) {
        if (size < 6) {
            return 0;
        }
        load_cp(data[1], be32(data + 2));
        return 6;
    }
    if (command == kCommandLoadXf) {
        if (size < 5) {
            return 0;
        }
        uint32_t header = be32(data + 1);
        uint32_t count = (header >> 16) + 1;
        if (size < 5 + 4 * static_cast<size_t>(count)) {
            return 0;
        }
        for (uint32_t i = 0; i < count; i++) {
            write_xf((header & 0xFFFF) + i, be32(data + 5 + 4 * i));
        }
        g_stats.xf_words += count;
        return 5 + 4 * static_cast<size_t>(count);
    }
    if ((command & 0xE7) == 0x20) {
        if (size < 5) {
            return 0;
        }
        indexed_xf_load(command, be32(data + 1));
        g_stats.xf_words++;
        return 5;
    }
    if (command == kCommandCallList) {
        if (size < 9) {
            return 0;
        }
        uint32_t address = be32(data + 1);
        uint32_t length = be32(data + 5);
        g_stats.lists++;
        if (static_cast<uint64_t>(address & 0x1FFFFFFF) + length > kPhysicalSize) {
            std::fprintf(stderr, "GX display list out of range: address=%08x length=%08x list=%d\n", address, length, list);
            g_stats.unknown++;
            return 9;
        }
        if (!list) {
            parse(host(address), length, true);
        }
        return 9;
    }
    if (command == kCommandLoadBp) {
        if (size < 5) {
            return 0;
        }
        load_bp(be32(data + 1));
        return 5;
    }
    if (command & kCommandDrawMask) {
        if (size < 3) {
            return 0;
        }
        __builtin_prefetch(data + 192);
        uint32_t count = be16(data + 1);
        const Layout& layout = make_layout(command & 7);
        size_t total = 3 + static_cast<size_t>(count) * layout.size;
        if (size < total) {
            return 0;
        }
        if (g_log_draws && g_copy_total >= g_log_from && g_logged_draws < 60) {
            g_logged_draws++;
            std::fprintf(stderr, "GX draw %02x count=%u size=%u vcd=%08x/%08x\n", command, count, layout.size, g_vcd_low, g_vcd_high);
        }
        draw_primitive(command, data + 3, count);
        g_stats.draws++;
        g_stats.vertices += count;
        return total;
    }
    g_stats.unknown++;
    return 1;
}

size_t parse(const uint8_t* data, size_t size, bool list) {
    size_t offset = 0;
    while (offset < size) {
#ifdef __SSE2__
        if (list && (data[offset] & kCommandDrawMask)) {
            if (size_t run = draw_run(data + offset, size - offset)) {
                offset += run;
                continue;
            }
        }
#endif
        size_t used = parse_one(data + offset, size - offset, list);
        if (used == 0) {
            break;
        }
        offset += used;
    }
    if (!list) {
        end_batch();
    }
    return offset;
}

}

const uint32_t* bp_registers() {
    return g_bp;
}

const uint32_t* konst_registers() {
    return g_konst;
}

const uint32_t* xf_registers() {
    return g_xf;
}

uint32_t register32(uint32_t address) {
    uint32_t value;
    std::memcpy(&value, host(address), sizeof value);
    return __builtin_bswap32(value);
}

uint16_t register16(uint32_t address) {
    uint16_t value;
    std::memcpy(&value, host(address), sizeof value);
    return __builtin_bswap16(value);
}

bool record_display_list(const uint8_t* data, unsigned bytes) {
    uint32_t pi_base = register32(kPiFifoBase) & kFifoPhysicalMask;
    uint32_t cp_base = (register16(kCpFifoBaseLow) | (static_cast<uint32_t>(register16(kCpFifoBaseHigh)) << 16)) & kFifoPhysicalMask;
    if (cp_base == 0 || pi_base == cp_base) {
        return false;
    }
    uint32_t pointer = register32(kPiFifoWritePointer);
    uint32_t address = pointer & kFifoPhysicalMask;
    std::memcpy(host(kRamBase | address), data, bytes);
    uint32_t written = __builtin_bswap32((pointer & ~kFifoPhysicalMask) | (address + bytes));
    std::memcpy(host(kPiFifoWritePointer), &written, sizeof written);
    return true;
}

void store16(uint32_t address, uint16_t value) {
    uint16_t stored = __builtin_bswap16(value);
    std::memcpy(host(address), &stored, sizeof stored);
}

void store32(uint32_t address, uint32_t value) {
    uint32_t stored = __builtin_bswap32(value);
    std::memcpy(host(address), &stored, sizeof stored);
}

uint32_t cp_register(uint32_t low) {
    return register16(low) | (static_cast<uint32_t>(register16(low + 2)) << 16);
}

void set_cp_register(uint32_t low, uint32_t value) {
    store16(low, static_cast<uint16_t>(value));
    store16(low + 2, static_cast<uint16_t>(value >> 16));
}

uint8_t g_gather_pipe[kGatherPipeSize];
unsigned g_gather_count = 0;

void gather_pipe_burst() {
    uint32_t pi_write = register32(kPiFifoWritePointer);
    uint32_t pi_end = register32(kPiFifoEnd) & kFifoPointerMask;
    uint32_t pi_base = register32(kPiFifoBase) & kFifoPointerMask;
    uint32_t address = pi_write & kFifoPointerMask;
    if (address != 0 && render::guest_range_valid(kRamBase | address, kGatherPipeSize)) {
        std::memcpy(host(kRamBase | address), g_gather_pipe, kGatherPipeSize);
    }
    uint32_t next = address == pi_end ? pi_base : address + kGatherPipeSize;
    store32(kPiFifoWritePointer, (pi_write & ~kFifoPhysicalMask) | next);
    uint32_t cp_end = cp_register(kCpFifoEndLow) & kFifoPointerMask;
    uint32_t cp_base = cp_register(kCpFifoBaseLow) & kFifoPointerMask;
    uint32_t cp_write = cp_register(kCpWritePointerLow) & kFifoPointerMask;
    cp_write = cp_write == cp_end ? cp_base : cp_write + kGatherPipeSize;
    set_cp_register(kCpWritePointerLow, cp_write);
    set_cp_register(kCpReadPointerLow, cp_write);
    set_cp_register(kCpDistanceLow, 0);
}

bool linked_mode() {
    uint16_t control = register16(kCpControl);
    if ((control & (kCpReadEnable | kCpLinkEnable)) != (kCpReadEnable | kCpLinkEnable)) {
        return false;
    }
    uint32_t pi_base = register32(kPiFifoBase) & kFifoPhysicalMask;
    uint32_t cp_base = cp_register(kCpFifoBaseLow) & kFifoPhysicalMask;
    return cp_base != 0 && pi_base == cp_base;
}

void push(uint64_t value, unsigned bytes) {
    uint64_t swapped = __builtin_bswap64(value << (8 * (8 - bytes)));
    const uint8_t* data = reinterpret_cast<const uint8_t*>(&swapped);
    if (record_display_list(data, bytes)) {
        return;
    }
    if (linked_mode()) {
        unsigned first = std::min(bytes, kGatherPipeSize - g_gather_count);
        std::memcpy(g_gather_pipe + g_gather_count, data, first);
        g_gather_count += first;
        if (g_gather_count == kGatherPipeSize) {
            gather_pipe_burst();
            g_gather_count = bytes - first;
            std::memcpy(g_gather_pipe, data + first, g_gather_count);
        }
    }
    g_fifo.insert(g_fifo.end(), data, data + bytes);
    if (g_fifo.size() >= kFlushThreshold) {
        process();
    }
}

void settle_timed_finish();

bool take_finish_interrupt() {
    settle_timed_finish();
    if (!(register16(kPeControl) & kPeFinishEnable)) {
        return false;
    }
    return g_finish_pending.exchange(false);
}

bool finish_waiting() {
    return (register16(kPeControl) & kPeFinishEnable) && g_finish_pending;
}

void write_pixel_engine_control(uint16_t value) {
    store16(kPeControl, value & (kPeTokenEnable | kPeFinishEnable));
    if (value & kPeFinishClear) {
        g_finish_pending = false;
    }
}

uint64_t frames_drawn() {
    return g_frames_drawn.load();
}

bool commands_pending() {
    return g_unfinished_items.load(std::memory_order_relaxed) > 0;
}

void request_capture() {
    g_capture_requested = true;
}

namespace {

// The render thread adds a stage, so one more frame can be on its way.
const int kMaxFramesAhead = g_render_threaded ? 3 : 2;

struct GpuItem {
    std::vector<uint8_t> bytes;
    std::function<void()> task;
    bool frame = false;
    uint64_t number = 0;  // of the commands, in an online match
};

struct GpuQueue {
    std::mutex lock;
    std::condition_variable work;
    std::condition_variable space;
    std::deque<GpuItem> items;
    int frames = 0;
    bool started = false;
};

GpuQueue g_gpu;

constexpr std::chrono::microseconds kFinishSpin(40);

const int64_t g_finish_delay_ns = [] {
    const char* setting = std::getenv("WP_ONLINE_FINISH_US");
    return static_cast<int64_t>(setting ? std::atoi(setting) : 2000) * 1000;
}();

struct ExpectedFinish {
    uint64_t number;
    int64_t due_ns;
};

struct TimedFinish {
    // Game thread.
    std::deque<ExpectedFinish> expected;
    uint8_t tail[4] = {};
    uint64_t sent = 0;
    int64_t frame_start_ns = 0;  // of the virtual clock
    uint32_t in_frame = 0;
    double waited = 0.0;
    double longest = 0.0;
    uint32_t delivered = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    // Both threads.
    std::atomic<uint64_t> parsed{0};
    std::atomic<bool> waiting{false};
    std::mutex lock;
    std::condition_variable progress;
    std::deque<uint64_t> found;  // the numbers of the commands that had a draw done
};

TimedFinish g_timed;

// Whether the commands may contain a draw done (GXSetDrawDone writes these five bytes). Vertices could have the same
// bytes by chance: then the game waits for nothing, but no interrupt comes, because only the parsed commands count.
bool may_finish(const std::vector<uint8_t>& bytes) {
    static constexpr uint8_t kPattern[5] = {kCommandLoadBp, kBpDrawDone, 0, 0, 2};
    uint8_t joint[8];
    const size_t head = std::min<size_t>(4, bytes.size());
    std::memcpy(joint, g_timed.tail, 4);
    std::memcpy(joint + 4, bytes.data(), head);
    bool found = false;
    for (size_t i = 0; i + 5 <= 4 + head; i++) {
        found = found || std::memcmp(joint + i, kPattern, 5) == 0;
    }
    const uint8_t* at = bytes.data();
    const uint8_t* end = at + bytes.size();
    while (!found && end - at >= 5) {
        at = static_cast<const uint8_t*>(std::memchr(at, kPattern[0], static_cast<size_t>(end - at - 4)));
        if (!at) {
            break;
        }
        found = std::memcmp(at, kPattern, 5) == 0;
        at++;
    }
    std::memmove(g_timed.tail, joint + head, 4);
    if (bytes.size() >= 4) {
        std::memcpy(g_timed.tail, bytes.data() + bytes.size() - 4, 4);
    }
    return found;
}

// The first draw done of a frame comes late, so that the graphics thread can work at the same time as the game. Some
// games wait for a dozen in each frame, one after another, and that long for each would not fit in it.
int64_t finish_due() {
    constexpr int64_t kFrameNs = 16000000;
    const int64_t now = vclock::now_ns();
    if (now - g_timed.frame_start_ns >= kFrameNs) {
        g_timed.frame_start_ns = now;
        g_timed.in_frame = 0;
    }
    static constexpr int64_t kShare[] = {1, 2, 4, 10};
    const int64_t due = now + g_finish_delay_ns / kShare[std::min<uint32_t>(g_timed.in_frame++, 3)];
    return g_timed.expected.empty() ? due : std::max(due, g_timed.expected.back().due_ns);
}

// Game thread: numbers the commands, and notes when their draw done is due.
uint64_t number_commands(const std::vector<uint8_t>& bytes) {
    const uint64_t number = ++g_timed.sent;
    if (may_finish(bytes)) {
        g_timed.expected.push_back({number, finish_due()});
    }
    return number;
}

void commands_parsed(uint64_t number, uint64_t finishes_before) {
    if (g_finishes_parsed != finishes_before) {
        std::lock_guard<std::mutex> hold(g_timed.lock);
        g_timed.found.push_back(number);
    }
    g_timed.parsed.store(number);
    if (g_timed.waiting.load()) {
        { std::lock_guard<std::mutex> hold(g_timed.lock); }
        g_timed.progress.notify_one();
    }
}


void gpu_thread() {
    std::vector<uint8_t> buffer;
    while (true) {
        std::unique_lock<std::mutex> hold(g_gpu.lock);
        if (g_gpu.items.empty()) {
            hold.unlock();
            if (g_render_threaded) {
                announce_jobs();
            } else {
                render::poll_copies();
                settle_finish();
            }
            hold.lock();
        }
        while (g_gpu.items.empty()) {
            if (!g_render_threaded && (render::copies_pending() || g_finish_deferred)) {
                // Copies are still in flight: check on them again shortly instead of blocking on the GPU.
                if (!g_gpu.work.wait_for(hold, std::chrono::milliseconds(1), [] { return !g_gpu.items.empty(); })) {
                    hold.unlock();
                    render::poll_copies();
                    settle_finish();
                    hold.lock();
                }
            } else {
                g_gpu.work.wait(hold, [] { return !g_gpu.items.empty(); });
            }
        }
        GpuItem item = std::move(g_gpu.items.front());
        g_gpu.items.pop_front();
        g_queued_bytes -= item.bytes.size();
        hold.unlock();
        g_gpu.space.notify_all();
        if (!item.bytes.empty()) {
            const uint64_t finishes = g_finishes_parsed;
            buffer.insert(buffer.end(), item.bytes.begin(), item.bytes.end());
            size_t used = parse(buffer.data(), buffer.size(), false);
            buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(used));
            if (g_timed_finish) {
                commands_parsed(item.number, finishes);
            }
        }
        if (item.task) {
            post_task([task = std::move(item.task), frame = item.frame] {
                task();
                if (frame) {
                    std::lock_guard<std::mutex> hold(g_gpu.lock);
                    g_gpu.frames--;
                }
            });
        }
        if (!g_render_threaded) {
            settle_finish();
        }
        g_unfinished_items--;
    }
}

void enqueue(GpuItem item) {
    std::unique_lock<std::mutex> hold(g_gpu.lock);
    if (!g_gpu.started) {
        g_gpu.started = true;
        std::thread(gpu_thread).detach();
    }
    if (item.frame) {
        if (g_gpu.frames >= kMaxFramesAhead) {
            hold.unlock();
            g_skipped_presents++;
            return;
        }
        g_gpu.frames++;
    }
    g_gpu.space.wait(hold, [] { return g_queued_bytes.load() < kMaxQueuedBytes; });
    g_queued_bytes += item.bytes.size();
    g_unfinished_items++;
    g_gpu.items.push_back(std::move(item));
    hold.unlock();
    g_gpu.work.notify_one();
}

}

void process() {
    if (!g_cpu_clock_known.load()) {
        g_cpu_clock = current_thread_clock();
        g_cpu_clock_known = true;
    }
    if (g_fifo.empty()) {
        return;
    }
    if (!g_threaded) {
        // What is left of an unfinished command is numbered again with the rest of it.
        static size_t numbered = 0;
        const uint64_t finishes = g_finishes_parsed;
        const uint64_t number = g_timed_finish && g_fifo.size() > numbered ? number_commands(std::vector<uint8_t>(g_fifo.begin() + static_cast<std::ptrdiff_t>(numbered), g_fifo.end())) : 0;
        size_t used = parse(g_fifo.data(), g_fifo.size(), false);
        g_fifo.erase(g_fifo.begin(), g_fifo.begin() + static_cast<std::ptrdiff_t>(used));
        numbered = g_fifo.size();
        if (number != 0) {
            commands_parsed(number, finishes);
        }
        announce_jobs();
        return;
    }
    GpuItem item;
    if (g_timed_finish) {
        item.number = number_commands(g_fifo);
    }
    item.bytes.swap(g_fifo);
    g_fifo.reserve(item.bytes.capacity());
    enqueue(std::move(item));
}

void settle_timed_finish() {
    TimedFinish& timed = g_timed;
    if (timed.expected.empty() || timed.expected.front().due_ns > vclock::now_ns()) {
        return;
    }
    while (!timed.expected.empty() && timed.expected.front().due_ns <= vclock::now_ns()) {
        const uint64_t number = timed.expected.front().number;
        timed.expected.pop_front();
        if (timed.parsed.load() < number) {
            const auto start = std::chrono::steady_clock::now();
            while (timed.parsed.load() < number && std::chrono::steady_clock::now() - start < kFinishSpin) {
                for (int i = 0; i < 16; i++) {
                    relax();
                }
            }
            if (timed.parsed.load() < number) {
                std::unique_lock<std::mutex> hold(timed.lock);
                timed.waiting = true;
                timed.progress.wait(hold, [&] { return timed.parsed.load() >= number; });
                timed.waiting = false;
            }
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            timed.waited += seconds;
            timed.longest = std::max(timed.longest, seconds);
        }
        bool finished = false;
        {
            std::lock_guard<std::mutex> hold(timed.lock);
            while (!timed.found.empty() && timed.found.front() <= number) {
                if (timed.found.front() != number) {
                    log::write("net", "a draw done came without being expected");
                }
                timed.found.pop_front();
                finished = true;
            }
        }
        if (finished) {
            g_finish_pending = true;
            timed.delivered++;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (g_timed_finish && now - timed.since >= std::chrono::seconds(1)) {
        log::write("finish", "%u draw done interrupts, %.1f ms waiting for the graphics thread, longest %.1f ms", timed.delivered, timed.waited * 1000.0, timed.longest * 1000.0);
        timed.since = now;
        timed.waited = timed.longest = 0.0;
        timed.delivered = 0;
    }
}

void run_frame_task(std::function<void()> task) {
    process();
    if (!g_threaded) {
        post_task(std::move(task));
        announce_jobs();
        return;
    }
    GpuItem item;
    item.task = std::move(task);
    item.frame = true;
    enqueue(std::move(item));
}

namespace render_queue {

bool threaded() {
    return g_render_threaded;
}

void post(std::function<void()> task) {
    post_task(std::move(task));
}

void drain() {
    drain_jobs();
}

}

}

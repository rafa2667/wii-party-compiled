#include "wp/options_window.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include <stb_image.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "wp/log.h"
#include "wp/ui_text.h"

namespace wp::options {

namespace {

#include "menu_fonts.inc"
#include "menu_picture.inc"

constexpr uint32_t kPanel = 0x1C1C1F;
constexpr uint32_t kRail = 0x141416;
constexpr uint32_t kSelected = 0x2C2C30;
constexpr uint32_t kSeparator = 0x333337;
constexpr uint32_t kText = 0xF5F5F7;
constexpr uint32_t kMuted = 0xA1A1A6;
constexpr uint32_t kAccent = 0xFF4F9A;
constexpr uint32_t kHover = 0x242427;
constexpr uint32_t kControl = 0x27272B;
constexpr uint32_t kOff = 0x4A4A50;
constexpr uint32_t kPanelAlpha = 247;
constexpr char32_t kEllipsis = 0x2026;

enum class Align { Left, Right, Center };

struct Font {
    std::vector<unsigned char> data;
    stbtt_fontinfo info{};
    bool ok = false;
};

std::string matched_font(const char* pattern) {
#ifdef _WIN32
    (void)pattern;
    return "";
#else
    std::string command = std::string("fc-match -f '%{file}' '") + pattern + "' 2>/dev/null";
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) {
        return "";
    }
    std::string path;
    char buffer[512];
    while (std::fgets(buffer, sizeof buffer, pipe)) {
        path += buffer;
    }
    pclose(pipe);
    return path;
#endif
}

Font load_font(bool bold) {
    std::vector<std::string> candidates = {matched_font(bold ? "sans-serif:weight=180" : "sans-serif")};
    const char* fallbacks[] = {
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",   "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",            "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",      "/Library/Fonts/Arial.ttf",
    };
    candidates.insert(candidates.end(), std::begin(fallbacks), std::end(fallbacks));
    if (const char* windows = std::getenv("WINDIR")) {
        std::string folder = std::string(windows) + "/Fonts/";
        candidates.insert(candidates.begin(), folder + (bold ? "seguisb.ttf" : "segoeui.ttf"));
        candidates.push_back(folder + "segoeui.ttf");
        candidates.push_back(folder + "arial.ttf");
    }
    Font font;
    for (const std::string& path : candidates) {
        std::error_code error;
        if (path.empty() || !std::filesystem::is_regular_file(path, error)) {
            continue;
        }
        std::ifstream file(path, std::ios::binary);
        font.data.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        int offset = stbtt_GetFontOffsetForIndex(font.data.data(), 0);
        if (offset >= 0 && stbtt_InitFont(&font.info, font.data.data(), offset)) {
            font.ok = true;
            log::write("options", "menu font %s", path.c_str());
            return font;
        }
    }
    log::write("options", "no usable font for the options menu");
    return font;
}

const Font& font(bool bold) {
    static const Font regular = load_font(false);
    static const Font semibold = load_font(true);
    return bold && semibold.ok ? semibold : regular;
}

std::u32string decode(const std::string& text) {
    std::u32string result;
    for (size_t i = 0; i < text.size();) {
        unsigned char lead = static_cast<unsigned char>(text[i]);
        int length = lead < 0x80 ? 1 : (lead >> 5) == 6 ? 2 : (lead >> 4) == 14 ? 3 : (lead >> 3) == 30 ? 4 : 1;
        char32_t value = length == 1 ? lead : lead & (0x7F >> length);
        for (int k = 1; k < length && i + k < text.size(); k++) {
            value = (value << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
        }
        result.push_back(value);
        i += static_cast<size_t>(length);
    }
    return result;
}

struct Face {
    const Font* font;
    float scale;
    int ascent;
    int descent;
};

Face make_face(const Font& chosen, int height) {
    Face face{&chosen, stbtt_ScaleForMappingEmToPixels(&chosen.info, static_cast<float>(height)), 0, 0};
    int ascent = 0;
    int descent = 0;
    int gap = 0;
    stbtt_GetFontVMetrics(&chosen.info, &ascent, &descent, &gap);
    face.ascent = static_cast<int>(std::lround(ascent * face.scale));
    face.descent = static_cast<int>(std::lround(descent * face.scale));
    return face;
}

Face make_face(bool bold, int height) {
    return make_face(font(bold), height);
}

Font embedded_font(const unsigned char* data, size_t size) {
    Font result;
    result.data.assign(data, data + size);
    result.ok = stbtt_InitFont(&result.info, result.data.data(), 0) != 0;
    return result;
}

bool covers(const Font& chosen, const std::u32string& text) {
    return chosen.ok && std::all_of(text.begin(), text.end(), [&](char32_t c) { return stbtt_FindGlyphIndex(&chosen.info, static_cast<int>(c)) != 0; });
}

Face party_face(bool display, int height, const std::string& text) {
    static const Font fredoka = embedded_font(kFredoka, sizeof kFredoka);
    static const Font nunito = embedded_font(kNunito, sizeof kNunito);
    std::u32string glyphs = decode(text);
    return make_face(display && covers(fredoka, glyphs) ? fredoka : covers(nunito, glyphs) ? nunito : font(true), height);
}

float advance(const Face& face, char32_t codepoint, char32_t next) {
    int width = 0;
    int bearing = 0;
    stbtt_GetCodepointHMetrics(&face.font->info, static_cast<int>(codepoint), &width, &bearing);
    int kern = next ? stbtt_GetCodepointKernAdvance(&face.font->info, static_cast<int>(codepoint), static_cast<int>(next)) : 0;
    return (width + kern) * face.scale;
}

float text_width(const Face& face, const std::u32string& text) {
    float width = 0.0f;
    for (size_t i = 0; i < text.size(); i++) {
        width += advance(face, text[i], i + 1 < text.size() ? text[i + 1] : 0);
    }
    return width;
}

struct Canvas {
    int width;
    int height;
    std::vector<uint32_t> pixels;
    float alpha = 1.0f;

    void fill(int left, int top, int right, int bottom, uint32_t color) {
        left = std::max(left, 0);
        top = std::max(top, 0);
        right = std::min(right, width);
        bottom = std::min(bottom, height);
        if (right <= left) {
            return;
        }
        for (int y = top; y < bottom; y++) {
            if (alpha >= 1.0f) {
                std::fill(pixels.begin() + static_cast<std::ptrdiff_t>(y) * width + left, pixels.begin() + static_cast<std::ptrdiff_t>(y) * width + right, color);
                continue;
            }
            for (int x = left; x < right; x++) {
                blend(x, y, color, 255);
            }
        }
    }

    void fill_round(int left, int top, int right, int bottom, int radius, uint32_t color) {
        radius = std::max(0, std::min({radius, (right - left) / 2, (bottom - top) / 2}));
        for (int y = std::max(top, 0); y < std::min(bottom, height); y++) {
            bool corner_row = y < top + radius || y >= bottom - radius;
            if (!corner_row) {
                fill(left, y, right, y + 1, color);
                continue;
            }
            fill(left + radius, y, right - radius, y + 1, color);
            for (int x = std::max(left, 0); x < std::min(right, width); x++) {
                if (x == left + radius && right - radius > x) {
                    x = right - radius;
                    if (x >= std::min(right, width)) {
                        break;
                    }
                }
                double cx = x + 0.5;
                double cy = y + 0.5;
                double ox = cx < left + radius ? left + radius - cx : cx > right - radius ? cx - (right - radius) : 0.0;
                double oy = cy < top + radius ? top + radius - cy : cy > bottom - radius ? cy - (bottom - radius) : 0.0;
                double coverage = 1.0;
                if (ox > 0.0 && oy > 0.0) {
                    coverage = std::clamp(radius - std::sqrt(ox * ox + oy * oy) + 0.5, 0.0, 1.0);
                }
                blend(x, y, color, static_cast<unsigned>(coverage * 255.0 + 0.5));
            }
        }
    }

    // Any shape given by its signed distance, with smooth edges.
    template <typename Distance>
    void paint(float left, float top, float right, float bottom, uint32_t color, Distance distance) {
        int x1 = std::min(width, static_cast<int>(std::ceil(right)) + 1);
        int y1 = std::min(height, static_cast<int>(std::ceil(bottom)) + 1);
        for (int y = std::max(0, static_cast<int>(top) - 1); y < y1; y++) {
            for (int x = std::max(0, static_cast<int>(left) - 1); x < x1; x++) {
                float coverage = std::clamp(0.5f - distance(x + 0.5f, y + 0.5f), 0.0f, 1.0f);
                blend(x, y, color, static_cast<unsigned>(coverage * 255.0f + 0.5f));
            }
        }
    }

    void disc(float cx, float cy, float radius, uint32_t color) {
        paint(cx - radius, cy - radius, cx + radius, cy + radius, color, [&](float x, float y) { return std::hypot(x - cx, y - cy) - radius; });
    }

    void line(float ax, float ay, float bx, float by, float thickness, uint32_t color) {
        float half = thickness / 2.0f;
        float dx = bx - ax;
        float dy = by - ay;
        float length = std::max(dx * dx + dy * dy, 0.0001f);
        paint(std::min(ax, bx) - half, std::min(ay, by) - half, std::max(ax, bx) + half, std::max(ay, by) + half, color, [&](float x, float y) {
            float t = std::clamp(((x - ax) * dx + (y - ay) * dy) / length, 0.0f, 1.0f);
            return std::hypot(x - ax - dx * t, y - ay - dy * t) - half;
        });
    }

    void tilted(float cx, float cy, float half_width, float half_height, float radius, float angle, uint32_t color) {
        float c = std::cos(angle);
        float s = std::sin(angle);
        float reach = std::hypot(half_width, half_height);
        paint(cx - reach, cy - reach, cx + reach, cy + reach, color, [&](float x, float y) {
            float u = std::fabs((x - cx) * c + (y - cy) * s) - half_width + radius;
            float v = std::fabs((y - cy) * c - (x - cx) * s) - half_height + radius;
            return std::hypot(std::max(u, 0.0f), std::max(v, 0.0f)) + std::min(std::max(u, v), 0.0f) - radius;
        });
    }

    void dot(int x, int y, int stroke, uint32_t color) {
        fill(x - stroke / 2, y - stroke / 2, x - stroke / 2 + stroke, y - stroke / 2 + stroke, color);
    }

    void cross(int cx, int cy, int half, int stroke, uint32_t color) {
        for (int k = -half; k <= half; k++) {
            dot(cx + k, cy + k, stroke, color);
            dot(cx + k, cy - k, stroke, color);
        }
    }

    void chevron(int cx, int cy, int half, int direction, int stroke, uint32_t color) {
        for (int k = 0; k <= half; k++) {
            int x = cx + direction * (half / 2 - k);
            dot(x, cy - half + k, stroke, color);
            dot(x, cy + half - k, stroke, color);
        }
    }

    void blend(int x, int y, uint32_t color, unsigned coverage) {
        if (x < 0 || y < 0 || x >= width || y >= height || coverage == 0) {
            return;
        }
        if (alpha < 1.0f) {
            coverage = static_cast<unsigned>(static_cast<float>(coverage) * std::max(alpha, 0.0f) + 0.5f);
        }
        uint32_t& target = pixels[static_cast<size_t>(y) * width + x];
        uint32_t result = 0;
        for (int shift = 0; shift < 24; shift += 8) {
            unsigned below = (target >> shift) & 0xFF;
            unsigned above = (color >> shift) & 0xFF;
            unsigned mixed = (below * (255 - coverage) + above * coverage + 127) / 255;
            result |= mixed << shift;
        }
        target = result;
    }

    void text(const Face& face, uint32_t color, const std::string& value, int left, int top, int right, int bottom, Align align, bool ellipsis) {
        if (!face.font->ok) {
            return;
        }
        std::u32string glyphs = decode(value);
        if (ellipsis && text_width(face, glyphs) > right - left) {
            while (!glyphs.empty() && text_width(face, glyphs + kEllipsis) > right - left) {
                glyphs.pop_back();
            }
            glyphs.push_back(kEllipsis);
        }
        float width = text_width(face, glyphs);
        float x = align == Align::Left ? static_cast<float>(left) : align == Align::Right ? right - width : left + (right - left - width) / 2.0f;
        int baseline = top + (bottom - top - (face.ascent - face.descent)) / 2 + face.ascent;
        for (size_t i = 0; i < glyphs.size(); i++) {
            int codepoint = static_cast<int>(glyphs[i]);
            float origin = std::floor(x);
            float shift = x - origin;
            int x0 = 0;
            int y0 = 0;
            int x1 = 0;
            int y1 = 0;
            stbtt_GetCodepointBitmapBoxSubpixel(&face.font->info, codepoint, face.scale, face.scale, shift, 0.0f, &x0, &y0, &x1, &y1);
            int glyph_width = x1 - x0;
            int glyph_height = y1 - y0;
            if (glyph_width > 0 && glyph_height > 0) {
                std::vector<unsigned char> bitmap(static_cast<size_t>(glyph_width) * glyph_height);
                stbtt_MakeCodepointBitmapSubpixel(&face.font->info, bitmap.data(), glyph_width, glyph_height, glyph_width, face.scale, face.scale, shift, 0.0f,
                                                  codepoint);
                for (int gy = 0; gy < glyph_height; gy++) {
                    for (int gx = 0; gx < glyph_width; gx++) {
                        blend(static_cast<int>(origin) + x0 + gx, baseline + y0 + gy, color, bitmap[static_cast<size_t>(gy) * glyph_width + gx]);
                    }
                }
            }
            x += advance(face, glyphs[i], i + 1 < glyphs.size() ? glyphs[i + 1] : 0);
        }
    }
};

uint32_t corner_alpha(int x, int y, int width, int height, int radius) {
    double cx = x + 0.5;
    double cy = y + 0.5;
    double ox = cx < radius ? radius - cx : cx > width - radius ? cx - (width - radius) : 0.0;
    double oy = cy < radius ? radius - cy : cy > height - radius ? cy - (height - radius) : 0.0;
    if (ox <= 0.0 || oy <= 0.0) {
        return kPanelAlpha;
    }
    double coverage = std::clamp(radius - std::sqrt(ox * ox + oy * oy) + 0.5, 0.0, 1.0);
    return static_cast<uint32_t>(kPanelAlpha * coverage + 0.5);
}

}

uint32_t mix(uint32_t from, uint32_t to, float amount) {
    float t = std::clamp(amount, 0.0f, 1.0f);
    uint32_t result = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        float below = static_cast<float>((from >> shift) & 0xFF);
        float above = static_cast<float>((to >> shift) & 0xFF);
        result |= static_cast<uint32_t>(below + (above - below) * t + 0.5f) << shift;
    }
    return result;
}

// The options menu is a board: each option is a square, a pawn hops to the chosen one and the host greets each section.
struct Section {
    uint32_t color;
    uint32_t edge;
    uint32_t tint;
};

const Section& section_of(size_t page) {
    static const Section sections[] = {{0x1F7FDD, 0x12559B, 0xDCEEFF}, {0xE3218A, 0xA00F5E, 0xFFE3F1}, {0x1E8F4B, 0x0F6231, 0xDDF5E5}, {0xD9660A, 0x984400, 0xFFEBD8}};
    return sections[page % std::size(sections)];
}

constexpr uint32_t kPaper = 0xFFFFFF;
constexpr uint32_t kSky = 0xEAF6FF;
constexpr uint32_t kSkyRail = 0xCFEAFB;
constexpr uint32_t kShade = 0xBAD9EC;
constexpr uint32_t kInk = 0x1C3460;
constexpr uint32_t kSoftInk = 0x4A6388;
constexpr uint32_t kRestart = 0xA85200;
constexpr uint32_t kSwitchOff = 0x8FA3BA;
constexpr uint32_t kPawn = 0xFFCE3A;
constexpr float kTurn = 1.57079633f;

float scatter(int seed) {
    float value = std::sin(static_cast<float>(seed) * 127.1f) * 43758.5453f;
    return value - std::floor(value);
}

const Canvas& board(const Layout& frame, int header, int footer_top) {
    static Canvas cached{0, 0, {}};
    static int cached_unit = 0;
    if (cached.width == frame.width && cached.height == frame.height && cached_unit == frame.unit) {
        return cached;
    }
    Canvas canvas{frame.width, frame.height, std::vector<uint32_t>(static_cast<size_t>(frame.width) * frame.height, kSky)};
    float u = static_cast<float>(frame.unit);
    canvas.fill(0, header, frame.padding / 2 + frame.rail_width, frame.height, kSkyRail);
    float sun_x = u * 7.0f;
    float sun_y = static_cast<float>(header);
    for (int y = 0; y < header; y++) {
        uint32_t base = mix(0x1E9BE4, 0x62C8F6, static_cast<float>(y) / static_cast<float>(header));
        for (int x = 0; x < frame.width; x++) {
            float turn = std::atan2(sun_y - static_cast<float>(y), static_cast<float>(x) - sun_x) * 24.0f / 3.14159265f;
            float ray = std::clamp(std::fabs(turn - 2.0f * std::floor(turn / 2.0f) - 1.0f) * 6.0f - 2.5f, 0.0f, 1.0f);
            canvas.pixels[static_cast<size_t>(y) * frame.width + x] = mix(base, kPaper, ray * 0.13f);
        }
    }
    const uint32_t colors[] = {0xFF4F9A, 0xFFCE3A, 0x70D660, 0xFF923C, kPaper, 0x9474F0};
    for (int i = 0; i < 44; i++) {
        float x = scatter(i * 3 + 1) * static_cast<float>(frame.width);
        float y = scatter(i * 3 + 2) * static_cast<float>(header - frame.unit / 2);
        float size = u * (0.12f + 0.12f * scatter(i * 3 + 3));
        if (i % 3 == 0) {
            canvas.disc(x, y, size, colors[i % 6]);
        } else {
            canvas.tilted(x, y, size * 1.4f, size * 0.6f, 0.0f, scatter(i + 500) * 3.1f, colors[i % 6]);
        }
    }
    canvas.fill(0, header, frame.width, header + std::max(2, frame.unit / 7), kPaper);
    canvas.fill(0, footer_top, frame.width, frame.height, kPaper);
    cached = std::move(canvas);
    cached_unit = frame.unit;
    return cached;
}

void section_icon(Canvas& canvas, size_t page, float cx, float cy, float size, uint32_t ink, uint32_t hole) {
    float u = size / 24.0f;
    auto box = [&](float left, float top, float right, float bottom, float radius, uint32_t color) {
        canvas.tilted(cx + (left + right) * u / 2.0f, cy + (top + bottom) * u / 2.0f, (right - left) * u / 2.0f, (bottom - top) * u / 2.0f, radius * u, 0.0f, color);
    };
    if (page == 0) {
        box(-11, -9, 11, 6, 2.6f, ink);
        box(-8.4f, -6.4f, 8.4f, 3.4f, 1, hole);
        box(-6, 8, 6, 10.6f, 1.2f, ink);
    } else if (page == 1) {
        box(-5.2f, -11.5f, 5.2f, 11.5f, 3, ink);
        box(-1.2f, -9, 1.2f, -2.4f, 0.4f, hole);
        box(-3.3f, -6.9f, 3.3f, -4.5f, 0.4f, hole);
        canvas.disc(cx, cy + 1.6f * u, 2.2f * u, hole);
        canvas.disc(cx, cy + 5.8f * u, 1.2f * u, hole);
        canvas.disc(cx, cy + 8.8f * u, 1.2f * u, hole);
    } else if (page == 2) {
        for (int i = 0; i < 4; i++) {
            float angle = kTurn * static_cast<float>(i) / 2.0f;
            canvas.tilted(cx, cy, 11 * u, 2.4f * u, 1 * u, angle, ink);
        }
        canvas.disc(cx, cy, 8 * u, ink);
        canvas.disc(cx, cy, 3.6f * u, hole);
    } else {
        box(-11, -4, -4, 4, 1, ink);
        for (int i = 0; i <= 8; i++) {
            float reach = 4.0f + static_cast<float>(i) * 0.6f;
            canvas.line(cx + (-6.0f + static_cast<float>(i) * 0.75f) * u, cy - reach * u, cx + (-6.0f + static_cast<float>(i) * 0.75f) * u, cy + reach * u, 1.4f * u, ink);
        }
        for (float radius : {5.0f, 9.0f}) {
            canvas.paint(cx + 2 * u, cy - 9 * u, cx + 13 * u, cy + 9 * u, ink, [&](float x, float y) {
                float dx = (x - cx) / u - 1.5f;
                float dy = (y - cy) / u;
                return std::max(std::fabs(std::hypot(dx, dy) - radius) - 1.1f, std::fabs(dy) - dx) * u;
            });
        }
    }
}

struct Picture {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;
};

Picture decode_picture() {
    Picture picture;
    int channels = 0;
    if (unsigned char* data = stbi_load_from_memory(kPicture, sizeof kPicture, &picture.width, &picture.height, &channels, 4)) {
        picture.pixels.assign(data, data + static_cast<size_t>(picture.width) * picture.height * 4);
        stbi_image_free(data);
    }
    return picture;
}

// Averages the pixels that fall under each target pixel, weighted by their opacity.
Picture shrink(const Picture& source, int height) {
    Picture result;
    if (source.pixels.empty() || height <= 0) {
        return result;
    }
    result.height = std::min(height, source.height);
    result.width = std::max(1, source.width * result.height / source.height);
    result.pixels.resize(static_cast<size_t>(result.width) * result.height * 4);
    float step_x = static_cast<float>(source.width) / static_cast<float>(result.width);
    float step_y = static_cast<float>(source.height) / static_cast<float>(result.height);
    for (int y = 0; y < result.height; y++) {
        for (int x = 0; x < result.width; x++) {
            float left = static_cast<float>(x) * step_x;
            float top = static_cast<float>(y) * step_y;
            float sum[4] = {};
            float area = 0.0f;
            for (int sy = static_cast<int>(top); sy < std::min(source.height, static_cast<int>(std::ceil(top + step_y))); sy++) {
                float part_y = std::min(top + step_y, static_cast<float>(sy + 1)) - std::max(top, static_cast<float>(sy));
                for (int sx = static_cast<int>(left); sx < std::min(source.width, static_cast<int>(std::ceil(left + step_x))); sx++) {
                    float part = part_y * (std::min(left + step_x, static_cast<float>(sx + 1)) - std::max(left, static_cast<float>(sx)));
                    const uint8_t* pixel = &source.pixels[(static_cast<size_t>(sy) * source.width + sx) * 4];
                    for (int c = 0; c < 3; c++) {
                        sum[c] += part * pixel[c] * pixel[3];
                    }
                    sum[3] += part * pixel[3];
                    area += part;
                }
            }
            uint8_t* target = &result.pixels[(static_cast<size_t>(y) * result.width + x) * 4];
            for (int c = 0; c < 3 && sum[3] > 0.0f; c++) {
                target[c] = static_cast<uint8_t>(std::clamp(sum[c] / sum[3] + 0.5f, 0.0f, 255.0f));
            }
            target[3] = static_cast<uint8_t>(area > 0.0f ? std::clamp(sum[3] / area + 0.5f, 0.0f, 255.0f) : 0.0f);
        }
    }
    return result;
}

void draw_picture(Canvas& canvas, int center, int bottom, int height) {
    static const Picture original = decode_picture();
    static Picture scaled;
    static int scaled_for = 0;
    if (scaled_for != height) {
        scaled = shrink(original, height);
        scaled_for = height;
    }
    for (int y = 0; y < scaled.height; y++) {
        for (int x = 0; x < scaled.width; x++) {
            const uint8_t* pixel = &scaled.pixels[(static_cast<size_t>(y) * scaled.width + x) * 4];
            canvas.blend(center - scaled.width / 2 + x, bottom - scaled.height + y, static_cast<uint32_t>((pixel[0] << 16) | (pixel[1] << 8) | pixel[2]), pixel[3]);
        }
    }
}

void draw_pawn(Canvas& canvas, float cx, float foot, float u, uint32_t edge) {
    for (int pass = 0; pass < 2; pass++) {
        float grow = pass == 0 ? u * 0.13f : 0.0f;
        uint32_t color = pass == 0 ? edge : kPawn;
        float top = foot - u * 1.25f;
        canvas.paint(cx - u, top - grow, cx + u, foot + grow, color, [&](float x, float y) {
            float t = std::clamp((y - top) / (foot - top), 0.0f, 1.0f);
            float wide = u * (0.2f + 0.42f * t * t) + grow;
            return std::max(std::fabs(x - cx) - wide, std::max(top - y, y - foot - grow));
        });
        canvas.disc(cx, foot - u * 1.5f, u * 0.44f + grow, color);
    }
    canvas.disc(cx - u * 0.14f, foot - u * 1.64f, u * 0.12f, kPaper);
}

Image render(const Menu& menu, int client_height, const Motion* motion) {
    Image image;
    std::vector<Row> rows = menu.rows();
    std::vector<Page> list = pages();
    size_t longest = 0;
    for (const Page& page : list) {
        longest = std::max(longest, page.count);
    }
    Layout frame = layout(client_height, longest);
    if (frame.width <= 0 || frame.height <= 0 || list.empty()) {
        return image;
    }
    Animator rest;
    const Motion& moved = motion ? *motion : rest.update(menu, 0);
    int unit = frame.unit;
    float u = static_cast<float>(unit);
    int rows_top = frame.padding + frame.title_height;
    int header = rows_top - unit * 3 / 4;
    int footer_top = rows_top + static_cast<int>(longest) * frame.row_height + unit / 2;
    int content_left = frame.padding + frame.rail_width;
    int card_left = content_left + unit * 5 / 2;
    int right = frame.width - frame.padding;
    size_t current = menu.page();
    const Page& page = list[current];
    const Section& section = section_of(current);
    const ui::Text& strings = ui::text();
    const Hover& hover = menu.hover();
    float entrance = std::clamp(moved.entrance, 0.0f, 1.0f);
    int slide = static_cast<int>(std::lround((1.0f - entrance) * u));
    Canvas canvas = board(frame, header, footer_top);
    auto write = [&](bool display, int size, uint32_t color, const std::string& value, int left, int top, int end, int bottom, Align align) {
        canvas.text(party_face(display, size, value), color, value, left, top, end, bottom, align, true);
    };
    auto card = [&](int left, int top, int end, int bottom, int radius, uint32_t color, uint32_t edge) {
        int lip = std::max(2, unit / 8);
        canvas.fill_round(left, top + lip, end, bottom + lip, radius, edge);
        canvas.fill_round(left, top, end, bottom, radius, color);
    };

    int border = std::max(2, unit / 9);
    int title_size = unit * 2;
    for (int i = 0; i < 16; i++) {
        float angle = 6.2831853f * static_cast<float>(i) / 16.0f;
        int dx = static_cast<int>(std::lround(std::cos(angle) * border));
        int dy = static_cast<int>(std::lround(std::sin(angle) * border)) + (i % 2 ? border / 2 : 0);
        write(true, title_size, 0x12559B, strings.menu_title, frame.padding + dx, dy, content_left + dx, header + dy, Align::Left);
    }
    write(true, title_size, kPaper, strings.menu_title, frame.padding, 0, content_left, header, Align::Left);

    Face section_face = party_face(true, unit * 5 / 4, ui::label(page.label));
    int badge_width = static_cast<int>(text_width(section_face, decode(ui::label(page.label)))) + unit * 4;
    int badge_top = header / 2 - unit * 11 / 10;
    int badge_bottom = badge_top + unit * 11 / 5;
    card(content_left, badge_top, content_left + badge_width, badge_bottom, unit, kPaper, 0x12559B);
    section_icon(canvas, current, content_left + u * 1.5f, static_cast<float>(badge_top + badge_bottom) / 2.0f, u * 1.4f, section.color, kPaper);
    write(true, unit * 5 / 4, section.color, ui::label(page.label), content_left + unit * 11 / 4, badge_top, content_left + badge_width, badge_bottom, Align::Left);

    Rect close = close_rect(frame);
    bool close_hover = hover.part == Part::Close;
    float close_x = close.x + close.width / 2.0f;
    float close_y = close.y + close.height / 2.0f;
    canvas.disc(close_x, close_y + u * 0.12f, u, 0x12559B);
    canvas.disc(close_x, close_y, u, close_hover ? section.color : kPaper);
    for (float side : {-1.0f, 1.0f}) {
        canvas.line(close_x - u * 0.36f, close_y - u * 0.36f * side, close_x + u * 0.36f, close_y + u * 0.36f * side, u * 0.24f, close_hover ? kPaper : section.color);
    }

    Rect quit = quit_rect(frame);
    bool armed = menu.quit_armed();
    int halo = std::max(3, unit / 6);
    if (menu.quit_focused()) {
        canvas.fill_round(quit.x - halo, quit.y - halo, quit.x + quit.width + halo, quit.y + quit.height + halo + unit / 8, unit + halo, kPawn);
    }
    uint32_t quit_back = armed ? kPaper : hover.part == Part::Quit ? 0xB92626 : 0xD93636;
    uint32_t quit_ink = armed ? 0xC42222 : kPaper;
    card(quit.x, quit.y, quit.x + quit.width, quit.y + quit.height, unit, quit_back, 0x8E1B1B);
    float power_x = quit.x + u * 1.3f;
    float power_y = quit.y + quit.height / 2.0f;
    canvas.disc(power_x, power_y, u * 0.55f, quit_ink);
    canvas.disc(power_x, power_y, u * 0.35f, quit_back);
    canvas.line(power_x, power_y - u * 0.62f, power_x, power_y - u * 0.1f, u * 0.5f, quit_back);
    canvas.line(power_x, power_y - u * 0.62f, power_x, power_y - u * 0.1f, u * 0.2f, quit_ink);
    write(true, unit * 21 / 20, quit_ink, ui::label(armed ? "menu.quit_sure" : "menu.quit"), quit.x + unit * 11 / 5, quit.y, quit.x + quit.width - unit / 2, quit.y + quit.height, Align::Left);

    for (size_t i = 0; i < list.size(); i++) {
        Rect tab = tab_rect(frame, i);
        bool over = hover.part == Part::Tab && hover.row == static_cast<int>(i);
        card(tab.x, tab.y, tab.x + tab.width, tab.y + tab.height, unit * 4 / 5, over ? section_of(i).tint : kPaper, kShade);
    }
    float turn = std::clamp(moved.page, 0.0f, static_cast<float>(list.size() - 1));
    size_t before = static_cast<size_t>(turn);
    float share = turn - static_cast<float>(before);
    size_t after = std::min(before + 1, list.size() - 1);
    Rect first = tab_rect(frame, before);
    int pill_top = first.y + static_cast<int>(std::lround(share * static_cast<float>(tab_rect(frame, after).y - first.y)));
    card(first.x, pill_top, first.x + first.width, pill_top + first.height, unit * 4 / 5, section.color, section.edge);
    for (size_t i = 0; i < list.size(); i++) {
        Rect tab = tab_rect(frame, i);
        float lit = 1.0f - std::fabs(turn - static_cast<float>(i));
        bool over = hover.part == Part::Tab && hover.row == static_cast<int>(i);
        section_icon(canvas, i, tab.x + u * 1.6f, tab.y + tab.height / 2.0f, u * 1.6f, mix(section_of(i).color, kPaper, lit),
                     mix(over ? section_of(i).tint : kPaper, section.color, lit));
        std::string name = ui::label(list[i].label);
        int name_left = tab.x + unit * 3;
        int name_right = tab.x + tab.width - unit / 3;
        int size = unit * 11 / 10;
        while (size > unit * 3 / 4 && text_width(party_face(true, size, name), decode(name)) > static_cast<float>(name_right - name_left)) {
            size--;
        }
        write(true, size, mix(kInk, kPaper, lit), name, name_left, tab.y, name_right, tab.y + tab.height, Align::Left);
    }

    Rect last = tab_rect(frame, list.size() - 1);
    int room = footer_top - (last.y + last.height);
    if (room > unit * 5) {
        int height = std::min(room - unit * 3 / 2, unit * 12);
        float jump = std::sin(entrance * 3.14159265f) * u * 0.8f;
        int center = last.x + last.width / 2;
        float shadow = u * 2.6f - jump;
        float middle = static_cast<float>(center);
        float ground = static_cast<float>(footer_top) - u * 0.7f;
        float flat = u * 0.4f;
        canvas.paint(middle - shadow, ground - flat, middle + shadow, ground + flat, kShade,
                     [&](float x, float y) { return (std::hypot((x - middle) / shadow, (y - ground) / flat) - 1.0f) * flat; });
        draw_picture(canvas, center, footer_top - unit / 2 - static_cast<int>(std::lround(jump)), height);
    }

    auto row_center = [&](float row) { return static_cast<float>(rows_top) + (row + 0.5f) * static_cast<float>(frame.row_height); };
    float path_x = content_left + u * 1.1f;
    for (float y = row_center(0.0f); y < row_center(static_cast<float>(page.count) - 1.0f); y += u * 0.5f) {
        canvas.disc(path_x, y, u * 0.12f, mix(section.color, kSky, 0.45f));
    }
    int gap = std::max(2, unit / 7);
    for (size_t i = 0; i < page.count; i++) {
        int top = rows_top + static_cast<int>(i) * frame.row_height;
        bool over = hover.row == static_cast<int>(i) && hover.part != Part::Tab;
        card(card_left, top + gap, right, top + frame.row_height - gap - unit / 8, unit * 3 / 5, over ? section.tint : kPaper, kShade);
    }
    int focus_top = rows_top + static_cast<int>(std::lround(moved.row * static_cast<float>(frame.row_height)));
    int focus_bottom = focus_top + frame.row_height - gap - unit / 8;
    int ring = std::max(2, unit / 7);
    if (!menu.quit_focused()) {
        card(card_left - ring, focus_top + gap - ring, right + ring, focus_bottom + ring, unit * 3 / 5 + ring, section.color, section.edge);
        canvas.fill_round(card_left, focus_top + gap, right, focus_bottom, unit * 3 / 5, section.tint);
    }

    for (size_t i = 0; i < page.count; i++) {
        size_t index = page.first + i;
        const Row& row = rows[index];
        int top = rows_top + static_cast<int>(i) * frame.row_height;
        int bottom = top + frame.row_height - unit / 8;
        float middle = row_center(static_cast<float>(i));
        canvas.disc(path_x, middle + u * 0.12f, u * 0.88f, section.edge);
        canvas.disc(path_x, middle, u * 0.88f, kPaper);
        canvas.disc(path_x, middle, u * 0.72f, section.color);
        int half = unit * 7 / 8;
        write(true, unit, kPaper, std::to_string(i + 1), static_cast<int>(path_x) - half, static_cast<int>(middle) - half, static_cast<int>(path_x) + half,
              static_cast<int>(middle) + half, Align::Center);

        canvas.alpha = entrance;
        bool hovered = hover.row == static_cast<int>(i) && hover.part != Part::Tab;
        Rect control = control_rect(frame, i);
        control.y = top + (bottom - top - control.height) / 2;
        int control_left = control.x;
        float cy = control.y + control.height / 2.0f;
        if (row.toggle) {
            int wide = unit * 17 / 5;
            control_left = control.x + control.width - wide;
            float on = index < moved.knobs.size() ? moved.knobs[index] : row.on ? 1.0f : 0.0f;
            canvas.fill_round(control_left, control.y, control_left + wide, control.y + control.height, control.height / 2, mix(kSwitchOff, section.color, on));
            float knob = control.height / 2.0f - u * 0.18f;
            float knob_x = control_left + control.height / 2.0f + on * static_cast<float>(wide - control.height);
            canvas.disc(knob_x, cy, knob, kPaper);
            float mark = u * 0.2f;
            if (on > 0.5f) {
                canvas.line(knob_x - u * 0.3f, cy, knob_x - u * 0.08f, cy + u * 0.24f, mark, section.color);
                canvas.line(knob_x - u * 0.08f, cy + u * 0.24f, knob_x + u * 0.32f, cy - u * 0.24f, mark, section.color);
            } else {
                canvas.line(knob_x - u * 0.22f, cy - u * 0.22f, knob_x + u * 0.22f, cy + u * 0.22f, mark, kSwitchOff);
                canvas.line(knob_x - u * 0.22f, cy + u * 0.22f, knob_x + u * 0.22f, cy - u * 0.22f, mark, kSwitchOff);
            }
        } else {
            int end = control.x + control.width;
            canvas.fill_round(control.x, control.y, end, control.y + control.height, control.height / 2, mix(section.tint, section.color, 0.16f));
            float round = control.height / 2.0f;
            for (int side : {-1, 1}) {
                bool over = hovered && hover.part == (side < 0 ? Part::Previous : Part::Next);
                float x = side < 0 ? control.x + round : end - round;
                canvas.disc(x, cy, round, over ? section.edge : section.color);
                float tip = x + static_cast<float>(side) * u * 0.18f;
                float back = x - static_cast<float>(side) * u * 0.14f;
                canvas.line(back, cy - u * 0.34f, tip, cy, u * 0.22f, kPaper);
                canvas.line(back, cy + u * 0.34f, tip, cy, u * 0.22f, kPaper);
            }
            int text_left = control.x + control.height;
            int text_right = end - control.height;
            size_t cut = row.value.find(" (");
            if (cut != std::string::npos) {
                std::string note = row.value.substr(cut + 2);
                if (!note.empty() && note.back() == ')') {
                    note.pop_back();
                }
                write(false, unit * 9 / 10, kInk, row.value.substr(0, cut), text_left, control.y, text_right, control.y + unit * 11 / 10, Align::Center);
                write(false, unit * 7 / 10, kSoftInk, note, text_left, control.y + unit * 9 / 10, text_right, control.y + control.height, Align::Center);
            } else if (row.choices > 2 && row.choice < row.choices) {
                write(false, unit, kInk, row.value, text_left, control.y, text_right, control.y + unit * 13 / 10, Align::Center);
                float step = u * 0.55f;
                float x = (text_left + text_right) / 2.0f - step * static_cast<float>(row.choices - 1) / 2.0f;
                for (size_t k = 0; k < row.choices; k++) {
                    canvas.disc(x + step * static_cast<float>(k), control.y + u * 1.48f, k == row.choice ? u * 0.18f : u * 0.11f, k == row.choice ? section.color : mix(section.color, kPaper, 0.5f));
                }
            } else {
                write(false, unit, kInk, row.value, text_left, control.y, text_right, control.y + control.height, Align::Center);
            }
        }
        int label_left = card_left + unit * 4 / 5 + slide;
        int label_right = std::max(label_left, control_left - unit / 2);
        if (row.live) {
            write(false, unit * 21 / 20, kInk, row.label, label_left, top, label_right, bottom, Align::Left);
        } else {
            write(false, unit * 21 / 20, kInk, row.label, label_left, top + unit / 4, label_right, top + unit * 3 / 2, Align::Left);
            write(false, unit * 3 / 4, kRestart, strings.menu_restart, label_left, top + unit * 7 / 5, label_right, bottom - unit / 5, Align::Left);
        }
        canvas.alpha = 1.0f;
    }
    float hop = std::fabs(std::sin((moved.row - std::floor(moved.row)) * 3.14159265f));
    draw_pawn(canvas, path_x, row_center(moved.row) + u * (0.42f - hop * 0.8f), u, section.edge);

    int footer_middle = (footer_top + frame.height) / 2;
    int cap = unit * 3 / 4;
    int x = content_left;
    std::string hint = strings.menu_hint;
    while (!hint.empty()) {
        size_t end = hint.find("     ");
        std::string part = hint.substr(0, end);
        hint = end == std::string::npos ? "" : hint.substr(hint.find_first_not_of(' ', end));
        size_t colon = part.find(": ");
        std::string keys = colon == std::string::npos ? "" : part.substr(0, colon);
        std::string action = colon == std::string::npos ? part : part.substr(colon + 2);
        int size = unit * 4 / 5;
        if (!keys.empty()) {
            int wide = static_cast<int>(std::ceil(text_width(party_face(false, size, keys), decode(keys)))) + unit;
            card(x, footer_middle - cap, x + wide, footer_middle + cap - unit / 8, unit / 3, section.tint, mix(section.color, kPaper, 0.45f));
            write(false, size, kInk, keys, x, footer_middle - cap, x + wide, footer_middle + cap - unit / 8, Align::Center);
            x += wide + unit / 2;
        }
        int wide = static_cast<int>(std::ceil(text_width(party_face(false, size, action), decode(action)))) + 1;
        write(false, size, kSoftInk, action, x, footer_middle - cap, std::min(x + wide, right), footer_middle + cap - unit / 8, Align::Left);
        x += wide + unit;
    }
    write(true, unit * 4 / 5, kSoftInk, "Wii Party Compiled", frame.padding, footer_middle - unit, content_left - unit / 2, footer_middle, Align::Left);
    write(false, unit * 7 / 10, kSoftInk, "Rafa_sbwr", frame.padding, footer_middle, content_left - unit / 2, footer_middle + unit * 9 / 10, Align::Left);

    image.width = static_cast<uint32_t>(frame.width);
    image.height = static_cast<uint32_t>(frame.height);
    image.pixels = std::move(canvas.pixels);
    int corner = unit * 5 / 4;
    for (uint32_t& pixel : image.pixels) {
        pixel |= 0xFF000000u;
    }
    for (int y = 0; y < corner; y++) {
        for (int k = 0; k < corner; k++) {
            double coverage = std::clamp(corner - std::hypot(corner - k - 0.5, corner - y - 0.5) + 0.5, 0.0, 1.0);
            uint32_t alpha = static_cast<uint32_t>(coverage * 255.0 + 0.5) << 24;
            for (int row : {y, frame.height - 1 - y}) {
                for (int column : {k, frame.width - 1 - k}) {
                    uint32_t& pixel = image.pixels[static_cast<size_t>(row) * image.width + static_cast<size_t>(column)];
                    pixel = (pixel & 0xFFFFFF) | alpha;
                }
            }
        }
    }
    return image;
}

void draw_button_icon(Canvas& canvas, const Face& face, const std::string& icon, int left, int top, int size) {
    constexpr uint32_t kButton = 0xE6E6EA;
    int right = left + size;
    int bottom = top + size;
    int cx = left + size / 2;
    int cy = top + size / 2;
    int bar = std::max(2, size / 6);
    if (icon == "dpad") {
        int arm = size / 3;
        canvas.fill_round(cx - arm / 2, top, cx - arm / 2 + arm, bottom, arm / 4, kButton);
        canvas.fill_round(left, cy - arm / 2, right, cy - arm / 2 + arm, arm / 4, kButton);
        return;
    }
    bool round = icon == "a" || icon == "plus" || icon == "minus";
    canvas.fill_round(left, top, right, bottom, round ? size / 2 : size / 5, kButton);
    if (icon == "plus" || icon == "minus") {
        int half = size / 4;
        canvas.fill(cx - half, cy - bar / 2, cx + half + 1, cy - bar / 2 + bar, kPanel);
        if (icon == "plus") {
            canvas.fill(cx - bar / 2, cy - half, cx - bar / 2 + bar, cy + half + 1, kPanel);
        }
        return;
    }
    const char* glyph = icon == "a" ? "A" : icon == "b" ? "B" : icon == "one" ? "1" : "2";
    canvas.text(face, kPanel, glyph, left, top, right, bottom, Align::Center, false);
}

Image render_hint(const std::vector<HintRow>& rows, const std::string& title, int client_width, int client_height) {
    Image image;
    if (rows.empty() || client_width <= 0 || client_height <= 0 || !font(false).ok) {
        return image;
    }
    int unit = std::clamp(client_height / 60, 9, 24);
    int padding = unit;
    int row_height = unit * 7 / 4;
    int title_height = unit * 2;
    int gap = unit * 2;
    Face title_face = make_face(true, unit * 5 / 4);
    Face row_face = make_face(false, unit);
    int name_width = 0;
    int keys_width = 0;
    int icon_size = row_height - unit / 3;
    Face icon_face = make_face(true, icon_size * 3 / 4);
    for (const HintRow& row : rows) {
        name_width = std::max(name_width, row.icon.empty() ? static_cast<int>(std::ceil(text_width(row_face, decode(row.name)))) : icon_size);
        keys_width = std::max(keys_width, static_cast<int>(std::ceil(text_width(row_face, decode(row.keys)))));
    }
    int title_width = static_cast<int>(std::ceil(text_width(title_face, decode(title))));
    int margin = unit * 2;
    int width = std::min(client_width - margin * 2, std::max(title_width, name_width + gap + keys_width) + padding * 2);
    int height = padding * 2 + title_height + static_cast<int>(rows.size()) * row_height;
    if (width <= padding * 2 || height > client_height - margin * 2) {
        return image;
    }
    Canvas canvas{width, height, std::vector<uint32_t>(static_cast<size_t>(width) * height, kPanel)};
    int stroke = std::max(2, unit / 7);
    canvas.text(title_face, kText, title, padding, padding, width - padding, padding + title_height - unit / 2, Align::Left, true);
    int rows_top = padding + title_height;
    canvas.fill(padding, rows_top - unit / 2, width - padding, rows_top - unit / 2 + stroke / 2 + 1, kSeparator);
    for (size_t i = 0; i < rows.size(); i++) {
        int top = rows_top + static_cast<int>(i) * row_height;
        if (rows[i].icon.empty()) {
            canvas.text(row_face, kMuted, rows[i].name, padding, top, padding + name_width, top + row_height, Align::Left, true);
        } else {
            draw_button_icon(canvas, icon_face, rows[i].icon, padding + (name_width - icon_size) / 2, top + (row_height - icon_size) / 2, icon_size);
        }
        canvas.text(row_face, kText, rows[i].keys, padding + name_width + gap, top, width - padding, top + row_height, Align::Left, true);
    }
    image.width = static_cast<uint32_t>(client_width);
    image.height = static_cast<uint32_t>(client_height);
    image.pixels.assign(static_cast<size_t>(client_width) * client_height, 0);
    int left = client_width - width - margin;
    int radius = unit * 3 / 4;
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            image.pixels[static_cast<size_t>(margin + y) * image.width + static_cast<size_t>(left + x)] =
                (canvas.pixels[static_cast<size_t>(y) * width + x] & 0xFFFFFF) | (corner_alpha(x, y, width, height, radius) << 24);
        }
    }
    return image;
}

Image render_key_prompt(const KeyPrompt& prompt, int width, int height) {
    Image image;
    if (width <= 0 || height <= 0 || (prompt.mouse < 0 && (prompt.label.empty() || !font(true).ok))) {
        return image;
    }
    constexpr uint32_t kOutline = 0x2A2A2E;
    constexpr uint32_t kLip = 0xA9A9B0;
    constexpr uint32_t kFace = 0xF6F6F8;
    constexpr uint32_t kInk = 0x55555C;
    Canvas canvas{width, height, std::vector<uint32_t>(static_cast<size_t>(width) * height, kOutline)};
    int unit = std::min(width, height);
    int radius = unit * 22 / 100;
    int stroke = std::max(1, unit / 16);
    int lip = std::max(stroke, height / 9);
    canvas.fill_round(stroke, stroke, width - stroke, height - stroke, radius - stroke, kLip);
    int face_left = stroke;
    int face_top = stroke;
    int face_right = width - stroke;
    int face_bottom = height - stroke - lip;
    canvas.fill_round(face_left, face_top, face_right, face_bottom, radius - stroke, kFace);
    int face_width = face_right - face_left;
    int face_height = face_bottom - face_top;
    if (prompt.mouse >= 0) {
        int body_width = face_width * 46 / 100;
        int body_height = face_height * 78 / 100;
        int left = face_left + (face_width - body_width) / 2;
        int top = face_top + (face_height - body_height) / 2;
        int right = left + body_width;
        int bottom = top + body_height;
        int round = body_width / 2;
        auto paint = [&](int clip_left, int clip_top, int clip_right, int clip_bottom, uint32_t color) {
            for (int y = std::max(top, clip_top); y < std::min(bottom, clip_bottom); y++) {
                for (int x = std::max(left, clip_left); x < std::min(right, clip_right); x++) {
                    double cx = x + 0.5;
                    double cy = y + 0.5;
                    double ox = cx < left + round ? left + round - cx : cx > right - round ? cx - (right - round) : 0.0;
                    double oy = cy < top + round ? top + round - cy : cy > bottom - round ? cy - (bottom - round) : 0.0;
                    double coverage = ox > 0.0 && oy > 0.0 ? std::clamp(round - std::sqrt(ox * ox + oy * oy) + 0.5, 0.0, 1.0) : 1.0;
                    canvas.blend(x, y, color, static_cast<unsigned>(coverage * 255.0 + 0.5));
                }
            }
        };
        int split = top + body_height * 42 / 100;
        int center = left + body_width / 2;
        int line = std::max(1, body_width / 12);
        paint(left, top, right, bottom, kInk);
        if (prompt.mouse == 0) {
            paint(left, top, center, split, kAccent);
        } else if (prompt.mouse == 1) {
            paint(center, top, right, split, kAccent);
        }
        canvas.fill(left, split - line / 2, right, split - line / 2 + line, kFace);
        canvas.fill(center - line / 2, top, center - line / 2 + line, split, kFace);
        if (prompt.mouse == 2) {
            int wheel = std::max(2, body_width / 5);
            canvas.fill_round(center - wheel / 2, top + body_height * 12 / 100, center - wheel / 2 + wheel, top + body_height * 36 / 100, wheel / 2, kAccent);
        }
    } else {
        std::u32string glyphs = decode(prompt.label);
        int size = face_height * 64 / 100;
        Face face = make_face(true, size);
        while (size > 6 && text_width(face, glyphs) > face_width * 84 / 100) {
            face = make_face(true, --size);
        }
        canvas.text(face, kInk, prompt.label, face_left, face_top, face_right, face_bottom, Align::Center, false);
    }
    image.width = static_cast<uint32_t>(width);
    image.height = static_cast<uint32_t>(height);
    image.pixels.resize(static_cast<size_t>(width) * height);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            double cx = x + 0.5;
            double cy = y + 0.5;
            double ox = cx < radius ? radius - cx : cx > width - radius ? cx - (width - radius) : 0.0;
            double oy = cy < radius ? radius - cy : cy > height - radius ? cy - (height - radius) : 0.0;
            double coverage = ox > 0.0 && oy > 0.0 ? std::clamp(radius - std::sqrt(ox * ox + oy * oy) + 0.5, 0.0, 1.0) : 1.0;
            size_t at = static_cast<size_t>(y) * width + x;
            image.pixels[at] = (canvas.pixels[at] & 0xFFFFFF) | (static_cast<uint32_t>(coverage * 255.0 + 0.5) << 24);
        }
    }
    return image;
}

Image render_titlebar(int width, int height, const std::string& title, int hover, int pressed, bool maximized, bool focused) {
    Image image;
    if (width <= 0 || height <= 0) {
        return image;
    }
    constexpr uint32_t kBar = 0x161618;
    constexpr uint32_t kCloseHover = 0xE81123;
    constexpr uint32_t kClosePressed = 0xB50E1C;
    constexpr int kButtonCount = 3;
    Canvas canvas{width, height, std::vector<uint32_t>(static_cast<size_t>(width) * height, kBar)};
    int button = height * 46 / 32;
    int stroke = std::max(1, height / 32);
    int half = std::max(4, height * 5 / 32);
    int step = std::max(2, height * 2 / 32);
    int buttons_left = width - button * kButtonCount;
    int margin = height * 12 / 32;
    if (font(false).ok) {
        Face face = make_face(false, std::max(8, height * 13 / 32));
        canvas.text(face, focused ? kText : kMuted, title, margin, 0, std::max(margin, buttons_left - margin), height - stroke, Align::Left, true);
    }
    canvas.fill(0, height - stroke, width, height, kSeparator);
    for (int i = 0; i < kButtonCount; i++) {
        int left = buttons_left + i * button;
        bool close = i == kButtonCount - 1;
        bool over = i == hover;
        if (over) {
            canvas.fill(left, 0, left + button, height - stroke, close ? (pressed == i ? kClosePressed : kCloseHover) : (pressed == i ? kSeparator : kSelected));
        }
        uint32_t color = over && close ? kText : focused ? kText : kMuted;
        int cx = left + button / 2;
        int cy = (height - stroke) / 2;
        if (i == 0) {
            canvas.fill(cx - half, cy, cx + half + 1, cy + stroke, color);
        } else if (i == 1 && !maximized) {
            canvas.fill(cx - half, cy - half, cx + half + 1, cy - half + stroke, color);
            canvas.fill(cx - half, cy + half, cx + half + 1, cy + half + stroke, color);
            canvas.fill(cx - half, cy - half, cx - half + stroke, cy + half + stroke, color);
            canvas.fill(cx + half, cy - half, cx + half + stroke, cy + half + stroke, color);
        } else if (i == 1) {
            canvas.fill(cx - half, cy - half + step, cx + half - step + 1, cy - half + step + stroke, color);
            canvas.fill(cx - half, cy + half, cx + half - step + 1, cy + half + stroke, color);
            canvas.fill(cx - half, cy - half + step, cx - half + stroke, cy + half + stroke, color);
            canvas.fill(cx + half - step, cy - half + step, cx + half - step + stroke, cy + half + stroke, color);
            canvas.fill(cx - half + step, cy - half, cx + half + 1, cy - half + stroke, color);
            canvas.fill(cx + half, cy - half, cx + half + stroke, cy + half - step + stroke, color);
        } else {
            for (int k = -half; k <= half; k++) {
                canvas.fill(cx + k, cy + k, cx + k + stroke, cy + k + stroke, color);
                canvas.fill(cx + k, cy - k, cx + k + stroke, cy - k + stroke, color);
            }
        }
    }
    image.width = static_cast<uint32_t>(width);
    image.height = static_cast<uint32_t>(height);
    image.pixels.resize(canvas.pixels.size());
    for (size_t i = 0; i < canvas.pixels.size(); i++) {
        image.pixels[i] = (canvas.pixels[i] & 0xFFFFFF) | 0xFF000000u;
    }
    return image;
}

}

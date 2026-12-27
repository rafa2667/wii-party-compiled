#include "party.h"

#include <algorithm>
#include <cmath>

#include "embedded.h"
#include "texts.h"

using ui::Font;
using ui::px;

namespace party {

const Skin kPink = {IM_COL32(255, 96, 178, 255), IM_COL32(226, 22, 130, 255), IM_COL32(158, 6, 86, 255)};
const Skin kBlue = {IM_COL32(52, 150, 240, 255), IM_COL32(22, 100, 204, 255), IM_COL32(10, 62, 142, 255)};
const Skin kGreen = {IM_COL32(48, 164, 84, 255), IM_COL32(20, 122, 60, 255), IM_COL32(8, 80, 38, 255)};

namespace {

constexpr float kPi = 3.14159265f;
constexpr ImU32 kWhite = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kInk = IM_COL32(28, 52, 96, 255);

SDL_Texture* g_mascot = nullptr;
SDL_Texture* g_logo = nullptr;

SDL_Texture* load(SDL_Renderer* renderer, const char* name) {
    std::string_view data = blob(name);
    SDL_Surface* surface = SDL_LoadPNG_IO(SDL_IOFromConstMem(data.data(), data.size()), true);
    if (!surface) {
        return nullptr;
    }
    SDL_Texture* texture = SDL_CreateTextureFromSurface(renderer, surface);
    SDL_DestroySurface(surface);
    return texture;
}

void gradient_rect(ImDrawList* list, ImVec2 min, ImVec2 max, ImU32 top, ImU32 bottom, float radius) {
    int first = list->VtxBuffer.Size;
    list->AddRectFilled(min, max, kWhite, radius);
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(list, first, list->VtxBuffer.Size, min, ImVec2(min.x, max.y), top, bottom);
}

float noise(int seed) {
    float value = std::sin(static_cast<float>(seed) * 127.1f) * 43758.5453f;
    return value - std::floor(value);
}

void outlined(ImDrawList* list, ImVec2 at, const char* begin, const char* end, ImU32 fill, ImU32 border, float thickness) {
    for (int i = 0; i < 20; i++) {
        float angle = 2.0f * kPi * static_cast<float>(i) / 20.0f;
        list->AddText(at + ImVec2(std::cos(angle) * thickness, std::sin(angle) * thickness), border, begin, end);
    }
    list->AddText(at, fill, begin, end);
}

struct Press {
    bool pressed;
    float hover;
    float down;
    ImVec2 min;
};

Press press(const char* id, ImVec2 size) {
    Press result{};
    result.min = ImGui::GetCursorScreenPos();
    result.pressed = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav);
    ImGuiID key = ImGui::GetItemID();
    bool hovered = ImGui::IsItemHovered();
    if (hovered) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    result.hover = ui::ease_out(ui::animate(key + 1, hovered ? 1.0f : 0.0f, 16.0f));
    result.down = ui::animate(key + 2, ImGui::IsItemActive() ? 1.0f : 0.0f, 34.0f);
    return result;
}

}

const char* pick(const char* english, const char* spanish, const char* galician, const char* turkish) {
    return language_is("es") ? spanish : language_is("gl") ? galician : language_is("tr") ? turkish : english;
}

void background(ImVec2 origin, ImVec2 size, ImVec2 rays) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    ImVec2 end = origin + size;
    ImU32 top = IM_COL32(62, 184, 242, 255);
    ImU32 bottom = IM_COL32(190, 238, 255, 255);
    list->AddRectFilledMultiColor(origin, end, top, top, bottom, bottom);
    float reach = size.x + size.y;
    for (int i = 0; i < 12; i++) {
        float from = (static_cast<float>(i) * 2.0f + 0.3f) * kPi / 12.0f;
        float to = from + kPi / 12.0f;
        list->AddTriangleFilled(rays, rays + ImVec2(std::cos(from) * reach, std::sin(from) * reach), rays + ImVec2(std::cos(to) * reach, std::sin(to) * reach),
                                IM_COL32(255, 255, 255, 34));
    }
    const ImU32 colors[] = {IM_COL32(255, 92, 170, 255), IM_COL32(255, 206, 58, 255), IM_COL32(112, 214, 96, 255), IM_COL32(255, 146, 60, 255), kWhite,
                            IM_COL32(148, 116, 240, 255)};
    for (int i = 0; i < 46; i++) {
        ImVec2 at = origin + ImVec2(noise(i * 3 + 1) * size.x, noise(i * 3 + 2) * (size.y - px(150)));
        float side = px(4.0f + 5.0f * noise(i * 3 + 3));
        ImU32 color = ui::fade(colors[i % 6], 0.8f);
        if (i % 3 == 0) {
            list->AddCircleFilled(at, side * 0.62f, color, 16);
            continue;
        }
        float angle = noise(i + 500) * kPi;
        ImVec2 along(std::cos(angle) * side, std::sin(angle) * side);
        ImVec2 across(-along.y * 0.45f, along.x * 0.45f);
        list->AddQuadFilled(at - along - across, at + along - across, at + along + across, at - along + across, color);
    }
    list->AddEllipseFilled(ImVec2(origin.x + size.x * 0.5f, end.y + px(26)), ImVec2(size.x * 0.72f, px(150)), IM_COL32(255, 255, 255, 120), 0.0f, 96);
}

void icon(Icon which, ImVec2 c, float size, ImU32 ink, ImU32 hole) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    float u = size / 24.0f;
    float line = 2.2f * u;
    auto at = [&](float x, float y) { return ImVec2(c.x + x * u, c.y + y * u); };
    switch (which) {
    case Icon::Home: {
        list->AddTriangleFilled(at(-11, 1), at(0, -10), at(11, 1), ink);
        list->AddRectFilled(at(-7.5f, 0), at(7.5f, 10), ink, 1.5f * u);
        list->AddRectFilled(at(-2.2f, 4), at(2.2f, 10), hole);
        break;
    }
    case Icon::Play: {
        ImVec2 points[] = {at(-6, -9), at(9, 0), at(-6, 9)};
        list->AddTriangleFilled(points[0], points[1], points[2], ink);
        list->AddPolyline(points, 3, ink, 3.0f * u, ImDrawFlags_Closed);
        break;
    }
    case Icon::Online:
        list->AddCircle(c, 10 * u, ink, 40, line);
        list->AddEllipse(c, ImVec2(4.4f * u, 10 * u), ink, 0.0f, 32, line);
        list->AddLine(at(-10, 0), at(10, 0), ink, line);
        list->AddLine(at(-8.4f, -5.2f), at(8.4f, -5.2f), ink, line);
        list->AddLine(at(-8.4f, 5.2f), at(8.4f, 5.2f), ink, line);
        break;
    case Icon::Mods:
        list->AddRectFilled(at(-10, -5), at(6, 10), ink, 2.0f * u);
        list->AddCircleFilled(at(-2, -7), 3.6f * u, ink, 20);
        list->AddCircleFilled(at(8, 2.5f), 3.6f * u, ink, 20);
        list->AddCircleFilled(at(-10, 2.5f), 3.1f * u, hole, 20);
        list->AddCircleFilled(at(-2, 10), 3.1f * u, hole, 20);
        break;
    case Icon::Settings:
        for (int i = 0; i < 8; i++) {
            float angle = kPi * static_cast<float>(i) / 4.0f;
            list->AddLine(c, c + ImVec2(std::cos(angle) * 11 * u, std::sin(angle) * 11 * u), ink, 4.6f * u);
        }
        list->AddCircleFilled(c, 8 * u, ink, 32);
        list->AddCircleFilled(c, 3.4f * u, hole, 24);
        break;
    case Icon::Saves:
        list->AddRectFilled(at(-9.5f, -9.5f), at(9.5f, 9.5f), ink, 3 * u);
        list->AddRectFilled(at(-5, -9.5f), at(5, -3), hole, 1 * u);
        list->AddRectFilled(at(-6, 1.5f), at(6, 9.5f), hole, 1 * u);
        list->AddRectFilled(at(1.4f, -8), at(3.4f, -4.4f), ink);
        break;
    case Icon::Controls:
        list->AddRectFilled(at(-5, -11), at(5, 11), ink, 3.4f * u);
        list->AddRectFilled(at(-1.1f, -8.4f), at(1.1f, -2.4f), hole);
        list->AddRectFilled(at(-3, -6.5f), at(3, -4.3f), hole);
        list->AddCircleFilled(at(0, 1.6f), 2.2f * u, hole, 20);
        list->AddCircleFilled(at(0, 5.6f), 1.1f * u, hole, 12);
        list->AddCircleFilled(at(0, 8.4f), 1.1f * u, hole, 12);
        break;
    case Icon::Textures:
        list->AddRectFilled(at(-10.5f, -9), at(10.5f, 9), ink, 3 * u);
        list->AddCircleFilled(at(5, -3.6f), 2.3f * u, hole, 20);
        list->AddTriangleFilled(at(-8, 6.4f), at(-2.6f, -3), at(3, 6.4f), hole);
        list->AddTriangleFilled(at(1, 6.4f), at(4.8f, 0.8f), at(8.4f, 6.4f), hole);
        break;
    case Icon::Miis:
        list->AddCircleFilled(at(0, -4), 6 * u, ink, 32);
        list->PathArcTo(at(0, 11), 9.5f * u, kPi, 2 * kPi, 28);
        list->PathFillConvex(ink);
        list->AddCircleFilled(at(-2.2f, -4.6f), 1 * u, hole, 10);
        list->AddCircleFilled(at(2.2f, -4.6f), 1 * u, hole, 10);
        list->PathArcTo(at(0, -3.4f), 2.8f * u, 0.15f * kPi, 0.85f * kPi, 12);
        list->PathStroke(hole, 1.3f * u);
        break;
    case Icon::Captures:
        list->AddRectFilled(at(-4.5f, -9), at(4.5f, -3), ink, 2 * u);
        list->AddRectFilled(at(-11, -6.4f), at(11, 9), ink, 3 * u);
        list->AddCircleFilled(at(0, 1.2f), 5 * u, hole, 28);
        list->AddCircleFilled(at(0, 1.2f), 2.6f * u, ink, 20);
        break;
    case Icon::System:
        list->AddRectFilled(at(-11, -9), at(11, 5.6f), ink, 2.6f * u);
        list->AddRectFilled(at(-8.6f, -6.6f), at(8.6f, 3.2f), hole, 1 * u);
        list->AddRectFilled(at(-1.6f, 5), at(1.6f, 9), ink);
        list->AddRectFilled(at(-6, 8), at(6, 10.4f), ink, 1.2f * u);
        break;
    case Icon::Licenses:
        list->AddRectFilled(at(-8, -10.5f), at(8, 10.5f), ink, 2.6f * u);
        for (int i = 0; i < 4; i++) {
            float y = -6.0f + 4.0f * static_cast<float>(i);
            list->AddLine(at(-4.6f, y), at(i == 3 ? 0.6f : 4.6f, y), hole, 1.8f * u);
        }
        break;
    }
}

float title_width(float size) {
    return ui::text_size("Wii Party", Font::Display, size).x;
}

void title(ImVec2 at, float size) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    const ImU32 colors[] = {IM_COL32(240, 40, 146, 255), IM_COL32(255, 140, 30, 255), IM_COL32(70, 180, 70, 255), 0, IM_COL32(30, 130, 226, 255),
                            IM_COL32(240, 40, 146, 255), IM_COL32(255, 176, 0, 255),  IM_COL32(70, 180, 70, 255), IM_COL32(136, 92, 226, 255)};
    const char* word = "Wii Party";
    ui::push_font(Font::Display, size);
    float bounce = size * 0.035f * ui::scale();
    // All the borders go first, so that no letter covers part of the one before.
    for (int pass = 0; pass < 3; pass++) {
        float x = at.x;
        for (int i = 0; word[i]; i++) {
            ImVec2 place(x, at.y + (i % 2 ? bounce : -bounce));
            if (pass == 0) {
                outlined(list, place + ImVec2(0, px(4)), word + i, word + i + 1, IM_COL32(20, 84, 150, 255), IM_COL32(20, 84, 150, 255), px(5));
            } else if (pass == 1) {
                outlined(list, place, word + i, word + i + 1, kWhite, kWhite, px(5));
            } else if (word[i] != ' ') {
                list->AddText(place, colors[i], word + i, word + i + 1);
            }
            x += ImGui::CalcTextSize(word + i, word + i + 1).x;
        }
    }
    float full = ImGui::CalcTextSize(word).x;
    float line = ImGui::GetFontSize();
    ui::pop_font();
    float small = size * 0.42f;
    ui::push_font(Font::Display, small);
    ImVec2 label = ImGui::CalcTextSize("Compiled");
    ImVec2 box(label.x + px(small * 1.1f), label.y + px(small * 0.24f));
    ImVec2 min(std::round(at.x + full - box.x + px(size * 0.3f)), std::round(at.y + line * 1.04f));
    list->AddRectFilled(min + ImVec2(0, px(3)), min + box + ImVec2(0, px(3)), kPink.edge, box.y * 0.5f);
    gradient_rect(list, min, min + box, kPink.top, kPink.bottom, box.y * 0.5f);
    list->AddRect(min, min + box, kWhite, box.y * 0.5f, px(2.5f));
    list->AddText(ImVec2(std::round(min.x + (box.x - label.x) * 0.5f), std::round(min.y + (box.y - label.y) * 0.5f)), kWhite, "Compiled");
    ui::pop_font();
}

bool big_button(const char* id, const char* label, const char* detail, const char* tag, Icon which, const Skin& skin, ImVec2 size) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    Press state = press(id, size);
    float depth = px(6);
    float sink = std::round(depth * 0.7f * state.down);
    float radius = std::min(px(26), size.y * 0.36f);
    ImVec2 min = state.min + ImVec2(0, sink);
    ImVec2 max = state.min + ImVec2(size.x, size.y - depth + sink);
    if (state.hover > 0.01f) {
        float glow = px(4) * state.hover;
        list->AddRectFilled(ImVec2(min.x - glow, min.y - glow), state.min + size + ImVec2(glow, glow), ui::fade(kWhite, 0.75f * state.hover), radius + glow);
    }
    list->AddRectFilled(ImVec2(min.x, min.y + radius), state.min + size, skin.edge, radius);
    gradient_rect(list, min, max, ui::mix(skin.top, kWhite, 0.10f * state.hover), skin.bottom, radius);
    float height = max.y - min.y;
    list->AddRectFilled(min + ImVec2(radius * 0.7f, px(4)), ImVec2(max.x - radius * 0.7f, min.y + px(4) + height * 0.16f), IM_COL32(255, 255, 255, 60), height * 0.08f);
    float disc = height * 0.33f;
    ImVec2 center(min.x + px(18) + disc, min.y + height * 0.5f);
    list->AddCircleFilled(center, disc, kWhite, 48);
    icon(which, center + ImVec2(which == Icon::Play ? disc * 0.05f : 0.0f, 0), disc * (1.16f + 0.10f * state.hover), skin.bottom, kWhite);
    float big = size.y >= px(88) ? 36.0f : 25.0f;
    float small = size.y >= px(88) ? 15.0f : 13.0f;
    ImVec2 name = ui::text_size(label, Font::Display, big);
    ImVec2 about = ui::text_size(detail, Font::Semibold, small);
    float text_x = center.x + disc + px(18);
    float y = min.y + std::round((height - name.y - about.y) * 0.5f);
    ui::push_font(Font::Display, big);
    list->AddText(ImVec2(text_x, y + px(2)), skin.edge, label);
    list->AddText(ImVec2(text_x, y), kWhite, label);
    ui::pop_font();
    ui::push_font(Font::Semibold, small);
    list->AddText(ImVec2(text_x + px(1), y + name.y), kWhite, detail);
    ui::pop_font();
    if (tag) {
        ImVec2 word = ui::text_size(tag, Font::Semibold, 12.0f);
        ImVec2 box = word + ImVec2(px(20), px(8));
        ImVec2 corner(max.x - px(18) - box.x, min.y + std::round((height - box.y) * 0.5f));
        list->AddRectFilled(corner, corner + box, IM_COL32(255, 214, 64, 255), box.y * 0.5f);
        ui::push_font(Font::Semibold, 12.0f);
        list->AddText(corner + ImVec2(px(10), px(4)), IM_COL32(82, 54, 0, 255), tag);
        ui::pop_font();
    }
    return state.pressed;
}

bool tile(const char* id, const char* label, Icon which, ImU32 color, ImVec2 size) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    Press state = press(id, size);
    ImVec2 text = ui::text_size(label, Font::Semibold, 13.0f);
    float radius = px(23);
    ImVec2 center(state.min.x + size.x * 0.5f, state.min.y + px(12) + radius - px(4) * state.hover + px(2) * state.down);
    list->AddCircleFilled(center + ImVec2(0, px(3)), radius, ui::mix(color, IM_COL32(0, 0, 0, 255), 0.35f), 40);
    list->AddCircleFilled(center, radius, ui::mix(color, kWhite, 0.14f * state.hover), 40);
    icon(which, center, px(24), kWhite, ui::mix(color, kWhite, 0.14f * state.hover));
    ui::push_font(Font::Semibold, 13.0f);
    list->AddText(ImVec2(std::round(state.min.x + (size.x - text.x) * 0.5f), std::round(state.min.y + px(12) + radius * 2 + px(8))), kInk, label);
    ui::pop_font();
    return state.pressed;
}

bool tab(const char* id, const char* label, Icon which, ImU32 color, bool active, float& width) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    float height = px(40);
    float open = ui::ease_out(ui::animate(ImGui::GetID(id) + 9, active ? 1.0f : 0.0f, 16.0f));
    ImVec2 text = ui::text_size(label, Font::Semibold, 14.0f);
    width = height + (text.x + px(14)) * open;
    Press state = press(id, ImVec2(width, height));
    ImVec2 max = state.min + ImVec2(width, height);
    ImU32 fill = ui::mix(ui::mix(IM_COL32(240, 250, 255, 255), kWhite, state.hover), color, open);
    list->AddRectFilled(state.min, max, fill, height * 0.5f);
    ImU32 ink = ui::mix(color, kWhite, open);
    icon(which, state.min + ImVec2(height * 0.5f, height * 0.5f), px(20), ink, fill);
    if (open > 0.05f) {
        list->PushClipRect(state.min, max, true);
        ui::push_font(Font::Semibold, 14.0f);
        list->AddText(ImVec2(state.min.x + height - px(2), std::round(state.min.y + (height - text.y) * 0.5f)), ui::fade(kWhite, open), label);
        ui::pop_font();
        list->PopClipRect();
    }
    if (!active && state.hover > 0.3f) {
        ImVec2 box = text + ImVec2(px(20), px(10));
        ImVec2 corner(std::max(ImGui::GetMainViewport()->Pos.x + px(6), std::round(state.min.x + (width - box.x) * 0.5f)), max.y + px(5));
        ImDrawList* front = ImGui::GetForegroundDrawList();
        front->AddRectFilled(corner, corner + box, ui::fade(kInk, state.hover), px(8));
        ui::push_font(Font::Semibold, 14.0f);
        front->AddText(corner + ImVec2(px(10), px(5)), ui::fade(kWhite, state.hover), label);
        ui::pop_font();
    }
    return state.pressed;
}

SDL_Texture* mascot(SDL_Renderer* renderer, ImVec2& size) {
    if (!g_mascot) {
        g_mascot = load(renderer, "art_mascot");
    }
    float width = 0;
    float height = 0;
    if (g_mascot) {
        SDL_GetTextureSize(g_mascot, &width, &height);
    }
    size = ImVec2(width, height);
    return g_mascot;
}

SDL_Texture* logo(SDL_Renderer* renderer) {
    if (!g_logo) {
        g_logo = load(renderer, "art_logo");
    }
    return g_logo;
}

void release_textures() {
    SDL_DestroyTexture(g_mascot);
    SDL_DestroyTexture(g_logo);
    g_mascot = nullptr;
    g_logo = nullptr;
}

}

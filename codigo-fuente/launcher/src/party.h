#pragma once

#include <SDL3/SDL.h>

#include "ui.h"

// Look of the "Wii Party Compiled" launcher, by Rafa_sbwr.
namespace party {

constexpr const char* kName = "Wii Party Compiled";
constexpr const char* kAuthor = "Rafa_sbwr";

enum class Icon { Home, Play, Online, Mods, Settings, Saves, Controls, Textures, Miis, Captures, System, Licenses };

struct Skin {
    ImU32 top;
    ImU32 bottom;
    ImU32 edge;
};

extern const Skin kPink;
extern const Skin kBlue;
extern const Skin kGreen;

const char* pick(const char* english, const char* spanish, const char* galician, const char* turkish);

void background(ImVec2 origin, ImVec2 size, ImVec2 rays);
void icon(Icon which, ImVec2 center, float size, ImU32 ink, ImU32 hole);
void title(ImVec2 at, float size);
float title_width(float size);
bool big_button(const char* id, const char* label, const char* detail, const char* tag, Icon which, const Skin& skin, ImVec2 size);
bool tile(const char* id, const char* label, Icon which, ImU32 color, ImVec2 size);
bool tab(const char* id, const char* label, Icon which, ImU32 color, bool active, float& width);

SDL_Texture* mascot(SDL_Renderer* renderer, ImVec2& size);
SDL_Texture* logo(SDL_Renderer* renderer);
void release_textures();

}

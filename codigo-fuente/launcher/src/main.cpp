#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "app.h"
#include "titlebar.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"
#include "payload.h"
#include "prefs.h"
#include "subprocess.h"
#include "ui.h"

namespace {

Project locate_project() {
    Project project;
    if (find_checkout(project.root)) {
        return project;
    }
    project.packaged = payload_available();
    std::string root = pref("root");
    project.root = root.empty() ? default_install_folder() : path_from(root);
    return project;
}

void render(SDL_Renderer* renderer, const ui::Palette& palette) {
    ImGui::Render();
    ImGuiIO& io = ImGui::GetIO();
    SDL_SetRenderScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
    ImVec4 clear = ImGui::ColorConvertU32ToFloat4(palette.background);
    SDL_SetRenderDrawColorFloat(renderer, clear.x, clear.y, clear.z, 1.0f);
    SDL_RenderClear(renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
}

bool save_picture(SDL_Renderer* renderer, const std::string& path) {
    SDL_Surface* surface = SDL_RenderReadPixels(renderer, nullptr);
    if (!surface) {
        return false;
    }
    bool saved = SDL_SavePNG(surface, path.c_str());
    SDL_DestroySurface(surface);
    return saved;
}

}

int main(int argc, char** argv) {
    bool install_mode = false;
    std::string screenshot_prefix;
    int screenshot_height = 0;
    std::string added_disc;
    std::string used_version;
    // For tests: "--press x,y" presses that point (at 100% scale) and saves a picture in the --screenshot prefix.
    std::vector<ImVec2> presses;
    bool diagnostics_mode = false;
    bool determinism_mode = false;
    bool match_test = false;  // For tests: starts an online match with the WP_NET variables that the launcher was given.
    int session_notice = -1;  // For tests: the exit code of an online match that has just ended.
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--install") == 0) {
            install_mode = true;
        } else if (std::strcmp(argv[i], "--use-version") == 0 && i + 1 < argc) {
            used_version = argv[++i];
        } else if (std::strcmp(argv[i], "--match-test") == 0) {
            match_test = true;
        } else if (std::strcmp(argv[i], "--session-notice") == 0 && i + 1 < argc) {
            session_notice = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--determinism-check") == 0) {
            determinism_mode = true;
        } else if (std::strcmp(argv[i], "--diagnostics") == 0) {
            diagnostics_mode = true;
        } else if (std::strcmp(argv[i], "--add-disc") == 0 && i + 1 < argc) {
            added_disc = argv[++i];
        } else if (std::strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
            screenshot_prefix = argv[++i];
        } else if (std::strcmp(argv[i], "--press") == 0 && i + 1 < argc) {
            const char* point = argv[++i];
            const char* comma = std::strchr(point, ',');
            presses.push_back(ImVec2(static_cast<float>(std::atof(point)), comma ? static_cast<float>(std::atof(comma + 1)) : 0.0f));
        } else if (std::strcmp(argv[i], "--screenshot-height") == 0 && i + 1 < argc) {
            screenshot_height = std::atoi(argv[++i]);
        }
    }
    SDL_SetAppMetadata("Wii Party Compiled", WP_LAUNCHER_VERSION, "wiipartycompiled");
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1");
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Wii Party Compiled", SDL_GetError(), nullptr);
        return 1;
    }
    float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (scale <= 0.0f) {
        scale = 1.0f;
    }
    SDL_Window* window = SDL_CreateWindow("Wii Party Compiled", static_cast<int>(1040 * scale), static_cast<int>(712 * scale),
                                          SDL_WINDOW_BORDERLESS | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
    if (!renderer) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Wii Party Compiled", SDL_GetError(), nullptr);
        return 1;
    }
    if (screenshot_height > 0) {
        SDL_SetWindowSize(window, static_cast<int>(1040 * scale), static_cast<int>(screenshot_height * scale));
    }
    SDL_SetWindowMinimumSize(window, static_cast<int>(820 * scale), static_cast<int>(592 * scale));
    titlebar::install(window);
    bool synced = SDL_SetRenderVSync(renderer, 1);
    bool software = std::strcmp(SDL_GetRendererName(renderer), SDL_SOFTWARE_RENDERER) == 0;
    ui::set_software_rendering(software);
    const Uint64 shortest_frame = software ? SDL_NS_PER_SECOND / 30 : SDL_NS_PER_SECOND / 60;
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ui::load_fonts();
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    App app(window, locate_project(), install_mode || !added_disc.empty());
    if (!added_disc.empty()) {
        app.add_on_start(added_disc);
    }
    app.apply_theme();

    if (diagnostics_mode) {
        return app.write_diagnostics();
    }
    if (determinism_mode) {
        return app.determinism_check_cli();
    }
    if (!used_version.empty()) {
        return app.use_version_now(used_version) ? 0 : 1;
    }
    if (match_test) {
        app.start_match("lan-test.log", {});
    }
    if (session_notice >= 0) {
        app.show_session_notice(session_notice);
    }
    Uint64 previous = SDL_GetTicksNS();
    int shot_page = 0;
    int shot_frames = 0;
    bool running = true;
    bool drawing = false;
    int drawn_width = 0;
    int drawn_height = 0;
    auto draw_frame = [&]() {
        drawing = true;
        SDL_GetWindowSizeInPixels(window, &drawn_width, &drawn_height);
        Uint64 now = SDL_GetTicksNS();
        ui::begin_frame(static_cast<float>(now - previous) / 1e9f);
        previous = now;
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        if (!presses.empty() && shot_page < static_cast<int>(presses.size())) {
            const ImVec2 point = presses[static_cast<size_t>(shot_page)];
            io.AddMousePosEvent(ui::px(point.x), ui::px(point.y));
            if (shot_frames == 20 || shot_frames == 24) {
                io.AddMouseButtonEvent(0, shot_frames == 20);
            }
        }
        ImGui::NewFrame();
        if (!screenshot_prefix.empty() && presses.empty() && shot_frames == 0) {
            app.set_page(static_cast<Page>(shot_page));
        }
        app.frame();
        render(renderer, ui::palette());
        if (!screenshot_prefix.empty() && ++shot_frames == (presses.empty() ? 45 : 90)) {
            save_picture(renderer, screenshot_prefix + std::to_string(shot_page) + ".png");
            shot_frames = 0;
            ++shot_page;
            if (shot_page == (presses.empty() ? static_cast<int>(Page::Count) : static_cast<int>(presses.size()))) {
                running = false;
            }
        }
        SDL_RenderPresent(renderer);
        drawing = false;
    };
    std::function<void()> redraw = [&]() {
        int width = 0;
        int height = 0;
        SDL_GetWindowSizeInPixels(window, &width, &height);
        if (!drawing && (width != drawn_width || height != drawn_height)) {
            draw_frame();
        }
    };
    if (screenshot_prefix.empty()) {
        draw_frame();
    }
    int gamepad_count = 0;
    SDL_free(gamepads(gamepad_count));
    SDL_ShowWindow(window);
    SDL_AddEventWatch([](void* data, SDL_Event* event) {
        if (event->type == SDL_EVENT_WINDOW_EXPOSED) {
            (*static_cast<std::function<void()>*>(data))();
        }
        return true;
    }, &redraw);
    while (running) {
        if (app.match_running()) {
            SDL_HideWindow(window);
            while (running && !app.match_ended()) {
                SDL_Event event;
                running = !SDL_WaitEventTimeout(&event, 200) || event.type != SDL_EVENT_QUIT;
            }
            if (running) {
                SDL_ShowWindow(window);
                SDL_RaiseWindow(window);
                previous = SDL_GetTicksNS();
                ui::request_frames(5);
            }
            continue;
        }
        bool idle = screenshot_prefix.empty() && !ui::animating() && !app.busy();
        SDL_Event event;
        if (idle) {
            if (SDL_WaitEventTimeout(&event, 500)) {
                if (!app.consume(event)) {
                    ImGui_ImplSDL3_ProcessEvent(&event);
                }
                running = event.type != SDL_EVENT_QUIT && event.type != SDL_EVENT_WINDOW_CLOSE_REQUESTED;
                ui::request_frames(3);
            } else if (!app.needs_refresh()) {
                continue;
            }
        }
        while (SDL_PollEvent(&event)) {
            if (!app.consume(event)) {
                ImGui_ImplSDL3_ProcessEvent(&event);
            }
            if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                running = false;
            }
            ui::request_frames(3);
        }
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
            app.update();
            if (app.quit()) {
                break;
            }
            SDL_Delay(50);
            continue;
        }
        Uint64 now = SDL_GetTicksNS();
        draw_frame();
        if (!synced || software) {
            Uint64 spent = SDL_GetTicksNS() - now;
            if (spent < shortest_frame) {
                SDL_DelayNS(shortest_frame - spent);
            }
        }
        if (app.quit()) {
            running = false;
        }
    }
    int code = app.exit_code();
    app.release_textures();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return code;
}

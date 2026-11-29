#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#include "server/audio_server_engine.hpp"
#include "ui/studio_app.hpp"

namespace {

std::atomic<bool> g_sig_stop{false};

void handle_signal(int) {
    g_sig_stop.store(true, std::memory_order_release);
}

SDL_Renderer* create_native_gpu_renderer(SDL_Window* win, std::string& out_driver_name) {
#if defined(__APPLE__)
    const char* preferred[] = {"metal", "opengl", nullptr};
#elif defined(_WIN32)
    const char* preferred[] = {"direct3d11", "direct3d12", "vulkan", nullptr};
#else
    const char* preferred[] = {"vulkan", "opengl", "opengles2", nullptr};
#endif

    for (const char* drv : preferred) {
        if (SDL_Renderer* r = SDL_CreateRenderer(win, drv)) {
            const char* actual = SDL_GetRendererName(r);
            out_driver_name = actual ? actual : (drv ? drv : "default");
            return r;
        }
    }
    return nullptr;
}

bool save_renderer_bmp(SDL_Renderer* renderer, const std::filesystem::path& out_path) {
    SDL_Surface* surf = SDL_RenderReadPixels(renderer, nullptr);
    if (!surf) return false;
    const auto u8 = out_path.u8string();
    const std::string utf8_path(u8.begin(), u8.end());
    const bool ok = SDL_SaveBMP(surf, utf8_path.c_str());
    SDL_DestroySurface(surf);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    bool headless = false;
    bool start_test = false;
    bool load_demo = false;
    std::filesystem::path state_path;
    std::filesystem::path screenshot_dir;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--headless") {
            headless = true;
        } else if (arg == "--channel-test") {
            start_test = true;
        } else if (arg == "--demo") {
            load_demo = true;
        } else if (arg == "--state" && i + 1 < argc) {
            state_path = argv[++i];
        } else if (arg == "--screenshot-dir" && i + 1 < argc) {
            screenshot_dir = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::printf("CrossLink Controller (C++20 + SDL3 + Custom Studio UI + CrossLink CLAP v1 / Grid L2)\n"
                        "Usage: CrossLinkController [options]\n"
                        "  --headless              Run CrossLink engine without GUI window\n"
                        "  --demo                  Load demo studio topology (Studio-PC, iPhone, Pixel, routes)\n"
                        "  --channel-test          Start live CrossLink UDP loopback test on startup\n"
                        "  --state <file>          Custom JSON config/state file path\n"
                        "  --screenshot-dir <dir>  Render all UI views to BMP files and exit\n");
            return 0;
        }
    }

    if (!screenshot_dir.empty() && state_path.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(screenshot_dir, ec);
        state_path = screenshot_dir / "_capture_state.json";
        std::filesystem::remove(state_path, ec);
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    cls::AudioServerEngine engine(state_path);
    if (!engine.start()) {
        std::fprintf(stderr, "Failed to start CrossLink Controller engine.\n");
        return 1;
    }
    if (load_demo) {
        engine.load_demo_studio_topology();
    }
    if (start_test) {
        engine.start_channel_test();
    }

    if (headless) {
        std::printf("CrossLink Controller engine running in headless mode. Press Ctrl+C to stop.\n");
        while (!g_sig_stop.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        engine.stop();
        return 0;
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        engine.stop();
        return 1;
    }

    const SDL_WindowFlags wflags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    SDL_Window* window = SDL_CreateWindow("CrossLink Controller", 1480, 920, wflags);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        engine.stop();
        return 1;
    }
    SDL_SetWindowMinimumSize(window, 760, 520);

    std::string gpu_name;
    SDL_Renderer* renderer = create_native_gpu_renderer(window, gpu_name);
    if (!renderer) {
        std::fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        engine.stop();
        return 1;
    }
    SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    const float display_scale = std::max(1.0f, SDL_GetWindowDisplayScale(window));
    cls::ui::StudioApp app(engine, gpu_name);
    app.init_fonts(display_scale);

    const bool capture_mode = !screenshot_dir.empty();
    int capture_frame = 0;
    if (capture_mode) {
        std::error_code ec;
        std::filesystem::create_directories(screenshot_dir, ec);
        engine.load_demo_studio_topology();
        engine.start_channel_test();
    }

    bool done = false;
    while (!done && !g_sig_stop.load(std::memory_order_acquire)) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            ImGui_ImplSDL3_ProcessEvent(&ev);
            if (ev.type == SDL_EVENT_QUIT) done = true;
            if (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                ev.window.windowID == SDL_GetWindowID(window)) {
                done = true;
            }
        }

        if (!capture_mode && (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0) {
            SDL_Event wait_ev;
            if (SDL_WaitEventTimeout(&wait_ev, 50)) {
                ImGui_ImplSDL3_ProcessEvent(&wait_ev);
                if (wait_ev.type == SDL_EVENT_QUIT) done = true;
                if (wait_ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                    wait_ev.window.windowID == SDL_GetWindowID(window)) {
                    done = true;
                }
            }
            continue;
        }

        if (capture_mode) {
            if (capture_frame == 0) {
                app.set_active_tab(cls::ui::ActiveTab::kDevices);
                app.set_scroll_y(0.0f);
            } else if (capture_frame == 15) {
                app.set_routing_view(0, 0);  // Map
            } else if (capture_frame == 26) {
                app.set_routing_view(1, 0);  // Network Matrix
            } else if (capture_frame == 36) {
                app.set_routing_view(1, 1);  // Inside Block Matrix
            } else if (capture_frame == 46) {
                app.set_active_tab(cls::ui::ActiveTab::kMonitoring);
                app.set_scroll_y(0.0f);
            } else if (capture_frame == 60) {
                app.set_active_tab(cls::ui::ActiveTab::kMonitoring);
                app.set_scroll_y(540.0f);
            } else if (capture_frame == 72) {
                app.set_mobile_preview(true, 1);  // Mobile preview + Personal Monitor Bus
            }
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        app.render_frame();

        ImGui::Render();
        const auto& pal = cls::ui::get_palette(engine.ui_prefs().dark_theme);
        const ImVec4 bg = ImGui::ColorConvertU32ToFloat4(pal.bg_window);
        SDL_SetRenderScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        SDL_SetRenderDrawColorFloat(renderer, bg.x, bg.y, bg.z, 1.0f);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);

        if (capture_mode) {
            if (capture_frame == 12) save_renderer_bmp(renderer, screenshot_dir / "1_devices.bmp");
            if (capture_frame == 23) save_renderer_bmp(renderer, screenshot_dir / "2_routing_map.bmp");
            if (capture_frame == 33) save_renderer_bmp(renderer, screenshot_dir / "3_matrix_network.bmp");
            if (capture_frame == 43) save_renderer_bmp(renderer, screenshot_dir / "4_matrix_block.bmp");
            if (capture_frame == 57) save_renderer_bmp(renderer, screenshot_dir / "5_monitoring_top.bmp");
            if (capture_frame == 69) save_renderer_bmp(renderer, screenshot_dir / "6_monitoring_bottom.bmp");
            if (capture_frame == 80) {
                save_renderer_bmp(renderer, screenshot_dir / "7_mobile_monitor_bus.bmp");
                done = true;
            }
            ++capture_frame;
        }

        SDL_RenderPresent(renderer);
        if (capture_mode) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    engine.stop();
    return 0;
}

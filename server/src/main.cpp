#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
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
    const bool ok = SDL_SaveBMP(surf, out_path.string().c_str());
    SDL_DestroySurface(surf);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    bool headless = false;
    bool start_test = false;
    std::filesystem::path state_path;
    std::filesystem::path screenshot_dir;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--headless") {
            headless = true;
        } else if (arg == "--channel-test") {
            start_test = true;
        } else if (arg == "--state" && i + 1 < argc) {
            state_path = argv[++i];
        } else if (arg == "--screenshot-dir" && i + 1 < argc) {
            screenshot_dir = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::printf("CrossLink Server (Hardware Audio -> CrossLink Protocol Bridge)\n"
                        "Usage: CrossLinkServer [options]\n"
                        "  --headless              Run Audio Bridge server without GUI window\n"
                        "  --channel-test          Start live CrossLink UDP loopback test on startup\n"
                        "  --state <file>          Custom JSON config file path\n"
                        "  --screenshot-dir <dir>  Render CLAP v1 & Grid L2 UI screenshots and exit\n");
            return 0;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    cls::AudioServerEngine engine(state_path);
    if (!engine.start()) {
        std::fprintf(stderr, "Failed to start CrossLink Server engine.\n");
        return 1;
    }
    if (start_test) {
        engine.start_channel_test();
    }

    if (headless) {
        std::printf("CrossLink Server running in headless Audio Bridge mode. Press Ctrl+C to stop.\n");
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
    SDL_Window* window = SDL_CreateWindow("CrossLink Server", 1420, 900, wflags);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        engine.stop();
        return 1;
    }
    SDL_SetWindowMinimumSize(window, 1000, 660);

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
        engine.connect_controller("192.168.1.10", 5005, "CrossLink Controller (Studio)");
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

        if (capture_mode && capture_frame == 28) {
            auto s = engine.settings();
            s.transport = cls::TransportMode::kGridL2Ethernet;
            s.clock_sync_mode = cls::ClockSyncMode::kGridL2Slave;
            engine.apply_settings(s, false);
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
            if (capture_frame == 24) {
                save_renderer_bmp(renderer, screenshot_dir / "1_server_clap.bmp");
            }
            if (capture_frame == 38) {
                save_renderer_bmp(renderer, screenshot_dir / "2_server_grid.bmp");
                done = true;
            }
            ++capture_frame;
        }

        SDL_RenderPresent(renderer);
        if (capture_mode) std::this_thread::sleep_for(std::chrono::milliseconds(25));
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

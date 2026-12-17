// IntelliSTAR Native C++20 SDL2 + OpenGL 3.3 Core Broadcast Renderer
// Replaces Chromium/JavaScript DOM/Canvas rendering while keeping 100% of APIs,
// assets, settings, locations, VocalLocal, TTS, alerts, radar/cloud/wind/snow, and LDL.

#include "assets.hpp"
#include "audio_engine.hpp"
#include "config.hpp"
#include "gl_renderer.hpp"
#include "http_client.hpp"
#include "radar_engine.hpp"
#include "slide_engine.hpp"
#include "text_renderer.hpp"
#include "weather_service.hpp"

#include <SDL2/SDL.h>
#include <epoxy/gl.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace {

volatile std::sig_atomic_t gQuitRequested = 0;

void handleSignal(int) {
    gQuitRequested = 1;
}

void printUsage(const char* argv0) {
    std::printf(
        "IntelliSTAR Native C++ SDL2/OpenGL Broadcast Renderer\n"
        "Usage: %s [options]\n"
        "  --width <px>            Window width (default: 1920)\n"
        "  --height <px>           Window height (default: 1080)\n"
        "  --fps <n>               Target FPS (default: 60)\n"
        "  --fullscreen            Launch fullscreen\n"
        "  --borderless            Borderless window (ideal for OBS Window Capture)\n"
        "  --api-url <url>         Backend API URL (default: http://127.0.0.1:7070)\n"
        "  --app-dir <path>        IntelliSTAR root directory (default: auto-detected)\n"
        "  --iptv                  Start on SMPTE colorbars + 1000Hz tone until /api/forecast/start\n"
        "  --no-audio              Disable SDL2 audio device\n"
        "  --audio-udp-port <port> Stream 48kHz 16-bit stereo PCM over UDP (for bin/ndi-bridge)\n"
        "  --pipe-raw-rgba         Write raw RGBA frames to stdout (for NDI bridge / FFmpeg)\n"
        "  --screenshot-dir <dir>  Automated capture of key broadcast slides + performance stats\n"
        "\nKeyboard shortcuts:\n"
        "  N / Right / Space : Next slide       | P / Left : Previous slide\n"
        "  R                 : Refresh weather  | A        : Toggle Québec En Alerte test\n"
        "  S                 : Toggle standby   | F / F11  : Toggle fullscreen\n"
        "  Esc / Q           : Quit\n",
        argv0);
}

std::string detectAppDir(const char* argv0) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path exe = fs::weakly_canonical(fs::path(argv0), ec);
    // Expected layout: <appDir>/native/build/intellistar-gl
    for (int up = 0; up < 5 && !exe.empty(); ++up) {
        if (fs::exists(exe / "webroot") && fs::exists(exe / "MYCONFIG.json")) {
            return exe.string();
        }
        exe = exe.parent_path();
    }
    if (fs::exists("/home/deck/intellistar-cpp/webroot")) return "/home/deck/intellistar-cpp";
    return fs::current_path().string();
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    int width = 1920;
    int height = 1080;
    int targetFps = 60;
    bool fullscreen = false;
    bool borderless = false;
    bool iptvStandby = false;
    bool enableAudio = true;
    int audioUdpPort = 0;
    bool pipeRawRgba = false;
    std::string apiUrl = "http://127.0.0.1:7070";
    std::string appDir = detectAppDir(argv[0]);
    std::string screenshotDir;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--help" || arg == "-h")) { printUsage(argv[0]); return 0; }
        else if (arg == "--width" && i + 1 < argc) width = std::max(320, std::atoi(argv[++i]));
        else if (arg == "--height" && i + 1 < argc) height = std::max(180, std::atoi(argv[++i]));
        else if (arg == "--fps" && i + 1 < argc) targetFps = std::clamp(std::atoi(argv[++i]), 10, 240);
        else if (arg == "--fullscreen") fullscreen = true;
        else if (arg == "--borderless") borderless = true;
        else if (arg == "--iptv") iptvStandby = true;
        else if (arg == "--no-audio") enableAudio = false;
        else if (arg == "--audio-udp-port" && i + 1 < argc) audioUdpPort = std::atoi(argv[++i]);
        else if (arg == "--pipe-raw-rgba") pipeRawRgba = true;
        else if (arg == "--api-url" && i + 1 < argc) apiUrl = argv[++i];
        else if (arg == "--app-dir" && i + 1 < argc) appDir = argv[++i];
        else if (arg == "--screenshot-dir" && i + 1 < argc) screenshotDir = argv[++i];
    }

    std::srand(static_cast<unsigned>(std::time(nullptr)));
    HttpClient::globalInit();

    // Load configuration (MYCONFIG.json -> presets/presets.json -> live /api/config)
    AppConfig cfg;
    cfg.appDir = appDir;
    cfg.webrootDir = appDir + "/webroot";
    cfg.dataDir = appDir + "/native/data";
    cfg.apiBaseUrl = apiUrl;
    cfg.load();

    if (pipeRawRgba) {
        // Large stdout buffer minimizes syscall overhead when streaming 1080p RGBA at 30/60fps
        std::setvbuf(stdout, nullptr, _IOFBF, 1 << 20);
    }

    std::fprintf(stderr, "[IntelliSTAR-GL] AppDir=%s | API=%s | City=%s (%.3f, %.3f) | Package=%d | %dx%d @ %dfps\n",
                 cfg.appDir.c_str(), cfg.apiBaseUrl.c_str(), cfg.mainCity.displayName.c_str(),
                 cfg.mainCity.lat, cfg.mainCity.lon, cfg.appearance.graphicsPackage, width, height, targetFps);

    // Initialize SDL2 Video (+ Audio if enabled)
    Uint32 sdlFlags = SDL_INIT_VIDEO | ((enableAudio && audioUdpPort == 0) ? SDL_INIT_AUDIO : 0);
    if (SDL_Init(sdlFlags) != 0) {
        std::fprintf(stderr, "[IntelliSTAR-GL] SDL_Init failed: %s\n", SDL_GetError());
        HttpClient::globalCleanup();
        return 1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);

    Uint32 winFlags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;
    if (fullscreen) winFlags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    if (borderless) winFlags |= SDL_WINDOW_BORDERLESS;
    if (!screenshotDir.empty() || pipeRawRgba) winFlags |= SDL_WINDOW_HIDDEN;

    SDL_Window* window = SDL_CreateWindow(
        "IntelliSTAR — Québec (Native C++ OpenGL)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height, winFlags);
    if (!window) {
        std::fprintf(stderr, "[IntelliSTAR-GL] SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        HttpClient::globalCleanup();
        return 1;
    }

    SDL_GLContext glCtx = SDL_GL_CreateContext(window);
    if (!glCtx) {
        std::fprintf(stderr, "[IntelliSTAR-GL] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        HttpClient::globalCleanup();
        return 1;
    }

    SDL_GL_MakeCurrent(window, glCtx);
    SDL_GL_SetSwapInterval(pipeRawRgba || !screenshotDir.empty() ? 0 : 1);

    std::fprintf(stderr, "[IntelliSTAR-GL] OpenGL Renderer: %s | Version: %s\n",
                 glGetString(GL_RENDERER), glGetString(GL_VERSION));

    int drawableW = width, drawableH = height;
    if (!pipeRawRgba && screenshotDir.empty()) {
        SDL_GL_GetDrawableSize(window, &drawableW, &drawableH);
    }

    GLRenderer renderer;
    if (!renderer.init(drawableW, drawableH)) {
        std::fprintf(stderr, "[IntelliSTAR-GL] GLRenderer::init failed\n");
        SDL_GL_DeleteContext(glCtx);
        SDL_DestroyWindow(window);
        SDL_Quit();
        HttpClient::globalCleanup();
        return 1;
    }

    TextRenderer textRenderer;
    if (!textRenderer.init(cfg.webrootDir + "/fonts", cfg.appearance.is2027())) return 1;

    AssetManager assets(cfg.webrootDir);
    // Preload alert & bulletin textures at startup so alert transitions never hitch the render loop
    assets.getTexture("images/Warning.png");
    assets.getTexture("images/Advisory.png");
    assets.getTexture(cfg.appearance.graphicsPackage >= 2026 ? "images/2026/domesticBulletin.png" : "images/domesticBulletin.png");
    assets.getTexture(cfg.appearance.graphicsPackage >= 2026 ? "images/boxes/2026/nws_headlines_box.png" : "images/boxes/nws_headlines_box.png");
    assets.getTexture("images/2026/ecccLogo.png");

    WeatherService weather(cfg);
    weather.loadTables(cfg.dataDir);

    RadarEngine radar(cfg, weather);
    radar.loadQuebecBoundary(cfg.dataDir);

    AudioEngine audio(cfg);
    audio.loadVocalData(cfg.dataDir);
    audio.init(enableAudio && screenshotDir.empty(), audioUdpPort);

    SlideEngine slides(cfg, weather, radar, audio);
    slides.init(iptvStandby);

    // Wire remote API control callbacks
    RemoteControlCallbacks cbs;
    cbs.onForecastStart = [&]() { slides.startForecast(); };
    cbs.onForecastStop = [&]() { slides.stopForecast(); };
    cbs.onStandbyChanged = [&](bool off) { slides.setOfflineStandby(off); };
    cbs.onCustomMessage = [&](const std::string& t) { slides.showCustomMessage(t); };
    cbs.onClearCustomMessage = [&]() { slides.clearCustomMessage(); };
    cbs.onRefreshConfig = [&]() { std::fprintf(stderr, "[IntelliSTAR-GL] Config hot-reloaded!\n"); };
    cbs.onInterpolationChanged = [&](bool en) {
        std::fprintf(stderr, "[IntelliSTAR-GL] Radar smooth interpolation: %s\n", en ? "ON" : "OFF");
    };
    cbs.onAlertsChanged = [&]() { slides.notifyAlertsChanged(); };

    weather.start(cbs);

    // Automated screenshot & benchmark mode (for visual QA + performance verification)
    if (!screenshotDir.empty()) {
        std::filesystem::create_directories(screenshotDir);
        std::fprintf(stderr, "[Screenshot] Waiting up to 12s for live ECCC weather data...\n");
        for (int i = 0; i < 120; ++i) {
            if (weather.snapshot().ready) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        const std::vector<std::pair<std::string, float>> targets = {
            {"currentConditions", 1.0f},
            {"localForecast",     1.0f},
            {"quebecWeekAhead",   1.0f},
            {"daypartForecast",   1.6f},
            {"airQuality",        1.2f},
            {"localDoppler",      3.2f},
            {"carteVents",        2.5f},
            {"neigeAuSol",        2.5f},
            {"environmentCanada", 1.0f}
        };

        auto benchStart = std::chrono::steady_clock::now();
        int totalFrames = 0;

        for (const auto& [slideFn, waitSec] : targets) {
            slides.jumpToSlideFunction(slideFn);
            auto t0 = std::chrono::steady_clock::now();
            auto prev = t0;
            while (true) {
                auto now = std::chrono::steady_clock::now();
                float dt = std::chrono::duration<float>(now - prev).count();
                prev = now;
                float el = std::chrono::duration<float>(now - t0).count();
                slides.update(dt);
                renderer.beginFrame();
                slides.render(renderer, textRenderer, assets);
                renderer.endFrame(true);
                SDL_GL_SwapWindow(window);
                totalFrames++;
                if (el >= waitSec) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
            std::string outPath = screenshotDir + "/" + slideFn + ".png";
            renderer.saveScreenshotPng(outPath);
            std::fprintf(stderr, "[Screenshot] Saved %s\n", outPath.c_str());
        }

        // Also capture Québec En Alerte Bulletin + Bulletin Map!
        weather.triggerAlertTest("quebec", "tornado", true, 60);
        for (const auto& [slideFn, waitSec] : std::vector<std::pair<std::string, float>>{{"bulletin", 1.0f}, {"bulletinMap", 2.8f}}) {
            slides.jumpToSlideFunction(slideFn);
            auto t0 = std::chrono::steady_clock::now();
            while (true) {
                float el = std::chrono::duration<float>(std::chrono::steady_clock::now() - t0).count();
                slides.update(1.0f / 60.0f);
                renderer.beginFrame();
                slides.render(renderer, textRenderer, assets);
                renderer.endFrame(true);
                SDL_GL_SwapWindow(window);
                totalFrames++;
                if (el >= waitSec) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
            std::string outPath = screenshotDir + "/" + slideFn + ".png";
            renderer.saveScreenshotPng(outPath);
            std::fprintf(stderr, "[Screenshot] Saved %s\n", outPath.c_str());
        }

        double totalSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - benchStart).count();
        std::fprintf(stderr, "[Benchmark] Rendered %d frames across 11 slides in %.2fs (avg %.1f FPS)\n",
                     totalFrames, totalSec, totalFrames / std::max(0.001, totalSec));
    } else {
        // Live interactive / broadcast 60fps loop
        using Clock = std::chrono::steady_clock;
        auto lastFrame = Clock::now();
        auto fpsTimer = Clock::now();
        auto pacingOrigin = Clock::now();
        uint64_t pacingFrames = 0;
        int fpsFrames = 0;
        bool alertToggle = false;
        std::vector<uint8_t> pipeRgba;

        while (!gQuitRequested) {
            auto frameStart = Clock::now();
            float dt = std::chrono::duration<float>(frameStart - lastFrame).count();
            lastFrame = frameStart;

            SDL_Event ev;
            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) {
                    gQuitRequested = 1;
                } else if (ev.type == SDL_WINDOWEVENT &&
                           (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || ev.window.event == SDL_WINDOWEVENT_RESIZED)) {
                    SDL_GL_GetDrawableSize(window, &drawableW, &drawableH);
                    renderer.resize(drawableW, drawableH);
                } else if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
                    switch (ev.key.keysym.sym) {
                        case SDLK_ESCAPE:
                        case SDLK_q:
                            gQuitRequested = 1;
                            break;
                        case SDLK_RIGHT:
                        case SDLK_n:
                        case SDLK_SPACE:
                            slides.nextSlide();
                            break;
                        case SDLK_LEFT:
                        case SDLK_p:
                            slides.prevSlide();
                            break;
                        case SDLK_r:
                            weather.triggerImmediateFetch();
                            break;
                        case SDLK_a:
                            alertToggle = !alertToggle;
                            if (alertToggle) weather.triggerAlertTest("quebec", "tornado", true, 120);
                            else weather.clearAlertTest();
                            break;
                        case SDLK_s:
                            if (slides.mode() == BroadcastMode::Running) slides.stopForecast();
                            else slides.startForecast();
                            break;
                        case SDLK_f:
                        case SDLK_F11:
                            fullscreen = !fullscreen;
                            SDL_SetWindowFullscreen(window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                            break;
                        default: break;
                    }
                }
            }

            slides.update(dt);

            renderer.beginFrame();
            slides.render(renderer, textRenderer, assets);
            renderer.endFrame(!pipeRawRgba, pipeRawRgba);

            if (pipeRawRgba) {
                int rw = 0, rh = 0;
                if (renderer.readbackRGBA(pipeRgba, rw, rh)) {
                    if (std::fwrite(pipeRgba.data(), 1, pipeRgba.size(), stdout) != pipeRgba.size()) {
                        gQuitRequested = 1;
                    }
                    std::fflush(stdout);
                }
            } else {
                SDL_GL_SwapWindow(window);
            }

            fpsFrames++;
            auto now = Clock::now();
            if (std::chrono::duration<double>(now - fpsTimer).count() >= 5.0) {
                double fps = fpsFrames / std::chrono::duration<double>(now - fpsTimer).count();
                std::fprintf(stderr, "[IntelliSTAR-GL] %.1f FPS | Slide: %s\n", fps, slides.currentSlideName().c_str());
                fpsFrames = 0;
                fpsTimer = now;
            }

            pacingFrames++;
            auto targetTime = pacingOrigin + std::chrono::nanoseconds((pacingFrames * 1000000000ULL) / static_cast<uint64_t>(targetFps));
            auto afterFrame = Clock::now();
            if (afterFrame < targetTime) {
                std::this_thread::sleep_until(targetTime);
            } else if (afterFrame - targetTime > std::chrono::milliseconds(200)) {
                pacingOrigin = afterFrame;
                pacingFrames = 0;
            }
        }
    }

    // Clean shutdown
    weather.stop();
    audio.shutdown();
    radar.shutdown();
    assets.shutdown();
    textRenderer.shutdown();
    renderer.shutdown();
    SDL_GL_DeleteContext(glCtx);
    SDL_DestroyWindow(window);
    SDL_Quit();
    HttpClient::globalCleanup();
    return 0;
}

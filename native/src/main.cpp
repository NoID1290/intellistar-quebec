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
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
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
        "  --pipe-raw-rgba         Write raw RGBA frames to stdout (for FFmpeg VAAPI piping)\n"
        "  --pipe-raw-uyvy         Write GPU BT.709 UYVY422 frames to stdout (for NDI bridge, 2x less IPC)\n"
        "  --backend <mode>        GPU backend: opengl | vulkan | auto (default: auto)\n"
        "  --screenshot-dir <dir>  Automated capture of key broadcast slides + performance stats\n"
        "  --test-weather          Fetch weather once synchronously, print diagnostics, and exit\n"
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
    bool pipeRawUyvy = false;
    std::string backend = "auto";
    std::string apiUrl = "http://127.0.0.1:7070";
    std::string appDir = detectAppDir(argv[0]);
    std::string screenshotDir;
    bool testWeather = false;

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
        else if (arg == "--pipe-raw-uyvy") pipeRawUyvy = true;
        else if (arg == "--backend" && i + 1 < argc) backend = argv[++i];
        else if (arg == "--api-url" && i + 1 < argc) apiUrl = argv[++i];
        else if (arg == "--app-dir" && i + 1 < argc) appDir = argv[++i];
        else if (arg == "--screenshot-dir" && i + 1 < argc) screenshotDir = argv[++i];
        else if (arg == "--test-weather") testWeather = true;
    }

    // Select GPU driver backend BEFORE SDL_Init / GL context creation
    if (backend == "vulkan" || backend == "zink") {
        setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
    } else if (backend == "opengl" || backend == "radeonsi") {
        unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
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

    if (testWeather) {
        WeatherService ws(cfg);
        ws.loadTables(cfg.dataDir);
        auto t0 = std::chrono::steady_clock::now();
        ws.fetchOnceSync();
        double elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        WeatherSnapshot snap = ws.snapshot();

        auto countValid = [](const std::vector<CityObsSummary>& list) {
            size_t ok = 0;
            for (const auto& c : list) if (c.valid) ok++;
            return ok;
        };
        size_t mapValid = 0;
        for (const auto& m : snap.mapCities) if (m.valid) mapValid++;
        size_t weekValid = 0;
        for (const auto& w : snap.quebecWeekAhead) if (!w.days.empty()) weekValid++;

        std::printf("=== Weather Fetch Test (%.2fs) ===\n", elapsedSec);
        std::printf("mainCity: %s | valid=%d | temp=%d | cond=%s | wind=%s | hum=%d%% | pres=%s | dew=%d | vis=%s\n",
                    snap.current.cityName.c_str(), snap.current.hasTemp ? 1 : 0, snap.current.temp,
                    snap.current.condition.c_str(), snap.current.wind.c_str(),
                    snap.current.humidity, snap.current.pressure.c_str(),
                    snap.current.dewpoint, snap.current.visibility.c_str());
        std::printf("eightCities:       %zu/%zu\n", countValid(snap.eightCities), snap.eightCities.size());
        std::printf("quebecCities:      %zu/%zu\n", countValid(snap.quebecCities), snap.quebecCities.size());
        std::printf("regionalForecasts: %zu/%zu\n", countValid(snap.regionalForecasts), snap.regionalForecasts.size());
        std::printf("canadaCities:      %zu/%zu\n", countValid(snap.canadaCities), snap.canadaCities.size());
        std::printf("resortCities:      %zu/%zu\n", countValid(snap.resortCities), snap.resortCities.size());
        std::printf("mapCities:         %zu/%zu\n", mapValid, snap.mapCities.size());
        std::printf("quebecWeekAhead:   %zu/8\n", weekValid);
        std::printf("localForecast:     %zu periods\n", snap.localForecast.size());
        std::printf("dayparts:          %zu slots\n", snap.dayparts.size());
        std::printf("mainWeekAhead:     %zu days\n", snap.mainWeekAhead.size());
        std::printf("almanac:           yH=%s yL=%s sr=%s ss=%s\n",
                    snap.almanac.yesterdayHigh.c_str(), snap.almanac.yesterdayLow.c_str(),
                    snap.almanac.sunrise1.c_str(), snap.almanac.sunset1.c_str());
        std::printf("airQuality:        %s (idx=%d, raw=%.1f)\n",
                    snap.airQuality.categoryName.c_str(), snap.airQuality.categoryIndex, snap.airQuality.rawAqhi);
        std::printf("activeAlerts:      %zu\n", snap.activeAlerts.size());
        std::printf("circulationItems:  %zu (ok=%d)\n", snap.circulationItems.size(), snap.circulationFetchedOk ? 1 : 0);

        auto printCity = [&](const std::string& label, const std::vector<CityObsSummary>& list, const std::string& target) {
            for (const auto& c : list) {
                if (c.displayName == target) {
                    std::printf("  [%s] %s: valid=%d temp=%d H=%d L=%d hasHL=%d cond='%s' wind=%s/%d hum=%d%% pres=%s dew=%d vis=%s\n",
                                label.c_str(), c.displayName.c_str(), c.valid ? 1 : 0, c.temp, c.high, c.low,
                                c.hasHighLow ? 1 : 0, c.condition.c_str(), c.windDir.c_str(), c.windSpeed,
                                c.humidity, c.pressure.c_str(), c.dewpoint, c.visibility.c_str());
                    return;
                }
            }
            std::printf("  [%s] %s: NOT FOUND\n", label.c_str(), target.c_str());
        };
        printCity("eight", snap.eightCities, "Longueuil");
        printCity("qc", snap.quebecCities, "Shawinigan");
        printCity("qc", snap.quebecCities, "Saint-Hyacinthe");
        printCity("qc", snap.quebecCities, "Val-d'Or");
        printCity("qc", snap.quebecCities, "Baie-Comeau");
        printCity("qc", snap.quebecCities, "Gaspé");
        printCity("qc", snap.quebecCities, "Chibougamau");

        bool allOk = snap.current.hasTemp &&
                     countValid(snap.eightCities) == snap.eightCities.size() &&
                     countValid(snap.quebecCities) == snap.quebecCities.size() &&
                     countValid(snap.regionalForecasts) == snap.regionalForecasts.size() &&
                     countValid(snap.canadaCities) == snap.canadaCities.size() &&
                     countValid(snap.resortCities) == snap.resortCities.size() &&
                     mapValid == snap.mapCities.size() &&
                     weekValid == 8 &&
                     !snap.localForecast.empty() &&
                     !snap.dayparts.empty() &&
                     !snap.mainWeekAhead.empty();
        HttpClient::globalCleanup();
        return allOk ? 0 : 1;
    }

    const bool pipeRaw = pipeRawRgba || pipeRawUyvy;

    if (pipeRaw) {
        // Enlarge kernel socketpair/pipe buffer so downstream encoder stalls never block the render thread
        for (int sz : {4 * 1024 * 1024, 2 * 1024 * 1024, 1 * 1024 * 1024}) {
            if (setsockopt(STDOUT_FILENO, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0) break;
        }
#ifdef F_SETPIPE_SZ
        for (int sz : {16 * 1024 * 1024, 8 * 1024 * 1024, 4 * 1024 * 1024, 1 * 1024 * 1024}) {
            if (fcntl(STDOUT_FILENO, F_SETPIPE_SZ, sz) >= 0) break;
        }
#endif
    }

    std::fprintf(stderr, "[IntelliSTAR-GL] AppDir=%s | API=%s | City=%s (%.3f, %.3f) | Package=%d | Backend=%s | %dx%d @ %dfps\n",
                 cfg.appDir.c_str(), cfg.apiBaseUrl.c_str(), cfg.mainCity.displayName.c_str(),
                 cfg.mainCity.lat, cfg.mainCity.lon, cfg.appearance.graphicsPackage, backend.c_str(), width, height, targetFps);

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
    if (!screenshotDir.empty() || pipeRaw) winFlags |= SDL_WINDOW_HIDDEN;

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
    SDL_GL_SetSwapInterval(pipeRaw || !screenshotDir.empty() ? 0 : 1);

    std::fprintf(stderr, "[IntelliSTAR-GL] OpenGL Renderer: %s | Version: %s\n",
                 glGetString(GL_RENDERER), glGetString(GL_VERSION));

    int drawableW = width, drawableH = height;
    if (!pipeRaw && screenshotDir.empty()) {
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
    if (!screenshotDir.empty()) {
        // QA screenshot mode wants decoded APNG frames immediately
        assets.setAsyncApng(false);
    }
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
            {"currentConditions", 1.2f},
            {"localForecast",     1.8f},
            {"quebecWeekAhead",   1.6f},
            {"daypartForecast",   1.8f},
            {"airQuality",        1.4f},
            {"localDoppler",      3.2f},
            {"carteVents",        2.5f},
            {"neigeAuSol",        2.5f},
            {"environmentCanada", 1.4f}
        };

        auto benchStart = std::chrono::steady_clock::now();
        int totalFrames = 0;

        for (const auto& [slideFn, waitSec] : targets) {
            slides.jumpToSlideFunction(slideFn);
            auto t0 = std::chrono::steady_clock::now();
            auto prev = t0;
            bool savedMidTrans = false;
            bool savedAnimT1 = false;
            float simSec = 0.0f;
            while (true) {
                auto now = std::chrono::steady_clock::now();
                float dt = std::clamp(std::chrono::duration<float>(now - prev).count(), 0.0f, 0.1f);
                prev = now;
                simSec += dt;
                slides.update(dt);
                renderer.beginFrame();
                slides.render(renderer, textRenderer, assets);
                renderer.endFrame(true);
                SDL_GL_SwapWindow(window);
                totalFrames++;
                if (!savedMidTrans && simSec >= 0.30f && (slideFn == "localForecast" || slideFn == "localDoppler")) {
                    std::string midPath = screenshotDir + "/" +
                        (slideFn == "localForecast" ? "_transition_3d.png" : "_transition_zoom.png");
                    renderer.saveScreenshotPng(midPath);
                    std::fprintf(stderr, "[Screenshot] Saved %s\n", midPath.c_str());
                    savedMidTrans = true;
                    prev = std::chrono::steady_clock::now();
                }
                if (!savedAnimT1 && simSec >= 1.00f && slideFn == "localForecast") {
                    std::string t1Path = screenshotDir + "/localForecast_t1.png";
                    renderer.saveScreenshotPng(t1Path);
                    std::fprintf(stderr, "[Screenshot] Saved %s\n", t1Path.c_str());
                    savedAnimT1 = true;
                    prev = std::chrono::steady_clock::now();
                }
                if (simSec >= waitSec) break;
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
        double accumRenderMs = 0.0;
        double maxRenderMs = 0.0;
        bool alertToggle = false;
        const float fixedCfrDt = 1.0f / static_cast<float>(targetFps);

        // Async 4-slot CFR-paced pipe writer ring (decouples stdout write & render variance from output cadence)
        struct PipeQueue {
            std::mutex mu;
            std::condition_variable cvFree;
            std::condition_variable cvReady;
            std::deque<std::vector<uint8_t>> freeBufs;
            std::deque<std::vector<uint8_t>> readyBufs;
            bool stop = false;
        };
        PipeQueue pipeQ;
        std::thread pipeWriter;
        if (pipeRaw) {
            const size_t frameBytes = pipeRawUyvy
                ? static_cast<size_t>(std::max(1, drawableW / 2)) * static_cast<size_t>(drawableH) * 4
                : static_cast<size_t>(drawableW) * static_cast<size_t>(drawableH) * 4;
            for (int i = 0; i < 4; ++i) {
                pipeQ.freeBufs.emplace_back(frameBytes);
            }
            pipeWriter = std::thread([&]() {
                bool emitAnchored = false;
                Clock::time_point emitOrigin{};
                uint64_t emittedFrames = 0;
                while (true) {
                    std::vector<uint8_t> buf;
                    {
                        std::unique_lock<std::mutex> lk(pipeQ.mu);
                        pipeQ.cvReady.wait(lk, [&]() { return !pipeQ.readyBufs.empty() || pipeQ.stop; });
                        if (pipeQ.readyBufs.empty() && pipeQ.stop) break;
                        buf = std::move(pipeQ.readyBufs.front());
                        pipeQ.readyBufs.pop_front();
                    }
                    if (!emitAnchored) {
                        emitOrigin = Clock::now();
                        emitAnchored = true;
                        emittedFrames = 0;
                    } else {
                        auto targetEmit = emitOrigin + std::chrono::nanoseconds(
                            (emittedFrames * 1000000000ULL) / static_cast<uint64_t>(targetFps));
                        auto now = Clock::now();
                        if (now < targetEmit) {
                            std::this_thread::sleep_until(targetEmit);
                        } else if (now - targetEmit > std::chrono::milliseconds(150)) {
                            emitOrigin = now;
                            emittedFrames = 0;
                        }
                    }
                    const uint8_t* ptr = buf.data();
                    size_t remaining = buf.size();
                    while (remaining > 0 && !gQuitRequested) {
                        ssize_t n = ::write(STDOUT_FILENO, ptr, remaining);
                        if (n > 0) {
                            ptr += n;
                            remaining -= static_cast<size_t>(n);
                        } else if (n < 0 && (errno == EINTR)) {
                            continue;
                        } else {
                            gQuitRequested = 1;
                            break;
                        }
                    }
                    emittedFrames++;
                    {
                        std::lock_guard<std::mutex> lk(pipeQ.mu);
                        pipeQ.freeBufs.push_back(std::move(buf));
                    }
                    pipeQ.cvFree.notify_one();
                }
            });
        }

        while (!gQuitRequested) {
            auto frameStart = Clock::now();
            float wallDt = std::chrono::duration<float>(frameStart - lastFrame).count();
            lastFrame = frameStart;
            // Deterministic fixed-step CFR dt when piping rawvideo eliminates ticker/transition jitter!
            float simDt = pipeRaw ? fixedCfrDt : wallDt;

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

            slides.update(simDt);

            renderer.beginFrame();
            slides.render(renderer, textRenderer, assets);
            renderer.endFrame(!pipeRaw, pipeRaw);

            if (pipeRaw) {
                std::vector<uint8_t> outBuf;
                {
                    std::unique_lock<std::mutex> lk(pipeQ.mu);
                    pipeQ.cvFree.wait(lk, [&]() { return !pipeQ.freeBufs.empty() || gQuitRequested; });
                    if (!pipeQ.freeBufs.empty()) {
                        outBuf = std::move(pipeQ.freeBufs.front());
                        pipeQ.freeBufs.pop_front();
                    }
                }
                if (!outBuf.empty()) {
                    int rw = 0, rh = 0;
                    bool got = pipeRawUyvy
                        ? renderer.readbackUYVYAsync(outBuf, rw, rh)
                        : renderer.readbackRGBAAsync(outBuf, rw, rh);
                    if (got) {
                        {
                            std::lock_guard<std::mutex> lk(pipeQ.mu);
                            pipeQ.readyBufs.push_back(std::move(outBuf));
                        }
                        pipeQ.cvReady.notify_one();
                    } else {
                        // Warmup frames 0-1: return buffer immediately
                        std::lock_guard<std::mutex> lk(pipeQ.mu);
                        pipeQ.freeBufs.push_back(std::move(outBuf));
                    }
                }
            } else {
                SDL_GL_SwapWindow(window);
            }

            auto afterRender = Clock::now();
            double renderMs = std::chrono::duration<double, std::milli>(afterRender - frameStart).count();
            accumRenderMs += renderMs;
            if (renderMs > maxRenderMs) maxRenderMs = renderMs;
            fpsFrames++;
            if (std::chrono::duration<double>(afterRender - fpsTimer).count() >= 5.0) {
                double elapsed = std::chrono::duration<double>(afterRender - fpsTimer).count();
                double fps = fpsFrames / elapsed;
                double avgMs = accumRenderMs / std::max(1, fpsFrames);
                std::fprintf(stderr, "[IntelliSTAR-GL] %.1f FPS (avg %.2f ms, max %.2f ms) | Backend: %s | Slide: %s\n",
                             fps, avgMs, maxRenderMs, backend.c_str(), slides.currentSlideName().c_str());
                fpsFrames = 0;
                accumRenderMs = 0.0;
                maxRenderMs = 0.0;
                fpsTimer = afterRender;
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

        if (pipeWriter.joinable()) {
            {
                std::lock_guard<std::mutex> lk(pipeQ.mu);
                pipeQ.stop = true;
            }
            pipeQ.cvReady.notify_all();
            pipeQ.cvFree.notify_all();
            pipeWriter.join();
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

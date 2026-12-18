#pragma once
// Complete IntelliSTAR Broadcast Slide Engine + Lower Display Line (LDL) + Standby Screens
// 1620x1080 logical geometry, 2027 Horizon, 2026 Sapphire Glass and Classic 2007-2010.

#include "assets.hpp"
#include "audio_engine.hpp"
#include "config.hpp"
#include "gl_renderer.hpp"
#include "radar_engine.hpp"
#include "text_renderer.hpp"
#include "weather_service.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

enum class BroadcastMode {
    BootColorBars,   // SMPTE colorbar + 1000 Hz test tone (IPTV standby / startup)
    Running,         // Active forecast slides + LDL
    OfflineStandby   // Full-screen black offline reconnect card
};

class SlideEngine {
public:
    SlideEngine(AppConfig& cfg, WeatherService& weather, RadarEngine& radar, AudioEngine& audio);

    void init(bool startInStandbyColorBars);
    void update(float dtSec);
    void render(GLRenderer& r, TextRenderer& tr, AssetManager& assets);

    // Control actions (from keyboard or remote /api/* commands)
    void startForecast();
    void stopForecast();
    void setOfflineStandby(bool offline);
    void nextSlide();
    void prevSlide();
    void jumpToSlideFunction(const std::string& fnName);
    void showCustomMessage(const std::string& text);
    void clearCustomMessage();
    void notifyAlertsChanged();

    std::string currentSlideName() const;
    BroadcastMode mode() const;

private:
    struct ActiveSlide {
        std::string fn;
        int pageIdx = 0;
        int totalPages = 1;
        float elapsedSec = 0.0f;
        float durationSec = 8.0f;
    };

    void rebuildPlaylist(const WeatherSnapshot& snap, bool preserveIndex = false);
    void handleAlertsChangedLocked(const WeatherSnapshot& snap);
    void enterSlide(size_t playlistIdx, int pageIdx = 0);
    void advanceSlideOrPage();

    // Slide renderers (all in 1620x1080 logical space)
    void renderBackground(GLRenderer& r, AssetManager& assets, bool bulletinBg, int weatherMood = 1);
    void renderAmbientParticles(GLRenderer& r, int weatherMood, float alpha);
    void renderHeader(GLRenderer& r, TextRenderer& tr, const std::string& title, float alpha);
    void renderBox(GLRenderer& r, AssetManager& assets, const std::string& boxPng,
                   float x, float y, float w, float h, float alpha, bool severe = false);
    int resolveWeatherMood(const WeatherSnapshot& snap, bool bulletinBg) const;

    void renderCurrentConditions(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderNearbyCities(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderCityGrid6(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                         const std::string& header, const std::vector<CityObsSummary>& list, float alpha);
    void renderLocalForecast(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderWeekAhead(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                         const std::string& cityName, const std::vector<WeekDayItem>& days, float alpha);
    void renderDaypartForecast(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderAirQuality(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderAlmanac(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderOutdoorActivity(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderStaticMap(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, bool isForecast, float alpha);
    void renderRadarHudSlide(GLRenderer& r, TextRenderer& tr, AssetManager& assets, RadarLayerType layer, float alpha);
    void renderBulletin(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderBulletinMap(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap, float alpha);
    void renderEnvironmentCanada(GLRenderer& r, TextRenderer& tr, AssetManager& assets, float alpha);

    // Lower Display Line (LDL) + Standby screens
    void renderLDL(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap);
    void renderSapphireLDLBackdrop(GLRenderer& r) const;
    void renderBlueLDL(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap);
    void renderAlertCrawlLDL(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap);
    void renderColorBars(GLRenderer& r, TextRenderer& tr);
    void renderOfflineStandby(GLRenderer& r, TextRenderer& tr);

    // Helper: parse indexed radar slide ("localDoppler5" -> idx=4)
    static bool parseIndexedSlide(const std::string& fn, const std::string& prefix, int& outIdx);
    static bool isMapSlideFn(const std::string& fn);
    TransitionType chooseTransition(const std::string& fromFn, const std::string& toFn, bool sameSlidePage);

    AppConfig& cfg_;
    WeatherService& weather_;
    RadarEngine& radar_;
    AudioEngine& audio_;

    BroadcastMode mode_ = BroadcastMode::Running;
    BroadcastMode modeBeforeOffline_ = BroadcastMode::Running;
    float totalTimeSec_ = 0.0f;
    float lastDtSec_ = 1.0f / 60.0f;
    float bootElapsedSec_ = 0.0f;
    bool autoStartAfterBoot_ = true;

    // Horizon 2027 dual-FBO 2D/3D transition state
    bool hasRenderedSlideFrame_ = false;
    bool pendingTransitionSwap_ = false;
    bool transActive_ = false;
    float transElapsedSec_ = 0.0f;
    float transDurationSec_ = 0.68f;
    TransitionType transType_ = TransitionType::PerspectiveSwing3D;
    bool transSevere_ = false;
    int transCycleIdx_ = 0;
    std::string prevSlideFn_;

    struct StudioMote {
        float x = 0, y = 0;
        float vx = 0, vy = 0;
        float radius = 2.0f;
        float phase = 0.0f;
        float alpha = 0.15f;
    };
    std::vector<StudioMote> studioMotes_;
    void initStudioMotes();

    std::vector<SlideOrderItem> playlist_;
    size_t playlistIdx_ = 0;
    ActiveSlide curSlide_;

    // LDL state
    float ldlCityTimerSec_ = 0.0f;
    size_t ldlCityIdx_ = 0;
    bool ldlShowingAd_ = false;
    std::string ldlCrawlText_;
    float ldlCrawlX_ = 1620.0f;
    bool customMsgActive_ = false;
    std::string customMsgText_;
    float customMsgX_ = 1620.0f;

    // Circulation scrolling ticker state (top-left bar above LDL)
    std::string circTickerText_;
    int64_t circCacheEpochMs_ = -1;
    size_t circCacheCount_ = 0;
    bool circCacheReady_ = false;
    bool circCacheOk_ = false;
    float circTickerWidth_ = 0.0f;
    float circLoopWidth_ = 0.0f;
    float circScrollX_ = 16.0f;

    // Alert crawl state
    size_t alertCrawlIdx_ = 0;
    float alertCrawlX_ = 1620.0f;
    bool alertCrawlTonePlayed_ = false;
    std::atomic<bool> alertsDirty_{false};
    std::unordered_set<std::string> lastAlertKeys_;
    std::string alertCrawlCacheKey_;
    std::string alertCrawlHeader_;
    int alertCrawlHeaderSz_ = 34;
    std::string alertCrawlMsg_;
    float alertCrawlWidth_ = 0.0f;

    mutable std::mutex cmdMu_;
};

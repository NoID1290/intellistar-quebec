#include "slide_engine.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace {

float easeOutCubic(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

float smoothFade(float elapsed, float duration, float inSec = 0.30f, float outSec = 0.28f) {
    float a = 1.0f;
    if (elapsed < inSec) a = easeOutCubic(elapsed / inSec);
    if (elapsed > duration - outSec) a = std::min(a, easeOutCubic((duration - elapsed) / outSec));
    return a;
}

// Subtle staggered micro-entrance offset (glides 10px into exact resting layout position in 0.38s)
float entranceOffsetY(float elapsed, float delaySec = 0.0f, float distPx = 10.0f, float durSec = 0.36f) {
    float p = easeOutCubic((elapsed - delaySec) / durSec);
    return (1.0f - p) * distPx;
}

float entranceAlpha(float elapsed, float delaySec = 0.0f, float durSec = 0.30f) {
    return easeOutCubic((elapsed - delaySec) / durSec);
}

std::string formatLocalHHMM(int64_t epochSec) {
    if (epochSec <= 0) return "";
    time_t t = static_cast<time_t>(epochSec);
    struct tm loc{};
    localtime_r(&t, &loc);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", loc.tm_hour, loc.tm_min);
    return std::string(buf);
}

std::string formatClock12h(std::string& outAmPm) {
    time_t now = std::time(nullptr);
    struct tm loc{};
    localtime_r(&now, &loc);
    int h = loc.tm_hour % 12;
    if (h == 0) h = 12;
    outAmPm = (loc.tm_hour >= 12) ? "PM" : "AM";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d:%02d", h, loc.tm_min);
    return std::string(buf);
}

std::string formatIsoClock() {
    time_t now = std::time(nullptr);
    struct tm loc{};
    localtime_r(&now, &loc);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  loc.tm_year + 1900, loc.tm_mon + 1, loc.tm_mday,
                  loc.tm_hour, loc.tm_min, loc.tm_sec);
    return std::string(buf);
}

} // namespace

SlideEngine::SlideEngine(AppConfig& cfg, WeatherService& weather, RadarEngine& radar, AudioEngine& audio)
    : cfg_(cfg), weather_(weather), radar_(radar), audio_(audio) {
    initStudioMotes();
}

void SlideEngine::initStudioMotes() {
    studioMotes_.resize(28);
    for (size_t i = 0; i < studioMotes_.size(); ++i) {
        auto& m = studioMotes_[i];
        m.x = static_cast<float>((i * 197 + 73) % GLRenderer::LOGICAL_W);
        m.y = static_cast<float>((i * 131 + 41) % 940);
        m.vx = 6.0f + static_cast<float>(i % 7) * 2.2f;
        m.vy = -4.0f - static_cast<float>(i % 5) * 1.8f;
        m.radius = (i % 5 == 0) ? (14.0f + static_cast<float>(i % 4) * 5.0f)
                                : (2.2f + static_cast<float>(i % 4) * 1.4f);
        m.phase = static_cast<float>(i) * 0.73f;
        m.alpha = (i % 5 == 0) ? 0.055f : 0.14f;
    }
}

int SlideEngine::resolveWeatherMood(const WeatherSnapshot& snap, bool bulletinBg) const {
    if (bulletinBg) return 4;
    std::string cond = TextRenderer::toLowerFr(snap.current.condition);
    int code = snap.current.iconCode;
    if (cond.find("neige") != std::string::npos || cond.find("poudrerie") != std::string::npos ||
        cond.find("verglas") != std::string::npos || cond.find("grésil") != std::string::npos ||
        cond.find("snow") != std::string::npos ||
        (code >= 500 && code <= 1800 && code != 1100 && code != 1200) ||
        (code >= 4100 && code <= 4300)) {
        return 3; // Snow / Winter frost
    }
    if (cond.find("pluie") != std::string::npos || cond.find("averse") != std::string::npos ||
        cond.find("orage") != std::string::npos || cond.find("bruine") != std::string::npos ||
        cond.find("rain") != std::string::npos || code == 1100 || code == 1200 || code == 400 || code == 4000) {
        return 2; // Rain / Storm
    }
    if (cond.find("soleil") != std::string::npos || cond.find("dégagé") != std::string::npos ||
        cond.find("clair") != std::string::npos || cond.find("sunny") != std::string::npos ||
        cond.find("clear") != std::string::npos || code == 3200 || code == 3400) {
        return 0; // Clear / Sunny
    }
    return 1; // Default 2026 Sapphire
}

bool SlideEngine::parseIndexedSlide(const std::string& fn, const std::string& prefix, int& outIdx) {
    if (fn.rfind(prefix, 0) != 0) return false;
    std::string rest = fn.substr(prefix.size());
    if (rest.empty()) { outIdx = 0; return true; }
    for (char c : rest) if (c < '0' || c > '9') return false;
    int num = std::atoi(rest.c_str());
    outIdx = std::max(0, num - 1);
    return true;
}

bool SlideEngine::isMapSlideFn(const std::string& fn) {
    int dummy = 0;
    return fn == "radarDoppler" || fn == "dopplerRadar" || fn == "canadaDoppler" ||
           fn == "canadaSatellite" || fn == "cloudCover" ||
           fn == "canadaVents" || fn == "canadaWindMap" ||
           fn == "canadaNeigeAuSol" || fn == "snowCover" ||
           fn == "mapCurrent" || fn == "mapForecast" ||
           fn == "bulletinMap" || fn == "alertMap" ||
           parseIndexedSlide(fn, "localDoppler", dummy) ||
           parseIndexedSlide(fn, "couvertureNuageuse", dummy) ||
           parseIndexedSlide(fn, "satellite", dummy) ||
           parseIndexedSlide(fn, "carteVents", dummy) ||
           parseIndexedSlide(fn, "windMap", dummy) ||
           parseIndexedSlide(fn, "neigeAuSol", dummy);
}

TransitionType SlideEngine::chooseTransition(const std::string& fromFn, const std::string& toFn, bool sameSlidePage) {
    if (toFn == "bulletin" || toFn == "bulletinMap" || toFn == "alertMap") {
        return TransitionType::AlertCrimsonSweep;
    }
    if (isMapSlideFn(fromFn) || isMapSlideFn(toFn)) {
        return TransitionType::DepthZoom3D;
    }
    if (sameSlidePage) {
        return TransitionType::HorizonLightWipe2D;
    }
    if (toFn == "airQuality" || toFn == "almanac" || toFn == "outdoorActivity" || toFn == "environmentCanada") {
        return ((transCycleIdx_++ & 1) == 0) ? TransitionType::GlassIris2D : TransitionType::PerspectiveSwing3D;
    }
    return ((transCycleIdx_++ & 1) == 0) ? TransitionType::CubeTurn3D : TransitionType::PerspectiveSwing3D;
}

void SlideEngine::init(bool startInStandbyColorBars) {
    auto snap = weather_.snapshotPtr();
    rebuildPlaylist(*snap, false);
    for (const auto& a : snap->activeAlerts) lastAlertKeys_.insert(a.key);
    if (startInStandbyColorBars) {
        mode_ = BroadcastMode::BootColorBars;
        autoStartAfterBoot_ = false;
        audio_.startTestTone();
    } else {
        mode_ = BroadcastMode::BootColorBars;
        autoStartAfterBoot_ = true;
        bootElapsedSec_ = 0.0f;
    }
}

void SlideEngine::rebuildPlaylist(const WeatherSnapshot& snap, bool preserveIndex) {
    std::string prevFn = preserveIndex ? curSlide_.fn : "";
    playlist_.clear();

    // If alerts are active and bulletin enabled, prepend bulletin + bulletinMap
    if (cfg_.slides.bulletin && !snap.activeAlerts.empty()) {
        playlist_.push_back({"bulletin", static_cast<int>(snap.activeAlerts.size()), 20000});
        playlist_.push_back({"bulletinMap", static_cast<int>(snap.activeAlerts.size()), 8000});
    }

    bool hasQuebecWeekAhead = false;
    for (const auto& item : cfg_.slides.order) {
        if (item.function == "quebecWeekAhead") hasQuebecWeekAhead = true;
    }

    for (const auto& item : cfg_.slides.order) {
        if (item.function == "weekAhead" && hasQuebecWeekAhead) continue;
        playlist_.push_back(item);
    }

    if (cfg_.slides.endAttribution) {
        playlist_.push_back({"environmentCanada", 1, cfg_.slides.attributionDelayMs});
    }

    if (playlist_.empty()) {
        playlist_.push_back({"currentConditions", 1, 8000});
    }

    if (preserveIndex && !prevFn.empty()) {
        for (size_t i = 0; i < playlist_.size(); ++i) {
            if (playlist_[i].function == prevFn) {
                playlistIdx_ = i;
                return;
            }
        }
        if (playlistIdx_ >= playlist_.size()) {
            playlistIdx_ = 0;
        }
    }
}

void SlideEngine::startForecast() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    audio_.stopTestTone();
    mode_ = BroadcastMode::Running;
    auto snap = weather_.snapshotPtr();
    rebuildPlaylist(*snap, false);
    audio_.startMusic();
    enterSlide(0, 0);
}

void SlideEngine::stopForecast() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    audio_.stopAll();
    radar_.deactivate();
    mode_ = BroadcastMode::BootColorBars;
    autoStartAfterBoot_ = false;
    hasRenderedSlideFrame_ = false;
    pendingTransitionSwap_ = false;
    transActive_ = false;
    audio_.startTestTone();
}

void SlideEngine::setOfflineStandby(bool offline) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    if (offline && mode_ != BroadcastMode::OfflineStandby) {
        modeBeforeOffline_ = mode_;
        mode_ = BroadcastMode::OfflineStandby;
        hasRenderedSlideFrame_ = false;
        pendingTransitionSwap_ = false;
        transActive_ = false;
        audio_.stopAll();
        radar_.deactivate();
    } else if (!offline && mode_ == BroadcastMode::OfflineStandby) {
        mode_ = modeBeforeOffline_;
        if (mode_ == BroadcastMode::Running) {
            audio_.startMusic();
            enterSlide(playlistIdx_, 0);
        } else if (mode_ == BroadcastMode::BootColorBars) {
            audio_.startTestTone();
        }
    }
}

void SlideEngine::nextSlide() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    if (mode_ != BroadcastMode::Running) {
        mode_ = BroadcastMode::Running;
        audio_.stopTestTone();
        audio_.startMusic();
    }
    size_t next = (playlistIdx_ + 1) % std::max<size_t>(1, playlist_.size());
    enterSlide(next, 0);
}

void SlideEngine::prevSlide() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    if (playlist_.empty()) return;
    size_t prev = (playlistIdx_ == 0) ? (playlist_.size() - 1) : (playlistIdx_ - 1);
    enterSlide(prev, 0);
}

void SlideEngine::jumpToSlideFunction(const std::string& fnName) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    if (mode_ != BroadcastMode::Running) {
        mode_ = BroadcastMode::Running;
        audio_.stopTestTone();
    }
    for (size_t i = 0; i < playlist_.size(); ++i) {
        if (playlist_[i].function == fnName) {
            enterSlide(i, 0);
            return;
        }
    }
    // Ad-hoc jump even if not in playlist
    playlist_.insert(playlist_.begin(), {fnName, 1, 8000});
    enterSlide(0, 0);
}

void SlideEngine::showCustomMessage(const std::string& text) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    if (text.empty()) return;
    customMsgActive_ = true;
    customMsgText_ = text;
    customMsgX_ = GLRenderer::LOGICAL_W + 40.0f;
}

void SlideEngine::clearCustomMessage() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    customMsgActive_ = false;
    customMsgText_.clear();
}

void SlideEngine::notifyAlertsChanged() {
    // Lock-free signal handled cleanly on the main thread inside update()
    alertsDirty_.store(true, std::memory_order_release);
}

void SlideEngine::handleAlertsChangedLocked(const WeatherSnapshot& snap) {
    alertCrawlCacheKey_.clear();
    rebuildPlaylist(snap, true);

    if (snap.activeAlerts.empty()) {
        alertCrawlIdx_ = 0;
        alertCrawlX_ = GLRenderer::LOGICAL_W + 40.0f;
        alertCrawlTonePlayed_ = false;
        lastAlertKeys_.clear();
        if (mode_ == BroadcastMode::Running &&
            (curSlide_.fn == "bulletin" || curSlide_.fn == "bulletinMap")) {
            // Exit cleared bulletin immediately so the feed never stalls on an empty bulletin slide
            audio_.stopVoice();
            enterSlide(0, 0);
        }
        return;
    }

    bool wasEmpty = lastAlertKeys_.empty();
    bool hasTestAlert = false;
    bool hasNewAlert = false;
    std::unordered_set<std::string> nextKeys;
    for (const auto& a : snap.activeAlerts) {
        nextKeys.insert(a.key);
        if (a.isTest) hasTestAlert = true;
        if (lastAlertKeys_.find(a.key) == lastAlertKeys_.end()) hasNewAlert = true;
    }
    lastAlertKeys_ = std::move(nextKeys);

    if (wasEmpty || hasTestAlert || alertCrawlIdx_ >= snap.activeAlerts.size()) {
        alertCrawlIdx_ = 0;
        alertCrawlX_ = GLRenderer::LOGICAL_W + 40.0f;
        alertCrawlTonePlayed_ = false;
    } else if (hasNewAlert) {
        alertCrawlTonePlayed_ = false;
    }

    if (mode_ == BroadcastMode::Running) {
        if (curSlide_.fn == "bulletin" || curSlide_.fn == "bulletinMap") {
            curSlide_.totalPages = std::max(1, static_cast<int>(snap.activeAlerts.size()));
            if (curSlide_.pageIdx >= curSlide_.totalPages) {
                enterSlide(playlistIdx_, 0);
            }
        } else if (hasTestAlert && cfg_.slides.bulletin) {
            // Manual alert test trigger jumps directly to bulletin
            enterSlide(0, 0);
        }
    }
}

std::string SlideEngine::currentSlideName() const {
    std::lock_guard<std::mutex> lk(cmdMu_);
    return curSlide_.fn;
}

BroadcastMode SlideEngine::mode() const {
    std::lock_guard<std::mutex> lk(cmdMu_);
    return mode_;
}

void SlideEngine::enterSlide(size_t idx, int pageIdx) {
    if (playlist_.empty()) return;
    playlistIdx_ = idx % playlist_.size();
    const auto& item = playlist_[playlistIdx_];
    auto snapPtr = weather_.snapshotPtr();
    const auto& snap = *snapPtr;

    if (cfg_.appearance.is2027() && hasRenderedSlideFrame_ && mode_ == BroadcastMode::Running) {
        prevSlideFn_ = curSlide_.fn;
        bool sameSlidePage = (prevSlideFn_ == item.function && pageIdx != curSlide_.pageIdx);
        transType_ = chooseTransition(prevSlideFn_, item.function, sameSlidePage);
        transSevere_ = (item.function == "bulletin" || item.function == "bulletinMap" || item.function == "alertMap");
        transDurationSec_ = (transType_ == TransitionType::HorizonLightWipe2D) ? 0.56f
                          : (transType_ == TransitionType::DepthZoom3D) ? 0.56f
                          : 0.68f;
        pendingTransitionSwap_ = true;
    }

    curSlide_.fn = item.function;
    curSlide_.pageIdx = pageIdx;
    curSlide_.elapsedSec = 0.0f;
    curSlide_.durationSec = std::max(2.0f, item.slideDelayMs / 1000.0f);
    curSlide_.totalPages = std::max(1, item.slides);

    radar_.deactivate();
    const std::string& fn = curSlide_.fn;
    int rIdx = 0;

    if (fn == "currentConditions") {
        curSlide_.totalPages = 1;
        if (snap.current.hasTemp) {
            audio_.playCC(snap.current.temp, weather_.resolveConditionNarration(snap.current.iconCode));
        }
    } else if (fn == "nearbyCities" || fn == "eightCities") {
        curSlide_.totalPages = std::max(1, static_cast<int>((snap.eightCities.size() + 3) / 4));
    } else if (fn == "regionalForecast") {
        int maxP = std::max(1, static_cast<int>((snap.regionalForecasts.size() + 5) / 6));
        curSlide_.totalPages = std::min(item.slides, maxP);
    } else if (fn == "canadaForecast") {
        int maxP = std::max(1, static_cast<int>((snap.canadaCities.size() + 5) / 6));
        curSlide_.totalPages = std::min(item.slides, maxP);
    } else if (fn == "quebecCities" || fn == "quebecForecast") {
        int maxP = std::max(1, static_cast<int>((snap.quebecCities.size() + 5) / 6));
        curSlide_.totalPages = std::min(item.slides, maxP);
    } else if (fn == "resortForecast") {
        int maxP = std::max(1, static_cast<int>((snap.resortCities.size() + 5) / 6));
        curSlide_.totalPages = std::min(item.slides, maxP);
    } else if (fn == "localForecast" || fn == "dayDesc") {
        int avail = std::max(1, static_cast<int>(snap.localForecast.size()));
        curSlide_.totalPages = std::min(item.slides, avail);
        if (pageIdx < static_cast<int>(snap.localForecast.size())) {
            audio_.playLF(snap.localForecast[pageIdx], item.slideDelayMs);
        }
    } else if (fn == "weekAhead") {
        curSlide_.totalPages = 1;
        audio_.playEF();
    } else if (fn == "quebecWeekAhead") {
        int avail = std::max(1, static_cast<int>(snap.quebecWeekAhead.size()));
        curSlide_.totalPages = std::min(item.slides, avail);
        if (pageIdx == 0) audio_.playEF();
    } else if (fn == "mapCurrent") {
        int per = std::clamp(cfg_.mapCities.citiesPerSlide, 1, 10);
        curSlide_.totalPages = std::max(1, static_cast<int>((snap.mapCities.size() + per - 1) / per));
    } else if (fn == "mapForecast") {
        curSlide_.totalPages = std::max(1, std::min(item.slides, 2));
    } else if (fn == "radarDoppler" || fn == "dopplerRadar") {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getRegionalRegion(), RadarLayerType::Radar);
        audio_.playRadar();
    } else if (fn == "canadaDoppler") {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getLocalRegion(9), RadarLayerType::Radar);
    } else if (parseIndexedSlide(fn, "localDoppler", rIdx)) {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getLocalRegion(rIdx), RadarLayerType::Radar);
        if (rIdx == 0) audio_.playRadar();
    } else if (fn == "canadaSatellite") {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getLocalRegion(9), RadarLayerType::Satellite);
    } else if (parseIndexedSlide(fn, "couvertureNuageuse", rIdx) || parseIndexedSlide(fn, "satellite", rIdx) || fn == "cloudCover") {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getLocalRegion(rIdx), RadarLayerType::Satellite);
    } else if (fn == "canadaVents" || fn == "canadaWindMap") {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getLocalRegion(9), RadarLayerType::Wind);
    } else if (parseIndexedSlide(fn, "carteVents", rIdx) || parseIndexedSlide(fn, "windMap", rIdx)) {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getLocalRegion(rIdx), RadarLayerType::Wind);
    } else if (fn == "canadaNeigeAuSol") {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getLocalRegion(9), RadarLayerType::Snow);
    } else if (parseIndexedSlide(fn, "neigeAuSol", rIdx) || fn == "snowCover") {
        curSlide_.totalPages = 1;
        radar_.activate(radar_.getLocalRegion(rIdx), RadarLayerType::Snow);
    } else if (fn == "bulletin") {
        curSlide_.totalPages = std::max(1, static_cast<int>(snap.activeAlerts.size()));
        if (pageIdx < static_cast<int>(snap.activeAlerts.size())) {
            const auto& al = snap.activeAlerts[pageIdx];
            // Dynamic word-count duration (20s..30s), extended by TTS if longer
            size_t words = 1;
            for (char c : al.description) if (c == ' ') words++;
            float baseSec = std::clamp(words / 2.5f + 6.0f, 12.0f, 28.0f);
            curSlide_.durationSec = baseSec;
            audio_.playBulletinTTS(al, weather_.resolveAlertNarration(al.name), pageIdx == 0,
                [this](int totalMs) {
                    std::lock_guard<std::mutex> lk(cmdMu_);
                    if (curSlide_.fn == "bulletin") {
                        curSlide_.durationSec = std::max(curSlide_.durationSec, (totalMs + 2000) / 1000.0f);
                    }
                });
        }
    } else if (fn == "bulletinMap" || fn == "alertMap") {
        curSlide_.totalPages = std::max(1, static_cast<int>(snap.activeAlerts.size()));
        if (pageIdx < static_cast<int>(snap.activeAlerts.size())) {
            radar_.activate(radar_.getAlertRegion(snap.activeAlerts[pageIdx]),
                            RadarLayerType::AlertMap, &snap.activeAlerts);
        }
    } else if (fn == "environmentCanada") {
        curSlide_.totalPages = 1;
        weather_.triggerImmediateFetch();
    }

    // Pre-fetch next slide's HD basemap & radar/satellite/snow frames so transitions are instant
    if (playlist_.size() > 1) {
        const std::string& nextFn = playlist_[(playlistIdx_ + 1) % playlist_.size()].function;
        int nextIdx = 0;
        if (nextFn == "radarDoppler" || nextFn == "dopplerRadar") {
            radar_.prefetch(radar_.getRegionalRegion(), RadarLayerType::Radar);
        } else if (nextFn == "canadaDoppler") {
            radar_.prefetch(radar_.getLocalRegion(9), RadarLayerType::Radar);
        } else if (parseIndexedSlide(nextFn, "localDoppler", nextIdx)) {
            radar_.prefetch(radar_.getLocalRegion(nextIdx), RadarLayerType::Radar);
        } else if (nextFn == "canadaSatellite") {
            radar_.prefetch(radar_.getLocalRegion(9), RadarLayerType::Satellite);
        } else if (parseIndexedSlide(nextFn, "couvertureNuageuse", nextIdx) ||
                   parseIndexedSlide(nextFn, "satellite", nextIdx) || nextFn == "cloudCover") {
            radar_.prefetch(radar_.getLocalRegion(nextIdx), RadarLayerType::Satellite);
        } else if (nextFn == "canadaVents" || nextFn == "canadaWindMap") {
            radar_.prefetch(radar_.getLocalRegion(9), RadarLayerType::Wind);
        } else if (parseIndexedSlide(nextFn, "carteVents", nextIdx) || parseIndexedSlide(nextFn, "windMap", nextIdx)) {
            radar_.prefetch(radar_.getLocalRegion(nextIdx), RadarLayerType::Wind);
        } else if (nextFn == "canadaNeigeAuSol") {
            radar_.prefetch(radar_.getLocalRegion(9), RadarLayerType::Snow);
        } else if (parseIndexedSlide(nextFn, "neigeAuSol", nextIdx) || nextFn == "snowCover") {
            radar_.prefetch(radar_.getLocalRegion(nextIdx), RadarLayerType::Snow);
        }
    }
}

void SlideEngine::advanceSlideOrPage() {
    if (curSlide_.pageIdx + 1 < curSlide_.totalPages) {
        enterSlide(playlistIdx_, curSlide_.pageIdx + 1);
    } else {
        size_t next = playlistIdx_ + 1;
        if (next >= playlist_.size()) {
            auto snap = weather_.snapshotPtr();
            rebuildPlaylist(*snap, false);
            next = 0;
        }
        enterSlide(next, 0);
    }
}

void SlideEngine::update(float dtSec) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    dtSec = std::clamp(dtSec, 0.0f, 0.1f);
    lastDtSec_ = dtSec;
    totalTimeSec_ += dtSec;

    // Drift subtle ambient studio motes
    for (auto& m : studioMotes_) {
        m.x += m.vx * dtSec;
        m.y += (m.vy + std::sin(totalTimeSec_ * 0.55f + m.phase) * 3.5f) * dtSec;
        if (m.x > GLRenderer::LOGICAL_W + 40.0f) m.x = -40.0f;
        if (m.y < -40.0f) m.y = 950.0f;
    }

    auto snapPtr = weather_.snapshotPtr();
    const auto& snap = *snapPtr;

    if (alertsDirty_.exchange(false, std::memory_order_acq_rel)) {
        handleAlertsChangedLocked(snap);
    } else if (mode_ == BroadcastMode::Running && snap.activeAlerts.empty() &&
               (curSlide_.fn == "bulletin" || curSlide_.fn == "bulletinMap")) {
        handleAlertsChangedLocked(snap);
    }

    if (mode_ == BroadcastMode::BootColorBars) {
        bootElapsedSec_ += dtSec;
        if (autoStartAfterBoot_) {
            float minWait = std::min(3.5f, cfg_.appearance.startupTimeMs / 1000.0f);
            if ((snap.ready && bootElapsedSec_ >= 1.2f) || bootElapsedSec_ >= std::max(minWait, 4.0f)) {
                autoStartAfterBoot_ = false;
                mode_ = BroadcastMode::Running;
                audio_.stopTestTone();
                rebuildPlaylist(snap, false);
                audio_.startMusic();
                enterSlide(0, 0);
            }
        }
        return;
    }

    if (mode_ != BroadcastMode::Running) return;

    if (transActive_) {
        transElapsedSec_ += dtSec;
        if (transElapsedSec_ >= transDurationSec_) {
            transActive_ = false;
        }
    }

    curSlide_.elapsedSec += dtSec;
    if (curSlide_.elapsedSec >= curSlide_.durationSec) {
        advanceSlideOrPage();
    }

    // Update LDL carousel timer (8.0s per city)
    ldlCityTimerSec_ += dtSec;
    if (!ldlShowingAd_ && ldlCityTimerSec_ >= 8.0f) {
        ldlCityTimerSec_ = 0.0f;
        ldlCityIdx_++;
        if (cfg_.appearance.ldlType == "both" && !cfg_.appearance.marqueeAd.empty() && (ldlCityIdx_ % 6 == 0)) {
            ldlShowingAd_ = true;
            ldlCrawlText_ = cfg_.appearance.marqueeAd[std::rand() % cfg_.appearance.marqueeAd.size()];
            ldlCrawlX_ = GLRenderer::LOGICAL_W + 40.0f;
        }
    }

    if (ldlShowingAd_) {
        ldlCrawlX_ -= 185.0f * dtSec;
    }
    if (customMsgActive_) {
        customMsgX_ -= 185.0f * dtSec;
    }

    // Circulation scrolling ticker above LDL (smooth 90 px/s continuous loop)
    if (cfg_.appearance.circulationVisible && snap.activeAlerts.empty() && circLoopWidth_ > 0.0f) {
        circScrollX_ -= 90.0f * dtSec;
        if (circScrollX_ <= -circLoopWidth_) {
            circScrollX_ += circLoopWidth_;
        }
    }

    // Alert crawl scroll speed (185 px/s matching jquery.marquee)
    if (!snap.activeAlerts.empty()) {
        if (!alertCrawlTonePlayed_) {
            alertCrawlTonePlayed_ = true;
            if (curSlide_.fn != "bulletin") {
                const auto& al = snap.activeAlerts[alertCrawlIdx_ % snap.activeAlerts.size()];
                if (weather_.isAlertSevere(al.name, al.color)) {
                    audio_.playSevere(al.name);
                }
            }
        }
        alertCrawlX_ -= 185.0f * dtSec;
    }
}

void SlideEngine::renderAmbientParticles(GLRenderer& r, int weatherMood, float alpha) {
    if (alpha <= 0.01f) return;
    Color tint = (weatherMood == 4) ? Color::hex(0xff5a5f)
               : (weatherMood == 0) ? Color::hex(0xfde68a)
               : (weatherMood == 3) ? Color::hex(0xe0f2fe)
               : Color::hex(0x38bdf8);

    for (const auto& m : studioMotes_) {
        float twinkle = 0.55f + 0.45f * std::sin(totalTimeSec_ * 1.1f + m.phase);
        float a = m.alpha * twinkle * alpha;
        if (m.radius > 8.0f) {
            r.drawRadialGlow(m.x, m.y, m.radius, m.radius, tint.withAlpha(a), tint.withAlpha(0.0f));
        } else {
            r.drawCircle(m.x, m.y, m.radius, tint.withAlpha(a));
        }
    }
}

void SlideEngine::renderBackground(GLRenderer& r, AssetManager& assets, bool bulletinBg, int weatherMood) {
    if (cfg_.appearance.is2027()) {
        int mood = bulletinBg ? 4 : weatherMood;
        r.drawHorizonBackdrop(totalTimeSec_, mood, 1.0f);
        r.drawHorizon3DScene(totalTimeSec_, mood, 1.0f);
        r.drawHorizon3DParticles(totalTimeSec_, mood, bulletinBg ? 0.72f : 0.90f, false);
        r.captureGlassBackdrop();
        return;
    }
    bool is2026 = (cfg_.appearance.graphicsPackage >= 2026);
    std::string bgPath = is2026
        ? (bulletinBg ? "images/2026/domesticBulletin.png" : "images/2026/domestic.png")
        : (bulletinBg ? "images/domesticBulletin.png" : "images/domestic.png");

    TextureHandle bg = assets.getTexture(bgPath);
    if (bg.valid()) {
        r.drawTexture(bg.tex, 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H);
    } else {
        r.drawGradientRect(0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H,
                           Color::hex(0x05142b), Color::hex(0x082246),
                           Color::hex(0x020914), Color::hex(0x041226));
    }

    // 2026 Live OpenGL Volumetric Studio Atmosphere + Drifting Bokeh Motes
    if (is2026) {
        int mood = bulletinBg ? 4 : weatherMood;
        r.drawBroadcastBackdrop(totalTimeSec_, mood, 1.0f);
        renderAmbientParticles(r, mood, bulletinBg ? 0.65f : 0.90f);

        if (!bulletinBg) {
            float pulse = 0.45f + 0.50f * (0.5f + 0.5f * std::sin(totalTimeSec_ * 0.7f));
            float scale = 1.0f + 0.06f * pulse;
            r.drawRadialGlow(GLRenderer::LOGICAL_W * 0.5f, GLRenderer::LOGICAL_H * 0.35f,
                             560.0f * scale, 420.0f * scale,
                             Color::rgba(0.0f, 0.72f, 1.0f, 0.08f * pulse),
                             Color::rgba(0.01f, 0.04f, 0.09f, 0.0f));
        }
    }
}

void SlideEngine::renderHeader(GLRenderer& r, TextRenderer& tr, const std::string& title, float alpha) {
    bool is2026 = (cfg_.appearance.graphicsPackage >= 2026);
    float glideY = entranceOffsetY(curSlide_.elapsedSec, 0.0f, 8.0f, 0.34f);

    if (cfg_.appearance.is2027()) {
        const bool bulletin = curSlide_.fn == "bulletin";
        const Color liveCol = Color::hex(bulletin ? 0xe11d48 : 0x38bdf8, alpha);
        const float dotX = 126.0f;
        const float dotY = 56.0f + glideY;
        const float ping = std::fmod(totalTimeSec_ * (bulletin ? 1.15f : 0.65f), 1.0f);
        r.drawRadialGlow(dotX, dotY, 20.0f, 20.0f, liveCol.mulAlpha(0.36f), liveCol.withAlpha(0.0f));
        r.drawCircle(dotX, dotY, 6.0f + ping * 13.0f, Color::rgba(0, 0, 0, 0), 1.6f, liveCol.mulAlpha((1.0f - ping) * 0.72f));
        r.drawCircle(dotX, dotY, 6, liveCol);

        TextStyle heading;
        heading.shadow = false;
        heading.size = 23;
        heading.letterSpacing = 2.0f;
        heading.color = Color::hex(0x38bdf8, alpha);
        tr.drawText(r, "MÉTÉO · EN DIRECT", 146, 42 + glideY, heading);

        // Subtle shimmering cyan hairline rule tucked beneath eyebrow label
        float shimmer = 0.45f + 0.55f * (0.5f + 0.5f * std::sin(totalTimeSec_ * 2.1f));
        r.drawGradientRect(146.0f, 69.0f + glideY, 210.0f, 1.5f,
                           liveCol.mulAlpha(0.65f * shimmer), liveCol.withAlpha(0.0f),
                           liveCol.mulAlpha(0.65f * shimmer), liveCol.withAlpha(0.0f));

        heading.font = FontId::InterstateBlack;
        heading.color = Color::hex(0xf8fafc, alpha);
        heading.letterSpacing = 0;
        std::string upper = TextRenderer::toUpperFr(title);
        heading.size = tr.fitFontSize(upper, heading.font, 60, 34, bulletin ? 700 : 1390);
        tr.drawText(r, upper, 115, 78 + glideY, heading);
        return;
    }
    if (is2026) {
        // Subtle glowing accent bar to the left of the broadcast header
        float pulse = 0.70f + 0.30f * std::sin(totalTimeSec_ * 2.0f);
        r.drawRoundedRect(122.0f, 86.0f + glideY, 6.0f, 54.0f, 3.0f,
                          Color::hex(0x38bdf8, 0.95f * alpha * pulse),
                          Color::hex(0x0284c7, 0.75f * alpha));
        r.drawRadialGlow(125.0f, 113.0f + glideY, 22.0f, 34.0f,
                         Color::rgba(0.0f, 0.85f, 1.0f, 0.22f * alpha * pulse),
                         Color::rgba(0.0f, 0.85f, 1.0f, 0.0f));
    }

    TextStyle st;
    st.font = FontId::InterstateBold;
    st.size = is2026 ? 68 : 72;
    st.color = Color::rgba(1, 1, 1, alpha);
    st.scaleX = is2026 ? 1.05f : 1.10f;
    st.letterSpacing = 1.5f;
    st.glow = is2026;
    st.glowColor = Color::rgba(0.0f, 0.76f, 1.0f, 0.44f);
    tr.drawText(r, title, 144.0f, 78.0f + glideY, st);
}

void SlideEngine::renderBox(GLRenderer& r, AssetManager& assets, const std::string& boxPng,
                            float x, float y, float w, float h, float alpha, bool severe) {
    if (cfg_.appearance.is2027()) {
        r.drawDropShadow(x, y, w, h, 20.0f, 30.0f, 12.0f, 0.36f * alpha);
        r.drawHorizonGlassPanel(x, y, w, h, 20.0f, totalTimeSec_, alpha, severe, 27.0f, 106.0f);
        return;
    }
    bool is2026 = (cfg_.appearance.graphicsPackage >= 2026);
    if (is2026) {
        // Soft multi-pixel broadcast drop shadow lifting the glass panel off the backdrop
        r.drawDropShadow(x, y, w, h, 18.0f, 26.0f, 12.0f, 0.46f * alpha);
    }
    std::string rel = is2026 ? ("images/boxes/2026/" + boxPng) : ("images/boxes/" + boxPng);
    TextureHandle th = assets.getTexture(rel);
    if (th.valid()) {
        r.drawTexture(th.tex, x, y, w, h, Color::rgba(1, 1, 1, alpha), 0, 0, 1, 1, is2026 ? 18.0f : 0.0f);
    } else {
        r.drawRoundedRect(x, y, w, h, 18.0f,
                          Color::rgba8(10, 26, 58, static_cast<int>(235 * alpha)),
                          Color::rgba8(6, 15, 33, static_cast<int>(245 * alpha)),
                          1.5f, Color::rgba(0, 0.85f, 1.0f, 0.35f * alpha));
    }
    if (is2026) {
        r.drawGlassOverlay(x, y, w, h, 18.0f, totalTimeSec_, alpha, severe);
    }
}

void SlideEngine::renderCurrentConditions(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                          const WeatherSnapshot& snap, float alpha) {
    int mood = resolveWeatherMood(snap, false);
    renderBackground(r, assets, false, mood);
    renderHeader(r, tr, "Actuellement", alpha);
    renderBox(r, assets, "current_box.png", 113.4f, 172.8f, 1397.25f, 681.75f, alpha);

    bool metric = cfg_.appearance.isMetric();
    bool is2026 = cfg_.appearance.graphicsPackage >= 2026;
    Color mainTxt = is2026 ? Color::rgba(1, 1, 1, alpha) : Color::hex(0x171717, alpha);
    Color labelCol = is2026 ? Color::hex(0x38bdf8, alpha) : Color::hex(0x304976, alpha);

    // City name
    TextStyle citySt;
    citySt.font = FontId::InterstateBlack;
    citySt.size = 58;
    citySt.color = mainTxt;
    tr.drawText(r, TextRenderer::toUpperFr(snap.current.cityName.empty() ? cfg_.mainCity.displayName : snap.current.cityName),
                142.0f, 184.0f, citySt);

    // Left pane: dual-ring breathing atmospheric aura + animated WebP icon + hero temp + condition
    float floatY = std::sin(totalTimeSec_ * 1.4f) * 6.0f;
    float auraPulse = 0.85f + 0.15f * std::sin(totalTimeSec_ * 1.8f);
    if (is2026) {
        Color auraCol = (mood == 0) ? Color::hex(0xfbbf24)
                      : (mood == 3) ? Color::hex(0x7dd3fc)
                      : Color::hex(0x00d2ff);
        r.drawRadialGlow(142.0f + 145.0f, 275.0f + 125.0f, 175.0f * auraPulse, 175.0f * auraPulse,
                         auraCol.withAlpha(0.14f * alpha), auraCol.withAlpha(0.0f));
        r.drawRadialGlow(142.0f + 145.0f, 275.0f + 125.0f, 115.0f, 115.0f,
                         Color::rgba(0.75f, 0.94f, 1.0f, 0.16f * alpha), Color::rgba(0.0f, 0.82f, 1.0f, 0.0f));
    }
    std::string iconPath = weather_.resolveIconPath(snap.current.iconCode, "current", "large");
    TextureHandle ic = assets.getAnimatedTexture(iconPath, static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
    if (ic.valid()) {
        if (cfg_.appearance.is2027()) {
            float ent = easeOutCubic(curSlide_.elapsedSec / 0.55f);
            float yaw = (1.0f - ent) * -26.0f + std::sin(totalTimeSec_ * 0.9f) * 7.0f;
            float pitch = std::cos(totalTimeSec_ * 1.1f) * 4.0f;
            float sc = 0.88f + 0.12f * ent;
            r.drawTexture3D(ic.tex, 162.0f, 275.0f + floatY, 250.0f, 250.0f,
                            yaw, pitch, sc, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, alpha));
        } else {
            r.drawTexture(ic.tex, 162.0f, 275.0f + floatY, 250.0f, 250.0f, Color::rgba(1, 1, 1, alpha));
        }
    }

    float heroGlide = entranceOffsetY(curSlide_.elapsedSec, 0.04f, 10.0f, 0.38f);
    TextStyle tempSt;
    tempSt.font = FontId::InterstateBlack;
    std::string temperature = (snap.current.hasTemp ? std::to_string(snap.current.temp) : "--") + "°";
    tempSt.size = cfg_.appearance.is2027() ? tr.fitFontSize(temperature, tempSt.font, 135, 75, 218) : 135;
    tempSt.color = mainTxt;
    tempSt.glow = is2026 && !cfg_.appearance.is2027();
    tempSt.glowColor = Color::rgba(0.15f, 0.84f, 1.0f, 0.42f * alpha);
    tr.drawText(r, temperature, 427.0f, 320.0f + heroGlide + (135 - tempSt.size) * 0.5f, tempSt);

    TextStyle condSt;
    condSt.font = FontId::InterstateBold;
    condSt.size = 46;
    condSt.color = is2026 ? Color::hex(0x7dd3fc, alpha) : mainTxt;
    tr.drawTextWrapped(r, snap.current.condition.empty() ? "Chargement..." : snap.current.condition,
                       152.0f, 545.0f + heroGlide, 480.0f, 52.0f, 3, condSt);

    // Subtle vertical glass divider between left hero pane and right telemetry rows
    if (is2026) {
        r.drawGradientRect(652.0f, 268.0f, 2.0f, 430.0f,
                           Color::rgba(0, 0.85f, 1, 0.0f), Color::rgba(0, 0.85f, 1, 0.0f),
                           Color::rgba(0, 0.85f, 1, 0.0f), Color::rgba(0, 0.85f, 1, 0.0f));
        r.drawGradientRect(652.0f, 268.0f, 2.0f, 215.0f,
                           Color::rgba(0, 0.85f, 1, 0.0f), Color::rgba(0, 0.85f, 1, 0.0f),
                           Color::rgba(0, 0.85f, 1, 0.30f * alpha), Color::rgba(0, 0.85f, 1, 0.30f * alpha));
        r.drawGradientRect(652.0f, 483.0f, 2.0f, 215.0f,
                           Color::rgba(0, 0.85f, 1, 0.30f * alpha), Color::rgba(0, 0.85f, 1, 0.30f * alpha),
                           Color::rgba(0, 0.85f, 1, 0.0f), Color::rgba(0, 0.85f, 1, 0.0f));
    }

    // Right pane: 7 stacked labels & values with subtle staggered broadcast reveal
    const char* labels[7] = {
        "HUMIDITÉ", "PND. ROSÉE", "PRESSION", "VISIBILITÉ", "VENT", "RAFALES", nullptr
    };
    std::string feelsLbl = TextRenderer::toUpperFr(snap.current.feelsType);

    std::string vals[7] = {
        std::to_string(snap.current.humidity) + "%",
        std::to_string(snap.current.dewpoint) + "°",
        snap.current.pressure + (metric ? " kPa" : " in"),
        snap.current.visibility + (metric ? " KM" : " MILES"),
        snap.current.wind + (snap.current.windSpeed > 0 ? (metric ? " km/h" : " mph") : ""),
        snap.current.gusts > 0 ? (std::to_string(snap.current.gusts) + (metric ? " km/h" : " mph")) : "Aucune",
        std::to_string(snap.current.feelsLike) + "°"
    };

    TextStyle lSt;
    lSt.font = FontId::InterstateBold;
    lSt.size = 38;

    TextStyle vSt;
    vSt.font = FontId::InterstateBlackCn;
    vSt.size = 46;

    for (int i = 0; i < 7; ++i) {
        float rowA = alpha * entranceAlpha(curSlide_.elapsedSec, 0.03f * i, 0.28f);
        float rowGlide = entranceOffsetY(curSlide_.elapsedSec, 0.03f * i, 8.0f, 0.32f);
        float ry = 274.0f + i * 60.0f + rowGlide;
        if (cfg_.appearance.is2027()) {
            r.drawHorizonInsetCard(674.0f, ry - 4.0f, 796.0f, 56.0f, 8.0f,
                                   totalTimeSec_, i * 0.45f, rowA, i == 6, false);
            // Subtle 2px proportional live telemetry micro-meter along bottom edge (zero layout change)
            float frac = 0.0f;
            if (i == 0) frac = std::clamp(snap.current.humidity / 100.0f, 0.08f, 1.0f);
            else if (i == 4) frac = std::clamp(snap.current.windSpeed / 70.0f, 0.06f, 1.0f);
            else if (i == 5 && snap.current.gusts > 0) frac = std::clamp(snap.current.gusts / 90.0f, 0.10f, 1.0f);
            else if (i == 6) frac = 1.0f;
            if (frac > 0.0f) {
                float meterW = (796.0f - 16.0f) * frac * easeOutCubic((curSlide_.elapsedSec - 0.06f * i) / 0.55f);
                Color mc = (i == 6) ? Color::hex(0x38bdf8, 0.72f * rowA) : Color::hex(0x38bdf8, 0.42f * rowA);
                r.drawGradientRect(682.0f, ry + 50.0f, meterW, 1.8f,
                                   mc.mulAlpha(0.28f), mc, mc.mulAlpha(0.28f), mc);
            }
            lSt.size = tr.fitFontSize(labels[i] ? labels[i] : feelsLbl, lSt.font, 32, 20, 365);
            vSt.align = TextAlign::Right;
        } else if (is2026) {
            if (i == 6) {
                r.drawRoundedRect(674.0f, ry - 9.0f, 796.0f, 54.0f, 8.0f,
                                  Color::rgba8(255, 209, 92, static_cast<int>(24 * rowA)),
                                  Color::rgba8(255, 209, 92, static_cast<int>(10 * rowA)),
                                  1.0f, Color::hex(0xffd15c, 0.28f * rowA));
            } else {
                r.drawRect(678.0f, ry + 48.0f, 788.0f, 1.0f, Color::rgba(0.22f, 0.74f, 0.97f, 0.12f * rowA));
            }
        }
        lSt.color = labelCol.withAlpha(rowA);
        tr.drawText(r, labels[i] ? labels[i] : feelsLbl, 685.0f, ry, lSt);
        vSt.color = (i == 6 && is2026 && !cfg_.appearance.is2027()) ? Color::hex(0xffd15c, rowA) : mainTxt.withAlpha(rowA);
        tr.drawText(r, vals[i], cfg_.appearance.is2027() ? 1448 : 1065, ry - 4.0f, vSt);
    }
}

void SlideEngine::renderNearbyCities(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                     const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, false, resolveWeatherMood(snap, false));
    renderHeader(r, tr, "Actuellement", alpha);
    renderBox(r, assets, "local_obs_box.png", 113.4f, 172.8f, 1397.25f, 726.75f, alpha);

    bool metric = cfg_.appearance.isMetric();
    TextStyle colHdr;
    colHdr.font = FontId::InterstateBold;
    colHdr.size = 36;
    colHdr.color = Color::hex(0x38bdf8, alpha);
    tr.drawText(r, "TEMP", 975.0f, 188.0f, colHdr);
    tr.drawText(r, metric ? "VENT (km/h)" : "VENT (mph)", 1185.0f, 188.0f, colHdr);

    size_t startIdx = static_cast<size_t>(curSlide_.pageIdx) * 4;
    for (size_t row = 0; row < 4; ++row) {
        size_t ci = startIdx + row;
        if (ci >= snap.eightCities.size()) break;
        const auto& c = snap.eightCities[ci];
        float rowA = alpha * entranceAlpha(curSlide_.elapsedSec, 0.05f * row, 0.30f);
        float glideY = entranceOffsetY(curSlide_.elapsedSec, 0.05f * row, 8.0f, 0.34f);
        float ry = 245.0f + row * 157.0f + (cfg_.appearance.is2027() ? glideY : 0.0f);

        if (cfg_.appearance.is2027()) {
            r.drawHorizonInsetCard(132.0f, ry + 6.0f, 1356.0f, 140.0f, 12.0f,
                                   totalTimeSec_, row * 0.5f, rowA);
        } else if (row < 3) {
            r.drawRect(125.0f, ry + 155.0f, 1370.0f, 1.5f, Color::rgba(0.0f, 0.78f, 1.0f, 0.16f * alpha));
        }

        TextStyle nameSt;
        nameSt.font = FontId::InterstateBold;
        nameSt.size = 54;
        nameSt.color = Color::rgba(1, 1, 1, cfg_.appearance.is2027() ? rowA : alpha);
        tr.drawTextEllipsis(r, c.displayName, 145.0f, ry + 48.0f, 580.0f, nameSt);

        float floatY = std::sin(totalTimeSec_ * 1.6f + row * 0.6f) * 4.0f;
        TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(c.iconCode, "current", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
        if (ic.valid()) {
            if (cfg_.appearance.is2027()) {
                float yaw = std::sin(totalTimeSec_ * 1.05f + row * 0.7f) * 8.0f;
                float pitch = std::cos(totalTimeSec_ * 0.9f + row * 0.5f) * 4.0f;
                r.drawTexture3D(ic.tex, 775.0f, ry + 14.0f + floatY, 130.0f, 130.0f,
                                yaw, pitch, 1.0f, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, rowA));
            } else {
                r.drawTexture(ic.tex, 775.0f, ry + 14.0f + floatY, 130.0f, 130.0f, Color::rgba(1, 1, 1, alpha));
            }
        }

        TextStyle tSt;
        tSt.font = FontId::InterstateBlackCn;
        tSt.size = 76;
        tSt.color = Color::rgba(1, 1, 1, alpha);
        tr.drawText(r, c.valid ? (std::to_string(c.temp) + "°") : "--", 975.0f, ry + 36.0f, tSt);

        TextStyle wSt;
        wSt.font = FontId::InterstateBold;
        wSt.size = 48;
        wSt.color = Color::hex(0xe2e8f0, alpha);
        std::string wTxt = (c.windSpeed == 0 || c.windDir == "Calme") ? "Calme" : (c.windDir + " " + std::to_string(c.windSpeed));
        tr.drawText(r, wTxt, 1185.0f, ry + 50.0f, wSt);
    }
}

void SlideEngine::renderCityGrid6(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                  const std::string& header, const std::vector<CityObsSummary>& list, float alpha) {
    renderBackground(r, assets, false);
    renderHeader(r, tr, header, alpha);
    renderBox(r, assets, "regional_box.png", 113.4f, 172.8f, 1397.25f, 681.75f, alpha);

    size_t startIdx = static_cast<size_t>(curSlide_.pageIdx) * 6;
    for (size_t slot = 0; slot < 6; ++slot) {
        size_t ci = startIdx + slot;
        if (ci >= list.size()) break;
        const auto& c = list[ci];

        int col = static_cast<int>(slot % 2);
        int row = static_cast<int>(slot / 2);
        float cardA = alpha * entranceAlpha(curSlide_.elapsedSec, 0.04f * slot, 0.30f);
        float glideY = entranceOffsetY(curSlide_.elapsedSec, 0.04f * slot, 10.0f, 0.34f);
        float cx = (col == 0) ? 138.0f : 832.0f;
        float cy = 252.0f + row * 200.0f + glideY;
        float cw = 660.0f, ch = 185.0f;

        r.drawDropShadow(cx, cy, cw, ch, 14.0f, 14.0f, 6.0f, 0.30f * cardA);
        if (cfg_.appearance.is2027()) {
            r.drawHorizonInsetCard(cx, cy, cw, ch, 14.0f, totalTimeSec_, slot * 0.55f, cardA);
        } else {
            r.drawRoundedRect(cx, cy, cw, ch, 14.0f,
                              Color::rgba8(12, 32, 68, static_cast<int>(200 * cardA)),
                              Color::rgba8(7, 19, 44, static_cast<int>(220 * cardA)),
                              1.2f, Color::rgba(0.0f, 0.82f, 1.0f, 0.28f * cardA));
            r.drawGlassOverlay(cx, cy, cw, ch, 14.0f, totalTimeSec_ + slot * 0.7f, 0.55f * cardA, false);
        }

        // Sub-heading (region / province)
        if (!c.extraName.empty()) {
            TextStyle regSt;
            regSt.font = FontId::InterstateBold;
            regSt.size = 24;
            regSt.color = Color::hex(0x38bdf8, alpha);
            tr.drawTextEllipsis(r, TextRenderer::toUpperFr(c.extraName), cx + 26.0f, cy + 24.0f, 360.0f, regSt);
        }

        // City name
        TextStyle nameSt;
        nameSt.font = FontId::InterstateBlack;
        nameSt.size = 38;
        nameSt.color = Color::rgba(1, 1, 1, alpha);
        tr.drawTextWrapped(r, c.displayName, cx + 26.0f, cy + 56.0f, 365.0f, 44.0f, 2, nameSt);

        // Temp
        TextStyle tSt;
        tSt.font = FontId::InterstateBlackCn;
        tSt.size = 72;
        tSt.color = Color::rgba(1, 1, 1, alpha);
        tSt.align = TextAlign::Right;
        tr.drawText(r, c.valid ? (std::to_string(c.temp) + "°") : "--", cx + cw - 140.0f, cy + 30.0f, tSt);

        // High / Low
        if (c.valid && c.hasHighLow) {
            TextStyle hlSt;
            hlSt.font = FontId::InterstateBoldCn;
            hlSt.size = 24;
            hlSt.color = Color::hex(0x94a3b8, alpha);
            hlSt.align = TextAlign::Right;
            tr.drawText(r, "H " + std::to_string(c.high) + "°  L " + std::to_string(c.low) + "°",
                        cx + cw - 135.0f, cy + 114.0f, hlSt);
        }

        // Animated WebP icon
        float fy = std::sin(totalTimeSec_ * 1.6f + slot * 0.45f) * 4.0f;
        TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(c.iconCode, "forecast", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
        if (ic.valid()) {
            if (cfg_.appearance.is2027()) {
                float yaw = std::sin(totalTimeSec_ * 1.0f + slot * 0.65f) * 8.0f;
                float pitch = std::cos(totalTimeSec_ * 0.85f + slot * 0.5f) * 4.0f;
                r.drawTexture3D(ic.tex, cx + cw - 128.0f, cy + 32.0f + fy, 110.0f, 110.0f,
                                yaw, pitch, 1.0f, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, cardA));
            } else {
                r.drawTexture(ic.tex, cx + cw - 128.0f, cy + 32.0f + fy, 110.0f, 110.0f, Color::rgba(1, 1, 1, alpha));
            }
        }
    }
}

void SlideEngine::renderLocalForecast(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                      const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, false, resolveWeatherMood(snap, false));
    renderHeader(r, tr, "Prévisions locales", alpha);
    renderBox(r, assets, "text_forecast_box.png", 113.4f, 172.8f, 1397.25f, 681.75f, alpha);

    TextStyle citySt;
    citySt.font = FontId::InterstateBlack;
    citySt.size = 56;
    citySt.color = Color::rgba(1, 1, 1, alpha);
    std::string city = cfg_.mainCity.extraName.empty() ? cfg_.mainCity.displayName : cfg_.mainCity.extraName;
    tr.drawText(r, TextRenderer::toUpperFr(city), 140.0f, 184.0f, citySt);

    if (snap.localForecast.empty()) return;
    const auto& p = snap.localForecast[static_cast<size_t>(curSlide_.pageIdx) % snap.localForecast.size()];

    TextStyle perSt;
    perSt.font = FontId::InterstateBlack;
    perSt.size = 54;
    perSt.color = Color::hex(0x38bdf8, alpha);
    tr.drawText(r, TextRenderer::toUpperFr(p.name), 140.0f, 260.0f, perSt);

    TextStyle descSt;
    descSt.font = FontId::InterstateBold;
    descSt.size = 46;
    descSt.color = Color::hex(0xf8fafc, alpha);
    tr.drawTextWrapped(r, p.desc, 140.0f, 338.0f, 820.0f, 60.0f, 8, descSt);

    // Right visual box (.desc-mov 480x480 at right: 120px, top: 260px -> x = 1020)
    float mx = 1015.0f, my = 260.0f, ms = 470.0f;
    r.drawDropShadow(mx, my, ms, ms, 16.0f, 18.0f, 8.0f, 0.34f * alpha);
    TextureHandle mov = assets.getAnimatedTexture(p.movFile, static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
    if (cfg_.appearance.is2027()) {
        float ent = easeOutCubic(curSlide_.elapsedSec / 0.58f);
        float yaw = (1.0f - ent) * 18.0f + std::sin(totalTimeSec_ * 0.65f) * 3.8f;
        float pitch = std::cos(totalTimeSec_ * 0.52f) * 2.5f;
        float sc = 0.94f + 0.06f * ent;
        if (mov.valid()) {
            r.drawTexture3D(mov.tex, mx, my, ms, ms, yaw, pitch, sc, 16.0f, totalTimeSec_, Color::rgba(1, 1, 1, alpha));
        } else {
            TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(p.iconCode, "forecast", "large"),
                                                         static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
            if (ic.valid()) {
                r.drawTexture3D(ic.tex, mx + 85, my + 85, 300, 300, yaw * 1.4f, pitch * 1.2f, sc, 0.0f,
                                totalTimeSec_, Color::rgba(1, 1, 1, alpha));
            }
        }
        float bp = 0.5f + 0.5f * std::sin(totalTimeSec_ * 1.6f);
        r.drawRadialGlow(mx + ms * 0.5f, my + ms * 0.5f, ms * 0.60f, ms * 0.60f,
                         Color::hex(0x38bdf8, 0.08f * bp * alpha), Color::hex(0x38bdf8, 0.0f));
    } else {
        if (mov.valid()) {
            r.drawTexture(mov.tex, mx, my, ms, ms, Color::rgba(1, 1, 1, alpha), 0, 0, 1, 1, 16.0f);
        } else {
            TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(p.iconCode, "forecast", "large"),
                                                         static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
            if (ic.valid()) r.drawTexture(ic.tex, mx + 85, my + 85, 300, 300, Color::rgba(1, 1, 1, alpha));
        }
        float bp = 0.5f + 0.5f * std::sin(totalTimeSec_ * 1.6f);
        r.drawGlassOverlay(mx, my, ms, ms, 16.0f, totalTimeSec_ + 1.5f, 0.85f * alpha, false);
        r.drawRoundedRect(mx, my, ms, ms, 16.0f, Color::rgba(0,0,0,0), Color::rgba(0,0,0,0),
                          2.0f, Color::rgba(0.0f, 0.80f, 1.0f, (0.25f + 0.35f * bp) * alpha));
    }
}

void SlideEngine::renderWeekAhead(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                  const std::string& cityName, const std::vector<WeekDayItem>& days, float alpha) {
    renderBackground(r, assets, false);
    renderHeader(r, tr, "Cette semaine...", alpha);
    renderBox(r, assets, "7_day_box.png", 113.4f, 172.8f, 1397.25f, 681.75f, alpha);

    TextStyle citySt;
    citySt.font = FontId::InterstateBlack;
    citySt.size = 56;
    citySt.color = Color::rgba(1, 1, 1, alpha);
    tr.drawText(r, TextRenderer::toUpperFr(cityName), 140.0f, 184.0f, citySt);

    static const float kColX[7] = {130, 326, 525, 723, 920, 1118, 1316};
    TextureHandle wkTex = assets.getTexture("images/2026/weekend_rectangle.png");

    size_t count = std::min<size_t>(7, days.size());
    for (size_t i = 0; i < count; ++i) {
        const auto& d = days[i];
        float cx = kColX[i];
        float centerX = cx + 95.0f;

        bool showWeekend = d.isWeekend && !(i == 0 && d.dayName == "DIM");
        float colA = cfg_.appearance.is2027() ? (alpha * entranceAlpha(curSlide_.elapsedSec, 0.04f * i, 0.32f)) : alpha;
        float colGlide = cfg_.appearance.is2027() ? entranceOffsetY(curSlide_.elapsedSec, 0.04f * i, 10.0f, 0.38f) : 0.0f;
        if (cfg_.appearance.is2027()) {
            r.drawHorizonInsetCard(cx + 2.0f, 267.0f + colGlide, 186.0f, 549.0f, 14.0f,
                                   totalTimeSec_, i * 0.4f, colA, showWeekend, false);
            if (showWeekend) {
                r.drawRadialGlow(cx + 95.0f, 270.0f + colGlide, 78.0f, 16.0f,
                                 Color::hex(0x38bdf8, 0.36f * colA), Color::hex(0x38bdf8, 0.0f));
                r.drawRect(cx + 24.0f, 267.0f + colGlide, 142.0f, 5.0f, Color::hex(0x38bdf8, colA));
            }
        } else if (showWeekend && wkTex.valid()) {
            r.drawTexture(wkTex.tex, cx + 8.0f, 255.0f, 175.0f, 46.0f, Color::rgba(1, 1, 1, alpha));
        }

        TextStyle daySt;
        daySt.font = FontId::InterstateBlack;
        daySt.size = 46;
        daySt.align = TextAlign::Center;
        daySt.color = showWeekend ? Color::hex(cfg_.appearance.is2027() ? 0xf8fafc : 0xffd15c, colA) : Color::hex(0x38bdf8, colA);
        tr.drawText(r, d.dayName, centerX, 305.0f + colGlide, daySt);

        float fy = std::sin(totalTimeSec_ * 1.6f + i * 0.45f) * 5.0f;
        r.drawRadialGlow(centerX, 445.0f + fy + colGlide, 74.0f, 74.0f,
                         (showWeekend ? Color::hex(cfg_.appearance.is2027() ? 0x38bdf8 : 0xffd15c, 0.16f * colA)
                                      : Color::hex(0x38bdf8, 0.14f * colA)),
                         Color::rgba(0, 0, 0, 0));
        TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(d.iconCode, "forecast", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
        if (ic.valid()) {
            if (cfg_.appearance.is2027()) {
                float ent = easeOutCubic((curSlide_.elapsedSec - 0.04f * i) / 0.48f);
                float yaw = (1.0f - ent) * -20.0f + std::sin(totalTimeSec_ * 1.0f + i * 0.55f) * 7.5f;
                float pitch = std::cos(totalTimeSec_ * 0.9f + i * 0.4f) * 3.8f;
                r.drawTexture3D(ic.tex, cx + 18.0f, 368.0f + fy + colGlide, 155.0f, 155.0f,
                                yaw, pitch, 0.90f + 0.10f * ent, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, colA));
            } else {
                r.drawTexture(ic.tex, cx + 18.0f, 368.0f + fy, 155.0f, 155.0f, Color::rgba(1, 1, 1, alpha));
            }
        }

        TextStyle condSt;
        condSt.font = FontId::InterstateBold;
        condSt.size = 26;
        condSt.align = TextAlign::Center;
        condSt.color = Color::hex(0xe2e8f0, alpha);
        tr.drawTextWrapped(r, d.cond, centerX, 540.0f, 180.0f, 32.0f, 2, condSt);

        TextStyle hiSt;
        hiSt.font = FontId::InterstateBlackCn;
        hiSt.size = 82;
        hiSt.align = TextAlign::Center;
        hiSt.color = Color::rgba(1, 1, 1, alpha);
        hiSt.glow = true;
        tr.drawText(r, std::to_string(d.high) + "°", centerX, 635.0f, hiSt);

        TextStyle loSt;
        loSt.font = FontId::InterstateBlackCn;
        loSt.size = 66;
        loSt.align = TextAlign::Center;
        loSt.color = Color::hex(0x94a3b8, alpha);
        tr.drawText(r, std::to_string(d.low) + "°", centerX, 725.0f, loSt);
    }
}

void SlideEngine::renderDaypartForecast(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                        const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, false, resolveWeatherMood(snap, false));
    renderHeader(r, tr, "Prévisions par période", alpha);
    renderBox(r, assets, "daypart_box.png", 113.4f, 172.8f, 1393.25f, 688.5f, alpha);

    TextStyle citySt;
    citySt.font = FontId::InterstateBlack;
    citySt.size = 56;
    citySt.color = Color::rgba(1, 1, 1, alpha);
    tr.drawText(r, TextRenderer::toUpperFr(cfg_.mainCity.displayName), 140.0f, 184.0f, citySt);

    TextStyle perSt;
    perSt.font = FontId::InterstateBlack;
    perSt.size = 48;
    perSt.color = Color::hex(0x38bdf8, alpha);
    perSt.align = TextAlign::Right;
    tr.drawText(r, TextRenderer::toUpperFr(snap.daypartHeader), 1480.0f, 184.0f, perSt);

    if (snap.dayparts.empty()) return;
    int minT = snap.dayparts[0].temp, maxT = snap.dayparts[0].temp;
    for (const auto& d : snap.dayparts) { minT = std::min(minT, d.temp); maxT = std::max(maxT, d.temp); }
    int range = maxT - minT;

    static const float kColX[4] = {125, 471, 820, 1165};
    for (size_t i = 0; i < std::min<size_t>(4, snap.dayparts.size()); ++i) {
        const auto& d = snap.dayparts[i];
        float cx = kColX[i];
        float centerX = cx + 172.5f;

        TextStyle tSt;
        tSt.font = FontId::InterstateBlack;
        tSt.size = 48;
        tSt.align = TextAlign::Center;
        tSt.color = Color::hex(0x38bdf8, alpha);
        tr.drawText(r, d.timeLabel, centerX, 256.0f, tSt);

        float fy = std::sin(totalTimeSec_ * 1.6f + i * 0.5f) * 5.0f;
        TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(d.iconCode, "forecast", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
        if (ic.valid()) {
            if (cfg_.appearance.is2027()) {
                float ent = easeOutCubic((curSlide_.elapsedSec - 0.05f * i) / 0.48f);
                float yaw = (1.0f - ent) * -18.0f + std::sin(totalTimeSec_ * 1.05f + i * 0.65f) * 7.0f;
                float pitch = std::cos(totalTimeSec_ * 0.9f + i * 0.5f) * 4.0f;
                r.drawTexture3D(ic.tex, centerX - 65.0f, 314.0f + fy, 130.0f, 130.0f,
                                yaw, pitch, 0.90f + 0.10f * ent, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, alpha));
            } else {
                r.drawTexture(ic.tex, centerX - 65.0f, 314.0f + fy, 130.0f, 130.0f, Color::rgba(1, 1, 1, alpha));
            }
        }

        TextStyle cSt;
        cSt.font = FontId::InterstateBold;
        cSt.size = 28;
        cSt.align = TextAlign::Center;
        cSt.color = Color::hex(0xe2e8f0, alpha);
        tr.drawTextWrapped(r, d.cond, centerX, 452.0f, 310.0f, 34.0f, 2, cSt);

        // Staggered growing bar with broadcast glass gloss & top highlight cap
        float targetH = (range == 0) ? 150.0f : (70.0f + (static_cast<float>(d.temp - minT) / range) * 110.0f);
        float startT = 0.20f * (i + 1);
        float grow = easeOutCubic((curSlide_.elapsedSec - startT) / 0.42f);
        float barH = targetH * grow;
        float barBaseY = 772.0f;
        if (barH > 2.0f) {
            float barX = centerX - 87.5f;
            float barY = barBaseY - barH;
            r.drawRadialGlow(centerX, barY + barH * 0.45f, 118.0f, barH * 0.65f,
                             Color::rgba(0.0f, 0.82f, 1.0f, 0.18f * alpha * grow),
                             Color::rgba(0.0f, 0.82f, 1.0f, 0.0f));
            if (cfg_.appearance.is2027()) {
                // Soft elliptical floor reflection under 3D crystal column
                r.drawRadialGlow(centerX, barBaseY + 2.0f, 108.0f, 20.0f,
                                 Color::hex(0x38bdf8, 0.28f * alpha * grow),
                                 Color::hex(0x38bdf8, 0.0f));
                r.draw3DGlassBar(barX, barY, 175.0f, barH, 10.0f,
                                 Color::hex(0x38bdf8, alpha),
                                 Color::hex(0x0369a1, 0.85f * alpha),
                                 totalTimeSec_, i * 0.6f, alpha);
            } else {
                r.drawRoundedRect(barX, barY, 175.0f, barH, 10.0f,
                                  Color::hex(0x00e5ff, alpha), Color::hex(0x0052b4, alpha),
                                  1.5f, Color::rgba(0.85f, 0.97f, 1.0f, 0.90f * alpha));
                // Glossy top rim highlight inside the bar
                r.drawRoundedRect(barX + 4.0f, barY + 3.0f, 167.0f, std::min(16.0f, barH * 0.35f), 6.0f,
                                  Color::rgba(1.0f, 1.0f, 1.0f, 0.32f * alpha),
                                  Color::rgba(1.0f, 1.0f, 1.0f, 0.0f));
            }
            if (grow > 0.55f) {
                TextStyle tmpSt;
                tmpSt.font = FontId::InterstateBlackCn;
                tmpSt.size = 66;
                tmpSt.align = TextAlign::Center;
                tmpSt.glow = true;
                tmpSt.color = Color::rgba(1, 1, 1, alpha * ((grow - 0.55f) / 0.45f));
                tr.drawText(r, std::to_string(d.temp) + "°", centerX, barY + 8.0f, tmpSt);
            }
        }

        TextStyle wSt;
        wSt.font = FontId::InterstateBold;
        wSt.size = 30;
        wSt.align = TextAlign::Center;
        wSt.color = Color::hex(0x94a3b8, alpha);
        tr.drawText(r, d.wind, centerX, 790.0f, wSt);
    }
}

void SlideEngine::renderAirQuality(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                   const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, false, resolveWeatherMood(snap, false));
    renderHeader(r, tr, "Qualité de l'air", alpha);
    renderBox(r, assets, "aq_1_box.png", 113.4f, 172.8f, 1397.25f, 681.75f, alpha);

    TextStyle citySt;
    citySt.font = FontId::InterstateBlack;
    citySt.size = 56;
    citySt.color = Color::rgba(1, 1, 1, alpha);
    tr.drawText(r, TextRenderer::toUpperFr(snap.airQuality.cityName.empty() ? cfg_.mainCity.displayName : snap.airQuality.cityName),
                140.0f, 184.0f, citySt);

    TextStyle daySt;
    daySt.font = FontId::InterstateBold;
    daySt.size = 64;
    daySt.color = Color::hex(0x38bdf8, alpha);
    tr.drawText(r, snap.airQuality.dayLabel, 140.0f, 270.0f, daySt);

    TextStyle phSt;
    phSt.font = FontId::InterstateBold;
    phSt.size = 44;
    phSt.color = Color::hex(0x94a3b8, alpha);
    tr.drawText(r, "Polluant principal :", 140.0f, 420.0f, phSt);

    TextStyle polSt;
    polSt.font = FontId::InterstateBlack;
    polSt.size = 52;
    polSt.color = Color::rgba(1, 1, 1, alpha);
    for (size_t i = 0; i < snap.airQuality.pollutants.size(); ++i) {
        tr.drawText(r, snap.airQuality.pollutants[i], 140.0f, 485.0f + i * 62.0f, polSt);
    }

    // 5-tier stacked color bar (right: 150 -> x = 960, top: 285, width: 510, height: 5*95=475)
    struct Band { const char* label; uint32_t c0; uint32_t c1; int size; };
    static const Band kBands[5] = {
        {"EXTRÊME", 0x831843, 0x9f1239, 44},
        {"DANGEREUX", 0xb91c1c, 0xdc2626, 44},
        {"GROUPES SENSIBLES", 0xc2410c, 0xea580c, 32},
        {"MODÉRÉ", 0xb45309, 0xd97706, 44},
        {"BON", 0x15803d, 0x16a34a, 46},
    };

    float bx = 960.0f, by = 285.0f, bw = 510.0f, segH = 95.0f;
    int activeIdx = std::clamp(snap.airQuality.categoryIndex, 1, 5); // 1=BON (bottom), 5=EXTRÊME (top)
    int activeBand = 5 - activeIdx; // 0..4 top-down
    float animT = easeOutCubic((curSlide_.elapsedSec - 0.167f) / 0.58f);

    for (int i = 0; i < 5; ++i) {
        float sy = by + i * segH;
        bool isAct = (i == activeBand);
        float dim = isAct ? 1.0f : 0.78f;
        if (cfg_.appearance.is2027()) {
            if (isAct && animT >= 0.70f) {
                float glowP = 0.65f + 0.35f * std::sin(totalTimeSec_ * 2.6f);
                r.drawRadialGlow(bx + bw * 0.5f, sy + segH * 0.5f, bw * 0.60f, segH * 0.95f,
                                 Color::hex(kBands[i].c1, 0.28f * glowP * alpha),
                                 Color::hex(kBands[i].c1, 0.0f));
            }
            r.draw3DGlassBar(bx, sy, bw, segH - 2.0f, 6.0f,
                             Color::hex(kBands[i].c0, alpha * dim),
                             Color::hex(kBands[i].c1, alpha * dim),
                             totalTimeSec_, i * 0.55f, alpha * (isAct ? 1.0f : 0.85f));
        } else {
            r.drawRoundedRect(bx, sy, bw, segH - 2.0f, 4.0f,
                              Color::hex(kBands[i].c0, alpha * dim), Color::hex(kBands[i].c1, alpha * dim),
                              0.0f, Color::rgba(0,0,0,0), true);
        }
        if (isAct && animT >= 0.75f) {
            float txtA = easeOutCubic((curSlide_.elapsedSec - 0.55f) / 0.35f) * alpha;
            float glowP = 0.65f + 0.35f * std::sin(totalTimeSec_ * 2.6f);
            r.drawRoundedRect(bx, sy, bw, segH - 2.0f, 4.0f,
                              Color::rgba(1, 1, 1, 0.10f * glowP * txtA),
                              Color::rgba(1, 1, 1, 0.0f),
                              2.2f, Color::rgba(1, 1, 1, 0.85f * glowP * txtA));
            TextStyle bSt;
            bSt.font = FontId::InterstateBlack;
            bSt.size = kBands[i].size;
            bSt.color = Color::rgba(1, 1, 1, txtA);
            bSt.glow = true;
            tr.drawText(r, kBands[i].label, bx + 36.0f, sy + (segH - kBands[i].size) * 0.45f, bSt);
        }
    }
    r.drawRoundedRect(bx, by, bw, 5 * segH, 12.0f, Color::rgba(0,0,0,0), Color::rgba(0,0,0,0),
                      2.0f, Color::rgba(1, 1, 1, 0.35f * alpha));

    // Sliding arrow (images/2026/aqarrow.png)
    float startY = by + 4 * segH + 47.5f;
    float targetY = by + activeBand * segH + 47.5f;
    float curY = startY + (targetY - startY) * animT;
    TextureHandle arrow = assets.getTexture("images/2026/aqarrow.png");
    if (arrow.valid()) {
        if (cfg_.appearance.is2027()) {
            r.drawRadialGlow(bx - 46.0f, curY, 56.0f, 52.0f,
                             Color::hex(0x38bdf8, 0.24f * alpha), Color::hex(0x38bdf8, 0.0f));
        }
        // Flip horizontally (u0=1, u1=0 matching transform: scaleX(-1))
        r.drawTexture(arrow.tex, bx - 84.0f, curY - 50.5f, 77.0f, 101.0f, Color::rgba(1, 1, 1, alpha), 1, 0, 0, 1);
    }

    TextStyle srcSt;
    srcSt.font = FontId::InterstateBold;
    srcSt.size = 32;
    srcSt.color = Color::hex(0x64748b, alpha);
    tr.drawText(r, "SOURCE : Environnement Canada", 140.0f, 795.0f, srcSt);
}

void SlideEngine::renderAlmanac(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, false, resolveWeatherMood(snap, false));
    renderHeader(r, tr, "Almanach", alpha);
    renderBox(r, assets, "alm_climo_box.png", 113.4f, 172.8f, 1397.25f, 688.5f, alpha);

    TextStyle stName;
    stName.font = FontId::InterstateBlack;
    stName.size = 54;
    stName.color = Color::rgba(1, 1, 1, alpha);
    const auto station = TextRenderer::toUpperFr(snap.almanac.stationName.empty() ? cfg_.mainCity.displayName : snap.almanac.stationName);
    if (cfg_.appearance.is2027()) {
        stName.size = tr.fitFontSize(station, stName.font, 44, 22, 520);
        tr.drawTextEllipsis(r, station, 140, 184 + (54 - stName.size) * 0.5f, 520, stName);
    } else tr.drawText(r, station, 140, 184, stName);

    // Sunrise / Sunset icons & labels
    TextureHandle sunIc = assets.getAnimatedTexture(weather_.resolveIconPath(3200, "current", "large"),
                                                    static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
    TextureHandle moonIc = assets.getAnimatedTexture(weather_.resolveIconPath(3100, "current", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
    if (cfg_.appearance.is2027()) {
        float pulse = 0.85f + 0.15f * std::sin(totalTimeSec_ * 1.4f);
        r.drawRadialGlow(271.0f, 286.0f, 58.0f * pulse, 58.0f * pulse,
                         Color::hex(0xfbbf24, 0.24f * alpha), Color::hex(0xfbbf24, 0.0f));
        r.drawRadialGlow(271.0f, 377.0f, 56.0f * pulse, 56.0f * pulse,
                         Color::hex(0x7dd3fc, 0.22f * alpha), Color::hex(0x7dd3fc, 0.0f));
        float yaw = std::sin(totalTimeSec_ * 0.9f) * 7.0f;
        float pitch = std::cos(totalTimeSec_ * 0.75f) * 4.0f;
        if (sunIc.valid()) r.drawTexture3D(sunIc.tex, 235.0f, 250.0f, 72.0f, 72.0f, yaw, pitch, 1.0f, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, alpha));
        if (moonIc.valid()) r.drawTexture3D(moonIc.tex, 235.0f, 341.0f, 72.0f, 72.0f, -yaw, pitch, 1.0f, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, alpha));
    } else {
        if (sunIc.valid()) r.drawTexture(sunIc.tex, 235.0f, 250.0f, 72.0f, 72.0f, Color::rgba(1, 1, 1, alpha));
        if (moonIc.valid()) r.drawTexture(moonIc.tex, 235.0f, 341.0f, 72.0f, 72.0f, Color::rgba(1, 1, 1, alpha));
    }

    TextStyle lblSt;
    lblSt.font = FontId::InterstateBold;
    lblSt.size = 44;
    lblSt.color = Color::hex(0xe2e8f0, alpha);
    tr.drawText(r, "Lever", 335.0f, 260.0f, lblSt);
    tr.drawText(r, "Coucher", 335.0f, 351.0f, lblSt);

    TextStyle dayHdr;
    dayHdr.font = FontId::InterstateBold;
    dayHdr.size = 44;
    dayHdr.color = Color::hex(0x38bdf8, alpha);
    tr.drawText(r, snap.almanac.day1Name, 680.0f, 184.0f, dayHdr);
    tr.drawText(r, snap.almanac.day2Name, 1060.0f, 184.0f, dayHdr);

    TextStyle timeSt;
    timeSt.font = FontId::InterstateBlack;
    timeSt.size = 58;
    timeSt.color = Color::rgba(1, 1, 1, alpha);
    tr.drawText(r, snap.almanac.sunrise1, 680.0f, 260.0f, timeSt);
    tr.drawText(r, snap.almanac.sunset1,  680.0f, 351.0f, timeSt);
    tr.drawText(r, snap.almanac.sunrise2, 1060.0f, 260.0f, timeSt);
    tr.drawText(r, snap.almanac.sunset2,  1060.0f, 351.0f, timeSt);

    // Bottom climate table
    if (cfg_.appearance.is2027()) {
        float shimmerX = std::fmod(totalTimeSec_ * 260.0f, 1540.0f) - 100.0f;
        r.drawGradientRect(140.0f, 456.0f, 1340.0f, 2.0f,
                           Color::hex(0x38bdf8, 0.08f * alpha), Color::hex(0x38bdf8, 0.42f * alpha),
                           Color::hex(0x38bdf8, 0.08f * alpha), Color::hex(0x38bdf8, 0.42f * alpha));
        float gx0 = std::clamp(140.0f + shimmerX, 140.0f, 1480.0f);
        float gw = std::min(220.0f, 1480.0f - gx0);
        if (gw > 10.0f) {
            r.drawGradientRect(gx0, 455.5f, gw, 3.0f,
                               Color::hex(0x38bdf8, 0.0f), Color::hex(0xf8fafc, 0.65f * alpha),
                               Color::hex(0x38bdf8, 0.0f), Color::hex(0xf8fafc, 0.65f * alpha));
        }
    } else {
        r.drawRect(140.0f, 456.0f, 1340.0f, 2.0f, Color::rgba(0.0f, 0.80f, 1.0f, 0.25f * alpha));
    }

    TextStyle tblHdr;
    tblHdr.font = FontId::InterstateBold;
    tblHdr.size = 38;
    tblHdr.color = Color::hex(0x38bdf8, alpha);
    tr.drawText(r, snap.almanac.dateLabel, 160.0f, 480.0f, tblHdr);
    tr.drawText(r, "MAX", 700.0f, 480.0f, tblHdr);
    tr.drawText(r, "MIN", 1080.0f, 480.0f, tblHdr);

    TextStyle valSt;
    valSt.font = FontId::InterstateBlack;
    valSt.size = 56;
    valSt.color = Color::rgba(1, 1, 1, alpha);

    TextStyle yrSt;
    yrSt.font = FontId::InterstateBold;
    yrSt.size = 36;
    yrSt.color = Color::hex(0x94a3b8, alpha);
    yrSt.align = TextAlign::Right;

    tr.drawText(r, "Hier", 160.0f, 548.0f, lblSt);
    tr.drawText(r, snap.almanac.yesterdayHigh, 700.0f, 542.0f, valSt);
    tr.drawText(r, snap.almanac.yesterdayLow, 1080.0f, 542.0f, valSt);

    tr.drawText(r, "Moyenne du jour", 160.0f, 628.0f, lblSt);
    tr.drawText(r, snap.almanac.avgHigh, 700.0f, 622.0f, valSt);
    tr.drawText(r, snap.almanac.avgLow, 1080.0f, 622.0f, valSt);

    tr.drawText(r, "Records du jour", 160.0f, 708.0f, lblSt);
    tr.drawText(r, snap.almanac.recordHighYear, 680.0f, 718.0f, yrSt);
    tr.drawText(r, snap.almanac.recordHigh, 700.0f, 702.0f, valSt);
    tr.drawText(r, snap.almanac.recordLowYear, 1060.0f, 718.0f, yrSt);
    tr.drawText(r, snap.almanac.recordLow, 1080.0f, 702.0f, valSt);
}

void SlideEngine::renderOutdoorActivity(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                        const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, false, resolveWeatherMood(snap, false));
    renderHeader(r, tr, "Activités de plein air", alpha);
    renderBox(r, assets, "outdoor_activity_box.png", 108.54f, 183.6f, 1028.25f, 677.25f, alpha);

    // Side visual
    TextureHandle side = assets.getTexture(snap.outdoor.isNight ? "images/outdoorActivity3.png" : "images/outdoorActivity1.png");
    if (side.valid()) {
        if (cfg_.appearance.is2027()) {
            float ent = easeOutCubic(curSlide_.elapsedSec / 0.55f);
            float yaw = (1.0f - ent) * 18.0f + std::sin(totalTimeSec_ * 0.55f) * 3.5f;
            float pitch = std::cos(totalTimeSec_ * 0.45f) * 2.2f;
            r.drawDropShadow(1140.0f, 160.0f, 440.0f, 710.0f, 16.0f, 22.0f, 10.0f, 0.35f * alpha);
            r.drawTexture3D(side.tex, 1140.0f, 160.0f, 440.0f, 710.0f, yaw, pitch, 0.96f + 0.04f * ent,
                            14.0f, totalTimeSec_, Color::rgba(1, 1, 1, alpha));
        } else {
            r.drawTexture(side.tex, 1140.0f, 160.0f, 440.0f, 710.0f, Color::rgba(1, 1, 1, alpha), 0, 0, 1, 1, 14.0f);
        }
    }

    TextStyle timeSt;
    timeSt.font = FontId::InterstateBlack;
    timeSt.size = 62;
    timeSt.color = Color::hex(0x38bdf8, alpha);
    timeSt.align = TextAlign::Center;
    tr.drawText(r, TextRenderer::toUpperFr(snap.outdoor.timeLabel), 108.54f + 514.0f, 200.0f, timeSt);

    TextStyle tempSt;
    tempSt.font = FontId::InterstateBlack;
    tempSt.size = 142;
    tempSt.color = Color::rgba(1, 1, 1, alpha);
    tempSt.align = TextAlign::Right;
    tempSt.glow = true;
    tr.drawText(r, std::to_string(snap.outdoor.temp) + "°", 560.0f, 305.0f, tempSt);

    float fy = std::sin(totalTimeSec_ * 1.4f) * 6.0f;
    r.drawRadialGlow(725.0f, 395.0f, 140.0f, 140.0f, Color::rgba(0, 0.82f, 1.0f, 0.22f * alpha), Color::rgba(0,0,0,0));
    TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(snap.outdoor.iconCode, "forecast", "large"),
                                                 static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
    if (ic.valid()) {
        if (cfg_.appearance.is2027()) {
            float yaw = std::sin(totalTimeSec_ * 0.95f) * 8.0f;
            float pitch = std::cos(totalTimeSec_ * 0.8f) * 4.5f;
            r.drawTexture3D(ic.tex, 600.0f, 270.0f + fy, 250.0f, 250.0f,
                            yaw, pitch, 1.0f, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, alpha));
        } else {
            r.drawTexture(ic.tex, 600.0f, 270.0f + fy, 250.0f, 250.0f, Color::rgba(1, 1, 1, alpha));
        }
    }

    TextStyle condSt;
    condSt.font = FontId::InterstateBold;
    condSt.size = 46;
    condSt.color = Color::hex(0xe2e8f0, alpha);
    condSt.align = TextAlign::Center;
    tr.drawTextEllipsis(r, snap.outdoor.cond, 108.54f + 514.0f, 535.0f, 960.0f, condSt);

    auto drawPill = [&](float py, const std::string& heading, const std::string& val, float phase) {
        if (cfg_.appearance.is2027()) {
            r.drawHorizonInsetCard(182.0f, py, 880.0f, 76.0f, 12.0f, totalTimeSec_, phase, alpha);
        } else {
            r.drawRoundedRect(182.0f, py, 880.0f, 76.0f, 12.0f,
                              Color::rgba8(15, 23, 42, static_cast<int>(170 * alpha)),
                              Color::rgba8(10, 18, 36, static_cast<int>(190 * alpha)),
                              1.5f, Color::rgba(0.0f, 0.82f, 1.0f, 0.35f * alpha));
        }
        TextStyle hSt;
        hSt.font = FontId::InterstateBold;
        hSt.size = 40;
        hSt.color = Color::hex(0x38bdf8, alpha);
        tr.drawText(r, heading, 214.0f, py + 18.0f, hSt);

        TextStyle vSt;
        vSt.font = FontId::InterstateBlack;
        vSt.size = 46;
        vSt.color = Color::rgba(1, 1, 1, alpha);
        vSt.align = TextAlign::Right;
        tr.drawText(r, val, 1030.0f, py + 14.0f, vSt);
    };

    drawPill(635.0f, "VENT", snap.outdoor.wind, 0.0f);
    drawPill(725.0f, TextRenderer::toUpperFr(snap.outdoor.feelsType), std::to_string(snap.outdoor.feelsLike) + "°", 1.2f);
}

void SlideEngine::renderStaticMap(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                  const WeatherSnapshot& snap, bool isForecast, float alpha) {
    // Draw transformed regional basemap + borders + coastlines
    r.drawRect(0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::hex(0x0b1d36));

    float scale = cfg_.mapCities.zoomScale > 0.1f ? cfg_.mapCities.zoomScale : 1.12f;
    float ox = cfg_.mapCities.leftPos;
    float oy = cfg_.mapCities.topPos;

    // regional_map.png in CSS is scaled 6.733x horizontally, 6.733*0.793 vertically centered in 1620x1080
    TextureHandle merc = assets.getTexture("images/maps/regional_map.png");
    if (merc.valid()) {
        float baseW = 1620.0f * 6.733f;
        float baseH = 1080.0f * 6.733f * 0.793f;
        float bx = ox + (1620.0f - baseW) * 0.5f * scale;
        float by = oy + (1080.0f - baseH) * 0.5f * scale;
        r.drawTexture(merc.tex, bx, by, baseW * scale, baseH * scale, Color::rgba(1, 1, 1, alpha));
    }
    if (cfg_.appearance.is2027()) {
        r.captureGlassBackdrop();
    }

    // Plot map cities
    int perPage = std::clamp(cfg_.mapCities.citiesPerSlide, 1, 10);
    int pageIdx = isForecast ? 0 : curSlide_.pageIdx;
    int fcDayIdx = isForecast ? curSlide_.pageIdx : 0;
    size_t startIdx = static_cast<size_t>(pageIdx) * perPage;

    for (size_t s = 0; s < static_cast<size_t>(perPage); ++s) {
        size_t ci = startIdx + s;
        if (ci >= snap.mapCities.size()) break;
        const auto& mc = snap.mapCities[ci];

        float px = ox + mc.left * scale;
        float py = oy + mc.top * scale;
        if (px < -100 || px > GLRenderer::LOGICAL_W + 100 || py < 120 || py > 920) continue;

        int tempVal = isForecast
            ? (fcDayIdx < static_cast<int>(mc.forecastTemp.size()) ? mc.forecastTemp[fcDayIdx] : mc.currentTemp)
            : mc.currentTemp;
        int iconVal = isForecast
            ? (fcDayIdx < static_cast<int>(mc.forecastIcon.size()) ? mc.forecastIcon[fcDayIdx] : mc.currentIcon)
            : mc.currentIcon;

        // Backing subtle pill for readability
        if (cfg_.appearance.is2027()) {
            r.drawHorizonGlassPanel(px - 22.0f, py - 4.0f, 224.0f, 148.0f, 14.0f,
                                    totalTimeSec_, alpha, false, 18.0f, 52.0f);
        } else {
            r.drawRoundedRect(px - 22.0f, py - 4.0f, 224.0f, 148.0f, 14.0f,
                              Color::rgba8(5, 16, 36, static_cast<int>(165 * alpha)),
                              Color::rgba8(5, 16, 36, static_cast<int>(165 * alpha)),
                              1.0f, Color::rgba(0.0f, 0.80f, 1.0f, 0.25f * alpha));
        }

        TextStyle nSt;
        nSt.font = FontId::InterstateBold;
        nSt.size = 32;
        nSt.scaleY = 0.92f;
        nSt.color = Color::rgba(1, 1, 1, alpha);
        nSt.stroke = true;
        nSt.strokeWidth = 2.0f;
        tr.drawText(r, mc.name, px, py, nSt);

        TextStyle tSt;
        tSt.font = FontId::InterstateBlackCn;
        tSt.size = 58;
        tSt.color = Color::hex(0xffd15c, alpha);
        tSt.align = TextAlign::Right;
        tSt.stroke = true;
        tSt.strokeWidth = 2.0f;
        tr.drawText(r, std::to_string(tempVal) + "°", px + 76.0f, py + 44.0f, tSt);

        float fy = std::sin(totalTimeSec_ * 1.8f + s * 0.5f) * 3.5f;
        TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(iconVal, isForecast ? "forecast" : "current", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
        if (ic.valid()) {
            if (cfg_.appearance.is2027()) {
                float yaw = std::sin(totalTimeSec_ * 1.1f + s * 0.6f) * 7.5f;
                float pitch = std::cos(totalTimeSec_ * 0.9f + s * 0.5f) * 3.5f;
                r.drawTexture3D(ic.tex, px + 82.0f, py + 34.0f + fy, 112.0f, 108.0f,
                                yaw, pitch, 1.0f, 0.0f, totalTimeSec_, Color::rgba(1, 1, 1, alpha));
            } else {
                r.drawTexture(ic.tex, px + 82.0f, py + 34.0f + fy, 112.0f, 108.0f, Color::rgba(1, 1, 1, alpha));
            }
        }
    }

    // Top map banner
    renderBox(r, assets, "map_banner.png", 117.45f, 62.1f, 1505.25f, 105.0f, alpha);
    std::string hdr = "Actuellement";
    if (isForecast) {
        std::string dn = (fcDayIdx < static_cast<int>(snap.mapForecastDayNames.size()))
            ? snap.mapForecastDayNames[fcDayIdx] : "Demain";
        bool vowel = !dn.empty() && (dn[0] == 'A' || dn[0] == 'a' || dn[0] == 'E' || dn[0] == 'O');
        hdr = std::string(vowel ? "Prévisions d'" : "Prévisions de ") + dn;
    }
    TextStyle hSt;
    hSt.font = FontId::InterstateBold;
    hSt.size = 58;
    hSt.color = Color::rgba(1, 1, 1, alpha);
    hSt.glow = true;
    tr.drawText(r, hdr, 165.0f, 82.0f, hSt);
}

void SlideEngine::renderRadarHudSlide(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                      RadarLayerType layer, float alpha) {
    // 1. Full 1620x1080 GPU Radar / Satellite / Wind / Snow map (real dtSec -> identical speed at 30/60/120fps)
    radar_.render(r, tr, assets, lastDtSec_, totalTimeSec_);
    if (cfg_.appearance.is2027()) {
        // Real-time frosted glass backdrop blur of the live animated map & wind streamlines
        r.captureGlassBackdrop();
        if (layer == RadarLayerType::Wind) {
            radar_.drawWindPanel(r, tr, alpha, totalTimeSec_);
            return;
        }
    }

    // 2. Top banner (1512x160 at x=108, y=68 — exact preserved layout)
    std::string bannerPng = (layer == RadarLayerType::Radar) ? "radar_banner.png" : "radar_satellite_banner.png";
    renderBox(r, assets, bannerPng, 108.0f, 68.0f, 1512.0f, 160.0f, alpha);

    std::string title, leftLbl, rightLbl, legendImg, loopLbl;
    int rIdx = 0;
    std::string regName;
    if (parseIndexedSlide(curSlide_.fn, "localDoppler", rIdx) ||
        parseIndexedSlide(curSlide_.fn, "couvertureNuageuse", rIdx) ||
        parseIndexedSlide(curSlide_.fn, "carteVents", rIdx) ||
        parseIndexedSlide(curSlide_.fn, "neigeAuSol", rIdx)) {
        if (rIdx >= 0 && rIdx < static_cast<int>(cfg_.localDopplers.size())) {
            regName = cfg_.localDopplers[rIdx].name;
        }
    }

    if (layer == RadarLayerType::Radar) {
        title = (curSlide_.fn == "radarDoppler") ? "Radar Doppler Régional" : "Radar Doppler Local";
        leftLbl = ""; rightLbl = ""; legendImg = "";
        loopLbl = regName.empty() ? "RADAR RÉGIONAL • EN DIRECT" : (TextRenderer::toUpperFr(regName) + " • EN DIRECT");
    } else if (layer == RadarLayerType::Satellite) {
        title = "Couverture Nuageuse";
        leftLbl = "dégagé"; rightLbl = "couvert"; legendImg = "images/cloudLegend.png";
        loopLbl = regName.empty() ? "BOUCLE SATELLITE" : (TextRenderer::toUpperFr(regName) + " • SATELLITE");
    } else if (layer == RadarLayerType::Wind) {
        title = "Champ des Vents";
        leftLbl = "calme"; rightLbl = "80+ km/h"; legendImg = "images/windLegend.png";
        loopLbl = regName.empty() ? "ÉCOULEMENT DES VENTS • EN DIRECT" : (TextRenderer::toUpperFr(regName) + " • VENTS EN DIRECT");
    } else {
        title = "Neige au Sol";
        leftLbl = "trace"; rightLbl = "50+ cm"; legendImg = "images/snowLegend.png";
        loopLbl = regName.empty() ? "ACCUMULATION AU SOL • EN DIRECT" : (TextRenderer::toUpperFr(regName) + " • NEIGE AU SOL");
    }

    TextStyle hSt;
    hSt.font = cfg_.appearance.is2027() ? FontId::InterstateBlack : FontId::InterstateBold;
    hSt.size = cfg_.appearance.is2027() ? 48 : 56;
    hSt.color = Color::rgba(1, 1, 1, alpha);
    hSt.glow = !cfg_.appearance.is2027();
    if (cfg_.appearance.is2027()) title = TextRenderer::toUpperFr(title);
    tr.drawText(r, title, 180.0f, 86.0f, hSt);

    // Legend bar (exact discrete ECCC SfcPrecipType_Dis_Fr swatches matching live radar pixels)
    if (layer == RadarLayerType::Radar) {
        struct PrecipKey {
            const char* label;
            int steps;
            uint32_t c[3];
        };
        static const PrecipKey kKeys[5] = {
            {"PLUIE",   3, {0x9bfe9b, 0x00cb00, 0x008000}},
            {"MÉLANGE", 3, {0xe1bee7, 0xc36dd2, 0x9b27af}},
            {"NEIGE",   3, {0x7fe0ec, 0x47a5f1, 0x0000e0}},
            {"VERGLAS", 2, {0xffccc9, 0xfe1e0d, 0xfe1e0d}},
            {"GRÊLE",   1, {0xfec007, 0xfec007, 0xfec007}},
        };
        TextStyle pSt;
        pSt.font = FontId::InterstateBold;
        pSt.size = 20;
        pSt.color = Color::hex(0xe2e8f0, alpha);

        float kx = 180.0f;
        const float ky = 174.0f;
        const float blockW = 24.0f;
        const float sh = 18.0f;
        for (int k = 0; k < 5; ++k) {
            float lw = tr.measureWidth(kKeys[k].label, FontId::InterstateBold, 20);
            tr.drawText(r, kKeys[k].label, kx, ky - 2.0f, pSt);
            kx += lw + 7.0f;

            float sw = blockW * static_cast<float>(kKeys[k].steps);
            for (int s = 0; s < kKeys[k].steps; ++s) {
                r.drawRect(kx + s * blockW, ky + 1.0f, blockW, sh, Color::hex(kKeys[k].c[s], alpha));
                if (s > 0) {
                    r.drawRect(kx + s * blockW - 0.5f, ky + 1.0f, 1.0f, sh, Color::rgba(0.02f, 0.06f, 0.12f, 0.55f * alpha));
                }
            }
            r.drawRoundedRect(kx, ky + 1.0f, sw, sh, 3.0f,
                              Color::rgba(0,0,0,0), Color::rgba(0,0,0,0),
                              1.0f, Color::rgba(1, 1, 1, 0.42f * alpha));
            kx += sw + 16.0f;
        }
    } else {
        TextStyle kSt;
        kSt.font = FontId::InterstateBold;
        kSt.size = 24;
        kSt.color = Color::hex(0x94a3b8, alpha);
        tr.drawText(r, leftLbl, 180.0f, 172.0f, kSt);
        float lw = tr.measureWidth(leftLbl, FontId::InterstateBold, 24);
        TextureHandle leg = assets.getTexture(legendImg);
        if (leg.valid()) {
            r.drawTexture(leg.tex, 192.0f + lw, 174.0f, 280.0f, 24.0f, Color::rgba(1, 1, 1, alpha), 0, 0, 1, 1, 4.0f);
        }
        tr.drawText(r, rightLbl, 484.0f + lw, 172.0f, kSt);
    }

    // Region / live indicator on right with pulsing broadcast live beacon + frame scrubber
    int fIdx = 0, fTot = 0;
    int64_t fEpoch = 0;
    radar_.getLoopProgress(fIdx, fTot, fEpoch);
    std::string rightTxt = loopLbl;
    if (fTot > 1 && fEpoch > 0) {
        std::string hhmm = formatLocalHHMM(fEpoch);
        if (!hhmm.empty()) rightTxt += "  •  " + hhmm;
    }

    TextStyle lpSt;
    lpSt.font = FontId::InterstateBold;
    lpSt.size = 24;
    lpSt.color = Color::hex(0x38bdf8, alpha);
    lpSt.align = TextAlign::Right;
    float rw = tr.measureWidth(rightTxt, FontId::InterstateBold, 24);
    tr.drawText(r, rightTxt, 1555.0f, 171.0f, lpSt);

    // Pulsing live dot just left of the live label
    float livePulse = 0.45f + 0.55f * (0.5f + 0.5f * std::sin(totalTimeSec_ * 4.0f));
    float dotX = 1555.0f - rw - 16.0f;
    float dotY = 183.0f;
    r.drawRadialGlow(dotX, dotY, 10.0f, 10.0f,
                     Color::hex(0x38bdf8, 0.40f * livePulse * alpha), Color::hex(0x38bdf8, 0.0f));
    r.drawCircle(dotX, dotY, 4.5f, Color::hex(0x38bdf8, (0.65f + 0.35f * livePulse) * alpha));

    // Sleek broadcast frame-progress bar in top-right of banner when loop frames are loaded
    if (fTot > 1) {
        float barW = 160.0f;
        float barX = 1555.0f - barW;
        float barY = 112.0f;
        float segGap = 4.0f;
        float segW = (barW - segGap * (fTot - 1)) / static_cast<float>(fTot);
        for (int s = 0; s < fTot; ++s) {
            bool active = (s <= fIdx);
            bool current = (s == fIdx);
            Color c = current ? Color::hex(0x00e5ff, alpha)
                    : active  ? Color::hex(0x38bdf8, 0.55f * alpha)
                              : Color::rgba(1.0f, 1.0f, 1.0f, 0.14f * alpha);
            r.drawRoundedRect(barX + s * (segW + segGap), barY, segW, 5.0f, 2.5f, c, c);
        }
    }
}

void SlideEngine::renderBulletin(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                 const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, true);
    renderHeader(r, tr, "Bulletin météo", alpha);

    // ECCC logo top-right
    TextureHandle eccc = assets.getTexture("images/2026/ecccLogo.png");
    if (!eccc.valid()) eccc = assets.getTexture("images/2026/ecccLogo.svg", 680, 42);
    if (eccc.valid()) {
        r.drawTexture(eccc.tex, 1620.0f - 144.0f - 640.0f, 84.0f, 640.0f, 42.0f, Color::rgba(1, 1, 1, alpha));
    }

    renderBox(r, assets, "nws_headlines_box.png", 113.4f, 172.8f, 1397.25f, 610.0f, alpha, true);

    TextStyle bhSt;
    bhSt.font = FontId::InterstateBlack;
    bhSt.size = 36;
    bhSt.color = Color::hex(0xf87171, alpha);
    tr.drawText(r, "ENVIRONNEMENT CANADA", 256.0f, 193.0f, bhSt);

    if (snap.activeAlerts.empty()) return;
    const auto& al = snap.activeAlerts[static_cast<size_t>(curSlide_.pageIdx) % snap.activeAlerts.size()];

    bool sev = weather_.isAlertSevere(al.name, al.color);
    float y = 255.0f;

    TextStyle titleSt;
    titleSt.font = FontId::InterstateBlack;
    titleSt.size = 44;
    titleSt.color = sev ? Color::hex(0xff4d4d, alpha) : Color::hex(0xffe066, alpha);
    titleSt.glow = true;
    titleSt.glowColor = sev ? Color::rgba(1.0f, 0.2f, 0.2f, 0.45f) : Color::rgba(1.0f, 0.85f, 0.2f, 0.35f);
    tr.drawTextEllipsis(r, TextRenderer::toUpperFr(al.name), 150.0f, y, 1320.0f, titleSt);
    y += 56.0f;

    if (!al.headline.empty()) {
        TextStyle hlSt;
        hlSt.font = FontId::InterstateBold;
        hlSt.size = 30;
        hlSt.color = Color::rgba(1, 1, 1, alpha);
        tr.drawTextEllipsis(r, al.headline, 150.0f, y, 1320.0f, hlSt);
        y += 40.0f;
    }

    if (!al.area.empty()) {
        TextStyle areaSt;
        areaSt.font = FontId::InterstateBold;
        areaSt.size = 28;
        areaSt.color = Color::hex(0x9fe2ff, alpha);
        tr.drawTextEllipsis(r, "Secteurs : " + al.area, 150.0f, y, 1320.0f, areaSt);
        y += 42.0f;
    }

    bool compact = al.description.size() > 320;
    TextStyle descSt;
    descSt.font = FontId::InterstateRegular;
    descSt.size = compact ? 26 : 30;
    descSt.color = Color::hex(0xf5f5f5, alpha);
    tr.drawTextWrapped(r, al.description, 150.0f, y, 1320.0f, compact ? 34.0f : 40.0f, compact ? 10 : 8, descSt);
}

void SlideEngine::renderBulletinMap(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                    const WeatherSnapshot& snap, float alpha) {
    radar_.render(r, tr, assets, lastDtSec_, totalTimeSec_);
    if (snap.activeAlerts.empty()) return;
    const auto& al = snap.activeAlerts[static_cast<size_t>(curSlide_.pageIdx) % snap.activeAlerts.size()];

    // Top glass alert banner (top: 64, left: 72, w: 1476, h: 112)
    if (cfg_.appearance.is2027()) {
        r.captureGlassBackdrop();
        r.drawDropShadow(72.0f, 64.0f, 1476.0f, 112.0f, 18.0f, 24.0f, 10.0f, 0.42f * alpha);
        r.drawHorizonGlassPanel(72.0f, 64.0f, 1476.0f, 112.0f, 18.0f,
                                totalTimeSec_, alpha, true, 27.0f, 140.0f);
    } else {
        r.drawRoundedRect(72.0f, 64.0f, 1476.0f, 112.0f, 18.0f,
                          Color::rgba8(18, 10, 24, 225), Color::rgba8(34, 12, 22, 235),
                          2.0f, Color::hex(0xef4444, 0.75f * alpha));
        r.drawGlassOverlay(72.0f, 64.0f, 1476.0f, 112.0f, 18.0f, totalTimeSec_, alpha, true);
    }

    // Icon box "!"
    r.drawRoundedRect(96.0f, 84.0f, 72.0f, 72.0f, 15.0f,
                      Color::hex(0xef4444, alpha), Color::hex(0x991b1b, alpha),
                      2.0f, Color::rgba(1, 1, 1, 0.85f * alpha));
    TextStyle bangSt;
    bangSt.font = FontId::InterstateBlack;
    bangSt.size = 48;
    bangSt.align = TextAlign::Center;
    bangSt.color = Color::rgba(1, 1, 1, alpha);
    tr.drawText(r, "!", 132.0f, 94.0f, bangSt);

    TextStyle tSt;
    tSt.font = FontId::InterstateBlack;
    tSt.size = 40;
    tSt.color = Color::rgba(1, 1, 1, alpha);
    tr.drawText(r, "AVERTISSEMENTS EN VIGUEUR", 190.0f, 82.0f, tSt);

    TextStyle subSt;
    subSt.font = FontId::InterstateBold;
    subSt.size = 24;
    subSt.color = Color::hex(0xf1f5f9, alpha);
    tr.drawTextEllipsis(r, "Secteur : " + (al.area.empty() ? al.cityName : al.area), 190.0f, 132.0f, 1020.0f, subSt);

    // 6 pulsing red status indicator blocks on right
    for (int i = 0; i < 6; ++i) {
        float pulse = 0.35f + 0.65f * (0.5f + 0.5f * std::sin(totalTimeSec_ * 3.5f - i * 0.5f));
        r.drawRoundedRect(1360.0f + i * 24.0f, 96.0f, 14.0f, 48.0f, 3.0f,
                          Color::hex(0xef4444, pulse * alpha), Color::hex(0xb91c1c, pulse * alpha));
    }

    // Subbar (top: 190, left: 72, w: 1476, h: 50)
    TextureHandle eccc = assets.getTexture("images/2026/ecccLogo.png");
    if (eccc.valid()) {
        r.drawTexture(eccc.tex, 72.0f, 194.0f, 480.0f, 38.0f, Color::rgba(1, 1, 1, alpha));
    }

    float pillW = std::min(620.0f, tr.measureWidth(al.name, FontId::InterstateBold, 24) + 74.0f);
    float px = 1548.0f - pillW;
    r.drawRoundedRect(px, 190.0f, pillW, 44.0f, 22.0f,
                      Color::rgba8(8, 22, 48, 220), Color::rgba8(6, 15, 34, 230),
                      1.5f, Color::hex(0x00d2ff, 0.7f * alpha));
    r.drawRoundedRect(px + 14.0f, 201.0f, 22.0f, 22.0f, 5.0f,
                      al.severe ? Color::hex(0xef4444) : Color::hex(0xeab308),
                      al.severe ? Color::hex(0xef4444) : Color::hex(0xeab308));
    TextStyle legSt;
    legSt.font = FontId::InterstateBold;
    legSt.size = 24;
    legSt.color = Color::rgba(1, 1, 1, alpha);
    tr.drawTextEllipsis(r, al.name, px + 46.0f, 199.0f, pillW - 60.0f, legSt);
}

void SlideEngine::renderEnvironmentCanada(GLRenderer& r, TextRenderer& tr, AssetManager& assets, float alpha) {
    renderBackground(r, assets, false);
    renderHeader(r, tr, "Source des données", alpha);
    renderBox(r, assets, "environment_canada_box.png", 113.4f, 172.8f, 1397.25f, 681.75f, alpha);

    float cx = 810.0f;

    // Official badge pill
    if (cfg_.appearance.is2027()) {
        r.drawRadialGlow(cx, 304.0f, 220.0f, 44.0f,
                         Color::hex(0x38bdf8, 0.22f * alpha), Color::hex(0x38bdf8, 0.0f));
        r.drawHorizonInsetCard(cx - 170.0f, 280.0f, 340.0f, 48.0f, 24.0f, totalTimeSec_, 0.0f, alpha, true, false);
    } else {
        r.drawRoundedRect(cx - 170.0f, 280.0f, 340.0f, 48.0f, 24.0f,
                          Color::rgba(0.05f, 0.65f, 0.91f, 0.22f * alpha),
                          Color::rgba(0.05f, 0.65f, 0.91f, 0.22f * alpha),
                          1.5f, Color::hex(0x38bdf8, 0.65f * alpha));
    }
    TextStyle bSt;
    bSt.font = FontId::InterstateBlack;
    bSt.size = 24;
    bSt.align = TextAlign::Center;
    bSt.color = Color::hex(0x38bdf8, alpha);
    tr.drawText(r, "SOURCE OFFICIELLE", cx, 291.0f, bSt);

    TextStyle tSt;
    tSt.font = FontId::InterstateBlack;
    tSt.size = 44;
    tSt.align = TextAlign::Center;
    tSt.color = Color::rgba(1, 1, 1, alpha);
    tSt.glow = true;
    tr.drawText(r, "ENVIRONNEMENT ET CHANGEMENT CLIMATIQUE CANADA", cx, 360.0f, tSt);

    TextStyle subSt;
    subSt.font = FontId::InterstateBold;
    subSt.size = 30;
    subSt.align = TextAlign::Center;
    subSt.color = Color::hex(0x94a3b8, alpha);
    tr.drawText(r, "Environment and Climate Change Canada", cx, 422.0f, subSt);

    // Cyan gradient divider
    r.drawGradientRect(cx - 160.0f, 482.0f, 160.0f, 3.0f,
                       Color::rgba(0, 0.85f, 1, 0), Color::hex(0x00e5ff, alpha),
                       Color::rgba(0, 0.85f, 1, 0), Color::hex(0x00e5ff, alpha));
    r.drawGradientRect(cx, 482.0f, 160.0f, 3.0f,
                       Color::hex(0x00e5ff, alpha), Color::rgba(0, 0.85f, 1, 0),
                       Color::hex(0x00e5ff, alpha), Color::rgba(0, 0.85f, 1, 0));
    if (cfg_.appearance.is2027()) {
        float pulse = 0.6f + 0.4f * std::sin(totalTimeSec_ * 2.2f);
        float beamOff = std::sin(totalTimeSec_ * 1.4f) * 90.0f;
        r.drawRadialGlow(cx + beamOff, 483.5f, 64.0f, 10.0f,
                         Color::hex(0xf8fafc, 0.55f * pulse * alpha), Color::hex(0x38bdf8, 0.0f));
    }

    TextStyle dSt;
    dSt.font = FontId::InterstateRegular;
    dSt.size = 30;
    dSt.align = TextAlign::Center;
    dSt.color = Color::hex(0xe2e8f0, alpha);
    tr.drawTextWrapped(r, "Données météorologiques, observations en temps réel, prévisions, imagerie radar "
                          "et avertissements officiels fournis par le Service météorologique du Canada (GeoMet).",
                       cx, 520.0f, 1080.0f, 48.0f, 4, dSt);

    TextStyle fSt;
    fSt.font = FontId::InterstateRegular;
    fSt.size = 24;
    fSt.align = TextAlign::Center;
    fSt.color = Color::hex(0x64748b, alpha);
    tr.drawText(r, "meteo.gc.ca • weather.gc.ca • Gouvernement du Canada  |  Rendu natif C++ SDL2 / OpenGL", cx, 775.0f, fSt);
}

void SlideEngine::renderSapphireLDLBackdrop(GLRenderer& r) const {
    // 1. Main 1620x135 glass bar at y = 945..1080 with broadcast top-edge specular sheen
    r.drawGradientRect(0.0f, 945.0f, GLRenderer::LOGICAL_W, 135.0f,
                       Color::rgba8(10, 26, 58, 250), Color::rgba8(10, 26, 58, 250),
                       Color::rgba8(6, 15, 33, 252),  Color::rgba8(6, 15, 33, 252));
    r.drawRect(0.0f, 945.0f, GLRenderer::LOGICAL_W, 2.5f, Color::hex(0x00d2ff));
    r.drawRect(0.0f, 947.5f, GLRenderer::LOGICAL_W, 1.5f, Color::rgba(0.0f, 0.82f, 1.0f, 0.22f));

    // Traveling broadcast light glint along the LDL top cyan hairline
    {
        float cyc = std::fmod(totalTimeSec_, 7.0f) / 7.0f;
        float gx = -240.0f + cyc * (GLRenderer::LOGICAL_W + 480.0f);
        r.drawGradientRect(gx - 180.0f, 944.5f, 180.0f, 3.5f,
                           Color::rgba(0.5f, 0.95f, 1.0f, 0.0f), Color::rgba(1.0f, 1.0f, 1.0f, 0.85f),
                           Color::rgba(0.5f, 0.95f, 1.0f, 0.0f), Color::rgba(1.0f, 1.0f, 1.0f, 0.85f));
        r.drawGradientRect(gx, 944.5f, 180.0f, 3.5f,
                           Color::rgba(1.0f, 1.0f, 1.0f, 0.85f), Color::rgba(0.5f, 0.95f, 1.0f, 0.0f),
                           Color::rgba(1.0f, 1.0f, 1.0f, 0.85f), Color::rgba(0.5f, 0.95f, 1.0f, 0.0f));
    }

    // Subtle 2px slide progress bar tucked neatly right above the LDL border
    if (curSlide_.durationSec > 0.5f) {
        float prog = std::clamp(curSlide_.elapsedSec / curSlide_.durationSec, 0.0f, 1.0f);
        r.drawGradientRect(0.0f, 943.0f, GLRenderer::LOGICAL_W * prog, 2.0f,
                           Color::rgba(0.0f, 0.72f, 1.0f, 0.15f), Color::rgba(0.45f, 0.96f, 1.0f, 0.78f),
                           Color::rgba(0.0f, 0.72f, 1.0f, 0.15f), Color::rgba(0.45f, 0.96f, 1.0f, 0.78f));
    }

    // 2. Top floating tabs aligned cleanly to the right edge (y = 905..945)
    // Temperature tab (x = 1442..1592, 150x40)
    r.drawDropShadow(1442.0f, 905.0f, 150.0f, 40.0f, 6.0f, 10.0f, 4.0f, 0.35f);
    r.drawRoundedRect(1442.0f, 905.0f, 150.0f, 40.0f, 6.0f,
                      Color::rgba8(10, 26, 58, 238), Color::rgba8(6, 15, 33, 248),
                      1.5f, Color::hex(0x00d2ff));
    r.drawDropShadow(1252.0f, 905.0f, 180.0f, 40.0f, 6.0f, 10.0f, 4.0f, 0.35f);
    r.drawRoundedRect(1252.0f, 905.0f, 180.0f, 40.0f, 6.0f,
                      Color::rgba8(10, 26, 58, 238), Color::rgba8(6, 15, 33, 248),
                      1.5f, Color::hex(0x00d2ff));
}

void SlideEngine::renderBlueLDL(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap) {
    const bool horizon = cfg_.appearance.is2027();
    const auto sky = Color::hex(0x38bdf8);
    const auto white = Color::hex(0xf8fafc);
    if (horizon) {
        float slideProg = (curSlide_.durationSec > 0.5f)
            ? std::clamp(curSlide_.elapsedSec / curSlide_.durationSec, 0.0f, 1.0f) : 0.0f;
        r.drawHorizonLDLGlass(901.0f, 179.0f, totalTimeSec_, slideProg, false);
        float livePulse = 0.68f + 0.32f * std::sin(totalTimeSec_ * 2.4f);
        r.drawRect(1390, 903, 130, 42, sky.withAlpha(0.18f + 0.12f * livePulse));
        r.drawRadialGlow(1455.0f, 924.0f, 58.0f, 22.0f, sky.withAlpha(0.24f * livePulse), sky.withAlpha(0.0f));
        for (float x : {1252, 1390, 1520}) r.drawRect(x, 903, 1, 42, sky.withAlpha(0.6f));
        TextStyle live;
        live.size = 18;
        live.color = white;
        live.align = TextAlign::Center;
        live.shadow = false;
        tr.drawText(r, "EN DIRECT", 1455, 912, live);
    } else {
        renderSapphireLDLBackdrop(r);
    }
    TextStyle tabTemp;
    tabTemp.font = FontId::InterstateBlackCn;
    tabTemp.size = 30;
    tabTemp.align = TextAlign::Center;
    tabTemp.color = Color::rgba(1, 1, 1, 1);
    tr.drawText(r, (snap.current.hasTemp ? std::to_string(snap.current.temp) : "--") + "°",
                horizon ? 1570 : 1517, horizon ? 908 : 910, tabTemp);

    // Clock tab (x = 1252..1432, 180x40)
    std::string ampm;
    std::string clk = formatClock12h(ampm);
    TextStyle clkSt;
    clkSt.font = FontId::InterstateBold;
    clkSt.size = 26;
    clkSt.color = Color::rgba(1, 1, 1, 1);
    float cw = tr.measureWidth(clk, FontId::InterstateBold, 26);
    float aw = tr.measureWidth(ampm, FontId::InterstateBold, 17);
    float cx0 = 1252.0f + ((horizon ? 138 : 180) - (cw + 6.0f + aw)) * 0.5f;
    tr.drawText(r, clk, cx0, 912.0f, clkSt);
    TextStyle apSt = clkSt;
    apSt.size = 17;
    apSt.color = Color::hex(0x38bdf8);
    tr.drawText(r, ampm, cx0 + cw + 6.0f, 919.0f, apSt);

    // Data Updated timestamp (right-aligned just left of clock tab)
    std::string updText = (horizon ? "MAJ : " : "Mise à jour | ") + snap.lastUpdatedStr;
    TextStyle updSt;
    updSt.font = FontId::InterstateRegular;
    updSt.size = 17;
    updSt.align = TextAlign::Right;
    updSt.color = snap.fetchError ? Color::hex(0xfca5a5) : Color::hex(0xcbd5e1);
    tr.drawText(r, updText, 1236.0f, 916.0f, updSt);

    // 2b. Circulation scrolling ticker bar on top-left of LDL (y = 905..945, without touching update time / clock / temp)
    if (cfg_.appearance.circulationVisible) {
        float updW = tr.measureWidth(updText, FontId::InterstateRegular, 17);
        float barX = 28.0f;
        float barRight = std::min(1020.0f, 1236.0f - updW - 22.0f);
        float barW = barRight - barX;

        if (barW >= 260.0f) {
            // Matching sapphire glass bar sitting cleanly on top of LDL
            if (!horizon) {
                r.drawDropShadow(barX, 905.0f, barW, 40.0f, 6.0f, 10.0f, 4.0f, 0.35f);
                r.drawRoundedRect(barX, 905.0f, barW, 40.0f, 6.0f,
                                  Color::rgba8(10, 26, 58, 238), Color::rgba8(6, 15, 33, 248),
                                  1.5f, Color::hex(0x00d2ff));
            }

            // Left "CIRCULATION" subtle sapphire-slate glass badge (replaces loud orange)
            const std::string badgeLabel = horizon ? "INFO ROUTIÈRE" : "CIRCULATION";
            float lblW = tr.measureWidth(badgeLabel, FontId::InterstateBlack, 17);
            float badgeX = barX + 4.0f;
            float badgeY = 909.0f;
            float badgeW = lblW + 34.0f;
            float badgeH = 32.0f;
            if (!horizon) r.drawRoundedRect(badgeX, badgeY, badgeW, badgeH, 4.0f,
                              Color::rgba8(22, 54, 96, 224), Color::rgba8(14, 34, 66, 236),
                              1.0f, Color::hex(0x38bdf8, 0.50f));
            // Subtle breathing slate-cyan live status dot inside the badge
            float cPulse = 0.55f + 0.45f * std::sin(totalTimeSec_ * 2.2f);
            r.drawCircle(badgeX + 12.0f, badgeY + badgeH * 0.5f, 3.6f,
                         Color::hex(0x7dd3fc, 0.65f + 0.35f * cPulse));

            TextStyle bSt;
            bSt.font = FontId::InterstateBlack;
            bSt.size = 17;
            bSt.align = TextAlign::Left;
            bSt.color = Color::hex(0xdbeafe);
            bSt.shadow = false;
            tr.drawText(r, badgeLabel, badgeX + 22.0f, 916.0f, bSt);

            // Rebuild cached ticker string only when snapshot circulation state updates
            if (circCacheEpochMs_ != snap.lastUpdatedEpochMs ||
                circCacheCount_ != snap.circulationItems.size() ||
                circCacheReady_ != snap.ready ||
                circCacheOk_ != snap.circulationFetchedOk ||
                circTickerText_.empty()) {
                circCacheEpochMs_ = snap.lastUpdatedEpochMs;
                circCacheCount_ = snap.circulationItems.size();
                circCacheReady_ = snap.ready;
                circCacheOk_ = snap.circulationFetchedOk;

                std::string joined;
                if (!snap.circulationItems.empty()) {
                    for (size_t i = 0; i < snap.circulationItems.size(); ++i) {
                        if (i > 0) joined += "   •   ";
                        joined += snap.circulationItems[i];
                    }
                } else if (!snap.ready) {
                    joined = "Chargement de l'info circulation (Québec 511)...";
                } else if (snap.circulationFetchedOk) {
                    joined = "Aucune entrave majeure signalée sur les axes surveillés — Québec 511";
                } else {
                    joined = "Info circulation Québec 511 temporairement indisponible";
                }

                if (joined != circTickerText_) {
                    circTickerText_ = std::move(joined);
                    circTickerWidth_ = tr.measureWidth(circTickerText_, FontId::InterstateBold, 21);
                    if (circScrollX_ < -circTickerWidth_) {
                        circScrollX_ = 16.0f;
                    }
                }
            }

            // Clipped scrolling text area right of the badge
            float clipX = badgeX + badgeW + 10.0f;
            float clipW = (barX + barW - 12.0f) - clipX;
            if (clipW > 60.0f && !circTickerText_.empty()) {
                circLoopWidth_ = std::max(circTickerWidth_ + 96.0f, clipW + 48.0f);
                r.pushClip(clipX, 907.0f, clipW, 36.0f);
                TextStyle ctSt;
                ctSt.font = FontId::InterstateBold;
                ctSt.size = 21;
                ctSt.color = Color::hex(0xf1f5f9);
                ctSt.shadow = true;
                ctSt.shadowOffsetY = 2.0f;

                float drawX1 = clipX + circScrollX_;
                tr.drawText(r, circTickerText_, drawX1, 914.5f, ctSt);
                float drawX2 = drawX1 + circLoopWidth_;
                if (drawX2 < clipX + clipW + 24.0f) {
                    tr.drawText(r, circTickerText_, drawX2, 914.5f, ctSt);
                }
                r.popClip();
            }
        }
    }

    // 3. If custom message or marquee ad crawl is active, draw clipped crawl inside LDL
    if (customMsgActive_ || ldlShowingAd_) {
        const std::string& txt = customMsgActive_ ? customMsgText_ : ldlCrawlText_;
        float& cx = customMsgActive_ ? customMsgX_ : ldlCrawlX_;
        r.pushClip(28.0f, 956.0f, 1564.0f, 112.0f);
        TextStyle crSt;
        crSt.font = FontId::InterstateBold;
        crSt.size = 48;
        crSt.color = customMsgActive_ ? Color::hex(0xffd15c) : Color::rgba(1, 1, 1, 1);
        tr.drawText(r, txt, cx, 984.0f, crSt);
        r.popClip();

        float tw = tr.measureWidth(txt, FontId::InterstateBold, 48);
        if (cx + tw < 20.0f) {
            if (customMsgActive_) customMsgActive_ = false;
            else ldlShowingAd_ = false;
        }
        return;
    }

    // 4. Observations display (cycles mainCity + Quebec eightCities every 8s)
    CityObsSummary disp;
    size_t totalCities = 1 + snap.eightCities.size();
    size_t sel = ldlCityIdx_ % std::max<size_t>(1, totalCities);
    if (sel == 0 || snap.eightCities.empty()) {
        disp.displayName = snap.current.cityName.empty() ? cfg_.mainCity.displayName : snap.current.cityName;
        disp.temp = snap.current.temp;
        disp.valid = snap.current.hasTemp;
        disp.iconCode = snap.current.iconCode;
        disp.condition = snap.current.condition;
        disp.windDir = snap.current.windDir;
        disp.windSpeed = snap.current.windSpeed;
        disp.gusts = snap.current.gusts;
        disp.humidity = snap.current.humidity;
        disp.dewpoint = snap.current.dewpoint;
        disp.pressure = snap.current.pressure;
        disp.visibility = snap.current.visibility;
        disp.feelsLike = snap.current.feelsLike;
        disp.feelsType = snap.current.feelsType;
        if (!snap.mainWeekAhead.empty()) {
            disp.high = snap.mainWeekAhead[0].high;
            disp.low = snap.mainWeekAhead[0].low;
            disp.hasHighLow = true;
        }
    } else {
        disp = snap.eightCities[sel - 1];
    }

    float fade = 1.0f;
    float ldlGlideY = 0.0f;
    if (ldlCityTimerSec_ < 0.25f) {
        float p = easeOutCubic(ldlCityTimerSec_ / 0.25f);
        fade = p;
        if (horizon) ldlGlideY = (1.0f - p) * 6.0f;
    } else if (ldlCityTimerSec_ > 7.80f) {
        float p = std::max(0.0f, (8.0f - ldlCityTimerSec_) / 0.20f);
        fade = p;
        if (horizon) ldlGlideY = -(1.0f - p) * 4.0f;
    }

    // Dynamic Primary Block (left-anchored at x = 28, no dead gaps)
    std::string upperCity = TextRenderer::toUpperFr(disp.displayName);
    int cityFontSz = tr.fitFontSize(upperCity, FontId::InterstateBlack, 48, horizon ? 18 : 26, horizon ? 260 : 300);
    float cityW = tr.measureWidth(upperCity, FontId::InterstateBlack, cityFontSz);
    TextStyle cSt;
    cSt.font = FontId::InterstateBlack;
    cSt.size = cityFontSz;
    cSt.color = horizon ? sky.withAlpha(fade) : Color::hex(0x00e5ff, fade);
    cSt.glow = !horizon;
    cSt.glowColor = Color::rgba(0.0f, 0.85f, 1.0f, 0.30f * fade);
    float cityY = (totalCities > 1 ? 978.0f : 986.0f) + (48 - cityFontSz) * 0.45f + ldlGlideY;
    if (horizon) {
        cityW = std::min(cityW, 260.0f);
        tr.drawTextEllipsis(r, upperCity, 28, cityY, 260, cSt);
    } else tr.drawText(r, upperCity, 28.0f, cityY, cSt);

    // Subtle city-rotation indicator dots under the city name
    if (totalCities > 1) {
        size_t dotCount = std::min<size_t>(totalCities, 12);
        for (size_t i = 0; i < dotCount; ++i) {
            bool active = (i == (sel % dotCount));
            float dx = 32.0f + static_cast<float>(i) * 14.0f;
            float dy = 1048.0f;
            r.drawCircle(dx, dy, active ? 4.2f : 3.0f,
                         active ? Color::hex(0x00e5ff, 0.95f) : Color::rgba(0.58f, 0.64f, 0.72f, 0.38f));
        }
    }

    // Weather icon (82x82, positioned dynamically right after city name)
    float iconX = 28.0f + std::max(cityW, 130.0f) + 20.0f;
    TextureHandle ldlIc = assets.getTexture(weather_.resolveIconPath(disp.iconCode, "ldl", "stills"));
    if (ldlIc.valid()) {
        r.drawTexture(ldlIc.tex, iconX, 971.0f, 82.0f, 82.0f, Color::rgba(1, 1, 1, fade));
    }

    // Temperature (64px bold condensed, tight to icon)
    float tempX = iconX + 82.0f + 14.0f;
    std::string tempStr = disp.valid ? (std::to_string(disp.temp) + "°") : "--";
    if (horizon && disp.valid) tempStr += cfg_.appearance.isMetric() ? "C" : "F";
    TextStyle tSt;
    tSt.font = FontId::InterstateBlackCn;
    tSt.size = 64;
    tSt.color = Color::rgba(1, 1, 1, fade);
    tr.drawText(r, tempStr, tempX, 976.0f, tSt);
    float tempW = tr.measureWidth(tempStr, FontId::InterstateBlackCn, 64);

    // Condition text (23px bold, vertically centered for 1 or 2 lines)
    float condX = tempX + tempW + 16.0f;
    std::string condUpper = TextRenderer::toUpperFr(disp.condition);
    float condMaxW = horizon ? std::min(215.0f, 740.0f - condX) : 215.0f;
    float singleCondW = tr.measureWidth(condUpper, FontId::InterstateBold, 23);
    TextStyle condSt;
    condSt.font = FontId::InterstateBold;
    condSt.size = 23;
    condSt.color = Color::hex(0xe2e8f0, fade);
    float condUsedW = 0.0f;
    if (horizon) {
        condSt.size = 20;
        condSt.shadow = false;
        tr.drawTextWrapped(r, condUpper, condX, 972, condMaxW, 24, 2, condSt);
        condUsedW = condMaxW;
        if (disp.valid) {
            condSt.font = FontId::InterstateRegular;
            condSt.color = white.withAlpha(0.75f * fade);
            tr.drawText(r, "Ressenti " + std::to_string(disp.feelsLike) + "°", condX, 1025, condSt);
        }
    } else if (singleCondW <= condMaxW) {
        tr.drawText(r, condUpper, condX, 999.0f, condSt);
        condUsedW = singleCondW;
    } else {
        tr.drawTextWrapped(r, condUpper, condX, 984.0f, condMaxW, 27.0f, 2, condSt);
        condUsedW = condMaxW;
    }

    // Dynamic vertical divider (clamped so metrics panel always fills 812..992px cleanly)
    float divX = std::clamp(condX + condUsedW + 18.0f, 580.0f, 760.0f);
    r.drawRect(divX, 956.0f, 2.0f, 112.0f, Color::rgba(0.0f, 0.82f, 1.0f, 0.52f * fade));

    // Full-width, full-height 2-row metrics glass panel (panelX .. 1592, y = 956..1068)
    float panelX = divX + 16.0f;
    float panelW = 1592.0f - panelX;
    if (!horizon) r.drawRoundedRect(panelX, 956.0f, panelW, 112.0f, 8.0f,
                      Color::rgba8(12, 34, 72, static_cast<int>(118 * fade)),
                      Color::rgba8(6, 18, 42, static_cast<int>(138 * fade)),
                      1.0f, Color::rgba(0.0f, 0.82f, 1.0f, 0.24f * fade));
    // Subtle horizontal separator between Row 1 and Row 2
    r.drawRect(panelX + 14.0f, 1012.0f, panelW - 28.0f, 1.0f, Color::rgba(0.0f, 0.82f, 1.0f, 0.22f * fade));

    bool metric = cfg_.appearance.isMetric();
    struct MetricCell {
        std::string lbl;
        std::string val;
        float weight;
    };

    auto drawMetricRow = [&](float rowTop, float rowH, const std::vector<MetricCell>& cells) {
        float totalWeight = 0.0f;
        for (const auto& c : cells) totalWeight += c.weight;
        if (totalWeight <= 0.0f) return;

        float curX = panelX;
        for (size_t i = 0; i < cells.size(); ++i) {
            float cellW = panelW * (cells[i].weight / totalWeight);
            if (i > 0) {
                r.drawRect(curX, rowTop + 9.0f, 1.0f, rowH - 18.0f, Color::rgba(0.0f, 0.82f, 1.0f, 0.24f * fade));
            }

            int lblSz = horizon ? 18 : 20;
            int valSz = horizon ? 26 : 29;
            float gap = 10.0f;
            float availW = cellW - 22.0f;
            float lw = tr.measureWidth(cells[i].lbl, FontId::InterstateBold, lblSz);
            float vw = tr.measureWidth(cells[i].val, FontId::InterstateBlackCn, valSz);
            if (lw + gap + vw > availW) {
                valSz = tr.fitFontSize(cells[i].val, FontId::InterstateBlackCn, 29, 19, std::max(40.0f, availW - lw - gap));
                vw = tr.measureWidth(cells[i].val, FontId::InterstateBlackCn, valSz);
                if (lw + gap + vw > availW) {
                    lblSz = 17;
                    lw = tr.measureWidth(cells[i].lbl, FontId::InterstateBold, lblSz);
                    valSz = tr.fitFontSize(cells[i].val, FontId::InterstateBlackCn, 27, 17, std::max(40.0f, availW - lw - gap));
                    vw = tr.measureWidth(cells[i].val, FontId::InterstateBlackCn, valSz);
                }
            }

            if (horizon && lw + gap + vw > availW) {
                lblSz = tr.fitFontSize(cells[i].lbl, FontId::InterstateBold, lblSz, 12, availW - gap - vw);
                lw = tr.measureWidth(cells[i].lbl, FontId::InterstateBold, lblSz);
            }
            float contentW = lw + gap + vw;
            float startX = curX + std::max(11.0f, (cellW - contentW) * 0.5f);
            float valY = rowTop + (rowH - static_cast<float>(valSz)) * 0.5f - 1.0f;
            float lblY = rowTop + (rowH - static_cast<float>(lblSz)) * 0.5f + 1.0f;

            TextStyle lh;
            lh.font = FontId::InterstateBold;
            lh.size = lblSz;
            lh.color = horizon ? white.withAlpha(0.72f * fade) : Color::hex(0x38bdf8, fade);
            lh.shadow = !horizon;
            tr.drawText(r, cells[i].lbl, startX, lblY, lh);

            TextStyle lv;
            lv.font = FontId::InterstateBlackCn;
            lv.shadow = !horizon;
            lv.size = valSz;
            lv.color = Color::rgba(1, 1, 1, fade);
            tr.drawText(r, cells[i].val, startX + lw + gap, valY, lv);

            curX += cellW;
        }
    };

    std::string wStr = !disp.valid ? "--"
        : (disp.windSpeed == 0 || disp.windDir == "Calme")
            ? "Calme" : (disp.windDir + " " + std::to_string(disp.windSpeed) + (metric ? " km/h" : " mph"));
    if (disp.valid && disp.gusts > disp.windSpeed && disp.gusts > 0) {
        wStr += " RAF. " + std::to_string(disp.gusts);
    }

    MetricCell feels{TextRenderer::toUpperFr(disp.feelsType), disp.valid ? (std::to_string(disp.feelsLike) + "°") : "--", horizon ? 1.35f : 1.0f};
    MetricCell pressure{"PRESSION", disp.valid ? (disp.pressure + (metric ? " kPa" : " inHg")) : "--", 1.35f};
    MetricCell wind{"VENT", wStr, 1.65f};
    MetricCell humidity{"HUMIDITÉ", disp.valid ? (std::to_string(disp.humidity) + "%") : "--", 1.0f};
    std::vector<MetricCell> row1 = {
        horizon ? wind : feels, horizon ? humidity : wind, horizon ? pressure : humidity
    };

    // Row 2 (y = 1012..1068)
    std::vector<MetricCell> row2 = {
        horizon ? feels : pressure,
        {"PND.ROSÉE", disp.valid ? (std::to_string(disp.dewpoint) + "°") : "--", 0.90f},
        {"VISIBILITÉ", disp.valid ? (disp.visibility + (metric ? " KM" : " MI")) : "--", 1.05f}
    };
    if (disp.valid && disp.hasHighLow) {
        row2.push_back({"MAX/MIN", std::to_string(disp.high) + "° / " + std::to_string(disp.low) + "°", 1.10f});
    }
    drawMetricRow(956.0f, 56.0f, row1);
    drawMetricRow(1012.0f, 56.0f, row2);
}

void SlideEngine::renderAlertCrawlLDL(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap) {
    if (snap.activeAlerts.empty()) return;
    const auto& al = snap.activeAlerts[alertCrawlIdx_ % snap.activeAlerts.size()];
    bool sev = weather_.isAlertSevere(al.name, al.color);

    // 1620x278 emergency alert template (Warning.png or Advisory.png)
    TextureHandle tmpl = assets.getTexture(sev ? "images/Warning.png" : "images/Advisory.png");
    if (cfg_.appearance.is2027()) {
        float slideProg = (curSlide_.durationSec > 0.5f)
            ? std::clamp(curSlide_.elapsedSec / curSlide_.durationSec, 0.0f, 1.0f) : 0.0f;
        r.drawHorizonLDLGlass(954.0f, 126.0f, totalTimeSec_, slideProg, sev, false);
        Color hdrCol = Color::hex(sev ? 0xe11d48 : 0x38bdf8);
        r.drawRect(0, 897, 1620, 57, hdrCol);
        float shX = std::fmod(totalTimeSec_ * 420.0f, 2000.0f) - 260.0f;
        r.drawGradientRect(shX, 897.0f, 260.0f, 57.0f,
                           Color::rgba(1, 1, 1, 0.0f), Color::rgba(1, 1, 1, 0.20f),
                           Color::rgba(1, 1, 1, 0.0f), Color::rgba(1, 1, 1, 0.20f));
        r.drawGradientRect(shX + 260.0f, 897.0f, 260.0f, 57.0f,
                           Color::rgba(1, 1, 1, 0.20f), Color::rgba(1, 1, 1, 0.0f),
                           Color::rgba(1, 1, 1, 0.20f), Color::rgba(1, 1, 1, 0.0f));
        r.drawRect(0, 954, 1620, 2, hdrCol.withAlpha(0.9f));
    } else if (tmpl.valid()) {
        r.drawTexture(tmpl.tex, 0.0f, 802.0f, GLRenderer::LOGICAL_W, 278.0f);
    } else {
        r.drawRect(0.0f, 802.0f, GLRenderer::LOGICAL_W, 92.0f, sev ? Color::hex(0xb91c1c) : Color::hex(0xeab308));
        r.drawRect(0.0f, 894.0f, GLRenderer::LOGICAL_W, 186.0f, Color::hex(0x0c0c0c));
    }

    // Cache formatted crawl header, single-line message, and measured width per active alert
    std::string cacheKey = al.key + "|" + al.cityName + "|" + al.area;
    if (alertCrawlCacheKey_ != cacheKey) {
        alertCrawlCacheKey_ = cacheKey;
        alertCrawlHeader_ = TextRenderer::toUpperFr(al.name) + " — " + TextRenderer::toUpperFr(al.cityName);
        alertCrawlHeaderSz_ = tr.fitFontSize(alertCrawlHeader_, FontId::InterstateBlack, 34, 22, 910.0f);

        std::string flat;
        flat.reserve(al.area.size() + al.description.size() + 4);
        auto appendFlat = [&](const std::string& s) {
            bool prevSp = !flat.empty() && flat.back() == ' ';
            for (char c : s) {
                if (c == '\r' || c == '\n' || c == '\t') c = ' ';
                if (c == ' ') {
                    if (!prevSp) flat.push_back(' ');
                    prevSp = true;
                } else {
                    flat.push_back(c);
                    prevSp = false;
                }
            }
        };
        appendFlat(al.area);
        if (!al.area.empty() && !al.description.empty()) flat += " : ";
        appendFlat(al.description);
        alertCrawlMsg_ = TextRenderer::toUpperFr(flat);
        alertCrawlWidth_ = tr.measureWidth(alertCrawlMsg_, FontId::InterstateBold, 54);
    }

    // Header title auto-shrunk 34..22px and clipped cleanly before clock at x=1120
    TextStyle hSt;
    hSt.font = FontId::InterstateBlack;
    hSt.size = alertCrawlHeaderSz_;
    hSt.color = sev ? Color::rgba(1, 1, 1, 1) : Color::hex(0x171717);
    hSt.shadow = sev;
    tr.drawTextEllipsis(r, alertCrawlHeader_, 139.0f, 905.0f + (34 - alertCrawlHeaderSz_) * 0.35f, 920.0f, hSt);

    // Clock on alert bar
    std::string ampm;
    std::string clk = formatClock12h(ampm) + " " + ampm;
    TextStyle cSt;
    cSt.font = FontId::InterstateBold;
    cSt.size = 34;
    cSt.color = cfg_.appearance.is2027() ? hSt.color : Color::hex(0xe7e7e7);
    tr.drawText(r, clk, 1120.0f, 905.0f, cSt);

    // Scrolling alert crawl text at bottom (54px bold white)
    r.pushClip(0.0f, 960.0f, GLRenderer::LOGICAL_W, 110.0f);
    TextStyle crSt;
    crSt.font = FontId::InterstateBold;
    crSt.size = 54;
    crSt.color = Color::rgba(1, 1, 1, 1);
    tr.drawText(r, alertCrawlMsg_, alertCrawlX_, 990.0f, crSt);
    r.popClip();

    if (alertCrawlX_ + alertCrawlWidth_ < -40.0f) {
        alertCrawlIdx_ = (alertCrawlIdx_ + 1) % snap.activeAlerts.size();
        alertCrawlX_ = GLRenderer::LOGICAL_W + 40.0f;
        alertCrawlTonePlayed_ = false;
    }
}

void SlideEngine::renderLDL(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap) {
    if (!cfg_.appearance.ldlVisible) return;
    if (!snap.activeAlerts.empty()) {
        renderAlertCrawlLDL(r, tr, assets, snap);
    } else {
        renderBlueLDL(r, tr, assets, snap);
    }
}

void SlideEngine::renderColorBars(GLRenderer& r, TextRenderer& tr) {
    // SMPTE Top Bar (67% = 723.6px)
    static const uint32_t kTopCols[7] = {0xbfbfbf, 0xbfbf00, 0x00bfbf, 0x00bf00, 0xbf00bf, 0xbf0000, 0x0000bf};
    float colW = GLRenderer::LOGICAL_W / 7.0f;
    for (int i = 0; i < 7; ++i) {
        r.drawRect(i * colW, 0.0f, colW + 1.0f, 724.0f, Color::hex(kTopCols[i]));
    }
    // SMPTE Mid Bar (8% = 86.4px)
    static const uint32_t kMidCols[7] = {0x0000bf, 0x131313, 0xbf00bf, 0x131313, 0x00bfbf, 0x131313, 0xbfbfbf};
    for (int i = 0; i < 7; ++i) {
        r.drawRect(i * colW, 724.0f, colW + 1.0f, 86.0f, Color::hex(kMidCols[i]));
    }
    // SMPTE Bottom Bar (25% = 270px)
    float w1 = GLRenderer::LOGICAL_W * 0.142857f;
    r.drawRect(0,        810.0f, w1 + 1, 270.0f, Color::hex(0x00214c));
    r.drawRect(w1,       810.0f, w1 + 1, 270.0f, Color::hex(0xffffff));
    r.drawRect(w1 * 2,   810.0f, w1 + 1, 270.0f, Color::hex(0x32006a));
    r.drawRect(w1 * 3,   810.0f, w1 + 1, 270.0f, Color::hex(0x131313));
    float pw = GLRenderer::LOGICAL_W * 0.047619f;
    r.drawRect(w1 * 4,          810.0f, pw + 1, 270.0f, Color::hex(0x080808));
    r.drawRect(w1 * 4 + pw,     810.0f, pw + 1, 270.0f, Color::hex(0x131313));
    r.drawRect(w1 * 4 + pw * 2, 810.0f, pw + 1, 270.0f, Color::hex(0x1e1e1e));
    r.drawRect(w1 * 5,          810.0f, GLRenderer::LOGICAL_W - w1 * 5, 270.0f, Color::hex(0x131313));

    // Center ID Box (860x260 centered)
    float bx = (GLRenderer::LOGICAL_W - 860.0f) * 0.5f;
    float by = (GLRenderer::LOGICAL_H - 250.0f) * 0.5f;
    r.drawRoundedRect(bx, by, 860.0f, 250.0f, 10.0f,
                      Color::rgba8(0, 15, 45, 232), Color::rgba8(0, 10, 32, 240),
                      3.0f, Color::rgba(1, 1, 1, 1));

    TextStyle s1;
    s1.font = FontId::InterstateBlack;
    s1.size = 38;
    s1.align = TextAlign::Center;
    s1.letterSpacing = 2.0f;
    tr.drawText(r, "INTELLISTAR — QUÉBEC (C++ OPENGL)", 810.0f, by + 26.0f, s1);

    TextStyle s2;
    s2.font = FontId::InterstateBoldCn;
    s2.size = 24;
    s2.align = TextAlign::Center;
    s2.color = Color::hex(0xa8c7fa);
    tr.drawText(r, "SIGNAL D'ÉTALONNAGE & INITIALISATION", 810.0f, by + 78.0f, s2);

    r.drawRoundedRect(bx + 60.0f, by + 122.0f, 740.0f, 54.0f, 6.0f,
                      Color::rgba8(0, 0, 0, 145), Color::rgba8(0, 0, 0, 145));
    TextStyle s3;
    s3.font = FontId::InterstateBold;
    s3.size = 26;
    s3.align = TextAlign::Center;
    s3.color = Color::hex(0xfdd835);
    auto snap = weather_.snapshotPtr();
    tr.drawText(r, snap->ready ? "EN ATTENTE DE DIFFUSION — PRÊT" : "CHARGEMENT DES DONNÉES MÉTÉO ECCC...",
                810.0f, by + 135.0f, s3);

    TextStyle s4;
    s4.font = FontId::InterstateRegular;
    s4.size = 22;
    s4.align = TextAlign::Center;
    s4.color = Color::hex(0xcccccc);
    tr.drawText(r, formatIsoClock(), 810.0f, by + 196.0f, s4);
}

void SlideEngine::renderOfflineStandby(GLRenderer& r, TextRenderer& tr) {
    r.drawRect(0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(0, 0, 0, 1));
    float bx = (GLRenderer::LOGICAL_W - 760.0f) * 0.5f;
    float by = (GLRenderer::LOGICAL_H - 220.0f) * 0.5f;
    r.drawRoundedRect(bx, by, 760.0f, 220.0f, 14.0f,
                      Color::rgba8(12, 18, 28, 240), Color::rgba8(8, 12, 20, 245),
                      1.5f, Color::rgba(1, 1, 1, 0.14f));
    float pulse = 0.5f + 0.5f * std::sin(totalTimeSec_ * 3.0f);
    r.drawCircle(bx + 62.0f, by + 56.0f, 10.0f, Color::hex(0xf59e0b, 0.5f + 0.5f * pulse));

    TextStyle t1;
    t1.font = FontId::InterstateBlack;
    t1.size = 42;
    tr.drawText(r, "INTELLISTAR", bx + 90.0f, by + 34.0f, t1);

    TextStyle t2;
    t2.font = FontId::InterstateBold;
    t2.size = 28;
    t2.color = Color::hex(0xf59e0b);
    tr.drawText(r, "SIGNAL EN ATTENTE", bx + 90.0f, by + 98.0f, t2);

    TextStyle t3;
    t3.font = FontId::InterstateRegular;
    t3.size = 22;
    t3.color = Color::hex(0x94a3b8);
    tr.drawText(r, "Reconnexion automatique au serveur IntelliSTAR en cours...", bx + 90.0f, by + 148.0f, t3);
}

void SlideEngine::render(GLRenderer& r, TextRenderer& tr, AssetManager& assets) {
    std::lock_guard<std::mutex> lk(cmdMu_);

    if (mode_ == BroadcastMode::OfflineStandby) {
        renderOfflineStandby(r, tr);
        return;
    }
    if (mode_ == BroadcastMode::BootColorBars) {
        renderColorBars(r, tr);
        return;
    }

    auto snapPtr = weather_.snapshotPtr();
    const auto& snap = *snapPtr;
    const bool horizon = cfg_.appearance.is2027();
    const std::string& fn = curSlide_.fn;
    float alpha = horizon ? 1.0f : smoothFade(curSlide_.elapsedSec, curSlide_.durationSec);
    int rIdx = 0;

    if (horizon) {
        if (pendingTransitionSwap_) {
            r.swapSlideFBOs();
            transActive_ = true;
            transElapsedSec_ = 0.0f;
            pendingTransitionSwap_ = false;
        }
        r.beginSlidePass(Color::hex(0x0b253a, 1.0f));
    }

    if (fn == "currentConditions") {
        renderCurrentConditions(r, tr, assets, snap, alpha);
    } else if (fn == "nearbyCities" || fn == "eightCities") {
        renderNearbyCities(r, tr, assets, snap, alpha);
    } else if (fn == "regionalForecast") {
        renderCityGrid6(r, tr, assets, "Prévisions régionales", snap.regionalForecasts, alpha);
    } else if (fn == "canadaForecast") {
        renderCityGrid6(r, tr, assets, "Grandes Villes Canadiennes", snap.canadaCities, alpha);
    } else if (fn == "quebecCities" || fn == "quebecForecast") {
        renderCityGrid6(r, tr, assets, "Grandes Villes du Québec", snap.quebecCities, alpha);
    } else if (fn == "resortForecast") {
        renderCityGrid6(r, tr, assets, "Villégiature & Stations de Ski", snap.resortCities, alpha);
    } else if (fn == "localForecast" || fn == "dayDesc") {
        renderLocalForecast(r, tr, assets, snap, alpha);
    } else if (fn == "weekAhead") {
        renderWeekAhead(r, tr, assets, cfg_.mainCity.displayName, snap.mainWeekAhead, alpha);
    } else if (fn == "quebecWeekAhead") {
        if (!snap.quebecWeekAhead.empty()) {
            const auto& cwa = snap.quebecWeekAhead[static_cast<size_t>(curSlide_.pageIdx) % snap.quebecWeekAhead.size()];
            renderWeekAhead(r, tr, assets, cwa.cityName, cwa.days, alpha);
        } else {
            renderWeekAhead(r, tr, assets, cfg_.mainCity.displayName, snap.mainWeekAhead, alpha);
        }
    } else if (fn == "daypartForecast") {
        renderDaypartForecast(r, tr, assets, snap, alpha);
    } else if (fn == "airQuality") {
        renderAirQuality(r, tr, assets, snap, alpha);
    } else if (fn == "almanac") {
        renderAlmanac(r, tr, assets, snap, alpha);
    } else if (fn == "outdoorActivity") {
        renderOutdoorActivity(r, tr, assets, snap, alpha);
    } else if (fn == "mapCurrent") {
        renderStaticMap(r, tr, assets, snap, false, alpha);
    } else if (fn == "mapForecast") {
        renderStaticMap(r, tr, assets, snap, true, alpha);
    } else if (fn == "radarDoppler" || fn == "dopplerRadar" || fn == "canadaDoppler" || parseIndexedSlide(fn, "localDoppler", rIdx)) {
        renderRadarHudSlide(r, tr, assets, RadarLayerType::Radar, alpha);
    } else if (fn == "canadaSatellite" || fn == "cloudCover" || parseIndexedSlide(fn, "couvertureNuageuse", rIdx) || parseIndexedSlide(fn, "satellite", rIdx)) {
        renderRadarHudSlide(r, tr, assets, RadarLayerType::Satellite, alpha);
    } else if (fn == "canadaVents" || fn == "canadaWindMap" || parseIndexedSlide(fn, "carteVents", rIdx) || parseIndexedSlide(fn, "windMap", rIdx)) {
        renderRadarHudSlide(r, tr, assets, RadarLayerType::Wind, alpha);
    } else if (fn == "canadaNeigeAuSol" || fn == "snowCover" || parseIndexedSlide(fn, "neigeAuSol", rIdx)) {
        renderRadarHudSlide(r, tr, assets, RadarLayerType::Snow, alpha);
    } else if (fn == "bulletin") {
        renderBulletin(r, tr, assets, snap, alpha);
    } else if (fn == "bulletinMap" || fn == "alertMap") {
        renderBulletinMap(r, tr, assets, snap, alpha);
    } else if (fn == "environmentCanada") {
        renderEnvironmentCanada(r, tr, assets, alpha);
    } else {
        renderCurrentConditions(r, tr, assets, snap, alpha);
    }

    if (horizon) {
        if (!isMapSlideFn(fn)) {
            r.drawHorizon3DParticles(totalTimeSec_, resolveWeatherMood(snap, fn == "bulletin"), 0.55f, true);
        }
        r.endSlidePass();

        if (transActive_) {
            float p = std::clamp(transElapsedSec_ / std::max(0.01f, transDurationSec_), 0.0f, 1.0f);
            r.drawSlideTransition(transType_, p, totalTimeSec_, transSevere_);
        } else {
            r.compositeSlideWithBloom(totalTimeSec_, 0.20f);
        }

        // Capture live blurred backdrop from the composited frame for the frosted glass LDL
        r.captureGlassBackdropFromMain();
        hasRenderedSlideFrame_ = true;
    }

    // Persistent Lower Display Line (LDL) on top of all slides
    renderLDL(r, tr, assets, snap);
}

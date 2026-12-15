#include "slide_engine.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace {

float smoothFade(float elapsed, float duration, float inSec = 0.22f, float outSec = 0.25f) {
    float a = 1.0f;
    if (elapsed < inSec) a = std::clamp(elapsed / inSec, 0.0f, 1.0f);
    if (elapsed > duration - outSec) a = std::min(a, std::clamp((duration - elapsed) / outSec, 0.0f, 1.0f));
    return a;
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
    : cfg_(cfg), weather_(weather), radar_(radar), audio_(audio) {}

bool SlideEngine::parseIndexedSlide(const std::string& fn, const std::string& prefix, int& outIdx) {
    if (fn.rfind(prefix, 0) != 0) return false;
    std::string rest = fn.substr(prefix.size());
    if (rest.empty()) { outIdx = 0; return true; }
    for (char c : rest) if (c < '0' || c > '9') return false;
    int num = std::atoi(rest.c_str());
    outIdx = std::max(0, num - 1);
    return true;
}

void SlideEngine::init(bool startInStandbyColorBars) {
    rebuildPlaylist();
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

void SlideEngine::rebuildPlaylist() {
    playlist_.clear();
    auto snap = weather_.snapshot();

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
}

void SlideEngine::startForecast() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    audio_.stopTestTone();
    mode_ = BroadcastMode::Running;
    rebuildPlaylist();
    audio_.startMusic();
    enterSlide(0, 0);
}

void SlideEngine::stopForecast() {
    std::lock_guard<std::mutex> lk(cmdMu_);
    audio_.stopAll();
    radar_.deactivate();
    mode_ = BroadcastMode::BootColorBars;
    autoStartAfterBoot_ = false;
    audio_.startTestTone();
}

void SlideEngine::setOfflineStandby(bool offline) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    if (offline && mode_ != BroadcastMode::OfflineStandby) {
        modeBeforeOffline_ = mode_;
        mode_ = BroadcastMode::OfflineStandby;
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
    std::lock_guard<std::mutex> lk(cmdMu_);
    auto snap = weather_.snapshot();
    alertCrawlIdx_ = 0;
    alertCrawlX_ = GLRenderer::LOGICAL_W + 40.0f;
    alertCrawlTonePlayed_ = false;
    rebuildPlaylist();
    if (mode_ == BroadcastMode::Running && !snap.activeAlerts.empty()) {
        if (curSlide_.fn != "bulletin" && curSlide_.fn != "bulletinMap") {
            enterSlide(0, 0); // immediately show bulletin
        }
    }
}

std::string SlideEngine::currentSlideName() const {
    return curSlide_.fn;
}

void SlideEngine::enterSlide(size_t idx, int pageIdx) {
    if (playlist_.empty()) return;
    playlistIdx_ = idx % playlist_.size();
    const auto& item = playlist_[playlistIdx_];
    auto snap = weather_.snapshot();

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
}

void SlideEngine::advanceSlideOrPage() {
    if (curSlide_.pageIdx + 1 < curSlide_.totalPages) {
        enterSlide(playlistIdx_, curSlide_.pageIdx + 1);
    } else {
        size_t next = playlistIdx_ + 1;
        if (next >= playlist_.size()) {
            rebuildPlaylist();
            next = 0;
        }
        enterSlide(next, 0);
    }
}

void SlideEngine::update(float dtSec) {
    std::lock_guard<std::mutex> lk(cmdMu_);
    dtSec = std::clamp(dtSec, 0.0f, 0.1f);
    totalTimeSec_ += dtSec;

    if (mode_ == BroadcastMode::BootColorBars) {
        bootElapsedSec_ += dtSec;
        if (autoStartAfterBoot_) {
            auto snap = weather_.snapshot();
            float minWait = std::min(3.5f, cfg_.appearance.startupTimeMs / 1000.0f);
            if ((snap.ready && bootElapsedSec_ >= 1.2f) || bootElapsedSec_ >= std::max(minWait, 4.0f)) {
                autoStartAfterBoot_ = false;
                mode_ = BroadcastMode::Running;
                audio_.stopTestTone();
                rebuildPlaylist();
                audio_.startMusic();
                enterSlide(0, 0);
            }
        }
        return;
    }

    if (mode_ != BroadcastMode::Running) return;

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

    // Alert crawl scroll speed (185 px/s matching jquery.marquee)
    auto snap = weather_.snapshot();
    if (!snap.activeAlerts.empty()) {
        if (!alertCrawlTonePlayed_) {
            alertCrawlTonePlayed_ = true;
            const auto& al = snap.activeAlerts[alertCrawlIdx_ % snap.activeAlerts.size()];
            if (weather_.isAlertSevere(al.name, al.color)) {
                audio_.playSevere(al.name);
            }
        }
        alertCrawlX_ -= 185.0f * dtSec;
    }
}

void SlideEngine::renderBackground(GLRenderer& r, AssetManager& assets, bool bulletinBg) {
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

    // 2026 ambient pulse radial overlay (bgAmbientPulse 9s)
    if (is2026 && !bulletinBg) {
        float pulse = 0.45f + 0.50f * (0.5f + 0.5f * std::sin(totalTimeSec_ * 0.7f));
        float scale = 1.0f + 0.06f * pulse;
        r.drawRadialGlow(GLRenderer::LOGICAL_W * 0.5f, GLRenderer::LOGICAL_H * 0.35f,
                         560.0f * scale, 420.0f * scale,
                         Color::rgba(0.0f, 0.70f, 1.0f, 0.09f * pulse),
                         Color::rgba(0.01f, 0.04f, 0.09f, 0.0f));
    }
}

void SlideEngine::renderHeader(GLRenderer& r, TextRenderer& tr, const std::string& title, float alpha) {
    bool is2026 = (cfg_.appearance.graphicsPackage >= 2026);
    TextStyle st;
    st.font = FontId::InterstateBold;
    st.size = is2026 ? 68 : 72;
    st.color = Color::rgba(1, 1, 1, alpha);
    st.scaleX = is2026 ? 1.05f : 1.10f;
    st.letterSpacing = 1.5f;
    st.glow = is2026;
    st.glowColor = Color::rgba(0.0f, 0.72f, 1.0f, 0.40f);
    tr.drawText(r, title, 144.0f, 78.0f, st);
}

void SlideEngine::renderBox(GLRenderer& r, AssetManager& assets, const std::string& boxPng,
                            float x, float y, float w, float h, float alpha, bool severe) {
    bool is2026 = (cfg_.appearance.graphicsPackage >= 2026);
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
    renderBackground(r, assets, false);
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

    // Left pane: aura + animated WebP icon + hero temp + condition
    float floatY = std::sin(totalTimeSec_ * 1.4f) * 6.0f;
    if (is2026) {
        r.drawRadialGlow(142.0f + 145.0f, 275.0f + 125.0f, 145.0f, 145.0f,
                         Color::rgba(0.0f, 0.82f, 1.0f, 0.22f * alpha),
                         Color::rgba(0.0f, 0.82f, 1.0f, 0.0f));
    }
    std::string iconPath = weather_.resolveIconPath(snap.current.iconCode, "current", "large");
    TextureHandle ic = assets.getAnimatedTexture(iconPath, static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
    if (ic.valid()) {
        r.drawTexture(ic.tex, 162.0f, 275.0f + floatY, 250.0f, 250.0f, Color::rgba(1, 1, 1, alpha));
    }

    TextStyle tempSt;
    tempSt.font = FontId::InterstateBlack;
    tempSt.size = 135;
    tempSt.color = mainTxt;
    tempSt.glow = is2026;
    tr.drawText(r, (snap.current.hasTemp ? std::to_string(snap.current.temp) : "--") + "°", 427.0f, 320.0f, tempSt);

    TextStyle condSt;
    condSt.font = FontId::InterstateBold;
    condSt.size = 46;
    condSt.color = is2026 ? Color::hex(0x7dd3fc, alpha) : mainTxt;
    tr.drawTextWrapped(r, snap.current.condition.empty() ? "Chargement..." : snap.current.condition,
                       152.0f, 545.0f, 480.0f, 52.0f, 3, condSt);

    // Right pane: 7 stacked labels & values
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
    lSt.color = labelCol;

    TextStyle vSt;
    vSt.font = FontId::InterstateBlackCn;
    vSt.size = 46;
    vSt.color = mainTxt;

    for (int i = 0; i < 7; ++i) {
        float ry = 274.0f + i * 60.0f;
        tr.drawText(r, labels[i] ? labels[i] : feelsLbl, 685.0f, ry, lSt);
        vSt.color = (i == 6 && is2026) ? Color::hex(0xffd15c, alpha) : mainTxt;
        tr.drawText(r, vals[i], 1065.0f, ry - 4.0f, vSt);
    }
}

void SlideEngine::renderNearbyCities(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                     const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, false);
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
        float ry = 245.0f + row * 157.0f;

        if (row < 3) {
            r.drawRect(125.0f, ry + 155.0f, 1370.0f, 1.5f, Color::rgba(0.0f, 0.78f, 1.0f, 0.16f * alpha));
        }

        TextStyle nameSt;
        nameSt.font = FontId::InterstateBold;
        nameSt.size = 54;
        nameSt.color = Color::rgba(1, 1, 1, alpha);
        tr.drawTextEllipsis(r, c.displayName, 145.0f, ry + 48.0f, 580.0f, nameSt);

        float floatY = std::sin(totalTimeSec_ * 1.6f + row * 0.6f) * 4.0f;
        TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(c.iconCode, "current", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
        if (ic.valid()) {
            r.drawTexture(ic.tex, 775.0f, ry + 14.0f + floatY, 130.0f, 130.0f, Color::rgba(1, 1, 1, alpha));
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
        float cx = (col == 0) ? 138.0f : 832.0f;
        float cy = 252.0f + row * 200.0f;
        float cw = 660.0f, ch = 185.0f;

        r.drawRoundedRect(cx, cy, cw, ch, 14.0f,
                          Color::rgba8(12, 30, 64, static_cast<int>(190 * alpha)),
                          Color::rgba8(8, 20, 46, static_cast<int>(210 * alpha)),
                          1.2f, Color::rgba(0.0f, 0.82f, 1.0f, 0.25f * alpha));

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
            r.drawTexture(ic.tex, cx + cw - 128.0f, cy + 32.0f + fy, 110.0f, 110.0f, Color::rgba(1, 1, 1, alpha));
        }
    }
}

void SlideEngine::renderLocalForecast(GLRenderer& r, TextRenderer& tr, AssetManager& assets,
                                      const WeatherSnapshot& snap, float alpha) {
    renderBackground(r, assets, false);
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
    TextureHandle mov = assets.getTexture(p.movFile);
    if (mov.valid()) {
        r.drawTexture(mov.tex, mx, my, ms, ms, Color::rgba(1, 1, 1, alpha), 0, 0, 1, 1, 16.0f);
    } else {
        TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(p.iconCode, "forecast", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
        if (ic.valid()) r.drawTexture(ic.tex, mx + 85, my + 85, 300, 300, Color::rgba(1, 1, 1, alpha));
    }
    float bp = 0.5f + 0.5f * std::sin(totalTimeSec_ * 1.6f);
    r.drawRoundedRect(mx, my, ms, ms, 16.0f, Color::rgba(0,0,0,0), Color::rgba(0,0,0,0),
                      2.5f, Color::rgba(0.0f, 0.80f, 1.0f, (0.35f + 0.40f * bp) * alpha));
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
        if (showWeekend && wkTex.valid()) {
            r.drawTexture(wkTex.tex, cx + 8.0f, 255.0f, 175.0f, 46.0f, Color::rgba(1, 1, 1, alpha));
        }

        TextStyle daySt;
        daySt.font = FontId::InterstateBlack;
        daySt.size = 46;
        daySt.align = TextAlign::Center;
        daySt.color = showWeekend ? Color::hex(0xffd15c, alpha) : Color::hex(0x38bdf8, alpha);
        tr.drawText(r, d.dayName, centerX, 305.0f, daySt);

        float fy = std::sin(totalTimeSec_ * 1.6f + i * 0.45f) * 5.0f;
        TextureHandle ic = assets.getAnimatedTexture(weather_.resolveIconPath(d.iconCode, "forecast", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
        if (ic.valid()) {
            r.drawTexture(ic.tex, cx + 18.0f, 368.0f + fy, 155.0f, 155.0f, Color::rgba(1, 1, 1, alpha));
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
    renderBackground(r, assets, false);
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
            r.drawTexture(ic.tex, centerX - 65.0f, 314.0f + fy, 130.0f, 130.0f, Color::rgba(1, 1, 1, alpha));
        }

        TextStyle cSt;
        cSt.font = FontId::InterstateBold;
        cSt.size = 28;
        cSt.align = TextAlign::Center;
        cSt.color = Color::hex(0xe2e8f0, alpha);
        tr.drawTextWrapped(r, d.cond, centerX, 452.0f, 310.0f, 34.0f, 2, cSt);

        // Staggered growing bar (267ms * (i+1), 167ms linear grow)
        float targetH = (range == 0) ? 150.0f : (70.0f + (static_cast<float>(d.temp - minT) / range) * 110.0f);
        float startT = 0.267f * (i + 1);
        float grow = std::clamp((curSlide_.elapsedSec - startT) / 0.22f, 0.0f, 1.0f);
        float barH = targetH * grow;
        float barBaseY = 772.0f;
        if (barH > 2.0f) {
            r.drawRoundedRect(centerX - 87.5f, barBaseY - barH, 175.0f, barH, 10.0f,
                              Color::hex(0x00e5ff, alpha), Color::hex(0x0066cc, alpha),
                              1.5f, Color::rgba(1, 1, 1, 0.9f * alpha));
            if (grow > 0.6f) {
                TextStyle tmpSt;
                tmpSt.font = FontId::InterstateBlackCn;
                tmpSt.size = 66;
                tmpSt.align = TextAlign::Center;
                tmpSt.color = Color::rgba(1, 1, 1, alpha * ((grow - 0.6f) / 0.4f));
                tr.drawText(r, std::to_string(d.temp) + "°", centerX, barBaseY - barH + 8.0f, tmpSt);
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
    renderBackground(r, assets, false);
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
    float animT = std::clamp((curSlide_.elapsedSec - 0.167f) / 0.5f, 0.0f, 1.0f);

    for (int i = 0; i < 5; ++i) {
        float sy = by + i * segH;
        r.drawRoundedRect(bx, sy, bw, segH - 2.0f, 4.0f,
                          Color::hex(kBands[i].c0, alpha), Color::hex(kBands[i].c1, alpha),
                          0.0f, Color::rgba(0,0,0,0), true);
        if (i == activeBand && animT >= 0.85f) {
            float txtA = std::clamp((curSlide_.elapsedSec - 0.65f) / 0.4f, 0.0f, 1.0f) * alpha;
            TextStyle bSt;
            bSt.font = FontId::InterstateBlack;
            bSt.size = kBands[i].size;
            bSt.color = Color::rgba(1, 1, 1, txtA);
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
    renderBackground(r, assets, false);
    renderHeader(r, tr, "Almanach", alpha);
    renderBox(r, assets, "alm_climo_box.png", 113.4f, 172.8f, 1397.25f, 688.5f, alpha);

    TextStyle stName;
    stName.font = FontId::InterstateBlack;
    stName.size = 54;
    stName.color = Color::rgba(1, 1, 1, alpha);
    tr.drawText(r, TextRenderer::toUpperFr(snap.almanac.stationName.empty() ? cfg_.mainCity.displayName : snap.almanac.stationName),
                140.0f, 184.0f, stName);

    // Sunrise / Sunset icons & labels
    TextureHandle sunIc = assets.getAnimatedTexture(weather_.resolveIconPath(3200, "current", "large"),
                                                    static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
    TextureHandle moonIc = assets.getAnimatedTexture(weather_.resolveIconPath(3100, "current", "large"),
                                                     static_cast<uint64_t>(totalTimeSec_ * 1000.0f));
    if (sunIc.valid()) r.drawTexture(sunIc.tex, 235.0f, 250.0f, 72.0f, 72.0f, Color::rgba(1, 1, 1, alpha));
    if (moonIc.valid()) r.drawTexture(moonIc.tex, 235.0f, 341.0f, 72.0f, 72.0f, Color::rgba(1, 1, 1, alpha));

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
    r.drawRect(140.0f, 456.0f, 1340.0f, 2.0f, Color::rgba(0.0f, 0.80f, 1.0f, 0.25f * alpha));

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
    renderBackground(r, assets, false);
    renderHeader(r, tr, "Activités de plein air", alpha);
    renderBox(r, assets, "outdoor_activity_box.png", 108.54f, 183.6f, 1028.25f, 677.25f, alpha);

    // Side visual
    TextureHandle side = assets.getTexture(snap.outdoor.isNight ? "images/outdoorActivity3.png" : "images/outdoorActivity1.png");
    if (side.valid()) {
        r.drawTexture(side.tex, 1140.0f, 160.0f, 440.0f, 710.0f, Color::rgba(1, 1, 1, alpha), 0, 0, 1, 1, 14.0f);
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
        r.drawTexture(ic.tex, 600.0f, 270.0f + fy, 250.0f, 250.0f, Color::rgba(1, 1, 1, alpha));
    }

    TextStyle condSt;
    condSt.font = FontId::InterstateBold;
    condSt.size = 46;
    condSt.color = Color::hex(0xe2e8f0, alpha);
    condSt.align = TextAlign::Center;
    tr.drawTextEllipsis(r, snap.outdoor.cond, 108.54f + 514.0f, 535.0f, 960.0f, condSt);

    auto drawPill = [&](float py, const std::string& heading, const std::string& val) {
        r.drawRoundedRect(182.0f, py, 880.0f, 76.0f, 12.0f,
                          Color::rgba8(15, 23, 42, static_cast<int>(170 * alpha)),
                          Color::rgba8(10, 18, 36, static_cast<int>(190 * alpha)),
                          1.5f, Color::rgba(0.0f, 0.82f, 1.0f, 0.35f * alpha));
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

    drawPill(635.0f, "VENT", snap.outdoor.wind);
    drawPill(725.0f, TextRenderer::toUpperFr(snap.outdoor.feelsType), std::to_string(snap.outdoor.feelsLike) + "°");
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
        r.drawRoundedRect(px - 22.0f, py - 4.0f, 224.0f, 148.0f, 14.0f,
                          Color::rgba8(5, 16, 36, static_cast<int>(165 * alpha)),
                          Color::rgba8(5, 16, 36, static_cast<int>(165 * alpha)),
                          1.0f, Color::rgba(0.0f, 0.80f, 1.0f, 0.25f * alpha));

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
            r.drawTexture(ic.tex, px + 82.0f, py + 34.0f + fy, 112.0f, 108.0f, Color::rgba(1, 1, 1, alpha));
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
    // 1. Full 1620x1080 GPU Radar / Satellite / Wind / Snow map
    radar_.render(r, tr, assets, 1.0f / 60.0f, totalTimeSec_);

    // 2. Top banner (1512x160 at x=108, y=68)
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
        leftLbl = "faible"; rightLbl = "forte"; legendImg = "images/radarLegend.png";
        loopLbl = regName.empty() ? "RADAR RÉGIONAL • EN DIRECT" : (TextRenderer::toUpperFr(regName) + " • RADAR EN DIRECT");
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
    hSt.font = FontId::InterstateBold;
    hSt.size = 56;
    hSt.color = Color::rgba(1, 1, 1, alpha);
    hSt.glow = true;
    tr.drawText(r, title, 180.0f, 86.0f, hSt);

    // Legend bar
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

    // Region / live indicator on right
    TextStyle lpSt;
    lpSt.font = FontId::InterstateBold;
    lpSt.size = 26;
    lpSt.color = Color::hex(0x00e5ff, alpha);
    lpSt.align = TextAlign::Right;
    tr.drawText(r, loopLbl, 1540.0f, 170.0f, lpSt);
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
    radar_.render(r, tr, assets, 1.0f / 60.0f, totalTimeSec_);
    if (snap.activeAlerts.empty()) return;
    const auto& al = snap.activeAlerts[static_cast<size_t>(curSlide_.pageIdx) % snap.activeAlerts.size()];

    // Top glass alert banner (top: 64, left: 72, w: 1476, h: 112)
    r.drawRoundedRect(72.0f, 64.0f, 1476.0f, 112.0f, 18.0f,
                      Color::rgba8(18, 10, 24, 225), Color::rgba8(34, 12, 22, 235),
                      2.0f, Color::hex(0xef4444, 0.75f * alpha));
    r.drawGlassOverlay(72.0f, 64.0f, 1476.0f, 112.0f, 18.0f, totalTimeSec_, alpha, true);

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
    r.drawRoundedRect(cx - 170.0f, 280.0f, 340.0f, 48.0f, 24.0f,
                      Color::rgba(0.05f, 0.65f, 0.91f, 0.22f * alpha),
                      Color::rgba(0.05f, 0.65f, 0.91f, 0.22f * alpha),
                      1.5f, Color::hex(0x38bdf8, 0.65f * alpha));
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

void SlideEngine::renderBlueLDL(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap) {
    // 1. Main 1620x135 glass bar at y = 945..1080
    r.drawGradientRect(0.0f, 945.0f, GLRenderer::LOGICAL_W, 135.0f,
                       Color::rgba8(10, 26, 58, 250), Color::rgba8(10, 26, 58, 250),
                       Color::rgba8(6, 15, 33, 252),  Color::rgba8(6, 15, 33, 252));
    r.drawRect(0.0f, 945.0f, GLRenderer::LOGICAL_W, 2.5f, Color::hex(0x00d2ff));

    // 2. Top floating tabs flush at y = 907..945
    // Temperature tab (x = 1200..1335, 135x38)
    r.drawRoundedRect(1200.0f, 907.0f, 135.0f, 38.0f, 6.0f,
                      Color::rgba8(10, 26, 58, 235), Color::rgba8(6, 15, 33, 245),
                      1.5f, Color::hex(0x00d2ff));
    TextStyle tabTemp;
    tabTemp.font = FontId::InterstateBlackCn;
    tabTemp.size = 28;
    tabTemp.align = TextAlign::Center;
    tabTemp.color = Color::rgba(1, 1, 1, 1);
    tr.drawText(r, (snap.current.hasTemp ? std::to_string(snap.current.temp) : "--") + "°", 1267.5f, 912.0f, tabTemp);

    // Clock tab (x = 1025..1190, 165x38)
    r.drawRoundedRect(1025.0f, 907.0f, 165.0f, 38.0f, 6.0f,
                      Color::rgba8(10, 26, 58, 235), Color::rgba8(6, 15, 33, 245),
                      1.5f, Color::hex(0x00d2ff));
    std::string ampm;
    std::string clk = formatClock12h(ampm);
    TextStyle clkSt;
    clkSt.font = FontId::InterstateBold;
    clkSt.size = 24;
    clkSt.color = Color::rgba(1, 1, 1, 1);
    float cw = tr.measureWidth(clk, FontId::InterstateBold, 24);
    float aw = tr.measureWidth(ampm, FontId::InterstateBold, 16);
    float cx0 = 1025.0f + (165.0f - (cw + 6.0f + aw)) * 0.5f;
    tr.drawText(r, clk, cx0, 914.0f, clkSt);
    TextStyle apSt = clkSt;
    apSt.size = 16;
    apSt.color = Color::hex(0x38bdf8);
    tr.drawText(r, ampm, cx0 + cw + 6.0f, 920.0f, apSt);

    // Data Updated timestamp (right: 610 -> x <= 1010)
    TextStyle updSt;
    updSt.font = FontId::InterstateRegular;
    updSt.size = 16;
    updSt.align = TextAlign::Right;
    updSt.color = snap.fetchError ? Color::hex(0xfca5a5) : Color::hex(0xcbd5e1);
    tr.drawText(r, "Mise à jour | " + snap.lastUpdatedStr, 1008.0f, 918.0f, updSt);

    // 3. If custom message or marquee ad crawl is active, draw clipped crawl inside LDL
    if (customMsgActive_ || ldlShowingAd_) {
        const std::string& txt = customMsgActive_ ? customMsgText_ : ldlCrawlText_;
        float& cx = customMsgActive_ ? customMsgX_ : ldlCrawlX_;
        r.pushClip(40.0f, 960.0f, 1540.0f, 100.0f);
        TextStyle crSt;
        crSt.font = FontId::InterstateBold;
        crSt.size = 42;
        crSt.color = customMsgActive_ ? Color::hex(0xffd15c) : Color::rgba(1, 1, 1, 1);
        tr.drawText(r, txt, cx, 988.0f, crSt);
        r.popClip();

        float tw = tr.measureWidth(txt, FontId::InterstateBold, 42);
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
    if (ldlCityTimerSec_ < 0.22f) fade = ldlCityTimerSec_ / 0.22f;
    else if (ldlCityTimerSec_ > 7.82f) fade = std::max(0.0f, (8.0f - ldlCityTimerSec_) / 0.18f);

    // City name (auto-fit <= 330px)
    std::string upperCity = TextRenderer::toUpperFr(disp.displayName);
    int cityFontSz = tr.fitFontSize(upperCity, FontId::InterstateBlack, 36, 20, 320.0f);
    TextStyle cSt;
    cSt.font = FontId::InterstateBlack;
    cSt.size = cityFontSz;
    cSt.color = Color::hex(0x00e5ff, fade);
    tr.drawText(r, upperCity, 42.0f, 992.0f + (36 - cityFontSz) * 0.4f, cSt);

    // Primary block: static LDL icon + temp + condition
    TextureHandle ldlIc = assets.getTexture(weather_.resolveIconPath(disp.iconCode, "ldl", "stills"));
    if (ldlIc.valid()) {
        r.drawTexture(ldlIc.tex, 378.0f, 982.0f, 58.0f, 58.0f, Color::rgba(1, 1, 1, fade));
    }
    TextStyle tSt;
    tSt.font = FontId::InterstateBlackCn;
    tSt.size = 48;
    tSt.color = Color::rgba(1, 1, 1, fade);
    tr.drawText(r, disp.valid ? (std::to_string(disp.temp) + "°") : "--", 448.0f, 984.0f, tSt);

    TextStyle condSt;
    condSt.font = FontId::InterstateBold;
    condSt.size = 18;
    condSt.color = Color::hex(0xe2e8f0, fade);
    tr.drawTextWrapped(r, TextRenderer::toUpperFr(disp.condition), 548.0f, 986.0f, 178.0f, 22.0f, 2, condSt);

    // Divider
    r.drawRect(738.0f, 978.0f, 1.5f, 66.0f, Color::rgba(0.0f, 0.82f, 1.0f, 0.45f * fade));

    // 2-row metrics grid (x = 758..1580)
    bool metric = cfg_.appearance.isMetric();
    auto drawMetric = [&](float mx, float my, const std::string& lbl, const std::string& val) {
        TextStyle lh;
        lh.font = FontId::InterstateBold;
        lh.size = 17;
        lh.color = Color::hex(0x38bdf8, fade);
        tr.drawText(r, lbl, mx, my, lh);
        float lw = tr.measureWidth(lbl, FontId::InterstateBold, 17);
        TextStyle lv;
        lv.font = FontId::InterstateBlackCn;
        lv.size = 22;
        lv.color = Color::rgba(1, 1, 1, fade);
        tr.drawText(r, val, mx + lw + 10.0f, my - 3.0f, lv);
    };

    std::string wStr = (disp.windSpeed == 0 || disp.windDir == "Calme")
        ? "Calme" : (disp.windDir + " " + std::to_string(disp.windSpeed) + (metric ? " km/h" : " mph"));
    if (disp.gusts > disp.windSpeed && disp.gusts > 0) {
        wStr += " RAF. " + std::to_string(disp.gusts);
    }

    // Row 1 (y = 975)
    drawMetric(758.0f,  976.0f, TextRenderer::toUpperFr(disp.feelsType), std::to_string(disp.feelsLike) + "°");
    drawMetric(1020.0f, 976.0f, "VENT", wStr);
    drawMetric(1380.0f, 976.0f, "HUMIDITÉ", std::to_string(disp.humidity) + "%");

    // Row 2 (y = 1018)
    drawMetric(758.0f,  1018.0f, "PRESSION", disp.pressure + (metric ? " kPa" : " inHg"));
    drawMetric(1020.0f, 1018.0f, "PND.ROSÉE", std::to_string(disp.dewpoint) + "°");
    drawMetric(1225.0f, 1018.0f, "VISIBILITÉ", disp.visibility + (metric ? " KM" : " MI"));
    if (disp.hasHighLow) {
        drawMetric(1420.0f, 1018.0f, "MAX/MIN", std::to_string(disp.high) + "° / " + std::to_string(disp.low) + "°");
    }
}

void SlideEngine::renderAlertCrawlLDL(GLRenderer& r, TextRenderer& tr, AssetManager& assets, const WeatherSnapshot& snap) {
    if (snap.activeAlerts.empty()) return;
    const auto& al = snap.activeAlerts[alertCrawlIdx_ % snap.activeAlerts.size()];
    bool sev = weather_.isAlertSevere(al.name, al.color);

    // 1620x278 emergency alert template (Warning.png or Advisory.png)
    TextureHandle tmpl = assets.getTexture(sev ? "images/Warning.png" : "images/Advisory.png");
    if (tmpl.valid()) {
        r.drawTexture(tmpl.tex, 0.0f, 802.0f, GLRenderer::LOGICAL_W, 278.0f);
    } else {
        r.drawRect(0.0f, 802.0f, GLRenderer::LOGICAL_W, 92.0f, sev ? Color::hex(0xb91c1c) : Color::hex(0xeab308));
        r.drawRect(0.0f, 894.0f, GLRenderer::LOGICAL_W, 186.0f, Color::hex(0x0c0c0c));
    }

    // Header title auto-shrunk 34..22px and clipped cleanly before clock at x=1120
    std::string headerTxt = TextRenderer::toUpperFr(al.name) + " — " + TextRenderer::toUpperFr(al.cityName);
    int hSz = tr.fitFontSize(headerTxt, FontId::InterstateBlack, 34, 22, 910.0f);
    TextStyle hSt;
    hSt.font = FontId::InterstateBlack;
    hSt.size = hSz;
    hSt.color = sev ? Color::rgba(1, 1, 1, 1) : Color::hex(0x171717);
    hSt.shadow = sev;
    tr.drawTextEllipsis(r, headerTxt, 139.0f, 905.0f + (34 - hSz) * 0.35f, 920.0f, hSt);

    // Clock on alert bar
    std::string ampm;
    std::string clk = formatClock12h(ampm) + " " + ampm;
    TextStyle cSt;
    cSt.font = FontId::InterstateBold;
    cSt.size = 34;
    cSt.color = Color::hex(0xe7e7e7);
    tr.drawText(r, clk, 1120.0f, 905.0f, cSt);

    // Scrolling alert crawl text at bottom (56px bold white)
    std::string crawlMsg = TextRenderer::toUpperFr(al.area + " : " + al.description);
    r.pushClip(0.0f, 960.0f, GLRenderer::LOGICAL_W, 110.0f);
    TextStyle crSt;
    crSt.font = FontId::InterstateBold;
    crSt.size = 54;
    crSt.color = Color::rgba(1, 1, 1, 1);
    tr.drawText(r, crawlMsg, alertCrawlX_, 990.0f, crSt);
    r.popClip();

    float tw = tr.measureWidth(crawlMsg, FontId::InterstateBold, 54);
    if (alertCrawlX_ + tw < -40.0f) {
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
    auto snap = weather_.snapshot();
    tr.drawText(r, snap.ready ? "EN ATTENTE DE DIFFUSION — PRÊT" : "CHARGEMENT DES DONNÉES MÉTÉO ECCC...",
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

    auto snap = weather_.snapshot();
    float alpha = smoothFade(curSlide_.elapsedSec, curSlide_.durationSec);
    const std::string& fn = curSlide_.fn;
    int rIdx = 0;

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

    // Persistent Lower Display Line (LDL) on top of all slides
    renderLDL(r, tr, assets, snap);
}

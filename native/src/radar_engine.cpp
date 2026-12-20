#include "radar_engine.hpp"
#include "http_client.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <sstream>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMercOrigin = 20037508.342789244;
constexpr float kWindPanelRight = 448.0f;

int64_t nowEpochMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string formatIsoUtc(int64_t epochSec) {
    time_t t = static_cast<time_t>(epochSec);
    struct tm g{};
    gmtime_r(&t, &g);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec);
    return std::string(buf);
}

Color windSpeedColor(int speedKmh, float alpha) {
    if (speedKmh < 12) return Color::hex(0x00e5ff, alpha);
    if (speedKmh < 25) return Color::hex(0x34d399, alpha);
    if (speedKmh < 40) return Color::hex(0xfacc15, alpha);
    if (speedKmh < 60) return Color::hex(0xfb923c, alpha);
    return Color::hex(0xf43f5e, alpha);
}

Color alertThemeColor(const WeatherAlert& a, float alpha) {
    std::string lo = TextRenderer::toLowerFr(a.name);
    if (lo.find("chaleur") != std::string::npos || lo.find("heat") != std::string::npos)
        return Color::hex(0xff1493, alpha);
    if (a.color == "red" || a.severe || lo.find("tornad") != std::string::npos || lo.find("orage") != std::string::npos)
        return Color::hex(0xef4444, alpha);
    if (a.color == "orange" || lo.find("vent") != std::string::npos || lo.find("wind") != std::string::npos)
        return Color::hex(0xf97316, alpha);
    if (lo.find("crue") != std::string::npos || lo.find("inond") != std::string::npos || lo.find("pluie") != std::string::npos)
        return Color::hex(0x10b981, alpha);
    if (lo.find("neige") != std::string::npos || lo.find("hiver") != std::string::npos || lo.find("verglas") != std::string::npos)
        return Color::hex(0xec4899, alpha);
    return Color::hex(0xeab308, alpha);
}

// Bilinear RGBA blit helper (src onto dst at integer dx, dy with smooth scaling)
void blitScaledRGBA(DecodedImage& dst, const DecodedImage& src, int dx, int dy, int dw, int dh) {
    if (!dst.valid() || !src.valid() || dw <= 0 || dh <= 0) return;
    int x0 = std::max(0, dx);
    int y0 = std::max(0, dy);
    int x1 = std::min(dst.width, dx + dw);
    int y1 = std::min(dst.height, dy + dh);
    const float invDw = static_cast<float>(src.width) / static_cast<float>(dw);
    const float invDh = static_cast<float>(src.height) / static_cast<float>(dh);
    for (int y = y0; y < y1; ++y) {
        float fy = (static_cast<float>(y - dy) + 0.5f) * invDh - 0.5f;
        int sy0 = std::clamp(static_cast<int>(std::floor(fy)), 0, src.height - 1);
        int sy1 = std::min(sy0 + 1, src.height - 1);
        float wy = std::clamp(fy - sy0, 0.0f, 1.0f);
        const uint8_t* r0 = src.rgba.data() + static_cast<size_t>(sy0) * src.width * 4;
        const uint8_t* r1 = src.rgba.data() + static_cast<size_t>(sy1) * src.width * 4;
        uint8_t* drow = dst.rgba.data() + static_cast<size_t>(y) * dst.width * 4;
        for (int x = x0; x < x1; ++x) {
            float fx = (static_cast<float>(x - dx) + 0.5f) * invDw - 0.5f;
            int sx0 = std::clamp(static_cast<int>(std::floor(fx)), 0, src.width - 1);
            int sx1 = std::min(sx0 + 1, src.width - 1);
            float wx = std::clamp(fx - sx0, 0.0f, 1.0f);
            const uint8_t* p00 = r0 + sx0 * 4;
            const uint8_t* p10 = r0 + sx1 * 4;
            const uint8_t* p01 = r1 + sx0 * 4;
            const uint8_t* p11 = r1 + sx1 * 4;
            float w00 = (1.0f - wx) * (1.0f - wy);
            float w10 = wx * (1.0f - wy);
            float w01 = (1.0f - wx) * wy;
            float w11 = wx * wy;
            uint8_t* dp = drow + x * 4;
            dp[0] = static_cast<uint8_t>(std::clamp(p00[0]*w00 + p10[0]*w10 + p01[0]*w01 + p11[0]*w11 + 0.5f, 0.0f, 255.0f));
            dp[1] = static_cast<uint8_t>(std::clamp(p00[1]*w00 + p10[1]*w10 + p01[1]*w01 + p11[1]*w11 + 0.5f, 0.0f, 255.0f));
            dp[2] = static_cast<uint8_t>(std::clamp(p00[2]*w00 + p10[2]*w10 + p01[2]*w01 + p11[2]*w11 + 0.5f, 0.0f, 255.0f));
            dp[3] = 255;
        }
    }
}

// Broadcast cloud shader: transforms raw GeoMet CLOUD RGBA into luminous cool-white shaded clouds + ground shadow
void processCloudImage(DecodedImage& img) {
    if (!img.valid()) return;
    const int w = img.width, h = img.height;
    std::vector<float> field(static_cast<size_t>(w) * h, 0.0f);
    for (int i = 0; i < w * h; ++i) {
        const uint8_t* p = img.rgba.data() + i * 4;
        float a = p[3] / 255.0f;
        float luma = (0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2]) / 255.0f;
        float c = std::clamp((luma - 0.09f) / 0.91f, 0.0f, 1.0f) * a;
        field[i] = c;
    }
    // Single fast 3x3 smoothing pass for soft broadcast clouds
    std::vector<float> smooth(static_cast<size_t>(w) * h, 0.0f);
    for (int y = 1; y < h - 1; ++y) {
        for (int x = 1; x < w - 1; ++x) {
            float s = field[(y-1)*w + x-1] + field[(y-1)*w + x] + field[(y-1)*w + x+1]
                    + field[y*w + x-1]     + field[y*w + x]*2.0f + field[y*w + x+1]
                    + field[(y+1)*w + x-1] + field[(y+1)*w + x] + field[(y+1)*w + x+1];
            smooth[y * w + x] = s * 0.1f;
        }
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int idx = y * w + x;
            float c = smooth[idx];
            float sh = (y >= 4 && x >= 4) ? smooth[(y - 4) * w + (x - 4)] : 0.0f;
            uint8_t* p = img.rgba.data() + idx * 4;
            if (c > 0.04f) {
                float dx = (x + 1 < w && x > 0) ? (smooth[idx + 1] - smooth[idx - 1]) : 0.0f;
                float dy = (y + 1 < h && y > 0) ? (smooth[idx + w] - smooth[idx - w]) : 0.0f;
                float shade = std::clamp(0.88f - (dx + dy) * 0.8f, 0.72f, 1.0f);
                p[0] = static_cast<uint8_t>(std::clamp((218.0f + 37.0f * c) * shade, 0.0f, 255.0f));
                p[1] = static_cast<uint8_t>(std::clamp((227.0f + 28.0f * c) * shade, 0.0f, 255.0f));
                p[2] = static_cast<uint8_t>(std::clamp((240.0f + 15.0f * c) * shade, 0.0f, 255.0f));
                p[3] = static_cast<uint8_t>(std::clamp(c * 235.0f, 0.0f, 240.0f));
            } else if (sh > 0.12f) {
                p[0] = 4; p[1] = 10; p[2] = 22;
                p[3] = static_cast<uint8_t>(std::clamp(sh * 95.0f, 0.0f, 95.0f));
            } else {
                p[0] = p[1] = p[2] = p[3] = 0;
            }
        }
    }
}

// Smooths jagged 1km discrete Radar_1km_SfcPrecipType staircase edges while preserving
// 100% exact ECCC legend RGB hues (blurs alpha coverage mask ONLY — zero RGB muddying).
void smoothRadarPrecipImage(DecodedImage& img) {
    if (!img.valid()) return;
    const int w = img.width;
    const int h = img.height;
    const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);

    const std::vector<uint8_t> origRgba = img.rgba;
    std::vector<float> curA(n, 0.0f);
    std::vector<float> tmpA(n, 0.0f);

    for (size_t i = 0; i < n; ++i) {
        curA[i] = origRgba[i * 4 + 3] / 255.0f;
    }

    auto blurAlphaPass = [&](int rad) {
        const float inv = 1.0f / static_cast<float>(2 * rad + 1);
        // Horizontal pass: curA -> tmpA
        for (int y = 0; y < h; ++y) {
            const size_t row = static_cast<size_t>(y) * w;
            float s = 0.0f;
            for (int k = -rad; k <= rad; ++k) {
                int x = std::clamp(k, 0, w - 1);
                s += curA[row + x];
            }
            for (int x = 0; x < w; ++x) {
                tmpA[row + x] = s * inv;
                int xOut = std::max(0, x - rad);
                int xIn  = std::min(w - 1, x + rad + 1);
                s += curA[row + xIn] - curA[row + xOut];
            }
        }
        // Vertical pass: tmpA -> curA
        for (int x = 0; x < w; ++x) {
            float s = 0.0f;
            for (int k = -rad; k <= rad; ++k) {
                int y = std::clamp(k, 0, h - 1);
                s += tmpA[static_cast<size_t>(y) * w + x];
            }
            for (int y = 0; y < h; ++y) {
                curA[static_cast<size_t>(y) * w + x] = s * inv;
                int yOut = std::max(0, y - rad);
                int yIn  = std::min(h - 1, y + rad + 1);
                s += tmpA[static_cast<size_t>(yIn) * w + x] - tmpA[static_cast<size_t>(yOut) * w + x];
            }
        }
    };

    // Two gentle passes (rad=2 + rad=1) round staircase corners cleanly without washing edges
    blurAlphaPass(2);
    blurAlphaPass(1);

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            const uint8_t origAlpha = origRgba[i * 4 + 3];
            uint8_t* dst = img.rgba.data() + i * 4;

            float a = curA[i];
            if (a < 0.08f) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0;
                continue;
            }

            float shapedA = std::clamp((a - 0.14f) / 0.48f, 0.0f, 1.0f);
            shapedA = shapedA * shapedA * (3.0f - 2.0f * shapedA);
            const uint8_t outAlpha = static_cast<uint8_t>(std::clamp(shapedA * 238.0f, 0.0f, 238.0f));
            if (outAlpha == 0) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0;
                continue;
            }

            if (origAlpha >= 128) {
                // Preserve exact ECCC RGB hue verbatim!
                dst[0] = origRgba[i * 4 + 0];
                dst[1] = origRgba[i * 4 + 1];
                dst[2] = origRgba[i * 4 + 2];
                dst[3] = outAlpha;
            } else {
                // Expanded smooth corner pixel: copy exact RGB from nearest opaque pixel within +-2
                int bestDistSq = 999;
                size_t bestIdx = i;
                for (int dy = -2; dy <= 2; ++dy) {
                    int ny = y + dy;
                    if (ny < 0 || ny >= h) continue;
                    for (int dx = -2; dx <= 2; ++dx) {
                        int nx = x + dx;
                        if (nx < 0 || nx >= w) continue;
                        size_t ni = static_cast<size_t>(ny) * w + nx;
                        if (origRgba[ni * 4 + 3] >= 128) {
                            int d2 = dx * dx + dy * dy;
                            if (d2 < bestDistSq) {
                                bestDistSq = d2;
                                bestIdx = ni;
                            }
                        }
                    }
                }
                if (bestDistSq < 999) {
                    dst[0] = origRgba[bestIdx * 4 + 0];
                    dst[1] = origRgba[bestIdx * 4 + 1];
                    dst[2] = origRgba[bestIdx * 4 + 2];
                    dst[3] = outAlpha;
                } else {
                    dst[0] = dst[1] = dst[2] = dst[3] = 0;
                }
            }
        }
    }
}

} // namespace

RadarEngine::RadarEngine(AppConfig& cfg, WeatherService& weather)
    : cfg_(cfg), weather_(weather) {
    initWindParticles();
    initSnowFlakes();
}

RadarEngine::~RadarEngine() {
    shutdown();
}

void RadarEngine::shutdown() {
    alive_ = false;
    {
        std::lock_guard<std::mutex> lk(threadMu_);
        for (auto& item : bgThreads_) {
            if (item.thread.joinable()) item.thread.join();
        }
        bgThreads_.clear();
    }
    for (auto& [k, tex] : basemapTextures_) GLRenderer::destroyTexture(tex);
    basemapTextures_.clear();
    for (auto& [k, lf] : layerFrames_) {
        for (auto& tex : lf.textures) GLRenderer::destroyTexture(tex);
    }
    layerFrames_.clear();
}

void RadarEngine::spawnBg(std::function<void()> fn) {
    auto doneFlag = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> lk(threadMu_);
    pruneFinishedThreads();
    bgThreads_.push_back({doneFlag, std::thread([fn = std::move(fn), doneFlag]() mutable {
        struct DoneGuard {
            std::shared_ptr<std::atomic<bool>> flag;
            ~DoneGuard() { if (flag) flag->store(true, std::memory_order_release); }
        } guard{doneFlag};
        fn();
    })});
}

void RadarEngine::pruneFinishedThreads() {
    // Caller holds threadMu_
    auto it = bgThreads_.begin();
    while (it != bgThreads_.end()) {
        if (it->done && it->done->load(std::memory_order_acquire)) {
            if (it->thread.joinable()) it->thread.join();
            it = bgThreads_.erase(it);
        } else {
            ++it;
        }
    }
}

bool RadarEngine::loadQuebecBoundary(const std::string& dataDir) {
    json::Value doc = json::parseFile(dataDir + "/quebec_boundary.json");
    if (!doc.isArray()) return false;
    quebecRings_.clear();
    for (const auto& poly : doc.arr) {
        if (!poly.isArray()) continue;
        for (const auto& ring : poly.arr) {
            if (!ring.isArray()) continue;
            GeoRing gr;
            for (const auto& pt : ring.arr) {
                if (pt.isArray() && pt.size() >= 2) {
                    gr.lonLat.emplace_back(pt.at(0).asNumber(), pt.at(1).asNumber());
                }
            }
            if (gr.lonLat.size() >= 3) quebecRings_.push_back(std::move(gr));
        }
    }
    std::fprintf(stderr, "[RadarEngine] Loaded Quebec provincial boundary (%zu rings)\n", quebecRings_.size());
    return !quebecRings_.empty();
}

RadarEngine::TileBounds RadarEngine::computeBounds(double lat, double lon, double zoom) {
    TileBounds b;
    lat = std::clamp(lat, -85.05112878, 85.05112878);
    b.baseZoom = std::clamp(static_cast<int>(std::floor(zoom)), 2, 14);
    b.scale = std::pow(2.0, zoom - b.baseZoom);
    double n = std::pow(2.0, b.baseZoom);
    double totalPx = n * 256.0;

    double latRad = lat * kPi / 180.0;
    double centerX = ((lon + 180.0) / 360.0) * totalPx;
    double centerY = (1.0 - std::log(std::tan(latRad) + 1.0 / std::cos(latRad)) / kPi) * 0.5 * totalPx;

    double halfW = (GLRenderer::LOGICAL_W * 0.5) / b.scale;
    double halfH = (GLRenderer::LOGICAL_H * 0.5) / b.scale;
    b.leftPixel = centerX - halfW;
    b.topPixel = centerY - halfH;
    double rightPixel = centerX + halfW;
    double bottomPixel = centerY + halfH;

    b.minX = (b.leftPixel / totalPx) * 2.0 * kMercOrigin - kMercOrigin;
    b.maxX = (rightPixel / totalPx) * 2.0 * kMercOrigin - kMercOrigin;
    b.maxY = kMercOrigin - (b.topPixel / totalPx) * 2.0 * kMercOrigin;
    b.minY = kMercOrigin - (bottomPixel / totalPx) * 2.0 * kMercOrigin;
    return b;
}

Vec2 RadarEngine::latLonToScreen(double lat, double lon, const TileBounds& b) {
    lat = std::clamp(lat, -85.05112878, 85.05112878);
    double n = std::pow(2.0, b.baseZoom);
    double latRad = lat * kPi / 180.0;
    double wx = ((lon + 180.0) / 360.0) * n * 256.0;
    double wy = (1.0 - std::log(std::tan(latRad) + 1.0 / std::cos(latRad)) / kPi) * 0.5 * n * 256.0;
    float sx = static_cast<float>((wx - b.leftPixel) * b.scale);
    float sy = static_cast<float>((wy - b.topPixel) * b.scale);
    return {sx, sy};
}

MapRegionSpec RadarEngine::getLocalRegion(int idx) const {
    MapRegionSpec r;
    if (idx >= 0 && idx < static_cast<int>(cfg_.localDopplers.size())) {
        const auto& ld = cfg_.localDopplers[idx];
        r.key = "local_" + std::to_string(idx);
        r.displayName = ld.name;
        r.lat = ld.lat;
        r.lon = ld.lon;
        r.zoom = ld.zoom;
        r.isRegional = (ld.zoom <= 6.5);
        r.cities = ld.cities;
        if (r.cities.empty()) r.cities = cfg_.localRadarCities;
    } else {
        r.key = "local_0";
        r.displayName = cfg_.mainCity.displayName;
        r.lat = cfg_.mainCity.lat;
        r.lon = cfg_.mainCity.lon;
        r.zoom = 9.8;
        r.cities = cfg_.localRadarCities;
    }
    return r;
}

MapRegionSpec RadarEngine::getRegionalRegion() const {
    MapRegionSpec r;
    r.key = "regional";
    r.displayName = "Québec Régional";
    r.lat = cfg_.mainCity.lat;
    r.lon = cfg_.mainCity.lon;
    r.zoom = 7.7;
    r.isRegional = true;
    r.cities = cfg_.regionalRadarCities.empty() ? cfg_.localRadarCities : cfg_.regionalRadarCities;
    return r;
}

MapRegionSpec RadarEngine::getAlertRegion(const WeatherAlert& alert) const {
    MapRegionSpec r;
    r.key = "alert_" + alert.cityName;
    r.displayName = alert.area.empty() ? alert.cityName : alert.area;
    r.lat = cfg_.mainCity.lat;
    r.lon = cfg_.mainCity.lon;
    r.zoom = 9.4;
    if (!alert.polygons.empty() && !alert.polygons[0].lonLat.empty()) {
        double minLon = 1e9, maxLon = -1e9, minLat = 1e9, maxLat = -1e9;
        for (const auto& ring : alert.polygons) {
            for (const auto& [lo, la] : ring.lonLat) {
                minLon = std::min(minLon, lo); maxLon = std::max(maxLon, lo);
                minLat = std::min(minLat, la); maxLat = std::max(maxLat, la);
            }
        }
        r.lon = (minLon + maxLon) * 0.5;
        r.lat = (minLat + maxLat) * 0.5;
        double span = std::max(maxLon - minLon, maxLat - minLat);
        if (span > 2.5) r.zoom = 7.8;
        else if (span > 1.2) r.zoom = 8.6;
        else r.zoom = 9.5;
    }
    r.cities = cfg_.regionalRadarCities.empty() ? cfg_.localRadarCities : cfg_.regionalRadarCities;
    return r;
}

std::vector<RadarEngine::PlacedCity> RadarEngine::resolveCityPlacements(
    const MapRegionSpec& region, const TileBounds& b, int maxCities) const {
    std::vector<PlacedCity> placed;
    struct Box { float x1, y1, x2, y2; };
    std::vector<Box> occupied;

    auto overlaps = [&](const Box& a) {
        for (const auto& o : occupied) {
            if (a.x1 < o.x2 && a.x2 > o.x1 && a.y1 < o.y2 && a.y2 > o.y1) return true;
        }
        return false;
    };

    const bool sidebar = cfg_.appearance.is2027() && activeLayer_ == RadarLayerType::Wind;
    const float leftEdge = sidebar ? kWindPanelRight + 12 : 30;
    for (const auto& pin : region.cities) {
        if (static_cast<int>(placed.size()) >= maxCities) break;
        Vec2 p = latLonToScreen(pin.lat, pin.lon, b);
        if (p.y < (sidebar ? 60 : 235) || p.y > 835 || p.x < (sidebar ? leftEdge + 14 : 35) || p.x > 1560) continue;

        float labelW = std::ceil(pin.name.size() * 14.5f) + 28.0f;
        float padX = 14.0f, padY = 12.0f;
        if (sidebar) {
            labelW = std::max(labelW, 224.0f);
            padY = 22;
        }

        Box rightBox{p.x - padX, p.y - 16.0f - padY, p.x + labelW + padX, p.y + 16.0f + padY};
        Box leftBox{p.x - labelW - padX, p.y - 16.0f - padY, p.x + padX, p.y + 16.0f + padY};

        bool useLeft = false;
        bool ok = false;
        if (rightBox.x2 <= 1585.0f && !overlaps(rightBox)) {
            occupied.push_back(rightBox);
            useLeft = false;
            ok = true;
        } else if (leftBox.x1 >= leftEdge && !overlaps(leftBox)) {
            occupied.push_back(leftBox);
            useLeft = true;
            ok = true;
        }
        if (!ok) continue;

        PlacedCity pc;
        pc.name = pin.name;
        pc.lat = pin.lat;
        pc.lon = pin.lon;
        pc.sx = p.x;
        pc.sy = p.y;
        pc.labelLeft = useLeft;

        // Seed wind from cached weather or deterministic microclimate hash
        int spd = 0, gst = 0;
        double deg = 240.0;
        if (weather_.lookupCachedWind(pin.name, pin.lat, pin.lon, spd, deg, gst)) {
            pc.hasWindData = true;
            pc.windSpeedKmh = spd;
            pc.windDirDeg = deg;
            pc.windGustsKmh = gst;
        } else {
            auto snap = weather_.snapshotPtr();
            int baseSpd = std::max(8, snap->current.windSpeed);
            double baseDeg = snap->current.windDeg > 0 ? snap->current.windDeg : 245.0;
            double h = std::sin(pin.lat * 12.9898 + pin.lon * 78.233) * 43758.5453;
            double frac = h - std::floor(h);
            pc.windSpeedKmh = std::max(4, baseSpd + static_cast<int>((frac - 0.5) * 12.0));
            pc.windDirDeg = std::fmod(baseDeg + (frac - 0.5) * 32.0 + 360.0, 360.0);
            pc.windGustsKmh = pc.windSpeedKmh > 25 ? pc.windSpeedKmh + 12 : 0;
        }
        placed.push_back(std::move(pc));
    }
    return placed;
}

void RadarEngine::enqueueBasemapFetch(const MapRegionSpec& region) {
    if (basemapTextures_.count(region.key) || basemapFetching_[region.key]) return;
    basemapFetching_[region.key] = true;

    TileBounds b = computeBounds(region.lat, region.lon, region.zoom);
    std::string key = region.key;
    double regionZoom = region.zoom;

    spawnBg([this, key, b, regionZoom]() {
        if (!alive_) return;

        // 1. Primary: single-request native 1620x1080 ArcGIS World_Imagery HD export
        //    Exact EPSG:3857 bbox match, server-side supersampling, zero tile seams!
        {
            char exportUrl[512];
            std::snprintf(exportUrl, sizeof(exportUrl),
                "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/export"
                "?bbox=%.2f,%.2f,%.2f,%.2f&bboxSR=3857&imageSR=3857&size=%d,%d&format=jpg&f=image",
                b.minX, b.minY, b.maxX, b.maxY, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H);
            HttpResponse resp = HttpClient::get(exportUrl, 9000);
            if (resp.ok() && !resp.body.empty()) {
                DecodedImage img = AssetManager::decodeAutoMemory(resp.body.data(), resp.body.size());
                if (img.valid() && img.width >= 640 && img.height >= 360) {
                    std::lock_guard<std::mutex> lk(uploadMu_);
                    pendingUploads_.push_back({key, std::move(img), -1, ""});
                    return;
                }
            }
        }

        // 2. Fallback: high-resolution bilinear tile stitching (rounded zoom for >=1:1 sharpness)
        DecodedImage canvas;
        canvas.width = GLRenderer::LOGICAL_W;
        canvas.height = GLRenderer::LOGICAL_H;
        canvas.rgba.resize(static_cast<size_t>(canvas.width) * canvas.height * 4);
        for (int i = 0; i < canvas.width * canvas.height; ++i) {
            canvas.rgba[i * 4 + 0] = 11;
            canvas.rgba[i * 4 + 1] = 22;
            canvas.rgba[i * 4 + 2] = 38;
            canvas.rgba[i * 4 + 3] = 255;
        }

        int tileZoom = std::clamp(static_cast<int>(std::round(regionZoom)), 2, 14);
        double tileScale = std::pow(2.0, regionZoom - tileZoom);
        double n = std::pow(2.0, tileZoom);
        double totalPx = n * 256.0;
        double leftPx = ((b.minX + kMercOrigin) / (2.0 * kMercOrigin)) * totalPx;
        double topPx = ((kMercOrigin - b.maxY) / (2.0 * kMercOrigin)) * totalPx;

        int maxTile = (1 << tileZoom) - 1;
        int txMin = static_cast<int>(std::floor(leftPx / 256.0));
        int tyMin = static_cast<int>(std::floor(topPx / 256.0));
        int txMax = static_cast<int>(std::floor((leftPx + GLRenderer::LOGICAL_W / tileScale) / 256.0));
        int tyMax = static_cast<int>(std::floor((topPx + GLRenderer::LOGICAL_H / tileScale) / 256.0));

        int tileScreenSize = static_cast<int>(std::ceil(256.0 * tileScale)) + 1;
        for (int ty = std::max(0, tyMin); ty <= std::min(maxTile, tyMax) && alive_; ++ty) {
            for (int tx = txMin; tx <= txMax && alive_; ++tx) {
                int wtx = ((tx % (maxTile + 1)) + (maxTile + 1)) % (maxTile + 1);
                char url[256];
                std::snprintf(url, sizeof(url),
                    "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/%d/%d/%d",
                    tileZoom, ty, wtx);
                HttpResponse resp = HttpClient::get(url, 5000);
                if (resp.ok() && !resp.body.empty()) {
                    DecodedImage tile = AssetManager::decodeAutoMemory(resp.body.data(), resp.body.size());
                    if (tile.valid()) {
                        int dx = static_cast<int>(std::floor((tx * 256.0 - leftPx) * tileScale));
                        int dy = static_cast<int>(std::floor((ty * 256.0 - topPx) * tileScale));
                        blitScaledRGBA(canvas, tile, dx, dy, tileScreenSize, tileScreenSize);
                    }
                }
            }
        }

        std::lock_guard<std::mutex> lk(uploadMu_);
        pendingUploads_.push_back({key, std::move(canvas), -1, ""});
    });
}

void RadarEngine::enqueueWmsFetch(const MapRegionSpec& region, RadarLayerType layer) {
    if (layer != RadarLayerType::Radar && layer != RadarLayerType::Satellite && layer != RadarLayerType::Snow) return;

    std::string ltype = (layer == RadarLayerType::Radar) ? "radar"
                      : (layer == RadarLayerType::Satellite) ? "sat" : "snow";
    std::string lkey = region.key + "_" + ltype;

    auto& lf = layerFrames_[lkey];
    int64_t now = nowEpochMs();
    if (lf.fetching || (!lf.textures.empty() && (now - lf.fetchedAtMs) < 300000)) return;
    lf.fetching = true;

    TileBounds b = computeBounds(region.lat, region.lon, region.zoom);
    int numFrames = (layer == RadarLayerType::Radar) ? 8 : (layer == RadarLayerType::Satellite) ? 6 : 1;
    lf.textures.resize(numFrames, 0);
    lf.timestamps.resize(numFrames, 0);
    lf.fetchedAtMs = now;

    // Full native 1620x1080 HD WMS for Radar & Snow, 1280x854 for Satellite clouds
    const int reqW = (layer == RadarLayerType::Satellite) ? 1280 : GLRenderer::LOGICAL_W;
    const int reqH = (layer == RadarLayerType::Satellite) ? 854  : GLRenderer::LOGICAL_H;

    spawnBg([this, lkey, layer, b, region, numFrames, reqW, reqH]() {
        if (!alive_) return;
        int64_t nowSec = nowEpochMs() / 1000;

        auto fetchOneFrame = [&](int i) {
            if (!alive_) return;
            char url[1024];
            int64_t frameTs = 0;
            if (layer == RadarLayerType::Radar) {
                // ECCC GeoMet 1km Surface Precipitation Type Doppler (Rain / Mixed / Snow / Hail / Freezing Rain)
                int64_t latest = ((nowSec - 540) / 360) * 360;
                frameTs = latest - (numFrames - 1 - i) * 360;
                std::string iso = formatIsoUtc(frameTs);
                std::snprintf(url, sizeof(url),
                    "https://geo.weather.gc.ca/geomet?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap"
                    "&BBOX=%.2f,%.2f,%.2f,%.2f&CRS=EPSG:3857&WIDTH=%d&HEIGHT=%d"
                    "&LAYERS=Radar_1km_SfcPrecipType&STYLES=SfcPrecipType_Dis_Fr&FORMAT=image/png&TRANSPARENT=TRUE&TIME=%s",
                    b.minX, b.minY, b.maxX, b.maxY, reqW, reqH, iso.c_str());
            } else if (layer == RadarLayerType::Satellite) {
                int64_t latestHr = (nowSec / 3600) * 3600;
                frameTs = latestHr - (numFrames - 1 - i) * 3600;
                int64_t refTs = ((std::min(frameTs - 3600, nowSec - 10800)) / 21600) * 21600;
                const char* wmsLayer = (region.zoom <= 6.2) ? "RDPS_10km_TotalCloudCover" : "HRDPS.CONTINENTAL_NT";
                std::snprintf(url, sizeof(url),
                    "https://geo.weather.gc.ca/geomet?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap"
                    "&BBOX=%.2f,%.2f,%.2f,%.2f&CRS=EPSG:3857&WIDTH=%d&HEIGHT=%d"
                    "&LAYERS=%s&STYLES=CLOUD&FORMAT=image/png&TRANSPARENT=TRUE&INTERPOLATION=TRUE&TIME=%s&DIM_REFERENCE_TIME=%s",
                    b.minX, b.minY, b.maxX, b.maxY, reqW, reqH, wmsLayer,
                    formatIsoUtc(frameTs).c_str(), formatIsoUtc(refTs).c_str());
            } else {
                frameTs = ((nowSec - 540) / 360) * 360;
                std::snprintf(url, sizeof(url),
                    "https://geo.weather.gc.ca/geomet?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap"
                    "&BBOX=%.2f,%.2f,%.2f,%.2f&CRS=EPSG:3857&WIDTH=%d&HEIGHT=%d"
                    "&LAYERS=RADAR_1KM_RSNO&STYLES=Radar-Snow_14colors&INTERPOLATION=TRUE&FORMAT=image/png&TRANSPARENT=TRUE&TIME=%s",
                    b.minX, b.minY, b.maxX, b.maxY, reqW, reqH, formatIsoUtc(frameTs).c_str());
            }

            HttpResponse resp = HttpClient::get(url, 12000);
            DecodedImage img;
            if (resp.ok() && !resp.body.empty()) {
                img = AssetManager::decodePngMemory(resp.body.data(), resp.body.size());
            }
            // Resilient fallback to RADAR_1KM_RRAI if Radar_1km_SfcPrecipType returns a transient error
            if (!img.valid() && layer == RadarLayerType::Radar && alive_) {
                std::string iso = formatIsoUtc(frameTs);
                std::snprintf(url, sizeof(url),
                    "https://geo.weather.gc.ca/geomet?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap"
                    "&BBOX=%.2f,%.2f,%.2f,%.2f&CRS=EPSG:3857&WIDTH=%d&HEIGHT=%d"
                    "&LAYERS=RADAR_1KM_RRAI&STYLES=Radar-Rain_14colors&INTERPOLATION=TRUE&FORMAT=image/png&TRANSPARENT=TRUE&TIME=%s",
                    b.minX, b.minY, b.maxX, b.maxY, reqW, reqH, iso.c_str());
                HttpResponse fb = HttpClient::get(url, 12000);
                if (fb.ok() && !fb.body.empty()) {
                    img = AssetManager::decodePngMemory(fb.body.data(), fb.body.size());
                }
            }
            if (img.valid()) {
                if (layer == RadarLayerType::Satellite) processCloudImage(img);
                else if (layer == RadarLayerType::Radar) smoothRadarPrecipImage(img);
                std::lock_guard<std::mutex> lk(uploadMu_);
                pendingUploads_.push_back({"", std::move(img), i, lkey, frameTs});
            }
        };

        // Fetch multi-frame loops in parallel (up to 4 concurrent GeoMet requests)
        if (numFrames <= 1) {
            fetchOneFrame(0);
        } else {
            std::atomic<int> nextIdx{0};
            int workerCount = std::min(4, numFrames);
            std::vector<std::thread> workers;
            workers.reserve(workerCount);
            for (int w = 0; w < workerCount; ++w) {
                workers.emplace_back([&]() {
                    while (alive_) {
                        int idx = nextIdx.fetch_add(1);
                        if (idx >= numFrames) break;
                        fetchOneFrame(idx);
                    }
                });
            }
            for (auto& t : workers) {
                if (t.joinable()) t.join();
            }
        }

        // Notify render thread that WMS batch finished so 5-min refresh can re-trigger later
        {
            std::lock_guard<std::mutex> lk(uploadMu_);
            pendingUploads_.push_back({"", {}, -2, lkey});
        }
    });
}

void RadarEngine::enqueueWindSnowDataFetch(const std::string& regionKey, std::vector<PlacedCity> cities, RadarLayerType layer) {
    if (cities.empty()) return;
    {
        std::lock_guard<std::mutex> lk(envMu_);
        if (layer == RadarLayerType::Snow && snowCityCache_.count(regionKey)) return;
        auto wind = windCityCache_.find(regionKey);
        if (layer == RadarLayerType::Wind && wind != windCityCache_.end()) {
            if (!cfg_.appearance.is2027() || nowEpochMs() - wind->second.fetchedAtMs < 600000) return;
            windCityCache_.erase(wind);
        }
    }

    spawnBg([this, regionKey, cities = std::move(cities), layer]() mutable {
        if (!alive_) return;
        std::ostringstream lats, lons;
        for (size_t i = 0; i < cities.size(); ++i) {
            if (i) { lats << ','; lons << ','; }
            lats << cities[i].lat;
            lons << cities[i].lon;
        }
        std::string url;
        if (layer == RadarLayerType::Snow) {
            url = "https://api.open-meteo.com/v1/forecast?latitude=" + lats.str() +
                  "&longitude=" + lons.str() +
                  "&current=snow_depth,snowfall&daily=snowfall_sum&timezone=auto";
        } else {
            url = "https://api.open-meteo.com/v1/forecast?latitude=" + lats.str() +
                  "&longitude=" + lons.str() +
                  "&current=wind_speed_10m,wind_direction_10m,wind_gusts_10m&timezone=auto";
        }

        json::Value doc = HttpClient::getJson(url, 6000);
        if (!doc.isArray() && !doc.isObject()) return;
        auto parseOne = [&](size_t idx, const json::Value& item) {
            if (idx >= cities.size() || !item.isObject()) return;
            const auto& cur = item.get("current");
            if (layer == RadarLayerType::Snow) {
                double depthM = cur.get("snow_depth").asNumber(0.0);
                double dailySum = item.get("daily").get("snowfall_sum").at(0).asNumber(0.0);
                cities[idx].snowCm = std::max(static_cast<int>(std::llround(depthM * 100.0)),
                                              static_cast<int>(std::llround(dailySum)));
            } else {
                if (cur.get("wind_speed_10m").isNumber()) {
                    cities[idx].hasWindData = true;
                    cities[idx].windSpeedKmh = static_cast<int>(std::llround(cur.get("wind_speed_10m").asNumber(10.0)));
                    cities[idx].windDirDeg = cur.get("wind_direction_10m").asNumber(240.0);
                    cities[idx].windGustsKmh = static_cast<int>(std::llround(cur.get("wind_gusts_10m").asNumber(0.0)));
                }
            }
        };
        if (doc.isArray()) {
            for (size_t i = 0; i < doc.size(); ++i) parseOne(i, doc.at(i));
        } else if (doc.isObject()) {
            parseOne(0, doc);
        }

        std::lock_guard<std::mutex> lk(envMu_);
        if (layer == RadarLayerType::Snow) snowCityCache_[regionKey] = std::move(cities);
        else windCityCache_[regionKey] = {std::move(cities), nowEpochMs()};
    });
}

void RadarEngine::processPendingUploads() {
    std::deque<PendingUpload> batch;
    {
        std::lock_guard<std::mutex> lk(uploadMu_);
        batch.swap(pendingUploads_);
    }
    for (auto& u : batch) {
        if (u.frameIdx == -2) {
            auto it = layerFrames_.find(u.layerKey);
            if (it != layerFrames_.end()) {
                it->second.fetching = false;
                bool anyValid = false;
                for (GLuint t : it->second.textures) {
                    if (t != 0) { anyValid = true; break; }
                }
                if (!anyValid) {
                    // Retry in 30s instead of locking out for 5 minutes when all frames failed
                    it->second.fetchedAtMs = nowEpochMs() - 270000;
                }
            }
            continue;
        }
        if (!u.img.valid()) continue;
        GLuint tex = GLRenderer::createTextureRGBA(u.img.width, u.img.height, u.img.rgba.data(), true, true);
        if (u.frameIdx < 0) {
            if (basemapTextures_[u.cacheKey]) GLRenderer::destroyTexture(basemapTextures_[u.cacheKey]);
            basemapTextures_[u.cacheKey] = tex;
            basemapFetching_[u.cacheKey] = false;
        } else {
            auto& lf = layerFrames_[u.layerKey];
            if (u.frameIdx >= static_cast<int>(lf.textures.size())) lf.textures.resize(u.frameIdx + 1, 0);
            if (u.frameIdx >= static_cast<int>(lf.timestamps.size())) lf.timestamps.resize(u.frameIdx + 1, 0);
            if (lf.textures[u.frameIdx]) GLRenderer::destroyTexture(lf.textures[u.frameIdx]);
            lf.textures[u.frameIdx] = tex;
            lf.timestamps[u.frameIdx] = u.timestampSec;
        }
    }
}

void RadarEngine::activate(const MapRegionSpec& region, RadarLayerType layer, const std::vector<WeatherAlert>* alerts) {
    active_ = true;
    activeRegion_ = region;
    activeLayer_ = layer;
    activeBounds_ = computeBounds(region.lat, region.lon, region.zoom);
    slideElapsedSec_ = 0.0f;
    activeAlerts_ = alerts ? *alerts : std::vector<WeatherAlert>{};

    int maxCities = (layer == RadarLayerType::AlertMap) ? 12 : 10;
    placedCities_ = resolveCityPlacements(region, activeBounds_, maxCities);

    enqueueBasemapFetch(region);
    if (layer == RadarLayerType::Radar || layer == RadarLayerType::Satellite || layer == RadarLayerType::Snow) {
        enqueueWmsFetch(region, layer);
    }
    if (layer == RadarLayerType::Wind || layer == RadarLayerType::Snow) {
        enqueueWindSnowDataFetch(region.key, placedCities_, layer);
    }
}

void RadarEngine::prefetch(const MapRegionSpec& region, RadarLayerType layer) {
    enqueueBasemapFetch(region);
    if (layer == RadarLayerType::Radar || layer == RadarLayerType::Satellite || layer == RadarLayerType::Snow) {
        enqueueWmsFetch(region, layer);
    }
}

void RadarEngine::deactivate() {
    active_ = false;
}

void RadarEngine::initWindParticles() {
    windParticles_.resize(340);
    for (auto& p : windParticles_) {
        p.x = static_cast<float>(std::rand() % GLRenderer::LOGICAL_W);
        p.y = 220.0f + static_cast<float>(std::rand() % 660);
        p.maxLifeSec = 2.4f + (std::rand() % 200) * 0.01f; // 2.4s .. 4.4s real-time lifetime
        p.ageSec = (std::rand() % 100) * 0.01f * p.maxLifeSec;
        p.trailSampleAcc = 0.0f;
        p.speedMult = 0.78f + (std::rand() % 45) * 0.01f;
        p.trail.clear();
        p.trail.reserve(16);
    }
}

void RadarEngine::initSnowFlakes() {
    snowFlakes_.resize(85);
    for (size_t i = 0; i < snowFlakes_.size(); ++i) {
        auto& f = snowFlakes_[i];
        f.foreground = (i % 4 == 0);
        f.x = static_cast<float>(std::rand() % GLRenderer::LOGICAL_W);
        f.y = static_cast<float>(std::rand() % GLRenderer::LOGICAL_H);
        f.size = f.foreground ? (3.2f + (std::rand() % 22) * 0.1f) : (1.4f + (std::rand() % 16) * 0.1f);
        f.speedY = f.foreground ? (68.0f + (std::rand() % 42)) : (34.0f + (std::rand() % 32)); // px/sec
        f.phase = (std::rand() % 628) * 0.01f;
        f.alpha = f.foreground ? (0.48f + (std::rand() % 28) * 0.01f) : (0.35f + (std::rand() % 40) * 0.01f);
    }
}

void RadarEngine::updateAndDrawWind(GLRenderer& r, TextRenderer& tr, float dtSec, float slideElapsed) {
    // Sync fetched Open-Meteo wind data if available
    {
        std::lock_guard<std::mutex> lk(envMu_);
        auto it = windCityCache_.find(activeRegion_.key);
        if (it != windCityCache_.end() && it->second.cities.size() == placedCities_.size()) {
            for (size_t i = 0; i < placedCities_.size(); ++i) {
                const auto& obs = it->second.cities[i];
                placedCities_[i].windSpeedKmh = obs.windSpeedKmh;
                placedCities_[i].windDirDeg = obs.windDirDeg;
                placedCities_[i].windGustsKmh = obs.windGustsKmh;
                placedCities_[i].hasWindData = obs.hasWindData;
            }
        }
    }

    dtSec = std::clamp(dtSec, 0.0f, 0.05f);

    // 1. Velocity Glow Field (2.0s cubic ease-out bloom)
    float t = std::clamp(slideElapsed / 2.0f, 0.0f, 1.0f);
    float ease = 1.0f - std::pow(1.0f - t, 3.0f);
    for (const auto& c : placedCities_) {
        float rad = (180.0f + std::min(c.windSpeedKmh * 4.0f, 220.0f)) * ease;
        Color col = windSpeedColor(c.windSpeedKmh, 0.28f * ease);
        r.drawRadialGlow(c.sx, c.sy, rad, rad, col, col.withAlpha(0.0f));
    }

    // 2. 340 Framerate-Independent Broadcast IDW Wind Streamlines (identical smooth speed at 30/60/120fps)
    constexpr float kTrailSampleIntervalSec = 0.032f;
    constexpr size_t kMaxTrailPts = 14;
    std::vector<Vec2> drawPts;
    drawPts.reserve(kMaxTrailPts + 1);

    for (auto& p : windParticles_) {
        // IDW vector interpolation across placedCities_
        float sumU = 0.0f, sumV = 0.0f, sumW = 0.0f;
        for (const auto& c : placedCities_) {
            float dx = p.x - c.sx;
            float dy = p.y - c.sy;
            float w = 1.0f / (dx * dx + dy * dy + 1600.0f);
            double rad = c.windDirDeg * kPi / 180.0;
            // Meteorological "from" direction -> flow direction
            float u = static_cast<float>(-std::sin(rad) * std::max(6, c.windSpeedKmh));
            float v = static_cast<float>( std::cos(rad) * std::max(6, c.windSpeedKmh));
            sumU += u * w;
            sumV += v * w;
            sumW += w;
        }
        float vx = (sumW > 0.0f) ? (sumU / sumW) : 12.0f;
        float vy = (sumW > 0.0f) ? (sumV / sumW) : 4.0f;
        float spd = std::hypot(vx, vy);

        // Graceful broadcast meteorology speed in logical pixels/sec (calm 42 px/s .. strong 195 px/s)
        float speedPxPerSec = std::clamp(spd * 3.8f, 42.0f, 195.0f) * p.speedMult;
        float stepPx = speedPxPerSec * dtSec;
        if (spd > 0.01f) {
            p.x += (vx / spd) * stepPx;
            p.y += (vy / spd) * stepPx;
        }

        if (p.trail.empty()) {
            p.trail.push_back({p.x, p.y});
        } else {
            p.trailSampleAcc += dtSec;
            if (p.trailSampleAcc >= kTrailSampleIntervalSec) {
                p.trailSampleAcc -= kTrailSampleIntervalSec;
                p.trail.push_back({p.x, p.y});
                if (p.trail.size() > kMaxTrailPts) p.trail.erase(p.trail.begin());
            }
        }

        p.ageSec += dtSec;
        if (p.ageSec >= p.maxLifeSec || p.x < -25 || p.x > GLRenderer::LOGICAL_W + 25 || p.y < 180 || p.y > 960) {
            p.x = static_cast<float>(std::rand() % GLRenderer::LOGICAL_W);
            p.y = 220.0f + static_cast<float>(std::rand() % 660);
            p.ageSec = 0.0f;
            p.trailSampleAcc = 0.0f;
            p.trail.clear();
            continue;
        }

        float lifeAlpha = std::sin((p.ageSec / p.maxLifeSec) * static_cast<float>(kPi));
        drawPts.assign(p.trail.begin(), p.trail.end());
        if (drawPts.empty() || std::hypot(drawPts.back().x - p.x, drawPts.back().y - p.y) > 0.5f) {
            drawPts.push_back({p.x, p.y});
        }
        if (drawPts.size() >= 2) {
            Color baseCol = windSpeedColor(static_cast<int>(spd), 1.0f);
            // Soft luminous outer aura + crisp tapered streamline ribbon + glowing head spark
            r.drawTaperedPolyline(drawPts, 0.8f, 5.2f,
                                  baseCol.withAlpha(0.0f), baseCol.withAlpha(lifeAlpha * 0.22f));
            r.drawTaperedPolyline(drawPts, 0.6f, 2.5f,
                                  baseCol.withAlpha(0.0f), baseCol.withAlpha(lifeAlpha * 0.90f));
            r.drawCircle(p.x, p.y, 2.2f, Color::rgba(1.0f, 1.0f, 1.0f, lifeAlpha * 0.92f));
        }
    }

    // 3. City Wind Badges (rotated vector arrowhead + speed + gust pill)
    bool metric = cfg_.appearance.isMetric();
    const bool horizon = cfg_.appearance.is2027();
    for (const auto& c : placedCities_) {
        if (horizon && !c.hasWindData) continue;
        Color spdCol = windSpeedColor(c.windSpeedKmh, 0.95f);
        r.drawRadialGlow(c.sx, c.sy, 14.0f, 14.0f, spdCol.withAlpha(0.32f), spdCol.withAlpha(0.0f));
        r.drawCircle(c.sx, c.sy, 6.0f, spdCol, 2.0f, Color::rgba(1, 1, 1, 0.92f));

        // City name
        TextStyle nameSt;
        nameSt.font = FontId::InterstateBold;
        nameSt.size = horizon ? 28 : 25;
        nameSt.color = Color::rgba(1, 1, 1, 1);
        nameSt.stroke = true;
        nameSt.strokeWidth = 2.0f;
        nameSt.align = c.labelLeft ? TextAlign::Right : TextAlign::Left;
        float tx = c.labelLeft ? (c.sx - 14.0f) : (c.sx + 14.0f);
        tr.drawText(r, c.name, tx, c.sy - (horizon ? 30 : 24), nameSt);

        // Wind badge pill below name
        int dispSpd = metric ? c.windSpeedKmh : static_cast<int>(std::llround(c.windSpeedKmh * 0.621371));
        std::string spdTxt = std::to_string(dispSpd) + (metric ? " km/h" : " mph");
        float badgeW = tr.measureWidth(spdTxt, FontId::InterstateBlackCn, 20) + 36.0f;
        float bx = c.labelLeft ? (c.sx - 14.0f - badgeW) : (c.sx + 14.0f);
        bool showGust = c.windGustsKmh > c.windSpeedKmh && c.windGustsKmh >= 25;
        if (horizon && c.labelLeft && showGust) bx -= 90;
        float by = c.sy + 4.0f;
        r.drawRoundedRect(bx, by, badgeW, 26.0f, 6.0f,
                          horizon ? Color::hex(0x0b253a, 0.94f) : Color::rgba8(6, 18, 40, 222),
                          horizon ? Color::hex(0x0b253a, 0.85f) : Color::rgba8(10, 28, 58, 228),
                          1.2f, windSpeedColor(c.windSpeedKmh, 0.78f));

        // Crisp directional vector arrowhead inside badge
        float ax = bx + 14.0f, ay = by + 13.0f;
        float flowAng = static_cast<float>((c.windDirDeg + 180.0) * kPi / 180.0);
        float fx = std::sin(flowAng), fy = -std::cos(flowAng);
        float rx = -fy, ry = fx;
        r.drawLine(ax - fx * 6.5f, ay - fy * 6.5f, ax + fx * 3.5f, ay + fy * 3.5f, 2.0f, spdCol);
        std::vector<Vec2> head = {
            {ax + fx * 7.5f, ay + fy * 7.5f},
            {ax + fx * 1.0f + rx * 4.2f, ay + fy * 1.0f + ry * 4.2f},
            {ax + fx * 1.0f - rx * 4.2f, ay + fy * 1.0f - ry * 4.2f},
        };
        r.drawFilledPolygon(head, Color::rgba(1, 1, 1, 0.96f));

        TextStyle valSt;
        valSt.font = FontId::InterstateBlackCn;
        valSt.size = 20;
        valSt.color = Color::hex(0xe0f2fe);
        valSt.shadow = false;
        tr.drawText(r, spdTxt, bx + 28.0f, by + 3.0f, valSt);

        if (showGust) {
            int dispG = metric ? c.windGustsKmh : static_cast<int>(std::llround(c.windGustsKmh * 0.621371));
            std::string gTxt = (horizon ? "Raf. " : "RAF ") + std::to_string(dispG);
            float gw = tr.measureWidth(gTxt, FontId::InterstateBold, 15) + 12.0f;
            r.drawRoundedRect(bx + badgeW + 5.0f, by + 2.0f, gw, 22.0f, 5.0f,
                              horizon ? Color::hex(0xe11d48) : Color::rgba8(153, 27, 27, 220),
                              horizon ? Color::hex(0xe11d48, 0.72f) : Color::rgba8(127, 29, 29, 220),
                              1.0f, Color::hex(0xfca5a5, 0.8f));
            TextStyle gs;
            gs.font = FontId::InterstateBold;
            gs.size = 15;
            gs.color = Color::hex(horizon ? 0xf8fafc : 0xfecaca);
            gs.shadow = false;
            tr.drawText(r, gTxt, bx + badgeW + 11.0f, by + 5.0f, gs);
        }
    }
}

void RadarEngine::drawWindPanel(GLRenderer& r, TextRenderer& tr, float alpha, float timeSec) const {
    const Color white = Color::hex(0xf8fafc, alpha);
    const Color blue = Color::hex(0x38bdf8, alpha);
    const Color rule = white.mulAlpha(0.22f);
    const bool metric = cfg_.appearance.isMetric();
    auto speed = [metric](int kmh) {
        return std::to_string(metric ? kmh : static_cast<int>(std::lround(kmh * 0.621371)));
    };
    const std::string unit = metric ? " km/h" : " mph";
    auto text = [&](const std::string& value, float x, float y, int size, float width, Color color,
                    FontId font = FontId::InterstateBold, TextAlign align = TextAlign::Left) {
        TextStyle st;
        st.font = font;
        st.size = tr.fitFontSize(value, font, size, 16, width);
        st.color = color;
        st.align = align;
        st.shadow = false;
        tr.drawTextEllipsis(r, value, x, y + (size - st.size) * 0.5f, width, st);
    };
    // The flow field can use estimated vectors; station rankings must not.
    std::vector<const PlacedCity*> cities;
    for (const auto& c : placedCities_) if (c.hasWindData) cities.push_back(&c);
    auto gust = [](const PlacedCity* c) { return c->windGustsKmh > c->windSpeedKmh ? c->windGustsKmh : 0; };
    std::stable_sort(cities.begin(), cities.end(), [&](const auto* a, const auto* b) {
        if (gust(a) != gust(b)) return gust(a) > gust(b);
        return a->windSpeedKmh > b->windSpeedKmh;
    });
    const size_t count = std::min<size_t>(6, cities.size());
    const float trim = count ? (6 - count) * 51 : 389;
    constexpr float width = kWindPanelRight - 42;
    r.drawDropShadow(42, 48, width, 814 - trim, 20, 24, 8, 0.45f * alpha);
    r.drawHorizonGlassPanel(42, 48, width, 814 - trim, 20.0f, timeSec, alpha, false, 27.0f, 106.0f);
    text("MÉTÉO · EN DIRECT", 66, 71, 24, 360, blue);
    text("CHAMP DES VENTS", 64, 106, 41, 362, white, FontId::InterstateBlack);
    text(activeRegion_.displayName, 66, 161, 25, 360, white.mulAlpha(0.82f), FontId::InterstateRegular);
    r.drawRect(43, 211, width - 2, 2, blue.mulAlpha(0.4f));

    std::string summary = "Données de vent indisponibles";
    if (!cities.empty()) {
        const auto& peak = *cities.front();
        const bool hasGust = gust(&peak) > 0;
        r.drawHorizonInsetCard(62, 236, 366, 366 - trim, 14.0f, timeSec, 0.4f, alpha, false, false);
        text(hasGust ? "RAFALES MAXIMALES" : "VENTS SOUTENUS", 78, 252, 21, 330, blue);
        summary = (hasGust ? "Rafales jusqu’à " : "Vent jusqu’à ") +
                  speed(std::max(peak.windGustsKmh, peak.windSpeedKmh)) + unit + " à " + peak.name;
    }
    const int maxSpdRef = (!cities.empty()) ? std::max(25, std::max(cities.front()->windGustsKmh, cities.front()->windSpeedKmh)) : 60;
    for (size_t i = 0; i < count; ++i) {
        const auto& c = *cities[i];
        const float y = 297 + 51 * i;
        if (i) r.drawRect(78, y - 12, 334, 1, rule);
        std::string value = speed(c.windSpeedKmh) + unit;
        if (c.windGustsKmh > c.windSpeedKmh) value += " · Raf. " + speed(c.windGustsKmh);
        float vw = std::min(164.0f, tr.measureWidth(value, FontId::InterstateBold, 19));
        text(c.name, 78, y, 21, 324 - vw, white, FontId::InterstateRegular);
        text(value, 412, y + 1, 19, vw, white, FontId::InterstateBold, TextAlign::Right);
        // Subtle proportional wind-speed bar tucked cleanly under row text (zero layout change)
        int effSpd = std::max(c.windSpeedKmh, c.windGustsKmh);
        float barW = 334.0f * std::clamp(static_cast<float>(effSpd) / static_cast<float>(maxSpdRef), 0.12f, 1.0f);
        Color barCol = windSpeedColor(effSpd, 0.55f * alpha);
        r.drawGradientRect(78.0f, y + 32.0f, barW, 2.5f,
                           barCol.mulAlpha(0.35f), barCol, barCol.mulAlpha(0.35f), barCol);
    }
    const float noteY = 625 - trim;
    r.drawHorizonInsetCard(62, noteY, 366, 94, 12.0f, timeSec, 1.1f, alpha, true, false);
    r.drawRoundedRect(64, noteY + 5, 5, 84, 2, blue, blue);
    TextStyle note;
    note.font = FontId::InterstateRegular;
    note.size = 22;
    note.color = white;
    note.shadow = false;
    tr.drawTextWrapped(r, summary, 84, noteY + 17, 333, 28, 2, note);
    const float legendY = noteY + 116;
    r.drawRect(43, legendY, width - 2, 1, rule);
    text("ÉCHELLE DES VENTS", 245, legendY + 14, 20, 356, white, FontId::InterstateBold, TextAlign::Center);
    constexpr int stops[] = {0, 12, 25, 40, 60, 80};
    for (int i = 0; i < 5; ++i) {
        Color a = windSpeedColor(stops[i], alpha), b = windSpeedColor(stops[i + 1], alpha);
        r.drawGradientRect(65 + 72 * i, legendY + 53, 72, 12, a, b, a, b);
    }
    text("Calme", 65, legendY + 72, 18, 82, white, FontId::InterstateRegular);
    text("Modéré", 167, legendY + 72, 18, 82, white, FontId::InterstateRegular);
    text("Fort", 280, legendY + 72, 18, 60, white, FontId::InterstateRegular);
    text(speed(80) + "+" + unit, 425, legendY + 72, 18, 90, white, FontId::InterstateRegular, TextAlign::Right);
}

void RadarEngine::updateAndDrawSnow(GLRenderer& r, TextRenderer& tr, float dtSec, float slideElapsed) {
    {
        std::lock_guard<std::mutex> lk(envMu_);
        auto it = snowCityCache_.find(activeRegion_.key);
        if (it != snowCityCache_.end() && it->second.size() == placedCities_.size()) {
            for (size_t i = 0; i < placedCities_.size(); ++i) {
                placedCities_[i].snowCm = it->second[i].snowCm;
            }
        }
    }

    float waveT = std::clamp(slideElapsed / 2.2f, 0.0f, 1.0f);
    float waveFront = 1.0f - std::pow(1.0f - waveT, 3.0f);

    // 1. Station snow contour gradients
    for (const auto& c : placedCities_) {
        float diagPos = (c.sx / GLRenderer::LOGICAL_W + c.sy / GLRenderer::LOGICAL_H) * 0.5f;
        float reveal = std::clamp((waveFront - diagPos * 0.6f) / 0.4f, 0.0f, 1.0f);
        if (reveal <= 0.01f) continue;

        float rad = (150.0f + std::min(c.snowCm * 7.0f, 260.0f)) * reveal;
        Color col = (c.snowCm >= 35) ? Color::hex(0xd72d82, 0.40f * reveal)
                  : (c.snowCm >= 20) ? Color::hex(0xa855f7, 0.36f * reveal)
                  : (c.snowCm >= 10) ? Color::hex(0xc4b5fd, 0.34f * reveal)
                  : (c.snowCm >= 2)  ? Color::hex(0x7dd3fc, 0.32f * reveal)
                  : Color::hex(0x00e5ff, 0.14f * reveal);
        r.drawRadialGlow(c.sx, c.sy, rad, rad, col, col.withAlpha(0.0f));
    }

    // 2. 85 Framerate-Independent Depth-Layered Drifting Snowflakes
    dtSec = std::clamp(dtSec, 0.0f, 0.05f);
    for (auto& f : snowFlakes_) {
        f.y += f.speedY * dtSec;
        f.x += std::sin(slideElapsed * 1.35f + f.phase) * (f.foreground ? 38.0f : 22.0f) * dtSec;
        if (f.y > GLRenderer::LOGICAL_H) { f.y = 0.0f; f.x = static_cast<float>(std::rand() % GLRenderer::LOGICAL_W); }
        if (f.x < 0) f.x += GLRenderer::LOGICAL_W;
        if (f.x > GLRenderer::LOGICAL_W) f.x -= GLRenderer::LOGICAL_W;
        if (f.foreground) {
            r.drawRadialGlow(f.x, f.y, f.size * 2.4f, f.size * 2.4f,
                             Color::rgba(0.88f, 0.97f, 1.0f, f.alpha * 0.55f),
                             Color::rgba(0.88f, 0.97f, 1.0f, 0.0f));
        }
        r.drawCircle(f.x, f.y, f.size, Color::rgba(0.94f, 0.98f, 1.0f, f.alpha));
    }

    // 3. Snow depth city badges
    bool metric = cfg_.appearance.isMetric();
    for (const auto& c : placedCities_) {
        r.drawCircle(c.sx, c.sy, 6.0f, Color::hex(0xe0f7fa, 0.95f), 2.0f, Color::hex(0x38bdf8));
        TextStyle nameSt;
        nameSt.font = FontId::InterstateBold;
        nameSt.size = 25;
        nameSt.color = Color::rgba(1, 1, 1, 1);
        nameSt.stroke = true;
        nameSt.strokeWidth = 2.0f;
        nameSt.align = c.labelLeft ? TextAlign::Right : TextAlign::Left;
        float tx = c.labelLeft ? (c.sx - 14.0f) : (c.sx + 14.0f);
        tr.drawText(r, c.name, tx, c.sy - 24.0f, nameSt);

        std::string snowTxt = metric
            ? (std::to_string(c.snowCm) + " cm")
            : (std::to_string(static_cast<int>(std::llround(c.snowCm / 2.54))) + " po");
        float bw = tr.measureWidth(snowTxt, FontId::InterstateBlackCn, 22) + 18.0f;
        float bx = c.labelLeft ? (c.sx - 14.0f - bw) : (c.sx + 14.0f);
        r.drawRoundedRect(bx, c.sy + 4.0f, bw, 26.0f, 6.0f,
                          Color::rgba8(8, 24, 52, 215), Color::rgba8(14, 38, 72, 215),
                          1.2f, Color::hex(0xb2ebf2, 0.8f));
        TextStyle vs;
        vs.font = FontId::InterstateBlackCn;
        vs.size = 22;
        vs.color = Color::hex(0xb2ebf2);
        vs.shadow = false;
        tr.drawText(r, snowTxt, bx + 9.0f, c.sy + 6.0f, vs);
    }
}

void RadarEngine::drawQuebecBoundary(GLRenderer& r, const TileBounds& b, float alpha) {
    for (const auto& ring : quebecRings_) {
        std::vector<Vec2> pts;
        pts.reserve(ring.lonLat.size());
        bool anyOnScreen = false;
        for (const auto& [lon, lat] : ring.lonLat) {
            Vec2 p = latLonToScreen(lat, lon, b);
            if (p.x >= -100 && p.x <= GLRenderer::LOGICAL_W + 100 &&
                p.y >= -100 && p.y <= GLRenderer::LOGICAL_H + 100) {
                anyOnScreen = true;
            }
            pts.push_back(p);
        }
        if (!anyOnScreen || pts.size() < 2) continue;
        // Cyan glow pass + crisp white border
        r.drawPolyline(pts, 5.5f, Color::rgba(0.0f, 0.90f, 1.0f, 0.30f * alpha), true);
        r.drawPolyline(pts, 2.2f, Color::rgba(1.0f, 1.0f, 1.0f, 0.85f * alpha), true);
    }
}

void RadarEngine::drawAlertPolygons(GLRenderer& r, const TileBounds& b, float timeSec) {
    float pulse = 0.65f + 0.35f * std::sin(timeSec * 3.0f);
    for (const auto& a : activeAlerts_) {
        Color fill = alertThemeColor(a, 0.36f * pulse);
        Color stroke = alertThemeColor(a, 0.95f);
        Color glow = alertThemeColor(a, 0.30f * pulse);
        for (const auto& ring : a.polygons) {
            std::vector<Vec2> pts;
            pts.reserve(ring.lonLat.size());
            float cx = 0.0f, cy = 0.0f;
            for (const auto& [lon, lat] : ring.lonLat) {
                Vec2 sp = latLonToScreen(lat, lon, b);
                cx += sp.x; cy += sp.y;
                pts.push_back(sp);
            }
            if (pts.size() >= 3) {
                cx /= static_cast<float>(pts.size());
                cy /= static_cast<float>(pts.size());
                // Outer broadcast halo + pulsing radar wave ring from alert epicenter
                r.drawPolyline(pts, 8.5f, glow, true);
                r.drawFilledPolygon(pts, fill);
                r.drawPolyline(pts, 3.2f, stroke, true);
                float wave = std::fmod(timeSec * 0.55f, 1.0f);
                float ringRad = 22.0f + wave * 120.0f;
                r.drawCircle(cx, cy, ringRad, Color::rgba(0,0,0,0), 2.5f, stroke.withAlpha((1.0f - wave) * 0.65f));
            }
        }
    }
}

void RadarEngine::drawCityPins(GLRenderer& r, TextRenderer& tr, float timeSec) {
    float beacon = 0.5f + 0.5f * std::sin(timeSec * 2.85f);
    for (const auto& c : placedCities_) {
        // Pulsing beacon halo + dot
        r.drawCircle(c.sx, c.sy, 5.0f + beacon * 6.0f, Color::rgba(0.0f, 0.90f, 1.0f, 0.35f * (1.0f - beacon)));
        r.drawCircle(c.sx, c.sy, 5.0f, Color::rgba(1.0f, 1.0f, 1.0f, 1.0f), 1.5f, Color::hex(0x030a16));

        TextStyle st;
        st.font = FontId::InterstateBold;
        st.size = 26;
        st.color = Color::rgba(1, 1, 1, 1);
        st.stroke = true;
        st.strokeWidth = 2.0f;
        st.align = c.labelLeft ? TextAlign::Right : TextAlign::Left;
        float tx = c.labelLeft ? (c.sx - 12.0f) : (c.sx + 12.0f);
        tr.drawText(r, c.name, tx, c.sy - 14.0f, st);
    }
}

void RadarEngine::getLoopProgress(int& outIdx, int& outTotal, int64_t& outFrameEpochSec) const {
    outIdx = lastLoopIdx_;
    outTotal = lastLoopTotal_;
    outFrameEpochSec = lastLoopEpochSec_;
}

void RadarEngine::render(GLRenderer& r, TextRenderer& tr, AssetManager& /*assets*/, float dtSec, float totalTimeSec) {
    if (!active_) return;
    processPendingUploads();
    dtSec = std::clamp(dtSec, 0.0f, 0.1f);
    slideElapsedSec_ += dtSec;
    lastLoopIdx_ = 0;
    lastLoopTotal_ = 0;
    lastLoopEpochSec_ = 0;

    // 1. Basemap
    GLuint baseTex = basemapTextures_[activeRegion_.key];
    if (baseTex) {
        r.drawTexture(baseTex, 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H);
    } else {
        r.drawGradientRect(0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H,
                           Color::hex(0x071426), Color::hex(0x0a1c36),
                           Color::hex(0x040d1a), Color::hex(0x08172b));
    }

    // 2. Active layer overlays
    if (activeLayer_ == RadarLayerType::Radar || activeLayer_ == RadarLayerType::Satellite) {
        std::string lkey = activeRegion_.key + (activeLayer_ == RadarLayerType::Radar ? "_radar" : "_sat");
        auto it = layerFrames_.find(lkey);
        if (it != layerFrames_.end()) {
            std::vector<std::pair<GLuint, int64_t>> ready;
            for (size_t fi = 0; fi < it->second.textures.size(); ++fi) {
                if (it->second.textures[fi]) {
                    int64_t ts = (fi < it->second.timestamps.size()) ? it->second.timestamps[fi] : 0;
                    ready.emplace_back(it->second.textures[fi], ts);
                }
            }
            if (!ready.empty()) {
                float frameDur = (activeLayer_ == RadarLayerType::Radar) ? 0.28f : 0.30f;
                int n = static_cast<int>(ready.size());
                bool smooth = cfg_.appearance.smoothRadar && n >= 2;
                float shX = activeRegion_.isRegional ? 4.0f : 6.0f;
                float shY = activeRegion_.isRegional ? 3.0f : 4.0f;
                lastLoopTotal_ = n;

                if (!smooth || n == 1) {
                    // Add brief dwell on newest radar frame so viewers clearly see current storm position
                    float totalDur = n * frameDur + frameDur * 1.8f;
                    float ct = std::fmod(slideElapsedSec_, totalDur);
                    int idx = std::min(n - 1, static_cast<int>(ct / frameDur));
                    lastLoopIdx_ = idx;
                    lastLoopEpochSec_ = ready[idx].second;
                    if (activeLayer_ == RadarLayerType::Radar) {
                        r.drawTexture(ready[idx].first, shX, shY, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H,
                                      Color::rgba(0, 0, 0, 0.18f));
                    }
                    r.drawTexture(ready[idx].first, 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H);
                } else {
                    float transPhase = (n - 1) * frameDur;
                    float dwell = frameDur * 2.5f;
                    float wrapDur = frameDur;
                    float cycle = transPhase + dwell + wrapDur;
                    float ct = std::fmod(slideElapsedSec_, cycle);
                    int idxA = 0, idxB = 0;
                    float alpha = 0.0f;
                    if (ct < transPhase) {
                        float f = ct / frameDur;
                        idxA = std::min(n - 1, static_cast<int>(f));
                        idxB = std::min(n - 1, idxA + 1);
                        alpha = f - idxA;
                    } else if (ct < transPhase + dwell) {
                        idxA = idxB = n - 1;
                        alpha = 0.0f;
                    } else {
                        idxA = n - 1;
                        idxB = 0;
                        alpha = (ct - transPhase - dwell) / wrapDur;
                    }
                    lastLoopIdx_ = (alpha >= 0.5f) ? idxB : idxA;
                    lastLoopEpochSec_ = ready[lastLoopIdx_].second;
                    float s = alpha * alpha * (3.0f - 2.0f * alpha);
                    float aA = std::pow(std::cos(s * static_cast<float>(kPi) * 0.5f), 0.7f);
                    float aB = std::pow(std::sin(s * static_cast<float>(kPi) * 0.5f), 0.7f);

                    if (activeLayer_ == RadarLayerType::Radar) {
                        r.drawTexture(ready[idxA].first, shX, shY, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(0,0,0,0.18f * aA));
                        r.drawTexture(ready[idxB].first, shX, shY, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(0,0,0,0.18f * aB));
                    }
                    r.drawTexture(ready[idxA].first, 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(1,1,1,aA));
                    r.drawTexture(ready[idxB].first, 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(1,1,1,aB));
                }
            }
        }
        r.drawVignette(0.32f);
        if (cfg_.appearance.is2027() && activeLayer_ == RadarLayerType::Radar) {
            float scx = placedCities_.empty() ? 810.0f : placedCities_[0].sx;
            float scy = placedCities_.empty() ? 540.0f : placedCities_[0].sy;
            r.drawRadarSweep(scx, scy, 920.0f, totalTimeSec, 1.0f, false);
        }
        drawCityPins(r, tr, totalTimeSec);
    } else if (activeLayer_ == RadarLayerType::Wind) {
        r.drawVignette(0.28f);
        updateAndDrawWind(r, tr, dtSec, slideElapsedSec_);
    } else if (activeLayer_ == RadarLayerType::Snow) {
        std::string lkey = activeRegion_.key + "_snow";
        auto it = layerFrames_.find(lkey);
        if (it != layerFrames_.end() && !it->second.textures.empty() && it->second.textures[0]) {
            float fade = std::clamp(slideElapsedSec_ / 1.5f, 0.0f, 1.0f) * 0.85f;
            r.drawTexture(it->second.textures[0], 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H,
                          Color::rgba(1, 1, 1, fade));
        }
        r.drawVignette(0.28f);
        updateAndDrawSnow(r, tr, dtSec, slideElapsedSec_);
    } else if (activeLayer_ == RadarLayerType::AlertMap) {
        drawQuebecBoundary(r, activeBounds_, 1.0f);
        drawAlertPolygons(r, activeBounds_, totalTimeSec);
        r.drawVignette(0.34f);
        if (cfg_.appearance.is2027()) {
            r.drawRadarSweep(810.0f, 540.0f, 920.0f, totalTimeSec, 0.75f, true);
        }
        // Atmospheric top dark gradient (0..240px)
        r.drawGradientRect(0, 0, GLRenderer::LOGICAL_W, 240.0f,
                           Color::rgba8(3, 10, 22, 230), Color::rgba8(3, 10, 22, 230),
                           Color::rgba8(3, 10, 22, 0), Color::rgba8(3, 10, 22, 0));
        drawCityPins(r, tr, totalTimeSec);
    }
}

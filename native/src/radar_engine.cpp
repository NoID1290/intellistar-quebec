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

// Fast RGBA blit helper (src onto dst at integer dx, dy with scaling)
void blitScaledRGBA(DecodedImage& dst, const DecodedImage& src, int dx, int dy, int dw, int dh) {
    if (!dst.valid() || !src.valid() || dw <= 0 || dh <= 0) return;
    int x0 = std::max(0, dx);
    int y0 = std::max(0, dy);
    int x1 = std::min(dst.width, dx + dw);
    int y1 = std::min(dst.height, dy + dh);
    for (int y = y0; y < y1; ++y) {
        int sy = std::clamp(((y - dy) * src.height) / dh, 0, src.height - 1);
        const uint8_t* srow = src.rgba.data() + static_cast<size_t>(sy) * src.width * 4;
        uint8_t* drow = dst.rgba.data() + static_cast<size_t>(y) * dst.width * 4;
        for (int x = x0; x < x1; ++x) {
            int sx = std::clamp(((x - dx) * src.width) / dw, 0, src.width - 1);
            const uint8_t* sp = srow + sx * 4;
            uint8_t* dp = drow + x * 4;
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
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
        for (auto& t : bgThreads_) {
            if (t.joinable()) t.join();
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
    std::lock_guard<std::mutex> lk(threadMu_);
    // Detach is unsafe on exit; track joinable threads (cap active threads)
    if (bgThreads_.size() > 24) {
        // Keep bounded
    }
    bgThreads_.emplace_back(std::move(fn));
}

void RadarEngine::pruneFinishedThreads() {
    // Threads are joined on shutdown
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

    for (const auto& pin : region.cities) {
        if (static_cast<int>(placed.size()) >= maxCities) break;
        Vec2 p = latLonToScreen(pin.lat, pin.lon, b);
        if (p.y < 235.0f || p.y > 835.0f || p.x < 35.0f || p.x > 1560.0f) continue;

        float labelW = std::ceil(pin.name.size() * 14.5f) + 28.0f;
        float padX = 14.0f, padY = 12.0f;

        Box rightBox{p.x - padX, p.y - 16.0f - padY, p.x + labelW + padX, p.y + 16.0f + padY};
        Box leftBox{p.x - labelW - padX, p.y - 16.0f - padY, p.x + padX, p.y + 16.0f + padY};

        bool useLeft = false;
        bool ok = false;
        if (rightBox.x2 <= 1585.0f && !overlaps(rightBox)) {
            occupied.push_back(rightBox);
            useLeft = false;
            ok = true;
        } else if (leftBox.x1 >= 30.0f && !overlaps(leftBox)) {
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
            pc.windSpeedKmh = spd;
            pc.windDirDeg = deg;
            pc.windGustsKmh = gst;
        } else {
            auto snap = weather_.snapshot();
            int baseSpd = std::max(8, snap.current.windSpeed);
            double baseDeg = snap.current.windDeg > 0 ? snap.current.windDeg : 245.0;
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

    spawnBg([this, key, b]() {
        if (!alive_) return;
        DecodedImage canvas;
        canvas.width = GLRenderer::LOGICAL_W;
        canvas.height = GLRenderer::LOGICAL_H;
        canvas.rgba.resize(static_cast<size_t>(canvas.width) * canvas.height * 4);
        // Dark sapphire fallback background (#0b1626)
        for (int i = 0; i < canvas.width * canvas.height; ++i) {
            canvas.rgba[i * 4 + 0] = 11;
            canvas.rgba[i * 4 + 1] = 22;
            canvas.rgba[i * 4 + 2] = 38;
            canvas.rgba[i * 4 + 3] = 255;
        }

        int maxTile = (1 << b.baseZoom) - 1;
        int txMin = static_cast<int>(std::floor(b.leftPixel / 256.0));
        int tyMin = static_cast<int>(std::floor(b.topPixel / 256.0));
        int txMax = static_cast<int>(std::floor((b.leftPixel + GLRenderer::LOGICAL_W / b.scale) / 256.0));
        int tyMax = static_cast<int>(std::floor((b.topPixel + GLRenderer::LOGICAL_H / b.scale) / 256.0));

        int tileScreenSize = static_cast<int>(std::ceil(256.0 * b.scale)) + 1;
        for (int ty = std::max(0, tyMin); ty <= std::min(maxTile, tyMax) && alive_; ++ty) {
            for (int tx = txMin; tx <= txMax && alive_; ++tx) {
                int wtx = ((tx % (maxTile + 1)) + (maxTile + 1)) % (maxTile + 1);
                char url[256];
                std::snprintf(url, sizeof(url),
                    "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/%d/%d/%d",
                    b.baseZoom, ty, wtx);
                HttpResponse resp = HttpClient::get(url, 5000);
                if (resp.ok() && !resp.body.empty()) {
                    DecodedImage tile = AssetManager::decodeAutoMemory(resp.body.data(), resp.body.size());
                    if (tile.valid()) {
                        int dx = static_cast<int>(std::floor((tx * 256.0 - b.leftPixel) * b.scale));
                        int dy = static_cast<int>(std::floor((ty * 256.0 - b.topPixel) * b.scale));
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
    lf.fetchedAtMs = now;

    // Half-res WMS (810x540) upscaled smoothly by OpenGL bilinear filter = 4x faster download & zero lag!
    const int reqW = (layer == RadarLayerType::Radar) ? 1080 : 810;
    const int reqH = (layer == RadarLayerType::Radar) ? 720 : 540;

    spawnBg([this, lkey, layer, b, region, numFrames, reqW, reqH]() {
        if (!alive_) return;
        int64_t nowSec = nowEpochMs() / 1000;
        for (int i = 0; i < numFrames && alive_; ++i) {
            char url[1024];
            if (layer == RadarLayerType::Radar) {
                int64_t latest = ((nowSec - 420) / 360) * 360;
                int64_t ts = latest - (numFrames - 1 - i) * 360;
                std::string iso = formatIsoUtc(ts);
                std::snprintf(url, sizeof(url),
                    "https://geo.weather.gc.ca/geomet?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap"
                    "&BBOX=%.2f,%.2f,%.2f,%.2f&CRS=EPSG:3857&WIDTH=%d&HEIGHT=%d"
                    "&LAYERS=RADAR_1KM_RRAI&STYLES=Radar-Rain_14colors&FORMAT=image/png&TRANSPARENT=TRUE&TIME=%s",
                    b.minX, b.minY, b.maxX, b.maxY, reqW, reqH, iso.c_str());
            } else if (layer == RadarLayerType::Satellite) {
                int64_t latestHr = (nowSec / 3600) * 3600;
                int64_t ts = latestHr - (numFrames - 1 - i) * 3600;
                int64_t refTs = ((std::min(ts - 3600, nowSec - 10800)) / 21600) * 21600;
                const char* wmsLayer = (region.zoom <= 6.2) ? "RDPS_10km_TotalCloudCover" : "HRDPS.CONTINENTAL_NT";
                std::snprintf(url, sizeof(url),
                    "https://geo.weather.gc.ca/geomet?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap"
                    "&BBOX=%.2f,%.2f,%.2f,%.2f&CRS=EPSG:3857&WIDTH=%d&HEIGHT=%d"
                    "&LAYERS=%s&STYLES=CLOUD&FORMAT=image/png&TRANSPARENT=TRUE&INTERPOLATION=TRUE&TIME=%s&DIM_REFERENCE_TIME=%s",
                    b.minX, b.minY, b.maxX, b.maxY, reqW, reqH, wmsLayer,
                    formatIsoUtc(ts).c_str(), formatIsoUtc(refTs).c_str());
            } else {
                int64_t latest = ((nowSec - 420) / 360) * 360;
                std::snprintf(url, sizeof(url),
                    "https://geo.weather.gc.ca/geomet?SERVICE=WMS&VERSION=1.3.0&REQUEST=GetMap"
                    "&BBOX=%.2f,%.2f,%.2f,%.2f&CRS=EPSG:3857&WIDTH=%d&HEIGHT=%d"
                    "&LAYERS=RADAR_1KM_RSNO&STYLES=Radar-Snow_14colors&FORMAT=image/png&TRANSPARENT=TRUE&TIME=%s",
                    b.minX, b.minY, b.maxX, b.maxY, reqW, reqH, formatIsoUtc(latest).c_str());
            }

            HttpResponse resp = HttpClient::get(url, 6000);
            if (resp.ok() && !resp.body.empty()) {
                DecodedImage img = AssetManager::decodePngMemory(resp.body.data(), resp.body.size());
                if (img.valid()) {
                    if (layer == RadarLayerType::Satellite) processCloudImage(img);
                    std::lock_guard<std::mutex> lk(uploadMu_);
                    pendingUploads_.push_back({"", std::move(img), i, lkey});
                }
            }
        }
    });
}

void RadarEngine::enqueueWindSnowDataFetch(const std::string& regionKey, std::vector<PlacedCity> cities, RadarLayerType layer) {
    if (cities.empty()) return;
    {
        std::lock_guard<std::mutex> lk(envMu_);
        if (layer == RadarLayerType::Snow && snowCityCache_.count(regionKey)) return;
        if (layer == RadarLayerType::Wind && windCityCache_.count(regionKey)) return;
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

        json::Value doc = HttpClient::getJson(url, 3500);
        auto parseOne = [&](size_t idx, const json::Value& item) {
            if (idx >= cities.size() || !item.isObject()) return;
            const auto& cur = item.get("current");
            if (layer == RadarLayerType::Snow) {
                double depthM = cur.get("snow_depth").asNumber(0.0);
                double dailySum = item.get("daily").get("snowfall_sum").at(0).asNumber(0.0);
                cities[idx].snowCm = std::max(static_cast<int>(std::llround(depthM * 100.0)),
                                              static_cast<int>(std::llround(dailySum)));
            } else {
                if (cur.has("wind_speed_10m")) {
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
        else windCityCache_[regionKey] = std::move(cities);
    });
}

void RadarEngine::processPendingUploads() {
    std::deque<PendingUpload> batch;
    {
        std::lock_guard<std::mutex> lk(uploadMu_);
        batch.swap(pendingUploads_);
    }
    for (auto& u : batch) {
        if (!u.img.valid()) continue;
        GLuint tex = GLRenderer::createTextureRGBA(u.img.width, u.img.height, u.img.rgba.data(), true, true);
        if (u.frameIdx < 0) {
            if (basemapTextures_[u.cacheKey]) GLRenderer::destroyTexture(basemapTextures_[u.cacheKey]);
            basemapTextures_[u.cacheKey] = tex;
            basemapFetching_[u.cacheKey] = false;
        } else {
            auto& lf = layerFrames_[u.layerKey];
            if (u.frameIdx >= static_cast<int>(lf.textures.size())) lf.textures.resize(u.frameIdx + 1, 0);
            if (lf.textures[u.frameIdx]) GLRenderer::destroyTexture(lf.textures[u.frameIdx]);
            lf.textures[u.frameIdx] = tex;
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

void RadarEngine::deactivate() {
    active_ = false;
}

void RadarEngine::initWindParticles() {
    windParticles_.resize(320);
    for (auto& p : windParticles_) {
        p.x = static_cast<float>(std::rand() % GLRenderer::LOGICAL_W);
        p.y = 220.0f + static_cast<float>(std::rand() % 640);
        p.maxLife = 45 + (std::rand() % 45);
        p.age = std::rand() % p.maxLife;
        p.speedMult = 0.75f + (std::rand() % 50) / 100.0f;
        p.trail.clear();
    }
}

void RadarEngine::initSnowFlakes() {
    snowFlakes_.resize(65);
    for (auto& f : snowFlakes_) {
        f.x = static_cast<float>(std::rand() % GLRenderer::LOGICAL_W);
        f.y = static_cast<float>(std::rand() % GLRenderer::LOGICAL_H);
        f.size = 1.6f + (std::rand() % 28) * 0.1f;
        f.speedY = 1.0f + (std::rand() % 22) * 0.1f;
        f.phase = (std::rand() % 628) * 0.01f;
        f.alpha = 0.45f + (std::rand() % 45) * 0.01f;
    }
}

void RadarEngine::updateAndDrawWind(GLRenderer& r, TextRenderer& tr, float dtSec, float slideElapsed) {
    // Sync fetched Open-Meteo wind data if available
    {
        std::lock_guard<std::mutex> lk(envMu_);
        auto it = windCityCache_.find(activeRegion_.key);
        if (it != windCityCache_.end() && it->second.size() == placedCities_.size()) {
            for (size_t i = 0; i < placedCities_.size(); ++i) {
                placedCities_[i].windSpeedKmh = it->second[i].windSpeedKmh;
                placedCities_[i].windDirDeg = it->second[i].windDirDeg;
                placedCities_[i].windGustsKmh = it->second[i].windGustsKmh;
            }
        }
    }

    // 1. Velocity Glow Field (2.0s cubic ease-out bloom)
    float t = std::clamp(slideElapsed / 2.0f, 0.0f, 1.0f);
    float ease = 1.0f - std::pow(1.0f - t, 3.0f);
    for (const auto& c : placedCities_) {
        float rad = (180.0f + std::min(c.windSpeedKmh * 4.0f, 220.0f)) * ease;
        Color col = windSpeedColor(c.windSpeedKmh, 0.28f * ease);
        r.drawRadialGlow(c.sx, c.sy, rad, rad, col, col.withAlpha(0.0f));
    }

    // 2. 320 IDW Wind Streamlines
    const float frameStep = dtSec * 60.0f;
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
        float stepPx = std::clamp(spd * 0.24f, 2.5f, 12.5f) * p.speedMult * frameStep;
        if (spd > 0.01f) {
            p.x += (vx / spd) * stepPx;
            p.y += (vy / spd) * stepPx;
        }
        p.trail.push_back({p.x, p.y});
        if (p.trail.size() > 6) p.trail.erase(p.trail.begin());

        p.age++;
        if (p.age >= p.maxLife || p.x < -20 || p.x > GLRenderer::LOGICAL_W + 20 || p.y < 180 || p.y > 960) {
            p.x = static_cast<float>(std::rand() % GLRenderer::LOGICAL_W);
            p.y = 220.0f + static_cast<float>(std::rand() % 660);
            p.age = 0;
            p.trail.clear();
            continue;
        }

        float lifeAlpha = std::sin((static_cast<float>(p.age) / p.maxLife) * static_cast<float>(kPi));
        Color col = windSpeedColor(static_cast<int>(spd), lifeAlpha * 0.85f);
        if (p.trail.size() >= 2) {
            r.drawPolyline(p.trail, 2.4f, col, false);
            r.drawCircle(p.x, p.y, 2.3f, Color::rgba(1, 1, 1, lifeAlpha * 0.95f));
        }
    }

    // 3. City Wind Badges (rotated vector arrow + speed + gust pill)
    bool metric = cfg_.appearance.isMetric();
    for (const auto& c : placedCities_) {
        r.drawCircle(c.sx, c.sy, 6.0f, Color::hex(0x00e5ff, 0.95f), 2.0f, Color::rgba(1, 1, 1, 0.9f));

        // City name
        TextStyle nameSt;
        nameSt.font = FontId::InterstateBold;
        nameSt.size = 25;
        nameSt.color = Color::rgba(1, 1, 1, 1);
        nameSt.stroke = true;
        nameSt.strokeWidth = 2.0f;
        nameSt.align = c.labelLeft ? TextAlign::Right : TextAlign::Left;
        float tx = c.labelLeft ? (c.sx - 14.0f) : (c.sx + 14.0f);
        tr.drawText(r, c.name, tx, c.sy - 24.0f, nameSt);

        // Wind badge pill below name
        int dispSpd = metric ? c.windSpeedKmh : static_cast<int>(std::llround(c.windSpeedKmh * 0.621371));
        std::string spdTxt = std::to_string(dispSpd) + (metric ? " km/h" : " mph");
        float badgeW = tr.measureWidth(spdTxt, FontId::InterstateBlackCn, 20) + 34.0f;
        float bx = c.labelLeft ? (c.sx - 14.0f - badgeW) : (c.sx + 14.0f);
        float by = c.sy + 4.0f;
        r.drawRoundedRect(bx, by, badgeW, 26.0f, 6.0f,
                          Color::rgba8(6, 18, 40, 215), Color::rgba8(10, 28, 58, 215),
                          1.2f, windSpeedColor(c.windSpeedKmh, 0.75f));

        // Vector flow arrow inside badge
        float ax = bx + 13.0f, ay = by + 13.0f;
        float flowAng = static_cast<float>((c.windDirDeg + 180.0) * kPi / 180.0);
        float dx = std::sin(flowAng) * 7.0f;
        float dy = -std::cos(flowAng) * 7.0f;
        r.drawLine(ax - dx, ay - dy, ax + dx, ay + dy, 2.2f, Color::hex(0x00e5ff));
        r.drawCircle(ax + dx, ay + dy, 2.5f, Color::hex(0x00e5ff));

        TextStyle valSt;
        valSt.font = FontId::InterstateBlackCn;
        valSt.size = 20;
        valSt.color = Color::hex(0xe0f2fe);
        valSt.shadow = false;
        tr.drawText(r, spdTxt, bx + 26.0f, by + 3.0f, valSt);

        if (c.windGustsKmh > c.windSpeedKmh && c.windGustsKmh >= 25) {
            int dispG = metric ? c.windGustsKmh : static_cast<int>(std::llround(c.windGustsKmh * 0.621371));
            std::string gTxt = "RAF " + std::to_string(dispG);
            float gw = tr.measureWidth(gTxt, FontId::InterstateBold, 15) + 12.0f;
            r.drawRoundedRect(bx + badgeW + 5.0f, by + 2.0f, gw, 22.0f, 5.0f,
                              Color::rgba8(153, 27, 27, 220), Color::rgba8(127, 29, 29, 220),
                              1.0f, Color::hex(0xfca5a5, 0.8f));
            TextStyle gs;
            gs.font = FontId::InterstateBold;
            gs.size = 15;
            gs.color = Color::hex(0xfecaca);
            gs.shadow = false;
            tr.drawText(r, gTxt, bx + badgeW + 11.0f, by + 5.0f, gs);
        }
    }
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

    // 2. 65 Drifting Snowflakes
    float step = dtSec * 60.0f;
    for (auto& f : snowFlakes_) {
        f.y += f.speedY * step;
        f.x += std::sin(slideElapsed * 1.4f + f.phase) * 0.65f * step;
        if (f.y > GLRenderer::LOGICAL_H) { f.y = 0.0f; f.x = static_cast<float>(std::rand() % GLRenderer::LOGICAL_W); }
        if (f.x < 0) f.x += GLRenderer::LOGICAL_W;
        if (f.x > GLRenderer::LOGICAL_W) f.x -= GLRenderer::LOGICAL_W;
        r.drawCircle(f.x, f.y, f.size, Color::rgba(0.92f, 0.98f, 1.0f, f.alpha));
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
        for (const auto& ring : a.polygons) {
            std::vector<Vec2> pts;
            pts.reserve(ring.lonLat.size());
            for (const auto& [lon, lat] : ring.lonLat) {
                pts.push_back(latLonToScreen(lat, lon, b));
            }
            if (pts.size() >= 3) {
                r.drawFilledPolygon(pts, fill);
                r.drawPolyline(pts, 3.5f, stroke, true);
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

void RadarEngine::render(GLRenderer& r, TextRenderer& tr, AssetManager& /*assets*/, float dtSec, float totalTimeSec) {
    if (!active_) return;
    processPendingUploads();
    slideElapsedSec_ += dtSec;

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
            std::vector<GLuint> ready;
            for (GLuint t : it->second.textures) if (t) ready.push_back(t);
            if (!ready.empty()) {
                float frameDur = (activeLayer_ == RadarLayerType::Radar) ? 0.24f : 0.26f;
                int n = static_cast<int>(ready.size());
                bool smooth = cfg_.appearance.smoothRadar && n >= 2;
                float shX = activeRegion_.isRegional ? 6.0f : 12.0f;
                float shY = activeRegion_.isRegional ? 4.0f : 8.0f;

                if (!smooth || n == 1) {
                    int idx = static_cast<int>(slideElapsedSec_ / frameDur) % n;
                    if (activeLayer_ == RadarLayerType::Radar) {
                        r.drawTexture(ready[idx], shX, shY, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H,
                                      Color::rgba(0, 0, 0, 0.85f));
                    }
                    r.drawTexture(ready[idx], 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H);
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
                    float s = alpha * alpha * (3.0f - 2.0f * alpha);
                    float aA = std::pow(std::cos(s * static_cast<float>(kPi) * 0.5f), 0.7f);
                    float aB = std::pow(std::sin(s * static_cast<float>(kPi) * 0.5f), 0.7f);

                    if (activeLayer_ == RadarLayerType::Radar) {
                        r.drawTexture(ready[idxA], shX, shY, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(0,0,0,0.85f * aA));
                        r.drawTexture(ready[idxB], shX, shY, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(0,0,0,0.85f * aB));
                    }
                    r.drawTexture(ready[idxA], 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(1,1,1,aA));
                    r.drawTexture(ready[idxB], 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H, Color::rgba(1,1,1,aB));
                }
            }
        }
        drawCityPins(r, tr, totalTimeSec);
    } else if (activeLayer_ == RadarLayerType::Wind) {
        updateAndDrawWind(r, tr, dtSec, slideElapsedSec_);
    } else if (activeLayer_ == RadarLayerType::Snow) {
        std::string lkey = activeRegion_.key + "_snow";
        auto it = layerFrames_.find(lkey);
        if (it != layerFrames_.end() && !it->second.textures.empty() && it->second.textures[0]) {
            float fade = std::clamp(slideElapsedSec_ / 1.5f, 0.0f, 1.0f) * 0.85f;
            r.drawTexture(it->second.textures[0], 0, 0, GLRenderer::LOGICAL_W, GLRenderer::LOGICAL_H,
                          Color::rgba(1, 1, 1, fade));
        }
        updateAndDrawSnow(r, tr, dtSec, slideElapsedSec_);
    } else if (activeLayer_ == RadarLayerType::AlertMap) {
        drawQuebecBoundary(r, activeBounds_, 1.0f);
        drawAlertPolygons(r, activeBounds_, totalTimeSec);
        // Atmospheric top dark gradient (0..240px)
        r.drawGradientRect(0, 0, GLRenderer::LOGICAL_W, 240.0f,
                           Color::rgba8(3, 10, 22, 230), Color::rgba8(3, 10, 22, 230),
                           Color::rgba8(3, 10, 22, 0), Color::rgba8(3, 10, 22, 0));
        drawCityPins(r, tr, totalTimeSec);
    }
}

#include "config.hpp"
#include "http_client.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

namespace {

void parseGeocode(const std::string& val, double& lat, double& lon) {
    auto comma = val.find(',');
    if (comma == std::string::npos) return;
    lat = std::strtod(val.substr(0, comma).c_str(), nullptr);
    lon = std::strtod(val.substr(comma + 1).c_str(), nullptr);
}

CityCoord parseCityCoord(const json::Value& v) {
    CityCoord c;
    c.displayName = v.get("displayname").asString(v.get("name").asString(""));
    c.extraName = v.get("extraname").asString(
        v.get("region").asString(v.get("province").asString("")));
    c.type = v.get("type").asString("geocode");
    c.val = v.get("val").asString("");
    if (v.has("lat") && v.has("lon")) {
        c.lat = v.get("lat").asNumber(45.503);
        c.lon = v.get("lon").asNumber(-73.573);
    } else if (!c.val.empty()) {
        parseGeocode(c.val, c.lat, c.lon);
    }
    return c;
}

std::vector<CityCoord> parseCityList(const json::Value& arr) {
    std::vector<CityCoord> out;
    if (!arr.isArray()) return out;
    for (const auto& item : arr.arr) {
        if (!item.isObject()) continue;
        CityCoord c = parseCityCoord(item);
        if (!c.displayName.empty()) out.push_back(std::move(c));
    }
    return out;
}

std::vector<RadarCityPin> parseRadarPins(const json::Value& arr) {
    std::vector<RadarCityPin> out;
    if (!arr.isArray()) return out;
    for (const auto& item : arr.arr) {
        if (!item.isObject()) continue;
        RadarCityPin p;
        p.name = item.get("name").asString(item.get("displayname").asString(""));
        p.lat = item.get("lat").asNumber(0.0);
        p.lon = item.get("lon").asNumber(0.0);
        if (p.lat == 0.0 && p.lon == 0.0 && item.has("val")) {
            parseGeocode(item.get("val").asString(), p.lat, p.lon);
        }
        if (!p.name.empty()) out.push_back(std::move(p));
    }
    return out;
}

} // namespace

void AppConfig::applyJson(const json::Value& root) {
    if (!root.isObject()) return;

    // Top-level flat overrides
    if (root.has("fetchIntervalMinutes")) fetchIntervalMinutes = std::max(1, root.get("fetchIntervalMinutes").asInt(5));
    if (root.has("smoothRadar")) appearance.smoothRadar = root.get("smoothRadar").asBool(false);
    if (root.has("vocalLanguage")) {
        appearance.vocalLanguage = root.get("vocalLanguage").asString("fr");
        audio.vocalLanguage = appearance.vocalLanguage;
    }
    if (root.has("vocallocal")) audio.vocallocal = root.get("vocallocal").asBool(true);
    if (root.has("units")) appearance.units = root.get("units").asString("metric");
    if (root.has("graphicsPackage")) appearance.graphicsPackage = root.get("graphicsPackage").asInt(appearance.graphicsPackage);
    if (root.has("iconSet")) appearance.iconSet = root.get("iconSet").asString("2026");
    if (root.has("ldlType")) appearance.ldlType = root.get("ldlType").asString("observations");
    if (root.has("circulationVisible")) appearance.circulationVisible = root.get("circulationVisible").asBool(true);
    if (root.has("circulationFeedUrl")) {
        std::string url = root.get("circulationFeedUrl").asString();
        if (!url.empty()) appearance.circulationFeedUrl = url;
    }

    // appearanceSettings
    if (root.has("appearanceSettings") && root.get("appearanceSettings").isObject()) {
        const auto& a = root.get("appearanceSettings");
        if (a.has("marqueeAd") && a.get("marqueeAd").isArray()) {
            appearance.marqueeAd.clear();
            for (const auto& s : a.get("marqueeAd").arr) {
                if (s.isString() && !s.str.empty()) appearance.marqueeAd.push_back(s.str);
            }
        }
        if (a.has("localWeatherID")) appearance.localWeatherID = a.get("localWeatherID").asString("XXXXX");
        if (a.has("iconSet")) appearance.iconSet = a.get("iconSet").asString("2026");
        if (a.has("ldlType")) appearance.ldlType = a.get("ldlType").asString("observations");
        if (a.has("ldlVisible")) appearance.ldlVisible = a.get("ldlVisible").asBool(true);
        if (a.has("circulationVisible")) appearance.circulationVisible = a.get("circulationVisible").asBool(true);
        if (a.has("circulationFeedUrl")) {
            std::string url = a.get("circulationFeedUrl").asString();
            if (!url.empty()) appearance.circulationFeedUrl = url;
        }
        if (a.has("smoothRadar")) appearance.smoothRadar = a.get("smoothRadar").asBool(false);
        if (a.has("startupTime")) appearance.startupTimeMs = a.get("startupTime").asInt(4000);
        if (a.has("graphicsPackage")) appearance.graphicsPackage = a.get("graphicsPackage").asInt(appearance.graphicsPackage);
        if (a.has("units")) appearance.units = a.get("units").asString("metric");
        if (a.has("vocalLanguage")) appearance.vocalLanguage = a.get("vocalLanguage").asString("fr");
        if (a.has("version")) appearance.version = a.get("version").asString("1.2");
    }

    // audioSettings
    if (root.has("audioSettings") && root.get("audioSettings").isObject()) {
        const auto& a = root.get("audioSettings");
        if (a.has("source")) audio.source = a.get("source").asString("local");
        if (a.has("enableMusic")) audio.enableMusic = a.get("enableMusic").asBool(true);
        if (a.has("shuffle")) audio.shuffle = a.get("shuffle").asBool(true);
        if (a.has("randomStart")) audio.randomStart = a.get("randomStart").asBool(true);
        if (a.has("narrations")) audio.narrations = a.get("narrations").asBool(true);
        if (a.has("vocallocal")) audio.vocallocal = a.get("vocallocal").asBool(true);
        if (a.has("vocalLanguage")) audio.vocalLanguage = a.get("vocalLanguage").asString(appearance.vocalLanguage);
        if (a.has("musicVolume")) audio.musicVolume = static_cast<float>(a.get("musicVolume").asNumber(0.8));
        if (a.has("vocalVolume")) audio.vocalVolume = static_cast<float>(a.get("vocalVolume").asNumber(1.0));
        if (a.has("musicDuckedVolume")) audio.musicDuckedVolume = static_cast<float>(a.get("musicDuckedVolume").asNumber(0.3));
        if (a.has("offset")) audio.offsetSec = static_cast<float>(a.get("offset").asNumber(0.0));
        if (a.has("order") && a.get("order").isArray()) {
            audio.order.clear();
            for (const auto& s : a.get("order").arr) {
                if (s.isString() && !s.str.empty()) audio.order.push_back(s.str);
            }
        }
    }

    // slideSettings
    if (root.has("slideSettings") && root.get("slideSettings").isObject()) {
        const auto& s = root.get("slideSettings");
        if (s.has("flavor")) slides.flavor = s.get("flavor").asString("120");
        if (s.has("bulletin")) slides.bulletin = s.get("bulletin").asBool(true);
        if (s.has("precip")) slides.precip = s.get("precip").asBool(true);
        if (s.has("auto")) slides.autoFlavor = s.get("auto").asBool(false);
        if (s.has("endAttribution")) slides.endAttribution = s.get("endAttribution").asBool(true);
        if (s.has("attributionDelay")) slides.attributionDelayMs = s.get("attributionDelay").asInt(6000);
        if (s.has("order") && s.get("order").isArray()) {
            slides.order.clear();
            for (const auto& item : s.get("order").arr) {
                if (!item.isObject()) continue;
                SlideOrderItem si;
                si.function = item.get("function").asString("");
                si.slides = std::max(1, item.get("slides").asInt(1));
                si.slideDelayMs = std::max(1000, item.get("slideDelay").asInt(8000));
                if (!si.function.empty()) slides.order.push_back(std::move(si));
            }
        }
    }

    // Locations may be at root or inside locationSettings
    const json::Value& loc = (root.has("locationSettings") && root.get("locationSettings").isObject())
        ? root.get("locationSettings")
        : root;

    auto readLoc = [&](const char* key) -> const json::Value& {
        if (loc.has(key)) return loc.get(key);
        return root.get(key);
    };

    if (readLoc("fetchIntervalMinutes").isNumber()) {
        fetchIntervalMinutes = std::max(1, readLoc("fetchIntervalMinutes").asInt(5));
    }
    if (readLoc("mainCity").isObject()) {
        mainCity = parseCityCoord(readLoc("mainCity"));
    }
    if (readLoc("eightCities").isObject() && readLoc("eightCities").get("cities").isArray()) {
        eightCities = parseCityList(readLoc("eightCities").get("cities"));
    } else if (readLoc("eightCities").isArray()) {
        eightCities = parseCityList(readLoc("eightCities"));
    }

    if (readLoc("mapCities").isObject()) {
        const auto& mc = readLoc("mapCities");
        if (mc.has("leftPos")) mapCities.leftPos = static_cast<float>(mc.get("leftPos").asNumber(-3650.0));
        if (mc.has("topPos")) mapCities.topPos = static_cast<float>(mc.get("topPos").asNumber(1640.0));
        if (mc.has("zoomScale")) mapCities.zoomScale = static_cast<float>(mc.get("zoomScale").asNumber(1.12));
        if (mc.has("citiesPerSlide")) mapCities.citiesPerSlide = std::clamp(mc.get("citiesPerSlide").asInt(9), 1, 10);
        if (mc.has("autoFind")) mapCities.autoFind = mc.get("autoFind").asBool(false);
        if (mc.get("map").isArray()) {
            mapCities.cities.clear();
            for (const auto& item : mc.get("map").arr) {
                if (!item.isObject()) continue;
                MapCityConfig c;
                c.name = item.get("name").asString("");
                c.lat = item.get("lat").asNumber(0.0);
                c.lon = item.get("lon").asNumber(0.0);
                c.left = static_cast<float>(item.get("left").asNumber(0.0));
                c.top = static_cast<float>(item.get("top").asNumber(0.0));
                if (!c.name.empty()) mapCities.cities.push_back(std::move(c));
            }
        }
    }

    if (readLoc("radarCities").isObject()) {
        const auto& rc = readLoc("radarCities");
        if (rc.get("local").isArray()) localRadarCities = parseRadarPins(rc.get("local"));
        if (rc.get("regional").isArray()) regionalRadarCities = parseRadarPins(rc.get("regional"));
    }

    if (readLoc("regionalForecasts").isArray()) regionalForecasts = parseCityList(readLoc("regionalForecasts"));
    if (readLoc("canadaCities").isArray()) canadaCities = parseCityList(readLoc("canadaCities"));
    if (readLoc("quebecCities").isArray()) quebecCities = parseCityList(readLoc("quebecCities"));
    if (readLoc("resortCities").isArray()) resortCities = parseCityList(readLoc("resortCities"));

    if (readLoc("localDopplers").isArray()) {
        localDopplers.clear();
        for (const auto& item : readLoc("localDopplers").arr) {
            if (!item.isObject()) continue;
            LocalDopplerRegion r;
            r.name = item.get("name").asString("Radar Local");
            r.lat = item.get("lat").asNumber(mainCity.lat);
            r.lon = item.get("lon").asNumber(mainCity.lon);
            r.zoom = item.get("zoom").asNumber(9.5);
            if (item.get("cities").isArray()) r.cities = parseRadarPins(item.get("cities"));
            localDopplers.push_back(std::move(r));
        }
    }
}

bool AppConfig::load() {
    // 1. Always load MYCONFIG.json first as local baseline
    std::string myCfgPath = appDir + "/myConfig.json";
    if (!std::filesystem::exists(myCfgPath)) myCfgPath = appDir + "/MYCONFIG.json";
    if (std::filesystem::exists(myCfgPath)) {
        json::Value localCfg = json::parseFile(myCfgPath);
        if (localCfg.isObject()) {
            applyJson(localCfg);
            std::fprintf(stderr, "[Config] Loaded local %s\n", myCfgPath.c_str());
        }
    }

    // 2. Apply active preset from presets/presets.json if present
    std::string presetPath = appDir + "/presets/presets.json";
    if (std::filesystem::exists(presetPath)) {
        json::Value pDoc = json::parseFile(presetPath);
        if (pDoc.isObject() && pDoc.get("applied").get("config").isObject()) {
            applyJson(pDoc.get("applied").get("config"));
            std::fprintf(stderr, "[Config] Applied local preset from %s\n", presetPath.c_str());
        }
    }

    // 3. Query live /api/config (authoritative when app.js is running)
    if (!apiBaseUrl.empty()) {
        long status = 0;
        json::Value liveCfg = HttpClient::getJson(apiBaseUrl + "/api/config", 2500, &status);
        if (status >= 200 && status < 300 && liveCfg.isObject()) {
            applyJson(liveCfg);
            std::fprintf(stderr, "[Config] Synced live config from %s/api/config\n", apiBaseUrl.c_str());
        }
    }

    // Ensure sane defaults if slide order is empty
    if (slides.order.empty()) {
        slides.order = {
            {"currentConditions", 1, 8000},
            {"localForecast", 4, 7500},
            {"localDoppler", 1, 9000},
            {"couvertureNuageuse", 1, 8500},
            {"carteVents", 1, 8500},
            {"neigeAuSol", 1, 8500},
            {"quebecCities", 4, 8000},
            {"quebecWeekAhead", 8, 8000},
            {"regionalForecast", 3, 8000},
            {"canadaForecast", 3, 8000},
            {"resortForecast", 2, 8000},
            {"radarDoppler", 1, 8000},
            {"daypartForecast", 1, 8000},
            {"mapCurrent", 1, 8000},
            {"mapForecast", 2, 7000},
            {"almanac", 1, 8000},
            {"airQuality", 1, 8000},
            {"outdoorActivity", 1, 8000}
        };
    }

    if (mainCity.displayName.empty()) {
        mainCity.displayName = "Montréal";
        mainCity.extraName = "Montréal";
        mainCity.lat = 45.503;
        mainCity.lon = -73.573;
    }

    return true;
}

std::string AppConfig::vocallocalBaseDir() const {
    std::string lang = !audio.vocalLanguage.empty() ? audio.vocalLanguage : appearance.vocalLanguage;
    if (lang.empty()) lang = appearance.isMetric() ? "fr" : "en";
    return webrootDir + ((lang == "fr") ? "/vocallocal_fr" : "/vocallocal");
}

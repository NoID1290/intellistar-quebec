#pragma once
// Full IntelliSTAR configuration model (100% compatible with /api/config, presets/presets.json, MYCONFIG.json)

#include "json.hpp"
#include <string>
#include <vector>

struct CityCoord {
    std::string displayName;
    std::string extraName; // region / province / subtitle
    double lat = 45.503;
    double lon = -73.573;
    std::string type = "geocode";
    std::string val;
};

struct MapCityConfig {
    std::string name;
    double lat = 0.0;
    double lon = 0.0;
    float left = 0.0f;
    float top = 0.0f;
};

struct RadarCityPin {
    std::string name;
    double lat = 0.0;
    double lon = 0.0;
};

struct LocalDopplerRegion {
    std::string name;
    double lat = 45.503;
    double lon = -73.573;
    double zoom = 9.5;
    std::vector<RadarCityPin> cities;
};

struct SlideOrderItem {
    std::string function;
    int slides = 1;
    int slideDelayMs = 8000;
};

struct AppearanceSettings {
    std::vector<std::string> marqueeAd = {
        "Visitez notre site web pour vos prévisions météo locales complètes.",
        "Téléchargez l'application météo pour recevoir les alertes en direct."
    };
    std::string localWeatherID = "XXXXX";
    std::string iconSet = "2026";
    std::string ldlType = "observations"; // "observations" | "both"
    bool ldlVisible = true;
    bool circulationVisible = true;
    std::string circulationFeedUrl =
        "https://www.quebec511.info/Diffusion/Rss/GenererRss.aspx?regn=13000&routes=10;13;15;19;20;25;40;112;117;125;134;136;138;335;520&lang=fr";
    bool smoothRadar = false;
    int startupTimeMs = 4000;
    int graphicsPackage = 2027; // 2007, 2008, 2009, 2010, 2026, 2027
    bool is2027() const { return graphicsPackage == 2027; }
    std::string units = "metric"; // "metric" | "imperial" | "auto"
    std::string vocalLanguage = "fr"; // "fr" | "en"
    std::string version = "1.2";

    bool isMetric() const { return units != "imperial"; }
};

struct SlideSettings {
    std::string flavor = "120";
    bool bulletin = true;
    bool precip = true;
    bool autoFlavor = false;
    bool endAttribution = true;
    int attributionDelayMs = 6000;
    std::vector<SlideOrderItem> order;
};

struct AudioSettings {
    std::string source = "local";
    bool enableMusic = true;
    bool shuffle = true;
    bool randomStart = true;
    bool narrations = true;
    bool vocallocal = true;
    std::string vocalLanguage = "fr";
    float musicVolume = 0.8f;
    float vocalVolume = 1.0f;
    float musicDuckedVolume = 0.3f;
    std::vector<std::string> order;
    float offsetSec = 0.0f;
};

struct MapCitiesConfig {
    float leftPos = -3650.0f;
    float topPos = 1640.0f;
    float zoomScale = 1.12f;
    int citiesPerSlide = 9;
    bool autoFind = false;
    std::vector<MapCityConfig> cities;
};

struct AppConfig {
    std::string apiBaseUrl = "http://127.0.0.1:7070";
    std::string appDir = "/home/deck/intellistar-cpp";
    std::string webrootDir = "/home/deck/intellistar-cpp/webroot";
    std::string dataDir = "/home/deck/intellistar-cpp/native/data";
    std::string twcApiKey = "e1f10a1e78da46f5b10a1e78da96f525";

    int fetchIntervalMinutes = 5;
    AppearanceSettings appearance;
    SlideSettings slides;
    AudioSettings audio;

    CityCoord mainCity;
    std::vector<CityCoord> eightCities;
    MapCitiesConfig mapCities;
    std::vector<RadarCityPin> localRadarCities;
    std::vector<RadarCityPin> regionalRadarCities;
    std::vector<CityCoord> regionalForecasts;
    std::vector<CityCoord> canadaCities;
    std::vector<CityCoord> quebecCities;
    std::vector<CityCoord> resortCities;
    std::vector<LocalDopplerRegion> localDopplers;

    // Load from /api/config first, fallback to local presets/presets.json + MYCONFIG.json
    bool load();
    void applyJson(const json::Value& root);
    std::string vocallocalBaseDir() const;
};

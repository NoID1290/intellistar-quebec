#pragma once
// Complete ECCC MSC GeoMet + The Weather Company (TWC) Weather, Forecast, Almanac, AQHI & Alerts Service
// + Live /api/* command polling (forecast, alert, alerts/filters, message, refresh)

#include "config.hpp"
#include "json.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct CurrentConditionsData {
    std::string cityName;
    int temp = 0;
    bool hasTemp = false;
    std::string condition;
    int iconCode = 3000;
    int humidity = 0;
    int dewpoint = 0;
    std::string pressure = "101.3";
    std::string pressureTrend;
    std::string visibility = "24";
    std::string wind = "Calme";
    std::string windDir = "Calme";
    int windSpeed = 0;
    double windDeg = 0.0;
    int gusts = 0;
    int feelsLike = 0;
    std::string feelsType = "Ressenti";
    std::string monthlyPrecip = "0.0";
};

struct CityObsSummary {
    std::string displayName;
    std::string extraName; // region / province
    double lat = 0.0;
    double lon = 0.0;
    int temp = 0;
    int high = 0;
    int low = 0;
    bool hasHighLow = false;
    int iconCode = 3000;
    std::string condition;
    std::string windDir = "Calme";
    int windSpeed = 0;
    double windDeg = 0.0;
    int gusts = 0;
    int humidity = 0;
    int dewpoint = 0;
    std::string pressure = "101.3";
    std::string visibility = "24";
    int feelsLike = 0;
    std::string feelsType = "Ressenti";
    bool valid = false;
};

struct LocalForecastPeriod {
    std::string name;      // French display period ("Aujourd'hui", "Ce soir", "Mercredi")
    std::string rawName;   // Raw period name for VocalLocal mapping
    std::string desc;      // French narrative
    std::string rawDesc;   // Raw English/French narrative for VocalLocal parsing
    int iconCode = 3000;
    std::string movFile;   // e.g. "images/localforecast/partly_cloudy.png"
};

struct DaypartItem {
    std::string timeLabel; // e.g. "14h", "17h", "20h", "23h"
    int temp = 0;
    std::string cond;
    int iconCode = 3000;
    std::string wind;
};

struct WeekDayItem {
    std::string dayName;    // "LUN", "MAR", "MER", "JEU", "VEN", "SAM", "DIM"
    bool isWeekend = false;
    std::string cond;
    int iconCode = 3000;
    int high = 0;
    int low = 0;
    bool hasHigh = true;
};

struct CityWeekAhead {
    std::string cityName;
    std::vector<WeekDayItem> days; // up to 7
};

struct MapCityWeather {
    std::string name;
    double lat = 0.0, lon = 0.0;
    float left = 0.0f, top = 0.0f;
    int currentTemp = 0;
    int currentIcon = 3000;
    std::vector<int> forecastTemp;
    std::vector<int> forecastIcon;
    bool valid = false;
};

struct AlmanacData {
    std::string stationName;
    std::string day1Name = "Aujourd'hui";
    std::string day2Name = "Demain";
    std::string sunrise1 = "07:15";
    std::string sunset1 = "16:30";
    std::string sunrise2 = "07:16";
    std::string sunset2 = "16:30";
    std::string dateLabel;
    std::string yesterdayHigh = "--";
    std::string yesterdayLow = "--";
    std::string avgHigh = "--";
    std::string avgLow = "--";
    std::string recordHigh = "--";
    std::string recordHighYear = "N/A";
    std::string recordLow = "--";
    std::string recordLowYear = "N/A";
};

struct AirQualityData {
    std::string cityName;
    std::string dayLabel;
    int categoryIndex = 1; // 1=BON .. 5=EXTRÊME
    std::string categoryName = "BON";
    std::vector<std::string> pollutants = {"Aucun"};
    double rawAqhi = 2.0;
};

struct OutdoorActivityData {
    std::string timeLabel = "Aujourd'hui";
    int temp = 0;
    int iconCode = 3000;
    std::string cond;
    std::string wind = "Calme";
    int feelsLike = 0;
    std::string feelsType = "Ressenti";
    bool isNight = false;
};

struct GeoRing {
    std::vector<std::pair<double, double>> lonLat;
};

struct WeatherAlert {
    std::string key;
    std::string name;         // French display title
    std::string rawName;      // Original/normalized name
    std::string headline;
    std::string description;
    std::string area;
    std::string cityName;
    double priority = 44.0;
    bool severe = false;
    std::string color = "yellow"; // "red" | "orange" | "yellow"
    std::string narration;
    int64_t expiresAtMs = 0;
    bool isTest = false;
    std::vector<GeoRing> polygons;
};

struct WeatherSnapshot {
    bool ready = false;
    bool fetchError = false;
    std::string lastUpdatedStr = "--:--";
    int64_t lastUpdatedEpochMs = 0;
    bool precipMode = false;

    CurrentConditionsData current;
    std::vector<CityObsSummary> eightCities;
    std::vector<CityObsSummary> regionalForecasts;
    std::vector<CityObsSummary> canadaCities;
    std::vector<CityObsSummary> quebecCities;
    std::vector<CityObsSummary> resortCities;

    std::vector<LocalForecastPeriod> localForecast;
    std::string daypartHeader = "Aujourd'hui";
    std::vector<DaypartItem> dayparts;
    std::vector<WeekDayItem> mainWeekAhead;
    std::vector<CityWeekAhead> quebecWeekAhead;

    std::vector<std::string> mapForecastDayNames;
    std::vector<MapCityWeather> mapCities;

    AlmanacData almanac;
    AirQualityData airQuality;
    OutdoorActivityData outdoor;

    std::vector<WeatherAlert> activeAlerts;
    std::vector<std::string> circulationItems;
    bool circulationFetchedOk = false;
};

struct RemoteControlCallbacks {
    std::function<void()> onForecastStart;
    std::function<void()> onForecastStop;
    std::function<void(bool offline)> onStandbyChanged;
    std::function<void(const std::string& text)> onCustomMessage;
    std::function<void()> onClearCustomMessage;
    std::function<void()> onRefreshConfig;
    std::function<void(bool smooth)> onInterpolationChanged;
    std::function<void()> onAlertsChanged;
};

class WeatherService {
public:
    WeatherService(AppConfig& cfg);
    ~WeatherService();

    bool loadTables(const std::string& dataDir);
    void start(RemoteControlCallbacks cbs);
    void stop();

    void triggerImmediateFetch();
    void fetchOnceSync();
    void triggerAlertTest(const std::string& mode, const std::string& type, bool includeCrawl, int durationSec);
    void clearAlertTest();

    WeatherSnapshot snapshot() const;
    std::shared_ptr<const WeatherSnapshot> snapshotPtr() const;

    // Icon helpers (matching extras.js getIcon)
    std::string resolveIconPath(int iconCode, const std::string& type, const std::string& size = "large") const;
    std::string resolveLocalForecastMov(int iconCode) const;
    std::string resolveConditionNarration(int iconCode) const;
    std::string resolveAlertNarration(const std::string& alertName) const;
    bool isAlertSevere(const std::string& alertName, const std::string& color) const;
    std::string translateNarrativeFr(const std::string& text) const;
    std::string translateWindCardinalFr(const std::string& dir) const;
    int mapEcccIconToTwc(int ecccCode, bool isNight) const;

    // Lookup city wind from current snapshot (for RadarEngine wind map)
    bool lookupCachedWind(const std::string& cityName, double lat, double lon,
                          int& outSpeedKmh, double& outDirDeg, int& outGustsKmh) const;

private:
    struct EcccStation {
        std::string id;
        double lat = 0.0;
        double lon = 0.0;
        std::string nameFr;
        int hasTemp = 1;
    };

    struct IconEntry {
        std::string iconFile;
        std::string textModifier;
        std::string mov;
        std::string narration;
    };

    struct WarningRule {
        double priority = 44.0;
        bool severe = false;
        std::string color = "yellow";
        bool included = true;
        std::string narration;
    };

    struct SuppressionRule {
        std::string id;
        std::string mode;
        std::string key;
        std::string type;
        int64_t untilMs = 0;
    };

    struct OpenMeteoCityData {
        CityObsSummary obs;
        std::vector<WeekDayItem> weekAhead;
        std::vector<int> mapForecastTemp;
        std::vector<int> mapForecastIcon;
        bool hasObs = false;
        bool hasWeek = false;
    };

    void fetchLoop();
    void pollLoop();
    void performFullFetch();

    std::string findNearestEcccStation(double lat, double lon) const;
    json::Value fetchEcccStationCached(const std::string& stationId, long timeoutMs = 8000, bool allowStale = false);
    void prefetchUniqueEcccStations();
    bool extractEcccCityObs(const json::Value& item, CityObsSummary& out, bool metric) const;
    void fetchMainCityEcccOrTwc(WeatherSnapshot& snap, bool& gotEcccCurrent, bool& gotEcccForecast, bool& gotEcccDayparts);
    void fetchMainCityFromOpenMeteo(WeatherSnapshot& snap, bool needCurrent, bool needForecasts, bool needDayparts, bool needAlmanacYesterday);
    void fetchOpenMeteoBatch(const std::vector<CityCoord>& missing, std::unordered_map<std::string, OpenMeteoCityData>& outMap, bool needWeekAhead);
    void fetchCityList(const std::vector<CityCoord>& list, std::vector<CityObsSummary>& out, bool withHighLow);
    void fetchQuebecWeekAhead(WeatherSnapshot& snap);
    void fetchMapCities(WeatherSnapshot& snap);
    void fetchAlmanacAndPrecip(WeatherSnapshot& snap);
    void fetchAirQuality(WeatherSnapshot& snap);
    void fetchAlerts(WeatherSnapshot& snap);
    void fetchCirculation(WeatherSnapshot& snap);
    void applySuppressionRulesLocked(std::vector<WeatherAlert>& alerts) const;
    std::vector<WeatherAlert> buildTestAlerts(const std::string& mode, const std::string& type, int durationSec) const;

    static std::string filterBoilerplateFr(const std::string& text);
    static int64_t nowMs();
    static std::string formatCurrentTimeStr();

    AppConfig& cfg_;
    RemoteControlCallbacks cbs_;

    // Loaded static tables
    std::vector<EcccStation> ecccStations_;
    std::unordered_map<int, IconEntry> codeToCurrent_;
    std::unordered_map<int, IconEntry> codeToFcst_;
    std::unordered_map<std::string, WarningRule> warningSettings_; // lowercase key
    std::unordered_map<std::string, std::string> alertNameFr_;     // lowercase key
    std::unordered_map<std::string, std::string> alertAliases_;    // lowercase key
    std::vector<std::string> quebecAlertTypes_;
    std::vector<std::pair<std::string, std::string>> frPhrases_;   // longest-first

    // Station cache (3 min fresh TTL, 30 min stale fallback TTL) + in-flight dedup + circuit breaker
    mutable std::mutex cacheMu_;
    std::condition_variable cacheCv_;
    std::unordered_map<std::string, std::pair<int64_t, json::Value>> ecccCache_;
    std::unordered_set<std::string> inFlightStations_;
    std::mutex ecccSemMu_;
    std::condition_variable ecccSemCv_;
    int ecccActiveReqs_ = 0;
    std::atomic<int> ecccConsecutiveFails_{0};
    std::atomic<int64_t> ecccCircuitOpenUntilMs_{0};

    // Snapshot & alert filter state
    mutable std::mutex snapMu_;
    std::shared_ptr<const WeatherSnapshot> snapPtr_ = std::make_shared<WeatherSnapshot>();
    std::vector<WeatherAlert> rawFetchedAlerts_;
    std::vector<SuppressionRule> suppressionRules_;
    int64_t filterVersion_ = 0;

    // Alert test override
    bool alertTestActive_ = false;
    std::string alertTestMode_;
    std::string alertTestType_;
    int64_t alertTestExpiresAtMs_ = 0;

    // Threading
    std::atomic<bool> running_{false};
    std::atomic<bool> forceFetch_{false};
    std::thread fetchThread_;
    std::thread pollThread_;
};

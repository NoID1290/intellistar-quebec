#pragma once
// GPU-Accelerated OpenGL Map, Radar, Cloud Satellite, Wind Streamline, Snow Cover & Alert Map Engine

#include "assets.hpp"
#include "config.hpp"
#include "gl_renderer.hpp"
#include "text_renderer.hpp"
#include "weather_service.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

enum class RadarLayerType {
    Radar,      // localDoppler / radarDoppler
    Satellite,  // couvertureNuageuse
    Wind,       // carteVents
    Snow,       // neigeAuSol
    AlertMap    // bulletinMap
};

struct MapRegionSpec {
    std::string key;
    std::string displayName;
    double lat = 45.503;
    double lon = -73.573;
    double zoom = 9.5;
    bool isRegional = false;
    std::vector<RadarCityPin> cities;
};

class RadarEngine {
public:
    RadarEngine(AppConfig& cfg, WeatherService& weather);
    ~RadarEngine();

    bool loadQuebecBoundary(const std::string& dataDir);
    void shutdown();

    // Activate a map region & layer for rendering (kicks off async background tile/WMS fetch if not cached)
    void activate(const MapRegionSpec& region, RadarLayerType layer, const std::vector<WeatherAlert>* alerts = nullptr);
    void prefetch(const MapRegionSpec& region, RadarLayerType layer);
    void deactivate();

    // Render active map at any FPS (full 1620x1080 background + overlays + city pins + particles)
    void render(GLRenderer& r, TextRenderer& tr, AssetManager& assets, float dtSec, float totalTimeSec);
    void drawWindPanel(GLRenderer& r, TextRenderer& tr, float alpha, float timeSec = 0.0f) const;

    // Current radar/satellite loop telemetry for HUD timeline bar
    void getLoopProgress(int& outIdx, int& outTotal, int64_t& outFrameEpochSec) const;

    // Helper to build MapRegionSpec for localDoppler index (0..11) or regional
    MapRegionSpec getLocalRegion(int idx) const;
    MapRegionSpec getRegionalRegion() const;
    MapRegionSpec getAlertRegion(const WeatherAlert& alert) const;

private:
    struct TileBounds {
        int baseZoom = 8;
        double scale = 1.0;
        double leftPixel = 0.0;
        double topPixel = 0.0;
        double minX = 0.0, maxX = 0.0, minY = 0.0, maxY = 0.0;
    };

    struct PlacedCity {
        std::string name;
        double lat = 0.0, lon = 0.0;
        float sx = 0.0f, sy = 0.0f;
        bool labelLeft = false;
        // Wind data
        int windSpeedKmh = 12;
        double windDirDeg = 240.0;
        int windGustsKmh = 0;
        bool hasWindData = false;
        // Snow data
        int snowCm = 0;
    };

    struct WindParticle {
        float x = 0, y = 0;
        std::vector<Vec2> trail;
        float ageSec = 0.0f;
        float maxLifeSec = 3.2f;
        float trailSampleAcc = 0.0f;
        float speedMult = 1.0f;
    };

    struct SnowFlake {
        float x = 0, y = 0;
        float size = 2.0f;
        float speedY = 55.0f; // px/sec (framerate-independent)
        float phase = 0.0f;
        float alpha = 0.7f;
        bool foreground = false;
    };

    struct PendingUpload {
        std::string cacheKey;
        DecodedImage img;
        int frameIdx = -1; // >=0 for WMS frames, -1 for basemap, -2 for WMS fetch completion marker
        std::string layerKey;
        int64_t timestampSec = 0;
    };

    struct LayerFrames {
        std::vector<GLuint> textures;
        std::vector<int64_t> timestamps;
        bool fetching = false;
        int64_t fetchedAtMs = 0;
    };

    static TileBounds computeBounds(double lat, double lon, double zoom);
    static Vec2 latLonToScreen(double lat, double lon, const TileBounds& b);
    std::vector<PlacedCity> resolveCityPlacements(const MapRegionSpec& region, const TileBounds& b, int maxCities) const;

    void enqueueBasemapFetch(const MapRegionSpec& region);
    void enqueueWmsFetch(const MapRegionSpec& region, RadarLayerType layer);
    void enqueueWindSnowDataFetch(const std::string& regionKey, std::vector<PlacedCity> cities, RadarLayerType layer);
    void processPendingUploads();

    void initWindParticles();
    void updateAndDrawWind(GLRenderer& r, TextRenderer& tr, float dtSec, float slideElapsed);
    void initSnowFlakes();
    void updateAndDrawSnow(GLRenderer& r, TextRenderer& tr, float dtSec, float slideElapsed);
    void drawQuebecBoundary(GLRenderer& r, const TileBounds& b, float alpha);
    void drawAlertPolygons(GLRenderer& r, const TileBounds& b, float timeSec);
    void drawCityPins(GLRenderer& r, TextRenderer& tr, float timeSec);

    AppConfig& cfg_;
    WeatherService& weather_;

    // Active state
    bool active_ = false;
    MapRegionSpec activeRegion_;
    TileBounds activeBounds_;
    RadarLayerType activeLayer_ = RadarLayerType::Radar;
    float slideElapsedSec_ = 0.0f;
    int lastLoopIdx_ = 0;
    int lastLoopTotal_ = 0;
    int64_t lastLoopEpochSec_ = 0;
    std::vector<PlacedCity> placedCities_;
    std::vector<WeatherAlert> activeAlerts_;

    // GPU Caches
    std::unordered_map<std::string, GLuint> basemapTextures_;
    std::unordered_map<std::string, bool> basemapFetching_;
    std::unordered_map<std::string, LayerFrames> layerFrames_;

    // Pending CPU->GPU uploads from background HTTP threads
    std::mutex uploadMu_;
    std::deque<PendingUpload> pendingUploads_;

    // Wind & snow fetched per-city values (keyed by regionKey)
    std::mutex envMu_;
    struct WindObservations {
        std::vector<PlacedCity> cities;
        int64_t fetchedAtMs;
    };
    std::unordered_map<std::string, WindObservations> windCityCache_;
    std::unordered_map<std::string, std::vector<PlacedCity>> snowCityCache_;

    // Particles
    std::vector<WindParticle> windParticles_;
    std::vector<SnowFlake> snowFlakes_;

    // Quebec provincial boundary rings
    std::vector<GeoRing> quebecRings_;

    // Background worker threads tracked and pruned cleanly on completion
    struct TrackedThread {
        std::shared_ptr<std::atomic<bool>> done;
        std::thread thread;
    };
    std::atomic<bool> alive_{true};
    std::mutex threadMu_;
    std::vector<TrackedThread> bgThreads_;
    void spawnBg(std::function<void()> fn);
    void pruneFinishedThreads();
};

#pragma once
// Native Image, Animated WebP, and SVG Asset Manager for OpenGL 3.3 Core.
// Decodes PNG (libpng), JPEG (libturbojpeg), Animated/Static WebP (libwebpdemux/libwebp),
// and SVG (librsvg + cairo) with LRU GPU texture caching.

#include "gl_renderer.hpp"
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct DecodedImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
    bool valid() const { return width > 0 && height > 0 && rgba.size() == static_cast<size_t>(width) * height * 4; }
};

struct TextureHandle {
    GLuint tex = 0;
    int width = 0;
    int height = 0;
    bool valid() const { return tex != 0 && width > 0 && height > 0; }
};

class AssetManager {
public:
    explicit AssetManager(std::string webrootDir);
    ~AssetManager();

    void setWebroot(const std::string& webrootDir) { webroot_ = webrootDir; }
    const std::string& webroot() const { return webroot_; }
    void setAsyncApng(bool enabled) { asyncApng_ = enabled; }

    // Static texture (PNG/JPEG/WebP/SVG). Path is relative to webroot (e.g. "images/2026/domestic.png").
    TextureHandle getTexture(const std::string& relPath, int svgWidth = 0, int svgHeight = 0);

    // Animated WebP / APNG texture: automatically advances frame according to timeMs and uploads via glTexSubImage2D.
    TextureHandle getAnimatedTexture(const std::string& relPath, uint64_t timeMs);

    // Pure CPU image decoders (thread-safe, usable from background HTTP/radar threads!)
    static DecodedImage decodePngMemory(const uint8_t* data, size_t len);
    static DecodedImage decodeJpegMemory(const uint8_t* data, size_t len);
    static DecodedImage decodeWebpMemory(const uint8_t* data, size_t len);
    static DecodedImage decodeAutoMemory(const uint8_t* data, size_t len);
    static DecodedImage decodeSvgFile(const std::string& absPath, int targetW, int targetH);
    static DecodedImage decodeImageFile(const std::string& absPath, int svgW = 0, int svgH = 0);

    void shutdown();

private:
    struct AnimAsset {
        std::mutex mu;
        GLuint tex = 0;
        int width = 0;
        int height = 0;
        int totalDurationMs = 1000;
        int lastUploadedFrame = -1;
        struct Frame {
            int endTimestampMs = 0;
            std::vector<uint8_t> rgba;
        };
        std::vector<Frame> frames;
        bool failed = false;
    };

    std::string resolvePath(const std::string& relPath) const;
    static bool decodeApngMemory(const uint8_t* data, size_t len, AnimAsset& outAsset);
    std::shared_ptr<AnimAsset> loadAnimatedAsset(const std::string& relPath);

    std::string webroot_;
    bool asyncApng_ = true;
    std::atomic<bool> alive_{true};
    std::mutex bgMu_;
    std::vector<std::thread> bgThreads_;
    std::unordered_map<std::string, TextureHandle> staticCache_;
    std::unordered_map<std::string, std::shared_ptr<AnimAsset>> animCache_;
    std::list<std::string> animLru_;
    static constexpr size_t MAX_ANIM_CACHE = 32;
};

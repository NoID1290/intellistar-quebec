#include "assets.hpp"
#include <cairo/cairo.h>
#include <librsvg/rsvg.h>
#include <png.h>
#include <turbojpeg.h>
#include <webp/decode.h>
#include <webp/demux.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace {

bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    auto sz = ifs.tellg();
    if (sz <= 0) return false;
    ifs.seekg(0);
    out.resize(static_cast<size_t>(sz));
    ifs.read(reinterpret_cast<char*>(out.data()), sz);
    return ifs.good();
}

struct PngMemReader {
    const uint8_t* data;
    size_t size;
    size_t offset;
};

void pngReadCallback(png_structp pngPtr, png_bytep dst, png_size_t len) {
    auto* r = static_cast<PngMemReader*>(png_get_io_ptr(pngPtr));
    if (r->offset + len > r->size) {
        png_error(pngPtr, "EOF in PNG memory stream");
        return;
    }
    std::memcpy(dst, r->data + r->offset, len);
    r->offset += len;
}

bool endsWithCI(const std::string& s, const std::string& suf) {
    if (s.size() < suf.size()) return false;
    size_t off = s.size() - suf.size();
    for (size_t i = 0; i < suf.size(); ++i) {
        char a = s[off + i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return false;
    }
    return true;
}

} // namespace

AssetManager::AssetManager(std::string webrootDir) : webroot_(std::move(webrootDir)) {}

AssetManager::~AssetManager() {
    shutdown();
}

void AssetManager::shutdown() {
    for (auto& [k, th] : staticCache_) {
        GLRenderer::destroyTexture(th.tex);
    }
    staticCache_.clear();
    for (auto& [k, anim] : animCache_) {
        if (anim) GLRenderer::destroyTexture(anim->tex);
    }
    animCache_.clear();
    animLru_.clear();
}

std::string AssetManager::resolvePath(const std::string& relPath) const {
    if (relPath.empty()) return "";
    // Strip query string (?v=2 etc.)
    std::string clean = relPath;
    auto qpos = clean.find('?');
    if (qpos != std::string::npos) clean = clean.substr(0, qpos);
    if (!clean.empty() && clean[0] == '/') return clean;
    return webroot_ + "/" + clean;
}

DecodedImage AssetManager::decodePngMemory(const uint8_t* data, size_t len) {
    DecodedImage img;
    if (!data || len < 8 || png_sig_cmp(data, 0, 8) != 0) return img;

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return img;
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, nullptr, nullptr); return img; }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        img.rgba.clear();
        img.width = img.height = 0;
        return img;
    }

    PngMemReader reader{data, len, 0};
    png_set_read_fn(png, &reader, pngReadCallback);
    png_read_info(png, info);

    png_uint_32 w = 0, h = 0;
    int bitDepth = 0, colorType = 0;
    png_get_IHDR(png, info, &w, &h, &bitDepth, &colorType, nullptr, nullptr, nullptr);

    if (bitDepth == 16) png_set_strip_16(png);
    if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (colorType == PNG_COLOR_TYPE_RGB || colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    png_read_update_info(png, info);

    img.width = static_cast<int>(w);
    img.height = static_cast<int>(h);
    img.rgba.resize(static_cast<size_t>(w) * h * 4);
    std::vector<png_bytep> rows(h);
    for (png_uint_32 y = 0; y < h; ++y) {
        rows[y] = img.rgba.data() + static_cast<size_t>(y) * w * 4;
    }
    png_read_image(png, rows.data());
    png_destroy_read_struct(&png, &info, nullptr);
    return img;
}

DecodedImage AssetManager::decodeJpegMemory(const uint8_t* data, size_t len) {
    DecodedImage img;
    if (!data || len < 4) return img;
    tjhandle tj = tjInitDecompress();
    if (!tj) return img;

    int w = 0, h = 0, subsamp = 0, cs = 0;
    if (tjDecompressHeader3(tj, data, static_cast<unsigned long>(len), &w, &h, &subsamp, &cs) == 0 &&
        w > 0 && h > 0 && w <= 8192 && h <= 8192) {
        img.width = w;
        img.height = h;
        img.rgba.resize(static_cast<size_t>(w) * h * 4);
        if (tjDecompress2(tj, data, static_cast<unsigned long>(len), img.rgba.data(),
                          w, 0, h, TJPF_RGBA, TJFLAG_FASTDCT) != 0) {
            img.rgba.clear();
            img.width = img.height = 0;
        }
    }
    tjDestroy(tj);
    return img;
}

DecodedImage AssetManager::decodeWebpMemory(const uint8_t* data, size_t len) {
    DecodedImage img;
    if (!data || len < 12) return img;
    int w = 0, h = 0;
    uint8_t* out = WebPDecodeRGBA(data, len, &w, &h);
    if (!out) {
        // Animated WebP: decode first frame via WebPAnimDecoder
        WebPData wpData{data, len};
        WebPAnimDecoderOptions opts;
        WebPAnimDecoderOptionsInit(&opts);
        opts.color_mode = MODE_RGBA;
        WebPAnimDecoder* dec = WebPAnimDecoderNew(&wpData, &opts);
        if (dec) {
            WebPAnimInfo info;
            if (WebPAnimDecoderGetInfo(dec, &info) && WebPAnimDecoderHasMoreFrames(dec)) {
                uint8_t* buf = nullptr;
                int ts = 0;
                if (WebPAnimDecoderGetNext(dec, &buf, &ts) && buf) {
                    img.width = static_cast<int>(info.canvas_width);
                    img.height = static_cast<int>(info.canvas_height);
                    img.rgba.assign(buf, buf + static_cast<size_t>(img.width) * img.height * 4);
                }
            }
            WebPAnimDecoderDelete(dec);
        }
        return img;
    }
    img.width = w;
    img.height = h;
    img.rgba.assign(out, out + static_cast<size_t>(w) * h * 4);
    WebPFree(out);
    return img;
}

DecodedImage AssetManager::decodeAutoMemory(const uint8_t* data, size_t len) {
    if (!data || len < 8) return {};
    if (data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
        return decodePngMemory(data, len);
    }
    if (data[0] == 0xFF && data[1] == 0xD8) {
        return decodeJpegMemory(data, len);
    }
    if (len >= 12 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WEBP", 4) == 0) {
        return decodeWebpMemory(data, len);
    }
    return {};
}

DecodedImage AssetManager::decodeSvgFile(const std::string& absPath, int targetW, int targetH) {
    DecodedImage img;
    GError* err = nullptr;
    RsvgHandle* handle = rsvg_handle_new_from_file(absPath.c_str(), &err);
    if (!handle) {
        if (err) g_error_free(err);
        return img;
    }

    double intrinsicW = 0, intrinsicH = 0;
    gboolean hasW = FALSE, hasH = FALSE, hasVb = FALSE;
    RsvgLength lw{}, lh{};
    RsvgRectangle vb{};
    rsvg_handle_get_intrinsic_dimensions(handle, &hasW, &lw, &hasH, &lh, &hasVb, &vb);
    if (hasVb && vb.width > 0 && vb.height > 0) {
        intrinsicW = vb.width;
        intrinsicH = vb.height;
    } else if (hasW && hasH) {
        intrinsicW = lw.length;
        intrinsicH = lh.length;
    } else {
        intrinsicW = 512;
        intrinsicH = 512;
    }

    int w = targetW > 0 ? targetW : std::clamp(static_cast<int>(std::ceil(intrinsicW)), 16, 4096);
    int h = targetH > 0 ? targetH : std::clamp(static_cast<int>(std::ceil(intrinsicH)), 16, 4096);

    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t* cr = cairo_create(surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    RsvgRectangle viewport{0.0, 0.0, static_cast<double>(w), static_cast<double>(h)};
    rsvg_handle_render_document(handle, cr, &viewport, &err);
    if (err) { g_error_free(err); err = nullptr; }

    cairo_surface_flush(surf);
    const uint8_t* src = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);

    img.width = w;
    img.height = h;
    img.rgba.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = src + y * stride;
        uint8_t* dst = img.rgba.data() + static_cast<size_t>(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            // Cairo ARGB32 on little-endian is BGRA premultiplied
            uint8_t b = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t r = row[x * 4 + 2];
            uint8_t a = row[x * 4 + 3];
            if (a > 0 && a < 255) {
                r = static_cast<uint8_t>(std::min(255, (int(r) * 255) / a));
                g = static_cast<uint8_t>(std::min(255, (int(g) * 255) / a));
                b = static_cast<uint8_t>(std::min(255, (int(b) * 255) / a));
            }
            dst[x * 4 + 0] = r;
            dst[x * 4 + 1] = g;
            dst[x * 4 + 2] = b;
            dst[x * 4 + 3] = a;
        }
    }

    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    g_object_unref(handle);
    return img;
}

DecodedImage AssetManager::decodeImageFile(const std::string& absPath, int svgW, int svgH) {
    if (endsWithCI(absPath, ".svg")) {
        return decodeSvgFile(absPath, svgW, svgH);
    }
    std::vector<uint8_t> raw;
    if (!readFileBytes(absPath, raw)) return {};
    return decodeAutoMemory(raw.data(), raw.size());
}

TextureHandle AssetManager::getTexture(const std::string& relPath, int svgWidth, int svgHeight) {
    std::string key = relPath;
    if (svgWidth > 0 || svgHeight > 0) {
        key += "#" + std::to_string(svgWidth) + "x" + std::to_string(svgHeight);
    }
    auto it = staticCache_.find(key);
    if (it != staticCache_.end()) return it->second;

    std::string absPath = resolvePath(relPath);
    DecodedImage img = decodeImageFile(absPath, svgWidth, svgHeight);
    TextureHandle th;
    if (img.valid()) {
        th.tex = GLRenderer::createTextureRGBA(img.width, img.height, img.rgba.data(), true, true);
        th.width = img.width;
        th.height = img.height;
    }
    staticCache_[key] = th;
    return th;
}

AssetManager::AnimAsset* AssetManager::loadAnimatedWebp(const std::string& relPath) {
    auto it = animCache_.find(relPath);
    if (it != animCache_.end()) {
        return it->second.get();
    }

    // Evict LRU if cache is full
    while (animLru_.size() >= MAX_ANIM_CACHE) {
        std::string victim = animLru_.front();
        animLru_.pop_front();
        auto vit = animCache_.find(victim);
        if (vit != animCache_.end()) {
            if (vit->second) GLRenderer::destroyTexture(vit->second->tex);
            animCache_.erase(vit);
        }
    }

    auto asset = std::make_unique<AnimAsset>();
    std::string absPath = resolvePath(relPath);
    std::vector<uint8_t> raw;
    if (!readFileBytes(absPath, raw)) {
        asset->failed = true;
        AnimAsset* ptr = asset.get();
        animCache_[relPath] = std::move(asset);
        animLru_.push_back(relPath);
        return ptr;
    }

    // Check if WebP
    if (raw.size() >= 12 && std::memcmp(raw.data(), "RIFF", 4) == 0 && std::memcmp(raw.data() + 8, "WEBP", 4) == 0) {
        WebPData wpData{raw.data(), raw.size()};
        WebPAnimDecoderOptions opts;
        WebPAnimDecoderOptionsInit(&opts);
        opts.color_mode = MODE_RGBA;
        WebPAnimDecoder* dec = WebPAnimDecoderNew(&wpData, &opts);
        if (dec) {
            WebPAnimInfo info;
            if (WebPAnimDecoderGetInfo(dec, &info)) {
                asset->width = static_cast<int>(info.canvas_width);
                asset->height = static_cast<int>(info.canvas_height);
                const size_t frameBytes = static_cast<size_t>(asset->width) * asset->height * 4;
                // Cap frames decoded to 72 to keep memory tiny even on 60fps icons
                int maxFrames = 72;
                int lastTs = 0;
                while (WebPAnimDecoderHasMoreFrames(dec) && static_cast<int>(asset->frames.size()) < maxFrames) {
                    uint8_t* buf = nullptr;
                    int ts = 0;
                    if (!WebPAnimDecoderGetNext(dec, &buf, &ts) || !buf) break;
                    AnimAsset::Frame f;
                    f.endTimestampMs = std::max(ts, lastTs + 16);
                    lastTs = f.endTimestampMs;
                    f.rgba.assign(buf, buf + frameBytes);
                    asset->frames.push_back(std::move(f));
                }
                asset->totalDurationMs = std::max(1, lastTs);
            }
            WebPAnimDecoderDelete(dec);
        }
    }

    // Fallback: static image (PNG/JPEG/single-frame)
    if (asset->frames.empty()) {
        DecodedImage img = decodeAutoMemory(raw.data(), raw.size());
        if (img.valid()) {
            asset->width = img.width;
            asset->height = img.height;
            AnimAsset::Frame f;
            f.endTimestampMs = 1000;
            f.rgba = std::move(img.rgba);
            asset->frames.push_back(std::move(f));
            asset->totalDurationMs = 1000;
        }
    }

    if (!asset->frames.empty() && asset->width > 0 && asset->height > 0) {
        asset->tex = GLRenderer::createTextureRGBA(asset->width, asset->height,
                                                   asset->frames[0].rgba.data(), true, true);
        asset->lastUploadedFrame = 0;
    } else {
        asset->failed = true;
    }

    AnimAsset* ptr = asset.get();
    animCache_[relPath] = std::move(asset);
    animLru_.push_back(relPath);
    return ptr;
}

TextureHandle AssetManager::getAnimatedTexture(const std::string& relPath, uint64_t timeMs) {
    AnimAsset* a = loadAnimatedWebp(relPath);
    if (!a || a->failed || a->frames.empty() || !a->tex) return {};

    if (a->frames.size() > 1 && a->totalDurationMs > 0) {
        int t = static_cast<int>(timeMs % static_cast<uint64_t>(a->totalDurationMs));
        int idx = 0;
        for (size_t i = 0; i < a->frames.size(); ++i) {
            if (t < a->frames[i].endTimestampMs) {
                idx = static_cast<int>(i);
                break;
            }
        }
        if (idx != a->lastUploadedFrame) {
            GLRenderer::updateTextureRGBA(a->tex, a->width, a->height, a->frames[idx].rgba.data());
            a->lastUploadedFrame = idx;
        }
    }
    return {a->tex, a->width, a->height};
}

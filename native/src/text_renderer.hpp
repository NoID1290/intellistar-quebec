#pragma once
// FreeType2 + WOFF1-to-SFNT + GPU Glyph Atlas Broadcast Typography Engine
// Full UTF-8 French support (éèêëàâçîïôùûüœ°•—), shadows, glow halos, 8-way strokes, wrapping.

#include "gl_renderer.hpp"
#include <ft2build.h>
#include FT_FREETYPE_H
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

enum class FontId {
    InterstateRegular = 0,
    InterstateBold,
    InterstateBlack,
    InterstateBlackCn,
    InterstateBoldCn,
    InterstateBoldItalic,
    HelveticaBlack,
    HelveticaCnBold,
    HelveticaNeue,
    Count
};

enum class TextAlign { Left, Center, Right };

struct TextStyle {
    FontId font = FontId::InterstateBold;
    int size = 40;
    Color color = Color::rgba(1, 1, 1, 1);
    TextAlign align = TextAlign::Left;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    float letterSpacing = 0.0f;

    // Broadcast shadow
    bool shadow = true;
    float shadowOffsetX = 0.0f;
    float shadowOffsetY = 3.0f;
    Color shadowColor = Color::rgba(0.0f, 0.0f, 0.0f, 0.85f);

    // Optional soft glow halo (2026 cyan/red glow)
    bool glow = false;
    Color glowColor = Color::rgba(0.0f, 0.82f, 1.0f, 0.35f);

    // Optional 8-directional solid outline stroke (for radar/map city labels)
    bool stroke = false;
    float strokeWidth = 2.0f;
    Color strokeColor = Color::rgba(0.0f, 0.0f, 0.0f, 1.0f);
};

class TextRenderer {
public:
    bool init(const std::string& fontsDir, bool use2027);
    void shutdown();

    // Measure single-line width in logical pixels
    float measureWidth(const std::string& utf8, FontId font, int size,
                       float scaleX = 1.0f, float letterSpacing = 0.0f);

    // Compute largest font size <= maxSize (and >= minSize) that fits within maxWidth
    int fitFontSize(const std::string& utf8, FontId font, int maxSize, int minSize,
                    float maxWidth, float scaleX = 1.0f, float letterSpacing = 0.0f);

    // Draw single-line text (y = top of line box, not baseline, to match CSS top/margin-top!)
    void drawText(GLRenderer& r, const std::string& utf8, float x, float y, const TextStyle& style);

    // Draw single-line text truncated with "..." if exceeding maxWidth
    void drawTextEllipsis(GLRenderer& r, const std::string& utf8, float x, float y,
                          float maxWidth, const TextStyle& style);

    // Word-wrapped multi-line text, returns total height drawn
    float drawTextWrapped(GLRenderer& r, const std::string& utf8, float x, float y,
                          float maxWidth, float lineHeight, int maxLines, const TextStyle& style);

    // UTF-8 uppercase helper (handles French accented characters é->É, è->È, ç->Ç, à->À, etc.)
    static std::string toUpperFr(const std::string& utf8);
    static std::string toLowerFr(const std::string& utf8);

private:
    struct Glyph {
        float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
        int w = 0, h = 0;
        int bearingX = 0, bearingY = 0;
        int advance = 0;
        bool valid = false;
    };

    struct FontAtlas {
        GLuint tex = 0;
        int texW = 1024;
        int texH = 1024;
        int penX = 2;
        int penY = 2;
        int rowH = 0;
        int ascender = 0;
        int lineHeight = 0;
        std::unordered_map<uint32_t, Glyph> glyphs;
    };

    struct LoadedFont {
        std::vector<uint8_t> sfntData;
        FT_Face face = nullptr;
    };

    bool loadFontFile(FontId id, const std::string& path);
    static bool decompressWoff1(const std::vector<uint8_t>& woff, std::vector<uint8_t>& sfntOut);
    FontAtlas* getAtlas(FontId font, int size);
    const Glyph* getGlyph(FontId font, int size, uint32_t cp, FontAtlas*& outAtlas);
    void drawLinePass(GLRenderer& r, const std::vector<uint32_t>& cps, float startX, float baselineY,
                      FontId font, int size, float scaleX, float scaleY, float letterSpacing, Color col);
    void flushGlyphBatch(GLRenderer& r, GLuint atlasTex);
    static std::vector<uint32_t> decodeUtf8(const std::string& s);

    FT_Library ft_ = nullptr;
    bool use2027_ = false;
    void setFontSize(FT_Face face, FontId font, int size) const;
    LoadedFont fonts_[static_cast<size_t>(FontId::Count)];
    std::map<std::pair<int, int>, FontAtlas> atlases_;
    std::vector<GlyphVertex> glyphBatchScratch_;
    GLuint glyphBatchTex_ = 0;
};

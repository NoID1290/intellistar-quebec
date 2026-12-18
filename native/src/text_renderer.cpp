#include "text_renderer.hpp"
#include <zlib.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace {

inline uint16_t readBE16(const uint8_t* p) {
    return (uint16_t(p[0]) << 8) | uint16_t(p[1]);
}
inline uint32_t readBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline void writeBE16(uint8_t* p, uint16_t v) {
    p[0] = (v >> 8) & 0xFF; p[1] = v & 0xFF;
}
inline void writeBE32(uint8_t* p, uint32_t v) {
    p[0] = (v >> 24) & 0xFF; p[1] = (v >> 16) & 0xFF; p[2] = (v >> 8) & 0xFF; p[3] = v & 0xFF;
}

void appendUtf8Cp(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back((char)cp);
    } else if (cp <= 0x7FF) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

} // namespace

bool TextRenderer::decompressWoff1(const std::vector<uint8_t>& woff, std::vector<uint8_t>& sfntOut) {
    if (woff.size() < 44) return false;
    if (readBE32(woff.data()) != 0x774F4646u) return false; // 'wOFF'
    uint32_t flavor = readBE32(woff.data() + 4);
    uint16_t numTables = readBE16(woff.data() + 12);
    uint32_t totalSfntSize = readBE32(woff.data() + 16);
    if (woff.size() < 44u + numTables * 20u || totalSfntSize < 12u + numTables * 16u) return false;

    sfntOut.assign(totalSfntSize + 64, 0);

    // SFNT offset table (12 bytes)
    uint16_t searchRange = 1;
    uint16_t entrySelector = 0;
    while (searchRange * 2 <= numTables) { searchRange *= 2; entrySelector++; }
    searchRange *= 16;
    uint16_t rangeShift = numTables * 16 - searchRange;

    writeBE32(sfntOut.data() + 0, flavor);
    writeBE16(sfntOut.data() + 4, numTables);
    writeBE16(sfntOut.data() + 6, searchRange);
    writeBE16(sfntOut.data() + 8, entrySelector);
    writeBE16(sfntOut.data() + 10, rangeShift);

    uint32_t dataPos = 12u + numTables * 16u;
    for (uint16_t i = 0; i < numTables; ++i) {
        const uint8_t* ent = woff.data() + 44u + i * 20u;
        uint32_t tag      = readBE32(ent + 0);
        uint32_t offset   = readBE32(ent + 4);
        uint32_t compLen  = readBE32(ent + 8);
        uint32_t origLen  = readBE32(ent + 12);
        uint32_t checksum = readBE32(ent + 16);

        if (offset + compLen > woff.size()) return false;
        if (dataPos + origLen + 4 > sfntOut.size()) sfntOut.resize(dataPos + origLen + 64, 0);

        if (compLen < origLen) {
            uLongf dstLen = origLen;
            int rc = uncompress(sfntOut.data() + dataPos, &dstLen, woff.data() + offset, compLen);
            if (rc != Z_OK || dstLen != origLen) return false;
        } else {
            std::memcpy(sfntOut.data() + dataPos, woff.data() + offset, origLen);
        }

        uint8_t* dir = sfntOut.data() + 12u + i * 16u;
        writeBE32(dir + 0, tag);
        writeBE32(dir + 4, checksum);
        writeBE32(dir + 8, dataPos);
        writeBE32(dir + 12, origLen);

        dataPos = (dataPos + origLen + 3u) & ~3u;
    }
    sfntOut.resize(dataPos);
    return true;
}

bool TextRenderer::loadFontFile(FontId id, const std::string& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        std::fprintf(stderr, "[TextRenderer] Missing font: %s\n", path.c_str());
        return false;
    }
    size_t sz = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0);
    std::vector<uint8_t> raw(sz);
    ifs.read(reinterpret_cast<char*>(raw.data()), sz);

    LoadedFont& lf = fonts_[static_cast<size_t>(id)];
    if (sz >= 4 && readBE32(raw.data()) == 0x774F4646u) {
        if (!decompressWoff1(raw, lf.sfntData)) {
            std::fprintf(stderr, "[TextRenderer] Failed WOFF1 decompress: %s\n", path.c_str());
            return false;
        }
    } else {
        lf.sfntData = std::move(raw);
    }

    if (FT_New_Memory_Face(ft_, lf.sfntData.data(), static_cast<FT_Long>(lf.sfntData.size()), 0, &lf.face) != 0) {
        std::fprintf(stderr, "[TextRenderer] FreeType failed to load: %s\n", path.c_str());
        return false;
    }
    FT_Select_Charmap(lf.face, FT_ENCODING_UNICODE);
    return true;
}

bool TextRenderer::init(const std::string& fontsDir, bool use2027) {
    use2027_ = use2027;
    if (FT_Init_FreeType(&ft_) != 0) {
        std::fprintf(stderr, "[TextRenderer] FT_Init_FreeType failed\n");
        return false;
    }

    const struct { FontId id; const char* file; } kFonts[] = {
        { FontId::InterstateRegular,    "Interstate-Regular.woff" },
        { FontId::InterstateBold,       "Interstate-Bold.woff" },
        { FontId::InterstateBlack,      "Interstate-Black.ttf" },
        { FontId::InterstateBlackCn,    "Interstate-BlackCondensed.woff" },
        { FontId::InterstateBoldCn,     "Interstate-BoldCondensed.woff" },
        { FontId::InterstateBoldItalic, "Interstate-BoldItalic.ttf" },
        { FontId::HelveticaBlack,       "helveticablackoriginal_bold.otf" },
        { FontId::HelveticaCnBold,      "Helvetica-Condensed-Bold.otf" },
        { FontId::HelveticaNeue,        "HelveticaNeue-Bold.otf" },
    };

    int loaded = 0;
    for (const auto& f : kFonts) {
        const char* file = f.file;
        if (use2027_) {
            switch (f.id) {
                case FontId::InterstateRegular: file = "Inter-Regular.woff"; break;
                case FontId::InterstateBlack:
                case FontId::HelveticaBlack: file = "Montserrat-Bold.woff"; break;
                default: file = "Inter-Bold.woff"; break;
            }
        }
        if (loadFontFile(f.id, fontsDir + "/" + file)) loaded++;
    }
    std::fprintf(stderr, "[TextRenderer] Loaded %d/9 broadcast fonts from %s\n", loaded, fontsDir.c_str());
    return use2027_ ? loaded == static_cast<int>(FontId::Count) : loaded > 0;
}

void TextRenderer::setFontSize(FT_Face face, FontId font, int size) const {
    // Compensate for the 1620-to-1920 broadcast stretch, including the old condensed slots.
    bool condensed = font == FontId::InterstateBlackCn || font == FontId::InterstateBoldCn ||
                     font == FontId::HelveticaCnBold;
    unsigned width = use2027_ ? static_cast<unsigned>(size * (condensed ? 0.78f : 0.88f) + 0.5f) : 0;
    FT_Set_Pixel_Sizes(face, width, static_cast<FT_UInt>(size));
}

void TextRenderer::shutdown() {
    for (auto& [k, atlas] : atlases_) {
        if (atlas.tex) glDeleteTextures(1, &atlas.tex);
    }
    atlases_.clear();
    for (auto& lf : fonts_) {
        if (lf.face) { FT_Done_Face(lf.face); lf.face = nullptr; }
        lf.sfntData.clear();
    }
    if (ft_) { FT_Done_FreeType(ft_); ft_ = nullptr; }
}

std::vector<uint32_t> TextRenderer::decodeUtf8(const std::string& s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        if (c < 0x80) {
            out.push_back(c);
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            uint32_t cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F);
            out.push_back(cp);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            uint32_t cp = ((c & 0x0F) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) | (static_cast<uint8_t>(s[i + 2]) & 0x3F);
            out.push_back(cp);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            uint32_t cp = ((c & 0x07) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 12) |
                          ((static_cast<uint8_t>(s[i + 2]) & 0x3F) << 6) | (static_cast<uint8_t>(s[i + 3]) & 0x3F);
            out.push_back(cp);
            i += 4;
        } else {
            out.push_back('?');
            i += 1;
        }
    }
    return out;
}

std::string TextRenderer::toUpperFr(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size());
    for (uint32_t cp : decodeUtf8(utf8)) {
        if (cp >= 'a' && cp <= 'z') cp -= 32;
        else if (cp >= 0xE0 && cp <= 0xF6) cp -= 32; // à..ö -> À..Ö
        else if (cp >= 0xF8 && cp <= 0xFE) cp -= 32; // ø..þ -> Ø..Þ
        else if (cp == 0x0153) cp = 0x0152;          // œ -> Œ
        else if (cp == 0x00FF) cp = 0x0178;          // ÿ -> Ÿ
        appendUtf8Cp(out, cp);
    }
    return out;
}

std::string TextRenderer::toLowerFr(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size());
    for (uint32_t cp : decodeUtf8(utf8)) {
        if (cp >= 'A' && cp <= 'Z') cp += 32;
        else if (cp >= 0xC0 && cp <= 0xD6) cp += 32;
        else if (cp >= 0xD8 && cp <= 0xDE) cp += 32;
        else if (cp == 0x0152) cp = 0x0153;
        else if (cp == 0x0178) cp = 0x00FF;
        appendUtf8Cp(out, cp);
    }
    return out;
}

TextRenderer::FontAtlas* TextRenderer::getAtlas(FontId font, int size) {
    size = std::clamp(size, 8, 220);
    int fid = static_cast<int>(font);
    if (!fonts_[fid].face) {
        // Fallback to first loaded font
        for (int i = 0; i < static_cast<int>(FontId::Count); ++i) {
            if (fonts_[i].face) { fid = i; break; }
        }
    }
    if (!fonts_[fid].face) return nullptr;

    auto key = std::make_pair(fid, size);
    auto it = atlases_.find(key);
    if (it != atlases_.end()) return &it->second;

    FT_Face face = fonts_[fid].face;
    setFontSize(face, font, size);

    FontAtlas atlas;
    atlas.texW = (size >= 90) ? 2048 : 1024;
    atlas.texH = (size >= 90) ? 2048 : 1024;
    atlas.ascender = static_cast<int>(face->size->metrics.ascender >> 6);
    atlas.lineHeight = static_cast<int>(face->size->metrics.height >> 6);
    if (atlas.ascender <= 0) atlas.ascender = static_cast<int>(size * 0.8f);

    glGenTextures(1, &atlas.tex);
    glBindTexture(GL_TEXTURE_2D, atlas.tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    std::vector<uint8_t> zeros(static_cast<size_t>(atlas.texW) * atlas.texH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, atlas.texW, atlas.texH, 0, GL_RED, GL_UNSIGNED_BYTE, zeros.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    auto [insIt, _] = atlases_.emplace(key, std::move(atlas));
    return &insIt->second;
}

const TextRenderer::Glyph* TextRenderer::getGlyph(FontId font, int size, uint32_t cp, FontAtlas*& outAtlas) {
    outAtlas = getAtlas(font, size);
    if (!outAtlas) return nullptr;
    auto it = outAtlas->glyphs.find(cp);
    if (it != outAtlas->glyphs.end()) return &it->second;

    int fid = static_cast<int>(font);
    if (!fonts_[fid].face) {
        for (int i = 0; i < static_cast<int>(FontId::Count); ++i) {
            if (fonts_[i].face) { fid = i; break; }
        }
    }
    FT_Face face = fonts_[fid].face;
    setFontSize(face, font, std::clamp(size, 8, 220));

    if (FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) {
        Glyph g;
        g.valid = false;
        g.advance = size / 3;
        return &(outAtlas->glyphs[cp] = g);
    }

    FT_GlyphSlot slot = face->glyph;
    int bw = static_cast<int>(slot->bitmap.width);
    int bh = static_cast<int>(slot->bitmap.rows);

    Glyph g;
    g.w = bw;
    g.h = bh;
    g.bearingX = slot->bitmap_left;
    g.bearingY = slot->bitmap_top;
    g.advance = static_cast<int>(slot->advance.x >> 6);
    g.valid = (bw > 0 && bh > 0);

    if (g.valid) {
        if (outAtlas->penX + bw + 2 >= outAtlas->texW) {
            outAtlas->penX = 2;
            outAtlas->penY += outAtlas->rowH + 2;
            outAtlas->rowH = 0;
        }
        if (outAtlas->penY + bh + 2 < outAtlas->texH) {
            glBindTexture(GL_TEXTURE_2D, outAtlas->tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            // Handle bitmap pitch != width safely
            if (slot->bitmap.pitch == bw) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, outAtlas->penX, outAtlas->penY, bw, bh,
                                GL_RED, GL_UNSIGNED_BYTE, slot->bitmap.buffer);
            } else {
                std::vector<uint8_t> tight(static_cast<size_t>(bw) * bh);
                for (int r = 0; r < bh; ++r) {
                    std::memcpy(tight.data() + r * bw, slot->bitmap.buffer + r * slot->bitmap.pitch, bw);
                }
                glTexSubImage2D(GL_TEXTURE_2D, 0, outAtlas->penX, outAtlas->penY, bw, bh,
                                GL_RED, GL_UNSIGNED_BYTE, tight.data());
            }
            glBindTexture(GL_TEXTURE_2D, 0);

            g.u0 = static_cast<float>(outAtlas->penX) / outAtlas->texW;
            g.v0 = static_cast<float>(outAtlas->penY) / outAtlas->texH;
            g.u1 = static_cast<float>(outAtlas->penX + bw) / outAtlas->texW;
            g.v1 = static_cast<float>(outAtlas->penY + bh) / outAtlas->texH;

            outAtlas->penX += bw + 2;
            outAtlas->rowH = std::max(outAtlas->rowH, bh);
        } else {
            g.valid = false;
        }
    }

    return &(outAtlas->glyphs[cp] = g);
}

float TextRenderer::measureWidth(const std::string& utf8, FontId font, int size,
                                 float scaleX, float letterSpacing) {
    auto cps = decodeUtf8(utf8);
    if (cps.empty()) return 0.0f;
    float w = 0.0f;
    FontAtlas* atlas = nullptr;
    for (size_t i = 0; i < cps.size(); ++i) {
        const Glyph* g = getGlyph(font, size, cps[i], atlas);
        if (!g) continue;
        w += g->advance * scaleX;
        if (i + 1 < cps.size()) w += letterSpacing;
    }
    return w;
}

int TextRenderer::fitFontSize(const std::string& utf8, FontId font, int maxSize, int minSize,
                              float maxWidth, float scaleX, float letterSpacing) {
    for (int sz = maxSize; sz >= minSize; sz -= 2) {
        if (measureWidth(utf8, font, sz, scaleX, letterSpacing) <= maxWidth) return sz;
    }
    return minSize;
}

void TextRenderer::flushGlyphBatch(GLRenderer& r, GLuint atlasTex) {
    if (atlasTex && !glyphBatchScratch_.empty()) {
        r.drawGlyphBatch(atlasTex, glyphBatchScratch_.data(), glyphBatchScratch_.size());
    }
    glyphBatchScratch_.clear();
}

void TextRenderer::drawLinePass(GLRenderer& r, const std::vector<uint32_t>& cps,
                                float startX, float baselineY, FontId font, int size,
                                float scaleX, float scaleY, float letterSpacing, Color col) {
    float penX = startX;
    FontAtlas* atlas = nullptr;
    const float maxVisX = static_cast<float>(GLRenderer::LOGICAL_W) + 32.0f;
    for (size_t i = 0; i < cps.size(); ++i) {
        if (penX > maxVisX) break;
        const Glyph* g = getGlyph(font, size, cps[i], atlas);
        if (!g || !atlas) continue;
        if (g->valid) {
            float gx = penX + g->bearingX * scaleX;
            float gw = g->w * scaleX;
            if (gx + gw >= -32.0f && gx <= maxVisX) {
                float gy = baselineY - g->bearingY * scaleY;
                float gh = g->h * scaleY;
                if (glyphBatchTex_ && glyphBatchTex_ != atlas->tex) {
                    flushGlyphBatch(r, glyphBatchTex_);
                }
                glyphBatchTex_ = atlas->tex;
                glyphBatchScratch_.push_back({gx,      gy,      g->u0, g->v0, col.r, col.g, col.b, col.a});
                glyphBatchScratch_.push_back({gx + gw, gy,      g->u1, g->v0, col.r, col.g, col.b, col.a});
                glyphBatchScratch_.push_back({gx + gw, gy + gh, g->u1, g->v1, col.r, col.g, col.b, col.a});
                glyphBatchScratch_.push_back({gx,      gy,      g->u0, g->v0, col.r, col.g, col.b, col.a});
                glyphBatchScratch_.push_back({gx + gw, gy + gh, g->u1, g->v1, col.r, col.g, col.b, col.a});
                glyphBatchScratch_.push_back({gx,      gy + gh, g->u0, g->v1, col.r, col.g, col.b, col.a});
            }
        }
        penX += g->advance * scaleX + letterSpacing;
    }
}

void TextRenderer::drawText(GLRenderer& r, const std::string& utf8, float x, float y, const TextStyle& style) {
    if (utf8.empty() || style.color.a <= 0.001f) return;
    auto cps = decodeUtf8(utf8);
    FontAtlas* atlas = getAtlas(style.font, style.size);
    if (!atlas) return;

    float totalW = 0.0f;
    if (style.align != TextAlign::Left) {
        totalW = measureWidth(utf8, style.font, style.size, style.scaleX, style.letterSpacing);
    }
    float startX = x;
    if (style.align == TextAlign::Center) startX = x - totalW * 0.5f;
    else if (style.align == TextAlign::Right) startX = x - totalW;

    float baselineY = y + atlas->ascender * style.scaleY;

    glyphBatchScratch_.clear();
    glyphBatchScratch_.reserve(cps.size() * 12);
    glyphBatchTex_ = atlas->tex;

    if (style.glow && style.glowColor.a > 0.001f) {
        Color gc = style.glowColor.mulAlpha(style.color.a * 0.45f);
        static const float kGlowOffsets[][2] = {
            {-3, 0}, {3, 0}, {0, -3}, {0, 3}, {-2, -2}, {2, -2}, {-2, 2}, {2, 2}
        };
        for (const auto& o : kGlowOffsets) {
            drawLinePass(r, cps, startX + o[0], baselineY + o[1], style.font, style.size,
                         style.scaleX, style.scaleY, style.letterSpacing, gc);
        }
    }

    if (style.stroke && style.strokeWidth > 0.1f) {
        float sw = style.strokeWidth;
        Color sc = style.strokeColor.mulAlpha(style.color.a);
        const float kDirs[][2] = {
            {-sw, 0}, {sw, 0}, {0, -sw}, {0, sw},
            {-sw, -sw}, {sw, -sw}, {-sw, sw}, {sw, sw}
        };
        for (const auto& d : kDirs) {
            drawLinePass(r, cps, startX + d[0], baselineY + d[1], style.font, style.size,
                         style.scaleX, style.scaleY, style.letterSpacing, sc);
        }
    } else if (style.shadow && style.shadowColor.a > 0.001f) {
        drawLinePass(r, cps, startX + style.shadowOffsetX, baselineY + style.shadowOffsetY,
                     style.font, style.size, style.scaleX, style.scaleY, style.letterSpacing,
                     style.shadowColor.mulAlpha(style.color.a));
    }

    drawLinePass(r, cps, startX, baselineY, style.font, style.size,
                 style.scaleX, style.scaleY, style.letterSpacing, style.color);
    flushGlyphBatch(r, glyphBatchTex_);
    glyphBatchTex_ = 0;
}

void TextRenderer::drawTextEllipsis(GLRenderer& r, const std::string& utf8, float x, float y,
                                    float maxWidth, const TextStyle& style) {
    if (measureWidth(utf8, style.font, style.size, style.scaleX, style.letterSpacing) <= maxWidth) {
        drawText(r, utf8, x, y, style);
        return;
    }
    auto cps = decodeUtf8(utf8);
    std::string cur;
    std::string best = "...";
    for (uint32_t cp : cps) {
        appendUtf8Cp(cur, cp);
        std::string cand = cur + "...";
        if (measureWidth(cand, style.font, style.size, style.scaleX, style.letterSpacing) <= maxWidth) {
            best = cand;
        } else {
            break;
        }
    }
    drawText(r, best, x, y, style);
}

float TextRenderer::drawTextWrapped(GLRenderer& r, const std::string& utf8, float x, float y,
                                    float maxWidth, float lineHeight, int maxLines, const TextStyle& style) {
    if (utf8.empty() || maxLines <= 0) return 0.0f;

    // Split by explicit newlines, then wrap by spaces
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= utf8.size()) {
        size_t nl = utf8.find('\n', pos);
        std::string para = (nl == std::string::npos) ? utf8.substr(pos) : utf8.substr(pos, nl - pos);

        std::string current;
        size_t wp = 0;
        while (wp < para.size()) {
            while (wp < para.size() && para[wp] == ' ') wp++;
            if (wp >= para.size()) break;
            size_t we = para.find(' ', wp);
            std::string word = (we == std::string::npos) ? para.substr(wp) : para.substr(wp, we - wp);
            wp = (we == std::string::npos) ? para.size() : we + 1;

            std::string candidate = current.empty() ? word : (current + " " + word);
            if (!current.empty() &&
                measureWidth(candidate, style.font, style.size, style.scaleX, style.letterSpacing) > maxWidth) {
                lines.push_back(current);
                current = word;
            } else {
                current = candidate;
            }
        }
        if (!current.empty() || para.empty()) lines.push_back(current);

        if (nl == std::string::npos) break;
        pos = nl + 1;
    }

    int count = std::min(static_cast<int>(lines.size()), maxLines);
    for (int i = 0; i < count; ++i) {
        float ly = y + i * lineHeight;
        if (i == count - 1 && static_cast<int>(lines.size()) > maxLines) {
            drawTextEllipsis(r, lines[i] + "...", x, ly, maxWidth, style);
        } else {
            drawText(r, lines[i], x, ly, style);
        }
    }
    return count * lineHeight;
}

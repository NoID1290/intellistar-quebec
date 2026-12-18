#pragma once
// OpenGL 3.3 Core 2D Broadcast Graphics Engine (1620x1080 logical -> 16:9 stretched viewport)

#include <epoxy/gl.h>
#include <cstdint>
#include <string>
#include <vector>

struct Color {
    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;

    static constexpr Color rgba(float r, float g, float b, float a = 1.0f) { return {r, g, b, a}; }
    static constexpr Color rgba8(int r, int g, int b, int a = 255) {
        return {r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
    }
    static constexpr Color hex(uint32_t rgb, float a = 1.0f) {
        return {((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, a};
    }
    Color withAlpha(float newA) const { return {r, g, b, newA}; }
    Color mulAlpha(float mul) const { return {r, g, b, a * mul}; }
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
};

struct Vec2 {
    float x = 0, y = 0;
};

struct GlyphVertex {
    float x, y;
    float u, v;
    float r, g, b, a;
};

enum class TransitionType {
    PerspectiveSwing3D,
    CubeTurn3D,
    DepthZoom3D,
    HorizonLightWipe2D,
    GlassIris2D,
    AlertCrimsonSweep
};

class GLRenderer {
public:
    static constexpr int LOGICAL_W = 1620;
    static constexpr int LOGICAL_H = 1080;
    static constexpr int BLUR_W = 405;
    static constexpr int BLUR_H = 270;

    bool init(int outputW, int outputH);
    void shutdown();
    void resize(int outputW, int outputH);

    // Begin/end a logical 1620x1080 frame rendered to an internal FBO, then blitted stretched to 16:9
    void beginFrame(Color clearColor = Color::hex(0x030a16));
    void endFrame(bool blitToScreen = true, bool flipForReadback = false);

    // Multi-FBO slide & frosted glass lifecycle (Horizon 2027)
    void beginSlidePass(Color clearColor = Color::hex(0x0b253a, 1.0f));
    void endSlidePass();
    void swapSlideFBOs();
    void captureGlassBackdrop();
    void captureGlassBackdropFromMain();

    // Optional readback of final stretched RGBA frame (for screenshots or FFmpeg piping)
    bool readbackRGBA(std::vector<uint8_t>& outRgba, int& outW, int& outH);
    // Non-blocking 3-slot PBO readback (returns false during warmup frames 0-1)
    bool readbackRGBAAsync(std::vector<uint8_t>& outRgba, int& outW, int& outH);
    bool readbackUYVYAsync(std::vector<uint8_t>& outUyvy, int& outW, int& outH);
    bool saveScreenshotPng(const std::string& path);

    // Clipping (logical 1620x1080 coordinates)
    void pushClip(float x, float y, float w, float h);
    void popClip();

    // Primitives
    void drawRect(float x, float y, float w, float h, Color color);
    void drawGradientRect(float x, float y, float w, float h, Color cTopLeft, Color cTopRight, Color cBotLeft, Color cBotRight);
    void drawRoundedRect(float x, float y, float w, float h, float radius,
                         Color fillTop, Color fillBot,
                         float borderWidth = 0.0f, Color borderColor = Color::rgba(0,0,0,0),
                         bool horizontalGrad = false);

    // Broadcast GPU effects (zero layout impact)
    void drawDropShadow(float x, float y, float w, float h, float radius,
                        float spread = 24.0f, float offsetY = 10.0f, float alpha = 0.45f);
    void drawGlassOverlay(float x, float y, float w, float h, float radius,
                          float timeSec, float alpha = 1.0f, bool severe = false);
    // weatherMood: 0=Clear/Sun, 1=Default/Cloud, 2=Rain, 3=Snow/Ice, 4=Severe/Bulletin
    void drawBroadcastBackdrop(float timeSec, int weatherMood = 1, float alpha = 1.0f);
    void drawVignette(float strength = 0.28f);

    // Horizon 2027 RDNA OpenGL 2D & 3D Broadcast Effects
    void drawHorizonBackdrop(float timeSec, int weatherMood, float alpha = 1.0f);
    void drawHorizon3DScene(float timeSec, int weatherMood, float alpha = 1.0f);
    void drawHorizon3DParticles(float timeSec, int weatherMood, float alpha, bool foregroundLayer);
    void drawHorizonGlassPanel(float x, float y, float w, float h, float radius,
                               float timeSec, float alpha, bool severe = false,
                               float accentX = 27.0f, float accentW = 106.0f);
    void drawHorizonInsetCard(float x, float y, float w, float h, float radius,
                              float timeSec, float phaseOffset, float alpha,
                              bool highlight = false, bool severe = false);
    void drawTexture3D(GLuint tex, float x, float y, float w, float h,
                       float yawDeg, float pitchDeg, float scale,
                       float cornerRadius, float timeSec,
                       Color tint = Color::rgba(1, 1, 1, 1));
    void draw3DGlassBar(float x, float y, float w, float h, float radius,
                        Color topCol, Color botCol, float timeSec, float phase, float alpha);
    void drawRadarSweep(float cx, float cy, float maxRadius, float timeSec, float alpha, bool severe = false);
    void drawHorizonLDLGlass(float yTop, float h, float timeSec, float slideProgress,
                             bool severe = false, bool showMidLine = true);
    void drawSlideTransition(TransitionType type, float progress, float timeSec, bool severe = false);
    void compositeSlideWithBloom(float timeSec, float bloomStrength = 0.20f);

    // Radial gradient circle / ellipse (aura, wind field, snow contour, ambient pulse)
    void drawRadialGlow(float cx, float cy, float rx, float ry, Color innerColor, Color outerColor);

    // Textures
    void drawTexture(GLuint tex, float x, float y, float w, float h,
                     Color tint = Color::rgba(1, 1, 1, 1),
                     float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f,
                     float cornerRadius = 0.0f);

    void drawTextureRotated(GLuint tex, float cx, float cy, float w, float h, float angleRad,
                            Color tint = Color::rgba(1, 1, 1, 1));

    // Single-channel glyph alpha quad (for FreeType text atlas)
    void drawGlyphQuad(GLuint atlasTex, float x, float y, float w, float h,
                       float u0, float v0, float u1, float v1, Color color);
    // Batched glyph triangles (renders entire string/shadow/stroke in 1 draw call)
    void drawGlyphBatch(GLuint atlasTex, const GlyphVertex* verts, size_t vertCount);

    // Vectors (lines, polylines, tapered trails, filled polygons, circles)
    void drawLine(float x0, float y0, float x1, float y1, float width, Color color);
    void drawPolyline(const std::vector<Vec2>& pts, float width, Color color, bool closed = false);
    void drawTaperedPolyline(const std::vector<Vec2>& pts, float tailWidth, float headWidth,
                             Color tailColor, Color headColor);
    void drawFilledPolygon(const std::vector<Vec2>& pts, Color color);
    void drawCircle(float cx, float cy, float radius, Color fillColor,
                    float borderWidth = 0.0f, Color borderColor = Color::rgba(0,0,0,0));

    // Texture helpers
    static GLuint createTextureRGBA(int w, int h, const uint8_t* rgba, bool linear = true, bool clamp = true);
    static void updateTextureRGBA(GLuint tex, int w, int h, const uint8_t* rgba);
    static void destroyTexture(GLuint& tex);

    int outputWidth() const { return outW_; }
    int outputHeight() const { return outH_; }

private:
    bool createShaders();
    bool createFBO(int w, int h);
    bool createSlideFBOs();
    bool createBlurFBOs();
    void createHorizon3DGeometry();
    void runKawaseBlur(GLuint srcTex, float spreadScale = 1.0f);
    void runBloomPipeline(GLuint srcTex);
    void draw3DTransitionQuad(GLuint tex, const float mvp[16], float shade, float edgeGlow,
                              Color edgeColor, float rimAmount);
    void applyClip();
    GLuint compileProgram(const char* vsSrc, const char* fsSrc);

    int outW_ = 1920;
    int outH_ = 1080;

    // Logical 1620x1080 offscreen FBO (rendered cleanly, then blitted with 32/27 16:9 stretch)
    GLuint fbo_ = 0;
    GLuint fboColorTex_ = 0;
    GLuint fboDepth_ = 0;
    GLuint activeTargetFbo_ = 0;

    // Dual-FBO ping-pong slide buffers for Horizon 2027 2D/3D transitions
    GLuint slideFbo_[2] = {0, 0};
    GLuint slideTex_[2] = {0, 0};
    GLuint slideDepth_[2] = {0, 0};
    int activeSlideIdx_ = 0;

    // Quarter-res ping-pong blur / bloom FBOs (405x270)
    GLuint blurFbo_[2] = {0, 0};
    GLuint blurTex_[2] = {0, 0};

    // Output stretched 16:9 FBO (guarantees exact outW_ x outH_ readback even on hidden Wayland windows)
    GLuint outFbo_ = 0;
    GLuint outFboTex_ = 0;
    bool createOutFBO(int w, int h);

    // Half-width GPU BT.709 packed UYVY422 conversion FBO ((outW_/2) x outH_ RGBA8 -> [U, Y0, V, Y1])
    GLuint uyvyFbo_ = 0;
    GLuint uyvyFboTex_ = 0;
    bool createUyvyFBO(int w, int h);

    // Shaders
    GLuint progTex_ = 0;
    GLuint progGlyph_ = 0;
    GLuint progGlyphBatch_ = 0;
    GLuint progRounded_ = 0;
    GLuint progRadial_ = 0;
    GLuint progColor_ = 0;
    GLuint progBlit_ = 0;
    GLuint progUyvy_ = 0;
    GLuint progGlass_ = 0;
    GLuint progShadow_ = 0;
    GLuint progBackdrop_ = 0;
    GLuint progVignette_ = 0;

    // Horizon 2027 RDNA OpenGL 2D & 3D Shaders
    GLuint progHorizonBg_ = 0;
    GLuint prog3DMesh_ = 0;
    GLuint prog3DParticle_ = 0;
    GLuint progKawaseBlur_ = 0;
    GLuint progBloomExtract_ = 0;
    GLuint progBloomComposite_ = 0;
    GLuint progHorizonGlass_ = 0;
    GLuint progHorizonInset_ = 0;
    GLuint prog3DTexture_ = 0;
    GLuint prog3DBar_ = 0;
    GLuint progRadarSweep_ = 0;
    GLuint progHorizonLDLGlass_ = 0;
    GLuint progTransition_ = 0;
    GLuint prog3DTransition_ = 0;

    // Cached uniform locations (eliminates per-draw string lookups in hot render loop)
    struct CachedUniforms {
        GLint gbLogical = -1, gbTex = -1;
        GLint gLogical = -1, gRect = -1, gUV = -1, gColor = -1, gTex = -1;
        GLint tLogical = -1, tRect = -1, tUV = -1, tTint = -1, tSize = -1, tRadius = -1, tTex = -1;
        GLint rLogical = -1, rRect = -1, rUV = -1, rSize = -1, rRadius = -1, rFillTop = -1, rFillBot = -1, rBorderW = -1, rBorderCol = -1, rHoriz = -1;
        GLint radLogical = -1, radRect = -1, radUV = -1, radInner = -1, radOuter = -1;
        GLint colLogical = -1;
        GLint blitTex = -1, blitFlipY = -1;
        GLint uyvyTex = -1, uyvySrcWidth = -1;
        GLint shLogical = -1, shRect = -1, shUV = -1, shSize = -1, shBoxSize = -1, shRadius = -1, shSpread = -1, shAlpha = -1;
        GLint vigLogical = -1, vigRect = -1, vigUV = -1, vigStrength = -1;
        GLint hbLogical = -1, hbRect = -1, hbUV = -1, hbTime = -1, hbMood = -1, hbAlpha = -1;
        GLint hgLogical = -1, hgRect = -1, hgUV = -1, hgSize = -1, hgRadius = -1, hgTime = -1, hgAlpha = -1, hgSevere = -1, hgAccentX = -1, hgAccentW = -1, hgBlurTex = -1;
        GLint hiLogical = -1, hiRect = -1, hiUV = -1, hiSize = -1, hiRadius = -1, hiTime = -1, hiPhase = -1, hiAlpha = -1, hiHighlight = -1, hiSevere = -1;
        GLint t3MVP = -1, t3WorldSize = -1, t3Tint = -1, t3SizePx = -1, t3Radius = -1, t3TiltSheen = -1, t3Time = -1, t3Tex = -1;
        GLint b3Logical = -1, b3Rect = -1, b3UV = -1, b3Size = -1, b3Radius = -1, b3Top = -1, b3Bot = -1, b3Time = -1, b3Phase = -1, b3Alpha = -1;
        GLint ldlLogical = -1, ldlRect = -1, ldlUV = -1, ldlSize = -1, ldlTime = -1, ldlProg = -1, ldlSevere = -1, ldlMidLine = -1, ldlBlurTex = -1;
    } u_;

    // Triple-buffered async PBO readback (2-frame pipeline eliminates DRM_IOCTL_SYNCOBJ_WAIT stalls)
    static constexpr int kPboSlots = 3;
    GLuint pbo_[kPboSlots] = {0, 0, 0};
    size_t pboSize_ = 0;
    int pboWriteIdx_ = 0;
    int pboFilled_ = 0;
    void destroyPBOs();
    bool readbackFboAsync(GLuint fbo, int readW, int readH, std::vector<uint8_t>& outBuf);

    bool lastOutputFlipped_ = false;

    // Reusable VAO/VBO
    GLuint quadVao_ = 0;
    GLuint quadVbo_ = 0;
    GLuint dynVao_ = 0;
    GLuint dynVbo_ = 0;
    GLuint glyphBatchVao_ = 0;
    GLuint glyphBatchVbo_ = 0;

    // Prebuilt static 3D Horizon geometry
    GLuint terrainVao_ = 0;
    GLuint terrainVbo_ = 0;
    GLuint terrainIbo_ = 0;
    GLsizei terrainIndexCount_ = 0;

    GLuint globeVao_ = 0;
    GLuint globeVbo_ = 0;
    GLsizei globeVertCount_ = 0;

    GLuint particleVao_ = 0;
    GLuint particleVbo_ = 0;
    struct ParticleVert {
        float px, py, pz;     // world pos
        float ox, oy;         // corner offset (-1..1)
        float size;           // world radius
        float phase;          // twinkle / spin phase
        float speed;          // drift speed multiplier
        float kind;           // 0..1 variant
    };
    std::vector<ParticleVert> bgParticleScratch_;
    std::vector<ParticleVert> fgParticleScratch_;

    std::vector<Rect> clipStack_;
};

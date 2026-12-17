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

class GLRenderer {
public:
    static constexpr int LOGICAL_W = 1620;
    static constexpr int LOGICAL_H = 1080;

    bool init(int outputW, int outputH);
    void shutdown();
    void resize(int outputW, int outputH);

    // Begin/end a logical 1620x1080 frame rendered to an internal FBO, then blitted stretched to 16:9
    void beginFrame(Color clearColor = Color::hex(0x030a16));
    void endFrame(bool blitToScreen = true, bool flipForReadback = false);

    // Optional readback of final stretched RGBA frame (for screenshots or FFmpeg piping)
    bool readbackRGBA(std::vector<uint8_t>& outRgba, int& outW, int& outH);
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
    void applyClip();
    GLuint compileProgram(const char* vsSrc, const char* fsSrc);

    int outW_ = 1920;
    int outH_ = 1080;

    // Logical 1620x1080 offscreen FBO (rendered cleanly, then blitted with 32/27 16:9 stretch)
    GLuint fbo_ = 0;
    GLuint fboColorTex_ = 0;

    // Output stretched 16:9 FBO (guarantees exact outW_ x outH_ readback even on hidden Wayland windows)
    GLuint outFbo_ = 0;
    GLuint outFboTex_ = 0;
    bool createOutFBO(int w, int h);

    // Shaders
    GLuint progTex_ = 0;
    GLuint progGlyph_ = 0;
    GLuint progRounded_ = 0;
    GLuint progRadial_ = 0;
    GLuint progColor_ = 0;
    GLuint progBlit_ = 0;
    GLuint progGlass_ = 0;
    GLuint progShadow_ = 0;
    GLuint progBackdrop_ = 0;
    GLuint progVignette_ = 0;

    bool lastOutputFlipped_ = false;

    // Reusable VAO/VBO
    GLuint quadVao_ = 0;
    GLuint quadVbo_ = 0;
    GLuint dynVao_ = 0;
    GLuint dynVbo_ = 0;

    std::vector<Rect> clipStack_;
};

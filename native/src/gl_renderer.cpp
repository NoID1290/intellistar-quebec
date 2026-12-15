#include "gl_renderer.hpp"
#include <png.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

const char* kQuadVS = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUV;
uniform vec2 uLogicalSize;
uniform vec4 uRect; // x, y, w, h in logical pixels
uniform vec4 uUV;   // u0, v0, u1, v1
out vec2 vUV;
out vec2 vLocalPx;
void main() {
    vec2 px = uRect.xy + aPos * uRect.zw;
    vec2 ndc = vec2((px.x / uLogicalSize.x) * 2.0 - 1.0,
                    1.0 - (px.y / uLogicalSize.y) * 2.0);
    gl_Position = vec4(ndc, 0.0, 1.0);
    vUV = mix(uUV.xy, uUV.zw, aUV);
    vLocalPx = aPos * uRect.zw;
}
)GLSL";

const char* kTexFS = R"GLSL(
#version 330 core
in vec2 vUV;
in vec2 vLocalPx;
uniform sampler2D uTex;
uniform vec4 uTint;
uniform vec2 uSize;
uniform float uRadius;
out vec4 FragColor;

float roundedBoxSDF(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main() {
    vec4 texCol = texture(uTex, vUV) * uTint;
    if (uRadius > 0.5) {
        vec2 halfSize = uSize * 0.5;
        float d = roundedBoxSDF(vLocalPx - halfSize, halfSize, uRadius);
        float mask = 1.0 - smoothstep(-0.75, 0.75, d);
        texCol.a *= mask;
    }
    if (texCol.a < 0.002) discard;
    FragColor = texCol;
}
)GLSL";

const char* kGlyphFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform sampler2D uTex;
uniform vec4 uColor;
out vec4 FragColor;
void main() {
    float a = texture(uTex, vUV).r;
    float outA = a * uColor.a;
    if (outA < 0.002) discard;
    FragColor = vec4(uColor.rgb, outA);
}
)GLSL";

const char* kRoundedFS = R"GLSL(
#version 330 core
in vec2 vLocalPx;
uniform vec2 uSize;
uniform float uRadius;
uniform vec4 uFillTop;
uniform vec4 uFillBot;
uniform float uBorderWidth;
uniform vec4 uBorderColor;
uniform int uHorizontal;
out vec4 FragColor;

float roundedBoxSDF(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main() {
    vec2 halfSize = uSize * 0.5;
    float r = min(uRadius, min(halfSize.x, halfSize.y));
    float d = roundedBoxSDF(vLocalPx - halfSize, halfSize, r);
    float outerMask = 1.0 - smoothstep(-0.75, 0.75, d);
    if (outerMask < 0.002) discard;

    float t = (uHorizontal != 0) ? clamp(vLocalPx.x / max(uSize.x, 1.0), 0.0, 1.0)
                                 : clamp(vLocalPx.y / max(uSize.y, 1.0), 0.0, 1.0);
    vec4 fillCol = mix(uFillTop, uFillBot, t);

    vec4 col = fillCol;
    if (uBorderWidth > 0.05 && uBorderColor.a > 0.001) {
        float innerMask = 1.0 - smoothstep(-uBorderWidth - 0.75, -uBorderWidth + 0.75, d);
        float borderMix = clamp(1.0 - innerMask, 0.0, 1.0);
        // Blend border over fill
        vec3 rgb = mix(fillCol.rgb, uBorderColor.rgb, borderMix * uBorderColor.a);
        float a = max(fillCol.a, uBorderColor.a * borderMix);
        col = vec4(rgb, a);
    }
    col.a *= outerMask;
    FragColor = col;
}
)GLSL";

const char* kRadialFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform vec4 uInnerColor;
uniform vec4 uOuterColor;
out vec4 FragColor;
void main() {
    vec2 p = (vUV - vec2(0.5)) * 2.0;
    float r = clamp(length(p), 0.0, 1.0);
    float s = smoothstep(0.0, 1.0, r);
    vec4 col = mix(uInnerColor, uOuterColor, s);
    if (col.a < 0.002) discard;
    FragColor = col;
}
)GLSL";

const char* kColorVS = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec4 aColor;
uniform vec2 uLogicalSize;
out vec4 vColor;
void main() {
    vec2 ndc = vec2((aPos.x / uLogicalSize.x) * 2.0 - 1.0,
                    1.0 - (aPos.y / uLogicalSize.y) * 2.0);
    gl_Position = vec4(ndc, 0.0, 1.0);
    vColor = aColor;
}
)GLSL";

const char* kColorFS = R"GLSL(
#version 330 core
in vec4 vColor;
out vec4 FragColor;
void main() {
    FragColor = vColor;
}
)GLSL";

const char* kBlitVS = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUV;
out vec2 vUV;
void main() {
    gl_Position = vec4(aPos * 2.0 - 1.0, 0.0, 1.0);
    vUV = vec2(aUV.x, 1.0 - aUV.y); // flip Y since FBO is bottom-up
}
)GLSL";

const char* kBlitFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform sampler2D uTex;
out vec4 FragColor;
void main() {
    FragColor = texture(uTex, vec2(vUV.x, 1.0 - vUV.y));
}
)GLSL";

} // namespace

GLuint GLRenderer::compileProgram(const char* vsSrc, const char* fsSrc) {
    auto compile = [](GLenum type, const char* src) -> GLuint {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[GLRenderer] Shader compile error: %s\n", log);
            glDeleteShader(s);
            return 0;
        }
        return s;
    };
    GLuint vs = compile(GL_VERTEX_SHADER, vsSrc);
    GLuint fs = compile(GL_FRAGMENT_SHADER, fsSrc);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        std::fprintf(stderr, "[GLRenderer] Program link error: %s\n", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

bool GLRenderer::createShaders() {
    progTex_ = compileProgram(kQuadVS, kTexFS);
    progGlyph_ = compileProgram(kQuadVS, kGlyphFS);
    progRounded_ = compileProgram(kQuadVS, kRoundedFS);
    progRadial_ = compileProgram(kQuadVS, kRadialFS);
    progColor_ = compileProgram(kColorVS, kColorFS);
    progBlit_ = compileProgram(kBlitVS, kBlitFS);
    return progTex_ && progGlyph_ && progRounded_ && progRadial_ && progColor_ && progBlit_;
}

bool GLRenderer::createFBO(int w, int h) {
    if (fbo_) {
        glDeleteFramebuffers(1, &fbo_);
        fbo_ = 0;
    }
    if (fboColorTex_) {
        glDeleteTextures(1, &fboColorTex_);
        fboColorTex_ = 0;
    }
    glGenFramebuffers(1, &fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);

    glGenTextures(1, &fboColorTex_);
    glBindTexture(GL_TEXTURE_2D, fboColorTex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fboColorTex_, 0);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        std::fprintf(stderr, "[GLRenderer] FBO incomplete: 0x%x\n", status);
        return false;
    }
    return true;
}

bool GLRenderer::createOutFBO(int w, int h) {
    if (outFbo_) { glDeleteFramebuffers(1, &outFbo_); outFbo_ = 0; }
    if (outFboTex_) { glDeleteTextures(1, &outFboTex_); outFboTex_ = 0; }
    glGenFramebuffers(1, &outFbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, outFbo_);
    glGenTextures(1, &outFboTex_);
    glBindTexture(GL_TEXTURE_2D, outFboTex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outFboTex_, 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return status == GL_FRAMEBUFFER_COMPLETE;
}

bool GLRenderer::init(int outputW, int outputH) {
    outW_ = std::max(1, outputW);
    outH_ = std::max(1, outputH);

    if (!createShaders()) return false;
    if (!createFBO(LOGICAL_W, LOGICAL_H)) return false;
    if (!createOutFBO(outW_, outH_)) return false;

    const float quadVerts[] = {
        // pos      uv
        0.0f, 0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 1.0f, 0.0f,
        1.0f, 1.0f, 1.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
        1.0f, 1.0f, 1.0f, 1.0f,
        0.0f, 1.0f, 0.0f, 1.0f,
    };
    glGenVertexArrays(1, &quadVao_);
    glGenBuffers(1, &quadVbo_);
    glBindVertexArray(quadVao_);
    glBindBuffer(GL_ARRAY_BUFFER, quadVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quadVerts), quadVerts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));

    glGenVertexArrays(1, &dynVao_);
    glGenBuffers(1, &dynVbo_);
    glBindVertexArray(dynVao_);
    glBindBuffer(GL_ARRAY_BUFFER, dynVbo_);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(2 * sizeof(float)));

    glBindVertexArray(0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    return true;
}

void GLRenderer::shutdown() {
    auto delProg = [](GLuint& p) { if (p) { glDeleteProgram(p); p = 0; } };
    delProg(progTex_);
    delProg(progGlyph_);
    delProg(progRounded_);
    delProg(progRadial_);
    delProg(progColor_);
    delProg(progBlit_);
    if (quadVbo_) { glDeleteBuffers(1, &quadVbo_); quadVbo_ = 0; }
    if (quadVao_) { glDeleteVertexArrays(1, &quadVao_); quadVao_ = 0; }
    if (dynVbo_) { glDeleteBuffers(1, &dynVbo_); dynVbo_ = 0; }
    if (dynVao_) { glDeleteVertexArrays(1, &dynVao_); dynVao_ = 0; }
    if (fbo_) { glDeleteFramebuffers(1, &fbo_); fbo_ = 0; }
    if (fboColorTex_) { glDeleteTextures(1, &fboColorTex_); fboColorTex_ = 0; }
    if (outFbo_) { glDeleteFramebuffers(1, &outFbo_); outFbo_ = 0; }
    if (outFboTex_) { glDeleteTextures(1, &outFboTex_); outFboTex_ = 0; }
}

void GLRenderer::resize(int outputW, int outputH) {
    int nw = std::max(1, outputW);
    int nh = std::max(1, outputH);
    if (nw != outW_ || nh != outH_) {
        outW_ = nw;
        outH_ = nh;
        createOutFBO(outW_, outH_);
    }
}

void GLRenderer::beginFrame(Color clearColor) {
    clipStack_.clear();
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glViewport(0, 0, LOGICAL_W, LOGICAL_H);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a);
    glClear(GL_COLOR_BUFFER_BIT);
}

void GLRenderer::endFrame(bool blitToScreen) {
    glDisable(GL_SCISSOR_TEST);

    // 1. Always render exact 16:9 aspect-ratio stretched output into outFbo_ (outW_ x outH_)
    glBindFramebuffer(GL_FRAMEBUFFER, outFbo_);
    glViewport(0, 0, outW_, outH_);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    const double targetAspect = 16.0 / 9.0;
    const double winAspect = static_cast<double>(outW_) / static_cast<double>(outH_);
    int vpW = outW_, vpH = outH_, vpX = 0, vpY = 0;
    if (winAspect >= targetAspect) {
        vpH = outH_;
        vpW = static_cast<int>(std::llround(outH_ * targetAspect));
        vpX = (outW_ - vpW) / 2;
        vpY = 0;
    } else {
        vpW = outW_;
        vpH = static_cast<int>(std::llround(outW_ / targetAspect));
        vpX = 0;
        vpY = (outH_ - vpH) / 2;
    }
    glViewport(vpX, vpY, vpW, vpH);
    glDisable(GL_BLEND);
    glUseProgram(progBlit_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, fboColorTex_);
    glUniform1i(glGetUniformLocation(progBlit_, "uTex"), 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
    glEnable(GL_BLEND);

    // 2. Blit outFbo_ to default window framebuffer if visible
    if (blitToScreen) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, outFbo_);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, outW_, outH_, 0, 0, outW_, outH_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

bool GLRenderer::readbackRGBA(std::vector<uint8_t>& outRgba, int& outW, int& outH) {
    outW = outW_;
    outH = outH_;
    outRgba.resize(static_cast<size_t>(outW) * outH * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, outFbo_);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, outW, outH, GL_RGBA, GL_UNSIGNED_BYTE, outRgba.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    // Flip vertically (OpenGL bottom-up -> top-down PNG/NDI/FFmpeg)
    const size_t stride = static_cast<size_t>(outW) * 4;
    std::vector<uint8_t> row(stride);
    for (int y = 0; y < outH / 2; ++y) {
        uint8_t* a = outRgba.data() + y * stride;
        uint8_t* b = outRgba.data() + (outH - 1 - y) * stride;
        std::memcpy(row.data(), a, stride);
        std::memcpy(a, b, stride);
        std::memcpy(b, row.data(), stride);
    }
    return true;
}

bool GLRenderer::saveScreenshotPng(const std::string& path) {
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    if (!readbackRGBA(rgba, w, h)) return false;

    FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) { std::fclose(fp); return false; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_write_struct(&png, nullptr); std::fclose(fp); return false; }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        std::fclose(fp);
        return false;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<png_bytep> rows(h);
    for (int y = 0; y < h; ++y) rows[y] = rgba.data() + static_cast<size_t>(y) * w * 4;
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    std::fclose(fp);
    return true;
}

void GLRenderer::applyClip() {
    if (clipStack_.empty()) {
        glDisable(GL_SCISSOR_TEST);
        return;
    }
    Rect r = clipStack_.back();
    int sx = std::max(0, static_cast<int>(std::floor(r.x)));
    int syTop = std::max(0, static_cast<int>(std::floor(r.y)));
    int ex = std::min(LOGICAL_W, static_cast<int>(std::ceil(r.x + r.w)));
    int eyTop = std::min(LOGICAL_H, static_cast<int>(std::ceil(r.y + r.h)));
    int sw = std::max(0, ex - sx);
    int sh = std::max(0, eyTop - syTop);
    int syGl = LOGICAL_H - eyTop;
    glEnable(GL_SCISSOR_TEST);
    glScissor(sx, syGl, sw, sh);
}

void GLRenderer::pushClip(float x, float y, float w, float h) {
    Rect r{x, y, w, h};
    if (!clipStack_.empty()) {
        Rect p = clipStack_.back();
        float x0 = std::max(p.x, r.x);
        float y0 = std::max(p.y, r.y);
        float x1 = std::min(p.x + p.w, r.x + r.w);
        float y1 = std::min(p.y + p.h, r.y + r.h);
        r = {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
    }
    clipStack_.push_back(r);
    applyClip();
}

void GLRenderer::popClip() {
    if (!clipStack_.empty()) clipStack_.pop_back();
    applyClip();
}

void GLRenderer::drawRect(float x, float y, float w, float h, Color color) {
    drawGradientRect(x, y, w, h, color, color, color, color);
}

void GLRenderer::drawGradientRect(float x, float y, float w, float h,
                                  Color cTL, Color cTR, Color cBL, Color cBR) {
    if (w <= 0 || h <= 0) return;
    const float verts[] = {
        x,     y,     cTL.r, cTL.g, cTL.b, cTL.a,
        x + w, y,     cTR.r, cTR.g, cTR.b, cTR.a,
        x + w, y + h, cBR.r, cBR.g, cBR.b, cBR.a,
        x,     y,     cTL.r, cTL.g, cTL.b, cTL.a,
        x + w, y + h, cBR.r, cBR.g, cBR.b, cBR.a,
        x,     y + h, cBL.r, cBL.g, cBL.b, cBL.a,
    };
    glUseProgram(progColor_);
    glUniform2f(glGetUniformLocation(progColor_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glBindVertexArray(dynVao_);
    glBindBuffer(GL_ARRAY_BUFFER, dynVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawRoundedRect(float x, float y, float w, float h, float radius,
                                 Color fillTop, Color fillBot,
                                 float borderWidth, Color borderColor,
                                 bool horizontalGrad) {
    if (w <= 0 || h <= 0) return;
    glUseProgram(progRounded_);
    glUniform2f(glGetUniformLocation(progRounded_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progRounded_, "uRect"), x, y, w, h);
    glUniform4f(glGetUniformLocation(progRounded_, "uUV"), 0, 0, 1, 1);
    glUniform2f(glGetUniformLocation(progRounded_, "uSize"), w, h);
    glUniform1f(glGetUniformLocation(progRounded_, "uRadius"), radius);
    glUniform4f(glGetUniformLocation(progRounded_, "uFillTop"), fillTop.r, fillTop.g, fillTop.b, fillTop.a);
    glUniform4f(glGetUniformLocation(progRounded_, "uFillBot"), fillBot.r, fillBot.g, fillBot.b, fillBot.a);
    glUniform1f(glGetUniformLocation(progRounded_, "uBorderWidth"), borderWidth);
    glUniform4f(glGetUniformLocation(progRounded_, "uBorderColor"), borderColor.r, borderColor.g, borderColor.b, borderColor.a);
    glUniform1i(glGetUniformLocation(progRounded_, "uHorizontal"), horizontalGrad ? 1 : 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawGlassOverlay(float x, float y, float w, float h, float radius,
                                  float timeSec, float alpha, bool severe) {
    if (alpha <= 0.01f) return;
    // Breathing perimeter border glow (boxPerimeterGlow / severeBoxPulse)
    float pulse = 0.5f + 0.5f * std::sin(timeSec * (severe ? 2.5f : 1.05f));
    Color borderCol = severe
        ? Color::rgba(1.0f, 0.25f, 0.25f, (0.35f + 0.45f * pulse) * alpha)
        : Color::rgba(0.0f, 0.88f, 1.0f, (0.20f + 0.28f * pulse) * alpha);
    drawRoundedRect(x, y, w, h, radius, Color::rgba(0,0,0,0), Color::rgba(0,0,0,0),
                    2.0f, borderCol);

    // Traveling specular beam along top edge (borderShineSweep 6s cycle)
    float cycle = std::fmod(timeSec, 6.0f) / 6.0f;
    // Cubic ease-in-out
    float eased = cycle < 0.5f ? 4.0f * cycle * cycle * cycle
                               : 1.0f - std::pow(-2.0f * cycle + 2.0f, 3.0f) / 2.0f;
    float beamW = w * 0.40f;
    float beamX = x + (-0.45f + 1.60f * eased) * w;

    pushClip(x + 2, y, w - 4, 6.0f);
    Color edge0 = Color::rgba(severe ? 1.0f : 0.0f, severe ? 0.3f : 0.85f, severe ? 0.3f : 1.0f, 0.0f);
    Color mid   = Color::rgba(1.0f, 1.0f, 1.0f, 0.85f * alpha);
    drawGradientRect(beamX, y, beamW * 0.5f, 3.5f, edge0, mid, edge0, mid);
    drawGradientRect(beamX + beamW * 0.5f, y, beamW * 0.5f, 3.5f, mid, edge0, mid, edge0);
    popClip();
}

void GLRenderer::drawRadialGlow(float cx, float cy, float rx, float ry, Color innerColor, Color outerColor) {
    if (rx <= 0 || ry <= 0) return;
    glUseProgram(progRadial_);
    glUniform2f(glGetUniformLocation(progRadial_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progRadial_, "uRect"), cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
    glUniform4f(glGetUniformLocation(progRadial_, "uUV"), 0, 0, 1, 1);
    glUniform4f(glGetUniformLocation(progRadial_, "uInnerColor"), innerColor.r, innerColor.g, innerColor.b, innerColor.a);
    glUniform4f(glGetUniformLocation(progRadial_, "uOuterColor"), outerColor.r, outerColor.g, outerColor.b, outerColor.a);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawTexture(GLuint tex, float x, float y, float w, float h,
                             Color tint, float u0, float v0, float u1, float v1,
                             float cornerRadius) {
    if (!tex || w <= 0 || h <= 0 || tint.a <= 0.001f) return;
    glUseProgram(progTex_);
    glUniform2f(glGetUniformLocation(progTex_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progTex_, "uRect"), x, y, w, h);
    glUniform4f(glGetUniformLocation(progTex_, "uUV"), u0, v0, u1, v1);
    glUniform4f(glGetUniformLocation(progTex_, "uTint"), tint.r, tint.g, tint.b, tint.a);
    glUniform2f(glGetUniformLocation(progTex_, "uSize"), w, h);
    glUniform1f(glGetUniformLocation(progTex_, "uRadius"), cornerRadius);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(glGetUniformLocation(progTex_, "uTex"), 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawTextureRotated(GLuint tex, float cx, float cy, float w, float h, float angleRad, Color tint) {
    // Simple rotated quad via CPU rotation isn't needed with progTex unless we draw custom vertices;
    // For wind arrows we draw crisp vector arrows via drawFilledPolygon/drawPolyline!
    // Fallback to axis-aligned drawTexture when angle is ~0.
    drawTexture(tex, cx - w * 0.5f, cy - h * 0.5f, w, h, tint);
}

void GLRenderer::drawGlyphQuad(GLuint atlasTex, float x, float y, float w, float h,
                               float u0, float v0, float u1, float v1, Color color) {
    if (!atlasTex || w <= 0 || h <= 0 || color.a <= 0.001f) return;
    glUseProgram(progGlyph_);
    glUniform2f(glGetUniformLocation(progGlyph_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progGlyph_, "uRect"), x, y, w, h);
    glUniform4f(glGetUniformLocation(progGlyph_, "uUV"), u0, v0, u1, v1);
    glUniform4f(glGetUniformLocation(progGlyph_, "uColor"), color.r, color.g, color.b, color.a);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlasTex);
    glUniform1i(glGetUniformLocation(progGlyph_, "uTex"), 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawLine(float x0, float y0, float x1, float y1, float width, Color color) {
    float dx = x1 - x0;
    float dy = y1 - y0;
    float len = std::hypot(dx, dy);
    if (len < 0.001f) return;
    float nx = -dy / len * (width * 0.5f);
    float ny =  dx / len * (width * 0.5f);

    const float verts[] = {
        x0 + nx, y0 + ny, color.r, color.g, color.b, color.a,
        x1 + nx, y1 + ny, color.r, color.g, color.b, color.a,
        x1 - nx, y1 - ny, color.r, color.g, color.b, color.a,
        x0 + nx, y0 + ny, color.r, color.g, color.b, color.a,
        x1 - nx, y1 - ny, color.r, color.g, color.b, color.a,
        x0 - nx, y0 - ny, color.r, color.g, color.b, color.a,
    };
    glUseProgram(progColor_);
    glUniform2f(glGetUniformLocation(progColor_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glBindVertexArray(dynVao_);
    glBindBuffer(GL_ARRAY_BUFFER, dynVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawPolyline(const std::vector<Vec2>& pts, float width, Color color, bool closed) {
    if (pts.size() < 2) return;
    std::vector<float> verts;
    const size_t segs = closed ? pts.size() : pts.size() - 1;
    verts.reserve(segs * 36);
    for (size_t i = 0; i < segs; ++i) {
        Vec2 a = pts[i];
        Vec2 b = pts[(i + 1) % pts.size()];
        float dx = b.x - a.x;
        float dy = b.y - a.y;
        float len = std::hypot(dx, dy);
        if (len < 0.001f) continue;
        float nx = -dy / len * (width * 0.5f);
        float ny =  dx / len * (width * 0.5f);
        auto push = [&](float px, float py) {
            verts.push_back(px); verts.push_back(py);
            verts.push_back(color.r); verts.push_back(color.g);
            verts.push_back(color.b); verts.push_back(color.a);
        };
        push(a.x + nx, a.y + ny);
        push(b.x + nx, b.y + ny);
        push(b.x - nx, b.y - ny);
        push(a.x + nx, a.y + ny);
        push(b.x - nx, b.y - ny);
        push(a.x - nx, a.y - ny);
    }
    if (verts.empty()) return;
    glUseProgram(progColor_);
    glUniform2f(glGetUniformLocation(progColor_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glBindVertexArray(dynVao_);
    glBindBuffer(GL_ARRAY_BUFFER, dynVbo_);
    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts.size() / 6));
    glBindVertexArray(0);
}

void GLRenderer::drawFilledPolygon(const std::vector<Vec2>& pts, Color color) {
    if (pts.size() < 3) return;
    // Fan from centroid (works well for convex/near-convex alert polygons and arrow heads)
    float cx = 0, cy = 0;
    for (const auto& p : pts) { cx += p.x; cy += p.y; }
    cx /= pts.size();
    cy /= pts.size();

    std::vector<float> verts;
    verts.reserve(pts.size() * 18);
    auto push = [&](float px, float py) {
        verts.push_back(px); verts.push_back(py);
        verts.push_back(color.r); verts.push_back(color.g);
        verts.push_back(color.b); verts.push_back(color.a);
    };
    for (size_t i = 0; i < pts.size(); ++i) {
        Vec2 a = pts[i];
        Vec2 b = pts[(i + 1) % pts.size()];
        push(cx, cy);
        push(a.x, a.y);
        push(b.x, b.y);
    }
    glUseProgram(progColor_);
    glUniform2f(glGetUniformLocation(progColor_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glBindVertexArray(dynVao_);
    glBindBuffer(GL_ARRAY_BUFFER, dynVbo_);
    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts.size() / 6));
    glBindVertexArray(0);
}

void GLRenderer::drawCircle(float cx, float cy, float radius, Color fillColor,
                            float borderWidth, Color borderColor) {
    drawRoundedRect(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f, radius,
                    fillColor, fillColor, borderWidth, borderColor);
}

GLuint GLRenderer::createTextureRGBA(int w, int h, const uint8_t* rgba, bool linear, bool clamp) {
    if (w <= 0 || h <= 0) return 0;
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, linear ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, clamp ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, clamp ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

void GLRenderer::updateTextureRGBA(GLuint tex, int w, int h, const uint8_t* rgba) {
    if (!tex || !rgba || w <= 0 || h <= 0) return;
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void GLRenderer::destroyTexture(GLuint& tex) {
    if (tex) {
        glDeleteTextures(1, &tex);
        tex = 0;
    }
}

#include "gl_renderer.hpp"
#include <png.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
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

const char* kGlyphBatchVS = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in vec4 aColor;
uniform vec2 uLogicalSize;
out vec2 vUV;
out vec4 vColor;
void main() {
    vec2 ndc = vec2((aPos.x / uLogicalSize.x) * 2.0 - 1.0,
                    1.0 - (aPos.y / uLogicalSize.y) * 2.0);
    gl_Position = vec4(ndc, 0.0, 1.0);
    vUV = aUV;
    vColor = aColor;
}
)GLSL";

const char* kGlyphBatchFS = R"GLSL(
#version 330 core
in vec2 vUV;
in vec4 vColor;
uniform sampler2D uTex;
out vec4 FragColor;
void main() {
    float a = texture(uTex, vUV).r;
    float outA = a * vColor.a;
    if (outA < 0.002) discard;
    FragColor = vec4(vColor.rgb, outA);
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
uniform int uFlipY;
out vec4 FragColor;
void main() {
    vec2 uv = (uFlipY != 0) ? vec2(vUV.x, vUV.y) : vec2(vUV.x, 1.0 - vUV.y);
    vec4 col = texture(uTex, uv);
    // Subtle studio filmic vignette at extreme frame corners (~6% edge depth)
    vec2 centered = (uv - 0.5) * vec2(1.12, 1.0);
    float vig = 1.0 - smoothstep(0.58, 1.08, length(centered)) * 0.08;
    FragColor = vec4(col.rgb * vig, col.a);
}
)GLSL";

// GPU BT.709 limited-range RGBA -> packed UYVY422 ([U, Y0, V, Y1]) converter
const char* kUyvyFS = R"GLSL(
#version 330 core
uniform sampler2D uTex;
uniform int uSrcWidth;
out vec4 FragColor;
void main() {
    int x0 = int(gl_FragCoord.x) * 2;
    int x1 = min(x0 + 1, uSrcWidth - 1);
    int y  = int(gl_FragCoord.y);
    vec3 p0 = texelFetch(uTex, ivec2(x0, y), 0).rgb;
    vec3 p1 = texelFetch(uTex, ivec2(x1, y), 0).rgb;
    // BT.709 studio-swing (limited range 16..235 / 16..240)
    float y0 = 16.0 / 255.0 + dot(p0, vec3(0.182586, 0.614231, 0.062007));
    float y1 = 16.0 / 255.0 + dot(p1, vec3(0.182586, 0.614231, 0.062007));
    vec3 avg = 0.5 * (p0 + p1);
    float u  = 128.0 / 255.0 + dot(avg, vec3(-0.100644, -0.338572, 0.439216));
    float v  = 128.0 / 255.0 + dot(avg, vec3(0.439216, -0.398942, -0.040274));
    FragColor = clamp(vec4(u, y0, v, y1), 0.0, 1.0);
}
)GLSL";

// Broadcast 2026 Sapphire Glass Overlay Shader:
// Single-pass Fresnel top bevel, diagonal satin specular sweep, breathing perimeter glow,
// and traveling perimeter corner glint (all clipped cleanly to exact rounded box SDF).
const char* kGlassFS = R"GLSL(
#version 330 core
in vec2 vLocalPx;
uniform vec2 uSize;
uniform float uRadius;
uniform float uTime;
uniform float uAlpha;
uniform int uSevere;
out vec4 FragColor;

float roundedBoxSDF(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main() {
    vec2 halfSize = uSize * 0.5;
    float r = min(uRadius, min(halfSize.x, halfSize.y));
    vec2 rel = vLocalPx - halfSize;
    float d = roundedBoxSDF(rel, halfSize, r);
    float inside = 1.0 - smoothstep(-0.75, 0.75, d);
    if (inside < 0.002) discard;

    vec2 uv = vLocalPx / max(uSize, vec2(1.0));
    vec3 accent = (uSevere != 0) ? vec3(1.0, 0.28, 0.28) : vec3(0.18, 0.88, 1.0);
    vec3 warmWhite = vec3(0.94, 0.98, 1.0);

    vec3 outRgb = vec3(0.0);
    float outA = 0.0;

    // 1. Subtle inner top Fresnel glass highlight (top 18% fades out cleanly)
    float topGrad = pow(clamp(1.0 - uv.y / 0.16, 0.0, 1.0), 2.4);
    float topRim = smoothstep(-2.4, -0.3, d) * clamp(1.0 - uv.y * 5.0, 0.0, 1.0);
    outRgb += mix(accent, warmWhite, 0.65) * (topGrad * 0.055 + topRim * 0.32);
    outA = max(outA, topGrad * 0.055 + topRim * 0.32);

    // 2. Sleek diagonal satin sheen sweep across the entire glass panel (8.5s period)
    float cycle = fract(uTime / 8.5);
    float sweepPos = -0.35 + cycle * 1.95;
    float diag = uv.x * 0.78 + uv.y * 0.22;
    float sheen = exp(-pow((diag - sweepPos) / 0.075, 2.0));
    float sheenCore = exp(-pow((diag - sweepPos) / 0.022, 2.0));
    float sheenMask = smoothstep(0.0, 0.12, cycle) * (1.0 - smoothstep(0.82, 1.0, cycle));
    float sheenVal = (sheen * 0.042 + sheenCore * 0.032) * sheenMask;
    outRgb += mix(accent, vec3(1.0), 0.75) * sheenVal;
    outA = max(outA, sheenVal * 1.35);

    // 3. Breathing outer rim + traveling specular edge highlight around perimeter
    float pulse = 0.5 + 0.5 * sin(uTime * (uSevere != 0 ? 2.6 : 1.15));
    float borderBand = (1.0 - smoothstep(0.0, 1.8, abs(d + 1.1)));
    float baseBorderA = (uSevere != 0 ? (0.34 + 0.38 * pulse) : (0.18 + 0.22 * pulse));

    // Traveling glint along top edge
    float edgeCycle = fract(uTime / 5.5);
    float eased = (edgeCycle < 0.5)
        ? 4.0 * edgeCycle * edgeCycle * edgeCycle
        : 1.0 - pow(-2.0 * edgeCycle + 2.0, 3.0) * 0.5;
    float glintX = -0.25 + 1.50 * eased;
    float topGlint = exp(-pow((uv.x - glintX) / 0.13, 2.0)) * clamp(1.0 - uv.y * 10.0, 0.0, 1.0);
    // Subtle opposite-phase bottom rim glint
    float botGlint = exp(-pow((uv.x - (1.0 - glintX)) / 0.16, 2.0)) * clamp((uv.y - 0.88) * 10.0, 0.0, 1.0) * 0.55;

    float rimStrength = borderBand * (baseBorderA + topGlint * 0.72 + botGlint * 0.35);
    vec3 rimColor = mix(accent, vec3(1.0), clamp(topGlint * 0.85, 0.0, 1.0));
    outRgb += rimColor * rimStrength;
    outA = max(outA, rimStrength);

    // 4. Ultra-subtle bottom edge dark inner grounding (adds physical glass thickness)
    float botDepth = smoothstep(-2.0, 0.0, d) * clamp((uv.y - 0.90) * 10.0, 0.0, 1.0) * 0.12;
    outA = clamp((outA + botDepth) * inside * uAlpha, 0.0, 1.0);
    if (outA < 0.002) discard;
    FragColor = vec4(clamp(outRgb / max(outA / (inside * uAlpha), 0.001), 0.0, 1.0), outA);
}
)GLSL";

// Soft SDF Drop Shadow Shader for floating broadcast glass panels
const char* kShadowFS = R"GLSL(
#version 330 core
in vec2 vLocalPx;
uniform vec2 uSize;      // total quad size including spread padding
uniform vec2 uBoxSize;   // inner box w, h
uniform float uRadius;
uniform float uSpread;
uniform float uAlpha;
out vec4 FragColor;

float roundedBoxSDF(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main() {
    vec2 p = vLocalPx - uSize * 0.5;
    vec2 halfBox = uBoxSize * 0.5;
    float r = min(uRadius, min(halfBox.x, halfBox.y));
    float d = roundedBoxSDF(p, halfBox, r);
    // Smooth Gaussian-like falloff outside box, soft fade inside so transparent boxes stay clean
    float sigma = max(uSpread * 0.45, 2.0);
    float falloff = (d <= 0.0) ? 0.55 : exp(-(d * d) / (2.0 * sigma * sigma));
    float a = falloff * uAlpha;
    if (a < 0.002) discard;
    FragColor = vec4(0.01, 0.04, 0.10, a);
}
)GLSL";

// Live Broadcast Atmospheric Studio Backdrop Shader
// Layered softly over domestic.png to give subtle volumetric depth, drifting light shafts,
// and live weather-reactive color temperature without altering layout or text contrast.
const char* kBackdropFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform float uTime;
uniform int uMood;   // 0=Clear/Sun, 1=Default/Cloud, 2=Rain, 3=Snow, 4=Severe
uniform float uAlpha;
out vec4 FragColor;

void main() {
    vec2 uv = vUV;
    float t = uTime;

    // Color palette per live weather mood
    vec3 colA, colB;
    if (uMood == 0) {
        // Clear / Sunny: deep broadcast sapphire + subtle warm amber-gold upper light
        colA = vec3(0.08, 0.65, 1.00);
        colB = vec3(1.00, 0.78, 0.30);
    } else if (uMood == 2) {
        // Rain / Overcast: rich studio teal + cool storm blue
        colA = vec3(0.00, 0.72, 0.90);
        colB = vec3(0.22, 0.46, 0.95);
    } else if (uMood == 3) {
        // Snow / Winter: crisp glacial cyan + frost white-violet
        colA = vec3(0.20, 0.85, 1.00);
        colB = vec3(0.68, 0.84, 1.00);
    } else if (uMood == 4) {
        // Severe / Bulletin: broadcast crimson + deep ruby pulse
        colA = vec3(0.95, 0.18, 0.22);
        colB = vec3(0.75, 0.10, 0.32);
    } else {
        // Default 2026 Sapphire broadcast aura
        colA = vec3(0.00, 0.78, 1.00);
        colB = vec3(0.18, 0.48, 1.00);
    }

    // 1. Slow volumetric aurora wave across upper third
    float w1 = sin(uv.x * 3.8 + t * 0.22 + sin(uv.y * 2.4 - t * 0.14)) * 0.5 + 0.5;
    float w2 = sin(uv.x * 6.2 - t * 0.18 + uv.y * 3.1) * 0.5 + 0.5;
    float auroraBand = exp(-pow((uv.y - 0.22 - 0.06 * sin(uv.x * 3.0 + t * 0.16)) / 0.26, 2.0));
    float aurora = auroraBand * (0.55 * w1 + 0.45 * w2);

    // 2. Soft diagonal studio light shafts drifting slowly
    float shaftCoord = uv.x * 2.8 + uv.y * 0.95 - t * 0.055;
    float shafts = pow(0.5 + 0.5 * sin(shaftCoord * 3.14159), 4.0) * (1.0 - uv.y * 0.85);
    float shafts2 = pow(0.5 + 0.5 * sin((uv.x * 4.4 + uv.y * 1.15 + t * 0.038) * 3.14159), 5.0) * (1.0 - uv.y * 0.9);

    // 3. Drifting atmospheric glow orb (top-right / top-left gentle motion)
    vec2 orb1 = vec2(0.50 + 0.24 * sin(t * 0.13), 0.22 + 0.06 * cos(t * 0.17));
    vec2 orb2 = vec2(0.22 + 0.16 * cos(t * 0.11), 0.72 + 0.08 * sin(t * 0.15));
    float d1 = exp(-dot((uv - orb1) * vec2(1.4, 1.0), (uv - orb1) * vec2(1.4, 1.0)) * 5.2);
    float d2 = exp(-dot((uv - orb2) * vec2(1.5, 1.0), (uv - orb2) * vec2(1.5, 1.0)) * 6.5);

    // 4. Crisp architectural broadcast horizon shimmer near header line
    float headerGlow = exp(-pow((uv.y - 0.145) / 0.045, 2.0)) * (0.55 + 0.45 * sin(uv.x * 2.4 - t * 0.35));

    vec3 rgb = colA * (aurora * 0.52 + shafts * 0.20 + d1 * 0.45 + headerGlow * 0.28)
             + colB * (shafts2 * 0.18 + d2 * 0.36 + (uMood == 0 ? d1 * 0.35 : 0.0));

    float intensity = (uMood == 4 ? 0.18 : 0.135) * uAlpha;
    float outA = clamp(length(rgb) * intensity, 0.0, 0.24 * uAlpha);
    if (outA < 0.002) discard;
    FragColor = vec4(clamp(rgb, 0.0, 1.0), outA);
}
)GLSL";

// Soft Map / Broadcast Edge Vignette Shader
const char* kVignetteFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform float uStrength;
out vec4 FragColor;
void main() {
    vec2 p = (vUV - 0.5) * 2.0;
    float r = length(p * vec2(0.95, 1.05));
    float v = smoothstep(0.55, 1.38, r) * uStrength;
    if (v < 0.002) discard;
    FragColor = vec4(0.01, 0.03, 0.08, clamp(v, 0.0, 0.75));
}
)GLSL";

// =============================================================================
// HORIZON 2027 RDNA OpenGL 2D & 3D Broadcast Shaders (GLSL 330 Core)
// =============================================================================

// 1. Volumetric FBM Atmospheric Horizon Backdrop (preserves #0B253A + #38BDF8 / #E11D48)
const char* kHorizonBgFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform float uTime;
uniform int uMood;   // 0=Clear/Sun, 1=Cloud/Default, 2=Rain, 3=Snow, 4=Severe
uniform float uAlpha;
out vec4 FragColor;

float hash21(vec2 p) {
    p = fract(p * vec2(234.34, 435.345));
    p += dot(p, p + 34.23);
    return fract(p.x * p.y);
}

float vnoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + vec2(1.0, 0.0));
    float c = hash21(i + vec2(0.0, 1.0));
    float d = hash21(i + vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

float fbm(vec2 p) {
    float v = 0.0;
    float amp = 0.55;
    mat2 rot = mat2(0.80, 0.60, -0.60, 0.80);
    for (int i = 0; i < 3; ++i) {
        v += amp * vnoise(p);
        p = rot * p * 2.03 + vec2(1.7, 9.2);
        amp *= 0.5;
    }
    return v;
}

void main() {
    vec2 uv = vUV;
    float t = uTime;

    // Exact Horizon 2027 Navy base #0B253A
    vec3 navy = vec3(11.0 / 255.0, 37.0 / 255.0, 58.0 / 255.0);
    vec3 sky  = vec3(56.0 / 255.0, 189.0 / 255.0, 248.0 / 255.0);
    vec3 rose = vec3(225.0 / 255.0, 29.0 / 255.0, 72.0 / 255.0);

    vec3 primaryGlow = sky;
    vec3 secondaryGlow = vec3(0.08, 0.52, 0.90);
    if (uMood == 0) {
        // Sunny: keep Horizon sky glow + subtle warm horizon gold
        primaryGlow = mix(sky, vec3(1.00, 0.80, 0.36), 0.34);
        secondaryGlow = sky;
    } else if (uMood == 2) {
        // Rain: cooler deep cyan-teal storm atmosphere
        primaryGlow = vec3(0.10, 0.72, 0.92);
        secondaryGlow = vec3(0.12, 0.38, 0.78);
    } else if (uMood == 3) {
        // Snow: crisp glacial ice blue
        primaryGlow = vec3(0.45, 0.84, 1.00);
        secondaryGlow = vec3(0.76, 0.88, 1.00);
    } else if (uMood == 4) {
        // Severe / Bulletin: exact Horizon rose #E11D48
        primaryGlow = rose;
        secondaryGlow = vec3(0.65, 0.08, 0.25);
    }

    // Preserved Horizon 2027 upper-right & lower-left radial anchor glows (gently breathing)
    float breathe = 0.92 + 0.08 * sin(t * 0.45);
    vec2 p1 = (uv - vec2(0.81 + 0.025 * sin(t * 0.14), 0.17 + 0.02 * cos(t * 0.18))) / vec2(0.74, 0.78);
    vec2 p2 = (uv - vec2(0.08 + 0.02 * cos(t * 0.12), 0.84 + 0.02 * sin(t * 0.16))) / vec2(0.54, 0.60);
    float g1 = exp(-dot(p1, p1) * 1.9) * 0.36 * breathe;
    float g2 = exp(-dot(p2, p2) * 2.1) * 0.19 * breathe;

    // 4-octave FBM volumetric aurora/cloud ribbons across the mid-upper studio depth
    vec2 fuv = vec2(uv.x * 3.1 + t * 0.032, uv.y * 2.2 - t * 0.015);
    float n1 = fbm(fuv);
    float n2 = fbm(fuv * 1.35 + vec2(n1 * 0.9 - t * 0.024, n1 * 0.6));
    float ribbonBand = exp(-pow((uv.y - (0.34 + 0.06 * sin(uv.x * 2.6 + t * 0.14))) / 0.32, 2.0));
    float aurora = smoothstep(0.32, 0.82, n2) * ribbonBand * (uMood == 4 ? 0.22 : 0.18);

    // Subtle drifting diagonal crepuscular studio light shafts
    float shaftCoord = uv.x * 2.6 + uv.y * 0.78 - t * 0.038;
    float shafts = pow(max(0.0, 0.5 + 0.5 * sin(shaftCoord * 3.14159)), 6.0) * (1.0 - uv.y * 0.78) * 0.085;
    float shafts2 = pow(max(0.0, 0.5 + 0.5 * sin((uv.x * 4.2 + uv.y * 0.92 + t * 0.026) * 3.14159)), 7.0) * (1.0 - uv.y * 0.85) * 0.055;

    // Subtle distant horizon glow line (sits right beneath header zone, gives cinematic depth)
    float horizonLine = exp(-pow((uv.y - 0.64) / 0.18, 2.0)) * 0.075 * (0.7 + 0.3 * n1);

    vec3 col = navy;
    col += primaryGlow * (g1 + aurora * 0.85 + shafts + horizonLine * 0.8);
    col += secondaryGlow * (g2 + shafts2 + aurora * 0.35 + horizonLine * 0.4);

    // Subtle studio pulse on severe bulletins
    if (uMood == 4) {
        float alertPulse = 0.5 + 0.5 * sin(t * 2.2);
        col += rose * (0.045 * alertPulse * (1.0 - uv.y * 0.5));
    }

    // Subtle anti-banding dither (prevents 8-bit gradient banding on dark navy)
    float dither = (hash21(gl_FragCoord.xy + fract(t) * 100.0) - 0.5) * (1.2 / 255.0);
    col = clamp(col + dither, 0.0, 1.0);
    FragColor = vec4(col, uAlpha);
}
)GLSL";

// 2. True 3D Perspective Mesh Shader (Horizon Barometric Wave Grid + Rotating Orbital Globe)
const char* k3DMeshVS = R"GLSL(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aMeta; // u, v (or lat/kind)
uniform mat4 uMVP;
uniform float uTime;
uniform float uWaveAmp;
uniform int uMood;
out float vDepth;
out float vCrest;
out float vFade;
void main() {
    vec3 p = aPos;
    float crest = 0.0;
    if (uWaveAmp > 0.0001) {
        float freq = (uMood == 2 || uMood == 4) ? 2.6 : 1.7;
        float speed = (uMood == 2 || uMood == 4) ? 1.05 : 0.58;
        float w1 = sin(p.x * freq + uTime * speed) * cos(p.z * 1.45 - uTime * speed * 0.72);
        float w2 = sin((p.x * 0.9 - p.z * 1.8) * 1.35 + uTime * speed * 0.45) * 0.55;
        float wave = w1 + w2;
        p.y += wave * uWaveAmp;
        crest = clamp(wave * 0.45 + 0.5, 0.0, 1.0);
        // Smooth edge & horizon fade
        float edgeX = 1.0 - smoothstep(0.55, 1.0, abs(aMeta.x * 2.0 - 1.0));
        float edgeZ = smoothstep(0.0, 0.16, aMeta.y) * (1.0 - smoothstep(0.58, 1.0, aMeta.y));
        vFade = edgeX * edgeZ;
    } else {
        // Globe / orbital ring: meta.x = 1.0 for orbital ring, 0.0 for sphere arc
        vFade = (aMeta.x > 0.5) ? 1.0 : 0.78;
        crest = aMeta.y;
    }
    vec4 clipPos = uMVP * vec4(p, 1.0);
    gl_Position = clipPos;
    vDepth = clipPos.w;
    vCrest = crest;
}
)GLSL";

const char* k3DMeshFS = R"GLSL(
#version 330 core
in float vDepth;
in float vCrest;
in float vFade;
uniform vec4 uColor;
uniform vec3 uCrestColor;
uniform float uNearZ;
uniform float uFarZ;
out vec4 FragColor;
void main() {
    float depthNorm = 1.0 - clamp((vDepth - uNearZ) / max(uFarZ - uNearZ, 0.001), 0.0, 1.0);
    float depthAlpha = mix(0.22, 1.0, depthNorm * depthNorm);
    vec3 col = mix(uColor.rgb, uCrestColor, vCrest * 0.65);
    float a = uColor.a * vFade * depthAlpha * (0.62 + 0.38 * vCrest);
    if (a < 0.004) discard;
    FragColor = vec4(col, a);
}
)GLSL";

// 3. True 3D Perspective Billboard Particle Shader (Depth-of-Field Bokeh + Weather Sprites)
const char* k3DParticleVS = R"GLSL(
#version 330 core
layout(location = 0) in vec3 aWorldPos;
layout(location = 1) in vec2 aCorner;   // -1..1
layout(location = 2) in vec4 aParams;   // size, phase, speed, kind
uniform mat4 uVP;
uniform float uTime;
uniform int uMood;
uniform float uAspect;
out vec2 vLocal;
out float vTwinkle;
out float vKind;
out float vDepthFade;
void main() {
    float t = uTime * aParams.z;
    vec3 wp = aWorldPos;
    float tilt = 0.0;
    vec2 stretch = vec2(1.0);

    if (uMood == 2) {
        // Rain: sleek falling tilted streaks
        wp.y = mod(wp.y - t * 2.4 + 2.2, 4.4) - 2.2;
        wp.x = mod(wp.x - t * 0.35 + 3.4, 6.8) - 3.4;
        stretch = vec2(0.18, 2.8);
        tilt = 0.16;
    } else if (uMood == 3) {
        // Snow: gentle drifting crystalline flakes
        wp.y = mod(wp.y - t * 0.38 + 2.1, 4.2) - 2.1;
        wp.x += sin(t * 0.9 + aParams.y) * 0.24;
    } else if (uMood == 4) {
        // Severe / Bulletin: rising alert sparks
        wp.y = mod(wp.y + t * 0.48 + 2.0, 4.0) - 2.0;
        wp.x += sin(t * 1.1 + aParams.y) * 0.18;
    } else {
        // Clear / Cloud: serene floating studio bokeh
        wp.x += sin(t * 0.32 + aParams.y) * 0.28;
        wp.y += cos(t * 0.26 + aParams.y * 1.3) * 0.18;
        wp.z += sin(t * 0.18 + aParams.y * 0.7) * 0.12;
    }

    vec4 clip = uVP * vec4(wp, 1.0);
    float c = cos(tilt), s = sin(tilt);
    vec2 offset = aCorner * stretch * aParams.x;
    offset = vec2(offset.x * c - offset.y * s, offset.x * s + offset.y * c);
    clip.x += offset.x / max(uAspect, 0.5);
    clip.y += offset.y;

    gl_Position = clip;
    vLocal = aCorner;
    vTwinkle = 0.55 + 0.45 * sin(uTime * (uMood == 4 ? 2.8 : 1.15) + aParams.y * 2.1);
    vKind = aParams.w;
    vDepthFade = smoothstep(0.6, 1.5, clip.w) * (1.0 - smoothstep(4.2, 7.6, clip.w));
}
)GLSL";

const char* k3DParticleFS = R"GLSL(
#version 330 core
in vec2 vLocal;
in float vTwinkle;
in float vKind;
in float vDepthFade;
uniform int uMood;
uniform float uAlpha;
uniform int uForeground;
out vec4 FragColor;
void main() {
    float r = length(vLocal);
    if (r > 1.0) discard;

    vec3 col;
    float shape = 0.0;

    if (uMood == 0) {
        // Clear/Sun: warm golden & sky bokeh orbs with soft bright ring
        col = (vKind > 0.45) ? vec3(1.00, 0.86, 0.48) : vec3(0.32, 0.80, 1.00);
        float core = exp(-r * r * 5.0);
        float ring = exp(-pow((r - 0.62) / 0.18, 2.0)) * 0.42;
        shape = (core * 0.78 + ring) * smoothstep(1.0, 0.72, r);
    } else if (uMood == 2) {
        // Rain: crisp elongated specular drop streak
        col = mix(vec3(0.42, 0.84, 1.00), vec3(0.95, 0.99, 1.00), vKind);
        shape = (1.0 - smoothstep(0.0, 1.0, abs(vLocal.x))) * smoothstep(1.0, 0.0, abs(vLocal.y)) * 0.85;
    } else if (uMood == 3) {
        // Snow: 6-point soft crystalline bokeh flake
        col = mix(vec3(0.84, 0.94, 1.00), vec3(0.98, 0.99, 1.00), vKind);
        float ang = atan(vLocal.y, vLocal.x);
        float star = 0.72 + 0.28 * cos(ang * 6.0);
        shape = exp(-pow(r / star, 2.0) * 4.5) * smoothstep(1.0, 0.55, r);
    } else if (uMood == 4) {
        // Severe: crimson-rose glowing sparks
        col = mix(vec3(0.96, 0.22, 0.36), vec3(1.00, 0.62, 0.52), vKind * 0.5);
        shape = exp(-r * r * 5.8) * smoothstep(1.0, 0.6, r);
    } else {
        // Cloud/Default: Horizon sky-blue atmospheric bokeh
        col = mix(vec3(0.22, 0.74, 0.97), vec3(0.82, 0.95, 1.00), vKind * 0.55);
        float core = exp(-r * r * 4.6);
        float ring = exp(-pow((r - 0.58) / 0.22, 2.0)) * 0.30;
        shape = (core * 0.75 + ring) * smoothstep(1.0, 0.70, r);
    }

    float baseA = (uForeground != 0) ? 0.14 : (uMood == 2 ? 0.22 : (uMood == 3 ? 0.34 : 0.26));
    float a = shape * vTwinkle * vDepthFade * baseA * uAlpha;
    if (a < 0.003) discard;
    FragColor = vec4(col, a);
}
)GLSL";

// 4. Quarter-Res 5-Tap Kawase Blur Shader (real-time frosted glass & bloom)
const char* kKawaseBlurFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform sampler2D uTex;
uniform vec2 uTexelSize;
uniform float uOffset;
out vec4 FragColor;
void main() {
    // Flip V to match FBO texture orientation when driven by kQuadVS
    vec2 uv = vec2(vUV.x, 1.0 - vUV.y);
    vec2 d = uTexelSize * uOffset;
    vec4 c = texture(uTex, uv) * 0.28;
    c += texture(uTex, clamp(uv + vec2(-d.x, -d.y), 0.002, 0.998)) * 0.18;
    c += texture(uTex, clamp(uv + vec2( d.x, -d.y), 0.002, 0.998)) * 0.18;
    c += texture(uTex, clamp(uv + vec2(-d.x,  d.y), 0.002, 0.998)) * 0.18;
    c += texture(uTex, clamp(uv + vec2( d.x,  d.y), 0.002, 0.998)) * 0.18;
    FragColor = c;
}
)GLSL";

// 5. Soft-Knee Optical Bloom Extract (highlights bright cyan/rose accents without blooming body text)
const char* kBloomExtractFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform sampler2D uTex;
uniform float uThreshold;
uniform float uKnee;
out vec4 FragColor;
void main() {
    vec2 uv = vec2(vUV.x, 1.0 - vUV.y);
    vec3 col = texture(uTex, uv).rgb;
    float lum = dot(col, vec3(0.2126, 0.7152, 0.0722));
    // Boost high-saturation sky-cyan and alert-rose accents slightly so they carry a broadcast halo
    float maxC = max(col.r, max(col.g, col.b));
    float minC = min(col.r, min(col.g, col.b));
    float sat = (maxC > 0.001) ? (maxC - minC) / maxC : 0.0;
    float energy = max(lum, maxC * sat * 0.95);
    float soft = clamp(energy - uThreshold + uKnee, 0.0, 2.0 * uKnee);
    soft = (soft * soft) / max(4.0 * uKnee, 0.0001);
    float contrib = max(soft, energy - uThreshold) / max(energy, 0.0001);
    vec3 outRgb = col * clamp(contrib, 0.0, 1.0);
    FragColor = vec4(outRgb, 1.0);
}
)GLSL";

// 6. Fullscreen Slide + Optical Bloom Composite
const char* kBloomCompositeFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform sampler2D uSlideTex;
uniform sampler2D uBloomTex;
uniform float uBloomStrength;
out vec4 FragColor;
void main() {
    vec2 uv = vec2(vUV.x, 1.0 - vUV.y);
    vec4 base = texture(uSlideTex, uv);
    vec3 bloom = texture(uBloomTex, uv).rgb * uBloomStrength;
    // Soft roll-off prevents harsh clipping while preserving crisp optical glow
    vec3 rgb = base.rgb + bloom * (1.0 - base.rgb * 0.35);
    FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
)GLSL";

// 7. Horizon 2027 Real-Time Frosted Glass Panel (Backdrop Blur + Edge Refraction + Luminous Top Accent)
const char* kHorizonGlassFS = R"GLSL(
#version 330 core
in vec2 vLocalPx;
uniform sampler2D uBlurTex;
uniform vec2 uLogicalSize;
uniform vec2 uSize;
uniform float uRadius;
uniform float uTime;
uniform float uAlpha;
uniform int uSevere;
uniform float uAccentX;
uniform float uAccentW;
out vec4 FragColor;

float roundedBoxSDF(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

float hash21(vec2 p) {
    p = fract(p * vec2(127.1, 311.7));
    p += dot(p, p + 19.19);
    return fract(p.x * p.y);
}

void main() {
    vec2 halfSize = uSize * 0.5;
    float r = min(uRadius, min(halfSize.x, halfSize.y));
    vec2 rel = vLocalPx - halfSize;
    float d = roundedBoxSDF(rel, halfSize, r);
    float outerMask = 1.0 - smoothstep(-0.85, 0.85, d);
    if (outerMask < 0.002) discard;

    vec2 uv = vLocalPx / max(uSize, vec2(1.0));
    vec3 accent = (uSevere != 0) ? vec3(225.0 / 255.0, 29.0 / 255.0, 72.0 / 255.0)
                                : vec3(56.0 / 255.0, 189.0 / 255.0, 248.0 / 255.0);
    vec3 navy = vec3(11.0 / 255.0, 37.0 / 255.0, 58.0 / 255.0);

    // Physical SDF edge refraction (samples real-time blurred backdrop via gl_FragCoord — NO Y flip!)
    vec2 screenUV = gl_FragCoord.xy / max(uLogicalSize, vec2(1.0));
    vec2 gradN = normalize(rel + vec2(0.0001));
    float edgeDist = clamp(1.0 - abs(d) / 18.0, 0.0, 1.0);
    vec2 refractOff = gradN * (edgeDist * edgeDist * 5.0) / max(uLogicalSize, vec2(1.0));
    vec3 blurred = texture(uBlurTex, clamp(screenUV + refractOff, 0.002, 0.998)).rgb;

    // Slight cool/accent frosted tint over blurred background
    vec3 glassTint = mix(navy, navy * 1.18 + accent * 0.045, (1.0 - uv.y) * 0.75 + (1.0 - uv.x) * 0.25);
    float tintOpacity = mix(0.76, 0.89, clamp(uv.y * 0.7 + uv.x * 0.3, 0.0, 1.0));
    vec3 col = mix(blurred * 1.08, glassTint, tintOpacity);

    // Subtle 1.2% frosted micro-grain
    float grain = (hash21(gl_FragCoord.xy) - 0.5) * 0.014;
    col += grain;

    // Subtle top inner Fresnel glass sheen
    float topFresnel = pow(clamp(1.0 - uv.y / 0.14, 0.0, 1.0), 2.5) * 0.075;
    col += mix(accent, vec3(1.0), 0.70) * topFresnel;

    // Diagonal satin specular sweep (9.0s period)
    float cycle = fract(uTime / 9.0);
    float sweepPos = -0.30 + cycle * 1.85;
    float diag = uv.x * 0.76 + uv.y * 0.24;
    float sheen = exp(-pow((diag - sweepPos) / 0.085, 2.0));
    float sheenMask = smoothstep(0.0, 0.12, cycle) * (1.0 - smoothstep(0.84, 1.0, cycle));
    col += mix(accent, vec3(1.0), 0.72) * (sheen * 0.048 * sheenMask);

    // Inner ambient rim glow near top accent edge
    float accentCenterX = uAccentX + uAccentW * 0.5;
    float accentGlow = exp(-pow((vLocalPx.x - accentCenterX) / max(uAccentW * 0.85, 18.0), 2.0))
                     * exp(-pow(vLocalPx.y / 26.0, 2.0)) * 0.16;
    col += accent * accentGlow;

    // Crisp breathing 2px border with traveling specular edge glint
    float pulse = 0.5 + 0.5 * sin(uTime * (uSevere != 0 ? 2.8 : 1.15));
    float borderMask = 1.0 - smoothstep(0.0, 1.25, abs(d + 1.0));
    float edgeCyc = fract(uTime / 5.8);
    float glintX = -0.20 + 1.40 * edgeCyc;
    float topGlint = exp(-pow((uv.x - glintX) / 0.14, 2.0)) * clamp(1.0 - uv.y * 9.0, 0.0, 1.0);
    float botGlint = exp(-pow((uv.x - (1.0 - glintX)) / 0.18, 2.0)) * clamp((uv.y - 0.88) * 10.0, 0.0, 1.0) * 0.45;
    float borderStrength = (uSevere != 0 ? (0.62 + 0.34 * pulse) : (0.42 + 0.18 * pulse)) + topGlint * 0.65 + botGlint * 0.30;
    vec3 rimCol = mix(accent, vec3(1.0), clamp(topGlint * 0.78, 0.0, 0.92));
    col = mix(col, rimCol, borderMask * clamp(borderStrength, 0.0, 1.0));

    // Signature Horizon 2027 top accent bar (accentX..accentX+accentW, y=0..4) with luminous scanning core
    float inBarX = smoothstep(uAccentX - 1.0, uAccentX + 0.5, vLocalPx.x)
                 * (1.0 - smoothstep(uAccentX + uAccentW - 0.5, uAccentX + uAccentW + 1.0, vLocalPx.x));
    float inBarY = 1.0 - smoothstep(3.2, 4.6, vLocalPx.y);
    float barMask = inBarX * inBarY;
    if (barMask > 0.001) {
        float barU = clamp((vLocalPx.x - uAccentX) / max(uAccentW, 1.0), 0.0, 1.0);
        float scan = exp(-pow((barU - fract(uTime * 0.42)) / 0.24, 2.0));
        vec3 barCol = mix(accent, vec3(0.95, 0.99, 1.0), 0.28 + scan * 0.65);
        col = mix(col, barCol, barMask);
    }

    FragColor = vec4(clamp(col, 0.0, 1.0), outerMask * uAlpha);
}
)GLSL";

// 8. Horizon 2027 Inset Glass Card (translucent snow card with staggered specular sweep & crisp rim)
const char* kHorizonInsetFS = R"GLSL(
#version 330 core
in vec2 vLocalPx;
uniform vec2 uSize;
uniform float uRadius;
uniform float uTime;
uniform float uPhase;
uniform float uAlpha;
uniform int uHighlight;
uniform int uSevere;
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

    vec2 uv = vLocalPx / max(uSize, vec2(1.0));
    vec3 snow = vec3(248.0 / 255.0, 250.0 / 255.0, 252.0 / 255.0);
    vec3 accent = (uSevere != 0) ? vec3(225.0 / 255.0, 29.0 / 255.0, 72.0 / 255.0)
                                : vec3(56.0 / 255.0, 189.0 / 255.0, 248.0 / 255.0);

    // Subtle translucent glass gradient
    float fillA = mix(uHighlight != 0 ? 0.145 : 0.095, uHighlight != 0 ? 0.075 : 0.042, uv.y * 0.8 + uv.x * 0.2);
    vec3 rgb = mix(snow, accent, uHighlight != 0 ? 0.35 : 0.08);

    // Staggered delicate diagonal sheen sweep
    float cyc = fract((uTime + uPhase) / 7.5);
    float sweepPos = -0.35 + cyc * 1.90;
    float diag = uv.x * 0.75 + uv.y * 0.25;
    float sheen = exp(-pow((diag - sweepPos) / 0.11, 2.0));
    float sheenMask = smoothstep(0.0, 0.15, cyc) * (1.0 - smoothstep(0.80, 1.0, cyc));
    float sheenA = sheen * sheenMask * 0.075;
    rgb = mix(rgb, vec3(1.0), sheenA * 2.5);
    fillA += sheenA;

    // Fresnel top rim & crisp 1.5px border
    float topHighlight = pow(clamp(1.0 - uv.y / 0.16, 0.0, 1.0), 2.2) * 0.055;
    float borderBand = 1.0 - smoothstep(0.0, 1.25, abs(d + 0.8));
    float pulse = 0.5 + 0.5 * sin(uTime * 1.5 + uPhase);
    float borderA = (uHighlight != 0 ? (0.44 + 0.22 * pulse) : 0.22) + (1.0 - uv.y) * 0.10;
    vec3 borderCol = (uHighlight != 0) ? mix(accent, vec3(1.0), 0.35) : mix(snow, accent, 0.25);

    vec3 outCol = mix(rgb, borderCol, clamp(borderBand * 0.9, 0.0, 1.0));
    float outA = max(fillA + topHighlight, borderBand * borderA);
    FragColor = vec4(outCol, clamp(outA * outerMask * uAlpha, 0.0, 1.0));
}
)GLSL";

// 9. True 3D Perspective Texture Card (weather icons & local forecast visual with tilt specular)
const char* k3DTextureVS = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos; // 0..1
layout(location = 1) in vec2 aUV;
uniform mat4 uMVP;
uniform vec2 uWorldSize;
out vec2 vUV;
out vec2 vLocal;
void main() {
    vec2 centered = vec2(aPos.x - 0.5, 0.5 - aPos.y) * uWorldSize;
    gl_Position = uMVP * vec4(centered, 0.0, 1.0);
    vUV = aUV;
    vLocal = aPos;
}
)GLSL";

const char* k3DTextureFS = R"GLSL(
#version 330 core
in vec2 vUV;
in vec2 vLocal;
uniform sampler2D uTex;
uniform vec4 uTint;
uniform vec2 uSizePx;
uniform float uRadius;
uniform float uTiltSheen;
uniform float uTime;
out vec4 FragColor;

float roundedBoxSDF(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main() {
    vec4 texCol = texture(uTex, vUV) * uTint;
    if (uRadius > 0.5) {
        vec2 halfPx = uSizePx * 0.5;
        vec2 px = vLocal * uSizePx;
        float d = roundedBoxSDF(px - halfPx, halfPx, min(uRadius, min(halfPx.x, halfPx.y)));
        texCol.a *= (1.0 - smoothstep(-0.75, 0.75, d));
    }
    if (texCol.a < 0.002) discard;

    // Dynamic specular gloss gliding across the 3D tilted surface proportional to tilt normal
    float sheenCoord = vLocal.x * 0.72 + vLocal.y * 0.28 - (0.5 + uTiltSheen * 0.65);
    float spec = exp(-pow(sheenCoord / 0.18, 2.0)) * clamp(abs(uTiltSheen) * 0.28, 0.0, 0.16);
    texCol.rgb += vec3(0.88, 0.96, 1.0) * spec * (uRadius > 0.5 ? 1.0 : 0.45);
    FragColor = vec4(clamp(texCol.rgb, 0.0, 1.0), texCol.a);
}
)GLSL";

// 10. 3D Extruded Crystal-Glass Prism Bar (for Daypart columns & AQI backlit tiers)
const char* k3DBarFS = R"GLSL(
#version 330 core
in vec2 vLocalPx;
uniform vec2 uSize;
uniform float uRadius;
uniform vec4 uTopColor;
uniform vec4 uBotColor;
uniform float uTime;
uniform float uPhase;
uniform float uAlpha;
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

    vec2 uv = vLocalPx / max(uSize, vec2(1.0));
    vec4 baseGrad = mix(uTopColor, uBotColor, uv.y);

    // Simulate 3D prism side facets (bright left specular bevel, slightly shaded right bevel, glowing center spine)
    float leftFacet = 1.0 - smoothstep(0.0, 0.14, uv.x);
    float rightFacet = smoothstep(0.86, 1.0, uv.x);
    float centerHighlight = exp(-pow((uv.x - 0.34) / 0.24, 2.0)) * 0.22;

    // Angled 3D light-catching top cap bevel
    float capPx = min(18.0, uSize.y * 0.22);
    float topCap = 1.0 - smoothstep(0.0, capPx, vLocalPx.y);

    // Subtle rising luminous caustic energy waves inside the crystal glass
    float wave1 = sin(uv.y * 12.0 + uTime * 1.9 + uPhase + sin(uv.x * 5.0 + uTime * 0.7)) * 0.5 + 0.5;
    float wave2 = sin(uv.y * 6.5 + uTime * 1.15 - uPhase * 0.7) * 0.5 + 0.5;
    float caustic = pow(wave1 * 0.6 + wave2 * 0.4, 2.4) * 0.20;

    // Inner specular shine
    vec3 col = baseGrad.rgb;
    col = col * (1.0 - rightFacet * 0.30);
    col += mix(uTopColor.rgb, vec3(1.0), 0.62) * (leftFacet * 0.26 + centerHighlight + topCap * 0.42 + caustic);

    // Crisp Fresnel glass border rim
    float rim = 1.0 - smoothstep(0.0, 1.5, abs(d + 1.0));
    float topRim = rim * (1.0 - uv.y * 0.55);
    col = mix(col, mix(uTopColor.rgb, vec3(1.0), 0.72), topRim * 0.85);

    float outA = clamp(baseGrad.a + rim * 0.28 + topCap * 0.12, 0.0, 1.0) * outerMask * uAlpha;
    FragColor = vec4(clamp(col, 0.0, 1.0), outA);
}
)GLSL";

// 11. Subtle Rotating Doppler Sweep Wedge + Concentric Telemetry Range Rings
const char* kRadarSweepFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform float uTime;
uniform float uAlpha;
uniform int uSevere;
out vec4 FragColor;
void main() {
    vec2 p = (vUV - vec2(0.5)) * 2.0; // -1..1
    float r = length(p);
    if (r > 1.0) discard;

    vec3 col = (uSevere != 0) ? vec3(0.95, 0.18, 0.34) : vec3(0.22, 0.78, 1.00);
    float ang = atan(p.y, p.x); // -pi..pi
    float sweepAng = mod(uTime * 0.48, 6.2831853) - 3.1415926;
    // Trailing angular distance behind sweep beam
    float diff = mod(sweepAng - ang + 6.2831853, 6.2831853);
    float wedge = exp(-diff * 3.1) * smoothstep(0.04, 0.18, r) * (1.0 - smoothstep(0.75, 1.0, r));
    float beam = exp(-pow(diff / 0.032, 2.0)) * smoothstep(0.02, 0.08, r) * (1.0 - smoothstep(0.82, 1.0, r));

    // 3 crisp faint concentric range rings
    float ring1 = exp(-pow((r - 0.30) / 0.0045, 2.0));
    float ring2 = exp(-pow((r - 0.56) / 0.0045, 2.0));
    float ring3 = exp(-pow((r - 0.82) / 0.0045, 2.0));
    float rings = (ring1 + ring2 + ring3) * 0.065;

    float a = (wedge * 0.095 + beam * 0.16 + rings) * uAlpha;
    if (a < 0.003) discard;
    FragColor = vec4(mix(col, vec3(1.0), beam * 0.55), clamp(a, 0.0, 0.24));
}
)GLSL";

// 12. Horizon 2027 Frosted Glass LDL Bar (backdrop blur + animated energy beam + slide progress tip)
const char* kHorizonLDLGlassFS = R"GLSL(
#version 330 core
in vec2 vLocalPx;
uniform sampler2D uBlurTex;
uniform vec2 uLogicalSize;
uniform vec2 uSize;
uniform float uTime;
uniform float uSlideProgress;
uniform int uSevere;
uniform int uShowMidLine;
out vec4 FragColor;
void main() {
    vec2 uv = vLocalPx / max(uSize, vec2(1.0));
    vec2 screenUV = gl_FragCoord.xy / max(uLogicalSize, vec2(1.0));
    vec3 blurred = texture(uBlurTex, clamp(screenUV, 0.002, 0.998)).rgb;

    vec3 navy = vec3(11.0 / 255.0, 37.0 / 255.0, 58.0 / 255.0);
    vec3 accent = (uSevere != 0) ? vec3(225.0 / 255.0, 29.0 / 255.0, 72.0 / 255.0)
                                : vec3(56.0 / 255.0, 189.0 / 255.0, 248.0 / 255.0);

    vec3 col = mix(blurred * 0.85, navy, 0.90);

    // Subtle right-side atmospheric sky glow (matches Horizon LDL radial accent)
    vec2 glowP = (uv - vec2(0.73, 0.62)) / vec2(0.45, 1.35);
    col += accent * (exp(-dot(glowP, glowP) * 2.2) * 0.14);

    // Top y=901 (local y=0..2.5) hairline + traveling shimmer beam
    float topLine = 1.0 - smoothstep(1.4, 2.6, vLocalPx.y);
    float glintPos = fract(uTime / 6.8) * 1.4 - 0.2;
    float topGlint = exp(-pow((uv.x - glintPos) / 0.12, 2.0));
    col = mix(col, mix(accent, vec3(1.0), topGlint * 0.82), topLine * (0.62 + 0.38 * topGlint));

    // Middle y=945 (local y=44..47) Horizon separator line + live slide progress energy beam
    if (uShowMidLine != 0) {
        float midLine = 1.0 - smoothstep(1.1, 2.2, abs(vLocalPx.y - 45.5));
        float progX = clamp(uSlideProgress, 0.0, 1.0);
        float progFill = 1.0 - smoothstep(progX - 0.004, progX + 0.004, uv.x);
        float progTip = exp(-pow((uv.x - progX) / 0.045, 2.0)) * (1.0 - smoothstep(1.0, 7.0, abs(vLocalPx.y - 45.5)));
        vec3 midCol = mix(accent * 0.88, mix(accent, vec3(1.0), 0.72), progFill * 0.65);
        col = mix(col, midCol, midLine * (0.72 + 0.28 * progFill));
        col += mix(accent, vec3(1.0), 0.78) * (progTip * 0.42 * step(0.01, progX));
    }

    FragColor = vec4(clamp(col, 0.0, 1.0), 0.97);
}
)GLSL";

// 13. Dual-FBO 2D/3D Shader Transitions (LightWipe2D, GlassIris2D, DepthZoom3D, AlertCrimsonSweep)
const char* kTransitionFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform sampler2D uPrevTex;
uniform sampler2D uCurrTex;
uniform sampler2D uBloomTex;
uniform float uProgress;
uniform int uMode;    // 0=LightWipe2D, 1=GlassIris2D, 2=DepthZoom3D, 3=AlertCrimsonSweep
uniform float uTime;
uniform int uSevere;
out vec4 FragColor;

float easeInOutCubic(float x) {
    x = clamp(x, 0.0, 1.0);
    return x < 0.5 ? 4.0 * x * x * x : 1.0 - pow(-2.0 * x + 2.0, 3.0) * 0.5;
}

vec3 sampleRadialBlur(sampler2D tex, vec2 uv, vec2 center, float amt) {
    vec3 sum = vec3(0.0);
    vec2 dir = uv - center;
    for (int i = 0; i < 6; ++i) {
        float k = float(i) / 5.0;
        vec2 suv = clamp(uv - dir * amt * k, 0.002, 0.998);
        sum += texture(tex, suv).rgb;
    }
    return sum / 6.0;
}

void main() {
    // Flip V when reading FBO textures through kQuadVS
    vec2 uv = vec2(vUV.x, 1.0 - vUV.y);
    if (uProgress <= 0.001) {
        FragColor = vec4(texture(uPrevTex, uv).rgb, 1.0);
        return;
    }
    if (uProgress >= 0.999) {
        vec3 base = texture(uCurrTex, uv).rgb;
        vec3 bloom = texture(uBloomTex, uv).rgb * 0.20;
        FragColor = vec4(clamp(base + bloom * (1.0 - base * 0.35), 0.0, 1.0), 1.0);
        return;
    }

    float e = easeInOutCubic(uProgress);
    vec3 sky = vec3(56.0 / 255.0, 189.0 / 255.0, 248.0 / 255.0);
    vec3 rose = vec3(225.0 / 255.0, 29.0 / 255.0, 72.0 / 255.0);
    vec3 accent = (uSevere != 0 || uMode == 3) ? rose : sky;

    vec3 col = vec3(0.0);
    float edgeGlow = 0.0;

    if (uMode == 0) {
        // HorizonLightWipe2D: sleek 14° diagonal broadcast plasma light-blade wipe + subtle glass refraction
        float diag = uv.x * 0.96 + (1.0 - uv.y) * 0.24;
        float pos = mix(-0.18, 1.38, e);
        float dist = diag - pos;
        float mask = smoothstep(-0.025, 0.025, dist);

        vec2 refr = vec2(0.014, 0.004) * exp(-pow(dist / 0.055, 2.0));
        vec3 prevC = vec3(
            texture(uPrevTex, clamp(uv + refr, 0.002, 0.998)).r,
            texture(uPrevTex, uv).g,
            texture(uPrevTex, clamp(uv - refr, 0.002, 0.998)).b
        );
        vec3 currC = vec3(
            texture(uCurrTex, clamp(uv - refr, 0.002, 0.998)).r,
            texture(uCurrTex, uv).g,
            texture(uCurrTex, clamp(uv + refr, 0.002, 0.998)).b
        );
        col = mix(currC, prevC, mask);
        edgeGlow = exp(-pow(dist / 0.022, 2.0)) * 0.85 + exp(-pow(dist / 0.085, 2.0)) * 0.30;
    } else if (uMode == 1) {
        // GlassIris2D: expanding elliptical refractive glass wave reveal with glowing cyan rim
        vec2 p = (uv - vec2(0.5)) * vec2(1.5, 1.0);
        float r = length(p);
        float rad = mix(0.0, 1.15, e);
        float dist = r - rad;
        float mask = smoothstep(-0.03, 0.03, dist);

        vec2 dir = normalize(p + vec2(0.0001));
        vec2 waveOff = dir * (0.022 * exp(-pow(dist / 0.065, 2.0)));
        vec3 prevC = texture(uPrevTex, clamp(uv + waveOff, 0.002, 0.998)).rgb;
        vec3 currC = texture(uCurrTex, clamp(uv - waveOff, 0.002, 0.998)).rgb;
        col = mix(currC, prevC, mask);
        edgeGlow = exp(-pow(dist / 0.024, 2.0)) * 0.90 + exp(-pow(dist / 0.095, 2.0)) * 0.25;
    } else if (uMode == 2) {
        // DepthZoom3D: subtle, crisp broadcast micro-dolly cross-dissolve (no radial smear or flash)
        vec2 center = vec2(0.5, 0.5);
        float bell = sin(e * 3.1415926);
        float prevScale = mix(1.0, 0.968, e);
        float currScale = mix(1.032, 1.0, e);

        vec2 prevUV = clamp((uv - center) * prevScale + center, 0.002, 0.998);
        vec2 currUV = clamp((uv - center) * currScale + center, 0.002, 0.998);

        vec3 prevC = texture(uPrevTex, prevUV).rgb * mix(1.0, 0.90, e);
        vec3 currC = texture(uCurrTex, currUV).rgb;

        float mixT = smoothstep(0.08, 0.92, e);
        col = mix(prevC, currC, mixT);
        edgeGlow = bell * bell * 0.045;
    } else {
        // AlertCrimsonSweep: dramatic dual-beam crimson sweep + 3D depth punch-in
        float dCenter = abs(uv.x - 0.5);
        float front = mix(0.0, 0.78, e);
        float dist = dCenter - front;
        float mask = smoothstep(-0.025, 0.025, dist);

        float punchScale = mix(1.16, 1.0, e);
        vec2 currUV = clamp((uv - vec2(0.5)) * punchScale + vec2(0.5), 0.002, 0.998);
        vec3 prevC = texture(uPrevTex, uv).rgb * mix(1.0, 0.65, e);
        vec3 currC = texture(uCurrTex, currUV).rgb;
        col = mix(currC, prevC, mask);
        edgeGlow = exp(-pow(dist / 0.024, 2.0)) * 0.95 + exp(-pow(dist / 0.09, 2.0)) * 0.36;
    }

    vec3 bloom = texture(uBloomTex, uv).rgb * (0.18 + 0.04 * sin(e * 3.1415926));
    col += mix(accent, vec3(1.0), 0.42) * edgeGlow;
    col += bloom * (1.0 - col * 0.35);
    FragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
}
)GLSL";

// 14. True 3D Perspective Quad Shader (for CubeTurn3D & PerspectiveSwing3D transitions)
const char* k3DTransitionVS = R"GLSL(
#version 330 core
layout(location = 0) in vec2 aPos; // 0..1
layout(location = 1) in vec2 aUV;
uniform mat4 uMVP;
uniform vec2 uWorldSize;
out vec2 vUV;
void main() {
    vec2 centered = vec2(aPos.x - 0.5, 0.5 - aPos.y) * uWorldSize;
    gl_Position = uMVP * vec4(centered, 0.0, 1.0);
    vUV = aUV;
}
)GLSL";

const char* k3DTransitionFS = R"GLSL(
#version 330 core
in vec2 vUV;
uniform sampler2D uTex;
uniform float uShade;
uniform float uEdgeGlow;
uniform vec3 uEdgeColor;
uniform float uRimAmount;
out vec4 FragColor;
void main() {
    // Flip V for FBO texture
    vec2 uv = vec2(vUV.x, 1.0 - vUV.y);
    vec3 col = texture(uTex, uv).rgb * uShade;

    // Subtle glass rim reflection along vertical seams while turning in 3D
    float seamDist = min(vUV.x, 1.0 - vUV.x);
    float seam = exp(-pow(seamDist / 0.022, 2.0)) * uEdgeGlow;
    float fresnel = pow(1.0 - clamp(min(min(vUV.x, 1.0 - vUV.x), min(vUV.y, 1.0 - vUV.y)) * 6.0, 0.0, 1.0), 2.5) * uRimAmount;

    col += mix(uEdgeColor, vec3(1.0), 0.55) * (seam + fresnel);
    FragColor = vec4(clamp(col, 0.0, 1.0), 1.0);
}
)GLSL";

// ---- Column-major 4x4 matrix helpers for true 3D perspective rendering ----
constexpr float kPiF = 3.14159265358979323846f;

void mat4Identity(float m[16]) {
    std::memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

void mat4Mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            r[col * 4 + row] =
                a[0 * 4 + row] * b[col * 4 + 0] +
                a[1 * 4 + row] * b[col * 4 + 1] +
                a[2 * 4 + row] * b[col * 4 + 2] +
                a[3 * 4 + row] * b[col * 4 + 3];
        }
    }
    std::memcpy(out, r, 16 * sizeof(float));
}

void mat4Perspective(float m[16], float fovRad, float aspect, float zNear, float zFar) {
    std::memset(m, 0, 16 * sizeof(float));
    float f = 1.0f / std::tan(fovRad * 0.5f);
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (zFar + zNear) / (zNear - zFar);
    m[11] = -1.0f;
    m[14] = (2.0f * zFar * zNear) / (zNear - zFar);
}

void mat4Translate(float m[16], float x, float y, float z) {
    mat4Identity(m);
    m[12] = x; m[13] = y; m[14] = z;
}

void mat4RotateX(float m[16], float rad) {
    mat4Identity(m);
    float c = std::cos(rad), s = std::sin(rad);
    m[5] = c; m[6] = s; m[9] = -s; m[10] = c;
}

void mat4RotateY(float m[16], float rad) {
    mat4Identity(m);
    float c = std::cos(rad), s = std::sin(rad);
    m[0] = c; m[2] = -s; m[8] = s; m[10] = c;
}

void mat4RotateZ(float m[16], float rad) {
    mat4Identity(m);
    float c = std::cos(rad), s = std::sin(rad);
    m[0] = c; m[1] = s; m[4] = -s; m[5] = c;
}

void mat4Scale(float m[16], float sx, float sy, float sz) {
    mat4Identity(m);
    m[0] = sx; m[5] = sy; m[10] = sz;
}

float easeInOutCubicF(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x < 0.5f ? 4.0f * x * x * x : 1.0f - std::pow(-2.0f * x + 2.0f, 3.0f) * 0.5f;
}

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
    progGlyphBatch_ = compileProgram(kGlyphBatchVS, kGlyphBatchFS);
    progRounded_ = compileProgram(kQuadVS, kRoundedFS);
    progRadial_ = compileProgram(kQuadVS, kRadialFS);
    progColor_ = compileProgram(kColorVS, kColorFS);
    progBlit_ = compileProgram(kBlitVS, kBlitFS);
    progUyvy_ = compileProgram(kBlitVS, kUyvyFS);
    progGlass_ = compileProgram(kQuadVS, kGlassFS);
    progShadow_ = compileProgram(kQuadVS, kShadowFS);
    progBackdrop_ = compileProgram(kQuadVS, kBackdropFS);
    progVignette_ = compileProgram(kQuadVS, kVignetteFS);

    // Horizon 2027 RDNA OpenGL 2D & 3D shaders
    progHorizonBg_ = compileProgram(kQuadVS, kHorizonBgFS);
    prog3DMesh_ = compileProgram(k3DMeshVS, k3DMeshFS);
    prog3DParticle_ = compileProgram(k3DParticleVS, k3DParticleFS);
    progKawaseBlur_ = compileProgram(kQuadVS, kKawaseBlurFS);
    progBloomExtract_ = compileProgram(kQuadVS, kBloomExtractFS);
    progBloomComposite_ = compileProgram(kQuadVS, kBloomCompositeFS);
    progHorizonGlass_ = compileProgram(kQuadVS, kHorizonGlassFS);
    progHorizonInset_ = compileProgram(kQuadVS, kHorizonInsetFS);
    prog3DTexture_ = compileProgram(k3DTextureVS, k3DTextureFS);
    prog3DBar_ = compileProgram(kQuadVS, k3DBarFS);
    progRadarSweep_ = compileProgram(kQuadVS, kRadarSweepFS);
    progHorizonLDLGlass_ = compileProgram(kQuadVS, kHorizonLDLGlassFS);
    progTransition_ = compileProgram(kQuadVS, kTransitionFS);
    prog3DTransition_ = compileProgram(k3DTransitionVS, k3DTransitionFS);

    bool ok = progTex_ && progGlyph_ && progGlyphBatch_ && progRounded_ && progRadial_ && progColor_ && progBlit_ && progUyvy_ &&
           progGlass_ && progShadow_ && progBackdrop_ && progVignette_ &&
           progHorizonBg_ && prog3DMesh_ && prog3DParticle_ && progKawaseBlur_ &&
           progBloomExtract_ && progBloomComposite_ && progHorizonGlass_ && progHorizonInset_ &&
           prog3DTexture_ && prog3DBar_ && progRadarSweep_ && progHorizonLDLGlass_ &&
           progTransition_ && prog3DTransition_;
    if (ok) {
        u_.gbLogical = glGetUniformLocation(progGlyphBatch_, "uLogicalSize");
        u_.gbTex = glGetUniformLocation(progGlyphBatch_, "uTex");
        u_.gLogical = glGetUniformLocation(progGlyph_, "uLogicalSize");
        u_.gRect = glGetUniformLocation(progGlyph_, "uRect");
        u_.gUV = glGetUniformLocation(progGlyph_, "uUV");
        u_.gColor = glGetUniformLocation(progGlyph_, "uColor");
        u_.gTex = glGetUniformLocation(progGlyph_, "uTex");
        u_.tLogical = glGetUniformLocation(progTex_, "uLogicalSize");
        u_.tRect = glGetUniformLocation(progTex_, "uRect");
        u_.tUV = glGetUniformLocation(progTex_, "uUV");
        u_.tTint = glGetUniformLocation(progTex_, "uTint");
        u_.tSize = glGetUniformLocation(progTex_, "uSize");
        u_.tRadius = glGetUniformLocation(progTex_, "uRadius");
        u_.tTex = glGetUniformLocation(progTex_, "uTex");
        u_.rLogical = glGetUniformLocation(progRounded_, "uLogicalSize");
        u_.rRect = glGetUniformLocation(progRounded_, "uRect");
        u_.rUV = glGetUniformLocation(progRounded_, "uUV");
        u_.rSize = glGetUniformLocation(progRounded_, "uSize");
        u_.rRadius = glGetUniformLocation(progRounded_, "uRadius");
        u_.rFillTop = glGetUniformLocation(progRounded_, "uFillTop");
        u_.rFillBot = glGetUniformLocation(progRounded_, "uFillBot");
        u_.rBorderW = glGetUniformLocation(progRounded_, "uBorderWidth");
        u_.rBorderCol = glGetUniformLocation(progRounded_, "uBorderColor");
        u_.rHoriz = glGetUniformLocation(progRounded_, "uHorizontal");
        u_.radLogical = glGetUniformLocation(progRadial_, "uLogicalSize");
        u_.radRect = glGetUniformLocation(progRadial_, "uRect");
        u_.radUV = glGetUniformLocation(progRadial_, "uUV");
        u_.radInner = glGetUniformLocation(progRadial_, "uInnerColor");
        u_.radOuter = glGetUniformLocation(progRadial_, "uOuterColor");
        u_.colLogical = glGetUniformLocation(progColor_, "uLogicalSize");
        u_.blitTex = glGetUniformLocation(progBlit_, "uTex");
        u_.blitFlipY = glGetUniformLocation(progBlit_, "uFlipY");
        u_.uyvyTex = glGetUniformLocation(progUyvy_, "uTex");
        u_.uyvySrcWidth = glGetUniformLocation(progUyvy_, "uSrcWidth");
        u_.shLogical = glGetUniformLocation(progShadow_, "uLogicalSize");
        u_.shRect = glGetUniformLocation(progShadow_, "uRect");
        u_.shUV = glGetUniformLocation(progShadow_, "uUV");
        u_.shSize = glGetUniformLocation(progShadow_, "uSize");
        u_.shBoxSize = glGetUniformLocation(progShadow_, "uBoxSize");
        u_.shRadius = glGetUniformLocation(progShadow_, "uRadius");
        u_.shSpread = glGetUniformLocation(progShadow_, "uSpread");
        u_.shAlpha = glGetUniformLocation(progShadow_, "uAlpha");
        u_.vigLogical = glGetUniformLocation(progVignette_, "uLogicalSize");
        u_.vigRect = glGetUniformLocation(progVignette_, "uRect");
        u_.vigUV = glGetUniformLocation(progVignette_, "uUV");
        u_.vigStrength = glGetUniformLocation(progVignette_, "uStrength");
        u_.hbLogical = glGetUniformLocation(progHorizonBg_, "uLogicalSize");
        u_.hbRect = glGetUniformLocation(progHorizonBg_, "uRect");
        u_.hbUV = glGetUniformLocation(progHorizonBg_, "uUV");
        u_.hbTime = glGetUniformLocation(progHorizonBg_, "uTime");
        u_.hbMood = glGetUniformLocation(progHorizonBg_, "uMood");
        u_.hbAlpha = glGetUniformLocation(progHorizonBg_, "uAlpha");
        u_.hgLogical = glGetUniformLocation(progHorizonGlass_, "uLogicalSize");
        u_.hgRect = glGetUniformLocation(progHorizonGlass_, "uRect");
        u_.hgUV = glGetUniformLocation(progHorizonGlass_, "uUV");
        u_.hgSize = glGetUniformLocation(progHorizonGlass_, "uSize");
        u_.hgRadius = glGetUniformLocation(progHorizonGlass_, "uRadius");
        u_.hgTime = glGetUniformLocation(progHorizonGlass_, "uTime");
        u_.hgAlpha = glGetUniformLocation(progHorizonGlass_, "uAlpha");
        u_.hgSevere = glGetUniformLocation(progHorizonGlass_, "uSevere");
        u_.hgAccentX = glGetUniformLocation(progHorizonGlass_, "uAccentX");
        u_.hgAccentW = glGetUniformLocation(progHorizonGlass_, "uAccentW");
        u_.hgBlurTex = glGetUniformLocation(progHorizonGlass_, "uBlurTex");
        u_.hiLogical = glGetUniformLocation(progHorizonInset_, "uLogicalSize");
        u_.hiRect = glGetUniformLocation(progHorizonInset_, "uRect");
        u_.hiUV = glGetUniformLocation(progHorizonInset_, "uUV");
        u_.hiSize = glGetUniformLocation(progHorizonInset_, "uSize");
        u_.hiRadius = glGetUniformLocation(progHorizonInset_, "uRadius");
        u_.hiTime = glGetUniformLocation(progHorizonInset_, "uTime");
        u_.hiPhase = glGetUniformLocation(progHorizonInset_, "uPhase");
        u_.hiAlpha = glGetUniformLocation(progHorizonInset_, "uAlpha");
        u_.hiHighlight = glGetUniformLocation(progHorizonInset_, "uHighlight");
        u_.hiSevere = glGetUniformLocation(progHorizonInset_, "uSevere");
        u_.t3MVP = glGetUniformLocation(prog3DTexture_, "uMVP");
        u_.t3WorldSize = glGetUniformLocation(prog3DTexture_, "uWorldSize");
        u_.t3Tint = glGetUniformLocation(prog3DTexture_, "uTint");
        u_.t3SizePx = glGetUniformLocation(prog3DTexture_, "uSizePx");
        u_.t3Radius = glGetUniformLocation(prog3DTexture_, "uRadius");
        u_.t3TiltSheen = glGetUniformLocation(prog3DTexture_, "uTiltSheen");
        u_.t3Time = glGetUniformLocation(prog3DTexture_, "uTime");
        u_.t3Tex = glGetUniformLocation(prog3DTexture_, "uTex");
        u_.b3Logical = glGetUniformLocation(prog3DBar_, "uLogicalSize");
        u_.b3Rect = glGetUniformLocation(prog3DBar_, "uRect");
        u_.b3UV = glGetUniformLocation(prog3DBar_, "uUV");
        u_.b3Size = glGetUniformLocation(prog3DBar_, "uSize");
        u_.b3Radius = glGetUniformLocation(prog3DBar_, "uRadius");
        u_.b3Top = glGetUniformLocation(prog3DBar_, "uTopColor");
        u_.b3Bot = glGetUniformLocation(prog3DBar_, "uBotColor");
        u_.b3Time = glGetUniformLocation(prog3DBar_, "uTime");
        u_.b3Phase = glGetUniformLocation(prog3DBar_, "uPhase");
        u_.b3Alpha = glGetUniformLocation(prog3DBar_, "uAlpha");
        u_.ldlLogical = glGetUniformLocation(progHorizonLDLGlass_, "uLogicalSize");
        u_.ldlRect = glGetUniformLocation(progHorizonLDLGlass_, "uRect");
        u_.ldlUV = glGetUniformLocation(progHorizonLDLGlass_, "uUV");
        u_.ldlSize = glGetUniformLocation(progHorizonLDLGlass_, "uSize");
        u_.ldlTime = glGetUniformLocation(progHorizonLDLGlass_, "uTime");
        u_.ldlProg = glGetUniformLocation(progHorizonLDLGlass_, "uSlideProgress");
        u_.ldlSevere = glGetUniformLocation(progHorizonLDLGlass_, "uSevere");
        u_.ldlMidLine = glGetUniformLocation(progHorizonLDLGlass_, "uShowMidLine");
        u_.ldlBlurTex = glGetUniformLocation(progHorizonLDLGlass_, "uBlurTex");
    }
    return ok;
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
    if (fboDepth_) {
        glDeleteRenderbuffers(1, &fboDepth_);
        fboDepth_ = 0;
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

    glGenRenderbuffers(1, &fboDepth_);
    glBindRenderbuffer(GL_RENDERBUFFER, fboDepth_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, fboDepth_);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        std::fprintf(stderr, "[GLRenderer] FBO incomplete: 0x%x\n", status);
        return false;
    }
    return true;
}

bool GLRenderer::createSlideFBOs() {
    for (int i = 0; i < 2; ++i) {
        if (slideFbo_[i]) { glDeleteFramebuffers(1, &slideFbo_[i]); slideFbo_[i] = 0; }
        if (slideTex_[i]) { glDeleteTextures(1, &slideTex_[i]); slideTex_[i] = 0; }
        if (slideDepth_[i]) { glDeleteRenderbuffers(1, &slideDepth_[i]); slideDepth_[i] = 0; }

        glGenFramebuffers(1, &slideFbo_[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, slideFbo_[i]);

        glGenTextures(1, &slideTex_[i]);
        glBindTexture(GL_TEXTURE_2D, slideTex_[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, LOGICAL_W, LOGICAL_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, slideTex_[i], 0);

        glGenRenderbuffers(1, &slideDepth_[i]);
        glBindRenderbuffer(GL_RENDERBUFFER, slideDepth_[i]);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, LOGICAL_W, LOGICAL_H);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, slideDepth_[i]);

        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            std::fprintf(stderr, "[GLRenderer] Slide FBO %d incomplete: 0x%x\n", i, status);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
        glClearColor(11.0f / 255.0f, 37.0f / 255.0f, 58.0f / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

bool GLRenderer::createBlurFBOs() {
    for (int i = 0; i < 2; ++i) {
        if (blurFbo_[i]) { glDeleteFramebuffers(1, &blurFbo_[i]); blurFbo_[i] = 0; }
        if (blurTex_[i]) { glDeleteTextures(1, &blurTex_[i]); blurTex_[i] = 0; }

        glGenFramebuffers(1, &blurFbo_[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, blurFbo_[i]);

        glGenTextures(1, &blurTex_[i]);
        glBindTexture(GL_TEXTURE_2D, blurTex_[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, BLUR_W, BLUR_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, blurTex_[i], 0);

        GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            std::fprintf(stderr, "[GLRenderer] Blur FBO %d incomplete: 0x%x\n", i, status);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

void GLRenderer::createHorizon3DGeometry() {
    // 1. 3D Horizon Barometric Terrain Wireframe Grid (52 x 30, GL_LINES)
    {
        constexpr int NX = 52;
        constexpr int NZ = 30;
        std::vector<float> verts;
        verts.reserve(NX * NZ * 5);
        for (int iz = 0; iz < NZ; ++iz) {
            float v = static_cast<float>(iz) / static_cast<float>(NZ - 1);
            float z = -1.0f - v * 4.4f;
            for (int ix = 0; ix < NX; ++ix) {
                float u = static_cast<float>(ix) / static_cast<float>(NX - 1);
                float x = (u - 0.5f) * 6.4f;
                verts.push_back(x);
                verts.push_back(0.0f);
                verts.push_back(z);
                verts.push_back(u);
                verts.push_back(v);
            }
        }
        std::vector<uint32_t> indices;
        indices.reserve((NX * (NZ - 1) + (NX - 1) * NZ) * 2);
        for (int iz = 0; iz < NZ; ++iz) {
            for (int ix = 0; ix < NX - 1; ++ix) {
                uint32_t a = iz * NX + ix;
                indices.push_back(a);
                indices.push_back(a + 1);
            }
        }
        for (int iz = 0; iz < NZ - 1; ++iz) {
            for (int ix = 0; ix < NX; ++ix) {
                uint32_t a = iz * NX + ix;
                indices.push_back(a);
                indices.push_back(a + NX);
            }
        }
        terrainIndexCount_ = static_cast<GLsizei>(indices.size());

        glGenVertexArrays(1, &terrainVao_);
        glGenBuffers(1, &terrainVbo_);
        glGenBuffers(1, &terrainIbo_);
        glBindVertexArray(terrainVao_);
        glBindBuffer(GL_ARRAY_BUFFER, terrainVbo_);
        glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(), GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, terrainIbo_);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices.size() * sizeof(uint32_t), indices.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)(3 * sizeof(float)));
        glBindVertexArray(0);
    }

    // 2. 3D Orbital Telemetry Globe & Tilted Satellite Arcs (GL_LINES)
    {
        std::vector<float> verts;
        auto pushSeg = [&](float x0, float y0, float z0, float x1, float y1, float z1, float isRing, float bright) {
            verts.push_back(x0); verts.push_back(y0); verts.push_back(z0); verts.push_back(isRing); verts.push_back(bright);
            verts.push_back(x1); verts.push_back(y1); verts.push_back(z1); verts.push_back(isRing); verts.push_back(bright);
        };

        const float R = 0.86f;
        const int segs = 64;
        // 9 latitude circles
        for (int il = 1; il <= 9; ++il) {
            float phi = -kPiF * 0.5f + (static_cast<float>(il) / 10.0f) * kPiF;
            float y = std::sin(phi) * R;
            float rr = std::cos(phi) * R;
            float bright = (il == 5) ? 0.95f : 0.45f; // Emphasize equator
            for (int s = 0; s < segs; ++s) {
                float a0 = (static_cast<float>(s) / segs) * 2.0f * kPiF;
                float a1 = (static_cast<float>(s + 1) / segs) * 2.0f * kPiF;
                pushSeg(std::cos(a0) * rr, y, std::sin(a0) * rr,
                        std::cos(a1) * rr, y, std::sin(a1) * rr, 0.0f, bright);
            }
        }
        // 12 longitude meridians
        for (int im = 0; im < 12; ++im) {
            float theta = (static_cast<float>(im) / 12.0f) * 2.0f * kPiF;
            float ct = std::cos(theta), st = std::sin(theta);
            float bright = (im % 3 == 0) ? 0.72f : 0.36f;
            for (int s = 0; s < segs; ++s) {
                float p0 = -kPiF * 0.5f + (static_cast<float>(s) / segs) * kPiF;
                float p1 = -kPiF * 0.5f + (static_cast<float>(s + 1) / segs) * kPiF;
                pushSeg(std::cos(p0) * R * ct, std::sin(p0) * R, std::cos(p0) * R * st,
                        std::cos(p1) * R * ct, std::sin(p1) * R, std::cos(p1) * R * st, 0.0f, bright);
            }
        }
        // 2 tilted concentric satellite orbital rings
        auto addOrbitalRing = [&](float radius, float tiltX, float tiltZ, float bright) {
            const int rSegs = 96;
            float cx = std::cos(tiltX), sx = std::sin(tiltX);
            float cz = std::cos(tiltZ), sz = std::sin(tiltZ);
            auto xform = [&](float a, float& ox, float& oy, float& oz) {
                float x = std::cos(a) * radius;
                float y = 0.0f;
                float z = std::sin(a) * radius;
                // Rotate X
                float y1 = y * cx - z * sx;
                float z1 = y * sx + z * cx;
                // Rotate Z
                ox = x * cz - y1 * sz;
                oy = x * sz + y1 * cz;
                oz = z1;
            };
            for (int s = 0; s < rSegs; ++s) {
                float a0 = (static_cast<float>(s) / rSegs) * 2.0f * kPiF;
                float a1 = (static_cast<float>(s + 1) / rSegs) * 2.0f * kPiF;
                float x0, y0, z0, x1, y1, z1;
                xform(a0, x0, y0, z0);
                xform(a1, x1, y1, z1);
                pushSeg(x0, y0, z0, x1, y1, z1, 1.0f, bright);
            }
        };
        addOrbitalRing(1.10f, 0.48f, -0.22f, 0.92f);
        addOrbitalRing(1.30f, -0.62f, 0.31f, 0.60f);

        globeVertCount_ = static_cast<GLsizei>(verts.size() / 5);

        glGenVertexArrays(1, &globeVao_);
        glGenBuffers(1, &globeVbo_);
        glBindVertexArray(globeVao_);
        glBindBuffer(GL_ARRAY_BUFFER, globeVbo_);
        glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(), GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)(3 * sizeof(float)));
        glBindVertexArray(0);
    }

    // 3. Prebuilt 3D Particle Batches (110 background + 14 foreground bokeh)
    {
        auto hashF = [](uint32_t x) -> float {
            x ^= x >> 16;
            x *= 0x7feb352dU;
            x ^= x >> 15;
            x *= 0x846ca68bU;
            x ^= x >> 16;
            return static_cast<float>(x & 0xFFFFFFU) / static_cast<float>(0x1000000U);
        };
        auto buildBatch = [&](std::vector<ParticleVert>& out, int count, float zMin, float zMax,
                              float sizeMin, float sizeMax, uint32_t seed, bool edgesOnly) {
            out.clear();
            out.reserve(count * 6);
            static const float corners[6][2] = {
                {-1, -1}, {1, -1}, {1, 1},
                {-1, -1}, {1, 1}, {-1, 1}
            };
            for (int i = 0; i < count; ++i) {
                uint32_t b = seed + static_cast<uint32_t>(i) * 97U;
                float rx = hashF(b + 1);
                float ry = hashF(b + 2);
                float rz = hashF(b + 3);
                float rs = hashF(b + 4);
                float rp = hashF(b + 5);
                float rv = hashF(b + 6);
                float rk = hashF(b + 7);

                float px = (rx * 2.0f - 1.0f) * 3.1f;
                if (edgesOnly && std::abs(px) < 1.15f) {
                    px = (px < 0.0f ? -1.0f : 1.0f) * (1.25f + hashF(b + 8) * 1.4f);
                }
                float py = (ry * 2.0f - 1.0f) * 1.75f;
                float pz = zMin + rz * (zMax - zMin);
                float sz = sizeMin + rs * (sizeMax - sizeMin);
                float phase = rp * 6.2831853f;
                float speed = 0.65f + rv * 0.85f;
                for (int c = 0; c < 6; ++c) {
                    out.push_back({px, py, pz, corners[c][0], corners[c][1], sz, phase, speed, rk});
                }
            }
        };

        buildBatch(bgParticleScratch_, 110, -5.8f, -2.0f, 0.032f, 0.115f, 1001U, false);
        buildBatch(fgParticleScratch_, 14, -2.2f, -1.1f, 0.095f, 0.220f, 7009U, true);

        glGenVertexArrays(1, &particleVao_);
        glGenBuffers(1, &particleVbo_);
        glBindVertexArray(particleVao_);
        glBindBuffer(GL_ARRAY_BUFFER, particleVbo_);
        glBufferData(GL_ARRAY_BUFFER, bgParticleScratch_.size() * sizeof(ParticleVert), nullptr, GL_DYNAMIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(ParticleVert), (void*)offsetof(ParticleVert, px));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(ParticleVert), (void*)offsetof(ParticleVert, ox));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(ParticleVert), (void*)offsetof(ParticleVert, size));
        glBindVertexArray(0);
    }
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

bool GLRenderer::createUyvyFBO(int w, int h) {
    if (uyvyFbo_) { glDeleteFramebuffers(1, &uyvyFbo_); uyvyFbo_ = 0; }
    if (uyvyFboTex_) { glDeleteTextures(1, &uyvyFboTex_); uyvyFboTex_ = 0; }
    int halfW = std::max(1, w / 2);
    glGenFramebuffers(1, &uyvyFbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, uyvyFbo_);
    glGenTextures(1, &uyvyFboTex_);
    glBindTexture(GL_TEXTURE_2D, uyvyFboTex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, halfW, std::max(1, h), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, uyvyFboTex_, 0);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return status == GL_FRAMEBUFFER_COMPLETE;
}

bool GLRenderer::init(int outputW, int outputH) {
    outW_ = std::max(1, outputW);
    outH_ = std::max(1, outputH);

    if (!createShaders()) return false;
    if (!createFBO(LOGICAL_W, LOGICAL_H)) return false;
    if (!createSlideFBOs()) return false;
    if (!createBlurFBOs()) return false;
    if (!createOutFBO(outW_, outH_)) return false;
    if (!createUyvyFBO(outW_, outH_)) return false;
    createHorizon3DGeometry();
    activeTargetFbo_ = fbo_;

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

    glGenVertexArrays(1, &glyphBatchVao_);
    glGenBuffers(1, &glyphBatchVbo_);
    glBindVertexArray(glyphBatchVao_);
    glBindBuffer(GL_ARRAY_BUFFER, glyphBatchVbo_);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GlyphVertex), (void*)offsetof(GlyphVertex, x));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GlyphVertex), (void*)offsetof(GlyphVertex, u));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GlyphVertex), (void*)offsetof(GlyphVertex, r));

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
    delProg(progGlyphBatch_);
    delProg(progRounded_);
    delProg(progRadial_);
    delProg(progColor_);
    delProg(progBlit_);
    delProg(progUyvy_);
    delProg(progGlass_);
    delProg(progShadow_);
    delProg(progBackdrop_);
    delProg(progVignette_);
    delProg(progHorizonBg_);
    delProg(prog3DMesh_);
    delProg(prog3DParticle_);
    delProg(progKawaseBlur_);
    delProg(progBloomExtract_);
    delProg(progBloomComposite_);
    delProg(progHorizonGlass_);
    delProg(progHorizonInset_);
    delProg(prog3DTexture_);
    delProg(prog3DBar_);
    delProg(progRadarSweep_);
    delProg(progHorizonLDLGlass_);
    delProg(progTransition_);
    delProg(prog3DTransition_);
    if (terrainIbo_) { glDeleteBuffers(1, &terrainIbo_); terrainIbo_ = 0; }
    if (terrainVbo_) { glDeleteBuffers(1, &terrainVbo_); terrainVbo_ = 0; }
    if (terrainVao_) { glDeleteVertexArrays(1, &terrainVao_); terrainVao_ = 0; }
    if (globeVbo_) { glDeleteBuffers(1, &globeVbo_); globeVbo_ = 0; }
    if (globeVao_) { glDeleteVertexArrays(1, &globeVao_); globeVao_ = 0; }
    if (particleVbo_) { glDeleteBuffers(1, &particleVbo_); particleVbo_ = 0; }
    if (particleVao_) { glDeleteVertexArrays(1, &particleVao_); particleVao_ = 0; }
    if (quadVbo_) { glDeleteBuffers(1, &quadVbo_); quadVbo_ = 0; }
    if (quadVao_) { glDeleteVertexArrays(1, &quadVao_); quadVao_ = 0; }
    if (dynVbo_) { glDeleteBuffers(1, &dynVbo_); dynVbo_ = 0; }
    if (dynVao_) { glDeleteVertexArrays(1, &dynVao_); dynVao_ = 0; }
    if (glyphBatchVbo_) { glDeleteBuffers(1, &glyphBatchVbo_); glyphBatchVbo_ = 0; }
    if (glyphBatchVao_) { glDeleteVertexArrays(1, &glyphBatchVao_); glyphBatchVao_ = 0; }
    destroyPBOs();
    if (fbo_) { glDeleteFramebuffers(1, &fbo_); fbo_ = 0; }
    if (fboColorTex_) { glDeleteTextures(1, &fboColorTex_); fboColorTex_ = 0; }
    if (fboDepth_) { glDeleteRenderbuffers(1, &fboDepth_); fboDepth_ = 0; }
    for (int i = 0; i < 2; ++i) {
        if (slideFbo_[i]) { glDeleteFramebuffers(1, &slideFbo_[i]); slideFbo_[i] = 0; }
        if (slideTex_[i]) { glDeleteTextures(1, &slideTex_[i]); slideTex_[i] = 0; }
        if (slideDepth_[i]) { glDeleteRenderbuffers(1, &slideDepth_[i]); slideDepth_[i] = 0; }
        if (blurFbo_[i]) { glDeleteFramebuffers(1, &blurFbo_[i]); blurFbo_[i] = 0; }
        if (blurTex_[i]) { glDeleteTextures(1, &blurTex_[i]); blurTex_[i] = 0; }
    }
    if (outFbo_) { glDeleteFramebuffers(1, &outFbo_); outFbo_ = 0; }
    if (outFboTex_) { glDeleteTextures(1, &outFboTex_); outFboTex_ = 0; }
    if (uyvyFbo_) { glDeleteFramebuffers(1, &uyvyFbo_); uyvyFbo_ = 0; }
    if (uyvyFboTex_) { glDeleteTextures(1, &uyvyFboTex_); uyvyFboTex_ = 0; }
}

void GLRenderer::destroyPBOs() {
    for (int i = 0; i < kPboSlots; ++i) {
        if (pbo_[i]) { glDeleteBuffers(1, &pbo_[i]); pbo_[i] = 0; }
    }
    pboSize_ = 0;
    pboWriteIdx_ = 0;
    pboFilled_ = 0;
}

void GLRenderer::resize(int outputW, int outputH) {
    int nw = std::max(1, outputW);
    int nh = std::max(1, outputH);
    if (nw != outW_ || nh != outH_) {
        outW_ = nw;
        outH_ = nh;
        destroyPBOs();
        createOutFBO(outW_, outH_);
        createUyvyFBO(outW_, outH_);
    }
}

void GLRenderer::beginFrame(Color clearColor) {
    clipStack_.clear();
    activeTargetFbo_ = fbo_;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glViewport(0, 0, LOGICAL_W, LOGICAL_H);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(clearColor.r, clearColor.g, clearColor.b, clearColor.a);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void GLRenderer::beginSlidePass(Color clearColor) {
    clipStack_.clear();
    activeTargetFbo_ = slideFbo_[activeSlideIdx_];
    glBindFramebuffer(GL_FRAMEBUFFER, activeTargetFbo_);
    glViewport(0, 0, LOGICAL_W, LOGICAL_H);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(clearColor.r, clearColor.g, clearColor.b, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void GLRenderer::endSlidePass() {
    clipStack_.clear();
    activeTargetFbo_ = fbo_;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glViewport(0, 0, LOGICAL_W, LOGICAL_H);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void GLRenderer::swapSlideFBOs() {
    activeSlideIdx_ = 1 - activeSlideIdx_;
}

void GLRenderer::runKawaseBlur(GLuint srcTex, float spreadScale) {
    if (!srcTex) return;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glViewport(0, 0, BLUR_W, BLUR_H);

    glUseProgram(progKawaseBlur_);
    glUniform2f(glGetUniformLocation(progKawaseBlur_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progKawaseBlur_, "uRect"), 0.0f, 0.0f, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progKawaseBlur_, "uUV"), 0, 0, 1, 1);
    glUniform1i(glGetUniformLocation(progKawaseBlur_, "uTex"), 0);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(quadVao_);

    // 2-pass Kawase blur (quarter-res 405x270): fast on RDNA APU while silky smooth for frosted glass
    // Pass 1: srcTex (1620x1080) -> blurFbo_[1]
    glBindFramebuffer(GL_FRAMEBUFFER, blurFbo_[1]);
    glBindTexture(GL_TEXTURE_2D, srcTex);
    glUniform2f(glGetUniformLocation(progKawaseBlur_, "uTexelSize"), 1.0f / (float)LOGICAL_W, 1.0f / (float)LOGICAL_H);
    glUniform1f(glGetUniformLocation(progKawaseBlur_, "uOffset"), 2.2f * spreadScale);
    glDrawArrays(GL_TRIANGLES, 0, 6);

    // Pass 2: blurTex_[1] -> blurFbo_[0] (final frosted glass backdrop sits in blurTex_[0])
    glBindFramebuffer(GL_FRAMEBUFFER, blurFbo_[0]);
    glBindTexture(GL_TEXTURE_2D, blurTex_[1]);
    glUniform2f(glGetUniformLocation(progKawaseBlur_, "uTexelSize"), 1.0f / (float)BLUR_W, 1.0f / (float)BLUR_H);
    glUniform1f(glGetUniformLocation(progKawaseBlur_, "uOffset"), 2.8f * spreadScale);
    glDrawArrays(GL_TRIANGLES, 0, 6);

    glBindVertexArray(0);

    // Strictly restore active render target, viewport, blend & scissor stack
    glBindFramebuffer(GL_FRAMEBUFFER, activeTargetFbo_);
    glViewport(0, 0, LOGICAL_W, LOGICAL_H);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    applyClip();
}

void GLRenderer::runBloomPipeline(GLuint srcTex) {
    if (!srcTex) return;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glViewport(0, 0, BLUR_W, BLUR_H);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(quadVao_);

    // 1. Soft-knee bright/accent extract: srcTex -> blurFbo_[1]
    glBindFramebuffer(GL_FRAMEBUFFER, blurFbo_[1]);
    glUseProgram(progBloomExtract_);
    glUniform2f(glGetUniformLocation(progBloomExtract_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progBloomExtract_, "uRect"), 0.0f, 0.0f, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progBloomExtract_, "uUV"), 0, 0, 1, 1);
    glUniform1i(glGetUniformLocation(progBloomExtract_, "uTex"), 0);
    glUniform1f(glGetUniformLocation(progBloomExtract_, "uThreshold"), 0.76f);
    glUniform1f(glGetUniformLocation(progBloomExtract_, "uKnee"), 0.25f);
    glBindTexture(GL_TEXTURE_2D, srcTex);
    glDrawArrays(GL_TRIANGLES, 0, 6);

    // 2. Wide Kawase bloom blur: blurFbo_[1] -> blurFbo_[0] -> blurFbo_[1]
    glUseProgram(progKawaseBlur_);
    glUniform2f(glGetUniformLocation(progKawaseBlur_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progKawaseBlur_, "uRect"), 0.0f, 0.0f, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progKawaseBlur_, "uUV"), 0, 0, 1, 1);
    glUniform1i(glGetUniformLocation(progKawaseBlur_, "uTex"), 0);
    glUniform2f(glGetUniformLocation(progKawaseBlur_, "uTexelSize"), 1.0f / (float)BLUR_W, 1.0f / (float)BLUR_H);

    glBindFramebuffer(GL_FRAMEBUFFER, blurFbo_[0]);
    glBindTexture(GL_TEXTURE_2D, blurTex_[1]);
    glUniform1f(glGetUniformLocation(progKawaseBlur_, "uOffset"), 1.8f);
    glDrawArrays(GL_TRIANGLES, 0, 6);

    glBindFramebuffer(GL_FRAMEBUFFER, blurFbo_[1]);
    glBindTexture(GL_TEXTURE_2D, blurTex_[0]);
    glUniform1f(glGetUniformLocation(progKawaseBlur_, "uOffset"), 3.4f);
    glDrawArrays(GL_TRIANGLES, 0, 6);

    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, activeTargetFbo_);
    glViewport(0, 0, LOGICAL_W, LOGICAL_H);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    applyClip();
}

void GLRenderer::captureGlassBackdrop() {
    runKawaseBlur(slideTex_[activeSlideIdx_], 1.15f);
}

void GLRenderer::captureGlassBackdropFromMain() {
    runKawaseBlur(fboColorTex_, 1.25f);
}

void GLRenderer::endFrame(bool blitToScreen, bool flipForReadback) {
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
    glUniform1i(u_.blitTex, 0);
    bool doFlip = flipForReadback && !blitToScreen;
    lastOutputFlipped_ = doFlip;
    glUniform1i(u_.blitFlipY, doFlip ? 1 : 0);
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

    // If GPU already flipped outFbo_ for readback, rows are already top-down (zero CPU memcpy!)
    if (!lastOutputFlipped_) {
        const size_t stride = static_cast<size_t>(outW) * 4;
        std::vector<uint8_t> row(stride);
        for (int y = 0; y < outH / 2; ++y) {
            uint8_t* a = outRgba.data() + y * stride;
            uint8_t* b = outRgba.data() + (outH - 1 - y) * stride;
            std::memcpy(row.data(), a, stride);
            std::memcpy(a, b, stride);
            std::memcpy(b, row.data(), stride);
        }
    }
    return true;
}

bool GLRenderer::readbackFboAsync(GLuint fbo, int readW, int readH, std::vector<uint8_t>& outBuf) {
    const size_t needSize = static_cast<size_t>(readW) * static_cast<size_t>(readH) * 4;
    if (!pbo_[0] || pboSize_ != needSize) {
        destroyPBOs();
        glGenBuffers(kPboSlots, pbo_);
        for (int i = 0; i < kPboSlots; ++i) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo_[i]);
            glBufferData(GL_PIXEL_PACK_BUFFER, needSize, nullptr, GL_STREAM_READ);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        pboSize_ = needSize;
    }

    // 1. Trigger async GPU DMA readback into pbo_[pboWriteIdx_] and FLUSH immediately
    //    so Mesa submits work to RDNA before the main thread sleeps (prevents alternating stalls).
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo_[pboWriteIdx_]);
    glReadPixels(0, 0, readW, readH, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glFlush();

    // 2. Map the oldest slot (submitted 2 frames / ~33ms ago at 60fps — already completed by GPU DMA)
    bool gotFrame = false;
    if (pboFilled_ >= kPboSlots - 1) {
        const int readIdx = (pboWriteIdx_ + 1) % kPboSlots;
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo_[readIdx]);
        void* ptr = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, needSize, GL_MAP_READ_BIT);
        if (ptr) {
            if (outBuf.size() != needSize) outBuf.resize(needSize);
            std::memcpy(outBuf.data(), ptr, needSize);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            gotFrame = true;
        }
    }

    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    pboWriteIdx_ = (pboWriteIdx_ + 1) % kPboSlots;
    pboFilled_ = std::min(pboFilled_ + 1, kPboSlots);
    return gotFrame;
}

bool GLRenderer::readbackRGBAAsync(std::vector<uint8_t>& outRgba, int& outW, int& outH) {
    outW = outW_;
    outH = outH_;
    return readbackFboAsync(outFbo_, outW_, outH_, outRgba);
}

bool GLRenderer::readbackUYVYAsync(std::vector<uint8_t>& outUyvy, int& outW, int& outH) {
    outW = outW_;
    outH = outH_;
    const int halfW = std::max(1, outW_ / 2);
    glBindFramebuffer(GL_FRAMEBUFFER, uyvyFbo_);
    glViewport(0, 0, halfW, outH_);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glUseProgram(progUyvy_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, outFboTex_);
    glUniform1i(u_.uyvyTex, 0);
    glUniform1i(u_.uyvySrcWidth, outW_);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
    glEnable(GL_BLEND);
    return readbackFboAsync(uyvyFbo_, halfW, outH_, outUyvy);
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
    glUniform2f(u_.colLogical, (float)LOGICAL_W, (float)LOGICAL_H);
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
    glUniform2f(u_.rLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.rRect, x, y, w, h);
    glUniform4f(u_.rUV, 0, 0, 1, 1);
    glUniform2f(u_.rSize, w, h);
    glUniform1f(u_.rRadius, radius);
    glUniform4f(u_.rFillTop, fillTop.r, fillTop.g, fillTop.b, fillTop.a);
    glUniform4f(u_.rFillBot, fillBot.r, fillBot.g, fillBot.b, fillBot.a);
    glUniform1f(u_.rBorderW, borderWidth);
    glUniform4f(u_.rBorderCol, borderColor.r, borderColor.g, borderColor.b, borderColor.a);
    glUniform1i(u_.rHoriz, horizontalGrad ? 1 : 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawDropShadow(float x, float y, float w, float h, float radius,
                                float spread, float offsetY, float alpha) {
    if (w <= 0 || h <= 0 || alpha <= 0.005f) return;
    float pad = spread;
    float qx = x - pad;
    float qy = y - pad + offsetY;
    float qw = w + pad * 2.0f;
    float qh = h + pad * 2.0f;
    glUseProgram(progShadow_);
    glUniform2f(u_.shLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.shRect, qx, qy, qw, qh);
    glUniform4f(u_.shUV, 0, 0, 1, 1);
    glUniform2f(u_.shSize, qw, qh);
    glUniform2f(u_.shBoxSize, w, h);
    glUniform1f(u_.shRadius, radius);
    glUniform1f(u_.shSpread, spread);
    glUniform1f(u_.shAlpha, alpha);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawGlassOverlay(float x, float y, float w, float h, float radius,
                                  float timeSec, float alpha, bool severe) {
    if (w <= 0 || h <= 0 || alpha <= 0.01f) return;
    glUseProgram(progGlass_);
    glUniform2f(glGetUniformLocation(progGlass_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progGlass_, "uRect"), x, y, w, h);
    glUniform4f(glGetUniformLocation(progGlass_, "uUV"), 0, 0, 1, 1);
    glUniform2f(glGetUniformLocation(progGlass_, "uSize"), w, h);
    glUniform1f(glGetUniformLocation(progGlass_, "uRadius"), radius);
    glUniform1f(glGetUniformLocation(progGlass_, "uTime"), timeSec);
    glUniform1f(glGetUniformLocation(progGlass_, "uAlpha"), alpha);
    glUniform1i(glGetUniformLocation(progGlass_, "uSevere"), severe ? 1 : 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawBroadcastBackdrop(float timeSec, int weatherMood, float alpha) {
    if (alpha <= 0.005f) return;
    glUseProgram(progBackdrop_);
    glUniform2f(glGetUniformLocation(progBackdrop_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progBackdrop_, "uRect"), 0.0f, 0.0f, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progBackdrop_, "uUV"), 0, 0, 1, 1);
    glUniform1f(glGetUniformLocation(progBackdrop_, "uTime"), timeSec);
    glUniform1i(glGetUniformLocation(progBackdrop_, "uMood"), weatherMood);
    glUniform1f(glGetUniformLocation(progBackdrop_, "uAlpha"), alpha);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawVignette(float strength) {
    if (strength <= 0.005f) return;
    glUseProgram(progVignette_);
    glUniform2f(u_.vigLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.vigRect, 0.0f, 0.0f, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.vigUV, 0, 0, 1, 1);
    glUniform1f(u_.vigStrength, strength);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

// =============================================================================
// Horizon 2027 RDNA OpenGL 2D & 3D Broadcast Effect Methods
// =============================================================================

void GLRenderer::drawHorizonBackdrop(float timeSec, int weatherMood, float alpha) {
    if (alpha <= 0.005f) return;
    glUseProgram(progHorizonBg_);
    glUniform2f(u_.hbLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.hbRect, 0.0f, 0.0f, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.hbUV, 0, 0, 1, 1);
    glUniform1f(u_.hbTime, timeSec);
    glUniform1i(u_.hbMood, weatherMood);
    glUniform1f(u_.hbAlpha, alpha);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawHorizon3DScene(float timeSec, int weatherMood, float alpha) {
    if (alpha <= 0.005f) return;

    const float aspect = static_cast<float>(LOGICAL_W) / static_cast<float>(LOGICAL_H);
    float proj[16], camRx[16], camT[16], vp[16];
    mat4Perspective(proj, 44.0f * kPiF / 180.0f, aspect, 0.1f, 30.0f);
    // Subtle camera pitch looking gently down across the wave horizon
    mat4RotateX(camRx, 0.23f);
    mat4Translate(camT, 0.0f, -1.02f, -0.35f);
    float view[16];
    mat4Mul(view, camRx, camT);
    mat4Mul(vp, proj, view);

    // Mood-adaptive accent colors matching Horizon 2027 palette
    Color baseCol = Color::hex(0x38bdf8, 0.20f * alpha);
    Color crestCol = Color::hex(0xbae6fd, 1.0f);
    if (weatherMood == 0) {
        baseCol = Color::hex(0x38bdf8, 0.18f * alpha);
        crestCol = Color::hex(0xfde68a, 1.0f);
    } else if (weatherMood == 2) {
        baseCol = Color::hex(0x0ea5e9, 0.22f * alpha);
        crestCol = Color::hex(0x7dd3fc, 1.0f);
    } else if (weatherMood == 3) {
        baseCol = Color::hex(0x7dd3fc, 0.22f * alpha);
        crestCol = Color::hex(0xf8fafc, 1.0f);
    } else if (weatherMood == 4) {
        baseCol = Color::hex(0xe11d48, 0.24f * alpha);
        crestCol = Color::hex(0xfda4af, 1.0f);
    }

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE); // Additive luminous wireframe depth
    glDisable(GL_DEPTH_TEST);
    glUseProgram(prog3DMesh_);

    // 1. 3D Horizon Barometric Wave Terrain Grid
    if (terrainVao_ && terrainIndexCount_ > 0) {
        float model[16], mvp[16];
        mat4Translate(model, 0.0f, -0.25f, 0.15f);
        mat4Mul(mvp, vp, model);
        glUniformMatrix4fv(glGetUniformLocation(prog3DMesh_, "uMVP"), 1, GL_FALSE, mvp);
        glUniform1f(glGetUniformLocation(prog3DMesh_, "uTime"), timeSec);
        glUniform1f(glGetUniformLocation(prog3DMesh_, "uWaveAmp"), 0.16f);
        glUniform1i(glGetUniformLocation(prog3DMesh_, "uMood"), weatherMood);
        glUniform4f(glGetUniformLocation(prog3DMesh_, "uColor"), baseCol.r, baseCol.g, baseCol.b, baseCol.a);
        glUniform3f(glGetUniformLocation(prog3DMesh_, "uCrestColor"), crestCol.r, crestCol.g, crestCol.b);
        glUniform1f(glGetUniformLocation(prog3DMesh_, "uNearZ"), 1.0f);
        glUniform1f(glGetUniformLocation(prog3DMesh_, "uFarZ"), 6.2f);
        glBindVertexArray(terrainVao_);
        glDrawElements(GL_LINES, terrainIndexCount_, GL_UNSIGNED_INT, nullptr);
    }

    // 2. 3D Orbital Telemetry Globe in upper-right background studio space
    if (globeVao_ && globeVertCount_ > 0) {
        float tPos[16], rTilt[16], rSpin[16], tmp[16], model[16], mvp[16];
        // Positioned subtly upper-right behind the translucent frosted glass panel
        mat4Translate(tPos, 1.38f, 0.42f, -3.55f);
        mat4RotateZ(rTilt, -0.34f);
        mat4RotateY(rSpin, timeSec * 0.14f);
        mat4Mul(tmp, rTilt, rSpin);
        mat4Mul(model, tPos, tmp);
        mat4Mul(mvp, proj, model);

        Color globeCol = (weatherMood == 4) ? Color::hex(0xf43f5e, 0.24f * alpha)
                                            : Color::hex(0x38bdf8, 0.22f * alpha);
        glUniformMatrix4fv(glGetUniformLocation(prog3DMesh_, "uMVP"), 1, GL_FALSE, mvp);
        glUniform1f(glGetUniformLocation(prog3DMesh_, "uTime"), timeSec);
        glUniform1f(glGetUniformLocation(prog3DMesh_, "uWaveAmp"), 0.0f);
        glUniform1i(glGetUniformLocation(prog3DMesh_, "uMood"), weatherMood);
        glUniform4f(glGetUniformLocation(prog3DMesh_, "uColor"), globeCol.r, globeCol.g, globeCol.b, globeCol.a);
        glUniform3f(glGetUniformLocation(prog3DMesh_, "uCrestColor"), crestCol.r, crestCol.g, crestCol.b);
        glUniform1f(glGetUniformLocation(prog3DMesh_, "uNearZ"), 2.4f);
        glUniform1f(glGetUniformLocation(prog3DMesh_, "uFarZ"), 4.6f);
        glBindVertexArray(globeVao_);
        glDrawArrays(GL_LINES, 0, globeVertCount_);
    }

    glBindVertexArray(0);
    // Restore standard alpha blending
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void GLRenderer::drawHorizon3DParticles(float timeSec, int weatherMood, float alpha, bool foregroundLayer) {
    if (alpha <= 0.005f || !particleVao_) return;
    const auto& batch = foregroundLayer ? fgParticleScratch_ : bgParticleScratch_;
    if (batch.empty()) return;

    const float aspect = static_cast<float>(LOGICAL_W) / static_cast<float>(LOGICAL_H);
    float proj[16], driftCam[16], vp[16];
    mat4Perspective(proj, 44.0f * kPiF / 180.0f, aspect, 0.1f, 20.0f);
    // Very gentle camera parallax drift for depth sensation
    mat4Translate(driftCam, std::sin(timeSec * 0.16f) * 0.08f, std::cos(timeSec * 0.13f) * 0.04f, 0.0f);
    mat4Mul(vp, proj, driftCam);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glDisable(GL_DEPTH_TEST);

    glUseProgram(prog3DParticle_);
    glUniformMatrix4fv(glGetUniformLocation(prog3DParticle_, "uVP"), 1, GL_FALSE, vp);
    glUniform1f(glGetUniformLocation(prog3DParticle_, "uTime"), timeSec);
    glUniform1i(glGetUniformLocation(prog3DParticle_, "uMood"), weatherMood);
    glUniform1f(glGetUniformLocation(prog3DParticle_, "uAspect"), aspect);
    glUniform1f(glGetUniformLocation(prog3DParticle_, "uAlpha"), alpha);
    glUniform1i(glGetUniformLocation(prog3DParticle_, "uForeground"), foregroundLayer ? 1 : 0);

    glBindVertexArray(particleVao_);
    glBindBuffer(GL_ARRAY_BUFFER, particleVbo_);
    glBufferData(GL_ARRAY_BUFFER, batch.size() * sizeof(ParticleVert), batch.data(), GL_DYNAMIC_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(batch.size()));
    glBindVertexArray(0);

    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void GLRenderer::drawHorizonGlassPanel(float x, float y, float w, float h, float radius,
                                       float timeSec, float alpha, bool severe,
                                       float accentX, float accentW) {
    if (w <= 0 || h <= 0 || alpha <= 0.005f) return;
    glUseProgram(progHorizonGlass_);
    glUniform2f(u_.hgLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.hgRect, x, y, w, h);
    glUniform4f(u_.hgUV, 0, 0, 1, 1);
    glUniform2f(u_.hgSize, w, h);
    glUniform1f(u_.hgRadius, radius);
    glUniform1f(u_.hgTime, timeSec);
    glUniform1f(u_.hgAlpha, alpha);
    glUniform1i(u_.hgSevere, severe ? 1 : 0);
    glUniform1f(u_.hgAccentX, accentX);
    glUniform1f(u_.hgAccentW, accentW);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, blurTex_[0]);
    glUniform1i(u_.hgBlurTex, 0);

    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawHorizonInsetCard(float x, float y, float w, float h, float radius,
                                      float timeSec, float phaseOffset, float alpha,
                                      bool highlight, bool severe) {
    if (w <= 0 || h <= 0 || alpha <= 0.005f) return;
    glUseProgram(progHorizonInset_);
    glUniform2f(u_.hiLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.hiRect, x, y, w, h);
    glUniform4f(u_.hiUV, 0, 0, 1, 1);
    glUniform2f(u_.hiSize, w, h);
    glUniform1f(u_.hiRadius, radius);
    glUniform1f(u_.hiTime, timeSec);
    glUniform1f(u_.hiPhase, phaseOffset);
    glUniform1f(u_.hiAlpha, alpha);
    glUniform1i(u_.hiHighlight, highlight ? 1 : 0);
    glUniform1i(u_.hiSevere, severe ? 1 : 0);

    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawTexture3D(GLuint tex, float x, float y, float w, float h,
                               float yawDeg, float pitchDeg, float scale,
                               float cornerRadius, float timeSec, Color tint) {
    if (!tex || w <= 0 || h <= 0 || tint.a <= 0.002f) return;

    const float aspect = static_cast<float>(LOGICAL_W) / static_cast<float>(LOGICAL_H);
    const float fov = 38.0f * kPiF / 180.0f;
    const float dist = 2.4f;
    const float halfH = dist * std::tan(fov * 0.5f);
    const float halfW = halfH * aspect;

    // Exact pixel-to-view mapping so yaw=pitch=0, scale=1 matches (x,y,w,h) 1:1
    float cxPx = x + w * 0.5f;
    float cyPx = y + h * 0.5f;
    float vx = ((cxPx - LOGICAL_W * 0.5f) / (LOGICAL_W * 0.5f)) * halfW;
    float vy = ((LOGICAL_H * 0.5f - cyPx) / (LOGICAL_H * 0.5f)) * halfH;
    float wWorld = (w / static_cast<float>(LOGICAL_W)) * (2.0f * halfW);
    float hWorld = (h / static_cast<float>(LOGICAL_H)) * (2.0f * halfH);

    float proj[16], tPos[16], rY[16], rX[16], sc[16], tmp1[16], tmp2[16], model[16], mvp[16];
    mat4Perspective(proj, fov, aspect, 0.2f, 20.0f);
    mat4Translate(tPos, vx, vy, -dist);
    mat4RotateY(rY, yawDeg * kPiF / 180.0f);
    mat4RotateX(rX, pitchDeg * kPiF / 180.0f);
    mat4Scale(sc, scale, scale, 1.0f);
    mat4Mul(tmp1, rY, rX);
    mat4Mul(tmp2, tmp1, sc);
    mat4Mul(model, tPos, tmp2);
    mat4Mul(mvp, proj, model);

    glUseProgram(prog3DTexture_);
    glUniformMatrix4fv(u_.t3MVP, 1, GL_FALSE, mvp);
    glUniform2f(u_.t3WorldSize, wWorld, hWorld);
    glUniform4f(u_.t3Tint, tint.r, tint.g, tint.b, tint.a);
    glUniform2f(u_.t3SizePx, w, h);
    glUniform1f(u_.t3Radius, cornerRadius);
    glUniform1f(u_.t3TiltSheen, (yawDeg * 0.04f + pitchDeg * 0.03f));
    glUniform1f(u_.t3Time, timeSec);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(u_.t3Tex, 0);

    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::draw3DGlassBar(float x, float y, float w, float h, float radius,
                                Color topCol, Color botCol, float timeSec, float phase, float alpha) {
    if (w <= 0 || h <= 0 || alpha <= 0.005f) return;
    glUseProgram(prog3DBar_);
    glUniform2f(u_.b3Logical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.b3Rect, x, y, w, h);
    glUniform4f(u_.b3UV, 0, 0, 1, 1);
    glUniform2f(u_.b3Size, w, h);
    glUniform1f(u_.b3Radius, radius);
    glUniform4f(u_.b3Top, topCol.r, topCol.g, topCol.b, topCol.a);
    glUniform4f(u_.b3Bot, botCol.r, botCol.g, botCol.b, botCol.a);
    glUniform1f(u_.b3Time, timeSec);
    glUniform1f(u_.b3Phase, phase);
    glUniform1f(u_.b3Alpha, alpha);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawRadarSweep(float cx, float cy, float maxRadius, float timeSec, float alpha, bool severe) {
    if (maxRadius <= 1.0f || alpha <= 0.005f) return;
    glUseProgram(progRadarSweep_);
    glUniform2f(glGetUniformLocation(progRadarSweep_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progRadarSweep_, "uRect"), cx - maxRadius, cy - maxRadius, maxRadius * 2.0f, maxRadius * 2.0f);
    glUniform4f(glGetUniformLocation(progRadarSweep_, "uUV"), 0, 0, 1, 1);
    glUniform1f(glGetUniformLocation(progRadarSweep_, "uTime"), timeSec);
    glUniform1f(glGetUniformLocation(progRadarSweep_, "uAlpha"), alpha);
    glUniform1i(glGetUniformLocation(progRadarSweep_, "uSevere"), severe ? 1 : 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawHorizonLDLGlass(float yTop, float h, float timeSec, float slideProgress,
                                     bool severe, bool showMidLine) {
    if (h <= 0.0f) return;
    glUseProgram(progHorizonLDLGlass_);
    glUniform2f(u_.ldlLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.ldlRect, 0.0f, yTop, (float)LOGICAL_W, h);
    glUniform4f(u_.ldlUV, 0, 0, 1, 1);
    glUniform2f(u_.ldlSize, (float)LOGICAL_W, h);
    glUniform1f(u_.ldlTime, timeSec);
    glUniform1f(u_.ldlProg, slideProgress);
    glUniform1i(u_.ldlSevere, severe ? 1 : 0);
    glUniform1i(u_.ldlMidLine, showMidLine ? 1 : 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, blurTex_[0]);
    glUniform1i(u_.ldlBlurTex, 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::draw3DTransitionQuad(GLuint tex, const float mvp[16], float shade, float edgeGlow,
                                      Color edgeColor, float rimAmount) {
    const float aspect = static_cast<float>(LOGICAL_W) / static_cast<float>(LOGICAL_H);
    const float fov = 42.0f * kPiF / 180.0f;
    const float dist = 2.0f;
    const float halfH = dist * std::tan(fov * 0.5f);
    const float halfW = halfH * aspect;

    glUseProgram(prog3DTransition_);
    glUniformMatrix4fv(glGetUniformLocation(prog3DTransition_, "uMVP"), 1, GL_FALSE, mvp);
    glUniform2f(glGetUniformLocation(prog3DTransition_, "uWorldSize"), halfW * 2.0f, halfH * 2.0f);
    glUniform1f(glGetUniformLocation(prog3DTransition_, "uShade"), shade);
    glUniform1f(glGetUniformLocation(prog3DTransition_, "uEdgeGlow"), edgeGlow);
    glUniform3f(glGetUniformLocation(prog3DTransition_, "uEdgeColor"), edgeColor.r, edgeColor.g, edgeColor.b);
    glUniform1f(glGetUniformLocation(prog3DTransition_, "uRimAmount"), rimAmount);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(glGetUniformLocation(prog3DTransition_, "uTex"), 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::compositeSlideWithBloom(float timeSec, float bloomStrength) {
    GLuint currTex = slideTex_[activeSlideIdx_];
    runBloomPipeline(currTex);

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(progBloomComposite_);
    glUniform2f(glGetUniformLocation(progBloomComposite_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progBloomComposite_, "uRect"), 0.0f, 0.0f, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progBloomComposite_, "uUV"), 0, 0, 1, 1);
    glUniform1f(glGetUniformLocation(progBloomComposite_, "uBloomStrength"), bloomStrength);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, currTex);
    glUniform1i(glGetUniformLocation(progBloomComposite_, "uSlideTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, blurTex_[1]);
    glUniform1i(glGetUniformLocation(progBloomComposite_, "uBloomTex"), 1);

    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void GLRenderer::drawSlideTransition(TransitionType type, float progress, float timeSec, bool severe) {
    GLuint currTex = slideTex_[activeSlideIdx_];
    GLuint prevTex = slideTex_[1 - activeSlideIdx_];
    float p = std::clamp(progress, 0.0f, 1.0f);

    if (type == TransitionType::PerspectiveSwing3D || type == TransitionType::CubeTurn3D) {
        // Render live dark Horizon backdrop behind turning 3D glass faces
        glDisable(GL_DEPTH_TEST);
        drawHorizonBackdrop(timeSec, severe ? 4 : 1, 1.0f);
        drawHorizon3DParticles(timeSec, severe ? 4 : 1, 0.55f, false);

        const float aspect = static_cast<float>(LOGICAL_W) / static_cast<float>(LOGICAL_H);
        const float fov = 42.0f * kPiF / 180.0f;
        const float dist = 2.0f;
        const float halfH = dist * std::tan(fov * 0.5f);
        const float halfW = halfH * aspect;
        const float e = easeInOutCubicF(p);
        const float bell = std::sin(e * kPiF);

        float proj[16];
        mat4Perspective(proj, fov, aspect, 0.2f, 25.0f);

        Color edgeCol = severe ? Color::hex(0xe11d48) : Color::hex(0x38bdf8);

        glEnable(GL_DEPTH_TEST);
        glClear(GL_DEPTH_BUFFER_BIT);
        glDisable(GL_BLEND);

        if (type == TransitionType::CubeTurn3D) {
            // True 3D 90° beveled glass prism turn around vertical center axis
            float zPush = -dist - halfW - bell * 0.42f;
            float cubeAngle = e * (kPiF * 0.5f);

            // Outgoing face rotates from 0 -> -90 deg
            {
                float tPivot[16], rY[16], tFace[16], tmp[16], model[16], mvp[16];
                mat4Translate(tPivot, 0.0f, 0.0f, zPush);
                mat4RotateY(rY, -cubeAngle);
                mat4Translate(tFace, 0.0f, 0.0f, halfW);
                mat4Mul(tmp, tPivot, rY);
                mat4Mul(model, tmp, tFace);
                mat4Mul(mvp, proj, model);
                float shade = 1.0f - 0.38f * e;
                draw3DTransitionQuad(prevTex, mvp, shade, bell * 0.44f, edgeCol, 0.25f * bell);
            }
            // Incoming face rotates from +90 -> 0 deg
            {
                float tPivot[16], rY[16], tFace[16], tmp[16], model[16], mvp[16];
                mat4Translate(tPivot, 0.0f, 0.0f, zPush);
                mat4RotateY(rY, (kPiF * 0.5f) - cubeAngle);
                mat4Translate(tFace, 0.0f, 0.0f, halfW);
                mat4Mul(tmp, tPivot, rY);
                mat4Mul(model, tmp, tFace);
                mat4Mul(mvp, proj, model);
                float shade = 0.62f + 0.38f * e;
                draw3DTransitionQuad(currTex, mvp, shade, bell * 0.44f, edgeCol, 0.25f * bell);
            }
        } else {
            // PerspectiveSwing3D: outgoing swings back left & recedes, incoming swings forward from right
            // Outgoing face
            {
                float tPos[16], rY[16], sc[16], tmp[16], model[16], mvp[16];
                float xOff = -e * halfW * 1.95f;
                float zOff = -dist - e * 0.95f;
                float yaw = -e * (kPiF * 0.40f);
                float s = 1.0f - e * 0.14f;
                mat4Translate(tPos, xOff, 0.0f, zOff);
                mat4RotateY(rY, yaw);
                mat4Scale(sc, s, s, 1.0f);
                mat4Mul(tmp, tPos, rY);
                mat4Mul(model, tmp, sc);
                mat4Mul(mvp, proj, model);
                draw3DTransitionQuad(prevTex, mvp, 1.0f - 0.32f * e, bell * 0.40f, edgeCol, 0.22f * bell);
            }
            // Incoming face
            {
                float tPos[16], rY[16], sc[16], tmp[16], model[16], mvp[16];
                float xOff = (1.0f - e) * halfW * 1.95f;
                float zOff = -dist - (1.0f - e) * 0.95f;
                float yaw = (1.0f - e) * (kPiF * 0.40f);
                float s = 0.86f + e * 0.14f;
                mat4Translate(tPos, xOff, 0.0f, zOff);
                mat4RotateY(rY, yaw);
                mat4Scale(sc, s, s, 1.0f);
                mat4Mul(tmp, tPos, rY);
                mat4Mul(model, tmp, sc);
                mat4Mul(mvp, proj, model);
                draw3DTransitionQuad(currTex, mvp, 0.68f + 0.32f * e, bell * 0.40f, edgeCol, 0.22f * bell);
            }
        }

        glDisable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        return;
    }

    // 2D / Radial / Depth-Zoom Dual-FBO Shader Transitions with Optical Bloom
    runBloomPipeline(currTex);
    int mode = 0;
    if (type == TransitionType::GlassIris2D) mode = 1;
    else if (type == TransitionType::DepthZoom3D) mode = 2;
    else if (type == TransitionType::AlertCrimsonSweep) mode = 3;

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(progTransition_);
    glUniform2f(glGetUniformLocation(progTransition_, "uLogicalSize"), (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progTransition_, "uRect"), 0.0f, 0.0f, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(glGetUniformLocation(progTransition_, "uUV"), 0, 0, 1, 1);
    glUniform1f(glGetUniformLocation(progTransition_, "uProgress"), p);
    glUniform1i(glGetUniformLocation(progTransition_, "uMode"), mode);
    glUniform1f(glGetUniformLocation(progTransition_, "uTime"), timeSec);
    glUniform1i(glGetUniformLocation(progTransition_, "uSevere"), severe ? 1 : 0);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, prevTex);
    glUniform1i(glGetUniformLocation(progTransition_, "uPrevTex"), 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, currTex);
    glUniform1i(glGetUniformLocation(progTransition_, "uCurrTex"), 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, blurTex_[1]);
    glUniform1i(glGetUniformLocation(progTransition_, "uBloomTex"), 2);

    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void GLRenderer::drawRadialGlow(float cx, float cy, float rx, float ry, Color innerColor, Color outerColor) {
    if (rx <= 0 || ry <= 0) return;
    glUseProgram(progRadial_);
    glUniform2f(u_.radLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.radRect, cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
    glUniform4f(u_.radUV, 0, 0, 1, 1);
    glUniform4f(u_.radInner, innerColor.r, innerColor.g, innerColor.b, innerColor.a);
    glUniform4f(u_.radOuter, outerColor.r, outerColor.g, outerColor.b, outerColor.a);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawTexture(GLuint tex, float x, float y, float w, float h,
                             Color tint, float u0, float v0, float u1, float v1,
                             float cornerRadius) {
    if (!tex || w <= 0 || h <= 0 || tint.a <= 0.001f) return;
    glUseProgram(progTex_);
    glUniform2f(u_.tLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.tRect, x, y, w, h);
    glUniform4f(u_.tUV, u0, v0, u1, v1);
    glUniform4f(u_.tTint, tint.r, tint.g, tint.b, tint.a);
    glUniform2f(u_.tSize, w, h);
    glUniform1f(u_.tRadius, cornerRadius);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(u_.tTex, 0);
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
    glUniform2f(u_.gLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glUniform4f(u_.gRect, x, y, w, h);
    glUniform4f(u_.gUV, u0, v0, u1, v1);
    glUniform4f(u_.gColor, color.r, color.g, color.b, color.a);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlasTex);
    glUniform1i(u_.gTex, 0);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glBindVertexArray(0);
}

void GLRenderer::drawGlyphBatch(GLuint atlasTex, const GlyphVertex* verts, size_t vertCount) {
    if (!atlasTex || !verts || vertCount == 0) return;
    glUseProgram(progGlyphBatch_);
    glUniform2f(u_.gbLogical, (float)LOGICAL_W, (float)LOGICAL_H);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlasTex);
    glUniform1i(u_.gbTex, 0);
    glBindVertexArray(glyphBatchVao_);
    glBindBuffer(GL_ARRAY_BUFFER, glyphBatchVbo_);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertCount * sizeof(GlyphVertex)), verts, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertCount));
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

void GLRenderer::drawTaperedPolyline(const std::vector<Vec2>& pts, float tailWidth, float headWidth,
                                     Color tailColor, Color headColor) {
    if (pts.size() < 2) return;
    const size_t n = pts.size();
    const size_t segs = n - 1;
    std::vector<float> verts;
    verts.reserve(segs * 36);

    auto lerpCol = [](const Color& a, const Color& b, float t) -> Color {
        return {
            a.r + (b.r - a.r) * t,
            a.g + (b.g - a.g) * t,
            a.b + (b.b - a.b) * t,
            a.a + (b.a - a.a) * t
        };
    };

    for (size_t i = 0; i < segs; ++i) {
        Vec2 a = pts[i];
        Vec2 b = pts[i + 1];
        float dx = b.x - a.x;
        float dy = b.y - a.y;
        float len = std::hypot(dx, dy);
        if (len < 0.001f) continue;

        float t0 = static_cast<float>(i) / static_cast<float>(segs);
        float t1 = static_cast<float>(i + 1) / static_cast<float>(segs);
        float w0 = (tailWidth + (headWidth - tailWidth) * t0) * 0.5f;
        float w1 = (tailWidth + (headWidth - tailWidth) * t1) * 0.5f;
        Color c0 = lerpCol(tailColor, headColor, t0);
        Color c1 = lerpCol(tailColor, headColor, t1);

        float nx = -dy / len;
        float ny =  dx / len;
        auto push = [&](float px, float py, const Color& c) {
            verts.push_back(px); verts.push_back(py);
            verts.push_back(c.r); verts.push_back(c.g);
            verts.push_back(c.b); verts.push_back(c.a);
        };
        push(a.x + nx * w0, a.y + ny * w0, c0);
        push(b.x + nx * w1, b.y + ny * w1, c1);
        push(b.x - nx * w1, b.y - ny * w1, c1);
        push(a.x + nx * w0, a.y + ny * w0, c0);
        push(b.x - nx * w1, b.y - ny * w1, c1);
        push(a.x - nx * w0, a.y - ny * w0, c0);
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

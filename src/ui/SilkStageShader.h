#ifndef SILKSTAGESHADER_H
#define SILKSTAGESHADER_H

/// @file SilkStageShader.h
/// @brief 宽窗动感视图的 GLSL 源码。
/// @note 用 GLSL 1.20 保持 Windows 默认兼容配置可用；顶点只铺一张全屏四边形，
///       声球/开放丝带/低频波全部在片元着色器里按解析式绘制，因此丝带不是
///       QPainter 那种闭合椭圆环，而是横穿画面、带暗侧与折痕的宽丝绸。

inline const char *kSilkStageVertexShader = R"(#version 120
attribute vec2 aPos;
void main()
{
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)";

inline const char *kSilkStageFragmentShader = R"(#version 120

uniform vec2  uRes;
uniform float uTime;
uniform float uEnergy;
uniform float uLow;
uniform float uMid;
uniform float uHigh;
uniform float uLightTheme;
uniform float uHasCover;
uniform vec2  uOrbCenter;
uniform float uOrbRadius;

uniform vec3 uOrbDeep;
uniform vec3 uOrbCore;
uniform vec3 uOrbWarm;
uniform vec3 uOrbCool;
uniform vec3 uOrbRim;
uniform vec3 uRibbonA;
uniform vec3 uRibbonB;
uniform vec3 uRibbonC;
uniform vec3 uRibbonEdge;
uniform vec3 uWave;
uniform vec3 uHorizon;

uniform sampler2D uCover;

float hash21(vec2 p)
{
    return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453);
}

float noise21(vec2 p)
{
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + vec2(1.0, 0.0));
    float c = hash21(i + vec2(0.0, 1.0));
    float d = hash21(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

float fbm(vec2 p)
{
    float v = 0.0;
    float amp = 0.5;
    for (int i = 0; i < 4; ++i) {
        v += amp * noise21(p);
        p = p * 2.03 + 11.7;
        amp *= 0.52;
    }
    return v;
}

vec4 over(vec4 dst, vec4 src)
{
    float a = src.a + dst.a * (1.0 - src.a);
    vec3 rgb = (src.rgb * src.a + dst.rgb * dst.a * (1.0 - src.a)) / max(a, 0.0001);
    return vec4(rgb, a);
}

/// 一条开放宽丝绸：中心线横穿整幅画面，不闭环；宽度沿 x 呼吸，
/// 横截面做下侧暗、上侧受光、边缘高光，折痕用低频调制。
vec4 silkRibbon(vec2 p, float baseY, float slope, float amp, float phase,
                float halfW, float freq, vec3 colA, vec3 colB, float alphaScale)
{
    float aspect = uRes.x / uRes.y;
    float xn = p.x / uRes.y;
    float cy = baseY + slope * p.x
             + amp * sin(xn * freq + phase + uTime * 0.34)
             + amp * 0.32 * sin(xn * freq * 2.15 - phase * 1.6 + uTime * 0.19);
    float hw = halfW * (0.82 + 0.26 * sin(xn * 3.6 + phase * 1.9 + uTime * 0.26))
             * (0.85 + 0.30 * uEnergy);
    float d = (p.y - cy) / max(hw, 1.0);
    float mask = 1.0 - smoothstep(0.90, 1.04, abs(d));
    if (mask <= 0.001)
        return vec4(0.0);

    float t = (d + 0.30) / 0.50;
    float lit = exp(-t * t);
    float sheenT = (d - 0.06) / 0.24;
    float sheen = exp(-sheenT * sheenT);
    float e = (abs(d) - 0.92) / 0.09;
    float edge = exp(-e * e);
    float fold = 0.78 + 0.30 * sin(xn * 7.5 + phase * 2.3 - uTime * 0.42);
    vec3 base = mix(colA, colB, 0.5 + 0.5 * sin(xn * 2.1 + phase + uTime * 0.12));
    vec3 c = base * (0.14 + 0.52 * lit + 0.50 * sheen) * fold;
    // 下侧压暗：丝绸背面不接光，只有上侧受光带和边缘高光，才有布料厚度。
    c = mix(c, uOrbDeep * 0.55, smoothstep(0.18, 0.95, d) * 0.55);
    c += uRibbonEdge * edge * (0.38 + 0.18 * uEnergy);
    c += vec3(0.10, 0.06, 0.15) * lit
       * (0.5 + 0.5 * sin(xn * 4.2 + uTime * 0.55));
    float a = mask * alphaScale * (0.66 + 0.22 * lit);
    a *= smoothstep(0.0, 0.045, xn) * smoothstep(0.0, 0.045, aspect - xn);
    return vec4(c, a);
}

/// 透明玻璃声球：内部 fbm 等离子流动，封面只占球芯；边缘有菲涅耳亮边
/// 和椭圆高光，外部只留很淡的冷暖光晕，避免变成实心塑料球。
vec4 glassOrb(vec2 p)
{
    vec2 g = (p - uOrbCenter) / uOrbRadius;
    float r2 = dot(g, g);
    float r = sqrt(r2);
    if (r > 1.85)
        return vec4(0.0);

    vec3 haloColor = mix(uOrbCool, uOrbWarm, 0.5 + 0.5 * sin(uTime * 0.45));
    if (r > 1.0) {
        float halo = pow(max(0.0, 1.0 - (r - 1.0) / 0.85), 3.0);
        return vec4(haloColor, halo * (uLightTheme > 0.5 ? 0.16 : 0.30));
    }

    vec2 n = g;
    float z = sqrt(max(0.0, 1.0 - r2));
    vec2 L = normalize(vec2(-0.52, -0.62));
    float diff = clamp(0.50 + 0.36 * dot(n, L), 0.0, 1.0);
    vec3 base = mix(uOrbDeep, uOrbCore, 0.05 + 0.42 * diff);

    vec2 q = n * 2.7 + vec2(uTime * 0.05, -uTime * 0.10);
    float warp = fbm(q * 1.7 + uTime * 0.11);
    float f1 = fbm(q + vec2(warp * 0.9, warp * 0.5));
    float f2 = fbm(q * 1.25 + vec2(4.1, -uTime * 0.08));
    vec3 plasma = mix(uOrbWarm, uOrbCool, clamp(f2 * 1.5, 0.0, 1.0));
    base += plasma * (0.12 + 0.24 * f1) * (0.65 + 0.35 * uEnergy);

    float cr = 0.60;
    if (uHasCover > 0.5 && r2 < cr * cr) {
        vec2 cuv = vec2(0.5 + n.x / (2.0 * cr), 0.5 + n.y / (2.0 * cr));
        vec3 cov = texture2D(uCover, cuv).rgb;
        float coverMask = 1.0 - smoothstep(cr * 0.90, cr, r);
        base = mix(base, cov * (0.86 + 0.18 * z) + plasma * 0.10, 0.84 * coverMask);
    }

    float inner = smoothstep(0.70, 1.0, r);
    base = mix(base, uOrbDeep * 0.35, inner * 0.72);
    float fres = pow(1.0 - z, 2.1);
    base = mix(base, uOrbRim, fres * 0.60);

    vec2 sp = mat2(0.848, -0.530, 0.530, 0.848) * (n - vec2(-0.34, -0.42));
    float spec = exp(-((sp.x * sp.x) / 0.055 + (sp.y * sp.y) / 0.020));
    base += uOrbRim * spec * 0.45;

    vec2 gp = n - vec2(0.30, 0.36);
    base += uOrbWarm * exp(-dot(gp, gp) * 30.0) * 0.22;

    return vec4(base, 0.90);
}

/// 底部低频丝绸波：三层错位、彼此遮挡的横向丝带，两端收窄。
vec4 bottomWave(vec2 p)
{
    vec4 col = vec4(0.0);
    float H = uRes.y;
    float aspect = uRes.x / H;
    float xn = clamp(p.x / H, 0.0, aspect);
    float baseY = H * 0.865;
    for (int i = 0; i < 3; ++i) {
        float fi = float(i);
        float cy = baseY + (fi - 1.0) * H * 0.014
                 + sin(xn * 4.4 + fi * 2.1 + uTime * 0.95) * H * 0.020;
        float taper = 0.42 + 0.58 * sin(3.1415926 * clamp(xn / max(aspect, 0.001), 0.0, 1.0));
        float hw = H * (0.052 - 0.010 * fi) * (0.88 + 0.30 * uEnergy) * taper;
        float d = (p.y - cy) / max(hw, 1.0);
        float mask = 1.0 - smoothstep(0.88, 1.04, abs(d));
        if (mask <= 0.001)
            continue;
        float t = (d + 0.26) / 0.50;
        float lit = exp(-t * t);
        float fold = 0.80 + 0.24 * sin(xn * 9.0 + fi * 2.7 + uTime * 0.55);
        vec3 c = mix(uWave, uHorizon, 0.45 + 0.45 * sin(xn * 3.3 + fi + uTime * 0.4));
        c *= (0.16 + 0.80 * lit) * fold;
        c = mix(c, uOrbDeep * 0.60, smoothstep(0.20, 0.95, d) * 0.45);
        float a = mask * (0.52 + 0.24 * lit) * (1.0 - fi * 0.18);
        col = over(col, vec4(c, a));
    }
    float hd = abs(p.y - (baseY + H * 0.030));
    float hm = 1.0 - smoothstep(0.8, 2.2, hd);
    col = over(col, vec4(uHorizon, hm * 0.18));
    return col;
}

void main()
{
    vec2 p = vec2(gl_FragCoord.x, uRes.y - gl_FragCoord.y);
    float H = uRes.y;
    vec4 col = vec4(0.0);

    col = over(col, silkRibbon(p, H * 0.62, -0.10, H * 0.135, 0.0,
                               H * 0.115, 1.7, uRibbonA, uRibbonC, 0.94));
    col = over(col, silkRibbon(p, H * 0.47, 0.06, H * 0.150, 2.1,
                               H * 0.085, 2.1, uRibbonB, uRibbonA, 0.84));
    col = over(col, silkRibbon(p, H * 0.72, -0.03, H * 0.095, 4.2,
                               H * 0.055, 2.8, uRibbonC, uRibbonB, 0.74));
    col = over(col, glassOrb(p));
    col = over(col, silkRibbon(p, H * 0.54, 0.10, H * 0.100, 1.3,
                               H * 0.085, 2.3, uRibbonB, uRibbonEdge, 0.88));
    col = over(col, bottomWave(p));

    gl_FragColor = col;
}
)";

#endif // SILKSTAGESHADER_H

#ifndef SILKSTAGESHADER_H
#define SILKSTAGESHADER_H

/// @file SilkStageShader.h
/// @brief 宽窗动感视图的 GLSL 源码。
/// @note 用 GLSL 1.20 保持 Windows 默认兼容配置可用；顶点只铺一张全屏四边形，
///       声球/玻璃绸带/低频波全部在片元着色器里按解析式绘制。
///       注意：这里一律用 exp(-x*x) 代替 exp(-pow(x,2.0))，因为 GLSL 的
///       pow() 在底数为负时结果未定义，Intel 驱动会返回 NaN，画面上表现为
///       红绿色斑和黑圈。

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

/// 高斯核；等价于 exp(-pow(x, 2.0))，但对负数安全。
float gauss(float x)
{
    return exp(-x * x);
}

/// 一条从球心射出的光柱：横向按 w 收窄，纵向按 len 衰减。
/// 不用 atan/极角，避免个别驱动在原点附近返回坏值。
float ray(vec2 n, vec2 dir, float w, float len)
{
    float t = dot(n, dir);
    float p = dot(n, vec2(-dir.y, dir.x));
    float along = max(t, 0.0);
    return gauss(p / w) * exp(-along * len) * step(0.0, t + 0.05);
}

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

/// 玻璃绸带：带子只有三件东西——贴边的一道细白亮线、半透的乳白体色、
/// 下沿一条暗折。线宽按像素算（softPx 控制轮廓虚化多少像素），
/// 这样不管带子多宽，边缘都保持同样的锐度，不会糊成一团光。
vec4 glassSilk(vec2 p, float baseY, float slope, float amp, float phase,
               float halfW, float freq, vec3 tint, float alphaScale, float softPx)
{
    float H = uRes.y;
    float aspect = uRes.x / H;
    float xn = p.x / H;
    float cy = baseY + slope * p.x
             + amp * sin(xn * freq + phase + uTime * 0.28)
             + amp * 0.28 * sin(xn * freq * 2.07 - phase * 1.30 + uTime * 0.16);
    // 带子沿走向收放：从宽变窄再张开，才像一条被风带的绸子而不是一块帆布
    // 明亮主题底色接近白色，同样宽度的半透明带子会叠成一大片灰板，因此收窄。
    float lightK = mix(1.0, 0.70, uLightTheme);
    float hw = halfW * lightK * (0.58 + 0.42 * sin(xn * 1.55 + phase * 1.30 + uTime * 0.18))
             * (0.92 + 0.16 * uEnergy);
    hw = max(hw, halfW * 0.18 * lightK);

    float d = (p.y - cy) / hw;
    float ad = abs(d);
    // 距上下边缘的像素数，内部为正：用它做分辨率无关的柔化
    float distPx = (1.0 - ad) * hw;
    if (distPx < -softPx * 2.5)
        return vec4(0.0);

    float mask = smoothstep(-softPx * 1.6, softPx * 0.5, distPx);
    // 轮廓亮线：紧贴边缘内侧一道细光；更纱版把它压窄压淡，颜色改成主题色，
    // 白线一强就又变回“玻璃管”，只留一点点贴边的走向提示。
    float line = gauss((distPx - 2.6) / 2.8);

    vec3 hi = mix(vec3(1.0), uOrbRim, 0.35 * uLightTheme);
    // 深色主题：乳白为主、只带一点主题色；明亮主题：直接用主题色，
    // 半透玻璃在白底上本来就会变淡，混太多白就只剩一块灰。
    vec3 base = mix(vec3(0.52) + 0.48 * tint, tint * 1.05, uLightTheme);
    // 更纱版的边光取主题色与乳白的中间值，比纯白柔和，又不会和主题脱节
    vec3 edgeCol = mix(base * 1.35, hi, 0.30);

    // 声球当光源：离球越近的绸带越亮、越透出本色，远处淡出，
    // 这样三条带子才有统一的入射光方向，而不是三条平铺的灰纱。
    float dl = length((p - uOrbCenter) / max(uOrbRadius, 1.0));
    float lightFall = exp(-max(0.0, dl - 0.55) * 0.38);
    float lit = 0.22 + 0.78 * lightFall;

    // 云雾体：两层值噪声叠出细密的浓淡纹理，只取两次噪声而不是完整 fbm，
    // 三条带子 × 4K 分辨率下这一层的开销仍然可控。
    // 噪声要顺着绸子走向拉长、横跨带子拉密：这样读到的是几条流动的纱纹。
    // 再叠一层低频的浓淡，让纱纹之间还有浓淡起伏，不至于变成一把平行细线。
    float streak = 0.60 * noise21(vec2(xn * 2.20 + phase * 1.70 + uTime * 0.055, d * 8.60))
                 + 0.40 * noise21(vec2(xn * 5.10 - phase * 0.90 - uTime * 0.100, d * 17.5 + 3.70));
    float haze = noise21(vec2(xn * 1.30 + phase * 0.60 + uTime * 0.030, d * 2.40 + 8.10));
    float nz = 0.62 * streak + 0.38 * haze;
    // 轮廓要靠浓淡自己读出来：贴边摊得更薄，外侧气晕铺得更宽，
    // 整条带子像一层挂住的纱，而不是有一圈硬边的玻璃。
    // 纹路对比要够：明亮主题底色浅，浓淡差太小就只剩一块均匀色块，看不见纱
    float fill = smoothstep(-2.0, 13.0, distPx);
    float density = fill * (0.62 + 0.38 * nz);
    float skirt = gauss((ad - 1.06) / 0.44) * 0.24 * (0.45 + 0.55 * nz);

    vec3 c = base * (0.74 + 0.34 * nz) * (0.55 + 0.55 * lit);
    c = mix(c, edgeCol, line * 0.34);
    c += hi * nz * nz * 0.10 * lit;
    // 云雾是散光的，只提一点饱和，别做成彩色烟气
    c = mix(vec3(dot(c, vec3(0.299, 0.587, 0.114))), c, mix(1.04, 1.30, uLightTheme));

    float a = mask * alphaScale * mix(1.0, 0.70, uLightTheme)
            * (density * 0.86 + line * 0.24 + skirt * 0.36);
    // 极淡的虹彩，只落在边线上，避免变成霓虹灯管
    float irid = xn * 2.2 + d * 1.1 + uTime * 0.20 + phase;
    c += edgeCol * vec3(0.5 + 0.5 * sin(irid),
                        0.5 + 0.5 * sin(irid + 2.09),
                        0.5 + 0.5 * sin(irid + 4.19)) * line * 0.04;

    // 梦幻的一层：让珠光顺着绸子走向缓慢游走。一条带子上同时出现偏粉、
    // 偏紫、偏青的段落，才会像“会呼吸的丝绸”，而不是固定色的一条布。
    // 注意不能往纯白混——深色主题的 hi 就是白色，一混就把彩色纱漂成白纱。
    float flow = 0.5 + 0.5 * sin(xn * 1.55 - uTime * 0.22 + phase * 1.40);
    c = mix(c, mix(tint, hi, 0.30) * (0.80 + 0.55 * flow), flow * 0.24);
    // 纱体本身的虹彩：比边线那层宽得多，但强度只有边线的量级，
    // 让整片纱在不同区域偏一点红/绿/蓝，像真丝绸的干涉色。
    float iridBody = xn * 1.70 + d * 0.85 + uTime * 0.18 + phase * 1.1;
    c += vec3(0.5 + 0.5 * sin(iridBody),
              0.5 + 0.5 * sin(iridBody + 2.09),
              0.5 + 0.5 * sin(iridBody + 4.19)) * nz * 0.055 * lit;

    a = clamp(a, 0.0, 0.95);
    a *= smoothstep(0.0, 0.05, xn) * smoothstep(0.0, 0.05, aspect - xn);
    return vec4(c, a);
}

/// 全舞台的淡色雾：一层极低频噪声慢慢横向漂，给画面铺一层“空气”。
/// 没有这层，绸带和背景之间是完全干净的边界，看着像贴上去的图。
vec4 dreamMist(vec2 p)
{
    float H = uRes.y;
    float xn = p.x / H;
    float yn = p.y / H;
    float m = noise21(vec2(xn * 1.10 + uTime * 0.020, yn * 1.25 - uTime * 0.014));
    m = m * m * m;
    vec3 tint = mix(uOrbCool, uOrbWarm, 0.5 + 0.5 * sin(yn * 1.35 + uTime * 0.12));
    // 雾往下方压：天空留深，靠水面/底部才有雾。全屏均匀铺会把深色主题
    // 的底色整片提亮，立刻变成“奶白糊”，梦幻感反而没了。
    float wgt = 0.28 + 0.72 * smoothstep(0.05, 0.78, yn);
    return vec4(tint, m * wgt * mix(0.055, 0.105, uLightTheme) * (0.85 + 0.30 * uEnergy));
}

/// 声球的大范围外光：比球壳光晕大得多的一团柔光，像光在空气里散开。
/// 只加这一点，整个舞台就从“物体摆在背景上”变成“物体在光里”。
vec4 dreamHalo(vec2 p)
{
    vec2 g = (p - uOrbCenter) / uOrbRadius;
    float r = length(g);
    if (r > 4.2)
        return vec4(0.0);
    float halo = gauss((r - 0.60) / 1.55) * (1.0 - smoothstep(2.2, 4.2, r));
    vec3 tint = mix(uOrbCool, uOrbWarm, 0.5 + 0.5 * sin(uTime * 0.33 + 1.20));
    return vec4(tint, halo * mix(0.07, 0.11, uLightTheme) * (0.80 + 0.45 * uEnergy));
}

/// 浮游星尘：2x2 邻域取稀疏亮点，每点带一点闪烁和大小随机。
/// 这是纯几何，不需要噪声，开销只有 4 次 hash + 4 次高斯。
vec4 starDust(vec2 p)
{
    float H = uRes.y;
    vec2 q = p / H * 3.20 + vec2(uTime * 0.045, uTime * 0.030);
    vec2 cell = floor(q);
    vec4 acc = vec4(0.0);
    for (int j = 0; j < 2; ++j) {
        for (int i = 0; i < 2; ++i) {
            vec2 id = cell + vec2(float(i), float(j));
            float h = hash21(id);
            if (h < 0.42)
                continue;
            vec2 off = vec2(hash21(id + vec2(1.37, 0.51)), hash21(id + vec2(7.73, 3.19)));
            vec2 dd = q - (id + off);
            // 颗粒要小：星尘是“浮尘”，一颗占几十像素就会变成脏点
            float s = 0.028 + 0.048 * hash21(id + vec2(4.11, 9.23));
            float k = gauss(length(dd) / s);
            float tw = 0.55 + 0.45 * sin(uTime * 1.10 + h * 24.0);
            vec3 tint = mix(uOrbRim, uOrbWarm, hash21(id + vec2(2.55, 6.61)));
            acc.rgb += tint * k * tw;
            acc.a = max(acc.a, k * tw);
        }
    }
    // 三处很大的虚焦光斑：摄影级景深那种前景糊掉的圆斑，是“梦”的直接来源。
    // 位置固定、缓慢漂移，强度极低，只负责把画面分层。
    vec3 bokeh = vec3(0.0);
    for (int i = 0; i < 3; ++i) {
        float fi = float(i);
        vec2 bp = vec2(0.16 + 0.36 * fi + 0.05 * sin(uTime * 0.09 + fi * 2.1),
                       0.30 + 0.22 * sin(fi * 3.3) + 0.04 * cos(uTime * 0.11 + fi * 1.7)) * H;
        float br = (0.055 + 0.022 * fi) * H;
        float bk = gauss(length(p - bp) / br);
        bokeh += mix(uOrbRim, uOrbWarm, 0.35 + 0.30 * fi) * bk;
    }

    if (acc.a < 0.001 && dot(bokeh, bokeh) < 0.0001)
        return vec4(0.0);
    // 星尘要很轻：只在暗背景上作为“浮尘”，亮背景上会被吞掉，正好不用处理
    float amt = acc.a * mix(0.22, 0.10, uLightTheme);
    vec4 stars = vec4(acc.rgb / max(acc.a, 0.001), amt);
    // 光斑单独一层，宁可淡到几乎没有，也不能压过绸带
    vec4 disc = vec4(bokeh, length(bokeh) * mix(0.055, 0.035, uLightTheme));
    return over(disc, stars);
}

/// 倒影用的简化绸带：形状和主绸带一致，但没有噪声纹理和边线。
/// 水面看的是模糊后的整体形状，细节反而不需要，这样倒影只多花几次三角函数，
/// 不必再付一层噪声的开销。
vec4 silkGhost(vec2 p, float baseY, float slope, float amp, float phase,
               float halfW, float freq, vec3 tint, float alphaScale, float softPx)
{
    float H = uRes.y;
    float aspect = uRes.x / H;
    float xn = p.x / H;
    float cy = baseY + slope * p.x
             + amp * sin(xn * freq + phase + uTime * 0.28)
             + amp * 0.28 * sin(xn * freq * 2.07 - phase * 1.30 + uTime * 0.16);
    float lightK = mix(1.0, 0.70, uLightTheme);
    float hw = halfW * lightK * (0.58 + 0.42 * sin(xn * 1.55 + phase * 1.30 + uTime * 0.18));
    hw = max(hw, halfW * 0.18 * lightK);

    float d = (p.y - cy) / hw;
    float ad = abs(d);
    float distPx = (1.0 - ad) * hw;
    if (distPx < -softPx * 2.5)
        return vec4(0.0);

    float mask = smoothstep(-softPx * 2.0, softPx * 1.0, distPx);
    vec3 base = mix(vec3(0.52) + 0.48 * tint, tint * 1.05, uLightTheme);
    float a = clamp(mask * alphaScale * mix(1.0, 0.62, uLightTheme), 0.0, 0.80);
    a *= smoothstep(0.0, 0.04, xn) * smoothstep(0.0, 0.04, aspect - xn);
    return vec4(base * 1.04, a);
}

/// 湖面倒影：只倒映横穿声球那一条绸带 + 球的光。
/// 三条全倒会把 0.30~0.62 那段压进 0.69~1.0，叠成一片灰雾；
/// 只倒一条，水面上就只剩一道能认出来的镜像，才是"水"。
vec4 waterMirror(vec2 p)
{
    float H = uRes.y;
    float hy = H * 0.690;
    if (p.y <= hy)
        return vec4(0.0);

    float depth = (p.y - hy) / (H - hy);
    // 水面把倒影竖向拉长（1.15 而不是压扁），这是水波特有的走形
    float ripple = sin(p.x / H * 7.0 + uTime * 0.90) * H * 0.011
                 + sin(p.x / H * 3.1 - uTime * 0.60) * H * 0.007;
    vec2 mp = vec2(p.x, hy - (p.y - hy) * 1.15 + ripple);

    vec4 c = silkGhost(mp, H * 0.53, 0.095, H * 0.075, 1.30,
                       H * 0.110, 1.95, uRibbonC, 0.30, 8.0);
    // 水面本身的微光：一条极淡的横向亮带，把倒影和底色分开
    c = over(c, vec4(mix(uHorizon, uWave, 0.35),
                     gauss((p.y - hy - H * 0.03) / (H * 0.045)) * 0.10));
    c.a *= 1.0 - smoothstep(0.40, 0.98, depth);
    return c;
}

/// 声球在湖面上的倒影：一团压扁的彩色光，形状是椭圆的，
/// 否则球会像照镜子一样原样立在水里。
vec4 orbMirror(vec2 p)
{
    float H = uRes.y;
    float hy = H * 0.690;
    if (p.y <= hy)
        return vec4(0.0);

    vec2 mp = vec2(p.x, hy - (p.y - hy) * 0.92);
    vec2 g = mp - uOrbCenter;
    vec2 n = vec2(g.x / max(uOrbRadius, 1.0), g.y / max(uOrbRadius * 0.78, 1.0));
    float r = length(n);
    if (r > 1.75)
        return vec4(0.0);

    float k = gauss(r / 0.95) * (1.0 - smoothstep(1.1, 1.75, r));
    vec3 tint = mix(uOrbCool, uOrbWarm, 0.5 + 0.5 * sin(uTime * 0.40));
    float depth = (p.y - hy) / (H - hy);
    return vec4(tint * 1.08, k * 0.24 * (1.0 - smoothstep(0.35, 1.0, depth)));
}

/// 声球背后的绸带层。
vec4 backField(vec2 p)
{
    float H = uRes.y;
    vec4 c = vec4(0.0);
    c = over(c, glassSilk(p, H * 0.62, -0.095, H * 0.080, 0.0,
                          H * 0.150, 1.55, uRibbonA, 1.00, 5.0));
    c = over(c, glassSilk(p, H * 0.40, 0.070, H * 0.105, 2.10,
                          H * 0.115, 2.00, uRibbonB, 0.95, 5.0));
    return c;
}

/// 泡泡星云球：球内粉紫青三层 fbm 星云加中心星芒，球壳只有轮廓细环、
/// 内壁虹彩环和一道左上弧形反光，整体像肥皂泡而不是实心玻璃珠。
vec4 glassOrb(vec2 p)
{
    vec2 g = (p - uOrbCenter) / uOrbRadius;
    float r2 = dot(g, g);
    float r = sqrt(r2);
    if (r > 1.95)
        return vec4(0.0);

    vec3 glow = mix(uOrbCool, uOrbWarm, 0.5 + 0.5 * sin(uTime * 0.40));
    if (r > 1.0) {
        // 光晕必须平滑衰减到 0 再退出，否则会在球外圈留下一道硬边
        float halo = gauss((r - 1.0) / 0.42) * (1.0 - smoothstep(1.30, 1.90, r));
        return vec4(glow, halo * (uLightTheme > 0.5 ? 0.05 : 0.09) * (0.8 + 0.4 * uEnergy));
    }

    vec2 n = g;
    float z = sqrt(max(0.0, 1.0 - r2));

    // 星云：球面坐标上的分形噪声，粉、青两块色相要分开，别混成一团灰紫
    vec2 q = n * 2.05 + vec2(uTime * 0.045, -uTime * 0.070);
    float w = fbm(q * 1.35 + uTime * 0.08);
    float f1 = fbm(q * 1.05 + vec2(w * 1.15, w * 0.55));
    float f2 = fbm(q * 2.55 + vec2(-w * 0.75, 3.10));
    float hue = clamp((f1 - 0.44) * 3.2 + 0.5, 0.0, 1.0);
    vec3 neb = mix(uOrbWarm, uOrbCool, hue);
    neb = mix(neb, uOrbWarm * 1.20, clamp((f2 - 0.46) * 2.4, 0.0, 1.0));
    neb = mix(neb, uOrbCore * 1.30, clamp((1.0 - z) * 0.75, 0.0, 1.0));
    float depthMask = 0.30 + 0.70 * z;
    vec3 col = neb * (0.22 + 1.05 * f1) * depthMask * (0.80 + 0.30 * uEnergy);

    // 中心星芒：一横一竖两道光晕交叠出的十字星，外加柔和核心辉光。
    float bandH = 1.0 - smoothstep(0.008, 0.038, abs(n.y));
    float lenH = 1.0 - smoothstep(0.16, 0.80, abs(n.x));
    float bandV = 1.0 - smoothstep(0.007, 0.032, abs(n.x));
    float lenV = 1.0 - smoothstep(0.10, 0.46, abs(n.y));
    float star = bandH * lenH + 0.90 * bandV * lenV;
    star *= 0.72 + 0.28 * sin(uTime * 1.3);
    float core = exp(-r * 8.0) * 0.95;
    col += vec3(1.0, 0.95, 0.99) * (star * 0.90 + core);


    // 封面：只压在球芯，边缘让位给星云，避免整颗球变成一张方图
    float cr = 0.58;
    if (uHasCover > 0.5 && r2 < cr * cr) {
        vec2 cuv = vec2(0.5 + n.x / (2.0 * cr), 0.5 + n.y / (2.0 * cr));
        vec3 cov = texture2D(uCover, cuv).rgb;
        float coverMask = 1.0 - smoothstep(cr * 0.80, cr, r);
        col = mix(col, cov * (0.86 + 0.20 * z) + neb * 0.12, 0.80 * coverMask);
    }

    // 球壳：外轮廓细环 + 内壁虹彩环
    float ringOuter = gauss((r - 0.993) / 0.008);
    float ringInner = gauss((r - 0.952) / 0.020);
    vec3 shell = mix(vec3(1.0), uOrbRim, 0.45);
    col += shell * ringOuter * 0.42;
    col += mix(uOrbRim, uOrbCool, 0.55) * ringInner * 0.14;

    // 左上大弧反光：泡状玻璃壁那团柔和的窗影，是“泡”感的关键
    vec2 hs = mat2(0.940, -0.342, 0.342, 0.940) * (n - vec2(-0.40, -0.46));
    float glowSpot = exp(-(hs.x * hs.x / 0.075 + hs.y * hs.y / 0.024));
    col += vec3(1.0) * glowSpot * 0.30;

    // 右下小高光，补一处玻璃厚度
    vec2 gp = n - vec2(0.38, 0.44);
    col += vec3(1.0) * exp(-dot(gp, gp) * 220.0) * 0.30;


    float fres = 1.0 - z;
    fres = fres * fres * fres;
    // 内壁全反射：靠边缘透出一圈冷光，球才有弧度而不是一张贴在背景上的圆片
    col += mix(uOrbCool, uOrbRim, 0.5) * fres * 0.55;

    // 球壳上的彩色薄膜：薄膜干涉的色相随位置和角度一起变，还缓慢流动。
    // 这是泡壁“有东西在表面游”的关键，没有它球壁就是一层干净的青。
    float film = 0.5 + 0.5 * sin(n.x * 5.0 + n.y * 4.2 + uTime * 0.55 + r * 7.0);
    vec3 filmCol = mix(uOrbCool, uOrbWarm, film);
    col += filmCol * pow(z, 2.4) * 0.10;
    col += filmCol * fres * 0.24;
    // 第二层干涉带，相位反着走，两层叠起来才有那种虹彩的“游动感”
    float film2 = 0.5 + 0.5 * sin(n.y * 6.8 - n.x * 3.4 - uTime * 0.42 + r * 4.5);
    col += mix(uOrbWarm, vec3(1.0), 0.35) * film2 * pow(z, 3.2) * 0.05;

    float a = clamp(0.30 + 0.62 * z + 0.70 * fres, 0.0, 1.0);
    return vec4(col, a * 0.97);
}

/// 底部低频：一条宽而软的横向绸带 + 一层辉光，两端收窄。
vec4 bottomWave(vec2 p)
{
    float H = uRes.y;
    vec4 col = glassSilk(p, H * 0.905, 0.012, H * 0.020, 5.40,
                         H * 0.070, 1.85, uWave, 1.00, 7.0);
    float dy = (p.y - (H * 0.905)) / (H * 0.075);
    col = over(col, vec4(mix(uHorizon, uWave, 0.5),
                         exp(-dy * dy) * 0.075 * (0.8 + 0.6 * uEnergy)));
    return col;
}

void main()
{
    vec2 p = vec2(gl_FragCoord.x, uRes.y - gl_FragCoord.y);
    float H = uRes.y;
    vec4 col = vec4(0.0);

    // 空气雾 → 湖面倒影 → 后背两层绸带 → 泡泡球 → 球的外光与倒影
    // → 浮游星尘 → 前方一条横穿球体的绸带 → 底部低频
    col = over(col, dreamMist(p));
    col = over(col, waterMirror(p));
    col = over(col, backField(p));
    col = over(col, glassOrb(p));
    col = over(col, orbMirror(p));
    col = over(col, dreamHalo(p));
    col = over(col, starDust(p));
    col = over(col, glassSilk(p, H * 0.53, 0.095, H * 0.075, 1.30,
                              H * 0.110, 1.95, uRibbonC, 0.90, 4.0));
    col = over(col, bottomWave(p));

    gl_FragColor = vec4(clamp(col.rgb, 0.0, 1.0), clamp(col.a, 0.0, 1.0));
}
)";

#endif // SILKSTAGESHADER_H

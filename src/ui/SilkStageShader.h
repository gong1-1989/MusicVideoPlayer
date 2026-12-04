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

// 绸带体材质开关：1 = 云雾体（噪声浓淡 + 外溢淡雾），0 = 横截面明暗的实体带。
// 仅用于本机对比预览，定稿后删掉此开关并保留选中的分支。
#define SILK_MIST 1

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
    // 贴边亮线：紧贴轮廓内侧约 2px 的一道细光
    float line = gauss((distPx - 2.2) / 2.0);
    // 半透体色：从边缘往里 10px 才完全铺开
    float body = smoothstep(0.0, 10.0, distPx);
    // 横截面假光照：d<0 当作迎着光的上卷面，d>0 是背光的下卷面。
    // 没有真实法线，就靠一道偏上的窄高光加一道下缘暗边伪造卷曲，
    // 比均匀的半透明色块更像一条立体的绸子。
    float face = clamp(-d, -1.0, 1.0);
    float spec = gauss((d + 0.42) / 0.26);
    float shade = smoothstep(0.30, 1.0, d);

    vec3 hi = mix(vec3(1.0), uOrbRim, 0.35 * uLightTheme);
    // 深色主题：乳白为主、只带一点主题色；明亮主题：直接用主题色，
    // 半透玻璃在白底上本来就会变淡，混太多白就只剩一块灰。
    vec3 base = mix(vec3(0.62) + 0.38 * tint, tint * 1.05, uLightTheme);

    // 声球当光源：离球越近的绸带越亮、越透出本色，远处淡出，
    // 这样三条带子才有统一的入射光方向，而不是三条平铺的灰纱。
    float dl = length((p - uOrbCenter) / max(uOrbRadius, 1.0));
    float lightFall = exp(-max(0.0, dl - 0.55) * 0.38);
    float lit = 0.22 + 0.78 * lightFall;

    vec3 c;
    float a;
#if SILK_MIST
    // 云雾体：两层值噪声叠出细密的浓淡纹理，只取两次噪声而不是完整 fbm，
    // 三条带子 × 4K 分辨率下这一层的开销仍然可控。
    // 噪声要顺着绸子走向拉长、横跨带子拉密：这样读到的是几条流动的纱纹。
    // 再叠一层低频的浓淡，让纱纹之间还有浓淡起伏，不至于变成一把平行细线。
    float streak = 0.60 * noise21(vec2(xn * 2.20 + phase * 1.70 + uTime * 0.055, d * 8.60))
                 + 0.40 * noise21(vec2(xn * 5.10 - phase * 0.90 - uTime * 0.100, d * 17.5 + 3.70));
    float haze = noise21(vec2(xn * 1.30 + phase * 0.60 + uTime * 0.030, d * 2.40 + 8.10));
    float nz = 0.62 * streak + 0.38 * haze;
    // 轮廓仍要读得出一条绸子：中轴最浓、贴边摊薄，外侧再加极淡的一层气晕
    float fill = smoothstep(-0.6, 9.0, distPx);
    float density = fill * (0.66 + 0.34 * nz);
    float skirt = gauss((ad - 1.02) / 0.34) * 0.20 * (0.45 + 0.55 * nz);

    c = base * (0.80 + 0.26 * nz) * (0.55 + 0.55 * lit);
    c = mix(c, hi, line * 0.78);
    c += hi * nz * nz * 0.10 * lit;
    // 云雾是散光的，只提一点饱和，别做成彩色烟气
    c = mix(vec3(dot(c, vec3(0.299, 0.587, 0.114))), c, mix(1.04, 1.30, uLightTheme));

    a = mask * alphaScale * mix(1.0, 0.70, uLightTheme)
      * (density * 0.82 + line * 0.44 + skirt * 0.26);
#else
    float faceK = mix(0.42 + 0.30 * face, 0.56 + 0.34 * face, uLightTheme);
    c = base * faceK * (0.55 + 0.55 * lit);
    c += hi * spec * 0.45 * (0.50 + 0.50 * lit);
    c *= 1.0 - mix(0.50, 0.34, uLightTheme) * shade;
    c = mix(c, hi, line * 0.85);
    // 提饱和：把颜色从自身灰度里拉开，避免白底上糊成一片中性灰
    c = mix(vec3(dot(c, vec3(0.299, 0.587, 0.114))), c, mix(1.0, 1.35, uLightTheme));

    a = mask * alphaScale * mix(1.0, 0.78, uLightTheme)
      * (body * (0.30 + 0.30 * lit) + line * 0.55 + spec * 0.10);
#endif
    // 极淡的虹彩，只落在边线上，避免变成霓虹灯管
    float irid = xn * 2.2 + d * 1.1 + uTime * 0.20 + phase;
    c += hi * vec3(0.5 + 0.5 * sin(irid),
                   0.5 + 0.5 * sin(irid + 2.09),
                   0.5 + 0.5 * sin(irid + 4.19)) * line * 0.06;

    a = clamp(a, 0.0, 0.95);
    a *= smoothstep(0.0, 0.05, xn) * smoothstep(0.0, 0.05, aspect - xn);
    return vec4(c, a);
}

/// 声球背后的绸带层。
vec4 backField(vec2 p)
{
    float H = uRes.y;
    vec4 c = vec4(0.0);
    c = over(c, glassSilk(p, H * 0.62, -0.095, H * 0.080, 0.0,
                          H * 0.150, 1.55, uRibbonA, 1.00, 3.0));
    c = over(c, glassSilk(p, H * 0.40, 0.070, H * 0.105, 2.10,
                          H * 0.115, 2.00, uRibbonB, 0.95, 3.0));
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

    // 后背两层绸带 → 泡泡球 → 前方一条横穿球体的绸带 → 底部低频
    col = over(col, backField(p));
    col = over(col, glassOrb(p));
    col = over(col, glassSilk(p, H * 0.53, 0.095, H * 0.075, 1.30,
                              H * 0.110, 1.95, uRibbonC, 0.90, 2.0));
    col = over(col, bottomWave(p));

    gl_FragColor = vec4(clamp(col.rgb, 0.0, 1.0), clamp(col.a, 0.0, 1.0));
}
)";

#endif // SILKSTAGESHADER_H

#ifndef SILKSTAGESHADER_H
#define SILKSTAGESHADER_H

/// @file SilkStageShader.h
/// @brief 宽窗动感视图的 GLSL 源码。
/// @note 用 GLSL 1.20 保持 Windows 默认兼容配置可用；顶点只铺一张全屏四边形，
///       流体玻璃球 / 浮游气泡 / 纱绸 / 星尘全部在片元里按解析式绘制。
///       约定：
///       1. 一律用 exp(-x*x) 代替 exp(-pow(x,2.0))，pow() 底数为负时结果未定义，
///          Intel 驱动会返回 NaN，画面上表现为红绿色斑和黑圈。
///       2. 不用整数取模 %，GLSL 1.20 没有这个运算符。
///       3. 不用 atan/极角，个别驱动在原点附近会返回坏值。
///       4. 所有软边都在"像素"空间算，否则细线会碎成虚线、宽纱会出硬台阶。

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
/// TDE 相位（0–1），由 CPU 逐帧累积。不能用 t/period：低频一变 period 就变，
/// 相位会瞬间跳走，播放几分钟后一点低频波动就能让物质流瞬移大半条弧。
uniform float uTdePhase;
/// 起音量（attack）：本帧相对包络的突增，不是电平。打击乐真正的"啪"在这里，
/// 电平只能做出慢慢亮暗，做不出瞬态。
uniform float uLowAtk;
uniform float uMidAtk;
uniform float uHighAtk;
/// 高频 attack 累积出的爆闪包络（CPU 侧 0.3s 衰减），代替原来自己按 sin 走的节拍器。
uniform float uFlare;
/// 远鲸舞台的跑光相位（0–1）：由 CPU 按 (0.35 + 1.4*uHigh) 的速率逐帧累积。
/// 只决定"光跑到背脊第几颗"，不参与振幅，所以速度能跟着高频密度自然变化，
/// 既不需要触发逻辑，也不会像 t/period 那样在低频一变时整段跳走。
uniform float uFlowPhase;
/// 机械鲸侧视贴图（纯黑底，叠加式使用）：鲸体的金属质感、面板缝与灯点都在这张图上。
/// 贴图不做几何变形，只做亮度脉动与一道沿背线的跑光，因此不依赖 UV 动画。
uniform sampler2D uWhaleTex;
uniform float uLightTheme;
uniform float uHasCover;
uniform vec2  uOrbCenter;
uniform float uOrbRadius;
uniform float uCore;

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

float gauss(float x)
{
    return exp(-x * x);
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

/// 一条纱绸：宽而软的一层布，不是一根线。
/// 结构：中间最亮、两侧柔和落下去的主体，加迎光上缘一道细亮边、绸面里一道内褶，
/// 再沿长度做色相滑动，看起来才像被风吹着的半透明织物。
vec4 silkVeil(vec2 p, float baseN, float slopeN, float ampN, float freq,
              float phase, float halfWN, float twistFreq, float twistPhase,
              vec3 tintA, vec3 tintB, float alphaScale)
{
    float H = uRes.y;
    float aspect = uRes.x / H;
    float xn = p.x / H;

    float ang = xn * freq + phase + uTime * 0.11;
    float cyN = baseN + slopeN * xn + ampN * sin(ang)
              + ampN * 0.32 * sin(ang * 2.20 - 1.15);
    float dcy = slopeN + ampN * freq * cos(ang)
              + ampN * 0.32 * 2.20 * freq * cos(ang * 2.20 - 1.15);

    float tw = cos(xn * twistFreq + twistPhase + uTime * 0.14);
    float wpx = max(halfWN * H * (0.62 + 0.38 * abs(tw)), 3.0);

    float dpx = (p.y - cyN * H) / sqrt(1.0 + dcy * dcy);
    if (abs(dpx) > wpx * 1.9 + 8.0)
        return vec4(0.0);

    float rel = dpx / wpx;
    float body = 1.0 - smoothstep(0.62, 1.30, abs(rel));
    float prof = 0.45 + 0.55 * gauss(rel * 0.92);

    float edgeW = 2.2 + wpx * 0.055;
    float rimTop = gauss((dpx + wpx * 0.92) / edgeW);
    float rimBottom = gauss((dpx - wpx * 0.92) / edgeW) * 0.35;

    float slide = 0.5 + 0.5 * sin(xn * 2.30 - uTime * 0.20 + phase);
    vec3 iri = mix(tintA, tintB, 0.30 + 0.55 * slide);
    float pearl = 0.5 + 0.5 * sin(xn * 15.0 - uTime * 0.5);
    iri += tintB * pearl * 0.10;
    vec3 rimCol = mix(iri, uRibbonEdge, 0.34);
    vec3 bodyCol = iri * (0.92 + 0.52 * prof);

    // 绸面里的一道内褶：让一层布有起伏，不是一片均匀的胶片
    float fold = gauss((dpx + wpx * 0.34) / (wpx * 0.26));
    vec3 col = bodyCol * body + rimCol * (rimTop * 0.70 + rimBottom * 0.22)
             + mix(iri, uRibbonEdge, 0.30) * fold * 0.16;
    float a = body * (0.15 + 0.22 * prof) + rimTop * 0.26 + rimBottom * 0.08;
    a *= alphaScale;
    a = clamp(a, 0.0, 0.92);
    // 左段留给曲目信息与歌词，右端渐隐
    a *= smoothstep(0.20, 0.44, xn) * smoothstep(aspect + 0.02, aspect - 0.42, xn);
    return vec4(col, a);
}

/// 竖向色谱：深底 → 主题紫 → 主题粉 → 主题青 → 高光白 → 主题暖。
/// 球面反射、球内液体、背景高光都取这一条，整幅画才是一套颜色。
vec3 envGradient(float t)
{
    vec3 c = uOrbDeep;
    c = mix(c, uRibbonB, smoothstep(0.02, 0.26, t));
    c = mix(c, uRibbonA, smoothstep(0.24, 0.48, t));
    c = mix(c, uOrbCool, smoothstep(0.46, 0.68, t));
    c = mix(c, uOrbRim, smoothstep(0.64, 0.78, t));
    c = mix(c, uOrbWarm, smoothstep(0.84, 1.02, t));
    return c;
}
/// 流体玻璃球：里面是一层流动的彩色液体（主题粉 ↔ 主题青），外面套一层薄玻璃壳。
/// 三个东西让它像"玻璃"而不像"行星"：
///   1) 球壁彩边（红在外、蓝在内）+ 一圈细白环，亮度和球内拉开；
///   2) 左上一扇窗的硬反光 + 右下一点高光，玻璃必须有两个明确的光源痕迹；
///   3) 中心几乎透一点、边缘收紧的 alpha 曲线，加上内壁全反射的青色泛光。
vec4 fluidOrb(vec2 p, vec2 center, float rad, float alphaScale, float withCover)
{
    vec2 g = (p - center) / rad;
    float r2 = dot(g, g);
    float r = sqrt(r2);
    if (r > 1.9)
        return vec4(0.0);

    if (r > 1.0) {
        // 球外的柔光：焦点靠这圈光从背景里浮出来
        float halo = gauss((r - 1.0) / 0.24) * (1.0 - smoothstep(1.10, 1.85, r));
        vec3 tint = mix(uOrbWarm, uOrbCool, 0.42);
        return vec4(tint, halo * mix(0.16, 0.07, uLightTheme) * alphaScale);
    }

    vec2 n = g;
    float z = sqrt(max(0.0, 1.0 - r2));

    // 球内液体：越靠边缘压得越扁（玻璃球的折射）
    vec2 q = n * (1.90 + 0.65 * (1.0 - z));
    float rot = uTime * 0.06;
    float cs = cos(rot);
    float sn = sin(rot);
    q = vec2(q.x * cs - q.y * sn, q.x * sn + q.y * cs);

    // 环境反射：一条竖向色谱（深底 → 主题紫 → 主题粉 → 主题青 → 高光白 → 主题暖），
    // 按球面法线的竖向分量去取。这是"液态金属/液态玻璃球"最省成本的画法：
    // 一个大球只靠环境条就能读成"玻璃里包着一团液体"，而不是贴了张彩图。
    // 环境反射：球面法线指向哪里，就取哪里的环境。本幅画的环境是"左暖右冷"，
    // 所以用 n.x 定左右、n.y 定上下，不再用固定的竖向色谱：
    // 球里的颜色天然跟背景同一套，这是它看起来"属于这个舞台"的主要原因。
    float lat = clamp(n.y * 0.5 + 0.5, 0.0, 1.0);
    float lon = clamp(n.x * 0.5 + 0.5, 0.0, 1.0);
    vec3 env = mix(uOrbWarm, uOrbCool, smoothstep(0.10, 0.90, lon));
    env = mix(env, uOrbDeep, smoothstep(0.52, 1.02, lat) * 0.88);
    env = mix(env, uRibbonA * 0.90, smoothstep(0.46, 0.0, lat) * 0.42);
    // 液体缓慢流动：只扭一点点，幅度大了就变迷彩
    float warp = (fbm(q * 0.85 + vec2(uTime * 0.05, 0.0)) - 0.5) * 0.16 * (1.0 - 0.45 * z);
    lat = clamp(lat + warp, 0.0, 1.0);
    // 竖直方向的棚灯亮带，位置偏上，是玻璃球的主要高光来源
    env += uOrbRim * gauss((lat - 0.34) / 0.085) * 0.26;
    env += uOrbCool * gauss((lat - 0.70) / 0.15) * 0.09;
    // 去饱和：玻璃靠透射，不靠涂色。留着饱和度的玻璃会读成塑料球。
    vec3 grey = vec3(dot(env, vec3(0.299, 0.587, 0.114)));
    env = mix(env, grey, 0.30);

    // 中心星芒：很小的一颗，只做点睛
    float bandH = 1.0 - smoothstep(0.005, 0.022, abs(n.y));
    float lenH = 1.0 - smoothstep(0.05, 0.30, abs(n.x));
    float bandV = 1.0 - smoothstep(0.005, 0.020, abs(n.x));
    float lenV = 1.0 - smoothstep(0.03, 0.17, abs(n.y));
    float star = bandH * lenH + 0.65 * bandV * lenV;
    star *= 0.78 + 0.22 * sin(uTime * 1.3);

    vec3 col = env;
    // 球芯压暗一圈（液体深处），星芒才亮得出来
    col *= (1.0 - 0.30 * gauss(r * 3.2));
    col += vec3(1.0, 0.97, 1.0) * (star * 0.34 + gauss(r * 7.5) * 0.22);

    // 封面：压在球芯，比例小一点，不抢球本身的色
    float cr = 0.40;
    if (withCover > 0.5 && uHasCover > 0.5 && r2 < cr * cr) {
        vec2 cuv = vec2(0.5 + n.x / (2.0 * cr), 0.5 + n.y / (2.0 * cr));
        vec3 cov = texture2D(uCover, cuv).rgb;
        float coverMask = 1.0 - smoothstep(cr * 0.80, cr, r);
        col = mix(col, cov * (0.85 + 0.30 * z), 0.62 * coverMask);
    }

    // 球壳：薄玻璃壁
    float ringOuter = gauss((r - 0.983) / 0.010);
    float ringInner = gauss((r - 0.935) / 0.026);
    vec3 chromat = vec3(gauss((r - 1.020) / 0.018),
                        gauss((r - 0.986) / 0.018),
                        gauss((r - 0.955) / 0.018));

    float upperLeft = clamp(0.55 - 0.55 * n.x - 0.62 * n.y, 0.0, 1.0);
    // 球壁白环只留受光的那段月牙；整圈都亮就成了贴纸描边
    col += vec3(0.98) * ringOuter * (0.06 + 0.62 * upperLeft);
    col += chromat * mix(0.55, 0.34, uLightTheme) * (0.35 + 0.65 * upperLeft);
    col += mix(uOrbWarm, uOrbCool, 0.55) * ringInner * 0.18;

    // 左上大弧反光（玻璃壁上那扇窗）
    vec2 hs = mat2(0.940, -0.342, 0.342, 0.940) * (n - vec2(-0.38, -0.50));
    col += vec3(1.0) * exp(-(hs.x * hs.x / 0.060 + hs.y * hs.y / 0.016)) * 0.40;
    // 右下一点高光
    vec2 gp = n - vec2(0.38, 0.44);
    col += vec3(1.0) * exp(-dot(gp, gp) * 320.0) * 0.24;

    // 内壁全反射：边缘一圈凉青色泛光
    float fres = 1.0 - z;
    fres = fres * fres * fres;
    col += mix(uOrbCool, uOrbRim, 0.65) * fres * 0.34;

    // 球壳彩膜，很轻
    float film = 0.5 + 0.5 * sin(n.x * 4.6 + n.y * 3.8 + uTime * 0.45 + r * 5.5);
    col += mix(uOrbCool, uOrbWarm, film) * (z * z) * 0.04;

    // 透射：玻璃中心要能看见后面的背景，边缘才收紧。整颗都不透明的球
    // 无论颜色怎么调都会像贴上去的，这是"突兀"的根源。
    float a = mix(0.44, 0.94, clamp(fres * 2.6, 0.0, 1.0));
    a = max(a, ringOuter * upperLeft * 0.92);
    // 茎部（球与绸带接触的下缘）再压一点不透明度，让绸带能透出来
    a *= 1.0 - 0.22 * smoothstep(0.55, 1.0, lat);
    return vec4(col, a * alphaScale);
}

/// 机械虹膜核心：九片金属叶片围成一个会开合的光圈，光圈里是一团流动的星云光。
/// "半梦半机械"全靠这一层：叶片是冷的、硬的、带刻度的；光圈内是软的、模糊的、在流的。
/// 没有 3D 也能立住，因为叶片的厚度只靠径向明暗和叶片之间的黑接缝暗示。
vec4 irisCore(vec2 p)
{
    vec2 g = (p - uOrbCenter) / uOrbRadius;
    float rad = length(g);
    if (rad > 1.75)
        return vec4(0.0);

    float t = uTime;
    float a01 = atan(g.y, g.x) / 6.28318 + 0.5;      // 0..1，绕一圈
    float blades = 9.0;
    float s = fract(a01 * blades + 0.5 + t * 0.015);
    float mid = abs(s * 2.0 - 1.0);                  // 1 = 叶片中线，0 = 接缝
    float seam = 1.0 - smoothstep(0.02, 0.075, min(s, 1.0 - s));

    // 口径：低频驱动开合；音乐只推一点点，机械件不该乱抖
    float open = 0.52 + 0.13 * clamp(uLow, 0.0, 1.0) + 0.02 * sin(t * 0.45);
    // 刀刃向接缝处外退，光圈轮廓才是有棱角的多边形
    float apEdge = open * (0.86 + 0.26 * (1.0 - mid));
    float rOut = 1.00;

    float inBlade = smoothstep(apEdge - 0.004, apEdge + 0.004, rad)
                  * (1.0 - smoothstep(rOut - 0.014, rOut + 0.002, rad));

    // 金属：径向由暗到亮再压回暗，叶身才有厚度
    float rr = clamp((rad - apEdge) / max(rOut - apEdge, 0.02), 0.0, 1.0);
    vec3 metal = mix(vec3(0.045, 0.055, 0.080), vec3(0.30, 0.34, 0.42), rr * rr);
    metal = mix(metal, mix(uOrbCool, uOrbRim, 0.45) * 0.55, 0.18 + 0.30 * (1.0 - mid));
    metal *= 1.0 - seam * 0.78;                      // 接缝压黑，叶片才分得开
    // 每片叶身沿中线的一道窄高光：机器的"抛光面"靠这道反光立住
    metal += mix(uOrbRim, vec3(1.0), 0.30) * smoothstep(0.55, 1.0, mid) * 0.26;
    // 叶片棱上那一道冷光，贴着光圈内缘
    metal += mix(uOrbRim, uOrbCool, 0.30) * gauss((rad - apEdge) / 0.012) * 0.70;

    // 外圈两道环 + 一圈细刻度短线
    float ringHi = gauss((rad - 1.000) / 0.010) * 0.70 + gauss((rad - 1.075) / 0.006) * 0.40;
    float tick = step(0.66, fract(a01 * 40.0)) * gauss((rad - 1.036) / 0.018);
    float tickA = 0.16 + 0.14 * (0.5 + 0.5 * sin(t * 0.7 + a01 * 6.28318));
    vec3 ringCol = mix(uOrbRim, uOrbCool, 0.35) * ringHi
                 + mix(uOrbCool, uOrbWarm, 0.40) * tick * tickA;

    // 光圈里的星云：两团低频噪声 + 贴着口径的一圈内环光，不要做成一粒白光点
    float f = fbm(g * 1.25 + vec2(t * 0.035, -t * 0.025));
    vec3 neb = mix(uRibbonA, uOrbCool, smoothstep(0.10, 0.90, f));
    neb = mix(neb, uOrbWarm, smoothstep(0.62, 1.0, f) * 0.55);
    float apertureMask = 1.0 - smoothstep(apEdge - 0.010, apEdge + 0.030, rad);
    float glow = gauss(rad / 0.62) * (0.42 + 0.60 * f);
    float coreHot = gauss(rad / 0.26);
    float innerRing = gauss((rad - apEdge * 0.90) / 0.035);
    vec3 inner = neb * glow * 1.35
               + mix(uOrbRim, uOrbWarm, 0.35) * innerRing * 0.55
               + mix(uOrbRim, vec3(1.0), 0.30) * coreHot * 0.30;
    float innerA = clamp(glow * 0.85 + coreHot * 0.45 + innerRing * 0.30, 0.0, 1.0) * apertureMask;

    // 外缘一圈柔光，跟背景接起来，不要一个硬边圆盘
    float halo = gauss((rad - 1.02) / 0.30) * (1.0 - apertureMask);
    vec4 acc = vec4(inner + mix(uOrbCool, uOrbWarm, 0.45) * halo * 0.16,
                    max(innerA, halo * 0.20));
    return over(acc, vec4(metal + ringCol, inBlade * 0.96));
}

/// 光茧核心：没有边界的一团体积光，靠两层低频噪声 + 一条细丝带叠出"里面有东西在翻涌"。
/// 全透明计算，它只是光，不读成物体——这是它不扎眼的原因。
vec4 nebulaCore(vec2 p)
{
    vec2 g = (p - uOrbCenter) / uOrbRadius;
    float rad = length(g);
    if (rad > 1.65)
        return vec4(0.0);
    float t = uTime;
    float f1 = fbm(g * 0.85 + vec2(t * 0.030, -t * 0.018));
    float f2 = fbm(g * 1.90 + vec2(-t * 0.045, t * 0.028) + 3.7);
    // 细丝：|f - 0.5| 很小的地方亮起来，才有云气丝丝的感觉，不然就是一团糊
    float fil = 1.0 - smoothstep(0.0, 0.10, abs(f2 - 0.50));
    float body = gauss(rad / 1.00) * (0.22 + 0.60 * f1)
               + gauss(rad / 0.62) * 0.34 * fil
               + gauss(rad / 0.34) * 0.26;
    float coreHot = gauss(rad / 0.24);
    vec3 tint = mix(uRibbonA, uOrbCool, smoothstep(0.15, 0.85, f1));
    tint = mix(tint, uOrbWarm, smoothstep(0.55, 1.0, f2) * 0.60);
    tint = mix(tint, uOrbRim, coreHot * 0.55);
    vec3 col = tint * (body * 1.10) + mix(uOrbRim, vec3(1.0), 0.40) * coreHot * 0.34;
    // 两道压扁的柔光环：让这团光有个"形体"，不然只是一片糊
    float er = length(vec2(g.x, g.y * 1.55));
    float ring1 = gauss((er - 0.72) / 0.11) * 0.20;
    float ring2 = gauss((er - 1.00) / 0.06) * 0.13;
    col += mix(uOrbRim, uRibbonA, 0.45) * (ring1 + ring2);
    float a = clamp(body * 0.76 + coreHot * 0.42 + (ring1 + ring2) * 0.60, 0.0, 0.90);
    return vec4(col / max(a, 0.08), a);
}

/// 被引力弯过的背景：点质量薄透镜 β = θ - θE²/θ。
/// 源平面放一层稀疏星点，放大率 μ = 1/|1 - (θE/θ)⁴|，
/// 靠近爱因斯坦半径的一圈会被拉成弧、被放大到过曝，环就是这么长出来的，不是画的。
vec4 lensedBackdrop(vec2 p)
{
    vec2 g = (p - uOrbCenter) / uOrbRadius;
    float th = length(g);
    if (th < 0.12 || th > 3.2)
        return vec4(0.0);

    float thE = 0.78;
    float beta = th - thE * thE / th;
    vec2 src = (g / th) * beta;
    float q = thE / th;
    float q4 = q * q * q * q;
    float mu = clamp(1.0 / max(abs(1.0 - q4), 0.12), 0.0, 3.5);
    float band = smoothstep(0.12, 0.34, th) * smoothstep(3.20, 2.10, th);
    band *= mix(1.0, 0.28, uLightTheme);

    vec2 sp = src * 3.4 + vec2(uTime * 0.010, uTime * 0.006);
    vec2 cell = floor(sp);
    vec3 rgb = vec3(0.0);
    for (int j = 0; j < 2; ++j) {
        for (int i = 0; i < 2; ++i) {
            vec2 id = cell + vec2(float(i), float(j));
            float h = hash21(id + 9.1);
            if (h < 0.72)
                continue;
            vec2 off = vec2(hash21(id + vec2(3.31, 1.77)), hash21(id + vec2(8.13, 5.29)));
            vec2 dd = sp - (id + off);
            float s = 0.020 + 0.032 * hash21(id + vec2(6.41, 2.93));
            float k = gauss(length(dd) / s);
            rgb += mix(uOrbRim, uOrbWarm, hash21(id + vec2(4.02, 7.11))) * k;
        }
    }
    rgb *= mu * band * 0.85;
    rgb += mix(uOrbCool, uRibbonA, 0.45) * fbm(src * 1.15 + vec2(3.0, 1.7)) * band * mu * 0.030;
    float a = clamp(length(rgb) * 1.1, 0.0, 1.0);
    if (a < 0.002)
        return vec4(0.0);
    return vec4(rgb / a, a);
}

/// 黑洞核心：真引力透镜。
/// 不是"贴一张黑圆 + 画一道拱弧"。这里逐像素在史瓦西度规里把视线积出来：
/// 光线从摄像机出发，按 d²x/dλ² = -1.5 h² x / r⁵ 偏折（h = |x × v| 守恒），
/// 每前进一段判它与倾斜薄盘（y = 0 平面）是否相交，相交就发射一次，
/// 落进事件视界就记成全黑。盘的后半圈因此被弯到视界上方和下方各拱一道，
/// 贴近光子球的光线绕几圈才射出，光子环是它自己长出来的。
/// 代价是每像素最多 40 步积分，所以先用碰撞参数 b 把不相关的像素剔掉。
/// 单位约定：视界 rs = 1，盘内缘 2.45、外缘 5.9。
vec4 blackHoleCore(vec2 p)
{
    // 低频不再只当"亮度旋钮"：它控形变——整体呼吸（整个坐标缩放 2%）与盘倾角微摆。
    // 时间尺度是秒级，和"呼吸"的直觉对得上，也不会跟高频闪一起抽。
    float lowK = clamp(uLow, 0.0, 1.0);
    float t = uTime;
    // 镜头呼吸：中心漂移 ±0.4%，频率 0.09Hz。静态画面里没有任何位移时，
    // 2D 着色器画出来的东西永远像一张贴图；一点点视差位移就能把"在空间里"读出来。
    // 幅度必须小到肉眼几乎不察觉，只留"这东西在动"的潜意识。
    vec2 g = (p - uOrbCenter - vec2(0.0040, 0.0032) * sin(t * 0.090)) / (uOrbRadius * (1.0 + 0.020 * lowK + 0.012 * uLowAtk));
    float rad = length(g);
    // 全场统一光向（左上）。盘、云、TDE 流全部按这一盏灯打光，
    // 各亮各的就会读成"几张图叠在一起"，统一之后才像一个物体。
    vec2 Ldir = normalize(vec2(-0.58, -0.81));

    // 盘色全部从主题色系派生，四套主题各自一版：内缘白热、中段主题暖、外缘沉入深色
    vec3 cHot = mix(uOrbRim, vec3(1.0, 0.93, 0.99), 0.32);
    vec3 cMid = mix(uOrbWarm, uRibbonA, 0.22);
    vec3 cOut = mix(uRibbonA, uOrbDeep, 0.28);
    // 浅色主题：白底上再亮就什么都看不见了，盘色整体压深、往紫红偏，靠对比立住
    // 音量（uEnergy）接全局曝光：整体响度大时盘更亮，安静段自然沉下去。
    // 之前 uEnergy 只喂给 TDE 流光，主体亮度几乎恒定，所以"跟着音乐"的感觉很弱。
    float expo = 0.86 + 0.34 * clamp(uEnergy, 0.0, 1.0);
    float diskGain = 1.55 * expo;
    // 中频驱动的内缘抬升：中频越厚，盘的内缘越往视界里侵，读作"盘在涨"
    // 内缘必须贴着视界：视界在 rs=2.60 左右成像，所以内缘只能落在 2.60~2.70，
    // 之前 3.00 会在黑球外面留一道背景色的缝，看着像盘浮在半空
    float rIn = 2.70 - 0.10 * clamp(uMid, 0.0, 1.0);
    float rSpan = 2.40;               // 内缘到外缘的半径跨度（rs）
    if (uLightTheme > 0.5) {
        // 浅色主题的盘必须比背景"深"才能在白底上读出来；主题色本身是浅蓝/浅粉，
        // 直接拿去画盘等于没画。但也不能一律压成紫红——蓝主题的盘是紫红、粉主题
        // 的盘也是紫红，就等于四套主题共用一颗球。改成从主题自己的深/中/暖三档派生：
        // 蓝→石油蓝、轻→靛紫、粉→酒红，只保留"整体压深 + 边缘提亮"这个对比关系。
        vec3 deepT = uOrbDeep;                        // 主题最暗的一档
        vec3 midT  = mix(uOrbDeep, uOrbCore, 0.55);   // 主题中调
        vec3 hotT  = mix(midT, uOrbWarm, 0.40);       // 主题暖调，做内缘和热斑
        cHot = mix(cHot, hotT, 0.78);
        cMid = mix(cMid, midT, 0.82);
        cOut = mix(cOut, deepT, 0.82);
        diskGain = 1.42 * (0.92 + 0.26 * clamp(uEnergy, 0.0, 1.0));
    }

    float S = 0.230;                  // rs → 舞台单位：视界的像直径约占画面高度 12%
                                      // （光子球临界碰撞参数 b_c = 3√3 M ≈ 2.598 rs，
                                      //   2.598 * 0.230 ≈ 0.60，正好对上原来那颗黑圆的尺寸）
    vec2 T = g / S;
    float D = 15.0;
    // 仰角 = 低频微摆（±1°）+ 镜头呼吸（±1.5°，0.12Hz）。
    // 抬升永远只取正：视角往下掉时会看见盘底，黑洞的"帽子"会重新长出来。
    float sinE = 0.420 + 0.020 * (lowK - 0.5) + 0.026 * sin(t * 0.120);
    float cosE = sqrt(1.0 - sinE * sinE);
    vec3 cam = vec3(0.0, D * sinE, D * cosE);
    vec3 fwd = normalize(-cam);
    vec3 rgt = vec3(1.0, 0.0, 0.0);
    vec3 upv = vec3(0.0, cosE, -sinE);
    vec3 dir = normalize(fwd + rgt * (T.x / D) - upv * (T.y / D));

    vec3 Lv = cross(cam, dir);
    float b2 = dot(Lv, Lv);

    vec3 pcol = vec3(0.0);            // 预乘色：光已经乘过覆盖率
    float trans = 1.0;                // 沿视线剩余透过率
    float captured = 0.0;

    if (b2 < 64.0) {                  // 碰撞参数 b < 8 rs 才可能与盘相交
        vec3 pos = cam;
        vec3 vel = dir;
        float h2 = b2;
        for (int i = 0; i < 56; ++i) {
            float r2 = dot(pos, pos) + 0.0001;
            float r = sqrt(r2);
            if (r < 1.0) {
                captured = 1.0;
                break;
            }
            // 逃出盘区就没必要再积下去
            if (r2 > 121.0 && dot(pos, vel) > 0.0)
                break;

            // 速度 Verlet：前向欧拉在近光子球处会多转半圈，视界会比理论值大一圈
            vec3 pPrev = pos;
            float dL = clamp(0.11 * r, 0.045, 0.42);
            vel += (-0.75 * h2 * pos / (r2 * r2 * r)) * dL;
            pos += vel * dL;
            float r2b = dot(pos, pos) + 0.0001;
            vel += (-0.75 * h2 * pos / (r2b * r2b * sqrt(r2b))) * dL;

            if (pPrev.y * pos.y < 0.0) {
                float s = pPrev.y / (pPrev.y - pos.y);
                vec3 hit = mix(pPrev, pos, s);
                float hr = length(hit.xz);
                if (hr > rIn && hr < 5.10) { float u = clamp((hr - rIn) / rSpan, 0.0, 1.0);
                    float hot = 1.0 - u;
                    vec3 cc = mix(mix(cHot, cMid, smoothstep(0.0, 0.55, u)), cOut, smoothstep(0.42, 1.0, u));
                    // 引力红移：越贴视界越暗，最内缘不能是最亮的。
                    // 只压最内 10%：之前压到 30%，内缘暗成一圈，等于又给黑球镶了道缝
                    cc *= mix(0.72, 1.0, smoothstep(0.01, 0.10, u));
                    // 浅色主题：外盘要往浅色洗。不洗的话外侧那几圈暗条纹叠在白底上
                    // 就是几块"墨渍"，整幅画显脏（深色主题不需要，暗底上看不出来）
                    cc = mix(cc, mix(uOrbCool, vec3(0.98, 0.99, 1.0), 0.55),
                             uLightTheme * smoothstep(0.35, 0.95, u) * 0.55);
                    // 多普勒束流：朝向观者的一侧亮，黑洞照片里最抢眼的不对称
                    vec3 vorb = normalize(vec3(-hit.z, 0.0, hit.x));
                    float cosv = dot(normalize(vel), vorb);
                    float beam = clamp(1.0 - 0.80 * cosv, 0.30, 2.60);
                    // 厚盘的两面：视线自上而下穿过看到的上表面略亮，自下而上看到的下表面略暗。
                    // 只做一次穿面的积分，靠这一层亮度差读"盘有上下两面"，成本 2 条指令。
                    float downRay = step(pos.y, pPrev.y);
                    float surf = 0.90 + 0.20 * downRay;
                    // 统一光向：迎光（左上）的一侧亮，背光一侧暗，和云、TDE 用同一盏灯。
                    // 浅色主题下盘色是深蓝，压太狠会在浅底上留墨点，所以把动态范围收窄
                    float ldot = 0.5 + 0.5 * dot(normalize(hit.xz + vec2(0.0001, 0.0001)), Ldir);
                    float litD = mix(0.62 + 0.38 * ldot, 0.86 + 0.14 * ldot, uLightTheme);
                    // 温度剖面：越靠内缘越热。留 0.42 的底，否则外盘会被压成一条暗红带，
                    // 贴着视界下方横过去，看着像画错了
                    float prof = clamp(0.42 + 0.58 * pow(rIn / hr, 1.5), 0.0, 1.0)
                               * (1.0 - smoothstep(4.55, 5.05, hr));
                    // 开普勒差动旋转：盘面图案按 r^-1.5 的角速度转，内圈快、外圈慢。
                    // 之前是全盘同速平移，气团永远不会被剪开，所以看起来像死的唱片纹。
                    // 差动之后同一团气会被拉成顺行旋臂，盘面自己就"活"了。
                    float midK = clamp(uMid, 0.0, 1.0);
                    float kep = pow(clamp(3.2 / max(hr, 2.0), 0.35, 1.6), 1.5);
                    float kang = -t * kep * (0.55 + 0.35 * midK);
                    float kc = cos(kang), ks = sin(kang);
                    vec2 tq = vec2(hit.x * kc - hit.z * ks, hit.x * ks + hit.z * kc);
                    // 两层噪声：大团 + 细丝，靠差动旋转被剪成旋臂
                    float turbA = fbm(tq * 0.85 + vec2(2.10, -1.30));
                    float turbB = fbm(tq * 2.20 + vec2(-t * 0.08, t * 0.11));
                    float dens = 0.55 * turbA + 0.45 * turbB;
                    // 条纹被湍流调制成断续弧段，不再是等间距同心圆
                    float wob = (turbA - 0.5) * 0.55 + (turbB - 0.5) * 0.28;
                    // 径向条纹必须向内走：写成 hr*7.2 + t*w 时，波峰的半径随时间减小，
                    // 读作"气在往里掉"。原来写成 -t*w 是往外漂，整盘看着在被甩出去。
                    float streak = 0.58 + (0.34 + 0.10 * uMidAtk)
                                * sin(hr * 7.2 + t * (1.2 + 2.6 * midK) + wob * 9.0);
                    float clump = 0.60 + (0.44 + 0.44 * midK) * dens;
                    vec3 emit = cc * beam * prof * (0.50 + 0.50 * streak) * clump * diskGain * surf * litD;
                    // 远半侧压暗：盘面在黑洞背后的那半圈会被引力弯到视界上方，
                    // 和近侧一样亮时，整幅画就成了"黑球 + 一圈完整的帽檐"。
                    // 压掉远侧近一半，上方的弧退成虚影，主体只剩近侧那条实带。
                    emit *= (1.0 - 0.52 * smoothstep(0.0, 2.20, -hit.z));

                    // 高频 → 吸积云爆发：三团热斑，角速度同样按开普勒（内圈快），
                    // 形状沿角向拉长——被剪切的气团不是一个圆点。
                    // 亮度全部由 uFlare（高频 attack 累积）给，没有鼓点就不闪。
                    float flareK = clamp(uFlare * 1.55 + uHigh * 0.35, 0.0, 2.0);
                    float flare = 0.0;
                    for (int k = 0; k < 3; ++k) {
                        float fk = float(k);
                        float fr = 3.60 + 1.00 * fk - 0.30 * fk * sin(t * 0.32 + fk * 1.1);
                        float fa = t * 0.60 * pow(clamp(3.4 / fr, 0.30, 1.50), 1.5) + fk * 2.30;
                        vec2 fp = vec2(cos(fa), sin(fa)) * fr;
                        vec2 fd = hit.xz - fp;
                        vec2 tdir = vec2(-sin(fa), cos(fa));
                        vec2 rdir = vec2(cos(fa), sin(fa));
                        float dl = dot(fd, tdir) / (0.56 + 0.20 * fk);
                        float dr = dot(fd, rdir) / (0.26 + 0.10 * fk);
                        float bump = pow(0.5 + 0.5 * sin(t * (2.10 + 0.90 * fk) + fk * 1.90), 10.0);
                        flare += gauss(length(vec2(dl, dr))) * bump;
                    }
                    emit += mix(vec3(1.0, 0.97, 0.92), uOrbRim, 0.22) * flare * flareK * 3.00;
                    // 光学厚度：盘是厚盘，贴着看的那一面必须接近不透明，
                    // 否则薄薄一层会把亮度按 da 打折，正中那条近侧盘就发暗
                    float da = clamp(pow(prof, 1.35) * clump * 1.05 + flare * flareK * 0.55,
                                     0.0, 0.95);
                    // 前向合成：远处的样本必须被前面已积累的透过率衰减。
                    // 写反了（把新样本当更近）就会让靠近视界的内盘暗色盖住外盘的亮，
                    // 表现为黑圆正中横着一条暗红带。
                    pcol += emit * da * trans;
                    trans *= (1.0 - da);
                }
            }
        }
    }

    // 视界吃掉它背后的一切；它前面（已积累的）盘光不受影响
    float shadowA = 0.0;
    float pa = 1.0 - trans;
    if (captured > 0.5) {
        shadowA = trans * 0.985;
        trans *= 0.015;
        pa = 1.0 - trans;
    }

    if (uLightTheme > 0.5) {
        // 浅色主题下纯黑视界 = 在白纸上挖了个洞，太生硬；
        // 改成"紫墨"：中心近黑紫，靠边缘往玫瑰紫过渡，和白底之间有坡可以走
        vec2 gp = vec2(g.x, g.y / 0.62);
        float gr = length(gp);
        // 视界本体直接染成主题色：中心 uOrbDeep 压到 0.78（保留"深"），
        // 往外过渡到 mix(deep, core, 0.80)。之前写到 0.42/0.50 的暗色，
        // 蓝主题里还是一条近黑的洞，用户要的是"洞本身也带主题色"
        vec3 ink = mix(uOrbDeep * 0.78, mix(uOrbDeep, uOrbCore, 0.80),
                       smoothstep(0.30, 1.15, gr));
        pcol = mix(pcol, ink, 0.92 * shadowA);
        // 视界只让出 6% 的透：再透就退成一颗紫葡萄，黑洞的"空"就没了。
        // 靠外围那圈紫雾去做过渡，而不是靠稀释本体
        pa = mix(pa, 0.94, shadowA);
    }

    // 浅色主题在核心后面垫一小片深空，否则白底上的黑球像贴纸。
    // 颜色必须是"紫雾"而不是近黑：近黑垫底在白底上就是一块脏印子。
    if (uLightTheme > 0.5) {
        vec2 gp = vec2(g.x, g.y / 0.62);
        // 必须乘 (1-shadowA)：不遮的话这层紫雾会直接盖在视界上，
        // 黑球被糊成一颗紫葡萄（上一版就是这么翻的）
        float pool = gauss(length(gp) / 2.10) * (1.0 - shadowA);
        // 雾的颜色跟着主题走：写死紫色的话，粉色主题上就是一块紫斑
        pcol += mix(cMid, uOrbCool, 0.30) * 1.35 * pool;
        pa = max(pa, pool * 0.34);
    }

    // 极淡外辉：把盘缘的硬边吃掉，也让核心与背景之间有过渡。
    // 必须被视界挡住，否则会在黑圆上糊出一条暗红色横带（上一版就是这么翻车的）。
    // 爆闪也改成 attack 驱动：原来这里是自己跑的 sin 包络，没有鼓点也在闪，
    // 和音乐完全对不上，观感就是"画面在自己抖"。
    {
        vec2 ge = vec2(g.x, g.y / 0.52);
        float geR = length(ge);
        float halo = gauss((geR - 1.34) / 0.46) * 0.050 + gauss(geR / 1.10) * 0.020;
        halo *= (1.0 - shadowA) * (1.0 + 1.90 * uFlare) * (0.84 + 0.30 * clamp(uEnergy, 0.0, 1.0));
        pcol += mix(mix(cMid, cHot, 0.40), vec3(1.0, 0.96, 0.90), clamp(uFlare * 0.50, 0.0, 0.8)) * halo;
        pa = max(pa, halo * 0.85);
    }

    // 外层吸积云：拆成远/近两层，纵深靠三件事——尺度、速度、洗色。
    // 远层：粗噪声（视觉上等于虚焦）、转得慢（视差）、半径大、往背景色里洗（大气透视）；
    // 近层：细噪声、按开普勒转、半径收在盘缘外，对比和饱和都更足。
    // 两层仍然只用两次 fbm，多一层就多两次噪声，HD4000 上直接掉帧。
    {
        vec2 oe = vec2(g.x, g.y / 0.52);
        float ors = length(oe) / S;       // 换回 rs 单位
        if (ors > 4.10 && ors < 18.0) {
            float na = atan(oe.y, oe.x);
            float midK = clamp(uMid, 0.0, 1.0);
            float okep = pow(clamp(3.2 / max(ors, 3.0), 0.35, 1.6), 1.5);
            float oang = -t * okep * (0.55 + 0.35 * midK);
            // 统一光向：和盘共用左上那一盏灯，别让云自己亮一套。
            // 浅色主题收窄明暗动态范围，否则云会白底上留下一块块灰斑
            float ldot = 0.5 + 0.5 * dot(normalize(oe + vec2(0.0001, 0.0001)), Ldir);
            float lit = mix(0.50 + 0.50 * ldot, 0.74 + 0.26 * ldot, uLightTheme);
            // 边缘压制：投影上方/下方几乎不画，破掉罩在黑球上的闭合穹顶（"帽子"）
            float flatten = 1.0 - 0.78 * pow(abs(sin(na)), 1.30);
            // 大气透视的目标色：远层往这里洗，浅色主题洗向白，深色主题洗向深空
            vec3 bgTint = mix(uOrbDeep * 0.55, vec3(0.94, 0.96, 1.0), uLightTheme);
            float energyK = 0.80 + 0.40 * clamp(uEnergy, 0.0, 1.0);
            float lightK = mix(1.0, 1.55, uLightTheme);

            // ---- 远层 ----
            float farAng = oang * 0.45;                  // 比近层慢一半以上 → 转起来就有前后错位
            float fc = cos(farAng), fs = sin(farAng);
            vec2 fq = vec2(oe.x * fc - oe.y * fs, oe.x * fs + oe.y * fc);
            float oA = fbm(fq * 0.85 + vec2(1.70, -2.40));
            float farKeep = smoothstep(5.20, 7.20, ors) * (1.0 - smoothstep(12.5, 18.0, ors));
            float farA = farKeep * (0.35 + 0.65 * oA) * flatten * lit * 0.42
                       * energyK * lightK * (1.0 - shadowA);
            // 浅色主题下远层必须"洗得更白"：深色远层叠在白底上就是一块灰泥斑
            vec3 farCol = mix(mix(cOut, uOrbCool, 0.45), bgTint, mix(0.55, 0.88, uLightTheme));
            pcol = pcol * (1.0 - farA) + farCol * farA;
            pa = pa * (1.0 - farA) + farA;

            // ---- 近层 ----
            float nc = cos(oang), ns = sin(oang);
            vec2 nq = vec2(oe.x * nc - oe.y * ns, oe.x * ns + oe.y * nc);
            float oB = fbm(nq * 2.85 + vec2(-t * 0.06, t * 0.09));
            float nearKeep = smoothstep(4.10, 5.40, ors) * (1.0 - smoothstep(8.60, 11.5, ors));
            // 半径先被噪声扭一下，否则 sin(ors) 会画出一圈圈等高线
            float nearW = ors + (oB - 0.5) * 1.10;
            // 旋臂相位写 +t：往里卷，不是往外甩
            float spiral = 0.5 + 0.5 * sin(2.0 * na + 1.90 * nearW + t * 0.62);
            float nearA = nearKeep * (0.30 + 0.70 * oB) * (0.28 + 0.46 * spiral) * flatten * lit * 0.70
                        * energyK * lightK * (1.0 - shadowA);
            vec3 nearCol = mix(mix(cOut, cMid, 0.30 + 0.55 * spiral), uOrbCool, 0.18);
            nearCol = mix(nearCol, cHot, smoothstep(7.20, 4.60, ors) * 0.38);
            pcol = pcol * (1.0 - nearA) + nearCol * nearA;
            pa = pa * (1.0 - nearA) + nearA;
        }
    }

    // 潮汐瓦解：一个周期一次。相位由 CPU 累积（uTdePhase），不再在这里 t/period。
    // 低频改控"这条流有多猛"：更粗、更亮、卷得更快，而不是"事件多久来一次"——
    // 低频能量是连续起伏的，让它决定周期只会让节奏变成噪声。
    {
        float lowT = clamp(uLow, 0.0, 1.0);
        float ph = uTdePhase;
        float life = smoothstep(0.02, 0.12, ph) * (1.0 - smoothstep(0.84, 0.98, ph));
        // 落在盘面的投影上（和吸积盘同一个 0.52 扁率）。
        // 之前用正圆算，读成"绕黑洞转的光环"，而不是"往盘里掉的东西"。
        vec2 q = vec2(g.x, g.y / 0.52);
        float rq = length(q);
        float aq = atan(q.y, q.x) / 6.28318 + 0.5;
        // 落点固定：这条流永远从右上方外侧卷进来，在正下方（视界近侧、盘子压过黑面的那一段）
        // 结束。之前让整条流跟着相位绕圈，一半的时间"被吞"发生在黑球背后，等于看不见。
        // 盘和云的角速度都是 -aq 方向（逆时针），所以流的角向走向也取 aq 递减。
        float aHead = 0.700 + 0.050 * (lowT - 0.5);      // 头部（被吞处）方位
        float dA = 0.550;                                // 整条流跨过的角向长度
        float dth = mod(aq - aHead + 0.5, 1.0) - 0.5;    // 相对头部，正值 = 还在外侧
        // run：1 = 刚被撕出来（外端），0 = 已被视界吃掉（头部）
        float run = clamp(dth / dA, 0.0, 1.0);
        float inArc = step(0.0, dth) * step(dth, dA);
        float uu = 1.0 - run;                            // 内落进度
        // 两段式：3.05 → 1.7 是从外侧被拉出来，1.7 → 0.62 才是进盘后顺盘面内落。
        // 用户要的"应该是先进吸积云"就靠这段：外段粗而淡，进盘后突然收紧变亮。
        float sr = 3.05 - 2.43 * (0.32 * uu + 0.68 * uu * uu * uu);
        float join = smoothstep(1.95, 1.55, sr);          // 1 = 已经在盘里
        // 潮汐拉伸：外段被拉成宽带，进盘后越掉越细；但内端不能细成一根 1px 的线，
        // 否则末段直接消失，"被吞"那一下读不出来——留 0.028 的下限当"头部"
        float w = (0.135 + 0.035 * lowT) * (1.0 - 0.62 * join) * pow(1.0 - uu, 0.75) + 0.028;
        // 两端软收，中段为实；inArc 之外的方位一律不画。
        // 外端（刚被撕出来的那一段）必须收得足够长：收得太急，它就成了一个被两条
        // 径向直线切出来的小方块，飘在黑球上方，读成贴图错误而不是物质流
        float mask = inArc * smoothstep(0.0, dA * 0.16, dth) * smoothstep(dA * 0.96, dA * 0.50, dth);
        // 外圈柔光要单独收得更早：它比核宽 3 倍，用同一个角向窗口会在外端残留一块
        // 被两条"直线"（角向边界在杆径上就是射线）切出来的楔形亮片，看着像一道划痕
        float maskSoft = inArc * smoothstep(0.0, dA * 0.26, dth) * smoothstep(dA * 0.86, dA * 0.28, dth);
        float stream = gauss((rq - sr) / w) * mask
                     + 0.32 * gauss((rq - sr) / (w * 3.0)) * maskSoft;   // 细核 + 外圈柔光
        // 亮结沿流往里走：相位写 +ph 时，波峰对应的 run 随时间减小，物质在"往下掉"
        float wave = pow(0.5 + 0.5 * sin(6.28318 * (run * 2.2 + ph * 3.4)), 3.0);
        // 落底那一下：亮结 + 被视界吃掉——"被吞"就靠亮结撞上黑面。
        // 亮结放在 uu=0.90 而不是 0.80：要更靠近视界，观者才读成"刚碰到黑边就没"
        float knot = gauss((uu - 0.90) / 0.075) * gauss((rq - sr) / (w * 2.2));
        // 亮度随下落递增（势能释放），进盘后再提一档，最后 10% 再猛提一次
        float gain = (0.40 + 1.15 * uu * uu) * (0.55 + 0.75 * join)
                   * (1.0 + 0.95 * smoothstep(0.86, 0.96, uu));
        // 碎块：沿角向拉长成丝，不能是一根光滑的管子
        float fraq = fbm(vec2(aq * 8.0 - ph * 1.6, rq * 1.4) + vec2(0.0, -t * 0.10));
        float tde = clamp(0.30 + 0.60 * uLow + 0.30 * uEnergy, 0.0, 1.5);
        float sA = (stream * (0.75 + 0.80 * wave) + knot * 0.85)
                 * (0.35 + 0.85 * fraq) * life * tde * gain;
        sA = clamp(sA, 0.0, 0.72 + 0.25 * lowT);
        // 视界内部不能画：被吞掉的部分就该消失。近侧盘（trans 已很低）仍可露出来。
        sA *= (1.0 - shadowA * 0.94);
        // 颜色要偏青，不能跟着盘一起发白，否则贴在亮盘上根本看不出是一条流
        vec3 sCol = mix(uOrbCool, vec3(0.55, 1.0, 0.98), 0.55);
        pcol = pcol * (1.0 - sA) + sCol * sA;
        pa = max(pa, sA);

        // 远侧续段：同一条流绕到黑洞背后的那半圈。
        // 只画很淡的一段、且更宽更虚——它的作用不是"再画一条"，是让观者读出来
        // "这条物质流是绕着视界转过去的"，而不是贴在盘面上滑的一段亮线。
        float dthFar = mod(aq - (aHead + 0.5) + 0.5, 1.0) - 0.5;
        // 两头都用 smoothstep，别用 step：角向窗口的边界是两条穿过黑洞的直线，
        // 硬切会在这个位置上留下一条笔直的楔形亮边（像一道划痕）
        float farMask = smoothstep(0.0, dA * 0.30, dthFar) * smoothstep(dA * 0.88, dA * 0.52, dthFar);
        float sFar = (gauss((rq - sr * 1.06) / (w * 2.10))
                    + 0.30 * gauss((rq - sr * 1.06) / (w * 4.60))) * farMask;
        sFar = sFar * 0.26 * (0.55 + 0.45 * wave) * life * tde;
        sFar *= (1.0 - shadowA * 0.55);         // 背后那半圈本来就该被球挡掉一截
        vec3 fCol = mix(uOrbCool, cMid, 0.45);
        pcol = pcol * (1.0 - sFar) + fCol * sFar;
        pa = max(pa, sFar);
    }

    if (pa < 0.004 && dot(pcol, pcol) < 0.0002)
        return vec4(0.0);
    float outA = clamp(pa, 0.0, 1.0);
    return vec4(pcol / max(outA, 0.004), outA);
}

/// 浮游星尘：稀疏小亮点 + 两处虚焦光斑
vec4 floatingDust(vec2 p)
{
    float H = uRes.y;
    vec2 q = p / H * 3.20 + vec2(uTime * 0.040, uTime * 0.026);
    vec2 cell = floor(q);
    vec4 acc = vec4(0.0);
    for (int j = 0; j < 2; ++j) {
        for (int i = 0; i < 2; ++i) {
            vec2 id = cell + vec2(float(i), float(j));
            float h = hash21(id);
            if (h < 0.60)
                continue;
            vec2 off = vec2(hash21(id + vec2(1.37, 0.51)), hash21(id + vec2(7.73, 3.19)));
            vec2 dd = q - (id + off);
            float s = 0.026 + 0.040 * hash21(id + vec2(4.11, 9.23));
            float k = gauss(length(dd) / s);
            float twinkle = 0.55 + 0.45 * sin(uTime * 1.10 + h * 24.0);
            vec3 tint = mix(uOrbRim, uOrbWarm, hash21(id + vec2(2.55, 6.61)));
            acc.rgb += tint * k * twinkle;
            acc.a = max(acc.a, k * twinkle);
        }
    }

    vec3 bokeh = vec3(0.0);
    for (int i = 0; i < 2; ++i) {
        float fi = float(i);
        vec2 bp = vec2(0.24 + 0.46 * fi + 0.04 * sin(uTime * 0.09 + fi * 2.1),
                       0.24 + 0.20 * sin(fi * 3.3) + 0.035 * cos(uTime * 0.11 + fi * 1.7)) * H;
        float br = (0.050 + 0.025 * fi) * H;
        bokeh += mix(uOrbRim, uOrbWarm, 0.35 + 0.30 * fi) * gauss(length(p - bp) / br);
    }

    if (acc.a < 0.001 && dot(bokeh, bokeh) < 0.0001)
        return vec4(0.0);
    vec4 stars = vec4(acc.rgb / max(acc.a, 0.001), acc.a * mix(0.26, 0.10, uLightTheme));
    vec4 disc = vec4(bokeh, length(bokeh) * mix(0.045, 0.024, uLightTheme));
    return over(disc, stars);
}

/// 地平线微光：画面底部一条很软的横向亮带，把舞台和下方信息区隔开
vec4 horizonGlow(vec2 p)
{
    float H = uRes.y;
    float d = (p.y - H * 0.82) / (H * 0.10);
    vec3 tint = mix(uHorizon, uWave, 0.35);
    return vec4(tint, gauss(d) * mix(0.14, 0.08, uLightTheme));
}

/// 椭圆并集用的近似距离：把点缩放到椭圆半径下取长度，
/// 返回值乘以短半轴就是"离边界大约多少画面高度"。只用来做软边，不需要精确。
float ellipseDist(vec2 q, vec2 c, vec2 r)
{
    vec2 d = (q - c) / r;
    return (length(d) - 1.0) * min(r.x, r.y);
}

/// 把局部坐标按角度转一下，用来摆尾叶与胸鳍。
vec2 rot2(vec2 v, float a)
{
    float c = cos(a);
    float s = sin(a);
    return vec2(v.x * c + v.y * s, -v.x * s + v.y * c);
}

/// 点到线段的最短距离
float segDist(vec2 p, vec2 a, vec2 b)
{
    vec2 pa = p - a;
    vec2 ba = b - a;
    float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-5), 0.0, 1.0);
    return length(pa - ba * h);
}

/// 射线法：这条边是否跨过 p 所在水平线且在 p 右侧
float edgeCross(vec2 p, vec2 a, vec2 b)
{
    if ((a.y <= p.y && b.y > p.y) || (b.y <= p.y && a.y > p.y))
    {
        float xi = a.x + (p.y - a.y) * (b.x - a.x) / (b.y - a.y);
        if (p.x < xi)
            return 1.0;
    }
    return 0.0;
}

/// 机械鲸剪影：直接按基准图描下来的 21 点外轮廓做多边形距离场
/// （单位 = 画面高度，原点在躯干中心，鼻尖朝左、尾叶朝右）。
/// 前六七版都是"椭圆并集 / 剖面公式"，屏幕上始终是"长条 + 鼓包"：
/// 轮廓不描准，后面再怎么打光都不像鲸，所以这一版改成显式多边形。
float whaleSdf(vec2 q, float tailWag)
{
    vec2 a0 = vec2(-0.315, -0.018);   // 吻端
    vec2 a1 = vec2(-0.275, -0.045);
    vec2 a2 = vec2(-0.243, -0.063);
    vec2 a3 = vec2(-0.174, -0.072);   // 头顶，背线起
    vec2 a4 = vec2(-0.105, -0.075);
    vec2 a5 = vec2(-0.063, -0.091);   // 背鳍峰
    vec2 a6 = vec2(-0.025, -0.067);
    vec2 a7 = vec2(0.056, -0.055);
    vec2 a8 = vec2(0.137, -0.034);
    vec2 a9 = vec2(0.194, -0.005);    // 尾柄
    vec2 a10 = vec2(0.279, -0.026 + tailWag);  // 上尾叶
    vec2 a11 = vec2(0.316, -0.007 + tailWag);
    vec2 a12 = vec2(0.286, 0.013 + tailWag);   // 尾叶缺口
    vec2 a13 = vec2(0.274, 0.029 + tailWag);   // 下尾叶
    vec2 a14 = vec2(0.217, 0.016 + tailWag);
    vec2 a15 = vec2(0.137, 0.038);
    vec2 a16 = vec2(0.045, 0.064);
    vec2 a17 = vec2(-0.059, 0.075);   // 腹最深
    vec2 a18 = vec2(-0.162, 0.070);
    vec2 a19 = vec2(-0.231, 0.052);
    vec2 a20 = vec2(-0.289, 0.020);

    float d = segDist(q, a0, a1);
    d = min(d, segDist(q, a1, a2));
    d = min(d, segDist(q, a2, a3));
    d = min(d, segDist(q, a3, a4));
    d = min(d, segDist(q, a4, a5));
    d = min(d, segDist(q, a5, a6));
    d = min(d, segDist(q, a6, a7));
    d = min(d, segDist(q, a7, a8));
    d = min(d, segDist(q, a8, a9));
    d = min(d, segDist(q, a9, a10));
    d = min(d, segDist(q, a10, a11));
    d = min(d, segDist(q, a11, a12));
    d = min(d, segDist(q, a12, a13));
    d = min(d, segDist(q, a13, a14));
    d = min(d, segDist(q, a14, a15));
    d = min(d, segDist(q, a15, a16));
    d = min(d, segDist(q, a16, a17));
    d = min(d, segDist(q, a17, a18));
    d = min(d, segDist(q, a18, a19));
    d = min(d, segDist(q, a19, a20));
    d = min(d, segDist(q, a20, a0));

    float wn = edgeCross(q, a0, a1) + edgeCross(q, a1, a2) + edgeCross(q, a2, a3)
             + edgeCross(q, a3, a4) + edgeCross(q, a4, a5) + edgeCross(q, a5, a6)
             + edgeCross(q, a6, a7) + edgeCross(q, a7, a8) + edgeCross(q, a8, a9)
             + edgeCross(q, a9, a10) + edgeCross(q, a10, a11) + edgeCross(q, a11, a12)
             + edgeCross(q, a12, a13) + edgeCross(q, a13, a14) + edgeCross(q, a14, a15)
             + edgeCross(q, a15, a16) + edgeCross(q, a16, a17) + edgeCross(q, a17, a18)
             + edgeCross(q, a18, a19) + edgeCross(q, a19, a20) + edgeCross(q, a20, a0);
    d = (mod(wn, 2.0) > 0.5) ? -d : d;

    // 胸鳍：基准图里是一根细长、向后下方伸出的鳍，必须贴住腹面，不能悬空
    d = min(d, ellipseDist(rot2(q - vec2(0.126, 0.038), 0.60), vec2(0.0, 0.0), vec2(0.048, 0.009)));
    return d;
}

/// 远鲸舞台：雾 · 右侧远景机械鲸剪影 · 背脊灯串 · 底缘薄网。
/// 设计约定（按确认过的效果图）：
///   1. 鲸只占右侧约三分之一宽，鼻尖朝左；左半边整块留空给歌名与歌词。
///   2. 鲸只有"轮廓 + 背脊一排灯 + 极淡肋骨示意"三层，不做鲸皮纹理。
///   3. 底缘薄网只是点缀：透明度封顶 0.20，只压在最下面两成高度。
///   4. 脉动三条线各管一处，不互相串：低频 → 雾的明暗与轮廓对比；
///      中频 → 鲸的巡游横移与尾叶摆角；高频 → 背脊灯自尾向头跑 + 网节点爆亮。
vec4 whaleStage(vec2 p)
{
    float H = uRes.y;
    float W = uRes.x;

    // ---- 鲸的位置：画面偏右三分之一，鼻尖朝左，整体极缓地巡游 ----
    // 基准图量出来的位置是鲸心 0.65W、鲸宽约 0.49H；上一版按 0.762W/0.63H 画，
    // 又大又靠右，和基准图一比就是"贴上去的另一只鲸"。
    vec2 base = vec2(W * 0.712, H * 0.365);
    base.x += (0.005 + 0.016 * uMidAtk) * H * sin(uTime * 0.55);
    base.y += 0.004 * H * sin(uTime * 0.31 + 1.2);
    vec2 q = (p - base) / H;
    float tilt = -0.012 + 0.016 * uMidAtk * sin(uTime * 1.6);
    float cs = cos(tilt);
    float sn = sin(tilt);
    q = vec2(q.x * cs + q.y * sn, -q.x * sn + q.y * cs);

    // ---- 雾底：基准图的关键是"雾比鲸亮"，方向必须反过来 ----
    // 之前两版都按深空思路把雾压成深蓝、把鲸压成近黑，屏幕上就是一块挖孔。
    // 这里雾走 orbCore→horizon 的亮青灰，鲸走中间调，靠"雾亮、鲸暗、
    // 鲸背一道弧面反光"来分前后，这才是那张基准图的光比。
    vec2 fp = vec2(p.x / H, p.y / H);
    float drift = uTime * 0.020;
    float fogA = noise21(fp * vec2(0.38, 2.30) + vec2(drift, -drift * 0.4));
    float fogB = noise21(fp * vec2(0.95, 0.70) - vec2(drift * 1.3, drift * 0.5));
    float fogC = noise21(fp * vec2(3.20, 2.20) + vec2(0.0, drift * 1.1));
    float fogD = noise21(fp * vec2(7.60, 5.40) - vec2(drift * 0.8, 0.0));
    // 重排四层权重：原来 fogA 占 0.34（波长近 0.3H），屏幕上就是几团大块柔光。
    // 基准图的雾是"整体均匀 + 细密絮纹"，所以把权重挪给中高频的 C/D，fogA 只留作大轮廓。
    float fog = fogA * 0.26 + fogB * 0.26 + fogC * 0.26 + fogD * 0.22;
    // 噪声动态范围只有 0.3–0.7，直接调制亮度就是一片平雾，先做对比拉伸
    // 拉伸倍数从 2.25 降到 1.70：拉太狠会把低频噪声放大成大块的明暗斑，像打了光斑。
    fog = clamp(0.50 + (fog - 0.50) * 1.70, 0.0, 1.0);
    // 深色主题：orbCore→horizon 的亮青灰，再拉一点 orbCool 的青，
    // 否则纯蓝一片像渐变海报，基准图是偏青的雾。
    // 浅色主题（blue/light/pink 在应用里都算浅色）必须反过来走"地平线色→近白"，
    // 否则整个舞台会压成一块深紫，浅色主题直接报废。
    vec3 fogDarkC = mix(mix(uOrbCore, uHorizon, 0.58), uOrbCool, 0.20);
    vec3 fogLightC = mix(uHorizon, uRibbonEdge, 0.76) * (0.82 + 0.18 * fog);
    vec3 fogCol = mix(fogDarkC, fogLightC, uLightTheme);
    // 深色主题的雾要往"近中性偏青"拉：基准图采样出来的雾是 (153,176,181)/(112,147,154)，
    // 几乎是灰的，只带一点青。调色板直接混出来是饱和蓝，得按亮度去饱和。
    {
        float lf = dot(fogCol, vec3(0.30, 0.59, 0.11));
        fogCol = mix(fogCol, vec3(lf) * vec3(0.92, 1.05, 1.00), 0.55 * (1.0 - uLightTheme));
    }
    // 光从左上方斜下来：左上最亮、右下压深。上一版是"底部整体提亮"，
    // 四角一样亮，屏幕上就是一张蓝渐变海报，没有"雾里有光柱"的感觉。
    // 与基准图逐格比对过：雾的亮度主要随 x 递减（172/169/156/132/97/73），
    // y 只是让底边略暗。所以横向用一条 smoothstep 斜坡，而不是一块高斯光斑
    // —— 高斯光斑只亮一角，屏幕中间会塌下去，看着像打了聚光灯的渐变。
    // 与基准图逐格比对：亮度在 x≈0.35 之前是平台，之后才开始掉，到右缘只剩 0.42。
    // 注意 fp.x 是按 H 归一的（0..2.28），横向的斜坡必须用 ax = p.x/W，
    // 否则整条 0.30–0.95 的过渡被压进左边 42% 的画幅里，右侧就成一片平雾。
    float ax = p.x / W;
    float xFall = 1.0 - 0.58 * smoothstep(0.30, 0.95, ax);
    float yFall = 1.0 - 0.06 * smoothstep(0.25, 1.05, fp.y);
    // 横向霞带：把噪声往 y 方向拉长，才像一层层飘的雾，而不是圆团
    float mistBand = noise21(vec2(ax * 1.10, fp.y * 4.20) + vec2(uTime * 0.012, 0.0));
    // 霞带之上再补两层高频"丝絮"：现有 fogA/fogB 的频率太低（波长近 0.3H），
    // 屏幕上读出来是几团柔光斑，基准图的雾是层叠的雾片，边缘有细密的絮。
    // 这两层都沿 y 压扁（x 频率高、y 频率低），才会出现横向拉丝的质感。
    float wispA = noise21(vec2(ax * 6.40 + drift * 2.6, fp.y * 1.60 - drift * 1.1));
    float wispB = noise21(vec2(ax * 3.10 - drift * 1.9, fp.y * 0.95 + drift * 0.7));
    float haze = 1.0 + 0.075 * (wispA - 0.50) + 0.055 * (wispB - 0.50);
    // 噪声只给 ±15% 的起伏：基准图的雾在纵向几乎一样亮，
    // 起伏给大了（原来 0.74–1.30）整幅就被噪声切成一块亮一块暗。
    // 但完全没有中频反差又只剩一块渐变，所以单独把中高频两层（fogC/fogD）
    // 以带通方式叠回来 —— 基准图的雾能看出"云有边"就是靠这一层。
    // 幅度只给 ±0.12：±0.32 时屏幕上成了几块奶油色的光斑，基准图的雾只有很淡的层次。
    float cloudEdge = 1.0 + 0.14 * (fogC - 0.50) + 0.08 * (fogD - 0.50);
    // 雾本身必须跟着低频动：之前只有最后那一下整幅增益（0.10*uEnergy），
    // 静音 0.81 到强拍 0.95 的雾看起来一模一样，"脉动"根本读不出来。
    // 这里直接让低频推动雾的亮度，0.70↔1.45 的 2 倍区间才像整片雾在呼吸。
    float fogPulse = 0.72 + 0.45 * uLowAtk + 0.35 * uEnergy;
    float fogLum = fogPulse * xFall * yFall * (0.82 + 0.32 * fog)
                   * (0.80 + 0.32 * mistBand) * cloudEdge * haze;
    fogCol *= mix(fogLum, 1.0, uLightTheme);
    fogCol *= 1.0 - mix(0.30, 0.10, uLightTheme) * gauss(length(vec2(ax - 1.05, fp.y - 0.15)) / 0.62);
    fogCol *= 1.0 - mix(0.18, 0.08, uLightTheme) * gauss(length(vec2(ax - 0.55, fp.y - 1.12)) / 0.55);

    float halo = gauss(length(vec2(q.x * 0.55, q.y * 1.45)) / 0.46);

    // ---- 鲸体：改为贴图 ----
    // 纯片元里画不出金属鲸（试过椭圆并集、剖面公式、多边形轮廓，都只能是"剪影"），
    // 所以鲸体改由一张纯黑底的侧视贴图承担：亮部即鲸体，黑底即透明。
    // 贴图窗口 = 轮廓包围盒（宽 0.631H，宽高比 3.982）。基准图量出来鲸宽 0.49H，
    // 上一版按 0.63H 画大了两成多，所以这里用 wScale 把局部坐标放大 1/0.82，
    // 鲸就缩到 0.52H，位置也从 0.762W 挪到 0.65W（基准图鲸心在 0.65W）。
    // 叠图复核：上一版缩到 0.52H 后反而比基准图小三成 —— 基准图鲸宽约 0.69H（0.30 屏宽），
    // 所以 wScale 回到 1.09；鲸心同步从 0.65W/0.47H 移到 0.712W/0.365H（基准图鲸偏上偏右）。
    float wScale = 1.090;
    vec2 qw = q / wScale;
    vec2 wmin = vec2(-0.3155, -0.0795);
    vec2 wsz  = vec2(0.6310, 0.1585);
    vec2 wuv  = (qw - wmin) / wsz;
    float inside = step(0.0, wuv.x) * step(wuv.x, 1.0) * step(0.0, wuv.y) * step(wuv.y, 1.0);
    vec3 tex = texture2D(uWhaleTex, clamp(wuv, vec2(0.002), vec2(0.998))).rgb;
    float tlum = max(max(tex.r, tex.g), tex.b);
    // 黑底 → alpha：贴图整体偏暗，阈值放在 0.04–0.10，软过渡防止边缘锯齿
    // （阈值太低会把轮廓外那圈压暗的黑底一起混进来，鲸周围就出现一圈脏边）
    float mask = smoothstep(0.040, 0.100, tlum) * inside;

    // 贴图换成了半透明玻璃鲸之后，原来"贴图原色 × 曝光"的思路就不对了：
    // 玻璃鲸本身是透光的介质，它的颜色应该是"穿过鲸看到的雾"，而不是贴图上的像素。
    // 直接乘系数会带来两个毛病——比雾亮（成了白鲸），以及轮廓外一圈黑边
    // （贴图黑底在软阈值处被混进雾里）。所以改成用贴图亮度当遮蔽度，
    // 把雾色压暗/提亮：暗处 = 雾 × 0.52（有厚度感但不死黑），亮处 = 雾 × 1.30 再补青。
    // 但注意不能用 smoothstep 把亮度压成 0/1：玻璃鲸的看点在"壳线与肋骨"的层次，
    // 一压就成了一块平的淡蓝剪影。所以这里保留线性关系，暗壳→雾的 0.30，高光→雾的 1.20。
    float tl = tlum;
    // 浅色主题下鲸要染一点主题色（否则浅底上的玻璃鲸几乎没有存在感）
    vec3 tint = mix(vec3(1.0), mix(uOrbCool, uOrbCore, 0.55) * 1.15, 0.45 * uLightTheme);
    vec3 bodyCol = fogCol * (0.40 + 1.02 * tl);
    bodyCol += vec3(0.022, 0.058, 0.068) * smoothstep(0.42, 0.88, tl) * 1.9 * tint;

    // 脉动：整体亮度跟着能量与高频瞬态走，这是"鲸在呼吸"的底噪。
    // 系数要比"看起来合理"更夸张：实机是 30fps 逐帧变化，静态截图上看不出 1.3 倍的差距，
    // 但连续播放时这一档差距正好被眼睛读成一次起伏。
    bodyCol *= 0.70 + 0.45 * uEnergy + 0.55 * uHighAtk + 0.45 * uFlare;
    // 外壳边缘让雾压进来一点，鲸才坐进雾里而不是浮在上面；
    // 腹部与尾段再额外沉进雾里：基准图里鲸的下半身、背鳍后面全被雾吃掉，
    // 只剩头、舱窗和一排灯。不这么做，贴图上的高对比会读成"一张硬贴纸"。
    float innerFog = smoothstep(0.020, 0.110, tlum);
    bodyCol = mix(mix(bodyCol, fogCol, 0.38), bodyCol, innerFog);
    float bellyMix = smoothstep(-0.004, 0.062, qw.y) * 0.42
                     + smoothstep(0.090, 0.280, qw.x) * 0.26;
    bodyCol = mix(bodyCol, fogCol, min(0.62, bellyMix));

    // 跑光：贴图自带一排灯点，这里只叠一道沿背线推进的窄亮带
    float sy = -0.070 + (qw.x + 0.315) * 0.140;
    float pos = mix(0.300, -0.320, uFlowPhase);
    float flow = gauss((qw.x - pos) / 0.055) * gauss((qw.y - sy) / 0.022);
    // 贴图缩到 1128px 宽再被雾纱压过之后，背上那排灯点几乎读不出来了，
    // 而"鲸脊一排青灯"是这张基准图最容易辨认的特征，所以这里用 cos^14 在背线上
    // 补一排等距的硬点光，只叠亮度、不动几何。高频来时它们一起爆亮。
    float dotPh = (qw.x + 0.315) * 12.06;
    float dotRow = pow(max(cos(dotPh * 3.14159), 0.0), 14.0);
    float spineDots = dotRow * gauss((qw.y - sy) / 0.016) * mask
                      * smoothstep(-0.30, -0.24, qw.x);

    // ---- 底缘薄网：不规则三角网，越靠下越实、往上化进雾里 ----
    // 基准图的底缘不是方格纸，是"星座连线"：格子有巴掌大、线有长有短、节点更亮。
    // 所以频率降到约 0.05H 一格，再用两层低频噪声把格子揉歪，
    // 三族线交叉成三角，最后用 band² 收口，避免出现一条横贯整幅的直边。
    // 起带高度随 x 抬升：基准图的网在左下最高（到 0.70H），往右一路沉下去直到看不出。
    // 用常数起带会在整幅底下铺出一条等高的边，跟基准图那种"只有左下角有网"完全不符。
    float band = smoothstep(0.700 + 0.260 * ax - 0.030 * uLowAtk, 1.030, fp.y);
    // 再把带的上沿用噪声啃几口：光靠 smoothstep 收口，屏幕上会留下一条水平的起带线。
    band *= 0.55 + 0.45 * noise21(vec2(p.x / H * 3.4, 5.7));
    vec2 np = vec2(p.x / H, (p.y / H - 0.66) * 1.35);
    float warpA = noise21(np * vec2(1.90, 1.60) + vec2(uTime * 0.025, 0.0)) - 0.50;
    float warpB = noise21(np * vec2(4.60, 3.40) - vec2(0.0, uTime * 0.020)) - 0.50;
    float warp = warpA * 1.6 + warpB * 0.8;
    // np.x 按 H 归一，底带里横向有 2.3 个单位、纵向只有 0.32 个，
    // 所以纵向频率必须比横向高得多，否则一整条带里只有两排格子，看着像水面波纹。
    // 频率本身再随 x 缓慢变化，格距就不等宽 —— 等宽网格一眼就看出是程序生成的。
    // 基准图量出来格约 0.07–0.09H（屏幕上 50–70px），上一版放大到 0.13H 反而成了大三角。
    float xRate = 10.0 + 3.6 * (noise21(vec2(ax * 0.85, 1.30)) - 0.50);
    vec2 gq = vec2(np.x * xRate + warp * 1.15 + 0.060 * sin(uTime * 0.40 + np.x * 6.0) * uLowAtk,
                   np.y * 20.00 + warpA * 1.6 + warpB * 0.8);
    float fx = fract(gq.x);
    float fy = fract(gq.y);
    float lx = min(fx, 1.0 - fx) / (0.007 + 0.026 * band);
    float ly = min(fy, 1.0 - fy) / (0.007 + 0.026 * band);
    // 第三族斜线：三族线交叉才成三角网，否则永远是方格 —— 基准图底缘是张三角网
    float fz = fract(gq.x + gq.y);
    float lz = min(fz, 1.0 - fz) / (0.007 + 0.026 * band);
    float netLine = gauss(lx) + gauss(ly) + gauss(lz) * 0.80;
    float netNode = (gauss(lx) * gauss(ly) + gauss(lx) * gauss(lz) + gauss(ly) * gauss(lz));
    // 线有长有短、节点有亮有暗：全部同亮度的话，网格会读成一张规整的纱。
    // 用 smoothstep 把噪声削成"成簇出现"的斑块 —— 基准图的网是一堆一堆的三角，
    // 间距不均、中间大片空着，而不是一整张均匀的渔网。
    float netMask = smoothstep(0.18, 0.72, noise21(vec2(gq.x * 0.16, gq.y * 0.22) + 7.0)) + 0.22;
    netMask *= smoothstep(1.02, 0.62, ax);

    // ---- 合成 ----
    vec3 col = fogCol;
    // 低频：整个空间吸一口气——雾整体提亮一档，鲸跟着浮出来。
    // 只做局部亮度的话，屏幕上只是鲸"自己"亮了一点，读不出"空间"在呼吸。
    col *= 1.0 + (0.10 * uEnergy + 0.10 * uFlare) * (1.0 - uLightTheme);
    col += mix(uWave, uOrbCool, 0.35) * (0.010 + 0.050 * uLowAtk);
    // 鲸周围那圈光晕：低频时是呼吸，高频爆闪时是"鲸被点亮"
    col += mix(uOrbCool, uHorizon, 0.45) * halo
           * (0.040 + 0.080 * uLowAtk + 0.10 * uEnergy + 0.22 * uFlare);

    col = mix(col, bodyCol, mask * 0.92);
    // 雾纱压在鲸身上：基准图里鲸的后半身、背线和尾鳍都被一层横向雾吃掉，
    // 这是"半透明活物"与"贴纸"的区别。噪声按 y 拉长，纱才是一条条飘的，不是一团团。
    float veilN = noise21(vec2(qw.x * 1.30, qw.y * 4.60) + vec2(uTime * 0.020, 0.0));
    float veil = smoothstep(0.34, 0.86, veilN) * (0.28 + 0.48 * smoothstep(-0.010, 0.060, q.y));
    col = mix(col, mix(fogCol, fogCol * 1.22, 0.5), veil * mask * 0.55);
    // 背线灯点：底噪常亮一点点，高频/峰值时整排一起亮
    col += vec3(0.10, 0.46, 0.50) * spineDots * (0.20 + 0.75 * uHighAtk + 0.30 * uFlare);
    // 跑光叠在鲸背上：高频才有，静音时几乎不可见；贴图里的灯点做底，这里只补"跑"
    col += mix(uOrbCool, vec3(1.0, 1.0, 1.0), 0.62)
           * flow * mask * (0.26 + 1.10 * uHighAtk) * (0.55 + 0.45 * uEnergy);

    vec3 netCol = mix(uRibbonEdge, uOrbCool, 0.55);
    col += netCol * netLine * band * band * (0.100 + 0.055 * uEnergy) * netMask;
    col += netCol * netNode * band * band * (0.26 * uHighAtk + 0.18 + 0.12 * uFlare) * netMask;

    // 不透明：舞台本就要盖住 QPainter 的底色。上一版 0.94 会让主题底色透上来 6%，
    // 在亮底主题里等于把整幅雾又提亮一档，剪影更难分辨。
    return vec4(col, 1.0);
}

void main()
{
    vec2 p = vec2(gl_FragCoord.x, uRes.y - gl_FragCoord.y);

    vec4 col = vec4(0.0);
    col = over(col, horizonGlow(p));
    // 远鲸舞台（uCore = 3）：雾 + 远处鲸剪影 + 背脊灯 + 底缘薄网。
    // 与虹膜/光茧/黑洞分支并存，回退只需把 uCore 调回 2。
    if (uCore > 2.5)
    {
        col = over(col, whaleStage(p));
        gl_FragColor = vec4(clamp(col.rgb, 0.0, 1.0), clamp(col.a, 0.0, 1.0));
        return;
    }
    // 黑洞模式下，背景星点也要被同一套透镜方程弯一遍，否则背景是平的、盘是弯的，会绷不住
    if (uCore > 1.5)
        col = over(col, lensedBackdrop(p));
    // 下层纱：从左下斜上来，托住球的下缘
    col = over(col, silkVeil(p, 0.780, -0.115, 0.060, 1.05, 0.35,
                             0.082, 2.10, 1.60, uRibbonB, uOrbCool, 0.80));
    // 核心：0 = 机械虹膜，1 = 光茧，2 = 黑洞（都是体积光/薄片，不做实体球）
    vec4 coreCol;
    if (uCore > 1.5)
        coreCol = blackHoleCore(p);
    else if (uCore > 0.5)
        coreCol = nebulaCore(p);
    else
        coreCol = irisCore(p);
    col = over(col, coreCol);
    // 核心落在纱上的光：下缘洒一小片亮在绸带上，两个元素才是一体的
    {
        vec2 cp = uOrbCenter + vec2(0.0, uOrbRadius * 0.84);
        vec2 dq = vec2((p.x - cp.x) / (uOrbRadius * 1.34), (p.y - cp.y) / (uOrbRadius * 0.26));
        col.rgb += mix(uRibbonB, uOrbCool, 0.55) * gauss(length(dq)) * 0.18;
        col.rgb += uOrbWarm * gauss(length(dq) * 1.9) * 0.05;
    }
    // 上层纱：斜着从右上下来，擦过核心的上缘
    col = over(col, silkVeil(p, 0.245, -0.105, 0.038, 1.30, 2.20,
                             0.070, 1.55, 0.90, uRibbonA, uOrbWarm, 0.62));
    // 浮尘
    col = over(col, floatingDust(p));

    gl_FragColor = vec4(clamp(col.rgb, 0.0, 1.0), clamp(col.a, 0.0, 1.0));
}
)";

#endif // SILKSTAGESHADER_H






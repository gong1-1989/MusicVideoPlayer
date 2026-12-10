/// @file MusicVisualWidget.cpp
/// @brief 音乐动感视图的绘制与频谱状态实现。
#include "ui/MusicVisualWidget.h"
#include "util/Logging.h"

#include "audio/AudioSpectrumAnalyzer.h"
#include "settings/AppSettings.h"

#include <QEvent>
#include <QFontMetrics>
#include <QHideEvent>
#include <QLinearGradient>
#include <QLoggingCategory>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QRandomGenerator>
#include <QResizeEvent>
#include <QShowEvent>
#include <QTimer>
#include <QUrl>
#include <QtMath>

#include <cmath>
#include <utility>

Q_LOGGING_CATEGORY(lcMusicVisual, "mvp.ui.musicvisual")

namespace {

// 频谱柱数量固定为 46，AudioSpectrumAnalyzer 输出的频段数必须与它一致，
// 否则绘制层按“无真实数据”回退拟真动画。
constexpr int kBandCount = 46;
/// 右上浮尘的粒子数：16 颗、半径 0.85~1.9px（529 高）时像空气里的细尘，
/// 再多就会读成“一片噪点”，再少就补不满右上那块空。
constexpr int kDustCount = 16;

// 33ms 定时器下每帧 3.2°，约 17 RPM（3.5 秒转一圈）。比真实黑胶的
// 33 RPM 慢，避免视觉眩晕，同时保持连续的顺时针转动。
constexpr qreal kDiscDegreesPerFrame = 3.2;

/// @brief 返回指定透明度的颜色副本。
QColor withAlpha(const QColor &color, int alpha)
{
    QColor copy = color;
    copy.setAlpha(qBound(0, alpha, 255));
    return copy;
}

/// @brief 按 RGB 空间线性混合两色。
QColor mixColors(const QColor &from, const QColor &to, qreal progress)
{
    const qreal p = qBound(0.0, progress, 1.0);
    return QColor::fromRgbF(from.redF() + (to.redF() - from.redF()) * p,
                            from.greenF() + (to.greenF() - from.greenF()) * p,
                            from.blueF() + (to.blueF() - from.blueF()) * p);
}

/// 一套舞台配色。几何完全不变，只换颜色，所以换主题不会改变构图，
/// 也不会影响任何动画参数——这是"皮肤"而不是"皮肤+布局"。
struct StagePalette
{
    QColor bgTop;
    QColor bgMid;
    QColor bgBottom;
    QColor grid;
    QColor glowHot;   // 光核
    QColor glowMid;   // 内层冷色
    QColor glowCore;  // 中层主色
    QColor glowDeep;  // 外层紫
    QColor glowWarm;  // 最外暖色
    QColor accent;    // 基线/描边强调
    QColor arcA;
    QColor arcB;
    QColor arcC;
    QColor dotA;
    QColor dotB;
    QColor dotC;
    QColor subA;      // 第二光源中心
    QColor subB;
    QColor subC;
    QColor titleHi;
    QColor titleMid;
    QColor titleLo;
    QColor lyricCurrent;
    QColor lyricIdle;
};

/// 两套深色主题，顺序即 stagePalette 序号：0 夜潮青紫、1 暮金琥珀。
static const StagePalette kStagePalettes[] = {
    // 0 夜潮青紫：冷青主光 + 靛紫过渡 + 粉尾
    {QColor(6, 7, 16), QColor(10, 10, 26), QColor(4, 5, 12), QColor(120, 180, 255),
     QColor(255, 255, 255), QColor(160, 246, 255), QColor(96, 205, 255),
     QColor(126, 105, 255), QColor(255, 95, 180), QColor(120, 160, 255),
     QColor(120, 255, 245), QColor(150, 120, 255), QColor(255, 110, 180),
     QColor(120, 242, 255), QColor(150, 120, 255), QColor(255, 125, 190),
     QColor(255, 176, 220), QColor(196, 144, 255), QColor(164, 124, 255),
     QColor(255, 255, 255), QColor(178, 232, 255), QColor(186, 138, 255),
     QColor(150, 246, 255), QColor(226, 238, 250)},
    // 1 暮金琥珀：暖金主光，橙红过渡，玫色收尾（不收紫色，否则外圈读成淤青）
    {QColor(14, 9, 6), QColor(20, 13, 9), QColor(9, 5, 3), QColor(255, 190, 130),
     QColor(255, 255, 255), QColor(255, 242, 208), QColor(255, 206, 140),
     QColor(255, 172, 126), QColor(255, 120, 150), QColor(229, 170, 120),
     QColor(255, 214, 150), QColor(255, 150, 120), QColor(190, 130, 255),
     QColor(255, 222, 150), QColor(255, 160, 130), QColor(190, 140, 255),
     QColor(255, 178, 186), QColor(255, 142, 152), QColor(255, 120, 130),
     QColor(255, 255, 255), QColor(255, 232, 196), QColor(200, 150, 255),
     QColor(255, 226, 168), QColor(248, 238, 226)},
};
static const int kStagePaletteCount = int(sizeof(kStagePalettes) / sizeof(kStagePalettes[0]));

/// 浅色底上的同一张舞台：白底会把深色光晕吃掉，所以浅色不是把深色表调亮，
/// 而是一套独立的低饱和色值；序号与深色表共用，0 冷、1 暖。
struct LightStagePalette
{
    QColor bgTop;
    QColor bgMid;
    QColor bgBottom;
    QColor grid;
    QColor glowMid;
    QColor glowCore;
    QColor glowDeep;
    QColor glowWarm;
    QColor subA;
    QColor subB;
    QColor subC;
    QColor subRing;
    QColor aura;
    QColor kernelMid;   // 核、星芒共用的中间色
    QColor ring;        // 内环与端点刻度共用的描边色
    QColor arcA;
    QColor arcB;
    QColor arcC;
    QColor floorMid;
    QColor floorBottom;
    QColor border;
    QColor dotA;
    QColor dotB;
    QColor dotC;
    QColor titleHi;
    QColor titleMid;
    QColor titleLo;
    QColor metaInk;
    QColor sepA;
    QColor sepB;
    QColor lyricCurrent;
    QColor lyricIdle;
    QColor spineA;
    QColor spineB;
    QColor spineC;
    QColor spineThin;
    QColor spineTop;
};

static const LightStagePalette kLightPalettes[] = {
    // 0 冰川蓝：浅底 + 一颗“有边界”的冷光。浅色最大的坑是光晕一摊开就把
    // 右半边的歌名/歌词洗成一片白，所以浅色表整体压暗、加深，光只留在封面附近。
    {QColor(252, 253, 255), QColor(245, 249, 255), QColor(232, 240, 252), QColor(74, 110, 190),
     QColor(120, 196, 255), QColor(72, 120, 232), QColor(128, 86, 226), QColor(232, 112, 186),
     QColor(206, 140, 255), QColor(176, 150, 255), QColor(150, 164, 255), QColor(160, 150, 240),
     QColor(86, 102, 190), QColor(72, 104, 215), QColor(62, 86, 190),
     QColor(60, 226, 232), QColor(126, 92, 240), QColor(240, 72, 152),
     QColor(238, 243, 253), QColor(206, 220, 244), QColor(86, 112, 196),
     QColor(34, 196, 232), QColor(112, 86, 236), QColor(232, 58, 140),
     // 文字四色再压一档：浅底上的墨色只要不到 (40,40,60) 这一级，
     // 在 250 以上的底色上就只剩下“一层灰影”，实机看起来就是“看不清”。
     QColor(20, 18, 50), QColor(26, 48, 136), QColor(88, 28, 112),
     QColor(34, 30, 64), QColor(56, 96, 176), QColor(150, 60, 140),
     QColor(8, 42, 96), QColor(40, 38, 66),
     QColor(30, 96, 180), QColor(96, 64, 168), QColor(176, 60, 132),
     QColor(96, 120, 190), QColor(60, 100, 180)},
    // 1 樱粉暖：浅暖主题专用，主光走杏粉金，收尾改为珊瑚。
    {QColor(255, 251, 250), QColor(253, 246, 243), QColor(246, 234, 232), QColor(190, 120, 140),
     QColor(255, 178, 150), QColor(240, 120, 120), QColor(214, 110, 190), QColor(255, 150, 90),
     QColor(255, 196, 170), QColor(246, 178, 196), QColor(238, 170, 196), QColor(230, 170, 200),
     QColor(196, 96, 120), QColor(232, 132, 120), QColor(196, 96, 110),
     QColor(255, 170, 90), QColor(228, 110, 150), QColor(255, 110, 96),
     QColor(252, 242, 240), QColor(238, 220, 218), QColor(206, 140, 150),
     QColor(250, 140, 60), QColor(226, 84, 140), QColor(240, 64, 90),
     // 暖主题同样压到深墨：樱粉底偏红，字色若停在 (104,56,60) 会与底同色相，读起来发糊。
     QColor(60, 18, 30), QColor(132, 36, 54), QColor(152, 48, 34),
     QColor(82, 32, 42), QColor(196, 88, 70), QColor(196, 70, 120),
     QColor(116, 24, 40), QColor(80, 38, 44),
     QColor(196, 92, 60), QColor(186, 72, 120), QColor(206, 96, 70),
     QColor(190, 150, 160), QColor(200, 130, 100)},
};
static const int kLightPaletteCount = int(sizeof(kLightPalettes) / sizeof(kLightPalettes[0]));
static_assert(kStagePaletteCount == kLightPaletteCount,
              "深浅两套色表必须一一对应，序号就是主题里的 stagePalette");

const StagePalette &paletteAt(int index)
{
    return kStagePalettes[qBound(0, index, kStagePaletteCount - 1)];
}

const LightStagePalette &lightPaletteAt(int index)
{
    return kLightPalettes[qBound(0, index, kLightPaletteCount - 1)];
}

/// 频谱点阵取色：从冷青经紫到暖粉，整排点自左向右走这条色路。
/// 三个端点由当前主题给出，所以换主题时点阵与主光是同一套色路。
QColor spectrumDotColor(qreal progress, const QColor &cyan, const QColor &violet,
                        const QColor &pink)
{
    const qreal p = qBound(0.0, progress, 1.0);
    return p < 0.5 ? mixColors(cyan, violet, p * 2.0)
                   : mixColors(violet, pink, (p - 0.5) * 2.0);
}

/// @brief 生成来源徽标文本：直链/源 id/网络/本地。
QString sourceLabel(const MediaItem &item)
{
    if (item.sourceId == QLatin1String("link"))
        return QObject::tr("直链");
    if (!item.sourceId.isEmpty())
        return item.sourceId;
    return item.online ? QObject::tr("网络") : QObject::tr("本地");
}

/// @brief 从封面缩略图估算可用于光晕/下划线的强调色。
/// @return 有效的彩色；封面为空或像素全是黑/白/灰时返回无效色。
/// @note 跳过极暗、极亮和低饱和像素；结果过灰时提饱和度与亮度，
///       避免强调色在深色背景上完全看不见。
QColor accentFromCover(const QPixmap &cover)
{
    if (cover.isNull())
        return QColor();
    const QImage image = cover.toImage().scaled(24, 24, Qt::IgnoreAspectRatio,
                                               Qt::SmoothTransformation);
    if (image.isNull())
        return QColor();
    qint64 r = 0, g = 0, b = 0, count = 0;
    for (int y = 0; y < image.height(); ++y) {
        for (int x = 0; x < image.width(); ++x) {
            const QColor pixel = image.pixelColor(x, y);
            // 跳过纯黑/纯白和几乎无彩度的像素，否则平均出来总是灰。
            if (pixel.lightness() < 24 || pixel.lightness() > 244)
                continue;
            if (pixel.saturation() < 40)
                continue;
            r += pixel.red();
            g += pixel.green();
            b += pixel.blue();
            ++count;
        }
    }
    if (count == 0)
        return QColor();
    QColor color(int(r / count), int(g / count), int(b / count));
    // 封面主色可能偏暗或偏灰，提到适合做光晕/下划线的饱和度与亮度。
    if (color.saturation() < 110)
        color.setHsl(color.hslHue(), 150, qBound(120, color.lightness(), 205));
    return color;
}

} // namespace

/// @brief 构造动感视图：建立 30fps 动画定时器与频谱分析器，并在父控件上安装过滤器。
/// @param parent 舞台父控件；有父控件时铺满其矩形并跟随 resize。
MusicVisualWidget::MusicVisualWidget(QWidget *parent)
    : QWidget(parent)
{
    m_uiFontPx = qBound(9, AppSettings::uiFontSizePx(), 20);
    setObjectName(QStringLiteral("musicVisual"));
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setAutoFillBackground(false);

    m_timer = new QTimer(this);
    m_timer->setInterval(33);
    connect(m_timer, &QTimer::timeout, this, [this] {
        m_phase += m_playing ? 0.055 : 0.012;
        if (m_phase > 10000.0)
            m_phase = 0.0;
        // 呼吸相位独立于 m_phase：转速跟平均能量走，音量越大一圈越快，
        // 光球按这个周期胀缩，而不是被音量条直接推大推小。
        m_breathPhase += 0.06 + 0.07 * qBound(0.0, m_energyGlow, 1.0);
        if (m_breathPhase > 10000.0)
            m_breathPhase = 0.0;
        // 鼓点脉冲衰减：起音时在 drawSpectrum() 置 1，这里每帧收 12%。
        m_beatPulse *= 0.88;
        // 鼓点队列：只有鼓点需要按帧延迟，呼吸与主光同相同频（见绘制处的 kRingWaveBreaths）。
        m_ringBeat.removeFirst();
        m_ringBeat.append(qBound(0.0, m_beatPulse, 1.0));
        if (m_playing) {
            // 浮尘上浮：纯归一化坐标累减，出顶后从底部折返，位置永不越界。
            for (auto &dust : m_dust) {
                dust.ny -= dust.rise;
                if (dust.ny < 0.0)
                    dust.ny += 1.0;
            }
            // 唱片/音符独立于频谱相位旋转：暂停时定时器停止，角度自然冻结。
            m_discRotation += kDiscDegreesPerFrame;
            if (m_discRotation >= 360.0)
                m_discRotation -= 360.0;
            // 歌名跑马灯直接借这个 33ms 节拍推进，不再为标题单开定时器：
            // 动感视图本来每帧都要重绘，多算一个整数偏移没有额外开销。
            m_titleScrollPx += 2.0;
            if (m_titleScrollPx > 100000.0)
                m_titleScrollPx = 0.0;
        }
        if (m_audioSpectrumAge < 1000)
            m_audioSpectrumAge += 33;
        update();
    });

    // 鼓点延迟队列：定长 12 帧先填 0，第一帧之前也不能越界读。
    m_ringBeat.fill(0.0, kRingPulseFrames);

    // 浮尘每次启动重新随机分布：用 QRandomGenerator 取真随机，
    // 同一个程序多开几次、换台机器也不会有两块一模一样的“星座”。
    {
        auto nextRand = []() -> qreal {
            return QRandomGenerator::global()->generateDouble();
        };
        m_dust.reserve(kDustCount);
        for (int i = 0; i < kDustCount; ++i) {
            DustParticle p;
            p.nx = nextRand();
            p.ny = nextRand();
            // 小的飘得慢、大的飘得快，整片才有层次而不是整体平移。
            p.rFactor = 0.0018 + 0.0022 * nextRand();
            // 上浮速度在初版基础上整体 ×1.15：实机看下来偏慢，略快一点才像“在飘”。
            p.rise = (0.00055 + 0.00090 * nextRand()) * 1.15;
            p.phase = nextRand() * 6.2831853;
            m_dust.push_back(p);
        }
    }

    m_spectrum = new AudioSpectrumAnalyzer(this);
    connect(m_spectrum, &AudioSpectrumAnalyzer::levelsChanged,
            this, &MusicVisualWidget::setAudioSpectrum);
    connect(m_spectrum, &AudioSpectrumAnalyzer::unavailable, this,
            [this](const QString &reason) {
                // 播放器音频缓冲不可用时清空真实频谱，绘制层回退到拟真动画。
                m_audioSpectrum.clear();
                m_audioSpectrumAge = 1000;
                MVP_LOG_WARNING(lcMusicVisual) << "音频可视化不可用：" << reason;
            });

    if (parent != nullptr) {
        parent->installEventFilter(this);
        setGeometry(parent->rect());
    }
}

/// @brief 析构时停止频谱采集，避免回调访问已销毁的控件。
MusicVisualWidget::~MusicVisualWidget()
{
    if (m_spectrum != nullptr)
        m_spectrum->stopCapture();
}

/// @brief 切换曲目并重置封面/频谱状态。
/// @param item 当前条目；仅本地条目的 file/UNC 封面会被读取。
/// @note 网络条目的封面地址不读本地文件，防止远程源借 posterUrl 探测磁盘。
void MusicVisualWidget::setTrack(const MediaItem &item)
{
    m_item = item;
    // 换歌必须把歌名跑马灯归位，否则新标题会从上一首的偏移处开始滚。
    m_titleScrollPx = 0.0;
    m_sourceDisplayName.clear();
    m_cover = QPixmap();
    m_coverScaled = QPixmap();
    m_coverScaledRadius = 0;
    m_audioSpectrum.clear();
    m_spectrumDisplay.clear();
    m_spectrumPeaks.clear();
    m_audioSpectrumAge = 1000;
    if (!item.online && item.posterUrl.isLocalFile()) {
        QPixmap loaded(item.posterUrl.toLocalFile());
        if (!loaded.isNull())
            m_cover = loaded;
    }
    const QColor coverAccent = accentFromCover(m_cover);
    m_accent = coverAccent.isValid() ? coverAccent : m_themeAccent;
    update();
}

/// @brief 设置来源徽标显示名（来自源配置的中文名称）。
/// @note 只在文本变化时重绘，避免每帧无意义刷新。
void MusicVisualWidget::setSourceDisplayName(const QString &name)
{
    if (m_sourceDisplayName == name)
        return;
    m_sourceDisplayName = name;
    update();
}

/// @brief 更新主题强调色。
/// @param color 有效颜色；无效值忽略。
/// @note 当前曲目没有封面主色时立即跟随主题；有封面主色时保留封面推导色。
void MusicVisualWidget::setAccentColor(const QColor &color)
{
    if (!color.isValid() || m_themeAccent == color)
        return;
    m_themeAccent = color;
    // 没有封面主色时（例如网络条目或本地无封面音乐）立即跟随主题。
    if (!accentFromCover(m_cover).isValid())
        m_accent = color;
    update();
}

/// @brief 跟随主题明暗切换自绘配色。
/// @note 深色主题继续用深底浅字；明亮主题改为浅底深字，避免出现深色舞台
///       与整页浅色主题割裂。
void MusicVisualWidget::setLightTheme(bool light)
{
    if (m_lightTheme == light)
        return;
    m_lightTheme = light;
    update();
}

/// @brief 设置界面基础字号（像素），并限制在 9..20 的可读范围。
void MusicVisualWidget::setUiFontPx(int pixels)
{
    const int bounded = qBound(9, pixels, 20);
    if (m_uiFontPx == bounded)
        return;
    m_uiFontPx = bounded;
    update();
}

/// @brief 切换舞台配色。只动颜色表，构图、动画相位、频谱状态全部保留。
void MusicVisualWidget::setVisualTheme(int index)
{
    const int bounded = qBound(0, index, kStagePaletteCount - 1);
    if (m_visualTheme == bounded)
        return;
    m_visualTheme = bounded;
    update();
}

/// @brief 整轨复位：清空曲目、封面、频谱、歌词、动画相位并停止定时器/采集。
void MusicVisualWidget::reset()
{
    m_item = MediaItem();
    m_sourceDisplayName.clear();
    m_cover = QPixmap();
    m_coverScaled = QPixmap();
    m_coverScaledRadius = 0;
    m_accent = m_themeAccent;
    m_audioSpectrum.clear();
    m_spectrumDisplay.clear();
    m_spectrumPeaks.clear();
    m_audioSpectrumAge = 1000;
    m_energyGlow = 0.0;
    m_lyrics.clear();
    m_lyricIndex = -1;
    m_phase = 0.0;
    m_discRotation = 0.0;
    m_titleScrollPx = 0.0;
    m_playing = false;
    if (m_timer != nullptr)
        m_timer->stop();
    if (m_spectrum != nullptr)
        m_spectrum->stopCapture();
    update();
}

/// @brief 切换播放/暂停状态，并同步动画定时器与频谱采集。
/// @note 暂停时保留最后一帧真实频谱并定格；只有从未拿到真实数据时
///       才回退拟真动画，避免暂停后出现满屏假能量。
void MusicVisualWidget::setPlaying(bool playing)
{
    if (m_playing == playing)
        return;
    m_playing = playing;
    // 暂停后画面静止，不需要再用 33ms 定时器全窗口重绘；恢复播放时
    // 只在可见状态下重新启动，隐藏窗口仍由 showEvent 负责。
    if (m_timer != nullptr) {
        if (m_playing && isVisible())
            m_timer->start();
        else
            m_timer->stop();
    }
    if (!m_playing) {
        // 暂停/停止时保留最后一帧真实频谱并定格；只有从未拿到真实数据时
        // 才让绘制层回退拟真动画，避免暂停后反而出现满屏假能量。
        m_audioSpectrumAge = m_audioSpectrum.size() == kBandCount ? 0 : 1000;
    }
    updateCaptureState();
    update();
}

/// @brief 绑定用于采集频谱的播放器。
/// @param player 当前 QMediaPlayer；为空时停止采集。
void MusicVisualWidget::setMediaPlayer(QMediaPlayer *player)
{
    if (m_spectrum == nullptr)
        return;
    m_spectrum->attachPlayer(player);
    updateCaptureState();
}

/// @brief 设置歌词行文本。
void MusicVisualWidget::setLyrics(const QStringList &lines)
{
    m_lyrics = lines;
    m_lyricIndex = -1;
    update();
}

/// @brief 更新当前高亮歌词下标；-1 表示无高亮。
void MusicVisualWidget::setLyricIndex(int index)
{
    if (m_lyricIndex == index)
        return;
    m_lyricIndex = index;
    update();
}

/// @brief 清空歌词文本与高亮状态。
void MusicVisualWidget::clearLyrics()
{
    if (m_lyrics.isEmpty() && m_lyricIndex < 0)
        return;
    m_lyrics.clear();
    m_lyricIndex = -1;
    update();
}

/// @brief 绘制完整舞台：背景、频谱、唱片、曲目信息，最后叠加歌词。
void MusicVisualWidget::paintEvent(QPaintEvent *event)
{
    Q_UNUSED(event)
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    const QRectF rect = QRectF(this->rect());
    // 字号由窗口在设置变化时推入，避免每帧构造 QSettings。
    const int basePx = m_uiFontPx;
    drawBackground(painter, rect);
    drawSpectrum(painter, rect);
    drawDisc(painter, rect);
    drawTrackInfo(painter, rect, basePx);
    // 歌词最后绘制，压在频谱之上保证可读
    drawLyrics(painter, rect, basePx);
}

/// @brief 尺寸变化后丢弃按旧半径缓存的封面，下一帧重新缩放。
void MusicVisualWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    m_coverScaled = QPixmap();
    m_coverScaledRadius = 0;
    update();
}

/// @brief 显示时按“播放中且可见”恢复动画与频谱采集。
void MusicVisualWidget::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    // 暂停状态下显示只画一次静态画面，不为动画空转。
    if (m_timer != nullptr && m_playing && !m_timer->isActive())
        m_timer->start();
    updateCaptureState();
}

/// @brief 隐藏时停止动画定时器与频谱采集，避免后台空转。
void MusicVisualWidget::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    if (m_timer != nullptr)
        m_timer->stop();
    if (m_spectrum != nullptr)
        m_spectrum->stopCapture();
}

/// @brief 按“播放中且可见”同步频谱采集开关。
void MusicVisualWidget::updateCaptureState()
{
    if (m_spectrum == nullptr)
        return;
    const bool shouldCapture = m_playing && isVisible();
    if (shouldCapture) {
        if (!m_spectrum->isCapturing())
            m_spectrum->startCapture();
    } else if (m_spectrum->isCapturing()) {
        m_spectrum->stopCapture();
    }
}

/// @brief 接收播放器 PCM 分析出的频段能量。
/// @param levels 长度应为 kBandCount 的归一化能量。
/// @note 只有正在播放时才接受数据；正常播放时由 33ms 定时器统一重绘，
///       这里不额外 update()，避免双倍刷新。
void MusicVisualWidget::setAudioSpectrum(const QVector<float> &levels)
{
    if (!m_playing || levels.isEmpty())
        return;
    m_audioSpectrum = levels;
    m_audioSpectrumAge = 0;
    // 正常播放时 33ms 定时器已在重绘，这里不额外 update()，避免双倍刷新。
}

/// @brief 跟随父控件尺寸变化并保持在父控件最上层。
bool MusicVisualWidget::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == parentWidget() && event->type() == QEvent::Resize) {
        setGeometry(parentWidget()->rect());
        raise();
    }
    return QWidget::eventFilter(watched, event);
}

/// @brief 绘制“光晕核心”舞台：竖向渐变底、细网格、多色标核心光、十道同心光圈与结构层。
/// @note 全部由渐变 + 描边 + 路径构成，不依赖模糊核、shader 或位图遮罩，
///       因此在任何平台、任何缩放比例下都能 1:1 复现同一张画面。
void MusicVisualWidget::drawBackground(QPainter &painter, const QRectF &rect)
{
    const bool light = m_lightTheme;
    // 深色与浅色各有一张表：同一序号在同一套主题里取到配套的深浅两种色。
    const StagePalette &pal = paletteAt(m_visualTheme);
    const LightStagePalette &lit = lightPaletteAt(m_visualTheme);

    // 竖向三段渐变打底：上浅下深，避免整块纯色显得平。
    QLinearGradient bg(rect.topLeft(), rect.bottomLeft());
    if (light) {
        bg.setColorAt(0.0, lit.bgTop);
        bg.setColorAt(0.55, lit.bgMid);
        bg.setColorAt(1.0, lit.bgBottom);
    } else {
        bg.setColorAt(0.0, pal.bgTop);
        bg.setColorAt(0.50, pal.bgMid);
        bg.setColorAt(1.0, pal.bgBottom);
    }
    painter.fillRect(rect, bg);

    // 4% alpha 的细网格：给画面一点“技术底纹”，密但不抢光。
    // 浅色底本身接近纯白，网格比深色需要多一档 alpha 才看得见。
    const qreal gridStep = qMax(28.0, rect.width() / 26.0);
    painter.setPen(QPen(light ? withAlpha(lit.grid, 22)
                              : withAlpha(pal.grid, 10),
                        1.0));
    for (qreal x = rect.left(); x < rect.right(); x += gridStep)
        painter.drawLine(QPointF(x, rect.top()), QPointF(x, rect.bottom()));
    for (qreal y = rect.top(); y < rect.bottom(); y += gridStep)
        painter.drawLine(QPointF(rect.left(), y), QPointF(rect.right(), y));

    // 音频驱动：整幅频谱的平均能量（上一帧算好）决定主光半径、各层 alpha 与光圈亮度。
    // 没有这一层，主光、光圈、核、星芒、浮尘全都静止，只剩点阵在动。
    const qreal drive = qBound(0.0, m_energyGlow, 1.0);
    // 呼吸是独立的低频振荡器（0→1 往返），频率随平均能量加快；鼓点脉冲叠在上面，
    // 给主光一次额外的心跳。十道光圈共用这一相位，只在幅度与亮度上做外传衰减。
    const qreal breath = 0.5 - 0.5 * qCos(m_breathPhase);
    const qreal beat = qBound(0.0, m_beatPulse, 1.0);
    const qreal glowBoost =
        (0.72 + 0.55 * drive) * (0.90 + 0.10 * breath + 0.06 * beat);

    // 核心光：一个多色标径向渐变。渐变本身就是柔边，不需要事后模糊；
    // 白心 → 主色 → 紫 → 暖尾 → 全透明，色路由主题决定。
    const QPointF core(rect.left() + rect.width() * 0.260, rect.top() + rect.height() * 0.420);
    // 半径跟着能量涨落 7.5%：低频一冲，整颗光向外“鼓”一下，这是最容易被眼睛抓到的律动。
    // 浅色底上主光必须收成“封面附近的一小团”（0.31h）：浅底没有暗部兜住光，
    // 半径每放大一成，淡紫就多铺出去一成，实机上读到的是整块面板被洗成藕粉色。
    // 收小之后光只覆盖封面圆盘与内核，右栏（歌名/歌词）落在干净的浅底上。
    const qreal glowRadius = rect.height() * (light ? 0.310 : 0.520)
                             * (1.0 + 0.075 * drive + 0.045 * breath + 0.05 * beat);
    if (glowRadius > 4.0) {
        QRadialGradient glow(core, glowRadius);
        if (light) {
            // 浅色主光的每一档都比深色低一档以上，且外两档几乎收到透明：
            // 浅底靠“色相比”出层次，不靠亮度差，外圈一旦有 alpha 就是在给文字蒙纱。
            glow.setColorAt(0.00, withAlpha(QColor(255, 255, 255), qRound(112 * glowBoost)));
            glow.setColorAt(0.12, withAlpha(lit.glowMid, qRound(84 * glowBoost)));
            glow.setColorAt(0.34, withAlpha(lit.glowCore, qRound(60 * glowBoost)));
            glow.setColorAt(0.62, withAlpha(lit.glowDeep, qRound(30 * glowBoost)));
            glow.setColorAt(0.84, withAlpha(lit.glowWarm, qRound(12 * glowBoost)));
            glow.setColorAt(1.00, withAlpha(lit.glowWarm, 0));
        } else {
            glow.setColorAt(0.00, withAlpha(pal.glowHot, qRound(240 * glowBoost)));
            glow.setColorAt(0.07, withAlpha(pal.glowMid, qRound(232 * glowBoost)));
            glow.setColorAt(0.22, withAlpha(pal.glowCore, qRound(150 * glowBoost)));
            glow.setColorAt(0.46, withAlpha(pal.glowDeep, qRound(92 * glowBoost)));
            glow.setColorAt(0.70, withAlpha(pal.glowWarm, qRound(44 * glowBoost)));
            glow.setColorAt(1.00, withAlpha(pal.glowWarm, 0));
        }
        painter.setPen(Qt::NoPen);
        painter.setBrush(glow);
        painter.drawEllipse(core, glowRadius, glowRadius);

        // 右上不再画“第二颗球”：圆球无论大小都会读成一个贴上去的实心团，
        // 改成一小片缓慢上浮的浮尘——安静时几乎看不见，响度上来才被照亮。
        // 区域固定为 x 0.385～0.655w、y 0.215～0.365h：在歌名块上方，
        // 不压封面圆盘（中心 0.260w/0.420h、半径 0.235min），也不碰歌词块。
        const QColor dustColor = light ? lit.glowCore : pal.glowMid;
        painter.setPen(Qt::NoPen);
        for (const DustParticle &dust : m_dust) {
            const qreal dustX = rect.left() + rect.width() * (0.385 + 0.270 * dust.nx)
                                + rect.width() * 0.004 * qSin(m_phase * 0.7 + dust.phase);
            const qreal dustY = rect.top() + rect.height() * (0.215 + 0.150 * dust.ny);
            // 每颗自己的闪烁相位，避免整片一起明灭像在闪灯。
            // 起伏只留 0.78~1.00：颗粒要“看得见”，不能再若隐若现地忽明忽暗。
            const qreal twinkle = 0.78 + 0.22 * qSin(m_phase * 1.3 + dust.phase * 2.0);
            const int dustAlpha = qRound((14.0 + 64.0 * drive + 20.0 * beat) * twinkle);
            if (dustAlpha <= 2)
                continue;
            painter.setBrush(withAlpha(dustColor, qBound(0, dustAlpha, 255)));
            const qreal dustRadius = qMax(0.8, rect.height() * dust.rFactor);
            painter.drawEllipse(QPointF(dustX, dustY), dustRadius, dustRadius);
        }
        painter.setBrush(Qt::NoBrush);

        painter.setPen(Qt::NoPen);

        // 十道同心光圈就是主光的“气层”：半径从 0.30R 等距铺到 1.66R（每道 0.151R），
        // alpha 依次 82/63/49/38/29/22/17/13/10/8。间距必须是单条等距序列——
        // 拆成内环 + 外层两套间距时，内环末端 0.62R 到外层首圈 1.06R 会空出 0.44R，
        // 实机看就是“中间缺一圈”。
        static const double ringK[10] = {0.30, 0.451, 0.602, 0.753, 0.904,
                                         1.056, 1.207, 1.358, 1.509, 1.66};
        static const int ringA[10] = {82, 63, 49, 38, 29, 22, 17, 13, 10, 8};
        painter.setBrush(Qt::NoBrush);
        for (int i = 0; i < 10; ++i) {
            // 浪花 = 全体同步的呼吸 + 一道向外滚动的亮度浪峰。
            // 呼吸必须同相：若逐圈错开半个周期，相邻两圈会反相（一圈外扩一圈内收），
            // 圈间距几乎不变，读出来是原地上下振动而不是向外传的浪。
            // 浪峰每 kRingWaveBreaths 个呼吸从核心滚到最外圈，相邻两圈亮起时间错开约半个呼吸。
            const qreal waveSpan = ringK[9] - ringK[0];
            const qreal waveS = std::fmod(m_breathPhase / (2.0 * 3.14159265)
                                              / kRingWaveBreaths + 1.0,
                                          1.0);
            const qreal wavePos = (ringK[i] - ringK[0]) / waveSpan;
            // 距离不环回：环回会把 0 与 1 当成同一点，浪峰在核心那一刻最外圈同时被点亮，
            // 变成两头同时起 crest。改成线性距离后浪峰从核心生出、到 1.66R 淡出，再回核心重来。
            const qreal waveDist = waveS - wavePos;
            // 起点留 6%、终点留 10% 做淡入淡出，避免回卷瞬间亮度硬跳。
            const qreal waveEdge =
                qMin<qreal>(1.0, qMin<qreal>(waveS / 0.06, (1.0 - waveS) / 0.10));
            const qreal waveBump =
                std::exp(-(waveDist * waveDist)
                         / (2.0 * kRingWaveSigma * kRingWaveSigma))
                * waveEdge;
            // 鼓点是一次性冲击，没法用相位表达，仍按帧延迟：第 1 圈 1 帧、第 10 圈 10 帧。
            const int idx = qBound(0, kRingPulseFrames - 1 - (i + 1), kRingPulseFrames - 1);
            const qreal lagBeat = m_ringBeat.at(idx);
            // 涨缩幅度随半径自然衰减：浪从核心往外滚，同样的能量摊在越来越长的周长上，越远越弱。
            // 按“相对 glowRadius 的绝对位移”指数衰减（每往外 1R 衰到 e^-0.50 ≈ 0.61），
            // 再除以 ringK 换成相对本圈半径的比例——若十道圈都给固定百分比，
            // 1.66R 那道换算成像素反而比内圈更大，看着是外圈在主导，正好反了。
            // 系数取 0.50：内圈峰值 0.018R（529 高约 4.9px），最外圈约 0.0091R（约 2.5px）；
            // 再往外衰就低于 2px，实机看不见了。
            const qreal ringAmp = 0.018 * std::exp(-0.50 * (ringK[i] - ringK[0]))
                                  * (breath + 0.90 * waveBump
                                     + 0.36 * lagBeat);
            const qreal ringScale = 1.0 + ringAmp / ringK[i];
            // alpha 分三层：底 0.50、全体呼吸 0.06、浪峰 0.95（峰值约 1.5，约底色的 3 倍）。
            // 呼吸只留 0.06 是刻意的：光圈 alpha 本身就从 82 递减到 8，
            // 呼吸一旦压过浪峰，整排一起明灭会把窄亮带盖掉，只剩“全场闪”。
            const qreal ringPulse = 0.50 + 0.06 * breath + 0.95 * waveBump
                                    + 0.08 * lagBeat;
            // 亮度仍按当前平均能量走（这是“多响”而不是“波动”），
            // 只有胀缩/明灭的脉冲按圈延迟。
            // 浅色光圈按 1.0 倍基础 alpha 画：浅底上 0.55 倍那一档几乎看不见，
            // 收窄主光之后光圈本身就成了浅色舞台唯一的结构线，必须站出来。
            const int alpha = light
                ? qRound(ringA[i] * 1.00 * (0.62 + 0.75 * drive) * ringPulse)
                : qRound(ringA[i] * (0.60 + 0.75 * drive) * ringPulse);
            // 浪峰圈同时加粗到约 2.5px：1px 细线单靠 alpha 差在实机读不出来，
            // 粗细是让“浪头”能被一眼看到的唯一可靠维度。
            painter.setPen(QPen(light ? withAlpha(lit.ring, alpha)
                                      : withAlpha(pal.glowMid, alpha),
                                1.0 + 1.5 * waveBump));
            painter.drawEllipse(core, glowRadius * ringK[i] * ringScale,
                                glowRadius * ringK[i] * ringScale);
        }

        // 结构层：白核 + 三道内环 + 四条星芒。没有这一层，主光只是一团
        // 均匀摊开的雾；加上之后才有“核—壳—冕”的可读层次。
        // 核也跟着能量撑大 16%：鼓点落下时中心那点白光会明显地“胀一下”。
        const qreal coreRadius =
            glowRadius * 0.042 * (1.0 + 0.16 * drive + 0.08 * breath);
        QRadialGradient kernel(core, coreRadius);
        if (light) {
            kernel.setColorAt(0.00, QColor(255, 255, 255, 250));
            kernel.setColorAt(0.50, withAlpha(lit.kernelMid, qRound(170 * glowBoost)));
            kernel.setColorAt(1.00, withAlpha(lit.kernelMid, 0));
        } else {
            kernel.setColorAt(0.00, QColor(255, 255, 255, 250));
            kernel.setColorAt(0.50, withAlpha(pal.glowMid, qRound(120 * glowBoost)));
            kernel.setColorAt(1.00, withAlpha(pal.glowCore, 0));
        }
        painter.setPen(Qt::NoPen);
        painter.setBrush(kernel);
        painter.drawEllipse(core, coreRadius, coreRadius);


        // 星芒：横一对略短、竖一对略长，笔刷用线性渐变自然衰减到透明。
        // 长度随能量伸 20%，像被声压顶出去的四道细线。
        for (int i = 0; i < 4; ++i) {
            const bool horizontal = (i % 2) == 0;
            const qreal len = (horizontal ? glowRadius * 0.115 : glowRadius * 0.150)
                              * (1.0 + 0.20 * drive + 0.08 * breath);
            const QPointF outer(core.x() + (i == 0 ? len : (i == 2 ? -len : 0.0)),
                                core.y() + (i == 1 ? len : (i == 3 ? -len : 0.0)));
            QLinearGradient ray(core, outer);
            if (light) {
                ray.setColorAt(0.00, QColor(255, 255, 255, 225));
                ray.setColorAt(0.55, withAlpha(lit.kernelMid, qRound(150 * glowBoost)));
                ray.setColorAt(1.00, withAlpha(lit.kernelMid, 0));
            } else {
                ray.setColorAt(0.00, QColor(255, 255, 255, 225));
                ray.setColorAt(0.55, withAlpha(pal.glowMid, qRound(118 * glowBoost)));
                ray.setColorAt(1.00, withAlpha(pal.glowMid, 0));
            }
            painter.setPen(QPen(QBrush(ray), 1.4));
            painter.drawLine(core, outer);
        }

    }

    // 浅色文字的“纸面”：右栏从 0.44w 起横向铺一层由透明到 bgTop 的薄纱。
    // 光可以收小，但浅色底本身没有暗部，任何一点色相（网格、光圈尾迹、底部薄雾）
    // 落在文字后面都会让字读起来“浮”。这层纱把 0.82w 以东压实成干净纸面，
    // 歌名、元信息、五行歌词都直接落在它上面；左半边完全不受影响。
    if (light) {
        QLinearGradient veil(rect.left() + rect.width() * 0.44, 0.0,
                             rect.left() + rect.width() * 0.82, 0.0);
        veil.setColorAt(0.0, withAlpha(lit.bgTop, 0));
        veil.setColorAt(0.55, withAlpha(lit.bgTop, 150));
        veil.setColorAt(1.0, withAlpha(lit.bgTop, 218));
        painter.fillRect(QRectF(rect.left() + rect.width() * 0.44, rect.top(),
                                rect.width() * 0.56, rect.height()),
                         veil);
    }

    // 底部压暗：给频谱点阵和歌词一个稳定的可读落点。
    // 浅色这里不是“压暗”而是“压一层薄雾”：雾太重会把点阵的对比一起抹平，
    // 只留 40/96 两档，够把底边从渐变里分离出来，又不吃掉点。
    QLinearGradient floor(rect.topLeft(), rect.bottomLeft());
    if (light) {
        floor.setColorAt(0.0, withAlpha(lit.bgTop, 0));
        floor.setColorAt(0.62, withAlpha(lit.floorMid, 40));
        floor.setColorAt(1.0, withAlpha(lit.floorBottom, 96));
    } else {
        floor.setColorAt(0.0, withAlpha(pal.bgBottom, 0));
        floor.setColorAt(0.62, withAlpha(pal.bgBottom, 70));
        floor.setColorAt(1.0, withAlpha(pal.bgBottom.darker(150), 210));
    }
    painter.fillRect(rect, floor);

    painter.setPen(QPen(m_lightTheme ? withAlpha(lit.border, 96)
                                     : withAlpha(pal.grid, 34),
                        1));
    painter.drawRoundedRect(rect.adjusted(1, 1, -1, -1), 14, 14);
}

/// @brief 绘制 46 个频谱光点；有真实能量时按 dBFS 映射，否则用多正弦拟真动画。
/// @note 点阵落在同一条基线上，只靠半径读电平，颜色沿横向走青→紫→粉；
///       峰值改用同色细环延迟回落，替代原来的峰值帽；窗口过窄时仍保证半径 ≥1px。
void MusicVisualWidget::drawSpectrum(QPainter &painter, const QRectF &rect)
{
    const int count = kBandCount;
    const StagePalette &pal = paletteAt(m_visualTheme);
    const LightStagePalette &lit = lightPaletteAt(m_visualTheme);
    const bool live = m_audioSpectrum.size() == kBandCount && m_audioSpectrumAge <= 300;
    const qreal left = rect.left() + rect.width() * 0.075;
    const qreal span = rect.width() * 0.870;
    if (span <= 0 || rect.height() <= 0)
        return;
    const qreal baseY = rect.top() + rect.height() * 0.905;

    const bool reset = m_spectrumDisplay.size() != count || m_spectrumPeaks.size() != count;
    if (reset) {
        m_spectrumDisplay.resize(count);
        m_spectrumPeaks.resize(count);
    }

    qreal energy = 0.0;

    for (int i = 0; i < count; ++i) {
        qreal target = 0.0;
        if (live) {
            // 真实频谱：QAudioBufferOutput 给出的播放器自身 PCM，低频鼓点
            // 和高频乐器各自对应。dBFS 映射后再做一次 gamma，让系统音量
            // 偏低时也能看清细节。
            target = qBound(0.0, qreal(m_audioSpectrum.at(i)), 1.0);
            // gamma 0.60 抬低电平，安静段也有可见起伏。
            target = qPow(target, 0.60);
            // 低频（鼓点段）多给 15%，高端收 8%：眼睛先抓到的是低频的冲击。
            if (i < 12)
                target *= 1.15;
            else if (i >= count - 12)
                target *= 0.92;
            target = qBound(0.0, target, 1.0);
        } else {
            // 播放器缓冲不可用/尚未出首帧时的兜底：保留原来的拟真动画。
            const qreal a = qSin(m_phase * 2.1 + i * 0.52) * 0.5 + 0.5;
            const qreal b = qSin(m_phase * 3.7 + i * 1.17) * 0.5 + 0.5;
            const qreal c = qSin(m_phase * 0.9 + i * 0.21) * 0.5 + 0.5;
            target = 0.16 + (a * 0.46 + b * 0.30 + c * 0.24) * 0.84;
        }

        // 快起慢落：上升一帧靠拢 55%，下降只靠拢 10%，削掉真实频谱的硬跳。
        qreal shown = reset ? target : m_spectrumDisplay.at(i);
        if (!reset) {
            const qreal coeff = target > shown ? 0.55 : 0.12;
            shown += (target - shown) * coeff;
        }
        m_spectrumDisplay[i] = shown;

        // 峰值只向上跟点，向下每帧回落 0.010；暂停时定时器停止，峰值也冻结。
        qreal peak = reset ? shown : m_spectrumPeaks.at(i);
        if (shown >= peak)
            peak = shown;
        else
            peak = qMax(shown, peak - 0.010);
        m_spectrumPeaks[i] = peak;

        energy += shown;
    }

    energy /= count;

    // 平均能量推给主光、十道光圈、核、星芒与浮尘：上跳 0.26（约 4 帧跟上）、
    // 回落 0.12（约 8 帧收完）。上跳刻意放慢，一两帧到位会让整团光“猛地一跳”。
    m_energyGlow += (energy - m_energyGlow)
                    * (reset ? 1.0 : (energy > m_energyGlow ? 0.26 : 0.12));
    // 起音判定：平均能量突然上跳（> 0.06）就是一次鼓点，给主光叠一个额外脉冲。
    // 每帧向 1 靠拢 0.42（约 3 帧到峰）：一帧置满会让半径/亮度一帧跳 5%，看着发跳。
    if (!reset && energy - m_lastEnergy > 0.06)
        m_beatPulse = qMin<qreal>(1.0, m_beatPulse + 0.42);
    m_lastEnergy = energy;

    // 点阵分两段错位：前半留在基线，后半整体抬高一级，中间用 1px 竖线接住台阶。
    // 一条直线的频谱横向读不出左右关系；错开后画面多了一道“台阶”，
    // 低频段和高频段各自成组，观感更像一台仪器而不是一串珠子。
    const int half = count / 2;
    const qreal stagger = rect.height() * 0.018;
    const qreal splitX = left + span * (half - 0.5) / (count - 1);
    const qreal raisedY = baseY - stagger;

    // 基线：两段各自一条发丝线，亮度随平均能量轻微呼吸。
    // 浅色把基调色往该主题的底色上混，冷色底偏冰、暖色底偏杏，否则暖主题会留一道冷线。
    const QColor lineColor = m_lightTheme
        ? mixColors(m_accent, lit.bgTop, 0.55)
        : mixColors(pal.accent, QColor(224, 244, 255), 0.55);
    const int lineAlpha = m_lightTheme ? 52 : qRound(26 + energy * 24);
    painter.setPen(QPen(withAlpha(lineColor, lineAlpha), 1.0));
    painter.drawLine(QPointF(left, baseY), QPointF(splitX, baseY));
    painter.drawLine(QPointF(splitX, raisedY), QPointF(left + span, raisedY));
    // 台阶：把两段基线连起来，否则错位会被读成“右边画飘了”。
    painter.drawLine(QPointF(splitX, raisedY), QPointF(splitX, baseY));

    // 点阵两端收束刻度：两条 1px 短竖，把悬空的点阵“夹”住，
    // 观感上从“一串珠子”变成一把有起止的刻度尺。不配方点——
    // 方点在这一带会被读成噪点而不是刻度。右端刻度跟着抬高后的基线走。
    const QColor tickColor = m_lightTheme ? withAlpha(lit.ring, 115)
                                          : withAlpha(pal.accent, 110);
    painter.setPen(QPen(tickColor, 1.0));
    painter.drawLine(QPointF(left - 10.0, baseY - 6.0), QPointF(left - 10.0, baseY + 6.0));
    painter.drawLine(QPointF(left + span + 10.0, raisedY - 6.0),
                     QPointF(left + span + 10.0, raisedY + 6.0));
    painter.setPen(Qt::NoPen);

    // 光点：半径读电平，内部再分“光晕 + 实体”两层；峰值用同色细环慢一拍回落。
    const qreal dotLift = rect.height() * 0.021;
    // 下排镜像点：压在各自基线下方、半径 0.55 倍、alpha 更低。
    // 单排点阵像一串珠子，多一排倒影后低频一冲就有“下面也有东西在动”。
    const qreal mirrorDrop = rect.height() * 0.011;
    const qreal dotUnit = qMax(1.2, rect.height() * 0.0022);
    // 点径跟音量，但要留在“点与点分得开”的上限：46 点铺满 0.87w 时，
    // 相邻点中心距约 0.019w；点径再大就首尾相粘、糊成一条粗光带（实机已验证偏挤）。
    // 0.0105h 让最大半径约 6.7px（529 高），直径约为中心距的 2/3。
    const qreal dotAmp = rect.height() * 0.0105;
    painter.setPen(Qt::NoPen);
    for (int i = 0; i < count; ++i) {
        const qreal frac = count > 1 ? qreal(i) / (count - 1) : 0.0;
        const qreal x = left + span * frac;
        const qreal segBase = i >= half ? raisedY : baseY;
        const qreal shown = m_spectrumDisplay.at(i);
        const qreal peak = m_spectrumPeaks.at(i);
        // 整段随电平离基线弹开：低频一冲，这一段点整体上移、倒影整体下沉。
        // 上缘压在 0.858h，不顶到歌词块（底界 0.855h）。
        const qreal dotY = segBase - dotLift - rect.height() * 0.024 * shown;
        // 下排镜像跟着公共基线一起被推下去，上排错位才有参照。
        const qreal mirrorY = baseY + mirrorDrop + rect.height() * 0.030 * shown;
        // 两端各三点略收，避免点阵被画布边缘硬切。
        const qreal edgeScale = (i < 3 || i >= count - 3) ? 0.78 : 1.0;
        const qreal radius = (dotUnit + dotAmp * shown) * edgeScale;

        QColor color = m_lightTheme ? spectrumDotColor(frac, lit.dotA, lit.dotB, lit.dotC)
                                    : spectrumDotColor(frac, pal.dotA, pal.dotB, pal.dotC);
        if (m_lightTheme)
            color = color.darker(125);

        // 亮度也读电平：安静的段是暗点、响的段是亮点，不只靠大小区分。
        // 浅色底上一颗淡点等于没有，所以三档 alpha 都比深色再抬一截。
        painter.setBrush(withAlpha(color, m_lightTheme ? qRound(46 + 56 * shown)
                                                       : qRound(52 + 60 * shown)));
        painter.drawEllipse(QPointF(x, mirrorY), radius * 0.55, radius * 0.55);

        // 光晕收到 1.45 倍、alpha 再压一档：太厚的外扩会把相邻点的光晕叠成一片。
        painter.setBrush(withAlpha(color, m_lightTheme ? qRound(22 + 36 * shown)
                                                       : qRound(22 + 34 * shown)));
        painter.drawEllipse(QPointF(x, dotY), radius * 1.45, radius * 1.45);
        painter.setBrush(withAlpha(color, m_lightTheme ? qRound(152 + 92 * shown)
                                                       : qRound(140 + 95 * shown)));
        painter.drawEllipse(QPointF(x, dotY), radius, radius);

        if (peak > shown + 0.02) {
            const qreal ringRadius = (dotUnit + dotAmp * peak) * edgeScale + 1.5;
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(withAlpha(color, m_lightTheme ? 120 : 130), 1.0));
            painter.drawEllipse(QPointF(x, dotY), ringRadius, ringRadius);
            painter.setPen(Qt::NoPen);
        }
    }
}

/// @brief 在核心光里画封面圆盘；无封面时整块留空，让主光源独自承担画面。
/// @note 圆盘位于主光中心、半径 0.235*min(w,h)，让封面成为光源本体；
///       外圈用虹彩渐变描边，与脊线、灯带点同一套配色。
void MusicVisualWidget::drawDisc(QPainter &painter, const QRectF &rect)
{
    if (m_cover.isNull())
        return;
    if (rect.width() < 420.0 || rect.height() < 220.0)
        return;

    const qreal radius = qMin(rect.width(), rect.height()) * 0.235;
    const QPointF center(rect.left() + rect.width() * 0.260,
                         rect.top() + rect.height() * 0.420);

    QPainterPath clip;
    clip.addEllipse(center, radius, radius);
    painter.setClipPath(clip);
    const int pixelRadius = qMax(1, qRound(radius));
    if (m_coverScaled.isNull() || m_coverScaledRadius != pixelRadius) {
        m_coverScaled = m_cover.scaled(pixelRadius * 2, pixelRadius * 2,
                                       Qt::KeepAspectRatioByExpanding,
                                       Qt::SmoothTransformation);
        m_coverScaledRadius = pixelRadius;
    }
    const QPixmap &scaled = m_coverScaled;
    // 封面按唱片方式顺时针旋转；裁剪路径仍按屏幕坐标固定，封面不会
    // 旋出圆形边界。暂停时角度由定时器冻结，保持当前朝向。
    painter.save();
    painter.translate(center);
    painter.rotate(m_discRotation);
    painter.drawPixmap(QRectF(-radius, -radius, radius * 2, radius * 2), scaled,
                      QRectF((scaled.width() - radius * 2) / 2.0,
                             (scaled.height() - radius * 2) / 2.0,
                             radius * 2, radius * 2));
    painter.restore();
    painter.setClipping(false);

    QLinearGradient ring(center.x() - radius, center.y() - radius,
                         center.x() + radius, center.y() + radius);
    if (m_lightTheme) {
        const LightStagePalette &lit = lightPaletteAt(m_visualTheme);
        ring.setColorAt(0.00, withAlpha(lit.arcA, 220));
        ring.setColorAt(0.50, withAlpha(lit.arcB, 220));
        ring.setColorAt(1.00, withAlpha(lit.arcC, 220));
    } else {
        const StagePalette &pal = paletteAt(m_visualTheme);
        ring.setColorAt(0.00, withAlpha(pal.arcA, 220));
        ring.setColorAt(0.50, withAlpha(pal.arcB, 220));
        ring.setColorAt(1.00, withAlpha(pal.arcC, 220));
    }
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(QBrush(ring), qMax(1.5, radius / 70.0)));
    painter.drawEllipse(center, radius, radius);
}

/// @brief 绘制右侧右对齐的曲目块：渐变大字歌名 + 一行小字元信息。
/// @param basePx 设置页推入的基础字号；歌名字号再按窗口高度放大。
/// @note 歌名用竖向渐变笔刷填充（白→冰蓝→淡紫），字距拉开到 0.10 字高；
///       品质/来源/暂停合并成一行“·”分隔的元信息，不再用胶囊徽标。
void MusicVisualWidget::drawTrackInfo(QPainter &painter, const QRectF &rect, int basePx)
{
    // 删除当前条目后 reset() 会清空 m_item；此时不要继续画“未知曲目/未知歌手”，
    // 否则用户仍会看到一张写着占位文案的动感视图，误以为没有复位。
    if (!m_item.isValid())
        return;

    const bool compact = rect.width() < 620.0;
    const qreal right = rect.left() + rect.width() * 0.945;
    const qreal blockWidth = qMax(140.0, rect.width() * (compact ? 0.86 : 0.345));
    const qreal left = right - blockWidth;
    const LightStagePalette &lit = lightPaletteAt(m_visualTheme);

    // 字号以设置页的界面字号为主轴（默认 13px → 30px），窗口高度只做轻微适配：
    // 2.31 倍即 13*2.31≈30，高度因子在常用的 529 像素高窗口上正好取 1.0。
    const qreal heightFactor = qBound(0.90, rect.height() / 529.0, 1.30);
    const int titlePx = qMax(12, qRound(basePx * 2.31 * heightFactor));
    QFont titleFont = font();
    titleFont.setPixelSize(titlePx);
    titleFont.setBold(true);
    titleFont.setLetterSpacing(QFont::AbsoluteSpacing, titlePx * 0.05);
    painter.setFont(titleFont);

    const QFontMetrics titleMetrics(titleFont);
    const QString fullTitle = m_item.title.isEmpty() ? tr("未知曲目") : m_item.title;
    // 放得下就按原来的右对齐静态绘制；放不下才进跑马灯，避免短标题也无谓晃动。
    const qreal fullTitleWidth = titleMetrics.horizontalAdvance(fullTitle);
    const qreal titleTop = rect.top() + rect.height() * 0.315;
    QLinearGradient titleInk(left, titleTop, left, titleTop + titlePx * 1.30);
    if (m_lightTheme) {
        titleInk.setColorAt(0.0, lit.titleHi);
        titleInk.setColorAt(0.55, lit.titleMid);
        titleInk.setColorAt(1.0, lit.titleLo);
    } else {
        const StagePalette &pal = paletteAt(m_visualTheme);
        titleInk.setColorAt(0.0, pal.titleHi);
        titleInk.setColorAt(0.55, pal.titleMid);
        titleInk.setColorAt(1.0, pal.titleLo);
    }
    painter.setPen(QPen(QBrush(titleInk), 1.0));
    const QRectF titleBox(left, titleTop, blockWidth, titlePx * 1.30);
    if (fullTitleWidth <= blockWidth) {
        painter.drawText(titleBox, Qt::AlignRight | Qt::AlignVCenter, fullTitle);
    } else {
        // 歌名跑马灯：裁剪在标题块内横向滚动，两段首尾相接无缝回环。
        // 相位由 33ms 主定时器推进（见构造函数），暂停时自然停住。
        painter.save();
        painter.setClipRect(titleBox);
        const qreal gap = titlePx * 0.9;
        const qreal period = fullTitleWidth + gap;
        const qreal offset = std::fmod(m_titleScrollPx, period);
        painter.drawText(QRectF(left - offset, titleTop, fullTitleWidth, titlePx * 1.30),
                         Qt::AlignLeft | Qt::AlignVCenter, fullTitle);
        painter.drawText(
            QRectF(left - offset + period, titleTop, fullTitleWidth, titlePx * 1.30),
            Qt::AlignLeft | Qt::AlignVCenter, fullTitle);
        painter.restore();
    }

    // 元信息：歌手 · 品质 · 来源 · 暂停，全部并成一行小字。
    QStringList metaParts;
    metaParts.append(m_item.artist.isEmpty() ? tr("未知歌手") : m_item.artist);
    if (!m_item.quality.isEmpty())
        metaParts.append(m_item.quality);
    metaParts.append(m_sourceDisplayName.isEmpty() ? sourceLabel(m_item) : m_sourceDisplayName);
    if (!m_playing)
        metaParts.append(tr("已暂停"));

    QFont metaFont = font();
    metaFont.setPixelSize(qMax(9, basePx - 1));
    metaFont.setLetterSpacing(QFont::AbsoluteSpacing, 2.0);
    painter.setFont(metaFont);
    const qreal metaTop = titleTop + titlePx * 1.30 + 2.0;
    const QFontMetrics metaMetrics(metaFont);
    const qreal metaHeight = metaMetrics.height() + 4;
    const QColor metaInk = m_lightTheme ? withAlpha(lit.metaInk, 232)
                                        : withAlpha(QColor(170, 210, 240), 200);
    const StagePalette &metaPal = paletteAt(m_visualTheme);

    // 分项逐段右对齐绘制，分隔点单独用渐变笔刷：整行一次 drawText 时
    // “·”只能吃纯色，换成渐变后这行小字才和上面的色带、主光连成一套。
    const qreal sepSpan = metaMetrics.horizontalAdvance(QStringLiteral(" · "));
    qreal cursor = right;
    for (int i = metaParts.size() - 1; i >= 0; --i) {
        const QString text =
            metaMetrics.elidedText(metaParts.at(i), Qt::ElideRight, int(blockWidth));
        const qreal w = metaMetrics.horizontalAdvance(text);
        if (cursor - w - (i > 0 ? sepSpan : 0.0) < left)
            break;
        painter.setPen(metaInk);
        painter.drawText(QRectF(cursor - w, metaTop, w, metaHeight),
                         Qt::AlignRight | Qt::AlignVCenter, text);
        cursor -= w;
        if (i == 0)
            break;

        QLinearGradient sep(cursor - sepSpan, metaTop, cursor, metaTop);
        if (m_lightTheme) {
            sep.setColorAt(0.0, withAlpha(lit.sepA, 200));
            sep.setColorAt(1.0, withAlpha(lit.sepB, 200));
        } else {
            sep.setColorAt(0.0, withAlpha(metaPal.arcB, 215));
            sep.setColorAt(1.0, withAlpha(metaPal.arcC, 215));
        }
        painter.setPen(QPen(QBrush(sep), 1.0));
        painter.drawText(QRectF(cursor - sepSpan, metaTop, sepSpan, metaHeight),
                         Qt::AlignHCenter | Qt::AlignVCenter, QStringLiteral("·"));
        cursor -= sepSpan;
    }

    // 右栏脊线：歌名右端外侧 4px 竖向色带，把标题块的右边界钉住，
    // 让右侧文字不再“浮”在空场里。只覆盖歌名高度、不延伸到歌词区，
    // 否则会读成滚动条。色路取主题里的虹彩三点，与主光同一套语言。
    const StagePalette &spinePal = paletteAt(m_visualTheme);
    const qreal spineW = compact ? 3.0 : 4.0;
    const qreal spineX = right + (compact ? 10.0 : 14.0);
    // 起止紧贴字形块：跳过字体上方的空白行高，不让色带尾巴压到元信息行。
    const qreal spineTop = titleTop + titlePx * 0.10;
    const qreal spineH = titlePx * 1.06;
    QLinearGradient spine(spineX, spineTop, spineX, spineTop + spineH);
    if (m_lightTheme) {
        spine.setColorAt(0.00, withAlpha(lit.spineA, 210));
        spine.setColorAt(0.55, withAlpha(lit.spineB, 155));
        spine.setColorAt(1.00, withAlpha(lit.spineC, 85));
    } else {
        spine.setColorAt(0.00, withAlpha(spinePal.arcA, 210));
        spine.setColorAt(0.55, withAlpha(spinePal.arcB, 150));
        spine.setColorAt(1.00, withAlpha(spinePal.arcC, 60));
    }
    // 纯填充不描边：4px 上加描边或圆角会糊成 2px，失去刻度感。
    painter.setPen(Qt::NoPen);
    painter.setBrush(spine);
    painter.drawRect(QRectF(spineX, spineTop, spineW, spineH));

    // 双线脊：主带左侧 1px 极淡同色线，和光核那三道细环同语言。
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(withAlpha(m_lightTheme ? lit.spineThin : spinePal.arcA, 40),
                        1.0));
    painter.drawLine(QPointF(spineX - 3.0, spineTop),
                     QPointF(spineX - 3.0, spineTop + spineH));

    // 顶端 T 形收口：6px 横线压住色带起点，避免色带“从空气里冒出来”；
    // 底部仍靠 alpha 渐隐收尾，一收一放，读成刻度尺的两端。
    painter.setPen(QPen(withAlpha(m_lightTheme ? lit.spineTop : spinePal.arcA, 150),
                        1.0));
    painter.drawLine(QPointF(spineX - 1.0, spineTop),
                     QPointF(spineX + spineW + 1.0, spineTop));
}

/// @brief 绘制右侧右对齐的歌词块，当前行换成冰蓝并加下划线。
/// @param basePx 基础字号；当前行使用 basePx+3。
/// @note 固定显示 5 行，按当前下标上下滚动；越靠边缘越淡形成景深，
///       文本过长时右侧省略；整块落在 0.60~0.855h，避开底部点阵。
void MusicVisualWidget::drawLyrics(QPainter &painter, const QRectF &rect, int basePx)
{
    if (m_lyrics.isEmpty())
        return;

    const bool compact = rect.width() < 720.0;
    const qreal width = rect.width() * (compact ? 0.86 : 0.355);
    const qreal right = rect.left() + rect.width() * 0.945;
    const qreal left = right - width;
    const qreal top = rect.top() + rect.height() * 0.600;
    const qreal height = rect.height() * 0.255;
    if (width < 160.0 || height < 70.0)
        return;

    const int visible = 5;
    int anchor = m_lyricIndex >= 0 ? m_lyricIndex : 0;
    int first = anchor - 2;
    first = qBound(0, first, qMax(0, m_lyrics.size() - visible));

    const qreal rowHeight = height / visible;
    const qreal centerY = top + height / 2.0;

    QFont lyricFont = font();
    lyricFont.setPixelSize(basePx);

    for (int row = 0; row < visible; ++row) {
        const int index = first + row;
        if (index >= m_lyrics.size())
            break;

        const QString text = m_lyrics.at(index).trimmed();
        if (text.isEmpty())
            continue;

        const bool current = index == m_lyricIndex;
        const int distance = m_lyricIndex >= 0 ? qAbs(index - m_lyricIndex) : qAbs(row - 2);

        // 上下边缘渐隐：中间最亮，外侧两行变暗，形成舞台景深。
        // 浅色底的 alpha 下限抬到 165：低于这个值，浅底上的淡墨会被读成“没写”；
        // 上限也从 240 提到 250，让靠中心的整行真正压实。距离衰减只留 16/级——
        // 景深是给眼睛一个层次，不是把外侧两行擦掉。
        const qreal rowCenter = top + (row + 0.5) * rowHeight;
        const qreal edge = qBound(0.0, 1.0 - qAbs(rowCenter - centerY) / (height / 2.0), 1.0);
        const int alpha = current
                              ? 255
                              : (m_lightTheme
                                     ? qBound(165,
                                              int((238 - 16 * distance) * (0.74 + 0.26 * edge)),
                                              250)
                                     : qBound(70, int((150 - 20 * distance) * (0.55 + 0.45 * edge)),
                                              220));

        lyricFont.setPixelSize(current ? basePx + 3 : basePx);
        lyricFont.setBold(current);
        // 右对齐时负字距会把末字贴住右边，只在非当前行做极小收紧。
        lyricFont.setLetterSpacing(QFont::AbsoluteSpacing, current ? 0.0 : -0.2);
        painter.setFont(lyricFont);

        const QRectF rowRect(left, rowCenter - rowHeight / 2.0, width, rowHeight);
        const QFontMetrics lyricMetrics(lyricFont);
        const QString elided = lyricMetrics.elidedText(text, Qt::ElideRight, int(width - 4.0));

        // 当前句用主题高亮色 + 一条右对齐下划线；不再用居中发光底带，
        // 避免和右侧排版打架。
        const StagePalette &pal = paletteAt(m_visualTheme);
        const LightStagePalette &lit = lightPaletteAt(m_visualTheme);
        QColor color = current ? (m_lightTheme ? lit.lyricCurrent : pal.lyricCurrent)
                               : (m_lightTheme ? lit.lyricIdle : pal.lyricIdle);
        color.setAlpha(alpha);
        painter.setPen(color);
        painter.drawText(rowRect, Qt::AlignRight | Qt::AlignVCenter, elided);

        if (current) {
            const qreal w = lyricMetrics.horizontalAdvance(elided);
            QLinearGradient underline(right - w, rowCenter, right, rowCenter);
            underline.setColorAt(0.0, withAlpha(lit.arcA, 0));
            underline.setColorAt(1.0, withAlpha(lit.arcA, 210));
            painter.setPen(Qt::NoPen);
            painter.setBrush(underline);
            painter.drawRect(QRectF(right - w, rowCenter + rowHeight / 2.0 - 3.0, w, 1.4));
        }
    }
}

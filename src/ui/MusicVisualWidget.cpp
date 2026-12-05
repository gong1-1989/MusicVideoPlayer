/// @file MusicVisualWidget.cpp
/// @brief 音乐动感视图的绘制与频谱状态实现。
#include "ui/MusicVisualWidget.h"
#include "ui/SilkStageShader.h"
#include "util/Logging.h"

#include "audio/AudioSpectrumAnalyzer.h"
#include "settings/AppSettings.h"

#include <QEvent>
#include <QFontMetrics>
#include <QHideEvent>
#include <QLinearGradient>
#include <QLoggingCategory>
#include <QOpenGLBuffer>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLShader>
#include <QOpenGLShaderProgram>
#include <QOpenGLTexture>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QResizeEvent>
#include <QShowEvent>
#include <QTimer>
#include <QUrl>
#include <QVector2D>
#include <QVector3D>
#include <QtMath>

#include <utility>

Q_LOGGING_CATEGORY(lcMusicVisual, "mvp.ui.musicvisual")

namespace {

// 频谱柱数量固定为 46，AudioSpectrumAnalyzer 输出的频段数必须与它一致，
// 否则绘制层按“无真实数据”回退拟真动画。
constexpr int kBandCount = 46;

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

/// @brief 把主题色传给 GLSL 的 vec3 uniform。
QVector3D toVec3(const QColor &color)
{
    return QVector3D(color.redF(), color.greenF(), color.blueF());
}

/// 低频暖粉 -> 橙 -> 紫 -> 蓝 -> 高频薄荷青；比单一主题色更能表现频段层次。
QColor spectrumPaletteColor(qreal progress)
{
    static const QColor stops[] = {
        QColor(255, 94, 158), QColor(255, 150, 92), QColor(173, 110, 255),
        QColor(80, 170, 255), QColor(55, 235, 205)
    };
    const int segmentCount = 4; // stops 有 5 个颜色，形成 4 段插值
    const qreal value = qBound(0.0, progress, 1.0) * segmentCount;
    const int index = qMin(segmentCount - 1, int(value));
    return mixColors(stops[index], stops[index + 1], value - index);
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

/// @brief 声球+丝绸的主题材质色。
/// @note 这不是简单的 QSS 强调色：蓝色主题需要海蓝玻璃和深青柱脚，
///       粉色主题需要莓红柱脚，轻快主题必须用暗边压住浅底，不能共用一套紫粉。
struct SilkPalette {
    QColor orbDeep;
    QColor orbCore;
    QColor orbWarm;
    QColor orbCool;
    QColor orbRim;
    QColor ribbonA;
    QColor ribbonB;
    QColor ribbonC;
    QColor ribbonEdge;
    QColor wave;
    QColor horizon;
};

SilkPalette silkPaletteFor(const QString &themeId, bool lightTheme)
{
    if (themeId == QLatin1String("blue")) {
        return {QColor(10, 45, 66), QColor(38, 104, 145), QColor(176, 238, 255),
                QColor(74, 224, 224), QColor(225, 249, 255), QColor(74, 58, 150),
                QColor(24, 116, 158), QColor(158, 240, 250), QColor(240, 252, 255),
                QColor(28, 100, 150), QColor(41, 123, 154)};
    }
    if (themeId == QLatin1String("light")) {
        return {QColor(34, 24, 72), QColor(92, 70, 168), QColor(255, 184, 229),
                QColor(112, 233, 235), QColor(85, 66, 155), QColor(66, 51, 126),
                QColor(112, 88, 196), QColor(196, 168, 248), QColor(250, 246, 255),
                QColor(105, 78, 188), QColor(86, 68, 156)};
    }
    if (themeId == QLatin1String("pink")) {
        return {QColor(58, 18, 36), QColor(156, 60, 100), QColor(255, 206, 226),
                QColor(255, 178, 150), QColor(255, 243, 249), QColor(112, 35, 65),
                QColor(218, 82, 146), QColor(255, 186, 166), QColor(255, 244, 249),
                QColor(202, 85, 135), QColor(150, 56, 94)};
    }
    // dark 以及未知 id 的兜底；未知浅色仍走浅色材质，避免白底上出现深空球。
    if (lightTheme)
        return {QColor(38, 31, 78), QColor(92, 78, 172), QColor(255, 178, 228),
                QColor(95, 232, 228), QColor(86, 68, 155), QColor(69, 54, 128),
                QColor(112, 92, 198), QColor(197, 170, 248), QColor(249, 245, 255),
                QColor(105, 80, 190), QColor(88, 68, 158)};
    return {QColor(4, 8, 24), QColor(55, 76, 154), QColor(255, 150, 226),
            QColor(66, 239, 230), QColor(224, 243, 255), QColor(241, 118, 204),
            QColor(122, 128, 255), QColor(89, 235, 235), QColor(239, 249, 255),
            QColor(108, 164, 255), QColor(188, 220, 255)};
}

} // namespace

/// @brief 构造动感视图：建立 30fps 动画定时器与频谱分析器，并在父控件上安装过滤器。
/// @param parent 舞台父控件；有父控件时铺满其矩形并跟随 resize。
MusicVisualWidget::MusicVisualWidget(QWidget *parent)
    : QOpenGLWidget(parent)
{
    m_uiFontPx = qBound(9, AppSettings::uiFontSizePx(), 20);
    setObjectName(QStringLiteral("musicVisual"));
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAutoFillBackground(false);

    m_timer = new QTimer(this);
    m_timer->setInterval(33);
    connect(m_timer, &QTimer::timeout, this, [this] {
        m_phase += m_playing ? 0.055 : 0.012;
        if (m_phase > 10000.0)
            m_phase = 0.0;
        if (m_playing) {
            // 唱片/音符独立于频谱相位旋转：暂停时定时器停止，角度自然冻结。
            m_discRotation += kDiscDegreesPerFrame;
            if (m_discRotation >= 360.0)
                m_discRotation -= 360.0;
        }
        if (m_audioSpectrumAge < 1000)
            m_audioSpectrumAge += 33;
        update();
    });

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
    cleanupGL();
}

/// @brief 切换曲目并重置封面/频谱状态。
/// @param item 当前条目；仅本地条目的 file/UNC 封面会被读取。
/// @note 网络条目的封面地址不读本地文件，防止远程源借 posterUrl 探测磁盘。
void MusicVisualWidget::setTrack(const MediaItem &item)
{
    m_item = item;
    m_sourceDisplayName.clear();
    m_cover = QPixmap();
    m_coverScaled = QPixmap();
    m_coverScaledRadius = 0;
    m_coverTextureDirty = true;
    m_audioSpectrum.clear();
    m_spectrumDisplay.clear();
    m_spectrumPeaks.clear();
    m_spectrumEnergy = 0.0;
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

/// @brief 记录当前主题 id，供声球和丝绸取对应的材质色。
/// @note 蓝色、粉色、轻快都是浅色主题，只靠 m_lightTheme 无法区分；
///       这里必须拿到 ThemeManager 的真实 id，否则四套主题会共用紫粉材质。
void MusicVisualWidget::setThemeId(const QString &id)
{
    if (m_themeId == id)
        return;
    m_themeId = id;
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

/// @brief 整轨复位：清空曲目、封面、频谱、歌词、动画相位并停止定时器/采集。
void MusicVisualWidget::reset()
{
    m_item = MediaItem();
    m_sourceDisplayName.clear();
    m_cover = QPixmap();
    m_coverScaled = QPixmap();
    m_coverScaledRadius = 0;
    m_coverTextureDirty = true;
    m_accent = m_themeAccent;
    m_audioSpectrum.clear();
    m_spectrumDisplay.clear();
    m_spectrumPeaks.clear();
    m_spectrumEnergy = 0.0;
    m_audioSpectrumAge = 1000;
    m_lyrics.clear();
    m_lyricIndex = -1;
    m_phase = 0.0;
    m_discRotation = 0.0;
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

/// @brief 初始化 GPU 丝绸舞台：编译全屏四边形着色器并准备顶点缓冲。
/// @note 着色器只画声球/丝带/低频波，背景和文字仍由 QPainter 负责；
///       着色器失败时 m_glReady 为 false，宽窗自动回退到旧 QPainter 丝绸路径。
void MusicVisualWidget::initializeGL()
{
    QOpenGLFunctions *functions = QOpenGLContext::currentContext()->functions();
    Q_UNUSED(functions)

    if (m_stageProgram == nullptr) {
        m_stageProgram = new QOpenGLShaderProgram();
        if (!m_stageProgram->addShaderFromSourceCode(QOpenGLShader::Vertex,
                                                     kSilkStageVertexShader)
            || !m_stageProgram->addShaderFromSourceCode(QOpenGLShader::Fragment,
                                                        kSilkStageFragmentShader)
            || !m_stageProgram->link()) {
            MVP_LOG_WARNING(lcMusicVisual)
                << "丝绸舞台着色器编译失败，回退 QPainter：" << m_stageProgram->log();
            delete m_stageProgram;
            m_stageProgram = nullptr;
            m_glReady = false;
            return;
        }
        m_quadPosLoc = m_stageProgram->attributeLocation("aPos");
    }

    if (m_stageQuad == nullptr) {
        static const float vertices[] = {
            -1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f
        };
        m_stageQuad = new QOpenGLBuffer(QOpenGLBuffer::VertexBuffer);
        m_stageQuad->create();
        m_stageQuad->bind();
        m_stageQuad->allocate(vertices, int(sizeof(vertices)));
        m_stageQuad->release();
    }

    // 上下文重建时旧 program/texture 已随 aboutToBeDestroyed 释放；
    // 这里重置封面纹理标记，让下一帧按新上下文重新上传。
    m_coverTextureDirty = true;
    m_glReady = (m_stageProgram != nullptr && m_stageQuad != nullptr
                 && m_quadPosLoc >= 0);
    connect(context(), &QOpenGLContext::aboutToBeDestroyed,
            this, &MusicVisualWidget::cleanupGL,
            Qt::ConnectionType(Qt::DirectConnection | Qt::UniqueConnection));
}

/// @brief 绘制完整舞台：QPainter 画背景和文字，GPU 画声球与丝绸。
void MusicVisualWidget::paintGL()
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    const QRectF rect = QRectF(this->rect());
    const int basePx = m_uiFontPx;

    drawBackground(painter, rect);
    if (useSilkStage(rect)) {
        if (m_glReady) {
            // 背景先由 QPainter 落到 FBO，beginNativePainting 会强制刷新队列；
            // 随后全屏四边形用正常 alpha 混合叠在背景上，文字最后再画。
            painter.beginNativePainting();
            renderSilkStageGL();
            painter.endNativePainting();
        } else {
            drawSilkStage(painter, rect);
        }
    } else {
        // 窄窗/小窗回退到原底部柱状频谱与唱片，保证歌词和曲目信息仍有空间。
        drawSpectrum(painter, rect);
        drawDisc(painter, rect);
    }

    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    drawTrackInfo(painter, rect, basePx);
    drawLyrics(painter, rect, basePx);
}

/// @brief 视口尺寸交给 QOpenGLWidget；真正的 viewport 在 renderSilkStageGL 里按 DPR 设置。
void MusicVisualWidget::resizeGL(int w, int h)
{
    Q_UNUSED(w)
    Q_UNUSED(h)
}

/// @brief 用全屏四边形执行一次丝绸舞台片元着色器。
/// @note 坐标系与 QPainter 一致（左上原点、y 向下）：片元里把 gl_FragCoord
///       的 y 翻转，再按设备像素尺寸换算声球中心和丝带位置。
void MusicVisualWidget::renderSilkStageGL()
{
    if (m_stageProgram == nullptr || m_stageQuad == nullptr || m_quadPosLoc < 0)
        return;

    QOpenGLContext *glContext = QOpenGLContext::currentContext();
    if (glContext == nullptr)
        return;
    QOpenGLFunctions *functions = glContext->functions();

    const qreal dpr = devicePixelRatioF();
    const int pixelWidth = qMax(1, qRound(width() * dpr));
    const int pixelHeight = qMax(1, qRound(height() * dpr));
    const float W = float(pixelWidth);
    const float H = float(pixelHeight);

    functions->glViewport(0, 0, pixelWidth, pixelHeight);
    functions->glDisable(GL_DEPTH_TEST);
    functions->glDisable(GL_CULL_FACE);
    functions->glDisable(GL_SCISSOR_TEST);
    functions->glEnable(GL_BLEND);
    functions->glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    uploadCoverTexture();

    const SilkPalette pal = silkPaletteFor(m_themeId, m_lightTheme);
    QOpenGLShaderProgram *program = m_stageProgram;
    program->bind();

    program->setUniformValue("uRes", QVector2D(W, H));
    program->setUniformValue("uTime", float(m_phase));
    program->setUniformValue("uEnergy", float(qBound(0.0, m_spectrumEnergy, 1.0)));
    program->setUniformValue("uLightTheme", m_lightTheme ? 1.0f : 0.0f);

    auto bandAverage = [this](int from, int to) {
        if (m_spectrumDisplay.size() != kBandCount)
            return 0.0f;
        float sum = 0.0f;
        int count = 0;
        for (int i = from; i <= to; ++i) {
            sum += float(m_spectrumDisplay.at(i));
            ++count;
        }
        return count > 0 ? sum / count : 0.0f;
    };
    const float lowBand = bandAverage(0, 9);
    const float midBand = bandAverage(10, 29);
    const float highBand = bandAverage(30, kBandCount - 1);
    program->setUniformValue("uLow", lowBand);
    program->setUniformValue("uMid", midBand);
    program->setUniformValue("uHigh", highBand);

    // 起音量：先用"当前电平 - 包络基线"取突增，再归一化。
    // 全部信号都只用平均电平的话，画面只能跟着电平慢慢亮暗，
    // 打击乐真正的 attack 会被均值抹平，怎么调参数都出不来"爆发"。
    {
        auto attackOf = [](float level, float env) {
            return qBound(0.0f, (level - env) / qMax(0.02f, 1.0f - env), 1.0f);
        };
        auto followOf = [](float env, float level) {
            return env + (level - env) * (level > env ? 0.55f : 0.06f);
        };
        m_lowAtk = attackOf(lowBand, m_envLow);
        m_midAtk = attackOf(midBand, m_envMid);
        m_highAtk = attackOf(highBand, m_envHigh);
        m_envLow = followOf(m_envLow, lowBand);
        m_envMid = followOf(m_envMid, midBand);
        m_envHigh = followOf(m_envHigh, highBand);
        // 0.3 秒衰减：33ms 一帧，0.88^9 ≈ 0.32
        m_flare = qMin(2.4f, m_flare * 0.88f + m_highAtk * 1.5f);
    }
    program->setUniformValue("uLowAtk", m_lowAtk);
    program->setUniformValue("uMidAtk", m_midAtk);
    program->setUniformValue("uHighAtk", m_highAtk);
    program->setUniformValue("uFlare", m_flare);

    // TDE 相位：用着色器时钟的帧增量除以周期来累积，不用 t/period 直接除。
    // 直接除的后果是低频一变、period 一变，相位立刻整段跳走，播放到几分钟后
    // 一点点低频波动就能让物质流瞬移半条弧；累积则与周期变化无关，永远连续。
    {
        const qreal now = m_phase;
        qreal delta = now - m_tdeClock;
        if (delta < 0.0 || delta > 1.0)   // 时钟每帧只走 0.055，异常值（重置）直接丢弃
            delta = 0.0;
        m_tdeClock = now;
        m_lowSmooth += (lowBand - m_lowSmooth) * 0.06f;   // ≈ 0.5s 时间常数的低通
        const float period = 14.0f - 4.0f * qBound(0.0f, m_lowSmooth, 1.0f);
        m_tdePhase += float(delta) / period;
        while (m_tdePhase >= 1.0f)
            m_tdePhase -= 1.0f;

        // 背脊跑光相位：与 TDE 同理逐帧累积，但周期由高频密度决定——
        // 高频越密，光沿背脊跑得越快。这里只用 delta/period，不读时间绝对值，
        // 所以曲子里高频起伏再大，灯串也不会整段瞬移。
        const float flowPeriod = 2.60f - 1.55f * qBound(0.0f, highBand, 1.0f);
        m_flowPhase += float(delta) / flowPeriod;
        while (m_flowPhase >= 1.0f)
            m_flowPhase -= 1.0f;
    }
    program->setUniformValue("uTdePhase", m_tdePhase);
    program->setUniformValue("uFlowPhase", m_flowPhase);

    program->setUniformValue("uOrbCenter",
                             QVector2D(float(W * 0.70), float(H * 0.43)));
    program->setUniformValue("uOrbRadius", float(qMin(W, H) * 0.137));
    // 核心选择：0 = 机械虹膜，1 = 光茧，2 = 黑洞（真引力透镜），3 = 远鲸舞台。
    // 不设置的话 uniform 保持 0，永远只会画虹膜，后两个分支进不去。
    // 本轮按确认的效果图切到 3：右侧远景鲸为主、左侧留白、底缘薄网点缀。
    program->setUniformValue("uCore", 3.0f);

    program->setUniformValue("uOrbDeep", toVec3(pal.orbDeep));
    program->setUniformValue("uOrbCore", toVec3(pal.orbCore));
    program->setUniformValue("uOrbWarm", toVec3(pal.orbWarm));
    program->setUniformValue("uOrbCool", toVec3(pal.orbCool));
    program->setUniformValue("uOrbRim", toVec3(pal.orbRim));
    program->setUniformValue("uRibbonA", toVec3(pal.ribbonA));
    program->setUniformValue("uRibbonB", toVec3(pal.ribbonB));
    program->setUniformValue("uRibbonC", toVec3(pal.ribbonC));
    program->setUniformValue("uRibbonEdge", toVec3(pal.ribbonEdge));
    program->setUniformValue("uWave", toVec3(pal.wave));
    program->setUniformValue("uHorizon", toVec3(pal.horizon));

    if (m_coverTexture != nullptr) {
        m_coverTexture->bind(0);
        program->setUniformValue("uCover", 0);
        program->setUniformValue("uHasCover", 1.0f);
    } else {
        program->setUniformValue("uHasCover", 0.0f);
    }

    // 鲸体贴图用 1 号单元，避开封面的 0 号：两者在 whistle 分支里互不相干，
    // 但共用同一套 sampler 上限，分开绑更不容易被后绑的纹理顶掉。
    uploadWhaleTexture();
    if (m_whaleTexture != nullptr) {
        m_whaleTexture->bind(1);
        program->setUniformValue("uWhaleTex", 1);
    }

    m_stageQuad->bind();
    program->enableAttributeArray(m_quadPosLoc);
    program->setAttributeBuffer(m_quadPosLoc, GL_FLOAT, 0, 2, 0);
    functions->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    program->disableAttributeArray(m_quadPosLoc);
    m_stageQuad->release();

    if (m_coverTexture != nullptr)
        m_coverTexture->release(0);
    if (m_whaleTexture != nullptr)
        m_whaleTexture->release(1);
    program->release();
}

/// @brief 把当前封面裁成 512×512 方图并上传为 GL 纹理。
/// @note 只在换曲/复位时标脏；每帧检查标记，避免 30fps 重复上传。
void MusicVisualWidget::uploadCoverTexture()
{
    if (!m_coverTextureDirty)
        return;
    m_coverTextureDirty = false;

    if (m_coverTexture != nullptr) {
        m_coverTexture->destroy();
        delete m_coverTexture;
        m_coverTexture = nullptr;
    }
    if (m_cover.isNull())
        return;

    QImage square = m_cover.toImage()
                        .scaled(512, 512, Qt::KeepAspectRatioByExpanding,
                                Qt::SmoothTransformation);
    if (square.width() > 512 || square.height() > 512) {
        square = square.copy((square.width() - 512) / 2,
                             (square.height() - 512) / 2, 512, 512);
    }
    m_coverTexture = new QOpenGLTexture(square, QOpenGLTexture::GenerateMipMaps);
    m_coverTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
    m_coverTexture->setMinificationFilter(QOpenGLTexture::LinearMipMapLinear);
    m_coverTexture->setMagnificationFilter(QOpenGLTexture::Linear);
}

/// @brief 上传远鲸舞台的鲸体贴图（纯黑底侧视图，叠加式采样）。
/// @note 贴图打成 Qt 资源随程序走，只在首次渲染时建一次纹理；
///       采样按局部坐标直接映射，所以换曲、改窗口尺寸都不需要重传。
void MusicVisualWidget::uploadWhaleTexture()
{
    if (m_whaleTexture != nullptr)
        return;

    QImage image(QStringLiteral(":/stage/whale_side.png"));
    if (image.isNull()) {
        MVP_LOG_WARNING(lcMusicVisual)
            << "鲸体贴图缺失：:/stage/whale_side.png，动感视图将只剩雾与网";
        return;
    }
    image = image.convertToFormat(QImage::Format_RGBA8888);

    m_whaleTexture = new QOpenGLTexture(QOpenGLTexture::Target2D);
    m_whaleTexture->setSize(image.width(), image.height());
    m_whaleTexture->setFormat(QOpenGLTexture::RGBA8_UNorm);
    m_whaleTexture->allocateStorage();
    m_whaleTexture->setData(QOpenGLTexture::RGBA, QOpenGLTexture::UInt8,
                            image.constBits());
    m_whaleTexture->setWrapMode(QOpenGLTexture::ClampToEdge);
    m_whaleTexture->setMinificationFilter(QOpenGLTexture::LinearMipMapLinear);
    m_whaleTexture->setMagnificationFilter(QOpenGLTexture::Linear);
    m_whaleTexture->generateMipMaps();
}

/// @brief 释放 GL 资源；上下文销毁信号和析构都会调用，必须可重入。
void MusicVisualWidget::cleanupGL()
{
    m_glReady = false;
    if (m_stageProgram == nullptr && m_stageQuad == nullptr
        && m_coverTexture == nullptr && m_whaleTexture == nullptr)
        return;

    QOpenGLContext *glContext = context();
    const bool valid = glContext != nullptr && glContext->isValid();
    if (!valid) {
        // 上下文已不可用，GL 资源随之失效；此时再 delete 会触发无效 GL 调用。
        m_stageProgram = nullptr;
        m_stageQuad = nullptr;
        m_coverTexture = nullptr;
        m_whaleTexture = nullptr;
        return;
    }

    makeCurrent();
    delete m_coverTexture;
    m_coverTexture = nullptr;
    delete m_whaleTexture;
    m_whaleTexture = nullptr;
    delete m_stageQuad;
    m_stageQuad = nullptr;
    delete m_stageProgram;
    m_stageProgram = nullptr;
    doneCurrent();
}

/// @brief 尺寸变化后丢弃按旧半径缓存的封面，下一帧重新缩放。
void MusicVisualWidget::resizeEvent(QResizeEvent *event)
{
    // 必须转交 QOpenGLWidget：它会重建 FBO 并触发 resizeGL，
    // 直接调 QWidget 版本会让 GL 视口停留在旧尺寸。
    QOpenGLWidget::resizeEvent(event);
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

/// @brief 按频段下标从调色板取色。
/// @param bandIndex 0..kBandCount-1。
QColor MusicVisualWidget::spectrumColor(int bandIndex) const
{
    const qreal progress =
        bandIndex <= 0 ? 0.0 : qBound(0.0, qreal(bandIndex) / (kBandCount - 1), 1.0);
    return spectrumPaletteColor(progress);
}

/// @brief 频谱柱专用配色：跟封面/主题强调色走三锚点渐变。
/// @note 低频偏暖粉、中频偏靛紫、高频偏冷青；比五段彩虹更克制，
///       同时保留蓝色/粉色主题下与唱片光晕一致的色调。
QColor MusicVisualWidget::spectrumBarColor(int bandIndex) const
{
    const qreal progress =
        bandIndex <= 0 ? 0.0 : qBound(0.0, qreal(bandIndex) / (kBandCount - 1), 1.0);
    const QColor low = mixColors(m_accent, QColor(255, 116, 184), 0.42);
    const QColor mid = mixColors(m_accent, QColor(126, 112, 255), 0.50);
    const QColor high = mixColors(m_accent, QColor(57, 232, 208), 0.62);
    if (progress < 0.5)
        return mixColors(low, mid, progress * 2.0);
    return mixColors(mid, high, (progress - 0.5) * 2.0);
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

/// @brief 绘制极光背景与底部渐层。
/// @note 有真实频谱时，暖/冷光晕取低频/高频颜色，让背景随音乐变化。
///       深色主题是深底浅光，明亮主题改用浅底淡光并压住饱和度。
void MusicVisualWidget::drawBackground(QPainter &painter, const QRectF &rect)
{
    const SilkPalette pal = silkPaletteFor(m_themeId, m_lightTheme);
    QColor base;
    if (!m_lightTheme)
        base = QColor(7, 9, 22);
    else if (m_themeId == QLatin1String("blue"))
        base = QColor(230, 246, 255);
    else if (m_themeId == QLatin1String("pink"))
        base = QColor(255, 246, 250);
    else
        base = QColor(250, 249, 255);
    painter.fillRect(rect, base);

    // 两团缓慢漂移的光晕，形成“极光在流动”的观感；真实频谱可用时，
    // 低频暖色和高频冷色会跟随音乐变化，避免整块背景只有一种蓝紫。
    const bool live = m_audioSpectrum.size() == kBandCount && m_audioSpectrumAge <= 300;
    const QColor warmColor = live ? spectrumColor(4).lighter(112) : pal.orbWarm;
    const QColor coolColor = live ? spectrumColor(38).lighter(112) : pal.orbCool;
    const qreal driftX = qSin(m_phase * 0.62) * rect.width() * 0.10;
    const qreal driftY = qCos(m_phase * 0.47) * rect.height() * 0.08;
    // 光晕原来给到 128/112 的 alpha、0.62/0.66 的半径，整块背景被染成一层发白的
    // 粉青雾，舞台上的玻璃和绸带跟着一起发灰。压到 76/70 并把半径收到 0.54/0.56，
    // 背景才是"深底上两团彩色光"，对比度回来了，玻璃的彩边才看得见。
    const int warmAlpha = m_lightTheme ? 60 : 76;
    const int coolAlpha = m_lightTheme ? 54 : 70;

    QRadialGradient warm(rect.center() + QPointF(-rect.width() * 0.22 + driftX,
                                                 -rect.height() * 0.16 + driftY),
                         qMax(rect.width(), rect.height()) * 0.54);
    warm.setColorAt(0.0, withAlpha(warmColor, warmAlpha));
    warm.setColorAt(0.45, withAlpha(warmColor.darker(m_lightTheme ? 115 : 150),
                                    m_lightTheme ? 26 : 58));
    warm.setColorAt(1.0, QColor(0, 0, 0, 0));
    painter.fillRect(rect, warm);

    QRadialGradient cool(rect.center() + QPointF(rect.width() * 0.24 + driftY,
                                                 rect.height() * 0.10 + driftX),
                         qMax(rect.width(), rect.height()) * 0.56);
    cool.setColorAt(0.0, withAlpha(coolColor, coolAlpha));
    cool.setColorAt(0.48, withAlpha(coolColor.darker(m_lightTheme ? 115 : 160),
                                    m_lightTheme ? 24 : 54));
    cool.setColorAt(1.0, QColor(0, 0, 0, 0));
    painter.fillRect(rect, cool);

    // 极光帘：几条竖着挂下来的光幕，上下边缘各走一条正弦曲线，中间用垂直
    // 渐变填充。原来只有两团圆形光晕，背景看着是"平的"，加光幕之后才有往上
    // 延伸的纵深，也才能托住中间那几条横向绸带。
    const int curtainCount = m_lightTheme ? 2 : 3;
    painter.save();
    painter.setPen(Qt::NoPen);
    for (int i = 0; i < curtainCount; ++i) {
        const qreal ti = curtainCount <= 1 ? 0.0 : qreal(i) / qreal(curtainCount - 1);
        const QColor curtainColor = mixColors(pal.orbCool, pal.orbWarm, 0.28 + 0.55 * ti);
        const qreal xCenter = rect.left() + rect.width() * (0.14 + 0.34 * i)
                            + driftX * (i % 2 == 0 ? 1.0 : -1.0);
        const qreal halfWidth = rect.width() * (0.19 + 0.04 * i);
        const qreal phase = m_phase * 0.16 + i * 1.7;

        const int steps = 40;
        QPainterPath path;
        for (int s = 0; s <= steps; ++s) {
            const qreal xn = qreal(s) / qreal(steps);
            const qreal x = xCenter - halfWidth + halfWidth * 2.0 * xn;
            const qreal topY = rect.top()
                             + rect.height() * (0.02 + 0.05 * qSin(xn * 6.0 + phase));
            if (s == 0)
                path.moveTo(x, topY);
            else
                path.lineTo(x, topY);
        }
        for (int s = steps; s >= 0; --s) {
            const qreal xn = qreal(s) / qreal(steps);
            const qreal x = xCenter - halfWidth + halfWidth * 2.0 * xn;
            const qreal botY = rect.top()
                             + rect.height() * (0.44 + 0.11 * qSin(xn * 4.2 - phase * 1.3));
            path.lineTo(x, botY);
        }
        QLinearGradient curtain(QPointF(0, rect.top()),
                                QPointF(0, rect.top() + rect.height() * 0.62));
        const int peak = m_lightTheme ? 10 : 15;
        curtain.setColorAt(0.0, withAlpha(curtainColor, 0));
        curtain.setColorAt(0.22, withAlpha(curtainColor, peak));
        curtain.setColorAt(0.62, withAlpha(curtainColor.darker(118), int(peak * 0.45)));
        curtain.setColorAt(1.0, withAlpha(curtainColor, 0));
        painter.setBrush(curtain);
        painter.drawPath(path);
    }
    painter.restore();

    // 星尘只在暗背景上出现：浅底上白点看不见，画了也是白算。
    if (!m_lightTheme) {
        painter.save();
        painter.setPen(Qt::NoPen);
        for (int i = 0; i < 90; ++i) {
            // 固定种子的伪随机：位置不抖，只有亮度在呼吸，才不会像噪点。
            const quint32 h = quint32(i) * 2654435761u;
            const qreal rx = qreal((h >> 8) % 1000u) / 1000.0;
            const qreal ry = qreal((h >> 18) % 1000u) / 1000.0;
            const qreal x = rect.left() + rect.width() * rx;
            const qreal y = rect.top() + rect.height() * (0.62 * ry);
            const qreal twinkle = 0.35 + 0.65 * (0.5 + 0.5 * qSin(m_phase * 1.4 + i * 0.7));
            painter.setBrush(withAlpha(pal.orbRim, int(36 + 104 * twinkle)));
            const qreal radius = 0.55 + 0.95 * (0.5 + 0.5 * qSin(i * 2.1));
            painter.drawEllipse(QPointF(x, y), radius, radius);
        }
        painter.restore();
    }

    // 暗角：把四角压暗，画面中心才立得住焦点。深色主题才需要，
    // 明亮主题压暗角会脏。
    if (!m_lightTheme) {
        QRadialGradient vig(rect.center(), qMax(rect.width(), rect.height()) * 0.78);
        vig.setColorAt(0.0, QColor(0, 0, 0, 0));
        vig.setColorAt(0.58, QColor(0, 0, 0, 0));
        vig.setColorAt(1.0, QColor(0, 0, 0, 128));
        painter.fillRect(rect, vig);
    }

    // 地平线：一条很淡的横向亮带，正对 GPU 舞台的湖面倒影位置（0.715 屏高）。
    // 两边都不用画线，否则会和倒影抢注意力。
    {
        const qreal horizonY = rect.top() + rect.height() * 0.690;
        const qreal bandHeight = rect.height() * 0.10;
        QLinearGradient hg(QPointF(0, horizonY - bandHeight * 0.5),
                           QPointF(0, horizonY + bandHeight * 0.5));
        hg.setColorAt(0.0, withAlpha(pal.horizon, 0));
        hg.setColorAt(0.5, withAlpha(pal.horizon, m_lightTheme ? 34 : 60));
        hg.setColorAt(1.0, withAlpha(pal.horizon, 0));
        painter.fillRect(QRectF(rect.left(), horizonY - bandHeight * 0.5,
                                rect.width(), bandHeight), hg);
    }

    // 底部渐层给频谱和曲目信息留出稳定可读区：深色主题压暗，明亮主题
    // 只压一层主题色淡雾，避免又变回一块深色底。
    QLinearGradient floor(rect.topLeft(), rect.bottomLeft());
    if (m_lightTheme) {
        floor.setColorAt(0.0, withAlpha(base, 0));
        floor.setColorAt(0.62, withAlpha(pal.orbDeep, 18));
        floor.setColorAt(1.0, withAlpha(pal.orbDeep, 118));
    } else {
        floor.setColorAt(0.0, QColor(4, 6, 16, 0));
        floor.setColorAt(0.62, withAlpha(pal.orbDeep, 70));
        floor.setColorAt(1.0, withAlpha(pal.orbDeep, 210));
    }
    painter.fillRect(rect, floor);

    const QColor border = m_lightTheme ? pal.orbCore : pal.orbRim;
    painter.setPen(QPen(withAlpha(border, m_lightTheme ? 72 : 34), 1));
    painter.drawRoundedRect(rect.adjusted(1, 1, -1, -1), 14, 14);
}

/// @brief 推进频谱平滑状态，供底部柱状频谱和丝绸声场共用。
/// @note 真实频谱按 dBFS 映射后再 gamma；没有真实数据时回退多正弦拟真。
///       上升靠拢 55%、下降只靠拢 10%，峰值帽每帧回落 0.010。
void MusicVisualWidget::updateSpectrumLevels()
{
    const int count = kBandCount;
    const bool live = m_audioSpectrum.size() == count && m_audioSpectrumAge <= 300;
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
            target = qPow(target, 0.72);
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
            const qreal coeff = target > shown ? 0.55 : 0.10;
            shown += (target - shown) * coeff;
        }
        m_spectrumDisplay[i] = shown;

        // 峰值帽只向上跟柱，向下每帧回落 0.010；暂停时定时器停止，帽也冻结。
        qreal peak = reset ? shown : m_spectrumPeaks.at(i);
        if (shown >= peak)
            peak = shown;
        else
            peak = qMax(shown, peak - 0.010);
        m_spectrumPeaks[i] = peak;
        energy += shown;
    }
    m_spectrumEnergy = energy / count;
}

/// @brief 绘制 46 根频谱柱；有真实能量时按 dBFS 映射，否则用多正弦叠加的拟真动画。
/// @note 柱底统一落在一条随总能量呼吸的基线上，柱顶只保留圆角；
///       基线下方加 28% 高度的淡倒影，边柱降低高度和透明度，低频略高、
///       高频略收，峰值帽单独延迟回落。窄窗口仍会压缩 gap 并保证柱宽至少 1px。
void MusicVisualWidget::drawSpectrum(QPainter &painter, const QRectF &rect)
{
    const int count = kBandCount;
    const bool live = m_audioSpectrum.size() == count && m_audioSpectrumAge <= 300;
    const qreal totalWidth = rect.width() * 0.86;
    if (totalWidth <= 0 || rect.height() <= 0)
        return;
    // 极窄窗口下固定 gap 会吃掉全部宽度，barWidth 变负导致圆角/光晕反向绘制。
    qreal gap = qMax(2.0, rect.width() / 620.0);
    if (gap * (count - 1) > totalWidth * 0.6)
        gap = totalWidth * 0.4 / qMax(1, count - 1);
    const qreal barWidth = qMax(1.0, (totalWidth - gap * (count - 1)) / count);
    const qreal baseY = rect.height() * 0.88;
    // 稍压低最大高度，为基线倒影留出空间；暂停时仍只保留很矮的静态柱。
    const qreal maxHeight = rect.height() * ((m_playing || live) ? 0.185 : 0.065);
    const qreal left = rect.left() + (rect.width() - totalWidth) / 2.0;

    updateSpectrumLevels();

    qreal heights[kBandCount] = {};
    qreal capLevels[kBandCount] = {};
    for (int i = 0; i < count; ++i) {
        // 低频略高、高频略收，再叠一个轻中央拱形；最左/最右 4 根逐级收高。
        const qreal frac = count > 1 ? qreal(i) / (count - 1) : 0.0;
        const qreal tilt = 1.06 - 0.09 * frac + 0.035 * qSin(M_PI * frac);
        const int edgeIndex = qMin(i, count - 1 - i);
        const qreal edge = edgeIndex < 4 ? 0.78 + 0.055 * edgeIndex : 1.0;
        const qreal envelope = tilt * edge;

        heights[i] = maxHeight * m_spectrumDisplay.at(i) * envelope;
        capLevels[i] = maxHeight * m_spectrumPeaks.at(i) * envelope;
    }

    const qreal energy = m_spectrumEnergy;

    painter.setPen(Qt::NoPen);

    // 统一基线：中间亮、两端透明，亮度跟随平均能量；外层再铺一层很淡的光。
    const QColor horizon = mixColors(m_accent, QColor(224, 244, 255), 0.55);
    const int horizonAlpha = qRound(58 + energy * 58);
    QLinearGradient glow(left, baseY, left + totalWidth, baseY);
    glow.setColorAt(0.0, withAlpha(horizon, 0));
    glow.setColorAt(0.18, withAlpha(horizon, qRound(horizonAlpha * 0.45)));
    glow.setColorAt(0.5, withAlpha(horizon, horizonAlpha));
    glow.setColorAt(0.82, withAlpha(horizon, qRound(horizonAlpha * 0.45)));
    glow.setColorAt(1.0, withAlpha(horizon, 0));
    QColor glowBrush = horizon;
    glowBrush.setAlpha(qRound(12 + energy * 24));
    painter.setBrush(glowBrush);
    painter.drawRect(QRectF(left, baseY - 2.0, totalWidth, 4.0));
    painter.setBrush(glow);
    painter.drawRect(QRectF(left, baseY - 0.65, totalWidth, 1.3));

    for (int i = 0; i < count; ++i) {
        const qreal h = heights[i];
        if (h <= 0.5)
            continue;

        const int edgeIndex = qMin(i, count - 1 - i);
        const qreal edgeFade = edgeIndex < 4 ? 0.74 + 0.065 * edgeIndex : 1.0;
        const qreal barLeft = left + i * (barWidth + gap);
        const qreal level = m_spectrumDisplay.at(i);
        const QColor color = spectrumBarColor(i).lighter(100 + qRound(level * 16));

        // 倒影：从基线向下镜像约 28% 高度，越往下越透明，避免盖住控制条。
        const qreal reflectHeight = h * 0.28;
        if (reflectHeight > 1.0) {
            const QRectF reflect(barLeft, baseY + 1.0, barWidth, reflectHeight);
            QLinearGradient reflectGrad(reflect.topLeft(), reflect.bottomLeft());
            QColor reflectColor = color;
            reflectColor.setAlpha(qRound((live ? 50 : 32) * edgeFade));
            reflectGrad.setColorAt(0.0, reflectColor);
            reflectGrad.setColorAt(0.55, withAlpha(color, qRound(reflectColor.alpha() * 0.36)));
            reflectGrad.setColorAt(1.0, withAlpha(color, 0));

            const qreal reflectRadius = qMin(barWidth / 2.0, reflectHeight / 2.0);
            QPainterPath reflectPath;
            reflectPath.moveTo(reflect.left(), reflect.top());
            reflectPath.lineTo(reflect.right(), reflect.top());
            reflectPath.lineTo(reflect.right(), reflect.bottom() - reflectRadius);
            reflectPath.quadTo(reflect.right(), reflect.bottom(),
                               reflect.right() - reflectRadius, reflect.bottom());
            reflectPath.lineTo(reflect.left() + reflectRadius, reflect.bottom());
            reflectPath.quadTo(reflect.left(), reflect.bottom(),
                               reflect.left(), reflect.bottom() - reflectRadius);
            reflectPath.closeSubpath();
            painter.setBrush(reflectGrad);
            painter.drawPath(reflectPath);
        }

        const QRectF bar(barLeft, baseY - h, barWidth, h);

        // 光晕比原来更窄更淡，只负责把柱顶从背景里托出来。
        QColor halo = color;
        halo.setAlpha(qRound((live ? 24 + level * 28 : 18) * edgeFade));
        const qreal haloPad = qMax(0.8, barWidth * 0.24);
        painter.setBrush(halo);
        painter.drawRoundedRect(bar.adjusted(-haloPad, -1.8, haloPad, 0.8),
                                (barWidth + haloPad * 2) / 2.0,
                                (barWidth + haloPad * 2) / 2.0);

        // 柱体：顶部圆角、底部平直落在基线上，不再像悬浮的水滴。
        QLinearGradient barGrad(bar.topLeft(), bar.bottomLeft());
        QColor topColor = color.lighter(126);
        topColor.setAlpha(qRound((live ? 226 : 196) * edgeFade));
        QColor midColor = color;
        midColor.setAlpha(qRound((live ? 204 : 176) * edgeFade));
        QColor bottomColor = color.darker(148);
        bottomColor.setAlpha(qRound((live ? 166 : 132) * edgeFade));
        barGrad.setColorAt(0.0, topColor);
        barGrad.setColorAt(0.55, midColor);
        barGrad.setColorAt(1.0, bottomColor);

        const qreal barRadius = qMin(barWidth / 2.0, h / 2.0);
        QPainterPath barPath;
        barPath.moveTo(bar.left(), bar.bottom());
        barPath.lineTo(bar.left(), bar.top() + barRadius);
        barPath.quadTo(bar.left(), bar.top(), bar.left() + barRadius, bar.top());
        barPath.lineTo(bar.right() - barRadius, bar.top());
        barPath.quadTo(bar.right(), bar.top(), bar.right(), bar.top() + barRadius);
        barPath.lineTo(bar.right(), bar.bottom());
        barPath.closeSubpath();
        painter.setBrush(barGrad);
        painter.drawPath(barPath);

        // 峰值帽：离开柱体单独悬浮，只做很小的短线，下降比柱体慢。
        if (capLevels[i] > h + maxHeight * 0.025) {
            const qreal peakY = baseY - capLevels[i];
            QColor capColor = color.lighter(168);
            capColor.setAlpha(qRound((live ? 178 : 128) * edgeFade));
            const QRectF capRect(barLeft + barWidth * 0.12, peakY - 1.4,
                                 barWidth * 0.76, 1.7);
            QColor capGlow = capColor;
            capGlow.setAlpha(42);
            painter.setBrush(capGlow);
            painter.drawRoundedRect(capRect.adjusted(-1.0, -1.8, 1.0, 1.8),
                                    1.4, 1.4);
            painter.setBrush(capColor);
            painter.drawRoundedRect(capRect, 0.85, 0.85);
        }
    }
}

/// @brief 动感视图的丝绸舞台是否可用。
/// @note 需要足够的横向空间放声球和丝带；窄窗继续用原唱片+底部频谱，
///       否则歌词、声球和丝绸会互相挤压，反而比旧版更难读。
bool MusicVisualWidget::useSilkStage(const QRectF &rect) const
{
    return rect.width() >= 860.0 && rect.height() >= 440.0
        && rect.width() >= rect.height() * 1.25;
}

/// @brief 绘制声球、三条宽丝绸和底部低频丝绸声波。
/// @note 丝带先画在声球后方，声球覆盖中间，再补一条前方丝带制造穿插；
///       底部低频声波最后画，避免被声球光晕吃掉。
void MusicVisualWidget::drawSilkStage(QPainter &painter, const QRectF &rect)
{
    updateSpectrumLevels();
    const qreal radius = qMin(rect.width(), rect.height()) * 0.205;
    const QPointF center(rect.left() + rect.width() * 0.74,
                         rect.top() + rect.height() * 0.43);
    if (radius <= 0.0)
        return;

    drawSilkRibbons(painter, rect, center, radius, false);
    drawOrb(painter, rect, center, radius);
    drawSilkRibbons(painter, rect, center, radius, true);
    drawSilkWave(painter, rect, center, radius);
}

/// @brief 绘制玻璃/等离子声球。
/// @note QPainter 没有 Shader，折射和色散只能靠多层径向渐变、高光圈和
///       半透明光斑伪造；封面放在球芯，避免音乐视图丢掉专辑识别度。
void MusicVisualWidget::drawOrb(QPainter &painter, const QRectF &rect,
                                const QPointF &center, qreal radius)
{
    Q_UNUSED(rect)
    const SilkPalette pal = silkPaletteFor(m_themeId, m_lightTheme);
    const qreal pulse = 1.0 + (m_playing ? 0.018 : 0.006) * qSin(m_phase * 2.2)
                        + m_spectrumEnergy * 0.012;
    const qreal R = radius * pulse;

    // 外层冷/暖双色光晕，给球体一个“悬浮在空气中”的柔光底。
    QRadialGradient aura(center, R * 1.72);
    aura.setColorAt(0.0, withAlpha(pal.orbWarm, m_lightTheme ? 34 : 72));
    aura.setColorAt(0.36, withAlpha(pal.orbCool, m_lightTheme ? 20 : 38));
    aura.setColorAt(1.0, QColor(0, 0, 0, 0));
    painter.setPen(Qt::NoPen);
    painter.setBrush(aura);
    painter.drawEllipse(center, R * 1.72, R * 1.72);

    // 球体基底：左上亮、右下深，模拟玻璃球体被环境光扫过。
    QRadialGradient sphere(center - QPointF(R * 0.34, R * 0.40), R * 1.58);
    sphere.setColorAt(0.0, withAlpha(pal.orbCore.lighter(145), m_lightTheme ? 226 : 242));
    sphere.setColorAt(0.48, withAlpha(pal.orbCore, m_lightTheme ? 218 : 228));
    sphere.setColorAt(0.80, withAlpha(pal.orbDeep, 242));
    sphere.setColorAt(1.0, withAlpha(pal.orbDeep.darker(135), 250));
    painter.setBrush(sphere);
    painter.drawEllipse(center, R, R);

    painter.save();
    QPainterPath clip;
    clip.addEllipse(center, R, R);
    painter.setClipPath(clip);

    // 内部等离子：三团缓慢漂移的暖/冷光斑，透明度低，避免变成实心球。
    for (int i = 0; i < 3; ++i) {
        const qreal angle = m_phase * 0.55 + i * 2.15;
        const QPointF blobCenter = center
            + QPointF(qCos(angle) * R * 0.34,
                      qSin(angle * 1.17) * R * 0.26);
        QRadialGradient blob(blobCenter, R * (0.52 + i * 0.08));
        blob.setColorAt(0.0, withAlpha(i == 1 ? pal.orbWarm : pal.orbCool,
                                     m_lightTheme ? 42 : 62));
        blob.setColorAt(0.55, withAlpha(i == 1 ? pal.orbWarm : pal.orbCool,
                                       m_lightTheme ? 12 : 20));
        blob.setColorAt(1.0, QColor(0, 0, 0, 0));
        painter.setBrush(blob);
        painter.drawEllipse(blobCenter, R * 0.72, R * 0.72);
    }

    // 斜向的等离子流，给球体内部一点方向感，而不是三团静止云。
    QLinearGradient plasma(center - QPointF(R, R), center + QPointF(R, R));
    plasma.setColorAt(0.0, withAlpha(pal.orbWarm, m_lightTheme ? 24 : 40));
    plasma.setColorAt(0.46, QColor(0, 0, 0, 0));
    plasma.setColorAt(1.0, withAlpha(pal.orbCool, m_lightTheme ? 30 : 52));
    painter.fillRect(QRectF(center.x() - R, center.y() - R, R * 2.0, R * 2.0), plasma);

    // 有封面时把封面缩成球芯，保留专辑识别；没有封面则让等离子占满球体。
    if (!m_cover.isNull()) {
        const qreal coverRadius = R * 0.58;
        const int pixelRadius = qMax(1, qRound(coverRadius));
        if (m_coverScaled.isNull() || m_coverScaledRadius != pixelRadius) {
            m_coverScaled = m_cover.scaled(pixelRadius * 2, pixelRadius * 2,
                                           Qt::KeepAspectRatioByExpanding,
                                           Qt::SmoothTransformation);
            m_coverScaledRadius = pixelRadius;
        }
        painter.setOpacity(0.88);
        painter.drawPixmap(QRectF(center.x() - coverRadius, center.y() - coverRadius,
                                  coverRadius * 2, coverRadius * 2),
                           m_coverScaled,
                           QRectF((m_coverScaled.width() - coverRadius * 2) / 2.0,
                                  (m_coverScaled.height() - coverRadius * 2) / 2.0,
                                  coverRadius * 2, coverRadius * 2));
        painter.setOpacity(1.0);

        // 封面外再压一层玻璃壳：中心留透明，边缘染主题深色，压住封面边界。
        QRadialGradient shell(center - QPointF(R * 0.26, R * 0.34), R * 1.35);
        shell.setColorAt(0.0, QColor(255, 255, 255, m_lightTheme ? 28 : 42));
        shell.setColorAt(0.46, QColor(255, 255, 255, 0));
        shell.setColorAt(0.78, withAlpha(pal.orbCore, m_lightTheme ? 48 : 62));
        shell.setColorAt(1.0, withAlpha(pal.orbDeep, 210));
        painter.fillRect(QRectF(center.x() - R, center.y() - R, R * 2.0, R * 2.0), shell);
    }

    // 内阴影：边缘向内收，避免球体像一张平面渐变圆。
    QRadialGradient innerShadow(center, R);
    innerShadow.setColorAt(0.0, QColor(0, 0, 0, 0));
    innerShadow.setColorAt(0.70, QColor(0, 0, 0, 0));
    innerShadow.setColorAt(0.90, withAlpha(pal.orbDeep, m_lightTheme ? 60 : 82));
    innerShadow.setColorAt(1.0, withAlpha(pal.orbDeep.darker(130), 220));
    painter.fillRect(QRectF(center.x() - R, center.y() - R, R * 2.0, R * 2.0), innerShadow);

    painter.restore();

    // 球体边缘：外圈暗描边 + 内侧亮边，形成玻璃厚度。
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(withAlpha(pal.orbDeep.darker(130), 180), 3.0));
    painter.drawEllipse(center, R + 1.0, R + 1.0);
    painter.setPen(QPen(withAlpha(pal.orbRim, m_lightTheme ? 135 : 170), 1.6));
    painter.drawEllipse(center, R, R);

    // 左上主高光和右下副高光：位置固定，比例随球体半径缩放。
    painter.save();
    painter.translate(center + QPointF(-R * 0.30, -R * 0.35));
    painter.rotate(-32.0);
    QRadialGradient specular(QPointF(0, 0), R * 0.42);
    specular.setColorAt(0.0, QColor(255, 255, 255, m_lightTheme ? 120 : 155));
    specular.setColorAt(0.45, QColor(255, 255, 255, m_lightTheme ? 40 : 62));
    specular.setColorAt(1.0, QColor(255, 255, 255, 0));
    painter.setBrush(specular);
    painter.setPen(Qt::NoPen);
    painter.drawEllipse(QPointF(0, 0), R * 0.28, R * 0.12);
    painter.restore();

    QRadialGradient lowerGlow(center + QPointF(R * 0.26, R * 0.36), R * 0.40);
    lowerGlow.setColorAt(0.0, withAlpha(pal.orbWarm, m_lightTheme ? 44 : 74));
    lowerGlow.setColorAt(0.55, withAlpha(pal.orbWarm, 12));
    lowerGlow.setColorAt(1.0, QColor(0, 0, 0, 0));
    painter.setBrush(lowerGlow);
    painter.setPen(Qt::NoPen);
    painter.drawEllipse(center + QPointF(R * 0.26, R * 0.36), R * 0.18, R * 0.18);

    // 两段细弧：左上一段冷白，右下一点暖色，模拟玻璃边缘的折射高光。
    const QRectF arcRect(center.x() - R * 0.88, center.y() - R * 0.88,
                         R * 1.76, R * 1.76);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(withAlpha(pal.orbRim, m_lightTheme ? 90 : 120), 2.2));
    painter.drawArc(arcRect, 205 * 16, 95 * 16);
    painter.setPen(QPen(withAlpha(pal.orbWarm, m_lightTheme ? 40 : 60), 1.6));
    painter.drawArc(arcRect, 118 * 16, 44 * 16);
}

/// @brief 绘制围绕声球的宽丝绸声波。
/// @param foreground true 时只画球体前方的一段，制造穿插遮挡。
/// @note 丝带宽度按频段变化，低频最宽、高频最细；每条丝带分暗侧、
///       主体渐变、边缘高光三层。QPainter 不支持沿路径渐变，这里用
///       分段法线偏移的多边形近似，成本可控，30fps 不需要 Shader。
void MusicVisualWidget::drawSilkRibbons(QPainter &painter, const QRectF &rect,
                                        const QPointF &center, qreal radius,
                                        bool foreground)
{
    Q_UNUSED(rect)
    const SilkPalette pal = silkPaletteFor(m_themeId, m_lightTheme);
    struct RibbonSpec {
        qreal tilt;
        qreal rx;
        qreal ry;
        qreal phase;
        qreal width;
        QColor color;
    };

    const RibbonSpec specs[] = {
        {qDegreesToRadians(-24.0), 1.62, 0.58, 0.35, 0.220, pal.ribbonA},
        {qDegreesToRadians(18.0), 1.46, 0.78, 2.15, 0.155, pal.ribbonB},
        {qDegreesToRadians(56.0), 1.24, 1.04, 4.10, 0.105, pal.ribbonC}
    };
    const RibbonSpec frontSpec{
        qDegreesToRadians(20.0), 1.50, 0.72, 2.10, 0.145, pal.ribbonB};

    auto buildRibbon = [&](const RibbonSpec &spec, qreal t0, qreal t1, int segments,
                           QPainterPath &path, QPainterPath &topEdge,
                           QColor &fillColor) {
        QVector<QPointF> points;
        QVector<qreal> halfWidths;
        points.reserve(segments + 1);
        halfWidths.reserve(segments + 1);
        for (int i = 0; i <= segments; ++i) {
            const qreal t = t0 + (t1 - t0) * qreal(i) / segments;
            const qreal localX = qCos(t + spec.phase) * radius * spec.rx;
            qreal localY = qSin(t + spec.phase) * radius * spec.ry;
            // 二次正弦折叠：让丝带不是标准椭圆，边缘有轻微起伏。
            localY += qSin(t * 2.0 + m_phase * 1.25 + spec.phase) * radius * 0.055;
            const qreal ca = qCos(spec.tilt);
            const qreal sa = qSin(spec.tilt);
            points.append(QPointF(center.x() + localX * ca - localY * sa,
                                  center.y() + localX * sa + localY * ca));

            const qreal progress = qreal(i) / segments;
            const int band = qBound(0, qRound(progress * (kBandCount - 1)), kBandCount - 1);
            const qreal level = m_spectrumDisplay.isEmpty()
                                    ? 0.0 : m_spectrumDisplay.at(band);
            const qreal wave = 0.82 + 0.14 * qSin(t * 3.0 + m_phase * 1.4 + spec.phase);
            halfWidths.append(radius * spec.width * (0.64 + 0.52 * level) * wave);
        }

        QVector<QPointF> top;
        QVector<QPointF> bottom;
        top.reserve(points.size());
        bottom.reserve(points.size());
        for (int i = 0; i < points.size(); ++i) {
            const QPointF prev = points.at(qMax(0, i - 1));
            const QPointF next = points.at(qMin(points.size() - 1, i + 1));
            QPointF tangent = next - prev;
            qreal length = qSqrt(tangent.x() * tangent.x() + tangent.y() * tangent.y());
            if (length < 0.001) {
                tangent = QPointF(1.0, 0.0);
                length = 1.0;
            }
            const QPointF normal(-tangent.y() / length, tangent.x() / length);
            top.append(points.at(i) + normal * halfWidths.at(i));
            bottom.append(points.at(i) - normal * halfWidths.at(i));
        }

        path = QPainterPath();
        path.moveTo(top.first());
        for (int i = 1; i < top.size(); ++i)
            path.lineTo(top.at(i));
        for (int i = bottom.size() - 1; i >= 0; --i)
            path.lineTo(bottom.at(i));
        path.closeSubpath();

        topEdge = QPainterPath();
        topEdge.moveTo(top.first());
        for (int i = 1; i < top.size(); ++i)
            topEdge.lineTo(top.at(i));

        fillColor = spec.color;
    };

    const int count = foreground ? 1 : 3;
    for (int i = 0; i < count; ++i) {
        const RibbonSpec &spec = foreground ? frontSpec : specs[i];
        const qreal t0 = foreground ? M_PI * 0.04 : 0.0;
        const qreal t1 = foreground ? M_PI * 0.96 : M_PI * 2.0;
        QPainterPath path;
        QPainterPath topEdge;
        QColor color;
        buildRibbon(spec, t0, t1, foreground ? 28 : 64, path, topEdge, color);
        if (path.isEmpty())
            continue;

        const qreal alphaScale = foreground ? 0.58 : 1.0;
        const int bodyAlpha = qRound((m_lightTheme ? 205 : 188) * alphaScale);
        const int edgeAlpha = qRound((m_lightTheme ? 110 : 145) * alphaScale);

        // 外层柔光用宽描边近似，避免每帧对整条路径做大半径模糊。
        painter.save();
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(withAlpha(color, m_lightTheme ? 24 : 38),
                            qMax(5.0, radius * 0.075)));
        painter.drawPath(path);

        QLinearGradient fill(path.boundingRect().topLeft(), path.boundingRect().bottomRight());
        fill.setColorAt(0.0, withAlpha(color.darker(165), qRound(bodyAlpha * 0.72)));
        fill.setColorAt(0.42, withAlpha(color.lighter(126), bodyAlpha));
        fill.setColorAt(0.74, withAlpha(color, qRound(bodyAlpha * 0.92)));
        fill.setColorAt(1.0, withAlpha(color.darker(135), qRound(bodyAlpha * 0.62)));
        painter.setPen(Qt::NoPen);
        painter.setBrush(fill);
        painter.drawPath(path);

        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(withAlpha(pal.ribbonEdge, edgeAlpha), 1.25));
        painter.drawPath(path);
        painter.setPen(QPen(withAlpha(pal.ribbonEdge, qRound(edgeAlpha * 0.82)), 1.5));
        painter.drawPath(topEdge);
        painter.restore();
    }
}

/// @brief 绘制底部低频丝绸声波。
/// @note 用一条宽幅可变宽度的横向丝带替代 46 根细柱；基线保留一条
///       主题色地平线，给歌词和控制条一个稳定的视觉落点。
void MusicVisualWidget::drawSilkWave(QPainter &painter, const QRectF &rect,
                                     const QPointF &center, qreal radius)
{
    Q_UNUSED(center)
    const SilkPalette pal = silkPaletteFor(m_themeId, m_lightTheme);
    const qreal left = rect.left() + rect.width() * 0.09;
    const qreal right = rect.right() - rect.width() * 0.09;
    const qreal baseY = rect.top() + rect.height() * 0.865;
    if (right <= left || radius <= 0.0)
        return;

    const qreal energy = qBound(0.0, m_spectrumEnergy, 1.0);
    const qreal baseWidth = qMin(radius * 0.42, rect.height() * 0.095);
    const int segments = 64;
    QVector<QPointF> top;
    QVector<QPointF> bottom;
    top.reserve(segments + 1);
    bottom.reserve(segments + 1);
    for (int i = 0; i <= segments; ++i) {
        const qreal progress = qreal(i) / segments;
        const qreal x = left + (right - left) * progress;
        const qreal phase = progress * M_PI * 2.4;
        const qreal y = baseY
            + qSin(phase + m_phase * 1.55) * radius * 0.035
            + qSin(phase * 2.1 - m_phase * 1.15) * radius * 0.011;
        const qreal taper = 0.28 + 0.72 * qSin(M_PI * progress);
        const qreal half = baseWidth * (0.78 + 0.46 * energy)
            * (0.92 + 0.10 * qSin(phase * 2.0 + m_phase)) * taper * 0.5;
        top.append(QPointF(x, y - half));
        bottom.append(QPointF(x, y + half));
    }

    QPainterPath path;
    path.moveTo(top.first());
    for (int i = 1; i < top.size(); ++i)
        path.lineTo(top.at(i));
    for (int i = bottom.size() - 1; i >= 0; --i)
        path.lineTo(bottom.at(i));
    path.closeSubpath();

    QPainterPath topEdge;
    topEdge.moveTo(top.first());
    for (int i = 1; i < top.size(); ++i)
        topEdge.lineTo(top.at(i));

    painter.save();
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(withAlpha(pal.wave, m_lightTheme ? 22 : 34),
                        qMax(6.0, baseWidth * 0.30)));
    painter.drawPath(path);

    QLinearGradient fill(left, baseY, right, baseY);
    fill.setColorAt(0.0, withAlpha(pal.wave.darker(175), m_lightTheme ? 70 : 52));
    fill.setColorAt(0.30, withAlpha(pal.wave.lighter(126), m_lightTheme ? 178 : 168));
    fill.setColorAt(0.62, withAlpha(pal.wave, m_lightTheme ? 205 : 190));
    fill.setColorAt(1.0, withAlpha(pal.wave.darker(150), m_lightTheme ? 92 : 68));
    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawPath(path);

    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(withAlpha(pal.ribbonEdge, m_lightTheme ? 105 : 140), 1.2));
    painter.drawPath(topEdge);

    // 基线：中间亮、两端透明，保留旧版频谱的“地平线”但不再是 46 根柱。
    QLinearGradient horizon(left, baseY, right, baseY);
    horizon.setColorAt(0.0, withAlpha(pal.horizon, 0));
    horizon.setColorAt(0.18, withAlpha(pal.horizon, m_lightTheme ? 26 : 40));
    horizon.setColorAt(0.5, withAlpha(pal.horizon, m_lightTheme ? 62 : 96));
    horizon.setColorAt(0.82, withAlpha(pal.horizon, m_lightTheme ? 26 : 40));
    horizon.setColorAt(1.0, withAlpha(pal.horizon, 0));
    painter.setPen(QPen(horizon, 1.3));
    painter.drawLine(QPointF(left, baseY + baseWidth * 0.32),
                     QPointF(right, baseY + baseWidth * 0.32));
    painter.restore();
}

/// @brief 绘制右侧唱片/圆形封面。
/// @note 窗口过小（宽 <420 或高 <220）时直接跳过，保证歌词与曲目信息的空间；
///       有封面时按像素半径缓存缩放结果，避免每次重绘重新 SmoothScaled。
void MusicVisualWidget::drawDisc(QPainter &painter, const QRectF &rect)
{
    if (rect.width() < 420.0 || rect.height() < 220.0)
        return;

    const qreal radius = qMin(rect.width(), rect.height()) * 0.20;
    const QPointF center(rect.left() + rect.width() * 0.75,
                         rect.top() + rect.height() * 0.42);

    // 光晕跟随当前能量最高的频段取色：低频时偏暖，高频时偏冷，
    // 让整块舞台和频谱一起变化，而不是固定在主题蓝紫色。
    QColor tint = m_accent;
    if (m_audioSpectrum.size() == kBandCount && m_audioSpectrumAge <= 300) {
        int peakBand = 0;
        for (int i = 1; i < m_audioSpectrum.size(); ++i) {
            if (m_audioSpectrum.at(i) > m_audioSpectrum.at(peakBand))
                peakBand = i;
        }
        tint = spectrumColor(peakBand);
    }

    // 外圈呼吸光晕
    QRadialGradient glow(center, radius * 1.65);
    glow.setColorAt(0.0, withAlpha(tint, m_lightTheme ? 62 : 105));
    glow.setColorAt(0.45, withAlpha(tint.darker(m_lightTheme ? 120 : 155),
                                   m_lightTheme ? 20 : 32));
    glow.setColorAt(1.0, QColor(0, 0, 0, 0));
    painter.setPen(Qt::NoPen);
    painter.setBrush(glow);
    painter.drawEllipse(center, radius * 1.65, radius * 1.65);

    if (!m_cover.isNull()) {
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
        painter.setPen(QPen(m_lightTheme ? withAlpha(QColor(123, 91, 255), 160)
                                         : withAlpha(QColor(220, 240, 255), 140),
                            2));
        painter.setBrush(Qt::NoBrush);
        painter.drawEllipse(center, radius, radius);
        return;
    }

    QRadialGradient disc(center - QPointF(radius * 0.28, radius * 0.30), radius * 1.5);
    if (m_lightTheme) {
        disc.setColorAt(0.0, QColor(248, 246, 255));
        disc.setColorAt(0.55, QColor(232, 227, 250));
        disc.setColorAt(1.0, QColor(208, 201, 238));
    } else {
        disc.setColorAt(0.0, QColor(40, 48, 86));
        disc.setColorAt(0.55, QColor(18, 22, 44));
        disc.setColorAt(1.0, QColor(8, 10, 24));
    }
    painter.setBrush(disc);
    painter.setPen(QPen(m_lightTheme ? withAlpha(QColor(123, 91, 255), 82)
                                     : withAlpha(QColor(150, 200, 255), 55),
                        1));
    painter.drawEllipse(center, radius, radius);

    painter.setBrush(Qt::NoBrush);
    for (int i = 1; i <= 4; ++i) {
        const qreal r = radius * (0.22 + i * 0.19);
        painter.setPen(QPen(withAlpha(m_lightTheme ? tint.darker(135) : tint.lighter(130),
                                      (m_lightTheme ? 30 : 18) + i * 6), 1));
        painter.drawEllipse(center, r, r);
    }

    // 中心音符：不依赖图标资源，直接画，主题切换也不会失效。
    // 音符随唱片顺时针旋转；外圈和同心圆本身轴对称，旋转后不会出现
    // 锯齿或接缝，暂停时停在当前角度。
    painter.save();
    painter.translate(center);
    painter.rotate(m_discRotation);
    const QPointF origin;
    const qreal noteSize = radius * 0.58;
    QPainterPath note;
    note.addEllipse(QRectF(origin.x() - noteSize * 0.52,
                            origin.y() + noteSize * 0.18,
                            noteSize * 0.62, noteSize * 0.46));
    note.addRect(QRectF(origin.x() + noteSize * 0.02,
                         origin.y() - noteSize * 0.52,
                         noteSize * 0.11, noteSize * 1.10));
    QPainterPath flag;
    flag.moveTo(origin.x() + noteSize * 0.13, origin.y() - noteSize * 0.52);
    flag.cubicTo(origin.x() + noteSize * 0.56, origin.y() - noteSize * 0.30,
                 origin.x() + noteSize * 0.52, origin.y() + noteSize * 0.02,
                 origin.x() + noteSize * 0.18, origin.y() + noteSize * 0.08);
    note = note.united(flag);
    QLinearGradient noteGradient(origin.x() - noteSize, origin.y() - noteSize,
                                 origin.x() + noteSize, origin.y() + noteSize);
    if (m_lightTheme) {
        noteGradient.setColorAt(0.0, QColor(82, 62, 190));
        noteGradient.setColorAt(0.55, QColor(58, 110, 215));
        noteGradient.setColorAt(1.0, QColor(210, 72, 168));
    } else {
        noteGradient.setColorAt(0.0, QColor(210, 240, 255));
        noteGradient.setColorAt(0.55, QColor(120, 190, 255));
        noteGradient.setColorAt(1.0, QColor(255, 120, 200));
    }
    painter.setBrush(noteGradient);
    painter.setPen(Qt::NoPen);
    painter.drawPath(note);
    painter.restore();
}

/// @brief 绘制曲目、歌手与品质/来源徽标。
/// @param basePx 设置页推入的基础字号；歌名比它大 4px 作强调。
/// @note 字号统一以 basePx 为锚点，保证窗口放大时文字不会等比夸张，
///       并与播放列表字号口径一致；条目无效（已删除/复位）时整块不画。
void MusicVisualWidget::drawTrackInfo(QPainter &painter, const QRectF &rect, int basePx)
{
    // 删除当前条目后 reset() 会清空 m_item；此时不要继续画“未知曲目/未知歌手”，
    // 否则用户仍会看到一张写着占位文案的动感视图，误以为没有复位。
    if (!m_item.isValid())
        return;

    const qreal left = rect.left() + rect.width() * 0.075;
    const qreal maxWidth = qMax(
        120.0, rect.width() * (rect.width() < 620
                                   ? 0.84
                                   : (useSilkStage(rect) ? 0.44 : 0.52)));
    const qreal top = rect.top() + rect.height() * 0.16;
    // 字号以设置里的真实基础字号为锚点，只给歌名增加一档强调，其余文字
    // 与播放列表口径一致，窗口放大时不会出现夸张的大字。

    QFont titleFont = font();
    titleFont.setPixelSize(basePx + 4);
    titleFont.setBold(true);
    painter.setFont(titleFont);
    painter.setPen(m_lightTheme ? QColor(38, 34, 70) : QColor(240, 247, 255));
    const QFontMetrics titleMetrics(titleFont);
    const QString title = titleMetrics.elidedText(
        m_item.title.isEmpty() ? tr("未知曲目") : m_item.title, Qt::ElideRight,
        int(maxWidth));
    painter.drawText(QRectF(left, top, maxWidth, titleMetrics.height() + 4),
                     Qt::AlignLeft | Qt::AlignVCenter, title);

    const qreal subtitleTop = top + titleMetrics.height() + 8;
    QFont subtitleFont = font();
    subtitleFont.setPixelSize(basePx);
    painter.setFont(subtitleFont);
    painter.setPen(m_lightTheme ? withAlpha(QColor(70, 64, 110), 210)
                                : withAlpha(QColor(205, 222, 255), 205));
    const QFontMetrics subtitleMetrics(subtitleFont);
    const QString subtitle =
        m_item.artist.isEmpty() ? tr("未知歌手") : m_item.artist;
    painter.drawText(QRectF(left, subtitleTop, maxWidth, subtitleMetrics.height() + 4),
                     Qt::AlignLeft | Qt::AlignVCenter,
                     subtitleMetrics.elidedText(subtitle, Qt::ElideRight, int(maxWidth)));

    // 品质 / 来源小徽标：与搜索结果保持同一套信息口径。
    QStringList tags;
    if (!m_item.quality.isEmpty())
        tags.append(m_item.quality);
    tags.append(m_sourceDisplayName.isEmpty() ? sourceLabel(m_item) : m_sourceDisplayName);
    if (!m_playing)
        tags.append(tr("已暂停"));

    const qreal badgeTop = subtitleTop + subtitleMetrics.height() + 14;
    qreal badgeLeft = left;
    QFont badgeFont = font();
    badgeFont.setPixelSize(qMax(9, basePx - 2));
    painter.setFont(badgeFont);
    const QFontMetrics badgeMetrics(badgeFont);
    for (const QString &tag : std::as_const(tags)) {
        const qreal width = badgeMetrics.horizontalAdvance(tag) + 16.0;
        if (badgeLeft + width > left + maxWidth)
            break;
        QRectF badge(badgeLeft, badgeTop, width, badgeMetrics.height() + 6);
        painter.setPen(QPen(m_lightTheme
                               ? withAlpha(QColor(123, 91, 255), 78)
                               : withAlpha(QColor(170, 210, 255), 55),
                           1));
        painter.setBrush(m_lightTheme ? withAlpha(QColor(123, 91, 255), 30)
                                      : withAlpha(QColor(80, 120, 255), 34));
        painter.drawRoundedRect(badge, badge.height() / 2.0, badge.height() / 2.0);
        painter.setPen(m_lightTheme ? withAlpha(QColor(70, 54, 140), 225)
                                    : withAlpha(QColor(225, 240, 255), 220));
        painter.drawText(badge, Qt::AlignCenter, tag);
        badgeLeft += width + 8;
    }
}

/// @brief 绘制歌词，当前行放大加粗并带光带/下划线。
/// @param basePx 基础字号；当前行使用 basePx+4。
/// @note 宽窗丝绸声场用左侧窄列，窄窗/旧版舞台仍保持水平居中；
///       固定显示 5 行，按当前下标上下滚动；上下边缘透明度渐隐形成景深，
///       文本过长时右侧省略。
void MusicVisualWidget::drawLyrics(QPainter &painter, const QRectF &rect, int basePx)
{
    if (m_lyrics.isEmpty())
        return;

    // 歌词整体水平居中；顶部留给曲目信息、右上留给唱片，底部避开频谱高光。
    // 丝绸声场把声球放在右侧，歌词收成左侧窄列，避免歌词横穿球体和丝带。
    const bool silkMode = useSilkStage(rect);
    const bool compact = rect.width() < 720.0;
    const qreal width = silkMode ? rect.width() * 0.34
                                 : rect.width() * (compact ? 0.86 : 0.68);
    const qreal left = silkMode ? rect.left() + rect.width() * 0.07
                                : rect.center().x() - width / 2.0;
    const qreal top = rect.top() + rect.height() * (silkMode ? 0.36 : 0.40);
    const qreal height = rect.height() * (silkMode ? 0.27 : 0.24);
    if (width < 160.0 || height < 70.0)
        return;
    const int textFlags = silkMode
        ? int(Qt::AlignLeft | Qt::AlignVCenter)
        : int(Qt::AlignHCenter | Qt::AlignVCenter);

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
        const int distance = m_lyricIndex >= 0 ? qAbs(index - m_lyricIndex)
                                              : qAbs(row - 2);

        // 上下边缘渐隐：中间最亮，外侧两行变暗，形成舞台景深。
        const qreal rowCenter = top + (row + 0.5) * rowHeight;
        const qreal edge = qBound(0.0, 1.0 - qAbs(rowCenter - centerY) / (height / 2.0), 1.0);
        const qreal edgeAlpha = 0.30 + 0.70 * edge;
        const int alpha = qBound(40, int((current ? 255 : 118 + 42 / (distance + 1))
                                         * edgeAlpha),
                                 255);

        lyricFont.setPixelSize(current ? basePx + 4 : basePx);
        lyricFont.setBold(current);
        painter.setFont(lyricFont);

        const QRectF rowRect(left, rowCenter - rowHeight / 2.0, width, rowHeight);
        const QRectF textRect = silkMode ? rowRect.adjusted(16.0, 0.0, -12.0, 0.0)
                                         : rowRect;
        const int textWidth = int(textRect.width() - (silkMode ? 4.0 : 32.0));
        const QFontMetrics lyricMetrics(lyricFont);
        const QString elided = lyricMetrics.elidedText(text, Qt::ElideRight, textWidth);

        if (current) {
            // 当前句：短发光底带 + 居中下划线，配合更大加粗的字号，
            // 让它在整块歌词里明确成为视觉焦点，而不是只靠一条左侧短线。
            const qreal bandWidth =
                qMin(width, qMax<qreal>(120.0, lyricMetrics.horizontalAdvance(elided) + 48.0));
            const qreal bandLeft = silkMode ? left + 2.0
                                            : rect.center().x() - bandWidth / 2.0;
            const QRectF band(bandLeft,
                              rowCenter - rowHeight / 2.0 + 2.0,
                              bandWidth, rowHeight - 4.0);
            QLinearGradient halo(band.left(), rowCenter, band.right(), rowCenter);
            halo.setColorAt(0.0, QColor(0, 0, 0, 0));
            halo.setColorAt(0.5, withAlpha(m_accent, m_lightTheme ? 78 : 52));
            halo.setColorAt(1.0, QColor(0, 0, 0, 0));
            painter.setPen(Qt::NoPen);
            painter.setBrush(halo);
            painter.drawRoundedRect(band, 8.0, 8.0);

            const qreal underlineWidth = qBound(36.0, bandWidth * 0.34, 82.0);
            const qreal underlineLeft = silkMode
                ? bandLeft + 12.0 : rect.center().x() - underlineWidth / 2.0;
            QLinearGradient underline(underlineLeft, rowCenter,
                                      underlineLeft + underlineWidth, rowCenter);
            underline.setColorAt(0.0, withAlpha(m_accent, 0));
            underline.setColorAt(0.5, withAlpha(m_accent.lighter(155), 220));
            underline.setColorAt(1.0, withAlpha(m_accent, 0));
            painter.setBrush(underline);
            painter.drawRoundedRect(
                QRectF(underlineLeft,
                       rowCenter + rowHeight / 2.0 - 3.0, underlineWidth, 2.4),
                1.2, 1.2);
        }

        if (m_lightTheme) {
            // 浅色背景上黑字容易脏，改成白色柔光描边；正文用深靛蓝保证对比。
            painter.setPen(QColor(255, 255, 255, qMin(180, alpha)));
        } else {
            painter.setPen(QColor(0, 0, 0, qMin(180, alpha)));
        }
        painter.drawText(textRect.translated(0, 1.5), textFlags, elided);

        QColor color = m_lightTheme
                           ? (current ? QColor(52, 42, 110) : QColor(74, 72, 104))
                           : (current ? QColor(248, 252, 255) : QColor(215, 228, 255));
        color.setAlpha(alpha);
        painter.setPen(color);
        painter.drawText(textRect, textFlags, elided);
    }
}

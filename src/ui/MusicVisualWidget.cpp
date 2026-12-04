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
#include <QResizeEvent>
#include <QShowEvent>
#include <QTimer>
#include <QUrl>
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
    const QColor base = m_lightTheme ? QColor(250, 249, 255) : QColor(7, 9, 22);
    painter.fillRect(rect, base);

    // 两团缓慢漂移的光晕，形成“极光在流动”的观感；真实频谱可用时，
    // 低频暖色和高频冷色会跟随音乐变化，避免整块背景只有一种蓝紫。
    const bool live = m_audioSpectrum.size() == kBandCount && m_audioSpectrumAge <= 300;
    const QColor warmColor = live ? spectrumColor(4).lighter(112) : QColor(255, 92, 168);
    const QColor coolColor = live ? spectrumColor(38).lighter(112) : QColor(42, 210, 255);
    const qreal driftX = qSin(m_phase * 0.62) * rect.width() * 0.10;
    const qreal driftY = qCos(m_phase * 0.47) * rect.height() * 0.08;
    const int warmAlpha = m_lightTheme ? 64 : 128;
    const int coolAlpha = m_lightTheme ? 58 : 112;

    QRadialGradient warm(rect.center() + QPointF(-rect.width() * 0.22 + driftX,
                                                 -rect.height() * 0.16 + driftY),
                         qMax(rect.width(), rect.height()) * 0.62);
    warm.setColorAt(0.0, withAlpha(warmColor, warmAlpha));
    warm.setColorAt(0.45, withAlpha(warmColor.darker(m_lightTheme ? 115 : 150),
                                    m_lightTheme ? 26 : 58));
    warm.setColorAt(1.0, QColor(0, 0, 0, 0));
    painter.fillRect(rect, warm);

    QRadialGradient cool(rect.center() + QPointF(rect.width() * 0.24 + driftY,
                                                 rect.height() * 0.10 + driftX),
                         qMax(rect.width(), rect.height()) * 0.66);
    cool.setColorAt(0.0, withAlpha(coolColor, coolAlpha));
    cool.setColorAt(0.48, withAlpha(coolColor.darker(m_lightTheme ? 115 : 160),
                                    m_lightTheme ? 24 : 54));
    cool.setColorAt(1.0, QColor(0, 0, 0, 0));
    painter.fillRect(rect, cool);

    // 底部渐层给频谱和曲目信息留出稳定可读区：深色主题压暗，明亮主题
    // 只压一层淡紫雾，避免又变回一块深色底。
    QLinearGradient floor(rect.topLeft(), rect.bottomLeft());
    if (m_lightTheme) {
        floor.setColorAt(0.0, QColor(250, 249, 255, 0));
        floor.setColorAt(0.62, QColor(244, 240, 255, 54));
        floor.setColorAt(1.0, QColor(226, 220, 248, 118));
    } else {
        floor.setColorAt(0.0, QColor(4, 6, 16, 0));
        floor.setColorAt(0.62, QColor(4, 6, 16, 70));
        floor.setColorAt(1.0, QColor(2, 3, 10, 210));
    }
    painter.fillRect(rect, floor);

    painter.setPen(QPen(m_lightTheme ? withAlpha(QColor(120, 130, 220), 72)
                                     : withAlpha(QColor(180, 220, 255), 34),
                        1));
    painter.drawRoundedRect(rect.adjusted(1, 1, -1, -1), 14, 14);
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

    const bool reset = m_spectrumDisplay.size() != count || m_spectrumPeaks.size() != count;
    if (reset) {
        m_spectrumDisplay.resize(count);
        m_spectrumPeaks.resize(count);
    }

    qreal heights[kBandCount] = {};
    qreal capLevels[kBandCount] = {};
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

        // 低频略高、高频略收，再叠一个轻中央拱形；最左/最右 4 根逐级收高。
        const qreal frac = count > 1 ? qreal(i) / (count - 1) : 0.0;
        const qreal tilt = 1.06 - 0.09 * frac + 0.035 * qSin(M_PI * frac);
        const int edgeIndex = qMin(i, count - 1 - i);
        const qreal edge = edgeIndex < 4 ? 0.78 + 0.055 * edgeIndex : 1.0;
        const qreal envelope = tilt * edge;

        heights[i] = maxHeight * shown * envelope;
        capLevels[i] = maxHeight * peak * envelope;
        energy += shown;
    }

    energy /= count;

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
    const qreal maxWidth = qMax(120.0, rect.width() * (rect.width() < 620 ? 0.84 : 0.52));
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

/// @brief 绘制居中歌词，当前行放大加粗并带光带/下划线。
/// @param basePx 基础字号；当前行使用 basePx+4。
/// @note 固定显示 5 行，按当前下标上下滚动；上下边缘透明度渐隐形成景深，
///       文本过长时右侧省略。
void MusicVisualWidget::drawLyrics(QPainter &painter, const QRectF &rect, int basePx)
{
    if (m_lyrics.isEmpty())
        return;

    // 歌词整体水平居中；顶部留给曲目信息、右上留给唱片，底部避开频谱高光。
    const bool compact = rect.width() < 720.0;
    const qreal width = rect.width() * (compact ? 0.86 : 0.68);
    const qreal left = rect.center().x() - width / 2.0;
    const qreal top = rect.top() + rect.height() * 0.40;
    const qreal height = rect.height() * 0.24;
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
        const int textWidth = int(width - 32.0);
        const QFontMetrics lyricMetrics(lyricFont);
        const QString elided = lyricMetrics.elidedText(text, Qt::ElideRight, textWidth);

        if (current) {
            // 当前句：短发光底带 + 居中下划线，配合更大加粗的字号，
            // 让它在整块歌词里明确成为视觉焦点，而不是只靠一条左侧短线。
            const qreal bandWidth =
                qMin(width, qMax<qreal>(120.0, lyricMetrics.horizontalAdvance(elided) + 48.0));
            const QRectF band(rect.center().x() - bandWidth / 2.0,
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
            QLinearGradient underline(rect.center().x() - underlineWidth / 2.0,
                                      rowCenter, rect.center().x() + underlineWidth / 2.0,
                                      rowCenter);
            underline.setColorAt(0.0, withAlpha(m_accent, 0));
            underline.setColorAt(0.5, withAlpha(m_accent.lighter(155), 220));
            underline.setColorAt(1.0, withAlpha(m_accent, 0));
            painter.setBrush(underline);
            painter.drawRoundedRect(
                QRectF(rect.center().x() - underlineWidth / 2.0,
                       rowCenter + rowHeight / 2.0 - 3.0, underlineWidth, 2.4),
                1.2, 1.2);
        }

        if (m_lightTheme) {
            // 浅色背景上黑字容易脏，改成白色柔光描边；正文用深靛蓝保证对比。
            painter.setPen(QColor(255, 255, 255, qMin(180, alpha)));
        } else {
            painter.setPen(QColor(0, 0, 0, qMin(180, alpha)));
        }
        painter.drawText(rowRect.translated(0, 1.5),
                         Qt::AlignHCenter | Qt::AlignVCenter, elided);

        QColor color = m_lightTheme
                           ? (current ? QColor(52, 42, 110) : QColor(74, 72, 104))
                           : (current ? QColor(248, 252, 255) : QColor(215, 228, 255));
        color.setAlpha(alpha);
        painter.setPen(color);
        painter.drawText(rowRect, Qt::AlignHCenter | Qt::AlignVCenter, elided);
    }
}

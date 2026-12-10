#ifndef MUSICVISUALWIDGET_H
#define MUSICVISUALWIDGET_H

#include "media/MediaItem.h"

#include <QColor>
#include <QPixmap>
#include <QStringList>
#include <QVector>
#include <QWidget>

class AudioSpectrumAnalyzer;
class QMediaPlayer;
class QTimer;

/// 音乐播放时的中央视觉层。
/// 音频没有视频帧，原来的 VideoSurface 会一直黑屏；这里用动态渐变、
/// 频谱柱和曲目信息组成“唱片舞台”，有封面时叠加封面，无封面则保持梦幻风格。
/// 频谱直接读取 QMediaPlayer 的 QAudioBufferOutput（仅播放器自身音频），
/// 只做轻量 FFT；播放器缓冲不可用时退回低开销的拟真动画。
class MusicVisualWidget : public QWidget
{
    Q_OBJECT

public:
    explicit MusicVisualWidget(QWidget *parent = nullptr);
    ~MusicVisualWidget() override;

    void setTrack(const MediaItem &item);
    /// 来源徽标显示源配置里的名称，而不是内部 sourceId。
    void setSourceDisplayName(const QString &name);
    /// 主题强调色；有封面时会用封面主色覆盖，复位时回落到这里。
    void setAccentColor(const QColor &color);
    /// 明亮主题下自绘背景、文字和唱片必须整体换色，不能继续用深色底。
    void setLightTheme(bool light);
    /// 界面字号变化时由窗口推入，避免 30fps 重绘每帧构造 QSettings。
    void setUiFontPx(int pixels);
    /// 舞台主题：只换配色表，不改构图与动画；序号越界会被夹到合法范围。
    void setVisualTheme(int index);
    /// 删除当前播放条目后整轨复位：曲目文案、封面、频谱、歌词和动画状态一起清空
    void reset();
    void setPlaying(bool playing);
    void setMediaPlayer(QMediaPlayer *player);
    void setLyrics(const QStringList &lines);
    void setLyricIndex(int index);
    void clearLyrics();
    /// 播放器解码音频的真实频段能量；为空或过期时自动回退到拟真动画。
    void setAudioSpectrum(const QVector<float> &levels);

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void updateCaptureState();
    void drawBackground(QPainter &painter, const QRectF &rect);
    void drawSpectrum(QPainter &painter, const QRectF &rect);
    void drawTrackInfo(QPainter &painter, const QRectF &rect, int basePx);
    void drawDisc(QPainter &painter, const QRectF &rect);
    void drawLyrics(QPainter &painter, const QRectF &rect, int basePx);

    MediaItem m_item;
    QString m_sourceDisplayName;
    QPixmap m_cover;
    /// 按当前圆盘半径预处理好的封面；暂停/静止时不必每帧重新 SmoothScaled。
    QPixmap m_coverScaled;
    QTimer *m_timer = nullptr;
    AudioSpectrumAnalyzer *m_spectrum = nullptr;
    QVector<float> m_audioSpectrum;
    /// 绘制层平滑后的频段高度（快速上升、缓慢回落）与延迟回落的峰值帽。
    /// 只在 MusicVisualWidget::drawSpectrum() 内推进；暂停时随定时器一起冻结。
    QVector<qreal> m_spectrumDisplay;
    QVector<qreal> m_spectrumPeaks;
    /// 以 33ms 定时器计数；约 300ms 没有新帧就认为播放器缓冲暂停，回退拟真动画。
    int m_audioSpectrumAge = 1000;
    /// 整幅频谱的平均能量（平滑后）：主光、气层、核、星芒与浮尘的亮度都乘它。
    /// 在 drawSpectrum() 末尾推进，移一帧读到主光，33ms 的延迟肉眼不可见。
    qreal m_energyGlow = 0.0;
    /// 呼吸相位：主光、十道同心光圈与三道内环都按它胀缩；转速由平均能量决定，
    /// 安静约 3.5s 一圈、满电平约 1.6s 一圈。暂停时随 33ms 定时器一起冻结。
    qreal m_breathPhase = 0.0;
    /// 鼓点脉冲：平均能量突然上跳时置 1，每帧衰减 0.88，约 12 帧收完。
    qreal m_beatPulse = 0.0;
    /// 上一帧的平均能量，只用于起音判定。
    qreal m_lastEnergy = 0.0;
    /// 十道同心光圈的三层动效：
    /// 1) 涨缩与主光同频同相（同相才不会互相抵消），幅度按绝对位移向外指数衰减；
    /// 2) 一道亮度浪峰沿半径向外滚，每 kRingWaveBreaths 个呼吸从核心走到 1.66R；
    /// 3) 鼓点冲击按帧逐圈延迟（第 1 圈 1 帧、第 10 圈 10 帧）。
    static constexpr qreal kRingWaveBreaths = 5.0;
    /// 浪峰宽度（沿归一化半径 0~1 的高斯 sigma）：圈距是 0.1，
    /// 0.07 让峰值圈明显亮于邻居（0.36 强度）、再下一圈几乎为 0，是一道窄亮带。
    static constexpr qreal kRingWaveSigma = 0.07;
    /// 鼓点队列长度：第 10 圈延迟 10 帧，取 12 帧留余量。
    static constexpr int kRingPulseFrames = 12;
    QVector<qreal> m_ringBeat;
    /// 右上浮尘：取消第二颗光球后，右上角靠这一小片缓慢上浮的细点补位。
    /// 位置存归一化坐标（映射到一块固定归一化区域），改窗口大小不会跑出去。
    struct DustParticle {
        qreal nx = 0.0;      ///< 区域内的横向归一化位置
        qreal ny = 0.0;      ///< 区域内的纵向归一化位置
        qreal rise = 0.0;    ///< 每帧上浮量（归一化），越小的粒子飘得越慢
        qreal rFactor = 0.0; ///< 半径相对画布高度
        qreal phase = 0.0;   ///< 横向漂移与闪烁相位
    };
    QVector<DustParticle> m_dust;
    /// 歌词强调色；没有真实频谱时也用于唱片外圈光晕的默认冷色。
    QColor m_accent{96, 132, 255};
    QColor m_themeAccent{96, 132, 255};
    QStringList m_lyrics;
    int m_lyricIndex = -1;
    int m_uiFontPx = 13;
    int m_visualTheme = 0;
    qreal m_phase = 0.0;
    /// 歌名跑马灯的水平偏移（像素）：只在歌名放不下时由 33ms 主定时器推进，
    /// 换歌/复位时归零，放得下的短标题不参与。
    qreal m_titleScrollPx = 0.0;
    /// 唱片/音符顺时针旋转角（度）；只在播放时递增，暂停时冻结在最后一帧。
    qreal m_discRotation = 0.0;
    int m_coverScaledRadius = 0;
    bool m_playing = false;
    bool m_lightTheme = false;
};

#endif // MUSICVISUALWIDGET_H

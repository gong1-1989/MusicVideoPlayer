#ifndef MUSICVISUALWIDGET_H
#define MUSICVISUALWIDGET_H

#include "media/MediaItem.h"

#include <QColor>
#include <QPixmap>
#include <QStringList>
#include <QVector>
#include <QOpenGLWidget>

class AudioSpectrumAnalyzer;
class QMediaPlayer;
class QTimer;
class QOpenGLBuffer;
class QOpenGLShaderProgram;
class QOpenGLTexture;

/// 音乐播放时的中央视觉层。
/// 音频没有视频帧，原来的 VideoSurface 会一直黑屏；这里用动态渐变、
/// 玻璃声球、宽丝绸声波和曲目信息组成“声音舞台”。宽窗使用 GPU 着色器
/// 绘制声球与开放丝绸（不再是 QPainter 的闭合椭圆环），窄窗回退到
/// 唱片+底部频谱；频谱直接读取 QMediaPlayer 的 QAudioBufferOutput
/// （仅播放器自身音频），只做轻量 FFT；播放器缓冲不可用时退回低开销的拟真动画。
class MusicVisualWidget : public QOpenGLWidget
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
    /// 主题 id（dark/blue/light/pink）；声球和丝绸要按主题取材质色，
    /// 不能只用“深/浅”二分，否则蓝色和粉色会共用一套偏紫的丝带。
    void setThemeId(const QString &id);
    /// 界面字号变化时由窗口推入，避免 30fps 重绘每帧构造 QSettings。
    void setUiFontPx(int pixels);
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
    void initializeGL() override;
    void paintGL() override;
    void resizeGL(int w, int h) override;
    void resizeEvent(QResizeEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void cleanupGL();
    void renderSilkStageGL();
    void uploadCoverTexture();
    void uploadWhaleTexture();
    void updateCaptureState();
    /// 把真实/拟真频谱推进成平滑显示值；底部柱状频谱和丝绸声场共用同一组状态，
    /// 避免两条绘制路径各推一次导致频段跳变。
    void updateSpectrumLevels();
    bool useSilkStage(const QRectF &rect) const;
    void drawSilkStage(QPainter &painter, const QRectF &rect);
    void drawOrb(QPainter &painter, const QRectF &rect, const QPointF &center, qreal radius);
    void drawSilkRibbons(QPainter &painter, const QRectF &rect,
                         const QPointF &center, qreal radius, bool foreground);
    void drawSilkWave(QPainter &painter, const QRectF &rect,
                      const QPointF &center, qreal radius);
    QColor spectrumColor(int bandIndex) const;
    /// 频谱柱专用配色：跟封面/主题强调色走双色渐变，避免 46 根柱铺满五段彩虹。
    QColor spectrumBarColor(int bandIndex) const;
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
    /// 只在 MusicVisualWidget::updateSpectrumLevels() 内推进；暂停时随定时器一起冻结。
    QVector<qreal> m_spectrumDisplay;
    QVector<qreal> m_spectrumPeaks;
    /// 平滑后的平均能量；声球呼吸和丝绸宽度共用，不再从柱状频谱局部变量取。
    qreal m_spectrumEnergy = 0.0;
    /// 当前主题 id，用于区分蓝色/粉色/轻快等浅色主题的材质色。
    QString m_themeId;
    /// 以 33ms 定时器计数；约 300ms 没有新帧就认为播放器缓冲暂停，回退拟真动画。
    int m_audioSpectrumAge = 1000;
    /// 歌词强调色；没有真实频谱时也用于唱片外圈光晕的默认冷色。
    QColor m_accent{96, 132, 255};
    QColor m_themeAccent{96, 132, 255};
    QStringList m_lyrics;
    int m_lyricIndex = -1;
    int m_uiFontPx = 13;
    qreal m_phase = 0.0;
    /// TDE 物质流的相位（0–1）。必须由 CPU 逐帧累积，不能在着色器里写 t/period：
    /// 低频一变 period 就变，t/period 会瞬间跳一大段，播放越久跳得越狠，物质流会瞬移。
    float m_tdePhase = 0.0f;
    /// 上一次累加相位时用的着色器时钟，用来取帧增量。
    qreal m_tdeClock = 0.0;
    /// 远鲸舞台背脊跑光的相位（0–1）。同样逐帧累积：跑光速度要跟高频密度变，
    /// 若在着色器里写 t/period，高频一抖就会整串灯瞬移。
    float m_flowPhase = 0.0f;
    /// 低频的慢速平滑值：直接拿每帧的带均值去定周期会让周期抖成噪声。
    float m_lowSmooth = 0.0f;
    /// 快攻慢释包络：电平只是"这一刻多响"，包络是最近的基线，
    /// 两者之差（起音量 attack）才是"这一帧突然多了多少"，即打击事件的证据。
    float m_envLow = 0.0f;
    float m_envMid = 0.0f;
    float m_envHigh = 0.0f;
    float m_lowAtk = 0.0f;
    float m_midAtk = 0.0f;
    float m_highAtk = 0.0f;
    /// 高频 attack 累积出的爆闪包络，约 0.3 秒衰减。
    float m_flare = 0.0f;
    /// 唱片/音符顺时针旋转角（度）；只在播放时递增，暂停时冻结在最后一帧。
    qreal m_discRotation = 0.0;
    int m_coverScaledRadius = 0;
    bool m_playing = false;
    bool m_lightTheme = false;
    /// GPU 丝绸舞台：宽窗用片元着色器绘制开放丝带与透明声球，
    /// 着色器不可用时回退到原 QPainter 丝绸路径。
    QOpenGLShaderProgram *m_stageProgram = nullptr;
    QOpenGLBuffer *m_stageQuad = nullptr;
    QOpenGLTexture *m_coverTexture = nullptr;
    /// 远鲸舞台的鲸体贴图（纯黑底侧视图，着色器按亮度取 alpha 叠加）。
    /// 与封面纹理分开管理：贴图是编译期资源，换曲不需要重传。
    QOpenGLTexture *m_whaleTexture = nullptr;
    int m_quadPosLoc = -1;
    bool m_glReady = false;
    bool m_coverTextureDirty = true;
};

#endif // MUSICVISUALWIDGET_H

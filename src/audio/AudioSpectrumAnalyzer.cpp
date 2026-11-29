/// @file AudioSpectrumAnalyzer.cpp
/// @brief 从 QMediaPlayer 解码后 PCM 提取实时频谱的实现。
#include "audio/AudioSpectrumAnalyzer.h"

#include "audio/SpectrumMath.h"
#include "util/Logging.h"

#include <QAudioBuffer>
#include <QAudioBufferOutput>
#include <QLoggingCategory>
#include <QMediaPlayer>
#include <QTimer>

#include <cmath>

Q_LOGGING_CATEGORY(lcAudioSpectrum, "mvp.audio")

namespace {

/// @brief 限制单声道采样缓存长度，只保留最近 4 个 FFT 窗。
/// @note 分析只需要最后一窗，保留少量余量可避免频繁搬移，同时防止
///       长时间播放后内存无限增长。
void trimBuffer(QVector<float> &mono)
{
    const int keep = SpectrumMath::kFftSize * 4;
    if (mono.size() > keep)
        mono.remove(0, mono.size() - keep);
}

} // namespace

/// @brief 构造分析器并启动 33ms 空闲计时器。
/// @note 计时器只在 startCapture() 后运行，用于播放器缓冲停顿时送静音帧。
AudioSpectrumAnalyzer::AudioSpectrumAnalyzer(QObject *parent)
    : QObject(parent)
{
    setObjectName(QStringLiteral("AudioSpectrumAnalyzer"));

    m_silenceLevels.fill(0.0f, SpectrumMath::kBandCount);

    m_idleTimer = new QTimer(this);
    m_idleTimer->setInterval(33);
    connect(m_idleTimer, &QTimer::timeout, this, &AudioSpectrumAnalyzer::emitIdleLevels);
}

/// @brief 析构时停止采集并解除播放器的音频缓冲输出绑定。
AudioSpectrumAnalyzer::~AudioSpectrumAnalyzer()
{
    stopCapture();
    if (m_player != nullptr)
        m_player->setAudioBufferOutput(nullptr);
}

/// @brief 绑定/切换要分析的 QMediaPlayer。
/// @param player 目标播放器；传 nullptr 会解除旧绑定并发出 unavailable。
/// @note QAudioBufferOutput 与 QAudioOutput 可以并存：播放链路不变，只是额外
///       拿到同一份解码后的 PCM；不会接触系统混音或其他应用的声音。
void AudioSpectrumAnalyzer::attachPlayer(QMediaPlayer *player)
{
    if (m_player == player)
        return;
    MVP_LOG_INFO(lcAudioSpectrum) << "切换频谱分析播放器" << (player != nullptr);
    stopCapture();
    if (m_player != nullptr) {
        m_player->setAudioBufferOutput(nullptr);
        disconnect(m_player, nullptr, this, nullptr);
    }

    m_player = player;
    if (m_player == nullptr) {
        MVP_LOG_WARNING(lcAudioSpectrum) << "播放器为空，频谱分析不可用";
        emit unavailable(tr("播放器音频缓冲尚未就绪，动感视图继续使用拟真动画。"));
        return;
    }

    if (m_bufferOutput == nullptr) {
        m_bufferOutput = new QAudioBufferOutput(this);
        connect(m_bufferOutput, &QAudioBufferOutput::audioBufferReceived,
                this, &AudioSpectrumAnalyzer::onAudioBuffer);
    }
    // QAudioBufferOutput 与 QAudioOutput 可以并存：播放链路不变，只是额外
    // 拿到同一份解码后的 PCM。这里只绑定播放器自身，不接触系统混音。
    m_player->setAudioBufferOutput(m_bufferOutput);
    connect(m_player, &QObject::destroyed, this, [this] {
        m_player = nullptr;
        stopCapture();
    });
}

/// @brief 开始采集频谱；重复调用无副作用。
/// @note 播放器或音频缓冲输出未就绪时发出 unavailable，界面继续用拟真动画。
void AudioSpectrumAnalyzer::startCapture()
{
    if (m_enabled)
        return;
    if (m_player == nullptr || m_bufferOutput == nullptr) {
        MVP_LOG_WARNING(lcAudioSpectrum) << "音频缓冲未就绪，无法开始频谱采集";
        emit unavailable(tr("播放器音频缓冲尚未就绪，动感视图继续使用拟真动画。"));
        return;
    }
    MVP_LOG_INFO(lcAudioSpectrum) << "开始频谱采集";
    m_enabled = true;
    m_mono.clear();
    m_smoothed.fill(0.0f, SpectrumMath::kBandCount);
    m_format = QAudioFormat();
    m_frameClock.start();
    m_lastDataClock.start();
    m_idleTimer->start();
}

/// @brief 停止采集并清空缓存；不会解除播放器绑定。
void AudioSpectrumAnalyzer::stopCapture()
{
    if (!m_enabled)
        return;
    MVP_LOG_DEBUG(lcAudioSpectrum) << "停止频谱采集";
    m_enabled = false;
    m_idleTimer->stop();
    m_mono.clear();
    m_smoothed.fill(0.0f, SpectrumMath::kBandCount);
    m_format = QAudioFormat();
}

/// @brief 音频格式变化时重置缓存与节流时钟。
/// @param format 新的 PCM 格式（采样率/通道/样本类型）。
void AudioSpectrumAnalyzer::resetAnalysis(const QAudioFormat &format)
{
    MVP_LOG_DEBUG(lcAudioSpectrum) << "音频格式变化，重置频谱分析" << format.sampleRate()
                                   << format.channelCount();
    m_format = format;
    m_mono.clear();
    m_smoothed.fill(0.0f, SpectrumMath::kBandCount);
    m_frameClock.restart();
}

/// @brief 接收播放器解码后的 PCM，混成单声道并按 33ms 节流分析。
/// @param buffer Qt 提供的音频缓冲；无效 buffer 表示流结束。
/// @note 多声道取算术平均；调用 normalizedSampleValue 兼容 U8/S16/S32/F32。
///       每 33ms 最多分析一次，避免高采样率下 UI 线程被 FFT 拖慢。
void AudioSpectrumAnalyzer::onAudioBuffer(const QAudioBuffer &buffer)
{
    if (!m_enabled)
        return;
    if (!buffer.isValid()) {
        // 音频流结束时会收到空 buffer；停止旧窗口，避免把尾部数据继续分析。
        m_mono.clear();
        return;
    }
    if (buffer.frameCount() <= 0)
        return;

    const QAudioFormat format = buffer.format();
    if (!format.isValid() || format.sampleRate() <= 0 || format.channelCount() <= 0
        || format.bytesPerSample() <= 0 || format.bytesPerFrame() <= 0) {
        return;
    }
    if (format != m_format)
        resetAnalysis(format);

    const quint8 *data = buffer.constData<quint8>();
    if (data == nullptr)
        return;

    const int channels = format.channelCount();
    const int bytesPerSample = format.bytesPerSample();
    const int bytesPerFrame = format.bytesPerFrame();
    const qsizetype frames = buffer.frameCount();
    m_mono.reserve(m_mono.size() + int(frames));
    for (qsizetype frame = 0; frame < frames; ++frame) {
        const quint8 *sampleBase = data + frame * bytesPerFrame;
        float sum = 0.0f;
        for (int channel = 0; channel < channels; ++channel) {
            const float value =
                format.normalizedSampleValue(sampleBase + channel * bytesPerSample);
            sum += std::isfinite(value) ? value : 0.0f;
        }
        m_mono.append(sum / float(channels));
    }
    trimBuffer(m_mono);
    m_lastDataClock.restart();

    if (m_mono.size() < SpectrumMath::kFftSize || m_frameClock.elapsed() < 33)
        return;

    emitLevels(SpectrumMath::analyze(m_mono, format.sampleRate(),
                                     SpectrumMath::kBandCount));
    m_frameClock.restart();
}

/// @brief 播放器缓冲超过 150ms 没有新数据时，持续发送全零频段。
/// @note 避免界面把上一帧能量冻结成“还在播放”的假象；全零向量在构造时
///       预分配，空闲路径不产生新的堆分配。
void AudioSpectrumAnalyzer::emitIdleLevels()
{
    if (!m_enabled || m_lastDataClock.elapsed() < 150)
        return;
    // 播放器缓冲停顿时持续送 0，避免界面把上一帧能量冻结成“还在播放”。
    // m_silenceLevels 在构造时固定为 46 个 0，这里只复用，不重复分配。
    emitLevels(m_silenceLevels);
}

/// @brief 对原始频段做 attack/release 平滑后发给界面。
/// @param raw SpectrumMath::analyze() 返回的 0..1 原始能量。
/// @note 起音系数 0.45、回落系数 0.16：鼓点响应快，但不会逐帧乱跳。
void AudioSpectrumAnalyzer::emitLevels(const QVector<float> &raw)
{
    if (m_smoothed.size() != raw.size())
        m_smoothed = QVector<float>(raw.size(), 0.0f);
    for (int i = 0; i < m_smoothed.size(); ++i) {
        const float target = raw.at(i);
        // 起音快、回落慢：鼓点看得见，但不会每帧乱跳。
        const float factor = target > m_smoothed.at(i) ? 0.45f : 0.16f;
        m_smoothed[i] += (target - m_smoothed.at(i)) * factor;
    }
    emit levelsChanged(m_smoothed);
}

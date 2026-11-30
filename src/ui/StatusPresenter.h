#ifndef STATUSPRESENTER_H
#define STATUSPRESENTER_H

#include <QObject>
#include <QString>

class QLabel;
class QTimer;

/// 主窗口底部状态文字的分级呈现器。
/// @note 播放状态是底层文案，缓存进度是进行中任务，操作结果是短暂通知，
///       错误优先级最高；所有模块通过本类写状态，避免直接覆盖同一个 QLabel
///       后出现“一次性提示长期占位”或“进度把错误顶掉”。
class StatusPresenter : public QObject
{
public:
    enum class Level {
        Base,      ///< 持续播放状态：就绪 / 正在播放 / 已暂停
        Notice,    ///< 一次性操作结果，超时后回到底层状态
        Progress,  ///< HLS 缓存/下载等进行中任务，任务结束即让位
        Error      ///< 错误提示，可定时或保留到下一次状态切换
    };

    explicit StatusPresenter(QLabel *label, QObject *parent = nullptr);

    /// 更新底层播放状态；不会覆盖正在显示的通知、进度或错误。
    void setBase(const QString &text);
    /// 显示一次性通知；低优先级，进行中的进度会继续占住状态行。
    void showNotice(const QString &text, int timeoutMs = 4000);
    /// 显示进行中任务进度；进度期间通知不会抢占状态行。
    void showProgress(const QString &text);
    /// 结束进度；可同时显示一条完成通知，超时后回到底层状态。
    void finishProgress(const QString &text = QString(), int timeoutMs = 4000);
    /// 显示错误；timeoutMs <= 0 表示保留到 clearError() 或下一次错误。
    void showError(const QString &text, int timeoutMs = 0);
    /// 主动清除错误，让进度/通知/底层状态重新显示。
    void clearError();

    /// 当前实际显示的文字和级别，供回归测试核对优先级。
    QString visibleText() const;
    Level visibleLevel() const;

private:
    void refresh();
    void clearNotice();
    void clearErrorText();

    QLabel *m_label = nullptr;
    QTimer *m_noticeTimer = nullptr;
    QTimer *m_errorTimer = nullptr;
    QString m_baseText;
    QString m_noticeText;
    QString m_progressText;
    QString m_errorText;
    bool m_progressActive = false;
};

#endif // STATUSPRESENTER_H

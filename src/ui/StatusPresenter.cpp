/// @file StatusPresenter.cpp
/// @brief 主窗口状态文字的优先级调度：错误 > 进行中进度 > 一次性通知 > 播放状态。
#include "ui/StatusPresenter.h"

#include <QLabel>
#include <QTimer>

/// @brief 创建状态呈现器并接管标签的默认文字。
/// @param label 主窗口底部状态标签。
/// @param parent 父对象。
StatusPresenter::StatusPresenter(QLabel *label, QObject *parent)
    : QObject(parent)
    , m_label(label)
    , m_noticeTimer(new QTimer(this))
    , m_errorTimer(new QTimer(this))
{
    m_noticeTimer->setSingleShot(true);
    m_errorTimer->setSingleShot(true);
    connect(m_noticeTimer, &QTimer::timeout, this, &StatusPresenter::clearNotice);
    connect(m_errorTimer, &QTimer::timeout, this, &StatusPresenter::clearErrorText);

    if (m_label != nullptr)
        m_baseText = m_label->text();
    refresh();
}

/// @brief 更新底层状态；只在本层可见时立即改写标签。
void StatusPresenter::setBase(const QString &text)
{
    m_baseText = text;
    refresh();
}

/// @brief 显示一次性通知；重复调用会重置计时器。
void StatusPresenter::showNotice(const QString &text, int timeoutMs)
{
    m_noticeText = text;
    m_noticeTimer->stop();
    if (timeoutMs > 0 && !text.isEmpty())
        m_noticeTimer->start(timeoutMs);
    refresh();
}

/// @brief 显示进行中进度；进度期间一次性通知暂不显示。
void StatusPresenter::showProgress(const QString &text)
{
    m_progressText = text;
    m_progressActive = !text.isEmpty();
    refresh();
}

/// @brief 结束进行中进度，并按需显示完成通知。
void StatusPresenter::finishProgress(const QString &text, int timeoutMs)
{
    m_progressActive = false;
    m_progressText.clear();
    if (text.isEmpty()) {
        refresh();
        return;
    }
    showNotice(text, timeoutMs);
}

/// @brief 显示错误；默认保留到下一次错误被清除。
void StatusPresenter::showError(const QString &text, int timeoutMs)
{
    m_errorText = text;
    m_errorTimer->stop();
    if (timeoutMs > 0 && !text.isEmpty())
        m_errorTimer->start(timeoutMs);
    refresh();
}

/// @brief 清除错误，恢复进度/通知/底层状态中优先级最高的一项。
void StatusPresenter::clearError()
{
    clearErrorText();
}

/// @brief 当前实际显示文字。
QString StatusPresenter::visibleText() const
{
    return m_label != nullptr ? m_label->text() : QString();
}

/// @brief 当前实际显示级别；用于核对优先级是否符合预期。
StatusPresenter::Level StatusPresenter::visibleLevel() const
{
    if (!m_errorText.isEmpty())
        return Level::Error;
    if (m_progressActive && !m_progressText.isEmpty())
        return Level::Progress;
    if (!m_noticeText.isEmpty())
        return Level::Notice;
    return Level::Base;
}

/// @brief 按优先级选择一个文案写入标签。
void StatusPresenter::refresh()
{
    if (m_label == nullptr)
        return;

    QString text;
    switch (visibleLevel()) {
    case Level::Error:
        text = m_errorText;
        break;
    case Level::Progress:
        text = m_progressText;
        break;
    case Level::Notice:
        text = m_noticeText;
        break;
    case Level::Base:
    default:
        text = m_baseText;
        break;
    }
    m_label->setText(text);
    // 长缓存路径或错误原因会被标签宽度截断，悬停时仍能看到完整内容。
    m_label->setToolTip(text);
}

/// @brief 通知超时后清除，并让进度或底层状态重新显示。
void StatusPresenter::clearNotice()
{
    m_noticeText.clear();
    refresh();
}

/// @brief 错误超时后清除；进度/通知会自然回补。
void StatusPresenter::clearErrorText()
{
    m_errorText.clear();
    m_errorTimer->stop();
    refresh();
}

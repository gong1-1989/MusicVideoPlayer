#ifndef UPDATESESSION_H
#define UPDATESESSION_H

#include "update/UpdateController.h"

#include <QObject>
#include <QString>

class HttpClient;
class UpdateDownloader;

/// 应用级更新会话：检查与下载都挂在这里，生命周期跟随主窗口。
///
/// 设置页只是它的观察者。之前下载器由设置页控件持有，点“保存”关闭系统设置时
/// 对话框连同控件一起销毁，正在下载的更新包也随之被删掉，表现为“下载暂停”。
/// 现在下载器和更新助手启动逻辑都放在本会话里，关窗不影响下载，重新打开设置页
/// 会接着显示当前进度。
class UpdateSession : public QObject
{
    Q_OBJECT

public:
    explicit UpdateSession(HttpClient *http, QObject *parent = nullptr);
    ~UpdateSession() override;

    UpdateController *controller() const { return m_controller; }

    /// 是否有下载任务正在进行（含校验阶段）。
    bool isDownloading() const;
    /// 最近一次下载进度，供重新打开的设置页恢复显示。
    void lastDownloadProgress(qint64 *received, qint64 *total, qint64 *bytesPerSecond) const;

    void checkNow(bool honorSkippedVersion = false);

    /// 用最近一次检查到的清单开始下载。
    /// 返回 false 时 error 给出原因（无清单、缺更新助手、已在下载）。
    bool startDownload(QString *error = nullptr);
    void cancelDownload();

signals:
    void downloadStarted();
    void downloadProgress(qint64 received, qint64 total, qint64 bytesPerSecond);
    /// success=true 表示已下载并通过校验，且已成功启动更新助手（随后退出主程序）。
    void downloadFinished(bool success, const QString &path, const QString &error);

private:
    void handleDownloadFinished(bool success, const QString &path, const QString &error);

    HttpClient *m_http = nullptr;
    UpdateController *m_controller = nullptr;
    UpdateDownloader *m_downloader = nullptr;
    qint64 m_received = 0;
    qint64 m_total = 0;
    qint64 m_rate = 0;
};

#endif // UPDATESESSION_H

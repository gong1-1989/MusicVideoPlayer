#ifndef UPDATESERVICE_H
#define UPDATESERVICE_H

#include "update/UpdateManifest.h"

#include <QObject>
#include <QString>
#include <QStringList>

class HttpClient;
class QNetworkReply;

/// 只负责“拉取官方 latest.json 并解析”的网络层。
/// 下载安装包、文件替换和重启不在这里；这样检查更新可以独立测试，
/// 也不会把下载器的生命周期绑在设置页上。
class UpdateService : public QObject
{
    Q_OBJECT

public:
    explicit UpdateService(HttpClient *http, QObject *parent = nullptr);

    /// 按顺序尝试多个官方清单地址；第一个成功解析的清单即结果。
    /// 全部失败时只发一次 checkFinished(false, ...)。
    void check(const QStringList &manifestUrls, const QString &currentVersion);

signals:
    void checkFinished(bool success, bool updateAvailable,
                       const UpdateManifest &manifest, const QString &error);

private:
    void tryNext(const QStringList &manifestUrls, const QString &currentVersion,
                 int index, const QStringList &errors);

    HttpClient *m_http = nullptr;
    /// 每次 check() 递增；旧请求迟到时直接丢弃，避免连续点击“检查更新”
    /// 时后返回的旧结果覆盖新结果。
    int m_generation = 0;
};

#endif // UPDATESERVICE_H

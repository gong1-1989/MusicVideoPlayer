#ifndef UPDATEMANIFEST_H
#define UPDATEMANIFEST_H

#include <QDateTime>
#include <QList>
#include <QString>
#include <QUrl>
#include <QVersionNumber>

/// 更新清单里的安装包描述。
/// 所有下载地址必须是 HTTPS；镜像只提供同一份安装包的不同地址，
/// 不能携带自己的版本号或哈希来绕过官方清单。
struct UpdatePackage
{
    QUrl url;
    qint64 size = 0;
    qint64 installSize = 0;
    QString sha256;
    QString format;
    QList<QUrl> mirrors;
};

/// `latest.json` 的内存模型。
/// schema 固定为 mvp-update-v1；版本号只接受 1~3 段数字，避免
/// QVersionNumber 把 1.0.0-beta 当成 1.0.0 比较。
struct UpdateManifest
{
    QString schema;
    QString channel;
    QString version;
    QString minVersion;
    QDateTime publishedAt;
    QString notes;
    UpdatePackage package;

    /// 解析并严格校验清单。失败时 error 给出可展示的中文原因。
    bool parse(const QByteArray &json, QString *error = nullptr);

    /// 当前版本是否低于清单版本。currentVersion 非法时返回 false。
    bool isNewerThan(const QString &currentVersion, QString *error = nullptr) const;

    /// 官方包地址 + 清单内镜像，按出现顺序去重。
    QList<QUrl> downloadUrls() const;

    /// 判断另一份清单是否描述同一个发布：版本、包大小和 SHA-256 必须完全一致。
    /// 用户镜像清单只有通过这项校验，才能提供安装包下载地址。
    bool sameReleaseAs(const UpdateManifest &other) const;

    /// 把 "v1.0.0" / "1.0" 统一成 QVersionNumber；只接受 1~3 段数字。
    static bool parseVersion(const QString &text, QVersionNumber *version,
                             QString *error = nullptr);

    /// 更新包/清单只允许 HTTPS，避免明文下载被中间人替换。
    static bool isSecureUrl(const QUrl &url);
};

Q_DECLARE_METATYPE(UpdateManifest)

#endif // UPDATEMANIFEST_H

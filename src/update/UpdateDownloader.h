#ifndef UPDATE_DOWNLOADER_H
#define UPDATE_DOWNLOADER_H

#include "update/UpdateManifest.h"

#include <QCryptographicHash>
#include <QFile>
#include <QObject>
#include <QString>
#include <QStringList>

class HttpClient;
class QNetworkReply;
class QUrl;

/// 安装包下载器：按官方包地址、清单镜像、用户镜像清单的顺序尝试，
/// 支持 Range 断点续传、边下边算 SHA-256、磁盘空间预检和取消。
///
/// 用户镜像清单只用于找同一版本的安装包地址；下载前会要求版本、大小和
/// SHA-256 与官方清单完全一致，不能成为新的信任根。
class UpdateDownloader : public QObject
{
    Q_OBJECT

public:
    enum class State {
        Idle,
        Resolving,
        Downloading,
        Verifying,
        Ready,
        Failed,
        Cancelled
    };
    Q_ENUM(State)

    explicit UpdateDownloader(HttpClient *http, QObject *parent = nullptr);
    ~UpdateDownloader() override;

    /// 开始下载。mirrorManifestUrls 是用户在设置页登记的镜像清单地址。
    void start(const UpdateManifest &official, const QStringList &mirrorManifestUrls);
    void cancel();

    State state() const { return m_state; }
    QString localPath() const { return m_localPath; }
    QString errorString() const { return m_error; }

signals:
    void stateChanged(UpdateDownloader::State state);
    void progress(qint64 received, qint64 total);
    /// success=false 时 error 一定非空；用户主动取消也会走这里。
    void finished(bool success, const QString &path, const QString &error);

private:
    void setState(State state);
    void tryNextSource();
    void resolveNextMirror();
    void startCandidate(const QUrl &url);
    void handleReply(QNetworkReply *reply, qint64 offset);
    void writeAvailable();
    void finishCurrentReply();
    void failCurrentSource(const QString &reason);
    void completeVerification();
    bool verifyLocalPackage();
    void resetPartFile();
    bool preparePartFile(qint64 offset, QString *error);
    bool checkDiskSpace(qint64 remaining, QString *error) const;
    void closeReply();

    HttpClient *m_http = nullptr;
    UpdateManifest m_official;
    QStringList m_candidates;
    QStringList m_mirrorManifestUrls;
    int m_sourceIndex = 0;
    int m_mirrorIndex = 0;
    State m_state = State::Idle;
    QString m_error;
    QStringList m_failures;
    QString m_partPath;
    QString m_localPath;
    QString m_directory;
    qint64 m_expectedSize = 0;
    qint64 m_received = 0;
    QFile m_file;
    QCryptographicHash m_hash {QCryptographicHash::Sha256};
    QNetworkReply *m_reply = nullptr;
    bool m_finishing = false;
};

#endif // UPDATE_DOWNLOADER_H

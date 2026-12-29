/// @file test_integration.cpp
/// @brief 跨模块集成测试：本地 HTTP 服务、HLS 播放列表改写、流代理、下载、
///        缓存、歌词与搜索源的真实交互（不依赖外网，除非用例显式联网）。
#include "audio/AudioSpectrumAnalyzer.h"
#include "audio/SpectrumMath.h"
#include "cache/HlsCacheBuilder.h"
#include "cache/HlsCacheCoordinator.h"
#include "cache/HlsCacheManifest.h"
#include "cache/LyricsCache.h"
#include "cache/MediaCache.h"
#include "core/PlaybackController.h"
#include "core/PlaylistModel.h"
#include "download/DownloadManager.h"
#include "download/DownloadTask.h"
#include "download/MediaRemux.h"
#include "lyrics/LyricsService.h"
#include "media/MediaItem.h"
#include "net/ConfigSearchProvider.h"
#include "net/ExternalSearchProvider.h"
#include "net/HttpClient.h"
#include "net/MaccmsWebProvider.h"
#include "net/MediaPageResolver.h"
#include "net/NetLimits.h"
#include "net/SearchCoordinator.h"
#include "net/SourceConfig.h"
#include "net/SourceRegistry.h"
#include "settings/AppSettings.h"
#include "storage/StoragePaths.h"
#include "stream/HlsPlaylist.h"
#include "stream/StreamProxy.h"
#include "util/HeaderPolicy.h"

#include <QAudioBuffer>
#include <QAudioFormat>
#include <QDir>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLoggingCategory>
#include <QMediaPlayer>
#include <QNetworkReply>
#include <QProcess>
#include <QSaveFile>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrl>

#include <functional>

namespace {

QByteArray reasonPhrase(int status)
{
    switch (status) {
    case 200:
        return "OK";
    case 206:
        return "Partial Content";
    case 302:
        return "Found";
    case 404:
        return "Not Found";
    default:
        return "Error";
    }
}

/// 本地 HTTP 服务：记录请求头，允许每个用例决定响应内容和延迟。
/// 用真实 QTcpServer 而不是桩对象，才能验证 QNetworkAccessManager 实际发出/跟随的内容。
class LocalHttpServer : public QTcpServer
{
public:
    struct Request
    {
        QByteArray method;
        QByteArray path;
        QHash<QByteArray, QByteArray> headers;
    };

    QVector<Request> requests;
    int disconnects = 0;
    std::function<void(const Request &, QTcpSocket *)> handler;

    bool start()
    {
        if (!listen(QHostAddress::Any, 0))
            return false;
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (hasPendingConnections()) {
                QTcpSocket *socket = nextPendingConnection();
                connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                    ++disconnects;
                    m_buffers.remove(socket);
                    socket->deleteLater();
                });
                connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                    QByteArray &buffer = m_buffers[socket];
                    buffer += socket->readAll();
                    const int end = buffer.indexOf("\r\n\r\n");
                    if (end < 0)
                        return;

                    Request request;
                    const QByteArray head = buffer.left(end);
                    const QList<QByteArray> lines = head.split('\n');
                    if (!lines.isEmpty()) {
                        const QList<QByteArray> parts = lines.first().trimmed().split(' ');
                        if (parts.size() >= 2) {
                            request.method = parts.at(0);
                            request.path = parts.at(1);
                        }
                    }
                    for (int i = 1; i < lines.size(); ++i) {
                        const QByteArray line = lines.at(i).trimmed();
                        const int colon = line.indexOf(':');
                        if (colon <= 0)
                            continue;
                        request.headers.insert(line.left(colon).toLower(),
                                               line.mid(colon + 1).trimmed());
                    }

                    buffer.clear();
                    requests.append(request);
                    if (handler)
                        handler(request, socket);
                    else
                        respond(socket, 404, {}, "text/plain");
                });
            }
        });
        return true;
    }

    QUrl url(const QString &path) const
    {
        return QUrl(QStringLiteral("http://127.0.0.1:%1%2")
                        .arg(serverPort())
                        .arg(path));
    }

    QUrl urlAt(const QString &host, const QString &path) const
    {
        return QUrl(QStringLiteral("http://%1:%2%3")
                        .arg(host)
                        .arg(serverPort())
                        .arg(path));
    }

    static void respond(QTcpSocket *socket, int status, const QByteArray &body,
                        const QByteArray &contentType, qint64 declaredLength = -1,
                        const QByteArray &extraHeaders = {}, int delayMs = 0)
    {
        auto send = [socket, status, body, contentType, declaredLength, extraHeaders] {
            if (socket == nullptr || socket->state() == QAbstractSocket::UnconnectedState) {
                if (socket != nullptr)
                    socket->deleteLater();
                return;
            }
            const qint64 length = declaredLength >= 0 ? declaredLength : body.size();
            QByteArray head = "HTTP/1.1 " + QByteArray::number(status) + ' '
                              + reasonPhrase(status) + "\r\n";
            head += "Content-Type: " + contentType + "\r\n";
            head += "Content-Length: " + QByteArray::number(length) + "\r\n";
            head += "Connection: close\r\n";
            head += extraHeaders;
            if (!head.endsWith("\r\n"))
                head += "\r\n";
            head += "\r\n";
            socket->write(head);
            socket->write(body);
            socket->disconnectFromHost();
        };

        if (delayMs > 0)
            QTimer::singleShot(delayMs, socket, send);
        else
            send();
    }

private:
    QHash<QTcpSocket *, QByteArray> m_buffers;
};

SourceConfig makeSource(const QUrl &url, int timeoutMs = 0)
{
    SourceConfig config;
    config.id = QStringLiteral("local_test");
    config.name = QStringLiteral("本地测试源");
    config.kind = QStringLiteral("config");
    config.mediaType = MediaType::Music;
    config.urlTemplate = url.toString();
    config.itemsPath = QStringLiteral("items");
    config.fields.insert(QStringLiteral("title"), QStringLiteral("title"));
    config.fields.insert(QStringLiteral("streamUrl"), QStringLiteral("url"));
    config.timeoutMs = timeoutMs;
    return config;
}

QByteArray validSearchJson()
{
    return QByteArrayLiteral(
        "{\"items\":[{\"title\":\"本地歌曲\",\"url\":\"http://example.com/a.mp3\"}]}");
}

int countFullRequests(const LocalHttpServer &server)
{
    int total = 0;
    for (const LocalHttpServer::Request &request : server.requests) {
        if (request.headers.value("range").isEmpty())
            ++total;
    }
    return total;
}

QList<QByteArray> g_logMessages;

void captureMessages(QtMsgType, const QMessageLogContext &, const QString &message)
{
    g_logMessages.append(message.toUtf8());
}

} // namespace

class IntegrationTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanupTestCase();

    void redirectStripsSecretsAcrossHost();
    void getRedirectStripsSecretsAcrossHost();
    void explicitRefererQueryIsStripped();
    void invalidRefererHeaderIsDropped();
    void redirectKeepsAuthorizationOnSameHost();
    void downloadReportsHttp404WithoutFile();
    void downloadRejectsHtmlMasqueradingAsMedia();
    void downloadAcceptsMediaContentTypeParameters();
    void downloadFailsOnShortContentLength();
    void downloadStopsAtInjectedByteLimit();
    void downloadRejectsShortHlsSegmentRange();
    void downloadRetriesTransientHlsSegmentErrors();
    void downloadTaskUsesMappedProxyDespitePublicOrigin();
    void downloadManagerRoutesHlsSegmentsThroughProxy();
    void downloadManagerComposesDualTracksWithoutCacheBody();
    void hlsCacheBuilderUsesActualFallbackSource();
    void downloadResumesFromPartialFileWithRange();
    void downloadRestartsAfterUnsatisfiedRangeTotalMismatch();
    void downloadHlsExitCheckpointsAtCompletedSegmentBoundary();
    void downloadCancelLeavesExistingFinalFile();
    void downloadManagerKeepsExistingFinalFile();
    void downloadManagerSameNameGetsDistinctFiles();
    void downloadManagerImportsCompleteCache();
    void downloadManagerImportsCompleteCacheDirectly();
    void downloadManagerCleansPreexistingCacheWithoutSeed();
    void downloadManagerStagesMusicAndReusesPlaybackCache();
    void downloadManagerPausesAndResumesMusic();
    void downloadManagerPublishesAcrossVolumes();
    void downloadManagerRemovesLegacyDownloadCache();
    void downloadManagerMigratesLegacyStaging();
    void downloadManagerKeepsPendingCleanupRecord();
    void downloadManagerKeepsRecordWhenPendingCacheCleanupFails();
    void downloadManagerDropsUnmanagedCleanupPath();
    void downloadManagerStateTrimKeepsResumableArtifacts();
    void downloadHlsMergesAndRemuxes();
    void hlsCacheBuilderProducesSuffixlessMp4();
    void hlsCacheBuilderRemovesLegacySharedTrackOnStart();
    void hlsCacheBuilderCleansRejectedTrackFiles();
    void hlsCacheBuilderDropsPreloadIndexForEncryptedMediaList();
    void hlsCacheBuilderResumesAfterExit();
    void hlsCacheBuilderSuspendsForDownloadAndResumes();
    void hlsCacheBuilderPreservesResumeOnTrackFailure();
    void hlsCacheBuilderRejectsStaleCompletedTrack();
    void downloadManagerReusesPlaybackCacheThroughStaging();
    void downloadManagerSeedCopyResumesFromPartial();
    void hlsCacheCoordinatorPlaybackPreemptsDownload();
    void hlsCacheCoordinatorRunsNextAfterFailure();
    void hlsCacheCoordinatorShutdownDropsPending();
    /// 构建器拒绝（非 HLS 地址）必须回 requestRejected，且不卡住后续请求。
    void hlsCacheCoordinatorRejectsUncacheableRequest();
    void audioSpectrumAnalyzerEmitsLevelsAndIdleSilence();
    void hlsCacheBuilderMergesSingleFileAudio();
    void hlsCacheBuilderKeepsTrackPathsDistinct();
    void mediaCacheRemovesHashedFallback();
    void mediaCacheRemovalSkipsOtherPartial();
    void mediaCacheManagedPathIgnoresWindowsCase();
    void hlsCacheBuilderFollowsRealAppleStream();
    void lyricsServiceCachesOnlinePayload();
    void mediaRemuxConvertsTsToMp4();
    void downloadTaskAllowsVodWithoutEndList();
    void downloadTaskRequiresConsentWithoutVod();
    void downloadManagerForcesSnapshotOnlyAfterConsent();
    void streamProxyPreservesEncodedSegmentQuery();
    void streamProxyServesFirstSegmentOfLongPlaylist();
    void streamProxyDeduplicatesConcurrentHlsSegments();
    /// 播放器中途断开连接不能拖垮代理，也不能留下不可用的半条缓存。
    void streamProxySurvivesClientDisconnect();
    void streamProxyRetriesAfterFailedSegmentCache();
    void streamProxyRetriesOnlyFailedRange();
    void streamProxyReleaseCacheFileClosesEntry();
    void searchTimeoutAbortsProvider();
    void searchEmptyResultRetriesWithShorterKeyword();
    void maccmsAbortClosesInflightRequest();
    void maccmsAcceptsDirectTsStream();
    /// 模板自定的 pretty 详情/播放路径必须能走进链路（语料实测的主流形态）。
    void maccmsPrettyDetailAndPlayPaths();
    /// 只有 /index.php/vod/search.html 能搜的站点必须命中（新加的搜索策略）。
    void maccmsIndexPhpSearchRoute();
    void maccmsHomeFormBecomesFirstSearch();
    void maccmsProbesSuffixlessDirectMedia();
    void maccmsLateSuggestDoesNotPolluteNextSearch();
    void externalAbortKillsProcessWithoutFinish();
    void externalProviderScopesCookieToConfiguredOrigin();
    void externalProviderHonorsLimit();
    void configSearchEmitsPartialBeforeFinal();
    void searchJsonOverLimitFails();
    void responseLimitAbortsInflight();
    void responseLimitOnHttpErrorKeepsStatus();
    void requestLogsRedactQuerySecrets();
    void downloadLimitSettingClampsAndPersists();
    void windowsIntegrationSettingsPersist();
    void downloadDirSettingPersistsInAppJson();
    void videoPositionRestoredAfterSwitch();
    void pageResolutionDoesNotReviveStoppedOrSwitchedPlayback();
    void pageResolutionCacheInvalidatesOnDemand();
    void downloadQueueReorderBatchAndSpeedLimit();
    void downloadQueuePauseFreezesQueuedTasks();

private:
    QTemporaryDir m_tempDir;
};

void IntegrationTest::initTestCase()
{
    QVERIFY(m_tempDir.isValid());
    QCoreApplication::setOrganizationName(QStringLiteral("MusicVideoPlayerTest"));
    QCoreApplication::setApplicationName(QStringLiteral("MusicVideoPlayerIntegrationTest"));
    QStandardPaths::setTestModeEnabled(true);
    qputenv("MVP_DATA_DIR", m_tempDir.path().toUtf8());
    QVERIFY(QDir(StoragePaths::dataDir()).exists()
            || QDir().mkpath(StoragePaths::dataDir()));
    QLoggingCategory::setFilterRules(QStringLiteral("mvp.*=true"));
}

void IntegrationTest::init()
{
    QVERIFY(QDir(StoragePaths::dataDir()).removeRecursively());
    QVERIFY(QDir().mkpath(StoragePaths::dataDir()));
}

void IntegrationTest::cleanupTestCase()
{
    QStandardPaths::setTestModeEnabled(false);
    qunsetenv("MVP_DATA_DIR");
}

void IntegrationTest::redirectStripsSecretsAcrossHost()
{
    LocalHttpServer first;
    LocalHttpServer second;
    QVERIFY(first.start());
    QVERIFY(second.start());

    const QString target = second.urlAt(QStringLiteral("127.0.0.2"),
                                        QStringLiteral("/final")).toString();
    first.handler = [target](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 302, {}, "text/plain", 0,
                                 "Location: " + target.toUtf8() + "\r\n");
    };
    second.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, "ok", "text/plain");
    };

    HttpClient http;
    QHash<QString, QString> headers;
    headers.insert(QStringLiteral("Referer"), first.url(QStringLiteral("/")).toString());
    headers.insert(QStringLiteral("Cookie"), QStringLiteral("sid=secret-cookie"));
    headers.insert(QStringLiteral("Authorization"), QStringLiteral("Bearer secret-token"));
    headers.insert(QStringLiteral("X-Source-Session"), QStringLiteral("session-keep"));

    bool done = false;
    http.fetch(first.url(QStringLiteral("/start")), {}, headers,
               [&done](QNetworkReply *reply) {
                   if (reply != nullptr)
                       reply->deleteLater();
                   done = true;
               });

    QTRY_VERIFY_WITH_TIMEOUT(done, 5000);
    QCOMPARE(second.requests.size(), 1);
    const auto &request = second.requests.first();
    QVERIFY(!request.headers.contains("cookie"));
    QVERIFY(!request.headers.contains("authorization"));
    QVERIFY(!request.headers.contains("x-source-session"));
}

void IntegrationTest::getRedirectStripsSecretsAcrossHost()
{
    LocalHttpServer first;
    LocalHttpServer second;
    QVERIFY(first.start());
    QVERIFY(second.start());

    const QString target = second.urlAt(QStringLiteral("127.0.0.2"),
                                        QStringLiteral("/final")).toString();
    first.handler = [target](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 302, {}, "text/plain", 0,
                                 "Location: " + target.toUtf8() + "\r\n");
    };
    second.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, "ok", "text/plain");
    };

    HttpClient http;
    QHash<QString, QString> headers;
    headers.insert(QStringLiteral("Referer"), first.url(QStringLiteral("/")).toString());
    headers.insert(QStringLiteral("Cookie"), QStringLiteral("sid=secret-cookie"));
    headers.insert(QStringLiteral("Authorization"), QStringLiteral("Bearer secret-token"));
    headers.insert(QStringLiteral("X-Api-Key"), QStringLiteral("sk-secret"));

    QNetworkReply *reply = http.get(first.url(QStringLiteral("/start")), {}, headers);
    QVERIFY(reply != nullptr);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    QVERIFY(finished.wait(5000));
    QCOMPARE(reply->error(), QNetworkReply::InsecureRedirectError);
    reply->deleteLater();

    // get() 使用 SameOriginRedirectPolicy：跨 host 302 直接拒绝，
    // 不把 Cookie/Authorization 交给第三方；同 host 跳转仍可跟随。
    QCOMPARE(second.requests.size(), 0);
}

void IntegrationTest::explicitRefererQueryIsStripped()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, "ok", "text/plain");
    };

    HttpClient http;
    QHash<QString, QString> headers;
    headers.insert(QStringLiteral("Referer"),
                   server.url(QStringLiteral("/search?api_key=secret&q=1")).toString());
    QNetworkReply *reply = http.get(server.url(QStringLiteral("/media")), {}, headers);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    QVERIFY(finished.wait(5000));
    QCOMPARE(reply->error(), QNetworkReply::NoError);
    reply->deleteLater();

    QCOMPARE(server.requests.size(), 1);
    const QByteArray referer = server.requests.first().headers.value("referer");
    QVERIFY(!referer.contains("api_key"));
    QVERIFY(!referer.contains("secret"));
    QVERIFY(referer.contains("/search"));
}

void IntegrationTest::invalidRefererHeaderIsDropped()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, "ok", "text/plain");
    };

    HttpClient http;
    QHash<QString, QString> headers;
    // 相对 Referer 无法压缩成 scheme+host；必须整头丢弃，不能把带签名的
    // 原始值 fail-open 发出去。
    headers.insert(QStringLiteral("Referer"),
                   QStringLiteral("/redirect?token=SECRET&expire=1"));
    QNetworkReply *reply = http.get(server.url(QStringLiteral("/media")), {}, headers);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    QVERIFY(finished.wait(5000));
    reply->deleteLater();

    QCOMPARE(server.requests.size(), 1);
    const QByteArray referer = server.requests.first().headers.value("referer");
    QVERIFY2(referer.isEmpty(), referer.constData());
}

void IntegrationTest::redirectKeepsAuthorizationOnSameHost()
{
    LocalHttpServer server;
    QVERIFY(server.start());

    const QString target = server.url(QStringLiteral("/final")).toString();
    server.handler = [target](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path.startsWith("/final")) {
            LocalHttpServer::respond(socket, 200, "ok", "text/plain");
            return;
        }
        LocalHttpServer::respond(socket, 302, {}, "text/plain", 0,
                                 "Location: " + target.toUtf8() + "\r\n");
    };

    HttpClient http;
    QHash<QString, QString> headers;
    headers.insert(QStringLiteral("Referer"), server.url(QStringLiteral("/")).toString());
    headers.insert(QStringLiteral("Authorization"), QStringLiteral("Bearer same-host-token"));

    bool done = false;
    http.fetch(server.url(QStringLiteral("/start")), {}, headers,
               [&done](QNetworkReply *reply) {
                   if (reply != nullptr)
                       reply->deleteLater();
                   done = true;
               });

    QTRY_VERIFY_WITH_TIMEOUT(done, 5000);
    QCOMPARE(server.requests.size(), 2);
    QCOMPARE(server.requests.last().headers.value("authorization"),
             QByteArray("Bearer same-host-token"));
}

void IntegrationTest::downloadReportsHttp404WithoutFile()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 404, "missing", "text/plain");
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("missing.mp3"));
    QFile::remove(path);
    DownloadTask *task = DownloadTask::start(&http, server.url(QStringLiteral("/a.mp3")), path);

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 5000);
    QCOMPARE(succeeded.count(), 0);
    QCOMPARE(failed.count(), 1);
    QVERIFY(failed.first().first().toString().contains(QStringLiteral("404")));
    QVERIFY(!QFile::exists(path));
}

void IntegrationTest::downloadRejectsHtmlMasqueradingAsMedia()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, "<html>not media</html>", "text/html");
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("fake.mp3"));
    QFile::remove(path);
    DownloadTask *task = DownloadTask::start(&http, server.url(QStringLiteral("/fake.mp3")), path);

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 5000);
    QCOMPARE(succeeded.count(), 0);
    QCOMPARE(failed.count(), 1);
    QVERIFY(!QFile::exists(path));
}

void IntegrationTest::downloadAcceptsMediaContentTypeParameters()
{
    // application/mp4; codecs=... 是合法 MP4 响应；旧实现按整串精确比较，
    // 会把带参数的容器类型当成网页数据直接拒绝。
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray payload("mp4-payload");
    server.handler = [payload](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, payload,
                                 "application/mp4; codecs=avc1.42E01E", payload.size());
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("codec-params.mp4"));
    QFile::remove(path);
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/codec-params.mp4")), path);

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 5000);
    QCOMPARE(failed.count(), 0);
    QCOMPARE(succeeded.count(), 1);
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), payload);
}

void IntegrationTest::downloadFailsOnShortContentLength()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        // 声明 200 字节，只给 100 字节就断开，模拟 CDN 截断。
        LocalHttpServer::respond(socket, 200, QByteArray(100, 'x'), "audio/mpeg", 200);
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("truncated.mp3"));
    QFile::remove(path);
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/truncated.mp3")), path);

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 5000);
    QCOMPARE(succeeded.count(), 0);
    QCOMPARE(failed.count(), 1);
    QVERIFY(!QFile::exists(path));
}

void IntegrationTest::downloadStopsAtInjectedByteLimit()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, QByteArray(4096, 'x'), "audio/mpeg");
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("too-big.mp3"));
    QFile::remove(path);
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/big.mp3")), path);
    task->setMaxBytes(1024);

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 5000);
    QCOMPARE(succeeded.count(), 0);
    QCOMPARE(failed.count(), 1);
    QVERIFY(failed.first().first().toString().contains(QStringLiteral("上限")));
    QVERIFY(!QFile::exists(path));
}

void IntegrationTest::downloadRejectsShortHlsSegmentRange()
{
    LocalHttpServer server;
    QVERIFY(server.start());

    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "#EXT-X-BYTERANGE:100@0\n"
        "seg.ts\n"
        "#EXT-X-ENDLIST\n";

    server.handler = [playlist](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path.startsWith("/hls/list.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
            return;
        }
        // 期望 100 字节，实际只给 50 字节且 Range 声明完整，触发分片长度校验。
        LocalHttpServer::respond(socket, 206, QByteArray(50, 's'), "video/mp2t", 50,
                                 "Content-Range: bytes 0-99/200\r\n");
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("short-list.m3u8"));
    QFile::remove(path);
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/hls/list.m3u8")), path);

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 6000);
    QCOMPARE(succeeded.count(), 0);
    QCOMPARE(failed.count(), 1);
    QVERIFY(failed.first().first().toString().contains(QStringLiteral("分片长度不完整")));
    QVERIFY(!QFile::exists(m_tempDir.filePath(QStringLiteral("short-list.ts"))));
}

void IntegrationTest::downloadRetriesTransientHlsSegmentErrors()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray segmentBytes(512, 'r');
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXT-X-ENDLIST\n";
    int segmentAttempts = 0;
    server.handler = [&, playlist, segmentBytes](const LocalHttpServer::Request &request,
                                                 QTcpSocket *socket) {
        if (request.path == QStringLiteral("/hls/retry/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
            return;
        }
        if (request.path == QStringLiteral("/hls/retry/seg0.ts")) {
            ++segmentAttempts;
            // 前两次模拟上游 CDN 的瞬时 502；第三次恢复，缓存任务应继续
            // 而不是像旧实现那样直接终止整条轨道。
            if (segmentAttempts <= 2) {
                LocalHttpServer::respond(socket, 502, "bad gateway", "text/plain");
                return;
            }
            LocalHttpServer::respond(socket, 200, segmentBytes, "video/mp2t");
            return;
        }
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("retry-segment.mp4"));
    QFile::remove(path);
    QFile::remove(m_tempDir.filePath(QStringLiteral("retry-segment.ts")));
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/hls/retry/index.m3u8")), path);
    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 8000);

    QCOMPARE(failed.count(), 0);
    QCOMPARE(succeeded.count(), 1);
    QCOMPARE(segmentAttempts, 3);
    QFile result(succeeded.first().first().toString());
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.readAll(), segmentBytes);
}

void IntegrationTest::downloadTaskUsesMappedProxyDespitePublicOrigin()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray segmentBytes(512, 'p');
    // 分片地址故意写成公网主机，实际请求由 mapper 改到本机代理；这正是
    // 播放缓存链路的形式。旧实现会用公网源站再校验代理地址并直接拒绝。
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "https://cdn.example.com/seg0.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist, segmentBytes](const LocalHttpServer::Request &request,
                                               QTcpSocket *socket) {
        if (request.path == QStringLiteral("/hls/mapped.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/segment.ts")) {
            LocalHttpServer::respond(socket, 200, segmentBytes, "video/mp2t");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("mapped-proxy.mp4"));
    QFile::remove(path);
    QFile::remove(m_tempDir.filePath(QStringLiteral("mapped-proxy.ts")));
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/hls/mapped.m3u8")), path);
    QVERIFY(task != nullptr);
    task->setHlsSegmentUrlMapper(
        [url = server.url(QStringLiteral("/segment.ts"))](const QUrl &) { return url; });
    // 播放列表先按本机地址正常解析；解析完成后切换到公网源站，复现
    // “播放列表公网、分片被映射到本机代理”的校验路径。
    connect(task, &DownloadTask::playlistFingerprint, task, [task](const QString &) {
        task->setOriginUrl(QUrl(QStringLiteral("https://cdn.example.com/")));
    });

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 6000);
    QVERIFY2(failed.count() == 0, qPrintable(failed.isEmpty()
                                                 ? QString()
                                                 : failed.first().first().toString()));
    QCOMPARE(succeeded.count(), 1);
    const QString completed = succeeded.first().first().toString();
    QFile result(completed);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.readAll(), segmentBytes);
    QVERIFY(server.requests.size() >= 2);
}

void IntegrationTest::downloadManagerRoutesHlsSegmentsThroughProxy()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过下载管理器 HLS 代理回归");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString sourceTs = m_tempDir.filePath(QStringLiteral("manager-proxy-source.ts"));
    QFile::remove(sourceTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-t"), QStringLiteral("1"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-an"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), sourceTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QFile tsFile(sourceTs);
    QVERIFY(tsFile.open(QIODevice::ReadOnly));
    const QByteArray tsBytes = tsFile.readAll();
    QVERIFY(tsBytes.size() > 1024);

    LocalHttpServer server;
    QVERIFY(server.start());
    // 分片地址故意写成不可达公网主机；只有 DownloadManager 真的把分片
    // 交给流转代理，下载才可能成功。直连会直接失败。
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "https://cdn.example.com/seg0.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist, tsBytes](const LocalHttpServer::Request &request,
                                         QTcpSocket *socket) {
        if (request.path == QStringLiteral("/hls/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/hls/seg0.ts")) {
            LocalHttpServer::respond(socket, 200, tsBytes, "video/mp2t");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    StreamProxy proxy;
    QVERIFY(proxy.start());

    HttpClient http;
    DownloadManager manager(&http);
    int mapperCalls = 0;
    QString mapperIdentity;
    manager.setHlsProxyUrlResolver(
        [&mapperCalls, &mapperIdentity, &proxy,
         &server](const QUrl &, const QHash<QString, QString> &headers,
                  const QString &cachePath, const QString &cacheIdentity,
                  const QUrl &sourceOrigin) {
            ++mapperCalls;
            mapperIdentity = cacheIdentity;
            return proxy.proxyUrlFor(server.url(QStringLiteral("/hls/seg0.ts")), headers,
                                     cachePath, cacheIdentity, sourceOrigin);
        });

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("下载代理回归");
    item.url = server.url(QStringLiteral("/hls/index.m3u8"));
    item.online = true;
    MediaCache::removeForItem(item);

    const QString target = m_tempDir.filePath(QStringLiteral("manager-proxy.mp4"));
    QFile::remove(target);
    QSignalSpy completed(&manager, &DownloadManager::jobCompleted);
    const QString id = manager.enqueue(item, item.url, {}, target, true,
                                       NetLimits::kDownloadBytes);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 30000);
    QVERIFY2(mapperCalls > 0, "下载任务没有把 HLS 分片交给流转代理");
    // identity 必须与 HlsCacheBuilder 写在缓存元数据里的身份一致，代理才能
    // 命中同一份分片缓存，而不是按任务 id 再建一套。
    QCOMPARE(mapperIdentity, MediaCache::cacheIdentity(item));

    int segmentRequests = 0;
    for (const LocalHttpServer::Request &request : server.requests) {
        if (request.path == QStringLiteral("/hls/seg0.ts"))
            ++segmentRequests;
    }
    QVERIFY(segmentRequests > 0);

    const QString saved = completed.first().at(1).toString();
    QFile result(saved);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QVERIFY(result.size() > 0);
    // 新链路只缓存两轨，下载文件由轨道直接合成，不能再生成 media-cache 正文。
    QVERIFY(MediaCache::completeFileForItem(item).isEmpty());

    manager.shutdownForExit();
    proxy.shutdown();
    MediaCache::removeForItem(item);
}

void IntegrationTest::downloadManagerComposesDualTracksWithoutCacheBody()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过双轨下载合成回归");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString videoTs = m_tempDir.filePath(QStringLiteral("download-dual-video.ts"));
    const QString audioTs = m_tempDir.filePath(QStringLiteral("download-dual-audio.ts"));
    QFile::remove(videoTs);
    QFile::remove(audioTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-t"), QStringLiteral("1"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-an"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), videoTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("1"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-vn"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), audioTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);

    QFile videoFile(videoTs);
    QFile audioFile(audioTs);
    QVERIFY(videoFile.open(QIODevice::ReadOnly));
    QVERIFY(audioFile.open(QIODevice::ReadOnly));
    const QByteArray videoBody = videoFile.readAll();
    const QByteArray audioBody = audioFile.readAll();

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray master =
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud1\",NAME=\"A\",DEFAULT=YES,"
        "URI=\"audio.m3u8\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2500000,RESOLUTION=160x90,CODECS=\"mp2v\","
        "AUDIO=\"aud1\"\n"
        "video.m3u8\n";
    const QByteArray videoPlaylist =
        "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
        "#EXTINF:1.0,\nvideo-seg.ts\n#EXT-X-ENDLIST\n";
    const QByteArray audioPlaylist =
        "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
        "#EXTINF:1.0,\naudio-seg.ts\n#EXT-X-ENDLIST\n";
    server.handler = [videoBody, audioBody, master, videoPlaylist, audioPlaylist](
                         const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QStringLiteral("/download-dual/master.m3u8"))
            LocalHttpServer::respond(socket, 200, master, "application/vnd.apple.mpegurl");
        else if (request.path == QStringLiteral("/download-dual/video.m3u8"))
            LocalHttpServer::respond(socket, 200, videoPlaylist,
                                     "application/vnd.apple.mpegurl");
        else if (request.path == QStringLiteral("/download-dual/audio.m3u8"))
            LocalHttpServer::respond(socket, 200, audioPlaylist,
                                     "application/vnd.apple.mpegurl");
        else if (request.path == QStringLiteral("/download-dual/video-seg.ts"))
            LocalHttpServer::respond(socket, 200, videoBody, "video/mp2t");
        else if (request.path == QStringLiteral("/download-dual/audio-seg.ts"))
            LocalHttpServer::respond(socket, 200, audioBody, "video/mp2t");
        else
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("双轨下载合成测试");
    item.url = server.url(QStringLiteral("/download-dual/master.m3u8"));
    item.online = true;
    MediaCache::removeForItem(item);

    AppSettings::setRemovePlaybackCacheAfterDownload(false);
    const QString target = m_tempDir.filePath(QStringLiteral("download-dual.mp4"));
    QFile::remove(target);

    HttpClient http;
    DownloadManager manager(&http);
    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted, &manager,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });
    const QString id = manager.enqueue(item, item.url, {}, target, true,
                                       NetLimits::kDownloadBytes);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 40000);

    const QString saved = completed.first();
    QVERIFY(QFileInfo(saved).size() > 0);
    QProcess probe;
    probe.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-i"), saved,
                         QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")});
    QVERIFY(probe.waitForFinished(30000));
    const QString probeLog = QString::fromUtf8(probe.readAllStandardError());
    QVERIFY2(probe.exitCode() == 0, qPrintable(probeLog));
    QVERIFY2(probeLog.contains(QStringLiteral("Video:")), qPrintable(probeLog));
    QVERIFY2(probeLog.contains(QStringLiteral("Audio:")), qPrintable(probeLog));

    // 下载=缓存两轨+合成 MP4：media-cache 只应有 .video/.audio，不能再生成
    // 一份播放正文，也不能在下载暂存区留下整段 TS 或缓存正文副本。
    const QString bodyPath = MediaCache::filePathForItem(item);
    QVERIFY(QFileInfo(bodyPath + QStringLiteral(".video.ts")).isFile());
    QVERIFY(QFileInfo(bodyPath + QStringLiteral(".audio.ts")).isFile());
    QVERIFY(MediaCache::completeFileForItem(item).isEmpty());
    QVERIFY(!QFileInfo::exists(bodyPath));
    QVERIFY(!QDir(StoragePaths::dataFile(QStringLiteral("download-cache"))
                  + QLatin1Char('/') + id).exists());

    AppSettings::setRemovePlaybackCacheAfterDownload(true);
    manager.shutdownForExit();
    MediaCache::removeForItem(item);
}

void IntegrationTest::hlsCacheBuilderUsesActualFallbackSource()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QStringLiteral("/fallback/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
            return;
        }
        LocalHttpServer::respond(socket, 200, QByteArray(256, 'f'), "video/mp2t");
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("HLS 备用线路缓存测试");
    // 条目首选地址是分享页（HTML）；播放器实际换到了备用 m3u8。
    item.url = server.url(QStringLiteral("/share/page.html"));
    item.online = true;
    MediaCache::removeForItem(item);

    HttpClient http;
    HlsCacheBuilder builder(&http);
    // 不传实际地址时必须拒绝缓存 HTML；传备用 m3u8 后应启动。
    QVERIFY(!builder.start(item));
    QVERIFY(builder.start(item, server.url(QStringLiteral("/fallback/index.m3u8"))));
    builder.stopForExit();
    MediaCache::removeForItem(item);
}

void IntegrationTest::downloadResumesFromPartialFileWithRange()
{
    LocalHttpServer server;
    QVERIFY(server.start());

    const QByteArray full(1000, 'x');
    server.handler = [full](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        const QByteArray range = request.headers.value("range");
        if (range == "bytes=300-") {
            LocalHttpServer::respond(socket, 206, full.mid(300), "audio/mpeg", 700,
                                     "Content-Range: bytes 300-999/1000\r\n");
            return;
        }
        LocalHttpServer::respond(socket, 200, full, "audio/mpeg", full.size());
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("resume.mp3"));
    const QString partial = path + QStringLiteral(".mvpdownload");
    QFile::remove(path);
    QFile::remove(partial);
    {
        QFile file(partial);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write(full.left(300)) == 300);
    }

    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/resume.mp3")), path);
    task->setResumeState(300, 0, false);

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 5000);
    QCOMPARE(failed.count(), 0);
    QCOMPARE(succeeded.count(), 1);

    QVERIFY(!QFile::exists(partial));
    QFile result(path);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.size(), qint64(full.size()));
    QCOMPARE(result.readAll(), full);

    QCOMPARE(server.requests.size(), 1);
    QCOMPARE(server.requests.first().headers.value("range"), QByteArray("bytes=300-"));
}

void IntegrationTest::downloadRestartsAfterUnsatisfiedRangeTotalMismatch()
{
    LocalHttpServer server;
    QVERIFY(server.start());

    const QByteArray full(800, 'r');
    server.handler = [full](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        const QByteArray range = request.headers.value("range");
        if (range == "bytes=1000-") {
            // 本地半成品比服务器当前资源还长：416 + 总长 800。
            // 继续保留这 1000 字节只会让后续每次重试都重复 416。
            LocalHttpServer::respond(socket, 416, {}, "text/plain", 0,
                                     "Content-Range: bytes */800\r\n");
            return;
        }
        LocalHttpServer::respond(socket, 200, full, "audio/mpeg", full.size());
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("resume-416.mp3"));
    const QString partial = path + QStringLiteral(".mvpdownload");
    QFile::remove(path);
    QFile::remove(partial);
    {
        QFile file(partial);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write(QByteArray(1000, 'x')) == 1000);
    }

    DownloadTask *task = DownloadTask::start(&http, server.url(QStringLiteral("/resume-416.mp3")), path);
    task->setResumeState(1000, 0, false);

    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 5000);
    QCOMPARE(failed.count(), 0);
    QCOMPARE(succeeded.count(), 1);

    QFile result(path);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.size(), qint64(full.size()));
    QCOMPARE(result.readAll(), full);

    // 第一次带 Range 被 416 拒绝，第二次必须改成无 Range 的完整请求。
    QCOMPARE(server.requests.size(), 2);
    QCOMPARE(server.requests.first().headers.value("range"), QByteArray("bytes=1000-"));
    QVERIFY(!server.requests.at(1).headers.contains("range"));
}

void IntegrationTest::downloadHlsExitCheckpointsAtCompletedSegmentBoundary()
{
    const QByteArray seg0(65536, 'a');
    const QByteArray seg1(262144, 'b');
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXTINF:1.0,\n"
        "seg1.ts\n"
        "#EXT-X-ENDLIST\n";

    LocalHttpServer server;
    QVERIFY(server.start());
    int seg1Requests = 0;
    server.handler = [&, playlist, seg0, seg1](const LocalHttpServer::Request &request,
                                               QTcpSocket *socket) {
        if (request.path == QStringLiteral("/exit/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
            return;
        }
        if (request.path == QStringLiteral("/exit/seg0.ts")) {
            LocalHttpServer::respond(socket, 200, seg0, "video/mp2t", seg0.size());
            return;
        }
        if (request.path == QStringLiteral("/exit/seg1.ts")) {
            ++seg1Requests;
            if (seg1Requests == 1) {
                // 第一片完整、第二片只发一个 chunk 并保持连接，制造“下到一半退出”。
                const QByteArray chunk = seg1.left(65536);
                QByteArray head =
                    "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\n"
                    "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
                head += QByteArray::number(chunk.size(), 16).toUpper() + "\r\n";
                socket->write(head);
                socket->write(chunk);
                socket->write("\r\n");
                socket->flush();
                return;
            }
            LocalHttpServer::respond(socket, 200, seg1, "video/mp2t", seg1.size());
            return;
        }
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    HttpClient http;
    const QString path = m_tempDir.filePath(QStringLiteral("hls-exit.ts"));
    const QString partial = path + QStringLiteral(".mvpdownload");
    QFile::remove(path);
    QFile::remove(partial);

    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/exit/index.m3u8")), path);
    QSignalSpy checkpoint(task, &DownloadTask::checkpoint);
    QSignalSpy fingerprint(task, &DownloadTask::playlistFingerprint);
    QSignalSpy failed(task, &DownloadTask::failed);

    // 先等第一片完整结束（checkpoint 只在完整分片边界发出），再等第二片
    // 的第一个 chunk 让 progress 再增加一次。
    QTRY_VERIFY_WITH_TIMEOUT(checkpoint.count() >= 1, 5000);
    QVERIFY(fingerprint.count() > 0);
    const QString resumeFingerprint = fingerprint.last().at(0).toString();
    // 不能用 progress 次数判断第二片是否已经到数据：HLS 的 progress 首参是
    // “已完成分片数”，第一片结束和进入第二片都可能是同一个值，第二片的
    // 首个 chunk 也可能在 checkpoint 之后、这里取基准之前就到达。改成等
    // 暂存文件真实超过第一片长度，既证明半片已写入，也不依赖信号到达时机。
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(partial).size() > seg0.size(), 5000);
    task->stopForExit();
    QTest::qWait(100);

    // 文件里确实有第二片半片（stopForExit 已 flush 关闭），但检查点必须退回到
    // 第一片末尾；否则重启会把这个半片当成完整前缀，从第二片开头重复写入。
    QVERIFY(QFileInfo(partial).size() > seg0.size());
    QVERIFY(checkpoint.count() > 0);
    const QList<QVariant> lastCheckpoint = checkpoint.last();
    QCOMPARE(lastCheckpoint.at(0).toLongLong(), qint64(seg0.size()));
    QCOMPARE(lastCheckpoint.at(1).toInt(), 1);
    QCOMPARE(failed.count(), 0);

    // 按该检查点续传：openTargetFile 会截掉半片，第二片必须从头发送。
    DownloadTask *resumed =
        DownloadTask::start(&http, server.url(QStringLiteral("/exit/index.m3u8")), path);
    resumed->setResumeState(seg0.size(), 1, true);
    resumed->setResumeFingerprint(resumeFingerprint);
    QSignalSpy resumedSucceeded(resumed, &DownloadTask::succeeded);
    QSignalSpy resumedFailed(resumed, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(resumedSucceeded.count() + resumedFailed.count() > 0, 5000);
    QCOMPARE(resumedFailed.count(), 0);
    QCOMPARE(resumedSucceeded.count(), 1);
    QCOMPARE(seg1Requests, 2);

    QFile result(path);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.readAll(), seg0 + seg1);
}

void IntegrationTest::downloadCancelLeavesExistingFinalFile()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *) {
        // 故意不响应：让任务停在请求在途状态，随后由 cancel() 中止。
    };

    const QString path = m_tempDir.filePath(QStringLiteral("cancel-existing.mp3"));
    QFile::remove(path);
    QFile::remove(path + QStringLiteral(".mvpdownload"));
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write("existing-final") == 14);
    }

    HttpClient http;
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/stall.mp3")), path);
    QTRY_VERIFY_WITH_TIMEOUT(server.requests.size() > 0, 5000);
    task->cancel();
    QTest::qWait(100);

    // 取消只应删除本任务的 .mvpdownload，不能删除已有最终文件。
    QVERIFY(QFileInfo::exists(path));
    QFile existing(path);
    QVERIFY(existing.open(QIODevice::ReadOnly));
    QCOMPARE(existing.readAll(), QByteArray("existing-final"));
    QVERIFY(!QFile::exists(path + QStringLiteral(".mvpdownload")));
}

void IntegrationTest::downloadManagerKeepsExistingFinalFile()
{
    const QString dir = m_tempDir.filePath(QStringLiteral("dl-keep"));
    QVERIFY(QDir(dir).removeRecursively() || !QFileInfo::exists(dir));
    QVERIFY(QDir().mkpath(dir));
    const QString base = QDir(dir).filePath(QStringLiteral("同名.mp3"));
    {
        QFile file(base);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write("user-file") == 9);
    }

    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        const QByteArray body("download-body");
        LocalHttpServer::respond(socket, 200, body, "audio/mpeg", body.size());
    };

    HttpClient http;
    DownloadManager manager(&http);
    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("同名");
    item.url = server.url(QStringLiteral("/same.mp3"));
    item.online = true;

    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });
    const QString id =
        manager.enqueue(item, item.url, {}, base, false, NetLimits::kDownloadBytes);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 5000);

    const QString saved = completed.first();
    QCOMPARE(saved, QDir(dir).filePath(QStringLiteral("同名 (1).mp3")));
    QVERIFY(saved != base);
    QFile original(base);
    QVERIFY(original.open(QIODevice::ReadOnly));
    QCOMPARE(original.readAll(), QByteArray("user-file"));
    QVERIFY(QFileInfo(saved).size() > 0);
    manager.shutdownForExit();
}

void IntegrationTest::downloadManagerSameNameGetsDistinctFiles()
{
    const QString dir = m_tempDir.filePath(QStringLiteral("dl-concurrent"));
    QVERIFY(QDir(dir).removeRecursively() || !QFileInfo::exists(dir));
    QVERIFY(QDir().mkpath(dir));
    const QString base = QDir(dir).filePath(QStringLiteral("同名.mp3"));

    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        const QByteArray body = request.path == "/a.mp3" ? "body-a" : "body-b";
        LocalHttpServer::respond(socket, 200, body, "audio/mpeg", body.size());
    };

    HttpClient http;
    DownloadManager manager(&http);
    MediaItem first;
    first.type = MediaType::Music;
    first.title = QStringLiteral("同名");
    first.url = server.url(QStringLiteral("/a.mp3"));
    first.online = true;
    MediaItem second = first;
    second.url = server.url(QStringLiteral("/b.mp3"));

    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });
    QVERIFY(!manager.enqueue(first, first.url, {}, base, false, NetLimits::kDownloadBytes).isEmpty());
    QVERIFY(!manager.enqueue(second, second.url, {}, base, false, NetLimits::kDownloadBytes).isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 2, 10000);

    QVERIFY(completed.at(0) != completed.at(1));
    QVERIFY(completed.contains(base));
    QVERIFY(completed.contains(QDir(dir).filePath(QStringLiteral("同名 (1).mp3"))));
    QFile a(base);
    QFile b(QDir(dir).filePath(QStringLiteral("同名 (1).mp3")));
    QVERIFY(a.open(QIODevice::ReadOnly));
    QVERIFY(b.open(QIODevice::ReadOnly));
    QCOMPARE(a.readAll(), QByteArray("body-a"));
    QCOMPARE(b.readAll(), QByteArray("body-b"));
    manager.shutdownForExit();
}

void IntegrationTest::downloadManagerImportsCompleteCache()
{
    const QString dir = m_tempDir.filePath(QStringLiteral("dl-cache-import"));
    QVERIFY(QDir(dir).removeRecursively() || !QFileInfo::exists(dir));
    QVERIFY(QDir().mkpath(dir));

    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("缓存导入");
    item.url = QStringLiteral("https://example.com/import.mp3");
    item.lyricUrl = QStringLiteral("https://example.com/import.lrc");
    item.online = true;

    // 用真实缓存布局，确保“下载完成后删除该条播放缓存”走的是精确路径删除。
    const QString cacheBody = MediaCache::filePathForItem(item);
    QVERIFY(!cacheBody.isEmpty());
    QVERIFY(QDir().mkpath(QFileInfo(cacheBody).absolutePath()));
    const QByteArray expected("cached-media-body");
    {
        QFile file(cacheBody);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(expected), qint64(expected.size()));
    }
    QVERIFY(MediaCache::writeState(cacheBody, MediaCache::cacheIdentity(item), item.url,
                                   "audio/mpeg", expected.size(), true, ".mp3"));

    const QByteArray lyricPayload("lyrics-cache-must-survive");
    QVERIFY(LyricsCache::store(item, lyricPayload));

    // 下载目标必须有用户能识别的后缀；缓存正文本身可以无后缀。
    const QString target = QDir(dir).filePath(QStringLiteral("缓存导入.mp3"));

    AppSettings::setRemovePlaybackCacheAfterDownload(true);

    HttpClient http;
    DownloadManager manager(&http);

    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });
    const QString id = manager.importFromCache(item, cacheBody, target);
    QVERIFY(!id.isEmpty());
    // 上次失败/退出可能留下同名暂存文件；这次完整复制必须能替换它，
    // 不能被 Windows rename 的“目标已存在”卡住而永久失败。
    const QString stagingPath = [&manager, &id]() {
        for (const DownloadJob &job : manager.jobs()) {
            if (job.id == id)
                return job.stagingPath;
        }
        return QString();
    }();
    QVERIFY(!stagingPath.isEmpty());
    QFile staleStaging(stagingPath);
    QVERIFY(staleStaging.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(staleStaging.write("stale-staging"), qint64(13));
    staleStaging.close();
    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 5000);
    QCOMPARE(completed.first(), target);
    QVERIFY(!QFileInfo::exists(target + QStringLiteral(".mvpdownload")));

    QFile saved(target);
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(saved.readAll(), expected);

    // 默认设置下，播放缓存正文、旁车 JSON 和歌词缓存都必须删掉；
    // 下载文件本身保留。删除现在全部投递到 CacheIoService 后台线程，
    // 所以这里改为等待，而不是假定 jobCompleted 返回时磁盘已经干净。
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(cacheBody), 3000);
    auto lyricsCleared = [&item]() {
        QByteArray probe;
        return !LyricsCache::load(item, &probe);
    };
    QTRY_VERIFY_WITH_TIMEOUT(lyricsCleared(), 4000);
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(cacheBody + QStringLiteral(".json")), 4000);

    auto jobClean = [&manager, &id]() {
        for (const DownloadJob &job : manager.jobs()) {
            if (job.id == id)
                return job.status == DownloadJob::Status::Completed
                    && job.cleanupCachePath.isEmpty();
        }
        return false;
    };
    QTRY_VERIFY_WITH_TIMEOUT(jobClean(), 4000);
    manager.shutdownForExit();
}

void IntegrationTest::downloadManagerImportsCompleteCacheDirectly()
{
    const QString dir = m_tempDir.filePath(QStringLiteral("dl-cache-direct"));
    QVERIFY(QDir(dir).removeRecursively() || !QFileInfo::exists(dir));
    QVERIFY(QDir().mkpath(dir));

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("完整缓存直接下载");
    item.url = QStringLiteral("https://example.com/direct/master.m3u8");
    item.online = true;

    const QString cacheBody = MediaCache::filePathForItem(item);
    QVERIFY(!cacheBody.isEmpty());
    QVERIFY(QDir().mkpath(QFileInfo(cacheBody).absolutePath()));
    const QByteArray expected("complete-video-cache-body");
    {
        QFile file(cacheBody);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(expected), qint64(expected.size()));
    }
    QVERIFY(MediaCache::writeState(cacheBody, MediaCache::cacheIdentity(item), item.url,
                                   "video/mp4", expected.size(), true, ".mp4"));

    const QString target = QDir(dir).filePath(QStringLiteral("直接导入.mp4"));
    AppSettings::setRemovePlaybackCacheAfterDownload(true);

    HttpClient http;
    DownloadManager manager(&http);
    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });

    // 第 7 个参数为 false：HLS 影视完整缓存直接写最终目录的 .mvpdownload，
    // 不再经过 download-cache 暂存区。
    const QString id = manager.importFromCache(item, cacheBody, target, 0,
                                              nullptr, nullptr, false);
    QVERIFY(!id.isEmpty());

    QString staging;
    for (const DownloadJob &job : manager.jobs()) {
        if (job.id == id)
            staging = job.stagingPath;
    }
    QVERIFY(staging.isEmpty());
    QVERIFY(!QDir(StoragePaths::dataFile(QStringLiteral("download-cache"))
                  + QLatin1Char('/') + id).exists());

    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 5000);
    QCOMPARE(completed.first(), target);
    QVERIFY(!QFileInfo::exists(target + QStringLiteral(".mvpdownload")));
    QFile saved(target);
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(saved.readAll(), expected);

    // 下载成功后仍按完整缓存源路径精确清理播放缓存，不依赖 job.item 的
    // 身份是否能与 cacheAliasUrl 对上。
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(cacheBody), 3000);
    QVERIFY(!QFileInfo::exists(cacheBody + QStringLiteral(".json")));

    for (const DownloadJob &job : manager.jobs()) {
        if (job.id == id) {
            QCOMPARE(job.status, DownloadJob::Status::Completed);
            QVERIFY(job.stagingPath.isEmpty());
            QVERIFY(job.cacheVideoPath.isEmpty());
            QVERIFY(job.cacheAudioPath.isEmpty());
        }
    }
    manager.shutdownForExit();
}


void IntegrationTest::downloadManagerCleansPreexistingCacheWithoutSeed()
{
    LocalHttpServer server;
    QVERIFY(server.start());

    const QByteArray full(1000, 'c');
    server.handler = [full](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, full, "audio/mpeg", full.size());
    };

    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("独立缓存清理");
    item.url = server.url(QStringLiteral("/cleanup.mp3"));
    item.lyricUrl = server.url(QStringLiteral("/cleanup.lrc"));
    item.online = true;

    // 预置一条完整播放缓存和歌词缓存，但下载时不传 CacheSeed，
    // 模拟“缓存存在但本次下载没有复用它”的普通网络下载。
    const QString cacheBody = MediaCache::filePathForItem(item);
    QVERIFY(!cacheBody.isEmpty());
    QVERIFY(QDir().mkpath(QFileInfo(cacheBody).absolutePath()));
    {
        QFile cache(cacheBody);
        QVERIFY(cache.open(QIODevice::WriteOnly));
        QCOMPARE(cache.write(full), qint64(full.size()));
    }
    QVERIFY(MediaCache::writeState(cacheBody, MediaCache::cacheIdentity(item), item.url,
                                   "audio/mpeg", full.size(), true, ".mp3"));
    QVERIFY(LyricsCache::store(item, QByteArrayLiteral("[00:01.00]cleaned")));

    const QString dir = m_tempDir.filePath(QStringLiteral("dl-cache-sweep"));
    // 这里必须删除测试自己的临时子目录；QDir() 默认是当前构建目录，
    // 早期误写会在测试时把整个 build 目录递归删掉。
    QVERIFY(QDir(dir).removeRecursively() || !QFileInfo::exists(dir));
    QVERIFY(QDir().mkpath(dir));
    const QString target = QDir(dir).filePath(QStringLiteral("独立缓存清理.mp3"));

    AppSettings::setRemovePlaybackCacheAfterDownload(true);
    HttpClient http;
    DownloadManager manager(&http);
    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });
    const QString id = manager.enqueue(item, item.url, {}, target, false,
                                       NetLimits::kDownloadBytes);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 6000);
    QCOMPARE(completed.first(), target);

    // 即使没有 cacheCopySourcePath / seedCacheBodyPath，也要按条目身份
    // 清掉预置的播放缓存与歌词缓存；下载文件保留。清理在后台线程执行，
    // 因此磁盘与任务标记都要等回调落地后再断言。
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(cacheBody), 3000);
    auto lyricsCleared = [&item]() {
        QByteArray probe;
        return !LyricsCache::load(item, &probe);
    };
    QTRY_VERIFY_WITH_TIMEOUT(lyricsCleared(), 4000);
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(cacheBody + QStringLiteral(".json")), 4000);
    QVERIFY(QFileInfo::exists(target));

    auto jobCleaned = [&manager, &id]() {
        for (const DownloadJob &job : manager.jobs()) {
            if (job.id == id)
                return job.status == DownloadJob::Status::Completed
                    && job.cleanupCachePath.isEmpty() && !job.cleanupMediaAndLyrics;
        }
        return false;
    };
    QTRY_VERIFY_WITH_TIMEOUT(jobCleaned(), 4000);
    manager.shutdownForExit();
}

void IntegrationTest::downloadManagerStagesMusicAndReusesPlaybackCache()
{
    LocalHttpServer server;
    QVERIFY(server.start());

    const QByteArray full(1000, 'm');
    server.handler = [full](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        const QByteArray range = request.headers.value("range");
        if (range == "bytes=300-") {
            LocalHttpServer::respond(socket, 206, full.mid(300), "audio/mpeg", 700,
                                     "Content-Range: bytes 300-999/1000\r\n");
            return;
        }
        LocalHttpServer::respond(socket, 200, full, "audio/mpeg", full.size());
    };

    const QString dir = m_tempDir.filePath(QStringLiteral("music-staging"));
    QVERIFY(QDir().mkpath(dir));
    const QString target = QDir(dir).filePath(QStringLiteral("音乐暂存.mp3"));

    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("音乐暂存");
    item.url = server.url(QStringLiteral("/music.mp3"));
    item.online = true;

    // 模拟播放到 30% 后退出：缓存正文只有 300 字节，旁车元数据记录总长 1000。
    const QString cacheBody = MediaCache::filePathForItem(item);
    QVERIFY(!cacheBody.isEmpty());
    QVERIFY(QDir().mkpath(QFileInfo(cacheBody).absolutePath()));
    {
        QFile cache(cacheBody);
        QVERIFY(cache.open(QIODevice::WriteOnly));
        QCOMPARE(cache.write(full.left(300)), qint64(300));
    }
    QVERIFY(MediaCache::writeState(cacheBody, MediaCache::cacheIdentity(item), item.url,
                                   "audio/mpeg", full.size(), false, QStringLiteral(".mp3")));

    HttpClient http;
    DownloadManager manager(&http);
    DownloadManager::CacheSeed seed;
    seed.sourcePath = cacheBody;
    seed.bytes = 300;
    seed.cacheBodyPath = cacheBody;

    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });
    const QString id = manager.enqueue(item, item.url, {}, target, false,
                                       NetLimits::kDownloadBytes, nullptr, nullptr, &seed);
    QVERIFY(!id.isEmpty());

    const DownloadJob *job = nullptr;
    for (const DownloadJob &entry : manager.jobs()) {
        if (entry.id == id)
            job = &entry;
    }
    QVERIFY(job != nullptr);
    // 暂存区必须在应用数据目录，下载目录里不能再出现 .download-cache。
    const QString stagingPath = job->stagingPath;
    QVERIFY(stagingPath.startsWith(StoragePaths::dataFile(QStringLiteral("download-cache"))));
    QVERIFY(!QFileInfo::exists(QDir(dir).filePath(QStringLiteral(".download-cache"))));

    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 5000);
    QCOMPARE(completed.first(), target);
    QCOMPARE(server.requests.size(), 1);
    QCOMPARE(server.requests.first().headers.value("range"), QByteArray("bytes=300-"));

    QFile saved(target);
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(saved.readAll(), full);
    QVERIFY(!QFileInfo::exists(stagingPath));
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(cacheBody), 3000);

    manager.shutdownForExit();
    server.close();
}

void IntegrationTest::downloadManagerPausesAndResumesMusic()
{
    LocalHttpServer server;
    QVERIFY(server.start());

    const QByteArray full(1000, 'p');
    server.handler = [full](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        const QByteArray range = request.headers.value("range");
        if (range == "bytes=200-") {
            LocalHttpServer::respond(socket, 206, full.mid(200), "audio/mpeg", 800,
                                     "Content-Range: bytes 200-999/1000\r\n");
            return;
        }
        // 先只发 200 字节并保持连接，给测试留出暂停窗口。
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\n"
                      "Content-Length: 1000\r\n\r\n");
        socket->write(full.left(200));
        socket->flush();
        QTimer::singleShot(500, socket, [socket, full] {
            if (socket->state() == QAbstractSocket::ConnectedState) {
                socket->write(full.mid(200));
                socket->disconnectFromHost();
            }
        });
    };

    const QString dir = m_tempDir.filePath(QStringLiteral("music-pause"));
    QVERIFY(QDir().mkpath(dir));
    const QString target = QDir(dir).filePath(QStringLiteral("暂停恢复.mp3"));

    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("暂停恢复");
    item.url = server.url(QStringLiteral("/pause.mp3"));
    item.online = true;

    HttpClient http;
    DownloadManager manager(&http);
    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });

    const QString id = manager.enqueue(item, item.url, {}, target, false,
                                       NetLimits::kDownloadBytes);
    QVERIFY(!id.isEmpty());

    // 等首块数据落盘后暂停；暂停必须保留半成品而不是删除。
    QTRY_VERIFY_WITH_TIMEOUT(manager.jobs().at(0).bytesReceived > 0, 5000);
    QVERIFY(manager.pauseJob(id));
    QCOMPARE(manager.jobs().at(0).status, DownloadJob::Status::Paused);
    QVERIFY(manager.jobs().at(0).pausedByUser);
    const QString partial = manager.jobs().at(0).partialPath();
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(partial), 1000);
    QCOMPARE(completed.size(), 0);

    // 暂停期间不能有后台任务继续写盘或偷偷完成。
    QTest::qWait(600);
    QCOMPARE(manager.jobs().at(0).status, DownloadJob::Status::Paused);
    QCOMPARE(completed.size(), 0);

    QVERIFY(manager.resumeJob(id));
    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 5000);
    QCOMPARE(completed.first(), target);
    QCOMPARE(server.requests.size(), 2);
    QCOMPARE(server.requests.at(1).headers.value("range"), QByteArray("bytes=200-"));

    QFile saved(target);
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(saved.size(), qint64(full.size()));
    QCOMPARE(saved.readAll(), full);

    manager.shutdownForExit();
    server.close();
}

void IntegrationTest::downloadManagerPublishesAcrossVolumes()
{
    // 真实机器上应用数据在程序盘（F:），默认下载目录在用户盘（C:）。
    // 暂存完成后必须走分块复制，而不是同盘 rename；这里用测试数据盘
    // 与程序目录盘构造跨盘场景。
    const QString dataDir = StoragePaths::dataDir();
    const QString targetDir =
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("mvp-cross-volume"));
    QDir(targetDir).removeRecursively();
    QVERIFY(QDir().mkpath(targetDir));
    const QString target = QDir(targetDir).filePath(QStringLiteral("跨盘发布.mp3"));

    const QFileInfo dataInfo(dataDir);
    const QFileInfo targetInfo(targetDir);
    if (dataInfo.absolutePath().left(2).compare(targetInfo.absolutePath().left(2),
                                               Qt::CaseInsensitive) == 0) {
        QDir(targetDir).removeRecursively();
        QSKIP("测试数据目录与目标目录同盘，无法覆盖跨盘发布路径");
    }

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray full(4096, 'v');
    server.handler = [full](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        const QByteArray range = request.headers.value("range");
        if (range.startsWith("bytes=")) {
            bool ok = false;
            const qint64 start = range.mid(6).split('-').value(0).toLongLong(&ok);
            const int from = ok ? int(start) : 0;
            const QByteArray contentRange =
                "Content-Range: bytes " + QByteArray::number(from) + "-"
                + QByteArray::number(full.size() - 1) + "/"
                + QByteArray::number(full.size()) + "\r\n";
            LocalHttpServer::respond(socket, 206, full.mid(from), "audio/mpeg",
                                     full.size() - from, contentRange);
            return;
        }
        LocalHttpServer::respond(socket, 200, full, "audio/mpeg");
    };

    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("跨盘发布");
    item.url = server.url(QStringLiteral("/cross.mp3"));
    item.online = true;

    HttpClient http;
    DownloadManager manager(&http);
    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted,
            [&completed](const MediaItem &, const QString &path) { completed.append(path); });

    const QString id = manager.enqueue(item, item.url, {}, target, false,
                                       NetLimits::kDownloadBytes);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 8000);
    QCOMPARE(completed.first(), target);

    QFile saved(target);
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QCOMPARE(saved.size(), qint64(full.size()));
    QCOMPARE(saved.readAll(), full);
    saved.close();

    // 发布会先写 `.mvpdownload` 再改名；收尾后不能留下任何临时文件。
    QCOMPARE(QDir(targetDir).entryList(QStringList() << QStringLiteral("*.mvpdownload"),
                                      QDir::Files).size(), 0);
    QCOMPARE(manager.jobs().at(0).status, DownloadJob::Status::Completed);

    manager.shutdownForExit();
    server.close();
    QDir(targetDir).removeRecursively();
}

void IntegrationTest::downloadManagerRemovesLegacyDownloadCache()
{
    const QString root = m_tempDir.filePath(QStringLiteral("legacy-root"));
    const QString musicDir = QDir(root).filePath(QStringLiteral("音乐"));
    const QString userFile = QDir(musicDir).filePath(QStringLiteral("保留的歌曲.mp3"));
    const QString legacyDir = QDir(musicDir).filePath(
        QStringLiteral(".download-cache/old-job"));
    const QString legacyPiece = QDir(legacyDir).filePath(QStringLiteral("piece.ts"));

    QVERIFY(QDir().mkpath(legacyDir));
    QFile keep(userFile);
    QVERIFY(keep.open(QIODevice::WriteOnly));
    keep.write("keep");
    keep.close();
    QFile piece(legacyPiece);
    QVERIFY(piece.open(QIODevice::WriteOnly));
    piece.write("cache");
    piece.close();

    AppSettings::setDownloadDir(root);
    HttpClient http;
    DownloadManager manager(&http);

    // 启动后的延迟清理只删应用自己的 .download-cache，用户文件必须保留。
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(legacyDir), 3000);
    QVERIFY(QFileInfo::exists(userFile));
    QCOMPARE(QFileInfo(userFile).size(), qint64(4));

    manager.shutdownForExit();
    AppSettings::setDownloadDir(QString());
}

void IntegrationTest::downloadManagerMigratesLegacyStaging()
{
    const QString root = m_tempDir.filePath(QStringLiteral("legacy-migrate"));
    const QString videoDir = QDir(root).filePath(QStringLiteral("影视"));
    const QString legacyRoot = QDir(videoDir).filePath(QStringLiteral(".download-cache"));
    const QString migratedDir = QDir(legacyRoot).filePath(QStringLiteral("legacy-migrated"));
    const QString missingDir = QDir(legacyRoot).filePath(QStringLiteral("legacy-missing"));
    QVERIFY(QDir().mkpath(migratedDir));
    QVERIFY(QDir().mkpath(missingDir));

    const QByteArray partial(500, 'h');
    DownloadJob migrated;
    migrated.id = QStringLiteral("legacy-migrated");
    migrated.item.type = MediaType::Video;
    migrated.item.title = QStringLiteral("生化危机2002");
    migrated.item.url = QUrl(QStringLiteral("http://127.0.0.1:1/legacy.m3u8"));
    migrated.item.online = true;
    migrated.url = migrated.item.url;
    migrated.filePath = QDir(videoDir).filePath(QStringLiteral("生化危机2002.mp4"));
    migrated.stagingPath = QDir(migratedDir).filePath(QStringLiteral("生化危机2002.mp4.ts"));
    migrated.hls = true;
    migrated.status = DownloadJob::Status::Paused;
    migrated.pausedByUser = true;
    migrated.bytesReceived = partial.size();
    migrated.segmentIndex = 59;
    migrated.segmentCount = 649;
    migrated.message = QStringLiteral("正在下载 59/649 分片");
    QFile oldPartial(migrated.stagingPath + QStringLiteral(".mvpdownload"));
    QVERIFY(oldPartial.open(QIODevice::WriteOnly));
    oldPartial.write(partial);
    oldPartial.close();

    DownloadJob missing;
    missing.id = QStringLiteral("legacy-missing");
    missing.item = migrated.item;
    missing.item.title = QStringLiteral("缓存已删除");
    missing.url = migrated.url;
    missing.filePath = QDir(videoDir).filePath(QStringLiteral("缓存已删除.mp4"));
    missing.stagingPath = QDir(missingDir).filePath(QStringLiteral("缓存已删除.mp4.ts"));
    missing.hls = true;
    missing.status = DownloadJob::Status::Paused;
    missing.pausedByUser = true;
    missing.bytesReceived = 13 * 1024 * 1024;
    missing.segmentIndex = 59;
    missing.segmentCount = 649;
    missing.message = QStringLiteral("正在下载 59/649 分片");

    AppSettings::setDownloadDir(root);
    QDir().mkpath(StoragePaths::dataDir());
    QFile state(StoragePaths::dataFile(QStringLiteral("downloads.json")));
    QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QJsonArray jobs;
    jobs.append(migrated.toJson());
    jobs.append(missing.toJson());
    QJsonObject rootObject;
    rootObject.insert(QStringLiteral("version"), 1);
    rootObject.insert(QStringLiteral("jobs"), jobs);
    state.write(QJsonDocument(rootObject).toJson(QJsonDocument::Indented));
    state.close();

    HttpClient http;
    DownloadManager manager(&http);
    QCOMPARE(manager.jobs().size(), 2);

    const DownloadJob *migratedJob = nullptr;
    const DownloadJob *missingJob = nullptr;
    for (const DownloadJob &job : manager.jobs()) {
        if (job.id == migrated.id)
            migratedJob = &job;
        else if (job.id == missing.id)
            missingJob = &job;
    }
    QVERIFY(migratedJob != nullptr);
    QVERIFY(missingJob != nullptr);

    // 旧缓存搬到应用数据目录，分片进度保留；下载目录不再留下旧暂存目录。
    QVERIFY(migratedJob->stagingPath.contains(QStringLiteral("download-cache")));
    QVERIFY(!migratedJob->stagingPath.contains(QStringLiteral("/.download-cache/")));
    QVERIFY(QFileInfo(migratedJob->partialPath()).exists());
    QCOMPARE(QFileInfo(migratedJob->partialPath()).size(), qint64(partial.size()));
    QCOMPARE(migratedJob->segmentIndex, 59);
    QCOMPARE(migratedJob->segmentCount, 649);
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(legacyRoot), 3000);

    // 旧缓存被用户手动删掉时，不能继续显示 59/649；必须清零并提示重新下载。
    QCOMPARE(missingJob->segmentIndex, 0);
    QCOMPARE(missingJob->segmentCount, 0);
    QCOMPARE(missingJob->bytesReceived, qint64(0));
    QVERIFY(missingJob->message.contains(QStringLiteral("缓存")));

    manager.shutdownForExit();
    AppSettings::setDownloadDir(QString());
}

void IntegrationTest::downloadManagerKeepsPendingCleanupRecord()
{
    QDir().mkpath(StoragePaths::dataDir());
    const QString statePath = StoragePaths::dataFile(QStringLiteral("downloads.json"));
    QFile state(statePath);
    QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QJsonArray encoded;
    DownloadJob pending;
    pending.id = QStringLiteral("pending-cleanup");
    pending.item.type = MediaType::Music;
    pending.item.title = QStringLiteral("待清理缓存");
    pending.filePath = m_tempDir.filePath(QStringLiteral("pending-cleanup.mp3"));
    pending.status = DownloadJob::Status::Completed;
    // 在缓存根目录下建一个同名目录：removeCachePath() 的 QFile::remove 会
    // 失败并保持 cleanupCachePath，模拟播放器仍占用缓存、清理需要重试。
    pending.cleanupCachePath =
        MediaCache::rootDir() + QStringLiteral("/pending-cleanup/media");
    QVERIFY(QDir().mkpath(pending.cleanupCachePath));
    encoded.append(pending.toJson());
    for (int i = 0; i < 100; ++i) {
        DownloadJob job;
        job.id = QStringLiteral("completed-%1").arg(i);
        job.item.type = MediaType::Music;
        job.item.title = QStringLiteral("历史完成 %1").arg(i);
        job.filePath = m_tempDir.filePath(QStringLiteral("completed-%1.mp3").arg(i));
        job.status = DownloadJob::Status::Completed;
        encoded.append(job.toJson());
    }
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("jobs"), encoded);
    state.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    state.close();

    {
        HttpClient http;
        DownloadManager manager(&http);
        QCOMPARE(manager.jobs().size(), 100);
        bool keptPending = false;
        for (const DownloadJob &job : manager.jobs()) {
            if (job.id == pending.id) {
                keptPending = true;
                break;
            }
        }
        // 清理标记还没完成的记录不能被历史裁剪丢掉；否则对应播放缓存/歌词
        // 缓存永远没有记录可供 cleanupPendingCaches 继续清理。
        QVERIFY(keptPending);

        // “清除已完成”同样不能把清理失败、仍带标记的记录删掉，否则缓存清理
        // 会失去唯一的重试入口；普通已完成记录应被清空。
        manager.clearCompleted();
        QCOMPARE(manager.jobs().size(), 1);
        QCOMPARE(manager.jobs().constFirst().id, pending.id);
        QVERIFY(!manager.jobs().constFirst().cleanupCachePath.isEmpty());
        manager.shutdownForExit();
    }
    QFile::remove(statePath);
}

void IntegrationTest::downloadManagerKeepsRecordWhenPendingCacheCleanupFails()
{
    QDir().mkpath(StoragePaths::dataDir());
    const QString statePath = StoragePaths::dataFile(QStringLiteral("downloads.json"));
    QFile state(statePath);
    QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));

    DownloadJob pending;
    pending.id = QStringLiteral("pending-remove");
    pending.item.type = MediaType::Music;
    pending.item.title = QStringLiteral("待移除的缓存记录");
    pending.filePath = m_tempDir.filePath(QStringLiteral("pending-remove.mp3"));
    pending.status = DownloadJob::Status::Completed;
    pending.cleanupCachePath =
        MediaCache::rootDir() + QStringLiteral("/remove-job-pending/media");
    QVERIFY(QDir().mkpath(pending.cleanupCachePath));

    QFile downloaded(pending.filePath);
    QVERIFY(downloaded.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QVERIFY(downloaded.write("user-download") > 0);
    downloaded.close();

    QJsonArray encoded;
    encoded.append(pending.toJson());
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("jobs"), encoded);
    state.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    state.close();

    {
        HttpClient http;
        DownloadManager manager(&http);
        QCOMPARE(manager.jobs().size(), 1);

        // 缓存路径仍是目录时 removeCachePath() 会失败：记录必须保留，
        // 否则 cleanupPendingCaches() 再也找不到这条待清理缓存。
        // 删除已投递到后台线程，removeJob() 立即返回 false，记录留到回调。
        QVERIFY(!manager.removeJob(pending.id));
        QCOMPARE(manager.jobs().size(), 1);
        QVERIFY(!manager.jobs().constFirst().cleanupCachePath.isEmpty());
        QVERIFY(QFileInfo::exists(pending.filePath));
        // 界面据此在“已完成”行加“（清理中…）”后缀并禁用“移除记录”。
        QVERIFY(manager.isCacheCleanupPending(pending.id));
        QCOMPARE(manager.cacheCleanupPendingCount(), 1);

        // 解除占用后再次移除：后台删除成功，记录才被删；用户下载目录
        // 里的成品文件始终不能被删。
        QVERIFY(QDir(pending.cleanupCachePath).removeRecursively());
        QVERIFY(!manager.removeJob(pending.id));
        QTRY_VERIFY_WITH_TIMEOUT(manager.jobs().isEmpty(), 4000);
        QVERIFY(QFileInfo::exists(pending.filePath));
        QVERIFY(!manager.isCacheCleanupPending(pending.id));
        QCOMPARE(manager.cacheCleanupPendingCount(), 0);
        manager.shutdownForExit();
    }
    QFile::remove(pending.filePath);
    QFile::remove(statePath);
}

void IntegrationTest::downloadManagerDropsUnmanagedCleanupPath()
{
    QDir().mkpath(StoragePaths::dataDir());
    const QString statePath = StoragePaths::dataFile(QStringLiteral("downloads.json"));
    const QString outsidePath =
        m_tempDir.filePath(QStringLiteral("unmanaged-cache/media"));
    QVERIFY(QDir().mkpath(QFileInfo(outsidePath).absolutePath()));
    QFile outside(outsidePath);
    QVERIFY(outside.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QVERIFY(outside.write("outside-cache") > 0);
    outside.close();

    DownloadJob job;
    job.id = QStringLiteral("unmanaged-cleanup");
    job.item.type = MediaType::Video;
    job.item.title = QStringLiteral("根外缓存清理");
    job.filePath = m_tempDir.filePath(QStringLiteral("unmanaged-cleanup.mp4"));
    job.status = DownloadJob::Status::Completed;
    job.cleanupCachePath = outsidePath;

    QFile state(statePath);
    QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QJsonArray jobs;
    jobs.append(job.toJson());
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("jobs"), jobs);
    state.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    state.close();

    {
        HttpClient http;
        DownloadManager manager(&http);
        QCOMPARE(manager.jobs().size(), 1);
        // 根外路径 removeCachePath() 永远返回 false。若保留标记，记录会
        // 每 10 秒重试且用户无法移除；启动清理必须直接丢弃失效标记。
        QTRY_VERIFY_WITH_TIMEOUT(manager.jobs().constFirst().cleanupCachePath.isEmpty(), 3000);
        QVERIFY(manager.removeJob(job.id));
        QVERIFY(manager.jobs().isEmpty());
        QVERIFY(QFileInfo::exists(outsidePath));
        QFile check(outsidePath);
        QVERIFY(check.open(QIODevice::ReadOnly));
        QCOMPARE(check.readAll(), QByteArray("outside-cache"));
        manager.shutdownForExit();
    }

    QFile::remove(statePath);
    QVERIFY(QDir(QFileInfo(outsidePath).absolutePath()).removeRecursively());
}

void IntegrationTest::downloadManagerStateTrimKeepsResumableArtifacts()
{
    QDir().mkpath(StoragePaths::dataDir());
    const QString statePath = StoragePaths::dataFile(QStringLiteral("downloads.json"));
    const QString resumeTarget =
        m_tempDir.filePath(QStringLiteral("state-trim/resume.mp3"));
    QVERIFY(QDir().mkpath(QFileInfo(resumeTarget).absolutePath()));
    QFile partial(resumeTarget + QStringLiteral(".mvpdownload"));
    QVERIFY(partial.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(partial.write(QByteArray(1024, 'r')), qint64(1024));
    partial.close();

    QVector<DownloadJob> encodedJobs;
    const QString firstCompletedId = QStringLiteral("completed-bulk-0");
    for (int i = 0; i < 99; ++i) {
        DownloadJob job;
        job.id = i == 0 ? firstCompletedId : QStringLiteral("completed-bulk-%1").arg(i);
        job.item.type = MediaType::Music;
        job.item.title = QStringLiteral("历史完成 %1").arg(i);
        job.filePath = m_tempDir.filePath(QStringLiteral("state-trim/completed-%1.mp3").arg(i));
        job.status = DownloadJob::Status::Completed;
        job.committed = true;
        job.message = QString(160000, QLatin1Char('x'));
        encodedJobs.append(job);
    }

    DownloadJob resuming;
    resuming.id = QStringLiteral("state-trim-resume");
    resuming.item.type = MediaType::Music;
    resuming.item.title = QStringLiteral("大状态续传");
    resuming.url = QUrl(QStringLiteral("https://example.invalid/state-trim.mp3"));
    resuming.filePath = resumeTarget;
    resuming.bytesReceived = 1024;
    resuming.bytesTotal = 4096;
    resuming.status = DownloadJob::Status::Downloading;
    resuming.createdAt = QDateTime::currentDateTimeUtc();
    encodedJobs.append(resuming);

    // 初始状态必须仍低于 16 MB 才能被 load() 读取；但加载会把 Downloading
    // 修正成 Paused 并换一条更长的提示，正好越过上限，触发 saveNow() 裁剪。
    constexpr qint64 kStateLimit = 16LL * 1024 * 1024;
    auto payloadFor = [&](int firstMessageSize) {
        encodedJobs[0].message = QString(firstMessageSize, QLatin1Char('x'));
        QJsonArray jobs;
        for (const DownloadJob &job : std::as_const(encodedJobs))
            jobs.append(job.toJson());
        QJsonObject root;
        root.insert(QStringLiteral("version"), 1);
        root.insert(QStringLiteral("jobs"), jobs);
        return QJsonDocument(root).toJson(QJsonDocument::Indented);
    };

    int firstMessageSize = 160000;
    QByteArray payload;
    for (int attempt = 0; attempt < 5; ++attempt) {
        payload = payloadFor(firstMessageSize);
        const qint64 target = kStateLimit - 10;
        const qint64 delta = target - payload.size();
        if (delta == 0)
            break;
        firstMessageSize += int(delta);
    }
    QVERIFY(payload.size() < kStateLimit);
    QVERIFY(kStateLimit - payload.size() < 100);

    QFile state(statePath);
    QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(state.write(payload), qint64(payload.size()));
    state.close();

    auto containsId = [](const QVector<DownloadJob> &jobs, const QString &id) {
        for (const DownloadJob &job : jobs) {
            if (job.id == id)
                return true;
        }
        return false;
    };

    {
        HttpClient http;
        DownloadManager manager(&http);
        // 加载把 Downloading 变成 Paused，并安排一次保存；保存时状态已超限。
        QTRY_VERIFY_WITH_TIMEOUT(!containsId(manager.jobs(), firstCompletedId), 5000);
        // 暂停中的任务还有 .mvpdownload，不能被当作历史裁掉：记录消失后
        // 文件既无法续传，也没有任何入口能清理它。
        QVERIFY(containsId(manager.jobs(), resuming.id));
        QVERIFY(QFileInfo::exists(resumeTarget + QStringLiteral(".mvpdownload")));
        manager.shutdownForExit();
    }

    // 已提交但未完成转码的失败记录不能裁剪：丢掉记录会让最终 TS/MP4
    // 失去唯一负责人，保存必须失败并在状态栏提示一次。
    QVector<DownloadJob> blockedJobs;
    for (int i = 0; i < 5; ++i) {
        DownloadJob job;
        job.id = QStringLiteral("state-warn-blocked-%1").arg(i);
        job.item.type = MediaType::Music;
        job.item.title = QStringLiteral("待重试失败 %1").arg(i);
        job.filePath = m_tempDir.filePath(
            QStringLiteral("state-trim/blocked-%1.mp3").arg(i));
        job.url = QUrl(QStringLiteral("https://example.invalid/state-warn.mp3"));
        job.status = i == 0 ? DownloadJob::Status::Downloading
                            : DownloadJob::Status::Failed;
        job.snapshot = i == 0;
        job.committed = true;
        blockedJobs.append(job);
    }
    auto blockedPayloadFor = [&](int messageSize) {
        for (int i = 0; i < blockedJobs.size(); ++i) {
            // 第一条加载时会被改成更长的快照失败提示；第二条单独承担体积，
            // 这样调参可以精确到 1 字节。
            blockedJobs[i].message.clear();
            if (i == 1)
                blockedJobs[i].message = QString(messageSize, QLatin1Char('y'));
        }
        QJsonArray jobs;
        for (const DownloadJob &job : std::as_const(blockedJobs))
            jobs.append(job.toJson());
        QJsonObject root;
        root.insert(QStringLiteral("version"), 1);
        root.insert(QStringLiteral("jobs"), jobs);
        return QJsonDocument(root).toJson(QJsonDocument::Indented);
    };
    int blockedMessageSize = 16 * 1024 * 1024;
    QByteArray payload2;
    for (int attempt = 0; attempt < 8; ++attempt) {
        payload2 = blockedPayloadFor(blockedMessageSize);
        const qint64 target = kStateLimit - 10;
        const qint64 delta = target - payload2.size();
        if (delta == 0)
            break;
        blockedMessageSize += int(delta);
    }
    QVERIFY(payload2.size() < kStateLimit);
    {
        QFile state(statePath);
        QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(state.write(payload2), qint64(payload2.size()));
    }
    {
        HttpClient http;
        DownloadManager manager(&http);
        QSignalSpy messages(&manager, &DownloadManager::statusMessage);
        // 等过 900ms 的合并保存定时器；轮询以免定时器被启动清理短暂推迟。
        bool warned = false;
        QElapsedTimer waitTimer;
        waitTimer.start();
        while (!warned && waitTimer.elapsed() < 4000) {
            QTest::qWait(100);
            for (const QList<QVariant> &args : std::as_const(messages)) {
                if (args.first().toString().contains(QStringLiteral("下载状态超过 16MB"))) {
                    warned = true;
                    break;
                }
            }
        }
        QVERIFY2(warned, "状态栏未提示下载状态超限");
        // 保存失败必须保留旧文件，不能把超限状态写成半截 JSON。
        QCOMPARE(QFileInfo(statePath).size(), qint64(payload2.size()));
        manager.shutdownForExit();
    }

    QFile::remove(statePath);
    QFile::remove(resumeTarget + QStringLiteral(".mvpdownload"));
}

void IntegrationTest::downloadHlsMergesAndRemuxes()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过 HLS 合并转封装测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString sourceTs = m_tempDir.filePath(QStringLiteral("hls-source.ts"));
    QFile::remove(sourceTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("2"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), sourceTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QFile tsFile(sourceTs);
    QVERIFY(tsFile.open(QIODevice::ReadOnly));
    const QByteArray tsBytes = tsFile.readAll();
    QVERIFY(tsBytes.size() > 1024);
    const int split = tsBytes.size() / 2;

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXTINF:1.0,\n"
        "seg1.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist, tsBytes, split](const LocalHttpServer::Request &request,
                                                QTcpSocket *socket) {
        if (request.path == "/hls/index.m3u8") {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == "/hls/seg0.ts") {
            LocalHttpServer::respond(socket, 200, tsBytes.left(split), "video/mp2t");
        } else if (request.path == "/hls/seg1.ts") {
            LocalHttpServer::respond(socket, 200, tsBytes.mid(split), "video/mp2t");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    HttpClient http;
    const QString mergedTs = m_tempDir.filePath(QStringLiteral("hls-merged.ts"));
    const QString mp4Path = m_tempDir.filePath(QStringLiteral("hls-merged.mp4"));
    QFile::remove(mergedTs);
    QFile::remove(mp4Path);
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/hls/index.m3u8")), mergedTs);
    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QSignalSpy bytesSpy(task, &DownloadTask::bytesProgress);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 10000);
    QCOMPARE(failed.count(), 0);
    QCOMPARE(succeeded.count(), 1);
    QVERIFY(task->isHls());
    QCOMPARE(server.requests.size(), 3);
    QCOMPARE(QFileInfo(mergedTs).size(), tsBytes.size());
    // HLS 的 progress 仍是分片序号；bytesProgress 必须给出真实字节，
    // 否则下载列表会把第 753 片显示成 753 字节、速度恒为几 B/s。
    QVERIFY(!bytesSpy.isEmpty());
    QCOMPARE(bytesSpy.last().at(0).toLongLong(), qint64(tsBytes.size()));
    QCOMPARE(bytesSpy.last().at(1).toLongLong(), qint64(tsBytes.size()));

    MediaRemux remux;
    QSignalSpy finished(&remux, &MediaRemux::finished);
    remux.remuxToMp4(mergedTs, mp4Path);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, 30000);
    QCOMPARE(finished.first().at(0).toBool(), true);
    QVERIFY(QFileInfo(mp4Path).size() > 0);
}

void IntegrationTest::hlsCacheBuilderProducesSuffixlessMp4()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过 HLS 后台缓存测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString sourceTs = m_tempDir.filePath(QStringLiteral("hls-cache-source.ts"));
    QFile::remove(sourceTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("2"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), sourceTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QFile tsFile(sourceTs);
    QVERIFY(tsFile.open(QIODevice::ReadOnly));
    const QByteArray tsBytes = tsFile.readAll();
    QVERIFY(tsBytes.size() > 1024);
    const int split = tsBytes.size() / 2;

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXTINF:1.0,\n"
        "seg1.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist, tsBytes, split](const LocalHttpServer::Request &request,
                                                QTcpSocket *socket) {
        if (request.path == QStringLiteral("/cache/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/cache/seg0.ts")) {
            LocalHttpServer::respond(socket, 200, tsBytes.left(split), "video/mp2t");
        } else if (request.path == QStringLiteral("/cache/seg1.ts")) {
            LocalHttpServer::respond(socket, 200, tsBytes.mid(split), "video/mp2t");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("HLS 缓存测试");
    item.url = server.url(QStringLiteral("/cache/index.m3u8"));
    item.online = true;

    HttpClient http;
    HlsCacheBuilder builder(&http);
    bool completed = false;
    bool failed = false;
    QString completedPath;
    QString failureMessage;
    connect(&builder, &HlsCacheBuilder::completed, &builder,
            [&](const MediaItem &, const QString &path) {
                completed = true;
                completedPath = path;
            });
    connect(&builder, &HlsCacheBuilder::failed, &builder,
            [&](const MediaItem &, const QString &message) {
                failed = true;
                failureMessage = message;
            });

    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 30000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(MediaCache::completeFileForItem(item), completedPath);
    QVERIFY(QFileInfo(completedPath).suffix().isEmpty());

    MediaCache::State state;
    QVERIFY(MediaCache::readState(completedPath, &state));
    QCOMPARE(state.extension, QStringLiteral(".mp4"));
    QCOMPARE(state.identity, MediaCache::cacheIdentity(item));
    QVERIFY(QFileInfo(completedPath).size() > 0);

    // 合并 TS 只是中间产物，缓存成功必须只留无后缀正文 + .json。
    const QString tsPath = completedPath + QStringLiteral(".ts");
    QVERIFY(!QFileInfo::exists(tsPath));
    QVERIFY(!QFileInfo::exists(tsPath + QStringLiteral(".mvpdownload")));

    QVERIFY(MediaCache::removeForItem(item));
    QVERIFY(!QFileInfo::exists(completedPath));
}

void IntegrationTest::hlsCacheBuilderRemovesLegacySharedTrackOnStart()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("旧公共轨道清理");
    item.url = server.url(QStringLiteral("/legacy/index.m3u8"));
    item.online = true;

    const QString bodyPath = MediaCache::filePathForItem(item);
    QVERIFY(QDir().mkpath(QFileInfo(bodyPath).absolutePath()));
    // 先写入同一身份标记，否则已有目录会被 resolvedCachePath 当成冲突，
    // 本次 start 会改选 " (2)"，清理目标就不是这份旧文件了。
    QVERIFY(MediaCache::writePartialIdentity(bodyPath, MediaCache::cacheIdentity(item)));
    const QString legacyTs = bodyPath + QStringLiteral(".ts");
    const QString legacyPartial = legacyTs + QStringLiteral(".mvpdownload");
    const QString legacyResume = bodyPath + QStringLiteral(".resume.json");
    // 有效的分轨文件必须保留，不能把 media.video.ts 当成旧公共 media.ts。
    const QString validVideoTs = bodyPath + QStringLiteral(".video.ts");
    const auto writeFile = [](const QString &path) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        return file.write("legacy") > 0;
    };
    QVERIFY(writeFile(legacyTs));
    QVERIFY(writeFile(legacyPartial));
    QVERIFY(writeFile(legacyResume));
    QVERIFY(writeFile(validVideoTs));

    {
        HttpClient http;
        HlsCacheBuilder builder(&http);
        QVERIFY(builder.start(item));
        // 旧版双轨缺陷可能同时留下正文、半成品和公共续传状态；启动时
        // 必须先清掉这些孤儿，再开始新的分轨下载。
        QVERIFY(!QFileInfo::exists(legacyTs));
        QVERIFY(!QFileInfo::exists(legacyPartial));
        QVERIFY(!QFileInfo::exists(legacyResume));
        QVERIFY(QFileInfo::exists(validVideoTs));
    }

    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::hlsCacheBuilderCleansRejectedTrackFiles()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("失效续传轨道清理");
    item.url = server.url(QStringLiteral("/rejected/index.m3u8"));
    item.online = true;

    const QString bodyPath = MediaCache::filePathForItem(item);
    QVERIFY(MediaCache::removeForItem(item));
    QVERIFY(QDir().mkpath(QFileInfo(bodyPath).absolutePath()));
    QVERIFY(MediaCache::writePartialIdentity(bodyPath, MediaCache::cacheIdentity(item)));

    const QString videoBase = bodyPath + QStringLiteral(".video");
    const QString audioBase = bodyPath + QStringLiteral(".audio");
    const QString videoTs = videoBase + QStringLiteral(".ts");
    const QString videoPartial = videoTs + QStringLiteral(".mvpdownload");
    const QString audioTs = audioBase + QStringLiteral(".ts");
    const auto writeFile = [](const QString &path, const QByteArray &body) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        return file.write(body) == body.size();
    };
    const auto writeResume = [&writeFile](const QString &path, const QString &target,
                                         const QString &fp) {
        QJsonObject object;
        object.insert(QStringLiteral("version"), 1);
        object.insert(QStringLiteral("targetPath"), target);
        object.insert(QStringLiteral("bytesWritten"), 3);
        object.insert(QStringLiteral("segmentIndex"), 1);
        object.insert(QStringLiteral("segmentCount"), 1);
        object.insert(QStringLiteral("fingerprint"), fp);
        object.insert(QStringLiteral("completed"), false);
        return writeFile(path, QJsonDocument(object).toJson(QJsonDocument::Compact));
    };

    QVERIFY(writeFile(videoBase, "stale-video"));
    QVERIFY(writeFile(videoTs, "stale-ts"));
    QVERIFY(writeFile(videoPartial, "stale-partial"));
    // 视频续传状态被写错成音轨目标：整份状态不可信，视频自己的旧文件必须清掉。
    QVERIFY(writeResume(videoBase + QStringLiteral(".resume.json"), audioTs,
                        QStringLiteral("video-fp")));
    // 音轨状态与文件都正常，不能被视频轨的失效状态连带删除。
    QVERIFY(writeFile(audioTs, "valid-audio"));
    QVERIFY(writeResume(audioBase + QStringLiteral(".resume.json"), audioTs,
                        QStringLiteral("audio-fp")));

    {
        HttpClient http;
        HlsCacheBuilder builder(&http);
        QVERIFY(builder.start(item));
        QVERIFY(!QFileInfo::exists(videoBase));
        QVERIFY(!QFileInfo::exists(videoTs));
        QVERIFY(!QFileInfo::exists(videoPartial));
        QVERIFY(!QFileInfo::exists(videoBase + QStringLiteral(".resume.json")));
        // 另一条轨道的合法续传现场原地保留。
        QVERIFY(QFileInfo::exists(audioTs));
        QVERIFY(QFileInfo::exists(audioBase + QStringLiteral(".resume.json")));
        builder.stopForExit();
    }

    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::hlsCacheBuilderDropsPreloadIndexForEncryptedMediaList()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-KEY:METHOD=AES-128,URI=\"key.bin\"\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist](const LocalHttpServer::Request &request,
                                QTcpSocket *socket) {
        if (request.path == QStringLiteral("/encrypted-media/index.m3u8"))
            LocalHttpServer::respond(socket, 200, playlist,
                                     "application/vnd.apple.mpegurl");
        else
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("加密媒体列表索引清理测试");
    item.url = server.url(QStringLiteral("/encrypted-media/index.m3u8"));
    item.online = true;

    const QString base = MediaCache::filePathForItem(item);
    const QString journal = base + QStringLiteral(".preload.jsonl");
    QVERIFY(MediaCache::removeForItem(item));
    QVERIFY(QDir().mkpath(QFileInfo(base).absolutePath()));
    // 目录里有旧索引时，必须留下身份标记；否则 resolvedCachePath 会把
    // 非空目录当成路径冲突，builder.start() 会改选 " (2)" 目录。
    QVERIFY(MediaCache::writePartialIdentity(base, MediaCache::cacheIdentity(item)));
    QFile file(journal);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("{\"i\":\"stale\",\"u\":\"http://example.com/seg.ts\","
               "\"p\":\"/tmp/stale\",\"o\":0,\"s\":1}\n");
    file.close();
    QVERIFY(QFileInfo::exists(journal));

    HttpClient http;
    HlsCacheBuilder builder(&http);
    QVERIFY(builder.start(item));
    // 源本身就是带 EXT-X-KEY 的媒体列表：必须立即丢弃旧分片索引，
    // 不能等下载任务因缺 KEY 失败后才由通用清理兜底。
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(journal), 5000);
    builder.stopForExit();
    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::hlsCacheBuilderResumesAfterExit()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过 HLS 退出续传测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString sourceTs = m_tempDir.filePath(QStringLiteral("hls-resume-source.ts"));
    QFile::remove(sourceTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("2"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), sourceTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QFile tsFile(sourceTs);
    QVERIFY(tsFile.open(QIODevice::ReadOnly));
    const QByteArray tsBytes = tsFile.readAll();
    QVERIFY(tsBytes.size() > 1024);
    const int split = tsBytes.size() / 2;

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXTINF:1.0,\n"
        "seg1.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist, tsBytes, split](const LocalHttpServer::Request &request,
                                                QTcpSocket *socket) {
        if (request.path == QStringLiteral("/resume-cache/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/resume-cache/seg0.ts")) {
            LocalHttpServer::respond(socket, 200, tsBytes.left(split), "video/mp2t");
        } else if (request.path == QStringLiteral("/resume-cache/seg1.ts")) {
            // 第二片延迟，给测试留出“下到一半退出”的窗口。
            LocalHttpServer::respond(socket, 200, tsBytes.mid(split), "video/mp2t",
                                     -1, {}, 1500);
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("HLS 退出续传测试");
    item.url = server.url(QStringLiteral("/resume-cache/index.m3u8"));
    item.online = true;

    const QString base = MediaCache::filePathForItem(item);
    const QStringList trackFiles = {
        base + QStringLiteral(".video"),
        base + QStringLiteral(".ts"),
        base + QStringLiteral(".mp4"),
        base + QStringLiteral(".ts.mvpdownload"),
        base + QStringLiteral(".mp4.mvpdownload"),
        base + QStringLiteral(".video.mvpdownload"),
        base + QStringLiteral(".video.ts.mvpdownload"),
        base + QStringLiteral(".video.mp4.mvpdownload"),
        base + QStringLiteral(".partial.json"),
        base + QStringLiteral(".video.resume.json")
    };
    MediaCache::removeForItem(item);
    for (const QString &path : trackFiles)
        QFile::remove(path);

    HttpClient http;
    HlsCacheBuilder builder(&http);
    bool completed = false;
    bool failed = false;
    QString completedPath;
    QString failureMessage;
    connect(&builder, &HlsCacheBuilder::completed, &builder,
            [&](const MediaItem &, const QString &path) {
                completed = true;
                completedPath = path;
            });
    connect(&builder, &HlsCacheBuilder::failed, &builder,
            [&](const MediaItem &, const QString &message) {
                failed = true;
                failureMessage = message;
            });

    auto partialBytes = [&]() {
        qint64 bytes = 0;
        for (const QString &suffix : { QStringLiteral(".ts.mvpdownload"),
                                       QStringLiteral(".mp4.mvpdownload"),
                                       QStringLiteral(".video.mvpdownload"),
                                       QStringLiteral(".video.ts.mvpdownload"),
                                       QStringLiteral(".video.mp4.mvpdownload") })
            bytes = qMax(bytes, QFileInfo(base + suffix).size());
        return bytes;
    };
    auto resumedSegments = [&]() {
        QFile state(base + QStringLiteral(".video.resume.json"));
        if (!state.open(QIODevice::ReadOnly))
            return -1;
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(state.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            return -1;
        return document.object().value(QStringLiteral("segmentIndex")).toInt(-1);
    };

    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(resumedSegments() >= 1, 5000);

    builder.stopForExit();
    QTest::qWait(100);
    // 退出不能删除已下载的分片，续传状态也必须可读。
    QVERIFY(partialBytes() >= split);
    QVERIFY(QFileInfo::exists(base + QStringLiteral(".video.resume.json")));

    completed = false;
    failed = false;
    failureMessage.clear();
    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 30000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(MediaCache::completeFileForItem(item), completedPath);

    int firstSegmentRequests = 0;
    for (const LocalHttpServer::Request &request : server.requests) {
        if (request.path == QStringLiteral("/resume-cache/seg0.ts"))
            ++firstSegmentRequests;
    }
    // 第二次启动必须跳过已完成的第一片，而不是从头重下。
    QCOMPARE(firstSegmentRequests, 1);
    QVERIFY(!QFileInfo::exists(base + QStringLiteral(".video.resume.json")));
    QVERIFY(!QFileInfo::exists(base + QStringLiteral(".partial.json")));
    QVERIFY(!QFileInfo::exists(base + QStringLiteral(".video.ts.mvpdownload")));

    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::hlsCacheBuilderSuspendsForDownloadAndResumes()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过后台缓存让路测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString sourceTs = m_tempDir.filePath(QStringLiteral("hls-pause-source.ts"));
    QFile::remove(sourceTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-t"), QStringLiteral("1"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-an"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), sourceTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QFile tsFile(sourceTs);
    QVERIFY(tsFile.open(QIODevice::ReadOnly));
    const QByteArray tsBytes = tsFile.readAll();
    QVERIFY(tsBytes.size() > 1024);

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXTINF:1.0,\n"
        "seg1.ts\n"
        "#EXTINF:1.0,\n"
        "seg2.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist, tsBytes](const LocalHttpServer::Request &request,
                                         QTcpSocket *socket) {
        if (request.path == QStringLiteral("/pause-cache/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
            return;
        }
        // 每片延迟响应，确保测试在只发出第一片时就能触发暂停。
        LocalHttpServer::respond(socket, 200, tsBytes, "video/mp2t", -1, {}, 250);
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("缓存让路测试");
    item.url = server.url(QStringLiteral("/pause-cache/index.m3u8"));
    item.online = true;
    MediaCache::removeForItem(item);

    HttpClient http;
    HlsCacheBuilder builder(&http);
    bool completed = false;
    bool failed = false;
    QString completedPath;
    QString failureMessage;
    connect(&builder, &HlsCacheBuilder::completed, &builder,
            [&](const MediaItem &, const QString &path) {
                completed = true;
                completedPath = path;
            });
    connect(&builder, &HlsCacheBuilder::failed, &builder,
            [&](const MediaItem &, const QString &message) {
                failed = true;
                failureMessage = message;
            });

    QVERIFY(builder.start(item));
    auto segmentRequests = [&server]() {
        int count = 0;
        for (const LocalHttpServer::Request &request : server.requests) {
            if (request.path.startsWith(QByteArrayLiteral("/pause-cache/seg")))
                ++count;
        }
        return count;
    };
    QTRY_VERIFY_WITH_TIMEOUT(segmentRequests() >= 1, 5000);

    builder.suspendForDownload(item, item.url);
    const int requestsWhenPaused = segmentRequests();
    QTest::qWait(600);
    // 暂停后不能继续发起新分片，也不能误报完成/失败。
    QVERIFY(segmentRequests() <= requestsWhenPaused + 1);
    QVERIFY(!completed);
    QVERIFY(!failed);

    builder.resumeAfterDownload(item, item.url);
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 30000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(MediaCache::completeFileForItem(item), completedPath);
    QVERIFY(!QFileInfo::exists(completedPath + QStringLiteral(".video.resume.json")));

    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::hlsCacheBuilderPreservesResumeOnTrackFailure()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过 HLS 失败续传测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString sourceTs = m_tempDir.filePath(QStringLiteral("hls-failure-source.ts"));
    QFile::remove(sourceTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("2"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), sourceTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QFile tsFile(sourceTs);
    QVERIFY(tsFile.open(QIODevice::ReadOnly));
    const QByteArray tsBytes = tsFile.readAll();
    QVERIFY(tsBytes.size() > 1024);
    const int split = tsBytes.size() / 2;

    bool failSecondSegment = true;
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXTINF:1.0,\n"
        "seg1.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [&failSecondSegment, playlist, tsBytes, split](
                         const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QStringLiteral("/failure-cache/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/failure-cache/seg0.ts")) {
            LocalHttpServer::respond(socket, 200, tsBytes.left(split), "video/mp2t");
        } else if (request.path == QStringLiteral("/failure-cache/seg1.ts")) {
            if (failSecondSegment)
                LocalHttpServer::respond(socket, 500, QByteArrayLiteral("server error"),
                                         "text/plain");
            else
                LocalHttpServer::respond(socket, 200, tsBytes.mid(split), "video/mp2t");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("HLS 失败续传测试");
    item.url = server.url(QStringLiteral("/failure-cache/index.m3u8"));
    item.online = true;

    const QString base = MediaCache::filePathForItem(item);
    QVERIFY(MediaCache::removeForItem(item));

    HttpClient http;
    HlsCacheBuilder builder(&http);
    bool completed = false;
    bool failed = false;
    QString failureMessage;
    connect(&builder, &HlsCacheBuilder::completed, &builder,
            [&](const MediaItem &, const QString &) { completed = true; });
    connect(&builder, &HlsCacheBuilder::failed, &builder,
            [&](const MediaItem &, const QString &message) {
                failed = true;
                failureMessage = message;
            });

    auto partialBytes = [&]() {
        qint64 bytes = 0;
        for (const QString &suffix : { QStringLiteral(".ts.mvpdownload"),
                                       QStringLiteral(".mp4.mvpdownload"),
                                       QStringLiteral(".video.mvpdownload"),
                                       QStringLiteral(".video.ts.mvpdownload"),
                                       QStringLiteral(".video.mp4.mvpdownload") })
            bytes = qMax(bytes, QFileInfo(base + suffix).size());
        return bytes;
    };
    auto resumedSegments = [&]() {
        QFile state(base + QStringLiteral(".video.resume.json"));
        if (!state.open(QIODevice::ReadOnly))
            return -1;
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(state.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            return -1;
        return document.object().value(QStringLiteral("segmentIndex")).toInt(-1);
    };

    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(failed, 15000);
    QVERIFY2(!completed, qPrintable(failureMessage));
    // 失败不能把已经下完的第一片和续传状态一起清掉，否则重试只能从零开始。
    QVERIFY(QFileInfo::exists(base + QStringLiteral(".video.resume.json")));
    QVERIFY(partialBytes() >= split);
    QVERIFY(resumedSegments() >= 1);

    failSecondSegment = false;
    completed = false;
    failed = false;
    failureMessage.clear();
    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 30000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);

    int firstSegmentRequests = 0;
    for (const LocalHttpServer::Request &request : server.requests) {
        // 迁移旧轨道时会发一个 bytes=0-0 探测请求，它不是重新下载分片；
        // 只有不带 Range 的完整分片请求才说明续传点被丢弃。
        if (request.path == QStringLiteral("/failure-cache/seg0.ts")
            && request.headers.value("range").isEmpty())
            ++firstSegmentRequests;
    }
    // 第二次启动必须接着第一片之后下载，而不是整段重下。
    QCOMPARE(firstSegmentRequests, 1);
    QVERIFY(!QFileInfo::exists(base + QStringLiteral(".video.resume.json")));

    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::hlsCacheBuilderRejectsStaleCompletedTrack()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过过期轨道复用测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString sourceTs = m_tempDir.filePath(QStringLiteral("hls-stale-source.ts"));
    QFile::remove(sourceTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("2"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), sourceTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QFile tsFile(sourceTs);
    QVERIFY(tsFile.open(QIODevice::ReadOnly));
    const QByteArray tsBytes = tsFile.readAll();
    QVERIFY(tsBytes.size() > 1024);
    const int split = tsBytes.size() / 2;

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXTINF:1.0,\n"
        "seg1.ts\n"
        "#EXT-X-ENDLIST\n";
    int seg0Requests = 0;
    int seg1Requests = 0;
    server.handler = [&, playlist, tsBytes, split](const LocalHttpServer::Request &request,
                                                    QTcpSocket *socket) {
        if (request.path == QStringLiteral("/stale-cache/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/stale-cache/seg0.ts")) {
            ++seg0Requests;
            LocalHttpServer::respond(socket, 200, tsBytes.left(split), "video/mp2t");
        } else if (request.path == QStringLiteral("/stale-cache/seg1.ts")) {
            ++seg1Requests;
            LocalHttpServer::respond(socket, 200, tsBytes.mid(split), "video/mp2t");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("过期完成轨道测试");
    item.url = server.url(QStringLiteral("/stale-cache/index.m3u8"));
    item.online = true;

    // 用与 HlsCacheBuilder 相同的严格解析重算当前列表指纹，供“指纹匹配但
    // 长度截断/完整”两个分支使用。
    const QUrl playlistUrl = item.url;
    const QString liveFingerprint =
        HlsCacheManifest::mediaFingerprint(playlist, playlistUrl, QStringList(), playlistUrl);
    QVERIFY(!liveFingerprint.isEmpty());

    const QString base = MediaCache::filePathForItem(item);
    MediaCache::removeForItem(item);
    QDir().mkpath(QFileInfo(base).absolutePath());
    // 非空目录且没有身份标记会被 builder 改选 " (2)"，伪造状态会落不到
    // 实际读取的目录；先登记身份，让 start() 命中这里。
    QVERIFY(MediaCache::writePartialIdentity(base, MediaCache::cacheIdentity(item)));

    // 伪造“上次只切了 1 片就标记完成”的轨道和续传状态；当前播放列表是 2 片。
    // 如果只按 completed + 文件存在复用，这段垃圾数据会被直接送去转封装。
    const QString staleTarget = base + QStringLiteral(".video");
    QFile stale(staleTarget);
    QVERIFY(stale.open(QIODevice::WriteOnly));
    QCOMPARE(stale.write(QByteArray(4096, 'x')), qint64(4096));
    stale.close();
    QJsonObject resume;
    resume.insert(QStringLiteral("version"), 1);
    resume.insert(QStringLiteral("targetPath"), staleTarget);
    resume.insert(QStringLiteral("bytesWritten"), qint64(4096));
    resume.insert(QStringLiteral("segmentIndex"), 1);
    resume.insert(QStringLiteral("segmentCount"), 1);
    resume.insert(QStringLiteral("fingerprint"), QStringLiteral("stale-fingerprint"));
    resume.insert(QStringLiteral("completed"), true);
    const QByteArray resumePayload = QJsonDocument(resume).toJson();
    QSaveFile state(staleTarget + QStringLiteral(".resume.json"));
    QVERIFY(state.open(QIODevice::WriteOnly));
    QCOMPARE(state.write(resumePayload), qint64(resumePayload.size()));
    QVERIFY(state.commit());

    HttpClient http;
    HlsCacheBuilder builder(&http);
    bool completed = false;
    bool failed = false;
    QString completedPath;
    QString failureMessage;
    connect(&builder, &HlsCacheBuilder::completed, &builder,
            [&](const MediaItem &, const QString &path) {
                completed = true;
                completedPath = path;
            });
    connect(&builder, &HlsCacheBuilder::failed, &builder,
            [&](const MediaItem &, const QString &message) {
                failed = true;
                failureMessage = message;
            });

    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 30000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(MediaCache::completeFileForItem(item), completedPath);
    // 分片数不一致必须重新下载，而不是把旧成品轨道当当前节目发布。
    QCOMPARE(seg0Requests, 1);
    QCOMPARE(seg1Requests, 1);

    QVERIFY(MediaCache::removeForItem(item));

    // 第二种损坏：分片数恰好一致，但成品轨道被截断。只检查 completed +
    // 文件存在会直接复用这段短文件，转封装必然失败；长度必须与续传记录一致。
    const QString truncatedBase = MediaCache::filePathForItem(item);
    const QString truncatedTarget = truncatedBase + QStringLiteral(".video");
    QDir().mkpath(QFileInfo(truncatedBase).absolutePath());
    QVERIFY(MediaCache::writePartialIdentity(truncatedBase, MediaCache::cacheIdentity(item)));
    QFile truncated(truncatedTarget);
    QVERIFY(truncated.open(QIODevice::WriteOnly));
    QCOMPARE(truncated.write(QByteArray(1024, 'x')), qint64(1024));
    truncated.close();
    QJsonObject truncatedResume = resume;
    truncatedResume.insert(QStringLiteral("targetPath"), truncatedTarget);
    truncatedResume.insert(QStringLiteral("bytesWritten"), qint64(4096));
    truncatedResume.insert(QStringLiteral("segmentIndex"), 2);
    truncatedResume.insert(QStringLiteral("segmentCount"), 2);
    // 指纹与当前列表一致，确保这个分支验证的是“文件长度不一致”，
    // 而不是被结构指纹检查提前拦下。
    truncatedResume.insert(QStringLiteral("fingerprint"), liveFingerprint);
    const QByteArray truncatedPayload = QJsonDocument(truncatedResume).toJson();
    QSaveFile truncatedState(truncatedTarget + QStringLiteral(".resume.json"));
    QVERIFY(truncatedState.open(QIODevice::WriteOnly));
    QCOMPARE(truncatedState.write(truncatedPayload), qint64(truncatedPayload.size()));
    QVERIFY(truncatedState.commit());

    seg0Requests = 0;
    seg1Requests = 0;
    completed = false;
    failed = false;
    completedPath.clear();
    failureMessage.clear();
    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 30000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(seg0Requests, 1);
    QCOMPARE(seg1Requests, 1);

    QVERIFY(MediaCache::removeForItem(item));

    // 第三种：分片数和成品文件长度都恰好一致，但指纹来自另一份分片结构。
    // 只比较分片数 + 文件长度会把这段旧轨道直接送去转封装；结构指纹必须
    // 让缓存重新请求分片。
    QDir().mkpath(QFileInfo(truncatedBase).absolutePath());
    QVERIFY(MediaCache::writePartialIdentity(truncatedBase, MediaCache::cacheIdentity(item)));
    QFile staleFull(truncatedTarget);
    QVERIFY(staleFull.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(staleFull.write(tsBytes), qint64(tsBytes.size()));
    staleFull.close();
    QJsonObject staleFullResume = resume;
    staleFullResume.insert(QStringLiteral("targetPath"), truncatedTarget);
    staleFullResume.insert(QStringLiteral("bytesWritten"), qint64(tsBytes.size()));
    staleFullResume.insert(QStringLiteral("segmentIndex"), 2);
    staleFullResume.insert(QStringLiteral("segmentCount"), 2);
    staleFullResume.insert(QStringLiteral("fingerprint"), QStringLiteral("stale-fingerprint"));
    const QByteArray staleFullPayload = QJsonDocument(staleFullResume).toJson();
    QSaveFile staleFullState(truncatedTarget + QStringLiteral(".resume.json"));
    QVERIFY(staleFullState.open(QIODevice::WriteOnly));
    QCOMPARE(staleFullState.write(staleFullPayload), qint64(staleFullPayload.size()));
    QVERIFY(staleFullState.commit());

    seg0Requests = 0;
    seg1Requests = 0;
    completed = false;
    failed = false;
    completedPath.clear();
    failureMessage.clear();
    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 30000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(seg0Requests, 1);
    QCOMPARE(seg1Requests, 1);

    QVERIFY(MediaCache::removeForItem(item));

    // 第四种：分片结构指纹和文件长度都匹配，必须直接复用成品轨道，不能
    // 再请求分片；否则新校验会把正常续传也误判成过期。
    QDir().mkpath(QFileInfo(truncatedBase).absolutePath());
    QVERIFY(MediaCache::writePartialIdentity(truncatedBase, MediaCache::cacheIdentity(item)));
    QFile currentFull(truncatedTarget);
    QVERIFY(currentFull.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(currentFull.write(tsBytes), qint64(tsBytes.size()));
    currentFull.close();
    QJsonObject currentResume = resume;
    currentResume.insert(QStringLiteral("targetPath"), truncatedTarget);
    currentResume.insert(QStringLiteral("bytesWritten"), qint64(tsBytes.size()));
    currentResume.insert(QStringLiteral("segmentIndex"), 2);
    currentResume.insert(QStringLiteral("segmentCount"), 2);
    currentResume.insert(QStringLiteral("fingerprint"), liveFingerprint);
    const QByteArray currentPayload = QJsonDocument(currentResume).toJson();
    QSaveFile currentState(truncatedTarget + QStringLiteral(".resume.json"));
    QVERIFY(currentState.open(QIODevice::WriteOnly));
    QCOMPARE(currentState.write(currentPayload), qint64(currentPayload.size()));
    QVERIFY(currentState.commit());

    seg0Requests = 0;
    seg1Requests = 0;
    completed = false;
    failed = false;
    completedPath.clear();
    failureMessage.clear();
    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 30000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(seg0Requests, 0);
    QCOMPARE(seg1Requests, 0);

    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::downloadManagerReusesPlaybackCacheThroughStaging()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过下载暂存与播放缓存复用测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString sourceTs = m_tempDir.filePath(QStringLiteral("download-seed-source.ts"));
    QFile::remove(sourceTs);
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("2"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), sourceTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QFile tsFile(sourceTs);
    QVERIFY(tsFile.open(QIODevice::ReadOnly));
    const QByteArray tsBytes = tsFile.readAll();
    QVERIFY(tsBytes.size() > 1024);
    const int split = tsBytes.size() / 2;

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg0.ts\n"
        "#EXTINF:1.0,\n"
        "seg1.ts\n"
        "#EXT-X-ENDLIST\n";
    server.handler = [playlist, tsBytes, split](const LocalHttpServer::Request &request,
                                                QTcpSocket *socket) {
        if (request.path == QStringLiteral("/download-seed/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/download-seed/seg0.ts")) {
            LocalHttpServer::respond(socket, 200, tsBytes.left(split), "video/mp2t");
        } else if (request.path == QStringLiteral("/download-seed/seg1.ts")) {
            LocalHttpServer::respond(socket, 200, tsBytes.mid(split), "video/mp2t",
                                     -1, {}, 1500);
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("下载暂存复用测试");
    item.url = server.url(QStringLiteral("/download-seed/index.m3u8"));
    item.online = true;
    const QString base = MediaCache::filePathForItem(item);
    MediaCache::removeForItem(item);

    // 第一段模拟“看着视频缓存到一半就退出”：只完成 seg0。
    HttpClient http;
    HlsCacheBuilder builder(&http);
    QVERIFY(builder.start(item));
    const QString resumeState = base + QStringLiteral(".video.resume.json");
    auto partialSegments = [&]() {
        QFile state(resumeState);
        if (!state.open(QIODevice::ReadOnly))
            return -1;
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(state.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            return -1;
        return document.object().value(QStringLiteral("segmentIndex")).toInt(-1);
    };
    QTRY_VERIFY_WITH_TIMEOUT(partialSegments() >= 1, 5000);
    builder.stopForExit();
    QTest::qWait(100);

    MediaCache::HlsTrackSeed cacheSeed;
    QVERIFY(MediaCache::hlsTrackSeedForItem(item, &cacheSeed));
    QVERIFY(cacheSeed.bytes >= split);
    QCOMPARE(cacheSeed.segmentIndex, 1);
    QVERIFY(!cacheSeed.fingerprint.isEmpty());

    // 手动下载必须把播放缓存已完成分片复制到暂存区，再从 seg1 继续；
    // 下载目录里不能提前出现最终文件或半成品。
    const QString downloadDir = m_tempDir.filePath(QStringLiteral("download-seed-output"));
    QVERIFY(QDir(downloadDir).removeRecursively() || !QFileInfo::exists(downloadDir));
    QVERIFY(QDir().mkpath(downloadDir));
    const QString target = QDir(downloadDir).filePath(QStringLiteral("下载暂存复用测试.mp4"));

    DownloadManager manager(&http);
    DownloadManager::CacheSeed seed;
    seed.sourcePath = cacheSeed.dataPath;
    seed.bytes = cacheSeed.bytes;
    seed.segmentIndex = cacheSeed.segmentIndex;
    seed.fingerprint = cacheSeed.fingerprint;
    seed.cacheBodyPath = cacheSeed.bodyPath;
    QStringList completed;
    connect(&manager, &DownloadManager::jobCompleted, &manager,
            [&completed](const MediaItem &, const QString &path) {
                completed.append(path);
            });
    const QString id = manager.enqueue(item, item.url, {}, target, true,
                                       NetLimits::kDownloadBytes, nullptr, nullptr, &seed);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(completed.size(), 1, 30000);

    const QString saved = completed.first();
    QVERIFY(saved.endsWith(QLatin1String(".mp4"), Qt::CaseInsensitive));
    QVERIFY(QFileInfo(saved).size() > 0);
    QCOMPARE(QFileInfo(saved).absolutePath(), QDir(downloadDir).absolutePath());
    // 暂存目录按任务 id 隔离，发布成功后必须整体清理。
    const QString stagingDir =
        QDir(downloadDir).filePath(QStringLiteral(".download-cache/") + id);
    QVERIFY(!QDir(stagingDir).exists());

    int firstSegmentRequests = 0;
    for (const LocalHttpServer::Request &request : server.requests) {
        if (request.path == QStringLiteral("/download-seed/seg0.ts"))
            ++firstSegmentRequests;
    }
    // seg0 只由播放缓存下载过一次；手动下载必须从 seg1 开始。
    QCOMPARE(firstSegmentRequests, 1);

    // 默认设置下，最终 MP4 发布成功后清理播放缓存和轨道现场。
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(resumeState), 3000);

    QStringList finalJobs;
    for (const DownloadJob &job : manager.jobs())
        finalJobs.append(job.status == DownloadJob::Status::Completed ? "ok" : "bad");
    QCOMPARE(finalJobs.size(), 1);
    QCOMPARE(finalJobs.first(), QStringLiteral("ok"));
    manager.shutdownForExit();
}

/// @brief 回归 #179：种子复制中途暂停后，继续必须从半成品长度续写，
///        已拷满时则不再重拷，直接转入网络下载。
/// @note 全程不跑事件循环：入队/暂停/继续都是同步状态切换，分块写入还没
///       有机会推进，因此可以精确断言 bytesReceived 的起始偏移。
void IntegrationTest::downloadManagerSeedCopyResumesFromPartial()
{
    const qint64 seedBytes = 300;
    const QString seedSource = m_tempDir.filePath(QStringLiteral("seed-resume-prefix.bin"));
    QFile seedFile(seedSource);
    QVERIFY(seedFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray seedPayload(static_cast<int>(seedBytes), 'S');
    QCOMPARE(seedFile.write(seedPayload), qint64(seedPayload.size()));
    seedFile.close();

    const QString downloadDir = m_tempDir.filePath(QStringLiteral("seed-resume-output"));
    QVERIFY(QDir(downloadDir).removeRecursively() || !QFileInfo::exists(downloadDir));
    QVERIFY(QDir().mkpath(downloadDir));

    // 用音乐 HLS：影视会走 cache-backed 两轨链路，种子前缀只作用于暂存 TS 任务。
    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("种子暂停续传测试");
    item.url = QUrl(QStringLiteral("http://127.0.0.1:1/seed-resume/index.m3u8"));
    item.online = true;

    HttpClient http;
    DownloadManager manager(&http);
    DownloadManager::CacheSeed seed;
    seed.sourcePath = seedSource;
    seed.bytes = seedBytes;
    seed.segmentIndex = 1;
    seed.fingerprint = QStringLiteral("seed-resume-fp");
    const QString target =
        QDir(downloadDir).filePath(QStringLiteral("种子暂停续传测试.mp4"));
    const QString id = manager.enqueue(item, item.url, {}, target, true,
                                       NetLimits::kDownloadBytes, nullptr, nullptr, &seed);
    QVERIFY(!id.isEmpty());

    auto jobById = [&manager, &id]() -> const DownloadJob * {
        for (const DownloadJob &job : manager.jobs()) {
            if (job.id == id)
                return &job;
        }
        return nullptr;
    };
    const DownloadJob *job = jobById();
    QVERIFY(job != nullptr);
    const QString partial = job->partialPath();
    QVERIFY(!partial.isEmpty());

    // 入队时种子复制已同步开始；先暂停，模拟复制中途退出。
    QVERIFY(manager.pauseJob(id));
    QCOMPARE(jobById()->status, DownloadJob::Status::Paused);
    QVERIFY(jobById()->pausedByUser);
    QVERIFY(!jobById()->seedSourcePath.isEmpty());

    // 半成品里写入 150 字节，内容故意不是源文件开头：若继续时从头重拷，
    // 这两个字节会被源前缀覆盖，下面的字节校验就能发现。
    QFile partialFile(partial);
    QVERIFY(partialFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const QByteArray written(150, 'P');
    QCOMPARE(partialFile.write(written), qint64(written.size()));
    partialFile.close();
    QCOMPARE(QFileInfo(partial).size(), qint64(150));

    QVERIFY(manager.resumeJob(id));
    // resumeJob 同步进入 startSeedCopy：续写偏移必须等于半成品长度，
    // 且源文件仍在待复制状态。
    QCOMPARE(jobById()->bytesReceived, qint64(150));
    QCOMPARE(QFileInfo(partial).size(), qint64(150));
    QVERIFY(!jobById()->seedSourcePath.isEmpty());
    QVERIFY(jobById()->seedBytes > 0);
    QVERIFY(partialFile.open(QIODevice::ReadOnly));
    QCOMPARE(partialFile.read(1), QByteArray(1, 'P'));
    partialFile.close();

    // 再暂停一次，把半成品填满整段种子，验证“已拷满不重拷”分支。
    QVERIFY(manager.pauseJob(id));
    QVERIFY(partialFile.open(QIODevice::WriteOnly | QIODevice::Append));
    const QByteArray tail(150, 'P');
    QCOMPARE(partialFile.write(tail), qint64(tail.size()));
    partialFile.close();
    QCOMPARE(QFileInfo(partial).size(), seedBytes);

    QVERIFY(manager.resumeJob(id));
    QCOMPARE(jobById()->bytesReceived, seedBytes);
    QCOMPARE(jobById()->segmentIndex, seed.segmentIndex);
    QCOMPARE(jobById()->hlsFingerprint, seed.fingerprint);
    QVERIFY(jobById()->seedSourcePath.isEmpty());
    QCOMPARE(jobById()->seedBytes, qint64(0));
    QVERIFY(jobById()->message.contains(QStringLiteral("已复用播放缓存")));

    QVERIFY(manager.removeJob(id));
    manager.shutdownForExit();
}

/// @brief 回归：单实例协调器必须“播放优先，下载排队，让路后重新拉起”。
/// @note 本地服务故意拖住首个响应，缓存构建器停在等待阶段，任务保持活动，
///       这样不用等真实下载完成也能观察到抢占与补位。
void IntegrationTest::hlsCacheCoordinatorPlaybackPreemptsDownload()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        // 延迟 3 秒才回第一个响应字节：构建器停在等待首个响应，缓存任务保持
        // 活动，不会被完成为终态打断断言。
        LocalHttpServer::respond(socket, 200, QByteArray(),
                                 QByteArrayLiteral("application/vnd.apple.mpegurl"), -1,
                                 {}, 3000);
    };

    HttpClient http;
    HlsCacheCoordinator coordinator(&http);
    int downloadStarts = 0;
    int playbackStarts = 0;
    QObject::connect(&coordinator, &HlsCacheCoordinator::requestStarted, &coordinator,
                     [&](const QString &requestId, const MediaItem &) {
                         if (requestId == HlsCacheCoordinator::playbackRequestId())
                             ++playbackStarts;
                         else if (requestId == QStringLiteral("dl-preempt"))
                             ++downloadStarts;
                     });

    MediaItem downloadItem;
    downloadItem.type = MediaType::Video;
    downloadItem.title = QStringLiteral("协调器下载条目");
    downloadItem.url = server.url(QStringLiteral("/coordinator/download.m3u8"));
    downloadItem.online = true;

    MediaItem playbackItem = downloadItem;
    playbackItem.title = QStringLiteral("协调器播放条目");
    playbackItem.url = server.url(QStringLiteral("/coordinator/playback.m3u8"));

    // 请求合法性规则：播放专用 ID、非影视条目都必须被拒绝。
    QVERIFY(!coordinator.requestDownload(HlsCacheCoordinator::playbackRequestId(),
                                        downloadItem, downloadItem.url, {}));
    MediaItem music = downloadItem;
    music.type = MediaType::Music;
    QVERIFY(!coordinator.requestDownload(QStringLiteral("dl-music"), music, music.url, {}));

    QVERIFY(coordinator.requestDownload(QStringLiteral("dl-preempt"), downloadItem,
                                        downloadItem.url, {}));
    QTRY_COMPARE_WITH_TIMEOUT(downloadStarts, 1, 2000);
    QVERIFY(coordinator.isActive(QStringLiteral("dl-preempt")));
    // 下载任务同样在往条目缓存目录里写字（轨道 + 合成正文），且没有播放器
    // 提供 activePlaybackPath，必须自己登记：否则这里删列表条目就能把
    // 正在写的目录整目录删掉。
    QVERIFY(MediaCache::isActivePlaybackPath(MediaCache::filePathForItem(downloadItem)));

    // 播放请求抢占：活动下载先让路，随后播放任务启动。
    QVERIFY(coordinator.requestPlayback(playbackItem, playbackItem.url));
    QVERIFY(!coordinator.isActive(QStringLiteral("dl-preempt")));
    // 被让路的下载请求结束，登记同步撤销，不能把下载条目的缓存锁住。
    QVERIFY(!MediaCache::isActivePlaybackPath(MediaCache::filePathForItem(downloadItem)));
    QCOMPARE(coordinator.isActive(HlsCacheCoordinator::playbackRequestId()), false);
    QTRY_COMPARE_WITH_TIMEOUT(playbackStarts, 1, 2000);
    QVERIFY(coordinator.isActive(HlsCacheCoordinator::playbackRequestId()));
    QCOMPARE(downloadStarts, 1);
    // HLS 播放任务启动后必须登记“构建器正在写”的缓存目录：播放器此时读的是
    // 代理流，没有正文文件，不登记的话删除入口会把正在写的分片目录删掉。
    QVERIFY(MediaCache::isActivePlaybackPath(MediaCache::filePathForItem(playbackItem)));

    // 取消播放后，被让路的下载必须重新启动，不能丢请求。
    coordinator.cancelPlayback();
    QVERIFY(!coordinator.isActive(HlsCacheCoordinator::playbackRequestId()));
    // 取消后登记必须撤销，否则这条缓存会被永久当成“写入中”删不掉。
    QVERIFY(!MediaCache::isActivePlaybackPath(MediaCache::filePathForItem(playbackItem)));
    QTRY_COMPARE_WITH_TIMEOUT(downloadStarts, 2, 3000);
    QVERIFY(coordinator.isActive(QStringLiteral("dl-preempt")));

    coordinator.shutdown();
    QVERIFY(!coordinator.isActive(QStringLiteral("dl-preempt")));
}


/// @brief 回归：活动缓存任务失败后，排队请求必须补位启动，不能卡死在队首。
/// @note 本地服务一律 404；构建器会在拉播放列表时立即失败，正好触发
///       finishActive() → scheduleStart() 这条补位路径。
void IntegrationTest::hlsCacheCoordinatorRunsNextAfterFailure()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 404, {}, QByteArrayLiteral("text/plain"));
    };

    HttpClient http;
    HlsCacheCoordinator coordinator(&http);
    QStringList started;
    QStringList failed;
    QObject::connect(&coordinator, &HlsCacheCoordinator::requestStarted, &coordinator,
                     [&started](const QString &requestId, const MediaItem &) {
                         started.append(requestId);
                     });
    QObject::connect(&coordinator, &HlsCacheCoordinator::failed, &coordinator,
                     [&failed](const QString &requestId, const MediaItem &,
                               const QString &) { failed.append(requestId); });

    auto makeItem = [&server](const QString &name) {
        MediaItem item;
        item.type = MediaType::Video;
        item.title = name;
        item.url = server.url(QStringLiteral("/coordinator-fail/") + name
                              + QStringLiteral(".m3u8"));
        item.online = true;
        return item;
    };
    const MediaItem first = makeItem(QStringLiteral("失败后继续甲"));
    const MediaItem second = makeItem(QStringLiteral("失败后继续乙"));

    QVERIFY(coordinator.requestDownload(QStringLiteral("dl-fail-a"), first, first.url, {}));
    QVERIFY(coordinator.requestDownload(QStringLiteral("dl-fail-b"), second, second.url, {}));

    QTRY_COMPARE_WITH_TIMEOUT(started.size(), 1, 2000);
    QCOMPARE(started.first(), QStringLiteral("dl-fail-a"));
    QTRY_VERIFY_WITH_TIMEOUT(failed.contains(QStringLiteral("dl-fail-a")), 5000);
    QVERIFY(!coordinator.isActive(QStringLiteral("dl-fail-a")));

    // 第一条失败后，第二条必须被调度器拉起并同样跑完（失败）终态。
    QTRY_VERIFY_WITH_TIMEOUT(started.contains(QStringLiteral("dl-fail-b")), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(failed.contains(QStringLiteral("dl-fail-b")), 5000);
    QVERIFY(!coordinator.isActive(QStringLiteral("dl-fail-b")));

    coordinator.shutdown();
}

/// @brief 回归：同 ID 重复提交替换旧请求；shutdown 丢弃排队请求不再启动。
/// @note 本地服务拖住首个响应，让活动任务停在等待阶段，便于观察替换与关闭。
void IntegrationTest::hlsCacheCoordinatorShutdownDropsPending()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, QByteArray(),
                                 QByteArrayLiteral("application/vnd.apple.mpegurl"), -1,
                                 {}, 3000);
    };

    HttpClient http;
    HlsCacheCoordinator coordinator(&http);
    int sameStarts = 0;
    int queuedStarts = 0;
    QObject::connect(&coordinator, &HlsCacheCoordinator::requestStarted, &coordinator,
                     [&](const QString &requestId, const MediaItem &) {
                         if (requestId == QStringLiteral("dl-same"))
                             ++sameStarts;
                         else if (requestId == QStringLiteral("dl-queued"))
                             ++queuedStarts;
                     });

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("协调器替换与关闭条目");
    item.url = server.url(QStringLiteral("/coordinator-shutdown/same.m3u8"));
    item.online = true;

    QVERIFY(coordinator.requestDownload(QStringLiteral("dl-same"), item, item.url, {}));
    QTRY_COMPARE_WITH_TIMEOUT(sameStarts, 1, 2000);
    QVERIFY(coordinator.isActive(QStringLiteral("dl-same")));

    // 同 ID 再次提交：旧活动任务必须先停掉，新请求重新启动。
    QVERIFY(coordinator.requestDownload(QStringLiteral("dl-same"), item, item.url, {}));
    QTRY_COMPARE_WITH_TIMEOUT(sameStarts, 2, 2000);
    QVERIFY(coordinator.isActive(QStringLiteral("dl-same")));

    MediaItem queued = item;
    queued.title = QStringLiteral("协调器排队条目");
    queued.url = server.url(QStringLiteral("/coordinator-shutdown/queued.m3u8"));
    QVERIFY(coordinator.requestDownload(QStringLiteral("dl-queued"), queued, queued.url, {}));
    QVERIFY(!coordinator.isActive(QStringLiteral("dl-queued")));
    QCOMPARE(queuedStarts, 0);

    coordinator.shutdown();
    QVERIFY(!coordinator.isActive(QStringLiteral("dl-same")));
    // 关闭后不能再有排队任务被拉起。
    QTest::qWait(300);
    QCOMPARE(queuedStarts, 0);
}

/// @brief 回归：构建器无法启动（直链 MP4 不是 HLS）时必须回 requestRejected，
///        不能只发 requestStarted 后静默卡住，也不能堵住后面的排队请求。
void IntegrationTest::hlsCacheCoordinatorRejectsUncacheableRequest()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        // 请求不该真正发出：拒绝发生在上游访问之前。
        LocalHttpServer::respond(socket, 200, QByteArrayLiteral("plain"), "video/mp4");
    };

    HttpClient http;
    HlsCacheCoordinator coordinator(&http);
    QStringList started;
    QStringList rejected;
    QObject::connect(&coordinator, &HlsCacheCoordinator::requestStarted, &coordinator,
                     [&started](const QString &requestId, const MediaItem &) {
                         started.append(requestId);
                     });
    QObject::connect(&coordinator, &HlsCacheCoordinator::requestRejected, &coordinator,
                     [&rejected](const QString &requestId, const MediaItem &,
                                 const QString &) { rejected.append(requestId); });

    auto makeItem = [&server](const QString &name) {
        MediaItem item;
        item.type = MediaType::Video;
        item.title = name;
        item.online = true;
        // 直链 MP4 走 StreamProxy 整段落盘，不该再进 HLS 缓存构建器。
        item.url = server.url(QStringLiteral("/direct/") + name + QStringLiteral(".mp4"));
        return item;
    };
    const MediaItem first = makeItem(QStringLiteral("直链甲"));
    const MediaItem second = makeItem(QStringLiteral("直链乙"));

    QVERIFY(coordinator.requestDownload(QStringLiteral("dl-direct-a"), first, first.url, {}));
    QVERIFY(coordinator.requestDownload(QStringLiteral("dl-direct-b"), second, second.url, {}));

    QTRY_VERIFY_WITH_TIMEOUT(rejected.contains(QStringLiteral("dl-direct-a")), 3000);
    QTRY_VERIFY_WITH_TIMEOUT(rejected.contains(QStringLiteral("dl-direct-b")), 3000);
    // 拒绝不是“启动成功”：不能给下载列表发 requestStarted 假进度。
    QVERIFY(started.isEmpty());
    QVERIFY(!coordinator.isActive(QStringLiteral("dl-direct-a")));
    QVERIFY(!coordinator.isActive(QStringLiteral("dl-direct-b")));
    // 拒绝发生在上游之前：本地服务一次请求都不该收到。
    QCOMPARE(server.requests.size(), 0);
    coordinator.shutdown();
}

/// @brief 回归：频谱分析必须从播放器 PCM 提取能量，播放器缺失时拒绝采集，
///        无新数据 150ms 后衰减为静音，停止采集后不再发帧。
void IntegrationTest::audioSpectrumAnalyzerEmitsLevelsAndIdleSilence()
{
    // 播放器先于分析器构造：分析器析构会解绑播放器的音频缓冲输出，
    // 反过来销毁顺序会让 m_player 悬空。
    QMediaPlayer player;
    AudioSpectrumAnalyzer analyzer;

    int unavailableCount = 0;
    QVector<QVector<float>> received;
    QObject::connect(&analyzer, &AudioSpectrumAnalyzer::unavailable, &analyzer,
                     [&unavailableCount](const QString &) { ++unavailableCount; });
    QObject::connect(&analyzer, &AudioSpectrumAnalyzer::levelsChanged, &analyzer,
                     [&received](const QVector<float> &levels) { received.append(levels); });

    // 未绑定播放器：开始采集必须拒绝并发出一次 unavailable，界面继续拟真动画。
    analyzer.startCapture();
    QVERIFY(!analyzer.isCapturing());
    QCOMPARE(unavailableCount, 1);

    analyzer.attachPlayer(&player);
    analyzer.startCapture();
    QVERIFY(analyzer.isCapturing());

    QAudioFormat format;
    format.setSampleRate(48000);
    format.setChannelCount(2);
    format.setSampleFormat(QAudioFormat::Int16);
    QVERIFY(format.isValid());

    auto makeTone = [&format](double hz, int frames) {
        QByteArray pcm(frames * format.bytesPerFrame(), Qt::Uninitialized);
        qint16 *samples = reinterpret_cast<qint16 *>(pcm.data());
        for (int i = 0; i < frames; ++i) {
            const double value =
                0.5
                * std::sin(2.0 * 3.14159265358979323846 * hz * i
                           / double(format.sampleRate()));
            const qint16 pcmValue = qint16(qBound(-32767.0, value * 32767.0, 32767.0));
            samples[i * 2] = pcmValue;
            samples[i * 2 + 1] = pcmValue;
        }
        return QAudioBuffer(pcm, format);
    };

    const auto feed = [&analyzer](const QAudioBuffer &buffer) {
        return QMetaObject::invokeMethod(&analyzer, "onAudioBuffer", Qt::DirectConnection,
                                         Q_ARG(QAudioBuffer, buffer));
    };

    // 33ms 节流：第一窗只进缓存不出帧，第二窗才分析。
    QVERIFY(feed(makeTone(440.0, SpectrumMath::kFftSize)));
    QCOMPARE(received.size(), 0);
    QTest::qWait(40);
    QVERIFY(feed(makeTone(440.0, SpectrumMath::kFftSize)));
    QCOMPARE(received.size(), 1);
    QCOMPARE(received.last().size(), SpectrumMath::kBandCount);

    int peakBand = 0;
    for (int i = 1; i < received.last().size(); ++i) {
        if (received.last().at(i) > received.last().at(peakBand))
            peakBand = i;
    }
    // 440Hz 落在第 18 段附近；起音平滑 0.45 后仍有明显能量。
    QVERIFY(qAbs(peakBand - 18) <= 3);
    const float loudPeak = received.last().at(peakBand);
    QVERIFY(loudPeak > 0.25f);

    // 不再喂数据：150ms 后空闲计时器持续送零，平滑衰减必须把能量压下去。
    QTest::qWait(500);
    QVERIFY(received.size() > 1);
    float idlePeak = 0.0f;
    for (float level : received.last())
        idlePeak = qMax(idlePeak, level);
    QVERIFY2(idlePeak < loudPeak * 0.5f,
             qPrintable(QStringLiteral("静音衰减后仍有 %1，起始峰值 %2")
                            .arg(idlePeak)
                            .arg(loudPeak)));

    // 停止采集后空闲计时器必须停掉，不能再发帧。
    analyzer.stopCapture();
    QVERIFY(!analyzer.isCapturing());
    const int framesAtStop = received.size();
    QTest::qWait(200);
    QCOMPARE(received.size(), framesAtStop);
}

void IntegrationTest::hlsCacheBuilderKeepsTrackPathsDistinct()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过独立音轨目标路径测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString videoTs = m_tempDir.filePath(QStringLiteral("track-video.ts"));
    const QString audioTs = m_tempDir.filePath(QStringLiteral("track-audio.ts"));
    QFile::remove(videoTs);
    QFile::remove(audioTs);

    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-t"), QStringLiteral("1"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-an"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), videoTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("1"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-vn"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), audioTs});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);

    QFile videoFile(videoTs);
    QFile audioFile(audioTs);
    QVERIFY(videoFile.open(QIODevice::ReadOnly));
    QVERIFY(audioFile.open(QIODevice::ReadOnly));
    const QByteArray videoBody = videoFile.readAll();
    const QByteArray audioBody = audioFile.readAll();

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray master =
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud1\",NAME=\"A\",DEFAULT=YES,"
        "URI=\"audio.m3u8\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2500000,RESOLUTION=160x90,CODECS=\"mp2v\","
        "AUDIO=\"aud1\"\n"
        "video.m3u8\n";
    const QByteArray videoPlaylist =
        "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
        "#EXTINF:1.0,\nvideo-seg.ts\n#EXT-X-ENDLIST\n";
    const QByteArray audioPlaylist =
        "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:1\n"
        "#EXTINF:1.0,\naudio-seg.ts\n#EXT-X-ENDLIST\n";
    server.handler = [videoBody, audioBody, master, videoPlaylist, audioPlaylist](
                         const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QStringLiteral("/tracks/master.m3u8"))
            LocalHttpServer::respond(socket, 200, master, "application/vnd.apple.mpegurl");
        else if (request.path == QStringLiteral("/tracks/video.m3u8"))
            LocalHttpServer::respond(socket, 200, videoPlaylist,
                                     "application/vnd.apple.mpegurl");
        else if (request.path == QStringLiteral("/tracks/audio.m3u8"))
            LocalHttpServer::respond(socket, 200, audioPlaylist,
                                     "application/vnd.apple.mpegurl");
        else if (request.path == QStringLiteral("/tracks/video-seg.ts"))
            LocalHttpServer::respond(socket, 200, videoBody, "video/mp2t", -1, {}, 1200);
        else if (request.path == QStringLiteral("/tracks/audio-seg.ts"))
            LocalHttpServer::respond(socket, 200, audioBody, "video/mp2t", -1, {}, 1200);
        else
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("双轨路径测试");
    item.url = server.url(QStringLiteral("/tracks/master.m3u8"));
    item.online = true;

    HttpClient http;
    HlsCacheBuilder builder(&http);
    const QUrl videoUrl = server.url(QStringLiteral("/tracks/video.m3u8"));
    const QUrl audioUrl = server.url(QStringLiteral("/tracks/audio.m3u8"));
    builder.setPlaybackTrackResolvers([videoUrl] { return videoUrl; },
                                      [audioUrl] { return audioUrl; });

    const QString base = MediaCache::filePathForItem(item);
    const QString videoState = base + QStringLiteral(".video.resume.json");
    const QString audioState = base + QStringLiteral(".audio.resume.json");
    // 模拟旧缺陷留下的状态：两条轨道都写在公共 media.ts。修复后这类状态必须
    // 被拒绝，否则再次启动仍会把双轨指到同一文件。
    QVERIFY(QDir().mkpath(QFileInfo(base).absolutePath()));
    // 目录非空但没有身份标记时 start() 会认为目录属于别的条目并改到 " (2)"，
    // 这里先登记身份，让旧续传状态落在真正的缓存目录里。
    QVERIFY(MediaCache::writePartialIdentity(base, MediaCache::cacheIdentity(item)));
    auto writeLegacyResume = [](const QString &path, const QString &target) {
        QJsonObject object;
        object.insert(QStringLiteral("version"), 1);
        object.insert(QStringLiteral("targetPath"), target);
        object.insert(QStringLiteral("bytesWritten"), 4096);
        object.insert(QStringLiteral("segmentIndex"), 1);
        object.insert(QStringLiteral("segmentCount"), 1);
        object.insert(QStringLiteral("fingerprint"), QStringLiteral("legacy"));
        object.insert(QStringLiteral("completed"), true);
        QFile file(path);
        return file.open(QIODevice::WriteOnly)
               && file.write(QJsonDocument(object).toJson(QJsonDocument::Compact)) > 0;
    };
    QVERIFY(writeLegacyResume(videoState, base + QStringLiteral(".ts")));
    QVERIFY(writeLegacyResume(audioState, base + QStringLiteral(".ts")));

    // 旧缺陷还可能把分片索引指向公共 media.ts；文件本身存在时，播放代理会
    // 在修复后的新轨道下载完成前继续命中这段旧字节。
    const QString legacyTrack = base + QStringLiteral(".ts");
    const QString legacyMp4 = base + QStringLiteral(".mp4");
    QFile legacyBody(legacyTrack);
    QVERIFY(legacyBody.open(QIODevice::WriteOnly));
    QVERIFY(legacyBody.write(QByteArrayLiteral("legacy-media-bytes")) > 0);
    legacyBody.close();
    QFile legacyMp4Body(legacyMp4);
    QVERIFY(legacyMp4Body.open(QIODevice::WriteOnly));
    QVERIFY(legacyMp4Body.write(QByteArrayLiteral("legacy-mp4-bytes")) > 0);
    legacyMp4Body.close();
    const QUrl legacySegment = server.url(QStringLiteral("/tracks/video-seg.ts"));
    const QString identity = MediaCache::cacheIdentity(item);
    HlsPreloadEntry legacyEntry;
    legacyEntry.url = legacySegment;
    legacyEntry.filePath = legacyTrack;
    legacyEntry.offset = 0;
    legacyEntry.size = 8;
    legacyEntry.contentType = QByteArrayLiteral("video/mp2t");
    HlsPreloadIndex::instance().openJournal(base + QStringLiteral(".preload.jsonl"));
    HlsPreloadIndex::instance().record(identity, legacyEntry);
    HlsPreloadSlice staleSlice;
    QVERIFY(HlsPreloadIndex::instance().find(identity, legacySegment, QByteArray(),
                                             &staleSlice));

    bool completed = false;
    bool failed = false;
    QString failureMessage;
    connect(&builder, &HlsCacheBuilder::completed, &builder,
            [&](const MediaItem &, const QString &) { completed = true; });
    connect(&builder, &HlsCacheBuilder::failed, &builder,
            [&](const MediaItem &, const QString &message) {
                failed = true;
                failureMessage = message;
            });
    QVERIFY(builder.start(item));
    // start 会重新打开索引日志并清掉公共 media.ts 目标，旧切片不能继续命中。
    QVERIFY(!HlsPreloadIndex::instance().find(identity, legacySegment, QByteArray(),
                                              &staleSlice));

    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(videoState) && QFileInfo::exists(audioState),
                             10000);
    auto targetPathOf = [](const QString &path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return QString();
        return QJsonDocument::fromJson(file.readAll()).object()
            .value(QStringLiteral("targetPath")).toString();
    };
    // 续传状态先在固定基名登记，分片列表确认后才改成 .ts；等两条都完成切换。
    QString videoTarget;
    QString audioTarget;
    QTRY_VERIFY_WITH_TIMEOUT(
        ([&] {
            videoTarget = targetPathOf(videoState);
            audioTarget = targetPathOf(audioState);
            return videoTarget.endsWith(QStringLiteral(".ts"))
                   && audioTarget.endsWith(QStringLiteral(".ts"))
                   // 旧状态里的公共 media.ts 必须已被新任务改写掉。
                   && videoTarget != base + QStringLiteral(".ts")
                   && audioTarget != base + QStringLiteral(".ts");
        }()),
        10000);
    // 两条轨道必须以各自基名落盘；若都退化成 media.ts，会并发写同一个文件。
    QCOMPARE(videoTarget, base + QStringLiteral(".video.ts"));
    QCOMPARE(audioTarget, base + QStringLiteral(".audio.ts"));
    QVERIFY(videoTarget != audioTarget);

    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 40000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QVERIFY(QFileInfo(MediaCache::completeFileForItem(item)).size() > 0);

    // 旧版本缺陷留下的公共 media.ts/.mp4 必须随轨道清理一起回收。
    builder.cancelAndRemove();
    QVERIFY(!builder.start(MediaItem()));
    QVERIFY(!QFileInfo::exists(legacyTrack));
    QVERIFY(!QFileInfo::exists(legacyMp4));
}

void IntegrationTest::mediaCacheRemovesHashedFallback()
{
    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("回退缓存清理");
    item.url = QUrl(QStringLiteral("https://example.com/watch?id=1"));
    item.online = true;

    const QString root = QDir::cleanPath(MediaCache::rootDir());
    const QString base = MediaCache::entryBaseName(item);
    QVERIFY(QDir().mkpath(root));
    // 占满 1000 个常规候选位，并给每个候选写入别的身份，逼 filePathForItem 走短哈希兜底。
    for (int index = 0; index < 1000; ++index) {
        const QString name = index <= 0
                                 ? base
                                 : QStringLiteral("%1 (%2)").arg(base).arg(index + 1);
        const QString body = root + QLatin1Char('/') + name + QStringLiteral("/media");
        QVERIFY(QDir().mkpath(QFileInfo(body).absolutePath()));
        QFile file(body);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write("x", 1) == 1);
        file.close();
        QVERIFY(MediaCache::writeState(body, QStringLiteral("other-%1").arg(index), item.url,
                                      QByteArrayLiteral("video/mp4"), 1, true));
    }

    const QString fallback = MediaCache::filePathForItem(item);
    QVERIFY(fallback.contains(QStringLiteral("__")));
    QVERIFY(QDir().mkpath(QFileInfo(fallback).absolutePath()));
    QFile fallbackBody(fallback);
    QVERIFY(fallbackBody.open(QIODevice::WriteOnly));
    QVERIFY(fallbackBody.write("fallback", 8) == 8);
    fallbackBody.close();
    QVERIFY(MediaCache::writeState(fallback, MediaCache::cacheIdentity(item), item.url,
                                  QByteArrayLiteral("video/mp4"), 8, true));

    QVERIFY(MediaCache::removeForItem(item));
    QVERIFY(!QFileInfo::exists(fallback));
    QVERIFY(!QFileInfo::exists(MediaCache::metaPathForFile(fallback)));
    // 兜底路径之前的第一个候选属于别的条目，不能被误删。
    const QString first = root + QLatin1Char('/') + base + QStringLiteral("/media");
    QVERIFY(QFileInfo::exists(first));
    QVERIFY(QFileInfo::exists(MediaCache::metaPathForFile(first)));
}

void IntegrationTest::mediaCacheRemovalSkipsOtherPartial()
{
    MediaItem keep;
    keep.type = MediaType::Video;
    keep.title = QStringLiteral("同名半成品保护");
    keep.url = QUrl(QStringLiteral("https://example.com/watch?id=1"));
    keep.online = true;

    MediaItem remove;
    remove.type = MediaType::Video;
    remove.title = keep.title;
    remove.url = QUrl(QStringLiteral("https://example.com/watch?id=2"));
    remove.online = true;

    // 同一标题下先让另一条目占用候选 0 的半成品目录。
    const QString body = MediaCache::filePathForItem(keep);
    QVERIFY(QDir().mkpath(QFileInfo(body).absolutePath()));
    QFile file(body);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.write("partial", 7) == 7);
    file.close();
    QVERIFY(MediaCache::writePartialIdentity(body, MediaCache::cacheIdentity(keep)));

    // 删除另一条同名条目不能把这份半成品当成孤儿清掉。
    QVERIFY(MediaCache::removeForItem(remove));
    QVERIFY(QFileInfo::exists(body));
    QCOMPARE(MediaCache::readPartialIdentity(body), MediaCache::cacheIdentity(keep));
}


void IntegrationTest::mediaCacheManagedPathIgnoresWindowsCase()
{
#ifdef Q_OS_WIN
    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("缓存路径大小写");
    item.url = QUrl(QStringLiteral("https://example.com/case.mp3"));
    item.online = true;

    const QString body = MediaCache::filePathForItem(item);
    QVERIFY(QDir().mkpath(QFileInfo(body).absolutePath()));
    QFile file(body);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QVERIFY(file.write("case") > 0);
    file.close();

    // 状态文件里的旧路径可能把盘符或目录写成不同大小写。Windows 文件系统
    // 仍能定位同一个文件，归属判断也必须按不区分大小写处理，不能把有效
    // 缓存误判成根外路径后丢弃清理标记。
    QString alternate = body;
    for (QChar &character : alternate) {
        if (character.isUpper())
            character = character.toLower();
        else if (character.isLower())
            character = character.toUpper();
    }
    QVERIFY(alternate != body);
    QVERIFY(MediaCache::isManagedCachePath(alternate));
    QVERIFY(MediaCache::removeCachePath(alternate));
    QVERIFY(!QFileInfo::exists(body));
    // 音乐正文的父目录就是缓存根；大小写不同也不能把整个缓存根删掉。
    QVERIFY(QDir(MediaCache::rootDir()).exists());
#else
    QSKIP("大小写不敏感路径只在 Windows 生效");
#endif
}

void IntegrationTest::hlsCacheBuilderMergesSingleFileAudio()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过单文件 HLS 音轨合并测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    const QString videoPath = m_tempDir.filePath(QStringLiteral("single-video.mp4"));
    const QString audioPath = m_tempDir.filePath(QStringLiteral("single-audio.mp4"));
    QFile::remove(videoPath);
    QFile::remove(audioPath);
    auto generate = [&ffmpeg](const QStringList &args) {
        QProcess process;
        process.start(ffmpeg, args);
        return process.waitForFinished(30000) && process.exitCode() == 0;
    };
    QVERIFY(generate({QStringLiteral("-y"), QStringLiteral("-nostdin"),
                      QStringLiteral("-loglevel"), QStringLiteral("error"),
                      QStringLiteral("-f"), QStringLiteral("lavfi"),
                      QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                      QStringLiteral("-t"), QStringLiteral("2"),
                      QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
                      QStringLiteral("-q:v"), QStringLiteral("5"),
                      QStringLiteral("-f"), QStringLiteral("mp4"), videoPath}));
    QVERIFY(generate({QStringLiteral("-y"), QStringLiteral("-nostdin"),
                      QStringLiteral("-loglevel"), QStringLiteral("error"),
                      QStringLiteral("-f"), QStringLiteral("lavfi"),
                      QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                      QStringLiteral("-t"), QStringLiteral("2"),
                      QStringLiteral("-c:a"), QStringLiteral("aac"),
                      QStringLiteral("-b:a"), QStringLiteral("64k"),
                      QStringLiteral("-f"), QStringLiteral("mp4"), audioPath}));
    const qint64 videoBytes = QFileInfo(videoPath).size();
    QFile videoFile(videoPath);
    QVERIFY(videoFile.open(QIODevice::ReadOnly));
    const QByteArray videoBody = videoFile.readAll();
    QFile audioFile(audioPath);
    QVERIFY(audioFile.open(QIODevice::ReadOnly));
    const QByteArray audioBody = audioFile.readAll();
    QVERIFY(videoBytes > 0);
    QVERIFY(audioBody.size() > 0);

    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray masterBody = QByteArrayLiteral(
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud1\",NAME=\"English\",DEFAULT=YES,"
        "URI=\"audio/prog.m3u8\"\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=2500000,RESOLUTION=160x90,CODECS=\"mp4v\" "
        "AUDIO=\"aud1\"\n"
        "low/prog.m3u8\n"
        "#EXT-X-STREAM-INF:BANDWIDTH=5000000,RESOLUTION=160x90,CODECS=\"mp4v\" "
        "AUDIO=\"aud1\"\n"
        "high/prog.m3u8\n");
    const QByteArray videoPlaylist = QStringLiteral(
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:2\n"
        "#EXTINF:2.0,\n"
        "#EXT-X-BYTERANGE:%1@0\n"
        "video.mp4\n"
        "#EXT-X-ENDLIST\n").arg(videoBytes).toUtf8();
    const QByteArray audioPlaylist = QStringLiteral(
        "#EXTM3U\n"
        "#EXT-X-VERSION:7\n"
        "#EXT-X-TARGETDURATION:2\n"
        "#EXTINF:2.0,\n"
        "#EXT-X-BYTERANGE:%1@0\n"
        "audio.mp4\n"
        "#EXT-X-ENDLIST\n").arg(audioBody.size()).toUtf8();

    server.handler = [masterBody, videoPlaylist, audioPlaylist, videoBody,
                      audioBody](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QStringLiteral("/media/master.m3u8")) {
            LocalHttpServer::respond(socket, 200, masterBody,
                                     "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/media/high/prog.m3u8")
                   || request.path == QStringLiteral("/media/low/prog.m3u8")) {
            LocalHttpServer::respond(socket, 200, videoPlaylist,
                                     "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/media/audio/prog.m3u8")) {
            LocalHttpServer::respond(socket, 200, audioPlaylist,
                                     "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/media/high/video.mp4")) {
            LocalHttpServer::respond(socket, 200, videoBody, "video/mp4");
        } else if (request.path == QStringLiteral("/media/audio/audio.mp4")) {
            LocalHttpServer::respond(socket, 200, audioBody, "audio/mp4");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("单文件音轨合并测试");
    item.url = server.url(QStringLiteral("/media/master.m3u8"));
    item.online = true;

    HttpClient http;
    HlsCacheBuilder builder(&http);
    const QUrl highUrl = server.url(QStringLiteral("/media/high/prog.m3u8"));
    const QUrl audioUrl = server.url(QStringLiteral("/media/audio/prog.m3u8"));
    builder.setPlaybackTrackResolvers([highUrl] { return highUrl; },
                                      [audioUrl] { return audioUrl; });

    bool completed = false;
    bool failed = false;
    QString completedPath;
    QString failureMessage;
    connect(&builder, &HlsCacheBuilder::completed, &builder,
            [&](const MediaItem &, const QString &path) {
                completed = true;
                completedPath = path;
            });
    connect(&builder, &HlsCacheBuilder::failed, &builder,
            [&](const MediaItem &, const QString &message) {
                failed = true;
                failureMessage = message;
            });

    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 40000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(MediaCache::completeFileForItem(item), completedPath);
    QVERIFY(QFileInfo(completedPath).size() > videoBytes);

    // 单文件视频和独立音轨都走了整文件直下，不再发分片请求；
    // 中间 .video/.audio 轨道文件必须清理干净。
    int mediaRequests = 0;
    for (const auto &request : server.requests) {
        if (request.path.endsWith(QByteArrayLiteral("video.mp4"))
            || request.path.endsWith(QByteArrayLiteral("audio.mp4"))) {
            ++mediaRequests;
        }
        QVERIFY(!request.path.contains(QByteArrayLiteral(".ts")));
    }
    QCOMPARE(mediaRequests, 2);
    QVERIFY(!QFileInfo::exists(completedPath + QStringLiteral(".video")));
    QVERIFY(!QFileInfo::exists(completedPath + QStringLiteral(".audio")));

    // 用 ffmpeg 实际解码一遍，确认产物同时含视频和独立音轨。
    QProcess probe;
    probe.start(ffmpeg, {QStringLiteral("-hide_banner"), QStringLiteral("-i"),
                         completedPath, QStringLiteral("-f"), QStringLiteral("null"),
                         QStringLiteral("-")});
    QVERIFY(probe.waitForFinished(30000));
    const QString probeLog = QString::fromUtf8(probe.readAllStandardError());
    QVERIFY2(probe.exitCode() == 0, qPrintable(probeLog));
    QVERIFY2(probeLog.contains(QStringLiteral("Video:")), qPrintable(probeLog));
    QVERIFY2(probeLog.contains(QStringLiteral("Audio:")), qPrintable(probeLog));

    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::hlsCacheBuilderFollowsRealAppleStream()
{
    // 真实公网流默认跳过，避免 CI/离线环境失败；手动验收时设置该环境变量。
    if (!qEnvironmentVariableIsSet("MVP_REAL_APPLE_HLS"))
        QSKIP("未设置 MVP_REAL_APPLE_HLS，跳过真实 Apple 单文件 HLS 验收");
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过真实 Apple 单文件 HLS 验收");

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("Apple 单文件 HLS 验收");
    item.url = QUrl(QStringLiteral(
        "https://devstreaming-cdn.apple.com/videos/streaming/examples/"
        "img_bipbop_adv_example_fmp4/master.m3u8"));
    item.online = true;
    // 模拟播放器当前打开的是 v4 视频和 a1 音轨；缓存必须跟随这两个地址，
    // 而不是主列表里带宽最高的 v9。
    const QUrl video(QStringLiteral(
        "https://devstreaming-cdn.apple.com/videos/streaming/examples/"
        "img_bipbop_adv_example_fmp4/v4/prog_index.m3u8"));
    const QUrl audio(QStringLiteral(
        "https://devstreaming-cdn.apple.com/videos/streaming/examples/"
        "img_bipbop_adv_example_fmp4/a1/prog_index.m3u8"));

    HttpClient http;
    HlsCacheBuilder builder(&http);
    builder.setPlaybackTrackResolvers([video] { return video; },
                                      [audio] { return audio; });
    bool completed = false;
    bool failed = false;
    QString completedPath;
    QString failureMessage;
    QStringList details;
    connect(&builder, &HlsCacheBuilder::completed, &builder,
            [&](const MediaItem &, const QString &path) {
                completed = true;
                completedPath = path;
            });
    connect(&builder, &HlsCacheBuilder::failed, &builder,
            [&](const MediaItem &, const QString &message) {
                failed = true;
                failureMessage = message;
            });
    connect(&builder, &HlsCacheBuilder::progressChanged, &builder,
            [&](const MediaItem &, int, const QString &detail) { details.append(detail); });

    QVERIFY(builder.start(item));
    QTRY_VERIFY_WITH_TIMEOUT(completed || failed, 300000);
    QVERIFY2(!failed, qPrintable(failureMessage));
    QVERIFY(completed);
    QCOMPARE(MediaCache::completeFileForItem(item), completedPath);
    QVERIFY(QFileInfo(completedPath).size() > 70'000'000);
    QVERIFY(!QFileInfo::exists(completedPath + QStringLiteral(".video")));
    QVERIFY(!QFileInfo::exists(completedPath + QStringLiteral(".audio")));
    QVERIFY(!details.isEmpty());

    MediaCache::State state;
    QVERIFY(MediaCache::readState(completedPath, &state));
    QCOMPARE(state.extension, QStringLiteral(".mp4"));
    QCOMPARE(state.contentType, QByteArrayLiteral("video/mp4"));

    QProcess probe;
    probe.start(MediaRemux::ffmpegExecutable(),
                {QStringLiteral("-hide_banner"), QStringLiteral("-i"), completedPath});
    QVERIFY(probe.waitForFinished(60000));
    const QString probeLog = QString::fromUtf8(probe.readAllStandardError());
    QVERIFY2(probeLog.contains(QStringLiteral("Video:")), qPrintable(probeLog));
    QVERIFY2(probeLog.contains(QStringLiteral("Audio:")), qPrintable(probeLog));

    QVERIFY(MediaCache::removeForItem(item));
}

void IntegrationTest::lyricsServiceCachesOnlinePayload()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray payload = QByteArrayLiteral(
        "{\"lrc\":{\"lyric\":\"[00:01.00]第一句\\n[00:02.00]第二句\"}}");
    server.handler = [payload](const LocalHttpServer::Request &request,
                               QTcpSocket *socket) {
        if (request.path.startsWith("/lyric"))
            LocalHttpServer::respond(socket, 200, payload, "application/json");
        else
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    MediaItem music;
    music.type = MediaType::Music;
    music.title = QStringLiteral("在线歌词缓存测试");
    music.url = QUrl(QStringLiteral("https://music.example.com/song.mp3?id=42"));
    music.lyricUrl = server.url(QStringLiteral("/lyric?id=42"));
    music.online = true;

    HttpClient http;
    LyricsService service(&http);
    int ready = 0;
    connect(&service, &LyricsService::lyricsReady, &service,
            [&](const QVector<LrcLine> &) { ++ready; });
    service.load(music.lyricUrl, music);
    QTRY_COMPARE_WITH_TIMEOUT(ready, 1, 5000);
    QCOMPARE(server.requests.size(), 1);

    QByteArray cachedPayload;
    QVERIFY(LyricsCache::load(music, &cachedPayload));
    QCOMPARE(cachedPayload, payload);

    // 第二次加载同一首歌必须命中磁盘缓存，不再请求歌词接口。
    LyricsService cachedService(&http);
    int cachedReady = 0;
    connect(&cachedService, &LyricsService::lyricsReady, &cachedService,
            [&](const QVector<LrcLine> &) { ++cachedReady; });
    cachedService.load(music.lyricUrl, music);
    QCOMPARE(cachedReady, 1);
    QCOMPARE(server.requests.size(), 1);

    QVERIFY(LyricsCache::removeForItem(music));
}

void IntegrationTest::downloadTaskAllowsVodWithoutEndList()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-PLAYLIST-TYPE:VOD\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXTINF:1.0,\n"
        "seg0.bin\n";
    const QByteArray segment("vod-segment");
    server.handler = [playlist, segment](const LocalHttpServer::Request &request,
                                         QTcpSocket *socket) {
        if (request.path == QStringLiteral("/vod/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/vod/seg0.bin")) {
            LocalHttpServer::respond(socket, 200, segment, "application/octet-stream");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    HttpClient http;
    const QString target = m_tempDir.filePath(QStringLiteral("vod-no-endlist.ts"));
    QFile::remove(target);
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/vod/index.m3u8")), target);
    QSignalSpy snapshot(task, &DownloadTask::snapshotAccepted);
    QSignalSpy succeeded(task, &DownloadTask::succeeded);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(succeeded.count() + failed.count() > 0, 10000);
    QCOMPARE(failed.count(), 0);
    QCOMPARE(succeeded.count(), 1);
    QCOMPARE(snapshot.count(), 1);
    QVERIFY(QFileInfo(target).size() > 0);
}

void IntegrationTest::downloadTaskRequiresConsentWithoutVod()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXTINF:1.0,\n"
        "seg0.bin\n";
    const QByteArray segment("forced-segment");
    server.handler = [playlist, segment](const LocalHttpServer::Request &request,
                                         QTcpSocket *socket) {
        if (request.path == QStringLiteral("/unknown/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/unknown/seg0.bin")) {
            LocalHttpServer::respond(socket, 200, segment, "application/octet-stream");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    HttpClient http;
    const QString target = m_tempDir.filePath(QStringLiteral("unknown-no-endlist.ts"));
    QFile::remove(target);

    // 没有 VOD 声明时默认拒绝，并明确告诉调用方需要确认。
    DownloadTask *task =
        DownloadTask::start(&http, server.url(QStringLiteral("/unknown/index.m3u8")), target);
    QSignalSpy consent(task, &DownloadTask::snapshotConsentRequired);
    QSignalSpy failed(task, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(failed.count() > 0, 10000);
    QCOMPARE(consent.count(), 1);
    QVERIFY(!QFileInfo::exists(target));

    // 用户确认后允许按当前分片下载，但结果必须标记为快照。
    QFile::remove(target);
    DownloadTask *forced =
        DownloadTask::start(&http, server.url(QStringLiteral("/unknown/index.m3u8")), target);
    forced->setAllowIncompletePlaylist(true);
    QSignalSpy forcedSnapshot(forced, &DownloadTask::snapshotAccepted);
    QSignalSpy forcedSucceeded(forced, &DownloadTask::succeeded);
    QSignalSpy forcedFailed(forced, &DownloadTask::failed);
    QTRY_VERIFY_WITH_TIMEOUT(forcedSucceeded.count() + forcedFailed.count() > 0, 10000);
    QCOMPARE(forcedFailed.count(), 0);
    QCOMPARE(forcedSucceeded.count(), 1);
    QCOMPARE(forcedSnapshot.count(), 1);
    QVERIFY(QFileInfo(target).size() > 0);
}

void IntegrationTest::downloadManagerForcesSnapshotOnlyAfterConsent()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXTINF:1.0,\n"
        "seg0.bin\n";
    const QByteArray segment("manager-forced-segment");
    server.handler = [playlist, segment](const LocalHttpServer::Request &request,
                                         QTcpSocket *socket) {
        if (request.path == QStringLiteral("/mgmt/index.m3u8")) {
            LocalHttpServer::respond(socket, 200, playlist, "application/vnd.apple.mpegurl");
        } else if (request.path == QStringLiteral("/mgmt/seg0.bin")) {
            LocalHttpServer::respond(socket, 200, segment, "application/octet-stream");
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    HttpClient http;
    DownloadManager manager(&http);
    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("无结束标记任务");
    item.url = server.url(QStringLiteral("/mgmt/index.m3u8"));
    item.online = true;
    const QString target = m_tempDir.filePath(QStringLiteral("manager-no-endlist.ts"));
    QFile::remove(target);

    const QString id = manager.enqueue(item, item.url, {}, target, true, 4096);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(manager.jobs().at(0).status,
                              DownloadJob::Status::Failed, 10000);
    QVERIFY(manager.jobs().at(0).needsSnapshotConsent);
    QVERIFY(!manager.jobs().at(0).snapshot);

    // 普通重试仍然拒绝，不能绕过产品确认。
    QVERIFY(manager.retryJob(id));
    QTRY_COMPARE_WITH_TIMEOUT(manager.jobs().at(0).status,
                              DownloadJob::Status::Failed, 10000);
    QVERIFY(manager.jobs().at(0).needsSnapshotConsent);

    // 显式授权后才允许快照下载，并持久化 snapshot 标记。
    QVERIFY(manager.retryJob(id, true));
    QTRY_VERIFY_WITH_TIMEOUT(manager.jobs().at(0).snapshot, 10000);
    QVERIFY(manager.jobs().at(0).allowIncomplete);
    QVERIFY(!manager.jobs().at(0).needsSnapshotConsent);

    manager.removeJob(id);
}

void IntegrationTest::mediaRemuxConvertsTsToMp4()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过内置转封装测试");

    const QString ffmpeg = MediaRemux::ffmpegExecutable();
    QVERIFY(!ffmpeg.isEmpty());

    const QString tsPath = m_tempDir.filePath(QStringLiteral("remux-sample.ts"));
    const QString mp4Path = m_tempDir.filePath(QStringLiteral("remux-sample.mp4"));
    QFile::remove(tsPath);
    QFile::remove(mp4Path);

    // 用 FFmpeg 自己生成 1 秒 MPEG-TS（LGPL 构建没有 libx264，用 mpeg2video）。
    QProcess generator;
    generator.start(ffmpeg, {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                             QStringLiteral("-loglevel"), QStringLiteral("error"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                             QStringLiteral("-f"), QStringLiteral("lavfi"),
                             QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                             QStringLiteral("-t"), QStringLiteral("1"),
                             QStringLiteral("-c:v"), QStringLiteral("mpeg2video"),
                             QStringLiteral("-c:a"), QStringLiteral("mp2"),
                             QStringLiteral("-f"), QStringLiteral("mpegts"), tsPath});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);
    QVERIFY(QFileInfo(tsPath).size() > 0);

    MediaRemux remux;
    QSignalSpy finished(&remux, &MediaRemux::finished);
    remux.remuxToMp4(tsPath, mp4Path);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, 30000);
    QCOMPARE(finished.first().at(0).toBool(), true);
    QCOMPARE(finished.first().at(1).toString(), mp4Path);
    QVERIFY(QFileInfo(mp4Path).size() > 0);
}

void IntegrationTest::streamProxyPreservesEncodedSegmentQuery()
{
    LocalHttpServer server;
    QVERIFY(server.start());

    // 签名查询串故意包含 %26/%3D：代理如果把 query 再解码一次，会变成
    // token=a&b=c，上游收到的签名就和播放列表里不一致。
    const QByteArray playlist =
        "#EXTM3U\n"
        "#EXT-X-VERSION:3\n"
        "#EXT-X-TARGETDURATION:1\n"
        "#EXT-X-MEDIA-SEQUENCE:0\n"
        "#EXTINF:1.0,\n"
        "seg.ts?token=a%26b%3Dc\n"
        "#EXT-X-ENDLIST\n";

    server.handler = [](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path.startsWith("/hls/seg.ts")) {
            LocalHttpServer::respond(socket, 200, QByteArray(32, 's'), "video/mp2t");
            return;
        }
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    StreamProxy proxy;
    QVERIFY(proxy.start());

    const QUrl playlistUrl = server.url(QStringLiteral("/hls/list.m3u8"));
    const QByteArray rewritten = HlsPlaylist::rewrite(
        playlist, playlistUrl,
        [&proxy](const QUrl &absolute) { return proxy.proxyUrlFor(absolute); });

    QString segmentLine;
    for (const QString &line : QString::fromUtf8(rewritten).split(QLatin1Char('\n'))) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty() && !trimmed.startsWith(QLatin1Char('#'))) {
            segmentLine = trimmed;
            break;
        }
    }
    QVERIFY(!segmentLine.isEmpty());

    const QUrl segmentUrl = QUrl::fromEncoded(segmentLine.toUtf8());
    HttpClient http;
    QNetworkReply *reply = http.get(segmentUrl);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, 5000);
    QVERIFY(HttpClient::isHttpSuccess(reply));
    reply->deleteLater();

    QCOMPARE(server.requests.size(), 1);
    QCOMPARE(server.requests.first().path,
             QByteArray("/hls/seg.ts?token=a%26b%3Dc"));
    proxy.shutdown();
}

void IntegrationTest::streamProxyServesFirstSegmentOfLongPlaylist()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path.startsWith("/hls/seg")) {
            LocalHttpServer::respond(socket, 200, QByteArray(64, 's'), "video/mp2t");
            return;
        }
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    // 复刻正片级长播放列表：2 秒一片、6000 片。旧令牌池只有 4096 个位置，
    // 重写后开头分片的 token 已被淘汰，播放器请求第一片就会 404。
    QByteArray playlist = "#EXTM3U\n#EXT-X-VERSION:3\n"
                          "#EXT-X-TARGETDURATION:2\n#EXT-X-PLAYLIST-TYPE:VOD\n";
    for (int i = 0; i < 6000; ++i) {
        playlist += "#EXTINF:2.0,\nseg";
        playlist += QByteArray::number(i);
        playlist += ".ts\n";
    }
    playlist += "#EXT-X-ENDLIST\n";

    StreamProxy proxy;
    QVERIFY(proxy.start());
    const QUrl playlistUrl = server.url(QStringLiteral("/hls/long.m3u8"));
    const QByteArray rewritten = HlsPlaylist::rewrite(
        playlist, playlistUrl,
        [&proxy](const QUrl &absolute) { return proxy.proxyUrlFor(absolute); });

    QString firstSegment;
    for (const QString &line : QString::fromUtf8(rewritten).split(QLatin1Char('\n'))) {
        const QString trimmed = line.trimmed();
        if (!trimmed.isEmpty() && !trimmed.startsWith(QLatin1Char('#'))) {
            firstSegment = trimmed;
            break;
        }
    }
    QVERIFY(!firstSegment.isEmpty());

    HttpClient http;
    QNetworkReply *reply = http.get(QUrl::fromEncoded(firstSegment.toUtf8()));
    QSignalSpy finished(reply, &QNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, 5000);
    QVERIFY(HttpClient::isHttpSuccess(reply));
    reply->deleteLater();

    QCOMPARE(server.requests.size(), 1);
    QCOMPARE(server.requests.first().path, QByteArray("/hls/seg0.ts"));
    proxy.shutdown();
}

void IntegrationTest::streamProxyDeduplicatesConcurrentHlsSegments()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray payload(4096, 'h');
    server.handler = [payload](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QByteArray("/hls/shared-seg.ts")) {
            // 故意延迟完整响应，让播放器和后台缓存两个客户端在响应头之前
            // 同时到达代理，覆盖最容易各自回源的竞态窗口。
            LocalHttpServer::respond(socket, 200, payload, "video/mp2t", -1, {}, 250);
        } else {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
        }
    };

    StreamProxy proxy;
    QVERIFY(proxy.start());
    const QUrl proxied = proxy.proxyUrlFor(server.url(QStringLiteral("/hls/shared-seg.ts")));
    QVERIFY(proxied.isValid());

    HttpClient first;
    HttpClient second;
    QNetworkReply *one = first.get(proxied);
    QNetworkReply *two = second.get(proxied);
    QVERIFY(one != nullptr);
    QVERIFY(two != nullptr);
    QSignalSpy firstFinished(one, &QNetworkReply::finished);
    QSignalSpy secondFinished(two, &QNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(firstFinished.count() > 0, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(secondFinished.count() > 0, 5000);

    // 两个客户端共用同一个代理分片条目，上游只能被请求一次。
    QCOMPARE(server.requests.size(), 1);
    QCOMPARE(server.requests.first().path, QByteArray("/hls/shared-seg.ts"));
    QVERIFY(HttpClient::isHttpSuccess(one));
    QVERIFY(HttpClient::isHttpSuccess(two));
    QCOMPARE(one->readAll(), payload);
    QCOMPARE(two->readAll(), payload);

    one->deleteLater();
    two->deleteLater();
    proxy.shutdown();
}

/// @brief 回归：播放器中途强制断开（拖动/停止会直接 abort 连接）后，
///        代理必须继续监听，且同一地址再次请求能拿到完整正文。
void IntegrationTest::streamProxySurvivesClientDisconnect()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray payload(96 * 1024, 'k');
    server.handler = [payload](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, payload, "video/mp4");
    };

    StreamProxy proxy;
    QVERIFY(proxy.start());
    const QUrl proxied = proxy.proxyUrlFor(server.url(QStringLiteral("/abort/body.mp4")));
    QVERIFY(proxied.isValid());

    // 手工 socket：只读到第一段正文就 abort，模拟播放器停止时的连接终止。
    QTcpSocket raw;
    raw.connectToHost(proxied.host(), static_cast<quint16>(proxied.port()));
    QVERIFY(raw.waitForConnected(3000));
    const QByteArray request = "GET " + proxied.path(QUrl::FullyEncoded).toUtf8()
                               + (proxied.query().isEmpty()
                                      ? QByteArray()
                                      : QByteArray("?") + proxied.query(QUrl::FullyEncoded).toUtf8())
                               + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    raw.write(request);
    QTRY_VERIFY_WITH_TIMEOUT(raw.bytesAvailable() > 0, 3000);
    raw.read(128);
    raw.abort();

    // 代理线程要处理断开事件；期间不能崩，也不能停止监听。
    QTest::qWait(150);
    QVERIFY(proxy.isListening());

    // 断开后同一地址再请求：正文必须完整，证明半条缓存被正确丢弃/续写。
    HttpClient client;
    QNetworkReply *reply = client.get(proxied);
    QVERIFY(reply != nullptr);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, 5000);
    QVERIFY(HttpClient::isHttpSuccess(reply));
    QCOMPARE(reply->readAll(), payload);
    reply->deleteLater();
    proxy.shutdown();
}

void IntegrationTest::streamProxyRetriesAfterFailedSegmentCache()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray payload(131072, 'f');
    const qint64 probeBytes = 16384;
    server.handler = [payload, probeBytes](const LocalHttpServer::Request &request,
                                           QTcpSocket *socket) {
        if (request.path != QByteArray("/hls/fail-seg.ts")) {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
            return;
        }
        const QByteArray range = request.headers.value("range");
        if (range.isEmpty()) {
            LocalHttpServer::respond(socket, 200, payload, "video/mp2t");
            return;
        }
        if (range == "bytes=0-" + QByteArray::number(probeBytes - 1)) {
            LocalHttpServer::respond(
                socket, 206, payload.left(int(probeBytes)), "video/mp2t", probeBytes,
                "Content-Range: bytes 0-" + QByteArray::number(probeBytes - 1) + "/"
                    + QByteArray::number(payload.size()) + "\r\n");
            return;
        }
        // 首片探测成功后让后续分片失败，制造一个“已标记 failed 但仍留在缓存表”
        // 的分片条目；下一次没有 Range 的播放请求必须能重新回源，而不是继续 502。
        LocalHttpServer::respond(socket, 500, {}, "text/plain");
    };

    StreamProxy proxy;
    QVERIFY(proxy.start());
    const QUrl proxied = proxy.proxyUrlFor(server.url(QStringLiteral("/hls/fail-seg.ts")));
    QVERIFY(proxied.isValid());

    HttpClient first;
    QNetworkReply *failedReply = first.get(proxied, "bytes=0-");
    QVERIFY(failedReply != nullptr);
    QSignalSpy failedFinished(failedReply, &QNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(failedFinished.count() > 0, 5000);
    QCOMPARE(failedReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 502);
    failedReply->deleteLater();
    // 首次请求会拆成“探测 + 3 个后续分片”，不能按总请求数断言；只确认
    // 失败阶段没有额外发起无 Range 的整段回源。
    QCOMPARE(countFullRequests(server), 0);

    HttpClient second;
    QNetworkReply *retry = second.get(proxied);
    QVERIFY(retry != nullptr);
    QSignalSpy retryFinished(retry, &QNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(retryFinished.count() > 0, 5000);
    QVERIFY(HttpClient::isHttpSuccess(retry));
    QCOMPARE(retry->readAll(), payload);
    QCOMPARE(countFullRequests(server), 1);

    retry->deleteLater();
    proxy.shutdown();
}

void IntegrationTest::streamProxyRetriesOnlyFailedRange()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray payload(131072, 'r');
    const qint64 probeBytes = 16384;
    // 总长 131072、探测 16384 后按 4 路拆分，第二段固定是 49152-81919。
    // 只让这一段第一次返回 500，其它段正常；修复后应只重取这 32768 字节，
    // 不能把第一段已缓存的 32768 字节丢掉再整片重下。
    const QByteArray failedRange = "bytes=49152-81919";
    QHash<QByteArray, int> rangeCounts;
    server.handler = [payload, probeBytes, failedRange, &rangeCounts](
                         const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path != QByteArray("/hls/partial-fail-seg.ts")) {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
            return;
        }
        const QByteArray range = request.headers.value("range");
        if (range.isEmpty()) {
            LocalHttpServer::respond(socket, 200, payload, "video/mp2t");
            return;
        }
        if (range == "bytes=0-" + QByteArray::number(probeBytes - 1)) {
            LocalHttpServer::respond(
                socket, 206, payload.left(int(probeBytes)), "video/mp2t", probeBytes,
                "Content-Range: bytes 0-" + QByteArray::number(probeBytes - 1) + "/"
                    + QByteArray::number(payload.size()) + "\r\n");
            return;
        }

        const int dash = range.indexOf('-');
        if (dash <= 6) {
            LocalHttpServer::respond(socket, 500, {}, "text/plain");
            return;
        }
        const qint64 start = range.mid(6, dash - 6).toLongLong();
        const qint64 end = range.mid(dash + 1).toLongLong();
        if (range == failedRange && rangeCounts.value(range) == 0) {
            ++rangeCounts[range];
            LocalHttpServer::respond(socket, 500, {}, "text/plain");
            return;
        }
        ++rangeCounts[range];
        const QByteArray chunk = payload.mid(int(start), int(end - start + 1));
        LocalHttpServer::respond(
            socket, 206, chunk, "video/mp2t", chunk.size(),
            "Content-Range: bytes " + QByteArray::number(start) + '-'
                + QByteArray::number(end) + "/" + QByteArray::number(payload.size())
                + "\r\n");
    };

    StreamProxy proxy;
    QVERIFY(proxy.start());
    const QUrl proxied =
        proxy.proxyUrlFor(server.url(QStringLiteral("/hls/partial-fail-seg.ts")));
    QVERIFY(proxied.isValid());

    HttpClient client;
    QNetworkReply *reply = client.get(proxied, "bytes=0-");
    QVERIFY(reply != nullptr);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, 10000);
    QVERIFY(HttpClient::isHttpSuccess(reply));
    QCOMPARE(reply->readAll(), payload);

    // 失败段至少被重取一次；另外三段必须仍只有第一次请求，没有被整片重下。
    QVERIFY(rangeCounts.value(failedRange) >= 2);
    QCOMPARE(rangeCounts.value(QByteArray("bytes=16384-49151")), 1);
    QCOMPARE(rangeCounts.value(QByteArray("bytes=81920-114687")), 1);
    QCOMPARE(rangeCounts.value(QByteArray("bytes=114688-131071")), 1);
    QCOMPARE(countFullRequests(server), 0);

    reply->deleteLater();
    proxy.shutdown();
}

void IntegrationTest::streamProxyReleaseCacheFileClosesEntry()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray body(4096, 'a');
    server.handler = [body](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QByteArray("/audio.mp3"))
            LocalHttpServer::respond(socket, 200, body, "audio/mpeg");
        else
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    const QString cachePath =
        m_tempDir.filePath(QStringLiteral("proxy-release/media"));
    QVERIFY(QDir().mkpath(QFileInfo(cachePath).absolutePath()));

    StreamProxy proxy;
    QVERIFY(proxy.start());
    const QUrl proxied = proxy.proxyUrlFor(server.url(QStringLiteral("/audio.mp3")), {},
                                           cachePath, QStringLiteral("test#release"));
    QVERIFY(proxied.isValid());

    HttpClient http;
    QNetworkReply *reply = http.get(proxied);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    QTRY_VERIFY_WITH_TIMEOUT(finished.count() > 0, 5000);
    QVERIFY(HttpClient::isHttpSuccess(reply));
    QCOMPARE(reply->readAll().size(), body.size());
    reply->deleteLater();

    // 代理为支持拖动会保留缓存条目和打开的文件句柄；删除条目前必须能把
    // 对应条目释放掉，否则 Windows 上 MediaCache::removeForItem 会一直失败。
    QTRY_COMPARE_WITH_TIMEOUT(proxy.cacheStats().entries, 1, 3000);
    proxy.releaseCacheFile(cachePath);
    QCOMPARE(proxy.cacheStats().entries, 0);
    QVERIFY(QFileInfo::exists(cachePath));
    QVERIFY(QFile::remove(cachePath));
    proxy.shutdown();
}

void IntegrationTest::searchTimeoutAbortsProvider()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    // 收到请求后故意不响应，让单源计时器成为唯一出口。
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *) {};

    SourceRegistry registry;
    QVERIFY(registry.load());
    QVERIFY(registry.replaceAll({makeSource(server.url(QStringLiteral("/search?q={keyword}")), 1000)}));
    // replaceAll 会补回缺失的内置源，而内置源默认启用；本用例要验证
    // “单源 1 秒超时”是唯一出口，必须停用真实网络源，否则 searchFinished
    // 会被网易云等公网请求拖到数秒后，超时断言就失去意义。
    for (const SourceConfig &source : registry.sources()) {
        if (source.id != QStringLiteral("local_test") && source.enabled)
            QVERIFY(registry.setEnabled(source.id, false));
    }
    QCOMPARE(registry.enabledSources().size(), 1);

    HttpClient http;
    SearchCoordinator coordinator(&registry, &http);

    QStringList failedSources;
    bool finished = false;
    connect(&coordinator, &SearchCoordinator::searchSucceeded, this,
            [&failedSources](const QVector<MediaItem> &, int, const QStringList &errors) {
                failedSources = errors;
            });
    connect(&coordinator, &SearchCoordinator::searchFinished, this,
            [&finished] { finished = true; });

    QElapsedTimer timer;
    timer.start();
    coordinator.search(QStringLiteral("测试"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 4000);
    QVERIFY(timer.elapsed() < 3500);
    QCOMPARE(failedSources.size(), 1);
    QVERIFY(failedSources.first().contains(QStringLiteral("单源超过")));
    QCOMPARE(server.requests.size(), 1);
}

void IntegrationTest::searchEmptyResultRetriesWithShorterKeyword()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    int searchCount = 0;
    server.handler = [&searchCount](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (!request.path.startsWith("/search")) {
            LocalHttpServer::respond(socket, 404, {}, "text/plain");
            return;
        }
        ++searchCount;
        // 第一轮故意空结果，触发同一源的降级重试；第二轮才返回可解析歌曲。
        LocalHttpServer::respond(socket, 200,
                                 searchCount == 1 ? QByteArrayLiteral("{\"items\":[]}")
                                                  : validSearchJson(),
                                 "application/json");
    };

    SourceRegistry registry;
    QVERIFY(registry.load());
    SourceConfig localSource = makeSource(server.url(QStringLiteral("/search?q={keyword}")));
    // QUrl::toString() 会把模板花括号编码成 %7Bkeyword%7D，必须给未编码的模板。
    localSource.urlTemplate = QStringLiteral("http://127.0.0.1:%1/search?q={keyword}")
                                  .arg(server.serverPort());
    QVERIFY(registry.replaceAll({localSource}));
    for (const SourceConfig &source : registry.sources()) {
        if (source.id != QStringLiteral("local_test") && source.enabled)
            QVERIFY(registry.setEnabled(source.id, false));
    }
    QCOMPARE(registry.enabledSources().size(), 1);

    HttpClient http;
    SearchCoordinator coordinator(&registry, &http);

    QVector<MediaItem> items;
    QStringList errors;
    bool finished = false;
    int hitSources = -1;
    int emptySources = -1;
    int failedSources = -1;
    int totalSources = -1;
    qint64 elapsedMs = -1;
    connect(&coordinator, &SearchCoordinator::searchDiagnostics, this,
            [&hitSources, &emptySources, &failedSources, &totalSources, &elapsedMs](
                int hit, int empty, int failed, int total, qint64 elapsed) {
                hitSources = hit;
                emptySources = empty;
                failedSources = failed;
                totalSources = total;
                elapsedMs = elapsed;
            });
    connect(&coordinator, &SearchCoordinator::searchSucceeded, this,
            [&items, &errors](const QVector<MediaItem> &result, int,
                              const QStringList &failedSources) {
                items = result;
                errors = failedSources;
            });
    connect(&coordinator, &SearchCoordinator::searchFinished, this,
            [&finished] { finished = true; });

    coordinator.search(QStringLiteral("庆余年 第二季 4K"), 5, SearchScope::Music);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 5000);

    QCOMPARE(searchCount, 2);
    QCOMPARE(server.requests.size(), 2);
    QCOMPARE(items.size(), 1);
    QVERIFY(errors.isEmpty());
    // 降级重试成功后仍应只算一个命中源，不能把重试当成第二个源。
    QCOMPARE(hitSources, 1);
    QCOMPARE(emptySources, 0);
    QCOMPARE(failedSources, 0);
    QCOMPARE(totalSources, 1);
    QVERIFY(elapsedMs >= 0);

    const QString firstPath = QUrl::fromPercentEncoding(server.requests.at(0).path);
    const QString retryPath = QUrl::fromPercentEncoding(server.requests.at(1).path);
    // 第一轮保留季限定、去掉 4K；第二轮才降级到只有片名。
    QVERIFY2(firstPath.contains(QStringLiteral("第二季")), qPrintable(firstPath));
    QVERIFY2(!firstPath.contains(QStringLiteral("4K"), Qt::CaseInsensitive),
             qPrintable(firstPath));
    QVERIFY2(retryPath.contains(QStringLiteral("庆余年")), qPrintable(retryPath));
    QVERIFY2(!retryPath.contains(QStringLiteral("第二季")), qPrintable(retryPath));
}

void IntegrationTest::maccmsAbortClosesInflightRequest()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    // 首页请求故意不响应；旧实现会一直挂到 QNAM 的 15 秒传输超时。
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *) {};

    SourceConfig config;
    config.id = QStringLiteral("maccms_local");
    config.name = QStringLiteral("本地网页源");
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("maccms_web");
    config.mediaType = MediaType::Video;
    config.urlTemplate = server.url(QStringLiteral("/")).toString();

    MaccmsWebProvider provider(config, nullptr);
    bool finishedEmitted = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finishedEmitted](const QString &, const QVector<MediaItem> &, int, const QString &) {
                finishedEmitted = true;
            });
    provider.search(QStringLiteral("测试"), 5);
    QTRY_COMPARE(server.requests.size(), 1);
    QCOMPARE(server.requests.first().path, QByteArray("/"));

    // 同一实例再次搜索：上一轮的首页请求必须被收掉，不能把取消回调
    // 当成新一轮的响应，也不能在第二轮刚开始时提前发 finished。
    provider.search(QStringLiteral("第二次"), 5);
    QTRY_COMPARE(server.requests.size(), 2);
    QVERIFY(!finishedEmitted);

    QElapsedTimer timer;
    timer.start();
    provider.abort();
    QTRY_VERIFY_WITH_TIMEOUT(server.disconnects >= 1, 2500);
    QVERIFY(timer.elapsed() < 2500);
}

void IntegrationTest::maccmsAcceptsDirectTsStream()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QByteArrayLiteral("/")) {
            LocalHttpServer::respond(socket, 200, QByteArrayLiteral("<html>ok</html>"),
                                    "text/html; charset=utf-8");
            return;
        }
        if (request.path.startsWith(QByteArrayLiteral("/index.php/ajax/suggest"))) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("{\"list\":[{\"id\":1,\"name\":\"直链测试\"}]}"),
                "application/json");
            return;
        }
        if (request.path == QByteArrayLiteral("/voddetail/1.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<a href=\"/vodplay/1-1-1.html\">第1集</a>"),
                "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/vodplay/1-1-1.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral(
                    "<script>var player_aaaa = {\"encrypt\":0,\"from\":\"test\","
                    "\"url\":\"https://cdn.example.com/video/media.ts\"};</script>"),
                "text/html; charset=utf-8");
            return;
        }
        LocalHttpServer::respond(socket, 404, QByteArrayLiteral("missing"), "text/plain");
    };

    SourceConfig config;
    config.id = QStringLiteral("maccms_direct_ts");
    config.name = QStringLiteral("本地直链源");
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("maccms_web");
    config.mediaType = MediaType::Video;
    config.urlTemplate = server.url(QStringLiteral("/")).toString();

    MaccmsWebProvider provider(config, nullptr);
    QVector<MediaItem> results;
    QString error;
    bool finished = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finished, &results, &error](const QString &, const QVector<MediaItem> &items,
                                          int, const QString &message) {
                finished = true;
                results = items;
                error = message;
            });

    provider.search(QStringLiteral("直链测试"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 5000);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(results.size(), 1);
    QCOMPARE(results.first().url, QUrl(QStringLiteral("https://cdn.example.com/video/media.ts")));
}

/// 语料里的主流形态：搜索页给 /yingshi/123.html，详情页给 /play/123/456.html，
/// 播放页只有 player_aaaa。旧正则只认 /voddetail/、/play/{id}/{sid}/{nid} 这类写法，
/// 这三步会在第一步就走空。
void IntegrationTest::maccmsPrettyDetailAndPlayPaths()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QByteArrayLiteral("/")) {
            LocalHttpServer::respond(socket, 200, QByteArrayLiteral("<html>ok</html>"),
                                    "text/html; charset=utf-8");
            return;
        }
        if (request.path.startsWith(QByteArrayLiteral("/vodsearch/"))) {
            const QByteArray body =
                QByteArrayLiteral("<html><body><ul>")
                + QByteArrayLiteral("<li><a href=\"/yingshi/123.html\">庆余年 第二季</a></li>")
                + QByteArray(600, 'x')
                + QByteArrayLiteral("</ul></body></html>");
            LocalHttpServer::respond(socket, 200, body, "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/yingshi/123.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<html><body><h1>庆余年 第二季</h1>"
                                  "<a href=\"/play/123/456.html\">第1集</a></body></html>"),
                "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/play/123/456.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<script>var player_aaaa = {\"encrypt\":0,\"from\":\"test\","
                                  "\"url\":\"https://cdn.example.com/media/index.m3u8\"};</script>"),
                "text/html; charset=utf-8");
            return;
        }
        LocalHttpServer::respond(socket, 404, QByteArrayLiteral("missing"), "text/plain");
    };

    SourceConfig config;
    config.id = QStringLiteral("maccms_pretty");
    config.name = QStringLiteral("pretty 路径源");
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("maccms_web");
    config.mediaType = MediaType::Video;
    config.urlTemplate = server.url(QStringLiteral("/")).toString();

    MaccmsWebProvider provider(config, nullptr);
    QVector<MediaItem> results;
    QString error;
    bool finished = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finished, &results, &error](const QString &, const QVector<MediaItem> &items,
                                          int, const QString &message) {
                finished = true;
                results = items;
                error = message;
            });

    provider.search(QStringLiteral("庆余年"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 8000);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(results.size(), 1);
    QCOMPARE(results.first().url,
             QUrl(QStringLiteral("https://cdn.example.com/media/index.m3u8")));
}

/// 只有 /index.php/vod/search.html 能搜的站（另两条搜索入口 404）必须命中。
void IntegrationTest::maccmsIndexPhpSearchRoute()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QByteArrayLiteral("/")) {
            LocalHttpServer::respond(socket, 200, QByteArrayLiteral("<html>ok</html>"),
                                    "text/html; charset=utf-8");
            return;
        }
        if (request.path.startsWith(QByteArrayLiteral("/index.php/vod/search.html"))) {
            const QByteArray body =
                QByteArrayLiteral("<html><body><ul>")
                + QByteArrayLiteral("<li><a href=\"/movie/5201.html\">庆余年 第二季</a></li>")
                + QByteArray(600, 'x')
                + QByteArrayLiteral("</ul></body></html>");
            LocalHttpServer::respond(socket, 200, body, "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/movie/5201.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<html><body><h1>庆余年 第二季</h1>"
                                  "<a href=\"/play/5201-1-1.html\">第1集</a></body></html>"),
                "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/play/5201-1-1.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<script>var player_aaaa = {\"encrypt\":0,\"from\":\"test\","
                                  "\"url\":\"https://cdn.example.com/media/index.m3u8\"};</script>"),
                "text/html; charset=utf-8");
            return;
        }
        LocalHttpServer::respond(socket, 404, QByteArrayLiteral("missing"), "text/plain");
    };

    SourceConfig config;
    config.id = QStringLiteral("maccms_index_php");
    config.name = QStringLiteral("index.php 搜索源");
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("maccms_web");
    config.mediaType = MediaType::Video;
    config.urlTemplate = server.url(QStringLiteral("/")).toString();

    MaccmsWebProvider provider(config, nullptr);
    QVector<MediaItem> results;
    QString error;
    bool finished = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finished, &results, &error](const QString &, const QVector<MediaItem> &items,
                                          int, const QString &message) {
                finished = true;
                results = items;
                error = message;
            });

    provider.search(QStringLiteral("庆余年"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 8000);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(results.size(), 1);
    QVERIFY(!results.first().url.isEmpty());
}

void IntegrationTest::maccmsHomeFormBecomesFirstSearch()
{
    // 首页表单指向一个非内置路径的搜索入口：旧实现会先盲试 6 条内置路径，
    // 全部 404 后才可能撞到它；新实现应该第一跳就打这个表单地址。
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QByteArrayLiteral("/")) {
            const QByteArray body =
                QByteArrayLiteral("<html><body>"
                                  "<form action=\"/search-abc.html\" method=\"get\">"
                                  "<input type=\"text\" name=\"wd\"></form>"
                                  "<div>maccms</div>"
                                  "</body></html>");
            LocalHttpServer::respond(socket, 200, body, "text/html; charset=utf-8");
            return;
        }
        if (request.path.startsWith(QByteArrayLiteral("/index.php/ajax/suggest"))) {
            LocalHttpServer::respond(socket, 404, QByteArrayLiteral("no"), "text/plain");
            return;
        }
        if (request.path.startsWith(QByteArrayLiteral("/search-abc.html"))) {
            const QByteArray body =
                QByteArrayLiteral("<html><body><ul>")
                + QByteArrayLiteral("<li><a href=\"/movie/6101.html\">庆余年 第二季</a></li>")
                + QByteArray(600, 'x')
                + QByteArrayLiteral("</ul></body></html>");
            LocalHttpServer::respond(socket, 200, body, "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/movie/6101.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<html><body><h1>庆余年 第二季</h1>"
                                  "<a href=\"/play/6101-1-1.html\">第1集</a></body></html>"),
                "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/play/6101-1-1.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<script>var player_aaaa = {\"encrypt\":0,\"from\":\"test\","
                                  "\"url\":\"https://cdn.example.com/media/index.m3u8\"};</script>"),
                "text/html; charset=utf-8");
            return;
        }
        LocalHttpServer::respond(socket, 404, QByteArrayLiteral("missing"), "text/plain");
    };

    SourceConfig config;
    config.id = QStringLiteral("maccms_home_form");
    config.name = QStringLiteral("首页表单优先");
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("maccms_web");
    config.mediaType = MediaType::Video;
    config.urlTemplate = server.url(QStringLiteral("/")).toString();

    MaccmsWebProvider provider(config, nullptr);
    QVector<MediaItem> results;
    QString error;
    bool finished = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finished, &results, &error](const QString &, const QVector<MediaItem> &items,
                                          int, const QString &message) {
                finished = true;
                results = items;
                error = message;
            });

    provider.search(QStringLiteral("庆余年"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 8000);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(results.size(), 1);

    // 第一个搜索请求必须是首页表单给的地址，而不是内置的 vodsearch/search.html。
    QByteArray firstSearch;
    for (const LocalHttpServer::Request &request : server.requests) {
        if (request.path.startsWith(QByteArrayLiteral("/index.php/ajax/suggest")))
            continue;
        if (request.path.startsWith(QByteArrayLiteral("/search-abc.html"))
            || request.path.startsWith(QByteArrayLiteral("/vodsearch/"))
            || request.path.startsWith(QByteArrayLiteral("/search.html"))
            || request.path.startsWith(QByteArrayLiteral("/search/"))
            || request.path.startsWith(QByteArrayLiteral("/index.php/vod/search.html"))) {
            firstSearch = request.path;
            break;
        }
    }
    QVERIFY(firstSearch.startsWith(QByteArrayLiteral("/search-abc.html")));
}

void IntegrationTest::maccmsProbesSuffixlessDirectMedia()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [&server](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path == QByteArrayLiteral("/")) {
            LocalHttpServer::respond(socket, 200, QByteArrayLiteral("<html>ok</html>"),
                                    "text/html; charset=utf-8");
            return;
        }
        if (request.path.startsWith(QByteArrayLiteral("/index.php/ajax/suggest"))) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("{\"list\":[{\"id\":1,\"name\":\"无后缀直链\"},"
                                  "{\"id\":2,\"name\":\"伪装页面\"},"
                                  "{\"id\":3,\"name\":\"文本HLS\"}]}"),
                "application/json");
            return;
        }
        if (request.path == QByteArrayLiteral("/voddetail/1.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<a href=\"/vodplay/1-1-1.html\">第1集</a>"),
                "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/voddetail/2.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<a href=\"/vodplay/2-1-1.html\">第1集</a>"),
                "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/voddetail/3.html")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("<a href=\"/vodplay/3-1-1.html\">第1集</a>"),
                "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/vodplay/1-1-1.html")) {
            const QString html =
                QStringLiteral("<script>var player_aaaa = {\"encrypt\":0,\"from\":\"test\","
                               "\"url\":\"%1\"};</script>")
                    .arg(server.url(QStringLiteral("/stream?id=1")).toString());
            LocalHttpServer::respond(socket, 200, html.toUtf8(), "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/vodplay/2-1-1.html")) {
            const QString html =
                QStringLiteral("<script>var player_aaaa = {\"encrypt\":0,\"from\":\"test\","
                               "\"url\":\"%1\"};</script>")
                    .arg(server.url(QStringLiteral("/page?id=2")).toString());
            LocalHttpServer::respond(socket, 200, html.toUtf8(), "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/vodplay/3-1-1.html")) {
            const QString html =
                QStringLiteral("<script>var player_aaaa = {\"encrypt\":0,\"from\":\"test\","
                               "\"url\":\"%1\"};</script>")
                    .arg(server.url(QStringLiteral("/list?id=3")).toString());
            LocalHttpServer::respond(socket, 200, html.toUtf8(), "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/stream?id=1")) {
            // 没有后缀，但 206 + video/mp4 + 总长度足够，应被识别成真实直链。
            LocalHttpServer::respond(socket, 206, QByteArrayLiteral("M"), "video/mp4", 1,
                                     "Content-Range: bytes 0-0/2097152\r\n");
            return;
        }
        if (request.path == QByteArrayLiteral("/page?id=2")) {
            // 无后缀播放器页：即使 200 也不能当媒体。
            LocalHttpServer::respond(socket, 200,
                                     QByteArrayLiteral("<html>player shell</html>"),
                                     "text/html; charset=utf-8");
            return;
        }
        if (request.path == QByteArrayLiteral("/list?id=3")) {
            // 无后缀 HLS：站点以 text/plain 返回，必须靠正文 #EXTM3U 识别。
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("#EXTM3U\n#EXT-X-VERSION:3\n"
                                  "#EXT-X-TARGETDURATION:10\n"
                                  "#EXTINF:10,\nsegment.ts\n#EXT-X-ENDLIST\n"),
                "text/plain; charset=utf-8");
            return;
        }
        LocalHttpServer::respond(socket, 404, QByteArrayLiteral("missing"), "text/plain");
    };

    SourceConfig config;
    config.id = QStringLiteral("maccms_suffixless_media");
    config.name = QStringLiteral("本地无后缀源");
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("maccms_web");
    config.mediaType = MediaType::Video;
    config.urlTemplate = server.url(QStringLiteral("/")).toString();

    MaccmsWebProvider provider(config, nullptr);
    QVector<MediaItem> results;
    QString error;
    int filtered = -1;
    bool finished = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finished, &results, &error, &filtered](const QString &,
                                                     const QVector<MediaItem> &items, int skipped,
                                                     const QString &message) {
                finished = true;
                results = items;
                filtered = skipped;
                error = message;
            });

    provider.search(QStringLiteral("无后缀"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 5000);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(results.size(), 2);
    QCOMPARE(results.first().url, server.url(QStringLiteral("/stream?id=1")));
    QCOMPARE(results.at(1).url, server.url(QStringLiteral("/list?id=3")));
    QCOMPARE(filtered, 1);

    bool probedMedia = false;
    bool probedPage = false;
    bool probedPlaylist = false;
    QByteArray playlistProbeRange;
    QByteArray playlistBodyRange;
    for (const LocalHttpServer::Request &request : std::as_const(server.requests)) {
        if (request.path == QByteArrayLiteral("/stream?id=1")) {
            probedMedia = true;
            QCOMPARE(request.headers.value("range"), QByteArrayLiteral("bytes=0-0"));
        } else if (request.path == QByteArrayLiteral("/page?id=2")) {
            probedPage = true;
            QCOMPARE(request.headers.value("range"), QByteArrayLiteral("bytes=0-0"));
        } else if (request.path == QByteArrayLiteral("/list?id=3")) {
            probedPlaylist = true;
            const QByteArray range = request.headers.value("range");
            if (range == QByteArrayLiteral("bytes=0-0"))
                playlistProbeRange = range;
            else if (range == QByteArrayLiteral("bytes=0-4095"))
                playlistBodyRange = range;
        }
    }
    QVERIFY(probedMedia);
    QVERIFY(probedPage);
    QVERIFY(probedPlaylist);
    // 第一次只看头，第二次只取 4KB 正文；两次都不能整段下载。
    QCOMPARE(playlistProbeRange, QByteArrayLiteral("bytes=0-0"));
    QCOMPARE(playlistBodyRange, QByteArrayLiteral("bytes=0-4095"));
}

void IntegrationTest::maccmsLateSuggestDoesNotPolluteNextSearch()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    int suggestCount = 0;
    server.handler = [&suggestCount](const LocalHttpServer::Request &request,
                                     QTcpSocket *socket) {
        if (request.path == QByteArrayLiteral("/")) {
            LocalHttpServer::respond(socket, 200, QByteArrayLiteral("<html>ok</html>"),
                                    "text/html; charset=utf-8");
            return;
        }
        if (request.path.startsWith(QByteArrayLiteral("/index.php/ajax/suggest"))) {
            ++suggestCount;
            if (suggestCount == 1) {
                // 第一轮联想结果故意迟到，此时用户已经发起了第二轮搜索。
                LocalHttpServer::respond(
                    socket, 200,
                    QByteArrayLiteral("{\"list\":[{\"id\":7,\"name\":\"上一轮结果\"}]}"),
                    "application/json", -1, {}, 400);
            } else {
                LocalHttpServer::respond(socket, 200,
                                        QByteArrayLiteral("{\"list\":[]}"),
                                        "application/json");
            }
            return;
        }
        LocalHttpServer::respond(socket, 404, QByteArrayLiteral("missing"), "text/plain");
    };

    SourceConfig config;
    config.id = QStringLiteral("maccms_late_suggest");
    config.name = QStringLiteral("本地延迟源");
    config.kind = QStringLiteral("builtin");
    config.provider = QStringLiteral("maccms_web");
    config.mediaType = MediaType::Video;
    config.urlTemplate = server.url(QStringLiteral("/")).toString();

    MaccmsWebProvider provider(config, nullptr);
    int finishedCount = 0;
    QVector<MediaItem> results;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finishedCount, &results](const QString &, const QVector<MediaItem> &items,
                                       int, const QString &) {
                ++finishedCount;
                results = items;
            });

    provider.search(QStringLiteral("第一次"), 5);
    QTRY_COMPARE_WITH_TIMEOUT(suggestCount, 1, 3000);

    // 第一轮联想响应还在延迟中，立刻发起第二轮；旧候选不能进入第二轮。
    provider.search(QStringLiteral("第二次"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finishedCount >= 1, 3000);
    QTest::qWait(600);

    int detailRequests = 0;
    for (const auto &request : server.requests) {
        if (request.path.startsWith(QByteArrayLiteral("/voddetail/")))
            ++detailRequests;
    }
    QCOMPARE(detailRequests, 0);
    QCOMPARE(results.size(), 0);
}

void IntegrationTest::externalAbortKillsProcessWithoutFinish()
{
    SourceConfig config;
    config.id = QStringLiteral("external_slow");
    config.name = QStringLiteral("慢解析器");
    config.kind = QStringLiteral("external");
    config.command = QStringLiteral("cmd.exe");
    // 不重定向输出，避免 cmd 对 > 的参数解析差异；ping 30 次足够让进程活着。
    config.arguments = QStringLiteral("/c ping 127.0.0.1 -n 30");
    config.timeoutMs = 30000;

    ExternalSearchProvider provider(config);
    bool finished = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finished](const QString &, const QVector<MediaItem> &, int, const QString &) {
                finished = true;
            });

    provider.search(QStringLiteral("测试"), 5);
    QProcess *process = provider.findChild<QProcess *>();
    QVERIFY(process != nullptr);
    QTRY_COMPARE_WITH_TIMEOUT(process->state(), QProcess::Running, 3000);

    provider.abort();
    QTRY_COMPARE_WITH_TIMEOUT(process->state(), QProcess::NotRunning, 2500);
    QTest::qWait(100);
    QVERIFY(!finished);
}

void IntegrationTest::responseLimitAbortsInflight()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray huge(6 * 1024 * 1024, 'x');
    server.handler = [huge](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, huge, "application/json");
    };

    HttpClient http;
    QNetworkReply *reply = http.get(server.url(QStringLiteral("/huge")));
    QVERIFY(reply != nullptr);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    if (!reply->isFinished())
        QVERIFY(finished.wait(5000));
    QVERIFY(reply->property("mvpReplyLimitExceeded").toBool());
    // 200 响应被上限截断仍算“成功读到合法正文”，由 readAllLimited 报超限。
    QVERIFY(HttpClient::isHttpSuccess(reply));

    bool tooLarge = false;
    const QByteArray body = HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
    QVERIFY(tooLarge);
    QVERIFY(body.isEmpty());
    reply->deleteLater();
}

void IntegrationTest::responseLimitOnHttpErrorKeepsStatus()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QByteArray huge(4 * 1024 * 1024, 'e');
    server.handler = [huge](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 404, huge, "text/plain");
    };

    HttpClient http;
    QNetworkReply *reply = http.get(server.url(QStringLiteral("/missing")));
    QVERIFY(reply != nullptr);
    QSignalSpy finished(reply, &QNetworkReply::finished);
    if (!reply->isFinished())
        QVERIFY(finished.wait(5000));
    QVERIFY(reply->property("mvpReplyLimitExceeded").toBool());
    QCOMPARE(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), 404);

    // 404 的大错误页被上限截断，仍要保留 HTTP 失败状态，不能被当成成功。
    QVERIFY(!HttpClient::isHttpSuccess(reply));
    QVERIFY(HttpClient::describeError(reply).contains(QStringLiteral("HTTP 404")));

    bool tooLarge = false;
    const QByteArray body = HttpClient::readAllLimited(reply, NetLimits::kJsonBytes, &tooLarge);
    QVERIFY(tooLarge);
    QVERIFY(body.isEmpty());
    reply->deleteLater();
}

void IntegrationTest::externalProviderScopesCookieToConfiguredOrigin()
{
    const QString script = m_tempDir.filePath(QStringLiteral("external_scope.cmd"));
    QFile file(script);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
    file.write("@echo {\"items\":[{\"title\":\"scope test\","
              "\"streamUrl\":\"https://cdn.example/a.mp3\","
              "\"webUrl\":\"https://evil.example/page\"}]}\r\n");
    file.close();

    SourceConfig config;
    config.id = QStringLiteral("external_scope");
    config.name = QStringLiteral("外部解析器作用域");
    config.kind = QStringLiteral("external");
    config.mediaType = MediaType::Music;
    config.command = QStringLiteral("cmd.exe");
    config.arguments = QStringLiteral("/c ") + QDir::toNativeSeparators(script);
    config.urlTemplate = QStringLiteral("https://trusted.example/api?q={keyword}");
    config.cookie = QStringLiteral("session=trusted");
    config.timeoutMs = 5000;

    ExternalSearchProvider provider(config);
    QVector<MediaItem> items;
    QString error;
    bool done = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&](const QString &, const QVector<MediaItem> &result, int, const QString &message) {
                items = result;
                error = message;
                done = true;
            });

    provider.search(QStringLiteral("测试"), 1);
    QTRY_VERIFY_WITH_TIMEOUT(done, 4000);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(items.size(), 1);

    const MediaItem &item = items.first();
    // 解析器输出的 webUrl 指向第三方，但 Cookie 作用域必须来自用户配置的源站。
    QCOMPARE(item.sourceOrigin, QUrl(QStringLiteral("https://trusted.example")));
    QCOMPARE(item.headers.value(QStringLiteral("Cookie")), QStringLiteral("session=trusted"));
    QCOMPARE(item.headers.value(QStringLiteral("Referer")),
             QStringLiteral("https://trusted.example/api"));
    QVERIFY(!item.headers.value(QStringLiteral("Referer")).contains(QStringLiteral("evil")));

    // CDN 与源站不同 host：请求层必须剥掉 Cookie，避免把源站凭据带给第三方。
    const QHash<QString, QString> safe = HeaderPolicy::sanitizedForTarget(
        QUrl(QStringLiteral("https://cdn.example/a.mp3")), item.headers, item.sourceOrigin);
    QVERIFY(!safe.contains(QStringLiteral("Cookie")));
}

void IntegrationTest::externalProviderHonorsLimit()
{
    const QString script = m_tempDir.filePath(QStringLiteral("external_limit.cmd"));
    QFile file(script);
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
    file.write("@echo {\"items\":[{\"title\":\"one\",\"streamUrl\":\"https://cdn.example/1.mp3\"},"
              "{\"title\":\"two\",\"streamUrl\":\"https://cdn.example/2.mp3\"},"
              "{\"title\":\"three\",\"streamUrl\":\"https://cdn.example/3.mp3\"}]}\r\n");
    file.close();

    SourceConfig config;
    config.id = QStringLiteral("external_limit");
    config.name = QStringLiteral("外部解析器截断");
    config.kind = QStringLiteral("external");
    config.mediaType = MediaType::Music;
    config.command = QStringLiteral("cmd.exe");
    config.arguments = QStringLiteral("/c ") + QDir::toNativeSeparators(script);
    config.urlTemplate = QStringLiteral("https://trusted.example/api?q={keyword}");
    config.timeoutMs = 5000;

    ExternalSearchProvider provider(config);
    QVector<MediaItem> items;
    QString error;
    bool done = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&](const QString &, const QVector<MediaItem> &result, int, const QString &message) {
                items = result;
                error = message;
                done = true;
            });

    // 解析器没使用参数里的 {limit}，一次吐出 3 条；调用方只要 1 条。
    provider.search(QStringLiteral("测试"), 1);
    QTRY_VERIFY_WITH_TIMEOUT(done, 4000);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(items.size(), 1);
    QCOMPARE(items.first().title, QStringLiteral("one"));
}

void IntegrationTest::configSearchEmitsPartialBeforeFinal()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path.startsWith("/search")) {
            // 搜索页没有直链，必须逐条请求详情；第 1 条快、第 2 条慢，
            // 用来验证慢详情不会把已经解析出的第 1 条扣到最后才显示。
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("{\"items\":[{\"id\":\"1\",\"title\":\"第一首\"},"
                                  "{\"id\":\"2\",\"title\":\"第二首\"}]}"),
                "application/json");
            return;
        }
        if (request.path.startsWith("/detail/1")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("{\"url\":\"http://example.com/one.mp3\"}"),
                "application/json", -1, {}, 120);
            return;
        }
        if (request.path.startsWith("/detail/2")) {
            LocalHttpServer::respond(
                socket, 200,
                QByteArrayLiteral("{\"url\":\"http://example.com/two.mp3\"}"),
                "application/json", -1, {}, 700);
            return;
        }
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    SourceConfig config = makeSource(QUrl(QStringLiteral("http://127.0.0.1:%1/search")
                                              .arg(server.serverPort())));
    // QUrl::toString() 会把模板花括号编码成 %7Bkeyword%7D，renderTemplate 就替换不到；
    // 这里直接给未编码的模板字符串，和真实源配置的保存形式一致。
    config.urlTemplate = QStringLiteral("http://127.0.0.1:%1/search?q={keyword}")
                             .arg(server.serverPort());
    config.fields.insert(QStringLiteral("id"), QStringLiteral("id"));
    config.detailUrlTemplate = QStringLiteral("http://127.0.0.1:%1/detail/{id}")
                                   .arg(server.serverPort());
    config.detailFields.insert(QStringLiteral("streamUrl"), QStringLiteral("url"));

    HttpClient http;
    ConfigSearchProvider provider(config, &http);

    QVector<int> progressSizes;
    QVector<MediaItem> finalItems;
    bool finished = false;
    connect(&provider, &SearchProviderBase::itemsReady, this,
            [&progressSizes](const QString &, const QVector<MediaItem> &items, int) {
                progressSizes.append(items.size());
            });
    connect(&provider, &SearchProviderBase::finished, this,
            [&finished, &finalItems](const QString &, const QVector<MediaItem> &items, int,
                                    const QString &) {
                finalItems = items;
                finished = true;
            });

    provider.search(QStringLiteral("测试"), 5);

    // 第一条详情 120ms 完成，此时整源还没结束，必须已经能看到 1 条。
    QTRY_VERIFY_WITH_TIMEOUT(progressSizes.contains(1), 2500);
    QVERIFY(!finished);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 3500);
    QCOMPARE(finalItems.size(), 2);
    QCOMPARE(progressSizes.last(), 2);
}

void IntegrationTest::searchJsonOverLimitFails()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, QByteArray(NetLimits::kJsonBytes + 1, 'x'),
                                 "application/json");
    };

    HttpClient http;
    ConfigSearchProvider provider(makeSource(server.url(QStringLiteral("/search?q={keyword}"))),
                                  &http);
    QString error;
    bool finished = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&error, &finished](const QString &, const QVector<MediaItem> &, int,
                                const QString &message) {
                error = message;
                finished = true;
            });

    provider.search(QStringLiteral("测试"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 5000);
    QVERIFY(error.contains(QStringLiteral("2 MB 上限")));
}

void IntegrationTest::requestLogsRedactQuerySecrets()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    server.handler = [](const LocalHttpServer::Request &, QTcpSocket *socket) {
        LocalHttpServer::respond(socket, 200, validSearchJson(), "application/json");
    };

    const QString url = QStringLiteral("http://127.0.0.1:%1/search?token=SECRET123&sign=SIGNED&q={keyword}")
                            .arg(server.serverPort());
    HttpClient http;
    ConfigSearchProvider provider(makeSource(QUrl(url)), &http);

    bool finished = false;
    connect(&provider, &SearchProviderBase::finished, this,
            [&finished](const QString &, const QVector<MediaItem> &, int, const QString &) {
                finished = true;
            });

    g_logMessages.clear();
    QtMessageHandler previous = qInstallMessageHandler(captureMessages);
    provider.search(QStringLiteral("测试"), 5);
    QTRY_VERIFY_WITH_TIMEOUT(finished, 5000);
    qInstallMessageHandler(previous);

    const QString all = QString::fromUtf8(g_logMessages.join('\n'));
    QVERIFY(all.contains(QStringLiteral("token=***")));
    QVERIFY(!all.contains(QStringLiteral("SECRET123")));
    QVERIFY(!all.contains(QStringLiteral("SIGNED")));
}

void IntegrationTest::downloadLimitSettingClampsAndPersists()
{
    const int original = AppSettings::downloadLimitMb();
    AppSettings::setDownloadLimitMb(4096);
    QCOMPARE(AppSettings::downloadLimitMb(), 4096);
    // 误填 0 不能变成“所有下载立刻超限”，统一兜底到 512 MB。
    AppSettings::setDownloadLimitMb(0);
    QCOMPARE(AppSettings::downloadLimitMb(), 512);
    AppSettings::setDownloadLimitMb(original);
}

void IntegrationTest::windowsIntegrationSettingsPersist()
{
    const bool fileAssociations = AppSettings::windowsFileAssociations();
    const bool mediaKeys = AppSettings::windowsGlobalMediaKeys();
    const bool taskbar = AppSettings::windowsTaskbarButtons();
    const bool jumpList = AppSettings::windowsJumpListRecent();

    AppSettings::setWindowsFileAssociations(true);
    AppSettings::setWindowsGlobalMediaKeys(true);
    AppSettings::setWindowsTaskbarButtons(false);
    AppSettings::setWindowsJumpListRecent(false);
    QVERIFY(AppSettings::windowsFileAssociations());
    QVERIFY(AppSettings::windowsGlobalMediaKeys());
    QVERIFY(!AppSettings::windowsTaskbarButtons());
    QVERIFY(!AppSettings::windowsJumpListRecent());

    AppSettings::setWindowsFileAssociations(fileAssociations);
    AppSettings::setWindowsGlobalMediaKeys(mediaKeys);
    AppSettings::setWindowsTaskbarButtons(taskbar);
    AppSettings::setWindowsJumpListRecent(jumpList);
}

void IntegrationTest::downloadDirSettingPersistsInAppJson()
{
    const QString appJson = StoragePaths::dataFile(QStringLiteral("app.json"));
    QFile::remove(appJson);

    // 旧版把下载目录写在注册表；首次升级必须迁到 app.json，随后删除旧键。
    const QString legacyDir = m_tempDir.filePath(QStringLiteral("legacy-download"));
    {
        QSettings legacy;
        legacy.setValue(QStringLiteral("download/dir"), legacyDir);
        legacy.sync();
    }
    QCOMPARE(AppSettings::downloadDir(), QDir::cleanPath(legacyDir));
    QVERIFY2(QFileInfo::exists(appJson), qPrintable(appJson));

    {
        QSettings legacy;
        QVERIFY(!legacy.contains(QStringLiteral("download/dir")));
    }
    {
        QFile file(appJson);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        QCOMPARE(root.value(QStringLiteral("version")).toInt(), 1);
        QCOMPARE(root.value(QStringLiteral("download"))
                     .toObject()
                     .value(QStringLiteral("dir"))
                     .toString(),
                 QDir::cleanPath(legacyDir));
    }

    const QString newDir = m_tempDir.filePath(QStringLiteral("new-download"));
    AppSettings::setDownloadDir(newDir);
    QCOMPARE(AppSettings::downloadDir(), QDir::cleanPath(newDir));
    {
        QFile file(appJson);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        QCOMPARE(root.value(QStringLiteral("download"))
                     .toObject()
                     .value(QStringLiteral("dir"))
                     .toString(),
                 QDir::cleanPath(newDir));
    }

    // 恢复默认不能写空字符串，必须删除字段，避免设置页读出“.”。
    AppSettings::setDownloadDir(QString());
    const QString fallback = AppSettings::downloadDir();
    QVERIFY(!fallback.isEmpty());
    {
        QFile file(appJson);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
        QVERIFY(!root.contains(QStringLiteral("download")));
    }
}

/// 网页播放页解析是异步的：用户在中途按停止或切到另一个列表后，旧回调
/// 不能再用已经失效的行号把播放重新拉起来。这里用延迟响应稳定地制造
/// “解析未返回就切走”的时序，而不是依赖本机网络快慢。
void IntegrationTest::pageResolutionDoesNotReviveStoppedOrSwitchedPlayback()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QUrl mediaUrl = server.url(QStringLiteral("/media.m3u8"));
    const QString html = QStringLiteral("<script>const vid = '%1';</script>")
                             .arg(mediaUrl.toString());
    server.handler = [html](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path.startsWith("/play")) {
            LocalHttpServer::respond(socket, 200, html.toUtf8(), "text/html", -1, {}, 300);
            return;
        }
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    auto videoItem = [&](const QString &title, const QString &query) {
        MediaItem item;
        item.type = MediaType::Video;
        item.title = title;
        item.url = server.url(QStringLiteral("/play?%1").arg(query));
        item.sourceOrigin = HeaderPolicy::originOnly(item.url);
        item.online = true;
        item.sourceId = QStringLiteral("link");
        return item;
    };

    PlaylistModel videoOne;
    videoOne.addItem(videoItem(QStringLiteral("page-one"), QStringLiteral("id=1")));
    PlaylistModel videoTwo;
    videoTwo.addItem(videoItem(QStringLiteral("page-two"), QStringLiteral("id=2")));
    PlaylistModel music;
    MediaItem song;
    song.type = MediaType::Music;
    song.title = QStringLiteral("song");
    song.url = server.url(QStringLiteral("/track.mp3"));
    song.sourceOrigin = HeaderPolicy::originOnly(song.url);
    song.online = true;
    music.addItem(song);

    HttpClient http;
    MediaPageResolver resolver(&http);
    PlaybackController player;
    player.setPageMediaResolver(&resolver);

    // 场景一：解析未返回时按下停止，回调不能把播放重新拉起来。
    player.setPlaylist(&videoOne);
    player.playRow(0);
    QCOMPARE(player.currentRow(), -1);
    QTest::qWait(40);
    player.stop();
    QTest::qWait(500);
    QCOMPARE(player.currentRow(), -1);
    QCOMPARE(player.activeUpstreamUrl(), QUrl());

    // 场景二：解析未返回时切到音乐列表，旧行号不能在新列表上开播。
    player.setPlaylist(&videoTwo);
    player.playRow(0);
    QCOMPARE(player.currentRow(), -1);
    QTest::qWait(40);
    player.setPlaylist(&music);
    QTest::qWait(500);
    QCOMPARE(player.currentRow(), -1);
    QCOMPARE(player.activeUpstreamUrl(), QUrl());

    // 作废旧回调整体不应影响后续正常点播。
    player.playRow(0);
    QCOMPARE(player.currentRow(), 0);
    player.stop();
}

void IntegrationTest::pageResolutionCacheInvalidatesOnDemand()
{
    LocalHttpServer server;
    QVERIFY(server.start());
    const QUrl mediaUrl = server.url(QStringLiteral("/media.m3u8"));
    int pageRequests = 0;
    server.handler = [&](const LocalHttpServer::Request &request, QTcpSocket *socket) {
        if (request.path.startsWith("/play")) {
            ++pageRequests;
            const QString html = QStringLiteral("<script>const vid = '%1';</script>")
                                     .arg(mediaUrl.toString());
            LocalHttpServer::respond(socket, 200, html.toUtf8(), "text/html");
            return;
        }
        LocalHttpServer::respond(socket, 404, {}, "text/plain");
    };

    MediaItem item;
    item.type = MediaType::Video;
    item.title = QStringLiteral("page-cache");
    item.url = server.url(QStringLiteral("/play?id=1"));
    item.sourceOrigin = HeaderPolicy::originOnly(item.url);
    item.online = true;

    HttpClient http;
    MediaPageResolver resolver(&http);
    int callbacks = 0;
    QUrl resolved;
    auto callback = [&](const MediaItem &resolvedItem, const QString &error) {
        QVERIFY2(error.isEmpty(), qPrintable(error));
        resolved = resolvedItem.url;
        ++callbacks;
    };

    resolver.resolve(item, callback);
    QTRY_COMPARE_WITH_TIMEOUT(callbacks, 1, 3000);
    QCOMPARE(resolved, mediaUrl);
    QCOMPARE(pageRequests, 1);
    QVERIFY(resolver.cachedMediaUrl(item.url));

    // 同一页面第二次解析必须命中缓存，不重复请求。
    resolver.resolve(item, callback);
    QCOMPARE(callbacks, 2);
    QCOMPARE(pageRequests, 1);

    // 播放失败时可以主动失效；下一次必须重新请求播放页，拿到新签名地址。
    resolver.invalidate(item.url);
    QVERIFY(!resolver.cachedMediaUrl(item.url));
    resolver.resolve(item, callback);
    QTRY_COMPARE_WITH_TIMEOUT(callbacks, 3, 3000);
    QCOMPARE(pageRequests, 2);
}

void IntegrationTest::videoPositionRestoredAfterSwitch()
{
    if (!MediaRemux::isAvailable())
        QSKIP("未找到 ffmpeg，跳过视频进度恢复测试");

    const QString mediaPath = m_tempDir.filePath(QStringLiteral("resume-source.mp4"));
    QFile::remove(mediaPath);
    QProcess generator;
    generator.start(MediaRemux::ffmpegExecutable(),
                     {QStringLiteral("-y"), QStringLiteral("-nostdin"),
                      QStringLiteral("-loglevel"), QStringLiteral("error"),
                      QStringLiteral("-f"), QStringLiteral("lavfi"),
                      QStringLiteral("-i"), QStringLiteral("testsrc=size=160x90:rate=25"),
                      QStringLiteral("-f"), QStringLiteral("lavfi"),
                      QStringLiteral("-i"), QStringLiteral("sine=frequency=440"),
                      QStringLiteral("-t"), QStringLiteral("20"),
                      QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
                      QStringLiteral("-q:v"), QStringLiteral("5"),
                      QStringLiteral("-c:a"), QStringLiteral("aac"),
                      QStringLiteral("-b:a"), QStringLiteral("64k"),
                      QStringLiteral("-movflags"), QStringLiteral("+faststart"),
                      QStringLiteral("-f"), QStringLiteral("mp4"), mediaPath});
    QVERIFY(generator.waitForFinished(30000));
    QCOMPARE(generator.exitCode(), 0);

    PlaylistModel playlist;
    MediaItem first;
    first.type = MediaType::Video;
    first.title = QStringLiteral("resume-a");
    first.url = QUrl::fromLocalFile(mediaPath);
    first.online = false;
    MediaItem second = first;
    second.title = QStringLiteral("resume-b");
    // 两条必须是不同文件路径：同一 URL 时播放器可能复用旧位置，
    // 掩盖“新 source 从 0 开始却把旧位置当成恢复成功”的回归。
    const QString secondPath = m_tempDir.filePath(QStringLiteral("resume-source-b.mp4"));
    QFile::remove(secondPath);
    QVERIFY(QFile::copy(mediaPath, secondPath));
    second.url = QUrl::fromLocalFile(secondPath);
    playlist.addItem(first);
    playlist.addItem(second);

    PlaybackController player;
    player.setPlaylist(&playlist);
    player.playRow(0);

    // 等第一条真正播过 3 秒，确保保存的不是“片头忽略”区间。
    QElapsedTimer timer;
    timer.start();
    while (player.position() < 3000 && timer.elapsed() < 12000)
        QTest::qWait(100);
    if (player.position() < 3000)
        QSKIP("当前环境没有可用的多媒体后端，跳过视频进度恢复测试");
    const qint64 savedPosition = player.position();

    // 切到第二条再切回第一条，模拟用户手动换集。
    player.playRow(1);
    QTest::qWait(800);
    player.playRow(0);
    timer.restart();
    while (player.position() + 1500 < savedPosition && timer.elapsed() < 12000)
        QTest::qWait(100);

    QVERIFY2(player.position() + 1500 >= savedPosition,
             qPrintable(QStringLiteral("切回后位置 %1，保存位置 %2")
                            .arg(player.position())
                            .arg(savedPosition)));

    // 再模拟一次“恢复还没落地就切走”：切到第二条后立刻切回第一条，
    // 再在 seek 完成前切走；第一条的进度不能被片头 0 覆盖。
    player.playRow(1);
    QTest::qWait(800);
    player.playRow(0);
    QTest::qWait(200);
    player.playRow(1);
    QTest::qWait(300);
    QVERIFY2(playlist.itemAt(0).positionMs + 1500 >= savedPosition,
             qPrintable(QStringLiteral("快速切走后进度被覆盖成 %1，原位置 %2")
                            .arg(playlist.itemAt(0).positionMs)
                            .arg(savedPosition)));
    player.stop();
}

/// @brief 下载队列的内核回归：多选批量暂停/移除、拖拽重排和全局限速。
/// @note 直接写 downloads.json 后构造管理器，避免依赖真实网络；所有任务
///       pausedByUser=true，pumpQueue 不会自动拉起，便于稳定断言队列顺序。
void IntegrationTest::downloadQueueReorderBatchAndSpeedLimit()
{
    auto makeJob = [this](const QString &id, const QString &title) {
        DownloadJob job;
        job.id = id;
        job.item.type = MediaType::Music;
        job.item.title = title;
        job.item.url = QUrl(QStringLiteral("https://example.invalid/%1.mp3").arg(id));
        job.url = job.item.url;
        job.filePath = m_tempDir.filePath(id + QStringLiteral(".mp3"));
        job.status = DownloadJob::Status::Paused;
        job.pausedByUser = true;
        job.message = QStringLiteral("测试暂停");
        job.createdAt = QDateTime::currentDateTime();
        return job;
    };

    QJsonArray jobs;
    jobs.append(makeJob(QStringLiteral("job-a"), QStringLiteral("A")).toJson());
    jobs.append(makeJob(QStringLiteral("job-b"), QStringLiteral("B")).toJson());
    jobs.append(makeJob(QStringLiteral("job-c"), QStringLiteral("C")).toJson());
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("jobs"), jobs);

    QFile state(StoragePaths::dataFile(QStringLiteral("downloads.json")));
    QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));
    state.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    state.close();

    HttpClient http;
    DownloadManager manager(&http);
    manager.setMaxConcurrentDownloads(1);
    QCOMPARE(manager.jobs().size(), 3);
    QCOMPARE(manager.jobs().at(0).id, QStringLiteral("job-a"));

    // 把 C 拖到 B 之前；只重排队列顺序，不打断在下载任务。
    QVERIFY(manager.moveJobs({QStringLiteral("job-c")}, QStringLiteral("job-b")));
    QCOMPARE(manager.jobs().at(0).id, QStringLiteral("job-a"));
    QCOMPARE(manager.jobs().at(1).id, QStringLiteral("job-c"));
    QCOMPARE(manager.jobs().at(2).id, QStringLiteral("job-b"));

    // 批量移除两条记录，剩余 A。
    QCOMPARE(manager.removeJobs({QStringLiteral("job-b"), QStringLiteral("job-c")}), 2);
    QCOMPARE(manager.jobs().size(), 1);
    QCOMPARE(manager.jobs().first().id, QStringLiteral("job-a"));

    manager.setSpeedLimitBytesPerSecond(1024 * 1024);
    QCOMPARE(manager.speedLimitBytesPerSecond(), qint64(1024 * 1024));
}

/// @brief 暂停选中必须同时冻结排队任务，不能只停正在下载的那一条。
/// @note 三个任务都以“等待下载”状态落盘；pauseJobs 在事件循环启动
///       resumePending 前把全部任务标记为用户暂停。
void IntegrationTest::downloadQueuePauseFreezesQueuedTasks()
{
    auto makeJob = [this](const QString &id, const QString &title) {
        DownloadJob job;
        job.id = id;
        job.item.type = MediaType::Music;
        job.item.title = title;
        job.item.url = QUrl(QStringLiteral("https://example.invalid/%1.mp3").arg(id));
        job.url = job.item.url;
        job.filePath = m_tempDir.filePath(id + QStringLiteral(".mp3"));
        job.status = DownloadJob::Status::Paused;
        job.pausedByUser = false;
        job.message = QStringLiteral("等待下载");
        job.createdAt = QDateTime::currentDateTime();
        return job;
    };

    QJsonArray jobs;
    jobs.append(makeJob(QStringLiteral("queued-a"), QStringLiteral("A")).toJson());
    jobs.append(makeJob(QStringLiteral("queued-b"), QStringLiteral("B")).toJson());
    jobs.append(makeJob(QStringLiteral("queued-c"), QStringLiteral("C")).toJson());
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("jobs"), jobs);

    QFile state(StoragePaths::dataFile(QStringLiteral("downloads.json")));
    QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));
    state.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    state.close();

    HttpClient http;
    DownloadManager manager(&http);
    manager.setMaxConcurrentDownloads(1);
    QCOMPARE(manager.jobs().size(), 3);

    QCOMPARE(manager.pauseJobs({QStringLiteral("queued-a"), QStringLiteral("queued-b"),
                                QStringLiteral("queued-c")}),
             3);
    for (const DownloadJob &job : manager.jobs()) {
        QCOMPARE(job.status, DownloadJob::Status::Paused);
        QVERIFY2(job.pausedByUser, qPrintable(job.id + QStringLiteral(" 未被冻结")));
    }

    // 让 resumePending/pumpQueue 的 singleShot 跑完：全部任务已由用户暂停，
    // 并发槽位即使空着也不能自动开始。
    QCoreApplication::processEvents();
    QCOMPARE(manager.activeCount(), 0);
    for (const DownloadJob &job : manager.jobs()) {
        QCOMPARE(job.status, DownloadJob::Status::Paused);
        QVERIFY(job.pausedByUser);
    }
}

QTEST_GUILESS_MAIN(IntegrationTest)

#include "test_integration.moc"

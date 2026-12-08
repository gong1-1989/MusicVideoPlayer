/// @file test_update.cpp
/// @brief 更新清单解析、版本比较、下载地址去重，以及安装包下载器的
///        断点文件复用、哈希校验与来源限制回归。
#include "net/HttpClient.h"
#include "update/UpdateDownloader.h"
#include "update/UpdateManifest.h"
#include "update/UpdateService.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

namespace {

const QString kSha =
    QStringLiteral("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");

QJsonObject validPackage()
{
    QJsonObject package;
    package.insert(QStringLiteral("url"),
                   QStringLiteral("https://github.com/gong1-1989/MusicVideoPlayer/"
                                  "releases/download/v1.0.1/"
                                  "MusicVideoPlayer-1.0.1-win64.zip"));
    package.insert(QStringLiteral("size"), 123456);
    package.insert(QStringLiteral("installSize"), 234567);
    package.insert(QStringLiteral("sha256"), kSha);
    package.insert(QStringLiteral("format"), QStringLiteral("zip"));
    package.insert(QStringLiteral("mirrors"),
                   QJsonArray{QStringLiteral("https://cdn.example.com/mvp/"
                                             "MusicVideoPlayer-1.0.1-win64.zip")});
    return package;
}

QJsonObject validManifest()
{
    QJsonObject root;
    root.insert(QStringLiteral("schema"), QStringLiteral("mvp-update-v1"));
    root.insert(QStringLiteral("channel"), QStringLiteral("stable"));
    root.insert(QStringLiteral("version"), QStringLiteral("1.0.1"));
    root.insert(QStringLiteral("minVersion"), QStringLiteral("1.0.0"));
    root.insert(QStringLiteral("publishedAt"), QStringLiteral("2026-11-28T00:00:00Z"));
    root.insert(QStringLiteral("notes"), QStringLiteral("修复说明"));
    root.insert(QStringLiteral("package"), validPackage());
    return root;
}

QByteArray serialize(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QByteArray downloadPayload()
{
    QByteArray payload(4096, '\0');
    for (int i = 0; i < payload.size(); ++i)
        payload[i] = char('A' + (i % 26));
    return payload;
}

QString shaHex(const QByteArray &bytes)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

/// 直接构造清单结构体，绕开 parse 的 HTTPS 限制，专门验证下载器自身的来源门槛。
UpdateManifest downloadManifest(const QByteArray &payload, const QUrl &url)
{
    UpdateManifest manifest;
    manifest.version = QStringLiteral("1.2.3");
    manifest.package.size = payload.size();
    manifest.package.sha256 = shaHex(payload);
    manifest.package.format = QStringLiteral("zip");
    manifest.package.url = url;
    return manifest;
}

/// 下载器把安装包写进 StoragePaths::dataDir()/update/<版本>/，测试必须隔离。
struct DataDirGuard
{
    QByteArray oldValue;
    bool had = false;
    explicit DataDirGuard(const QString &path)
        : oldValue(qgetenv("MVP_DATA_DIR")), had(qEnvironmentVariableIsSet("MVP_DATA_DIR"))
    {
        qputenv("MVP_DATA_DIR", path.toUtf8());
    }
    ~DataDirGuard()
    {
        if (had)
            qputenv("MVP_DATA_DIR", oldValue);
        else
            qunsetenv("MVP_DATA_DIR");
    }
};

} // namespace

class UpdateManifestTest : public QObject
{
    Q_OBJECT

private slots:
    void validManifestParses();
    void packageUrlMustBeHttps();
    void sha256MustBe64Hex();
    void schemaAndFormatAreStrict();
    void mirrorsAreFilteredAndDeduplicated();
    void versionComparison();
    void versionRejectsPrerelease();
    void publishedAtMustBeIso();
    void downloaderReusesVerifiedPackageFile();
    void downloaderVerifiesCompletedPartBeforeReady();
    void downloaderDropsCorruptedPartAndFails();
    void downloaderRejectsInsecureSource();
    /// 更新检查服务的入口清洗、信任根与错误聚合（真实抓取另有集成路径）。
    void updateServiceRejectsMissingSources();
    void updateServiceRequiresHttpsManifest();
    void updateServiceDeduplicatesCandidates();
    void updateServiceReportsMissingHttpClient();
};

void UpdateManifestTest::validManifestParses()
{
    UpdateManifest manifest;
    QString error;
    QVERIFY2(manifest.parse(serialize(validManifest()), &error), qPrintable(error));

    QCOMPARE(manifest.schema, QStringLiteral("mvp-update-v1"));
    QCOMPARE(manifest.version, QStringLiteral("1.0.1"));
    QCOMPARE(manifest.minVersion, QStringLiteral("1.0.0"));
    QCOMPARE(manifest.channel, QStringLiteral("stable"));
    QCOMPARE(manifest.notes, QStringLiteral("修复说明"));
    QCOMPARE(manifest.package.size, qint64(123456));
    QCOMPARE(manifest.package.installSize, qint64(234567));
    QCOMPARE(manifest.package.sha256, kSha);
    QCOMPARE(manifest.package.format, QStringLiteral("zip"));
    QVERIFY(manifest.publishedAt.isValid());

    const QList<QUrl> urls = manifest.downloadUrls();
    QCOMPARE(urls.size(), 2);
    QCOMPARE(urls.at(0), manifest.package.url);
    QVERIFY(urls.at(1).toString().contains(QStringLiteral("cdn.example.com")));
}

void UpdateManifestTest::packageUrlMustBeHttps()
{
    QJsonObject root = validManifest();
    QJsonObject package = root.value(QStringLiteral("package")).toObject();
    package.insert(QStringLiteral("url"),
                   QStringLiteral("http://example.com/MusicVideoPlayer.zip"));
    root.insert(QStringLiteral("package"), package);

    UpdateManifest manifest;
    QString error;
    QVERIFY(!manifest.parse(serialize(root), &error));
    QVERIFY(error.contains(QStringLiteral("HTTPS")));
}

void UpdateManifestTest::sha256MustBe64Hex()
{
    QJsonObject root = validManifest();
    QJsonObject package = root.value(QStringLiteral("package")).toObject();
    package.insert(QStringLiteral("sha256"), QStringLiteral("abc123"));
    root.insert(QStringLiteral("package"), package);

    UpdateManifest manifest;
    QString error;
    QVERIFY(!manifest.parse(serialize(root), &error));
    QVERIFY(error.contains(QStringLiteral("sha256")));
}

void UpdateManifestTest::schemaAndFormatAreStrict()
{
    QJsonObject root = validManifest();
    root.insert(QStringLiteral("schema"), QStringLiteral("other-schema"));

    UpdateManifest manifest;
    QString error;
    QVERIFY(!manifest.parse(serialize(root), &error));
    QVERIFY(error.contains(QStringLiteral("schema")));

    root = validManifest();
    QJsonObject package = root.value(QStringLiteral("package")).toObject();
    package.insert(QStringLiteral("format"), QStringLiteral("exe"));
    root.insert(QStringLiteral("package"), package);
    QVERIFY(!manifest.parse(serialize(root), &error));
    QVERIFY(error.contains(QStringLiteral("zip")));
}

void UpdateManifestTest::mirrorsAreFilteredAndDeduplicated()
{
    QJsonObject root = validManifest();
    QJsonObject package = root.value(QStringLiteral("package")).toObject();
    package.insert(
        QStringLiteral("mirrors"),
        QJsonArray{QStringLiteral("https://cdn.example.com/mvp/package.zip"),
                   QStringLiteral("https://cdn.example.com/mvp/package.zip"),
                   QStringLiteral("http://insecure.example.com/package.zip"),
                   QStringLiteral("https://cdn2.example.com/mvp/package.zip")});
    root.insert(QStringLiteral("package"), package);

    UpdateManifest manifest;
    QString error;
    QVERIFY2(manifest.parse(serialize(root), &error), qPrintable(error));
    QCOMPARE(manifest.package.mirrors.size(), 2);
    QCOMPARE(manifest.downloadUrls().size(), 3);
}

void UpdateManifestTest::versionComparison()
{
    UpdateManifest manifest;
    QString error;
    QVERIFY2(manifest.parse(serialize(validManifest()), &error), qPrintable(error));

    QVERIFY(manifest.isNewerThan(QStringLiteral("1.0.0"), &error));
    QVERIFY(!manifest.isNewerThan(QStringLiteral("1.0.1"), &error));
    QVERIFY(!manifest.isNewerThan(QStringLiteral("1.1.0"), &error));
    QVERIFY(manifest.isNewerThan(QStringLiteral("v1.0.0"), &error));

    manifest.version = QStringLiteral("1.10.0");
    QVERIFY(manifest.isNewerThan(QStringLiteral("1.9.9"), &error));
}

void UpdateManifestTest::versionRejectsPrerelease()
{
    QJsonObject root = validManifest();
    root.insert(QStringLiteral("version"), QStringLiteral("1.0.0-beta.1"));

    UpdateManifest manifest;
    QString error;
    QVERIFY(!manifest.parse(serialize(root), &error));
    QVERIFY(error.contains(QStringLiteral("版本号格式无效")));
}

void UpdateManifestTest::publishedAtMustBeIso()
{
    QJsonObject root = validManifest();
    root.insert(QStringLiteral("publishedAt"), QStringLiteral("昨天"));

    UpdateManifest manifest;
    QString error;
    QVERIFY(!manifest.parse(serialize(root), &error));
    QVERIFY(error.contains(QStringLiteral("publishedAt")));
}

void UpdateManifestTest::downloaderReusesVerifiedPackageFile()
{
    QTemporaryDir dataDir;
    QVERIFY(dataDir.isValid());
    DataDirGuard guard(dataDir.path());

    const QByteArray payload = downloadPayload();
    const QString stageDir = QDir(dataDir.path()).filePath(QStringLiteral("update/1.2.3"));
    QVERIFY(QDir().mkpath(stageDir));
    const QString packagePath = QDir(stageDir).filePath(QStringLiteral("package.zip"));
    {
        QFile file(packagePath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write(payload) == payload.size());
    }

    HttpClient http;
    UpdateDownloader downloader(&http);
    QSignalSpy finished(&downloader, &UpdateDownloader::finished);
    QSignalSpy progress(&downloader, &UpdateDownloader::progress);
    downloader.start(downloadManifest(payload, QUrl(QStringLiteral("https://example.com/pkg.zip"))));

    // 已校验完成且大小一致的安装包直接复用：不再发请求，也不再重建 .part。
    QCOMPARE(downloader.state(), UpdateDownloader::State::Ready);
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(0).toBool(), true);
    QCOMPARE(finished.at(0).at(1).toString(), packagePath);
    QVERIFY(finished.at(0).at(2).toString().isEmpty());
    QCOMPARE(downloader.localPath(), packagePath);
    QCOMPARE(progress.count(), 1);
    QCOMPARE(progress.at(0).at(0).toLongLong(), qint64(payload.size()));
    QCOMPARE(progress.at(0).at(2).toLongLong(), qint64(0));
    QVERIFY(!QFileInfo::exists(QDir(stageDir).filePath(QStringLiteral("package.zip.part"))));
}

void UpdateManifestTest::downloaderVerifiesCompletedPartBeforeReady()
{
    QTemporaryDir dataDir;
    QVERIFY(dataDir.isValid());
    DataDirGuard guard(dataDir.path());

    const QByteArray payload = downloadPayload();
    const QString stageDir = QDir(dataDir.path()).filePath(QStringLiteral("update/1.2.3"));
    QVERIFY(QDir().mkpath(stageDir));
    const QString partPath = QDir(stageDir).filePath(QStringLiteral("package.zip.part"));
    const QString packagePath = QDir(stageDir).filePath(QStringLiteral("package.zip"));
    {
        QFile file(partPath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write(payload) == payload.size());
    }

    HttpClient http;
    UpdateDownloader downloader(&http);
    QSignalSpy finished(&downloader, &UpdateDownloader::finished);
    downloader.start(downloadManifest(payload, QUrl()));

    // 上次下完但没安装：.part 长度等于清单大小，校验通过后改名发布，不重下。
    QCOMPARE(downloader.state(), UpdateDownloader::State::Ready);
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(0).toBool(), true);
    QCOMPARE(finished.at(0).at(1).toString(), packagePath);
    QVERIFY(!QFileInfo::exists(partPath));
    QFile package(packagePath);
    QVERIFY(package.open(QIODevice::ReadOnly));
    QCOMPARE(package.readAll(), payload);
}

void UpdateManifestTest::downloaderDropsCorruptedPartAndFails()
{
    QTemporaryDir dataDir;
    QVERIFY(dataDir.isValid());
    DataDirGuard guard(dataDir.path());

    const QByteArray payload = downloadPayload();
    QByteArray corrupted = payload;
    corrupted[0] = 'Z';
    const QString stageDir = QDir(dataDir.path()).filePath(QStringLiteral("update/1.2.3"));
    QVERIFY(QDir().mkpath(stageDir));
    const QString partPath = QDir(stageDir).filePath(QStringLiteral("package.zip.part"));
    const QString packagePath = QDir(stageDir).filePath(QStringLiteral("package.zip"));
    {
        QFile file(partPath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.write(corrupted) == corrupted.size());
    }

    HttpClient http;
    UpdateDownloader downloader(&http);
    QSignalSpy finished(&downloader, &UpdateDownloader::finished);
    // 不给任何下载地址：哈希不一致后没有可回退的源，必须落到失败而不是 Ready。
    downloader.start(downloadManifest(payload, QUrl()));

    QCOMPARE(downloader.state(), UpdateDownloader::State::Failed);
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(0).toBool(), false);
    QVERIFY(finished.at(0).at(2).toString().contains(QStringLiteral("所有官方下载源均不可用")));
    QVERIFY(!QFileInfo::exists(partPath));
    QVERIFY(!QFileInfo::exists(packagePath));
}

void UpdateManifestTest::downloaderRejectsInsecureSource()
{
    QTemporaryDir dataDir;
    QVERIFY(dataDir.isValid());
    DataDirGuard guard(dataDir.path());

    const QByteArray payload = downloadPayload();
    const QUrl insecure(QStringLiteral("http://127.0.0.1:65535/pkg.zip"));
    UpdateManifest manifest = downloadManifest(payload, insecure);
    // 清单模型不拦截（由 parse 负责），下载器必须自己再挡一次，避免明文回退。
    QCOMPARE(manifest.downloadUrls().size(), 1);

    HttpClient http;
    UpdateDownloader downloader(&http);
    QSignalSpy finished(&downloader, &UpdateDownloader::finished);
    downloader.start(manifest);

    // 明文地址在候选过滤阶段就被丢弃，最终表现为“没有可用地址”，
    // 而不是降级成 HTTP 回源。
    QCOMPARE(downloader.state(), UpdateDownloader::State::Failed);
    QCOMPARE(finished.count(), 1);
    const QString error = finished.at(0).at(2).toString();
    QVERIFY(error.contains(QStringLiteral("所有官方下载源均不可用")));
    QVERIFY(error.contains(QStringLiteral("没有可用地址")));
    // localPath 在 start() 里就先算好目标路径，失败时会保留这个“计划路径”，
    // 但文件必须不存在——调用方只能看 success 标志，不能拿路径就当包已就绪。
    QVERIFY(downloader.localPath().endsWith(QStringLiteral("update/1.2.3/package.zip")));
    QVERIFY(!QFileInfo::exists(downloader.localPath()));
}

/// @brief 没有配置更新源时同步收口，只发一次失败，不进入异步链路。
void UpdateManifestTest::updateServiceRejectsMissingSources()
{
    HttpClient http;
    UpdateService service(&http);
    QSignalSpy finished(&service, &UpdateService::checkFinished);

    service.check(QStringList(), QStringLiteral("1.2.3"));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(0).toBool(), false);
    QCOMPARE(finished.at(0).at(1).toBool(), false);
    QVERIFY(finished.at(0).at(3).toString().contains(QStringLiteral("没有配置更新源")));

    // 只有空白串同样视为“没有更新源”，且不能发出第二个终态。
    service.check(QStringList{QStringLiteral("   "), QStringLiteral("")},
                  QStringLiteral("1.2.3"));
    QCOMPARE(finished.count(), 2);
    QVERIFY(finished.at(1).at(3).toString().contains(QStringLiteral("没有配置更新源")));
}

/// @brief 清单地址是信任根：明文 HTTP 必须在发请求前就被拒绝。
void UpdateManifestTest::updateServiceRequiresHttpsManifest()
{
    HttpClient http;
    UpdateService service(&http);
    QSignalSpy finished(&service, &UpdateService::checkFinished);

    service.check(QStringList{QStringLiteral("http://127.0.0.1:9/latest.json"),
                              QStringLiteral("ftp://cdn.example.com/latest.json")},
                  QStringLiteral("1.2.3"));

    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(0).toBool(), false);
    QCOMPARE(finished.at(0).at(1).toBool(), false);
    const QString error = finished.at(0).at(3).toString();
    // 两个候选都要在错误链里出现，且都说明原因，不能只报最后一个。
    QVERIFY(error.contains(QStringLiteral("127.0.0.1")));
    QVERIFY(error.contains(QStringLiteral("cdn.example.com")));
    QVERIFY(error.contains(QStringLiteral("必须是 HTTPS")));
}

/// @brief 重复候选先去重：同一个地址只应产生一条错误，不重复请求。
/// @note 两个候选都用明文地址，拒绝发生在上游访问之前，因此本用例完全离线。
void UpdateManifestTest::updateServiceDeduplicatesCandidates()
{
    HttpClient http;
    UpdateService service(&http);
    QSignalSpy finished(&service, &UpdateService::checkFinished);

    const QString duplicated = QStringLiteral("http://dup.example.com/latest.json");
    const QString other = QStringLiteral("http://other.example.com/latest.json");
    service.check(QStringList{duplicated, other, QStringLiteral("  ") + duplicated},
                  QStringLiteral("1.2.3"));

    QCOMPARE(finished.count(), 1);
    const QString error = finished.at(0).at(3).toString();
    // 去重后每个地址只出现一次错误；重复候选不会让错误链变长。
    QCOMPARE(error.count(QStringLiteral("dup.example.com")), 1);
    QCOMPARE(error.count(QStringLiteral("other.example.com")), 1);
}

/// @brief 未注入 HTTP 客户端时必须明确报错，不能空指针崩溃。
void UpdateManifestTest::updateServiceReportsMissingHttpClient()
{
    UpdateService service(nullptr);
    QSignalSpy finished(&service, &UpdateService::checkFinished);

    service.check(QStringList{QStringLiteral("https://example.com/latest.json")},
                  QStringLiteral("1.2.3"));

    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(0).toBool(), false);
    QCOMPARE(finished.at(0).at(3).toString(),
             QStringLiteral("HTTP 客户端未初始化"));
}

QTEST_GUILESS_MAIN(UpdateManifestTest)

#include "test_update.moc"

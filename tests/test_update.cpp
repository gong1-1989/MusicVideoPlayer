/// @file test_update.cpp
/// @brief 更新清单解析、版本比较与下载地址去重的纯逻辑回归。
#include "update/UpdateManifest.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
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

QTEST_GUILESS_MAIN(UpdateManifestTest)

#include "test_update.moc"

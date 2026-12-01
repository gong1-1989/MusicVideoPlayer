#include "util/DiagnosticPackage.h"
#include "util/LogTail.h"
#include "util/Logging.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

namespace {

quint16 little16(const QByteArray &bytes, int offset)
{
    return static_cast<quint16>(static_cast<quint8>(bytes.at(offset)))
           | (static_cast<quint16>(static_cast<quint8>(bytes.at(offset + 1))) << 8);
}

quint32 little32(const QByteArray &bytes, int offset)
{
    return static_cast<quint32>(little16(bytes, offset))
           | (static_cast<quint32>(little16(bytes, offset + 2)) << 16);
}

/// @brief 读取 ZIP 中央目录里的条目名，验证压缩包能被标准工具枚举。
QStringList centralNames(const QByteArray &bytes, bool *ok)
{
    QStringList names;
    *ok = false;
    const QByteArray signature("\x50\x4b\x05\x06", 4);
    const int eocd = bytes.lastIndexOf(signature);
    if (eocd < 0 || eocd + 22 > bytes.size())
        return names;

    const quint16 count = little16(bytes, eocd + 10);
    quint32 offset = little32(bytes, eocd + 16);
    for (quint16 i = 0; i < count; ++i) {
        if (offset + 46 > static_cast<quint32>(bytes.size())
            || little32(bytes, static_cast<int>(offset)) != 0x02014b50u) {
            return {};
        }
        const quint16 nameLength = little16(bytes, static_cast<int>(offset + 28));
        const quint16 extraLength = little16(bytes, static_cast<int>(offset + 30));
        const quint16 commentLength = little16(bytes, static_cast<int>(offset + 32));
        const int nameStart = static_cast<int>(offset) + 46;
        if (nameStart + nameLength > bytes.size())
            return {};
        names.append(QString::fromUtf8(bytes.mid(nameStart, nameLength)));
        offset += 46 + nameLength + extraLength + commentLength;
    }
    *ok = (offset <= static_cast<quint32>(bytes.size()));
    return names;
}

} // namespace

class DiagnosticsTest : public QObject
{
    Q_OBJECT

private slots:
    void parseAndFilter();
    void readTailAndFollow();
    void partialLineIsNotConsumed();
    void exportPackageContainsSections();
};

void DiagnosticsTest::parseAndFilter()
{
    Logging::Record record;
    record.timestamp = QDateTime(QDate(2026, 11, 30), QTime(9, 8, 7, 654));
    record.level = Logging::Level::Warning;
    record.category = QStringLiteral("mvp.stream");
    record.file = QStringLiteral("F:/repo/src/stream/StreamProxy.cpp");
    record.line = 42;
    record.function = QStringLiteral("StreamProxy::onReply()");
    record.thread = QStringLiteral("流转线程");
    record.message = QStringLiteral("分片重试");
    const QString line = Logging::formatRecord(record);

    const LogTail::ParsedLine parsed = LogTail::parseLine(line);
    QVERIFY(parsed.parsed);
    QCOMPARE(parsed.level, QStringLiteral("警告"));
    QCOMPARE(parsed.module, QStringLiteral("流代理"));
    QCOMPARE(parsed.thread, QStringLiteral("流转线程"));
    QCOMPARE(parsed.message, QStringLiteral("分片重试"));

    LogTail::Filter filter;
    filter.level = QStringLiteral("警告");
    QVERIFY(LogTail::matches(line, filter));
    filter.module = QStringLiteral("流代理");
    QVERIFY(LogTail::matches(line, filter));
    filter.keyword = QStringLiteral("分片");
    QVERIFY(LogTail::matches(line, filter));
    filter.keyword = QStringLiteral("不存在");
    QVERIFY(!LogTail::matches(line, filter));

    filter = {};
    filter.level = QStringLiteral("错误");
    QVERIFY(!LogTail::matches(line, filter));

    // 非本项目格式的行不应被级别/模块过滤误杀；只受关键词约束。
    const QString raw = QStringLiteral("这是一条普通文本");
    filter = {};
    QVERIFY(LogTail::matches(raw, filter));
    filter.keyword = QStringLiteral("普通");
    QVERIFY(LogTail::matches(raw, filter));
}

void DiagnosticsTest::readTailAndFollow()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("current.log"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    for (int i = 1; i <= 6; ++i)
        file.write(QStringLiteral("line-%1\n").arg(i).toUtf8());
    file.close();

    QStringList lines;
    qint64 offset = 0;
    QString error;
    QVERIFY(LogTail::readTail(path, 4096, 3, &lines, &offset, &error));
    QCOMPARE(lines, (QStringList{QStringLiteral("line-4"), QStringLiteral("line-5"),
                                  QStringLiteral("line-6")}));
    QCOMPARE(offset, QFileInfo(path).size());

    QVERIFY(file.open(QIODevice::Append));
    file.write("line-7\n");
    file.close();

    QStringList added;
    QVERIFY(LogTail::readChunk(path, &offset, 4096, &added, &error));
    QCOMPARE(added, QStringList{QStringLiteral("line-7")});
    QCOMPARE(offset, QFileInfo(path).size());
}

void DiagnosticsTest::partialLineIsNotConsumed()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("current.log"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("complete\npartial");
    file.close();

    QStringList lines;
    qint64 offset = 0;
    QString error;
    QVERIFY(LogTail::readTail(path, 4096, 10, &lines, &offset, &error));
    QCOMPARE(lines, QStringList{QStringLiteral("complete")});
    QVERIFY(offset < QFileInfo(path).size());

    QStringList added;
    QVERIFY(LogTail::readChunk(path, &offset, 4096, &added, &error));
    QVERIFY(added.isEmpty());
    QCOMPARE(offset, QFileInfo(path).size() - QStringLiteral("partial").size());

    QVERIFY(file.open(QIODevice::Append));
    file.write("\n");
    file.close();
    QVERIFY(LogTail::readChunk(path, &offset, 4096, &added, &error));
    QCOMPARE(added, QStringList{QStringLiteral("partial")});
    QCOMPARE(offset, QFileInfo(path).size());
}

void DiagnosticsTest::exportPackageContainsSections()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString logs = dir.filePath(QStringLiteral("logs"));
    const QString crashes = dir.filePath(QStringLiteral("crash"));
    QVERIFY(QDir().mkpath(logs));
    QVERIFY(QDir().mkpath(crashes));

    QFile log(logs + QStringLiteral("/current.log"));
    QVERIFY(log.open(QIODevice::WriteOnly));
    log.write("line\n");
    log.close();

    QFile crash(crashes + QStringLiteral("/crash-1.txt"));
    QVERIFY(crash.open(QIODevice::WriteOnly));
    crash.write("dump text\n");
    crash.close();

    const QString target = dir.filePath(QStringLiteral("diagnostics.zip"));
    QJsonObject summary;
    summary.insert(QStringLiteral("version"), QStringLiteral("test"));
    QJsonObject settings;
    settings.insert(QStringLiteral("theme"), QStringLiteral("dark"));
    QJsonObject playback;
    playback.insert(QStringLiteral("title"), QStringLiteral("sample"));
    QJsonObject cache;
    cache.insert(QStringLiteral("partialMarkers"), 1);

    QString error;
    QVERIFY2(exportDiagnosticPackage(target, logs, {crashes}, summary, settings, playback,
                                     cache, &error),
             qPrintable(error));
    QVERIFY(QFileInfo::exists(target));

    QFile archive(target);
    QVERIFY(archive.open(QIODevice::ReadOnly));
    const QByteArray bytes = archive.readAll();
    QVERIFY(bytes.startsWith("PK\x03\x04"));

    bool valid = false;
    const QStringList names = centralNames(bytes, &valid);
    QVERIFY(valid);
    QCOMPARE(names.size(), 7);
    QVERIFY(names.contains(QStringLiteral("logs/current.log")));
    QVERIFY(names.contains(QStringLiteral("crash/crash-1.txt")));
    QVERIFY(names.contains(QStringLiteral("summary.json")));
    QVERIFY(names.contains(QStringLiteral("settings.json")));
    QVERIFY(names.contains(QStringLiteral("playback.json")));
    QVERIFY(names.contains(QStringLiteral("cache-summary.json")));
    QVERIFY(names.contains(QStringLiteral("README.txt")));
}

QTEST_GUILESS_MAIN(DiagnosticsTest)

#include "test_diagnostics.moc"

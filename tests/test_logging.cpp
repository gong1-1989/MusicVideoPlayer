#include "util/Logging.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

class LoggingTest : public QObject
{
    Q_OBJECT

private slots:
    void levelNames();
    void moduleNames();
    void recordFormat();
    void sourceLocation();
    void sessionFileName();
    void pruneKeepsNewestTen();
    void pruneProtectsCurrentFile();
    void pruneCountsLegacyFiles();
    void pruneIgnoresUnrelatedFiles();
};

void LoggingTest::levelNames()
{
    QCOMPARE(Logging::levelName(Logging::Level::Debug), QStringLiteral("调试"));
    QCOMPARE(Logging::levelName(Logging::Level::Info), QStringLiteral("信息"));
    QCOMPARE(Logging::levelName(Logging::Level::Warning), QStringLiteral("警告"));
    QCOMPARE(Logging::levelName(Logging::Level::Error), QStringLiteral("错误"));
    QCOMPARE(Logging::levelName(Logging::Level::Fatal), QStringLiteral("致命"));
}

void LoggingTest::moduleNames()
{
    QCOMPARE(Logging::moduleName(QStringLiteral("mvp.stream")), QStringLiteral("流代理"));
    QCOMPARE(Logging::moduleName(QStringLiteral("mvp.net.probe")), QStringLiteral("源探查"));
    QCOMPARE(Logging::moduleName(QStringLiteral("qt.qpa.window")), QStringLiteral("Qt 内部"));
    QCOMPARE(Logging::moduleName(QStringLiteral("mvp.unknown")), QStringLiteral("其他"));
}

void LoggingTest::recordFormat()
{
    Logging::Record record;
    record.timestamp = QDateTime(QDate(2026, 11, 29), QTime(23, 10, 12, 345));
    record.level = Logging::Level::Warning;
    record.category = QStringLiteral("mvp.stream");
    record.file = QStringLiteral("F:/repo/src/stream/StreamProxy.cpp");
    record.line = 1201;
    record.function = QStringLiteral("StreamProxy::onRangePartReply(int)");
    record.thread = QStringLiteral("流转线程");
    record.message = QStringLiteral("分片失败\n准备重试");

    const QString line = Logging::formatRecord(record);
    QVERIFY(line.startsWith(QStringLiteral(
        "2026-11-29 23:10:12.345 [警告] [流转线程] [流代理] "
        "[src/stream/StreamProxy.cpp:1201 StreamProxy::onRangePartReply(int)] ")));
    QVERIFY(line.contains(QStringLiteral("分片失败\\n准备重试")));
}

void LoggingTest::sourceLocation()
{
    QCOMPARE(Logging::sourceLocation(QStringLiteral("F:\\repo\\src\\app\\main.cpp"), 42,
                                     QStringLiteral("main")),
             QStringLiteral("src/app/main.cpp:42 main"));
    QCOMPARE(Logging::sourceLocation(QString(), 0, QString()), QStringLiteral("未知位置"));
    QCOMPARE(Logging::sourceLocation(QStringLiteral("src/app/main.cpp"), 7, QString()),
             QStringLiteral("src/app/main.cpp:7 未知函数"));
}

void LoggingTest::sessionFileName()
{
    const QDateTime timestamp(QDate(2026, 11, 29), QTime(23, 10, 12, 345));
    QCOMPARE(Logging::sessionFileName(timestamp, 18896),
             QStringLiteral("MusicVideoPlayer_20261129_231012_345_p18896.log"));
}

void LoggingTest::pruneKeepsNewestTen()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QDir directory(dir.path());
    const QDateTime base(QDate(2026, 11, 29), QTime(23, 0, 0));
    QStringList names;
    for (int i = 0; i < 12; ++i) {
        const QString name =
            Logging::sessionFileName(base.addSecs(i), 1000 + i);
        QFile file(directory.filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("日志");
        file.close();
        names.append(name);
    }

    const QString current = directory.filePath(names.last());
    QCOMPARE(Logging::pruneOldLogs(dir.path(), 10, current), 2);
    QVERIFY(!QFileInfo::exists(directory.filePath(names.at(0))));
    QVERIFY(!QFileInfo::exists(directory.filePath(names.at(1))));
    QVERIFY(QFileInfo::exists(current));
    QCOMPARE(directory.entryInfoList(QStringList() << QStringLiteral("MusicVideoPlayer_*.log"),
                                     QDir::Files).size(),
             10);
}

void LoggingTest::pruneProtectsCurrentFile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QDir directory(dir.path());
    const QDateTime base(QDate(2026, 11, 29), QTime(23, 0, 0));
    QStringList names;
    for (int i = 0; i < 11; ++i) {
        const QString name = Logging::sessionFileName(base.addSecs(i), 2000 + i);
        QFile file(directory.filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("日志");
        file.close();
        names.append(name);
    }

    // 当前文件是最旧的一个；清理时必须跳过它，改删下一个最旧文件。
    const QString current = directory.filePath(names.first());
    const int removed = Logging::pruneOldLogs(dir.path(), 10, current);
    QCOMPARE(removed, 1);
    QVERIFY(QFileInfo::exists(current));
    QVERIFY(!QFileInfo::exists(directory.filePath(names.at(1))));
}

void LoggingTest::pruneCountsLegacyFiles()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QDir directory(dir.path());

    QFile legacy(directory.filePath(QStringLiteral("MusicVideoPlayer.log")));
    QVERIFY(legacy.open(QIODevice::WriteOnly));
    legacy.write("旧日志");
    legacy.close();

    QStringList names;
    const QDateTime base(QDate(2026, 11, 30), QTime(0, 0, 0));
    for (int i = 0; i < 10; ++i) {
        const QString name = Logging::sessionFileName(base.addSecs(i), 4000 + i);
        QFile file(directory.filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("新日志");
        file.close();
        names.append(name);
    }

    const QString current = directory.filePath(names.last());
    QCOMPARE(Logging::pruneOldLogs(dir.path(), 10, current), 1);
    QVERIFY(!QFileInfo::exists(directory.filePath(QStringLiteral("MusicVideoPlayer.log"))));
    QCOMPARE(directory.entryInfoList(QStringList() << QStringLiteral("MusicVideoPlayer_*.log"),
                                     QDir::Files).size(),
             10);
}

void LoggingTest::pruneIgnoresUnrelatedFiles()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QDir directory(dir.path());
    QFile unrelated(directory.filePath(QStringLiteral("other.log")));
    QVERIFY(unrelated.open(QIODevice::WriteOnly));
    unrelated.write("不要删除");
    unrelated.close();

    const QString name = Logging::sessionFileName(QDateTime::currentDateTime(), 3000);
    QFile currentFile(directory.filePath(name));
    QVERIFY(currentFile.open(QIODevice::WriteOnly));
    currentFile.write("当前");
    currentFile.close();

    QCOMPARE(Logging::pruneOldLogs(dir.path(), 10, directory.filePath(name)), 0);
    QVERIFY(QFileInfo::exists(directory.filePath(QStringLiteral("other.log"))));
}

QTEST_GUILESS_MAIN(LoggingTest)

#include "test_logging.moc"

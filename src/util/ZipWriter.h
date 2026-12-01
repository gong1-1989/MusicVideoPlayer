/// @file ZipWriter.h
/// @brief 诊断包使用的轻量 ZIP 写入器（仅存储，不压缩）。
/// @note 诊断包里的日志、JSON 和 dump 已经足够小，避免为压缩额外引入依赖；
///       写入采用临时文件，失败时不会留下半截压缩包。
#ifndef ZIPWRITER_H
#define ZIPWRITER_H

#include <QByteArray>
#include <QString>
#include <QVector>

class QFile;

class ZipWriter
{
public:
    explicit ZipWriter(const QString &targetPath);
    ~ZipWriter();

    /// @brief 添加内存中的文件内容。
    bool addData(const QString &entryName, const QByteArray &data);

    /// @brief 添加磁盘文件，按块读取，避免大 dump 一次性进内存。
    bool addFile(const QString &entryName, const QString &sourcePath);

    /// @brief 写完中央目录并原子替换目标文件。
    bool close();

    QString errorString() const { return m_error; }

private:
    struct Entry
    {
        QString name;
        quint32 crc = 0;
        quint32 size = 0;
        quint32 offset = 0;
    };

    bool ensureOpen();
    bool writeHeader(const QString &entryName, quint32 *offset);
    bool writeDescriptor(quint32 crc, quint32 size);
    bool fail(const QString &message);

    QString m_targetPath;
    QString m_tempPath;
    QFile *m_file = nullptr;
    QVector<Entry> m_entries;
    QString m_error;
    bool m_closed = false;
};

#endif // ZIPWRITER_H

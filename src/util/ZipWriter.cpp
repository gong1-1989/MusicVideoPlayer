/// @file ZipWriter.cpp
/// @brief 最小 ZIP 写入实现：仅存储、UTF-8 文件名、数据描述符记录大小。
#include "util/ZipWriter.h"
#include "util/Logging.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace {

constexpr quint32 kLocalHeader = 0x04034b50;
constexpr quint32 kDataDescriptor = 0x08074b50;
constexpr quint32 kCentralHeader = 0x02014b50;
constexpr quint32 kEndOfCentral = 0x06054b50;

/// @brief 标准 CRC-32（多项式 0xEDB88320）查表。
const quint32 *crcTable()
{
    static quint32 table[256] = {};
    static bool ready = false;
    if (!ready) {
        for (quint32 i = 0; i < 256; ++i) {
            quint32 value = i;
            for (int bit = 0; bit < 8; ++bit)
                value = (value & 1) ? (0xEDB88320u ^ (value >> 1)) : (value >> 1);
            table[i] = value;
        }
        ready = true;
    }
    return table;
}

quint32 crc32Update(quint32 crc, const QByteArray &data)
{
    const quint32 *table = crcTable();
    for (const char byte : data)
        crc = table[(crc ^ static_cast<quint8>(byte)) & 0xFFu] ^ (crc >> 8);
    return crc;
}

quint16 dosTime(const QDateTime &time)
{
    return static_cast<quint16>((time.time().hour() << 11)
                                | (time.time().minute() << 5)
                                | (time.time().second() / 2));
}

quint16 dosDate(const QDateTime &time)
{
    const int year = qMax(1980, time.date().year());
    return static_cast<quint16>(((year - 1980) << 9) | (time.date().month() << 5)
                                | time.date().day());
}

void append16(QByteArray *buffer, quint16 value)
{
    buffer->append(static_cast<char>(value & 0xFF));
    buffer->append(static_cast<char>((value >> 8) & 0xFF));
}

void append32(QByteArray *buffer, quint32 value)
{
    append16(buffer, static_cast<quint16>(value & 0xFFFF));
    append16(buffer, static_cast<quint16>((value >> 16) & 0xFFFF));
}

QString safeEntryName(const QString &name)
{
    QString normalized = name.trimmed();
    normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (normalized.startsWith(QLatin1Char('/')))
        normalized.remove(0, 1);
    if (normalized.isEmpty() || normalized.contains(QStringLiteral(".."))
        || normalized.contains(QLatin1Char(':')))
        return {};
    return normalized;
}

} // namespace

ZipWriter::ZipWriter(const QString &targetPath)
    : m_targetPath(targetPath)
    , m_tempPath(targetPath + QStringLiteral(".part"))
{
}

ZipWriter::~ZipWriter()
{
    if (!m_closed && !m_tempPath.isEmpty())
        QFile::remove(m_tempPath);
    delete m_file;
}

bool ZipWriter::fail(const QString &message)
{
    if (m_error.isEmpty()) {
        m_error = message;
        MVP_LOG_ERROR(lcApp) << "诊断包写入失败" << message;
    }
    return false;
}

bool ZipWriter::ensureOpen()
{
    if (m_closed)
        return fail(QStringLiteral("压缩包已经关闭"));
    if (m_file != nullptr)
        return true;

    const QString directory = QFileInfo(m_targetPath).absolutePath();
    if (directory.isEmpty() || !QDir().mkpath(directory))
        return fail(QStringLiteral("无法创建诊断包目录：%1").arg(directory));

    m_file = new QFile(m_tempPath);
    if (!m_file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        const QString path = m_tempPath;
        delete m_file;
        m_file = nullptr;
        return fail(QStringLiteral("无法写入诊断包：%1").arg(path));
    }
    return true;
}

bool ZipWriter::writeHeader(const QString &entryName, quint32 *offset)
{
    if (offset == nullptr)
        return false;
    const QString name = safeEntryName(entryName);
    if (name.isEmpty())
        return fail(QStringLiteral("非法压缩包条目名：%1").arg(entryName));

    const QDateTime now = QDateTime::currentDateTime();
    const QByteArray utf8Name = name.toUtf8();
    *offset = static_cast<quint32>(m_file->pos());
    QByteArray header;
    append32(&header, kLocalHeader);
    append16(&header, 20);  // version needed
    append16(&header, 0x0808); // UTF-8 名称 + 数据描述符
    append16(&header, 0);   // store
    append16(&header, dosTime(now));
    append16(&header, dosDate(now));
    append32(&header, 0);   // crc 由描述符补
    append32(&header, 0);
    append32(&header, 0);
    append16(&header, static_cast<quint16>(utf8Name.size()));
    append16(&header, 0);   // extra length
    header.append(utf8Name);
    if (m_file->write(header) != header.size())
        return fail(QStringLiteral("写入 ZIP 条目头失败：%1").arg(name));
    return true;
}

bool ZipWriter::writeDescriptor(quint32 crc, quint32 size)
{
    QByteArray descriptor;
    append32(&descriptor, kDataDescriptor);
    append32(&descriptor, crc);
    append32(&descriptor, size);
    append32(&descriptor, size);
    if (m_file->write(descriptor) != descriptor.size())
        return fail(QStringLiteral("写入 ZIP 数据描述符失败"));
    return true;
}

bool ZipWriter::addData(const QString &entryName, const QByteArray &data)
{
    if (!ensureOpen())
        return false;
    const quint32 size = static_cast<quint32>(data.size());
    if (data.size() > 0xFFFFFFFFll)
        return fail(QStringLiteral("ZIP 条目的未压缩内容超过 4GB：%1").arg(entryName));

    Entry entry;
    entry.name = safeEntryName(entryName);
    if (entry.name.isEmpty())
        return fail(QStringLiteral("非法压缩包条目名：%1").arg(entryName));
    if (!writeHeader(entry.name, &entry.offset))
        return false;
    if (m_file->write(data) != data.size())
        return fail(QStringLiteral("写入 ZIP 条目内容失败：%1").arg(entry.name));

    const quint32 crc = crc32Update(0xFFFFFFFFu, data) ^ 0xFFFFFFFFu;
    if (!writeDescriptor(crc, size))
        return false;
    entry.crc = crc;
    entry.size = size;
    m_entries.append(entry);
    return true;
}

bool ZipWriter::addFile(const QString &entryName, const QString &sourcePath)
{
    if (!ensureOpen())
        return false;
    QFile source(sourcePath);
    if (!source.open(QIODevice::ReadOnly))
        return fail(QStringLiteral("无法读取待打包文件：%1").arg(sourcePath));
    if (source.size() > 0xFFFFFFFFll)
        return fail(QStringLiteral("ZIP 条目的未压缩内容超过 4GB：%1").arg(entryName));

    Entry entry;
    entry.name = safeEntryName(entryName);
    if (entry.name.isEmpty())
        return fail(QStringLiteral("非法压缩包条目名：%1").arg(entryName));
    if (!writeHeader(entry.name, &entry.offset))
        return false;

    quint32 crc = 0xFFFFFFFFu;
    quint32 total = 0;
    constexpr int kChunk = 1 << 20;
    while (!source.atEnd()) {
        const QByteArray chunk = source.read(kChunk);
        if (chunk.isEmpty() && source.error() != QFileDevice::NoError)
            return fail(QStringLiteral("读取待打包文件失败：%1").arg(sourcePath));
        if (chunk.isEmpty())
            break;
        if (m_file->write(chunk) != chunk.size())
            return fail(QStringLiteral("写入 ZIP 条目内容失败：%1").arg(entry.name));
        crc = crc32Update(crc, chunk);
        total += static_cast<quint32>(chunk.size());
    }
    const quint32 finalCrc = crc ^ 0xFFFFFFFFu;
    if (!writeDescriptor(finalCrc, total))
        return false;
    entry.crc = finalCrc;
    entry.size = total;
    m_entries.append(entry);
    return true;
}

bool ZipWriter::close()
{
    if (m_closed)
        return true;
    if (!ensureOpen())
        return false;
    if (m_entries.size() > 65535)
        return fail(QStringLiteral("ZIP 条目数量超过上限"));

    const quint32 centralOffset = static_cast<quint32>(m_file->pos());
    const QDateTime now = QDateTime::currentDateTime();
    for (const Entry &entry : m_entries) {
        const QByteArray name = entry.name.toUtf8();
        QByteArray header;
        append32(&header, kCentralHeader);
        append16(&header, 20);  // version made
        append16(&header, 20);  // version needed
        append16(&header, 0x0808);
        append16(&header, 0);
        append16(&header, dosTime(now));
        append16(&header, dosDate(now));
        append32(&header, entry.crc);
        append32(&header, entry.size);
        append32(&header, entry.size);
        append16(&header, static_cast<quint16>(name.size()));
        append16(&header, 0); // extra
        append16(&header, 0); // comment
        append16(&header, 0); // disk
        append16(&header, 0); // internal attrs
        append32(&header, 0); // external attrs
        append32(&header, entry.offset);
        header.append(name);
        if (m_file->write(header) != header.size())
            return fail(QStringLiteral("写入 ZIP 中央目录失败"));
    }
    const quint32 centralSize = static_cast<quint32>(m_file->pos()) - centralOffset;

    QByteArray end;
    append32(&end, kEndOfCentral);
    append16(&end, 0);
    append16(&end, 0);
    append16(&end, static_cast<quint16>(m_entries.size()));
    append16(&end, static_cast<quint16>(m_entries.size()));
    append32(&end, centralSize);
    append32(&end, centralOffset);
    append16(&end, 0);
    if (m_file->write(end) != end.size())
        return fail(QStringLiteral("写入 ZIP 结束记录失败"));

    m_file->close();
    delete m_file;
    m_file = nullptr;

    if (QFileInfo::exists(m_targetPath) && !QFile::remove(m_targetPath))
        return fail(QStringLiteral("无法替换旧诊断包：%1").arg(m_targetPath));
    if (!QFile::rename(m_tempPath, m_targetPath))
        return fail(QStringLiteral("无法保存诊断包：%1").arg(m_targetPath));

    m_closed = true;
    return true;
}

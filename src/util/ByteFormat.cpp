/// @file ByteFormat.cpp
/// @brief 统一的字节数格式化实现。
#include "util/ByteFormat.h"

#include <QString>

namespace ByteFormat {

QString formatBytes(qint64 bytes)
{
    if (bytes <= 0)
        return QStringLiteral("0 B");

    constexpr qint64 kb = 1024;
    constexpr qint64 mb = kb * 1024;
    constexpr qint64 gb = mb * 1024;

    if (bytes < kb)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < mb)
        return QStringLiteral("%1 KB").arg(QString::number(double(bytes) / kb, 'f', 1));
    if (bytes < gb)
        return QStringLiteral("%1 MB").arg(QString::number(double(bytes) / mb, 'f', 1));
    return QStringLiteral("%1 GB").arg(QString::number(double(bytes) / gb, 'f', 2));
}

} // namespace ByteFormat

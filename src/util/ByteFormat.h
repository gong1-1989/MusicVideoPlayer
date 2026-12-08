#ifndef BYTEFORMAT_H
#define BYTEFORMAT_H

#include <QString>

/// 字节数 → 界面文字的单一口径。
///
/// 缓存中心、更新设置页与更新下载器原先各有一套 formatBytes，对 0 字节和小数位
/// 的处理不同：同一份占用在更新页会显示“0 MB”，在缓存页却显示“0 B”。
/// 统一放在这里之后，所有面板对“大小/占用/进度总量”给出同一格式。
namespace ByteFormat {

/// @param bytes 字节数；负数与 0 一律显示为 "0 B"。
/// @return `B` 不带小数；`KB`/`MB` 保留一位小数；`GB` 保留两位小数。
QString formatBytes(qint64 bytes);

} // namespace ByteFormat

#endif // BYTEFORMAT_H

#ifndef HTMLENCODING_H
#define HTMLENCODING_H

#include "util/GbkTable.h"

#include <QByteArray>
#include <QString>
#include <QStringDecoder>

/// 页面字节 → 文本。
///
/// 采集站、老音乐站、小影视站里 GBK/GB2312 的占比很高，只按 UTF-8 解会整页
/// 变成替换字符：标题、歌手、首页里的“音乐/搜索”字样、表单字段值全部匹配
/// 失败，探测会误判成“首页没有搜索入口”，播放页也会解析不到媒体地址。
///
/// 判定顺序与浏览器一致：BOM → 声明里的 charset → UTF-8 → 替换字符过多时
/// 按 GBK 再解一次。
///
/// 注意：本项目的 Qt 构建没有 ICU，`QStringDecoder("GB18030")` 会构造出一个
/// 无效解码器并直接返回空串（比乱码更糟），所以 GBK 走自带的映射表。
namespace HtmlEncoding {

/// 声明了 GBK/GB2312 的页面按 GBK 解。
inline bool declaresGbFamily(const QByteArray &raw)
{
    const QByteArray head = raw.left(2048).toLower();
    return head.contains("charset=gb") || head.contains("charset=\"gb")
           || head.contains("gb2312") || head.contains("gbk");
}

/// GBK（CP936）解码：单字节 ASCII、0x80 的欧元符号、双字节查表。
inline QString decodeGbk(const QByteArray &raw)
{
    QString out;
    out.reserve(raw.size());
    int i = 0;
    while (i < raw.size()) {
        const unsigned char lead = static_cast<unsigned char>(raw.at(i));
        if (lead < 0x80) {
            out.append(QChar(lead));
            ++i;
            continue;
        }
        if (lead == 0x80) {
            // CP936 把单字节 0x80 映射成欧元符号。
            out.append(QChar(0x20AC));
            ++i;
            continue;
        }
        if (lead >= 0x81 && lead <= 0xFE && i + 1 < raw.size()) {
            const unsigned char trail = static_cast<unsigned char>(raw.at(i + 1));
            const bool validTrail = (trail >= 0x40 && trail <= 0x7E)
                                    || (trail >= 0x80 && trail <= 0xFE);
            if (validTrail) {
                const unsigned short code = GbkTable::kMap[GbkTable::indexOf(lead, trail)];
                out.append(code != 0 ? QChar(code) : QChar(0xFFFD));
                // 未映射也要吞掉两个字节，否则会错位把后半截当新字符。
                i += 2;
                continue;
            }
        }
        // 其余（含 GB18030 四字节序列）：占位一个字符，继续向后扫描。
        out.append(QChar(0xFFFD));
        ++i;
    }
    return out;
}

inline QString decode(const QByteArray &raw)
{
    if (raw.isEmpty())
        return QString();
    // 先认 BOM：UTF-16 页面按 UTF-8 解会整页乱码，而 charset 又常常没写。
    if (raw.startsWith("\xEF\xBB\xBF"))
        return QString::fromUtf8(raw.mid(3));
    if (raw.startsWith("\xFF\xFE") || raw.startsWith("\xFE\xFF")) {
        const bool littleEndian = raw.startsWith("\xFF\xFE");
        QStringDecoder decoder(littleEndian ? "UTF-16LE" : "UTF-16BE");
        return decoder.decode(raw.mid(2));
    }
    if (declaresGbFamily(raw))
        return decodeGbk(raw);

    const QString utf8 = QString::fromUtf8(raw);
    // 声明 utf-8 但正文实际是 GBK 的站点不少；单个坏字节不该触发回退，
    // 只有替换字符数量足够多（GBK 中文页几乎整页都是）才按 GBK 重解。
    const int bad = utf8.count(QChar(0xFFFD));
    if (bad >= 3 && bad * 8 >= utf8.size())
        return decodeGbk(raw);
    return utf8;
}

} // namespace HtmlEncoding

#endif // HTMLENCODING_H

#ifndef DOWNLOADPATHS_H
#define DOWNLOADPATHS_H

#include <QString>
#include <QUrl>

#include <functional>

namespace DownloadPaths {

/// 在目标目录生成不覆盖已有文件的路径；同名时追加 “ (1)”“ (2)”。
/// inUse 用于把下载队列里已经开始占用的路径也算作冲突，避免两个任务
/// 同时拿同一个最终名和同一个 .mvpdownload 半成品。
using PathInUse = std::function<bool(const QString &)>;
QString uniqueFilePath(const QString &directory, const QString &fileName,
                       const PathInUse &inUse = PathInUse());

/// 下载根目录下按媒体类型分“音乐”“影视”子目录，避免音频和视频混在一起。
QString mediaDirectory(const QString &root, bool video);

/// 由合集标题生成安全目录名：优先使用源解析给出的基础剧名，为空时退回
/// 条目标题；去掉“（共 N 集）”“ · 第 N 集”这类展示后缀，并清洗非法字符。
QString collectionFolderName(const QString &collectionTitle,
                             const QString &fallbackTitle);

/// 合集下载目录：在“音乐”或“影视”目录下再建合集子目录。
/// 已存在的同名目录直接复用，便于中断后继续补齐；同名路径被文件占用时
/// 追加“ (1)”“ (2)”直到得到可用目录。
QString collectionDirectory(const QString &root, bool video,
                            const QString &folderName);

/// 比较两个路径是否指向同一个文件；Windows 下按大小写不敏感处理。
bool pathsReferToSameFile(const QString &a, const QString &b);
/// 根据地址和是否 HLS 选默认扩展名。HLS 统一先落 .ts，下载完成后再无损转 MP4。
QString suffixForDownload(const QUrl &url, bool hls, bool video);

} // namespace DownloadPaths

#endif // DOWNLOADPATHS_H

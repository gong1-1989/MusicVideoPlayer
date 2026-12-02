#ifndef SOURCEPACKAGE_H
#define SOURCEPACKAGE_H

#include "net/SourceConfig.h"

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

/// 搜索源配置包：用于在本机之间迁移、分享或从订阅地址更新源列表。
/// 配置包只包含源定义，不包含外部解析器命令、下载目录等本机设置。
struct SourcePackage
{
    QString name;
    QDateTime exportedAt;
    QVector<SourceConfig> sources;
    /// 解析时跳过的无效/重复源等提示，导入界面原样展示给用户。
    QStringList warnings;
};

/// 判断一段字节是否为可识别的配置包并解码。
/// 支持标准对象（format=mvp-sources）和裸源数组两种输入，方便手工编写。
bool parseSourcePackage(const QByteArray &data, SourcePackage *package,
                        QString *error = nullptr);

/// 导出配置包。默认会剥掉 Cookie 与敏感请求头，保证配置包可跨机器使用；
/// includePlainSecrets=true 时按用户显式确认写明文凭据。
QByteArray serializeSourcePackage(const SourcePackage &package,
                                  bool includePlainSecrets = false);

enum class SourceImportMode {
    Merge,
    Replace
};

struct SourceImportResult
{
    QVector<SourceConfig> sources;
    int added = 0;
    int updated = 0;
    int skipped = 0;
    QStringList warnings;
};

/// 合并/替换导入源。外部解析器源一律先置为停用，避免导入即执行本机命令；
/// 同名内置源不会被导入配置覆盖。
SourceImportResult mergeImportedSources(const QVector<SourceConfig> &existing,
                                        const QVector<SourceConfig> &incoming,
                                        SourceImportMode mode);

/// 去掉敏感请求头与 Cookie，并强制停用外部解析器源。
/// 订阅地址属于远端输入，必须经过这一步再进入草稿。
QVector<SourceConfig> sanitizeRemoteSources(const QVector<SourceConfig> &sources,
                                            QStringList *warnings = nullptr);

#endif // SOURCEPACKAGE_H

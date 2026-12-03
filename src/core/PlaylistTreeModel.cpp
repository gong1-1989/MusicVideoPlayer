/// @file PlaylistTreeModel.cpp
/// @brief 视频播放列表的剧集折叠树实现。
#include "core/PlaylistTreeModel.h"

#include "core/PlaylistModel.h"

#include <QFont>
#include <QIcon>
#include <QMimeData>
#include <QPixmap>
#include <QRegularExpression>
#include <QStandardItem>

#include <utility>

namespace {

/// 剧名后面常带“ · 第 3 集”或“ 第 3 集”；折叠父行只保留基础剧名。
QString stripEpisodeSuffix(const QString &title)
{
    static const QRegularExpression suffix(
        QStringLiteral("\\s*(?:[·:：\\-]\\s*)?第\\s*\\d+\\s*[集话期].*$"));
    QString base = title;
    base.remove(suffix);
    return base.trimmed();
}

QString stripCollectionCount(const QString &title)
{
    static const QRegularExpression count(
        QStringLiteral("\\s*[（(]\\s*共\\s*\\d+\\s*集\\s*[）)]\\s*$"));
    QString base = title;
    base.remove(count);
    return base.trimmed();
}

/// 剧集行用一个全透明图标占位：分支区关闭后靠它保留一级缩进，
/// 又不会在左侧画出任何可见色块。
QIcon episodeIndentIcon()
{
    static QIcon icon;
    if (icon.isNull()) {
        QPixmap pixmap(14, 14);
        pixmap.fill(Qt::transparent);
        icon = QIcon(pixmap);
    }
    return icon;
}

/// 树节点允许拖动排序，但不接受把外部行直接插入树模型：
/// 真正的重排由 PlaylistController 转换回扁平源行后统一执行。
void makeDraggable(QStandardItem *item)
{
    if (item == nullptr)
        return;
    item->setFlags((item->flags() | Qt::ItemIsDragEnabled) & ~Qt::ItemIsDropEnabled);
}

} // namespace

/// @brief 生成播放列表内的剧集分组键：来源键 + 规范剧名。
/// @note 在线条目的 collectionKey 由“源 ID + 单次搜索序号”组成，每次搜索都会
///       从头递增，跨搜索并不唯一；只按它分组会把不同剧（如黑猫警长第一部/
///       第二部）并成一组，后加入的剧看起来“消失”，再次添加只提示“已存在”。
///       本地文件夹导入则用规范绝对路径作来源键，不同目录即使同名也不会互并。
QString PlaylistTreeModel::groupKeyForItem(const MediaItem &item)
{
    if (item.type != MediaType::Video || item.collectionKey.isEmpty())
        return QString();

    QString title = stripCollectionCount(item.collectionTitle);
    if (title.isEmpty())
        title = stripEpisodeSuffix(stripCollectionCount(item.title));
    title = title.trimmed();
    // \x1f 不会出现在正常标题里，避免 key 与 title 拼接时产生歧义。
    return item.collectionKey + QChar(0x1f) + title;
}

PlaylistTreeModel::PlaylistTreeModel(PlaylistModel *source, QObject *parent)
    : QStandardItemModel(parent)
    , m_source(source)
{
    setColumnCount(1);
    if (m_source == nullptr)
        return;

    connect(m_source, &QAbstractItemModel::rowsInserted, this, &PlaylistTreeModel::rebuild);
    connect(m_source, &QAbstractItemModel::rowsRemoved, this, &PlaylistTreeModel::rebuild);
    connect(m_source, &QAbstractItemModel::modelReset, this, &PlaylistTreeModel::rebuild);
    connect(m_source, &QAbstractItemModel::dataChanged, this,
            &PlaylistTreeModel::onSourceDataChanged);
    rebuild();
}

/// @brief 影视树拖拽也使用私有 MIME；负载记录分组键/源行，便于同进程内
/// 只在本视图内部接受，不会把影视行误投到音乐列表。
QStringList PlaylistTreeModel::mimeTypes() const
{
    return {QString::fromLatin1(PlaylistMime::VideoRows)};
}

QMimeData *PlaylistTreeModel::mimeData(const QModelIndexList &indexes) const
{
    QStringList entries;
    entries.reserve(indexes.size());
    for (const QModelIndex &index : indexes) {
        if (!index.isValid())
            continue;
        if (isGroup(index)) {
            const QString key = groupKey(index);
            if (!key.isEmpty())
                entries.append(QStringLiteral("g:") + key);
        } else {
            const int row = sourceRow(index);
            if (row >= 0)
                entries.append(QStringLiteral("r:") + QString::number(row));
        }
    }
    if (entries.isEmpty())
        return nullptr;

    auto *data = new QMimeData;
    data->setData(QString::fromLatin1(PlaylistMime::VideoRows),
                  entries.join(QLatin1Char('\n')).toUtf8());
    return data;
}

bool PlaylistTreeModel::canDropMimeData(const QMimeData *data, Qt::DropAction, int, int,
                                        const QModelIndex &) const
{
    return data != nullptr && data->hasFormat(QString::fromLatin1(PlaylistMime::VideoRows));
}

Qt::DropActions PlaylistTreeModel::supportedDropActions() const
{
    return Qt::MoveAction | Qt::CopyAction;
}

Qt::DropActions PlaylistTreeModel::supportedDragActions() const
{
    return Qt::MoveAction;
}

int PlaylistTreeModel::sourceRow(const QModelIndex &index) const
{
    if (!index.isValid())
        return -1;
    return index.data(SourceRowRole).toInt();
}

bool PlaylistTreeModel::isGroup(const QModelIndex &index) const
{
    return index.isValid() && index.data(IsGroupRole).toBool();
}

QString PlaylistTreeModel::groupKey(const QModelIndex &index) const
{
    return index.isValid() ? index.data(GroupKeyRole).toString() : QString();
}

int PlaylistTreeModel::groupSize(const QModelIndex &index) const
{
    return index.isValid() ? index.data(GroupSizeRole).toInt() : 0;
}

QModelIndex PlaylistTreeModel::indexForSourceRow(int row) const
{
    if (row < 0)
        return QModelIndex();

    for (int top = 0; top < rowCount(); ++top) {
        const QModelIndex indexAt = index(top, 0);
        if (indexAt.data(SourceRowRole).toInt() == row && !indexAt.data(IsGroupRole).toBool())
            return indexAt;
        if (!indexAt.data(IsGroupRole).toBool())
            continue;

        const QStandardItem *groupItem = itemFromIndex(indexAt);
        if (groupItem == nullptr)
            continue;
        for (int child = 0; child < groupItem->rowCount(); ++child) {
            const QModelIndex childIndex = index(child, 0, indexAt);
            if (childIndex.data(SourceRowRole).toInt() == row)
                return childIndex;
        }
    }
    return QModelIndex();
}

QModelIndex PlaylistTreeModel::indexForGroup(const QString &key) const
{
    if (key.isEmpty())
        return QModelIndex();
    for (int top = 0; top < rowCount(); ++top) {
        const QModelIndex indexAt = index(top, 0);
        if (indexAt.data(IsGroupRole).toBool() && indexAt.data(GroupKeyRole).toString() == key)
            return indexAt;
    }
    return QModelIndex();
}

QVector<int> PlaylistTreeModel::sourceRowsForGroup(const QString &key) const
{
    QVector<int> rows;
    const QModelIndex groupIndex = indexForGroup(key);
    if (!groupIndex.isValid())
        return rows;

    const QStandardItem *groupItem = itemFromIndex(groupIndex);
    if (groupItem == nullptr)
        return rows;
    rows.reserve(groupItem->rowCount());
    for (int child = 0; child < groupItem->rowCount(); ++child) {
        const QModelIndex childIndex = index(child, 0, groupIndex);
        const int row = childIndex.data(SourceRowRole).toInt();
        if (row >= 0)
            rows.append(row);
    }
    return rows;
}

void PlaylistTreeModel::setGroupExpanded(const QString &key, bool expanded)
{
    if (key.isEmpty())
        return;
    if (expanded)
        m_expandedKeys.insert(key);
    else
        m_expandedKeys.remove(key);
}

QStringList PlaylistTreeModel::expandedGroupKeys() const
{
    QStringList result;
    result.reserve(m_expandedKeys.size());
    for (const QString &key : m_expandedKeys)
        result.append(key);
    return result;
}

void PlaylistTreeModel::rebuild()
{
    clear();
    setColumnCount(1);
    m_sourceDisplay.clear();
    if (m_source == nullptr) {
        emit structureRebuilt();
        return;
    }

    QHash<QString, int> countByKey;
    for (int row = 0; row < m_source->size(); ++row) {
        const MediaItem item = m_source->itemAt(row);
        const QString key = groupKeyForItem(item);
        if (!key.isEmpty())
            ++countByKey[key];
    }

    QSet<QString> builtGroups;
    for (int row = 0; row < m_source->size(); ++row) {
        const MediaItem sourceItem = m_source->itemAt(row);
        const QString key = groupKeyForItem(sourceItem);
        if (key.isEmpty() || countByKey.value(key) < 2) {
            QString leafText =
                m_source->data(m_source->index(row, 0), Qt::DisplayRole).toString();
            // 旧数据可能给视频标题加 “▶ ” 前缀；树视图已有展开箭头，
            // 恢复旧列表时移除前缀，避免出现两个三角。
            if (sourceItem.type == MediaType::Video
                && leafText.startsWith(QStringLiteral("▶ "))) {
                leafText.remove(0, 2);
            }
            QStandardItem *leaf = new QStandardItem(leafText);
            leaf->setEditable(false);
            makeDraggable(leaf);
            leaf->setData(row, SourceRowRole);
            leaf->setData(false, IsGroupRole);
            leaf->setData(sourceItem.type == MediaType::Video ? key : QString(),
                          GroupKeyRole);
            leaf->setData(1, GroupSizeRole);
            leaf->setToolTip(m_source->data(m_source->index(row, 0), Qt::ToolTipRole).toString());
            invisibleRootItem()->appendRow(leaf);
            m_sourceDisplay.insert(
                row, m_source->data(m_source->index(row, 0), Qt::DisplayRole).toString()
                         + key + sourceItem.collectionTitle
                         + QString::number(sourceItem.collectionSize));
            continue;
        }

        if (builtGroups.contains(key))
            continue;
        builtGroups.insert(key);

        QVector<int> rows;
        for (int candidate = 0; candidate < m_source->size(); ++candidate) {
            const MediaItem item = m_source->itemAt(candidate);
            if (groupKeyForItem(item) == key)
                rows.append(candidate);
        }

        QStandardItem *groupItem = new QStandardItem(groupTitle(rows));
        groupItem->setEditable(false);
        makeDraggable(groupItem);
        groupItem->setData(rows.first(), SourceRowRole);
        groupItem->setData(true, IsGroupRole);
        groupItem->setData(key, GroupKeyRole);
        groupItem->setData(rows.size(), GroupSizeRole);
        QFont groupFont = groupItem->font();
        groupFont.setBold(true);
        groupItem->setFont(groupFont);
        groupItem->setToolTip(tr("%1\n来源：%2；单击剧头展开/收起。")
                                  .arg(groupTitle(rows),
                                       rows.first() >= 0 && m_source->itemAt(rows.first()).online
                                           ? tr("网络")
                                           : tr("本地")));
        invisibleRootItem()->appendRow(groupItem);

        for (int sourceRow : std::as_const(rows)) {
            const MediaItem item = m_source->itemAt(sourceRow);
            // 分支区关闭后剧集行不再有 QTreeView 的缩进；用透明图标保留一级
            // 缩进，同时不会画出任何占位色块。
            QStandardItem *child = new QStandardItem(episodeTitle(sourceRow));
            child->setIcon(episodeIndentIcon());
            child->setEditable(false);
            makeDraggable(child);
            child->setData(sourceRow, SourceRowRole);
            child->setData(false, IsGroupRole);
            child->setData(key, GroupKeyRole);
            child->setData(rows.size(), GroupSizeRole);
            child->setToolTip(
                m_source->data(m_source->index(sourceRow, 0), Qt::ToolTipRole).toString());
            groupItem->appendRow(child);
            m_sourceDisplay.insert(
                sourceRow, m_source->data(m_source->index(sourceRow, 0), Qt::DisplayRole).toString()
                               + key + item.collectionTitle
                               + QString::number(item.collectionSize));
        }
    }
    emit structureRebuilt();
}

void PlaylistTreeModel::onSourceDataChanged(const QModelIndex &topLeft,
                                            const QModelIndex &bottomRight)
{
    if (m_source == nullptr || !topLeft.isValid())
        return;
    const int last = qMin(bottomRight.row(), m_source->size() - 1);
    for (int row = topLeft.row(); row <= last; ++row) {
        const MediaItem item = m_source->itemAt(row);
        const QString fingerprint =
            m_source->data(m_source->index(row, 0), Qt::DisplayRole).toString()
            + groupKeyForItem(item) + item.collectionTitle
            + QString::number(item.collectionSize);
        if (m_sourceDisplay.value(row) != fingerprint) {
            rebuild();
            return;
        }
    }
}

QString PlaylistTreeModel::groupTitle(const QVector<int> &rows) const
{
    if (rows.isEmpty())
        return QString();
    const MediaItem first = m_source->itemAt(rows.first());
    QString base = stripCollectionCount(first.collectionTitle);
    if (base.isEmpty()) {
        base = stripEpisodeSuffix(first.title);
        if (base.isEmpty())
            base = first.title;
    }
    // 播放列表面板只有约 270px 宽，分组行再带 “[网络]” 前缀会把
    // “共 N 集”挤掉；组头优先保证剧名和集数可读，来源放在 tooltip 里。
    QString title = base;
    if (first.previewOnly)
        title = tr("[临时] ") + title;
    return title + tr("（共%1集）").arg(rows.size());
}

QString PlaylistTreeModel::episodeTitle(int row) const
{
    const MediaItem item = m_source->itemAt(row);
    QString name = item.title;
    const QString base = item.collectionTitle.trimmed();
    if (!base.isEmpty() && name.startsWith(base)) {
        name = name.mid(base.size()).trimmed();
        while (!name.isEmpty()
               && QStringLiteral("·-:： ").contains(name.front())) {
            name.remove(0, 1);
            name = name.trimmed();
        }
    }
    if (name.isEmpty())
        name = item.displayName();
    if (item.previewOnly)
        name = tr("[临时] ") + name;
    return name;
}

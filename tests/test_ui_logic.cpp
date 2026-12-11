/// @file test_ui_logic.cpp
/// @brief 界面层纯逻辑测试：列表度量、播放列表/设置控制器、主题、歌词与
///        本地文件过滤器（含播放器专用格式拦截）。
#include "audio/SpectrumMath.h"
#include "core/PlaybackController.h"
#include "core/PlaylistModel.h"
#include "core/PlaylistStore.h"
#include "core/PlaylistTreeModel.h"
#include "cache/MediaCache.h"
#include "cache/LyricsCache.h"
#include "download/DownloadJob.h"
#include "download/DownloadManager.h"
#include "media/MediaItem.h"
#include "net/HttpClient.h"
#include "net/SearchCoordinator.h"
#include "net/SourceRegistry.h"
#include "settings/AppSettings.h"
#include "storage/StoragePaths.h"
#include "util/ScreenWakeGuard.h"
#include "ui/LyricsController.h"
#include "ui/DownloadManagerDialog.h"
#include "ui/ListMetrics.h"
#include "ui/MarqueeDelegate.h"
#include "ui/MusicVisualWidget.h"
#include "ui/PanelOverlayController.h"
#include "ui/PlaylistController.h"
#include "ui/SearchPanelController.h"
#include "ui/SeekSlider.h"
#include "ui/SettingsController.h"
#include "ui/SettingsDialog.h"
#include "ui/StatusPresenter.h"
#include "ui/UpdateSettingsWidget.h"
#include "ui/SourceManagerDialog.h"
#include "ui/SourceParserSettingsDialog.h"
#include "ui/SourceProbeDialog.h"
#include "ui/ThemeManager.h"
#include "ui/UiIcons.h"
#include "ui/VideoTreeView.h"
#include "ui/VideoStage.h"
#include "ui/VideoSurface.h"
#include "update/UpdateSession.h"

#include <QApplication>
#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDirIterator>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QElapsedTimer>
#include <QItemSelection>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QImage>
#include <QSet>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QListView>
#include <QLabel>
#include <QListWidget>
#include <QPalette>
#include <QScreen>
#include <QMainWindow>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPixmap>
#include <QPushButton>
#include <QRegularExpression>
#include <QPainter>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QSettings>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QTemporaryDir>
#include <QTableWidget>
#include <QTabWidget>
#include <QSignalSpy>

#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QTreeView>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWidget>

namespace {

/// 歌词接口延迟 500ms 返回一行旧歌词；用来验证切走后旧请求被取消。
class DelayedLyricsServer : public QTcpServer
{
public:
    explicit DelayedLyricsServer(QObject *parent = nullptr)
        : QTcpServer(parent)
    {
        body = QByteArrayLiteral("{\"lrc\":{\"lyric\":\"[00:01]旧歌词\"}}");
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *socket = nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                    if (socket->property("responded").toBool())
                        return;
                    QByteArray pending = socket->property("pending").toByteArray()
                                         + socket->readAll();
                    if (!pending.contains("\r\n\r\n")) {
                        socket->setProperty("pending", pending);
                        return;
                    }
                    socket->setProperty("responded", true);
                    ++requestCount;

                    const QByteArray head =
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                        "Content-Length: " + QByteArray::number(body.size())
                        + "\r\nConnection: close\r\n\r\n";
                    QPointer<QTcpSocket> guard(socket);
                    QTimer::singleShot(500, this, [this, guard, head] {
                        if (guard.isNull())
                            return;
                        guard->write(head);
                        guard->write(body);
                        guard->disconnectFromHost();
                    });
                });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
    }

    QByteArray body;
    int requestCount = 0;
};

/// 两张同尺寸帧里“肉眼可辨差异”的像素占比；单通道差不超过 12 视为噪声。
qreal changedPixelRatio(const QImage &a, const QImage &b)
{
    if (a.isNull() || b.isNull() || a.size() != b.size())
        return 1.0;
    int sampled = 0;
    int changed = 0;
    for (int y = 0; y < a.height(); y += 2) {
        const QRgb *rowA = reinterpret_cast<const QRgb *>(a.constScanLine(y));
        const QRgb *rowB = reinterpret_cast<const QRgb *>(b.constScanLine(y));
        for (int x = 0; x < a.width(); x += 2) {
            const int dr = qAbs(qRed(rowA[x]) - qRed(rowB[x]));
            const int dg = qAbs(qGreen(rowA[x]) - qGreen(rowB[x]));
            const int db = qAbs(qBlue(rowA[x]) - qBlue(rowB[x]));
            ++sampled;
            if (qMax(dr, qMax(dg, db)) > 12)
                ++changed;
        }
    }
    return sampled == 0 ? 0.0 : qreal(changed) / qreal(sampled);
}

/// 整帧平均亮度（0~255）；用来看浅色主题是否真的比深色底亮。
qreal meanLuma(const QImage &image)
{
    if (image.isNull())
        return 0.0;
    qreal sum = 0.0;
    int sampled = 0;
    for (int y = 0; y < image.height(); y += 2) {
        const QRgb *row = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = 0; x < image.width(); x += 2) {
            sum += qGray(row[x]);
            ++sampled;
        }
    }
    return sampled == 0 ? 0.0 : sum / qreal(sampled);
}

/// 抽样不同颜色数量；空白帧只有一两种颜色，能据此判断“是不是真画了东西”。
int distinctColors(const QImage &image)
{
    if (image.isNull())
        return 0;
    QSet<QRgb> colors;
    for (int y = 0; y < image.height(); y += 4) {
        const QRgb *row = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = 0; x < image.width(); x += 4)
            colors.insert(row[x] & 0x00FFFFFF);
    }
    return colors.size();
}

/// 指定区域内最暗像素的亮度（0~255）；用来量“字是不是真的比底色深”。
/// @param area 采样区域，越界部分自动裁掉。
/// @return 区域内全空时返回 0。
qreal darkestLuma(const QImage &image, const QRect &area)
{
    if (image.isNull())
        return 0.0;
    const QRect clipped = area.intersected(image.rect());
    if (!clipped.isValid())
        return 0.0;
    int darkest = 255;
    for (int y = clipped.top(); y <= clipped.bottom(); ++y) {
        const QRgb *row = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = clipped.left(); x <= clipped.right(); ++x)
            darkest = qMin(darkest, qGray(row[x]));
    }
    return qreal(darkest);
}

/// 亮像素的平均饱和度（0~1）；用来看“字背后的底是不是被彩色光晕洗过”。
/// @param lumaFloor 只统计亮度不低于该值的像素（跳过文字笔画本身）。
qreal meanSaturationOfLightPixels(const QImage &image, const QRect &area,
                                  int lumaFloor = 180)
{
    if (image.isNull())
        return 0.0;
    const QRect clipped = area.intersected(image.rect());
    if (!clipped.isValid())
        return 0.0;
    qreal sum = 0.0;
    int sampled = 0;
    for (int y = clipped.top(); y <= clipped.bottom(); ++y) {
        const QRgb *row = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = clipped.left(); x <= clipped.right(); ++x) {
            if (qGray(row[x]) < lumaFloor)
                continue;
            const QColor color = QColor::fromRgb(row[x]);
            sum += color.saturation() / 255.0;
            ++sampled;
        }
    }
    return sampled == 0 ? 0.0 : sum / qreal(sampled);
}

/// 与 MusicVisualWidget::drawDisc() 保持同一套几何：圆心 (0.26w, 0.42h)、
/// 半径 0.235×短边；只取圆盘内侧 80% 区域，避开外圈光晕。
QRect discInnerRect(const QImage &frame)
{
    if (frame.isNull())
        return QRect();
    const qreal w = frame.width();
    const qreal h = frame.height();
    const qreal radius = qMin(w, h) * 0.235 * 0.8;
    const QPointF center(w * 0.260, h * 0.420);
    return QRect(qRound(center.x() - radius), qRound(center.y() - radius),
                 qRound(radius * 2), qRound(radius * 2));
}

/// 画一张两色拼接的封面，旋转时像素才会真正变化（纯色转起来看不出来）。
QPixmap makeCoverPixmap(const QString &path)
{
    QImage image(240, 240, QImage::Format_RGB32);
    image.fill(QColor(QStringLiteral("#1b2a6b")));
    QPainter painter(&image);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(QStringLiteral("#ff8ab5")));
    painter.drawRect(QRect(0, 0, 120, 240));
    painter.setBrush(QColor(QStringLiteral("#6fe6ff")));
    painter.drawRect(QRect(120, 0, 120, 120));
    painter.end();
    if (!image.save(path))
        return QPixmap();
    return QPixmap(path);
}

} // namespace

class UiLogicTest : public QObject
{
    Q_OBJECT

private slots:
    void lyricsClearCancelsPendingRequest();
    void remoteItemRejectsLocalLyricFile();
    void progressSliderClickJumpsToAbsolutePosition();
    void listPageSizeFollowsViewport();
    void sidebarDockReopensOnRightWithoutStaleHeight();
    void freshInstallShowsSidebarAndControlsByDefault();
    void searchResultsKeepPageAcrossIncrementalUpdate();
    void screenWakePolicyFollowsVideoPlaybackAndWindowState();
    void statusPresenterPrioritizesProgressAndError();
    void themeFontScaleChangesFixedPixelSizes();
    void dreamThemesAreRegistered();
    void listSelectionTextColorMatchesThemeSurface();
    void themeSemanticColorsFollowSurface();
    void uiSourcesAvoidCacheImplementationHeaders();
    /// 长标题在列表里放不下时，当前行必须真的横向滚动。
    void marqueeScrollsOverlongCurrentRow();
    void marqueeScrollsWhenTextOnlyJustOverflows();
    /// 只悬停、不选中也不播放时，悬停行必须自己滚起来。
    void marqueeScrollsHoveredRowWithoutSelection();
    /// 用户点选别的行后，正在播放的长标题必须继续滚。
    void marqueeKeepsPlayingRowScrollingAfterUserSelectsAnotherRow();
    void externalThemeFilesAreIgnored();
    void customIconFileOverridesBuiltin();
    void comboPopupUsesDarkPaletteInsteadOfSystemWhite();
    void playlistSaveFailureKeepsDirtyAndRetries();
    void playlistRefreshReloadsExternalChanges();
    void videoTreeViewDrawsChevronWithoutCrash();
    void settingsDialogMovesLayoutShortcutsAndConcurrency();
    void downloadDialogSplitsUnfinishedAndCompleted();
    void previewItemNeverPersistsUnlessPromoted();
    void previewPlaylistReplacesPreviousTemporaryRows();
    void addSearchItemsAddsWholeCollectionInOneBatch();
    void playlistSplitsCollectionsWhenSearchKeyIsReused();
    void playlistReordersRowsAndBatchRemovesSelection();
    /// 音乐列表拖拽必须是真实 DnD 事件链就能改序，不能只测视图属性与模型重排。
    void musicPlaylistDragDropMovesRows();
    /// 一次删几十条：界面线程里不能再按条目做上千次磁盘探测。
    void playlistBatchRemoveManyItemsStaysResponsive();
    void playlistBatchDownloadExpandsVideoSeries();
    void downloadedItemSwitchesPlaylistToLocalSource();
    void proprietaryVideoFilesAreRejectedWithHint();
    void localFolderImportGroupsEpisodesInNaturalOrder();
    void settingsVolumePersistsPlaybackValue();
    void settingsPlaybackRatePersistsPerType();
    void settingsRemoveCacheCheckboxReflectsSetting();
    void settingsDialogUsesPagedTabs();
    void settingsUpdatePageSharesSession();
    void parserSettingsDialogKeepsParserConfiguration();
    void sourceManagerOnlyKeepsCoreControls();
    void sourceProbeDialogCallsExternalParser();
    void sourceProbeDialogRejectsNonZeroExitAndKeepsSuccesses();
    /// 动感视图是唯一没有渲染回归的一层：它必须真的按频谱与主题画出不同的像素。
    void musicVisualWidgetPaintsFrameThatFollowsSpectrum();
    void musicVisualWidgetLightThemeStaysReadable();
    /// 封面、歌词高亮与唱片旋转这三条也没有回归。
    void musicVisualWidgetDrawsCoverOnDisc();
    void musicVisualWidgetDiscRotationFreezesWhenPaused();
    void musicVisualWidgetLyricHighlightChangesFrame();
    void musicVisualWidgetTitleScrollsOnlyWhenTooLong();
    void musicVisualTitleFontFollowsUiFontPx();
    void musicVisualSpectrumBandsRespondToLevel();
    void musicVisualGlowBreathesWithoutBeat();
    /// 右上用浮尘替代副光球：该区域没有亮团，但有细微运动。
    void musicVisualDustReplacesSubGlow();
    /// 视频层（VideoStage + VideoSurface）圆角裁剪与描边。
    void videoStageClipsSurfaceToRoundedCorners();
};

void UiLogicTest::lyricsClearCancelsPendingRequest()
{
    DelayedLyricsServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));

    HttpClient http;
    LyricsController controller(&http);
    QSignalSpy loaded(&controller, &LyricsController::linesLoaded);

    MediaItem song;
    song.type = MediaType::Music;
    song.title = QStringLiteral("测试歌曲");
    song.url = QUrl(QStringLiteral("https://example.com/song.mp3"));
    song.lyricUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/lyric")
                             .arg(server.serverPort()));

    controller.setCurrentItem(song);
    QTRY_VERIFY_WITH_TIMEOUT(server.requestCount > 0, 2000);

    // 模拟切到无歌词条目/视频：旧请求必须立刻取消，500ms 后不能再回填歌词。
    controller.clear();
    QTest::qWait(900);
    QCOMPARE(loaded.count(), 0);
}

void UiLogicTest::remoteItemRejectsLocalLyricFile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("secret.lrc"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(QByteArrayLiteral("[00:01]不应被远程条目读取"));
    file.close();

    HttpClient http;
    LyricsController controller(&http);
    QSignalSpy loaded(&controller, &LyricsController::linesLoaded);

    MediaItem remote;
    remote.type = MediaType::Music;
    remote.title = QStringLiteral("远程歌曲");
    remote.url = QUrl(QStringLiteral("https://example.com/song.mp3"));
    remote.lyricUrl = QUrl::fromLocalFile(path);
    remote.online = true;

    controller.setCurrentItem(remote);
    QTest::qWait(300);
    QCOMPARE(loaded.count(), 0);

    // 同一路径对本地条目仍然可用，避免把正常的本地歌词一起禁掉。
    MediaItem local = remote;
    local.online = false;
    controller.setCurrentItem(local);
    QTRY_COMPARE_WITH_TIMEOUT(loaded.count(), 1, 3000);
}

void UiLogicTest::progressSliderClickJumpsToAbsolutePosition()
{
    SeekSlider slider;
    slider.setOrientation(Qt::Horizontal);
    slider.setRange(0, 600000);
    slider.resize(420, 32);
    slider.show();
    QTest::qWait(50);

    QSignalSpy released(&slider, &QSlider::sliderReleased);
    // 点击进度条正中间：默认 QSlider 只会前进 pageStep=10ms，旧实现等于没反应。
    QTest::mouseClick(&slider, Qt::LeftButton, Qt::NoModifier, QPoint(210, 16));

    QVERIFY(released.count() >= 1);
    QVERIFY2(qAbs(slider.value() - 300000) <= 30000,
             qPrintable(QStringLiteral("value=%1").arg(slider.value())));
}

void UiLogicTest::listPageSizeFollowsViewport()
{
    // 300px 视口、30px 行高 => 10 行；窗口变矮后页大小必须跟着变，而不是固定 20。
    QCOMPARE(ListMetrics::pageSizeForViewport(300, 30), 10);
    QCOMPARE(ListMetrics::pageSizeForViewport(150, 30), 5);
    QCOMPARE(ListMetrics::pageSizeForViewport(330, 30, 2), 10);
    QCOMPARE(ListMetrics::pageSizeForViewport(0, 30), 1);
    QCOMPARE(ListMetrics::pageSizeForViewport(300, 0), 1);
}

void UiLogicTest::sidebarDockReopensOnRightWithoutStaleHeight()
{
    QMainWindow window;
    QWidget *central = new QWidget(&window);
    window.setCentralWidget(central);
    auto *root = new QVBoxLayout(central);
    auto *splitter = new QSplitter(Qt::Horizontal, central);
    splitter->setChildrenCollapsible(false);
    auto *center = new QWidget(splitter);
    auto *centerLayout = new QVBoxLayout(center);
    auto *stage = new QWidget(center);
    auto *transport = new QWidget(center);
    centerLayout->addWidget(stage, 1);
    centerLayout->addWidget(transport);
    auto *sidebar = new QWidget(splitter);
    sidebar->setMinimumWidth(220);
    splitter->addWidget(center);
    splitter->addWidget(sidebar);
    root->addWidget(splitter);

    PanelOverlayUi ui;
    ui.centralWidget = central;
    ui.sidebar = sidebar;
    ui.stage = stage;
    ui.transport = transport;
    ui.rootLayout = root;
    ui.sidebarSplitter = splitter;
    ui.centerLayout = centerLayout;
    PanelOverlayController controller(ui);

    window.resize(1000, 700);
    window.show();
    QTest::qWait(50);
    controller.applyVisibility(false, false);
    QTest::qWait(50);
    QVERIFY(sidebar->parentWidget() == splitter);
    QCOMPARE(splitter->indexOf(sidebar), 1);
    QVERIFY(sidebar->x() > center->x());

    // 切到贴边浮层，再取消自动隐藏：必须回右侧栏，且高度跟 splitter 一致，
    // 不能保留顶层窗口时的旧几何，导致下方露出主窗黑底。
    controller.applyVisibility(true, false);
    QTest::qWait(20);
    QVERIFY(sidebar->isWindow());
    const QRect overlayGlobal(sidebar->mapToGlobal(QPoint(0, 0)), sidebar->size());
    const QPoint centralGlobal = central->mapToGlobal(QPoint(0, 0));
    QVERIFY(qAbs(overlayGlobal.right()
                 - (centralGlobal.x() + central->width() - 16 - 1)) <= 2);

    controller.applyVisibility(false, false);
    QTest::qWait(50);
    QVERIFY(!sidebar->isWindow());
    QVERIFY(sidebar->parentWidget() == splitter);
    QCOMPARE(splitter->indexOf(sidebar), 1);
    QVERIFY(sidebar->x() > center->x());
    QVERIFY(qAbs(sidebar->height() - splitter->height()) <= 2);
}

void UiLogicTest::freshInstallShowsSidebarAndControlsByDefault()
{
    // 新电脑没有 history 配置时必须进入常显模式；否则启动只剩舞台，
    // 用户找不到播放列表，底部控制条也要靠鼠标贴边才出现。
    QCoreApplication::setOrganizationName(QStringLiteral("MusicVideoPlayerTest"));
    QCoreApplication::setApplicationName(QStringLiteral("MusicVideoPlayerTestUi"));

    QSettings store;
    const QVariant savedSidebar = store.value(QStringLiteral("ui/sidebarAutoHide"));
    const QVariant savedControls = store.value(QStringLiteral("ui/controlsAutoHide"));
    store.remove(QStringLiteral("ui/sidebarAutoHide"));
    store.remove(QStringLiteral("ui/controlsAutoHide"));
    store.sync();

    QVERIFY(!AppSettings::sidebarAutoHide());
    QVERIFY(!AppSettings::controlsAutoHide());

    // 恢复测试环境原值，避免影响其他用例或用户本机的测试配置。
    if (savedSidebar.isValid())
        store.setValue(QStringLiteral("ui/sidebarAutoHide"), savedSidebar);
    if (savedControls.isValid())
        store.setValue(QStringLiteral("ui/controlsAutoHide"), savedControls);
    store.sync();
}

void UiLogicTest::searchResultsKeepPageAcrossIncrementalUpdate()
{
    QWidget host;
    auto *root = new QVBoxLayout(&host);
    QListView list(&host);
    QLineEdit edit(&host);
    QPushButton searchButton(&host);
    QWidget pager(&host);
    QPushButton prevButton(&host);
    QPushButton nextButton(&host);
    QLabel title(&host);
    QLineEdit pageEdit(&host);
    QLabel pageInfo(&host);
    QListWidget suggestList(&host);
    QWidget filterHost(&host);
    new QVBoxLayout(&filterHost);
    QWidget sidebar(&host);
    root->addWidget(&list);
    root->addWidget(&edit);
    root->addWidget(&searchButton);
    root->addWidget(&pager);
    root->addWidget(&title);
    root->addWidget(&pageInfo);
    root->addWidget(&suggestList);
    list.setFixedSize(500, 100);

    SearchPanelUi ui;
    ui.list = &list;
    ui.edit = &edit;
    ui.searchButton = &searchButton;
    ui.pager = &pager;
    ui.prevButton = &prevButton;
    ui.nextButton = &nextButton;
    ui.titleLabel = &title;
    ui.pageEdit = &pageEdit;
    ui.pageInfoLabel = &pageInfo;
    ui.suggestList = &suggestList;
    ui.filterHost = &filterHost;
    ui.sidebar = &sidebar;

    SearchCoordinator coordinator(nullptr, nullptr);
    SearchPanelController controller(&coordinator, nullptr, nullptr, ui, &host);
    QSignalSpy statusSpy(&controller, &SearchPanelController::statusMessage);
    host.resize(600, 500);
    host.show();

    // 输入联想做 150ms 防抖：敲字当下不弹旧候选，停顿后才展开；
    // 清空输入要立即收起，不能等计时器再处理。
    QVERIFY(!suggestList.isVisible());
    edit.setText(QStringLiteral("周"));
    QVERIFY(!suggestList.isVisible());
    QTRY_VERIFY_WITH_TIMEOUT(suggestList.isVisible(), 600);
    QVERIFY(suggestList.count() > 0);
    edit.clear();
    QVERIFY(!suggestList.isVisible());

    QVector<MediaItem> items;
    for (int i = 0; i < 12; ++i) {
        MediaItem item;
        item.type = MediaType::Music;
        item.online = true;
        item.sourceId = QStringLiteral("local_test");
        item.title = QStringLiteral("歌曲%1").arg(i, 2, 10, QLatin1Char('0'));
        item.url = QUrl(QStringLiteral("https://example.com/%1.mp3").arg(i));
        items.append(item);
    }

    emit coordinator.searchStarted();
    emit coordinator.searchPartial(items, 0, 1, 2);
    QTRY_VERIFY_WITH_TIMEOUT(pageEdit.text() != QStringLiteral("0 / 0"), 1000);
    QTRY_VERIFY_WITH_TIMEOUT(nextButton.isEnabled(), 1000);

    // 搜索还没结束时先翻到第 2 页；后续源和最终结果不能把页码拉回第 1 页。
    nextButton.click();
    QTRY_VERIFY_WITH_TIMEOUT(pageEdit.text().startsWith(QStringLiteral("2 /")), 1000);
    const QString pageNumber = pageEdit.text().section(QLatin1Char('/'), 0, 0).trimmed();

    QVector<MediaItem> more = items;
    for (int i = 12; i < 16; ++i) {
        MediaItem item = items.first();
        item.title = QStringLiteral("歌曲%1").arg(i, 2, 10, QLatin1Char('0'));
        item.url = QUrl(QStringLiteral("https://example.com/%1.mp3").arg(i));
        more.append(item);
    }
    emit coordinator.searchPartial(more, 0, 2, 2);
    QTest::qWait(50);
    QCOMPARE(pageEdit.text().section(QLatin1Char('/'), 0, 0).trimmed(), pageNumber);

    emit coordinator.searchSucceeded(more, 0, QStringList());
    QTest::qWait(50);
    QCOMPARE(pageEdit.text().section(QLatin1Char('/'), 0, 0).trimmed(), pageNumber);

    // 内容版本筛选：试听/电台能和完整歌曲分开查看，不会混在正片结果里。
    QComboBox *contentFilter =
        host.findChild<QComboBox *>(QStringLiteral("combo_searchContent"));
    QVERIFY(contentFilter != nullptr);
    QCOMPARE(contentFilter->count(), 5);

    // 五个筛选项必须同处一行：类型、品质、来源、内容、结果从左到右排列，
    // 不能因为来源项文字较长就换行，否则又会多占一行高度，挤压结果列表。
    QWidget *filterBar = filterHost.findChild<QWidget *>(QStringLiteral("searchFilterBar"));
    QVERIFY(filterBar != nullptr);
    QComboBox *typeFilter = filterBar->findChild<QComboBox *>(QStringLiteral("combo_searchType"));
    QComboBox *qualityFilter =
        filterBar->findChild<QComboBox *>(QStringLiteral("combo_searchQuality"));
    QComboBox *sourceFilter =
        filterBar->findChild<QComboBox *>(QStringLiteral("combo_searchSource"));
    QComboBox *collectionFilter =
        filterBar->findChild<QComboBox *>(QStringLiteral("combo_searchCollection"));
    QVERIFY(typeFilter != nullptr);
    QVERIFY(qualityFilter != nullptr);
    QVERIFY(sourceFilter != nullptr);
    QVERIFY(collectionFilter != nullptr);
    filterHost.setFixedSize(600, 48);
    filterHost.show();
    QCoreApplication::processEvents();
    const int rowY = typeFilter->y();
    QCOMPARE(qualityFilter->y(), rowY);
    QCOMPARE(sourceFilter->y(), rowY);
    QCOMPARE(contentFilter->y(), rowY);
    QCOMPARE(collectionFilter->y(), rowY);
    QVERIFY(typeFilter->x() < qualityFilter->x());
    QVERIFY(qualityFilter->x() < sourceFilter->x());
    QVERIFY(sourceFilter->x() < contentFilter->x());
    QVERIFY(contentFilter->x() < collectionFilter->x());
    QVERIFY(collectionFilter->geometry().right() <= filterBar->width());

    MediaItem preview = items.first();
    preview.title = QStringLiteral("试听歌曲");
    preview.streamScope = QStringLiteral("preview");
    preview.url = QUrl(QStringLiteral("https://example.com/preview.mp3"));

    MediaItem radio = items.first();
    radio.title = QStringLiteral("电台节目");
    radio.streamScope = QStringLiteral("radio");
    radio.url = QUrl(QStringLiteral("https://example.com/radio.mp3"));

    MediaItem playlist = items.first();
    playlist.title = QStringLiteral("测试歌单");
    playlist.streamScope = QStringLiteral("playlist");
    playlist.playlistId = QStringLiteral("123456");
    playlist.playlistTrackCount = 8;
    playlist.url = QUrl(QStringLiteral("https://music.163.com/playlist?id=123456"));
    playlist.webUrl = playlist.url;

    QVector<MediaItem> mixed = more;
    // 两集同属一个合集，用来验证“合集/单条”筛选和折叠后的行数。
    mixed[0].collectionKey = QStringLiteral("pack");
    mixed[0].collectionTitle = QStringLiteral("测试合集");
    mixed[1].collectionKey = QStringLiteral("pack");
    mixed.append(preview);
    mixed.append(radio);
    mixed.append(playlist);
    emit coordinator.searchSucceeded(mixed, 0, QStringList());

    contentFilter->setCurrentIndex(contentFilter->findData(QStringLiteral("preview")));
    QTRY_COMPARE_WITH_TIMEOUT(list.model()->rowCount(), 1, 1000);
    QVERIFY(title.text().contains(QStringLiteral("显示 1")));

    contentFilter->setCurrentIndex(contentFilter->findData(QStringLiteral("radio")));
    QTRY_COMPARE_WITH_TIMEOUT(list.model()->rowCount(), 1, 1000);
    QVERIFY(title.text().contains(QStringLiteral("显示 1")));

    // 歌单条目只出现在“歌单”筛选下，不能混进完整歌曲结果。
    contentFilter->setCurrentIndex(contentFilter->findData(QStringLiteral("playlist")));
    QTRY_COMPARE_WITH_TIMEOUT(list.model()->rowCount(), 1, 1000);
    QVERIFY(title.text().contains(QStringLiteral("显示 1")));

    contentFilter->setCurrentIndex(contentFilter->findData(QStringLiteral("complete")));
    QTRY_VERIFY_WITH_TIMEOUT(list.model()->rowCount() > 1, 1000);

    // 合集筛选只留折叠后的合集行；单条筛选则把合集两集全部排除。
    contentFilter->setCurrentIndex(0);
    QVERIFY(collectionFilter != nullptr);
    QCOMPARE(collectionFilter->count(), 3);

    collectionFilter->setCurrentIndex(collectionFilter->findData(QStringLiteral("collection")));
    QTRY_COMPARE_WITH_TIMEOUT(list.model()->rowCount(), 1, 1000);
    QVERIFY(title.text().contains(QStringLiteral("1 项")));

    collectionFilter->setCurrentIndex(collectionFilter->findData(QStringLiteral("single")));
    QTRY_VERIFY_WITH_TIMEOUT(list.model()->rowCount() > 1, 1000);
    QVERIFY(title.text().contains(QStringLiteral("显示 17")));

    // 空结果反馈要区分“被筛选挡掉”和“源没命中”，并给出可执行的下一步。
    emit coordinator.searchSucceeded(QVector<MediaItem>(), 2, QStringList());
    QVERIFY(statusSpy.count() > 0);
    QVERIFY(statusSpy.last().at(0).toString().contains(QStringLiteral("清除结果筛选")));

    emit coordinator.searchSucceeded(QVector<MediaItem>(), 0, QStringList());
    QVERIFY(statusSpy.last().at(0).toString().contains(QStringLiteral("缩短关键词")));
}

void UiLogicTest::screenWakePolicyFollowsVideoPlaybackAndWindowState()
{
    MediaItem video;
    video.type = MediaType::Video;
    video.title = QStringLiteral("测试影片");
    video.url = QUrl(QStringLiteral("https://example.com/movie.m3u8"));

    MediaItem music = video;
    music.type = MediaType::Music;
    music.url = QUrl(QStringLiteral("https://example.com/song.mp3"));

    // 只有“开关开启 + 窗口可见 + 正在播放 + 影视条目”同时满足才申请。
    QVERIFY(ScreenWakeGuard::shouldHold(video, QMediaPlayer::PlayingState, true, true));
    QVERIFY(!ScreenWakeGuard::shouldHold(video, QMediaPlayer::PausedState, true, true));
    QVERIFY(!ScreenWakeGuard::shouldHold(video, QMediaPlayer::StoppedState, true, true));
    QVERIFY(!ScreenWakeGuard::shouldHold(video, QMediaPlayer::PlayingState, false, true));
    QVERIFY(!ScreenWakeGuard::shouldHold(video, QMediaPlayer::PlayingState, true, false));
    QVERIFY(!ScreenWakeGuard::shouldHold(music, QMediaPlayer::PlayingState, true, true));

    MediaItem invalid = video;
    invalid.url = QUrl();
    QVERIFY(!ScreenWakeGuard::shouldHold(invalid, QMediaPlayer::PlayingState, true, true));

#ifdef Q_OS_WIN
    // 真正走一次 Windows API：申请成功后必须能幂等释放，避免测试只覆盖纯逻辑。
    ScreenWakeGuard guard;
    QVERIFY(guard.setActive(true));
    QVERIFY(guard.isActive());
    QVERIFY(guard.setActive(true));
    QVERIFY(guard.isActive());
    guard.setActive(false);
    QVERIFY(!guard.isActive());
#endif
}

void UiLogicTest::statusPresenterPrioritizesProgressAndError()
{
    QLabel label(QStringLiteral("就绪"));
    StatusPresenter presenter(&label);

    presenter.setBase(QStringLiteral("正在播放：测试"));
    QCOMPARE(label.text(), QStringLiteral("正在播放：测试"));
    QCOMPARE(presenter.visibleLevel(), StatusPresenter::Level::Base);

    // 一次性通知低于进行中进度，缓存期间不能把进度顶掉。
    presenter.showNotice(QStringLiteral("已恢复列表"), 60000);
    QCOMPARE(label.text(), QStringLiteral("已恢复列表"));
    presenter.showProgress(QStringLiteral("影视缓存 40%"));
    QCOMPARE(label.text(), QStringLiteral("影视缓存 40%"));
    QCOMPARE(presenter.visibleLevel(), StatusPresenter::Level::Progress);
    presenter.showNotice(QStringLiteral("已加入列表"), 60000);
    QCOMPARE(label.text(), QStringLiteral("影视缓存 40%"));

    // 错误优先级最高；缓存完成通知暂存，清掉错误后才显示。
    presenter.showError(QStringLiteral("播放列表保存失败"));
    QCOMPARE(label.text(), QStringLiteral("播放列表保存失败"));
    QCOMPARE(presenter.visibleLevel(), StatusPresenter::Level::Error);
    presenter.finishProgress(QStringLiteral("影视缓存完成"), 60000);
    QCOMPARE(label.text(), QStringLiteral("播放列表保存失败"));
    presenter.clearError();
    QCOMPARE(label.text(), QStringLiteral("影视缓存完成"));
    QCOMPARE(presenter.visibleLevel(), StatusPresenter::Level::Notice);

    // 通知清空后回落到最新底层状态，而不是旧的“正在播放”。
    presenter.setBase(QStringLiteral("已暂停：测试"));
    presenter.showNotice(QString(), 0);
    QCOMPARE(label.text(), QStringLiteral("已暂停：测试"));
    QCOMPARE(presenter.visibleLevel(), StatusPresenter::Level::Base);
}

void UiLogicTest::themeFontScaleChangesFixedPixelSizes()
{
    const QString qss = QStringLiteral(
        "QWidget { font-size: 13px; } QLabel { font-size: 15px; }");

    QCOMPARE(ThemeManager::scaledStyleSheet(qss, 13), qss);
    QCOMPARE(ThemeManager::scaledStyleSheet(qss, 16),
             QStringLiteral("QWidget { font-size: 16px; } QLabel { font-size: 18px; }"));
    QCOMPARE(ThemeManager::scaledStyleSheet(qss, 10),
             QStringLiteral("QWidget { font-size: 10px; } QLabel { font-size: 12px; }"));
}

void UiLogicTest::externalThemeFilesAreIgnored()
{
    // 主题完全内置：即使程序目录放了合法的主题 JSON+QSS，也不能进主题表和设置页
    // 下拉框。这条用例锁住“不再读取外部文件”的契约，防止哪天又把 loadUserThemes
    // 加回来，让旧包里遗留的 light/sakura 文件在运行时复活。
    const QString themeDir = QDir(QCoreApplication::applicationDirPath())
                                 .filePath(QStringLiteral("resources/themes"));
    QVERIFY(QDir().mkpath(themeDir));

    const QString id = QStringLiteral("test-user-theme");
    const QString qssPath = QDir(themeDir).filePath(id + QStringLiteral(".qss"));
    const QString jsonPath = QDir(themeDir).filePath(id + QStringLiteral(".json"));

    QFile qss(qssPath);
    QVERIFY(qss.open(QIODevice::WriteOnly | QIODevice::Text));
    qss.write("QWidget { font-size: 13px; }\n");
    qss.close();

    QFile json(jsonPath);
    QVERIFY(json.open(QIODevice::WriteOnly | QIODevice::Text));
    json.write("{\n"
               "  \"id\": \"test-user-theme\",\n"
               "  \"name\": \"测试主题\",\n"
               "  \"qss\": \"test-user-theme.qss\",\n"
               "  \"fadeColor\": \"#0B1B2B\",\n"
               "  \"accentColor\": \"#38D6FF\",\n"
               "  \"stageBorder\": \"#3C38D6FF\"\n"
               "}\n");
    json.close();

    ThemeManager &manager = ThemeManager::instance();
    bool found = false;
    for (const ThemeInfo &theme : manager.themes()) {
        if (theme.id == id)
            found = true;
        // 内置主题的 QSS 只能来自 qrc；出现磁盘路径就说明又开始读外部文件了。
        QVERIFY2(theme.qssPath.startsWith(QStringLiteral(":/themes/")),
                 qPrintable(QStringLiteral("主题 %1 引用了外部样式：%2")
                                .arg(theme.id, theme.qssPath)));
    }
    QVERIFY2(!found, "外部主题 JSON 不应被加载");

    // 未注册的 id 不能应用出“半成品主题”，find() 必须回落到 dark。
    QVERIFY(manager.apply(id));
    QCOMPARE(manager.current().id, QStringLiteral("dark"));

    {
        SettingsDialog dialog;
        QComboBox *combo = dialog.findChild<QComboBox *>(QStringLiteral("combo_theme"));
        QVERIFY(combo != nullptr);
        QCOMPARE(combo->count(), ThemeManager::instance().themes().size());
        QVERIFY(combo->findText(QStringLiteral("测试主题")) < 0);
    }

    QFile::remove(qssPath);
    QFile::remove(jsonPath);
    // 用例自己在程序目录建了 themes/，跑完把空目录也清掉，别在 build 目录留垃圾。
    QDir().rmdir(themeDir);
    if (qApp != nullptr)
        qApp->setStyleSheet(QString());
}
void UiLogicTest::dreamThemesAreRegistered()
{
    // 内置主题表必须包含两套新增配色；主题全在 qrc，不再重扫外部目录。
    ThemeManager &manager = ThemeManager::instance();

    QString blueName;
    QString pinkName;
    QString blueAccent;
    QString pinkAccent;
    for (const ThemeInfo &theme : manager.themes()) {
        if (theme.id == QStringLiteral("blue")) {
            blueName = theme.name;
            blueAccent = theme.accentColor.name();
        } else if (theme.id == QStringLiteral("pink")) {
            pinkName = theme.name;
            pinkAccent = theme.accentColor.name();
        }
    }
    QCOMPARE(blueName, QStringLiteral("浅色·冰川蓝"));
    QCOMPARE(pinkName, QStringLiteral("浅色·樱粉"));
    QCOMPARE(blueAccent, QStringLiteral("#2178ac"));
    QCOMPARE(pinkAccent, QStringLiteral("#e85fae"));
    // 只保留四套主题：dark/amber/blue/pink；dark 仍是默认回退项。
    QVERIFY(manager.themes().first().id == QStringLiteral("dark"));
    QCOMPARE(manager.themes().size(), 4);

    if (qApp != nullptr)
        qApp->setStyleSheet(QString());
}

void UiLogicTest::listSelectionTextColorMatchesThemeSurface()
{
    // 粉色、轻快明亮与浅蓝天空主题的列表选中底色都是浅色，跑马灯选中文字
    // 必须改用深色；深色主题仍保持浅色文字。这个用例防止再退回固定 HighlightedText。
    ThemeManager &manager = ThemeManager::instance();
    for (const QString &id : {QStringLiteral("pink"), QStringLiteral("blue")}) {
        QVERIFY2(manager.apply(id), qPrintable(QStringLiteral("无法应用主题：") + id));
        const QColor text = manager.listSelectionTextColor();
        QVERIFY2(text.lightness() < 90,
                 qPrintable(QStringLiteral("浅色主题 %1 的选中文字过亮：%2")
                                .arg(id, text.name())));
    }
    for (const QString &id : {QStringLiteral("dark"), QStringLiteral("amber")}) {
        QVERIFY2(manager.apply(id), qPrintable(QStringLiteral("无法应用主题：") + id));
        const QColor text = manager.listSelectionTextColor();
        QVERIFY2(text.lightness() > 220,
                 qPrintable(QStringLiteral("深色主题 %1 的选中文字过暗：%2")
                                .arg(id, text.name())));
    }
    // 恢复默认主题，避免影响后续依赖深色调色板的用例。
    QVERIFY(manager.apply(QStringLiteral("dark")));
    if (qApp != nullptr)
        qApp->setStyleSheet(QString());
}

void UiLogicTest::uiSourcesAvoidCacheImplementationHeaders()
{
    // 分层约定：界面只允许依赖 `cache/CacheTypes.h`（纯数据）与
    // `cache/CacheAccess.h` / `cache/CacheIoService.h`（缓存边界）。
    // 直接包含 MediaCache/LyricsCache 意味着界面能自己拼缓存路径、自己删文件，
    // 缓存层改目录布局时会连带改界面。这里用源码扫描把这个约定锁住：
    // 以后谁在 ui/ 下重新包含实现头，ctest 立刻报出来。
    QDir uiDir(QStringLiteral(MVP_SOURCE_DIR "/src/ui"));
    QVERIFY2(uiDir.exists(), qPrintable(uiDir.absolutePath()));
    QStringList offenders;
    QDirIterator it(uiDir.absolutePath(), {QStringLiteral("*.h"), QStringLiteral("*.cpp")},
                    QDir::Files, QDirIterator::Subdirectories);
    const QStringList forbidden = {QStringLiteral("cache/MediaCache.h"),
                                   QStringLiteral("cache/LyricsCache.h")};
    while (it.hasNext()) {
        const QString path = it.next();
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
            continue;
        const QString content = QString::fromUtf8(file.readAll());
        for (const QString &header : forbidden) {
            if (content.contains(QStringLiteral("#include \"") + header + QStringLiteral("\"")))
                offenders.append(QFileInfo(path).fileName() + QStringLiteral(" -> ") + header);
        }
    }
    QVERIFY2(offenders.isEmpty(), qPrintable(offenders.join(QLatin1Char('\n'))));
}

void UiLogicTest::themeSemanticColorsFollowSurface()
{
    // 状态色过去是写死的十六进制，四套主题共用一套 One Dark 调色板；
    // 现在每套主题各有一组语义色，并且必须经 readableOnSurface 校正亮度。
    // 这里对四套主题逐个验证：状态色有效、彼此可区分、亮度落在当前底色一侧，
    // 同时确认全局 QPalette 跟着主题走（QSS 覆盖不到的地方靠它兜底）。
    ThemeManager &manager = ThemeManager::instance();
    for (const ThemeInfo &theme : manager.themes()) {
        QVERIFY2(manager.apply(theme.id),
                 qPrintable(QStringLiteral("无法应用主题：") + theme.id));
        const QColor error = manager.semanticError();
        const QColor warning = manager.semanticWarning();
        const QColor success = manager.semanticSuccess();
        const QColor info = manager.semanticInfo();
        const QColor conflict = manager.semanticConflict();
        for (const QColor &color : {error, warning, success, info, conflict}) {
            QVERIFY2(color.isValid(),
                     qPrintable(QStringLiteral("主题 %1 缺少语义色").arg(theme.id)));
        }
        QVERIFY2(error != success, qPrintable(theme.id));
        QVERIFY2(info != warning, qPrintable(theme.id));

        const bool lightSurface = theme.fadeColor.lightness() >= 128;
        for (const QColor &color : {error, warning, success, info, conflict}) {
            if (lightSurface) {
                QVERIFY2(color.lightness() < 130,
                         qPrintable(QStringLiteral("浅色主题 %1 的状态色过亮：%2")
                                        .arg(theme.id, color.name())));
            } else {
                QVERIFY2(color.lightness() > 150,
                         qPrintable(QStringLiteral("深色主题 %1 的状态色过暗：%2")
                                        .arg(theme.id, color.name())));
            }
        }

        if (qApp != nullptr) {
            const QPalette palette = qApp->palette();
            QCOMPARE(palette.color(QPalette::Window), theme.fadeColor);
            QCOMPARE(palette.color(QPalette::Highlight), theme.accentColor);
            QCOMPARE(palette.color(QPalette::WindowText), theme.textColor);
        }
    }
    QVERIFY(manager.apply(QStringLiteral("dark")));
    if (qApp != nullptr)
        qApp->setStyleSheet(QString());
}

void UiLogicTest::marqueeScrollsOverlongCurrentRow()
{
    // 跑马灯此前只靠用户肉眼验收：文字放不下但委托不推进时，界面只是
    // 安静地变成省略号。这里直接造一个窄列表，抓两帧比较，文字横向移动
    // 必然产生像素差，没有位移则整帧相同。
    QListView view;
    view.resize(320, 200);
    // 真实程序里 QSS 会给 item 加 padding 和 margin，委托的文本矩形计算必须
    // 在这种样式下也成立；只在裸样式下测会漏掉 QSS 接管 SE_ItemViewItemText 的情况。
    // 主题已完全内置，QSS 只存在于 qrc，测试二进制链接了同一份主题资源。
    QFile qssFile(QStringLiteral(":/themes/dark.qss"));
    if (qssFile.open(QIODevice::ReadOnly))
        qApp->setStyleSheet(QString::fromUtf8(qssFile.readAll()));
    QStandardItemModel model;
    model.appendRow(new QStandardItem(
        QStringLiteral("这是一个非常非常长的歌曲名称用来验证跑马灯横向滚动而不是省略号截断")));
    // 第二行同样超长，但既不是当前行也不会被悬停：它必须保持静止，
    // 这条断言锁住“只滚当前行 + 悬停行”，防止又退回整列一起晃。
    model.appendRow(new QStandardItem(
        QStringLiteral("第二条同样很长的歌曲名称用来确认非当前行不会跟着一起滚动")));
    view.setModel(&model);

    MarqueeDelegate delegate(&view);
    view.setItemDelegate(&delegate);
    view.show();
    QTest::qWait(60);

    // 规则是“只滚当前行与悬停行”：把当前行设到这条超长标题上，模拟正在播放。
    view.setCurrentIndex(model.index(0, 0));
    QTest::qWait(120);
    const QImage before = view.viewport()->grab().toImage();
    QVERIFY(!before.isNull());

    // 委托每 40ms 推进 2px；等它走出一段足够明显的位移。
    QTest::qWait(800);
    const QImage after = view.viewport()->grab().toImage();
    QCOMPARE(after.size(), before.size());

    int changedPixels = 0;
    for (int y = 0; y < before.height(); ++y) {
        const QRgb *rowA = reinterpret_cast<const QRgb *>(before.constScanLine(y));
        const QRgb *rowB = reinterpret_cast<const QRgb *>(after.constScanLine(y));
        for (int x = 0; x < before.width(); ++x) {
            const int delta = qAbs(qRed(rowA[x]) - qRed(rowB[x]))
                            + qAbs(qGreen(rowA[x]) - qGreen(rowB[x]))
                            + qAbs(qBlue(rowA[x]) - qBlue(rowB[x]));
            if (delta > 24)
                ++changedPixels;
        }
    }
    QVERIFY2(changedPixels > 200,
             qPrintable(QStringLiteral("跑马灯没有推进，变化像素只有 %1")
                            .arg(changedPixels)));

    // 非当前行的超长标题不能动：只比较第二行自己的矩形范围。
    const QRect idleRect = view.visualRect(model.index(1, 0));
    QVERIFY(idleRect.isValid());
    int idleChanged = 0;
    for (int y = idleRect.top(); y <= idleRect.bottom(); ++y) {
        const QRgb *rowA = reinterpret_cast<const QRgb *>(before.constScanLine(y));
        const QRgb *rowB = reinterpret_cast<const QRgb *>(after.constScanLine(y));
        for (int x = idleRect.left(); x <= idleRect.right(); ++x) {
            const int delta = qAbs(qRed(rowA[x]) - qRed(rowB[x]))
                            + qAbs(qGreen(rowA[x]) - qGreen(rowB[x]))
                            + qAbs(qBlue(rowA[x]) - qBlue(rowB[x]));
            if (delta > 24)
                ++idleChanged;
        }
    }
    QVERIFY2(idleChanged <= 8,
             qPrintable(QStringLiteral("非当前行也在滚，变化像素 %1").arg(idleChanged)));
    qApp->setStyleSheet(QString());
}

void UiLogicTest::marqueeScrollsWhenTextOnlyJustOverflows()
{
    // 真实歌单里的长标题多是“刚刚被省略号截断”的长度：比行内文本区宽十几到
    // 几十像素，却没宽到超出整个视口。旧实现把 QStyleSheetStyle 返回的
    // “控件宽度”当文本区，这种标题会被判成放得下，跑马灯永远不启动——用户
    // 看到的仍是纯省略号。这里专门锁住这个临界长度。
    QListView view;
    view.resize(320, 200);
    QFile qssFile(QStringLiteral(":/themes/dark.qss"));
    if (qssFile.open(QIODevice::ReadOnly))
        qApp->setStyleSheet(QString::fromUtf8(qssFile.readAll()));
    QStandardItemModel model;
    view.setModel(&model);
    view.show();
    QTest::qWait(60);

    const int viewportWidth = view.viewport()->width();
    QVERIFY(viewportWidth > 40);
    QFontMetrics metrics(view.font());
    // 造到“比视口窄一点、比行内文本区宽一点”的长度。
    QString title;
    int measured = 0;
    while (measured < viewportWidth - 12) {
        title.append(QStringLiteral("宽"));
        measured = metrics.horizontalAdvance(title);
    }
    QVERIFY(measured > viewportWidth - 30);
    QVERIFY(measured < viewportWidth + 20);
    model.appendRow(new QStandardItem(title));

    MarqueeDelegate delegate(&view);
    view.setItemDelegate(&delegate);
    view.setCurrentIndex(model.index(0, 0));
    QTest::qWait(120);

    const QImage before = view.viewport()->grab().toImage();
    QTest::qWait(800);
    const QImage after = view.viewport()->grab().toImage();
    QCOMPARE(after.size(), before.size());

    int changedPixels = 0;
    for (int y = 0; y < before.height(); ++y) {
        const QRgb *rowA = reinterpret_cast<const QRgb *>(before.constScanLine(y));
        const QRgb *rowB = reinterpret_cast<const QRgb *>(after.constScanLine(y));
        for (int x = 0; x < before.width(); ++x) {
            const int delta = qAbs(qRed(rowA[x]) - qRed(rowB[x]))
                            + qAbs(qGreen(rowA[x]) - qGreen(rowB[x]))
                            + qAbs(qBlue(rowA[x]) - qBlue(rowB[x]));
            if (delta > 24)
                ++changedPixels;
        }
    }
    QVERIFY2(changedPixels > 100,
             qPrintable(QStringLiteral("临界长度标题没有滚动，变化像素 %1")
                            .arg(changedPixels)));
    qApp->setStyleSheet(QString());
}

void UiLogicTest::marqueeScrollsHoveredRowWithoutSelection()
{
    // 真实界面里常见的情形：正在播放的是短标题（不该滚），用户把鼠标停在
    // 一条长标题上，既没点选也没播放它。此时 QSS 的悬停胶囊照样会亮，但
    // 委托在 paint 里拿到的 option.state 往往没有 State_MouseOver，
    // 旧实现只认这个状态，于是悬停行永远是省略号——用户看到的就是
    // “跑马灯还是没有”。这里用真实鼠标移动事件锁定这条路径。
    QListView view;
    view.resize(320, 200);
    QFile qssFile(QStringLiteral(":/themes/dark.qss"));
    if (qssFile.open(QIODevice::ReadOnly))
        qApp->setStyleSheet(QString::fromUtf8(qssFile.readAll()));

    QStandardItemModel model;
    model.appendRow(new QStandardItem(
        QStringLiteral("第一条超长歌曲名称用来确认悬停行能滚起来而不是停在省略号上")));
    model.appendRow(new QStandardItem(
        QStringLiteral("第二条超长歌曲名称既没被悬停也没在播放必须保持静止不动")));
    view.setModel(&model);

    MarqueeDelegate delegate(&view);
    view.setItemDelegate(&delegate);
    view.show();
    QTest::qWait(60);

    // 不选中、不播放任何行：只剩“悬停”这一条理由能让它滚。
    view.clearSelection();
    view.setCurrentIndex(QModelIndex());
    delegate.setPlayingIndex(QModelIndex());

    const QRect row0 = view.visualRect(model.index(0, 0));
    QVERIFY(row0.isValid());
    const QPoint hoverPos = row0.center();
    QMouseEvent moveEvent(QEvent::MouseMove, hoverPos,
                          view.viewport()->mapToGlobal(hoverPos), Qt::NoButton,
                          Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(view.viewport(), &moveEvent);
    QTest::qWait(120);

    const QImage before = view.viewport()->grab().toImage();
    QTest::qWait(800);
    const QImage after = view.viewport()->grab().toImage();
    QCOMPARE(after.size(), before.size());

    const auto changedIn = [&before, &after](const QRect &rect) {
        int changed = 0;
        for (int y = rect.top(); y <= rect.bottom(); ++y) {
            const QRgb *rowA = reinterpret_cast<const QRgb *>(before.constScanLine(y));
            const QRgb *rowB = reinterpret_cast<const QRgb *>(after.constScanLine(y));
            for (int x = rect.left(); x <= rect.right(); ++x) {
                const int delta = qAbs(qRed(rowA[x]) - qRed(rowB[x]))
                                + qAbs(qGreen(rowA[x]) - qGreen(rowB[x]))
                                + qAbs(qBlue(rowA[x]) - qBlue(rowB[x]));
                if (delta > 24)
                    ++changed;
            }
        }
        return changed;
    };

    const int hoverChanged = changedIn(row0.intersected(view.viewport()->rect()));
    QVERIFY2(hoverChanged > 100,
             qPrintable(QStringLiteral("悬停行没有滚动，变化像素 %1").arg(hoverChanged)));
    const int idleChanged =
        changedIn(view.visualRect(model.index(1, 0)).intersected(view.viewport()->rect()));
    QVERIFY2(idleChanged <= 8,
             qPrintable(QStringLiteral("非悬停行也在滚，变化像素 %1").arg(idleChanged)));
    qApp->setStyleSheet(QString());
}

void UiLogicTest::customIconFileOverridesBuiltin()
{
    // 自定义图标目录必须是 exe 同级 resources/icons，且同名 PNG 能覆盖内置绘制。
    QCOMPARE(UiIcons::externalIconDir(),
             QDir(QCoreApplication::applicationDirPath())
                 .filePath(QStringLiteral("resources/icons")));
    QCOMPARE(UiIcons::configPath(),
             QDir(QCoreApplication::applicationDirPath())
                 .filePath(QStringLiteral("resources/ui-icons.json")));

    QVERIFY(QDir().mkpath(UiIcons::externalIconDir()));
    const QString iconPath =
        QDir(UiIcons::externalIconDir()).filePath(QStringLiteral("play.png"));

    QPixmap red(64, 64);
    red.fill(QColor(255, 0, 0));
    QVERIFY(red.save(iconPath, "PNG"));

    const QImage replaced = UiIcons::iconFor(QStringLiteral("play"), Qt::white, 64)
                               .pixmap(64, 64)
                               .toImage();
    QVERIFY(!replaced.isNull());
    // 内置 play 三角形四周是透明的；整块红色说明确实用了外部文件。
    QCOMPARE(replaced.pixelColor(0, 0), QColor(255, 0, 0));

    QVERIFY(QFile::remove(iconPath));
    const QImage fallback = UiIcons::iconFor(QStringLiteral("play"), Qt::white, 64)
                                .pixmap(64, 64)
                                .toImage();
    QCOMPARE(fallback.pixelColor(0, 0).alpha(), 0);
}

void UiLogicTest::comboPopupUsesDarkPaletteInsteadOfSystemWhite()
{
    // 默认主题是 dark；弹层视图、viewport 和容器都必须显式拿到深色底，
    // 不能再依赖 QSS 是否命中 QComboBoxPrivateContainer。
    // 具体色值现在从当前主题的 fadeColor/accentColor 推导，以支持蓝色/粉色主题，
    // 因此这里断言“深底浅字”的可读性约束，而不是写死旧的深紫值。
    ThemeManager &manager = ThemeManager::instance();
    QComboBox combo;
    combo.addItems({QStringLiteral("深色梦幻"), QStringLiteral("轻快明亮梦幻")});

    manager.applyComboBoxTheme(&combo);
    QAbstractItemView *view = combo.view();
    QVERIFY(view != nullptr);
    QVERIFY(view->viewport() != nullptr);

    const QColor expectedBackground = view->palette().color(QPalette::Base);
    const QColor expectedText = view->palette().color(QPalette::Text);
    QVERIFY(expectedBackground.lightness() < 100);
    QVERIFY(expectedText.lightness() > 180);
    QCOMPARE(view->viewport()->palette().color(QPalette::Base), expectedBackground);
    QVERIFY(view->styleSheet().contains(expectedBackground.name()));

    QWidget *container = view->parentWidget();
    QVERIFY(container != nullptr);
    if (QLatin1String(container->metaObject()->className())
        == QLatin1String("QComboBoxPrivateContainer")) {
        QCOMPARE(container->palette().color(QPalette::Window).rgba(),
                 expectedBackground.rgba());
        QVERIFY(container->styleSheet().contains(expectedBackground.name()));
    }

    // 真正把弹层显示出来再抓像素：背景像素里不能再出现成片纯白。
    combo.show();
    combo.showPopup();
    QTest::qWait(50);
    const QImage popup = view->viewport()->grab().toImage();
    QVERIFY(!popup.isNull());
    int whitePixels = 0;
    for (int y = 0; y < popup.height(); ++y) {
        for (int x = 0; x < popup.width(); ++x) {
            const QColor pixel = popup.pixelColor(x, y);
            if (pixel.red() > 240 && pixel.green() > 240 && pixel.blue() > 240)
                ++whitePixels;
        }
    }
    QVERIFY2(whitePixels < popup.width() * popup.height() / 20,
             qPrintable(QStringLiteral("弹层抓图仍有过量白底像素：%1/%2")
                            .arg(whitePixels)
                            .arg(popup.width() * popup.height())));
    combo.hidePopup();
}

void UiLogicTest::playlistSaveFailureKeepsDirtyAndRetries()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    // 主路径用一个“文件”占位，QDir::mkpath 和 QSaveFile 都会失败。
    // 现在只写程序目录，没有备用路径兜底，保存应当直接失败。
    const QString fakePrimary = temp.filePath(QStringLiteral("not-a-dir"));
    QFile blocker(fakePrimary);
    QVERIFY(blocker.open(QIODevice::WriteOnly));
    blocker.close();

    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", fakePrimary.toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    // QTabWidget 会接管页面所有权；这里必须用堆对象，避免析构时重复释放栈对象。
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));

    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    MediaItem song;
    song.type = MediaType::Music;
    song.title = QStringLiteral("未保存测试");
    song.url = QUrl(QStringLiteral("https://example.com/song.mp3"));
    song.online = true;

    controller.addSearchItem(song, MediaType::Music);
    QVERIFY(controller.hasUnsavedChanges());
    QCOMPARE(tabs.tabText(0), QStringLiteral("音乐 *"));
    QVERIFY(tabs.tabToolTip(0).contains(QStringLiteral("未保存")));

    // 数据目录恢复可写后重试必须成功，并清除页签上的未保存标记。
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());
    QVERIFY(controller.retrySave());
    QVERIFY(!controller.hasUnsavedChanges());
    QCOMPARE(tabs.tabText(0), QStringLiteral("音乐"));
    QCOMPARE(tabs.tabText(1), QStringLiteral("视频"));

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

/// @brief 右键“刷新播放列表”必须重新读取磁盘，而不是只重绘当前内存模型。
/// @note 用外部直接调用 saveAll 模拟另一实例/手工修复 playlists.json 后的变化。
void UiLogicTest::playlistRefreshReloadsExternalChanges()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});
    controller.setDestructiveConfirmationEnabled(false);

    MediaItem first;
    first.type = MediaType::Music;
    first.title = QStringLiteral("刷新前一版");
    first.url = QUrl(QStringLiteral("https://example.com/first.mp3"));
    first.online = true;
    QVERIFY(PlaylistStore::saveAll({first}, {}));

    QVERIFY(controller.refreshPlaylist(MediaType::Music));
    QCOMPARE(controller.musicModel()->rowCount(), 1);
    QCOMPARE(controller.musicModel()->itemAt(0).title, first.title);

    MediaItem second;
    second.type = MediaType::Music;
    second.title = QStringLiteral("刷新后第一首");
    second.url = QUrl(QStringLiteral("https://example.com/second.mp3"));
    second.online = true;
    MediaItem third = second;
    third.title = QStringLiteral("刷新后第二首");
    third.url = QUrl(QStringLiteral("https://example.com/third.mp3"));
    QVERIFY(PlaylistStore::saveAll({second, third}, {}));

    QVERIFY(controller.refreshPlaylist(MediaType::Music));
    QCOMPARE(controller.musicModel()->rowCount(), 2);
    QCOMPARE(controller.musicModel()->itemAt(0).title, second.title);
    QCOMPARE(controller.musicModel()->itemAt(1).title, third.title);
    QVERIFY(!controller.hasUnsavedChanges());

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

/// @brief 自绘分支视图必须能正常渲染：防止 drawBranches 里取空模型/选中模型崩溃。
/// @note 离屏平台渲染成 PNG 落盘，测试只校验尺寸与无异常；视觉细节由人工复核。
void UiLogicTest::videoTreeViewDrawsChevronWithoutCrash()
{
    QStandardItemModel model;
    auto *group = new QStandardItem(QStringLiteral("测试剧集"));
    group->appendRow(new QStandardItem(QStringLiteral("第 1 集")));
    group->appendRow(new QStandardItem(QStringLiteral("第 2 集")));
    model.appendRow(group);
    auto *collapsed = new QStandardItem(QStringLiteral("未展开剧集"));
    collapsed->appendRow(new QStandardItem(QStringLiteral("第 1 集")));
    model.appendRow(collapsed);

    VideoTreeView view;
    view.setModel(&model);
    view.setHeaderHidden(true);
    view.setRootIsDecorated(true);
    view.setIndentation(18);
    view.resize(300, 200);
    view.show();
    view.expand(model.index(0, 0));
    QTest::qWait(30);

    QImage image(view.size(), QImage::Format_ARGB32);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    view.render(&painter);
    painter.end();

    QVERIFY(!image.isNull());
    QCOMPARE(image.size(), view.size());
    // 留一份渲染快照在临时目录，便于人工核对 chevron 形态；测试本身只验证能画出来。
    QVERIFY(image.save(QDir(QDir::tempPath()).filePath(QStringLiteral("mvp_branch_render.png"))));
}

void UiLogicTest::previewItemNeverPersistsUnlessPromoted()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    MediaItem preview;
    preview.type = MediaType::Music;
    preview.title = QStringLiteral("试听条目");
    preview.url = QUrl(QStringLiteral("https://example.com/preview.mp3?token=old"));
    preview.lyricUrl = QUrl(QStringLiteral("https://example.com/preview.lrc"));
    preview.online = true;
    preview.previewOnly = true;

    // 预览条目可以出现在模型里，但保存入口必须统一过滤，绝不落盘。
    QVERIFY(controller.musicModel()->addItem(preview));
    QVERIFY(!controller.hasUnsavedChanges());
    QVERIFY(controller.save());
    QVERIFY(PlaylistStore::load(MediaType::Music).isEmpty());

    // 试听产生的播放缓存必须和临时条目一起消失：条目退出后不再存在，
    // 缓存若留下就是用户看不见的孤儿。
    const QString cachePath = MediaCache::filePathForItem(preview);
    QVERIFY(!cachePath.isEmpty());
    QVERIFY(QDir().mkpath(QFileInfo(cachePath).absolutePath()));
    QFile cacheFile(cachePath);
    QVERIFY(cacheFile.open(QIODevice::WriteOnly));
    QCOMPARE(cacheFile.write("preview", 7), qint64(7));
    cacheFile.close();
    QVERIFY(MediaCache::writeState(cachePath, MediaCache::cacheIdentity(preview), preview.url,
                                   QByteArrayLiteral("audio/mpeg"), 7, true,
                                   QStringLiteral(".mp3")));
    QVERIFY(LyricsCache::store(preview, QByteArrayLiteral("[00:00.00]试听")));
    QVERIFY(QFileInfo::exists(cachePath));
    // 删除已投递到后台缓存线程：返回值是投递条数，落地要等回调，
    // 这样退出流程不会在界面线程里同步删除几十个条目。
    QCOMPARE(controller.cleanupPreviewCaches(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(cachePath), 4000);
    QByteArray cachedLyrics;
    QTRY_VERIFY_WITH_TIMEOUT(!LyricsCache::load(preview, &cachedLyrics), 4000);

    // 用户把同一内容加入搜索列表：预览行提升为永久条目并立即保存，
    // 同时把已经过期的签名直链刷新成新地址。
    MediaItem fresh = preview;
    fresh.url = QUrl(QStringLiteral("https://example.com/preview.mp3?token=new"));
    fresh.previewOnly = false;
    controller.addSearchItem(fresh, MediaType::Music);
    const QVector<MediaItem> saved = PlaylistStore::load(MediaType::Music);
    QCOMPARE(saved.size(), 1);
    QVERIFY(!saved.first().previewOnly);
    QCOMPARE(saved.first().url, fresh.url);

    // 已持久化的同 identity 条目再次加入时也必须刷新地址，而不是只报“已存在”。
    MediaItem refreshed = fresh;
    refreshed.url = QUrl(QStringLiteral("https://example.com/preview.mp3?token=latest"));
    controller.addSearchItem(refreshed, MediaType::Music);
    const QVector<MediaItem> latest = PlaylistStore::load(MediaType::Music);
    QCOMPARE(latest.size(), 1);
    QCOMPARE(latest.first().url, refreshed.url);

    // 退出流程会先关闭流转代理再清理缓存；重复调用必须安全，
    // 避免 closeEvent 已关闭后析构再次等待代理线程。
    player.shutdownStreamProxy();
    player.shutdownStreamProxy();

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

void UiLogicTest::previewPlaylistReplacesPreviousTemporaryRows()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    const auto makeSong = [](const QString &title, const QString &url) {
        MediaItem item;
        item.type = MediaType::Music;
        item.title = title;
        item.url = QUrl(url);
        item.online = true;
        return item;
    };

    // 已保存的曲目必须保持永久；临时试听只补新增曲目，不能把它降级。
    const MediaItem saved = makeSong(QStringLiteral("已保存"),
                                     QStringLiteral("https://example.com/saved.mp3"));
    controller.addSearchItem(saved, MediaType::Music);
    QCOMPARE(PlaylistStore::load(MediaType::Music).size(), 1);

    QVector<MediaItem> firstPlaylist;
    firstPlaylist.append(makeSong(QStringLiteral("试听一"),
                                  QStringLiteral("https://example.com/p1.mp3")));
    firstPlaylist.append(makeSong(QStringLiteral("试听二"),
                                  QStringLiteral("https://example.com/p2.mp3")));
    firstPlaylist.append(makeSong(QStringLiteral("试听三"),
                                  QStringLiteral("https://example.com/p3.mp3")));

    const int firstRow = controller.previewPlaylist(firstPlaylist, false);
    QCOMPARE(firstRow, 1);
    QCOMPARE(controller.musicModel()->size(), 4);
    QVERIFY(!controller.musicModel()->itemAt(0).previewOnly);
    for (int i = 1; i < 4; ++i)
        QVERIFY(controller.musicModel()->itemAt(i).previewOnly);
    // 临时试听不能把音乐列表写盘，也不能把页签标记为有未保存修改。
    QVERIFY(!controller.hasUnsavedChanges());
    QCOMPARE(PlaylistStore::load(MediaType::Music).size(), 1);

    // 换一张歌单试听：上一轮临时行必须被清掉，永久条目继续保留。
    QVector<MediaItem> secondPlaylist;
    secondPlaylist.append(makeSong(QStringLiteral("新试听一"),
                                   QStringLiteral("https://example.com/n1.mp3")));
    secondPlaylist.append(makeSong(QStringLiteral("新试听二"),
                                   QStringLiteral("https://example.com/n2.mp3")));
    controller.previewPlaylist(secondPlaylist, false);

    QCOMPARE(controller.musicModel()->size(), 3);
    QVERIFY(!controller.musicModel()->itemAt(0).previewOnly);
    QVERIFY(controller.musicModel()->itemAt(1).previewOnly);
    QVERIFY(controller.musicModel()->itemAt(2).previewOnly);
    QCOMPARE(controller.musicModel()->itemAt(1).title, QStringLiteral("新试听一"));
    QCOMPARE(controller.musicModel()->itemAt(2).title, QStringLiteral("新试听二"));
    QCOMPARE(PlaylistStore::load(MediaType::Music).size(), 1);

    player.shutdownStreamProxy();
    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

void UiLogicTest::addSearchItemsAddsWholeCollectionInOneBatch()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    QVector<MediaItem> episodes;
    for (int i = 1; i <= 3; ++i) {
        MediaItem episode;
        episode.type = MediaType::Video;
        episode.title = QStringLiteral("测试剧 第 %1 集").arg(i);
        episode.url = QUrl(QStringLiteral("https://example.com/episode-%1.m3u8").arg(i));
        episode.webUrl = QUrl(QStringLiteral("https://example.com/detail"));
        episode.online = true;
        episode.collectionKey = QStringLiteral("test-collection");
        episode.collectionTitle = QStringLiteral("测试剧");
        episodes.append(episode);
    }

    controller.addSearchItems(episodes, MediaType::Video);
    QCOMPARE(controller.videoModel()->size(), 3);
    QCOMPARE(PlaylistStore::load(MediaType::Video).size(), 3);
    // 播放列表要像搜索结果一样可按剧折叠：分组键、剧名和总集数必须落盘。
    for (const MediaItem &saved : PlaylistStore::load(MediaType::Video)) {
        QCOMPARE(saved.collectionKey, QStringLiteral("test-collection"));
        QCOMPARE(saved.collectionTitle, QStringLiteral("测试剧"));
        QCOMPARE(saved.collectionSize, 3);
    }

    // 视频页签绑定的是折叠树：一部 3 集的剧只显示 1 个父节点、展开后 3 集。
    QAbstractItemModel *tree = controller.videoView()->model();
    QVERIFY(tree != nullptr);
    QCOMPARE(tree->rowCount(), 1);
    const QModelIndex group = tree->index(0, 0);
    QVERIFY(controller.isGroupIndex(MediaType::Video, group));
    QVERIFY(!controller.isGroupIndex(MediaType::Video, tree->index(0, 0, group)));
    QCOMPARE(tree->rowCount(group), 3);
    QCOMPARE(controller.sourceRowForIndex(MediaType::Video, group), 0);
    QCOMPARE(controller.sourceRowForIndex(MediaType::Video, tree->index(0, 0, group)), 0);
    QCOMPARE(controller.sourceRowForIndex(MediaType::Video, tree->index(2, 0, group)), 2);
    QVERIFY(!controller.hasUnsavedChanges());

    // 重复整组加入不能产生重复条目，也不能把已保存的内容再写一遍。
    controller.addSearchItems(episodes, MediaType::Video);
    QCOMPARE(controller.videoModel()->size(), 3);
    QCOMPARE(PlaylistStore::load(MediaType::Video).size(), 3);

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

/// @brief 不同搜索可能复用同一个 collectionKey；播放列表必须按剧名再分组，
///        不能把第一部和第二部并成一个父节点。
void UiLogicTest::playlistSplitsCollectionsWhenSearchKeyIsReused()
{
    PlaylistModel source;
    QVector<MediaItem> items;
    int serial = 0;
    const auto appendCollection = [&items, &serial](const QString &key, const QString &title,
                                                   int count) {
        for (int i = 1; i <= count; ++i) {
            MediaItem episode;
            episode.type = MediaType::Video;
            episode.title = QStringLiteral("%1 第 %2 集").arg(title).arg(i);
            episode.url = QUrl(QStringLiteral("https://example.com/episode-%1.m3u8")
                                   .arg(++serial));
            episode.online = true;
            episode.collectionKey = key;
            episode.collectionTitle = title;
            items.append(episode);
        }
    };
    // 两次独立搜索都对“量子备用A”的第一部合集从 #1 开始计数。
    appendCollection(QStringLiteral("web_lzizy1#1"), QStringLiteral("黑猫警长第一部"), 2);
    appendCollection(QStringLiteral("web_lzizy1#1"), QStringLiteral("黑猫警长第二部"), 3);
    source.setItems(items);

    PlaylistTreeModel tree(&source);
    QCOMPARE(tree.rowCount(), 2);
    QCOMPARE(tree.index(0, 0).data(Qt::DisplayRole).toString(),
             QStringLiteral("黑猫警长第一部（共2集）"));
    QCOMPARE(tree.index(1, 0).data(Qt::DisplayRole).toString(),
             QStringLiteral("黑猫警长第二部（共3集）"));
    QCOMPARE(tree.rowCount(tree.index(0, 0)), 2);
    QCOMPARE(tree.rowCount(tree.index(1, 0)), 3);
}

/// @brief 播放列表必须支持多选、内部拖拽，并能按完整排列重排。
/// @note 拖拽事件本身由远端界面验收；这里覆盖模型重排与批量删除两条
///       最容易破坏行号/持久化一致性的路径。
void UiLogicTest::playlistReordersRowsAndBatchRemovesSelection()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    QVector<MediaItem> songs;
    for (int i = 0; i < 4; ++i) {
        MediaItem song;
        song.type = MediaType::Music;
        song.title = QStringLiteral("歌曲%1").arg(i);
        song.url = QUrl(QStringLiteral("https://example.com/song-%1.mp3").arg(i));
        song.online = true;
        songs.append(song);
    }
    controller.addSearchItems(songs, MediaType::Music);
    QCOMPARE(controller.musicModel()->size(), 4);

    // Ctrl/Shift 多选必须在控制器构造后立即生效。
    QCOMPARE(musicView->selectionMode(), QAbstractItemView::ExtendedSelection);
    QCOMPARE(videoView->selectionMode(), QAbstractItemView::ExtendedSelection);
    // 音乐列表走手工拖拽：显式关掉原生 DnD，避免两套拖拽同时抢鼠标事件。
    QCOMPARE(musicView->dragDropMode(), QAbstractItemView::NoDragDrop);
    QVERIFY(!musicView->dragEnabled());
    QVERIFY(!musicView->acceptDrops());
    // 影视列表仍用原生 DnD（分组折叠树的目标语义按原生事件实现）。
    QCOMPARE(videoView->dragDropMode(), QAbstractItemView::DragDrop);
    QVERIFY(videoView->dragEnabled());
    QVERIFY(videoView->acceptDrops());
    QVERIFY(controller.musicModel()->mimeTypes().contains(
        QString::fromLatin1(PlaylistMime::MusicRows)));

    // 完整排列重排：2,0,1,3；非法序列必须原样拒绝，不能丢行或重复。
    QVERIFY(controller.musicModel()->reorderRows({2, 0, 1, 3}));
    QCOMPARE(controller.musicModel()->itemAt(0).title, QStringLiteral("歌曲2"));
    QCOMPARE(controller.musicModel()->itemAt(1).title, QStringLiteral("歌曲0"));
    QCOMPARE(controller.musicModel()->itemAt(2).title, QStringLiteral("歌曲1"));
    QCOMPARE(controller.musicModel()->itemAt(3).title, QStringLiteral("歌曲3"));
    QVERIFY(!controller.musicModel()->reorderRows({0, 0, 1, 2}));
    QVERIFY(!controller.musicModel()->reorderRows({0, 1, 2}));

    // 多选两行后批量删除，只落盘一次；剩余顺序必须仍是模型顺序。
    QItemSelectionModel *selection = musicView->selectionModel();
    QVERIFY(selection != nullptr);
    selection->select(controller.musicModel()->index(0),
                      QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    selection->select(controller.musicModel()->index(2),
                      QItemSelectionModel::Select | QItemSelectionModel::Rows);
    // 线路中心入口依赖 selectedItem()：多选时取第一个选中行的真实条目。
    MediaItem selectedItem;
    int selectedRow = -1;
    QVERIFY(controller.selectedItem(&selectedItem, &selectedRow));
    QCOMPARE(selectedRow, 0);
    QCOMPARE(selectedItem.title, QStringLiteral("歌曲2"));
    // 测试环境没有用户点“确定”，关闭删除前的模态确认；生产默认仍会弹窗。
    controller.setDestructiveConfirmationEnabled(false);
    controller.removeSelectedRows(MediaType::Music);

    QCOMPARE(controller.musicModel()->size(), 2);
    QCOMPARE(controller.musicModel()->itemAt(0).title, QStringLiteral("歌曲0"));
    QCOMPARE(controller.musicModel()->itemAt(1).title, QStringLiteral("歌曲3"));
    const QVector<MediaItem> saved = PlaylistStore::load(MediaType::Music);
    QCOMPARE(saved.size(), 2);
    QCOMPARE(saved.at(0).title, QStringLiteral("歌曲0"));
    QCOMPARE(saved.at(1).title, QStringLiteral("歌曲3"));

    player.shutdownStreamProxy();
    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

/// @brief 音乐列表必须能被真实鼠标事件链（按下-移动-松开）改序。
/// @note 音乐列表已改成手工拖拽（不依赖系统拖放会话），所以这里不再伪造
///       DragEnter/DragMove/Drop，而是按用户真实操作发鼠标事件：
///       只有这条链能落位，才说明“拖得动”而不是属性开关摆对了。
void UiLogicTest::musicPlaylistDragDropMovesRows()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.resize(360, 240);
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    tabs.show();
    QVERIFY(QTest::qWaitForWindowExposed(&tabs));

    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});
    controller.setDestructiveConfirmationEnabled(false);

    QVector<MediaItem> songs;
    for (int i = 0; i < 4; ++i) {
        MediaItem song;
        song.type = MediaType::Music;
        song.title = QStringLiteral("歌曲%1").arg(i);
        song.url = QUrl(QStringLiteral("https://example.com/song-%1.mp3").arg(i));
        song.online = true;
        songs.append(song);
    }
    controller.addSearchItems(songs, MediaType::Music);
    QCOMPARE(controller.musicModel()->size(), 4);

    const QRect firstRect = musicView->visualRect(controller.musicModel()->index(0));
    const QRect lastRect = musicView->visualRect(controller.musicModel()->index(3));
    QVERIFY(firstRect.isValid());
    QVERIFY(lastRect.isValid());

    const QPoint from = firstRect.center();
    // 拖到第 3 行下半区：行中心以下算“插到该行之后”，即列表末尾。
    const QPoint to(lastRect.center().x(), lastRect.bottom() - 2);

    auto sendMouse = [musicView](QEvent::Type type, const QPoint &pos, Qt::MouseButtons buttons) {
        QMouseEvent event(type, pos, musicView->viewport()->mapToGlobal(pos), Qt::LeftButton,
                          buttons, Qt::NoModifier);
        QApplication::sendEvent(musicView->viewport(), &event);
    };

    // 单击不拖动：顺序必须原样，避免把“点一下”误当拖拽。
    sendMouse(QEvent::MouseButtonPress, from, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, from, Qt::NoButton);
    QCOMPARE(controller.musicModel()->itemAt(0).title, QStringLiteral("歌曲0"));

    // 真实拖动：按下 → 分步移动越过拖拽阈值 → 在最后一行下半区松开。
    sendMouse(QEvent::MouseButtonPress, from, Qt::LeftButton);
    const int steps = 6;
    for (int step = 1; step <= steps; ++step) {
        const QPoint pos = from + (to - from) * step / steps;
        sendMouse(QEvent::MouseMove, pos, Qt::LeftButton);
    }
    sendMouse(QEvent::MouseButtonRelease, to, Qt::NoButton);

    QCOMPARE(controller.musicModel()->size(), 4);
    QCOMPARE(controller.musicModel()->itemAt(0).title, QStringLiteral("歌曲1"));
    QCOMPARE(controller.musicModel()->itemAt(3).title, QStringLiteral("歌曲0"));

    player.shutdownStreamProxy();
    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

/// @brief 一次删几十条：界面线程里不能再按条目做上千次磁盘探测。
/// @note 旧实现每删一条都要为播放缓存和歌词缓存各扫 1000 个候选位 × 2 次
///       存在性探测，几十条叠加是数万次系统调用，用户实测卡 5 秒以上。
///       这里用 40 条带真实歌词缓存与播放缓存的条目压一遍，钉住耗时。
void UiLogicTest::playlistBatchRemoveManyItemsStaysResponsive()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});
    controller.setDestructiveConfirmationEnabled(false);

    QVector<MediaItem> songs;
    songs.reserve(40);
    for (int i = 0; i < 40; ++i) {
        MediaItem song;
        song.type = MediaType::Music;
        song.title = QStringLiteral("批量歌曲%1").arg(i);
        song.url = QUrl(QStringLiteral("https://example.com/bulk-%1.mp3").arg(i));
        song.lyricUrl = QUrl(QStringLiteral("https://example.com/bulk-%1.lrc").arg(i));
        song.online = true;
        songs.append(song);
    }
    controller.addSearchItems(songs, MediaType::Music);
    QCOMPARE(controller.musicModel()->size(), 40);

    // 每条都留一份真实歌词缓存与播放缓存：删除时才会真正走到磁盘定位。
    for (const MediaItem &song : songs) {
        QVERIFY(LyricsCache::store(song, QByteArrayLiteral("[00:00.00]批量")));
        const QString cachePath = MediaCache::filePathForItem(song);
        QVERIFY(!cachePath.isEmpty());
        QVERIFY(QDir().mkpath(QFileInfo(cachePath).absolutePath()));
        QFile body(cachePath);
        QVERIFY(body.open(QIODevice::WriteOnly));
        QVERIFY(body.write(QByteArray(16, 'b')) == 16);
        body.close();
        QVERIFY(MediaCache::writeState(cachePath, MediaCache::cacheIdentity(song), song.url,
                                       QByteArrayLiteral("audio/mpeg"), 16, true,
                                       QStringLiteral(".mp3")));
    }

    QItemSelectionModel *selection = musicView->selectionModel();
    QVERIFY(selection != nullptr);
    selection->select(QItemSelection(controller.musicModel()->index(0),
                                    controller.musicModel()->index(39)),
                      QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);

    QElapsedTimer timer;
    timer.start();
    controller.removeSelectedRows(MediaType::Music);
    const qint64 elapsed = timer.elapsed();
    qInfo("批量删除 40 条（含两种缓存）耗时 %lld ms", static_cast<long long>(elapsed));
    QVERIFY2(elapsed < 900,
             qPrintable(QStringLiteral("批量删除 40 条耗时 %1 ms").arg(elapsed)));
    QCOMPARE(controller.musicModel()->size(), 0);
    QVERIFY(PlaylistStore::load(MediaType::Music).isEmpty());

    // 缓存清理由后台线程完成：等它落地再确认没有残留歌词。
    QByteArray lyrics;
    QTRY_VERIFY_WITH_TIMEOUT(!LyricsCache::load(songs.first(), &lyrics), 4000);

    player.shutdownStreamProxy();
    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

/// @brief 影视列表选中剧头后批量下载应按剧分组，而不是把几十集逐个提交。
void UiLogicTest::playlistBatchDownloadExpandsVideoSeries()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    QVector<MediaItem> episodes;
    const auto appendCollection = [&episodes](const QString &key, const QString &name, int count) {
        for (int i = 1; i <= count; ++i) {
            MediaItem episode;
            episode.type = MediaType::Video;
            episode.title = QStringLiteral("%1 第 %2 集").arg(name).arg(i);
            episode.url = QUrl(QStringLiteral("https://example.com/%1-%2.m3u8").arg(key).arg(i));
            episode.webUrl = QUrl(QStringLiteral("https://example.com/%1").arg(key));
            episode.online = true;
            episode.collectionKey = key;
            episode.collectionTitle = name;
            episodes.append(episode);
        }
    };
    appendCollection(QStringLiteral("alpha"), QStringLiteral("剧A"), 3);
    appendCollection(QStringLiteral("beta"), QStringLiteral("剧B"), 2);
    controller.addSearchItems(episodes, MediaType::Video);

    PlaylistTreeModel *tree = qobject_cast<PlaylistTreeModel *>(controller.videoView()->model());
    QVERIFY(tree != nullptr);
    QCOMPARE(tree->rowCount(), 2);
    QItemSelectionModel *selection = controller.videoView()->selectionModel();
    QVERIFY(selection != nullptr);
    selection->select(tree->index(0, 0),
                      QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    selection->select(tree->index(1, 0),
                      QItemSelectionModel::Select | QItemSelectionModel::Rows);

    int collectionsSubmitted = 0;
    int singlesSubmitted = 0;
    QObject::connect(&controller, &PlaylistController::downloadCollectionRequested,
                     [&collectionsSubmitted](const QVector<MediaItem> &items) {
                         if (!items.isEmpty())
                             ++collectionsSubmitted;
                     });
    QObject::connect(&controller, &PlaylistController::downloadRequested,
                     [&singlesSubmitted](const MediaItem &) { ++singlesSubmitted; });

    controller.downloadSelectedItems(MediaType::Video);
    QCOMPARE(collectionsSubmitted, 2);
    QCOMPARE(singlesSubmitted, 0);

    player.shutdownStreamProxy();
    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

void UiLogicTest::downloadedItemSwitchesPlaylistToLocalSource()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    const QString localFile = temp.filePath(QStringLiteral("本地视频.mp4"));
    QFile file(localFile);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("video");
    file.close();

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));

    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    // 搜索结果的类型是视频，但用户把它加进了音乐页；下载完成仍应命中同源条目。
    MediaItem online;
    online.type = MediaType::Video;
    online.title = QStringLiteral("下载后改本地");
    online.url = QUrl(QStringLiteral("https://example.com/episode.m3u8"));
    online.webUrl = QUrl(QStringLiteral("https://example.com/detail/1"));
    online.online = true;
    online.sourceId = QStringLiteral("src-1");
    online.streamScope = QStringLiteral("preview");
    online.headers.insert(QStringLiteral("Referer"), QStringLiteral("https://example.com/"));
    online.alternateUrls.append(QStringLiteral("https://cdn.example.com/episode.mp4"));

    controller.addSearchItem(online, MediaType::Music);
    QCOMPARE(controller.musicModel()->size(), 1);

    MediaItem downloaded = online;
    downloaded.type = MediaType::Video;
    QVERIFY(controller.updateDownloadedItem(downloaded, localFile));

    const MediaItem updated = controller.musicModel()->itemAt(0);
    QCOMPARE(updated.title, online.title);
    QCOMPARE(updated.type, MediaType::Music);
    QCOMPARE(updated.url, QUrl::fromLocalFile(localFile));
    QVERIFY(!updated.online);
    QVERIFY(updated.sourceId.isEmpty());
    // webUrl 是原始网页身份，必须保留：再次搜索同一首歌时才能命中本地条目，
    // 而不是把它当成另一条内容重复加入。
    QCOMPARE(updated.webUrl, online.webUrl);
    QCOMPARE(controller.musicModel()->indexOf(online), 0);
    QVERIFY(updated.streamScope.isEmpty());
    QVERIFY(updated.headers.isEmpty());
    QVERIFY(updated.alternateUrls.isEmpty());

    // 文件不存在时不能把列表改成坏路径
    QVERIFY(!controller.updateDownloadedItem(downloaded, temp.filePath(QStringLiteral("不存在.mp4"))));

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

void UiLogicTest::proprietaryVideoFilesAreRejectedWithHint()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString bhdFile = temp.filePath(QStringLiteral("暴风样本.bhd"));
    const QString kuxFile = temp.filePath(QStringLiteral("优酷样本.kux"));
    for (const QString &path : {bhdFile, kuxFile}) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("placeholder");
        file.close();
    }

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    QString dialogText;
    QTimer::singleShot(10, [&dialogText] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (box == nullptr)
            return;
        dialogText = box->windowTitle() + QLatin1Char('\n') + box->text()
                     + QLatin1Char('\n') + box->informativeText();
        box->accept();
    });

    QSignalSpy status(&controller, &PlaylistController::statusMessage);
    controller.addLocalFiles(MediaType::Video, {bhdFile, kuxFile});

    QCOMPARE(controller.videoModel()->size(), 0);
    QVERIFY2(dialogText.contains(QStringLiteral("暴风影音")), qPrintable(dialogText));
    QVERIFY2(dialogText.contains(QStringLiteral("优酷")), qPrintable(dialogText));
    QVERIFY2(dialogText.contains(QStringLiteral("专用")), qPrintable(dialogText));
    QCOMPARE(status.count(), 1);
    QVERIFY(status.first().first().toString().contains(QStringLiteral("跳过")));

    const QString videoFilter =
        PlaylistController::localFileDialogFilter(MediaType::Video);
    QVERIFY2(videoFilter.contains(QStringLiteral("播放器专用格式")),
             qPrintable(videoFilter));
    QVERIFY2(videoFilter.contains(QStringLiteral("*.bhd")), qPrintable(videoFilter));
    QVERIFY2(videoFilter.contains(QStringLiteral("*.kux")), qPrintable(videoFilter));
    QVERIFY2(videoFilter.contains(QStringLiteral("*.qlv")), qPrintable(videoFilter));
    QVERIFY2(videoFilter.contains(QStringLiteral("*.mp4")), qPrintable(videoFilter));

    const QString musicFilter =
        PlaylistController::localFileDialogFilter(MediaType::Music);
    QVERIFY2(!musicFilter.contains(QStringLiteral("*.bhd")), qPrintable(musicFilter));
}

/// @brief 文件夹导入必须递归收集、自然排序，并折叠成一部剧。
/// @note 之前多选单个文件加入的条目也要能被文件夹导入补上分组，
///       否则列表里会出现“同剧一部分折叠、一部分散着”的割裂状态。
void UiLogicTest::localFolderImportGroupsEpisodesInNaturalOrder()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dataDir = temp.filePath(QStringLiteral("data"));
    QVERIFY(QDir().mkpath(dataDir));
    const QString seriesDir = temp.filePath(QStringLiteral("测试剧"));
    QVERIFY(QDir().mkpath(seriesDir));

    const QStringList names = {
        QStringLiteral("测试剧 第10集.mp4"),
        QStringLiteral("测试剧 第1集.mp4"),
        QStringLiteral("测试剧 第2集.mp4"),
    };
    for (const QString &name : names) {
        QFile file(QDir(seriesDir).filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("placeholder");
        file.close();
    }

    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", dataDir.toUtf8());

    PlaybackController player;
    QTabWidget tabs;
    QListView *musicView = new QListView;
    QTreeView *videoView = new QTreeView;
    tabs.addTab(musicView, QStringLiteral("音乐"));
    tabs.addTab(videoView, QStringLiteral("视频"));
    PlaylistController controller(&player, PlaylistUi{musicView, videoView, &tabs});

    // 先模拟“搜索结果下载完成”留下的条目：它保留 webUrl，身份不是纯路径；
    // 再按旧方式单独导入另一集。两种历史数据都要能被文件夹导入合并，
    // 不能因为身份规则不同多出一行。
    MediaItem downloadedEpisode;
    downloadedEpisode.type = MediaType::Video;
    downloadedEpisode.title = QStringLiteral("测试剧 第1集");
    downloadedEpisode.url = QUrl::fromLocalFile(QDir(seriesDir).filePath(names.at(1)));
    downloadedEpisode.webUrl = QUrl(QStringLiteral("https://example.com/detail/test"));
    downloadedEpisode.online = false;
    downloadedEpisode.collectionKey = QStringLiteral("online:test");
    downloadedEpisode.collectionTitle = QStringLiteral("测试剧");
    QVERIFY(controller.videoModel()->addItem(downloadedEpisode));
    controller.addLocalFiles(MediaType::Video,
                             {QDir(seriesDir).filePath(names.at(2))});
    QCOMPARE(controller.videoModel()->size(), 2);
    QCOMPARE(controller.videoModel()->itemAt(0).collectionKey,
             QStringLiteral("online:test"));

    // 再导入整个文件夹：不能新增重复行，还要把已有两集补进同一分组，
    // 并把第 10 集按自然顺序排到第 2 集之后。
    const int before = controller.videoModel()->size();
    controller.addLocalFolder(MediaType::Video, seriesDir);
    QCOMPARE(controller.videoModel()->size(), before + 1);

    QStringList titles;
    for (int row = 0; row < controller.videoModel()->size(); ++row)
        titles.append(controller.videoModel()->itemAt(row).title);
    const QStringList expectedTitles = {
        QStringLiteral("测试剧 第1集"),
        QStringLiteral("测试剧 第2集"),
        QStringLiteral("测试剧 第10集"),
    };
    QCOMPARE(titles, expectedTitles);

    const QString expectedKey =
        QStringLiteral("local:") + QDir::cleanPath(QFileInfo(seriesDir).canonicalFilePath());
    for (int row = 0; row < controller.videoModel()->size(); ++row) {
        const MediaItem item = controller.videoModel()->itemAt(row);
        QCOMPARE(item.collectionKey, expectedKey);
        QCOMPARE(item.collectionTitle, QStringLiteral("测试剧"));
        QCOMPARE(item.collectionSize, 3);
    }

    // 树模型必须把三集折叠成一个“测试剧（共3集）”父节点。
    PlaylistTreeModel tree(controller.videoModel());
    QCOMPARE(tree.rowCount(), 1);
    const QModelIndex group = tree.index(0, 0);
    QVERIFY(tree.isGroup(group));
    QCOMPARE(tree.groupSize(group), 3);
    QCOMPARE(tree.rowCount(group), 3);

    // 分组信息要随播放列表持久化，重启后仍能折叠。
    const QVector<MediaItem> saved = PlaylistStore::load(MediaType::Video);
    QCOMPARE(saved.size(), 3);
    for (const MediaItem &item : saved) {
        QCOMPARE(item.collectionKey, expectedKey);
        QCOMPARE(item.collectionTitle, QStringLiteral("测试剧"));
        QCOMPARE(item.collectionSize, 3);
    }

    // 子目录必须递归收集：第二季不能因为不在根目录而被漏掉。
    const QString nestedSeries = temp.filePath(QStringLiteral("嵌套剧"));
    const QString nestedSeason = QDir(nestedSeries).filePath(QStringLiteral("第二季"));
    QVERIFY(QDir().mkpath(nestedSeason));
    const QStringList nestedFiles = {
        QDir(nestedSeries).filePath(QStringLiteral("嵌套剧 第1集.mp4")),
        QDir(nestedSeason).filePath(QStringLiteral("嵌套剧 第2集.mp4")),
    };
    for (const QString &path : nestedFiles) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("placeholder");
        file.close();
    }
    controller.addLocalFolder(MediaType::Video, nestedSeries);
    QCOMPARE(controller.videoModel()->size(), 5);
    bool nestedImported = false;
    for (int row = 0; row < controller.videoModel()->size(); ++row) {
        const MediaItem item = controller.videoModel()->itemAt(row);
        if (item.title != QStringLiteral("嵌套剧 第2集"))
            continue;
        nestedImported = !item.collectionKey.isEmpty();
        break;
    }
    QVERIFY2(nestedImported,
             qPrintable(QStringLiteral("第二季子目录中的视频没有被递归导入")));

    // 同一文件夹重复导入只更新元数据，不新增条目。
    controller.addLocalFolder(MediaType::Video, seriesDir);
    QCOMPARE(controller.videoModel()->size(), 5);

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

void UiLogicTest::settingsVolumePersistsPlaybackValue()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    PlaybackController player;
    HttpClient http;
    SourceRegistry registry;
    UpdateSession updateSession(&http);
    QMainWindow window;

    // QSettings 默认构造依赖应用名；测试进程没有设置时保存的值读不回来。
    QCoreApplication::setOrganizationName(QStringLiteral("MusicVideoPlayerTest"));
    QCoreApplication::setApplicationName(QStringLiteral("MusicVideoPlayerTestUi"));
    AppSettings::setPlaybackVolume(40);
    SettingsController settings(&player, &registry, &http, &updateSession,
                                SettingsUi{&window});
    settings.restore();
    QCOMPARE(player.volumePercent(), 40);

    // 音量只剩播放控制条一个入口：退出时把当前音量写回，下次启动再恢复。
    player.setVolumePercent(75);
    settings.save();
    QCOMPARE(AppSettings::playbackVolume(), 75);

    player.setVolumePercent(30);
    settings.restore();
    QCOMPARE(player.volumePercent(), 75);

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

void UiLogicTest::settingsPlaybackRatePersistsPerType()
{
    QCoreApplication::setOrganizationName(QStringLiteral("MusicVideoPlayerTest"));
    QCoreApplication::setApplicationName(QStringLiteral("MusicVideoPlayerTestUi"));

    const qreal originalMusic = AppSettings::playbackRate(MediaType::Music);
    const qreal originalVideo = AppSettings::playbackRate(MediaType::Video);

    AppSettings::setPlaybackRate(MediaType::Music, 1.5);
    AppSettings::setPlaybackRate(MediaType::Video, 2.0);
    QVERIFY(qAbs(AppSettings::playbackRate(MediaType::Music) - 1.5) < 0.001);
    QVERIFY(qAbs(AppSettings::playbackRate(MediaType::Video) - 2.0) < 0.001);

    // 两端越界值必须夹到 0.5..3.0；否则 QMediaPlayer 会收到不可用倍率。
    AppSettings::setPlaybackRate(MediaType::Music, 0.2);
    AppSettings::setPlaybackRate(MediaType::Video, 4.0);
    QVERIFY(qAbs(AppSettings::playbackRate(MediaType::Music) - 0.5) < 0.001);
    QVERIFY(qAbs(AppSettings::playbackRate(MediaType::Video) - 3.0) < 0.001);

    AppSettings::setPlaybackRate(MediaType::Music, originalMusic);
    AppSettings::setPlaybackRate(MediaType::Video, originalVideo);
}

void UiLogicTest::settingsRemoveCacheCheckboxReflectsSetting()
{
    QCoreApplication::setOrganizationName(QStringLiteral("MusicVideoPlayerTest"));
    QCoreApplication::setApplicationName(QStringLiteral("MusicVideoPlayerTestUi"));

    const bool original = AppSettings::removePlaybackCacheAfterDownload();
    AppSettings::setRemovePlaybackCacheAfterDownload(true);
    {
        SettingsDialog dialog;
        QCheckBox *box = dialog.findChild<QCheckBox *>(
            QStringLiteral("checkbox_removePlaybackCache"));
        QVERIFY(box != nullptr);
        QVERIFY(box->isChecked());
        QVERIFY(box->text().contains(QStringLiteral("歌词缓存")));
        QVERIFY(!box->text().contains(QStringLiteral("保留")));
    }

    AppSettings::setRemovePlaybackCacheAfterDownload(false);
    {
        SettingsDialog dialog;
        QCheckBox *box = dialog.findChild<QCheckBox *>(
            QStringLiteral("checkbox_removePlaybackCache"));
        QVERIFY(box != nullptr);
        QVERIFY(!box->isChecked());
    }

    AppSettings::setRemovePlaybackCacheAfterDownload(original);
}

void UiLogicTest::settingsDialogUsesPagedTabs()
{
    const QString previousVersion = QCoreApplication::applicationVersion();
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    SettingsDialog dialog;
    QTabWidget *tabs = dialog.findChild<QTabWidget *>(QStringLiteral("tabs_settings"));
    QVERIFY(tabs != nullptr);
    QCOMPARE(tabs->count(), 6);
    QCOMPARE(tabs->tabText(0), QStringLiteral("基本设置"));
    QCOMPARE(tabs->tabText(1), QStringLiteral("快捷键设置"));
    QCOMPARE(tabs->tabText(2), QStringLiteral("下载设置"));
    QCOMPARE(tabs->tabText(3), QStringLiteral("搜索源管理"));
    QCOMPARE(tabs->tabText(4), QStringLiteral("更新"));
    QCOMPARE(tabs->tabText(5), QStringLiteral("系统信息"));
    QVERIFY(dialog.findChild<QWidget *>(QStringLiteral("page_update")) != nullptr);
    QVERIFY(dialog.findChild<QWidget *>(QStringLiteral("page_system_info")) != nullptr);
    // 系统信息页必须随包提供资源与版权入口。
    QVERIFY(dialog.findChild<QLabel *>(QStringLiteral("label_licensesBody")) != nullptr);
    QPushButton *openLicenses = dialog.findChild<QPushButton *>(
        QStringLiteral("btn_openLicenses"));
    QVERIFY(openLicenses != nullptr);
    QCOMPARE(openLicenses->text(), QStringLiteral("打开许可证目录"));
    // 更新页必须已经装配成可用控件，而不是原来那个禁用占位按钮。
    UpdateSettingsWidget *updatePage = dialog.findChild<UpdateSettingsWidget *>();
    QVERIFY(updatePage != nullptr);
    // 更新说明可能包含整段发布说明，必须按视口宽度换行，不能被滚动页撑宽后裁掉。
    QLabel *updateNotes = updatePage->findChild<QLabel *>(
        QStringLiteral("label_updateNotes"));
    QVERIFY(updateNotes != nullptr);
    QVERIFY(updateNotes->wordWrap());
    QCOMPARE(updateNotes->sizePolicy().horizontalPolicy(), QSizePolicy::Ignored);
    updateNotes->setText(QStringLiteral(
        "更新说明：修复深色主题下的界面配色，修复部分弹层主题与提示文字对比度，"
        "并提高浅色主题的可读性。"));
    QVERIFY(updateNotes->heightForWidth(320) > updateNotes->fontMetrics().height());
    // 官方清单地址属于内部配置，界面只说明数量，不能直接展示 URL 明文。
    QLabel *officialSources = updatePage->findChild<QLabel *>(
        QStringLiteral("label_officialSources"));
    QVERIFY(officialSources != nullptr);
    QVERIFY(!officialSources->text().contains(QStringLiteral("http")));
    QVERIFY(officialSources->text().contains(QStringLiteral("不在界面展示")));
    // 运行期自定义镜像入口已整体移除，只保留构建期固定的官方清单源。
    QVERIFY(updatePage->findChild<QWidget *>(QStringLiteral("list_updateMirrors"))
            == nullptr);
    QVERIFY(updatePage->findChild<QWidget *>(QStringLiteral("edit_updateMirror"))
            == nullptr);
    QPushButton *checkUpdate = updatePage->findChild<QPushButton *>(
        QStringLiteral("btn_checkUpdate"));
    QVERIFY(checkUpdate != nullptr);
    QVERIFY(checkUpdate->isEnabled());
    // 版本说明入口在检查更新右侧，必须始终可见。
    QPushButton *versionNotes = updatePage->findChild<QPushButton *>(
        QStringLiteral("btn_versionNotes"));
    QVERIFY(versionNotes != nullptr);
    QCOMPARE(versionNotes->text(), QStringLiteral("版本说明"));
    QVERIFY(!versionNotes->isHidden());
    QLabel *currentVersion = updatePage->findChild<QLabel *>(
        QStringLiteral("label_updateCurrent"));
    QVERIFY(currentVersion != nullptr);
    QVERIFY(currentVersion->text().contains(QCoreApplication::applicationVersion()));
    // 安装入口初始隐藏，只有检查到新版本后才显示，避免在没有清单时误点。
    QPushButton *installUpdate = updatePage->findChild<QPushButton *>(
        QStringLiteral("btn_installUpdate"));
    QVERIFY(installUpdate != nullptr);
    QCOMPARE(installUpdate->text(), QStringLiteral("下载并安装"));
    QVERIFY(installUpdate->isHidden());
    QPushButton *cancelUpdate = updatePage->findChild<QPushButton *>(
        QStringLiteral("btn_cancelUpdate"));
    QVERIFY(cancelUpdate != nullptr);
    QCOMPARE(cancelUpdate->text(), QStringLiteral("取消下载"));
    QVERIFY(cancelUpdate->isHidden());
    // 音量只保留播放控制条一个入口，设置页不应再有音量滑杆。
    QVERIFY(dialog.findChild<QSlider *>(QStringLiteral("slider_volume")) == nullptr);

    QCoreApplication::setApplicationVersion(previousVersion);
}

/// 更新下载必须挂在主窗口级别的会话上：关掉系统设置不能把下载器一起销毁。
void UiLogicTest::settingsUpdatePageSharesSession()
{
    HttpClient http;
    UpdateSession session(&http);
    UpdateController *controller = session.controller();

    {
        SettingsDialog dialog(nullptr, &http, nullptr, &session);
        UpdateSettingsWidget *page = dialog.findChild<UpdateSettingsWidget *>();
        QVERIFY(page != nullptr);
        QPushButton *check = page->findChild<QPushButton *>(
            QStringLiteral("btn_checkUpdate"));
        QVERIFY(check != nullptr);
        QVERIFY(check->isEnabled());
        QVERIFY(!session.isDownloading());
    }
    // 对话框销毁后，会话仍由外部持有，控制器指针不能被换掉。
    QCOMPARE(session.controller(), controller);

    // 同一个会话可以再开一次设置页，进度与检查结果都从这里恢复。
    SettingsDialog reopen(nullptr, &http, nullptr, &session);
    QVERIFY(reopen.findChild<UpdateSettingsWidget *>() != nullptr);
}

void UiLogicTest::parserSettingsDialogKeepsParserConfiguration()
{
    SourceParserSettings input;
    input.command = QStringLiteral("source-probe-cli.exe");
    input.arguments = QStringLiteral("--site {site} --type {type} --mode {mode}");
    input.timeoutMs = 45000;

    SourceParserSettingsDialog dialog(input);
    QLineEdit *command = dialog.findChild<QLineEdit *>(QStringLiteral("edit_command"));
    QLineEdit *arguments = dialog.findChild<QLineEdit *>(QStringLiteral("edit_arguments"));
    QSpinBox *timeout = dialog.findChild<QSpinBox *>(QStringLiteral("spin_timeout"));
    QVERIFY(command != nullptr);
    QVERIFY(arguments != nullptr);
    QVERIFY(timeout != nullptr);

    QCOMPARE(command->text(), input.command);
    QCOMPARE(arguments->text(), input.arguments);
    QCOMPARE(timeout->value(), input.timeoutMs);

    // 探测词典改成“一张词典一张卡片、右键管理”，协议说明卡已经删除：
    // 这里锁住“五张表都在、都能右键、协议卡不在”这三个可回归的点。
    QVERIFY(dialog.findChild<QLabel *>(QStringLiteral("label_details")) == nullptr);
    QVERIFY(dialog.findChild<QWidget *>(QStringLiteral("card_protocol")) == nullptr);
    QWidget *wordsContainer = dialog.findChild<QWidget *>(QStringLiteral("words_container"));
    QVERIFY(wordsContainer != nullptr);
    const QList<QTableWidget *> wordTables = wordsContainer->findChildren<QTableWidget *>();
    // 音乐侧三张（试搜关联词/音乐站特征词/搜索参数名）+ 影视侧两张（影视站特征词/影视路径特征词）。
    QCOMPARE(wordTables.size(), 5);
    int wordRows = 0;
    for (QTableWidget *table : wordTables) {
        QCOMPARE(table->contextMenuPolicy(), Qt::CustomContextMenu);
        // 词条不可就地编辑，只能走右键菜单改。
        QCOMPARE(table->editTriggers(), QAbstractItemView::NoEditTriggers);
        wordRows += table->rowCount();
        // “启用”格必须同时可选中：只给 Enabled|UserCheckable 时视图不认这是一次
        // 有效点击，cellClicked 不发信号，实机上点勾选框毫无反应。
        for (int row = 0; row < table->rowCount(); ++row) {
            const QTableWidgetItem *check = table->item(row, 0);
            QVERIFY(check != nullptr);
            QVERIFY(check->flags().testFlag(Qt::ItemIsSelectable));
            QVERIFY(check->flags().testFlag(Qt::ItemIsUserCheckable));
        }
    }
    QVERIFY(wordRows >= 3);
    // 曾经把窗口撑到 880 高，任务栏一压就只剩半张脸、底部按钮跑出屏幕：
    // 这里卡住“最小高度必须小于常见 768 屏可用高度”。
    QVERIFY2(dialog.minimumSizeHint().height() <= 700,
             qPrintable(QStringLiteral("minHeight=") +
                        QString::number(dialog.minimumSizeHint().height())));
    // 窗口高度是按“内容总高 + 屏幕可用高度”算的，结果必须落在屏幕里，
    // 否则底部的取消/确定又会跑到任务栏后面。
    const QScreen *dialogScreen = dialog.screen();
    QVERIFY(dialogScreen != nullptr);
    QVERIFY(dialog.height() <= dialogScreen->availableGeometry().height());

    // 点“启用”列必须真能停用：实机上点勾选框只选中了行、勾选态没翻，用户以为坏了，
    // 现在这条路走 cellClicked，勾没翻也要算一次启停，并且卡片标题的“启用 N”要跟着变。
    QTableWidget *firstTable = wordTables.first();
    QLabel *firstTitle = firstTable->parentWidget()->findChild<QLabel *>(
        QStringLiteral("label_sectionTitle"));
    QVERIFY(firstTitle != nullptr);
    // 启用条数不写死：试搜词会随词典扩容（影视三个词已经并进这一组），
    // 这里只验证“点击前 N 条启用、点击后少一条”。
    const QRegularExpression enabledRe(QStringLiteral("启用 ([0-9]+)"));
    const QRegularExpressionMatch before = enabledRe.match(firstTitle->text());
    QVERIFY2(before.hasMatch(), qPrintable(firstTitle->text()));
    const int enabledBefore = before.captured(1).toInt();
    QVERIFY(enabledBefore > 0);
    // 不依赖窗口几何：直接发 cellClicked（等价于点中第 0 列“启用”格）。
    QMetaObject::invokeMethod(firstTable, "cellClicked", Qt::DirectConnection, Q_ARG(int, 0),
                              Q_ARG(int, 0));
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
    const QRegularExpressionMatch after = enabledRe.match(firstTitle->text());
    QVERIFY2(after.hasMatch(), qPrintable(firstTitle->text()));
    QCOMPARE(after.captured(1).toInt(), enabledBefore - 1);

    // 只读规则卡：页面路径片段与站点覆盖必须看得见，且不能就地编辑。
    QPlainTextEdit *ruleView = wordsContainer->findChild<QPlainTextEdit *>();
    QVERIFY(ruleView != nullptr);
    QVERIFY(ruleView->isReadOnly());
    QVERIFY2(ruleView->toPlainText().contains(QStringLiteral("详情页片段")),
             qPrintable(ruleView->toPlainText()));

    command->setText(QStringLiteral("my-parser.exe"));
    timeout->setValue(5000);
    const SourceParserSettings saved = dialog.parserSettings();
    QCOMPARE(saved.command, QStringLiteral("my-parser.exe"));
    QCOMPARE(saved.timeoutMs, 5000);
}

void UiLogicTest::sourceManagerOnlyKeepsCoreControls()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());

    SourceRegistry registry;
    QVERIFY2(registry.load(), qPrintable(registry.lastError()));
    SourceManagerDialog dialog(&registry, nullptr, true);

    // 列表按媒体类型分成两列：音乐源 4 个（网易云、Audius、ccMixter 默认启用，iTunes 试听关闭）。
    QListWidget *music = dialog.findChild<QListWidget *>(QStringLiteral("list_music"));
    QListWidget *video = dialog.findChild<QListWidget *>(QStringLiteral("list_video"));
    QVERIFY(music != nullptr);
    QVERIFY(video != nullptr);
    QCOMPARE(music->count(), 4);
    QCOMPARE(video->count(), 15);
    // 内置源提示只展示 ID 与类型，不能把内部地址以明文暴露给用户。
    for (QListWidget *list : {music, video}) {
        for (int i = 0; i < list->count(); ++i) {
            QListWidgetItem *item = list->item(i);
            if (!item->text().contains(QStringLiteral("内置")))
                continue;
            QVERIFY(!item->toolTip().contains(QStringLiteral("http")));
        }
    }
    QVERIFY(dialog.findChild<QListWidget *>(QStringLiteral("list_sources")) == nullptr);

    QVERIFY(dialog.findChild<QPushButton *>(QStringLiteral("btn_add")) != nullptr);
    QVERIFY(dialog.findChild<QPushButton *>(QStringLiteral("btn_refresh")) != nullptr);
    QVERIFY(dialog.findChild<QPushButton *>(QStringLiteral("btn_parserConfig")) != nullptr);
    QVERIFY(dialog.findChild<QPushButton *>(QStringLiteral("btn_import")) != nullptr);
    QVERIFY(dialog.findChild<QPushButton *>(QStringLiteral("btn_export")) != nullptr);
    QVERIFY(dialog.findChild<QPushButton *>(QStringLiteral("btn_subscribe")) == nullptr);
    QVERIFY(dialog.findChild<QLabel *>(QStringLiteral("label_parserSummary")) != nullptr);

    // 解析器不再内联编辑；旧完整编辑表单、试搜和示例入口必须移除。
    // 配置包导入/导出是独立入口，不在旧编辑表单范围内。
    for (const QString &name : {QStringLiteral("edit_command"),
                                QStringLiteral("edit_arguments"),
                                QStringLiteral("spin_timeout"),
                                QStringLiteral("btn_remove"), QStringLiteral("btn_duplicate"),
                                QStringLiteral("btn_example"), QStringLiteral("btn_addSite"),
                                QStringLiteral("btn_test"), QStringLiteral("edit_url"),
                                QStringLiteral("combo_kind")}) {
        QVERIFY2(dialog.findChild<QWidget *>(name) == nullptr, qPrintable(name));
    }

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

void UiLogicTest::sourceProbeDialogCallsExternalParser()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString scriptPath = QDir::fromNativeSeparators(temp.filePath(QStringLiteral("fake-parser.ps1")));
    QFile script(scriptPath);
    QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Text));
    script.write(R"PS(
param([string]$Site, [string]$Type)
$payload = '{"ok":true,"siteName":"Fake Site","source":{"id":"fake_site","name":"Fake Site","mediaType":"video","kind":"builtin","provider":"maccms_web","url":"https://example.com/"}}'
Write-Output $payload
)PS");
    script.close();

    SourceParserSettings parser;
    parser.command = QStringLiteral("C:/Windows/System32/WindowsPowerShell/v1.0/powershell.exe");
    parser.arguments =
        QStringLiteral("-NoProfile -ExecutionPolicy Bypass -File %1 -Site {site} -Type {type}")
            .arg(scriptPath);
    parser.timeoutMs = 30000;

    SourceProbeDialog dialog(MediaType::Video, QString(), QStringLiteral("测试解析器"), parser);
    dialog.show();
    QPlainTextEdit *sites = dialog.findChild<QPlainTextEdit *>(QStringLiteral("edit_sites"));
    QTableWidget *table = dialog.findChild<QTableWidget *>(QStringLiteral("table_results"));
    QPushButton *probe = dialog.findChild<QPushButton *>(QStringLiteral("btn_probe"));
    QPushButton *confirm = dialog.findChild<QPushButton *>(QStringLiteral("btn_applyPrimary"));
    QVERIFY(sites != nullptr);
    QVERIFY(table != nullptr);
    QVERIFY(probe != nullptr);
    QVERIFY(confirm != nullptr);

    // 批量探测：两行站点应各自得到一行结果，成功后名称列可编辑。
    sites->setPlainText(QStringLiteral("https://example.com/\nhttps://example.org/"));
    probe->click();
    QTest::qWait(500);
    QLabel *status = dialog.findChild<QLabel *>(QStringLiteral("label_status"));
    QPlainTextEdit *log = dialog.findChild<QPlainTextEdit *>(QStringLiteral("text_log"));
    for (int i = 0; i < 400 && !confirm->isEnabled(); ++i)
        QTest::qWait(100);
    QVERIFY2(confirm->isEnabled(),
             qPrintable(QStringLiteral("status=%1\nlog=%2")
                            .arg(status != nullptr ? status->text() : QStringLiteral("<none>"),
                                 log != nullptr ? log->toPlainText() : QStringLiteral("<none>"))));
    QCOMPARE(table->rowCount(), 2);
    QTableWidgetItem *nameItem = table->item(0, 2);
    QVERIFY(nameItem != nullptr);
    QVERIFY(nameItem->flags() & Qt::ItemIsEditable);
    nameItem->setText(QStringLiteral("自定义源"));

    confirm->click();
    const QVector<SourceConfig> configs = dialog.probedConfigs();
    QCOMPARE(configs.size(), 2);
    QCOMPARE(configs.first().id, QStringLiteral("fake_site"));
    QCOMPARE(configs.first().name, QStringLiteral("自定义源"));
    QVERIFY(configs.first().isValid());
    QVERIFY(configs.last().isValid());
}

void UiLogicTest::sourceProbeDialogRejectsNonZeroExitAndKeepsSuccesses()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString scriptPath = QDir::fromNativeSeparators(temp.filePath(QStringLiteral("exit-parser.ps1")));
    QFile script(scriptPath);
    QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Text));
    script.write(R"PS(
param([string]$Site, [string]$Type)
$payload = '{"ok":true,"siteName":"Fake Site","source":{"id":"fake_site","name":"Fake Site","mediaType":"video","kind":"builtin","provider":"maccms_web","url":"https://example.com/"}}'
Write-Output $payload
if ($Site -like '*bad*') { exit 1 }
exit 0
)PS");
    script.close();

    SourceParserSettings parser;
    parser.command = QStringLiteral("C:/Windows/System32/WindowsPowerShell/v1.0/powershell.exe");
    parser.arguments =
        QStringLiteral("-NoProfile -ExecutionPolicy Bypass -File %1 -Site {site} -Type {type}")
            .arg(scriptPath);
    parser.timeoutMs = 30000;

    SourceProbeDialog dialog(MediaType::Video, QString(), QStringLiteral("测试退出码"), parser);
    dialog.show();
    QPlainTextEdit *sites = dialog.findChild<QPlainTextEdit *>(QStringLiteral("edit_sites"));
    QTableWidget *table = dialog.findChild<QTableWidget *>(QStringLiteral("table_results"));
    QPushButton *probe = dialog.findChild<QPushButton *>(QStringLiteral("btn_probe"));
    QPushButton *confirm = dialog.findChild<QPushButton *>(QStringLiteral("btn_applyPrimary"));
    QLabel *status = dialog.findChild<QLabel *>(QStringLiteral("label_status"));
    QVERIFY(sites != nullptr);
    QVERIFY(table != nullptr);
    QVERIFY(probe != nullptr);
    QVERIFY(confirm != nullptr);

    sites->setPlainText(QStringLiteral("https://good.example/\nhttps://bad.example/"));
    probe->click();
    for (int i = 0; i < 400 && !confirm->isEnabled(); ++i)
        QTest::qWait(100);
    QVERIFY2(confirm->isEnabled(),
             qPrintable(status != nullptr ? status->text() : QStringLiteral("<none>")));
    QCOMPARE(table->rowCount(), 2);

    // 第二条 stdout 虽然是 ok:true，但退出码为 1，必须按失败处理且不能勾选。
    QTableWidgetItem *badStatus = table->item(1, 4);
    QVERIFY(badStatus != nullptr);
    QVERIFY(badStatus->text().contains(QStringLiteral("退出码 1")));
    QTableWidgetItem *badCheck = table->item(1, 0);
    QVERIFY(badCheck != nullptr);
    QCOMPARE(badCheck->checkState(), Qt::Unchecked);

    confirm->click();
    const QVector<SourceConfig> configs = dialog.probedConfigs();
    QCOMPARE(configs.size(), 1);
    QCOMPARE(configs.first().id, QStringLiteral("fake_site"));
}

void UiLogicTest::settingsDialogMovesLayoutShortcutsAndConcurrency()
{
    SettingsDialog dialog(nullptr, nullptr);
    QTabWidget *tabs = dialog.findChild<QTabWidget *>(QStringLiteral("tabs_settings"));
    QVERIFY(tabs != nullptr);
    QCOMPARE(tabs->count(), 6);
    QCOMPARE(tabs->tabText(0), QStringLiteral("基本设置"));
    QCOMPARE(tabs->tabText(1), QStringLiteral("快捷键设置"));
    QCOMPARE(tabs->tabText(2), QStringLiteral("下载设置"));
    QCOMPARE(tabs->tabText(3), QStringLiteral("搜索源管理"));

    // 布局卡必须落在基本设置页；搜索条数必须落在搜索源管理页。
    // 卡片在 .ui 里把 objectName 统一设成 settingsCard 供样式命中，
    // 所以按子控件归属判断所在页面，而不是按 card_layout 的 objectName 查找。
    QWidget *basicContent = dialog.findChild<QWidget *>(QStringLiteral("basic_content"));
    QWidget *sourcesContent =
        dialog.findChild<QWidget *>(QStringLiteral("sources_content"));
    QCheckBox *sidebar = dialog.findChild<QCheckBox *>(QStringLiteral("checkbox_sidebar"));
    QCheckBox *preventDisplaySleep =
        dialog.findChild<QCheckBox *>(QStringLiteral("checkbox_preventDisplaySleep"));
    QComboBox *searchLimit =
        dialog.findChild<QComboBox *>(QStringLiteral("combo_searchLimit"));
    QVERIFY(basicContent != nullptr);
    QVERIFY(sourcesContent != nullptr);
    QVERIFY(sidebar != nullptr);
    QVERIFY(preventDisplaySleep != nullptr);
    QVERIFY(searchLimit != nullptr);
    QVERIFY(basicContent->isAncestorOf(sidebar));
    QVERIFY(basicContent->isAncestorOf(preventDisplaySleep));
    QVERIFY(sourcesContent->isAncestorOf(searchLimit));

    // 快捷键页直接嵌入表格，不再有“编辑快捷键…”按钮；行内也不再保留
    // “清除/恢复”按钮和“缺省值”列，只由动作与快捷键两列组成。
    auto *shortcutTable =
        dialog.findChild<QTableWidget *>(QStringLiteral("table_shortcuts"));
    QVERIFY(shortcutTable != nullptr);
    QCOMPARE(shortcutTable->columnCount(), 2);
    QCOMPARE(shortcutTable->horizontalHeaderItem(0)->text(), QStringLiteral("动作"));
    QCOMPARE(shortcutTable->horizontalHeaderItem(1)->text(), QStringLiteral("快捷键"));
    QVERIFY(shortcutTable->findChildren<QToolButton *>().isEmpty());
    // 外层设置页已经有滚动区；表格不能再带一条内部纵向滚动条。
    QCOMPARE(shortcutTable->verticalScrollBarPolicy(), Qt::ScrollBarAlwaysOff);
    QVERIFY(dialog.findChild<QPushButton *>(QStringLiteral("btn_shortcuts")) == nullptr);

    // 同时下载数量：智能推荐 + 1..10，且下拉框不可编辑。
    QComboBox *concurrency =
        dialog.findChild<QComboBox *>(QStringLiteral("combo_concurrentDownloads"));
    QVERIFY(concurrency != nullptr);
    QVERIFY(!concurrency->isEditable());
    QCOMPARE(concurrency->count(), 11);
    QCOMPARE(concurrency->itemData(0).toInt(), 0);
    QCOMPARE(concurrency->itemData(1).toInt(), 1);
    QCOMPARE(concurrency->itemData(10).toInt(), 10);

    // 全局限速从下载窗口迁到“下载设置”页；预设必须保持 7 档，0 表示不限速。
    QWidget *downloadContent =
        dialog.findChild<QWidget *>(QStringLiteral("playback_content"));
    QComboBox *speedLimit =
        dialog.findChild<QComboBox *>(QStringLiteral("combo_downloadSpeedLimit"));
    QVERIFY(downloadContent != nullptr);
    QVERIFY(speedLimit != nullptr);
    QVERIFY(downloadContent->isAncestorOf(speedLimit));
    QCOMPARE(speedLimit->count(), 7);
    QCOMPARE(speedLimit->itemData(0).toInt(), 0);
    QCOMPARE(speedLimit->itemData(6).toInt(), 10240);
}

/// @brief 下载窗口必须把未完成与已完成拆成两个任务页，按钮也各自归属。
void UiLogicTest::downloadDialogSplitsUnfinishedAndCompleted()
{
    const QByteArray oldDataDir = qgetenv("MVP_DATA_DIR");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    qputenv("MVP_DATA_DIR", temp.path().toUtf8());
    QVERIFY(QDir(StoragePaths::dataDir()).exists()
            || QDir().mkpath(StoragePaths::dataDir()));

    auto makeJob = [&temp](const QString &id, const QString &title,
                           DownloadJob::Status status) {
        DownloadJob job;
        job.id = id;
        job.item.type = MediaType::Music;
        job.item.title = title;
        job.item.url = QUrl(QStringLiteral("https://example.invalid/%1.mp3").arg(id));
        job.url = job.item.url;
        job.filePath = temp.filePath(id + QStringLiteral(".mp3"));
        job.status = status;
        // Paused 且 pausedByUser=false 才代表“等待下载”的排队任务；
        // 本测试要冻结的正是这种任务。
        job.pausedByUser = false;
        job.createdAt = QDateTime::currentDateTime();
        return job;
    };

    QJsonArray jobs;
    jobs.append(makeJob(QStringLiteral("active-a"), QStringLiteral("未完成任务"),
                        DownloadJob::Status::Paused).toJson());
    jobs.append(makeJob(QStringLiteral("failed-a"), QStringLiteral("失败任务"),
                        DownloadJob::Status::Failed).toJson());
    jobs.append(makeJob(QStringLiteral("done-a"), QStringLiteral("已完成任务"),
                        DownloadJob::Status::Completed).toJson());
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("jobs"), jobs);

    QFile state(StoragePaths::dataFile(QStringLiteral("downloads.json")));
    QVERIFY(state.open(QIODevice::WriteOnly | QIODevice::Truncate));
    state.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    state.close();

    // 已完成记录的大小必须取最终文件本身，而不是 bytesReceived/bytesTotal。
    QFile completedFile(temp.filePath(QStringLiteral("done-a.mp3")));
    QVERIFY(completedFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(completedFile.write(QByteArray(4096, 'x')), qint64(4096));
    completedFile.close();

    {
        HttpClient http;
        DownloadManager manager(&http);
        DownloadManagerDialog dialog(&manager, nullptr);

        QTabWidget *tabs = dialog.findChild<QTabWidget *>(QStringLiteral("tab_main"));
        QVERIFY(tabs != nullptr);
        QCOMPARE(tabs->count(), 3);
        QVERIFY(tabs->tabText(0).contains(QStringLiteral("未完成")));
        QVERIFY(tabs->tabText(1).contains(QStringLiteral("已完成")));
        QVERIFY(tabs->tabText(2).contains(QStringLiteral("缓存内容")));

        QTreeWidget *activeTree =
            dialog.findChild<QTreeWidget *>(QStringLiteral("downloadManagerTree"));
        QTreeWidget *completedTree =
            dialog.findChild<QTreeWidget *>(QStringLiteral("completedManagerTree"));
        QVERIFY(activeTree != nullptr);
        QVERIFY(completedTree != nullptr);
        QCOMPARE(activeTree->topLevelItemCount(), 2);
        QCOMPARE(completedTree->topLevelItemCount(), 1);
        QCOMPARE(completedTree->topLevelItem(0)->text(0), QStringLiteral("已完成任务"));
        // 已完成页不再展示状态、进度和速度，只保留名称、最终文件大小和保存位置。
        QCOMPARE(completedTree->columnCount(), 3);
        QCOMPARE(completedTree->headerItem()->text(0), QStringLiteral("名称"));
        QCOMPARE(completedTree->headerItem()->text(1), QStringLiteral("大小"));
        QCOMPARE(completedTree->headerItem()->text(2), QStringLiteral("保存位置"));
        QCOMPARE(completedTree->topLevelItem(0)->text(1), QStringLiteral("4.0 KB"));
        QCOMPARE(completedTree->topLevelItem(0)->text(2),
                 QFileInfo(temp.filePath(QStringLiteral("done-a.mp3"))).absoluteFilePath());

        // 全选未完成任务（含失败项）时，主按钮必须优先变成“暂停选中”，
        // 不能因为选区里有失败任务就退回“重试失败”，否则排队任务无法一键冻结。
        for (int i = 0; i < activeTree->topLevelItemCount(); ++i)
            activeTree->topLevelItem(i)->setSelected(true);
        QPushButton *primary =
            dialog.findChild<QPushButton *>(QStringLiteral("btn_primaryAction"));
        QVERIFY(primary != nullptr);
        QCOMPARE(primary->text(), QStringLiteral("暂停选中"));

        // 完成页的操作按钮在第二个页签内，不能出现在未完成页。
        QWidget *completedPage = tabs->widget(1);
        QPushButton *clearButton =
            dialog.findChild<QPushButton *>(QStringLiteral("btn_completedClear"));
        QPushButton *stopButton =
            dialog.findChild<QPushButton *>(QStringLiteral("btn_downloadRemove"));
        QVERIFY(clearButton != nullptr);
        QVERIFY(stopButton != nullptr);
        QVERIFY(completedPage->isAncestorOf(clearButton));
        QVERIFY(!completedPage->isAncestorOf(stopButton));
    }

    if (oldDataDir.isEmpty())
        qunsetenv("MVP_DATA_DIR");
    else
        qputenv("MVP_DATA_DIR", oldDataDir);
}

/// @brief 频谱能量必须真的改变画面。
/// @note 用户报过“只有彩虹带在动、其它都不动”，这条锁住：同一主题下把频段从
///       接近静音拉到满能量，整帧必须有可辨差异，而不是只有底栏变化。
void UiLogicTest::musicVisualWidgetPaintsFrameThatFollowsSpectrum()
{
    MusicVisualWidget widget;
    widget.resize(700, 360);

    MediaItem track;
    track.type = MediaType::Music;
    track.title = QStringLiteral("夜潮测试曲目");
    track.artist = QStringLiteral("测试歌手");
    track.durationMs = 215000;
    widget.setTrack(track);
    widget.setSourceDisplayName(QStringLiteral("内置音乐"));
    widget.setAccentColor(QColor(QStringLiteral("#6fe6ff")));
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setPlaying(true);
    widget.setLyrics(QStringList{QStringLiteral("第一句歌词"), QStringLiteral("第二句歌词")});
    widget.setLyricIndex(0);

    const QVector<float> quiet(SpectrumMath::kBandCount, 0.02f);
    const QVector<float> loud(SpectrumMath::kBandCount, 1.0f);

    widget.setAudioSpectrum(quiet);
    const QImage quietFrame = widget.grab().toImage();

    // 柱高是“快起慢落”，第一帧只抬到 55%，再取一帧才是真实满能量形态。
    widget.setAudioSpectrum(loud);
    widget.grab();
    const QImage loudFrame = widget.grab().toImage();

    QVERIFY(!quietFrame.isNull());
    QVERIFY(!loudFrame.isNull());
    QCOMPARE(quietFrame.size(), loudFrame.size());
    // 画面真的画了东西：不是一张纯色底。
    QVERIFY2(distinctColors(quietFrame) > 16, qPrintable(QString::number(distinctColors(quietFrame))));
    QVERIFY2(distinctColors(loudFrame) > 16, qPrintable(QString::number(distinctColors(loudFrame))));
    // 频谱从接近 0 到满能量，整帧至少 2% 的采样点发生肉眼可见变化。
    const qreal ratio = changedPixelRatio(quietFrame, loudFrame);
    QVERIFY2(ratio > 0.02, qPrintable(QString::number(double(ratio))));
}

/// @brief 浅色主题必须整幅换色，且比深色底明显更亮。
/// @note 之前浅色主题下副光球完全看不见，就是因为只换强调色没换底。
void UiLogicTest::musicVisualWidgetLightThemeStaysReadable()
{
    MusicVisualWidget widget;
    widget.resize(700, 360);

    MediaItem track;
    track.type = MediaType::Music;
    track.title = QStringLiteral("冰川测试曲目");
    track.artist = QStringLiteral("测试歌手");
    track.durationMs = 305000;
    widget.setTrack(track);
    widget.setPlaying(true);
    widget.setUiFontPx(13);

    const QVector<float> loud(SpectrumMath::kBandCount, 0.85f);
    widget.setAudioSpectrum(loud);

    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    const QImage darkCoolFrame = widget.grab().toImage();

    widget.setVisualTheme(1);
    const QImage darkWarmFrame = widget.grab().toImage();

    // 两套浅色色表都要验：0 冷（冰川蓝）、1 暖（樱粉）。
    widget.setVisualTheme(0);
    widget.setLightTheme(true);
    const QImage lightCoolFrame = widget.grab().toImage();

    widget.setVisualTheme(1);
    const QImage lightWarmFrame = widget.grab().toImage();

    QVERIFY(!darkCoolFrame.isNull());
    QVERIFY(!darkWarmFrame.isNull());
    QVERIFY(!lightCoolFrame.isNull());
    QVERIFY(!lightWarmFrame.isNull());

    const qreal darkLuma = meanLuma(darkCoolFrame);
    const qreal lightLuma = meanLuma(lightCoolFrame);
    QVERIFY2(darkLuma < 90.0, qPrintable(QString::number(double(darkLuma))));
    QVERIFY2(lightLuma > darkLuma + 30.0,
             qPrintable(QString::number(double(darkLuma)) + " -> "
                        + QString::number(double(lightLuma))));

    // 换主题（同为深色）也必须换配色，而不是只有底栏色带在变。
    const qreal themeRatio = changedPixelRatio(darkCoolFrame, darkWarmFrame);
    const qreal lightRatio = changedPixelRatio(darkCoolFrame, lightCoolFrame);
    QVERIFY2(themeRatio > 0.01, qPrintable(QString::number(double(themeRatio))));
    // 深⇄浅整幅换底，差异应当覆盖大半画面。
    QVERIFY2(lightRatio > 0.05, qPrintable(QString::number(double(lightRatio))));
    QVERIFY2(distinctColors(lightCoolFrame) > 16,
             qPrintable(QString::number(distinctColors(lightCoolFrame))));

    // 用户报的是“浅色下完全看不清”，所以必须量对比度而不是只量“更亮”。
    // 右栏（歌名/元信息/歌词）要同时满足三条：
    //   1) 真有深色笔画（最暗像素压到 140 以下）；
    //   2) 底子够浅（中位亮度 200 以上）；
    //   3) 底子基本无彩（亮像素平均饱和度 0.10 以下）——旧版浅色就是被
    //      一大团粉紫光晕铺到右栏，字还浮在这层洗色上，看着像“糊掉”。
    const QRect textArea = [&] {
        const QRect image = lightCoolFrame.rect();
        return QRect(int(image.width() * 0.70), int(image.height() * 0.28),
                     int(image.width() * 0.24), int(image.height() * 0.56));
    }();
    for (const QImage &frame : {lightCoolFrame, lightWarmFrame}) {
        const qreal darkest = darkestLuma(frame, textArea);
        const qreal median = meanLuma(frame.copy(textArea));
        const qreal saturation = meanSaturationOfLightPixels(frame, textArea);
        QVERIFY2(darkest < 140.0, qPrintable(QString::number(double(darkest))));
        QVERIFY2(median > 200.0, qPrintable(QString::number(double(median))));
        QVERIFY2(saturation < 0.10, qPrintable(QString::number(double(saturation))));
    }
}

/// @brief 本地封面必须真的画进圆盘，且不是用纯色块糊掉整张图。
void UiLogicTest::musicVisualWidgetDrawsCoverOnDisc()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString coverPath = dir.filePath(QStringLiteral("cover.png"));
    QVERIFY(!makeCoverPixmap(coverPath).isNull());

    MusicVisualWidget widget;
    widget.resize(700, 420);
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setPlaying(false);

    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("有封面的曲目");
    item.artist = QStringLiteral("测试歌手");
    item.durationMs = 180000;
    item.online = false;
    item.posterUrl = QUrl::fromLocalFile(coverPath);

    // 先不给封面取一张基准帧；再给封面，圆盘区域必须出现可辨差异。
    widget.setTrack(MediaItem{});
    const QImage plainFrame = widget.grab().toImage();

    widget.setTrack(item);
    const QImage coverFrame = widget.grab().toImage();

    QVERIFY(!plainFrame.isNull());
    QVERIFY(!coverFrame.isNull());
    const QRect disc = discInnerRect(coverFrame);
    QVERIFY(disc.isValid());
    const qreal ratio = changedPixelRatio(plainFrame.copy(disc), coverFrame.copy(disc));
    QVERIFY2(ratio > 0.5, qPrintable(QString::number(double(ratio))));
    // 拼接封面的两段颜色都要出现，证明是按比例缩放后贴进去的，
    // 而不是把主色铺满圆盘。
    QVERIFY2(distinctColors(coverFrame.copy(disc)) > 8,
             qPrintable(QString::number(distinctColors(coverFrame.copy(disc)))));
}

/// @brief 播放中唱片必须转，暂停后必须立刻冻结。
/// @note 暂停不停定时器会让“暂停”看起来还在转，这与用户预期相反；
///       这里用圆盘内侧像素比对锁住两个方向。
void UiLogicTest::musicVisualWidgetDiscRotationFreezesWhenPaused()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString coverPath = dir.filePath(QStringLiteral("cover.png"));
    QVERIFY(!makeCoverPixmap(coverPath).isNull());

    MusicVisualWidget widget;
    widget.resize(700, 420);
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setUiFontPx(13);

    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("旋转测试曲目");
    item.artist = QStringLiteral("测试歌手");
    item.durationMs = 240000;
    item.online = false;
    item.posterUrl = QUrl::fromLocalFile(coverPath);
    widget.setTrack(item);

    widget.setPlaying(true);
    widget.show();
    QVERIFY(QTest::qWaitForWindowExposed(&widget));
    QTest::qWait(150);
    const QImage firstPlaying = widget.grab().toImage();
    QTest::qWait(180);
    const QImage secondPlaying = widget.grab().toImage();

    const QRect disc = discInnerRect(secondPlaying);
    QVERIFY(disc.isValid());
    const qreal moving = changedPixelRatio(firstPlaying.copy(disc), secondPlaying.copy(disc));
    QVERIFY2(moving > 0.02, qPrintable(QString::number(double(moving))));

    // 暂停后定时器停止：背景与唱片都必须定格，两帧应当逐像素一致。
    widget.setPlaying(false);
    QTest::qWait(120);
    const QImage firstPaused = widget.grab().toImage();
    QTest::qWait(180);
    const QImage secondPaused = widget.grab().toImage();
    const qreal frozen = changedPixelRatio(firstPaused, secondPaused);
    QVERIFY2(frozen < 0.002, qPrintable(QString::number(double(frozen))));
}

/// @brief 切到下一句歌词时画面必须变化，且清空歌词不会崩溃。
void UiLogicTest::musicVisualWidgetLyricHighlightChangesFrame()
{
    MusicVisualWidget widget;
    widget.resize(700, 420);
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setPlaying(false);
    widget.setLyrics(QStringList{QStringLiteral("第一句"), QStringLiteral("第二句"),
                                 QStringLiteral("第三句"), QStringLiteral("第四句")});

    widget.setLyricIndex(0);
    const QImage firstLine = widget.grab().toImage();
    widget.setLyricIndex(2);
    const QImage thirdLine = widget.grab().toImage();

    QVERIFY(!firstLine.isNull());
    QVERIFY(!thirdLine.isNull());
    const qreal ratio = changedPixelRatio(firstLine, thirdLine);
    QVERIFY2(ratio > 0.005, qPrintable(QString::number(double(ratio))));

    // 清空歌词与 -1 高亮都必须安全，且画面回到无歌词形态。
    widget.clearLyrics();
    widget.setLyricIndex(-1);
    const QImage clearedFrame = widget.grab().toImage();
    QVERIFY(!clearedFrame.isNull());
    QVERIFY(changedPixelRatio(clearedFrame, firstLine) > 0.005);
}

/// @brief 动感视图歌名只在放不下时跑马灯，放得下必须纹丝不动。
/// @note 用户报“动感视图歌名只有省略号”：这条锁住「超宽就滚、不超宽不滚」，
///       且滚动相位来自 33ms 主定时器，不额外开定时器。
void UiLogicTest::musicVisualWidgetTitleScrollsOnlyWhenTooLong()
{
    MusicVisualWidget widget;
    widget.resize(700, 360);
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setUiFontPx(13);
    widget.setPlaying(true);
    widget.show();
    QVERIFY(QTest::qWaitForWindowExposed(&widget));

    // 与 drawTrackInfo() 同一套几何：非紧凑布局下标题块 = 0.345 宽、右端贴 0.945。
    const QImage probe = widget.grab().toImage();
    const qreal w = probe.width();
    const qreal h = probe.height();
    const qreal blockWidth = qMax(140.0, w * 0.345);
    const qreal left = w * 0.945 - blockWidth;
    const qreal titlePx = qMax<qreal>(12.0, qRound(13 * 2.31 * qBound(0.90, h / 529.0, 1.30)));
    const QRect band(int(left), int(h * 0.315), int(blockWidth), int(titlePx * 1.30));
    QVERIFY(band.isValid());

    MediaItem longItem;
    longItem.type = MediaType::Music;
    longItem.title = QStringLiteral(
        "张韶涵 - 周深 - 一路生花 现场版 完整超长歌名用来验证跑马灯是否真的滚动起来");
    longItem.artist = QStringLiteral("测试歌手");
    longItem.durationMs = 227000;
    longItem.url = QUrl(QStringLiteral("file:///tmp/mvp_title_marquee.mp3"));
    widget.setTrack(longItem);
    QTest::qWait(120);
    const QImage longFirst = widget.grab().toImage();
    QTest::qWait(220);
    const QImage longSecond = widget.grab().toImage();
    const qreal longRatio = changedPixelRatio(longFirst.copy(band), longSecond.copy(band));

    // 短标题：不允许任何滚动，标题块内只应剩背景自身的细微动画。
    MediaItem shortItem = longItem;
    shortItem.title = QStringLiteral("精卫");
    widget.setTrack(shortItem);
    QTest::qWait(120);
    const QImage shortFirst = widget.grab().toImage();
    QTest::qWait(220);
    const QImage shortSecond = widget.grab().toImage();
    const qreal shortRatio = changedPixelRatio(shortFirst.copy(band), shortSecond.copy(band));
    // 实测：超长标题约 1% 像素变化（离线环境缺中文字体时字形是空心方框，实测偏小），
    // 短标题恒为 0——标题块内只有背景自身的微弱动画。
    qDebug() << "title band ratio long:" << longRatio << "short:" << shortRatio;

    QVERIFY2(longRatio > 0.003, qPrintable(QString::number(double(longRatio))));
    QVERIFY2(shortRatio < longRatio * 0.35,
             qPrintable(QString::number(double(shortRatio)) + " vs "
                        + QString::number(double(longRatio))));
}

/// @brief 视频舞台的圆角必须真的裁掉四角（否则视频会顶破圆角外框）。
/// @note VideoStage 只画外圈描边，圆角裁剪靠把半径同步给 VideoSurface；
///       这里用“圆角 0 与 16 的角落像素”对比锁定这条联动。
void UiLogicTest::videoStageClipsSurfaceToRoundedCorners()
{
    QWidget host;
    host.resize(700, 420);
    host.setAutoFillBackground(true);
    host.setPalette(QPalette(Qt::white));

    VideoStage stage(&host);
    stage.setGeometry(20, 20, 640, 360);
    // VideoStage 构造时不自建视频面（由主界面按需挂载），测试手动挂一个。
    VideoSurface *surface = new VideoSurface(&stage);
    surface->setGeometry(1, 1, 638, 358);
    surface->show();

    stage.setCornerRadius(0);
    const QImage squareFrame = stage.grab().toImage();
    stage.setCornerRadius(16);
    const QImage roundedFrame = stage.grab().toImage();

    QVERIFY(!squareFrame.isNull());
    QVERIFY(!roundedFrame.isNull());

    // 只比较左上角 20×20：直角时这里是视频面的黑底，圆角后应被裁掉。
    const QRect corner(0, 0, 20, 20);
    const qreal ratio = changedPixelRatio(squareFrame.copy(corner), roundedFrame.copy(corner));
    QVERIFY2(ratio > 0.10, qPrintable(QString::number(double(ratio))));

    // 圆角后角落必须是舞台底色（白），而不是视频黑底。
    const QColor cornerColor = roundedFrame.pixelColor(2, 2);
    QVERIFY2(cornerColor.lightness() > 200,
             qPrintable(QString::number(cornerColor.lightness())));

    // 直角时同一位置是黑底，说明差异来自真实的裁剪而非重绘抖动。
    const QColor squareCorner = squareFrame.pixelColor(2, 2);
    QVERIFY2(squareCorner.lightness() < 60,
             qPrintable(QString::number(squareCorner.lightness())));
}

void UiLogicTest::marqueeKeepsPlayingRowScrollingAfterUserSelectsAnotherRow()
{
    // 用户播放长标题后点选列表里别的行：正在播放的那一行必须继续滚。
    // 只认 currentIndex 的版本在这里会整列静止，表现出来就是“跑马灯没了”。
    QFile qssFile(QStringLiteral(":/themes/dark.qss"));
    if (qssFile.open(QIODevice::ReadOnly))
        qApp->setStyleSheet(QString::fromUtf8(qssFile.readAll()));

    QStandardItemModel model;
    model.appendRow(new QStandardItem(
        QStringLiteral("正在播放的很长很长的歌曲名称用来验证只有播放行在横向滚动")));
    model.appendRow(new QStandardItem(
        QStringLiteral("用户点选另一行之后当前行换成这一条同样很长的歌曲名称")));

    QListView view;
    view.resize(320, 160);
    view.setModel(&model);
    MarqueeDelegate delegate(&view);
    view.setItemDelegate(&delegate);
    view.show();
    QTest::qWait(60);

    // 播放行由主窗同步；随后模拟用户点选第二行，currentIndex 让位给被点的行。
    delegate.setPlayingIndex(model.index(0, 0));
    view.setCurrentIndex(model.index(1, 0));
    QTest::qWait(150);

    const QImage before = view.viewport()->grab().toImage();
    QTest::qWait(800);
    const QImage after = view.viewport()->grab().toImage();
    QCOMPARE(after.size(), before.size());

    const auto changedPixels = [&before, &after](const QRect &rect) {
        int changed = 0;
        for (int y = qMax(0, rect.top()); y <= qMin(before.height() - 1, rect.bottom()); ++y) {
            const QRgb *rowA = reinterpret_cast<const QRgb *>(before.constScanLine(y));
            const QRgb *rowB = reinterpret_cast<const QRgb *>(after.constScanLine(y));
            for (int x = qMax(0, rect.left()); x <= qMin(before.width() - 1, rect.right()); ++x) {
                const int delta = qAbs(qRed(rowA[x]) - qRed(rowB[x]))
                                + qAbs(qGreen(rowA[x]) - qGreen(rowB[x]))
                                + qAbs(qBlue(rowA[x]) - qBlue(rowB[x]));
                if (delta > 24)
                    ++changed;
            }
        }
        return changed;
    };

    const int playingChanged = changedPixels(view.visualRect(model.index(0, 0)));
    const int selectedChanged = changedPixels(view.visualRect(model.index(1, 0)));
    QVERIFY2(playingChanged > 200,
             qPrintable(QStringLiteral("播放行没有继续滚动，变化像素只有 %1")
                            .arg(playingChanged)));
    // 被点选的行只是选中态，不能跟着滚：它既不是播放行也不在悬停。
    QVERIFY2(selectedChanged < 40,
             qPrintable(QStringLiteral("被点选的行不应该滚动，却变化了 %1 像素")
                            .arg(selectedChanged)));
}

namespace {

/// @brief 区域内“亮墨迹”的最高行；阈值按深色舞台取，背景网格远达不到。
int brightTopRow(const QImage &image, const QRect &area, int threshold)
{
    for (int y = area.top(); y <= qMin(area.bottom(), image.height() - 1); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = qMax(0, area.left()); x <= qMin(area.right(), image.width() - 1); ++x) {
            if (qGray(line[x]) >= threshold)
                return y;
        }
    }
    return -1;
}

/// @brief 区域内亮像素的总数，用来判断“墨水/亮点是不是明显变多”。
int brightCount(const QImage &image, const QRect &area, int threshold)
{
    int count = 0;
    for (int y = qMax(0, area.top()); y <= qMin(area.bottom(), image.height() - 1); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = qMax(0, area.left()); x <= qMin(area.right(), image.width() - 1); ++x) {
            if (qGray(line[x]) >= threshold)
                ++count;
        }
    }
    return count;
}

/// @brief 区域内“有亮像素”的行数，即字形/灯带的纵向跨度。
int brightRowSpan(const QImage &image, const QRect &area, int threshold)
{
    int rows = 0;
    for (int y = qMax(0, area.top()); y <= qMin(area.bottom(), image.height() - 1); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = qMax(0, area.left()); x <= qMin(area.right(), image.width() - 1); ++x) {
            if (qGray(line[x]) >= threshold) {
                ++rows;
                break;
            }
        }
    }
    return rows;
}

} // namespace

/// @brief 歌名默认约 30px，并跟随设置页的界面字号。
/// @note 用户先报“歌名字体太大”，再要求“设置页能调字号、这里也要动态跟随”。
void UiLogicTest::musicVisualTitleFontFollowsUiFontPx()
{
    MusicVisualWidget widget;
    widget.resize(1050, 529);
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setPlaying(true);
    widget.show();
    QVERIFY(QTest::qWaitForWindowExposed(&widget));

    MediaItem item;
    item.type = MediaType::Music;
    item.title = QStringLiteral("一路生花");
    item.artist = QStringLiteral("张韶涵");
    item.durationMs = 227000;
    item.url = QUrl(QStringLiteral("file:///tmp/mvp_title_font.mp3"));
    widget.setTrack(item);

    // 标题块几何与 drawTrackInfo() 一致：宽 0.345w、右端 0.945w、顶 0.315h。
    // 纵向取到 0.46h，既覆盖 46px 字号，又不会把元信息行算进来。
    const int blockWidth = int(qMax(140.0, widget.width() * 0.345));
    const QRect band(int(widget.width() * 0.945 - blockWidth), int(widget.height() * 0.300),
                     blockWidth, int(widget.height() * 0.160));

    widget.setUiFontPx(13);
    QTest::qWait(80);
    const QImage small = widget.grab().toImage();
    const int spanSmall = brightRowSpan(small, band, 190);

    widget.setUiFontPx(20);
    QTest::qWait(80);
    const QImage large = widget.grab().toImage();
    const int spanLarge = brightRowSpan(large, band, 190);
    qDebug() << "title ink span default13:" << spanSmall << "font20:" << spanLarge
             << "top small:" << brightTopRow(small, band, 190)
             << "top large:" << brightTopRow(large, band, 190);

    // 默认界面字号 13 → 约 30px：中文字面几乎占满 em，跨度落在 22~36 行。
    QVERIFY2(spanSmall >= 22 && spanSmall <= 36, qPrintable(QString::number(spanSmall)));
    // 界面字号推到 20 必须跟着变大（46px 对 30px）。
    QVERIFY2(spanLarge >= spanSmall * 5 / 4,
             qPrintable(QStringLiteral("%1 vs %2").arg(spanLarge).arg(spanSmall)));
}

/// @brief 两段灯带必须对音量有可见响应：响的时候整体更高、点更大更亮。
void UiLogicTest::musicVisualSpectrumBandsRespondToLevel()
{
    MusicVisualWidget widget;
    widget.resize(900, 529);
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setPlaying(true);
    widget.show();
    QVERIFY(QTest::qWaitForWindowExposed(&widget));

    // 灯带落在 0.7~1.0h：安静 vs 全响两组频谱，比较最上沿与亮点数量。
    const QRect bandArea(0, int(widget.height() * 0.700), widget.width(),
                         int(widget.height() * 0.290));

    // 拟真动画的尾巴要按 0.12 的回落系数走够帧数，否则“安静”帧里还留着半截高度。
    for (int i = 0; i < 32; ++i) {
        widget.setAudioSpectrum(QVector<float>(46, 0.02f));
        QTest::qWait(40);
    }
    const QImage quiet = widget.grab().toImage();
    const int quietTop = brightTopRow(quiet, bandArea, 90);
    const int quietPixels = brightCount(quiet, bandArea, 90);

    for (int i = 0; i < 8; ++i) {
        widget.setAudioSpectrum(QVector<float>(46, 1.0f));
        QTest::qWait(40);
    }
    const QImage loud = widget.grab().toImage();
    const int loudTop = brightTopRow(loud, bandArea, 90);
    const int loudPixels = brightCount(loud, bandArea, 90);

    qDebug() << "spectrum top quiet:" << quietTop << "loud:" << loudTop
             << "pixels quiet:" << quietPixels << "loud:" << loudPixels;

    // 位移 + 点径 + 亮度三重放大后，响的时候最上沿至少高出 8px。
    QVERIFY2(quietTop > 0 && loudTop > 0, "灯带必须可见");
    QVERIFY2(quietTop - loudTop >= 8,
             qPrintable(QStringLiteral("quiet %1 loud %2").arg(quietTop).arg(loudTop)));
    QVERIFY2(loudPixels > quietPixels * 3 / 2, qPrintable(QString::number(loudPixels)));
}

/// @brief 没有鼓点时两颗光球也要呼吸：固定频谱下主光区域随相位变化。
void UiLogicTest::musicVisualGlowBreathesWithoutBeat()
{
    MusicVisualWidget widget;
    widget.resize(900, 529);
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setPlaying(true);
    widget.show();
    QVERIFY(QTest::qWaitForWindowExposed(&widget));

    // 恒定频谱：平均能量不变就没有起音脉冲，只剩呼吸在动。
    for (int i = 0; i < 8; ++i) {
        widget.setAudioSpectrum(QVector<float>(46, 0.40f));
        QTest::qWait(40);
    }
    const QImage first = widget.grab().toImage();
    // 呼吸相位约 0.088/帧，600ms ≈ 18 帧 ≈ 1.5rad，走完半个周期。
    for (int i = 0; i < 16; ++i) {
        widget.setAudioSpectrum(QVector<float>(46, 0.40f));
        QTest::qWait(40);
    }
    const QImage second = widget.grab().toImage();

    // 只取主光/副光所在区域，避开右侧标题、底部灯带和歌词。
    const QRect glowArea(0, int(first.height() * 0.12),
                         int(first.width() * 0.58), int(first.height() * 0.58));
    const qreal ratio = changedPixelRatio(first.copy(glowArea), second.copy(glowArea));
    qDebug() << "breath glow ratio:" << ratio;
    QVERIFY2(ratio > 0.002, qPrintable(QString::number(double(ratio))));
}

void UiLogicTest::musicVisualDustReplacesSubGlow()
{
    MusicVisualWidget widget;
    widget.resize(900, 529);
    widget.setVisualTheme(0);
    widget.setLightTheme(false);
    widget.setPlaying(true);
    widget.show();
    QVERIFY(QTest::qWaitForWindowExposed(&widget));

    // 灌满乐谱能量：若还在画副光球（原球心 0.465w / 0.290h），这块会是一团亮斑。
    for (int i = 0; i < 8; ++i) {
        widget.setAudioSpectrum(QVector<float>(46, 1.0f));
        QTest::qWait(40);
    }
    const QImage first = widget.grab().toImage();
    const QRect dustArea(int(first.width() * 0.380), int(first.height() * 0.200),
                         int(first.width() * 0.280), int(first.height() * 0.170));
    const int dustBright = brightCount(first, dustArea, 90);

    // 浮尘每帧上浮，隔 16 帧再抓一张，右上区域必须出现像素变化。
    for (int i = 0; i < 16; ++i) {
        widget.setAudioSpectrum(QVector<float>(46, 1.0f));
        QTest::qWait(40);
    }
    const QImage later = widget.grab().toImage();
    const qreal dustMotion = changedPixelRatio(first.copy(dustArea), later.copy(dustArea));

    qDebug() << "dust bright:" << dustBright << "motion:" << dustMotion;

    // 原来的副光在满能量下是一整块 0.150h 的实心球，亮像素成千上万；
    // 浮尘只有 16 颗 1~2px 的暗点，亮像素必须远低于这个上限。
    QVERIFY2(dustBright < 400, qPrintable(QString::number(dustBright)));
    QVERIFY2(dustMotion > 0.0003, qPrintable(QString::number(double(dustMotion))));
}

QTEST_MAIN(UiLogicTest)

#include "test_ui_logic.moc"


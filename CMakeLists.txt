cmake_minimum_required(VERSION 3.21)

project(MusicVideoPlayer VERSION 1.1.15 LANGUAGES CXX)

# 版本号唯一来源：CMake 生成 Version.h，启动页、RC 资源、更新清单共用。
configure_file(src/Version.h.in ${CMAKE_CURRENT_BINARY_DIR}/Version.h @ONLY)

# Windows 资源脚本负责 exe 图标与文件属性；需要显式启用 RC 语言，
# 否则部分生成器不会把 .rc 编进可执行文件。
if(WIN32)
    enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 运行时代码直接使用 Qt 6.8 才提供的 QAudioBufferOutput，最低版本必须与
# 实际依赖一致，否则 Qt 6.5~6.7 会在编译 AudioSpectrumAnalyzer 时失败。
find_package(Qt6 6.8 REQUIRED COMPONENTS
    Core
    Gui
    Widgets
    Network
    Multimedia
    MultimediaWidgets
)

qt_standard_project_setup()
# BUILD_TESTING 是 CMake/CTest 标准开关：发布构建可以 -DBUILD_TESTING=OFF
# 直接不生成 mvp_* 测试程序，不需要额外的打包脚本。
include(CTest)
# Qt Test 只在生成测试目标时才需要；发布构建关闭 BUILD_TESTING 后不再强制
# 安装 Qt Test 组件，避免无谓的构建环境要求。
if(BUILD_TESTING)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Test)
endif()

function(mvp_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

# ---------------------------------------------------------------- 核心模块
# 播放/播放列表/网络/歌词/下载全部沉到 mvp_core，界面层只做装配。
qt_add_library(mvp_core STATIC
    src/media/MediaItem.h
    src/audio/SpectrumMath.h
    src/audio/SpectrumMath.cpp
    src/audio/AudioSpectrumAnalyzer.h
    src/audio/AudioSpectrumAnalyzer.cpp
    src/util/Aes128Cbc.h
    src/util/Aes128Cbc.cpp
    src/util/HeaderPolicy.h
    src/util/HtmlText.h
    src/util/HtmlText.cpp
    src/util/MediaExtensions.h
    src/util/MediaExtensions.cpp
    src/util/Logging.h
    src/util/Logging.cpp
    src/util/LogTail.h
    src/util/LogTail.cpp
    src/util/ZipWriter.h
    src/util/ZipWriter.cpp
    src/util/DiagnosticPackage.h
    src/util/DiagnosticPackage.cpp
    src/util/NetworkAddressPolicy.h
    src/util/NetworkAddressPolicy.cpp
    src/util/PageMediaExtractor.h
    src/util/PageMediaExtractor.cpp
    src/util/PlaylistSniffer.h
    src/util/PlaylistSniffer.cpp
    src/util/SecretStore.h
    src/util/SecretStore.cpp
    src/util/ScreenWakeGuard.h
    src/util/ScreenWakeGuard.cpp
    src/util/TimeFormat.h
    src/util/TimeFormat.cpp
    src/util/ByteFormat.h
    src/util/ByteFormat.cpp
    src/util/TransferRate.h
    src/util/TransferRate.cpp
    src/net/HttpClient.h
    src/net/HttpClient.cpp
    src/net/MediaPageResolver.h
    src/net/MediaPageResolver.cpp
    src/net/NetLimits.h
    src/net/SourceConfig.h
    src/net/SourceConfig.cpp
    src/net/SourcePackage.h
    src/net/SourcePackage.cpp
    src/net/ConfigMapper.h
    src/net/ConfigMapper.cpp
    src/net/SearchProviderBase.h
    src/net/ConfigSearchProvider.h
    src/net/ConfigSearchProvider.cpp
    src/net/MaccmsWebProvider.h
    src/net/MaccmsWebProvider.cpp
    src/net/MusicWebProvider.h
    src/net/MusicWebProvider.cpp
    src/net/NeteasePlaylistProvider.h
    src/net/NeteasePlaylistProvider.cpp
    src/net/NeteasePlaylistResolver.h
    src/net/NeteasePlaylistResolver.cpp
    src/net/SourceProbe.h
    src/net/SourceProbe.cpp
    src/net/ProbeWords.h
    src/net/ProbeWords.cpp
    src/net/ExternalSearchProvider.h
    src/net/ExternalSearchProvider.cpp
    src/net/SourceRegistry.h
    src/net/SourceRegistry.cpp
    src/net/SearchCoordinator.h
    src/net/SearchCoordinator.cpp
    src/net/SearchRanker.h
    src/net/SearchRanker.cpp
    src/net/SearchQuery.h
    src/net/SearchQuery.cpp
    src/lyrics/LrcParser.h
    src/lyrics/LrcParser.cpp
    src/lyrics/LyricsService.h
    src/lyrics/LyricsService.cpp
    src/lyrics/LyricsText.h
    src/lyrics/LyricsText.cpp
    src/lyrics/LyricsDownloader.h
    src/lyrics/LyricsDownloader.cpp
    src/download/DownloadTask.h
    src/download/DownloadTask.cpp
    src/download/DownloadConcurrency.h
    src/download/DownloadConcurrency.cpp
    src/download/DownloadJob.h
    src/download/DownloadJob.cpp
    src/download/DownloadPaths.h
    src/download/DownloadPaths.cpp
    src/download/DownloadManager.h
    src/download/DownloadManager.cpp
    src/download/DownloadChunkCopy.cpp
    src/download/DownloadRateLimiter.h
    src/download/DownloadRateLimiter.cpp
    src/download/MediaRemux.h
    src/download/MediaRemux.cpp
    src/cache/CacheTypes.h
    src/cache/MediaCache.h
    src/cache/MediaCache.cpp
    src/cache/CacheAccess.h
    src/cache/CacheAccess.cpp
    src/cache/CacheIoService.h
    src/cache/CacheIoService.cpp
    src/cache/LyricsCache.h
    src/cache/LyricsCache.cpp
    src/cache/HlsCacheBuilder.h
    src/cache/HlsCacheBuilder.cpp
    src/cache/HlsSubtitleDownloader.h
    src/cache/HlsSubtitleDownloader.cpp
    src/cache/HlsCacheCoordinator.h
    src/cache/HlsCacheCoordinator.cpp
    src/cache/HlsPreloadIndex.h
    src/cache/HlsPreloadIndex.cpp
    src/cache/HlsPreloadMigrator.h
    src/cache/HlsPreloadMigrator.cpp
    src/cache/HlsCacheManifest.h
    src/cache/HlsCacheManifest.cpp
    src/stream/StreamProxy.h
    src/stream/StreamProxy.cpp
    src/stream/StreamProxyAdmin.cpp
    src/stream/StreamProxyCacheIO.cpp
    src/stream/StreamProxyHttp.cpp
    src/stream/StreamCacheStore.h
    src/stream/StreamCacheStore.cpp
    src/stream/StreamRange.h
    src/stream/StreamRange.cpp
    src/stream/HlsPlaylist.h
    src/stream/HlsPlaylist.cpp
    src/stream/StreamTokenRegistry.h
    src/stream/StreamTokenRegistry.cpp
    src/core/PlaylistModel.h
    src/core/PlaylistModel.cpp
    src/core/PlaylistTreeModel.h
    src/core/PlaylistTreeModel.cpp
    src/core/PlaylistStore.h
    src/core/PlaylistStore.cpp
    src/core/LineCenterStore.h
    src/core/LineCenterStore.cpp
    src/core/PlaybackController.h
    src/core/PlaybackController.cpp
    src/settings/WindowPreset.h
    src/settings/AppSettings.h
    src/settings/AppSettings.cpp
    src/settings/AppShortcuts.h
    src/settings/AppShortcuts.cpp
    src/storage/StoragePaths.h
    src/storage/StoragePaths.cpp
    src/update/UpdateManifest.h
    src/update/UpdateManifest.cpp
    src/update/UpdateCache.h
    src/update/UpdateCache.cpp
    src/update/UpdateDownloader.h
    src/update/UpdateDownloader.cpp
    src/update/UpdateInstallLauncher.h
    src/update/UpdateInstallLauncher.cpp
    src/update/UpdateService.h
    src/update/UpdateService.cpp
    src/update/UpdateController.h
    src/update/UpdateController.cpp
    src/update/UpdateSession.h
    src/update/UpdateSession.cpp
)

target_include_directories(mvp_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(mvp_core PUBLIC
    Qt6::Core
    Qt6::Gui
    Qt6::Network
    Qt6::Multimedia
)
if(WIN32)
    # 源配置凭据使用 DPAPI 加密，避免 sources.json 出现明文 Cookie；
    # HLS 的 AES-128 分片解密走系统 CNG，必须显式链接 bcrypt。
    target_link_libraries(mvp_core PUBLIC crypt32 bcrypt)
endif()
set(MVP_UPDATE_OFFICIAL_MIRROR_URL "" CACHE STRING
    "自有对象存储的官方更新清单备份地址；留空则只用 GitHub Releases")
if(MVP_UPDATE_OFFICIAL_MIRROR_URL)
    target_compile_definitions(mvp_core PRIVATE
        MVP_UPDATE_OFFICIAL_MIRROR_URL="${MVP_UPDATE_OFFICIAL_MIRROR_URL}")
endif()
mvp_enable_warnings(mvp_core)

# ---------------------------------------------------------------- 应用入口
# 应用图标和版本信息由 .rc 编进 exe；图标路径用绝对路径生成，
# 避免 windres 在 build 目录下解析相对路径失败。
set(MVP_APP_RESOURCE "")
if(WIN32)
    configure_file(resources/app.rc.in ${CMAKE_CURRENT_BINARY_DIR}/app.rc @ONLY)
    set(MVP_APP_RESOURCE ${CMAKE_CURRENT_BINARY_DIR}/app.rc)
endif()
qt_add_executable(MusicVideoPlayer WIN32
    ${MVP_APP_RESOURCE}
    src/app/main.cpp
    src/app/CrashReporter.h
    src/app/CrashReporter.cpp
    src/platform/WindowsIntegration.h
    src/platform/WindowsIntegration.cpp
    src/ui/MainWindow.h
    src/ui/MainWindow.cpp
    src/ui/MainWindow.ui
    src/ui/StatusPresenter.h
    src/ui/StatusPresenter.cpp
    src/ui/SearchPanelController.h
    src/ui/SearchPanelController.cpp
    src/ui/SearchWindow.h
    src/ui/SearchWindow.cpp
    src/ui/SearchWindow.ui
    src/ui/PlaylistController.h
    src/ui/PlaylistController.cpp
    src/ui/VideoTreeView.h
    src/ui/VideoTreeView.cpp
    src/ui/FullscreenController.h
    src/ui/FullscreenController.cpp
    src/ui/PanelOverlayController.h
    src/ui/PanelOverlayController.cpp
    src/ui/LyricsController.h
    src/ui/LyricsController.cpp
    src/ui/MarqueeDelegate.h
    src/ui/MarqueeDelegate.cpp
    src/ui/DownloadController.h
    src/ui/DownloadController.cpp
    src/ui/DownloadManagerDialog.h
    src/ui/DownloadManagerDialog.cpp
    src/ui/DownloadManagerDialog.ui
    src/ui/DiagnosticsDialog.h
    src/ui/DiagnosticsDialog.cpp
    src/ui/CacheCenterDialog.h
    src/ui/CacheCenterDialog.cpp
    src/ui/LineCenterDialog.h
    src/ui/LineCenterDialog.cpp
    src/ui/PlaybackUiController.h
    src/ui/PlaybackUiController.cpp
    src/ui/SeekSlider.h
    src/ui/SeekSlider.cpp
    src/ui/ListMetrics.h
    src/ui/ListMetrics.cpp
    src/ui/UiIcons.h
    src/ui/UiIcons.cpp
    src/ui/SettingsController.h
    src/ui/SettingsController.cpp
    src/ui/ThemeManager.h
    src/ui/ThemeManager.cpp
    src/ui/VideoSurface.h
    src/ui/VideoSurface.cpp
    src/ui/MusicVisualWidget.h
    src/ui/MusicVisualWidget.cpp
    src/ui/VideoStage.h
    src/ui/VideoStage.cpp
    src/ui/SettingsDialog.h
    src/ui/SettingsDialog.cpp
    src/ui/UpdateSettingsWidget.h
    src/ui/UpdateSettingsWidget.cpp
    src/ui/SettingsDialog.ui
    src/ui/ShortcutSettingsWidget.h
    src/ui/ShortcutSettingsWidget.cpp
    src/ui/SourceManagerDialog.h
    src/ui/SourceManagerDialog.cpp
    src/ui/SourceManagerDialog.ui
    src/ui/SourceParserSettingsDialog.h
    src/ui/SourceParserSettingsDialog.cpp
    src/ui/SourceParserSettingsDialog.ui
    src/ui/SourceProbeDialog.h
    src/ui/SourceProbeDialog.cpp
    src/ui/SourceProbeDialog.ui
    src/ui/WindowChrome.h
    src/ui/WindowChrome.cpp
    )

target_link_libraries(MusicVideoPlayer PRIVATE
    mvp_core
    Qt6::MultimediaWidgets
)
if(WIN32)
    # 原生崩溃记录器调用 MiniDumpWriteDump；dbghelp 只给主程序，
    # 不污染核心库和测试目标。Windows 外壳集成额外需要 OLE/Shell/通用控件。
    target_link_libraries(MusicVideoPlayer PRIVATE dbghelp ole32 user32 shell32 comctl32)
endif()
mvp_enable_warnings(MusicVideoPlayer)

# ---------------------------------------------------------------- 外部解析器
# 原有 SourceProbe 探测规则移到独立进程，主程序只通过 QProcess 消费 JSON；
# 用户也可以把“外部解析器”配置成自己的脚本或 exe。
qt_add_executable(source-probe-cli
    tools/source_probe_cli/main.cpp
)
target_link_libraries(source-probe-cli PRIVATE
    mvp_core
    Qt6::Core
    Qt6::Network
)
mvp_enable_warnings(source-probe-cli)

# ---------------------------------------------------------------- 回归测试
# 只锁纯逻辑/序列化/解析；涉及网络、GUI、进程的路径放在下面的集成测试。
if(BUILD_TESTING)
add_executable(mvp_tests tests/test_core_logic.cpp)
target_link_libraries(mvp_tests PRIVATE
    mvp_core
    Qt6::Test
)
mvp_enable_warnings(mvp_tests)
# 核心测试里的 HLS 预取用例会故意制造不完整分片，Qt Test 达到默认
# 警告上限后会中止后续断言；放宽上限，保证 260 条 LRU 容量断言完整执行。
add_test(NAME mvp_core_logic COMMAND mvp_tests -maxwarnings 100000)

# 日志：中文级别、源码位置、模块名，以及“每次启动一个文件、最多保留 10 个”
add_executable(mvp_logging_tests tests/test_logging.cpp)
target_link_libraries(mvp_logging_tests PRIVATE
    mvp_core
    Qt6::Test
)
mvp_enable_warnings(mvp_logging_tests)
add_test(NAME mvp_logging COMMAND mvp_logging_tests)

# 诊断面板：日志尾读/过滤、只消费完整行、诊断包 ZIP 结构。
add_executable(mvp_diagnostics_tests tests/test_diagnostics.cpp)
target_link_libraries(mvp_diagnostics_tests PRIVATE
    mvp_core
    Qt6::Test
)
mvp_enable_warnings(mvp_diagnostics_tests)
add_test(NAME mvp_diagnostics COMMAND mvp_diagnostics_tests)

# 日志覆盖审计：零日志文件必须进入豁免清单，禁止裸 q* 和未知模块分类。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME mvp_logging_audit
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/logging_audit.py"
                --root "${CMAKE_CURRENT_SOURCE_DIR}" --strict)
    add_test(NAME mvp_logging_redaction_selftest
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/logging_audit.py"
                --self-test)
endif()

# 更新清单：版本号、HTTPS 限制、SHA-256 格式、镜像过滤和下载地址顺序
add_executable(mvp_update_tests tests/test_update.cpp)
target_link_libraries(mvp_update_tests PRIVATE
    mvp_core
    Qt6::Test
)
mvp_enable_warnings(mvp_update_tests)
add_test(NAME mvp_update COMMAND mvp_update_tests)

# 跨模块集成：真实 QNetworkAccessManager + 本地 QTcpServer，验证重定向头、
# 下载失败/超限、搜索超时中止、响应上限和日志脱敏。
add_executable(mvp_integration tests/test_integration.cpp)
target_link_libraries(mvp_integration PRIVATE
    mvp_core
    Qt6::Test
)
mvp_enable_warnings(mvp_integration)
add_test(NAME mvp_integration COMMAND mvp_integration)
set_tests_properties(mvp_integration PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# 存储层：真实文件读写、损坏备份、迁移/种子行为，全部隔离在临时 Data 目录
add_executable(mvp_storage_tests tests/test_storage.cpp)
target_link_libraries(mvp_storage_tests PRIVATE
    mvp_core
    Qt6::Test
)
mvp_enable_warnings(mvp_storage_tests)
add_test(NAME mvp_storage COMMAND mvp_storage_tests)

# 歌词控制器：真实 QWidget 环境，验证切歌后旧请求不会再回填歌词面板
add_executable(mvp_ui_tests
    tests/test_ui_logic.cpp
    src/ui/StatusPresenter.cpp
    src/ui/LyricsController.cpp
    src/ui/PlaylistController.cpp
    src/ui/VideoTreeView.cpp
    src/ui/SeekSlider.cpp
    src/ui/ListMetrics.cpp
    # 跑马灯委托：用例直接构造 QListView 验证长标题横向滚动。
    src/ui/MarqueeDelegate.cpp
    src/ui/PanelOverlayController.cpp
    src/ui/SettingsController.cpp
    # SettingsController::openDialog() 仍引用设置/源管理对话框；测试只验证音量逻辑，
    # 但链接期必须提供这些实现，否则整个 SettingsController 对象无法落地。
    src/ui/SettingsDialog.cpp
    src/ui/SettingsDialog.ui
    src/ui/UpdateSettingsWidget.cpp
    src/ui/ShortcutSettingsWidget.cpp
    src/ui/SourceManagerDialog.cpp
    src/ui/SourceManagerDialog.ui
    src/ui/SourceParserSettingsDialog.cpp
    src/ui/SourceParserSettingsDialog.ui
    src/ui/SourceProbeDialog.cpp
    src/ui/SourceProbeDialog.ui
    src/ui/SearchPanelController.cpp
    # 下载窗口分页回归直接构造 DownloadManagerDialog，链接期需要其实现
    # 和“缓存内容”页的 CacheCenterWidget。
    src/ui/DownloadManagerDialog.cpp
    src/ui/DownloadManagerDialog.ui
    src/ui/CacheCenterDialog.cpp
    # CacheCenterWidget 的导出动作调用 DownloadController::exportCacheEntry，
    # 链接期必须提供该实现。
    src/ui/DownloadController.cpp
    src/ui/ThemeManager.cpp
    src/ui/UiIcons.cpp
    src/ui/WindowChrome.cpp
    # 动感视图的渲染回归直接构造 MusicVisualWidget 并 grab 成图，
    # 链接期需要它的实现；频谱分析器已在 mvp_core 内。
    src/ui/MusicVisualWidget.cpp
    # 视频层圆角边框回归构造 VideoStage + VideoSurface（表面内部是 QVideoWidget）。
    src/ui/VideoStage.cpp
    src/ui/VideoSurface.cpp
)
target_link_libraries(mvp_ui_tests PRIVATE
    mvp_core
    Qt6::Test
    Qt6::Widgets
)
mvp_enable_warnings(mvp_ui_tests)
# 分层约定用例要扫 ui/ 源码，把仓库根目录以宏传给测试。
target_compile_definitions(mvp_ui_tests PRIVATE MVP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# 视频层用例要构造 VideoSurface，内部是 QVideoWidget，链接期必须带多媒体组件。
target_link_libraries(mvp_ui_tests PRIVATE Qt6::Multimedia Qt6::MultimediaWidgets)
add_test(NAME mvp_ui_logic COMMAND mvp_ui_tests)
set_tests_properties(mvp_ui_logic PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif() # BUILD_TESTING

# 主题样式表嵌入资源，ThemeManager 从 :/themes/<id>.qss 加载
# 主题已完全内置：这里列出的 QSS 是唯一来源，运行时不读 exe 旁任何主题文件。
set(MVP_THEME_QSS
    resources/themes/dark.qss
    resources/themes/amber.qss
    resources/themes/blue.qss
    resources/themes/pink.qss
)
qt_add_resources(MusicVideoPlayer "app_themes"
    PREFIX "/themes"
    BASE "resources/themes"
    FILES ${MVP_THEME_QSS}
)

# 测试进程也要能解析 :/themes/<id>.qss：主题改走内置资源后，测试二进制
# 没有这份 qrc 就一个主题都应用不了，主题相关用例会全部失败。
if(BUILD_TESTING)
    qt_add_resources(mvp_ui_tests "app_themes_test"
        PREFIX "/themes"
        BASE "resources/themes"
        FILES ${MVP_THEME_QSS}
    )
endif()

# 运行时窗口图标与启动页共用同一份 PNG，避免各处再画一个近似图标；
# check.png 是四套主题里 QCheckBox 选中态的对勾（QSS 用 url(:/icons/check.png) 引用），
# 项目不依赖 Qt Svg 组件，所以这里用位图而不是矢量图。
qt_add_resources(MusicVideoPlayer "app_icons"
    PREFIX "/icons"
    BASE "resources/icons"
    FILES
        resources/icons/app-icon.png
        resources/icons/check.png
)

# 探测词典的内置层：源码里的三张词表搬到这份 JSON，随程序编译进 qrc，
# 用户只能通过解析器配置面板追加自己的词，改不了、删不掉这份清单。
qt_add_resources(MusicVideoPlayer "app_probe_rules"
    PREFIX "/"
    BASE "resources"
    FILES resources/probe-rules.json
)
if(BUILD_TESTING)
    # 测试进程也要读到内置词表，否则 ProbeWords 只能走代码兜底分支，
    # 词表内容一改测试就测不到真实数据。
    qt_add_resources(mvp_tests "app_probe_rules_test"
        PREFIX "/"
        BASE "resources"
        FILES resources/probe-rules.json
    )
    qt_add_resources(mvp_ui_tests "app_probe_rules_ui_test"
        PREFIX "/"
        BASE "resources"
        FILES resources/probe-rules.json
    )
endif()

# 用户外观目录：自定义图标、说明文档。主题已完全内置进 qrc，
# 不再向程序目录复制 themes，避免旧版遗留的 json/qss 被误认为可自定义。
add_custom_command(TARGET MusicVideoPlayer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:MusicVideoPlayer>/resources/icons"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/ui-icons.json"
            "$<TARGET_FILE_DIR:MusicVideoPlayer>/resources/ui-icons.json"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/README.md"
            "$<TARGET_FILE_DIR:MusicVideoPlayer>/resources/README.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/docs/SPLRead.md"
            "$<TARGET_FILE_DIR:MusicVideoPlayer>/resources/SPLRead.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/app-icon.png"
            "$<TARGET_FILE_DIR:MusicVideoPlayer>/resources/icons/app-icon.png"
    COMMENT "复制用户外观目录 resources/ 到程序目录")

set_target_properties(MusicVideoPlayer PROPERTIES
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}
)

# ---------------------------------------------------------------- 内置 FFmpeg
# HLS 下载完成后无损转成 MP4 需要 ffmpeg.exe。发布包不依赖用户自行安装：
# 源仓库只保存 LGPL shared 压缩包，配置时解压到 build 缓存，构建后复制到程序目录
# ffmpeg/，安装时随发布包一起带入。GitHub 单文件 100MB 限制也由压缩包规避。
if(WIN32)
    set(MVP_FFMPEG_ARCHIVE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg/ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip")
    set(MVP_FFMPEG_CACHE "${CMAKE_BINARY_DIR}/ffmpeg_pkg")
    set(MVP_FFMPEG_ROOT
        "${MVP_FFMPEG_CACHE}/ffmpeg-n8.1-latest-win64-lgpl-shared-8.1")

    if(EXISTS "${MVP_FFMPEG_ARCHIVE}")
        if(NOT EXISTS "${MVP_FFMPEG_ROOT}/bin/ffmpeg.exe")
            message(STATUS "解压内置 FFmpeg 到 ${MVP_FFMPEG_CACHE}")
            file(ARCHIVE_EXTRACT
                INPUT "${MVP_FFMPEG_ARCHIVE}"
                DESTINATION "${MVP_FFMPEG_CACHE}")
        endif()

        if(EXISTS "${MVP_FFMPEG_ROOT}/bin/ffmpeg.exe")
            file(GLOB MVP_FFMPEG_RUNTIME
                "${MVP_FFMPEG_ROOT}/bin/ffmpeg.exe"
                "${MVP_FFMPEG_ROOT}/bin/*.dll")
            add_custom_command(TARGET MusicVideoPlayer POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory
                        "$<TARGET_FILE_DIR:MusicVideoPlayer>/ffmpeg"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        ${MVP_FFMPEG_RUNTIME}
                        "$<TARGET_FILE_DIR:MusicVideoPlayer>/ffmpeg"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${MVP_FFMPEG_ROOT}/LICENSE.txt"
                        "$<TARGET_FILE_DIR:MusicVideoPlayer>/ffmpeg/LICENSE.txt"
                COMMENT "复制内置 FFmpeg 到程序目录 ffmpeg/")

            # 安装时 ffmpeg 与主程序同目录层级，MediaRemux 按程序目录/ffmpeg 查找。
            install(DIRECTORY "${MVP_FFMPEG_ROOT}/bin/"
                DESTINATION "${CMAKE_INSTALL_BINDIR}/ffmpeg"
                FILES_MATCHING PATTERN "ffmpeg.exe" PATTERN "*.dll")
            install(FILES "${MVP_FFMPEG_ROOT}/LICENSE.txt"
                DESTINATION "${CMAKE_INSTALL_BINDIR}/ffmpeg")
        else()
            message(WARNING "内置 FFmpeg 压缩包存在但解压后未找到 bin/ffmpeg.exe")
        endif()
    else()
        message(WARNING
            "未找到 ${MVP_FFMPEG_ARCHIVE}，HLS 下载将无法自动转 MP4")
    endif()
endif()

# ---------------------------------------------------------------- 独立更新助手
# 原生 Win32，不链接 Qt：主程序退出后才能替换 Qt DLL/插件，也能替换自己。
enable_language(C)
add_executable(mvp_updater WIN32
    tools/updater/main.cpp
    third_party/miniz/miniz.c
    third_party/miniz/miniz_tdef.c
    third_party/miniz/miniz_tinfl.c
    third_party/miniz/miniz_zip.c
)
target_include_directories(mvp_updater PRIVATE third_party/miniz)
target_link_libraries(mvp_updater PRIVATE bcrypt shell32 comctl32)
# 更新助手从 Data/update 的临时副本运行；用 -static 把 C/C++ 运行库和
# winpthread 全部静态链接，发布包里无需再为它额外准备 MinGW DLL。
if(MINGW)
    target_link_options(mvp_updater PRIVATE -municode -static -static-libgcc -static-libstdc++)
endif()

# ---------------------------------------------------------------- 安装与部署
# 默认不安装回归测试程序。确实需要在开发机上一起安装时，
# 配置 -DMVP_INSTALL_TESTS=ON；发布构建默认保持 OFF。
option(MVP_INSTALL_TESTS "把 mvp_* 回归测试程序一并安装到发布目录（仅开发调试）" OFF)

include(GNUInstallDirs)
install(TARGETS MusicVideoPlayer source-probe-cli mvp_updater
    BUNDLE DESTINATION .
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
# 发布包随附 Qt/FFmpeg/miniz 的许可证文本；源码构建不会自动复制到构建目录。
install(DIRECTORY licenses DESTINATION .)
# 应用本体以 MIT 发布，许可证正文随包放在发布目录根下，与关于页文案对应。
install(FILES LICENSE DESTINATION .)

# 外观资源只随包分发图标与说明；主题完全内置在 exe 的 qrc 里，不再发 themes 目录。
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons"
    DESTINATION "${CMAKE_INSTALL_BINDIR}/resources"
    FILES_MATCHING PATTERN "app-icon.png")
install(FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/ui-icons.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/README.md"
    DESTINATION "${CMAKE_INSTALL_BINDIR}/resources")
# 外部解析器使用说明随包发布：搜索源管理界面的提示文案指向 resources/SPLRead.md，
# 用户不必再去仓库或网上找文档。
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/docs/SPLRead.md"
    DESTINATION "${CMAKE_INSTALL_BINDIR}/resources")

if(MVP_INSTALL_TESTS AND BUILD_TESTING)
    install(TARGETS mvp_tests mvp_integration mvp_storage_tests mvp_ui_tests mvp_update_tests
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif()

qt_generate_deploy_app_script(
    TARGET MusicVideoPlayer
    OUTPUT_SCRIPT deploy_script
    NO_UNSUPPORTED_PLATFORM_ERROR
)
install(SCRIPT ${deploy_script})

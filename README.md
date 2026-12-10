# MusicVideoPlayer（音乐影视播放器）

基于 Qt 6 Widgets / Multimedia 的 Windows 本地音乐与视频播放器，支持本地文件、配置化在线搜索、m3u8 播放、播放缓存、下载队列与 HLS 下载转 MP4。

## 功能概览

- 本地音乐 / 视频播放，音乐歌词解析与在线歌词缓存；本地影视支持整文件夹导入并折叠为多集剧集
- 音乐、视频分列表管理，视频条目跟随播放列表保存播放进度
- 配置驱动搜索源：HTTP JSON、maccms 网页源、本机外部解析器
- HLS 经本地回环代理播放，支持 Referer / Cookie、相对分片改写和深拖动预取
- 下载队列、暂停续传、退出时保留进度、并发上限与单任务体积上限
- HLS 下载完成后调用内置 FFmpeg 无损转 MP4
- 搜索播放缓存：音乐单文件、影视目录，可直接转为下载
- 深色 / 浅色 / 蓝色梦幻 / 粉色梦幻主题、自定义图标、真实像素字号、全屏自动隐藏控制条

## 环境

- Qt 6.10.1（MinGW 64-bit）
- CMake 3.21+
- C++17
- Windows 10/11

## 构建

```powershell
$env:PATH = 'D:\Qt\Tools\mingw1310_64\bin;D:\Qt\Tools\CMake_64\bin;D:\Qt\6.10.1\mingw_64\bin;' + $env:PATH
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
```

`build` 是可再生目录，清理项目时可以直接删除；下次重新执行上面的配置命令即可。

## 运行

```powershell
$env:PATH = 'D:\Qt\6.10.1\mingw_64\bin;' + $env:PATH
.\build\MusicVideoPlayer.exe
```

运行时必须能找到 Qt Multimedia 后端，否则视频会黑屏或提示缺少插件。构建时会把 `third_party/ffmpeg/` 里的 FFmpeg 解压并复制到程序目录 `ffmpeg/`；也可以通过 `MVP_FFMPEG_PATH` 指向自定义 `ffmpeg.exe`。

## 数据目录

用户数据只放在**程序根目录**（exe 所在目录）下的 `Data/`，不写系统用户数据目录：

- `Data/playlists.json`：音乐 / 视频播放列表；视频条目自带 `position`（毫秒）播放进度
- `Data/sources.json`：搜索源配置
- `Data/downloads.json`：下载队列与续传状态
- `Data/media-cache/`：播放缓存；音乐为单文件，影视按条目目录保存
- `Data/lyrics-cache/`：在线歌词缓存
- `resources/`：随包分发的外观目录；`resources/icons/` 自定义图标、`resources/themes/` 主题 QSS+JSON、`resources/README.md` 完整说明
- `log/MusicVideoPlayer.log`：运行日志，单文件超过 8 MB 轮转为 `.1`

程序目录不可写时，保存会直接失败并在界面提示，不会偷偷改写到 `QStandardPaths::AppDataLocation`。

测试专用：设置环境变量 `MVP_DATA_DIR` 可把数据目录指向临时路径，单元测试用它避免碰真实数据。

## 视频播放与 HLS

- 视频条目有多个播放地址时优先选择 MP4/FLV 直链，HLS 作为回退地址保留；下载同样使用优先地址。
- HLS 统一经 `StreamProxy` 本地回环代理，补 Referer/Cookie，并把 m3u8 里的相对分片改写成本地 token 地址。
- 分片请求先发 16 KB 探测 Range，再按 4 路 Range 拆分；上游忽略 Range、不返回 206 时自动回退单路透传。
- 深拖动时，代理按播放列表索引定位目标分片，预取 `targetIndex..targetIndex+9`，每片 4 路 Range、同时 4 片流水预取。预取窗口必须用播放列表索引，不能用文件名反推。
- 正常播放使用较小的顺序预取窗口；连续失败或预取超时会自动降并发、暂停预取，优先保证前台播放。
- 网络响应设统一上限：JSON 与外部解析器输出 2 MB、HTML 4 MB、HLS 播放列表 4 MB 且最多 1 万片。普通请求在接收过程中累计超过上限会立即中止，超限按失败处理并写日志。

## 下载

- 下载队列默认使用智能并发：按 CPU 核数与当前网络推荐路数，智能上限 4 路；用户可在设置中固定为 1–10 路。其余任务暂停排队，程序退出时活动任务转为暂停，下次启动自动续传。
- 半成品使用 `.mvpdownload`；同名最终文件、半成品或 HLS `.ts` 中间文件被占用时，自动改用 `(1)`、`(2)` 等后缀，避免互相覆盖。
- 默认下载目录是系统“下载”下的 `MusicVideoPlayer`，音乐、影视分别落到 `音乐`、`影视` 子目录，可在系统设置里修改根目录。
- 单个下载任务默认超过 8 GB 停止，可在设置里改为 2/4/8/16 GB；配置键允许 512 MB–64 GB。
- HLS 下载先合并分片，完成后调用内置 FFmpeg 无损转封装为 MP4；取消或删除任务时同步清理本任务自己的半成品，不碰同路径的其他任务文件。
- 下载完成后默认删除该条目的播放缓存与歌词缓存，避免同一内容在 `media-cache`、`lyrics-cache` 和下载目录各留一份；普通网络下载即使没有复用缓存，也会按条目身份补扫清理。可在系统设置关闭。缓存正被播放器占用时删除会失败，任务会保留清理标记并写入 `downloads.json`，由定时器重试，下次启动继续清理。

## 界面与字体

- 播放控制键固定在控制条中间；模式、全屏、设置、音量放在右侧。
- 播放键默认使用内置矢量图标，鼠标悬停显示文字说明；主题切换时图标按当前强调色重画。
- 用户自定义图标：把 `prev / play / pause / stop / next / mode-list / mode-single / mode-random / fullscreen / settings / volume` 等同名文件（支持 svg/png/ico/jpg/jpeg/webp/bmp）放到程序目录 `resources/icons/` 即可覆盖内置图标。
- 也可以用 `resources/ui-icons.json` 精确指定文件，相对路径按 exe 目录解析，例如 `{"play":"resources/icons/custom/play.png","pause":"resources/icons/custom/pause.png"}`。
- 主题支持用户自定义：`resources/themes/` 下每对 `xxx.json + xxx.qss` 就是一个主题，JSON 写明 id、显示名、QSS 文件名和自绘控件颜色；新增主题重开设置页即可在下拉框里看到，改 `dark.qss`/`blue.qss`/`light.qss`/`pink.qss` 可直接覆盖内置主题。字段格式、颜色写法与 QSS 注意点在 `resources/README.md`。
- 系统设置里的“字体大小”是真实像素字号：10/11/12/13/14/15/16/18/20 px，默认 13 px；配置文件允许 9–20 px。列表、设置页和音乐动感视图会一起调整。
- 系统设置已改为分页：`基本设置`（外观、窗口）、`播放与布局`（布局、播放与搜索、下载目录、缓存清理、快捷键）、`搜索源管理`、`更新`（检查更新、下载进度、更新说明、缓存清理）、`系统信息`。设置页不再使用双列自适应排版。
- 全屏窗口拥有自己的窗口级快捷键，和主窗共用同一套用户绑定；全屏时 `Space` 播放/暂停等快捷键仍可用，退出全屏后自动释放。

## 音乐动感视图

音乐页背景是纯 QPainter 绘制的舞台，不用模糊核、shader 或位图遮罩，任何 DPI 下都是同一张画面：

- 主光：核心在 (0.26w, 0.42h)，基准半径 0.520h；平均能量决定亮度与 7.5% 的半径涨落，另有独立呼吸相位（安静约 3.5s 一圈、满电平约 1.6s 一圈），鼓点起音再叠一次脉冲。
- 十道同心光圈：半径 0.30R 等距铺到 1.66R，alpha 由 82 递减到 8；全体与主光同频同相呼吸，涨缩幅度按绝对位移向外指数衰减（内圈约 4.9px、最外圈约 2.5px）；另有一道亮度浪峰每 5 个呼吸从核心滚到最外圈，浪峰圈同时加粗到约 2.5px；鼓点冲击按帧逐圈延迟 1~10 帧。
- 结构层：白核 + 三道内环 + 四条星芒，随能量与呼吸一起胀缩。
- 两段灯带：46 点随频谱电平离基线弹开，整段亮度跟随平均能量，下方带淡倒影。
- 浮尘：右上区域 16 颗细点缓慢上浮，补住删除副光球后的空场，初始分布每次启动随机生成。
- 歌名与歌词跟随设置页界面字号；歌名放不下时在标题块内跑马灯。
- 四套视觉主题（夜潮青紫、夜樱粉霓、深海薄荷、暮金琥珀）各配深色与浅色两张色表，都在 `resources/themes/` 里配置。

## 搜索源

`Data/sources.json` 是配置驱动的源列表：

- 预置源以 `Data/sources.json` 中的实际列表为准，包含网易云音乐、大米星球、Audius 音乐、ccMixter 音乐，以及 360、百度、豪华、红牛、最大、无尽、金鹰备用、量子备用等网页影视源；`itunes` 作为默认关闭的试听候选保留。Radio Browser 电台源已移除，旧配置中的 `radio_browser`、`radio_browser_bytag` 会在加载时自动清理；旧版 `web_studioslob`、`movie_example` 同样自动清理。
- `kind=config`：HTTP 接口，按 `itemsPath` / `fields` 取字段，可选 `detailUrl` 做二次解析
- `kind=builtin`：内置解析器（当前为 maccms 网页源）
- `kind=external`：调用本机外部程序，默认关闭，需要显式开启

搜索源管理只保留列表、新增、更新和外部解析器配置。新增/更新源时程序调用配置的解析器探测站点，只有解析器返回成功且用户确认后才回填列表。

外部解析器配置在独立的“外部解析器配置”对话框中维护，包括命令、参数模板和超时；源管理窗口只显示解析器摘要和一个配置按钮，避免把底层参数常驻在主界面上。解析器配置和源列表一样只改系统设置草稿，点系统设置“保存”才写盘，取消会一起丢弃。

- 命令：可执行文件路径，或相对于程序目录的文件名。默认 `source-probe-cli.exe`。
- 参数模板：默认 `--site {site} --type {type} --mode {mode}`。
- 超时：5000–600000 ms，默认 120000 ms；超时会结束当前站点探测并继续下一个站点。
- 占位符：`{site}` 站点 URL，`{url}` 是 `{site}` 的别名，`{type}` 为 `music` / `video`，`{mode}` 为 `add` / `update`。
- 环境变量：同时提供 `MVP_SOURCE_SITE`、`MVP_SOURCE_TYPE`、`MVP_SOURCE_MODE`，方便解析器从环境读取。
- 返回值：stdout 只输出一个 JSON 对象；成功时 `{"ok":true,"source":{...},"samples":[...],"attempts":[...]}`，失败时 `{"ok":false,"error":"原因"}`。
- 退出码：`0` 成功，`1` 探测失败，`2` 参数错误，`3` 解析器内部超时；程序还会按配置的外层超时兜底。主程序要求成功结果必须同时满足 `ok:true`、正常退出且退出码为 0，解析器打印完合法 JSON 后异常退出仍按失败处理。

自带 `source-probe-cli.exe` 作为默认解析器，保持无界面，只通过 stdout 返回 JSON。它继承原有站点探测规则，但不在主程序进程内运行，避免网页解析拖慢界面。

`SourceProbeDialog` 的“新增源”支持一行一个站点批量探测，最多 48 个；结果表逐行显示状态，成功行可勾选并直接修改源名称，失败行保留原因，允许部分成功。“更新所选”仍只接受一个成功结果，避免误覆盖其他源。

`tools/source-probe/` 是研发期的数据采集与规则验证脚本，不参与编译、安装或主程序运行：`collect_video_nodes.ps1` / `probe_video_nodes.ps1` 生成并验证影视站点候选，`collect_music_nodes.ps1` / `probe_music_nodes.ps1` 生成并验证音乐接口候选；结果只保存在 `docs/source-probe/`，不保存影片标题或播放地址。真正随程序发布的外部解析器源码在 `tools/source_probe_cli/main.cpp`。

```json
{ "ok": true, "source": { "id": "demo", "name": "示例源", "url": "https://example.com/search?q={keyword}", "itemsPath": "items", "fields": { "title": "title", "streamUrl": "url" } } }
```

每个源实际抓取条数由系统设置“搜索条数”控制（配置键 `search/limit`，默认 20，范围 1–100；设置界面提供 10/20/30/50）。搜索结果每页条数按搜索列表当前可见高度和实际行高动态计算，分页条右侧显示当前“每页 N 条”。

网页影视源在 `timeoutMs=0` 时按搜索条数自动放宽单源超时；`timeoutMs>0` 时配置型、网页型和外部源都按该值限时。

## 站点解析规则

静态正则只能抓到页面 HTML 里写死的地址。音乐门户（网易云、酷我、歌曲宝、QQ 音乐等）普遍是前端外壳，`<audio>` 是空标签，音频地址由前端按歌曲 id 请求自家接口现取现拼，页面上根本没有地址可抓。这类站必须按“站点规则”换一条接口请求。

规则是纯 JSON，由内置规则与用户规则两层组成：

- 内置规则编进程序（`resources/site-rules.json`，运行时从 `:/site-rules.json` 读）
- 用户规则放 `Data/site-rules.json`，文件不存在时只用内置规则；解析失败只在日志里报原因，不影响启动
- 两层按 `id` 合并，同 `id` 时用户规则覆盖内置规则，并在匹配顺序里提到最前，因此站点改版可以只改一个 JSON，不用重编译

解析流程：命中规则 → 按规则发接口请求 → 从响应里取媒体地址；规则没命中、接口失败或取不到地址时，自动退回原来的“抓页面 HTML”路径，并在失败原因里带上规则失败说明。

字段：

| 字段 | 说明 |
| --- | --- |
| `id` / `name` | 规则标识与展示名，同 `id` 覆盖 |
| `hosts` | 域名通配，`*.kuwo.cn` 匹配任意子域；也可写单个 `host` |
| `pathPattern` | 可选，匹配 `path?query` 的正则；捕获组供模板使用 |
| `request.method` | `GET`（默认）或 `POST` |
| `request.url` | 接口地址模板，相对地址按播放页站点补全 |
| `request.body` | POST 请求体模板 |
| `request.json` | `true` 时按 JSON 发送，默认表单 |
| `request.headers` | 该站要求的 Referer / Cookie 等，覆盖同名默认头 |
| `extract.path` | 响应 JSON 路径，支持 `a.b[0].c` |
| `extract.regex` | 或改成从响应文本取正则捕获组 1 |
| `allowAnyLink` | 接口给的是不带媒体后缀的流地址时放行 |

模板占位符：`{1}`…`{n}` 是路径正则的捕获组，命名组按组名取值（如 `{id}`），另有 `{page}` 页面地址、`{path}` 路径、`{query}` 查询串、`{host}` 域名。

```json
{
  "id": "netease-song",
  "name": "网易云音乐单曲",
  "hosts": ["music.163.com"],
  "pathPattern": "^/song\\?id=(\\d+)",
  "request": {
    "method": "GET",
    "url": "https://music.163.com/api/song/enhance/player/url?ids=%5B{1}%5D&br=320000",
    "headers": { "Referer": "https://music.163.com/", "Cookie": "MUSIC_U=..." }
  },
  "extract": { "path": "data[0].url" }
}
```

内置的网易云规则默认没有 Cookie，官方接口会返回 `url=null`（`code -110`），这道规则会失败并退回页面解析；把自己浏览器的 `MUSIC_U` 填进 `Cookie` 后即可取到可播地址。需要登录或带签名的站同理：能在规则里用 Cookie/请求头表达的就写规则，需要算签名的只能等后续插件形式。

日志分类为 `mvp.net.site`，装载条数、命中规则、接口失败原因都会写进日志，便于定位某条规则为什么没生效。

## 测试

```powershell
ctest --test-dir build --output-on-failure
```

- `mvp_core_logic`：时间格式、LRC、条目/源配置校验、URL 脱敏、HLS 分片与播放列表解析、缓存路径
- `mvp_integration`：本地 HTTP 服务、重定向密钥剥离、下载完整性、搜索超时/中止、响应上限
- `mvp_storage`：播放列表、视频进度持久化、搜索源、损坏文件备份、下载状态与路径冲突
- `mvp_ui_logic`：歌词切歌取消、进度条点击定位、动态每页条数、字体缩放、播放列表保存失败重试、系统设置分页、解析器配置回显、批量站点探测与名称回填

## 发布

发布构建不生成测试程序：

```powershell
cmake -S . -B build -DBUILD_TESTING=OFF
cmake --build build
cmake --install build --prefix release
```

- `BUILD_TESTING` 是 CMake/CTest 标准开关，设为 `OFF` 时 `mvp_tests`、`mvp_integration`、`mvp_storage_tests`、`mvp_ui_tests` 不会构建。
- `MVP_INSTALL_TESTS` 默认 `OFF`，即使开发构建里生成了测试程序，`cmake --install` 也不会把它们装进发布目录；只有显式设置 `-DMVP_INSTALL_TESTS=ON` 才会安装测试程序。
- 安装脚本会通过 `qt_generate_deploy_app_script` 部署 Qt 运行库，并把 FFmpeg 放到发布目录的 `bin/ffmpeg/`。
- `tools/release.ps1` 按版本分目录输出：`dist/<version>/latest.json`、`dist/<version>/files.json` 和 `dist/<version>/MusicVideoPlayer-<version>-win64.zip`，新版本不会覆盖上一版清单与安装包。

## 许可证

作者：龚治操（gong1-1989），© 2026。

应用本体原创代码以 MIT 许可证发布，完整条款见根目录 `LICENSE`。
随附的第三方组件遵循各自许可证：Qt 6（LGPL-3.0）、FFmpeg（LGPL-3.0）、
miniz（MIT），说明与文本见 `licenses/` 目录。

## 目录

```
src/app        程序入口、日志、单实例
src/audio      音频频谱分析
src/cache      播放缓存、歌词缓存、HLS 缓存
src/core       播放控制、播放列表模型与持久化
src/download   下载任务、队列、转封装
src/lyrics     歌词解析与服务
src/media      媒体条目与身份规则
src/net        HTTP、搜索源、搜索协调、源探测
src/settings   设置、快捷键、窗口预设
src/storage    数据目录解析
src/stream     m3u8 / 音频本地流转代理
src/ui         主窗、控制器与对话框
tests          单元与集成测试
resources      主题 QSS 与图标
docs           源探查规则与结果
tools          源探查脚本与外部解析器 CLI 源码
third_party    内置 FFmpeg 压缩包
```

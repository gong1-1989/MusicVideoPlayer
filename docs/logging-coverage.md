# 日志覆盖规范

本文档定义 MusicVideoPlayer 的日志覆盖标准、级别约定与审计规则。目标不是“给现有调用加宏”，而是让每个源文件都有明确归属，让关键行为路径可以只靠日志复原。

## 1. 四层覆盖标准

1. **文件层**：`src/**/*.cpp` 每个文件都必须二选一——要么至少有一条项目日志，要么进入 `docs/logging-exempt.txt` 并写明原因。不允许“悄悄没有日志”。
2. **行为层**：模块要回答六个问题：初始化、外部入口、状态迁移、外部 I/O、失败降级、清理退出。关键路径至少各有一条日志。
3. **语义层**：每条日志必须能独立回答“谁、对什么、结果如何”。禁止只写“开始”“失败”而不带对象或标识。
4. **审计层**：`tools/logging_audit.py` 纳入 CTest，任何新增零日志文件、裸 `q*` 输出、未注册分类都会让测试失败。

## 2. 级别约定

| 级别 | 使用场景 | 例子 |
| --- | --- | --- |
| 调试 | 高频细节、循环内状态、仅排障时需要 | 分片索引推进、单次重试 |
| 信息 | 用户可感知的正常流程与状态变化 | 开始播放、检查到新版本、缓存清理完成 |
| 警告 | 可恢复异常、降级、被拒绝的操作 | 回退到备用线路、跳过无效源、写盘失败 |
| 错误 | 功能失败但程序可继续 | 下载启动失败、解析器进程启动失败 |
| 致命 | 无法继续运行的错误 | 日志文件无法创建、核心初始化失败 |

约定：

- 正常路径用“信息”，不要用“错误”制造噪音。
- 能恢复的失败用“警告”，不要静默 `return`。
- 同一失败点只记录一次，避免上层与下层重复刷屏；下层记录原因，上层记录处理结果。
- 日志文案统一中文；第三方库原文通过 `[Qt 内部]` 等分类保留，不强行翻译。

## 3. 分类命名

分类使用 `mvp.<领域>[.<子领域>]`，必须在 `src/util/Logging.cpp` 的 `moduleForCategory()` 中有中文模块名，否则审计失败。

- `mvp.app`：程序启动与退出
- `mvp.player` / `mvp.playback`：播放内核与播放状态
- `mvp.store` / `mvp.playlist`：媒体库与列表模型
- `mvp.storage`：存储路径与目录
- `mvp.cache.*`：媒体缓存、歌词缓存、HLS 预加载迁移
- `mvp.linecenter.*`：多源线路状态存储与线路中心面板
- `mvp.stream`：流代理与 Range 服务
- `mvp.download.*`：下载调度、转封装、下载界面
- `mvp.net.*`：网络请求、页面解析、外部解析器
- `mvp.search` / `mvp.sources`：搜索与源管理；`mvp.sources.package` 记录配置包导入导出与脱敏
- `mvp.providers`：元数据/字幕 Provider 注册表
- `mvp.update.*`：检查、下载、安装、缓存
- `mvp.windows`：Windows 文件关联、全局媒体键、任务栏按钮与最近文件
- `mvp.ui.*`：设置、播放、搜索、下载、源管理等界面控制器

新增分类时同时更新映射表，否则启动后会落到 `[其他]`。

## 4. 豁免规则

满足以下全部条件才能豁免：

- 纯算法、纯数据结构或纯绘制组件；
- 没有外部 I/O、没有状态机、没有用户入口；
- 出错只会表现为返回值或绘制结果，调用方已有日志。

豁免写入 `docs/logging-exempt.txt`，格式为 `相对路径 | 原因`。豁免不是永久许可：一旦该文件新增 I/O、线程、定时器或用户入口，必须补日志并移出清单。

C 级纯函数/组件按失败代价分流：

- 解析失败、策略拒绝、回退分支会影响用户结果时，补 `调试` 级日志，并从豁免清单移除；例如 HLS 播放列表/缓存清单解析失败、网络策略拒绝本机/内网目标。
- 没有失败分支、只做计算或绘制的文件继续豁免，不为了“有日志”而给正常路径刷日志。
- 审计会反向检查：豁免路径必须存在，且不得与已有日志的文件重复列入。

## 5. 审计与验收

本地运行：

```powershell
python tools\logging_audit.py --root . --strict
python tools\logging_audit.py --self-test
```

CTest 中对应 `mvp_logging_audit`（`--strict`）和 `mvp_logging_redaction_selftest`。审计内容：

1. 每个 `.cpp` 是否已有日志或豁免；
2. 是否在 `Logging.cpp` 之外直接使用 `qDebug/qInfo/qWarning/qCritical/qFatal`、`qCDebug` 系列、`fprintf/std::cerr/std::cout`；
3. `MVP_LOG_*` 使用的分类变量是否有 `Q_LOGGING_CATEGORY` 声明，分类是否已在映射表注册；
4. 日志语句附近是否包含中文文案；
5. 豁免路径是否存在、是否重复、是否已有日志却仍留在豁免清单；
6. 日志是否直接输出完整 URL、令牌、密码、Authorization、Cookie、Bearer 凭据。

### 脱敏规则

- URL 必须经 `HttpClient::redactUrl()` 或 `originOnly()` 包装后才能写入日志；`url.toString()` / `toEncoded()` 直接输出会被审计拒绝。
- `redactUrl()` 的查询串默认全部打码，只保留 `page`、`limit`、`offset`、`format`、`ext`、`quality`、`lang`、`type`、`season`、`episode`、`sort`、`order` 等无凭据含义的键，避免 CDN 的 `skoid`、`sktid`、`jwt` 等不可枚举签名参数漏出。
- 允许只输出 URL 的 `.host()`、`.scheme()`、`.path()`、`.fileName()`、`.port()`、`.isValid()`、`.isEmpty()`，以及本地路径的 `.toLocalFile()`。
- 令牌允许 `token.left(N)` 且 `N <= 8` 的短前缀，用于把日志和请求对上；完整令牌、密码、Cookie、Authorization、apiKey、signature、session id 一律不得输出。
- 日志字面量中不得拼入 `Bearer <凭据>`。
- 自测覆盖 URL 原文、`redactUrl` 包装、短前缀、完整令牌、驼峰令牌、鉴权头、非 URL 的 `toString`、本地路径、驼峰 URL 变量、主机名访问器和 Bearer 字面量，防止规则本身回归。

验收要求：审计通过、全量 `ctest` 通过、启动后日志目录按会话生成文件且保留数量符合预期。

## 6. 新增代码检查单

- [ ] 新 `.cpp` 有日志或已豁免
- [ ] 初始化、入口、状态迁移、外部 I/O、失败降级、清理各有覆盖
- [ ] 使用已注册的 `mvp.*` 分类
- [ ] 日志带对象标识与结果，不泄露密钥、令牌、完整 URL 查询串
- [ ] URL 写入日志前已经 `redactUrl()` 或 `originOnly()` 包装，未直接 `toString()`
- [ ] 失败分支没有静默返回
- [ ] 运行 `python tools\logging_audit.py --root .` 通过

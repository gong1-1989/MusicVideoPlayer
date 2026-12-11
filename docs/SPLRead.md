# 外部解析器使用说明书（SPLRead）

> 适用版本：MusicVideoPlayer 1.1.x（对应提交 `3b66c4b`，2026-12-11）
> 适用对象：普通用户（想加站点）、站点维护者（想改词典）、二次开发者（想自己写解析器）

---

## 1. 它是什么，边界在哪

MusicVideoPlayer 的「搜索源」有三种 `kind`：

| kind | 含义 | 配置方式 |
|---|---|---|
| `builtin` | 程序内置的公开源（Internet Archive、Maccms 网页型等），走内置 `provider` | 随程序发布，界面里只能启停 |
| `config` | 通用 JSON/HTML 源：填 URL 模板、itemsPath、字段映射即可搜索 | 界面新建 / 导入配置包 |
| `external` | **外部解析器**：一个新进程替你完成搜索，主体是任意可执行文件 | 导入配置包（界面不提供编辑器） |

「外部解析器」在这个项目里承担两件事，**必须分清楚**：

1. **模型探测（最常用）**：给一个站点首页地址，判断它到底是影视站还是音乐站、它的搜索接口/搜索页在哪、字段叫什么，最后吐出**一条可直接用的搜索源配置**。这一步由内置的 `source-probe-cli.exe` 完成，主程序只负责开进程、解析 JSON、把结果塞进源列表。
2. **运行期搜索**：你自己的 `kind=external` 源被启用后，用户每次搜索都会**在本机执行你配的命令**，把结果读进列表。这一步跟探测无关，也不需要 `source-probe-cli`。

一句话：**探测 = 一次性把站点"翻译"成配置；external 搜索 = 每次搜索都现场执行一个命令。**

边界（不要期待它做的事）：

- 解析器必须是无界面命令行程序：读参数、往 stdout 写 JSON，不能弹窗、不能读键盘。
- 主程序不替你抓站点规则；探测不到就是探测不到，不会偷偷绕过。
- 外部解析器不接触你的账号密码。凭据类请求只允许发往你在源配置里写明的那个域名。

---

## 2. 三条链路怎么串起来

```
                    ┌───────────────────────────────┐
 站点地址 ─────────▶│ source-probe-cli.exe（子进程）│
（一行一个）        │  首页判型 → 试候选 → 试搜校验 │
                    └──────────────┬────────────────┘
                                   │ stdout: 一行 JSON
                                   ▼
                    ┌───────────────────────────────┐
                    │ SourceProbeDialog（批量窗口） │
                    │ 6 列表格 / 勾选 / 改名        │
                    └──────────────┬────────────────┘
                                   │ 确认使用
                                   ▼
                    ┌───────────────────────────────┐
                    │ 搜索源列表（kind=config 等）  │
                    │ 保存后立即参与搜索            │
                    └───────────────────────────────┘

 用户搜索 ──▶ SearchCoordinator ──┬─▶ 内置 provider（maccms_web / archive …）
                                 └─▶ ExternalSearchProvider ──▶ 你的命令（kind=external）
```

---

## 3. 五分钟上手

1. 打开「搜索源管理」，点 **外部解析器配置**，确认「解析器命令」是 `source-probe-cli.exe`（发布包与程序同目录）。
2. 回到搜索源管理，点 **新增源** → 打开「外部解析器探测」窗口。
3. 粘贴站点地址（一行一个，`https://` 可省），选「媒体类型」，点 **开始探测**。
4. 成功的行会自动勾选，「状态」列显示 `成功`，「搜索地址」列显示命中的模板；失败行保留原因。
5. 需要的话改「名称」列，点 **确认使用** → 回到源管理 → **保存**。

勾选并保存后，这个源立刻出现在搜索里；不需要重启程序。

---

## 4. 界面详解

### 4.1 外部解析器配置面板

入口：搜索源管理 → 工具提示「配置外部解析器命令、参数模板和单站点超时。」

三个输入项：

| 项 | 默认值 | 说明 |
|---|---|---|
| 解析器命令 | `source-probe-cli.exe` | 相对路径先按**程序所在目录**查找，找不到再交给系统 PATH；粘贴带引号的整段路径会被自动剥引号 |
| 参数模板 | `--site {site} --type {type} --mode {mode}` | 按空格切分，逐个 token 做占位符替换 |
| 单站点超时 | `120000` ms | 界面限制 5–600 秒；同时也是「一个站点最多等多久」的硬上限 |

可用的占位符（探测场景）：

| 占位符 | 替换成 | 示例 |
|---|---|---|
| `{site}` | 站点完整地址（已补 scheme） | `https://www.xiyilou.com/` |
| `{url}` | 同 `{site}`，兼容旧写法 | 同上 |
| `{type}` | `video` 或 `music` | 取自窗口里的「媒体类型」下拉 |
| `{mode}` | `add` 或 `update` | 新增窗口=`add`，更新窗口=`update` |

同时还会注入三个环境变量，方便脚本不解析参数也能拿到上下文：`MVP_SOURCE_SITE`、`MVP_SOURCE_TYPE`、`MVP_SOURCE_MODE`。

工作目录固定为程序目录（`applicationDirPath()`），所以脚本可以相对路径找同目录的配置、日志。

> 注意：**搜索场景的占位符是 `{keyword}` / `{limit}`，不是这套。** 两套占位符分别属于「探测」和「对外搜索」，不要混填。

### 4.2 面板下半部分：探测词典

面板不是只有三个输入框，下面还有六张卡片，决定了"什么样的页面算影视站/音乐站"：

| 卡片（标题带「N 条，启用 M」） | 作用 | 可编辑 |
|---|---|---|
| 试搜关联词 | 校验时真的拿这些词去站内搜一次；带「类型」列（`music` / `video` / `any`） | 是 |
| 音乐站特征词 | 首页正文命中即按"能听歌的站"处理；弱词要同组凑 2 个才算 | 是 |
| 搜索参数名 | `wd` / `kw` / `q` / `searchword` … 出现在表单或接口里才认作搜索框，用来排除翻页/分类/登录表单 | 是 |
| 影视站特征词 | 影视站的自我介绍（`maccms`、`苹果cms`、`播放` …），命中即只试影视接口 | 是 |
| 影视路径特征词 | 影视站的路由痕迹（`/index.php/vod/`、`vodsearch`、`/voddetail/` …） | 是 |
| 页面路径片段与站点覆盖（只读） | 详情/播放/线路号正则条数 + 12 个按域名覆盖的站点 | 否，纯展示 |

编辑规则：

- 表格列：`启用` / `词条` / `来源`（试搜关联词多一列`类型`）；`来源`显示"内置"或"自定义"。
- 取消勾选**内置**词 = 以 `disabledBuiltin` 记进用户层（内置层本身不动）；**自定义**词直接改为禁用。
- 右键表格：添加词条（试搜关联词可细分为音乐/影视/通用试搜词）、重命名、删除、启用/禁用。内置词不可重命名/删除。
- 点 **确定** 才落盘，落盘位置见第 9 节。

### 4.3 新增搜索源：批量探测窗口

窗口标题「外部解析器探测」，顶部一行提示说明了用法。要素：

| 位置 | 行为 |
|---|---|
| 大文本框 | 一行一个站点；多余空行忽略；**单次最多 48 个站点**，超出部分会在日志区提示「已忽略」 |
| 媒体类型 | 选「视频」或「音乐」。这是**提示**不是硬约束：探测会两种都试，识别结果与所选不同时会自动改写（类型列、源配置都跟着变） |
| 开始探测 | 启动批量任务，3 个并发槽（同时最多 3 个子进程） |
| 结果表 | 6 列：`选择` / `站点` / `名称` / `类型` / `状态` / `搜索地址·原因` |
| 解析器输出与失败详情 | 只读日志区，成功时贴出完整 source JSON + 试搜样例 + 探测记录；失败时贴出原因与原始输出 |
| 确认使用 | 把**勾选且配置有效**的行加入源列表（`enabled=true`、`builtin=false`） |
| 取消 | 丢弃本次结果 |

成功行的处理：状态写 `成功`、自动勾选、名称列变可编辑、搜索地址列填 `urlTemplate`。你若清空名称，保存时会退回用站点 host 当名字。

失败行的处理：状态列写原因（`失败：<原因>`），详情列给出更具体的一行；失败行**不会**被加进源列表，也不会自动取消你已有的勾选。

子进程本身起不来（命令错、缺 DLL）时整批立即收摊，提示「解析器启动失败：<命令>」，不会把 48 个站点各失败一遍。

单个站点输出超过 2 MB 会被判「解析器输出超限」，只废这一行，不影响其他行。

### 4.4 更新单个源

在列表里选中一个源 → 点 **重新探测**：窗口标题变成「更新搜索源：<名称>」，站点地址按该源 `url` 的 origin 预填（如 `https://host/`），模式为 `update`，只能勾选**一个**站点（勾多个会提示「更新一次只能选择一个站点」）。确认后覆盖该源配置，但**保留原来的 `id` 与启用状态**。

内置源（`builtin=true`）不可覆盖，点了会提示「内置源由程序维护，不能通过外部解析器覆盖。」

### 4.5 启用外部解析器源时的确认

`kind=external` 的源被勾选启用时，会弹一次确认：「启用后，搜索时会在本机执行这个源配置的外部命令。确认启用"<名称>"吗？」

这是刻意的：外部源等于在本机跑一段你（可能）从别人那里导入的代码。点「否」会立刻把勾选退回。

---

## 5. `source-probe-cli` 命令行手册

### 5.1 用法

```
source-probe-cli --site <url> [--type video|music] [--mode add|update]
```

三个选项都有短写：

| 选项 | 必填 | 默认 | 说明 |
|---|---|---|---|
| `-s, --site <url>` | 是 | — | 站点地址；不带 scheme 自动补 `https://`；只接受 http/https |
| `-t, --type <video\|music>` | 否 | `video` | 用户给的提示类型 |
| `-m, --mode <add\|update>` | 否 | `add` | 语义标记，原样透传给上层；内置 CLI 的探测行为不因它改变 |

### 5.2 退出码

| 退出码 | 含义 | stdout |
|---|---|---|
| `0` | 探测成功，拿到了可用配置 | `ok:true` + `source` |
| `1` | 探测失败（网络、判型、试搜都过不去） | `ok:false` + `error`，仍是一行合法 JSON |
| `2` | 参数错误（缺 `--site`、协议不是 http/https） | `ok:false` + `error` |
| `3` | 兜底超时（内部 110 秒看门狗） | `ok:false` + `error:"解析器探测超时"` |

**上层判定成功的条件是「正常退出 + 退出码 0 + stdout 是 JSON 对象 + `ok` 不为 false」**，四项同时满足。只看 `ok:true` 不算数：打印完 JSON 后崩掉、或脚本结尾 `return 1`，都会被判失败。

### 5.3 stdout 协议（探测结果）

stdout 只输出 **一行**紧凑 JSON，没有其他噪声。字段：

| 字段 | 类型 | 出现时机 | 说明 |
|---|---|---|---|
| `ok` | bool | 总是 | 是否成功 |
| `siteName` | string | 总是（失败时可能为空） | 站点标题（拿不到时用 host） |
| `mediaType` | `"video"` / `"music"` | 总是 | **识别后**的类型，可能和你传的 `--type` 不同 |
| `validationNote` | string | 总是（失败时为空） | 校验说明，如「两轮关键词校验通过」「三轮关键词校验通过」「网页型影视源试搜命中 N 条」「第二关键词请求失败，按首轮结果接受」「第三关键词仍无结果，仅首轮命中，建议手工确认」 |
| `error` | string | 失败 | 失败原因（可直接展示给用户） |
| `source` | object | 成功 | 源配置（`sourceConfigToJson(config, true)` 明文输出，字段见 6 节） |
| `samples` | string[] | 成功 | 试搜命中的前 5 条标题（给人看） |
| `attempts` | object[] | 总是 | 探测记录：`{url, status, note}`，status 0 表示没拿到 HTTP 状态 |

成功样例（值为示意，字段是协议）：

```json
{"ok":true,"siteName":"西一楼影视","mediaType":"video","validationNote":"两轮关键词校验通过",
 "source":{"id":"www-xiyilou-com","name":"西一楼影视","enabled":true,"builtin":false,
   "mediaType":"video","kind":"config","provider":"maccms_web","method":"GET",
   "url":"/index.php/vod/search.html?wd={keyword}","itemsPath":"",
   "fields":{"title":"title","streamUrl":"playUrl"},"streamKind":"episodes",
   "detailUrl":"/movie/{id}.html"},
 "samples":["庆余年 第二季","庆余年"],"attempts":[{"url":"https://www.xiyilou.com/","status":200,"note":"首页判型：影视"}]}
```

失败样例：

```json
{"ok":false,"mediaType":"video","error":"首页能打开，但 7 条候选路径全部 404：这个站很可能只有网页、没有采集接口，需要它的接口地址（形如 https://域名/api.php/provide/vod/）"}
```

### 5.4 手动跑一次（Windows PowerShell）

```powershell
& "D:\MusicVideoPlayer\source-probe-cli.exe" --site www.xiyilou.com --type video --mode add
$code = $LASTEXITCODE          # 0 / 1 / 2 / 3
$out  = & "D:\MusicVideoPlayer\source-probe-cli.exe" -s https://www.xiyilou.com -t video
$out | ConvertFrom-Json        # 直接看字段
```

排障时最有用的是 `attempts`：它按顺序记录了每个候选地址和结果，能一眼看出是"接口全 404"还是"接口通了但字段对不上"。

---

## 6. `source` 对象 = 源配置字段表

`source` 就是一份标准源配置，键名与「导出配置包」里的完全一致：

| 键 | 何时出现 | 说明 |
|---|---|---|
| `id` / `name` / `enabled` / `builtin` / `mediaType` | 总是 | 身份与类型；探测产出恒为 `enabled=true`、`builtin=false` |
| `kind` | 总是 | `config` / `builtin` / `external` |
| `provider` | 有内置 provider 时 | 如 `maccms_web`、`archive` |
| `command` / `arguments` | 仅 `external` | 搜索时执行的命令与参数模板 |
| `timeoutMs` | >0 时 | 单次搜索超时；缺省按 8000 ms |
| `method` / `url` | 总是 | `GET`/`POST` 与带 `{keyword}` `{limit}` 的地址模板 |
| `body` / `bodyIsJson` | POST 才有 | 请求体模板 |
| `headers` / `headersProtected` / `cookie` | 有则出现 | 请求头；敏感头单独列；cookie 可能以密文形式写出 |
| `itemsPath` | 总是 | 结果数组在 JSON 里的路径（空=根） |
| `fields` | 总是 | 字段映射：`title/artist/durationMs/streamUrl/lyricUrl/webUrl/posterUrl/year/area/genre/description`；值可以是 JSON 路径，`@` 前缀表示模板 |
| `latestUrl` / `randomUrl` | 可选 | "最新/随机"发现页 |
| `playlistDiscovery` / `playlistUrl` / `streamKind` | 可选 | 歌单/剧集发现；`streamKind` 为 `episodes` 时表示值是剧集列表而非单条直链 |
| `skipIf` | 可选 | 跳过条件表达式 |
| `detailUrl` / `detailItemsPath` / `detailFields` | 需要二次抓详情时 | 搜索结果只是目录页时，再抓详情页补字段 |

探测成功时这些字段是**算出来的**，不是抄的：`url` 来自真实试搜命中的模板，`fields` 来自真实响应里能取到值的路径，`streamKind` 来自观察到的数据形态。

---

## 7. 探测是怎么判定的

理解这段，才知道为什么某个站"上次能探、这次不行"。

### 7.1 首页判型（影视 / 音乐 / 都不是）

1. 抓首页（跟随重定向），同时判断：
   - **影视强特征**：vod 路由、`/voddetail/`、`maccms`、`播放`、`集数` 等影视词；弱词（`m3u8`、`在线观看`）单独命中不算，需同组凑 2 个。
   - **音乐强特征**：`音乐`、`歌单`、`专辑`、`歌手`、`曲库` 等；`mp3`、`audio` 是弱词，同样要凑 2 个。
2. **应用壳早退**：页面像是 App 下载页/落地页（只有"下载 App 立即体验"之类文案、没有搜索控件）时直接放弃，不浪费后面的候选预算——这类站绝大多数是宣传页，硬试只会得到 20 条误判。
3. 判不出型时按 `--type` 走，但会把另一种类型的候选也试一遍（`autoDetect`），按返回数据最终定性。

### 7.2 候选顺序（越靠前越"值钱"）

1. 你直接给的具体接口地址（带 `{keyword}` 或明显是搜索路径）；
2. 首页 HTML / 首页 JS bundle 里发现的搜索表单、`action`、写死的搜索路径、导航里的"搜索"页；
3. 内置路径表（`videoPaths` / `musicPaths`，10 / 11 条接口模板）；
4. 网页型兜底（见 7.5）；
5. 另一种类型的候选（自动识别时才跑）。

`resources/probe-rules.json` 里的 `sites` 段按域名覆盖：命中 host 时先试该站记录的真实入口，`detail`/`play` 片段排到全局片段之前。目前覆盖 12 个域名（如 `www.xiyilou.com` 先试 `/index.php/vod/search.html?wd={keyword}`，详情片段限 `/movie/\d+\.html`）。

### 7.3 时间预算（按候选条数自适应）

```
候选阶段预算 = 6000 ms 基础
            + 高价值候选 × 2500 ms
            + 内置路径表 × 1250 ms
再夹在 [下限, 60000 ms] 之间
下限：影视 24000 / 音乐 32000 / 自动识别 40000
网页型音乐兜底若还没跑，额外预留 12000 ms
```

单次请求超时 6 秒；候选太多时按"剩余预算 / 剩余候选"均分，但**每条不低于 2.5 秒**——慢站不能只给几百毫秒，那等于必然失败。

所以：站点越多、词表越长，单站点耗时越久，但整体不会超过 60 秒 + 兜底预留；同时界面层的「单站点超时」（默认 120 秒）是最后一道保险。

### 7.4 试搜校验（识别"假搜索"）

拿到一个候选接口后，用词典里的关键词真搜一遍，看结果是否**随关键词变化**：

- 影视：`电影` → `电视剧` → `庆余年`（三轮，任一轮有结果就通过；三轮都空则降级为"仅首轮命中"并提示手工确认）
- 音乐：`夜曲` → `love` → `hello`
- 两次结果标题几乎相同 → 判定「接口忽略关键词，只返回固定列表，不能作为搜索源」，直接放弃该候选。

这就是为什么有些"能返回 JSON、看起来很像接口"的地址探测会失败：它其实是个静态目录。

### 7.5 网页型兜底

**影视网页型**（`maccms_web`）：搜索入口按顺序试

1. 首页真实表单（`action` + 隐藏字段里的 `wd`）——这是最可靠的一招；
2. 语料里高频的搜索页模板（`/index.php/vod/search.html?wd=`、`/vodsearch/-------------.html?wd=`、伪静态 `/vodsearch/{keyword}.html`、`/search.html?wd=`、`/search/-------------.html?wd=`）；
3. 内置 6 条轻量策略。

命中后只做「轻量试搜」（8 秒），能取到标题即算可用，并据此反推 `detail`/`play` 正则片段、线路号捕获组（`videoSid`），生成 `provider=maccms_web` 的配置。

**音乐网页型**：先找搜索页（首页表单 / 同域 JS 里写死的路径 / 导航里的"搜索"页，导航页 6 秒超时），搜到结果再抓前 2 条详情页（整体 12 秒），**必须真的取到 http(s) 音频地址**才算成功——只命中标题不算。

### 7.6 常见失败文案 → 下一步

| 状态列提示（节选原文） | 实际含义 | 建议动作 |
|---|---|---|
| `候选接口连接失败（N 次）：首页也打不开，域名或网络不可达` | 域名失效、被墙、或本机网络不通 | 换域名 / 在能访问的环境再试 |
| `首页能打开，但 N 条候选路径全部 404` | 站点只有网页，没有采集接口 | 去站点手动搜一次，把真实搜索页地址补进 `sites` 段，或改用通用 `config` 源手填 |
| `站点拒绝程序访问（HTTP 401/403，命中 N 次）` | 有反爬 / 要 Referer / 要 UA | 该站不适合做公开源 |
| `音乐接口返回认证失败` / `音乐接口提示未授权或已到期` | Subsonic/Navidrome/Jellyfin 需要账号或 API key | 填带凭据的接口地址，别用公开 demo |
| `接口返回 XML（N 次）` | 老版采集接口 / Subsonic 默认 XML | 影视换 `/at/json/` 路径；音乐加 `f=json`；否则需自写解析器 |
| `接口返回"IP 未授权/已到期"` | 采集接口开了 IP 白名单 | 跳过，换有授权的域名 |
| `接口返回 JSON 但没有结果数组` / `有结果数组但猜不出字段` | 关键词参数名或字段名非常规 | 用 `config` 源手填 `url` 与 `fields` 更快 |
| `接口忽略关键词，只返回固定列表` | 静态目录伪装成搜索接口 | 放弃该地址，换下一个候选 |
| `首页是应用下载页/推广壳…` | 宣传页，没有任何音视频痕迹 | 放弃 |
| `已识别为网页型音乐站，但试搜没有拿到音频地址` | 只有搜索页，详情页拿不到直链 | 该站只能当"发现源"，不能当播放源 |
| `解析器输出超限` | 脚本输出 > 2 MB | 检查是否把整页 HTML 打到了 stdout |
| `解析器退出码 N` | 脚本异常 | 详情区看 stderr 尾部（最多保留 240 字符） |

这些文案不是随便写的分类，而是内部先统计失败种类（连接失败 / 404 / 401 / XML / 不是 JSON / 无数组 / 无字段），再按优先级只报**最有信息量的那一条**：比如下载壳优先于 404，401 优先于"全部 404"，避免把人往错误方向带。

---

## 8. 自己写一个解析器（`kind=external`）

### 8.1 怎么配

界面不提供 external 源的编辑器，标准做法是**配置包里写好后导入**（源管理 → 导入，导入时可选择「合并」或「替换」当前草稿）：

```json
{
  "version": 1,
  "name": "我的解析器",
  "exportedAt": "2026-12-11T12:00:00",
  "sources": [
    {
      "id": "my-parser-music",
      "name": "我的音乐解析器",
      "enabled": false,
      "builtin": false,
      "mediaType": "music",
      "kind": "external",
      "command": "my_parser.exe",
      "arguments": "--q {keyword} --n {limit} --json",
      "timeoutMs": 15000,
      "url": "https://my-site.example/"
    }
  ]
}
```

要点：

- `version` 只支持 `1`（缺省视为兼容）；文件上限 8 MB。
- 也可以直接给一个**源对象数组**（`[{...}]`），导入时会被包成 `sources`。
- `url` 不是给请求用的，而是**凭据作用域**：这个源的 cookie/敏感头只允许发往它的 origin。填你能负责的那个域名，别乱填。
- `enabled` 建议先写 `false`，在界面里勾选时走一次 4.5 的确认流程再启用。

导入后在列表里勾选启用（会有 4.5 的确认弹窗），保存即生效。

### 8.2 主程序怎么调你

| 项 | 规则 |
|---|---|
| 参数 | `QProcess::splitCommand(arguments)` 后逐个替换 `{keyword}`、`{limit}`；含空格的值需要自己加引号 |
| 工作目录 | 程序目录 |
| 通道 | stdout / stderr 分开收 |
| 超时 | `timeoutMs`（缺省 8000 ms，最低 1000 ms）；超时直接 `kill()`，报「解析器超时（N ms）」 |
| 输出上限 | stdout 2 MB、stderr 2 MB；超限立即判失败 |
| 成功条件 | 正常退出 **且** 退出码 0；否则报「解析器退出码 N：<stderr 尾部>」 |

### 8.3 输出协议

两种都接受：

```json
[ {"title":"…","streamUrl":"https://…","artist":"…"} ]
```

```json
{ "items":[ {"title":"…","streamUrl":"https://…"} ], "filtered": 3, "error": "" }
```

- 顶层对象里有 `error` 且没有 `items` → 直接当失败，把 `error` 展示给用户。
- 每条的字段：`streamUrl`（为空则退回 `url`）、`title`、`artist`、`webUrl`（相对地址以它为基准解析）、`lyricUrl`、`durationMs`。
- 条数按 `limit` 硬截断，多的直接丢。

### 8.4 会被丢掉的结果

- 缺 `title` 或既无 `streamUrl` 又无 `url`；
- 地址非法、或相对地址无法解析；
- `streamUrl`/`lyricUrl` 指向内网（公网源不得把播放/歌词地址指到局域网、回环、私有段）；
- 凭据越权：媒体地址是别家的域名——**凭据不会被带去**，请求按无凭据处理。

`filtered` 只是计数，用来告诉用户"我给了 20 条、被筛掉 3 条"。

### 8.5 最小实现（Python 3）

```python
#!/usr/bin/env python3
import json, sys

q = ""
n = 20
args = sys.argv[1:]
for i, a in enumerate(args):
    if a == "--q" and i + 1 < len(args):
        q = args[i + 1]
    if a == "--n" and i + 1 < len(args):
        n = int(args[i + 1])

# 这里换成真实的搜索请求；失败时把 error 写进 JSON 而不是抛异常
items = [{"title": f"示例 {q}", "streamUrl": "https://cdn.example.com/a.mp3",
          "webUrl": "https://my-site.example/", "artist": "demo"}]

print(json.dumps({"items": items[:n], "filtered": 0}, ensure_ascii=False))
sys.stdout.flush()
sys.exit(0 if items else 1)
```

要点：**只在最后 print 一次**（多打的调试信息会污染 JSON），全部用 UTF-8 输出，成功 `exit 0`，业务失败 `exit 1` 并把原因写进 `error`。

---

## 9. 词典与规则文件

### 9.1 两层结构

| 层 | 位置 | 谁能改 |
|---|---|---|
| 内置层 | 编译进程序的 `:/probe-rules.json`（源文件 `resources/probe-rules.json`） | 只能改代码后重新编译 |
| 用户层 | `<数据目录>/probe-words.json` | 界面里改，或直接编辑文件 |

数据目录 = 环境变量 `MVP_DATA_DIR`（测试/便携用）；未设置时是**程序目录下的 `Data/`**。

用户层只存"差异"：新增的词条、以及 `disabledBuiltin`（形如 `keyword:夜曲` 的 key 列表，表示内置词被用户关掉）。所以升级程序不会冲掉你的词。

### 9.2 内置规则 v3 的结构

| 段 | 内容 | 影响什么 |
|---|---|---|
| `version` | 当前 `3` | 版本标记 |
| `validateKeywords` | 5 条 `{text,type,note}`（音乐 2、影视 3） | 试搜校验用什么词 |
| `musicHomeWords` | 18 条，其中 9 条 `weak:true` | 音乐站判型 |
| `keywordFields` | 15 个参数名（`wd`、`kw`、`q`、`searchword`…） | 首页表单/JS 里认哪个参数是搜索词 |
| `videoHomeWords` | 13 条 | 影视站判型 |
| `videoPathWords` | 17 条（`m3u8` 为弱词） | 影视路径特征 |
| `pagePatterns.videoDetail` / `.videoPlay` / `.videoSid` | 14 / 6 / 5 条正则片段 | 详情页、播放页 href 识别；`videoSid` 必须有捕获组取线路号 |
| `videoPaths` / `musicPaths` | 10 / 11 条接口模板 | 候选接口（**会改变探测预算**） |
| `musicSearchGuesses` / `videoSearchGuesses` | 11 / 6 条搜索页模板 | 网页型兜底的猜测入口；影视第一条是语料 47/48 站真实在用的地址 |
| `sites` | 12 个域名的固定模板覆盖 | 命中 host 时优先使用，`verified` 记录复测日期 |

`weak` 的语义：单独命中不算数，必须同一组里凑够 **2 个不同弱词**，或任意 1 个强词命中。这是压掉"宣传页误判"的主要手段。

### 9.3 改词表的正确姿势

- 想加一个站点特征词 → 面板里右键新增，确定后写进用户层，立即生效（下一次探测开始）。
- 想禁用某个内置词 → 面板里取消勾选，写进 `disabledBuiltin`。
- 想改路径表 / 正则片段 → **必须改代码 + 重编译**；这些是只读层，界面只展示条数。
- 改词表前建议先看只读规则卡上的条数：`videoPaths` 条数直接决定单站点预算，盲目灌词会让每个站点探测都变慢。

---

## 10. 排障速查

| 现象 | 先查什么 |
|---|---|
| 点「新增源」直接提示缺少解析器 | 外部解析器配置里命令为空 |
| 整批失败「解析器启动失败」 | 命令路径错 / 缺 Qt 运行库；试着在命令行手动跑一次 |
| 某站一直「探测中…」到超时 | 站慢或候选多；把「单站点超时」调大，或减少该类型的路径词 |
| 成功但搜索没结果 | 配置里 `url` 是否带 `{keyword}`；在源管理里用该源搜一次，看日志区 `lcExternal` 记录 |
| 成功但播不了 | `streamUrl` 可能是网页播放页而非直链；`streamKind` 是否为 `episodes` 但字段给的是单条 |
| 中文乱码 | 站点是 GBK 页面；探测侧已做编码回退，自己写解析器时请显式按响应头/内容猜编码并统一输出 UTF-8 |
| 输出不是 JSON | 脚本里 print 了别的东西；或首行是 BOM/日志 |

日志里相关的分类关键字：`lcProbe`（探测过程）、`lcProbeWords`（词典加载）、`lcSourceProbeDialog`（批量窗口）、`lcSourceManagerDialog`（源管理）、`lcExternal`（外部搜索）。系统信息页可导出诊断包，会把最近的日志一起打进去。

---

## 11. 相关文件与文档

| 用途 | 路径 |
|---|---|
| 解析器源码 | `tools/source_probe_cli/main.cpp` |
| 探测内核 | `src/net/SourceProbe.cpp` / `.h` |
| 词典读取 | `src/net/ProbeWords.cpp` / `.h` |
| 外部搜索调用 | `src/net/ExternalSearchProvider.cpp` / `.h` |
| 批量窗口 | `src/ui/SourceProbeDialog.cpp` / `.ui` |
| 解析器配置面板 | `src/ui/SourceParserSettingsDialog.cpp` / `.ui` |
| 内置规则 | `resources/probe-rules.json` |
| 规则表（更细的逐条说明） | `docs/source-probe/探查规则表.md` |
| 音乐/影视语料报告 | `docs/source-probe/MUSIC-NODE-REPORT.md`、`VIDEO-NODE-REPORT.md` |

---

## 附：一句话备忘

- 探测默认命令 `source-probe-cli.exe`，参数 `--site {site} --type {type} --mode {mode}`，单站点超时默认 120 秒。
- 退出码 `0/1/2/3`：成功 / 探测失败 / 参数错 / 兜底超时。
- 成功必须「正常退出 + 0 + JSON 对象 + `ok≠false`」四项齐全。
- 搜索侧占位符是 `{keyword}` `{limit}`，超时默认 8 秒，stdout 上限 2 MB。
- 词表改用户层（`Data/probe-words.json`），路径表和正则改代码。

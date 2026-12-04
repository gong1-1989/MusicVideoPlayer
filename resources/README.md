# resources 目录说明（可自定义外观）

这个目录随发布包一起分发，放在 `MusicVideoPlayer.exe` 同级的 `resources/` 下。程序启动时读取这里的图标和主题配置；改完不需要重新安装，重启程序（主题可只重开设置页）即可生效。

```
MusicVideoPlayer.exe
resources/
├─ README.md          本说明
├─ ui-icons.json      图标路径映射（可选）
├─ icons/             自定义播放/界面图标
└─ themes/            主题：*.json 元数据 + *.qss 样式
   ├─ dark.json
   ├─ dark.qss
   ├─ blue.json
   ├─ blue.qss
   ├─ light.json
   ├─ light.qss
   ├─ pink.json
   └─ pink.qss
```

## 一、自定义图标

支持覆盖的内置图标名：

`play`、`pause`、`stop`、`prev`、`next`、`seek-back`、`seek-forward`、
`mode-list`、`mode-single`、`mode-random`、`fullscreen`、`fullscreen-exit`、
`settings`、`volume`、`search`、`cancel`、`page-prev`、`page-next`、`downloads`

两种用法，任选其一：

1. **同名文件直接放进去**：把图片命名为 `play.png`、`settings.svg` 等，放进 `resources/icons/`。支持的格式按优先级为 `svg`、`png`、`ico`、`jpg`、`jpeg`、`webp`、`bmp`（同名多种格式时优先 svg）。
2. **用 JSON 精确指定**：编辑 `resources/ui-icons.json`，键是图标名，值是相对 exe 目录的路径（也可以写绝对路径）：

```json
{
  "play": "resources/icons/my-play.png",
  "pause": "resources/icons/my-pause.png",
  "settings": "D:/icons/gear.svg"
}
```

查找顺序是：`ui-icons.json` 里配置且文件存在 → `resources/icons/` 下的同名文件 → 内置矢量图标。配置写错、文件不存在、JSON 语法错误都只会回落到内置图标，不会导致程序无法启动。

注意：外部图片按原图显示，不会跟着主题强调色重新上色；想要“换主题变色”，请使用内置图标或准备深浅两套图片后改 JSON。建议使用正方形、带透明通道的 PNG/SVG，显示尺寸约 20–24 px，提供 64 px 或更大的原图更清晰。

## 二、自定义主题

内置提供四套主题：深色梦幻、蓝色梦幻、轻快明亮梦幻、粉色梦幻。一个主题由一对文件组成，都放在 `resources/themes/`：

- `xxx.json`：主题元数据（必填 id、显示名、QSS 文件名、自绘控件用的颜色）
- `xxx.qss`：Qt 样式表，决定大部分控件的外观

### JSON 字段

```json
{
  "id": "ocean",
  "name": "深海蓝",
  "qss": "ocean.qss",
  "fadeColor": "#0B1B2B",
  "accentColor": "#38D6FF",
  "stageBorder": "#3C38D6FF"
}
```

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| `id` | 是 | 主题唯一标识，只能包含字母、数字、`_`、`-`，最长 32 字符；保存到配置后按它恢复 |
| `name` | 否 | 设置页下拉框里的显示名，缺省用 id |
| `qss` | 否 | 同目录下的 QSS 文件名，缺省为 `<id>.qss`；只允许相对文件名，不能写绝对路径或 `..` |
| `fadeColor` | 否 | 歌词面板渐隐/面板底色，自绘控件用 |
| `accentColor` | 否 | 强调色（当前歌词行、进度高亮等） |
| `stageBorder` | 否 | 视频舞台描边色 |

颜色写法为 `#RRGGBB` 或 `#AARRGGBB`（**透明度在前**，例如 `#3C78AAEB` 表示 alpha=0x3C）。缺省或写错时回落到深色主题的默认值。

### 新增一个主题

1. 复制 `dark.qss` 为 `ocean.qss`，按需改颜色、圆角、边框。
2. 复制 `dark.json` 为 `ocean.json`，把 `id` 改成 `ocean`、`name` 改成想要的名字、`qss` 改成 `ocean.qss`，并同步三个颜色。
3. 打开“系统设置 → 基本设置 → 外观”，下拉框里会出现“深海蓝”；选中并保存即可。新放进去的主题不需要重启。

### 覆盖内置主题

`dark.json` / `blue.json` / `light.json` / `pink.json` 与同名 QSS 就在这个目录里，直接改对应 `.qss` 就能改内置主题；同 id 的用户 JSON 会覆盖内置元数据，QSS 文件存在时连样式一起覆盖。若把 QSS 删掉，程序会自动回落到 exe 内置的样式，不会白屏。

### 写 QSS 的注意点

- 主题基准字号是 13 px；程序会把所有 `font-size: Npx` 按用户选择的字号整体平移，所以请用 px 写字号，不要写 `pt`，也不要指望 `em` 被缩放。
- 下拉框弹层（`QComboBoxPrivateContainer`）在部分平台上不受全局 QSS 控制，程序会按 `fadeColor` 的明暗自动补弹层配色；自定义主题请让 `fadeColor` 的明暗与 QSS 整体风格一致，否则弹层可能和面板不搭。
- 自绘部分（视频圆角、歌词渐隐、舞台描边）不是 QSS 能控制的，必须同时改 JSON 里的三个颜色。
- 控件对象名（`#settingsCard`、`QDialog#SourceManagerDialog` 等）与现有 QSS 保持一致即可复用；新增选择器写错不会报错，只是不生效，可对照 `log/MusicVideoPlayer.log` 排查。
- 建议保留 `QToolTip`、`QMenu`、`QComboBox QAbstractItemView` 等基础段落，避免出现白底白字。

改完 QSS 若界面没有变化，先确认改的是 exe 同级 `resources/themes/` 下的文件（不是源码仓库里的），再重开设置页或重启程序。

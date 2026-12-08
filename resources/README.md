# resources 目录说明（可自定义图标）

这个目录随发布包一起分发，放在 `MusicVideoPlayer.exe` 同级的 `resources/` 下。程序启动时只读取这里的图标配置，改完不需要重新安装，重启程序即可生效。

```
MusicVideoPlayer.exe
resources/
├─ README.md          本说明
├─ ui-icons.json      图标路径映射（可选）
└─ icons/             自定义播放/界面图标
```

> 主题不在这里。四套主题（深色·夜潮青紫、深色·暮金琥珀、浅色·冰川蓝、浅色·樱粉）的样式表全部编译进 exe 资源，程序不读取任何外部主题文件，`resources/themes/` 下的 json/qss 放进去也不会生效。旧版本升级遗留的该目录可以直接删除。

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

## 二、主题（已改为完全内置）

- 可选主题固定为四套，全部来自 exe 内置资源；程序启动和打开设置页时都不会扫描磁盘上的主题文件。
- 设置页“系统设置 → 基本设置 → 外观”里的下拉框只列出这四套；保存的是主题 id，主题被裁撤时会自动回落到“深色·夜潮青紫”。
- 界面字号仍可调（9–20 px），程序会把内置 QSS 里的 `font-size` 按 13 px 基准整体平移。

改主题样式需要改源码仓库的 `resources/themes/*.qss` 后重新编译，不再支持改 exe 旁的 QSS 生效。

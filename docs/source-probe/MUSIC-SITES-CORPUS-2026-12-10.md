# 网页音乐站点语料判定报告（10 轮 / 2026-12-10）

本报告由 `parser-corpus/` 下 10 个 `roundNN.json` 聚合而成，只保留还能当音乐源用的站（可搜可播可下、仅试听、电台/播客），以及有决策价值的复核结论；完全不可用站的逐站探测数据不入表，原始 JSON 仍留在 `parser-corpus/`。

## 0. 口径与统计

- 采集方式：按域名池逐站抓首页，再从首页抽 2–3 个可能是“听歌/分类/播放”的页面；每页用静态正则找音频/视频后缀链接，判 `ok`（取到媒体地址）、`rule_gap`（有音频痕迹但正则没取到）、`js_or_api`（页面无可取地址、由前端请求接口）、`dead`（打不开/非 HTML）。
- 轮次：10 轮，每轮 40 个域名；第 6 轮只跑到 22 个。合计 382 个唯一域名。
- “ok”只表示该页存在媒体后缀链接，不代表是音乐、也不代表可播；真正成源还要过 `verifyMedia`（`Range: bytes=0-0` 真请求、非 html/text）。

| 指标 | 值 |
| --- | --- |
| 域名总数（去重） | 382 |
| 首页判定：ok / rule_gap / js_or_api / dead | 28 / 5 / 209 / 140 |
| 抽样页判定合计：ok / rule_gap / js_or_api / dead | 22 / 18 / 175 / 33 |
| 出现过 ok 的域名 | 38 |
| 其中真正可搜可播可下 | 5 |
| 仅试听 | 2 |
| 电台/播客流 | 11 |
| 误判（视频/控件/环境音，已剔除不入表） | 20 |
| 网页型（js_or_api）域名 | 221 |
| 正则缺口（rule_gap）域名 | 9 |
| 首页打不开（dead，已剔除不入表） | 139 |

## 1. 可搜可播可下（5）

这批是 382 个域名里唯一能直接当“搜—播—下”音乐源的。

| 域名 | 轮次 | 命中页 | 命中地址 | 后缀 | 说明 |
| --- | --- | --- | --- | --- | --- |
| 5nd.com | 1 | https://www.5nd.com/ting/590852.html | `https://www.5nd.com/ting/2014/2014-12-29/65396/1.mp3` | mp3 | 歌曲页静态 mp3 直链；搜索只能靠站内表单，无公开 API |
| ccmixter.org | 8 | https://ccmixter.org | `https://ccmixter.org/content/rewob/rewob_-_Close_to_You.mp3` | mp3 | 完整曲目 mp3，已内置为种子源 |
| ccmixter.org | 8 | http://ccmixter.org/playlist/browse/17578 | `https://ccmixter.org/content/snowflake/snowflake_-_One_Sound.mp3` | mp3 | 完整曲目 mp3，已内置为种子源 |
| hearthis.at | 8 | https://hearthis.at | `https://hearthis.app/leluma/clls-vol-122/stream.mp3?s=ILs&amp;t=1796889527&amp;c=1796932727.0.7b8621d19730.122` | mp3 | `stream.mp3` 带签名参数，可播；搜索走站点接口 |
| opengameart.org | 8 | https://opengameart.org | `https://opengameart.org/sites/default/files/gamemenumix.ogg` | ogg | ogg 素材直链，可下；分类目录，无关键词搜索 |
| www.5nd.com | 4 | https://www.5nd.com/ting/590852.html | `https://www.5nd.com/ting/2014/2014-12-29/65396/1.mp3` | mp3 | 同上（www 与裸域重复计数） |

## 2. 仅试听/预览（2）

| 域名 | 轮次 | 命中地址 | 后缀 | 说明 |
| --- | --- | --- | --- | --- |
| 8notes.com | 8 | `https://www.8notes.com/all/playalong/lazy_song_jam_prev.mp3` | mp3 | `playalong/*_prev.mp3` 试听片段，非完整曲目 |
| freesound.org | 8 | `https://cdn.freesound.org/previews/885/885378_12880153-lq.mp3` | mp3 | `previews/...-lq.mp3` 低码率预览；正式下载要登录 + API key |
| freesound.org | 8 | `https://freesound.orghttps://cdn.freesound.org/previews/885/885378_12880153-lq.mp3` | mp3 | `previews/...-lq.mp3` 低码率预览；正式下载要登录 + API key |

## 3. 电台·直播流（10）

可听，但没有“搜曲目—给单曲地址—下载”的链路；在应用里只能作为电台类源，`streamScope` 属于 radio。

| 域名 | 轮次 | 命中地址 | 后缀 | 说明 |
| --- | --- | --- | --- | --- |
| bfm.ru | 8 | `https://bfm.hostingradio.ru/bfm256.mp3?radiostatistica=bfmru` | mp3 | `bfm.hostingradio.ru` 常流 |
| controradio.it | 9 | `https://stream.controradio.it/live/3254ba6e7d5481910173497780d3a60d.m3u8` | m3u8 | HLS 直播 |
| controradio.it | 9 | `https://www.controradio.it/podcast-download/323418/verita-e-giustizia-per-mario-paciolla-con-amnesty-allisolot` | mp3 | HLS 直播 |
| dir.xiph.org | 2 | `http://radio.latina.red:8000/radiosalomon.mp3` | mp3 | Icecast 目录，直取某台 mp3 流 |
| dir.xiph.org | 2 | `http://as.fm1.be:8000/vlar1.mp3` | mp3 | Icecast 目录，直取某台 mp3 流 |
| kexp.org | 8 | `https://traffic.omny.fm/d/clips/bad5d079-8dcb-4630-8770-aa090049131d/18f3a48e-1c64-43e8-96e9-aa40002038ee/639a` | mp3 | Omny 播客剪辑 mp3 |
| kexp.org | 8 | `https://traffic.omny.fm/d/clips/bad5d079-8dcb-4630-8770-aa090049131d/a2fef771-a0d2-4da9-af08-b150016da91e/4f20` | mp3 | Omny 播客剪辑 mp3 |
| ondacast.com | 5 | `https://edge.iono.fm/xice/jacarandafm_live_medium.aac` | aac | iono.fm aac 常流 |
| ondacast.com | 5 | `https://playerservices.streamtheworld.com/api/livestream-redirect/BLUE_FM_100_7.mp3` | mp3 | iono.fm aac 常流 |
| onlineradiobox.com | 9 | `https://radio.chinesemusicworld.com/chinesemusic.ogg?_=1` | ogg | ogg 常流 |
| radio365.net | 10 | `https://radio365.net/programs/archive/music/230910-damedx-vol56.m4a` | m4a | 节目存档 m4a |
| thecurrent.org | 8 | `https://hls.stream.publicradio.org/current-hls/playlist.m3u8,https://current.stream.publicradio.org/current.aa` | m3u8 | HLS 播放列表 |
| thecurrent.org | 8 | `https://hls.stream.publicradio.org/current-hls/playlist.m3u8,https://current.stream.publicradio.org/current.aa` | m3u8 | HLS 播放列表 |
| tunein.com | 2 | `https://cdn-cms.tunein.com/switch/TuneIn_Switch_Intro_Short.mp3` | mp3 | 首页命中是 TuneIn 宣传介绍音，不是电台内容 |
| tunein.com | 2 | `https://cdn-cms.tunein.com/switch/TuneIn_Switch_Intro_Short.mp3` | mp3 | 首页命中是 TuneIn 宣传介绍音，不是电台内容 |
| wfmu.org | 8 | `http://stream0.wfmu.org/freeform-high.aac` | aac | `stream0.wfmu.org` aac 常流 |

## 3.1 播客（1）

| 域名 | 轮次 | 命中地址 | 后缀 | 说明 |
| --- | --- | --- | --- | --- |
| podcasts.apple.com | 2 | `https://play.itunes.apple.com/WebObjects/MZPlay.woa/podcast/hls/playlist.m3u8?cc=CN&a=1000716657735&id=1151443` | m3u8 | Apple Podcasts 播放列表，属播客集 |

> 已按“完全不可用站不入表”的要求剔除两类：首页打不开的 139 个、误判的 20 个（宣传视频 / 上传控件后缀串 / 环境音 / 词典示范音）。原始探测数据仍保存在 `parser-corpus/round*.json`，本文档不再逐站列出。

## 4. 网页型站点（js_or_api，221 个）

这 221 个域名首页能打开但没有静态媒体地址，地址全部由前端请求自家接口后拼出，现行通用探测与正则都取不到，属“当前完全不可用”。逐站原始判定（抓取页数、页判定分布、iframe/atob/音频痕迹）保留在 `parser-corpus/round*.json`，本文档不再展开。

## 5. 正则缺口（rule_gap，9 个域名）

这 9 个站当时的判定是“页面有音频痕迹、正则没抓到完整地址”。复核后确认痕迹来自 JS 字符串、运行时拼接或文档示例，页面里根本没有地址（第 8 节），因此不再作为待修项；这里只保留当时的命中页与片段作为证据。

| 域名 | 轮次 | 页面 | 页面判定 | 音频痕迹 | 片段 |
| --- | --- | --- | --- | --- | --- |
| asoftmurmur.com | 3 | 首页 `https://asoftmurmur.com` | rule_gap | - | lassName:"mp4 "+this.props.sound.key,src:"".concat(Te(this.props.sound |
| bfm.ru | 8 | 首页 `https://www.bfm.ru/` | rule_gap | - | on class="bfm_city__item" data-key="yar">Ярославль</button></div></div |
| bfm.ru | 8 | 抽样页 `https://www.bfm.ru/podcast` | rule_gap | - | on class="bfm_city__item" data-key="yar">Ярославль</button></div></div |
| gequbao.com | 1 | 抽样页 `https://www.gequbao.com/music/61415409` | rule_gap | mp3 |  </div> <span class="form-control bg-light nowrap-hidden"> 人生路漫漫-白小白.m |
| gequbao.com | 1 | 抽样页 `https://www.gequbao.com/music/293155` | rule_gap | mp3 |  </div> <span class="form-control bg-light nowrap-hidden"> 溜溜的情歌-凤凰传奇. |
| gequbao.com | 1 | 抽样页 `https://www.gequbao.com/music/67674257` | rule_gap | mp3 | </div> <span class="form-control bg-light nowrap-hidden"> 大梦归 落霜飞 (粤语版 |
| hearthis.at | 8 | 抽样页 `https://hearthis.at/categories/songwriter/` | rule_gap | - | Copyright Compliance Service by ACRCloud</a> </div> </div> </div> <aud |
| hearthis.at | 8 | 抽样页 `https://hearthis.at/categories/audiobook/` | rule_gap | - | Copyright Compliance Service by ACRCloud</a> </div> </div> </div> <aud |
| hearthis.at | 8 | 抽样页 `https://hearthis.at/categories/podcast/` | rule_gap | - | Copyright Compliance Service by ACRCloud</a> </div> </div> </div> <aud |
| kuwo.cn | 4 | 首页 `https://kuwo.cn` | rule_gap | - | k-active" data-v-04c085b4>发现音乐</a>，添加自己喜欢的歌曲吧~ </p></div></div></div>< |
| kuwo.cn | 4 | 抽样页 `https://www.kuwo.cn/playlist_detail/1082685104` | rule_gap | - | k-active" data-v-04c085b4>发现音乐</a>，添加自己喜欢的歌曲吧~ </p></div></div></div>< |
| kuwo.cn | 4 | 抽样页 `https://www.kuwo.cn/album_detail/100227313` | rule_gap | - | k-active" data-v-04c085b4>发现音乐</a>，添加自己喜欢的歌曲吧~ </p></div></div></div>< |
| plyr.io | 3 | 抽样页 `https://videojs.org/?utm_source=plyr` | rule_gap | ts | sList.toggle("dark", isDark); // Accent and dark tone ride the same pr |
| plyr.io | 3 | 抽样页 `https://videojs.org/docs/framework/html/guides/migrate-from-plyr?utm_s` | rule_gap | m3u8,mp4,mpd,ts | sList.toggle("dark", isDark); // Accent and dark tone ride the same pr |
| plyr.io | 3 | 抽样页 `https://videojs.org/help` | rule_gap | mp4,ts | sList.toggle("dark", isDark); // Accent and dark tone ride the same pr |
| videojs.com | 3 | 首页 `https://videojs.org/` | rule_gap | - | sList.toggle("dark", isDark); // Accent and dark tone ride the same pr |
| videojs.com | 3 | 抽样页 `https://videojs.org/` | rule_gap | ts | sList.toggle("dark", isDark); // Accent and dark tone ride the same pr |
| www.kuwo.cn | 1 | 首页 `https://www.kuwo.cn` | rule_gap | - | k-active" data-v-04c085b4>发现音乐</a>，添加自己喜欢的歌曲吧~ </p></div></div></div>< |
| www.kuwo.cn | 1 | 抽样页 `https://www.kuwo.cn/playlist_detail/1082685104` | rule_gap | - | k-active" data-v-04c085b4>发现音乐</a>，添加自己喜欢的歌曲吧~ </p></div></div></div>< |
| www.kuwo.cn | 1 | 抽样页 `https://www.kuwo.cn/album_detail/100227313` | rule_gap | - | k-active" data-v-04c085b4>发现音乐</a>，添加自己喜欢的歌曲吧~ </p></div></div></div>< |
| www.nts.live | 2 | 抽样页 `https://www.nts.live/radio` | rule_gap | - | react-root"><div id="react-content" class=""><div class="snackbar snac |
| www.nts.live | 2 | 抽样页 `https://www.nts.live/podcasts` | rule_gap | - | react-root"><div id="react-content" class=""><div class="snackbar snac |
| www.nts.live | 2 | 抽样页 `https://www.nts.live/videos` | rule_gap | - | react-root"><div id="react-content" class=""><div class="snackbar snac |

## 6. 当前探测功能对这批语料的覆盖

| 站点类别 | 数量 | 现有探测能否自动成源 | 原因 |
| --- | --- | --- | --- |
| 静态页直链（core） | 5 | 部分：有搜索表单的（5nd 类）可经 MusicWebProvider 成源；无表单的（opengameart、hearthis）不成 | 入口发现依赖首页 form/链接，详情页要有静态音频地址 |
| 仅试听（preview） | 2 | 不可 | 拿到的地址码率/长度是预览，且 freesound 要 key |
| 电台/播客流 | 11 | 只能识别成流，不成搜索源 | 单条常流，没有曲目维度 |
| 误判（视频/控件/环境音，已剔除不入表） | 20 | 不应覆盖 | verifyMedia 类型校验会剔除 |
| 网页型 js_or_api | 221 | 不可 | 地址由前端请求接口生成，通用正则与表单探测都取不到 |
| 正则缺口 rule_gap | 9 | 不可 | 复核后确认：9 个站的地址都不在 HTML 里，痕迹来自 JS 字符串/文档样例，见第 8 节 |

结论：这批语料的自动成源率上限就是第 1 类里“有搜索表单 + 详情页静态地址”的那几个站，382 个域名里可自动建源的不超过 1 个（5nd 型）。其余 221 个网页型站点必须按站点写接口规则或专用 provider 才可能到“搜—播—下”。

## 7. 建议的处理顺序

1. `rule_gap` 的 9 个域名**不投入**：逐站复核（第 8 节）确认地址不在 HTML 里，补正则拿不到任何新地址，改判为“需接口/需凭据”或“误判”。
2. 第 1 类（core）里唯一值得做的是 5nd 型：已有搜索表单 + 歌曲页静态 mp3，`MusicWebProvider` 的入口发现 + 详情页抽取已经能覆盖，不需要新代码。
3. `js_or_api` 与 `rule_gap` 合并成一张“需站点接口”清单：只有在拿到稳定接口和凭据（或对方开放匿名 API）时才写专用 provider，其余不做。
4. 电台流单独归为电台类源，不参与“搜曲目”的探测预算。

## 8. rule_gap 9 站复核结论（2026-12-11）

复核方法：对昨日存储的 HTML 逐页检查 `<audio>`/`<video>` 标签与播放器脚本，再用当前机器与云主机分别请求站点接口；结论是这 9 个站**没有一个是“正则没覆盖”，全是页面里根本没有地址**。

| 域名 | 页面里的真实情况 | 实测 | 判定 |
| --- | --- | --- | --- |
| gequbao.com | `<audio id="custom-audio-player">` 无 `src`；下载按钮 `href="/dp/<base64>"` 解出 `https://pan.quark.cn/s/...` 网盘分享 | 页面 503（本机与云主机均 503） | 网盘资源站，不提供流式地址，不做 |
| kuwo.cn / www.kuwo.cn | Vue 单页，`<audio autoplay>` 空标签；搜索与播放地址走 `api/www/...` | 首页 200，但 API 匿名返回 `The request is illegal!`，未下发 `kw_token`（令牌由前端 JS 生成） | 需登录态/抓包，不做 |
| hearthis.at | 分类页 `<audio class="preview_audio">` 无 `src`，地址由页面 JS 设入 | `api-v2.hearthis.at/search` 返回 `limit reached`（匿名限流） | 需凭据，不做 |
| bfm.ru | `<audio id="bfm-audio-mobile" preload="none">` 无 `src` | 常流 `bfm.hostingradio.ru/bfm256.mp3` 可直连 | 电台，归电台类，不做搜索源 |
| www.nts.live | `<audio id="nts-player-audio" preload="none">` 无 `src` | 常流 `stream-mixtape-geo.ntslive.net/mixtape` | 电台，归电台类 |
| asoftmurmur.com | `src:"".concat(...,"glue-").concat(key,".mp4")`，地址在运行时拼 | 环境音生成器 | 非曲目库，不做 |
| plyr.io / videojs.com | 文档页把 `<source>` 写在代码示例里 | 示例地址 | 误判，应从名单剔除 |

结论：`rule_gap` 这个标签本身有歧义——它把“后缀出现在 JS 字符串或文档示例里”也算成“页面有音频痕迹”，会让人误以为补正则就能救。后续采集脚本应按“地址是否成 URL 形态”区分 `rule_gap` 与 `js_only`。


---

生成时间：2026-12-11；数据来源：`parser-corpus/round01..10.json`（采集于 2026-12-10 15:47–16:01）。

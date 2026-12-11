# 网页音乐站点语料判定报告（10 轮 / 2026-12-10）

本报告由 `parser-corpus/` 下 10 个 `roundNN.json` 聚合生成，保留每一站的首页判定、抽样页判定、命中的媒体地址与抓取线索，供后续按站点写探测规则时对照。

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
| 误判（视频/控件/环境音） | 20 |
| 网页型（js_or_api）域名 | 221 |
| 正则缺口（rule_gap）域名 | 9 |
| 首页即 dead（无抽样页、无响应） | 139 |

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

## 4. 误判（20）

这些站过不了 `verifyMedia` 的类型校验，也不该被认成音乐源。

| 域名 | 轮次 | 命中地址 | 后缀 | 为什么是误判 |
| --- | --- | --- | --- | --- |
| audio-lab.xyz | 5 | `https://audio-lab.xyz/audio/*,.wav,.mp3,.m4a,.aac,.flac,.ogg,.webm` | xyz/audio/* | 同上，控件占位串 |
| audio-lab.xyz | 5 | `https://audio-lab.xyz/audio/*,.wav,.mp3,.m4a,.aac,.flac,.ogg,.webm` | xyz/audio/* | 同上，控件占位串 |
| audiocut.online | 5 | `https://audiocut.online/audio/*,video/mp4,video/quicktime,video/webm,.mp3,.wav,.m4a,.aac,.flac,.ogg,.opus,.mp4` | online/audio/* | 上传控件 accept 串里的 `.mp3,.wav` 字样 |
| audiocut.online | 5 | `https://audiocut.online/audio/*,video/mp4,video/quicktime,video/webm,.mp3,.wav,.m4a,.aac,.flac,.ogg,.opus,.mp4` | online/audio/* | 上传控件 accept 串里的 `.mp3,.wav` 字样 |
| cctv.cn | 7 | `https://p3.img.cntv.cn/uploadimg/mp4/2026/12/09/64YeLIYLlsSmkJp7CDnU261209.mp4` | mp4 | 新闻视频 mp4 |
| clarivate.com.cn | 5 | `https://www.clarivate.com.cn/wp-content/uploads/2024/10/clarivate-home-hero.mp4` | mp4 | 企业首页宣传片 |
| cnr.cn | 7 | `https://mediastorage.cnr.cn/record/video/cnr/CNRCDP/2026/1206/54c027fa44e2413581efe35732a9bc2a/54c027fa44e2413` | m3u8 | 央广视频 m3u8（新闻视频页），非音乐 |
| corp.dict.cn | 5 | `http://dc.dict.cn/v/06723899/421b69efbf451b09df2b183e6c18ce88/ddsen/1/ddsen_ttn003.mp3` | mp3 | 词典示范读音 mp3 |
| douyu.com | 9 | `https://hw1a.douyucdn2.cn/live/3125893rmmTQNfT5.flv?wsAuth=8466d664859063a94964674d561c9360&amp;token=web-cpe-` | flv | 直播 flv（游戏直播，非音乐） |
| ff.garena.com | 5 | `https://cdn.wildflamestudio.com/common/test/official/e68883609a0e69a03cc586852ff77dd7.mp4` | mp4 | 游戏官网宣传片 |
| github.com | 5 | `https://github.githubassets.com/assets/hero-light-402fcc3b21efb4cd.mp4` | mp4 | GitHub 首页 hero 视频 |
| kan.znds.com | 6 | `https://storage.pixpix.media/pixpix/frontend/images/video-editing/hero-background.mp4` | mp4 | 抽样页站点演示视频 |
| paradise.com | 2 | `https://cdn.prod.website-files.com/65ce2fc24ef0953979329fb7/6619c91733f1e657c72047ea_ocean-transcode.mp4` | mp4 | 首页 Webflow 宣传片 mp4 |
| qt.io | 10 | `https://149513.fs1.hubspotusercontent-eu1.net/hubfs/149513/frontpage-hero-04_1.mp4` | mp4 | Qt 官网首页视频 |
| talkshoe.com | 9 | `https://www.talkshoe.com/wp-content/uploads/2021/07/TalkshoeHomepageV15.mp4` | mp4 | 首页宣传片 |
| w3s.cn | 9 | `https://deep-website.oss-cn-hangzhou.aliyuncs.com/file/lynx/head.m4v` | m4v | 站点头部动画 m4v |
| www.brain.fm | 4 | `https://cdn.brain.fm/videos/bfm-more.mp4` | mp4 | 产品介绍 mp4 |
| www.mediaelementjs.com | 3 | `https://github.com/mediaelement/mediaelement-files/blob/master/big_buck_bunny.mp4?raw=true` | mp4 | 指向 GitHub 的示例视频 |
| www.nts.live | 2 | `https://media.ntslive.co.uk/static/nts_im_heading_tile_video-374x734-30fps-ea81412f7a5d2d4734c56827fcd71610.mp` | mp4 | NTS 首页标题视频 mp4 |
| www.onlinegames.io | 5 | `https://www.onlinegames.io/1460/steal-animal-eggs-online.mp4` | mp4 | 小游戏录屏 mp4 |
| www.onlinegames.io | 5 | `https://www.onlinegames.io/t/music/1275/famidash.mp4` | mp4 | 小游戏录屏 mp4 |
| www.rainymood.com | 3 | `https://media.rainymood.com/0.m4a` | m4a | 固定环境音循环 m4a，不是曲目 |
| www.rainymood.com | 3 | `https://media.rainymood.com/0.m4a` | m4a | 固定环境音循环 m4a，不是曲目 |
| www.weather.com.cn | 6 | `https://i.weather.com.cn/images/video/2026/12/10/7DFFC879CC5526ADDCB93A12D4D948A0_fhd.mp4` | mp4 | 天气站点视频 |

## 5. 网页型站点明细（js_or_api，221）

页面能打开但没有静态媒体地址，地址由前端请求自家接口后拼出。线索列：`iframe` 为页面里的内嵌播放器数量，`atob` 表示出现 base64 解码，`音频痕迹` 为正则看到的音频后缀出现情况。

| # | 域名 | 轮次 | 首页 | 抓取页数 | 页判定 | 典型页 | iframe | atob | 音频痕迹 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 0x3.com | 9 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 2 | 1radio.com | 9 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 3 | 1ting.com | 1 | js_or_api(200) | 3 | js_or_api:3 | `https://www.1ting.com/mv/` | 0 | - | - |
| 4 | 365yy.com | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 5 | 3ting.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 6 | 4ting.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 7 | 52pop.com | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 8 | 56.com | 9 | js_or_api(200) | 3 | js_or_api:3 | `https://www.56.com/w94/play_album-aid-14594036_vid-MjA1NjA4MjU2.html` | 0 | - | - |
| 9 | 5nd.com | 1 | js_or_api(200) | 3 | js_or_api:2/ok:1 | `https://www.5nd.com/album/` | 0 | - | mp3 |
| 10 | 5ting.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 11 | 6mama.com | 7 | js_or_api(200) | 1 | js_or_api:1 | `https://www.4.cn/buynow/detail/bid/127166623/DomainName/6mama.com` | 1 | - | - |
| 12 | 6nd.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 13 | 8nd.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 14 | 8notes.com | 8 | js_or_api(200) | 1 | ok:1 | `` | 0 | - | mp3 |
| 15 | 9ku.net | 10 | js_or_api(200) | 3 | js_or_api:3 | `http://www.9ku.net/book/0/130/` | 0 | - | - |
| 16 | acfun.cn | 9 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 17 | audiobar.net | 10 | js_or_api(200) | 1 | js_or_api:1 | `http://audiobar.cn/` | 0 | - | - |
| 18 | audius.co | 8 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 19 | azhan.com | 9 | js_or_api(200) | 3 | js_or_api:3 | `https://www.azhan.com/product/detail/103.html` | 0 | - | - |
| 20 | baike.so.com | 6 | js_or_api(200) | 1 | js_or_api:1 | `https://baike.so.com/videoPartner/index?nav_header=cooperate` | 0 | - | - |
| 21 | baike.sogou.com | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 22 | ccav.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 23 | ccmixter.org | 8 | ok(200) | 3 | js_or_api:2/ok:1 | `https://mixter.plus/playlist.php?event=` | 0 | - | mp3 |
| 24 | cctv.cn | 7 | ok(200) | 3 | js_or_api:3 | `https://book.cctv.cn/` | 0 | - | - |
| 25 | cn-mifdy.com.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 26 | cnki.net | 10 | js_or_api(200) | 3 | js_or_api:3 | `https://book.cnki.net/` | 0 | - | - |
| 27 | controradio.it | 9 | ok(200) | 2 | js_or_api:1/ok:1 | `https://www.controradio.it/wp-content/plugins/controradio-citylights-p` | 0 | - | mp3,mp4 |
| 28 | cut.audio | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 29 | developer.mozilla.org | 3 | js_or_api(200) | 1 | js_or_api:1 | `https://developer.mozilla.org/en-US/play` | 0 | - | - |
| 30 | dict.eudic.net | 5 | js_or_api(200) | 1 | js_or_api:1 | `https://dict.eudic.net/ting` | 0 | - | - |
| 31 | dict.revised.moe.edu.tw | 4 | js_or_api(200) | 1 | dead:1 | `` | 0 | - | - |
| 32 | diymf.com.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 33 | douyu.com | 9 | ok(200) | 3 | js_or_api:3 | `https://play.douyu.com/` | 0 | - | - |
| 34 | dublab.com | 8 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 35 | eco.cctv.com | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 36 | example.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 37 | film.qq.com | 9 | js_or_api(200) | 2 | js_or_api:2 | `https://v.qq.com/channel/music` | 0 | - | - |
| 38 | fm.douban.com | 1 | js_or_api(200) | 1 | js_or_api:1 | `https://h5static.kuwo.cn/www/kw-www/shiting1.pdf` | 0 | - | - |
| 39 | free-scores.com | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 40 | freemusicarchive.org | 8 | js_or_api(200) | 1 | js_or_api:1 | `https://freemusicarchive.org/css/player.css?b9e9cc7b1e116ee420034334f4` | 0 | - | - |
| 41 | funshion.com | 9 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 42 | gdtv.cn | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 43 | gequbao.com | 1 | js_or_api(200) | 3 | rule_gap:3 | `` | 0 | - | mp3 |
| 44 | getpodcast.xyz | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 45 | global.bing.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 46 | greatpodcasts.com | 9 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 47 | h5.17173.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 48 | hifini.net | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 49 | hifini.org | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 50 | higequ.com | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 51 | howlerjs.com | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 52 | huya.com | 9 | js_or_api(200) | 3 | js_or_api:3 | `https://www.huya.com/video/rank/all.html` | 0 | - | - |
| 53 | i.migu.cn | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 54 | i.y.qq.com | 4 | js_or_api(200) | 3 | js_or_api:3 | `https://y.qq.com/n/ryqq_v2/album` | 0 | - | - |
| 55 | ii123.com | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 56 | imslp.org | 8 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 57 | kan.znds.com | 6 | js_or_api(200) | 1 | ok:1 | `` | 0 | - | mov,mp4,webm |
| 58 | kugou.net | 10 | js_or_api(200) | 3 | js_or_api:3 | `https://www.kugou.com/fmweb/html/index.html` | 0 | - | - |
| 59 | kuwo.cn | 4 | rule_gap(200) | 3 | js_or_api:1/rule_gap:2 | `https://kuwo.cn/musician` | 0 | - | - |
| 60 | laoge.com.cn | 4 | js_or_api(200) | 3 | js_or_api:3 | `https://laoge.com.cn/play/2/1.html` | 0 | - | - |
| 61 | learn.qt.io | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 62 | list.pptv.com | 4 | js_or_api(200) | 1 | js_or_api:1 | `https://music.pptv.com` | 0 | - | - |
| 63 | listen.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 64 | lrts.com | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 65 | lrts.me | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 66 | m.qtfm.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 67 | m.yousheng-xiaos.com.cn | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 68 | m.yyzx.hi.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 69 | mf.fm | 8 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 70 | mfdi.net.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 71 | migu.net | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 72 | music.163.com | 1 | js_or_api(200) | 3 | js_or_api:3 | `https://music.163.com/` | 2 | - | - |
| 73 | music.apple.com | 4 | js_or_api(200) | 1 | js_or_api:1 | `https://music.apple.com/cn/new` | 0 | - | - |
| 74 | music.douban.com | 1 | js_or_api(200) | 3 | dead:2/js_or_api:1 | `https://www.douban.com/podcast/` | 0 | - | - |
| 75 | music.douyin.com | 1 | js_or_api(200) | 1 | js_or_api:1 | `https://lf3-static.bytednsdoc.com/obj/eden-cn/jpzbt_lm_zlp/ljhwZthlauk` | 0 | - | - |
| 76 | music.migu.cn | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 77 | music.taihe.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 78 | musicfm.com | 8 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 79 | musicforprogramming.net | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 80 | onlineradiobox.com | 9 | js_or_api(200) | 1 | ok:1 | `` | 0 | Y | ogg |
| 81 | opengameart.org | 8 | ok(200) | 3 | js_or_api:3 | `https://opengameart.org/leaderboards/music` | 0 | - | - |
| 82 | pandora.com | 8 | js_or_api(200) | 1 | dead:1 | `` | 0 | - | - |
| 83 | pingshu5.net | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 84 | pingshu8.com | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 85 | plyr.io | 3 | js_or_api(200) | 3 | rule_gap:3 | `` | 0 | - | m3u8,mp4,mpd,ts |
| 86 | pocketcasts.com | 3 | js_or_api(202) | 0 | - | `` | 0 | - | - |
| 87 | podcast.adobe.com | 5 | js_or_api(200) | 2 | js_or_api:2 | `https://podcast.adobe.com/adobe-podcast-favicon.svg` | 0 | - | - |
| 88 | podcasters.apple.com | 5 | js_or_api(200) | 3 | js_or_api:3 | `https://podcasters.apple.com/wshb/assets/static/podcasters/favicon-14f` | 2 | - | - |
| 89 | podcasts.apple.com | 2 | js_or_api(200) | 3 | js_or_api:2/ok:1 | `https://podcasts.apple.com/cn/new` | 0 | - | m3u8,m4a |
| 90 | podomatic.com | 9 | js_or_api(200) | 3 | js_or_api:1/dead:2 | `https://podomatic.com/landing/listen?utm_campaign=reg_v2&utm_medium=we` | 1 | - | - |
| 91 | prx.org | 8 | js_or_api(200) | 1 | js_or_api:1 | `https://www.podcastgarage.org/` | 1 | - | - |
| 92 | qt.io | 10 | ok(200) | 1 | js_or_api:1 | `https://www.qt.io/resources/videos/qt-world-summit-2025-harman-built-w` | 2 | - | - |
| 93 | radio-locator.com | 9 | js_or_api(200) | 1 | dead:1 | `` | 0 | - | - |
| 94 | radio365.net | 10 | js_or_api(200) | 1 | ok:1 | `` | 1 | - | m4a |
| 95 | radioba.com | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 96 | radiofrance.com | 8 | js_or_api(200) | 3 | js_or_api:3 | `https://www.radiofrance.com/themes/custom/radiofrance/favicon.ico` | 0 | - | - |
| 97 | radioguide.com | 9 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 98 | radiomaranon.com | 9 | js_or_api(200) | 3 | js_or_api:3 | `https://www.radiomaranon.com/rm/public/radio` | 3 | - | - |
| 99 | radiomelody.ru | 8 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 100 | radioparadise.com | 2 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 101 | ressonant.com | 8 | js_or_api(200) | 3 | js_or_api:3 | `https://www.ressonant.com/es/musicoterapia-para-empresas-y-organizacio` | 0 | - | - |
| 102 | rte.ie | 8 | js_or_api(200) | 3 | js_or_api:3 | `https://www.rte.ie/player/` | 0 | - | - |
| 103 | runoob.com | 9 | js_or_api(200) | 2 | js_or_api:2 | `https://www.runoob.com/playwright/playwright-tutorial.html` | 0 | - | - |
| 104 | shi-ci.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 105 | somafm.com | 2 | js_or_api(200) | 3 | js_or_api:3 | `https://somafm.com/listen/` | 0 | - | - |
| 106 | song.fm | 8 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 107 | songvape.com | 5 | js_or_api(200) | 3 | js_or_api:3 | `https://songvape.com/` | 0 | - | - |
| 108 | speed-test.com | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 109 | speed.tcping.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 110 | talkshoe.com | 9 | ok(200) | 3 | js_or_api:3 | `https://www.talkshoe.com/features/podcast-recording-software/` | 3 | - | - |
| 111 | tutorialspoint.com | 9 | js_or_api(200) | 1 | dead:1 | `` | 0 | - | - |
| 112 | tv.cctv.com | 4 | js_or_api(200) | 3 | js_or_api:3 | `https://tv.cctv.cn/2026/11/29/VIDEoypD1oedvncEUu8F6FIi261129.shtml` | 0 | - | - |
| 113 | tv.sohu.com | 3 | js_or_api(200) | 3 | js_or_api:3 | `https://tv.sohu.com/s/center/index.html#/` | 0 | - | - |
| 114 | txdhj.com | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 115 | urenko.github.io | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 116 | v.qq.com | 3 | js_or_api(200) | 2 | js_or_api:2 | `https://v.qq.com/channel/podcast` | 0 | - | - |
| 117 | v.vcinema.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 118 | val.qq.com | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 119 | video.qq.com | 9 | js_or_api(200) | 2 | js_or_api:2 | `https://v.qq.com/channel/podcast` | 0 | - | - |
| 120 | videojs.com | 3 | rule_gap(200) | 3 | js_or_api:2/rule_gap:1 | `https://videojs.org/rss.xml` | 0 | - | m3u8,mp3,mp4,ts |
| 121 | wbez.org | 8 | js_or_api(202) | 0 | - | `` | 0 | - | - |
| 122 | wfmu.org | 8 | js_or_api(200) | 3 | js_or_api:2/ok:1 | `https://wfmu.org/playlistfeed.xml` | 1 | - | aac |
| 123 | wnyc.org | 8 | js_or_api(202) | 0 | - | `` | 0 | - | - |
| 124 | wuguo.org | 6 | js_or_api(200) | 1 | js_or_api:1 | `https://wuguo.org/auth/login` | 0 | - | - |
| 125 | www.1ting.com | 4 | js_or_api(200) | 3 | js_or_api:3 | `https://www.1ting.com/mv/` | 0 | - | - |
| 126 | www.5nd.com | 4 | js_or_api(200) | 3 | js_or_api:2/ok:1 | `https://www.5nd.com/album/` | 0 | - | mp3 |
| 127 | www.6mama.com | 1 | js_or_api(200) | 1 | js_or_api:1 | `https://www.4.cn/buynow/detail/bid/127166623/DomainName/6mama.com` | 1 | - | - |
| 128 | www.accuradio.com | 2 | js_or_api(200) | 3 | js_or_api:2/dead:1 | `https://www.accuradio.com/soundtracks/` | 0 | - | - |
| 129 | www.aigei.com | 5 | js_or_api(200) | 3 | js_or_api:1/dead:2 | `https://www.aigei.com/sound/class/` | 0 | - | - |
| 130 | www.amcharts.com | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 131 | www.art19.com | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 132 | www.audius.co | 2 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 133 | www.bilibili.com | 3 | js_or_api(200) | 3 | js_or_api:2/dead:1 | `https://www.bilibili.com/c/music/` | 0 | - | - |
| 134 | www.brain.fm | 4 | ok(200) | 3 | js_or_api:3 | `https://cdn.brain.fm/images/listener_waves.webp` | 0 | - | ts |
| 135 | www.cenews.com.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 136 | www.chagushici.com | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 137 | www.chinesewords.org | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 138 | www.cn-yinyuewang.com.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 139 | www.cnemc.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 140 | www.diancangwang.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 141 | www.douyin.com | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 142 | www.dsm.hl.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 143 | www.fireside.fm | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 144 | www.free8.net | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 145 | www.gudianmingzhu.com | 6 | js_or_api(200) | 2 | js_or_api:2 | `http://www.gudianmingzhu.com/shici/songdai/` | 0 | - | - |
| 146 | www.gushiguoxue.com | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 147 | www.hgcha.com | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 148 | www.hkspx.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 149 | www.hongniang.com | 1 | js_or_api(200) | 3 | js_or_api:3 | `https://www.hongniang.com/event/detail/id/1214` | 0 | - | - |
| 150 | www.icecast.org | 2 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 151 | www.iqiyi.com | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 152 | www.jamendo.com | 2 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 153 | www.jplayer.org | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 154 | www.koolearn.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 155 | www.kugou.com | 1 | js_or_api(200) | 3 | js_or_api:3 | `https://www.kugou.com/fmweb/html/index.html` | 0 | - | - |
| 156 | www.kuwo.cn | 1 | rule_gap(200) | 3 | js_or_api:1/rule_gap:2 | `https://www.kuwo.cn/musician` | 0 | - | - |
| 157 | www.lanrentingshu.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 158 | www.last.fm | 2 | js_or_api(200) | 3 | dead:2/js_or_api:1 | `https://www.last.fm/about/trackmymusic` | 1 | Y | - |
| 159 | www.libsyn.com | 3 | js_or_api(200) | 3 | js_or_api:3 | `https://libsyn.com/libsyn-podcast-hosting-features/podcast-hosting/` | 3 | - | - |
| 160 | www.lizhi.fm | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 161 | www.lrts.me | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 162 | www.mee.gov.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 163 | www.megaphone.fm | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 164 | www.mfd2.net.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 165 | www.mfy.hl.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 166 | www.mgtv.com | 3 | js_or_api(200) | 1 | dead:1 | `` | 0 | - | - |
| 167 | www.nianyin.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 168 | www.noisli.com | 4 | js_or_api(200) | 2 | dead:2 | `` | 0 | - | - |
| 169 | www.pandora.com | 2 | js_or_api(200) | 1 | dead:1 | `` | 0 | - | - |
| 170 | www.pingshu8.com | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 171 | www.pingshumi.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 172 | www.playlist.com | 2 | js_or_api(200) | 3 | dead:3 | `` | 0 | - | - |
| 173 | www.pptv.com | 3 | js_or_api(200) | 2 | js_or_api:2 | `https://music.pptv.com` | 0 | - | - |
| 174 | www.qidian.com | 5 | js_or_api(202) | 0 | - | `` | 0 | - | - |
| 175 | www.qingting.fm | 1 | js_or_api(200) | 3 | js_or_api:3 | `https://www.qtfm.cn/radiopage/` | 0 | - | - |
| 176 | www.qtfm.cn | 1 | js_or_api(200) | 3 | js_or_api:3 | `https://www.qtfm.cn/radiopage/` | 0 | - | - |
| 177 | www.radio.cn | 1 | js_or_api(200) | 3 | js_or_api:2/dead:1 | `https://www.radio.cn/pc-portal/erji/radioStation.html` | 0 | - | - |
| 178 | www.rainymood.com | 3 | ok(200) | 2 | js_or_api:1/ok:1 | `https://music.apple.com/cn/new` | 1 | Y | m4a,mp3,ogg,ts |
| 179 | www.rte.ie | 2 | js_or_api(200) | 3 | js_or_api:3 | `https://www.rte.ie/player/` | 0 | - | - |
| 180 | www.runoob.com | 5 | js_or_api(200) | 2 | js_or_api:2 | `https://www.runoob.com/playwright/playwright-tutorial.html` | 0 | - | - |
| 181 | www.shidianguji.com | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 182 | www.shoutcast.com | 2 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 183 | www.simplecast.com | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 184 | www.spzaixian-iqiyi.com.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 185 | www.sydquan.hi.cn | 6 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 186 | www.ting30.com | 2 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 187 | www.tingroom.com | 1 | js_or_api(200) | 3 | dead:1/js_or_api:2 | `https://music.tingroom.com/` | 0 | - | - |
| 188 | www.tingshu.cn | 1 | js_or_api(200) | 1 | js_or_api:1 | `https://www.4.cn/search/detail/pid/8588316/ref/301241` | 1 | - | - |
| 189 | www.tingyou.fm | 5 | js_or_api(200) | 2 | js_or_api:1/dead:1 | `https://tingyoufm.com/listening` | 0 | - | - |
| 190 | www.toutiao.com | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 191 | www.ttting.com | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 192 | www.tup.tsinghua.edu.cn | 6 | js_or_api(200) | 3 | js_or_api:3 | `https://www.tup.tsinghua.edu.cn/booksCenter/books_index` | 0 | - | - |
| 193 | www.w3cschool.cn | 5 | js_or_api(200) | 3 | js_or_api:3 | `https://www.w3cschool.cn/minicourse/play/uwymr?fcode=search_recommend` | 0 | - | - |
| 194 | www.w3school.com.cn | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 195 | www.w3schools.com | 3 | js_or_api(200) | 3 | js_or_api:2/dead:1 | `https://www.w3schools.com/videos/index.php` | 2 | - | - |
| 196 | www.weather.com.cn | 6 | js_or_api(200) | 2 | js_or_api:1/ok:1 | `https://www.weather.com.cn/video/index.shtml` | 0 | - | mp4 |
| 197 | www.webofscience.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 198 | www.whalelisten.cn | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 199 | www.wpingshu.com | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 200 | www.xiami.com | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 201 | www.xiaoyuzhoufm.com | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 202 | www.ximalaya.com | 1 | js_or_api(200) | 2 | js_or_api:2 | `https://www.ximalaya.com/radio/` | 0 | - | - |
| 203 | www.xs8.cn | 1 | js_or_api(200) | 3 | js_or_api:3 | `https://www.xs8.cn/book/33358861104391807` | 0 | - | - |
| 204 | www.yinyueku.cn | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 205 | www.yinyuetai.com | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 206 | www.youku.com | 3 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 207 | www.yousheng8.com | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 208 | www.yst8.com | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 209 | www.zdic.net | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 210 | www.zgpingshu.com | 5 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 211 | www.zywvvd.com | 5 | js_or_api(200) | 1 | js_or_api:1 | `https://www.zywvvd.com/playlist/` | 0 | - | - |
| 212 | ximalaya.com | 7 | js_or_api(200) | 2 | js_or_api:2 | `https://www.ximalaya.com/radio/` | 0 | - | - |
| 213 | xs8.net | 10 | js_or_api(200) | 1 | js_or_api:1 | `https://www.4.cn/buynow/detail/bid/127174841/DomainName/xs8.net` | 1 | - | - |
| 214 | y.qq.com | 1 | js_or_api(200) | 3 | js_or_api:3 | `https://y.qq.com/n/ryqq_v2/album` | 0 | - | - |
| 215 | yiibai.com | 9 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 216 | yinyueku.cn | 1 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 217 | ysts8.com | 7 | js_or_api(200) | 1 | js_or_api:1 | `https://www.4.cn/buynow/detail/bid/119614270/DomainName/ysts8.com` | 1 | - | - |
| 218 | yy1234.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 219 | yypop.com | 10 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 220 | yyyy.com | 7 | js_or_api(200) | 0 | - | `` | 0 | - | - |
| 221 | zdic.net | 4 | js_or_api(200) | 0 | - | `` | 0 | - | - |

## 6. 正则缺口（rule_gap，9 个域名）

页面里出现了音频/视频痕迹，但现行正则没抓到完整地址——是最值得先补正则的一类。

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

## 7. 首页打不开（dead，139）

| # | 域名 | 轮次 | URL | code | 错误 |
| --- | --- | --- | --- | --- | --- |
| 1 | 100ting.com | 7 | `http://100ting.com` | 0 | HTTPError |
| 2 | 1905.com | 9 | `http://1905.com` | 0 | HTTPError |
| 3 | 1ting.net | 10 | `http://1ting.net` | 0 | HTTPError |
| 4 | 24ting.com | 10 | `http://24ting.com` | 0 | HTTPError |
| 5 | 2ting.com | 10 | `http://2ting.com` | 0 | HTTPError |
| 6 | 360guangbo.com | 7 | `http://360guangbo.com` | 0 | HTTPError |
| 7 | 360ting.com | 7 | `http://360ting.com` | 0 | HTTPError |
| 8 | 5118music.com | 7 | `http://5118music.com` | 0 | HTTPError |
| 9 | 52ting.net | 7 | `http://52ting.net` | 0 | HTTPError |
| 10 | 5radio.com | 7 | `http://5radio.com` | 0 | HTTPError |
| 11 | 5tps.com | 7 | `http://5tps.com` | 0 | TimeoutError |
| 12 | 66ting.com | 7 | `http://66ting.com` | 0 | HTTPError |
| 13 | 6mama.net | 10 | `http://6mama.net` | 0 | HTTPError |
| 14 | 7nd.com | 10 | `http://7nd.com` | 0 | TimeoutError |
| 15 | 7ting.com | 10 | `http://7ting.com` | 0 | HTTPError |
| 16 | 90ting.com | 7 | `http://90ting.com` | 0 | HTTPError |
| 17 | 9254.com | 7 | `http://9254.com` | 0 | TimeoutError |
| 18 | 9ku.com | 1 | `http://9ku.com` | 0 | HTTPError |
| 19 | 9nd.com | 10 | `http://9nd.com` | 0 | HTTPError |
| 20 | 9ting.com | 10 | `http://9ting.com` | 0 | TimeoutError |
| 21 | abc.nl | 7 | `http://abc.nl` | 0 | TimeoutError |
| 22 | akamai.com | 9 | `http://akamai.com` | 0 | HTTPError |
| 23 | anchor.fm | 2 | `http://anchor.fm` | 0 | TimeoutError |
| 24 | audio.com | 8 | `http://audio.com` | 0 | TimeoutError |
| 25 | audio8.com | 7 | `http://audio8.com` | 0 | TimeoutError |
| 26 | audioboom.com | 9 | `http://audioboom.com` | 0 | TimeoutError |
| 27 | audiomack.com | 2 | `http://audiomack.com` | 0 | HTTPError |
| 28 | bandcamp.com | 2 | `http://bandcamp.com` | 0 | TimeoutError |
| 29 | bee.fm | 8 | `http://bee.fm` | 0 | HTTPError |
| 30 | bettween.com | 9 | `http://bettween.com` | 0 | TimeoutError |
| 31 | castbox.fm | 2 | `http://castbox.fm` | 0 | TimeoutError |
| 32 | ckplayer.net | 9 | `http://ckplayer.net` | 0 | HTTPError |
| 33 | classicalmusic.com | 7 | `http://classicalmusic.com` | 0 | TimeoutError |
| 34 | cnradio.com | 7 | `http://cnradio.com` | 0 | HTTPError |
| 35 | cri.cn | 7 | `http://cri.cn` | 0 | TimeoutError |
| 36 | gequba.com | 10 | `http://gequba.com` | 0 | HTTPError |
| 37 | gequbao.net | 10 | `http://gequbao.net` | 0 | HTTPError |
| 38 | grooveshark.com | 8 | `http://grooveshark.com` | 0 | HTTPError |
| 39 | guangbo8.com | 7 | `http://guangbo8.com` | 0 | HTTPError |
| 40 | hifini.com | 10 | `http://hifini.com` | 0 | HTTPError |
| 41 | iheartradio.com | 8 | `http://iheartradio.com` | 0 | URLError |
| 42 | jango.com | 8 | `http://jango.com` | 0 | HTTPError |
| 43 | jsplayer.com | 9 | `http://jsplayer.com` | 0 | HTTPError |
| 44 | kcrw.com | 8 | `http://kcrw.com` | 0 | HTTPError |
| 45 | ku6.com | 9 | `http://ku6.com` | 0 | HTTPError |
| 46 | kuwo.net | 10 | `http://kuwo.net` | 0 | HTTPError |
| 47 | listenradiomusic.com | 9 | `http://listenradiomusic.com` | 0 | HTTPError |
| 48 | ln.fm | 8 | `http://ln.fm` | 0 | HTTPError |
| 49 | lrts.net | 10 | `http://lrts.net` | 0 | URLError |
| 50 | m.shuyinfm.com | 5 | `http://m.shuyinfm.com` | 0 | HTTPError |
| 51 | mp3-juice.com | 8 | `http://mp3-juice.com` | 0 | HTTPError |
| 52 | mp3ku.com | 7 | `http://mp3ku.com` | 0 | HTTPError |
| 53 | mp3tai.com | 7 | `http://mp3tai.com` | 0 | HTTPError |
| 54 | musescore.com | 8 | `http://musescore.com` | 0 | HTTPError |
| 55 | music.9ku.com | 10 | `http://music.9ku.com` | 0 | HTTPError |
| 56 | music.mop.com | 7 | `http://music.mop.com` | 0 | HTTPError |
| 57 | music.youtube.com | 2 | `http://music.youtube.com` | 0 | TimeoutError |
| 58 | musopen.com | 8 | `http://musopen.com` | 0 | HTTPError |
| 59 | musopen.org | 8 | `http://musopen.org` | 0 | HTTPError |
| 60 | muz.bz | 2 | `http://muz.bz` | 0 | HTTPError |
| 61 | newgrounds.com | 8 | `http://newgrounds.com` | 0 | HTTPError |
| 62 | npr.org | 8 | `http://npr.org` | 0 | HTTPError |
| 63 | open.spotify.com | 2 | `http://open.spotify.com` | 0 | TimeoutError |
| 64 | overcast.fm | 3 | `http://overcast.fm` | 0 | TimeoutError |
| 65 | pingshu.com | 7 | `http://pingshu.com` | 0 | TimeoutError |
| 66 | player.fm | 3 | `http://player.fm` | 0 | TimeoutError |
| 67 | podcasthunt.com | 9 | `http://podcasthunt.com` | 0 | TimeoutError |
| 68 | podcastindex.org | 9 | `http://podcastindex.org` | 0 | TimeoutError |
| 69 | podcasts.google.com | 2 | `http://podcasts.google.com` | 0 | TimeoutError |
| 70 | podnews.net | 9 | `http://podnews.net` | 0 | TimeoutError |
| 71 | pri.org | 8 | `http://pri.org` | 0 | TimeoutError |
| 72 | quyue.com | 7 | `http://quyue.com` | 0 | HTTPError |
| 73 | radio-canada.ca | 8 | `http://radio-canada.ca` | 0 | URLError |
| 74 | radio16.com | 7 | `http://radio16.com` | 0 | HTTPError |
| 75 | radio516.com | 10 | `http://radio516.com` | 0 | HTTPError |
| 76 | radiochina.com | 7 | `http://radiochina.com` | 0 | TimeoutError |
| 77 | radiofm.com | 9 | `http://radiofm.com` | 0 | HTTPError |
| 78 | radioseparada.com | 9 | `http://radioseparada.com` | 0 | HTTPError |
| 79 | radiostation.com | 9 | `http://radiostation.com` | 0 | HTTPError |
| 80 | shout-radar.com | 9 | `http://shout-radar.com` | 0 | HTTPError |
| 81 | soundcloud.com | 2 | `http://soundcloud.com` | 0 | HTTPError |
| 82 | streamingradio.com | 9 | `http://streamingradio.com` | 0 | TimeoutError |
| 83 | stsky.com | 1 | `http://stsky.com` | 0 | HTTPError |
| 84 | stsky.net | 10 | `http://stsky.net` | 0 | HTTPError |
| 85 | ting88.com | 7 | `http://ting88.com` | 0 | HTTPError |
| 86 | ting89.com | 7 | `http://ting89.com` | 0 | HTTPError |
| 87 | ting89.net | 10 | `http://ting89.net` | 0 | HTTPError |
| 88 | vjs.io | 9 | `http://vjs.io` | 0 | HTTPError |
| 89 | wbur.org | 8 | `http://wbur.org` | 0 | TimeoutError |
| 90 | www.1905.com | 3 | `http://www.1905.com` | 0 | HTTPError |
| 91 | www.52audio.com | 5 | `http://www.52audio.com` | 0 | TimeoutError |
| 92 | www.5sing.kugou.com | 1 | `http://www.5sing.kugou.com` | 0 | HTTPError |
| 93 | www.5tps.com | 1 | `http://www.5tps.com` | 0 | TimeoutError |
| 94 | www.8tracks.com | 2 | `http://www.8tracks.com` | 0 | HTTPError |
| 95 | www.abc.net.au | 2 | `http://www.abc.net.au` | 0 | TimeoutError |
| 96 | www.acast.com | 3 | `http://www.acast.com` | 0 | HTTPError |
| 97 | www.bbc.co.uk/sounds | 2 | `http://www.bbc.co.uk/sounds` | 0 | TimeoutError |
| 98 | www.bbting.com | 2 | `http://www.bbting.com` | 0 | HTTPError |
| 99 | www.buzzsprout.com | 3 | `http://www.buzzsprout.com` | 0 | TimeoutError |
| 100 | www.calm.com | 3 | `http://www.calm.com` | 0 | HTTPError |
| 101 | www.cbc.ca/listen | 2 | `http://www.cbc.ca/listen` | 0 | TimeoutError |
| 102 | www.ckplayer.com | 3 | `http://www.ckplayer.com` | 0 | TimeoutError |
| 103 | www.coffeetivity.com | 4 | `http://www.coffeetivity.com` | 0 | HTTPError |
| 104 | www.collinsdictionary.com | 5 | `http://www.collinsdictionary.com` | 0 | HTTPError |
| 105 | www.deezer.com | 2 | `http://www.deezer.com` | 0 | HTTPError |
| 106 | www.hanyuguoxue.com | 4 | `http://www.hanyuguoxue.com` | 0 | HTTPError |
| 107 | www.himalaya.com | 3 | `http://www.himalaya.com` | 0 | TimeoutError |
| 108 | www.iheart.com | 2 | `http://www.iheart.com` | 0 | TimeoutError |
| 109 | www.inkoe.com | 6 | `http://www.inkoe.com` | 0 | RemoteDisconnected |
| 110 | www.itingshu.net | 5 | `http://www.itingshu.net` | 0 | HTTPError |
| 111 | www.jango.com | 2 | `http://www.jango.com` | 0 | HTTPError |
| 112 | www.kaolafm.com | 1 | `http://www.kaolafm.com` | 0 | HTTPError |
| 113 | www.le.com | 3 | `http://www.le.com` | 0 | HTTPError |
| 114 | www.lebo.tv | 3 | `http://www.lebo.tv` | 0 | HTTPError |
| 115 | www.listennotes.com | 3 | `http://www.listennotes.com` | 0 | TimeoutError |
| 116 | www.mixcloud.com | 2 | `http://www.mixcloud.com` | 0 | TimeoutError |
| 117 | www.musicforfocus.com | 4 | `http://www.musicforfocus.com` | 0 | HTTPError |
| 118 | www.npr.org | 2 | `http://www.npr.org` | 0 | HTTPError |
| 119 | www.podbean.com | 2 | `http://www.podbean.com` | 0 | TimeoutError |
| 120 | www.podchaser.com | 3 | `http://www.podchaser.com` | 0 | TimeoutError |
| 121 | www.podtail.com | 3 | `http://www.podtail.com` | 0 | TimeoutError |
| 122 | www.qukuai.com | 2 | `http://www.qukuai.com` | 0 | TimeoutError |
| 123 | www.radio | 2 | `http://www.radio` | 0 | HTTPError |
| 124 | www.sgogo.com | 4 | `http://www.sgogo.com` | 0 | HTTPError |
| 125 | www.shazam.com | 5 | `http://www.shazam.com` | 0 | HTTPError |
| 126 | www.spreaker.com | 3 | `http://www.spreaker.com` | 0 | TimeoutError |
| 127 | www.stitcher.com | 2 | `http://www.stitcher.com` | 0 | TimeoutError |
| 128 | www.thefreedictionary.com | 5 | `http://www.thefreedictionary.com` | 0 | HTTPError |
| 129 | www.ting89.com | 1 | `http://www.ting89.com` | 0 | HTTPError |
| 130 | www.ysts8.com | 1 | `http://www.ysts8.com` | 0 | HTTPError |
| 131 | www.yunpingshu.com | 4 | `http://www.yunpingshu.com` | 0 | HTTPError |
| 132 | www.zuidazy.com | 3 | `http://www.zuidazy.com` | 0 | HTTPError |
| 133 | yinyue8.com | 7 | `http://yinyue8.com` | 0 | HTTPError |
| 134 | yue365.com | 1 | `http://yue365.com` | 0 | HTTPError |
| 135 | yy8844.com | 1 | `http://yy8844.com` | 0 | HTTPError |
| 136 | yy8844.net | 10 | `http://yy8844.net` | 0 | HTTPError |
| 137 | yydj.com | 10 | `http://yydj.com` | 0 | TimeoutError |
| 138 | yyting.com | 10 | `http://yyting.com` | 0 | HTTPError |
| 139 | zh.wiktionary.org | 4 | `http://zh.wiktionary.org` | 0 | HTTPError |

## 8. 当前探测功能对这批语料的覆盖

| 站点类别 | 数量 | 现有探测能否自动成源 | 原因 |
| --- | --- | --- | --- |
| 静态页直链（core） | 5 | 部分：有搜索表单的（5nd 类）可经 MusicWebProvider 成源；无表单的（opengameart、hearthis）不成 | 入口发现依赖首页 form/链接，详情页要有静态音频地址 |
| 仅试听（preview） | 2 | 不可 | 拿到的地址码率/长度是预览，且 freesound 要 key |
| 电台/播客流 | 11 | 只能识别成流，不成搜索源 | 单条常流，没有曲目维度 |
| 误判（视频/控件/环境音） | 20 | 不应覆盖 | verifyMedia 类型校验会剔除 |
| 网页型 js_or_api | 221 | 不可 | 地址由前端请求接口生成，通用正则与表单探测都取不到 |
| 正则缺口 rule_gap | 9 | 不可 | 复核后确认：9 个站的地址都不在 HTML 里，痕迹来自 JS 字符串/文档样例，见第 10 节 |

结论：这批语料的自动成源率上限就是第 1 类里“有搜索表单 + 详情页静态地址”的那几个站，382 个域名里可自动建源的不超过 1 个（5nd 型）。其余 221 个网页型站点必须按站点写接口规则或专用 provider 才可能到“搜—播—下”。

## 9. 建议的处理顺序

1. `rule_gap` 的 9 个域名**不投入**：逐站复核（第 10 节）确认地址不在 HTML 里，补正则拿不到任何新地址，改判为“需接口/需凭据”或“误判”。
2. 第 1 类（core）里唯一值得做的是 5nd 型：已有搜索表单 + 歌曲页静态 mp3，`MusicWebProvider` 的入口发现 + 详情页抽取已经能覆盖，不需要新代码。
3. `js_or_api` 与 `rule_gap` 合并成一张“需站点接口”清单：只有在拿到稳定接口和凭据（或对方开放匿名 API）时才写专用 provider，其余不做。
4. 电台流单独归为电台类源，不参与“搜曲目”的探测预算。

## 10. rule_gap 9 站复核结论（2026-12-11）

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

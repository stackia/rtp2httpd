# 相关教程和软件

本页汇总了社区提供的 IPTV 搭建教程、配套工具和播放器软件，方便用户快速找到所需资源。

> [!NOTE]
> 以下资源均由社区用户贡献和维护，不属于 rtp2httpd 项目本身。如有问题请联系对应项目的维护者。

## IPTV 搭建教程

如果是首次搭建 IPTV 组播转发服务，对相关网络知识比较陌生（DHCP 鉴权、路由、组播、防火墙），可以参考以下教程：

- [浙江杭州电信 IPTV 内网融合教程：在局域网任意设备观看 IPTV](https://baiyun.me/zhejiang-hangzhou-telecom-iptv)
- [自动抓取IPTV单播地址，实现时移回看](https://www.bandwh.com/net/2571.html)
- [K2P 利用 rtp2httpd 刷 openwrt 单线复用双网融合完美解决看 IPTV 超简单详细](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8457970&fromuid=402348)
- [重庆电信 IPTV 内网融合 抓包 rtp2httpd](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8457356&fromuid=402348)
- [浙江 电信 IPTV 组播 转单播 rtp2httpd 去花屏](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8452510&fromuid=402348)
- [使用 Rtp2httpd 酷 9 浙江 电信 IPTV 单播 回看](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8453715&fromuid=402348)
- [上海电信 猫棒/光猫桥接 OpenWrt下实现 Internet+IPTV盒子+udpxy/rtp2httpd+VoIP](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8268077&fromuid=402348)
- [上海电信 SDN光猫桥接 华硕路由器 单线复用 梅林固件 rtp2httpd 开启FCC 功能](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8467200&fromuid=402348)
- [爱快主路由+rtp2httpd（运行在内网设备）开启FCC](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8469614&fromuid=402348)
- [成都 电信IPTV 组播转换单播 openwrt/immortalwrt rtp2httpd](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8468805&fromuid=402348)
- [RouterOS 容器安装 rtp2httpd 看 IPTV](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8470410&fromuid=402348)
- [湖南电信 OpenWrt 拨号 IPTV 全流程教程 | 内网融合组播转单播 + 单播回看全搞定](https://mp.weixin.qq.com/s/_hEVbrgHll_qIePXGtATTw)
- [世界杯最强 IPTV 方案：rtp2httpd + VLAN 单线复用 + 全设备可看](https://mp.weixin.qq.com/s/zwPMAkIaHhQ2R6FsuVl0ZQ)
- [折腾 IPTV 时一定会遇到的几个概念：IGMP Snooping、IGMP Proxy、泛洪，到底是啥？](https://mp.weixin.qq.com/s/oKS-tl1-hqgcZ_H01CTtXQ)
- [IPTV 里的 FCC 和 FEC 到底是什么？为什么有些源“高级得多”？](https://mp.weixin.qq.com/s/5l2Cg204YdqtWAV-RnqiYw)
- [IPTV 折腾到最后一步：播放列表的几种写法，一篇讲清](https://mp.weixin.qq.com/s/wZpO74_NJvlwBbI9uvEhWw)
- [手把手教你搞定浙江电信IPTV融合：安安稳稳看电视](https://zeaurx.com/archives/iptv)

### 视频教程

- [旁路由 IPTV 插件使用篇](https://www.bilibili.com/video/BV1ioiKBNE8t/)
- [组播转单播系列第二期：借助 rtp2httpd 插件实现全家设备观看 iptv](https://www.bilibili.com/video/BV1Zhr4B3ELy/)

## 相关软件

### IPTV 播放器

#### 电视直播TV mytv-android

- 项目地址：<https://github.com/mytv-android/mytv-android>
- 配合 rtp2httpd 使用教程：<https://mytv-android.github.io/mytv-doc/rtp2httpd>

Android 平台 IPTV 播放器，支持 M3U 播放列表、FCC 快速换台、EPG 电子节目单、时移回看、rtp2httpd [视频快照](../guide/video-snapshot.md) 等功能。

#### LiteTV

- 项目地址：<https://github.com/vibe4free/LiteTV>

面向 Android TV / Google TV 的极简 IPTV 直播播放器，针对遥控器操作深度优化，交互接近机顶盒原版习惯。支持 M3U / TXT 播放列表、EPG 电子节目单、频道分组与收藏，可通过网页远程配置直播源和 EPG。换台复用播放器实例，起播与切换速度接近 rtp2httpd 内置 Web 播放器。

#### APTV

- 项目地址：<https://aptv.wegic.app>

苹果生态里体验很突出的 IPTV M3U 播放器，覆盖 iPhone、iPad、Mac、Apple Vision、Apple TV、Apple Watch 等设备。支持 M3U 播放列表、EPG 电子节目单、iCloud 配置同步、实时预览、回看、多源配置、4K/HDR/HLG、画中画、AirPlay/DLNA 投屏等功能，并支持组播 FCC 快速换台优化。

#### 源匣 SrcBox

- 项目地址：<https://github.com/CGG888/SrcBox>

Windows 平台 IPTV 播放器，基于 libmpv 播放内核和 WPF 原生界面。支持 M3U 播放列表、FCC 快速切台、EPG 电子节目单、时移回看、UDP 组播优化、rtp2httpd [视频快照](../guide/video-snapshot.md) 等功能。

#### 极光视界 Aurora TV

- 项目地址：<https://github.com/heavenke/AuroraTV-Public>
- 官网：<https://aurora-tv.com>

基于原生 Android TV 开发的多媒体聚合播放平台，兼容 Android TV、机顶盒、手机、平板、车机，支持遥控器、键盘与触屏操作。直播支持 M3U/TXT 聚合、多线路切换、EPG 电子节目单（XMLTV、DIYP、超级直播格式）和回放时移，并针对 rtp2httpd 的 HTTP TS / FCC 快速换台做了专项适配。同时可接入飞牛影视、Emby、Jellyfin 等影视服务器、网盘和 TVBox 点播源。

#### IPTV 影视 iptvys

- 项目地址：<https://github.com/yydewf/iptvys/>

基于蜂蜜影视（TVBox）的定制影视播放器，支持通过 rtp2httpd 代理 RTSP 源。开启 RTSP 代理并配置 rtp2httpd 地址后，可播放 rtp2httpd 代理的 RTSP 点播节目，并支持获取节目时长、进度条拖动、快进快退等功能。

### IPTV 订阅和频道工具

#### 频道哨兵 Channel Sentinel

- 项目地址：<https://github.com/CGG888/channel-sentinel>

基于 Docker 的 IPTV 单播/组播批量扫描检测工具。主要功能：

- 批量导入组播流地址，自动检测在线状态、分辨率、编码、帧率等信息
- 支持按在线/离线筛选，按频道名或地址搜索
- 导出为 TXT 或 M3U 格式（M3U 支持 FCC 参数、catchup 回看地址）
- 同名频道按质量优先排序（组播 4K > HD > SD > 单播）
- 版本管理，支持保存和加载检测结果

#### IPTV 工具箱 iptv-tool

- 项目地址：<https://github.com/taksssss/iptv-tool>

基于 Docker 部署的 IPTV 综合管理工具箱，集 EPG 节目单管理、直播源管理、台标管理于一体。主要功能：

- 支持 DIYP/百川、超级直播、xmltv 等多种格式
- 直播源聚合（TXT/M3U）、测速校验、直播源代理
- 台标模糊匹配，支持 tvbox 接口
- 频道别名、正则表达式匹配，支持繁体中文
- 定时更新数据、缓存支持（Memcached/Redis）

#### IPTV Sniffer Web

- 项目地址：<https://github.com/roninriddle/IPTV-Sniffer-Web>

适用于 OpenWrt / iStoreOS / 飞牛 NAS / 其它 Linux Docker 宿主机的 IPTV 组播嗅探、运营商频道发现与 rtp2httpd 播放列表统一工作台。支持从机顶盒开机流量中解析频道表和 FCC 参数，也支持网页选择网卡实时嗅探组播流、识别编码/分辨率/截图/EPG，并导出直连 M3U、rtp2httpd 外部源 M3U、JSON、TXT、CSV 等格式。

#### IPTV-channels（四川电信）

- 项目地址：<https://github.com/mytv-android/IPTV-channels>

基于 Docker 的 IPTV 订阅获取工具，针对四川电信，自动从 IPTV 内网获取节目地址和 EPG，并生成包含 FCC、FEC 和单播回看地址的 M3U 播放列表。

#### luci-app-iptv-channels（四川电信）

- 项目地址：<https://github.com/jiang7177/sciptv-channels>

上述 IPTV-channels 的 OpenWrt LuCI 移植版，无需 Docker，直接在路由器上运行。通过 IPTV 线路向电信 EPG 服务器认证，抓取频道组播地址、时移回放地址和 FCC/FEC 参数，生成指向 rtp2httpd 的 M3U / TXT 播放列表和 XMLTV 节目单，并通过内置 HTTP 服务供播放器直接订阅。支持 LuCI 管理界面、定时自动更新，以及通过嗅探机顶盒认证流量自动获取认证参数。

#### iptv-cd-telecom（四川电信）

- 项目地址：<https://github.com/suzukua/iptv-cd-telecom>

成都/四川电信 IPTV 直播源项目，提供官方单播源和组播转单播两种接入方式，支持回看时移、FCC 快速换台、EPG 电子节目单，兼容 tvbox、KODI、APTV、mytv-android 等主流播放器。提供在线播放列表生成服务，可自定义 FCC、RTSP 代理、r2h-token 等参数。

#### beijing-unicom-iptv-playlist（北京联通）

- 项目地址：<https://github.com/zzzz0317/beijing-unicom-iptv-playlist>

北京联通 IPTV 播放列表，每日自动更新。提供组播、单播、RTSP 等多种格式的 M3U 播放列表，支持时移回看和 EPG。配套在线播放链接生成器和 Python 转换工具（generator.py），可灵活自定义直播源、时移源、代理地址等参数，支持 Flask/FastAPI 动态服务部署。

#### plsy1/iptv（山东联通）

- 项目地址：<https://github.com/plsy1/iptv>

山东联通 IPTV 播放列表，覆盖济南、青岛、烟台、潍坊等山东各地市的组播源，同时提供单播源（APTV、酷九、rtp2httpd 多种格式）。配套机顶盒登录鉴权模拟、EPG 节目单、RTSP 代理、数据抓取与 M3U 生成等工具。

#### SDU-IPTV-PRO（山东 IPTV）

- 项目地址：<https://github.com/sggc/SDU-IPTV-PRO>

山东 IPTV 播放列表项目，汇集山东联通、山东移动、山东电信三大运营商的 IPTV 内网直播源，并按各地市用户收视习惯做本地化频道排序。提供通用版和各地市版 M3U，覆盖山东联通组播/单播、山东移动 HTTP/RTSP 单播、山东电信单播等来源，并配套聚合型 EPG。山东联通组播源可配合 rtp2httpd 转为 HTTP 流，并支持 FCC（快速频道切换）参数，起播与换台体验接近单播。

#### Shanghai-IPTV（上海电信）

- 项目地址：<https://github.com/ihipop/Shanghai-IPTV>

上海电信 IPTV 组播节目单管理工具，基于 PHP + SQLite，支持 TXT 格式导入和 M3U8 格式导出。支持多线路、多清晰度（4K/HD/SD/LD）、多 EPG 源映射、UDPXY/rtp2httpd 转换、FCC 快速换台、台标管理等功能，可通过 PHP 内置服务器提供在线播放列表服务。

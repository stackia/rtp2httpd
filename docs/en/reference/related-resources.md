# Related Tutorials and Software

This page aggregates community-contributed IPTV setup tutorials, companion tools, and player software to help users quickly find needed resources.

> [!NOTE]
> The following resources are contributed and maintained by community users and are not part of the rtp2httpd project itself. For issues, please contact the respective project maintainers.

## IPTV Setup Tutorials

If you are new to setting up IPTV multicast forwarding services and unfamiliar with related networking concepts (DHCP authentication, routing, multicast, firewalls), you can refer to the following tutorials:

- [Zhejiang Hangzhou Telecom IPTV Intranet Integration Tutorial: Watch IPTV on Any Device in Your LAN](https://baiyun.me/zhejiang-hangzhou-telecom-iptv)
- [Automatically Capture IPTV Unicast Addresses for Time-shift Playback](https://www.bandwh.com/net/2571.html)
- [K2P Using rtp2httpd to Flash OpenWrt for Single-line Dual-network Integration to Perfectly Watch IPTV - Simple Detailed Guide](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8457970&fromuid=402348)
- [Chongqing Telecom IPTV Intranet Integration Packet Capture rtp2httpd](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8457356&fromuid=402348)
- [Zhejiang Telecom IPTV Multicast to Unicast rtp2httpd to Remove Screen Artifacts](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8452510&fromuid=402348)
- [Using Rtp2httpd Cool 9 Zhejiang Telecom IPTV Unicast Playback](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8453715&fromuid=402348)
- [Shanghai Telecom ONT Stick / ONU Bridge Mode: Internet + IPTV STB + udpxy/rtp2httpd + VoIP on OpenWrt](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8268077&fromuid=402348)
- [Shanghai Telecom SDN ONT Bridge Mode + ASUS Router Single-Line Multiplexing + Merlin Firmware + rtp2httpd with FCC Enabled](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8467200&fromuid=402348)
- [iKuai Main Router + rtp2httpd (Running on LAN Device) with FCC Enabled](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8469614&fromuid=402348)
- [Chengdu Telecom IPTV Multicast-to-Unicast on openwrt/immortalwrt with rtp2httpd](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8468805&fromuid=402348)
- [Watching IPTV with rtp2httpd Installed in a RouterOS Container](https://www.right.com.cn/forum/forum.php?mod=viewthread&tid=8470410&fromuid=402348)
- [Hunan Telecom OpenWrt Dialing IPTV Complete Tutorial | Intranet Integration Multicast-to-Unicast + Unicast Playback All Settled](https://mp.weixin.qq.com/s/_hEVbrgHll_qIePXGtATTw)
- [Ultimate World Cup IPTV Setup: rtp2httpd + VLAN Single-Line Multiplexing + Watch on All Devices](https://mp.weixin.qq.com/s/zwPMAkIaHhQ2R6FsuVl0ZQ)
- [Key Concepts You Will Encounter When Tinkering with IPTV: IGMP Snooping, IGMP Proxy, and Flooding Explained](https://mp.weixin.qq.com/s/oKS-tl1-hqgcZ_H01CTtXQ)
- [What Are FCC and FEC in IPTV? Why Are Some Sources "Much More Advanced"?](https://mp.weixin.qq.com/s/5l2Cg204YdqtWAV-RnqiYw)
- [The Final Step of IPTV Tinkering: Different Ways to Write Playlists, Explained in One Article](https://mp.weixin.qq.com/s/wZpO74_NJvlwBbI9uvEhWw)
- [Step-by-Step Guide to Zhejiang Telecom IPTV Integration: Watch TV with Peace of Mind](https://zeaurx.com/archives/iptv)

### Video Tutorials

- [Bypass Router IPTV Plugin Usage Guide](https://www.bilibili.com/video/BV1ioiKBNE8t/)
- [Multicast-to-Unicast Series Episode 2: Use rtp2httpd Plugin to Watch IPTV on All Household Devices](https://www.bilibili.com/video/BV1Zhr4B3ELy/)

## Related Software

### IPTV Players

#### mytv-android

- Project: <https://github.com/mytv-android/mytv-android>
- Setup guide for use with rtp2httpd (Chinese): <https://mytv-android.github.io/mytv-doc/rtp2httpd>

Android IPTV player with support for M3U playlists, FCC fast channel switching, EPG electronic program guide, time-shift playback, rtp2httpd [video snapshots](../guide/video-snapshot.md), and more.

#### LiteTV

- Project: <https://github.com/vibe4free/LiteTV>

Minimal IPTV live player for Android TV / Google TV, deeply optimized for remote control and close to native set-top box operation. Supports M3U / TXT playlists, EPG, channel groups and favorites, plus a built-in web UI for configuring live sources and EPG. Channel switching reuses the player instance, with start and switch speed close to rtp2httpd's built-in web player.

#### APTV

- Project: <https://aptv.wegic.app>

IPTV M3U player with a polished Apple ecosystem experience, covering iPhone, iPad, Mac, Apple Vision, Apple TV, and Apple Watch. It supports M3U playlists, EPG, iCloud configuration sync, live preview, catch-up playback, multiple source configurations, 4K/HDR/HLG, Picture in Picture, AirPlay/DLNA casting, and multicast FCC fast channel switching optimization.

#### SrcBox

- Project: <https://github.com/CGG888/SrcBox>

Windows IPTV player based on libmpv playback engine and WPF native interface. Supports M3U playlists, FCC fast channel switching, EPG electronic program guide, time-shift playback, UDP multicast optimization, rtp2httpd [video snapshots](../guide/video-snapshot.md), and more.

#### Aurora TV

- Project: <https://github.com/heavenke/AuroraTV-Public>
- Website: <https://aurora-tv.com>

Multimedia aggregation player built natively for Android TV, compatible with Android TV, set-top boxes, phones, tablets, and car head units, with remote control, keyboard, and touch support. For live TV it supports M3U/TXT aggregation, multiple source lines, EPG (XMLTV, DIYP, and Super Live formats), and catch-up/time-shift playback, with dedicated optimizations for rtp2httpd HTTP TS / FCC fast channel switching. It can also connect to media servers such as fnOS, Emby, and Jellyfin, cloud drives, and TVBox VOD sources.

#### iptvys

- Project: <https://github.com/yydewf/iptvys/>

Customized media player based on the Honey TV (TVBox) build, with support for RTSP sources proxied through rtp2httpd. After enabling RTSP proxy and setting the rtp2httpd address, it can play RTSP VOD programs through rtp2httpd and supports duration metadata, timeline seeking, fast-forward, and rewind.

### IPTV Subscription and Channel Tools

#### Channel Sentinel

- Project: <https://github.com/CGG888/channel-sentinel>

Docker-based IPTV unicast/multicast batch scanning and detection tool. Main features:

- Batch import multicast stream addresses, automatically detect online status, resolution, encoding, frame rate, etc.
- Filter by online/offline status, search by channel name or address
- Export as TXT or M3U format (M3U supports FCC parameters and catchup playback addresses)
- Channels with the same name prioritized by quality (multicast 4K > HD > SD > unicast)
- Version management, supports saving and loading detection results

#### iptv-tool

- Project: <https://github.com/taksssss/iptv-tool>

Docker-based comprehensive IPTV management toolbox integrating EPG program guide management, live source management, and channel logo management. Main features:

- Supports multiple formats including DIYP/Baichuan, Super Live, XMLTV, and more
- Live source aggregation (TXT/M3U), speed testing and validation, live source proxying
- Fuzzy channel logo matching, supports tvbox interface
- Channel aliases, regex matching, supports Traditional Chinese
- Scheduled data updates, caching support (Memcached/Redis)

#### IPTV Sniffer Web

- Project: <https://github.com/roninriddle/IPTV-Sniffer-Web>

IPTV multicast sniffing, operator channel discovery, and rtp2httpd playlist workbench for OpenWrt / iStoreOS / fnOS NAS / other Linux Docker hosts. It can parse channel lists and FCC parameters from set-top box startup traffic, sniff multicast streams from a selected network interface in the Web UI, detect encoding/resolution/screenshots/EPG, and export direct M3U, rtp2httpd external-source M3U, JSON, TXT, CSV, and other formats.

#### IPTV-channels (Sichuan Telecom)

- Project: <https://github.com/mytv-android/IPTV-channels>

Docker-based IPTV subscription acquisition tool for Sichuan Telecom. Automatically fetches channel addresses and EPG from the IPTV intranet and generates M3U playlists with FCC, FEC, and unicast playback addresses.

#### luci-app-iptv-channels (Sichuan Telecom)

- Project: <https://github.com/jiang7177/sciptv-channels>

OpenWrt LuCI port of the IPTV-channels tool above that runs directly on the router without Docker. It authenticates with the Telecom EPG server over the IPTV line, fetches multicast addresses, time-shift playback addresses, and FCC/FEC parameters, then generates M3U / TXT playlists pointing to rtp2httpd plus an XMLTV program guide, served by a built-in HTTP server for players to subscribe to directly. Features include a LuCI management UI, scheduled automatic updates, and automatic discovery of authentication parameters by sniffing set-top box authentication traffic.

#### iptv-cd-telecom (Sichuan Telecom)

- Project: <https://github.com/suzukua/iptv-cd-telecom>

Chengdu/Sichuan Telecom IPTV live source project offering both official unicast sources and multicast-to-unicast access methods. Supports time-shift playback, FCC fast channel switching, and EPG electronic program guide. Compatible with mainstream players including tvbox, KODI, APTV, and mytv-android. Provides an online playlist generation service with customizable FCC, RTSP proxy, r2h-token, and other parameters.

#### beijing-unicom-iptv-playlist (Beijing Unicom)

- Project: <https://github.com/zzzz0317/beijing-unicom-iptv-playlist>

Beijing Unicom IPTV playlist, updated automatically every day. Provides M3U playlists in multiple formats including multicast, unicast, and RTSP, with support for time-shift playback and EPG. Includes a companion online playback link generator and Python conversion tool (generator.py) for flexible customization of live sources, time-shift sources, proxy addresses, and other parameters. Supports Flask/FastAPI dynamic service deployment.

#### plsy1/iptv (Shandong Unicom)

- Project: <https://github.com/plsy1/iptv>

Shandong Unicom IPTV playlist covering multicast sources for cities across Shandong province including Jinan, Qingdao, Yantai, and Weifang. Also provides unicast sources in multiple formats (APTV, Cool 9, rtp2httpd). Includes companion tools for set-top box login authentication simulation, EPG program guide, RTSP proxy, data capture, and M3U generation.

#### SDU-IPTV-PRO (Shandong IPTV)

- Project: <https://github.com/sggc/SDU-IPTV-PRO>

Shandong IPTV playlist project aggregating intranet live sources from Shandong Unicom, Shandong Mobile, and Shandong Telecom, with localized channel ordering for different cities. It provides general and city-specific M3U playlists covering Shandong Unicom multicast/unicast, Shandong Mobile HTTP/RTSP unicast, Shandong Telecom unicast, and companion aggregated EPG sources. The Shandong Unicom multicast sources can be converted to HTTP streams with rtp2httpd and include FCC (Fast Channel Change) parameters, giving startup and channel switching behavior close to unicast.

#### Shanghai-IPTV (Shanghai Telecom)

- Project: <https://github.com/ihipop/Shanghai-IPTV>

Shanghai Telecom IPTV multicast program guide management tool based on PHP + SQLite. Supports TXT format import and M3U8 format export. Features include multiple sources, multiple resolutions (4K/HD/SD/LD), multiple EPG source mapping, UDPXY/rtp2httpd conversion, FCC fast channel switching, channel logo management, and more. Can serve online playlists via PHP's built-in web server.

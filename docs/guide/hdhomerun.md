# HDHomeRun 模拟

rtp2httpd 可以模拟 HDHomeRun 协议。启用后，你可以在 Plex、Emby、Jellyfin 等客户端中收看直播，并使用客户端的录制功能保存节目。

**如果客户端支持 M3U，建议优先使用 [M3U 播放列表](./m3u-integration.md)**。直接添加 `http://服务器地址:5140/playlist.m3u` 即可，无需启用 HDHomeRun 模拟。

> [!IMPORTANT]
> rtp2httpd 提供已接入的所有频道，不做转码。HDHomeRun 客户端通常预期收到 MPEG-TS（组播、RTSP 或 HTTP TS），HLS、FLV、MP4 等其他格式能否播放和录制取决于客户端。

## 启用

先按 [M3U 播放列表集成](./m3u-integration.md) 配置好频道，再打开开关：

```ini
[global]
hdhomerun = yes
```

浏览器访问 `http://服务器地址:5140/discover.json` 能看到设备信息，`/lineup.json` 能看到频道列表，说明已经生效。

## 手动添加设备

模拟设备仅支持手动添加。如果设置了 `r2h-token`，请使用[带专用密钥的地址](#与鉴权配合使用)。

1. 在客户端的直播电视设置中添加调谐器，类型选择 HDHomeRun
2. 输入设备地址 `http://服务器地址:5140`。如果客户端只接受主机名和端口，填写 `服务器地址:5140`
3. 加载频道后，选择 XMLTV 作为节目指南来源，填写 `http://服务器地址:5140/epg.xml`
4. 核对频道与节目指南的对应关系，保存

如果配置了 `app-path-prefix`，设备地址和节目指南地址都要带上该前缀，例如 `服务器地址:5140/app/rtp2httpd`。

节目指南来自 M3U 头部的 `x-tvg-url`。没有配置时 `/epg.xml` 不可用，请在客户端另选节目指南来源。

rtp2httpd 将 `maxclients` 上报为调谐器数量（`TunerCount`），所有客户端共用这个连接上限。如果同时还有其他播放器在使用，建议适当调大。

## 频道列表规则

- **合并**：分组和名称都相同的条目，以及同一条目下的多个 URL，视为同一频道的多条线路。rtp2httpd 使用其中第一条 MPEG-TS 线路，没有时使用第一条线路。格式按 URL 的扩展名判断，没有已知扩展名时视为 MPEG-TS
- **HTTPS**：rtp2httpd 不代理 `https://` 直播源，这些线路不会出现
- **回看**：`catchup-source` 不会作为频道出现
- **频道号**：优先使用 `tvg-chno`，支持 `5` 和 `5.1` 两种写法。没有频道号的频道按播放列表顺序，从 1 开始依次取未被占用的整数
- **频道号冲突**：多个频道的 `tvg-chno` 相同时，排在前面的保留，其余重新分配，并在日志中给出警告

```txt
#EXTINF:-1 tvg-id="CCTV1" tvg-chno="1" group-title="央视",CCTV-1
rtp://239.253.64.120:5140
```

> [!TIP]
> 建议为每个频道设置 `tvg-chno`。自动分配的频道号会随播放列表的增删而变化，可能导致客户端中的频道与节目指南不再匹配。

重载配置或刷新外部 M3U 后，rtp2httpd 会立即更新频道列表。如果客户端仍显示旧列表，请重新扫描频道。外部 M3U 首次加载完成前，`/lineup.json` 返回 503，避免客户端误以为频道已被清空。

## 设备标识

客户端可以通过 `DeviceID` 识别模拟设备。该标识默认由本机的 machine-id（没有时使用网卡 MAC 地址）和第一个监听端口派生，重启后不变，同一台机器上不同端口的实例也不会冲突。

如果标识会随环境改变，例如使用 bridge 网络的 Docker 容器在重建后，可以固定下来：

```ini
[global]
lan-device-id = living-room
lan-device-name = 客厅 IPTV
```

`lan-device-id` 可以是任意文本，同一局域网内的多个实例要使用不同的值。

## 与鉴权配合使用

设置 `r2h-token` 后，HDHomeRun 接口也需要鉴权。客户端如果支持在设备地址中指定路径，可以使用专用密钥。

1. 在浏览器打开 `http://服务器地址:5140/discover.json?r2h-token=你的令牌`
2. 找到返回内容中的 `BaseURL`，形如 `http://服务器地址:5140/hdhomerun/<密钥>`
3. 在客户端中将完整的 `BaseURL` 填为设备地址，节目指南填写 `<BaseURL>/epg.xml`

该密钥由 `r2h-token` 派生，只能读取频道列表、播放直播和获取节目指南，不能访问状态页、播放器、回看和其他地址。修改 `r2h-token` 后密钥随之失效，需要重新添加设备。

> [!WARNING]
> - 持有该地址的人就能收看全部直播频道，请像令牌一样保管，并使用足够长的随机令牌
> - HTTP 是明文传输，请勿通过公网使用该地址

设置了 `hostname` 时，局域网设备除了使用该主机名，也可以直接用服务器的 IP 地址访问设备接口和直播流，前提是它与服务器在同一子网。其他地址仍严格检查 `hostname`。

## 与 DLNA 的关系

HDHomeRun 模拟与 DLNA 功能互相独立，可以单独或同时启用。两者的设备标识不同，地址也互不重叠：HDHomeRun 使用根路径下的 `discover.json` 等地址，DLNA 使用 `/dlna/` 开头的地址。DLNA 播放器的设备列表中不会出现 HDHomeRun 设备。

## 相关文档

- [M3U 播放列表集成](./m3u-integration.md)
- [公网访问建议](./public-access.md)
- [配置参数详解](../reference/configuration.md)

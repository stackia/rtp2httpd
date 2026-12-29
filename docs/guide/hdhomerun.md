# 接入 Plex（HDHomeRun 模拟）

rtp2httpd 可以把自己模拟成一台 HDHomeRun 网络调谐器。Plex 等支持 HDHomeRun 的 DVR 软件会把它当作电视卡，直接收看和录制 M3U 中的直播频道。

> [!IMPORTANT]
> 直播源需要是 MPEG-TS 格式（组播、RTSP 或 HTTP TS），rtp2httpd 不做转码。URL 以 `.m3u8`、`.flv`、`.mp4` 等结尾的线路不会出现在频道列表中。

## 启用

先按 [M3U 播放列表集成](./m3u-integration.md) 配置好频道，再打开开关：

```ini
[global]
hdhomerun = yes

# 可选：允许局域网内的软件自动发现，不开启时可手动添加
hdhomerun-discovery = yes
```

浏览器访问 `http://服务器地址:5140/discover.json` 能看到设备信息，`/lineup.json` 能看到频道列表，说明已经生效。

## 在 Plex 中添加

1. 进入 Plex 的「设置 → Live TV & DVR」，点击添加设备
2. 如果列表中没有自动出现 rtp2httpd，选择手动输入地址，填写 `服务器地址:5140`
3. 频道扫描完成后，选择 XMLTV 作为节目指南，填写 `http://服务器地址:5140/epg.xml`
4. 核对频道与节目指南的对应关系，保存

如果配置了 `app-path-prefix`，设备地址和节目指南地址都要带上该前缀，例如 `服务器地址:5140/app/rtp2httpd`。

节目指南来自 M3U 头部的 `x-tvg-url`。没有配置时 `/epg.xml` 不可用，需要在 Plex 中另选节目指南来源。

`maxclients` 就是上报给 Plex 的调谐器数量，所有客户端共用这个上限。如果同时还有其他播放器在使用，建议适当调大。

## 频道列表规则

- **合并**：分组和名称都相同的条目，以及同一条目下的多个 URL，视为同一频道的多条线路。Plex 使用其中第一条 MPEG-TS 线路
- **回看**：`catchup-source` 不会作为频道出现
- **频道号**：优先使用 `tvg-chno`，支持 `5` 和 `5.1` 两种写法。没有频道号的频道按播放列表顺序，从 1 开始依次取未被占用的整数
- **频道号冲突**：多个频道的 `tvg-chno` 相同时，排在前面的保留，其余重新分配，并在日志中给出警告

```txt
#EXTINF:-1 tvg-id="CCTV1" tvg-chno="1" group-title="央视",CCTV-1
rtp://239.253.64.120:5140
```

> [!TIP]
> 建议为每个频道设置 `tvg-chno`。自动分配的频道号会随播放列表的增删而变化，Plex 中的频道对应关系也会随之错位。

重载配置或外部 M3U 更新后，频道列表立即更新，但 Plex 需要重新扫描频道才会看到变化。外部 M3U 首次加载完成前，`/lineup.json` 返回 503，避免 Plex 误以为频道已被清空。

## 局域网自动发现

`hdhomerun-discovery` 开启后，rtp2httpd 应答 HDHomeRun 原生发现协议（UDP 65001），并通过 SSDP（UDP 1900）通告设备。请求只有来自所选网卡的同一子网才会得到应答。

默认使用所有带有私有 IPv4 地址的网卡，并排除 `upstream-interface` 系列选项指定的网卡。如果自动选择不合适，可以手动指定：

```ini
[global]
lan-interface = br-lan
```

自动发现依赖广播和组播，不能跨越子网，也不支持 IPv6。Docker 需要使用 host 网络模式。这些情况下仍可手动添加设备。

原生协议的控制功能（TCP 65001）没有实现，只能通过原生协议取流的旧软件无法使用。

## 设备标识

Plex 依靠 DeviceID 识别设备。它默认由本机的 machine-id（没有时使用网卡 MAC 地址）和第一个监听端口派生，重启后不变，同一台机器上不同端口的实例也不会冲突。

如果标识会随环境改变，例如使用 bridge 网络的 Docker 容器在重建后，可以固定下来：

```ini
[global]
lan-device-id = living-room
lan-device-name = 客厅 IPTV
```

`lan-device-id` 可以是任意文本，同一局域网内的多个实例要使用不同的值。

## 与鉴权配合使用

设置了 `r2h-token` 后，上述地址同样需要令牌，而 Plex 无法携带它。此时改用包含专用密钥的地址：

1. 在浏览器打开 `http://服务器地址:5140/discover.json?r2h-token=你的令牌`
2. 找到返回内容中的 `BaseURL`，形如 `http://服务器地址:5140/hdhomerun/<密钥>`
3. 在 Plex 中以它作为设备地址，节目指南填写 `<BaseURL>/epg.xml`

该密钥由 `r2h-token` 派生，只能读取频道列表、播放直播和获取节目指南，不能访问状态页、播放器、回看和其他地址。修改 `r2h-token` 后密钥随之失效，需要重新添加设备。

> [!WARNING]
> - 持有该地址的人就能收看全部直播频道，请像令牌一样保管，并使用足够长的随机令牌
> - 设置 `r2h-token` 后，即使开启了 `hdhomerun-discovery` 也会自动停用，否则密钥会泄露给整个局域网。移除 `r2h-token` 并重载配置后恢复
> - HTTP 是明文传输，不要用这种方式让 Plex 跨公网访问

设置了 `hostname` 时，局域网设备除了使用该主机名，也可以直接用服务器的 IP 地址访问设备接口和直播流，前提是它与服务器在同一子网。其他地址仍严格检查 `hostname`。

## 与 DLNA 的关系

HDHomeRun 模拟与 DLNA 功能互相独立，可以单独或同时启用。两者的设备标识不同，地址也互不重叠：HDHomeRun 使用根路径下的 `discover.json` 等地址，DLNA 使用 `/dlna/` 开头的地址。DLNA 播放器的设备列表中不会出现 HDHomeRun 设备。

## 相关文档

- [M3U 播放列表集成](./m3u-integration.md)
- [公网访问建议](./public-access.md)
- [配置参数详解](../reference/configuration.md)

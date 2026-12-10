# HLG ATC-SEI 修正（实验性）

部分 IPTV 编码器会把 HEVC 的 `transfer_characteristics` 标成 `0`（unspecified），只把真实值塞在一条 ATC（Alternative Transfer Characteristics）SEI 里：

```
00 00 01 4E 01 93 01 00
-----------------------  NAL 起始码 + NAL 头(type 39) + payloadType 147 + payloadSize 1 + value 0
```

于是 Kodi、ffmpeg 这类按 VUI/SEI 判色的播放器会把这路 HDR 流当成 SDR 播：4K HLG 频道暗部发灰、高光发白、整体偏淡。修好编码器遥遥无期，最省事的办法是在转发链路里把那一个字节改掉。

## 原理

rtp2httpd 不改码流结构，只把 ATC SEI 的 payload 值 `0` 原地替换成 `18`（HLG，ARIB STD-B67）：

| 项目 | 是否改变 |
| --- | --- |
| 包长 / 帧结构 / PES / TS 结构 | 不变 |
| 时序、缓冲、时延 | 不变（纯字节替换，无重编码） |
| 其他流 | 完全不参与（未命中清单时零开销） |

SEI 消息是定长的 8 字节特征串，替换的是最后一个字节，所以改写后消息本身依然合法——除了判色逻辑，没有解析器会察觉到差异。

## 开启方式

```bash
rtp2httpd -l 0.0.0.0 5140 --hlg-fix-list /etc/rtp2httpd-hlg.list
```

或写进配置文件：

```ini
[global]
# 关闭时不配置此项
hlg-fix-list = /etc/rtp2httpd-hlg.list
```

清单文件是纯文本，一行一个**上游 URL 子串**，`#` 开头为注释：

```
# 本地 IPTV 的 4K HLG 频道
239.94.0.114:5140
239.94.0.115:5140
```

匹配对象是上游请求 URL，因此同一行可以同时覆盖 `/udp/`、`/rtp/`、带 `?fcc=` 的快速换台请求，以及同一地址的回看请求（smil / RTSP）。清单在启动时读入内存，配置重载（`/status` 里的重载动作）会重新读取；文件不存在只是让功能保持关闭，不会导致启动失败。

## 覆盖范围

| 链路 | 是否生效 | 说明 |
| --- | --- | --- |
| 组播直播 | 是 | 走 `rtp_queue_buf_direct` 出口 |
| FCC 单播追帧 → 组播 | 是 | 单播段与组播段共用同一出口 |
| FEC 恢复包 | 是 | FEC 重建的包绕过常规出口，单独补了一次调用 |
| RTSP / 回看（smil） | 是 | 与直播共用 `stream_process_rtp_payload` 之后的同一个出口 |
| HTTP 代理（`/http/...`） | 否 | 那是普通 HTTP 源，色彩标记由上游自己负责，不该由本机改写 |

## 验证方法

1. 日志确认清单已加载：`hlgfix: 3 pattern(s) loaded from [/etc/rtp2httpd-hlg.list]`
2. 打开命中频道时出现：`hlgfix: enabled for [/udp/239.94.0.114:5140]`
3. 断开连接时出现：`hlgfix: stream closed, ATC SEI rewritten=8`（数量随 GOP 长度变化）
4. 播放端复核：`ffprobe -show_entries stream=color_transfer` 应从 `unknown`/`unspecified` 变成 `arib-std-b67`

## 使用注意

> [!WARNING]
> 这是针对编码器缺陷的兜底手段，不是"让非 HLG 流变 HLG"的开关。清单里写错频道，会把 SDR 内容错误标成 HLG，播放端反而过曝、偏色。

- 只在**确认该频道确实是 HLG**、且播放器把它当 SDR 播的情况下才加入清单。
- 同一组播地址的不同封装（`/udp/`、`/rtp/`）都在覆盖范围内，不必重复写。
- 若上游后来修好了编码器，把清单清空即可，无需改代码。
- 清单规模建议保持在几十条以内：每条流每包做一次 8 字节特征匹配，成本可忽略，但没必要给全站开。

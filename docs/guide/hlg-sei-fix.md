# HLG ATC SEI 修正

部分 IPTV 的 HLG 码流会在 SPS VUI 中正确标注 BT.2020 / HLG，但 ATC（Alternative Transfer Characteristics）SEI 里的 `transfer_characteristics` 仍写成 `0`（unspecified）。Kodi 等播放器读到这个 SEI 后会按 SDR 处理，导致 HLG 视频没有触发 HDR 显示链路，画面发灰。

rtp2httpd 可以在转发时把这个矛盾的 ATC 值原地改成 `18`（HLG / ARIB STD-B67）。改写只动 SEI 负载中的一个字节，不改变包长、时序和封装，也不缓存媒体。

## 启用方式

该功能默认关闭。在启动参数或配置文件中开启：

```bash
rtp2httpd --hlg-fix ...
```

```ini
hlg-fix = yes
```

这是服务端全局开关，不需要在 M3U 或播放地址上添加额外参数。同一服务端下的所有客户端使用同一套判定逻辑。

## 判定逻辑

开启 `--hlg-fix` 后，rtp2httpd 对每个视频 PID 独立判定：

1. 从 TS 负载中拼出 HEVC SPS，解析其中的 VUI `colour_description`。
2. 只有 VUI 明确为 `colour_primaries=9`（BT.2020）、`transfer_characteristics=18`（HLG）、`matrix_coefficients=9`（BT.2020 non-constant）时，才允许改写该 PID 的 ATC SEI。
3. 在该 PID 中遇到 ATC `transfer_characteristics=0` 时，将其原地改为 `18`。
4. 如果先看到的是 ATC `18`，且当前数据块中没有需要修正的 `0`，则标记该 PID 已经正确，停止后续扫描。

SDR（BT.709 VUI）、PQ（HDR10）、没有 colour description、SPS 解析失败、H.264 以及非 TS 数据均不会改写。VUI 不明确时按安全失败处理，保持原流不变。

每个 PID 只解析一次 SPS。判定结果会一直沿用到该路流结束；如果运营商在流中途切换 SPS，需要重新建立该路流才会重新判定。

## 日志

开启后可在日志中看到判定结果，例如：

```text
hlgfix: [stream] PID 0x0100 VUI HLG confirmed (primaries=9 transfer=18 matrix=9), ATC rewrite armed
hlgfix: [stream] PID 0x0100 first ATC SEI rewritten after 128 KB
hlgfix: [stream] PID 0x0101 VUI not HLG (primaries=-1 transfer=-1 matrix=-1), ATC left untouched
hlgfix: [stream] PID 0x0100 already HLG (value 18), left untouched
```

- `VUI HLG confirmed`：VUI 三项均匹配，允许改写。
- `VUI not HLG`：VUI 不存在或不是 BT.2020 / HLG，该 PID 不改写。
- `already HLG`：码流本身已经写了 ATC `18`，后续不再扫描。

## 适用范围与限制

- 仅处理 MPEG-TS 中的 HEVC 视频 PID；H.264、纯音频和非 TS 输入不受影响。
- 最多跟踪 16 个视频 PID；超出范围的 PID 不参与判定。
- 每个 PID 的 SPS 缓冲上限为 256 字节，每路流额外内存约 4.4 KB。
- 改写发生在转发出口，不增加转发延迟；实测单核开销约 0.05%。
- 该功能只修正 ATC SEI 与 VUI 不一致的问题，不负责把 SDR 内容转换成 HDR，也不会改变编码器输出的实际亮度范围。

## 适用场景

当播放器把 HLG 频道识别成 SDR，而同一路流的 SPS VUI 已经标注为 BT.2020 / HLG 时，可以开启此选项。若 VUI 本身也是 SDR 或未标注，则说明码流不是 HLG，此功能不会也不应该改写。

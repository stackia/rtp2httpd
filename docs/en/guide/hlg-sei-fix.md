# HLG ATC-SEI Fix (Experimental)

Some IPTV encoders mark HEVC as `transfer_characteristics = 0` (unspecified) and only carry the real value inside an ATC (Alternative Transfer Characteristics) SEI message:

```
00 00 01 4E 01 93 01 00
-----------------------  NAL start code + NAL header (type 39) + payloadType 147 + payloadSize 1 + value 0
```

Players that classify by VUI/SEI — Kodi, ffmpeg and everything built on them — therefore treat this HDR stream as SDR: on 4K HLG channels the shadows go grey, highlights wash out and the whole picture looks flat. Fixing the encoder is out of reach, so the cheapest option is to rewrite that single byte on the relay.

## How it works

rtp2httpd leaves the bitstream structure untouched and only replaces the ATC SEI payload value `0` with `18` (HLG, ARIB STD-B67) in place:

| Aspect | Changed? |
| --- | --- |
| Packet size / framing / PES / TS structure | No |
| Timing, buffering, latency | No (byte substitution, no re-encode) |
| Streams not in the list | No, and they pay a single pointer check |

The SEI message is an exact 8-byte signature and only the last byte is rewritten, so the message stays syntactically valid — no parser except the colour classifier can tell the difference.

## Enabling it

```bash
rtp2httpd -l 0.0.0.0 5140 --hlg-fix-list /etc/rtp2httpd-hlg.list
```

Or in the config file:

```ini
[global]
# Omit this option to keep the feature disabled
hlg-fix-list = /etc/rtp2httpd-hlg.list
```

The list is plain text, one **upstream URL substring** per line, `#` for comments:

```
# 4K HLG channels of the local IPTV plant
239.94.0.114:5140
239.94.0.115:5140
```

Patterns are matched against the upstream request URL, so one line covers `/udp/`, `/rtp/`, the `?fcc=` fast-channel-change variant and the catch-up request for the same address (smil / RTSP). The file is read once at startup and re-read on config reload; a missing file only leaves the feature disabled instead of failing the startup.

## Coverage

| Path | Covered | Notes |
| --- | --- | --- |
| Multicast live | Yes | Output goes through `rtp_queue_buf_direct` |
| FCC unicast → multicast | Yes | Both segments share the same output path |
| FEC-recovered packets | Yes | Recovered packets bypass the normal path, so it is called there too |
| RTSP / catch-up (smil) | Yes | Same output point after `stream_process_rtp_payload` |
| HTTP proxy (`/http/...`) | No | A plain HTTP source labels its own colour metadata; the relay must not guess |

## Verifying

1. The list is loaded: `hlgfix: 3 pattern(s) loaded from [/etc/rtp2httpd-hlg.list]`
2. Opening a listed stream logs: `hlgfix: enabled for [/udp/239.94.0.114:5140]`
3. Closing it logs: `hlgfix: stream closed, ATC SEI rewritten=8` (count scales with GOP length)
4. On the player side, `ffprobe -show_entries stream=color_transfer` should report `arib-std-b67` instead of `unknown` / `unspecified`

## Caveats

> [!WARNING]
> This is a workaround for an encoder defect, not a "make everything HLG" switch. Listing an SDR channel by mistake marks it as HLG and makes the picture look blown out.

- Only add a channel after confirming it really is HLG and that the player shows it as SDR.
- One multicast address covers all its wrappers (`/udp/`, `/rtp/`, FCC), so no duplicate lines are needed.
- If the encoder is fixed later, empty the list — no code change required.
- Keep the list short (tens of entries): the per-packet check is an 8-byte compare, but there is no reason to enable it plant-wide.

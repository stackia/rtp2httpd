# URL Formats

rtp2httpd supports multiple streaming protocols, distinguished by different URL prefixes.

Basic format: `http://server:port/path[?param1=value1][&param2=value2][&param3=value3]`

If `app-path-prefix` is configured, add that prefix to every path. For example, with `app-path-prefix = /app/rtp2httpd`, `/rtp/...`, `/status`, `/player`, and `/playlist.m3u` become `/app/rtp2httpd/rtp/...`, `/app/rtp2httpd/status`, `/app/rtp2httpd/player`, and `/app/rtp2httpd/playlist.m3u`.

When `r2h-token` (HTTP request authentication token) is configured, all URLs must include the `r2h-token=<your token>` parameter to be accessible.

> [!TIP]
> In addition to URL parameters, `r2h-token` can also be passed via Cookie or User-Agent. For example, `Cookie: r2h-token=xxx` or `User-Agent: R2HTOKEN/xxx`.

## Multicast RTP to HTTP Unicast Stream

```url
http://server:port/rtp/multicast_address:port[?fcc=FCC_server:port][&fcc-type=protocol_type][&fec=FEC_port]
```

**Examples**:

```url
http://192.168.1.1:5140/rtp/239.253.64.120:5140
http://192.168.1.1:5140/rtp/239.253.64.120:5140?fcc=10.255.14.152:15970
http://192.168.1.1:5140/rtp/239.253.64.120:5140?fcc=10.255.14.152:8027&fcc-type=huawei
http://192.168.1.1:5140/rtp/239.81.0.195:4056?fec=4055
http://192.168.1.1:5140/rtp/239.253.64.120:5140?fcc=10.255.14.152:15970&r2h-ifname=eth0&r2h-ifname-fcc=eth1
```

### Parameters

- **multicast_address**: Multicast address provided by the IPTV operator
- **port**: Multicast port number
- **fcc** (optional): FCC (Fast Channel Change) server address, format: `IP:port`
- **fcc-type** (optional): FCC protocol type, options:
  - `telecom`: Telecom/ZTE/Fiberhome FCC protocol (default)
  - `huawei`: Huawei FCC protocol
- **fec** (optional): FEC (Forward Error Correction) port number, used to receive FEC redundant packets for packet loss recovery. FEC packets sent on the media port are detected automatically and do not need this parameter
- **r2h-ifname** (optional): Specify the upstream network interface to use (overrides global configuration)
- **r2h-ifname-fcc** (optional): Specify the upstream network interface for FCC (overrides global configuration)
- **r2h-filename** (optional): Download filename. See [Download Filename](#download-filename)

### Use Cases

- Convert IPTV operator multicast streams to HTTP unicast streams
- Share IPTV streams across multiple devices on LAN
- Enable millisecond-level channel switching with FCC
- Improve playback stability with FEC packet loss recovery

## RTSP to HTTP

```url
http://server:port/rtsp/RTSP_server:port/path[?params]
```

**Examples**:

```url
# Live stream
http://192.168.1.1:5140/rtsp/iptv.example.com:554/channel1

# Time-shifted playback (using playseek parameter)
http://192.168.1.1:5140/rtsp/iptv.example.com:554/channel1?playseek=20240101120000-20240101130000

# Time-shifted playback (using tvdr parameter)
http://192.168.1.1:5140/rtsp/iptv.example.com:554/channel1?tvdr=20240101120000GMT-20240101130000GMT

# Custom time-shift parameter name + independent begin/end offsets
http://192.168.1.1:5140/rtsp/iptv.example.com:554/channel1?seek=20240101120000-20240101130000&r2h-seek-name=seek&r2h-seek-offset=12,-12

# Explicitly enable the RTSP near-realtime optimization (see r2h-seek-mode docs)
http://192.168.1.1:5140/rtsp/iptv.example.com:554/channel1?playseek=20240101120000&r2h-seek-mode=range(UTC%2B8/3600)

# Specify upstream network interface
http://192.168.1.1:5140/rtsp/iptv.example.com:554/channel1?r2h-ifname=eth0
```

### Use Cases

- Convert IPTV RTSP unicast streams to HTTP streams
- Enable RTSP time-shifted playback

> [!IMPORTANT]
> rtp2httpd's RTSP support is designed specifically for single MPEG-TS stream scenarios (i.e., IPTV unicast/time-shifted playback). It does not support surveillance cameras or other RTSP use cases.

### Common Issue: Time-Shifted Playback is 8 Hours Earlier/Later Than EPG

This is caused by timezone mismatch. You need to perform timezone conversion. Try the following methods:

- Modify the player's User-Agent setting by adding `TZ/UTC+8` or `TZ/UTC-8`. For example, `AptvPlayer/1.3.3 TZ/UTC+8`.
- Modify the playback URL by adding the parameter `&r2h-seek-tz=UTC%2B8` to declare that time-shift times are in UTC+8 (takes precedence over `TZ/` in the User-Agent).
- Modify the playback URL by adding the parameter `&r2h-seek-offset=28800` or `&r2h-seek-offset=-28800`. If you only need to adjust the begin/end boundaries, use a form like `&r2h-seek-offset=12,-12` to offset them separately

For detailed information on time-shift parameter handling (timezone, offset), see [Time Processing Guide](/en/guide/time-processing).

## Upstream Stream Metadata Response Headers

RTSP, standard multicast, and FCC streams carry the following `R2H-*` metadata in the HTTP response headers:

| Response Header          | Meaning                                                                                   |
| ------------------------ | ----------------------------------------------------------------------------------------- |
| `R2H-Upstream-Protocol`  | Upstream type: `rtsp` or `multicast`. FCC streams are also reported as `multicast`.       |
| `R2H-Upstream-Transport` | Transport negotiated by RTSP: `tcp-interleaved` or `udp`.                                 |
| `R2H-Upstream-Payload`   | Confirmed MPEG-TS encapsulation: `mp2t-rtp` or `mp2t-direct`.                             |
| `R2H-Playback-Scale`     | Playback scale explicitly confirmed by the RTSP `PLAY` response.                          |
| `R2H-Playback-Range`     | Playback range explicitly confirmed by the RTSP `PLAY` response.                          |
| `R2H-Media-Duration`     | Duration of a finite SDP `npt` range, in seconds.                                         |
| `R2H-FCC-Type`           | Configured FCC protocol: `telecom` or `huawei`.                                           |
| `R2H-FCC-Status`         | `active` when playback starts from FCC unicast; `fallback` when it starts from multicast. |

## Download Filename

Multicast RTP and RTSP MPEG-TS responses honor the `r2h-filename` query parameter. When it is non-empty, rtp2httpd sends `Content-Disposition: attachment` so browsers save the download under that name. The server strips path separators and control characters, and appends `.ts` when the suffix is missing.

This parameter is local to rtp2httpd and is not forwarded upstream. HTTP/HLS reverse proxy requests strip it before the upstream fetch and do not set `Content-Disposition`.

```url
http://192.168.1.1:5140/rtp/239.253.64.120:5140?r2h-filename=CCTV-1.ts
http://192.168.1.1:5140/rtsp/iptv.example.com:554/channel1?playseek=20240101120000-20240101130000&r2h-filename=CCTV-1_News_20240101-120000_20240101-130000.ts
```

The built-in web player adds this parameter automatically when you copy a media link.

## HTTP Reverse Proxy

```url
http://server:port/http/upstream_server[:port]/path[?params]
```

**Examples**:

```url
# Proxy HLS stream (with port specified)
http://192.168.1.1:5140/http/upstream.example.com:8080/live/stream.m3u8

# Proxy HTTP request (port omitted, defaults to 80)
http://192.168.1.1:5140/http/api.example.com/video?auth=xxx&quality=hd
```

### Parameters

- **upstream_server**: Target HTTP server address
- **port** (optional): Target server port, defaults to 80
- **path**: Request path, including query parameters

### Use Cases

- Proxy upstream HLS/DASH streams with unified authentication and access control
- Provide HTTP reverse proxy for IPTV intranet services that don't support direct access

### Time-Shifted Playback Support

HTTP proxy also supports the `r2h-seek-name`, `r2h-seek-offset`, and `r2h-seek-tz` parameters, as well as User-Agent timezone conversion. The handling is the same as RTSP proxy.

```url
# Auto-detect playseek parameter and perform timezone conversion
http://192.168.1.1:5140/http/iptv.example.com/channel1?playseek=20240101120000-20240101130000

# Use custom parameter name + time offset
http://192.168.1.1:5140/http/iptv.example.com/channel1?catchup=20240101120000&r2h-seek-name=catchup&r2h-seek-offset=3600

# Specify upstream network interface
http://192.168.1.1:5140/http/iptv.example.com/channel1?r2h-ifname=eth0
```

See [Time Processing Guide](/en/guide/time-processing) for details.

### Upstream 30x Redirects

When the upstream returns `301` / `302` / `303` / `307` / `308`, rtp2httpd rewrites the `Location` header by scheme so the player stays on this instance:

| Upstream `Location`                               | Forwarded to the client                    |
| ------------------------------------------------- | ------------------------------------------ |
| `http://iptv.example.com:8080/path`               | `/http/iptv.example.com:8080/path`         |
| `rtsp://iptv.example.com:554/path?auth=...`       | `/rtsp/iptv.example.com:554/path?auth=...` |
| `rtp://239.0.0.1:1234`                            | `/rtp/239.0.0.1:1234`                      |
| `udp://239.0.0.1:1234`                            | `/udp/239.0.0.1:1234`                      |
| `/rtsp/iptv.example.com:554/path` (root-relative) | forwarded unchanged                        |
| `https://...` or other unsupported schemes        | forwarded unchanged                        |

The rewrite covers the same URL formats M3U transform recognizes: `http://`, `rtsp://`, `rtp://`, and `udp://`. This covers the case where `catchup-source` first points to an HTTP auth/token service, which then 302-redirects to the real playback URL. If `app-path-prefix` is configured, rewritten locations include that prefix.

If this request already converted time-shift times to UTC using the User-Agent `TZ/` or `r2h-seek-tz`, rewritten `http://` / `rtsp://` locations automatically get `r2h-seek-tz=UTC` appended, so they are not converted again when the player follows the redirect. See [Time Processing Guide](/en/guide/time-processing#across-30x-redirects) for details.

For the `/live/` addresses used by HDHomeRun and DLNA devices, `Location` is not rewritten. Instead, rtp2httpd follows `http://` redirects itself, up to 5 times.

### Notes

- Only supports HTTP upstream (HTTPS is not supported)
- Can be configured to use a specific network interface via `upstream-interface-http`, or overridden per request using the `r2h-ifname` parameter
- If the proxied target URL is an m3u file, relative URLs and `http://`, `rtsp://`, `rtp://`, and `udp://` URLs in it will be automatically rewritten to go through the rtp2httpd proxy (to ensure HLS streams are correctly proxied)

## IPv6 Support

Host addresses in all URLs support IPv6. When writing IPv6 literals in URLs, wrap them in square brackets `[]`:

```url
# HTTP reverse proxy (IPv6 upstream)
http://192.168.1.1:5140/http/[2001:db8::1]:8080/live/stream.m3u8

# RTSP to HTTP (IPv6 upstream)
http://192.168.1.1:5140/rtsp/[2001:db8::1]:554/channel1

# RTSP URL with credentials
rtsp://user:pass@[2001:db8::1]:554/live

# IPv6 multicast (requires IPv6 multicast support from the system and network interface)
http://192.168.1.1:5140/rtp/[ff3e::1]:1234
```

### Behavior

- **Automatic dual-stack resolution for hostnames**: when the upstream address is a hostname, IPv6 / IPv4 addresses are tried in system resolver order, automatically falling back to the next address on connection failure
- **Host validation**: when `hostname` is configured, Host headers in `[IPv6]:port` format pass validation correctly
- **Server listening**: both the `[bind]` config section and the `--listen` flag accept IPv6 addresses (e.g. `::1 5140` or `-l [::1]:5140`)

### Limitations

- **`mcast-rejoin-interval` does not support IPv6**

## M3U Playlist Access

```url
http://server:port/playlist.m3u
```

**Example**:

```url
http://192.168.1.1:5140/playlist.m3u8
```

Get the converted M3U playlist, which includes all channels defined through the configuration file and external M3U. URLs are converted to use rtp2httpd's listening address and port, and channel names replace original IPs, query parameters, and authentication information.

### Use Cases

- Import M3U channel lists maintained by others with one click
- Hide channel source IPs and authentication information
- Automatically update channel information

See [M3U Playlist Integration](/en/guide/m3u-integration) for details.

## Built-in Web Player

```url
http://server:port/player
```

**Example**:

```url
http://192.168.1.1:5140/player
```

Access the [built-in web player](/en/guide/web-player) to play configured M3U channel lists in your browser.

The player page path can be customized via the `player-page-path` configuration option. Setting it to `/` enables direct access without any path.

## Status Page

```url
http://server:port/status
```

**Example**:

```url
http://192.168.1.1:5140/status
```

Access the web status page to view:

- Real-time client connection statistics
- IP, status, bandwidth usage, and data transferred for each connection
- System log viewer
- Remote management functions (force disconnect, adjust log level, etc.)
- Service control: reload configuration, restart worker processes

When you force-disconnect a client, rtp2httpd closes that connection immediately and then rejects all new connections from that client IP for 5 seconds (returning `HTTP 429 Too Many Requests` with `Retry-After`) so the player cannot reconnect right away.

**Service control** (equivalent to sending Unix signals to the supervisor):

| Action          | Equivalent Signal | API                                |
| --------------- | ----------------- | ---------------------------------- |
| Reload config   | `SIGHUP`          | `POST /status/api/reload-config`   |
| Restart workers | `SIGUSR1`         | `POST /status/api/restart-workers` |

Replace `/status` with your actual `status-page-path` value. See [Configuration Reference — Runtime Configuration Management](/en/reference/configuration#runtime-configuration-management) for details.

The status page path can be customized via the `status-page-path` configuration option. Setting it to `/` enables direct access without any path.

## udpxy Compatibility Mode

rtp2httpd is fully compatible with udpxy URL format and can seamlessly replace udpxy / msd_lite and other multicast-to-unicast services.

### udpxy Format

```url
http://server:port/udp/multicast_address:port
http://server:port/rtp/multicast_address:port
```

**Examples**:

```url
http://192.168.1.1:5140/udp/239.253.64.120:5140
http://192.168.1.1:5140/rtp/239.253.64.120:5140
```

udpxy compatibility mode is enabled by default. It can be disabled by setting `udpxy = no` in the configuration. When disabled, only M3U-based service is available.

> [!TIP]
> There is no difference between using `/udp/` and `/rtp/`. You can choose either one.

## Video Snapshot

Add the `snapshot=1` parameter to any streaming URL, or add `Accept: image/jpeg` or `X-Request-Snapshot: 1` to the HTTP request headers, to get a JPEG snapshot of the video stream.

**Examples**:

```url
# Method 1: URL parameter
http://192.168.1.1:5140/rtp/239.253.64.120:5140?snapshot=1

# Method 2: HTTP request header
curl -H "Accept: image/jpeg" http://192.168.1.1:5140/rtp/239.253.64.120:5140

# Method 3: Custom request header
curl -H "X-Request-Snapshot: 1" http://192.168.1.1:5140/rtp/239.253.64.120:5140
```

See [Video Snapshot Configuration](/en/guide/video-snapshot) for details.

## Related Documentation

- [M3U Playlist Integration](/en/guide/m3u-integration): Playlist configuration
- [FCC Fast Channel Change Setup](/en/guide/fcc-setup): Enable millisecond-level channel switching
- [Video Snapshot Configuration](/en/guide/video-snapshot): Channel preview image functionality
- [Configuration Reference](/en/reference/configuration): View complete configuration options

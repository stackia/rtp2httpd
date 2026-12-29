# Cast to TV

The built-in player can cast live channels to TVs and boxes in the LAN that support DLNA. The TV fetches the stream directly from rtp2httpd. Your phone or computer only selects the channel, and the TV keeps playing after you close the web page.

> [!IMPORTANT]
> - Only live channels can be cast, catch-up and time-shift are not supported
> - rtp2httpd does not transcode. The TV must be able to play MPEG-TS over HTTP and support the video and audio codecs of the channel. Sources whose URL ends in `.m3u8`, `.flv`, `.mp4`, and similar cannot be cast

## Enabling

Casting is disabled by default. Set up your channels as described in [M3U Playlist Integration](./m3u-integration.md), then turn on the switch:

```ini
[global]
dlna-dmc = yes
```

You can also use the command-line option `--dlna-dmc`. Reload the configuration and refresh the player page, and a cast button appears in the control bar.

Casting does not depend on the DLNA media server (`dlna-dms`). You can enable just one of them.

## Usage

1. Select a channel in the player and click the cast button in the control bar
2. Choose a TV from the list. The web page stops local playback and shows the casting status instead
3. While casting, select another channel or source in the channel list, and the TV follows

| Action                | Effect                                                                                |
| --------------------- | ------------------------------------------------------------------------------------- |
| Stop casting          | The TV stops playing, and the web page stays idle                                     |
| Play here             | The TV stops playing, and playback returns to the web page                            |
| Click the device name | Switches to another TV, and the previous one stops playing                            |
| Close the web page    | The TV keeps playing, and the casting status is restored when you open the page again |

Several web pages can control the same TV. The latest action wins, and the other pages follow it. The TV takes up one client connection, which counts towards `maxclients`.

## Network Requirements

- The TV and rtp2httpd need to be in the same IPv4 subnet, VLANs and routers cannot be crossed
- The firewall needs to allow UDP 1900 (device discovery) and let the TV access the listening port of rtp2httpd
- Docker needs the host network mode

By default, every interface with a private IPv4 address is used, except those named by the `upstream-interface` options. If the automatic selection does not fit, set the interface yourself:

```ini
[global]
lan-interface = br-lan
```

## Using It with Authentication

If `dlna-dmc` is enabled, casting remains available after you set `r2h-token`. Both listing devices and controlling a TV require the token, so do it from a player page opened with the token.

The TV does not receive `r2h-token`, only a dedicated address for the source being cast. That address can play nothing but this source, and becomes invalid when rtp2httpd restarts or `r2h-token` changes. Cast again in that case.

> [!WARNING]
> - Without `r2h-token`, anyone who can open the player can control the TVs in the LAN
> - The TV fetches the stream over unencrypted HTTP, so a device that can intercept traffic in the same network can see the dedicated address

Other websites cannot call the casting API through a browser, and `cors-allow-origin` has no effect on it. With a reverse proxy, forward the original `Host`, or enable `xff` and set `X-Forwarded-Host`. If a non-default port is used, these headers need to include it (`$http_host` in nginx), otherwise casting requests are rejected. See [Public Access Guide](./public-access.md).

## FAQ

### No TV Is Found

Make sure that the TV is switched on, connected to the same subnet, and has DLNA, media sharing, or casting enabled in its settings, then search again. AP isolation or a guest network on the wireless router prevents discovery.

### The TV Refuses to Play or Does Not Support the Format

The `UPnP` number in the error message is the error code returned by the TV. For example, 714 means that the format is not supported. Try another source of the same channel.

### Sound without Picture, or Picture without Sound

The TV most likely does not support the codec of the channel. Switch to another source.

### A Message Says That the Server Does Not Listen on the TV's Network

`[bind]` or `--listen` only covers other addresses. Add a listening address in the network of the TV.

## Related Documentation

- [Built-in Web Player](./web-player.md)
- [M3U Playlist Integration](./m3u-integration.md)
- [Public Access Guide](./public-access.md)
- [Configuration Reference](../reference/configuration.md)

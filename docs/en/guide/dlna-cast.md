# DLNA Casting

Use the built-in web player to cast live channels and catch-up programmes to a device on your local network. A phone, tablet, or TV can act as the receiver if the device or an app on it supports receiving DLNA streams. The receiver streams directly from rtp2httpd and keeps playing after you close the page.

> [!IMPORTANT]
> - For catch-up, set `catchup` and a `catchup-source` with time placeholders on the channel’s `#EXTINF` line. The upstream must offer the requested time period.
> - You can cast any configured source, including HLS, MP4 and FLV. rtp2httpd does not transcode. Playback depends on which protocols, containers and audio and video codecs the receiver supports

## Enabling

Casting is disabled by default. Set up your channels as described in [M3U Playlist Integration](./m3u-integration.md), then turn on the switch:

```ini
[global]
dlna-dmc = yes
```

You can also use the command-line option `--dlna-dmc`. Reload the configuration and refresh the player page, and a cast button appears in the control bar.

You can enable casting and the [DLNA Media Server](./dlna-server.md) (`dlna-dms`) independently. For casting alone, enable just `dlna-dmc`.

## Usage

1. Select a channel in the player and click the cast button in the control bar
2. Choose a receiver from the list. The web player stops local playback and shows the casting status
3. Change channels or sources in the channel list. The receiver switches automatically

| Action                | Effect                                                                     |
| --------------------- | -------------------------------------------------------------------------- |
| Stop casting          | The receiver stops playing and the web player stays idle                   |
| Play here             | The receiver stops and playback resumes in the web player                  |
| Click the device name | Playback switches to another device and stops on the previous one          |
| Close the web page    | The receiver keeps playing. Reopening the page restores the casting status |

Several web pages can control the same receiver. The most recent action takes effect, and the other pages update automatically. The receiver’s connections count towards `maxclients`. For HLS, it may request several segments at once.

## Casting a Catch-up Programme

Select a past programme in the guide, then choose a receiver. Playback starts at the position you reached in the web player. While casting, you can also choose another past programme directly from the guide. Click **Go Live** to resume live TV on the device.

Drag the progress bar in the Cast panel to skip ahead or go back. When you release it, the receiver requests a new stream starting at the selected time and may buffer briefly. The player uses the position reported by the receiver when available. Otherwise, rtp2httpd estimates the position from elapsed playback time, which may be a few seconds off. **Play here** resumes in the browser at the position shown.

Each cast requests one time range. The web player does not queue the next programme. Live TV and catch-up can use different sources. When switching sources during catch-up, you can only choose sources configured for catch-up.

The web player reads the guide and the receiver fetches the stream from rtp2httpd. This works independently of `dlna-dms`. The DLNA media server still lists only live channels.

## Network Requirements

- The receiver and rtp2httpd must be on the same IPv4 subnet. Discovery cannot cross VLANs or routers
- The firewall needs to allow UDP 1900 (device discovery) and let the receiver access the listening port of rtp2httpd
- Docker needs the host network mode

By default, every interface with a private IPv4 address is used, except those named by the `upstream-interface` options. If the automatic selection does not fit, set the interface yourself:

```ini
[global]
lan-interface = br-lan
```

## Using It with Authentication

If `dlna-dmc` is enabled, casting remains available after you set `r2h-token`. Listing devices and controlling playback both require the token. Open the player page with the token to use these controls.

The web player sends the source and optional catch-up time range to rtp2httpd, which generates a LAN address the receiver can reach. A direct link copied from the player may include the global token. The cast address only carries a ticket for the selected source and time range. Anyone with the address can play the same content. Stopping playback does not revoke the ticket. It expires when rtp2httpd restarts or you change `r2h-token`.

For HLS, rtp2httpd signs each HTTP resource in the playlist, including nested playlists and segments, even when no token is set. The signature does not hide upstream paths or query parameters. The receiver fetches HTTPS resources directly and must be able to reach them.

> [!WARNING]
> - Without `r2h-token`, anyone who can open the player can control DLNA receivers on the local network
> - The receiver fetches the stream over unencrypted HTTP, so a device that can intercept traffic in the same network can see the dedicated address

The casting API follows the global `cors-allow-origin` setting. It is disabled by default, so other websites cannot list devices or control playback through a browser. If it is set to `*` and `r2h-token` is not set, any website can list and control receivers through a browser that can reach rtp2httpd. If you need cross-origin access, set it to a trusted origin such as `https://tv.example.com`. If you access the player over the public internet, see [Public Access Guide](./public-access.md).

## FAQ

### No Receivers Found

Make sure the receiver is on the same subnet as rtp2httpd. Enable DLNA reception in the device settings or app, then click **Search again**. AP isolation or a guest network on the wireless router can prevent discovery.

### The Receiver Refuses Playback or Does Not Support the Format

The `UPnP` number in the error message is the error code returned by the receiver. For example, 714 means that the format is not supported. Try another source of the same channel.

### Sound without Picture, or Picture without Sound

The receiver most likely does not support the codec of the channel. Switch to another source.

### The Server Is Not Listening on the Receiver’s Network

`[bind]` or `--listen` only covers other addresses. Add a listening address on the receiver’s network.

## Related Documentation

- [Built-in Web Player](./web-player.md)
- [M3U Playlist Integration](./m3u-integration.md)
- [Public Access Guide](./public-access.md)
- [Configuration Reference](../reference/configuration.md)

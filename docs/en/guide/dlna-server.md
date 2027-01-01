# DLNA Media Server

rtp2httpd can act as a DLNA media server (DMS) to share live channels from your M3U playlist on the local network. Any player that can browse DLNA media servers can list channels by group and play them directly. You can use a phone, tablet, or TV without importing the playlist on each device.

To choose a channel in the web player and play it on another device, use [DLNA Casting](./dlna-cast.md).

> [!IMPORTANT]
> rtp2httpd offers every source it can proxy, including multicast, RTSP, HTTP TS, HLS, FLV, and MP4. It does not transcode. Playback depends on the formats and codecs your player supports. For example, some players do not support HLS, HEVC video, or MP2 audio.

## Enabling

Set up your channels as described in [M3U Playlist Integration](./m3u-integration.md), then turn on the switch:

```ini
[global]
dlna-dms = yes
```

You can also use the command-line option `--dlna-dms`. The feature is disabled by default, and a change takes effect once the configuration is reloaded.

Then choose `rtp2httpd` under "Media servers", "Network devices", or "DLNA" in your player. If there are several instances in the same LAN, you can change the displayed name:

```ini
[global]
lan-device-name = Living room IPTV
```

To open the web player from Windows, right-click the device under "Network" and choose "View device webpage". The link uses `hostname` if it is set, and the LAN IP address of the server otherwise.

## Relationship to r2h-token

DLNA devices cannot send a token, so the media server is disabled automatically whenever `r2h-token` is set, even if `dlna-dms` is explicitly enabled in the configuration file or on the command line. While disabled, it sends no announcements, answers no searches, and offers neither the channel directory nor event subscriptions. A warning is logged.

The same rule applies when the configuration is reloaded at runtime: adding a token disables the media server immediately and ends existing subscriptions. Removing the token restores the setting of `dlna-dms`, which you do not need to change.

To protect public access with a token and still browse channels over DLNA, run a second instance that listens only on a LAN address and has no token:

```ini
[global]
dlna-dms = yes

[bind]
192.168.1.1 5141
```

> [!WARNING]
> An instance without a token lets every device in the LAN watch. Do not forward its port to the public internet or expose it through a reverse proxy.

## Channel List Rules

- **Groups**: Each `group-title` is a folder, in playlist order. Channels without a group come after the folders. A channel with several groups separated by semicolons, such as `CCTV;HD`, appears in each of their folders
- **Search**: Players can search by name and type. Each source of a channel with several sources is listed as “channel name source name”
- **Merging**: Entries with the same group and name, as well as several URLs under one entry, are treated as one channel. If there is only one source, select the channel to play it. If there are several, open the channel folder to choose a source. Each source uses the `$label` at the end of its URL or, if absent, its original position in the playlist (e.g. “线路 2” for the second source)
- **Formats**: The format of an HTTP source is announced to the player based on the URL extension, such as `.m3u8`, `.flv`, or `.mp4`. Without a known extension, it is announced as MPEG-TS. Some players hide formats they do not support
- **HTTPS**: rtp2httpd does not proxy `https://` live sources, so they do not appear
- **Catch-up**: Only live channels are offered, `catchup-source` does not appear
- **Logos**: `tvg-logo` is passed to the player if it is an `http://` or `https://` address

When the playlist changes, rtp2httpd notifies subscribed players to refresh. If your player does not subscribe to updates, leave the directory and open it again.

Each active playback session uses one `maxclients` slot.

## Choosing Interfaces

By default, every interface with a private IPv4 address is used, except those named by the `upstream-interface` options. If the automatic selection does not fit, set the interfaces yourself, separated by commas:

```ini
[global]
lan-interface = br-lan
```

Requests are accepted only if they come from the same subnet as a selected interface and use the IP address of the server directly. Requests through a reverse proxy or with a domain name get a 403.

`[bind]` needs to include the address of the selected interface, otherwise nothing is announced on that interface.

## Network Requirements

- The playback device and the server are in the same subnet. Discovery relies on multicast, so it cannot cross subnets or VLANs, and it does not support IPv6
- The firewall allows the LAN to access UDP port 1900 and the HTTP port of rtp2httpd
- Docker uses the host network mode
- "AP isolation" or "client isolation" is not enabled on the switch or wireless AP

Other DLNA software on the same machine, such as MiniDLNA, can run at the same time, provided that it also listens on UDP port 1900 in shared mode.

## Troubleshooting

### The Player Cannot Find the Media Server

1. Check the log. `Not starting the DLNA media server` means that `r2h-token` is set. `No usable LAN interface found` means that there is no suitable interface and `lan-interface` needs to be set. `Cannot listen on UDP port 1900` means that other software uses the port exclusively
2. Open `http://server-ip:5140/dlna/device.xml` on a computer in the same LAN. A 404 means that the feature is not enabled. A 403 means that the request did not come directly from the subnet of a selected interface, or did not use an IP address
3. If that address opens but the player still cannot find the server, check UDP port 1900 in the firewall, AP isolation, and VLAN settings. Then reopen the list of media servers in the player

If `app-path-prefix` is set, the address needs the prefix, for example `http://server-ip:5140/app/rtp2httpd/dlna/device.xml`.

### The Server Appears but Has No Channels

Make sure that the playlist contains sources that rtp2httpd can proxy. Channels with only `https://` live sources do not appear. With `external-m3u`, the directory is empty until the first load has finished. Open it again a little later.

### Channels Appear but Do Not Play

Try the same channel in another player such as VLC. If it plays there, the original player may not support the channel’s format or its video or audio codec.

For HLS, rtp2httpd rewrites the playlist so that the player fetches HTTP segments through it. The player requests HTTPS segments directly and must be able to access those addresses.

If the player receives a 503, the HTTP live source may be unreachable or use an unsupported redirect. rtp2httpd follows up to five `http://` redirects for the player. It does not support redirects to other protocols such as `rtsp://`. For `https://` redirects, rtp2httpd passes the address unchanged to the player, which must be able to access it directly.

### The Server Appears Twice or Its Identity Changed

By default, the device identity is derived from the machine-id of the system (or the MAC address of a network interface if there is none) and the first listening port. If it changes along with the environment, for example when a container is recreated, you can pin it:

```ini
[global]
lan-device-id = living-room
```

Several instances in the same LAN need different values.

## Related Documentation

- [M3U Playlist Integration](./m3u-integration.md)
- [Public Access Guide](./public-access.md)
- [Configuration Reference](../reference/configuration.md)

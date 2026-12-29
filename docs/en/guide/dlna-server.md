# Browsing Channels on a TV (DLNA Media Server)

rtp2httpd can appear in the LAN as a DLNA media server (DMS). TVs, set-top boxes, and players that support DLNA show it in their list of media servers, where you can browse the channels of your M3U by group and play them directly, without installing an app or importing a playlist on the TV.

> [!IMPORTANT]
> The live sources must be MPEG-TS (multicast, RTSP, or HTTP TS), as rtp2httpd does not transcode. Whether a TV can play a channel depends on the codecs it supports. Some TVs do not support HEVC or MP2 audio, for example.

## Enabling

Set up your channels as described in [M3U Playlist Integration](./m3u-integration.md), then turn on the switch:

```ini
[global]
dlna-dms = yes
```

You can also use the command-line option `--dlna-dms`. The feature is disabled by default, and a change takes effect once the configuration is reloaded.

Then choose `rtp2httpd` under "Media servers", "Network devices", or "DLNA" on the TV. If there are several instances in the same LAN, you can change the displayed name:

```ini
[global]
lan-device-name = Living room IPTV
```

## Relationship to r2h-token

DLNA devices cannot send a token, so the media server is disabled automatically whenever `r2h-token` is set, even if `dlna-dms` is explicitly enabled in the configuration file or on the command line. While disabled, it sends no announcements, answers no searches, and offers neither the channel directory nor event subscriptions. A warning is logged.

The same rule applies when the configuration is reloaded at runtime: adding a token disables the media server immediately and ends existing subscriptions. Removing the token restores the setting of `dlna-dms`, which you do not need to change.

To protect public access with a token and still browse channels on a TV, run a second instance that listens only on a LAN address and has no token:

```ini
[global]
dlna-dms = yes

[bind]
192.168.1.1 5141
```

> [!WARNING]
> An instance without a token lets every device in the LAN watch. Do not forward its port to the public internet or expose it through a reverse proxy.

## Channel List Rules

- **Groups**: Each `group-title` is a folder, in playlist order. Channels without a group come after the folders
- **Merging**: Entries with the same group and name, as well as several URLs under one entry, are treated as one channel. If there is only one MPEG-TS source, select the channel to play it. If there are several, open the channel folder to choose a source. Each source uses the `$label` at the end of its URL or, if absent, its original position in the playlist (e.g. “线路 2” for the second source)
- **Filtering**: Sources whose URL ends in `.m3u8`, `.flv`, `.mp4`, and similar are not used. Channels without any other source do not appear
- **Catch-up**: Only live channels are offered, `catchup-source` does not appear
- **Logos**: `tvg-logo` is passed to the TV if it is an `http://` or `https://` address

When the playlist changes, rtp2httpd notifies subscribed devices to refresh. On TVs that do not subscribe to updates, leave the directory and open it again.

Each TV that is playing takes up one of the `maxclients` slots.

## Choosing Interfaces

By default, every interface with a private IPv4 address is used, except those named by the `upstream-interface` options. If the automatic selection does not fit, set the interfaces yourself, separated by commas:

```ini
[global]
lan-interface = br-lan
```

Requests are accepted only if they come from the same subnet as a selected interface and use the IP address of the server directly. Requests through a reverse proxy or with a domain name get a 403.

`[bind]` needs to include the address of the selected interface, otherwise nothing is announced on that interface.

## Network Requirements

- The TV and the server are in the same subnet. Discovery relies on multicast, so it cannot cross subnets or VLANs, and it does not support IPv6
- The firewall allows the LAN to access UDP port 1900 and the HTTP port of rtp2httpd
- Docker uses the host network mode
- "AP isolation" or "client isolation" is not enabled on the switch or wireless AP

Other DLNA software on the same machine, such as MiniDLNA, can run at the same time, provided that it also listens on UDP port 1900 in shared mode.

## Troubleshooting

### The TV Does Not Find the Device

1. Check the log. `Not starting the DLNA media server` means that `r2h-token` is set. `No usable LAN interface found` means that there is no suitable interface and `lan-interface` needs to be set. `Cannot listen on UDP port 1900` means that other software uses the port exclusively
2. Open `http://server-ip:5140/dlna/device.xml` on a computer in the same LAN. A 404 means that the feature is not enabled. A 403 means that the request did not come directly from the subnet of a selected interface, or did not use an IP address
3. If that address opens but the TV still does not find the device, check UDP port 1900 in the firewall, AP isolation, and VLAN settings, then reopen the list of media servers on the TV

If `app-path-prefix` is set, the address needs the prefix, for example `http://server-ip:5140/app/rtp2httpd/dlna/device.xml`.

### The Device Appears but Has No Channels

Make sure that the playlist contains MPEG-TS sources. With `external-m3u`, the directory is empty until the first load has finished. Open it again a little later.

### Channels Appear but Do Not Play

Open the same channel in a player such as VLC first. If it plays on the computer but not on the TV, the TV most likely does not support the video or audio codec of the channel.

If the TV receives a 503, the actual content of an HTTP live source may be unsuitable. rtp2httpd follows `http://` redirects of HTTP live sources on behalf of the TV (up to 5 times), but it does not support redirects to other protocols such as `rtsp://`, or live sources that return M3U8 although the URL does not show it. For redirects to `https://`, the address is passed to the TV unchanged, and playback depends on the TV.

### The Device Appears Twice or Its Identity Changed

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

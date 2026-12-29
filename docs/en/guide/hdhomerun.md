# Plex Integration (HDHomeRun Emulation)

rtp2httpd can present itself as an HDHomeRun network tuner. Plex and other DVR software that supports HDHomeRun treats it as a TV tuner and can watch and record the live channels of your M3U.

> [!IMPORTANT]
> The live sources must be MPEG-TS (multicast, RTSP, or HTTP TS), as rtp2httpd does not transcode. Sources whose URL ends in `.m3u8`, `.flv`, `.mp4`, and similar do not appear in the channel list.

## Enabling

Set up your channels as described in [M3U Playlist Integration](./m3u-integration.md), then turn on the switch:

```ini
[global]
hdhomerun = yes

# Optional: let software in the LAN discover the device; without it, add the device manually
hdhomerun-discovery = yes
```

It works if `http://server:5140/discover.json` shows the device information in a browser and `/lineup.json` shows the channel list.

## Adding the Device in Plex

1. In Plex, open "Settings → Live TV & DVR" and add a device
2. If rtp2httpd is not listed automatically, choose to enter an address manually and enter `server:5140`
3. After the channel scan, choose XMLTV as the program guide and enter `http://server:5140/epg.xml`
4. Check how channels are matched to the guide, then save

If `app-path-prefix` is set, both the device address and the guide address need the prefix, for example `server:5140/app/rtp2httpd`.

The guide comes from `x-tvg-url` in the M3U header. Without it, `/epg.xml` is not available and you need to choose another guide source in Plex.

`maxclients` is reported to Plex as the number of tuners, and all clients share this limit. Consider raising it if other players are used at the same time.

## Channel List Rules

- **Merging**: Entries with the same group and name, as well as several URLs under one entry, are sources of the same channel. Plex uses the first MPEG-TS source
- **Catch-up**: `catchup-source` never appears as a channel
- **Channel numbers**: `tvg-chno` takes precedence and may look like `5` or `5.1`. Channels without a number get the unused integers starting from 1, in playlist order
- **Number conflicts**: If several channels have the same `tvg-chno`, the first one keeps it. The others are assigned new numbers, and a warning is logged

```txt
#EXTINF:-1 tvg-id="CCTV1" tvg-chno="1" group-title="CCTV",CCTV-1
rtp://239.253.64.120:5140
```

> [!TIP]
> We recommend setting `tvg-chno` for every channel. Automatically assigned numbers change when entries are added to or removed from the playlist, which breaks the channel mapping in Plex.

The channel list is updated as soon as the configuration is reloaded or the external M3U is refreshed, but Plex only sees the change after rescanning channels. Until the external M3U has been loaded for the first time, `/lineup.json` returns 503, so that Plex does not mistake it for an emptied channel list.

## LAN Discovery

With `hdhomerun-discovery` enabled, rtp2httpd answers the native HDHomeRun discovery protocol (UDP 65001) and announces the device through SSDP (UDP 1900). Requests are answered only if they come from the subnet of a selected interface.

By default, every interface with a private IPv4 address is used, except those named by the `upstream-interface` options. If the automatic selection does not fit, set the interface yourself:

```ini
[global]
lan-interface = br-lan
```

Discovery relies on broadcast and multicast, so it cannot cross subnets, and it does not support IPv6. Docker needs the host network mode. In all these cases you can still add the device manually.

The control part of the native protocol (TCP 65001) is not implemented. Old software that can only stream through the native protocol does not work.

## Device Identity

Plex recognizes devices by their DeviceID. By default it is derived from the machine-id of the system (or the MAC address of a network interface if there is none) and the first listening port. It survives restarts, and instances on different ports of the same machine do not conflict.

If the identity changes along with the environment, for example when a Docker container with a bridge network is recreated, you can pin it:

```ini
[global]
lan-device-id = living-room
lan-device-name = Living room IPTV
```

`lan-device-id` can be any text. Several instances in the same LAN need different values.

## Using It with Authentication

Once `r2h-token` is set, the addresses above require the token too, but Plex cannot send it. Use an address that contains a dedicated key instead:

1. Open `http://server:5140/discover.json?r2h-token=your-token` in a browser
2. Find `BaseURL` in the response, which looks like `http://server:5140/hdhomerun/<key>`
3. Use it as the device address in Plex, and enter `<BaseURL>/epg.xml` for the guide

The key is derived from `r2h-token`. It can only read the channel list, play live channels, and fetch the guide. It does not open the status page, the player, catch-up, or any other address. Changing `r2h-token` invalidates the key, and the device has to be added again.

> [!WARNING]
> - Anyone who has this address can watch all live channels. Keep it as safe as the token, and use a long random token
> - While `r2h-token` is set, `hdhomerun-discovery` is disabled automatically even if you turned it on, as discovery would disclose the key to the whole LAN. It resumes once you remove `r2h-token` and reload the configuration
> - HTTP is unencrypted. Do not use this method to let Plex connect over the public internet

If `hostname` is set, LAN devices may use the IP address of the server instead of that hostname to access the device endpoints and live streams, provided that they are in the same subnet as the server. All other addresses still check `hostname` strictly.

## Relationship to DLNA

HDHomeRun emulation and the DLNA features are independent and can be enabled separately or together. They have different device identities and separate addresses: HDHomeRun uses `discover.json` and others in the root path, while DLNA uses addresses starting with `/dlna/`. The HDHomeRun device does not appear in the device list of DLNA players.

## Related Documentation

- [M3U Playlist Integration](./m3u-integration.md)
- [Public Access Guide](./public-access.md)
- [Configuration Reference](../reference/configuration.md)

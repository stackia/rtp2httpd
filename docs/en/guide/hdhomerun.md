# HDHomeRun Emulation

rtp2httpd can emulate the HDHomeRun protocol. With emulation enabled, you can watch live TV in clients such as Plex, Emby, and Jellyfin and use their built-in recording features to save programmes.

**If your client supports M3U, we recommend using the [M3U playlist](./m3u-integration.md) first.** Add `http://server:5140/playlist.m3u` directly to your client. You can leave HDHomeRun emulation disabled.

> [!IMPORTANT]
> rtp2httpd offers every channel it can proxy and does not transcode. HDHomeRun clients usually expect MPEG-TS (multicast, RTSP, or HTTP TS). Whether other formats such as HLS, FLV, and MP4 can be played and recorded depends on the client.

## Enabling

Set up your channels as described in [M3U Playlist Integration](./m3u-integration.md), then turn on the switch:

```ini
[global]
hdhomerun = yes
```

It works if `http://server:5140/discover.json` shows the device information in a browser and `/lineup.json` shows the channel list.

## Adding a Device Manually

You must add the emulated device manually. If you have set `r2h-token`, use [an address with a dedicated key](#using-it-with-authentication).

1. In your client's live TV settings, add a tuner and select HDHomeRun as the type
2. Enter `http://server:5140` as the device address. If the client accepts only a host and port, enter `server:5140`
3. Once the channels load, select XMLTV as the guide source and enter `http://server:5140/epg.xml`
4. Check the channel mappings and save

If `app-path-prefix` is set, both the device address and the guide address need the prefix, for example `server:5140/app/rtp2httpd`.

The guide comes from `x-tvg-url` in the M3U header. Without it, `/epg.xml` is not available and you need to choose another guide source in your client.

rtp2httpd reports `maxclients` as the number of tuners (`TunerCount`). All clients share this connection limit. Consider raising it if other players are used at the same time.

## Channel List Rules

- **Merging**: Entries with the same group and name, as well as several URLs under one entry, are sources of the same channel. rtp2httpd uses the first MPEG-TS source, or the first source if there is none. The format is determined by the URL extension. Without a known extension, a source is treated as MPEG-TS
- **HTTPS**: rtp2httpd does not proxy `https://` live sources, so they do not appear
- **Catch-up**: `catchup-source` never appears as a channel
- **Channel numbers**: `tvg-chno` takes precedence and may look like `5` or `5.1`. Channels without a number get the unused integers starting from 1, in playlist order
- **Number conflicts**: If several channels have the same `tvg-chno`, the first one keeps it. The others are assigned new numbers, and a warning is logged

```txt
#EXTINF:-1 tvg-id="CCTV1" tvg-chno="1" group-title="CCTV",CCTV-1
rtp://239.253.64.120:5140
```

> [!TIP]
> We recommend setting `tvg-chno` for every channel. Automatically assigned numbers change when entries are added to or removed from the playlist, which can cause the client to match channels to the wrong guide entries.

rtp2httpd updates the channel list as soon as the configuration reloads or the external M3U refreshes. If your client still shows the old list, rescan the channels. Until the external M3U first loads, `/lineup.json` returns 503 to prevent clients from treating the list as empty.

## Device Identity

Clients can identify the emulated device by its `DeviceID`. By default it is derived from the machine-id of the system (or the MAC address of a network interface if there is none) and the first listening port. It survives restarts, and instances on different ports of the same machine do not conflict.

If the identity changes along with the environment, for example when a Docker container with a bridge network is recreated, you can pin it:

```ini
[global]
lan-device-id = living-room
lan-device-name = Living room IPTV
```

`lan-device-id` can be any text. Several instances in the same LAN need different values.

## Using It with Authentication

When you set `r2h-token`, the HDHomeRun endpoints also require authentication. If your client accepts a path in the device address, you can use a dedicated key.

1. Open `http://server:5140/discover.json?r2h-token=your-token` in a browser
2. Find `BaseURL` in the response, which looks like `http://server:5140/hdhomerun/<key>`
3. Enter the full `BaseURL` as the device address in your client and use `<BaseURL>/epg.xml` for the guide

The key is derived from `r2h-token`. It can only read the channel list, play live channels, and fetch the guide. It does not open the status page, the player, catch-up, or any other address. Changing `r2h-token` invalidates the key, and the device has to be added again.

> [!WARNING]
> - Anyone who has this address can watch all live channels. Keep it as safe as the token, and use a long random token
> - HTTP is unencrypted. Do not use this address over the public internet

If `hostname` is set, LAN devices may use the IP address of the server instead of that hostname to access the device endpoints and live streams, provided that they are in the same subnet as the server. All other addresses still check `hostname` strictly.

## Relationship to DLNA

HDHomeRun emulation and the DLNA features are independent and can be enabled separately or together. They have different device identities and separate addresses: HDHomeRun uses `discover.json` and others in the root path, while DLNA uses addresses starting with `/dlna/`. The HDHomeRun device does not appear in the device list of DLNA players.

## Related Documentation

- [M3U Playlist Integration](./m3u-integration.md)
- [Public Access Guide](./public-access.md)
- [Configuration Reference](../reference/configuration.md)

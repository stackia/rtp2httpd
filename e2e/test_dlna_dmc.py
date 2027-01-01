"""E2E tests for casting to DLNA renderers (dlna-dmc), against a mock TV on loopback."""

from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from urllib.parse import quote, urlsplit

import pytest
from helpers import (
    LOOPBACK_IF,
    MCAST_ADDR,
    MockDMR,
    MockHTTPUpstream,
    MulticastSender,
    R2HProcess,
    build_config,
    find_free_port,
    find_free_udp_port,
    get_header,
    http_get,
    http_request,
    unix_http_request,
    wait_for_status_payload,
)

pytestmark = pytest.mark.multicast

API = "/player/api/cast"
COMMAND_HEADERS = {"X-R2H-Cast": "1", "Content-Type": "application/x-www-form-urlencoded"}
NEWS = "TV/News & Co"
SPORT = "TV/体育"
TOKEN = "s3cret-token"


@pytest.fixture(scope="module")
def sender():
    sender = MulticastSender()
    sender.start()
    yield sender
    sender.stop()


@pytest.fixture
def cast(r2h_binary, sender):
    """Factory for a daemon and the renderers around it."""
    created: list = []

    class Cast:
        def __init__(self) -> None:
            self.ssdp_port = find_free_udp_port()
            self.port = find_free_port()
            self.prefix = ""
            self.extra_channels: list[str] = []
            self.r2h: R2HProcess | None = None

        def config(self, *global_lines: str, enabled: bool | None = True) -> str:
            """*enabled* = None leaves the option out."""
            return build_config(
                self.port,
                [
                    *([] if enabled is None else [f"dlna-dmc = {'yes' if enabled else 'no'}"]),
                    f"lan-interface = {LOOPBACK_IF}",
                    f"upstream-interface = {LOOPBACK_IF}",
                    *global_lines,
                ],
                "\n".join(
                    [
                        "#EXTM3U",
                        '#EXTINF:-1 group-title="TV",News & Co',
                        f"rtp://{MCAST_ADDR}:{sender.port}",
                        '#EXTINF:-1 group-title="TV",体育',
                        f"rtp://{MCAST_ADDR}:{sender.port}?second=1",
                        '#EXTINF:-1 group-title="TV",Playlist',
                        "http://127.0.0.1:9/live.m3u8",
                        *self.extra_channels,
                    ]
                ),
            )

        def start(self, *global_lines: str, enabled: bool | None = True, args: list[str] | None = None) -> None:
            self.r2h = R2HProcess(
                r2h_binary,
                self.port,
                extra_args=args,
                config_content=self.config(*global_lines, enabled=enabled),
                env={"RTP2HTTPD_SSDP_PORT": str(self.ssdp_port)},
            )
            created.append(self.r2h)
            self.r2h.start()

        def reload(self, *global_lines: str, enabled: bool | None = True) -> None:
            assert self.r2h and self.r2h.process and self.r2h._config_path
            with open(self.r2h._config_path, "w") as file:
                file.write(self.config(*global_lines, enabled=enabled))
            self.r2h.process.send_signal(signal.SIGHUP)

        def wait_status(self, status: int, headers: dict | None = None) -> None:
            deadline = time.monotonic() + 5
            while http_get("127.0.0.1", self.port, API, headers=headers)[0] != status:
                assert time.monotonic() < deadline
                time.sleep(0.05)

        def tv(self, **kwargs) -> MockDMR:
            tv = MockDMR(self.ssdp_port, **kwargs)
            created.append(tv)
            tv.start()
            return tv

        def list(self, headers: dict | None = None) -> dict:
            status, _, body = http_get("127.0.0.1", self.port, self.prefix + API, headers=headers)
            assert status == 200, body
            return json.loads(body)

        def post(self, name: str, headers: dict | None = None, **params: str) -> tuple[int, dict]:
            body = "&".join(f"{key}={quote(value, safe='')}" for key, value in params.items()).encode()
            status, _, data = http_request(
                "127.0.0.1",
                self.port,
                "POST",
                f"{self.prefix}{API}/{name}",
                headers={**COMMAND_HEADERS, **(headers or {})},
                body=body,
            )
            return status, json.loads(data)

        def wait(self, predicate, timeout: float = 10.0, headers: dict | None = None) -> list[dict]:
            deadline = time.monotonic() + timeout
            while True:
                devices = self.list(headers)["devices"]
                if predicate(devices):
                    return devices
                assert time.monotonic() < deadline, devices
                time.sleep(0.05)

        def wait_device(self, headers: dict | None = None) -> str:
            return self.wait(lambda devices: devices, headers=headers)[0]["id"]

        def wait_state(self, state: str, timeout: float = 10.0, headers: dict | None = None) -> dict:
            return self.wait(lambda devices: devices and devices[0]["state"] == state, timeout, headers)[0]

        def play(self, device: str, source: str = NEWS, headers: dict | None = None) -> None:
            assert self.post("play", headers, device=device, source=source) == (200, {"success": True})

    try:
        yield Cast()
    finally:
        for item in reversed(created):
            item.stop()


class TestDiscovery:
    def test_finds_renderer_with_media_server_off(self, cast):
        tv = cast.tv(name='Living <"Room"> 电视')
        cast.start()
        device = cast.wait(lambda devices: devices)[0]
        assert device["name"] == 'Living <"Room"> 电视'
        assert device["model"] == "Model & One"
        assert device["state"] == "idle"
        assert device["source"] == device["title"] == device["error"] == ""
        assert tv.description_requests == ["/dev/description.xml"]

    def test_search_finds_renderer_switched_on_later(self, cast):
        cast.start()
        assert cast.list()["devices"] == []
        cast.tv()
        assert cast.post("search") == (200, {"success": True})
        assert cast.list()["searching"] is True
        cast.wait_device()

    def test_repeated_announcements_give_one_device(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        for _ in range(5):
            tv.notify()
        time.sleep(0.5)
        assert [item["id"] for item in cast.list()["devices"]] == [device]
        assert len(tv.description_requests) == 1

    def test_lists_several_renderers(self, cast):
        cast.tv(name="One")
        cast.tv(name="Two", udn="uuid:two")
        cast.start()
        devices = cast.wait(lambda devices: len(devices) == 2)
        assert {item["name"] for item in devices} == {"One", "Two"}
        assert devices[0]["id"] != devices[1]["id"]

    def test_byebye_removes_device(self, cast):
        tv = cast.tv()
        cast.start()
        cast.wait_device()
        tv.answer_search = False
        tv.notify("ssdp:byebye")
        cast.wait(lambda devices: not devices)

    def test_device_silent_during_search_is_dropped(self, cast):
        tv = cast.tv()
        cast.start()
        cast.wait_device()
        tv.answer_search = False
        time.sleep(3)
        cast.post("search")
        cast.wait(lambda devices: not devices, timeout=12)

    @pytest.mark.parametrize(
        ("control_url", "url_base", "expected"),
        [
            ("control?id=1", None, "/dev/control?id=1"),
            ("../ctl", None, "/ctl"),
            ("ctl", "http://127.0.0.1:{port}/base/", "/base/ctl"),
            ("http://127.0.0.1:{port}/abs", None, "/abs"),
        ],
    )
    def test_resolves_control_url(self, cast, control_url, url_base, expected):
        tv = cast.tv(answer_search=False)
        tv.control_url = control_url.format(port=tv.port)
        tv.url_base = url_base.format(port=tv.port) if url_base else None
        tv.answer_search = True
        cast.start()
        cast.play(cast.wait_device())
        tv.wait_for(lambda tv: tv.control_paths)
        assert tv.control_paths[0] == expected


class TestUntrustedDevices:
    @pytest.mark.parametrize(
        ("control_url", "url_base"),
        [
            ("http://192.0.2.1/control", None),
            ("http://127.0.0.2/control", None),
            ("http://tv.example/control", None),
            ("https://127.0.0.1/control", None),
            ("/control", "http://192.0.2.1/"),
        ],
    )
    def test_control_url_on_another_host(self, cast, control_url, url_base):
        tv = cast.tv(control_url=control_url, url_base=url_base)
        cast.start()
        tv.wait_for(lambda tv: tv.description_requests)
        time.sleep(0.5)
        assert cast.list()["devices"] == []

    def test_redirect_is_not_followed(self, cast):
        other = cast.tv(answer_search=False)
        tv = cast.tv(description_redirect=other.location)
        cast.start()
        tv.wait_for(lambda tv: tv.description_requests)
        time.sleep(0.5)
        assert other.description_requests == []
        assert cast.list()["devices"] == []

    @pytest.mark.parametrize(
        "description",
        [
            b"<root" + b" " * 300_000 + b"/>",
            b"not xml",
            b'<!DOCTYPE r [<!ENTITY a "b">]><root xmlns="urn:schemas-upnp-org:device-1-0">&a;</root>',
            b"",
        ],
        ids=["oversized", "malformed", "doctype", "empty"],
    )
    def test_unusable_description(self, cast, description):
        tv = cast.tv(description=description)
        cast.start()
        tv.wait_for(lambda tv: tv.description_requests)
        time.sleep(0.5)
        assert cast.list()["devices"] == []

    @pytest.mark.parametrize("location", ["http://192.0.2.1/d.xml", "http://127.0.0.2/d.xml", "file:///etc/passwd"])
    def test_announced_location_on_another_host(self, cast, location):
        tv = cast.tv(answer_search=False)
        cast.start()
        tv.wait_for(lambda tv: tv.searches)
        tv.notify(location=location)
        time.sleep(0.5)
        assert cast.list()["devices"] == []


class TestCasting:
    def test_transitioning_after_play_timeout(self, cast):
        """A live renderer can pull continuously without ever acknowledging Play."""
        tv = cast.tv(drop_reply={"Play": 20})
        tv.forced_state = "TRANSITIONING"
        cast.start("workers = 2")
        device = cast.wait_device()
        cast.play(device)
        cast.wait_state("playing", timeout=4)
        assert tv.bytes_played > 0
        tv.forced_state = "LG_TRANSITIONING"
        polls = len(tv.actions)
        tv.wait_for(lambda tv: len(tv.actions) > polls, timeout=14)
        assert cast.list()["devices"][0]["state"] == "playing"
        assert tv.action_names() == ["Stop", "SetAVTransportURI", "Play"]
        tv.stop_playback()
        cast.wait_state("stopped", timeout=10)

    def test_missing_play_reply(self, cast):
        """The TV starts the channel even if the Play response never arrives."""
        tv = cast.tv(drop_reply={"Play": 0})
        cast.start()
        device = cast.wait_device()
        cast.play(device)
        tv.wait_for(lambda tv: tv.bytes_played > 0)
        state = cast.wait(lambda devices: devices[0]["state"] in ("error", "playing"))[0]
        assert state["state"] == "playing", state
        assert tv.action_names() == ["Stop", "SetAVTransportURI", "Play"]
        assert cast.post("stop", device=device)[0] == 200
        cast.wait_state("idle")

    def test_renderer_pulls_the_stream(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        cast.play(device)
        assert cast.list()["devices"][0]["state"] != "idle"
        state = cast.wait_state("playing")
        assert state["source"] == NEWS
        assert state["title"] == "News & Co"
        tv.wait_for(lambda tv: tv.bytes_played > 100_000)
        assert tv.play_status == 200

        assert tv.action_names() == ["Stop", "SetAVTransportURI", "Play"]
        arguments = tv.actions[1][1]
        assert arguments["InstanceID"] == "0"
        uri = urlsplit(arguments["CurrentURI"])
        assert (uri.scheme, uri.netloc) == ("http", f"127.0.0.1:{cast.port}")
        didl = ET.fromstring(arguments["CurrentURIMetaData"])
        resource = didl.find(".//{urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/}res")
        assert resource is not None
        assert resource.text == arguments["CurrentURI"]
        assert resource.attrib["protocolInfo"].startswith("http-get:*:video/mpeg:")
        assert didl.findtext(".//{http://purl.org/dc/elements/1.1/}title") == "News & Co"
        assert tv.actions[2][1] == {"InstanceID": "0", "Speed": "1"}

        # No client but the renderer is connected, as after closing the page
        payload = wait_for_status_payload("127.0.0.1", cast.port, lambda p: len(p["clients"]) == 1)
        assert "/live/" not in json.dumps(cast.list())
        assert payload["clients"]

    def test_change_channel(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        cast.play(device)
        cast.wait_state("playing")
        first = tv.uri
        cast.play(device, SPORT)
        state = cast.wait(lambda d: d[0]["state"] == "playing" and d[0]["source"] == SPORT)[0]
        assert state["title"] == "体育"
        assert tv.action_names() == ["Stop", "SetAVTransportURI", "Play"] * 2
        assert tv.uri != first
        wait_for_status_payload("127.0.0.1", cast.port, lambda p: len(p["clients"]) == 1)

    def test_only_the_latest_command_counts(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        for source in (NEWS, SPORT, NEWS, SPORT):
            cast.play(device, source)
        assert cast.wait_state("playing")["source"] == SPORT
        assert tv.action_names().count("Play") == 1

    def test_stop(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        cast.play(device)
        cast.wait_state("playing")
        assert cast.post("stop", device=device) == (200, {"success": True})
        state = cast.wait_state("idle")
        assert state["source"] == state["error"] == ""
        assert tv.state == "STOPPED"
        wait_for_status_payload("127.0.0.1", cast.port, lambda p: not p["clients"])
        polls = len(tv.actions)
        time.sleep(1.5)
        assert len(tv.actions) == polls

    def test_stopped_at_the_renderer(self, cast):
        tv = cast.tv()
        cast.start()
        cast.play(cast.wait_device())
        cast.wait_state("playing")
        tv.stop_playback()
        cast.wait_state("stopped", timeout=12)

    def test_paused_at_the_renderer(self, cast):
        tv = cast.tv()
        cast.start()
        cast.play(cast.wait_device())
        cast.wait_state("playing")
        tv.forced_state = "PAUSED_PLAYBACK"
        cast.wait_state("paused", timeout=8)

    def test_metadata_refused(self, cast):
        tv = cast.tv(faults={"SetAVTransportURI": [402]})
        cast.start()
        cast.play(cast.wait_device())
        cast.wait_state("playing")
        assert tv.action_names() == ["Stop", "SetAVTransportURI", "SetAVTransportURI", "Play"]
        assert tv.actions[2][1]["CurrentURIMetaData"] == ""

    def test_play_while_transitioning(self, cast):
        tv = cast.tv(faults={"Play": [701, 701]})
        cast.start()
        cast.play(cast.wait_device())
        cast.wait_state("playing")
        assert tv.action_names().count("Play") == 3

    @pytest.mark.parametrize(("suffix", "mime"), [("mp4", "video/mp4"), ("flv", "video/x-flv"), ("mp3", "audio/mpeg")])
    def test_renderer_decides_format(self, cast, suffix, mime):
        upstream = MockHTTPUpstream(routes={f"/media.{suffix}": {"headers": {"Content-Type": mime}, "body": b"abc"}})
        upstream.start()
        try:
            cast.extra_channels = ["#EXTINF:-1,Media", f"http://127.0.0.1:{upstream.port}/media.{suffix}?v=1$HD"]
            tv = cast.tv()
            cast.start()
            cast.play(cast.wait_device(), "Media/HD")
            tv.wait_for(lambda tv: tv.bytes_played == 3)
            assert tv.uri.endswith("." + suffix)
            assert f"http-get:*:{mime}:*" in tv.actions[1][1]["CurrentURIMetaData"]
            path = urlsplit(tv.uri).path
            status, headers, body = http_get("127.0.0.1", cast.port, path)
            assert (status, headers["Content-Type"], body) == (200, mime, b"abc")
            assert "contentFeatures.dlna.org" not in headers
        finally:
            upstream.stop()

    @pytest.mark.parametrize("token", [False, True])
    def test_hls_resources(self, cast, token):
        mime = "application/vnd.apple.mpegurl"
        master = b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000\nsub/stream.m3u8\n"
        media = b'#EXTM3U\n#EXT-X-MAP:URI="/init.mp4"\n#EXTINF:6,\npart.m4s?x=a%2Fb&n=2\n'
        upstream = MockHTTPUpstream(
            routes={
                "/master.m3u8": {"headers": {"Content-Type": mime}, "body": master},
                "/sub/stream.m3u8": {"headers": {"Content-Type": mime}, "body": media},
                "/init.mp4": {"headers": {"Content-Type": "video/mp4"}, "body": b"init"},
                "/sub/part.m4s": {"headers": {"Content-Type": "video/iso.segment"}, "body": b"segment"},
            }
        )
        upstream.start()
        try:
            base = f"http://127.0.0.1:{upstream.port}/master.m3u8"
            cast.extra_channels = [
                f'#EXTINF:-1 catchup="default" catchup-source="{base}?playseek={{utc}}-{{utcend}}",HLS',
                base,
            ]
            tv = cast.tv()
            headers = {"Cookie": f"r2h-token={TOKEN}"} if token else {}
            cast.prefix = "/iptv"
            cast.start("workers = 3", "app-path-prefix = /iptv", *([f"r2h-token = {TOKEN}"] if token else []))
            device = cast.wait_device(headers)
            last = ""
            for params in ({}, {"catchup": "1704110400-1704114000"}):
                assert cast.post("play", headers, device=device, source="HLS", **params)[0] == 200
                tv.wait_for(lambda tv, last=last: tv.uri != last and tv.bytes_played > 0)
                last = tv.uri
                assert last.endswith(".m3u8") and TOKEN not in last
                status, response, playlist = http_get("127.0.0.1", cast.port, urlsplit(last).path)
                assert (status, response["Content-Type"]) == (200, mime)
                child = playlist.decode().splitlines()[-1]
                assert child.startswith("/iptv/hls/") and TOKEN not in child
                status, _, content = http_get("127.0.0.1", cast.port, child)
                assert status == 200 and TOKEN.encode() not in content
                init = content.decode().split('"')[1]
                segment = content.decode().splitlines()[-1]
                assert http_get("127.0.0.1", cast.port, init)[2] == b"init"
                status, response, data = http_get("127.0.0.1", cast.port, segment)
                assert (status, response["Content-Type"], data) == (200, "video/iso.segment", b"segment")
                assert upstream.requests_log[-1]["path"] == "/sub/part.m4s?x=a%2Fb&n=2"
                assert http_get("127.0.0.1", cast.port, segment.replace("part.m4s", "other.ts"))[0] in (401, 404)
                assert segment.split("/")[3] not in cast.r2h.read_log()
        finally:
            upstream.stop()


class TestCatchup:
    def test_position_and_seek(self, cast):
        cast.extra_channels = [
            '#EXTINF:-1 catchup="default" catchup-source="http://127.0.0.1:9/archive?playseek={utc}-{utcend}",Replay',
            "http://127.0.0.1:9/live.ts",
        ]
        tv = cast.tv()
        tv.forced_state = "PLAYING"
        tv.rel_time = "0:03:20.500"
        cast.start("workers = 3")
        device = cast.wait_device()
        first = "1704110400-1704114000"
        assert cast.post("play", device=device, source="Replay", catchup=first)[0] == 200
        cast.wait(lambda devices: 200000 <= devices[0]["elapsedMs"] < 205000)
        tv.rel_time = "NOT_IMPLEMENTED"
        second = "1704111000-1704114000"
        assert cast.post("play", device=device, source="Replay", catchup=second)[0] == 200
        assert cast.list()["devices"][0]["elapsedMs"] < 2000
        assert cast.wait_state("playing")["catchup"] == second
        assert second in tv.uri
        cast.wait(lambda devices: 500 <= devices[0]["elapsedMs"] < 5000)
        tv.forced_state = "PAUSED_PLAYBACK"
        paused = cast.wait_state("paused")["elapsedMs"]
        time.sleep(0.25)
        assert cast.list()["devices"][0]["elapsedMs"] == paused

    @pytest.mark.parametrize("token", [False, True])
    def test_cast_programme(self, cast, token):
        data = (b"\x47\x1f\xff\x10" + b"\xff" * 184) * 50
        route = {"body": data, "headers": {"Content-Type": "video/mp2t"}}
        upstream = MockHTTPUpstream(routes={"/archive": route, "/replay/1704110400.ts": route})
        upstream.start()
        try:
            base = f"http://127.0.0.1:{upstream.port}"
            cast.extra_channels = [
                f'#EXTINF:-1 catchup="default" catchup-source="{base}/archive?playseek={{utc:YmdHMS}}-{{utcend:YmdHMS}}",Show',
                f"{base}/live.ts$HD",
                f"{base}/live.ts$SD",
                f'#EXTINF:-1 catchup="default" catchup-source="{base}/replay/{{(b)timestamp}}.ts?duration={{duration}}",Other',
                f"{base}/other.ts",
            ]
            tv = cast.tv()
            headers = {"Cookie": f"r2h-token={TOKEN}"} if token else {}
            cast.start("workers = 3", "hdhomerun = yes", *([f"r2h-token = {TOKEN}"] if token else []))
            device = cast.wait_device(headers)
            window = "1704110400-1704114000"
            assert cast.post("play", headers, device=device, source="Show/SD", catchup=window)[0] == 200
            tv.wait_for(lambda tv: tv.bytes_played == len(data))
            path = urlsplit(tv.uri).path
            assert path.startswith("/catchup/") and window in path and TOKEN not in tv.uri
            assert upstream.requests_log[0]["path"] == "/archive?playseek=20240101120000-20240101130000"
            status = cast.list(headers)["devices"][0]
            assert (status["source"], status["catchup"]) == ("Show/SD", window)
            assert http_get("127.0.0.1", cast.port, path + "?playseek=other")[2] == data
            assert upstream.requests_log[-1]["path"] == upstream.requests_log[0]["path"]
            if token:
                assert http_get("127.0.0.1", cast.port, path.replace("1704114000", "1704114100"))[0] == 401
                ticket = path.split("/")[-1][:-3]
                assert ticket not in cast.r2h.read_log()
                info = json.loads(http_get("127.0.0.1", cast.port, "/discover.json", headers=headers)[2])
                key_path = urlsplit(info["BaseURL"]).path
                assert http_get("127.0.0.1", cast.port, key_path + path)[0] == 404

            assert (
                cast.post("play", headers, device=device, source="Show/SD", catchup="1704114000-1704117600")[0] == 200
            )
            tv.wait_for(lambda tv: len(upstream.requests_log) >= 3)
            assert upstream.requests_log[-1]["path"] == "/archive?playseek=20240101130000-20240101140000"
            assert cast.post("play", headers, device=device, source="Other", catchup=window)[0] == 200
            tv.wait_for(lambda tv: len(upstream.requests_log) >= 4)
            assert upstream.requests_log[-1]["path"] == "/replay/1704110400.ts?duration=3600"
            if token:
                other = urlsplit(tv.uri).path.split("/")[2]
                assert http_get("127.0.0.1", cast.port, path.replace(path.split("/")[2], other))[0] == 401
            cast.play(device, headers=headers)
            tv.wait_for(lambda tv: "/live/" in tv.uri and tv.bytes_played > len(data))
            assert cast.wait_state("playing", headers=headers)["catchup"] == ""
        finally:
            upstream.stop()

    def test_reject_invalid_replays(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        for window in ("", "abc", "1-1", "2-1", "1-9999999999", "1-2&url=evil", "1-2/3"):
            assert cast.post("play", device=device, source=NEWS, catchup=window) == (
                400,
                {"success": False, "error": "invalid_request"},
            )
        assert cast.post("play", device=device, source=NEWS, catchup="1704110400-1704114000") == (
            400,
            {"success": False, "error": "unsupported_source"},
        )
        assert tv.actions == []


class TestFailures:
    @pytest.mark.parametrize(
        ("faults", "error", "code"),
        [
            ({"SetAVTransportURI": [714, 714]}, "format", 714),
            ({"SetAVTransportURI": [716, 716]}, "rejected", 716),
            ({"Play": [705]}, "rejected", 705),
        ],
    )
    def test_refused(self, cast, faults, error, code):
        cast.tv(faults=faults)
        cast.start()
        device = cast.wait_device()
        cast.play(device)
        state = cast.wait_state("error")
        assert (state["error"], state["upnpError"]) == (error, code)
        # The device stays usable
        cast.play(device)
        cast.wait_state("playing")

    def test_unreachable(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        tv.stop_http()
        cast.play(device)
        assert cast.wait_state("error")["error"] == "unreachable"

    def test_command_times_out(self, cast):
        cast.tv(hang={"SetAVTransportURI"})
        cast.start()
        cast.play(cast.wait_device())
        assert cast.wait_state("error", timeout=15)["error"] == "timeout"

    def test_command_during_a_hanging_one(self, cast):
        """Stop supersedes an action even when the renderer never answers it."""
        tv = cast.tv(hang={"SetAVTransportURI"})
        cast.start()
        device = cast.wait_device()
        cast.play(device)
        tv.wait_for(lambda tv: "SetAVTransportURI" in tv.action_names())
        started = time.monotonic()
        assert cast.post("stop", device=device)[0] == 200
        assert time.monotonic() - started < 1
        cast.wait_state("idle", timeout=3)

    def test_lost_during_playback(self, cast):
        tv = cast.tv()
        cast.start()
        cast.play(cast.wait_device())
        cast.wait_state("playing")
        tv.stop_http()
        assert cast.wait_state("error", timeout=15)["error"] == "lost"

    def test_playback_never_starts(self, cast):
        tv = cast.tv()
        cast.start()
        tv.forced_state = "STOPPED"
        cast.play(cast.wait_device())
        assert cast.wait_state("error", timeout=15)["error"] == "playback_failed"
        tv.wait_for(lambda tv: tv.action_names()[-1] == "Stop")

    def test_stop_not_confirmed(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        cast.play(device)
        cast.wait_state("playing")
        tv.faults["Stop"] = [501]
        cast.post("stop", device=device)
        state = cast.wait_state("error")
        assert (state["error"], state["upnpError"]) == ("stop_failed", 501)


class TestAccess:
    def test_token(self, cast):
        tv = cast.tv()
        cast.start(f"r2h-token = {TOKEN}")
        for method, path in (("GET", API), ("POST", f"{API}/play"), ("POST", f"{API}/stop"), ("POST", f"{API}/search")):
            assert http_request("127.0.0.1", cast.port, method, path, headers=COMMAND_HEADERS)[0] == 401
        cookie = {"Cookie": f"r2h-token={TOKEN}"}
        cast.play(cast.wait_device(cookie), headers=cookie)
        cast.wait_state("playing", headers=cookie)
        assert tv.play_status == 200
        assert TOKEN not in str(tv.actions)

        # The ticket opens nothing but its own stream, and is not shown to browsers
        ticket_url = urlsplit(tv.uri).path
        ticket = ticket_url.rsplit("/", 1)[1].removesuffix(".ts")
        assert ticket not in json.dumps(cast.list(cookie))
        assert ticket not in cast.r2h.read_log()
        assert http_get("127.0.0.1", cast.port, ticket_url.replace(ticket, "0" * len(ticket)))[0] == 401
        assert http_get("127.0.0.1", cast.port, f"{API}?r2h-token={ticket}")[0] == 401
        assert ticket not in cast.r2h.read_log()

        cast.reload(f"r2h-token = {TOKEN}", "hdhomerun = yes", enabled=False)
        cast.wait_status(404, cookie)
        assert http_request("127.0.0.1", cast.port, "HEAD", ticket_url)[0] == 401

    @pytest.mark.parametrize("allow", ["", "https://controller.example", "*"])
    def test_cast_uses_global_cors(self, cast, allow):
        cast.start(*([f"cors-allow-origin = {allow}"] if allow else []))
        origin = {"Origin": "https://controller.example", "Sec-Fetch-Site": "cross-site"}
        preflight = {
            **origin,
            "Access-Control-Request-Method": "POST",
            "Access-Control-Request-Headers": "x-r2h-cast",
        }
        path = f"{API}/search"
        status, headers, _ = http_request("127.0.0.1", cast.port, "OPTIONS", path, headers=preflight)
        assert get_header(headers, "Access-Control-Allow-Origin") == allow
        if allow:
            assert status == 204
            assert get_header(headers, "Access-Control-Allow-Methods") == "POST"
            assert get_header(headers, "Access-Control-Allow-Headers") == "x-r2h-cast"
            status, headers, _ = http_request(
                "127.0.0.1", cast.port, "POST", path, headers={**COMMAND_HEADERS, **origin}
            )
            assert status == 200
            assert get_header(headers, "Access-Control-Allow-Origin") == allow
        else:
            assert status == 405
        # A browser enforces the returned origin, including for simple GETs.
        other = {"Origin": "https://another.example", "Sec-Fetch-Site": "cross-site"}
        status, headers, _ = http_get("127.0.0.1", cast.port, API, headers=other)
        assert status == 200
        assert get_header(headers, "Access-Control-Allow-Origin") == allow

    def test_gateway_strips_host_port(self, cast):
        # fnOS forwards Host without the port over a Unix socket.
        with tempfile.TemporaryDirectory() as tmp:
            sock = os.path.join(tmp, "app.sock")
            cast.prefix = "/app/rtp2httpd"
            cast.start(f"app-path-prefix = {cast.prefix}", args=["-l", sock])
            path = f"{cast.prefix}{API}/search"
            origin = {"Origin": "http://localhost:5880"}
            assert unix_http_request(sock, "POST", path, headers={**origin, **COMMAND_HEADERS})[0] == 200
            assert unix_http_request(sock, "POST", path, headers=origin)[0] == 403

    def test_reverse_proxy_cast(self, cast):
        tv = cast.tv()
        cast.start("xff = yes", "cors-allow-origin = *")
        proxy = {"Host": "backend:5140", "X-Forwarded-Host": "tv.example", "Origin": "http://tv.example:8080"}
        cast.play(cast.wait_device(), headers=proxy)
        cast.wait_state("playing")
        assert tv.play_status == 200

    def test_commands_need_post_and_header(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        body = f"device={device}&source={quote(NEWS)}"
        form = {"Content-Type": "application/x-www-form-urlencoded"}
        status, _, _ = http_request("127.0.0.1", cast.port, "POST", f"{API}/play", headers=form, body=body.encode())
        assert status == 403
        assert http_get("127.0.0.1", cast.port, f"{API}/play?{body}", headers=COMMAND_HEADERS)[0] == 405
        assert http_request("127.0.0.1", cast.port, "POST", API, headers=COMMAND_HEADERS)[0] == 405
        time.sleep(0.3)
        assert tv.actions == []

    def test_invalid_input(self, cast):
        tv = cast.tv()
        cast.start()
        device = cast.wait_device()
        cases = [
            ("play", {}, 400, "invalid_request"),
            ("play", {"device": device}, 400, "invalid_request"),
            ("play", {"device": "../etc", "source": NEWS}, 400, "invalid_request"),
            ("play", {"device": tv.location, "source": NEWS}, 400, "invalid_request"),
            ("play", {"device": "0" * 16, "source": NEWS}, 404, "unknown_device"),
            ("play", {"device": device, "source": "Nope"}, 404, "unknown_source"),
            ("play", {"device": device, "source": "http://192.0.2.1/x.ts"}, 404, "unknown_source"),
            ("play", {"device": device, "source": f"rtp/{MCAST_ADDR}:1234"}, 404, "unknown_source"),
            ("play", {"device": device, "source": "x" * 5000}, 400, "invalid_request"),
            ("stop", {}, 400, "invalid_request"),
            ("stop", {"device": "0" * 16}, 404, "unknown_device"),
            ("SetVolume", {"device": device}, 404, "not_found"),
        ]
        for name, params, status, error in cases:
            assert cast.post(name, **params) == (status, {"success": False, "error": error}), (name, params)
        time.sleep(0.3)
        assert tv.actions == []

    def test_hostname_and_path_prefix(self, cast):
        """The renderer addresses the server by IP, which the hostname check has to let through."""
        tv = cast.tv()
        cast.prefix = "/iptv"
        cast.start("hostname = tv.example", "app-path-prefix = /iptv")
        host = {"Host": "tv.example"}
        assert http_get("127.0.0.1", cast.port, f"/iptv{API}", headers={"Host": "evil.example"})[0] == 400
        cast.play(cast.wait_device(host), headers=host)
        cast.wait_state("playing", headers=host)
        assert urlsplit(tv.uri).path.startswith("/iptv/live/")
        assert tv.play_status == 200

    def test_custom_player_path(self, cast):
        cast.start("player-page-path = /tv/watch")
        assert http_get("127.0.0.1", cast.port, "/tv/watch/api/cast")[0] == 200
        assert http_get("127.0.0.1", cast.port, API)[0] == 404


class TestLifecycle:
    @pytest.mark.parametrize(
        ("enabled", "lines"),
        [(None, []), (False, []), (None, [f"r2h-token = {TOKEN}"])],
        ids=["default", "no", "token"],
    )
    def test_disabled(self, cast, enabled, lines):
        tv = cast.tv()
        cast.start(*lines, enabled=enabled)
        cookie = {"Cookie": f"r2h-token={TOKEN}"}
        for method, path in (("GET", API), ("POST", f"{API}/play")):
            assert http_request("127.0.0.1", cast.port, method, path, headers=COMMAND_HEADERS | cookie)[0] == 404
        tv.notify()
        time.sleep(1)
        assert tv.searches == 0
        assert tv.description_requests == []
        assert b'"castEnabled":false' in http_get("127.0.0.1", cast.port, "/player", headers=cookie)[2]
        if sys.platform == "linux":
            # The mock TV is the only one on the port
            with open("/proc/net/udp") as table:
                assert table.read().count(f":{cast.ssdp_port:04X} ") == 1
        elif sys.platform == "darwin":
            command = ["lsof", "-nP", f"-iUDP:{cast.ssdp_port}"]
            assert "rtp2http" not in subprocess.run(command, capture_output=True, text=True, check=False).stdout

    def test_enabled_in_page(self, cast):
        cast.start()
        assert b'"castEnabled":true' in http_get("127.0.0.1", cast.port, "/player")[2]

    def test_workers_agree(self, cast):
        tv = cast.tv()
        cast.start("workers = 4")
        device = cast.wait_device()
        cast.play(device)
        cast.wait_state("playing")
        tv.forced_state = "PLAYING"
        for _ in range(30):
            [item] = cast.list()["devices"]
            assert (item["id"], item["state"], item["source"]) == (device, "playing", NEWS)
        for source in (SPORT, NEWS, SPORT):
            cast.play(device, source)
            for _ in range(10):
                assert cast.list()["devices"][0]["source"] == source
        cast.wait_state("playing")
        assert tv.uri.count("/live/") == 1

    def test_restarted_worker_resumes(self, cast):
        tv = cast.tv()
        cast.start("workers = 2")
        device = cast.wait_device()
        cast.play(device)
        cast.wait_state("playing")
        # The stream may be served by the worker that dies, so the mock TV pretends to reconnect
        tv.forced_state = "PLAYING"
        payload = wait_for_status_payload("127.0.0.1", cast.port, lambda p: len(p["workers"]) == 2)
        pid = next(worker["pid"] for worker in payload["workers"] if worker["id"] == 0)
        os.kill(pid, signal.SIGKILL)
        polls = len(tv.actions)
        tv.wait_for(lambda tv: len(tv.actions) > polls, timeout=15)
        assert cast.list()["devices"][0]["state"] == "playing"
        assert tv.action_names() == ["Stop", "SetAVTransportURI", "Play"]
        assert cast.post("stop", device=device)[0] == 200
        cast.wait_state("idle")

    def test_reload_switches_the_feature(self, cast):
        tv = cast.tv()
        cast.start(enabled=False)

        cast.reload(enabled=True)
        cast.wait_status(200)
        device = cast.wait_device()
        cast.reload(enabled=False)
        cast.wait_status(404)
        searches = tv.searches
        time.sleep(0.7)
        assert tv.searches == searches
        cast.reload(enabled=True)
        cast.wait_status(200)
        assert cast.wait_device() == device

    def test_resources_do_not_outlast_casting(self, cast):
        """The tuner hands out the same source, but under a scope of its own."""
        upstream = MockHTTPUpstream(
            routes={
                "/list.m3u8": {"body": b"#EXTM3U\n#EXTINF:5,\npart.ts\n"},
                "/part.ts": {"body": b"segment", "headers": {"Content-Type": "video/mp2t"}},
            }
        )
        upstream.start()
        try:
            cast.extra_channels = ["#EXTINF:-1,HLS", f"http://127.0.0.1:{upstream.port}/list.m3u8"]
            tv = cast.tv()
            cast.start("hdhomerun = yes")
            cast.play(cast.wait_device(), "HLS")
            tv.wait_for(lambda tv: tv.uri)
            lineup = json.loads(http_get("127.0.0.1", cast.port, "/lineup.json")[2])
            tuned = next(urlsplit(c["URL"]).path for c in lineup if c["GuideName"] == "HLS")
            cast_part, tuner_part = (
                http_get("127.0.0.1", cast.port, path)[2].decode().splitlines()[-1]
                for path in (urlsplit(tv.uri).path, tuned)
            )
            for part in (cast_part, tuner_part):
                assert http_get("127.0.0.1", cast.port, part)[2] == b"segment"

            cast.reload("hdhomerun = yes", enabled=False)
            cast.wait_status(404)
            assert http_get("127.0.0.1", cast.port, cast_part)[0] == 404
            assert http_get("127.0.0.1", cast.port, tuner_part)[2] == b"segment"
        finally:
            upstream.stop()

    def test_command_line_switch(self, cast):
        cast.tv()
        cast.start(enabled=None, args=["--dlna-dmc"])
        cast.wait_device()

    def test_token_set_and_removed_by_reload(self, cast):
        tv = cast.tv()
        cookie = {"Cookie": f"r2h-token={TOKEN}"}
        cast.start()
        device = cast.wait_device()
        cast.play(device)
        cast.wait_state("playing")
        open_url = urlsplit(tv.uri).path

        cast.reload(f"r2h-token = {TOKEN}")
        cast.wait_status(401)
        assert http_request("127.0.0.1", cast.port, "POST", f"{API}/play", headers=COMMAND_HEADERS)[0] == 401
        assert http_get("127.0.0.1", cast.port, open_url)[0] == 401
        cast.play(device, SPORT, headers=cookie)
        cast.wait(lambda d: d and d[0]["state"] == "playing" and d[0]["source"] == SPORT, headers=cookie)
        assert tv.play_status == 200
        assert TOKEN not in str(tv.actions)

        old_ticket = urlsplit(tv.uri).path
        cast.reload()
        cast.wait_status(200)
        assert http_request("127.0.0.1", cast.port, "HEAD", old_ticket)[0] == 404
        cast.play(cast.wait_device())
        cast.wait(lambda d: d and d[0]["state"] == "playing" and d[0]["source"] == NEWS)

    def test_token_leaves_nothing_announced(self, cast):
        """Casting works with a token, while features that cannot authenticate stay silent."""
        tv = cast.tv()
        cookie = {"Cookie": f"r2h-token={TOKEN}"}
        cast.start(f"r2h-token = {TOKEN}", "dlna-dms = yes", "hdhomerun = yes")
        cast.wait_device(cookie)
        assert tv.search_all() == []
        time.sleep(1)
        assert tv.searches > 0
        assert tv.foreign_announcements == []

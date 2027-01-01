"""E2E tests for the live channel index and the HDHomeRun HTTP API."""

from __future__ import annotations

import json
import os
import re
import signal
import time
from pathlib import Path
from xml.etree import ElementTree

import pytest
from helpers import (
    LOOPBACK_IF,
    MockHTTPUpstream,
    MockHTTPUpstreamSilent,
    R2HProcess,
    build_config,
    find_free_port,
    http_get,
    http_request,
)

pytestmark = pytest.mark.http_proxy

TOKEN = "s3cret-token"
TS_BODY = (b"\x47\x1f\xff\x10" + b"\xff" * 184) * 20
OTHER_BODY = (b"\x47\x1f\xff\x11" + b"\xee" * 184) * 20
HLS_TYPE = "application/vnd.apple.mpegurl"

NOT_FOUND_PATHS = ["/discover.json", "/lineup.json", "/lineup_status.json", "/device.xml", "/auto/v1"]


@pytest.fixture(scope="module")
def upstream():
    routes = {
        "/one-hd": {"body": TS_BODY, "headers": {"Content-Type": "video/mp2t"}},
        "/one-sd": {"body": OTHER_BODY, "headers": {"Content-Type": "video/mp2t"}},
        "/two": {"body": OTHER_BODY, "headers": {"Content-Type": "video/mp2t"}},
        "/hls.m3u8": {"body": b"#EXTM3U\n#EXTINF:5,\nsegment.ts\n", "headers": {"Content-Type": HLS_TYPE}},
        "/segment.ts": {"body": OTHER_BODY, "headers": {"Content-Type": "video/mp2t"}},
        "/guide.xml": {"body": b"<tv></tv>", "headers": {"Content-Type": "application/xml"}},
    }
    server = MockHTTPUpstream(routes=routes)
    server.start()
    yield server
    server.stop()


def services(upstream: MockHTTPUpstream) -> str:
    base = f"http://127.0.0.1:{upstream.port}"
    return f"""#EXTM3U x-tvg-url="{base}/guide.xml"
#EXTINF:-1 tvg-id="one" group-title="News",One
{base}/one-hd$HD
{base}/one-sd$SD
#EXTINF:-1 tvg-chno="005" group-title="News" catchup="default" catchup-source="{base}/two?playseek={{utc}}-{{utcend}}",Two
{base}/two
#EXTINF:-1 tvg-chno="5" group-title="Sport",Conflict "quoted" & <x>
{base}/two
#EXTINF:-1 tvg-chno="7-1" group-title="Sport",Sub
{base}/hls.m3u8
{base}/two
#EXTINF:-1 tvg-chno="abc" group-title="Sport",One
{base}/two
#EXTINF:-1 group-title="Sport",HLS
{base}/hls.m3u8
#EXTINF:-1 group-title="News",One
{base}/one-sd$Backup
"""


def start(binary, config: str, port: int) -> R2HProcess:
    process = R2HProcess(binary, port, config_content=config)
    process.start()
    return process


@pytest.fixture(scope="module")
def server(r2h_binary, upstream):
    port = find_free_port()
    config = build_config(port, ["hdhomerun = yes", "workers = 2", "maxclients = 7"], services(upstream))
    process = start(r2h_binary, config, port)
    yield process
    process.stop()


@pytest.fixture(scope="module")
def token_server(r2h_binary, upstream):
    port = find_free_port()
    config = build_config(
        port, ["hdhomerun = yes", f"r2h-token = {TOKEN}", f"lan-interface = {LOOPBACK_IF}"], services(upstream)
    )
    process = start(r2h_binary, config, port)
    yield process
    process.stop()


def reload_config(process: R2HProcess, config: str | None = None) -> None:
    assert process.process is not None and process._config_path is not None
    if config is not None:
        Path(process._config_path).write_text(config)
    process.process.send_signal(signal.SIGHUP)


def get_json(port: int, path: str):
    status, headers, body = http_get("127.0.0.1", port, path)
    assert status == 200, (path, status, body)
    assert headers["Content-Type"] == "application/json"
    return json.loads(body)


def lineup(port: int) -> dict[str, str]:
    return {entry["GuideNumber"]: entry["GuideName"] for entry in get_json(port, "/lineup.json")}


def wait_for_lineup(port: int, expected: dict[str, str]) -> None:
    """Wait until every worker answers with the expected lineup."""
    deadline = time.monotonic() + 10
    streak = 0
    while streak < 12:
        try:
            status, _, body = http_get("127.0.0.1", port, "/lineup.json")
        except OSError:  # A worker is being replaced
            status, body = 0, b""
        found = {e["GuideNumber"]: e["GuideName"] for e in json.loads(body)} if status == 200 else status
        streak = streak + 1 if found == expected else 0
        assert time.monotonic() < deadline, found
        time.sleep(0.02)


def url_path(url: str) -> str:
    return "/" + url.split("/", 3)[3]


def checksum_is_valid(device_id: str) -> bool:
    table = [0xA, 0x5, 0xF, 0x6, 0x7, 0xC, 0x1, 0xB, 0x9, 0x2, 0x8, 0xD, 0x4, 0x3, 0xE, 0x0]
    digits = [int(digit, 16) for digit in device_id]
    checksum = 0
    for i, digit in enumerate(digits):
        checksum ^= table[digit] if i % 2 == 0 else digit
    return len(digits) == 8 and checksum == 0


class TestDevice:
    def test_discover(self, server):
        info = get_json(server.port, "/discover.json")
        base = f"http://127.0.0.1:{server.port}"
        assert info["BaseURL"] == base
        assert info["LineupURL"] == f"{base}/lineup.json"
        assert info["TunerCount"] == 7
        assert info["FriendlyName"] == "rtp2httpd"
        assert checksum_is_valid(info["DeviceID"])

    def test_identity_is_stable(self, r2h_binary, upstream):
        """Restarts and workers agree on the ID; lan-device-id replaces the machine as its source."""
        port = find_free_port()
        ids = []
        for extra in (["workers = 3"], [], ["lan-device-id = a"], ["lan-device-id = b"]):
            process = start(r2h_binary, build_config(port, ["hdhomerun = yes", *extra], services(upstream)), port)
            try:
                seen = {get_json(port, "/discover.json")["DeviceID"] for _ in range(12)}
            finally:
                process.stop()
            assert len(seen) == 1
            ids.append(seen.pop())
        assert ids[0] == ids[1]
        assert len(set(ids)) == 3
        assert all(checksum_is_valid(device_id) for device_id in ids)

    def test_device_xml(self, server):
        status, _, body = http_get("127.0.0.1", server.port, "/device.xml")
        assert status == 200
        ns = {"d": "urn:schemas-upnp-org:device-1-0"}
        root = ElementTree.fromstring(body)
        assert root.findtext("d:URLBase", namespaces=ns) == f"http://127.0.0.1:{server.port}"
        udn = root.findtext("d:device/d:UDN", namespaces=ns)
        assert udn and re.fullmatch(r"uuid:[0-9a-f-]{36}", udn)

    def test_scan(self, server):
        assert get_json(server.port, "/lineup_status.json")["ScanInProgress"] == 0
        assert http_request("127.0.0.1", server.port, "POST", "/lineup.post?scan=start")[0] == 200
        assert http_request("127.0.0.1", server.port, "POST", "/lineup.post?scan=abort")[0] == 200
        assert http_request("127.0.0.1", server.port, "POST", "/lineup.post?scan=x")[0] == 400
        assert http_get("127.0.0.1", server.port, "/lineup.post?scan=start")[0] == 405
        assert http_request("127.0.0.1", server.port, "POST", "/lineup.json")[0] == 405

    def test_base_url_is_absolute_with_relative_playlist(self, r2h_binary, upstream):
        port = find_free_port()
        lines = ["hdhomerun = yes", "use-relative-path-in-m3u = yes", "app-path-prefix = /tv"]
        process = start(r2h_binary, build_config(port, lines, services(upstream)), port)
        try:
            assert get_json(port, "/tv/discover.json")["BaseURL"] == f"http://127.0.0.1:{port}/tv"
            url = get_json(port, "/tv/lineup.json")[0]["URL"]
            assert url.startswith(f"http://127.0.0.1:{port}/tv/live/")
            assert http_get("127.0.0.1", port, url_path(url))[2] == TS_BODY
            assert http_get("127.0.0.1", port, "/discover.json")[0] == 404
        finally:
            process.stop()


class TestLineup:
    def test_numbers_and_merging(self, server):
        """Explicit numbers win, the first of two equal ones keeps it, the rest fill the gaps in order."""
        entries = get_json(server.port, "/lineup.json")
        assert [(entry["GuideNumber"], entry["GuideName"]) for entry in entries] == [
            ("1", "One"),
            ("5", "Two"),
            ("2", 'Conflict "quoted" & <x>'),
            ("7.1", "Sub"),
            ("3", "One"),
            ("4", "HLS"),
        ]

    def test_several_groups(self, r2h_binary):
        port = find_free_port()
        playlist = '#EXTM3U\n#EXTINF:-1 group-title="A;B",Both\nrtp://239.1.1.1:5000\n'
        playlist += '#EXTINF:-1 group-title="A; B",Both\nrtp://239.1.1.2:5000\n'
        process = start(r2h_binary, build_config(port, ["hdhomerun = yes"], playlist), port)
        try:
            assert lineup(port) == {"1": "Both"}
        finally:
            process.stop()

    def test_workers_agree(self, server):
        assert len({json.dumps(get_json(server.port, "/lineup.json")) for _ in range(16)}) == 1

    def test_ids_do_not_depend_on_order_or_upstream(self, r2h_binary, server):
        before = {(e["GuideName"], url_path(e["URL"])) for e in get_json(server.port, "/lineup.json")}
        port = find_free_port()
        playlist = """#EXTM3U
#EXTINF:-1 group-title="Sport",Sub
rtp://239.1.1.1:5000
#EXTINF:-1 group-title="News",One
rtp://239.1.1.2:5000
"""
        process = start(r2h_binary, build_config(port, ["hdhomerun = yes"], playlist), port)
        try:
            after = {(e["GuideName"], url_path(e["URL"])) for e in get_json(port, "/lineup.json")}
        finally:
            process.stop()
        assert len(after) == 2
        assert after < before

    def test_file_reload(self, r2h_binary, upstream, tmp_path: Path):
        playlist = tmp_path / "list.m3u"
        base = f"http://127.0.0.1:{upstream.port}"
        playlist.write_text(f'#EXTM3U\n#EXTINF:-1 group-title="A" tvg-chno="9",Ext\n{base}/two\n')
        port = find_free_port()
        lines = ["hdhomerun = yes", "workers = 2", f"external-m3u = file://{playlist}"]
        inline = f'#EXTM3U\n#EXTINF:-1 group-title="A",Inline\n{base}/one-hd\n'
        process = start(r2h_binary, build_config(port, lines, inline), port)

        try:
            wait_for_lineup(port, {"1": "Inline", "9": "Ext"})
            # The number that the external entry gave the inline channel goes away with it
            playlist.write_text(
                f'#EXTM3U\n#EXTINF:-1 group-title="A" tvg-chno="4",Inline\n{base}/two\n'
                f'#EXTINF:-1 group-title="B",New\n{base}/two\n'
            )
            reload_config(process)
            wait_for_lineup(port, {"4": "Inline", "1": "New"})
            playlist.write_text(f'#EXTM3U\n#EXTINF:-1 group-title="B",New\n{base}/two\n')
            reload_config(process)
            wait_for_lineup(port, {"1": "Inline", "2": "New"})
        finally:
            process.stop()

    def test_switch_after_config(self, r2h_binary, upstream):
        port = find_free_port()
        config = build_config(port, ["hdhomerun = no"], services(upstream))
        process = R2HProcess(r2h_binary, port, config_content=config, extra_args=["--hdhomerun"])
        process.start()
        try:
            expected = lineup(port)
            assert expected["5"] == "Two"
            reload_config(process)
            wait_for_lineup(port, expected)
        finally:
            process.stop()

    def test_switched_on_by_reload(self, r2h_binary, upstream, tmp_path: Path):
        """Index both playlists when a feature first needs them."""
        playlist = tmp_path / "list.m3u"
        base = f"http://127.0.0.1:{upstream.port}"
        playlist.write_text(f"#EXTM3U\n#EXTINF:-1,Ext\n{base}/two\n")
        port = find_free_port()
        lines = ["workers = 2", f"external-m3u = file://{playlist}"]
        inline = f"#EXTM3U\n#EXTINF:-1,Inline\n{base}/one-hd\n"
        process = start(r2h_binary, build_config(port, lines, inline), port)
        try:
            assert http_get("127.0.0.1", port, "/lineup.json")[0] == 404
            reload_config(process, build_config(port, ["hdhomerun = yes", *lines], inline))
            wait_for_lineup(port, {"1": "Inline", "2": "Ext"})
        finally:
            process.stop()

    def test_failed_reload_keeps_channels(self, r2h_binary, upstream, tmp_path: Path):
        """Workers started after a reload was rolled back still have the old channels."""
        port = find_free_port()
        base = f"http://127.0.0.1:{upstream.port}"

        def config(name: str, *lines: str) -> str:
            return build_config(port, ["hdhomerun = yes", *lines], f"#EXTM3U\n#EXTINF:-1,{name}\n{base}/two\n")

        process = start(r2h_binary, config("Old"), port)
        try:
            reload_config(process, config("New", f"pid-file = {tmp_path}/missing/pid"))
            deadline = time.monotonic() + 5
            while "Configuration reload failed" not in process.read_log():
                assert time.monotonic() < deadline
                time.sleep(0.02)
            worker = re.findall(r"Spawned worker \d+ with pid (\d+)", process.read_log())[-1]
            os.kill(int(worker), signal.SIGKILL)
            wait_for_lineup(port, {"1": "Old"})
        finally:
            process.stop()

    def test_not_empty_while_loading(self, r2h_binary):
        """An unfinished first load must not look like a lineup without channels."""
        silent = MockHTTPUpstreamSilent()
        silent.start()
        port = find_free_port()
        lines = ["hdhomerun = yes", f"external-m3u = http://127.0.0.1:{silent.port}/list.m3u"]
        process = start(r2h_binary, build_config(port, lines), port)
        try:
            assert get_json(port, "/lineup_status.json")["ScanInProgress"] == 1
            assert http_get("127.0.0.1", port, "/lineup.json")[0] == 503
        finally:
            process.stop()
            silent.stop()


class TestStreaming:
    def test_get(self, server):
        entries = {e["GuideNumber"]: url_path(e["URL"]) for e in get_json(server.port, "/lineup.json")}
        assert http_get("127.0.0.1", server.port, entries["1"])[2] == TS_BODY
        assert http_get("127.0.0.1", server.port, "/auto/v1")[2] == TS_BODY
        assert http_get("127.0.0.1", server.port, entries["5"])[2] == OTHER_BODY
        status, headers, body = http_get("127.0.0.1", server.port, "/auto/v7.1?transcode=none")
        assert (status, headers["Content-Type"], body) == (200, "video/mpeg", OTHER_BODY)

    def test_head_does_not_reach_upstream(self, server, upstream):
        path = url_path(get_json(server.port, "/lineup.json")[0]["URL"])
        upstream.requests_log.clear()
        status, headers, _ = http_request("127.0.0.1", server.port, "HEAD", path)
        assert (status, headers["Content-Type"]) == (200, "video/mpeg")
        assert upstream.requests_log == []

    def test_hls(self, server, token_server):
        """Segments are reachable by every worker, and with a token without learning it."""
        for port, base in ((server.port, ""), (token_server.port, None)):
            if base is None:
                info = get_json(port, f"/discover.json?r2h-token={TOKEN}")
                base = url_path(info["BaseURL"])
            entries = {e["GuideNumber"]: url_path(e["URL"]) for e in get_json(port, f"{base}/lineup.json")}
            assert entries["4"].endswith(".m3u8")
            for path in (entries["4"], f"{base}/auto/v4"):
                status, headers, body = http_get("127.0.0.1", port, path)
                assert (status, headers["Content-Type"]) == (200, HLS_TYPE)
                assert TOKEN.encode() not in body
                segment = body.decode().splitlines()[-1]
                for _ in range(6):
                    assert http_get("127.0.0.1", port, segment)[2] == OTHER_BODY
                assert http_get("127.0.0.1", port, segment.replace("segment", "other"))[0] in (401, 404)
            # A channel with both keeps its MPEG-TS source
            assert http_get("127.0.0.1", port, f"{base}/auto/v7.1")[2] == OTHER_BODY

    def test_query_is_not_passed_on(self, server, upstream):
        path = url_path(get_json(server.port, "/lineup.json")[0]["URL"])
        upstream.requests_log.clear()
        assert http_get("127.0.0.1", server.port, f"{path}?playseek=1-2&x=y")[0] == 200
        assert [request["path"] for request in upstream.requests_log] == ["/one-hd"]

    @pytest.mark.parametrize("path", ["/live/0123456789abcdef.ts", "/live/x.ts", "/auto/v99", "/auto/v", "/auto/vx"])
    def test_unknown(self, server, path):
        assert http_get("127.0.0.1", server.port, path)[0] == 404


class TestDisabled:
    def test_no_endpoints(self, r2h_binary, upstream, server):
        port = find_free_port()
        live = url_path(get_json(server.port, "/lineup.json")[0]["URL"])
        config = build_config(port, [], services(upstream))
        process = start(r2h_binary, config, port)
        try:
            # The playlist still works, but the disabled tuner should not
            # index these channels or assign a new number to the duplicate.
            assert b"Conflict" in http_get("127.0.0.1", port, "/playlist.m3u")[2]
            assert "assigning another number" not in process.read_log()
            for path in [*NOT_FOUND_PATHS, live]:
                assert http_get("127.0.0.1", port, path)[0] == 404, path
        finally:
            process.stop()

    def test_service_names_stay_usable(self, r2h_binary, upstream):
        port = find_free_port()
        playlist = f"#EXTM3U\n#EXTINF:-1,discover.json\nhttp://127.0.0.1:{upstream.port}/one-hd\n"
        process = start(r2h_binary, build_config(port, services_content=playlist), port)
        try:
            assert http_get("127.0.0.1", port, "/discover.json")[2] == TS_BODY
        finally:
            process.stop()


class TestAuthentication:
    def key_base(self, port: int) -> str:
        info = get_json(port, f"/discover.json?r2h-token={TOKEN}")
        match = re.fullmatch(rf"http://127\.0\.0\.1:{port}(/hdhomerun/[0-9a-f]{{32}})", info["BaseURL"])
        assert match, info
        return match.group(1)

    def test_root_endpoints_need_the_token(self, token_server):
        for path in NOT_FOUND_PATHS:
            assert http_get("127.0.0.1", token_server.port, path)[0] == 401, path

    def test_key_opens_channels_and_guide_only(self, token_server):
        port = token_server.port
        base = self.key_base(port)
        status, headers, body = http_get("127.0.0.1", port, f"{base}/discover.json")
        assert status == 200
        assert "no-store" in headers["Cache-Control"]
        assert TOKEN.encode() not in body
        assert "Set-Cookie" not in headers

        entries = get_json(port, f"{base}/lineup.json")
        assert TOKEN not in json.dumps(entries)
        path = url_path(entries[0]["URL"])
        assert path.startswith(f"{base}/live/")
        assert http_get("127.0.0.1", port, path)[2] == TS_BODY
        assert http_get("127.0.0.1", port, f"{base}/auto/v5")[2] == OTHER_BODY
        assert get_json(port, f"{base}/lineup_status.json")["ScanInProgress"] == 0
        deadline = time.monotonic() + 5
        while http_get("127.0.0.1", port, f"{base}/epg.xml")[2] != b"<tv></tv>":
            assert time.monotonic() < deadline
            time.sleep(0.05)

        for name in ("status", "player", "playlist.m3u", "News/Two", "status/api/clear-logs"):
            assert http_get("127.0.0.1", port, f"{base}/{name}")[0] == 404, name
        # Without the key the same stream needs the token
        assert http_get("127.0.0.1", port, path.removeprefix(base))[0] == 401

    def test_wrong_key(self, token_server):
        port = token_server.port
        for path in (f"/hdhomerun/{'0' * 32}/discover.json", "/hdhomerun/x/discover.json", "/hdhomerun/discover.json"):
            assert http_get("127.0.0.1", port, path)[0] == 401, path

    def test_key_is_masked_in_log(self, token_server):
        base = self.key_base(token_server.port)
        http_get("127.0.0.1", token_server.port, f"{base}/lineup.json")
        log = token_server.read_log()
        assert "/hdhomerun/***/lineup.json" in log
        assert base not in log
        assert TOKEN not in log

    def test_key_survives_restart_and_follows_token(self, r2h_binary, upstream):
        bases = []
        for token in (TOKEN, TOKEN, "other"):
            port = find_free_port()
            lines = ["hdhomerun = yes", f"r2h-token = {token}"]
            process = start(r2h_binary, build_config(port, lines, services(upstream)), port)
            try:
                base = get_json(port, f"/discover.json?r2h-token={token}")["BaseURL"]
                bases.append(base.rsplit("/", 1)[1])
            finally:
                process.stop()
        assert bases[0] == bases[1] != bases[2]


@pytest.fixture(scope="class", params=[True, False], ids=["lan", "not-lan"])
def hostname_server(request, r2h_binary, upstream):
    port = find_free_port()
    lines = ["hdhomerun = yes", "hostname = tv.example.com"]
    if request.param:
        lines.append(f"lan-interface = {LOOPBACK_IF}")
    process = start(r2h_binary, build_config(port, lines, services(upstream)), port)
    yield process, request.param
    process.stop()


class TestHostname:
    def test_lan_devices_may_use_the_address(self, hostname_server):
        process, is_lan = hostname_server
        port = process.port
        assert http_get("127.0.0.1", port, "/discover.json")[0] == (200 if is_lan else 400)
        # Other routes and names keep the strict check
        assert http_get("127.0.0.1", port, "/playlist.m3u")[0] == 400
        assert http_get("127.0.0.1", port, "/status")[0] == 400
        for host in ("evil.example.com", "127.0.0.1.evil.example.com", "127.0.0.2"):
            assert http_get("127.0.0.1", port, "/discover.json", headers={"Host": host})[0] == 400, host
        assert http_get("127.0.0.1", port, "/discover.json", headers={"Host": "tv.example.com"})[0] == 200

"""Live channels for LAN devices (/live/...) whose HTTP upstream redirects or sends another format."""

from __future__ import annotations

import json
import os
import socket
import subprocess
import sys
import time
from dataclasses import dataclass
from http.client import HTTPMessage
from urllib.parse import quote, urlsplit

import pytest
from helpers import (
    LOOPBACK_IF,
    MockDMR,
    MockHTTPUpstream,
    MockHTTPUpstreamSilent,
    R2HProcess,
    UPnPDevice,
    build_config,
    find_free_port,
    find_free_udp_port,
    http_exchange,
)

pytestmark = pytest.mark.http_proxy

TOKEN = "s3cret-token"
TS_BODY = (b"\x47\x1f\xff\x10" + b"\xff" * 184) * 20
PLAYLIST = b"#EXTM3U\n#EXTINF:5,\nhttp://192.0.2.1/segment.ts\n"
HLS_TYPE = "application/vnd.apple.mpegurl"


def redirect(location: str, status: int = 302) -> dict:
    return {"status": status, "body": b"moved", "headers": {"Location": location}}


@pytest.fixture(scope="module")
def upstream():
    second = MockHTTPUpstream(routes={"/final": {"body": TS_BODY, "headers": {"Content-Type": "video/mp2t"}}})
    silent = MockHTTPUpstreamSilent()
    second.start()
    silent.start()
    # Keep the port bound without listening so another test cannot serve the redirect.
    refused = socket.socket()
    refused.bind(("127.0.0.1", 0))
    other = f"127.0.0.1:{second.port}"
    first = MockHTTPUpstream(
        routes={
            "/absolute": redirect(f"http://{other}/final?key=1#part"),
            "/dir/relative": redirect("next?u=http://192.0.2.1/", 307),
            "/dir/next": redirect("/root", 301),
            "/root": redirect(f"//{other}/final", 308),
            "/loop": redirect("/loop"),
            "/rtsp": redirect("rtsp://192.0.2.1/live?auth=upstream-key"),
            "/https": redirect("https://192.0.2.1/live"),
            "/playlist": {"body": PLAYLIST, "headers": {"Content-Type": HLS_TYPE}},
            "/to-playlist": redirect("/playlist"),
            "/to-extension": redirect("/list.m3u8?a=1"),
            "/list.m3u8": {"body": PLAYLIST, "headers": {"Content-Type": "text/plain"}},
            "/flv": {"body": b"FLV\x01", "headers": {"Content-Type": "video/x-flv"}},
            "/file.mp4": {"body": b"mp4", "headers": {"Content-Type": "video/mp4"}},
            "/refused": redirect(f"http://127.0.0.1:{refused.getsockname()[1]}/"),
            "/silent": redirect(f"http://127.0.0.1:{silent.port}/"),
        }
    )
    first.start()
    yield first
    first.stop()
    second.stop()
    silent.stop()
    refused.close()


@dataclass
class Channels:
    r2h: R2HProcess
    urls: dict[str, str]
    log_offset: int
    """Where the log continues after the URLs were learned, which takes the token."""

    def log(self) -> str:
        return self.r2h.read_log()[self.log_offset :]


def cast_urls(port: int, tv: MockDMR, names: list[str]) -> dict[str, str]:
    """Cast every channel and collect the URLs the renderer is given."""
    api = f"http://127.0.0.1:{port}/player/api/cast"
    headers = {
        "Cookie": f"r2h-token={TOKEN}",
        "X-R2H-Cast": "1",
        "Content-Type": "application/x-www-form-urlencoded",
    }
    deadline = time.monotonic() + 10
    while not (devices := json.loads(http_exchange("GET", api, headers=headers)[2])["devices"]):
        assert time.monotonic() < deadline
        time.sleep(0.05)
    urls = {}
    for name in names:
        tv.uri = ""
        body = f"device={devices[0]['id']}&source={quote(name, safe='')}".encode()
        assert http_exchange("POST", f"{api}/play", body, headers)[0] == 200
        tv.wait_for(lambda tv: tv.uri)
        urls[name] = tv.uri
    return urls


@pytest.fixture(scope="module", params=["open", "hostname", "tuner-key", "cast-ticket"])
def channels(request, r2h_binary, upstream):
    """URLs of the channels by upstream path, as a device learns them."""
    port = find_free_port()
    ssdp_port = find_free_udp_port()
    base = f"http://127.0.0.1:{port}"
    lines = {
        "open": ["dlna-dms = yes"],
        "hostname": ["dlna-dms = yes", "hostname = tv.example"],
        "tuner-key": ["hdhomerun = yes", f"r2h-token = {TOKEN}"],
        "cast-ticket": ["dlna-dmc = yes", f"r2h-token = {TOKEN}"],
    }[request.param]
    names = list(upstream.routes)
    services = "#EXTM3U\n" + "".join(f"#EXTINF:-1,{path}\nhttp://127.0.0.1:{upstream.port}{path}\n" for path in names)
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=build_config(
            port, [*lines, "verbosity = 4", "workers = 1", f"lan-interface = {LOOPBACK_IF}"], services
        ),
        env={"RTP2HTTPD_SSDP_PORT": str(ssdp_port)},
    )
    tv = MockDMR(ssdp_port)
    try:
        if request.param == "cast-ticket":
            tv.start()
        r2h.start()
        if request.param == "tuner-key":
            info = json.loads(http_exchange("GET", f"{base}/discover.json?r2h-token={TOKEN}")[2])
            lineup = json.loads(http_exchange("GET", info["LineupURL"])[2])
            urls = {channel["GuideName"]: channel["URL"] for channel in lineup}
        elif request.param == "cast-ticket":
            urls = cast_urls(port, tv, names)
            tv.stop()
            time.sleep(0.5)
        else:
            objects = UPnPDevice(f"{base}/dlna/device.xml").browse().objects
            urls = {item.findtext("{*}title", ""): item.findtext("{*}res", "") for item in objects}
        assert set(urls) == set(names)
        yield Channels(r2h, urls, len(r2h.read_log()))
    finally:
        tv.stop()
        r2h.stop()


def fetch(channels: Channels, path: str) -> tuple[int, HTTPMessage, bytes]:
    """GET a channel, making sure that the token shows up nowhere."""
    status, headers, body = http_exchange("GET", channels.urls[path])
    assert TOKEN not in str(headers.items())
    assert TOKEN.encode() not in body
    assert TOKEN not in channels.log()
    return status, headers, body


@pytest.mark.parametrize("path", ["/absolute", "/dir/relative"])
def test_redirects_are_followed(channels, path):
    status, headers, body = fetch(channels, path)
    assert (status, body) == (200, TS_BODY)
    assert headers["Content-Type"] == "video/mpeg"
    assert headers["Location"] is None


@pytest.mark.parametrize("path", ["/playlist", "/to-playlist", "/to-extension", "/list.m3u8"])
def test_playlists_are_rewritten(channels, path):
    """Whether the URL, the response or only the redirect target tells the format."""
    status, headers, body = fetch(channels, path)
    assert (status, headers["Content-Type"]) == (200, HLS_TYPE)
    assert body.splitlines()[-1].startswith(b"/hls/")


@pytest.mark.parametrize(
    ("path", "mime", "data"), [("/flv", "video/x-flv", b"FLV\x01"), ("/file.mp4", "video/mp4", b"mp4")]
)
def test_other_formats_are_passed_on(channels, path, mime, data):
    status, headers, body = fetch(channels, path)
    assert (status, headers["Content-Type"], body) == (200, mime, data)
    assert headers["contentFeatures.dlna.org"] is None


def test_url_carries_the_extension(channels):
    suffixes = {
        path: urlsplit(channels.urls[path]).path.rsplit(".", 1)[1] for path in ("/list.m3u8", "/file.mp4", "/flv")
    }
    assert suffixes == {"/list.m3u8": "m3u8", "/file.mp4": "mp4", "/flv": "ts"}


@pytest.mark.parametrize("path", ["/loop", "/rtsp", "/refused"])
def test_unusable_upstream(channels, path):
    assert fetch(channels, path)[0] == 503
    errors = [line for line in channels.log().splitlines() if "Cannot follow" in line]
    assert "upstream-key" not in str(errors)


def test_https_is_left_to_the_device(channels):
    status, headers, _ = fetch(channels, "/https")
    assert (status, headers["Location"]) == (302, "https://192.0.2.1/live")


def test_redirects_are_limited(channels, upstream):
    upstream.requests_log.clear()
    fetch(channels, "/loop")
    assert len(upstream.requests_log) == 6


def tcp_sockets(pid: int) -> list[str]:
    """TCP sockets of a process; the UDP ones of SSDP come and go on their own."""
    if sys.platform == "linux":
        with open(f"/proc/{pid}/net/tcp") as table:
            inodes = {f"socket:[{line.split()[9]}]" for line in table.readlines()[1:]}
        links = []
        for fd in os.listdir(f"/proc/{pid}/fd"):
            try:
                links.append(os.readlink(f"/proc/{pid}/fd/{fd}"))
            except FileNotFoundError:
                pass
        return [link for link in links if link in inodes]
    if sys.platform.startswith("freebsd"):
        # sockstat is part of the base system. The third column is the PID.
        rows = subprocess.check_output(["sockstat", "-4", "-P", "tcp"], text=True).splitlines()
        return [row for row in rows if len(fields := row.split()) >= 3 and fields[2] == str(pid)]
    command = ["lsof", "-nP", "-a", "-p", str(pid), "-iTCP"]
    return subprocess.run(command, capture_output=True, text=True, check=False).stdout.splitlines()[1:]


def test_failed_targets_release_everything(channels):
    """A target that refuses, never answers, or whose client leaves meanwhile."""
    pid = int(channels.r2h.read_log().split("Spawned worker 0 with pid ")[1].split()[0])
    before = tcp_sockets(pid)
    assert before

    for _ in range(3):
        assert fetch(channels, "/refused")[0] == 503
    target = urlsplit(channels.urls["/silent"])
    for _ in range(3):
        with socket.create_connection((target.hostname, target.port)) as client:
            client.sendall(f"GET {target.path} HTTP/1.1\r\nHost: {target.netloc}\r\n\r\n".encode())
            time.sleep(0.3)
    started = time.monotonic()
    assert fetch(channels, "/silent")[0] == 503
    assert 2 < time.monotonic() - started < 6

    deadline = time.monotonic() + 3
    while len(sockets := tcp_sockets(pid)) > len(before):
        assert time.monotonic() < deadline, (before, sockets)
        time.sleep(0.1)

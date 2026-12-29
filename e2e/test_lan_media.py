"""Live channels for LAN devices (/live/...) whose HTTP upstream redirects or sends a playlist."""

from __future__ import annotations

import json

import pytest
from helpers import (
    LOOPBACK_IF,
    MockHTTPUpstream,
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
    second.start()
    other = f"127.0.0.1:{second.port}"
    first = MockHTTPUpstream(
        routes={
            "/absolute": redirect(f"http://{other}/final?key=1#part"),
            "/dir/relative": redirect("next?u=http://192.0.2.1/", 307),
            "/dir/next": redirect("/root", 301),
            "/root": redirect(f"//{other}/final", 308),
            "/loop": redirect("/loop"),
            "/rtsp": redirect("rtsp://192.0.2.1/live"),
            "/https": redirect("https://192.0.2.1/live"),
            "/playlist": {"body": PLAYLIST, "headers": {"Content-Type": HLS_TYPE}},
            "/to-playlist": redirect("/playlist"),
        }
    )
    first.start()
    yield first
    first.stop()
    second.stop()


@pytest.fixture(scope="module", params=["open", "hostname", "token"])
def channels(request, r2h_binary, upstream):
    """URLs of the channels by upstream path, as a device learns them."""
    port = find_free_port()
    base = f"http://127.0.0.1:{port}"
    lines = {
        "open": ["dlna-dms = yes"],
        "hostname": ["dlna-dms = yes", "hostname = tv.example"],
        "token": ["hdhomerun = yes", f"r2h-token = {TOKEN}"],
    }[request.param]
    services = "#EXTM3U\n" + "".join(
        f"#EXTINF:-1,{path}\nhttp://127.0.0.1:{upstream.port}{path}\n" for path in upstream.routes
    )
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=build_config(port, [*lines, f"lan-interface = {LOOPBACK_IF}"], services),
        env={"RTP2HTTPD_SSDP_PORT": str(find_free_udp_port())},
    )
    try:
        r2h.start()
        if request.param == "token":
            info = json.loads(http_exchange("GET", f"{base}/discover.json?r2h-token={TOKEN}")[2])
            lineup = json.loads(http_exchange("GET", info["LineupURL"])[2])
            yield {channel["GuideName"]: channel["URL"] for channel in lineup}
        else:
            objects = UPnPDevice(f"{base}/dlna/device.xml").browse().objects
            yield {item.findtext("{*}title"): item.findtext("{*}res") for item in objects}
    finally:
        r2h.stop()


@pytest.mark.parametrize("path", ["/absolute", "/dir/relative"])
def test_redirects_are_followed(channels, path):
    status, headers, body = http_exchange("GET", channels[path])
    assert (status, body) == (200, TS_BODY)
    assert headers["Content-Type"] == "video/mpeg"
    assert headers["Location"] is None


@pytest.mark.parametrize("path", ["/loop", "/rtsp", "/playlist", "/to-playlist"])
def test_unusable_upstream(channels, path):
    status, headers, body = http_exchange("GET", channels[path])
    assert status == 503
    assert TOKEN not in str(headers)
    assert TOKEN.encode() not in body


def test_https_is_left_to_the_device(channels):
    status, headers, _ = http_exchange("GET", channels["/https"])
    assert (status, headers["Location"]) == (302, "https://192.0.2.1/live")


def test_redirects_are_limited(channels, upstream):
    upstream.requests_log.clear()
    http_exchange("GET", channels["/loop"])
    assert len(upstream.requests_log) == 6

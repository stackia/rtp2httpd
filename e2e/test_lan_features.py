"""HDHomeRun, DLNA media server and casting together: switches, r2h-token and reloads.

Everything runs on the loopback interface with private discovery ports.
"""

from __future__ import annotations

import json
import re
import signal
import time
from pathlib import Path
from urllib.parse import quote, urlsplit

import pytest
from helpers import (
    CONTENT_DIRECTORY,
    LOOPBACK_IF,
    MEDIA_SERVER,
    EventReceiver,
    MockDMR,
    MockHTTPUpstream,
    R2HProcess,
    SSDPMonitor,
    UPnPDevice,
    find_free_port,
    find_free_udp_port,
    http_exchange,
    http_get,
    http_request,
    soap_envelope,
    ssdp_search,
    subscribe,
)
from test_hdhomerun import discover

pytestmark = pytest.mark.multicast

TOKEN = "s3cret-token"
COOKIE = {"Cookie": f"r2h-token={TOKEN}"}
CAST = "/player/api/cast"
SWITCHES = ("hdhomerun", "hdhomerun-discovery", "dlna-dms", "dlna-dmc")
ALL_ON = [f"{name} = yes" for name in SWITCHES]
WORKERS = 3
TS_BODY = (b"\x47\x1f\xff\x10" + b"\xff" * 184) * 20
TUNER_LOCATION = "/device.xml"
SERVER_LOCATION = "/dlna/device.xml"


def wait_until(condition, timeout: float = 8.0) -> None:
    deadline = time.monotonic() + timeout
    while not condition():
        assert time.monotonic() < deadline
        time.sleep(0.05)


class Lan:
    """The daemon and the devices around it."""

    def __init__(self, binary: Path, directory: Path):
        self.port = find_free_port()
        self.udp_port = find_free_udp_port()
        self.ssdp_port = find_free_udp_port()
        self.config = directory / "r2h.conf"
        self.binary = binary
        self.process: R2HProcess | None = None
        self.upstream = MockHTTPUpstream(routes={"/one": {"body": TS_BODY, "headers": {"Content-Type": "video/mp2t"}}})
        self.upstream.start()
        self.monitor = SSDPMonitor(self.ssdp_port)
        self.tv = MockDMR(self.ssdp_port)
        self.tv.start()

    def write(self, *lines: str) -> None:
        self.config.write_text(
            "\n".join(
                [
                    "[global]",
                    "verbosity = 4",
                    f"workers = {WORKERS}",
                    f"lan-interface = {LOOPBACK_IF}",
                    *lines,
                    "[bind]",
                    f"* {self.port}",
                    "[services]",
                    "#EXTM3U",
                    '#EXTINF:-1 group-title="TV",One',
                    f"http://127.0.0.1:{self.upstream.port}/one",
                ]
            )
        )

    def start(self, *lines: str, args: list[str] | None = None) -> None:
        self.write(*lines)
        self.process = R2HProcess(
            self.binary,
            self.port,
            extra_args=["-c", str(self.config), *(args or [])],
            env={"RTP2HTTPD_HDHOMERUN_PORT": str(self.udp_port), "RTP2HTTPD_SSDP_PORT": str(self.ssdp_port)},
        )
        self.process.start()

    def reload(self, *lines: str) -> None:
        assert self.process is not None and self.process.process is not None
        self.write(*lines)
        self.process.process.send_signal(signal.SIGHUP)

    def log(self) -> str:
        assert self.process is not None
        return self.process.read_log()

    def close(self) -> None:
        if self.process:
            self.process.stop()
        self.tv.stop()
        self.monitor.close()
        self.upstream.stop()

    # -- what clients see ----------------------------------------------------

    def url(self, path: str) -> str:
        return f"http://127.0.0.1:{self.port}{path}"

    def statuses(self, path: str, headers: dict | None = None) -> set[int]:
        """Status codes over enough connections to reach every worker."""
        return {http_get("127.0.0.1", self.port, path, headers=headers)[0] for _ in range(4 * WORKERS)}

    def announced(self) -> set[str]:
        """Paths of the devices announced since the last monitor.clear()."""
        return {urlsplit(m.headers["location"]).path for m in self.monitor.notifications("ssdp:alive")}

    def answers(self, target: str = "ssdp:all") -> set[str]:
        """Paths of our devices that answer a search. The mock TV is somewhere else."""
        found = [urlsplit(m.headers["location"]) for m in ssdp_search(self.ssdp_port, target)]
        return {location.path for location in found if location.port == self.port}

    def cast_devices(self, headers: dict | None = None) -> list[dict]:
        status, _, body = http_get("127.0.0.1", self.port, CAST, headers=headers)
        assert status == 200, body
        return json.loads(body)["devices"]

    def cast(self, command: str, headers: dict | None = None, **params: str) -> int:
        body = "&".join(f"{key}={quote(value, safe='')}" for key, value in params.items()).encode()
        all_headers = {"X-R2H-Cast": "1", "Content-Type": "application/x-www-form-urlencoded", **(headers or {})}
        return http_request("127.0.0.1", self.port, "POST", f"{CAST}/{command}", headers=all_headers, body=body)[0]

    def assert_not_offered(self) -> None:
        """Neither the tuner nor the media server is on the network, and the latter has no endpoints."""
        assert self.answers() == set()
        assert discover(self.udp_port, timeout=0.5) is None
        assert self.statuses(SERVER_LOCATION, COOKIE) == {404}
        browse = soap_envelope(CONTENT_DIRECTORY, "Browse", {"ObjectID": "0", "BrowseFlag": "BrowseDirectChildren"})
        assert http_exchange("POST", self.url("/dlna/control/ContentDirectory"), browse, COOKIE)[0] == 404
        event_headers = {"CALLBACK": "<http://127.0.0.1:9/>", "NT": "upnp:event", **COOKIE}
        event_url = self.url("/dlna/event/ContentDirectory")
        assert http_exchange("SUBSCRIBE", event_url, headers=event_headers)[0] == 404


@pytest.fixture
def lan(r2h_binary, tmp_path):
    lan = Lan(r2h_binary, tmp_path)
    yield lan
    lan.close()


def test_off_by_default(lan):
    lan.start()
    for path in ("/discover.json", "/lineup.json", TUNER_LOCATION, SERVER_LOCATION, CAST):
        assert lan.statuses(path) == {404}, path
    lan.assert_not_offered()
    assert lan.monitor.notifications("ssdp:alive") == []
    assert lan.tv.searches == 0


@pytest.mark.parametrize("enabled", ["hdhomerun", "hdhomerun-discovery", "dlna-dms", "dlna-dmc"])
def test_one_at_a_time(lan, enabled):
    """hdhomerun-discovery does nothing without hdhomerun, so it is tested along with it."""
    lines = [f"{enabled} = yes"] + (["hdhomerun = yes"] if enabled == "hdhomerun-discovery" else [])
    lan.start(*lines)
    tuner = enabled.startswith("hdhomerun")
    discovery = enabled == "hdhomerun-discovery"
    assert lan.statuses("/lineup.json") == ({200} if tuner else {404})
    assert lan.statuses(SERVER_LOCATION) == ({200} if enabled == "dlna-dms" else {404})
    assert lan.statuses(CAST) == ({200} if enabled == "dlna-dmc" else {404})
    assert bool(discover(lan.udp_port, timeout=2 if discovery else 0.5)) == discovery
    expected = {TUNER_LOCATION} if discovery else {SERVER_LOCATION} if enabled == "dlna-dms" else set()
    if expected:
        wait_until(lambda: lan.announced() == expected)  # SSDP starts after the HTTP server
    assert lan.answers() == expected
    if enabled == "dlna-dmc":
        wait_until(lan.cast_devices)
    else:
        assert lan.tv.searches == 0


def test_all_together(lan):
    """Two devices with an identity of their own offer the same stream, and casting works next to them."""
    lan.start(*ALL_ON)
    wait_until(lambda: lan.announced() == {TUNER_LOCATION, SERVER_LOCATION})
    assert lan.answers() == {TUNER_LOCATION, SERVER_LOCATION}
    assert lan.answers(MEDIA_SERVER) == {SERVER_LOCATION}
    assert discover(lan.udp_port)

    server = UPnPDevice(lan.url(SERVER_LOCATION))
    tuner = UPnPDevice(lan.url(TUNER_LOCATION))
    assert server.text("UDN") != tuner.text("UDN")

    item = next(o for o in server.browse_all() if o.get("id"))
    while item.tag.endswith("container"):
        item = server.browse_all(item.get("id") or "")[0]
    resource = next(child.text for child in item if child.tag.endswith("}res"))
    channel = json.loads(http_get("127.0.0.1", lan.port, "/lineup.json")[2])[0]["URL"]
    assert resource == channel
    assert http_exchange("GET", channel)[2] == TS_BODY

    wait_until(lan.cast_devices)
    assert lan.cast("play", device=lan.cast_devices()[0]["id"], source="TV/One") == 200
    lan.tv.wait_for(lambda tv: tv.play_status == 200)
    assert lan.tv.uri.startswith(lan.url("/live/"))


@pytest.mark.parametrize("source", ["file", "arguments"])
def test_token_beats_switches(lan, source):
    if source == "file":
        lan.start(*ALL_ON, f"r2h-token = {TOKEN}")
    else:
        lan.start(args=[*(f"--{name}" for name in SWITCHES), "--r2h-token", TOKEN])

    # Casting needs the token, and hands the TV a ticket instead
    assert lan.statuses(CAST) == {401}
    wait_until(lambda: lan.cast_devices(COOKIE))
    lan.assert_not_offered()
    assert lan.monitor.notifications("ssdp:alive") == []
    device = lan.cast_devices(COOKIE)[0]["id"]
    assert lan.cast("play", device=device, source="TV/One") == 401
    assert lan.cast("play", COOKIE, device=device, source="TV/One") == 200
    lan.tv.wait_for(lambda tv: tv.play_status == 200)
    assert TOKEN not in str(lan.tv.actions)

    # The tuner can be added by hand, with its key
    assert lan.statuses("/lineup.json") == {401}
    info = json.loads(http_get("127.0.0.1", lan.port, "/discover.json", headers=COOKIE)[2])
    match = re.search(r"/hdhomerun/([^/]+)", info["BaseURL"])
    assert match and TOKEN not in str(info)
    assert http_exchange("GET", info["LineupURL"])[0] == 200

    log = lan.log()
    assert log.count("hdhomerun-discovery is disabled because r2h-token is set") == 1
    assert log.count("Not starting the DLNA media server") == 1
    assert TOKEN not in log
    assert match[1] not in log


def test_token_added_and_removed(lan):
    """A reload with r2h-token withdraws what it is incompatible with, and one without brings it back."""
    lan.start(*ALL_ON)
    wait_until(lambda: lan.announced() == {TUNER_LOCATION, SERVER_LOCATION})
    wait_until(lan.cast_devices)
    device = lan.cast_devices()[0]["id"]
    server = UPnPDevice(lan.url(SERVER_LOCATION))
    udns = {server.text("UDN"), UPnPDevice(lan.url(TUNER_LOCATION)).text("UDN")}
    tuner = discover(lan.udp_port)
    assert tuner
    receiver = EventReceiver()
    late_tv = MockDMR(lan.ssdp_port, name="Late TV", udn="uuid:late", answer_search=False)
    try:
        assert subscribe(server.services[CONTENT_DIRECTORY]["eventSubURL"], receiver.url())[0] == 200
        receiver.wait_for(1)

        lan.monitor.clear()
        lan.reload(*ALL_ON, f"r2h-token = {TOKEN}")
        wait_until(lambda: {m.headers["usn"].split("::")[0] for m in lan.monitor.notifications("ssdp:byebye")} == udns)
        wait_until(lambda: lan.statuses(CAST) == {401})
        lan.assert_not_offered()
        assert lan.monitor.notifications("ssdp:alive") == []

        # Casting shares SSDP with them and goes on: same device, new announcements, playback
        assert [d["id"] for d in lan.cast_devices(COOKIE)] == [device]
        late_tv.start()
        late_tv.notify()
        wait_until(lambda: {d["name"] for d in lan.cast_devices(COOKIE)} == {"Mock TV", "Late TV"})
        assert lan.cast("play", COOKIE, device=device, source="TV/One") == 200
        lan.tv.wait_for(lambda tv: tv.play_status == 200)
        assert len(receiver.events) == 1

        lan.monitor.clear()
        lan.reload(*ALL_ON)
        wait_until(lambda: lan.announced() == {TUNER_LOCATION, SERVER_LOCATION})
        assert {m.headers["usn"].split("::")[0] for m in lan.monitor.notifications("ssdp:alive")} == udns
        assert lan.answers() == {TUNER_LOCATION, SERVER_LOCATION}
        assert discover(lan.udp_port) == tuner
        wait_until(lambda: lan.statuses(SERVER_LOCATION) == {200})
        assert UPnPDevice(lan.url(SERVER_LOCATION)).browse().total > 0
        assert device in [d["id"] for d in lan.cast_devices()]
        assert TOKEN not in lan.log()
    finally:
        receiver.close()
        late_tv.stop()


def test_casting_off_keeps_the_others(lan):
    """And the other way round: SSDP stays up for the devices when casting no longer listens."""
    lan.start(*ALL_ON)
    wait_until(lan.cast_devices)
    wait_until(lambda: lan.announced() == {TUNER_LOCATION, SERVER_LOCATION})
    lan.monitor.clear()
    lan.reload(*ALL_ON[:-1])
    wait_until(lambda: lan.statuses(CAST) == {404})
    assert lan.answers() == {TUNER_LOCATION, SERVER_LOCATION}
    assert lan.monitor.notifications("ssdp:byebye") == []

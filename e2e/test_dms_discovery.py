"""DLNA media server on the network: SSDP announcements, searches and events."""

import os
import signal
import socket
import subprocess
import time
from pathlib import Path

import pytest
from helpers import (
    CONNECTION_MANAGER,
    CONTENT_DIRECTORY,
    LOOPBACK_IF,
    MEDIA_SERVER,
    SSDP_ADDRESS,
    EventReceiver,
    R2HProcess,
    SSDPMonitor,
    UPnPDevice,
    find_free_port,
    find_free_udp_port,
    http_exchange,
    ssdp_search,
    ssdp_socket,
    subscribe,
    wait_for_port,
)

pytestmark = pytest.mark.multicast

TARGETS = {"upnp:rootdevice", MEDIA_SERVER, CONTENT_DIRECTORY, CONNECTION_MANAGER}
# Announced types including uuid:<uuid>
TARGET_COUNT = len(TARGETS) + 1


def playlist(*names: str) -> str:
    return "#EXTM3U\n" + "".join(f"#EXTINF:-1,{name}\nrtp://239.255.7.1:5000\n" for name in names)


class Server:
    """A media server on loopback whose configuration can be changed."""

    def __init__(self, binary: Path, directory: Path):
        self.port = find_free_port()
        self.ssdp_port = find_free_udp_port()
        self.monitor = SSDPMonitor(self.ssdp_port)
        self.config = directory / "r2h.conf"
        self.write()
        self.process = R2HProcess(
            binary, None, extra_args=["-c", str(self.config)], env={"RTP2HTTPD_SSDP_PORT": str(self.ssdp_port)}
        )

    def write(self, *lines: str, services: str = "", enabled: bool = True, workers: int = 3) -> None:
        settings = [
            "[global]",
            "verbosity = 4",
            f"workers = {workers}",
            f"lan-interface = {LOOPBACK_IF}",
            f"dlna-dms = {'yes' if enabled else 'no'}",
            *lines,
            "[bind]",
            f"* {self.port}",
            "[services]",
            services or playlist("One"),
        ]
        self.config.write_text("\n".join(settings))

    def start(self) -> None:
        self.process.start()
        assert wait_for_port(self.port)

    def reload(self) -> None:
        assert self.process.process is not None
        self.process.process.send_signal(signal.SIGHUP)

    @property
    def location(self) -> str:
        return f"http://127.0.0.1:{self.port}/dlna/device.xml"

    def device(self) -> UPnPDevice:
        return UPnPDevice(self.location)

    def worker_pid(self, index: int) -> int:
        marker = f"Spawned worker {index} with pid "
        line = [line for line in self.process.read_log().splitlines() if marker in line][-1]
        return int(line.split(marker)[1])

    def close(self) -> None:
        self.process.stop()
        self.monitor.close()


@pytest.fixture()
def server(r2h_binary, tmp_path):
    server = Server(r2h_binary, tmp_path)
    yield server
    server.close()


@pytest.fixture()
def receiver():
    receiver = EventReceiver()
    yield receiver
    receiver.close()


def wait_until(condition, timeout: float = 8.0) -> None:
    deadline = time.monotonic() + timeout
    while not condition():
        assert time.monotonic() < deadline, "condition not met in time"
        time.sleep(0.05)


class TestAnnouncements:
    def test_lifecycle(self, server):
        """One host worth of announcements, however many workers there are."""
        server.start()
        server.monitor.wait_for("ssdp:alive", 2 * TARGET_COUNT)
        time.sleep(1)
        alive = server.monitor.notifications("ssdp:alive")
        assert len(alive) == 2 * TARGET_COUNT
        assert len({m.source for m in alive}) == 1

        udn = server.device().text("UDN")
        assert {m.headers["nt"] for m in alive} == TARGETS | {udn}
        for message in alive:
            nt = message.headers["nt"]
            assert message.headers["usn"] == (udn if nt == udn else f"{udn}::{nt}")
            assert message.headers["location"] == server.location
            assert message.headers["cache-control"] == "max-age=1800"
        assert server.monitor.notifications("ssdp:byebye") == []

        server.process.stop()
        byebye = server.monitor.wait_for("ssdp:byebye", TARGET_COUNT)
        time.sleep(0.3)
        assert {m.headers["nt"] for m in byebye} == TARGETS | {udn}
        assert len(server.monitor.notifications("ssdp:byebye")) == TARGET_COUNT

    @pytest.mark.parametrize("settings", [{"enabled": False}, {"lines": ["r2h-token = secret"]}])
    def test_silent_when_off(self, server, settings):
        server.write(*settings.get("lines", []), enabled=settings.get("enabled", True))
        server.start()
        assert ssdp_search(server.ssdp_port, "ssdp:all") == []
        assert server.monitor.notifications("ssdp:alive") == []

    def test_reload(self, server):
        server.write(enabled=False)
        server.start()
        server.write()
        server.reload()
        server.monitor.wait_for("ssdp:alive", 2 * TARGET_COUNT)
        assert server.device().browse().titles == ["One"]

        # Nothing about the announcement changes, so nothing is announced
        server.monitor.clear()
        server.write("lan-device-name = Renamed", services=playlist("One", "Two"))
        server.reload()
        wait_until(lambda: server.device().text("friendlyName") == "Renamed")
        time.sleep(0.5)
        assert server.monitor.notifications("ssdp:byebye") == []
        assert server.monitor.notifications("ssdp:alive") == []

        old_udn = server.device().text("UDN")
        server.write("lan-device-id = other")
        server.reload()
        byebye = server.monitor.wait_for("ssdp:byebye", TARGET_COUNT)
        alive = server.monitor.wait_for("ssdp:alive", TARGET_COUNT)
        assert all(m.headers["usn"].startswith(old_udn) for m in byebye)
        assert not any(m.headers["usn"].startswith(old_udn) for m in alive)

        server.monitor.clear()
        server.write(enabled=False)
        server.reload()
        server.monitor.wait_for("ssdp:byebye", TARGET_COUNT)
        wait_until(lambda: {http_exchange("GET", server.location)[0] for _ in range(6)} == {404})
        assert ssdp_search(server.ssdp_port, "ssdp:all") == []

    @pytest.mark.parametrize("command_line", [False, True])
    def test_token_overrides_the_switch(self, server, receiver, command_line):
        """Setting r2h-token at runtime turns everything off, removing it restores the switch."""
        if command_line:
            server.process.extra_args.append("--dlna-dms")

        def write(*lines: str, services: str = "") -> None:
            server.write(*lines, services=services, enabled=not command_line)

        write()
        server.start()
        server.monitor.wait_for("ssdp:alive", 2 * TARGET_COUNT)
        device = server.device()
        stream = device.browse().objects[0].findtext("{*}res")
        event_url = device.services[CONTENT_DIRECTORY]["eventSubURL"]
        _, sid, _ = subscribe(event_url, receiver.url())
        receiver.wait_for(1)
        urls = [server.location, device.services[CONTENT_DIRECTORY]["controlURL"], event_url, stream]
        assert stream is not None

        server.monitor.clear()
        write("r2h-token = secret", services=playlist("One", "Two"))
        server.reload()
        server.monitor.wait_for("ssdp:byebye", TARGET_COUNT)
        for url in urls:
            wait_until(lambda url=url: {http_exchange("GET", url)[0] for _ in range(6)} == {401})
        for url in urls[:-1]:
            assert {http_exchange("GET", f"{url}?r2h-token=secret")[0] for _ in range(6)} == {404}
        assert subscribe(event_url, receiver.url())[0] == 401
        assert ssdp_search(server.ssdp_port, "ssdp:all") == []
        time.sleep(3)  # Longer than a changed playlist takes to cause an event
        assert len(receiver.events) == 1
        assert server.monitor.notifications("ssdp:alive") == []

        write(services=playlist("One", "Two"))
        server.reload()
        server.monitor.wait_for("ssdp:alive", 2 * TARGET_COUNT)
        wait_until(lambda: {http_exchange("GET", server.location)[0] for _ in range(6)} == {200})
        assert server.device().browse().titles == ["One", "Two"]
        assert http_exchange("SUBSCRIBE", event_url, headers={"SID": sid})[0] == 412

    def test_owner_restart(self, server):
        """A replacement of the worker that owns SSDP takes over."""
        server.start()
        server.monitor.wait_for("ssdp:alive", 2 * TARGET_COUNT)
        server.monitor.clear()
        os.kill(server.worker_pid(0), signal.SIGKILL)
        server.monitor.wait_for("ssdp:alive", TARGET_COUNT)
        assert len(ssdp_search(server.ssdp_port, MEDIA_SERVER)) == 1

    def test_listener_change(self, server):
        """All workers are replaced and announce the new address."""
        server.start()
        server.monitor.wait_for("ssdp:alive", 2 * TARGET_COUNT)
        server.monitor.clear()
        server.port = find_free_port()
        server.write("lan-device-id = fixed")
        server.reload()
        server.monitor.wait_for("ssdp:byebye", TARGET_COUNT)
        alive = server.monitor.wait_for("ssdp:alive", TARGET_COUNT)
        assert {m.headers["location"] for m in alive} == {server.location}

    def test_unreachable_interface(self, server):
        """Nothing is announced where the HTTP server does not listen."""
        server.config.write_text(server.config.read_text().replace(f"* {server.port}", f"127.0.0.2 {server.port}"))
        if os.uname().sysname != "Linux":
            pytest.skip("127.0.0.2 is not configured")
        server.process.start()
        assert ssdp_search(server.ssdp_port, "ssdp:all") == []


@pytest.fixture(scope="module")
def running(r2h_binary, tmp_path_factory):
    server = Server(r2h_binary, tmp_path_factory.mktemp("dms"))
    try:
        server.start()
        server.monitor.wait_for("ssdp:alive", 2 * TARGET_COUNT)
        yield server
    finally:
        server.close()


class TestSearch:
    @pytest.mark.parametrize("target", sorted(TARGETS))
    def test_single_target(self, running, target):
        responses = ssdp_search(running.ssdp_port, target)
        assert [m.headers["st"] for m in responses] == [target]
        assert responses[0].start_line == "HTTP/1.1 200 OK"
        assert responses[0].headers["location"] == running.location
        assert responses[0].headers["ext"] == ""
        assert responses[0].headers["usn"].endswith(f"::{target}")

    def test_uuid(self, running):
        udn = running.device().text("UDN")
        assert [m.headers["usn"] for m in ssdp_search(running.ssdp_port, udn)] == [udn]

    def test_all(self, running):
        responses = ssdp_search(running.ssdp_port, "ssdp:all")
        assert {m.headers["st"] for m in responses} == TARGETS | {running.device().text("UDN")}
        assert len(responses) == TARGET_COUNT

    def test_repeated_search_is_answered_once(self, running):
        """Copies sent against packet loss are merged while the answer is pending."""
        assert len(ssdp_search(running.ssdp_port, MEDIA_SERVER, mx=3, wait=3.2, repeat=3)) == 1

    @pytest.mark.parametrize(
        "arguments",
        [
            {"target": "urn:schemas-upnp-org:device:MediaRenderer:1"},
            {"target": "uuid:00000000-0000-0000-0000-000000000000"},
            {"target": MEDIA_SERVER, "man": None},
            {"target": MEDIA_SERVER, "man": '"ssdp:other"'},
        ],
    )
    def test_ignored(self, running, arguments):
        assert ssdp_search(running.ssdp_port, **arguments) == []

    def test_garbage(self, running):
        with ssdp_socket() as sock:
            for payload in (b"", b"\0" * 100, b"M-SEARCH", b"HTTP/1.1 200 OK\r\n", b"A: b\r\n" * 300, b"x" * 8000):
                sock.sendto(payload, (SSDP_ADDRESS, running.ssdp_port))
        assert len(ssdp_search(running.ssdp_port, MEDIA_SERVER)) == 1

    def test_flood_is_bounded(self, running):
        """Many peers at once get at most as many answers as can be queued."""
        socks = [ssdp_socket() for _ in range(100)]
        request = f'M-SEARCH * HTTP/1.1\r\nMAN: "ssdp:discover"\r\nMX: 3\r\nST: {MEDIA_SERVER}\r\n\r\n'.encode()
        try:
            for sock in socks:
                sock.sendto(request, (SSDP_ADDRESS, running.ssdp_port))
            time.sleep(3)
            answered = 0
            for sock in socks:
                sock.setblocking(False)
                try:
                    sock.recv(4096)
                    answered += 1
                except BlockingIOError:
                    pass
        finally:
            for sock in socks:
                sock.close()
        assert 0 < answered <= 80
        assert len(ssdp_search(running.ssdp_port, MEDIA_SERVER)) == 1


class TestEvents:
    def test_receiver_rejects_dtd(self, receiver):
        # The shared SOAP/GENA mock must reject the declaration even when
        # a byte-level search for the ASCII DOCTYPE marker would miss it.
        doc = '<!DOCTYPE root [<!ENTITY label "test">]><root>&label;</root>'
        for encoding in ("utf-8", "utf-16"):
            assert http_exchange("NOTIFY", receiver.url(), doc.encode(encoding), {"SEQ": "0"})[0] == 400
        assert not receiver.events

    def event_url(self, server: Server, service: str = CONTENT_DIRECTORY) -> str:
        return server.device().services[service]["eventSubURL"]

    def test_initial_events(self, running, receiver):
        status, sid, timeout = subscribe(self.event_url(running), receiver.url("/a?b=c"))
        assert (status, timeout) == (200, 300)
        event = receiver.wait_for(1)[0]
        assert (event["sid"], event["seq"], event["path"]) == (sid, 0, "/a?b=c")
        assert (event["nt"], event["nts"]) == ("upnp:event", "upnp:propchange")
        assert event["properties"] == {"SystemUpdateID": str(running.device().browse().update_id)}

        subscribe(self.event_url(running, CONNECTION_MANAGER), receiver.url())
        properties = receiver.wait_for(2)[1]["properties"]
        assert set(properties) == {"SourceProtocolInfo", "SinkProtocolInfo", "CurrentConnectionIDs"}
        assert properties["CurrentConnectionIDs"] == "0"

    def test_renew_and_cancel(self, running, receiver):
        """Requests may reach any worker, so each step is repeated."""
        url = self.event_url(running)
        _, sid, _ = subscribe(url, receiver.url())
        for _ in range(8):
            status, headers, _ = http_exchange("SUBSCRIBE", url, headers={"SID": sid, "TIMEOUT": "Second-900"})
            assert (status, headers["SID"], headers["TIMEOUT"]) == (200, sid, "Second-900")
        assert http_exchange("UNSUBSCRIBE", url, headers={"SID": sid})[0] == 200
        for method in ("UNSUBSCRIBE", "SUBSCRIBE") * 4:
            assert http_exchange(method, url, headers={"SID": sid})[0] == 412

    @pytest.mark.parametrize(
        ("requested", "granted"),
        [("Second-infinite", 1800), ("infinite", 1800), ("Second-1", 60), ("Second-99999", 1800), ("nonsense", 1800)],
    )
    def test_timeout_is_limited(self, running, receiver, requested, granted):
        url = self.event_url(running)
        status, sid, timeout = subscribe(url, receiver.url(), requested)
        assert (status, timeout) == (200, granted)
        http_exchange("UNSUBSCRIBE", url, headers={"SID": sid})

    @pytest.mark.parametrize(
        ("headers", "expected"),
        [
            ({}, 412),
            ({"NT": "upnp:event"}, 412),
            ({"CALLBACK": "<http://127.0.0.1:1/>"}, 412),
            ({"NT": "upnp:event", "CALLBACK": "http://127.0.0.1:1/"}, 412),
            ({"NT": "upnp:event", "CALLBACK": "<http://127.0.0.1:1/"}, 412),
            ({"NT": "upnp:event", "CALLBACK": "<http://192.0.2.1/>"}, 412),
            ({"NT": "upnp:event", "CALLBACK": "<http://localhost/>"}, 412),
            ({"NT": "upnp:event", "CALLBACK": "<https://127.0.0.1/>"}, 412),
            ({"SID": "uuid:unknown"}, 412),
            ({"SID": "uuid:unknown", "NT": "upnp:event"}, 400),
        ],
    )
    def test_invalid_subscriptions(self, running, headers, expected):
        """In particular, events cannot be directed at anyone but the subscriber."""
        assert http_exchange("SUBSCRIBE", self.event_url(running), headers=headers)[0] == expected

    def test_playlist_change(self, server, receiver, tmp_path):
        """An external playlist loaded by each worker on its own causes one event."""
        external = tmp_path / "external.m3u"
        external.write_text(playlist("One"))
        lines = [f"external-m3u = file://{external}"]
        server.write(*lines, services=playlist("Inline"))
        server.start()
        device = server.device()
        wait_until(lambda: all(device.browse().total == 2 for _ in range(6)), 12)
        time.sleep(5)
        subscribe(device.services[CONTENT_DIRECTORY]["eventSubURL"], receiver.url())
        first = receiver.wait_for(1)[0]
        update_id = device.browse().update_id
        assert first["properties"]["SystemUpdateID"] == str(update_id)

        external.write_text(playlist("One", "Two"))
        server.reload()
        event = receiver.wait_for(2, 15)[1]
        assert event["seq"] == 1
        assert event["properties"]["SystemUpdateID"] == str(update_id + 1)
        # By then every worker has the new content
        assert all(device.browse().titles == ["Inline", "One", "Two"] for _ in range(8))
        assert device.browse().update_id == update_id + 1

        # Reloading the same playlist is no change
        server.reload()
        time.sleep(6)
        assert len(receiver.events) == 2

    def test_subscriptions_survive_the_owner(self, server, receiver):
        server.start()
        subscribe(self.event_url(server), receiver.url())
        receiver.wait_for(1)
        old = server.worker_pid(0)
        os.kill(old, signal.SIGKILL)
        wait_until(lambda: server.worker_pid(0) != old)
        server.write(services=playlist("One", "Two"))
        server.reload()
        assert receiver.wait_for(2, 10)[1]["seq"] == 1

    def test_dead_subscriber_is_dropped(self, server):
        server.write(workers=1)
        server.start()
        receiver = EventReceiver(status=412)
        try:
            url = self.event_url(server)
            _, sid, _ = subscribe(url, receiver.url())
            receiver.wait_for(1)
            wait_until(lambda: http_exchange("SUBSCRIBE", url, headers={"SID": sid})[0] == 412)
        finally:
            receiver.close()

    def test_subscriptions_per_device_are_limited(self, server, receiver):
        server.start()
        url = self.event_url(server)
        statuses = [subscribe(url, receiver.url())[0] for _ in range(10)]
        assert statuses == [200] * 8 + [503] * 2

    def test_unresponsive_subscriber_does_not_block(self, server):
        """A callback that accepts but never answers leaves the server usable."""
        server.write(workers=1)
        server.start()
        with socket.create_server(("127.0.0.1", find_free_port())) as silent:
            subscribe(self.event_url(server), f"http://127.0.0.1:{silent.getsockname()[1]}/")
            time.sleep(0.5)
            started = time.monotonic()
            assert server.device().browse().total == 1
            assert time.monotonic() - started < 1
            server.process.process.terminate()
            try:
                server.process.process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                pytest.fail("shutdown waits for the subscriber")

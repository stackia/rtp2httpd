"""
E2E tests for upstream host name lookups.

A preloaded getaddrinfo() (dns_shim.c) makes lookups slow or fail on demand.
Lookups must never hold up the other clients of a worker.
"""

import socket
import threading
import time

import pytest
from helpers import (
    MockHTTPUpstream,
    MockRTSPServer,
    MockRTSPServerZTE,
    R2HProcess,
    build_preload_env,
    find_free_port,
    http_get,
    stream_get,
)
from helpers.mock_stun import MockSTUNServer

_BODY = b"upstream body"
_CONNECT_TIMEOUT = 3
# Far below any lookup delay used here, far above a local round trip
_RESPONSIVE = 0.5


@pytest.fixture(scope="module")
def dns_env(tmp_path_factory) -> dict[str, str]:
    return build_preload_env(tmp_path_factory.mktemp("dns"), "dns_shim")


@pytest.fixture
def start_r2h(r2h_binary, dns_env):
    running: list[R2HProcess] = []

    def start(*extra_args: str) -> R2HProcess:
        r2h = R2HProcess(
            r2h_binary, find_free_port(), extra_args=["-v", "4", "-w", "1", "-m", "200", *extra_args], env=dns_env
        )
        r2h.start()
        running.append(r2h)
        return r2h

    yield start
    for r2h in running:
        r2h.stop()


@pytest.fixture
def upstream():
    server = MockHTTPUpstream(routes={"/file": {"status": 200, "body": _BODY, "headers": {}}})
    server.start()
    yield server
    server.stop()


def _open_request(port: int, path: str) -> socket.socket:
    sock = socket.create_connection(("127.0.0.1", port), timeout=10)
    sock.sendall(f"GET {path} HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n".encode())
    return sock


def _read_all(sock: socket.socket) -> bytes:
    data = b""
    while chunk := sock.recv(4096):
        data += chunk
    return data


def _assert_responsive(r2h: R2HProcess, upstream: MockHTTPUpstream) -> None:
    assert r2h.port is not None
    started = time.monotonic()
    status, _, body = http_get("127.0.0.1", r2h.port, f"/http/127.0.0.1:{upstream.port}/file")
    elapsed = time.monotonic() - started
    assert (status, body) == (200, _BODY)
    assert elapsed < _RESPONSIVE, f"another client had to wait {elapsed:.2f}s for the lookup"


@pytest.mark.http_proxy
class TestHTTPProxyLookup:
    def test_slow_lookup_does_not_block_other_clients(self, start_r2h, upstream):
        r2h = start_r2h()
        with _open_request(r2h.port, f"/http/delay-1500.test:{upstream.port}/file") as slow:
            time.sleep(0.2)
            _assert_responsive(r2h, upstream)
            response = _read_all(slow)
        assert b" 200 " in response.split(b"\r\n", 1)[0]
        assert response.endswith(_BODY)

    def test_unresolvable_host_returns_503(self, start_r2h):
        r2h = start_r2h()
        status, _, _ = http_get("127.0.0.1", r2h.port, "/http/missing.test:80/file")
        assert status == 503

    def test_lookup_is_bounded_by_the_connect_timeout(self, start_r2h, upstream):
        r2h = start_r2h()
        started = time.monotonic()
        status, _, _ = http_get("127.0.0.1", r2h.port, f"/http/delay-6000.test:{upstream.port}/file", timeout=10)
        elapsed = time.monotonic() - started
        assert status == 503
        assert _CONNECT_TIMEOUT * 0.8 < elapsed < _CONNECT_TIMEOUT + 1.5
        # The abandoned lookup returns later and must not disturb anything
        time.sleep(6.5 - elapsed)
        _assert_responsive(r2h, upstream)

    def test_clients_leaving_during_the_lookup(self, start_r2h, upstream):
        r2h = start_r2h()
        clients = [_open_request(r2h.port, f"/http/delay-800.test:{upstream.port}/file") for _ in range(20)]
        time.sleep(0.2)
        for client in clients:
            client.close()
        _assert_responsive(r2h, upstream)
        time.sleep(1.0)
        _assert_responsive(r2h, upstream)
        assert len(upstream.requests_log) == 2, "abandoned requests must not reach the upstream"

    def test_too_many_lookups_fail_fast(self, start_r2h, upstream):
        r2h = start_r2h()
        clients = [_open_request(r2h.port, f"/http/delay-2000.test:{upstream.port}/file") for _ in range(64)]
        try:
            time.sleep(0.3)
            started = time.monotonic()
            status, _, _ = http_get("127.0.0.1", r2h.port, f"/http/delay-2000.test:{upstream.port}/file")
            assert status == 503
            assert time.monotonic() - started < _RESPONSIVE
            _assert_responsive(r2h, upstream)
        finally:
            for client in clients:
                client.close()


@pytest.mark.rtsp
class TestRTSPLookup:
    def test_slow_lookup_does_not_block_other_clients(self, start_r2h, upstream):
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        r2h = start_r2h()
        result: list = []
        path = f"/rtsp/delay-1500.test:{rtsp.port}/stream"
        client = threading.Thread(
            target=lambda: result.append(stream_get("127.0.0.1", r2h.port, path, read_bytes=4096, timeout=20))
        )
        try:
            client.start()
            time.sleep(0.2)
            _assert_responsive(r2h, upstream)
            client.join(timeout=25)
            status, _, body = result[0]
            assert status == 200
            assert body[:1] == b"\x47"
        finally:
            rtsp.stop()

    def test_unresolvable_host_returns_503(self, start_r2h):
        r2h = start_r2h()
        status, _, _ = http_get("127.0.0.1", r2h.port, "/rtsp/missing.test:554/stream")
        assert status == 503

    def test_lookup_is_bounded_by_the_connect_timeout(self, start_r2h):
        r2h = start_r2h()
        started = time.monotonic()
        status, _, _ = http_get("127.0.0.1", r2h.port, "/rtsp/delay-6000.test:554/stream", timeout=10)
        assert status == 503
        assert _CONNECT_TIMEOUT * 0.8 < time.monotonic() - started < _CONNECT_TIMEOUT + 1.5

    def test_redirect_to_a_host_name(self, start_r2h, upstream):
        target = MockRTSPServer(num_packets=500)
        target.start()
        rtsp = MockRTSPServer(redirect_describe_to=f"rtsp://delay-700.test:{target.port}/stream")
        rtsp.start()
        r2h = start_r2h()
        try:
            status, _, body = stream_get(
                "127.0.0.1", r2h.port, f"/rtsp/127.0.0.1:{rtsp.port}/stream", read_bytes=4096, timeout=20
            )
            assert status == 200
            assert body[:1] == b"\x47"
            assert "PLAY" in target.requests_received
        finally:
            rtsp.stop()
            target.stop()

    def test_media_source_host_name_is_punched(self, start_r2h, upstream):
        """The server holds media back until the punch packet arrives, which
        needs the host name in Transport source= resolved."""
        rtsp = MockRTSPServerZTE(num_packets=500, source_host="delay-700.test")
        rtsp.start()
        r2h = start_r2h()
        result: list = []
        path = f"/rtsp/127.0.0.1:{rtsp.port}/stream"
        client = threading.Thread(
            target=lambda: result.append(stream_get("127.0.0.1", r2h.port, path, read_bytes=188, timeout=20))
        )
        try:
            client.start()
            time.sleep(0.3)
            _assert_responsive(r2h, upstream)
            client.join(timeout=25)
            assert result[0][0] == 200
            assert rtsp.valid_probe_received
        finally:
            rtsp.stop()


@pytest.mark.rtsp
class TestSTUNLookup:
    @pytest.mark.parametrize(("host", "mapped"), [("delay-700.test", True), ("missing.test", False)])
    def test_describe_waits_for_the_server_lookup(self, start_r2h, upstream, host, mapped):
        stun = MockSTUNServer(mapped_ip="203.0.113.7", mapped_port=50006)
        stun.start()
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        r2h = start_r2h("-N", f"{host}:{stun.port}")
        try:
            status, _, body = stream_get(
                "127.0.0.1", r2h.port, f"/rtsp/127.0.0.1:{rtsp.port}/stream", read_bytes=4096, timeout=20
            )
            assert status == 200
            assert body
            describe = next(r for r in rtsp.requests_detailed if r["method"] == "DESCRIBE")
            assert (describe["headers"]["x-NAT"] == "203.0.113.7:50006") is mapped
        finally:
            rtsp.stop()
            stun.stop()

    def test_lookup_slower_than_the_stun_budget(self, start_r2h, upstream):
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        r2h = start_r2h("-N", "delay-6000.test:3478")
        result: list = []
        path = f"/rtsp/127.0.0.1:{rtsp.port}/stream"
        client = threading.Thread(
            target=lambda: result.append(stream_get("127.0.0.1", r2h.port, path, read_bytes=4096, timeout=20))
        )
        try:
            client.start()
            time.sleep(0.3)
            _assert_responsive(r2h, upstream)
            client.join(timeout=25)
            assert result[0][0] == 200
            assert result[0][2]
        finally:
            rtsp.stop()

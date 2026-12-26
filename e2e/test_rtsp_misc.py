"""
E2E tests for miscellaneous RTSP features.

Covers HEAD requests, unreachable server handling, authentication,
keepalive, oversized interleaved frames, r2h-duration (stream duration
query), and timeout handling.

Note: r2h-seek-mode opt-in semantics, recent-clock playback, and
configured-service query-merge precedence live in test_rtsp_seek_mode.py.
"""

import hashlib
import json
import re
import socket
import struct
import threading
import time
from concurrent.futures import ThreadPoolExecutor

import pytest
from helpers import (
    MockRTSPServer,
    MockRTSPServerNoMedia,
    MockRTSPServerNoTeardownResponse,
    MockRTSPServerSilent,
    R2HProcess,
    find_free_port,
    http_get,
    http_request,
    make_rtp_packet,
    stream_get,
)

pytestmark = pytest.mark.rtsp

_STREAM_TIMEOUT = 20.0

# Timeout constants matching C code (3s each)
_RTSP_HANDSHAKE_TIMEOUT = 3
_RTSP_FIRST_MEDIA_TIMEOUT = 3
_RTSP_TEARDOWN_TIMEOUT = 3

# Tolerance window for timeout assertions
_TIMEOUT_MIN_FACTOR = 0.8
_TIMEOUT_MAX_FACTOR = 3.0


def _get_status_clients(port: int, timeout: float = 3.0) -> list[dict]:
    """Fetch the SSE status endpoint and parse the first data event to
    extract the active clients list."""
    try:
        sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    except TimeoutError, OSError:
        return []
    data = b""
    try:
        sock.sendall(b"GET /status/sse HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = deadline - time.monotonic()
            sock.settimeout(min(remaining, 1.0))
            try:
                chunk = sock.recv(8192)
            except TimeoutError:
                continue
            if not chunk:
                break
            data += chunk
            if b"\ndata: {" in data and b'"clients"' in data:
                break
    except TimeoutError, OSError:
        pass
    finally:
        sock.close()

    text = data.decode(errors="replace")
    for line in text.split("\n"):
        line = line.strip()
        if line.startswith("data: {"):
            json_str = line[len("data: ") :]
            try:
                obj = json.loads(json_str)
                return obj.get("clients", [])
            except json.JSONDecodeError:
                pass
    return []


@pytest.fixture(scope="module")
def shared_r2h(r2h_binary):
    """A single rtp2httpd instance shared by all misc RTSP tests."""
    port = find_free_port()
    r2h = R2HProcess(r2h_binary, port, extra_args=["-v", "4", "-m", "100"])
    r2h.start()
    yield r2h
    r2h.stop()


# ===================================================================
# HEAD request and error handling
# ===================================================================


class TestRTSPHeadRequest:
    def test_head_rtsp_unreachable_returns_503(self, shared_r2h):
        dead_port = find_free_port()
        status, _, body = http_request(
            "127.0.0.1",
            shared_r2h.port,
            "HEAD",
            f"/rtsp/127.0.0.1:{dead_port}/test",
            timeout=3.0,
        )
        assert status == 503
        assert len(body) == 0


class TestRTSPInvalidServer:
    def test_rtsp_unreachable(self, shared_r2h):
        dead_port = find_free_port()
        status, _, _ = stream_get(
            "127.0.0.1",
            shared_r2h.port,
            f"/rtsp/127.0.0.1:{dead_port}/test",
            read_bytes=512,
            timeout=8.0,
        )
        assert status in (0, 500, 502, 503)


# ===================================================================
# Authentication
# ===================================================================


class TestRTSPAuthentication:
    @pytest.mark.parametrize("method", ["OPTIONS", "DESCRIBE", "SETUP", "PLAY"])
    def test_challenged_request_is_retried(self, shared_r2h, method):
        """Servers may challenge any stage of the handshake, not just DESCRIBE."""
        rtsp = MockRTSPServer(num_packets=50, challenge_once=method, challenge='Digest realm="mock", nonce="n1"')
        rtsp.start()
        try:
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtsp/user:pass@127.0.0.1:{rtsp.port}/stream",
                read_bytes=1316,
                timeout=6.0,
            )
            assert status == 200
            assert len(body) >= 1316
            stages = ["OPTIONS", "DESCRIBE", "SETUP", "PLAY"]
            stages.insert(stages.index(method), method)
            assert rtsp.requests_received[:5] == stages
        finally:
            rtsp.stop()

    @pytest.mark.parametrize("token_len", [600, 1700])
    def test_digest_covers_long_urls(self, shared_r2h, token_len):
        """Signed catchup URLs are long; the digest must still cover all of it."""
        rtsp = MockRTSPServer(num_packets=50, challenge_once="DESCRIBE", challenge='Digest realm="mock", nonce="n1"')
        rtsp.start()
        try:
            status, _, _ = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtsp/user:pass@127.0.0.1:{rtsp.port}/stream?token={'z' * token_len}",
                read_bytes=1316,
                timeout=6.0,
            )
            assert status == 200
            retry = [r for r in rtsp.requests_detailed if r["method"] == "DESCRIBE"][1]

            def md5(text):
                return hashlib.md5(text.encode()).hexdigest()

            expected = md5(f"{md5('user:mock:pass')}:n1:{md5('DESCRIBE:' + retry['uri'])}")
            match = re.search(r'response="([^"]*)"', retry["headers"]["Authorization"])
            assert match and match[1] == expected
        finally:
            rtsp.stop()


# ===================================================================
# Keepalive and interleaved framing
# ===================================================================


class _KeepaliveRTSPServer(MockRTSPServer):
    """Streams until told to stop and rejects GET_PARAMETER with 405."""

    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self.keepalive_received = threading.Event()

    def _after_play(self, conn, addr):
        conn.settimeout(0.05)
        seq = 0
        while not self._stop.is_set():
            payload = make_rtp_packet(seq & 0xFFFF, (seq * 3600) & 0xFFFFFFFF)
            conn.sendall(b"$" + struct.pack("!BH", 0, len(payload)) + payload)
            seq += 1
            try:
                request = conn.recv(4096).decode()
            except TimeoutError:
                continue
            if not request:
                return
            method = request.split()[0]
            self.requests_received.append(method)
            match = re.search(r"CSeq: (\d+)", request)
            assert match
            cseq = match[1]
            status = "405 Method Not Allowed" if method == "GET_PARAMETER" else "200 OK"
            conn.sendall(f"RTSP/1.0 {status}\r\nCSeq: {cseq}\r\n\r\n".encode())
            if method == "TEARDOWN":
                return
            self.keepalive_received.set()


class TestRTSPKeepalive:
    @pytest.mark.slow
    def test_keepalive_method_follows_server_support(self, shared_r2h):
        """The advertised methods pick the keepalive request, and a server that
        rejects GET_PARAMETER must not lose the stream."""
        servers = {
            "OPTIONS": _KeepaliveRTSPServer(),
            "GET_PARAMETER": _KeepaliveRTSPServer(options_public=None),
        }

        def play(method, rtsp):
            """Return bytes received after the keepalive was answered."""
            after = 0
            with socket.create_connection(("127.0.0.1", shared_r2h.port), timeout=10) as sock:
                sock.sendall(f"GET /rtsp/127.0.0.1:{rtsp.port}/{method} HTTP/1.0\r\n\r\n".encode())
                deadline = time.monotonic() + 40
                while time.monotonic() < deadline and after < 20 * 1316:
                    answered = rtsp.keepalive_received.is_set()
                    chunk = sock.recv(65536)
                    if not chunk:
                        break
                    if answered:
                        after += len(chunk)
            return after

        for rtsp in servers.values():
            rtsp.start()
        try:
            with ThreadPoolExecutor(max_workers=2) as executor:
                received = dict(zip(servers, executor.map(play, servers.keys(), servers.values()), strict=True))
            for method, rtsp in servers.items():
                assert rtsp.requests_received[4] == method
                assert received[method] >= 20 * 1316, f"stream ended after the {method} keepalive"
        finally:
            for rtsp in servers.values():
                rtsp.stop()


class TestRTSPOversizedFrame:
    @pytest.mark.parametrize("size", [2000, 5000, 60000])
    def test_playback_continues_after_oversized_frame(self, shared_r2h, size):
        """A frame that cannot fit a packet buffer is dropped on its own, even
        when it is larger than the receive buffer or contains '$' bytes."""

        class Server(MockRTSPServer):
            def _after_play(self, conn, addr):
                self._num_packets = 20
                super()._after_play(conn, addr)
                conn.sendall(b"$" + struct.pack("!BH", 0, size) + b"$\x00\x00\x10" * (size // 4))
                super()._after_play(conn, addr)

        rtsp = Server(encapsulate_rtp=False)
        rtsp.start()
        try:
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtsp/127.0.0.1:{rtsp.port}/stream",
                read_bytes=1 << 20,
                timeout=6.0,
            )
            assert status == 200
            assert len(body) == 40 * 1316
            assert all(body[index] == 0x47 for index in range(0, len(body), 188))
        finally:
            rtsp.stop()


class TestRTSPServerRequest:
    def test_request_end_is_not_searched_in_earlier_data(self, r2h_binary):
        """A blank line left in the buffer by an earlier frame does not end an
        incomplete server request; the rest of the request is waited for."""
        head = b"OPTIONS * RTSP/1.0\r\nCSeq: 7"
        filler = (b"$\x01\x00\x10" + b"C" * 16) * 70
        frame = b"F" * 40 + b"\r\n\r\n" + filler
        replies = []

        class Server(MockRTSPServer):
            def _after_play(self, conn, addr):
                conn.sendall(b"$\x01" + struct.pack("!H", len(frame)) + frame + head)
                time.sleep(0.3)
                conn.sendall(b"7\r\n\r\n")
                replies.append(conn.recv(4096))
                super()._after_play(conn, addr)

        rtsp = Server(num_packets=20)
        port = find_free_port()
        r2h = R2HProcess(r2h_binary, port, extra_args=["-v", "4", "-m", "100"], capture_log=True)
        rtsp.start()
        try:
            r2h.start()
            status, _, body = stream_get(
                "127.0.0.1", port, f"/rtsp/127.0.0.1:{rtsp.port}/stream", read_bytes=1 << 20, timeout=6.0
            )
            assert replies == [b"RTSP/1.0 200 OK\r\nCSeq: 77\r\n\r\n"]
            assert status == 200
            assert len(body) == 20 * 188
            assert "killed by signal" not in r2h.read_log()
        finally:
            r2h.stop()
            rtsp.stop()


class TestRTSPControlCharacters:
    """Percent-encoded line breaks must not add lines to upstream requests."""

    @staticmethod
    def _play(shared_r2h, rtsp, userinfo="", query=""):
        rtsp.start()
        try:
            return stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtsp/{userinfo}127.0.0.1:{rtsp.port}/stream{query}",
                read_bytes=1316,
                timeout=6.0,
            )
        finally:
            rtsp.stop()

    def test_start_time_is_ignored(self, shared_r2h):
        rtsp = MockRTSPServer(num_packets=50)
        status, _, _ = self._play(shared_r2h, rtsp, query="?r2h-start=0-%0D%0AX-Added:%20yes")
        assert status == 200
        play = next(request for request in rtsp.requests_detailed if request["method"] == "PLAY")
        assert "Range" not in play["headers"]
        assert "X-Added" not in play["headers"]

    @pytest.mark.parametrize("value", ["%0D%0AX-Added:%20yes", "%0AX-Added:%20yes", "20240101%7F"])
    def test_seek_time_is_rejected(self, shared_r2h, value):
        rtsp = MockRTSPServer(num_packets=50)
        status, _, _ = self._play(shared_r2h, rtsp, query=f"?playseek={value}")
        assert status == 404
        assert rtsp.requests_received == []

    def test_credentials_are_not_sent(self, shared_r2h):
        rtsp = MockRTSPServer(num_packets=50, challenge_once="DESCRIBE", challenge='Digest realm="mock", nonce="n1"')
        self._play(shared_r2h, rtsp, userinfo="user%0D%0AX-Added%3A%20yes:pass@")
        assert all("X-Added" not in request["headers"] for request in rtsp.requests_detailed)


# ===================================================================
# RTSP timeout handling
# ===================================================================


class TestRTSPHandshakeTimeout:
    """When the RTSP server never responds, the proxy should time out."""

    @pytest.mark.slow
    def test_rtsp_response_timeout(self, r2h_binary):
        """MockRTSPServerSilent doesn't respond — should get 503 within timeout."""
        r2h_port = find_free_port()
        r2h = R2HProcess(r2h_binary, r2h_port, extra_args=["-v", "4", "-m", "100"])
        r2h.start()
        try:
            rtsp = MockRTSPServerSilent()
            rtsp.start()
            try:
                t0 = time.monotonic()
                status, _, _ = stream_get(
                    "127.0.0.1",
                    r2h_port,
                    f"/rtsp/127.0.0.1:{rtsp.port}/stream",
                    read_bytes=256,
                    timeout=_RTSP_HANDSHAKE_TIMEOUT * _TIMEOUT_MAX_FACTOR + 5,
                )
                elapsed = time.monotonic() - t0

                assert status == 503, f"Expected 503, got {status}"
                assert elapsed >= _RTSP_HANDSHAKE_TIMEOUT * _TIMEOUT_MIN_FACTOR, (
                    f"Timed out too quickly: {elapsed:.1f}s"
                )
                assert elapsed <= _RTSP_HANDSHAKE_TIMEOUT * _TIMEOUT_MAX_FACTOR + 2, (
                    f"Timed out too slowly: {elapsed:.1f}s"
                )
            finally:
                rtsp.stop()
        finally:
            r2h.stop()


class TestRTSPFirstMediaTimeout:
    """When RTSP enters PLAY but no media arrives, should time out."""

    @pytest.mark.slow
    def test_no_media_after_play_timeout(self, r2h_binary):
        """MockRTSPServerNoMedia completes handshake but sends no media —
        should get 503 within the first-media timeout."""
        r2h_port = find_free_port()
        r2h = R2HProcess(r2h_binary, r2h_port, extra_args=["-v", "4", "-m", "100"])
        r2h.start()
        try:
            rtsp = MockRTSPServerNoMedia()
            rtsp.start()
            try:
                t0 = time.monotonic()
                status, _, _ = stream_get(
                    "127.0.0.1",
                    r2h_port,
                    f"/rtsp/127.0.0.1:{rtsp.port}/stream",
                    read_bytes=256,
                    timeout=_RTSP_FIRST_MEDIA_TIMEOUT * _TIMEOUT_MAX_FACTOR + 5,
                )
                elapsed = time.monotonic() - t0

                assert status == 503, f"Expected 503, got {status}"
                assert elapsed >= _RTSP_FIRST_MEDIA_TIMEOUT * _TIMEOUT_MIN_FACTOR, (
                    f"Timed out too quickly: {elapsed:.1f}s"
                )
                assert elapsed <= _RTSP_FIRST_MEDIA_TIMEOUT * _TIMEOUT_MAX_FACTOR + 5, (
                    f"Timed out too slowly: {elapsed:.1f}s"
                )
            finally:
                rtsp.stop()
        finally:
            r2h.stop()


class TestRTSPTeardownTimeout:
    """When TEARDOWN gets no response, the connection should be cleaned up."""

    @pytest.mark.slow
    def test_teardown_timeout_cleanup(self, r2h_binary):
        """MockRTSPServerNoTeardownResponse — TEARDOWN connections
        should be cleaned up within the teardown timeout."""
        r2h_port = find_free_port()
        r2h = R2HProcess(r2h_binary, r2h_port, extra_args=["-v", "4", "-m", "100"])
        r2h.start()
        try:
            rtsp = MockRTSPServerNoTeardownResponse(num_packets=500)
            rtsp.start()
            try:
                # Start streaming to trigger RTSP handshake + PLAY
                status, _, body = stream_get(
                    "127.0.0.1",
                    r2h_port,
                    f"/rtsp/127.0.0.1:{rtsp.port}/stream",
                    read_bytes=2048,
                    timeout=15.0,
                )
                assert status == 200, f"Expected 200, got {status}"
                assert len(body) > 0

                # After stream_get returns, client disconnected.
                # rtp2httpd will send TEARDOWN to the mock server.
                # The mock won't respond, so TEARDOWN should timeout.
                # Wait for the teardown timeout plus some slack.
                time.sleep(_RTSP_TEARDOWN_TIMEOUT + 2)

                # Verify via SSE status that no streaming clients remain.
                # The server has a crash-restart mechanism, so just checking
                # /status 200 isn't sufficient — we must verify the client
                # list is empty.
                clients = _get_status_clients(r2h_port)
                assert len(clients) == 0, (
                    f"Expected 0 active clients after teardown timeout, got {len(clients)}: {clients}"
                )
            finally:
                rtsp.stop()
        finally:
            r2h.stop()


# ===================================================================
# r2h-duration (stream duration query)
# ===================================================================


class TestRTSPDurationQuery:
    """r2h-duration=1 queries stream duration via DESCRIBE without playing."""

    def test_duration_returns_json(self, shared_r2h):
        """r2h-duration=1 should return JSON with duration from SDP
        a=range:npt= without sending SETUP or PLAY."""
        sdp_with_range = (
            "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=T\r\n"
            "c=IN IP4 0.0.0.0\r\nt=0 0\r\n"
            "a=range:npt=0.000-3600.500\r\n"
            "m=video 0 RTP/AVP 33\r\na=control:*\r\n"
        )
        rtsp = MockRTSPServer(num_packets=500, custom_sdp=sdp_with_range)
        rtsp.start()
        try:
            status, _hdrs, body = http_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtsp/127.0.0.1:{rtsp.port}/stream?r2h-duration=1",
                timeout=_STREAM_TIMEOUT,
            )
            assert status == 200, f"Expected 200 for r2h-duration, got {status}"
            body_str = body.decode(errors="replace")
            assert '"duration"' in body_str, f"Response should contain duration JSON, got: {body_str}"
            assert "3600.500" in body_str, f"Duration should be 3600.500, got: {body_str}"
        finally:
            rtsp.stop()

    def test_duration_no_setup_or_play(self, shared_r2h):
        """r2h-duration should only do OPTIONS + DESCRIBE, no SETUP/PLAY."""
        sdp_with_range = (
            "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=T\r\n"
            "c=IN IP4 0.0.0.0\r\nt=0 0\r\n"
            "a=range:npt=0.000-1800.000\r\n"
            "m=video 0 RTP/AVP 33\r\na=control:*\r\n"
        )
        rtsp = MockRTSPServer(num_packets=500, custom_sdp=sdp_with_range)
        rtsp.start()
        try:
            http_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtsp/127.0.0.1:{rtsp.port}/stream?r2h-duration=1",
                timeout=_STREAM_TIMEOUT,
            )

            methods = rtsp.requests_received
            assert "OPTIONS" in methods, "Expected OPTIONS"
            assert "DESCRIBE" in methods, "Expected DESCRIBE"
            assert "SETUP" not in methods, f"r2h-duration should NOT send SETUP, got: {methods}"
            assert "PLAY" not in methods, f"r2h-duration should NOT send PLAY, got: {methods}"
        finally:
            rtsp.stop()

    def test_duration_stripped_from_rtsp_uri(self, shared_r2h):
        """r2h-duration is an rtp2httpd meta-parameter and should be
        stripped from the RTSP URI sent to the server."""
        sdp_with_range = (
            "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=T\r\n"
            "c=IN IP4 0.0.0.0\r\nt=0 0\r\n"
            "a=range:npt=0.000-7200.000\r\n"
            "m=video 0 RTP/AVP 33\r\na=control:*\r\n"
        )
        rtsp = MockRTSPServer(num_packets=500, custom_sdp=sdp_with_range)
        rtsp.start()
        try:
            http_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtsp/127.0.0.1:{rtsp.port}/stream?r2h-duration=1",
                timeout=_STREAM_TIMEOUT,
            )

            describe_reqs = [r for r in rtsp.requests_detailed if r["method"] == "DESCRIBE"]
            assert len(describe_reqs) > 0, "Expected DESCRIBE"
            uri = describe_reqs[0]["uri"]
            assert "r2h-duration" not in uri, f"r2h-duration should be stripped from RTSP URI, got: {uri}"
        finally:
            rtsp.stop()


class TestRTSPStartSeek:
    """r2h-start handling for RTSP time-based seeking."""

    def test_url_without_path_keeps_query(self, shared_r2h):
        """rtsp://host:port?query has no path; the query must not end up in
        the port, and rtp2httpd parameters are still consumed."""
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtsp/127.0.0.1:{rtsp.port}?id=7&r2h-start=30",
                read_bytes=4096,
                timeout=_STREAM_TIMEOUT,
            )
            describe = next(r for r in rtsp.requests_detailed if r["method"] == "DESCRIBE")
            play = next(r for r in rtsp.requests_detailed if r["method"] == "PLAY")
            assert describe["uri"].endswith("/?id=7"), describe["uri"]
            assert play["headers"].get("Range") == "npt=30-"
        finally:
            rtsp.stop()

    def test_start_adds_range_header(self, shared_r2h):
        """r2h-start should be forwarded as Range: npt=<value>- in PLAY."""
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            url = f"/rtsp/127.0.0.1:{rtsp.port}/stream?r2h-start=120.5"
            stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=4096,
                timeout=_STREAM_TIMEOUT,
            )

            play_reqs = [r for r in rtsp.requests_detailed if r["method"] == "PLAY"]
            assert len(play_reqs) > 0, "Expected PLAY request"
            play_headers = play_reqs[0]["headers"]
            assert "Range" in play_headers, "PLAY should have Range header"
            assert "120.5" in play_headers["Range"]
        finally:
            rtsp.stop()

    def test_start_stripped_from_rtsp_uri(self, shared_r2h):
        """r2h-start should be stripped from the RTSP URI sent upstream."""
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            url = f"/rtsp/127.0.0.1:{rtsp.port}/stream?r2h-start=60"
            stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=4096,
                timeout=_STREAM_TIMEOUT,
            )

            describe_reqs = [r for r in rtsp.requests_detailed if r["method"] == "DESCRIBE"]
            assert len(describe_reqs) > 0, "Expected DESCRIBE"
            assert "r2h-start" not in describe_reqs[0]["uri"]
        finally:
            rtsp.stop()

    def test_start_with_other_params(self, shared_r2h):
        """r2h-start should be stripped while other query params are preserved."""
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            url = f"/rtsp/127.0.0.1:{rtsp.port}/stream?token=abc&r2h-start=30&sid=123"
            stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=4096,
                timeout=_STREAM_TIMEOUT,
            )

            describe_reqs = [r for r in rtsp.requests_detailed if r["method"] == "DESCRIBE"]
            assert len(describe_reqs) > 0, "Expected DESCRIBE"
            uri = describe_reqs[0]["uri"]
            assert "r2h-start" not in uri
            assert "token=abc" in uri
            assert "sid=123" in uri
        finally:
            rtsp.stop()

    def test_no_range_header_without_start(self, shared_r2h):
        """Without r2h-start, PLAY should not have a Range header."""
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            url = f"/rtsp/127.0.0.1:{rtsp.port}/stream"
            stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=4096,
                timeout=_STREAM_TIMEOUT,
            )

            play_reqs = [r for r in rtsp.requests_detailed if r["method"] == "PLAY"]
            assert len(play_reqs) > 0, "Expected PLAY request"
            assert "Range" not in play_reqs[0]["headers"]
        finally:
            rtsp.stop()

"""
E2E tests for FCC (Fast Channel Change) functionality.

Tests both Telecom and Huawei FCC protocols by mocking an FCC server
that accepts requests and streams unicast RTP data before transitioning
to multicast.
"""

import socket
import time

import pytest
from helpers import (
    LOOPBACK_IF,
    MCAST_ADDR,
    MockFCCServer,
    MulticastSender,
    R2HProcess,
    find_free_port,
    find_free_udp_port,
    find_free_udp_port_pair,
    get_header,
    http_request,
    make_rtp_packet,
    stream_get,
)

pytestmark = [pytest.mark.fcc, pytest.mark.multicast]

_FCC_STREAM_TIMEOUT = 10.0


def _start_r2h(r2h_binary, *extra_args: str) -> R2HProcess:
    r2h = R2HProcess(r2h_binary, find_free_port(), extra_args=["-v", "4", "-m", "100", *extra_args])
    r2h.start()
    return r2h


def _fcc_path(mcast_port: int, fcc: MockFCCServer) -> str:
    path = f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}"
    return path + "&fcc-type=huawei" if fcc.protocol == "huawei" else path


def _open_stream(port: int, path: str) -> socket.socket:
    sock = socket.create_connection(("127.0.0.1", port), timeout=_FCC_STREAM_TIMEOUT)
    sock.sendall(f"GET {path} HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n".encode())
    return sock


def _wait_until(predicate, message: str, timeout: float = 5.0) -> None:
    deadline = time.monotonic() + timeout
    while not predicate():
        assert time.monotonic() < deadline, message
        time.sleep(0.01)


def _read_stream(sock: socket.socket, until, timeout: float = _FCC_STREAM_TIMEOUT) -> bytes:
    """Read a streaming response while *until(data)* is false, failing if it closes early."""
    data = b""
    deadline = time.monotonic() + timeout
    while not until(data) and time.monotonic() < deadline:
        sock.settimeout(0.2)
        try:
            chunk = sock.recv(65536)
        except TimeoutError:
            continue
        assert chunk, "Stream closed unexpectedly"
        data += chunk
    return data


@pytest.fixture(scope="module")
def shared_r2h(r2h_binary):
    """A single rtp2httpd instance shared by all FCC tests."""
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        extra_args=["-v", "4", "-m", "100", "-r", LOOPBACK_IF],
    )
    r2h.start()
    yield r2h
    r2h.stop()


# ---------------------------------------------------------------------------
# Telecom FCC protocol
# ---------------------------------------------------------------------------


class TestTelecomFCC:
    """Tests for Telecom/ZTE/Fiberhome FCC protocol (default)."""

    def test_fcc_unicast_stream(self, shared_r2h):
        """FCC server sends unicast data; HTTP client receives TS payload."""
        mcast_port = find_free_udp_port()
        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="telecom",
            unicast_pps=300,
            sync_after=0,
        )
        fcc.start()
        try:
            status, headers, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}",
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected to receive unicast stream data"
            assert body[0] == 0x47, f"Expected TS sync byte 0x47, got 0x{body[0]:02x}"
            assert fcc.requests_received >= 1
            assert headers["r2h-upstream-protocol"] == "multicast"
            assert headers["r2h-upstream-payload"] == "mp2t-rtp"
            assert headers["r2h-fcc-type"] == "telecom"
            assert headers["r2h-fcc-status"] == "active"
        finally:
            fcc.stop()

    def test_fcc_single_socket_keeps_media_when_signal_port_changes(self, shared_r2h):
        """Telecom single socket should not filter RTP by the control port."""
        mcast_port = find_free_udp_port()
        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="telecom",
            unicast_pps=300,
            sync_after=0,
            telecom_signal_port=find_free_udp_port(),
            telecom_fcc_ip="127.0.0.1",
        )
        fcc.start()
        try:
            status, headers, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}",
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected to receive unicast stream data"
            assert body[0] == 0x47, f"Expected TS sync byte 0x47, got 0x{body[0]:02x}"
            assert fcc.requests_received >= 1
            assert headers["r2h-fcc-type"] == "telecom"
            assert headers["r2h-fcc-status"] == "active"
        finally:
            fcc.stop()

    def test_fcc_redirect_to_unicast_stream(self, shared_r2h):
        """Telecom duplicate redirect responses should not consume redirect budget."""
        mcast_port = find_free_udp_port()
        target = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="telecom",
            unicast_pps=300,
            sync_after=0,
        )
        redirect = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="telecom",
            redirect_to=("127.0.0.1", target.port),
        )
        target.start()
        redirect.start()
        try:
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{redirect.port}",
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected to receive redirected unicast stream data"
            assert body[0] == 0x47, f"Expected TS sync byte 0x47, got 0x{body[0]:02x}"
            assert redirect.requests_received >= 1
            assert target.requests_received >= 1
        finally:
            redirect.stop()
            target.stop()

    def test_fcc_with_multicast_transition(self, shared_r2h):
        """FCC unicast followed by sync notification triggers multicast join."""
        mcast_port = find_free_udp_port()
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        sender.start()

        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="telecom",
            unicast_pps=300,
            sync_after=50,
        )
        fcc.start()
        try:
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}",
                read_bytes=8192,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0
            assert fcc.requests_received >= 1
        finally:
            fcc.stop()
            sender.stop()

    def test_fcc_server_receives_termination(self, shared_r2h):
        """After sync and multicast join, rtp2httpd sends termination to FCC server."""
        mcast_port = find_free_udp_port()
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        sender.start()

        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="telecom",
            unicast_pps=300,
            sync_after=30,
        )
        fcc.start()
        try:
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}",
                read_bytes=16384,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0
            # Allow time for the termination packet to arrive
            time.sleep(0.3)
        finally:
            fcc.stop()
            sender.stop()

        assert fcc.terminations_received >= 1, "Expected at least one FCC termination packet"

    def test_fcc_media_port_echo_warns(self, r2h_binary):
        """A media port equal to our local port is treated as unannounced and logged as a warning."""
        mcast_port = find_free_udp_port()
        r2h = R2HProcess(
            r2h_binary,
            find_free_port(),
            extra_args=["-v", "4", "-m", "100", "-r", LOOPBACK_IF],
        )
        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="telecom",
            unicast_pps=300,
            sync_after=0,
            telecom_echo_client_port=True,
        )
        r2h.start()
        fcc.start()
        try:
            assert r2h.port is not None
            status, _, body = stream_get(
                "127.0.0.1",
                r2h.port,
                f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}",
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected unicast data despite the echoed media port"
            log = r2h.read_log()
            assert "Server returned our local port" in log
            assert "Server provided new media port" not in log
        finally:
            fcc.stop()
            r2h.stop()


# ---------------------------------------------------------------------------
# Unicast to multicast switch
# ---------------------------------------------------------------------------


class TestFCCMulticastSwitch:
    """The switch to multicast must not stall when the end of the unicast burst is lost."""

    @pytest.mark.parametrize(
        ("protocol", "tail_drop_offsets", "reason"),
        [
            # Termination reports S = N + 2; losing N - 2 leaves a hole the reorder can't fill.
            ("telecom", (4,), "Reached termination sequence"),
            ("huawei", (4,), "Reached termination sequence"),
            # Losing N - 2 .. N + 1 means unicast never reaches N - 1.
            ("telecom", (1, 2, 3, 4), "Unicast tail timeout"),
        ],
    )
    def test_fcc_tail_loss_switches_without_stall(self, r2h_binary, protocol, tail_drop_offsets, reason):
        mcast_port = find_free_udp_port()
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol=protocol,
            unicast_pps=300,
            sync_after=30,
            tail_drop_offsets=tail_drop_offsets,
        )
        r2h = _start_r2h(r2h_binary, "-r", LOOPBACK_IF)
        sock = None
        try:
            assert r2h.port is not None
            sender.start()
            fcc.start()
            # Multicast has to be past the unicast sent before the sync, or the packets
            # to lose would already have been delivered.
            _wait_until(lambda: sender.packets_sent >= fcc.sync_after + 10, "Multicast never started")
            sock = _open_stream(r2h.port, _fcc_path(mcast_port, fcc))
            _read_stream(sock, lambda _: fcc.terminations_received > 0)
            assert fcc.terminations_received > 0, "FCC transition never sent a termination"
            _read_stream(sock, lambda _: "-> MCAST_ACTIVE (" in r2h.read_log())

            # A stalled switch ends in the "Unicast interrupted" fallback instead.
            log = r2h.read_log()
            assert f"MCAST_REQUESTED -> MCAST_ACTIVE ({reason})" in log
            assert "Unicast stream interrupted" not in log
            if reason == "Reached termination sequence":
                # The drained hole is reported once, tagged with the reorder owner.
                assert "RTP reorder (client): Lost 1 packet (seq " in log
        finally:
            if sock is not None:
                sock.close()
            r2h.stop()
            fcc.stop()
            sender.stop()

    def test_fcc_switch_ignores_fec_sequence_numbers(self, r2h_binary):
        """FEC packets number themselves separately, so they must neither name the
        first multicast sequence nor make unicast look complete."""
        mcast_port = find_free_udp_port()
        first_mcast_seq = 250
        fec_packet = make_rtp_packet(20000, 0, payload_type=127)
        fcc = MockFCCServer(mcast_addr=MCAST_ADDR, unicast_pps=300, sync_after=30)
        r2h = _start_r2h(r2h_binary, "-r", LOOPBACK_IF)
        sock = None
        upstream = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        upstream.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
        try:
            assert r2h.port is not None
            fcc.start()
            sock = _open_stream(r2h.port, _fcc_path(mcast_port, fcc))
            data = _read_stream(sock, lambda _: fcc.unicast_packets_sent > 10)
            upstream.sendto(fec_packet, fcc.request_client_addrs[0])
            data += _read_stream(sock, lambda _: "Multicast: Subscriber attached" in r2h.read_log())
            upstream.sendto(fec_packet, (MCAST_ADDR, mcast_port))

            seq = first_mcast_seq
            remaining_after_switch = 20
            while remaining_after_switch and seq < first_mcast_seq + 600:
                upstream.sendto(make_rtp_packet(seq, seq * 3600), (MCAST_ADDR, mcast_port))
                seq += 1
                data += _read_stream(sock, lambda _: False, timeout=0.004)
                if "Switching to multicast stream" in r2h.read_log():
                    remaining_after_switch -= 1

            assert f"term_seqn={first_mcast_seq} (+2)" in r2h.read_log()
            assert not remaining_after_switch, "Never switched to multicast"
            # Switching before unicast reached the multicast sequence would skip packets.
            header_size = data.index(b"\r\n\r\n") + 4
            expected = header_size + seq * len(make_rtp_packet(0, 0)[12:])
            data += _read_stream(sock, lambda more: len(data) + len(more) >= expected, timeout=3.0)
            assert len(data) == expected
        finally:
            if sock is not None:
                sock.close()
            upstream.close()
            r2h.stop()
            fcc.stop()


# ---------------------------------------------------------------------------
# Huawei FCC protocol
# ---------------------------------------------------------------------------


class TestHuaweiFCC:
    """Tests for Huawei FCC protocol."""

    def test_huawei_fcc_unicast_stream(self, shared_r2h):
        """Huawei FCC server sends unicast data; HTTP client receives TS payload."""
        mcast_port = find_free_udp_port()
        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="huawei",
            unicast_pps=300,
            sync_after=0,
        )
        fcc.start()
        try:
            url = f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}&fcc-type=huawei"
            status, headers, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected to receive unicast stream data"
            assert body[0] == 0x47, f"Expected TS sync byte 0x47, got 0x{body[0]:02x}"
            assert fcc.requests_received >= 1
            assert headers["r2h-fcc-type"] == "huawei"
            assert headers["r2h-fcc-status"] == "active"
        finally:
            fcc.stop()

    def test_huawei_fcc_short_response_unicast_stream(self, shared_r2h):
        """Huawei short non-NAT response sends RTP to the media socket."""
        mcast_port = find_free_udp_port()
        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="huawei",
            unicast_pps=300,
            sync_after=0,
            huawei_response_format="short",
            first_unicast_seq=0xD3AD,
        )
        fcc.start()
        try:
            url = f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}&fcc-type=huawei"
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected to receive Huawei short-response unicast data"
            assert body[0] == 0x47, f"Expected TS sync byte 0x47, got 0x{body[0]:02x}"
            assert fcc.requests_received >= 1
        finally:
            fcc.stop()

    def test_huawei_fcc_socket_pair_stays_inside_listen_range(self, r2h_binary):
        """Huawei double sockets use N/N+1 within fcc-listen-port-range."""
        mcast_port = find_free_udp_port()
        media_port, signal_port = find_free_udp_port_pair()
        r2h_port = find_free_port()
        r2h = R2HProcess(
            r2h_binary,
            r2h_port,
            extra_args=[
                "-v",
                "4",
                "-m",
                "100",
                "-r",
                LOOPBACK_IF,
                "-P",
                f"{media_port}-{signal_port}",
            ],
        )
        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="huawei",
            unicast_pps=300,
            sync_after=0,
            huawei_response_format="short",
        )
        r2h.start()
        fcc.start()
        try:
            assert r2h.port is not None
            url = f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}&fcc-type=huawei"
            status, _, body = stream_get(
                "127.0.0.1",
                r2h.port,
                url,
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected to receive Huawei range-bound unicast data"
            assert body[0] == 0x47, f"Expected TS sync byte 0x47, got 0x{body[0]:02x}"
            assert fcc.request_client_addrs
            assert fcc.request_client_addrs[0][1] == signal_port
        finally:
            fcc.stop()
            r2h.stop()

    def test_huawei_fcc_redirect_to_short_response(self, shared_r2h):
        """Huawei redirect followed by short non-NAT response should receive unicast."""
        mcast_port = find_free_udp_port()
        target = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="huawei",
            unicast_pps=300,
            sync_after=0,
            huawei_response_format="short",
            first_unicast_seq=0x4319,
        )
        redirect = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="huawei",
            redirect_to=("127.0.0.1", target.port),
        )
        target.start()
        redirect.start()
        try:
            url = f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{redirect.port}&fcc-type=huawei"
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected redirected Huawei short-response unicast data"
            assert body[0] == 0x47, f"Expected TS sync byte 0x47, got 0x{body[0]:02x}"
            assert redirect.requests_received >= 1
            assert target.requests_received >= 1
        finally:
            redirect.stop()
            target.stop()

    def test_huawei_fcc_with_multicast_transition(self, shared_r2h):
        """Huawei FCC unicast followed by sync triggers multicast join."""
        mcast_port = find_free_udp_port()
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        sender.start()

        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="huawei",
            unicast_pps=300,
            sync_after=50,
        )
        fcc.start()
        try:
            url = f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}&fcc-type=huawei"
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=8192,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0
            assert fcc.requests_received >= 1
        finally:
            fcc.stop()
            sender.stop()

    def test_huawei_fcc_server_receives_termination(self, shared_r2h):
        """Huawei FCC: rtp2httpd sends FMT 9 termination after sync."""
        mcast_port = find_free_udp_port()
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        sender.start()

        fcc = MockFCCServer(
            mcast_addr=MCAST_ADDR,
            protocol="huawei",
            unicast_pps=300,
            sync_after=30,
        )
        fcc.start()
        try:
            url = f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}&fcc-type=huawei"
            status, _, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                url,
                read_bytes=16384,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0
            time.sleep(0.3)
        finally:
            fcc.stop()
            sender.stop()

        assert fcc.terminations_received >= 1, "Expected at least one Huawei FCC termination packet (FMT 9)"


# ---------------------------------------------------------------------------
# FCC error / fallback scenarios
# ---------------------------------------------------------------------------


class TestFCCFallback:
    """Tests for FCC error handling and multicast fallback."""

    def test_fcc_timeout_falls_back_to_multicast(self, shared_r2h):
        """If FCC server doesn't respond, rtp2httpd should fall back to multicast."""
        mcast_port = find_free_udp_port()
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        sender.start()

        # Use a port where no FCC server is listening
        dead_fcc_port = find_free_udp_port()
        try:
            status, headers, body = stream_get(
                "127.0.0.1",
                shared_r2h.port,
                f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{dead_fcc_port}",
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected multicast fallback to deliver data"
            assert headers["r2h-upstream-protocol"] == "multicast"
            assert headers["r2h-upstream-payload"] == "mp2t-rtp"
            assert headers["r2h-fcc-type"] == "telecom"
            assert headers["r2h-fcc-status"] == "fallback"
            assert f"Server response timeout (80 ms) from 127.0.0.1:{dead_fcc_port}" in shared_r2h.read_log()
        finally:
            sender.stop()

    @pytest.mark.parametrize("protocol", ["telecom", "huawei"])
    def test_fcc_unicast_timeout_terminates_server_stream(self, shared_r2h, protocol):
        """Falling back after unicast never arrives tells the server to stop while the client is still connected."""
        mcast_port = find_free_udp_port()
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        sender.start()

        fcc = MockFCCServer(mcast_addr=MCAST_ADDR, protocol=protocol, send_unicast=False)
        fcc.start()
        sock = None
        try:
            sock = _open_stream(shared_r2h.port, _fcc_path(mcast_port, fcc))
            data = _read_stream(sock, lambda d: fcc.terminations_received > 0 and len(d) >= 4096)

            assert b" 200 " in data.split(b"\r\n", 1)[0], data[:120]
            assert len(data) >= 4096, "Expected multicast fallback to deliver data"
            assert fcc.requests_received >= 1
            assert fcc.terminations_received >= 1, "Expected termination while the client is still connected"
            assert "accepted the request but no unicast arrived within 80 ms" in shared_r2h.read_log()
        finally:
            if sock is not None:
                sock.close()
            fcc.stop()
            sender.stop()

    def test_fcc_multicast_join_failure_closes_stream(self, r2h_binary):
        """A fallback that cannot join multicast fails the request instead of hanging."""
        r2h = _start_r2h(r2h_binary, "-r", "r2hnoif0")
        try:
            assert r2h.port is not None
            dead_fcc_port = find_free_udp_port()
            started = time.monotonic()
            status, _, _ = stream_get(
                "127.0.0.1",
                r2h.port,
                f"/rtp/{MCAST_ADDR}:{find_free_udp_port()}?fcc=127.0.0.1:{dead_fcc_port}",
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 503
            assert time.monotonic() - started < 3.0
        finally:
            r2h.stop()

    def test_fcc_init_failure_falls_back_to_multicast(self, r2h_binary):
        """If the FCC socket cannot be bound, the request is served from multicast."""
        mcast_port = find_free_udp_port()
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        fcc = MockFCCServer(mcast_addr=MCAST_ADDR, protocol="telecom")
        busy = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        busy.bind(("0.0.0.0", find_free_udp_port()))
        r2h = None
        try:
            r2h = _start_r2h(r2h_binary, "-r", LOOPBACK_IF, "-P", str(busy.getsockname()[1]))
            assert r2h.port is not None
            sender.start()
            fcc.start()
            status, headers, body = stream_get(
                "127.0.0.1",
                r2h.port,
                _fcc_path(mcast_port, fcc),
                read_bytes=4096,
                timeout=_FCC_STREAM_TIMEOUT,
            )
            assert status == 200
            assert len(body) > 0, "Expected multicast fallback to deliver data"
            assert headers["r2h-upstream-protocol"] == "multicast"
            assert headers["r2h-fcc-status"] == "fallback"
            assert fcc.requests_received == 0
        finally:
            if r2h is not None:
                r2h.stop()
            fcc.stop()
            sender.stop()
            busy.close()

    @pytest.mark.parametrize("protocol", ["telecom", "huawei"])
    def test_fcc_releases_ports_after_switching_to_multicast(self, r2h_binary, protocol):
        """Once a viewer is on multicast, its FCC port can be reused by the next viewer."""
        mcast_port = find_free_udp_port()
        if protocol == "huawei":
            media_port, signal_port = find_free_udp_port_pair()
            port_range = f"{media_port}-{signal_port}"
        else:
            signal_port = find_free_udp_port()
            port_range = str(signal_port)
        sender = MulticastSender(addr=MCAST_ADDR, port=mcast_port, pps=200)
        fcc = MockFCCServer(mcast_addr=MCAST_ADDR, protocol=protocol, unicast_pps=300, sync_after=30)
        r2h = _start_r2h(r2h_binary, "-r", LOOPBACK_IF, "-P", port_range)
        sock = None
        try:
            assert r2h.port is not None
            sender.start()
            fcc.start()
            # Like a real FCC server, the unicast burst starts behind live multicast.
            time.sleep(0.3)
            path = _fcc_path(mcast_port, fcc)
            sock = _open_stream(r2h.port, path)
            _read_stream(sock, lambda _: "Reached termination sequence" in r2h.read_log())
            assert "Reached termination sequence" in r2h.read_log(), "First viewer never switched to multicast"
            first_viewer_requests = fcc.requests_received
            # Keep the first viewer connected on multicast past a few worker ticks.
            _read_stream(sock, lambda _: False, timeout=0.5)

            status, _, body = stream_get("127.0.0.1", r2h.port, path, read_bytes=4096, timeout=_FCC_STREAM_TIMEOUT)
            assert status == 200
            assert len(body) > 0
            assert fcc.requests_received > first_viewer_requests, "Second viewer could not bind the released FCC port"
            assert {addr[1] for addr in fcc.request_client_addrs} == {signal_port}
        finally:
            if sock is not None:
                sock.close()
            r2h.stop()
            fcc.stop()
            sender.stop()

    def test_fcc_head_returns_static_metadata_without_request(self, shared_r2h):
        mcast_port = find_free_udp_port()
        fcc = MockFCCServer(mcast_addr=MCAST_ADDR, protocol="huawei", sync_after=0)
        fcc.start()
        try:
            status, headers, body = http_request(
                "127.0.0.1",
                shared_r2h.port,
                "HEAD",
                f"/rtp/{MCAST_ADDR}:{mcast_port}?fcc=127.0.0.1:{fcc.port}&fcc-type=huawei",
                timeout=3.0,
            )
            assert status == 200
            assert body == b""
            assert get_header(headers, "R2H-Upstream-Protocol") == "multicast"
            assert get_header(headers, "R2H-FCC-Type") == "huawei"
            assert get_header(headers, "R2H-Upstream-Payload") == ""
            assert get_header(headers, "R2H-FCC-Status") == ""
            time.sleep(0.1)
            assert fcc.requests_received == 0
        finally:
            fcc.stop()

"""Reed-Solomon FEC recovery with parity mixed into the media port or on its own port."""

import http.client
import socket
import struct
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing

import pytest
from helpers import (
    LOOPBACK_IF,
    MCAST_ADDR,
    ZX_HEADER,
    R2HProcess,
    find_free_port,
    find_free_udp_port,
    make_fec_packets,
    make_rtp_packet,
)

pytestmark = pytest.mark.multicast

_WIDENED = "Window widened from 32 to 512 packets for FEC"


@pytest.fixture
def r2h(r2h_binary):
    """One worker, so that all clients of a test share one multicast source."""
    process = R2HProcess(
        r2h_binary,
        find_free_port(),
        extra_args=["-v", "4", "-w", "1", "-m", "10", "-r", LOOPBACK_IF],
    )
    process.start()
    yield process
    process.stop()


def _media_packet(seq: int, prefix: bytes = b"") -> bytes:
    """An RTP packet whose whole payload depends on its sequence number."""
    ts = b"\x47\x1f\xff\x10" + struct.pack("!H", seq & 0xFFFF) + bytes((seq * 31 + i) & 0xFF for i in range(182))
    return make_rtp_packet(seq, seq * 3600, payload=prefix + ts * 7)


def _wait_log(r2h, message: str, count: int = 1) -> None:
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        if r2h.read_log().count(message) >= count:
            return
        time.sleep(0.02)
    pytest.fail(f"Missing {count} occurrences of {message!r}:\n{r2h.read_log()}")


def _check_streams(r2h, path: str, clients: int, datagrams: list[tuple[int, bytes]], expected: bytes) -> None:
    """Send (port, packet) datagrams and require exactly *expected* from every client."""

    def receive(connection: http.client.HTTPConnection) -> bytes:
        with closing(connection.getresponse()) as response:
            assert response.status == 200
            return response.read(len(expected))

    with ExitStack() as stack:
        upstream = stack.enter_context(closing(socket.socket(socket.AF_INET, socket.SOCK_DGRAM)))
        upstream.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
        upstream.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
        pool = stack.enter_context(ThreadPoolExecutor(clients))
        futures = []
        for _ in range(clients):
            connection = stack.enter_context(closing(http.client.HTTPConnection("127.0.0.1", r2h.port, timeout=20)))
            connection.request("GET", path)
            futures.append(pool.submit(receive, connection))
        _wait_log(r2h, "Multicast: Subscriber attached", count=clients)

        start = time.monotonic()
        for i, (port, packet) in enumerate(datagrams):
            upstream.sendto(packet, (MCAST_ADDR, port))
            time.sleep(max(0, start + (i + 1) * 0.0012 - time.monotonic()))

        for future in futures:
            body = future.result()
            if body != expected:
                position = next((i for i, (a, b) in enumerate(zip(body, expected, strict=False)) if a != b), len(body))
                pytest.fail(
                    f"Received {len(body)}/{len(expected)} bytes, first difference in packet {position // 1316}\n"
                    + "\n".join(line for line in r2h.read_log().splitlines() if "Buffer" not in line)[-4000:]
                )


def _with_losses(
    port: int, fec_port: int, first_seq: int, k: int, m: int, groups: int, prefix: bytes = b""
) -> list[tuple[int, bytes]]:
    """Groups of media followed by parity; all but the first group lose *m* packets."""
    datagrams = []
    for group in range(groups):
        begin = first_seq + group * k
        packets = [_media_packet(begin + i, prefix) for i in range(k)]
        # Lose the ends of the group, a run in the middle and scattered packets in turn.
        lost = [{0, 1, k - 1}, set(range(k // 2, k // 2 + m)), set(range(5, k, k // m))][group % 3] if group else set()
        lost = set(sorted(lost)[:m])
        datagrams += [(port, packet) for i, packet in enumerate(packets) if i not in lost]
        datagrams += [(fec_port, packet) for packet in make_fec_packets(packets, m)]
    # Recovery of the last group is triggered by the media that follows it.
    return datagrams + [(port, _media_packet(first_seq + groups * k + i, prefix)) for i in range(20)]


@pytest.mark.parametrize("clients", [1, 2])
@pytest.mark.parametrize(("k", "m"), [(100, 5), (40, 3)])
def test_inband_fec_recovers_all_losses(r2h, clients, k, m):
    """Groups wider than the default window are repaired without a configured FEC port."""
    port = find_free_udp_port()
    first_seq = 65536 - 2 * k - 10
    datagrams = _with_losses(port, port, first_seq, k, m, groups=9)
    expected = b"".join(_media_packet(first_seq + i)[12:] for i in range(9 * k + 20))
    _check_streams(r2h, f"/rtp/{MCAST_ADDR}:{port}", clients, datagrams, expected)
    log = r2h.read_log()
    assert log.count(_WIDENED) == clients
    assert "): Lost" not in log


@pytest.mark.parametrize("clients", [1, 2])
def test_inband_fec_starting_midstream_keeps_the_stream_intact(r2h, clients):
    """The switch from shared batches to private recovery happens while packets
    are out of order, and must not lose, repeat or reorder any."""
    port = find_free_udp_port()
    k, m, lead = 100, 5, 5500  # Batches are used after a 5 s startup phase.
    datagrams = [(port, _media_packet(seq)) for seq in range(lead)]
    losses = _with_losses(port, port, lead, k, m, groups=6)
    # Deliver the first group's packets 90-94 only after its parity, which leaves
    # a hole and packets behind it in the shared window during the switch.
    held = losses[90:95]
    datagrams += losses[:90] + losses[95 : k + m] + held + losses[k + m :]
    expected = b"".join(_media_packet(seq)[12:] for seq in range(lead + 6 * k + 20))
    _check_streams(r2h, f"/rtp/{MCAST_ADDR}:{port}", clients, datagrams, expected)
    log = r2h.read_log()
    assert log.count("Subscriber joined shared payload batches") == clients
    assert log.count("FEC found on the media port") == 1
    assert log.count(_WIDENED) == clients


def test_separate_fec_port_recovers_all_losses(r2h):
    port, fec_port = find_free_udp_port(), find_free_udp_port()
    datagrams = _with_losses(port, fec_port, 1000, 100, 5, groups=6)
    expected = b"".join(_media_packet(1000 + i)[12:] for i in range(620))
    _check_streams(r2h, f"/rtp/{MCAST_ADDR}:{port}?fec={fec_port}", 2, datagrams, expected)
    assert _WIDENED not in r2h.read_log()  # Already wide


def test_recovered_packets_have_no_zx_header(r2h):
    """Parity covers the ZTE private header, which is skipped after recovery."""
    port = find_free_udp_port()
    datagrams = _with_losses(port, port, 1000, 100, 5, groups=6, prefix=ZX_HEADER)
    expected = b"".join(_media_packet(1000 + i)[12:] for i in range(620))
    _check_streams(r2h, f"/rtp/{MCAST_ADDR}:{port}", 1, datagrams, expected)
    assert "): Lost" not in r2h.read_log()


def test_unprotected_loss_with_fec_port_does_not_replay(r2h):
    """Without parity a lost packet is skipped, not replaced by an older one."""
    port = find_free_udp_port()
    lost = 700
    datagrams = [(port, _media_packet(seq)) for seq in range(1600) if seq != lost]
    expected = b"".join(_media_packet(seq)[12:] for seq in range(1600) if seq != lost)
    _check_streams(r2h, f"/rtp/{MCAST_ADDR}:{port}?fec={find_free_udp_port()}", 1, datagrams, expected)
    assert f"Lost 1 packet (seq {lost})" in r2h.read_log()


def test_fec_payload_type_without_fec_keeps_the_small_window(r2h):
    """Payload type 127 alone does not prove FEC; losses are skipped quickly."""
    port = find_free_udp_port()
    lost = 200
    datagrams = [(port, _media_packet(seq)) for seq in range(300) if seq != lost]
    datagrams[100:100] = [(port, make_rtp_packet(seq, 0, payload_type=127, payload=b"\0" * 64)) for seq in range(3)]
    expected = b"".join(_media_packet(seq)[12:] for seq in range(300) if seq != lost)
    _check_streams(r2h, f"/rtp/{MCAST_ADDR}:{port}", 2, datagrams, expected)
    log = r2h.read_log()
    assert _WIDENED not in log
    assert "FEC: Activated" not in log
    assert "FEC found on the media port" not in log

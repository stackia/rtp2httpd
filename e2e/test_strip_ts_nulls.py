"""E2E tests for optional MPEG-TS PID 0x1FFF null-packet stripping."""

import http.client
import socket
import struct
import threading
import time
from contextlib import contextmanager
from itertools import pairwise

import pytest
from helpers import (
    LOOPBACK_IF,
    MCAST_ADDR,
    TS_NULL_PACKET,
    R2HProcess,
    build_config,
    find_free_port,
    find_free_udp_port,
    make_rtp_packet,
    stream_get,
)

pytestmark = pytest.mark.multicast

_STREAM_TIMEOUT = 10.0
_VIDEO_PID = 0x0100


def _make_video_ts(marker: int) -> bytes:
    """Create a 188-byte MPEG-TS packet with PID 0x0100 and a 2-byte big-endian marker."""
    return (
        bytes([0x47, (_VIDEO_PID >> 8) & 0x1F, _VIDEO_PID & 0xFF, 0x10])
        + struct.pack("!H", marker & 0xFFFF)
        + b"\xaa" * 182
    )


class _CustomMulticastSender:
    """Send custom RTP or raw UDP payloads to a multicast group on loopback."""

    def __init__(self, port: int, payload_factory, *, encapsulate_rtp: bool = True, pps: int = 300):
        self.port = port
        self._payload_factory = payload_factory
        self._encapsulate_rtp = encapsulate_rtp
        self._interval = 1.0 / pps
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        self._sock: socket.socket | None = None

    def start(self) -> None:
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        self._sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 1)
        self._sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
        self._sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
        self._thread = threading.Thread(target=self._loop, daemon=True)
        self._thread.start()

    def _loop(self) -> None:
        seq = 1
        assert self._sock is not None
        while not self._stop.is_set():
            payload = self._payload_factory(seq)
            datagram = (
                make_rtp_packet(seq=seq, timestamp=seq * 90, payload=payload) if self._encapsulate_rtp else payload
            )
            try:
                self._sock.sendto(datagram, (MCAST_ADDR, self.port))
            except OSError:
                break
            seq += 1
            time.sleep(self._interval)

    def stop(self) -> None:
        self._stop.set()
        if self._thread:
            self._thread.join(timeout=2.0)
        if self._sock:
            self._sock.close()


def _mixed_ts_payload(seq: int) -> bytes:
    """3 video packets (PID 0x0100) interleaved with 4 null packets (PID 0x1FFF)."""
    base = (seq - 1) * 3
    return (
        _make_video_ts(base)
        + TS_NULL_PACKET
        + _make_video_ts(base + 1)
        + TS_NULL_PACKET
        + TS_NULL_PACKET
        + _make_video_ts(base + 2)
        + TS_NULL_PACKET
    )


def _extract_pids_and_markers(data: bytes) -> tuple[list[int], list[int]]:
    n = (len(data) // 188) * 188
    assert n >= 188 * 12, f"Expected at least 12 TS packets, got {len(data)} bytes"
    pids: list[int] = []
    markers: list[int] = []
    for off in range(0, n, 188):
        assert data[off] == 0x47, f"Lost TS sync byte at offset {off}: 0x{data[off]:02x}"
        pid = ((data[off + 1] & 0x1F) << 8) | data[off + 2]
        pids.append(pid)
        if pid == _VIDEO_PID:
            markers.append(struct.unpack_from("!H", data, off + 4)[0])
    return pids, markers


@contextmanager
def _open_stream(r2h: R2HProcess, path: str):
    conn = http.client.HTTPConnection("127.0.0.1", r2h.port, timeout=_STREAM_TIMEOUT)
    resp = None
    try:
        conn.request("GET", path)
        resp = conn.getresponse()
        assert resp.status == 200, r2h.read_log()
        yield resp
    finally:
        if resp:
            resp.close()
        conn.close()


def test_default_keeps_ts_null_packets(r2h_binary):
    """By default (strip-ts-null-packets disabled), PID 0x1FFF packets are preserved."""
    port = find_free_port()
    r2h = R2HProcess(r2h_binary, port, extra_args=["-v", "3", "-w", "1", "-r", LOOPBACK_IF])
    r2h.start()
    mcast_port = find_free_udp_port()
    sender = _CustomMulticastSender(mcast_port, _mixed_ts_payload, pps=300)
    sender.start()
    try:
        status, _, body = stream_get(
            "127.0.0.1",
            port,
            f"/rtp/{MCAST_ADDR}:{mcast_port}",
            read_bytes=188 * 70,
            timeout=_STREAM_TIMEOUT,
        )
        assert status == 200
        pids, markers = _extract_pids_and_markers(body)
        assert 0x1FFF in pids, "Null packets should remain when strip-ts-null-packets is off"
        assert _VIDEO_PID in pids
        assert len(markers) > 0
    finally:
        sender.stop()
        r2h.stop()


def test_cli_flag_strips_null_packets_losslessly(r2h_binary):
    """--strip-ts-null-packets removes PID 0x1FFF while preserving non-null packets in exact order."""
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        extra_args=["-v", "3", "-w", "1", "-r", LOOPBACK_IF, "--strip-ts-null-packets"],
    )
    r2h.start()
    mcast_port = find_free_udp_port()
    sender = _CustomMulticastSender(mcast_port, _mixed_ts_payload, pps=300)
    sender.start()
    try:
        status, _, body = stream_get(
            "127.0.0.1",
            port,
            f"/rtp/{MCAST_ADDR}:{mcast_port}",
            read_bytes=188 * 60,
            timeout=_STREAM_TIMEOUT,
        )
        assert status == 200
        pids, markers = _extract_pids_and_markers(body)
        assert 0x1FFF not in pids, "All PID 0x1FFF null packets must be stripped"
        assert all(pid == _VIDEO_PID for pid in pids)
        for prev, curr in pairwise(markers):
            assert curr == (prev + 1) & 0xFFFF, f"Non-contiguous media marker: {prev} -> {curr}"
    finally:
        sender.stop()
        r2h.stop()


def test_config_file_strips_direct_mpegts_null_packets(r2h_binary):
    """strip-ts-null-packets = yes in rtp2httpd.conf strips null packets on raw UDP TS streams."""
    port = find_free_port()
    config_content = build_config(
        port,
        global_lines=[
            "workers = 1",
            f"upstream-interface-multicast = {LOOPBACK_IF}",
            "strip-ts-null-packets = yes",
        ],
    )
    r2h = R2HProcess(r2h_binary, port, config_content=config_content)
    r2h.start()
    mcast_port = find_free_udp_port()
    sender = _CustomMulticastSender(mcast_port, _mixed_ts_payload, encapsulate_rtp=False, pps=300)
    sender.start()
    try:
        status, _, body = stream_get(
            "127.0.0.1",
            port,
            f"/rtp/{MCAST_ADDR}:{mcast_port}",
            read_bytes=188 * 60,
            timeout=_STREAM_TIMEOUT,
        )
        assert status == 200
        pids, markers = _extract_pids_and_markers(body)
        assert 0x1FFF not in pids
        assert all(pid == _VIDEO_PID for pid in pids)
        for prev, curr in pairwise(markers):
            assert curr == (prev + 1) & 0xFFFF
    finally:
        sender.stop()
        r2h.stop()


def test_shared_multicast_batch_strips_null_packets_for_multiple_clients(r2h_binary):
    """Concurrent clients on a shared multicast batch both receive lossless null-stripped TS."""
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        extra_args=["-v", "4", "-w", "1", "-m", "20", "-r", LOOPBACK_IF, "--strip-ts-null-packets"],
    )
    r2h.start()
    mcast_port = find_free_udp_port()
    sender = _CustomMulticastSender(mcast_port, _mixed_ts_payload, pps=500)
    sender.start()
    path = f"/rtp/{MCAST_ADDR}:{mcast_port}"
    try:
        with _open_stream(r2h, path) as first:
            first_head = first.read(188 * 48)
            assert len(first_head) == 188 * 48
            with _open_stream(r2h, path) as second:
                data_a = first.read(188 * 90)
                data_b = second.read(188 * 90)
                for chunk in (first_head, data_a, data_b):
                    pids, markers = _extract_pids_and_markers(chunk)
                    assert 0x1FFF not in pids
                    assert all(pid == _VIDEO_PID for pid in pids)
                    for prev, curr in pairwise(markers):
                        assert curr == (prev + 1) & 0xFFFF
    finally:
        sender.stop()
        r2h.stop()


def test_non_ts_rtp_payload_passes_through_unmodified(r2h_binary):
    """Non-MPEG-TS RTP payloads must pass through untouched even when stripping is enabled."""
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        extra_args=["-v", "3", "-w", "1", "-r", LOOPBACK_IF, "--strip-ts-null-packets"],
    )
    r2h.start()
    mcast_port = find_free_udp_port()
    marker_payload = b"NON_TS_PAYLOAD_" + b"\x47\x1f\xff\x10" + b"X" * 181  # 200 bytes (not a multiple of 188)
    sender = _CustomMulticastSender(mcast_port, lambda _seq: marker_payload, pps=200)
    sender.start()
    try:
        status, _, body = stream_get(
            "127.0.0.1",
            port,
            f"/rtp/{MCAST_ADDR}:{mcast_port}",
            read_bytes=len(marker_payload) * 4,
            timeout=_STREAM_TIMEOUT,
        )
        assert status == 200
        assert marker_payload in body
    finally:
        sender.stop()
        r2h.stop()

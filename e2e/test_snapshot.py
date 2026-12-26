"""Snapshot capture from an MPEG-TS key frame and delivery of the converted JPEG."""

import socket
import sys
import threading
import time

import pytest
from helpers import (
    LOOPBACK_IF,
    MCAST_ADDR,
    R2HProcess,
    build_config,
    find_free_port,
    find_free_udp_port,
    make_rtp_packet,
    run_native_test,
)

_VIDEO_PID = 0x100
_PMT_PID = 0x1000

# Stand-in for ffmpeg: checks the captured transport stream and writes the image
# to the descriptors named on the command line.
_FAKE_FFMPEG = """
import os, sys
source = int(sys.argv[sys.argv.index("-i") + 1].rsplit("/", 1)[1])
target = int(sys.argv[-1].rsplit("/", 1)[1])
data = os.read(source, 1 << 20)
pids = [int.from_bytes(data[i + 1 : i + 3], "big") & 0x1FFF for i in range(0, len(data), 188)]
assert pids == [0, {pmt}] + [{video}] * 4, pids
with open({image!r}, "rb") as image, os.fdopen(target, "wb") as out:
    out.write(image.read())
"""


def _ts(pid: int, payload: bytes, start: bool) -> bytes:
    header = bytes([0x47, (0x40 if start else 0) | pid >> 8, pid & 0xFF, 0x10])
    return (header + payload).ljust(188, b"\xff")


def _key_frame() -> list[bytes]:
    """TS packets for PAT, PMT, an H.264 key frame and other elementary data."""
    pat = b"\0" + bytes([0x00, 0xB0, 13, 0, 1, 0xC1, 0, 0, 0, 1, 0xE0 | _PMT_PID >> 8, _PMT_PID & 0xFF]) + b"\0" * 4
    pmt = b"\0" + bytes([0x02, 0xB0, 18, 0, 1, 0xC1, 0, 0]) + b"\0" * 14
    pes = b"\0\0\1\xe0\0\0\x80\0\0"
    return [
        _ts(0, pat, True),
        _ts(_PMT_PID, pmt, True),
        _ts(_VIDEO_PID, pes + b"\0\0\0\1\x67\x42\0\0\1\x65\x88", True),
        *[_ts(_VIDEO_PID, bytes([i]) * 184, False) for i in range(1, 4)],
        _ts(0x101, b"\0\0\1\xc0\0\0\x80\0\0", True),
    ]


@pytest.mark.multicast
@pytest.mark.parametrize("rtp", [True, False])
@pytest.mark.parametrize("request_line", ["?snapshot=1 HTTP/1.1", " HTTP/1.1\r\nAccept: image/jpeg"])
def test_slow_client_receives_only_the_jpeg(r2h_binary, tmp_path, request_line, rtp):
    """Sending may outlast the 2 s capture timeout, which must not add anything to the response."""
    image = bytes(range(256)) * 65536
    (tmp_path / "image").write_bytes(image)
    script = tmp_path / "ffmpeg.py"
    script.write_text(_FAKE_FFMPEG.format(pmt=_PMT_PID, video=_VIDEO_PID, image=str(tmp_path / "image")))

    port = find_free_port()
    mcast_port = find_free_udp_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=build_config(
            port,
            global_lines=[
                "video-snapshot = yes",
                f"ffmpeg-path = {sys.executable} {script}",
                f"upstream-interface = {LOOPBACK_IF}",
            ],
        ),
    )
    stop = threading.Event()

    def send() -> None:
        payload = b"".join(_key_frame())
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as upstream:
            upstream.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
            seq = 0
            while not stop.wait(0.01):
                packet = make_rtp_packet(seq, seq * 3600, payload=payload) if rtp else payload
                upstream.sendto(packet, (MCAST_ADDR, mcast_port))
                seq = (seq + 1) & 0xFFFF

    sender = threading.Thread(target=send)
    client = socket.socket()
    try:
        r2h.start()
        sender.start()
        client.settimeout(10)
        client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        client.connect(("127.0.0.1", port))
        client.sendall(f"GET /rtp/{MCAST_ADDR}:{mcast_port}{request_line}\r\nHost: localhost\r\n\r\n".encode())
        response = client.recv(4096)
        assert response.startswith(b"HTTP/1.1 200"), r2h.read_log()
        time.sleep(2.5)
        while chunk := client.recv(65536):
            response += chunk
        headers, body = response.split(b"\r\n\r\n", 1)
        assert b"Content-Type: image/jpeg" in headers
        assert f"Content-Length: {len(image)}".encode() in headers
        assert len(body) == len(image)
        assert body == image
        assert "Timeout waiting for I-frame" not in r2h.read_log()
    finally:
        stop.set()
        if sender.ident:
            sender.join()
        client.close()
        r2h.stop()


def test_failed_setup_does_not_close_foreign_descriptors(tmp_path):
    run_native_test(tmp_path, "snapshot_lifetime", ["src/snapshot.c"])

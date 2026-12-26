"""Reed-Solomon FEC encoder matching the parity IPTV platforms send next to RTP."""

from __future__ import annotations

import struct
from functools import cache

from .rtp import make_rtp_packet

FEC_PAYLOAD_TYPE = 127

# Generator rows 0 and 4 observed in captures for k=100, m=5. Rows 1-3 are
# row 0 with the columns of every group of four permuted by XOR.
_CAPTURED_ROW_0 = bytes.fromhex(
    "208589dfd065b2f444563f257351486275"
    "74917dfaaf259ddf9b94c75365a081de07"
    "f83f0994df5c7d3e24c5d47cf4fe717f2d"
    "46430e1038e6eb459025c20837e09eb784"
    "559850d0f11530dfa27c3bee6baac820ce"
    "f93826b780762fa5eb33131b1c1214"
)
_CAPTURED_ROW_4 = bytes.fromhex(
    "3c66a811ccfa416f0a2639f6a0ab978482"
    "69d443b9dc1dfeb0e24e6008832924dbd8"
    "ce128d994b3c8b140d4da460e047ebe870"
    "1720fd616545c2cc2fc7ceb5650d742632"
    "39763a5e2120b5d97559f5f23db4915023"
    "aa74f2ae940371cdf097a5f5e8c4d8"
)


def _gf_tables() -> tuple[list[int], list[int]]:
    """Powers and logarithms in GF(256) with x^8+x^4+x^3+x^2+1."""
    exp, log = [0] * 510, [0] * 256
    x = 1
    for i in range(255):
        exp[i] = exp[i + 255] = x
        log[x] = i
        x = (x << 1) ^ (0x11D if x & 0x80 else 0)
    return exp, log


_EXP, _LOG = _gf_tables()


def _mul(a: int, b: int) -> int:
    return _EXP[_LOG[a] + _LOG[b]] if a and b else 0


@cache
def _mul_table(factor: int) -> bytes:
    return bytes(_mul(factor, value) for value in range(256))


def _xor(a: bytes, b: bytes) -> bytes:
    return (int.from_bytes(a, "big") ^ int.from_bytes(b, "big")).to_bytes(len(a), "big")


def _scale(row: bytes, factor: int) -> bytes:
    return row.translate(_mul_table(factor))


@cache
def _generator(k: int, m: int) -> tuple[bytes, ...]:
    """The m parity rows of the systematic code."""
    if (k, m) == (100, 5):
        rows = [bytes(_CAPTURED_ROW_0[col ^ row] for col in range(k)) for row in range(4)]
        return (*rows, _CAPTURED_ROW_4)

    # Row i of the plain code is (g^i)^j. Eliminating the first k rows to the
    # identity turns the remaining m into parity rows: solve X * top = bottom by
    # reducing the columns of [top; bottom].
    columns = [bytes(_EXP[(row * col) % 255] for row in range(k + m)) for col in range(k)]
    for pivot in range(k):
        swap = next(col for col in range(pivot, k) if columns[col][pivot])
        columns[pivot], columns[swap] = columns[swap], columns[pivot]
        columns[pivot] = _scale(columns[pivot], _EXP[255 - _LOG[columns[pivot][pivot]]])
        for col in range(k):
            if col != pivot and columns[col][pivot]:
                columns[col] = _xor(columns[col], _scale(columns[pivot], columns[col][pivot]))
    return tuple(bytes(column[k + row] for column in columns) for row in range(m))


def make_fec_packets(rtp_packets: list[bytes], parity_count: int) -> list[bytes]:
    """Encode one group of complete, consecutive RTP packets into FEC packets."""
    size = max(len(packet) for packet in rtp_packets)
    first_seq = struct.unpack_from("!H", rtp_packets[0], 2)[0]
    last_seq = struct.unpack_from("!H", rtp_packets[-1], 2)[0]
    packets = []
    for index, row in enumerate(_generator(len(rtp_packets), parity_count)):
        parity = bytes(size)
        for factor, packet in zip(row, rtp_packets, strict=True):
            parity = _xor(parity, _scale(packet.ljust(size, b"\0"), factor))
        header = struct.pack("!HHBBHHH", first_seq, last_seq, parity_count, index, size, size, 0)
        packets.append(make_rtp_packet(index, 0, payload_type=FEC_PAYLOAD_TYPE, payload=header + parity))
    return packets

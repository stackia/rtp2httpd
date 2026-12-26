"""Check the RTP reorder window and FEC recovery against production C code."""

from helpers import run_native_test


def test_rtp_window(tmp_path):
    run_native_test(
        tmp_path,
        "rtp_window",
        ["src/rtp.c", "src/rtp_fec.c", "src/rs_fec.c", "src/buffer_pool.c", "src/send_queue.c"],
    )

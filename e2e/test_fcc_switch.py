"""Check when FCC switches from unicast to multicast, with a clock the test controls."""

from helpers import run_native_test


def test_fcc_switch(tmp_path):
    run_native_test(
        tmp_path,
        "fcc_switch",
        [
            "src/fcc.c",
            "src/rtp.c",
            "src/rtp_reorder.c",
            "src/rtp_fec.c",
            "src/rs_fec.c",
            "src/buffer_pool.c",
            "src/send_queue.c",
        ],
    )

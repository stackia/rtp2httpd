"""Check framing, limits and timeouts of the UPnP HTTP client against production C code."""

import sys

from helpers import run_native_test


def test_upnp_client(tmp_path):
    run_native_test(
        tmp_path,
        "upnp_client",
        [
            "src/upnp_client.c",
            "src/http_headers.c",
            "src/http_chunked_decoder.c",
            "src/poller_epoll.c" if sys.platform == "linux" else "src/poller_kqueue.c",
            "src/vendor/picohttpparser/picohttpparser.c",
        ],
    )

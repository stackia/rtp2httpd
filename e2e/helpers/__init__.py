"""
Shared helpers for rtp2httpd E2E tests.

Provides mock servers (RTSP TCP/UDP, HTTP upstream), multicast sender,
RTP packet crafting, and the R2HProcess wrapper.

Sub-modules:
    constants   - project paths and platform constants
    ports       - per-worker listen-port allocation and wait_for_port
    http        - HTTP client helpers (http_get, http_request, stream_get)
    rtp         - RTP packet crafting and MulticastSender
    rtp_fec     - Reed-Solomon FEC packets for groups of RTP packets
    r2h_process - R2HProcess server wrapper
    mock_rtsp   - MockRTSPServer / MockRTSPServerUDP
    mock_http   - MockHTTPUpstream
    upnp        - UPnP control point: SSDP, SOAP and events
    mock_dmr    - MockDMR, a DLNA renderer that plays from the server
"""

# Re-export everything so ``from helpers import X`` keeps working.

from .config import build_config, build_single_service_config, write_temp_file
from .constants import (
    BINARY_PATH,
    FIXTURES_DIR,
    LOOPBACK_IF,
    MCAST_ADDR,
    PROJECT_ROOT,
)
from .http import (
    assert_etag_cache_behavior,
    assert_head_matches_get,
    extract_catchup_source,
    get_header,
    get_status_payload,
    get_upstream_path,
    http_get,
    http_request,
    raw_http_request,
    stream_get,
    unix_http_get,
    unix_http_request,
    wait_for_http_body,
    wait_for_status_payload,
)
from .mock_dmr import MockDMR
from .mock_fcc import MockFCCServer
from .mock_http import MockHTTPUpstream, MockHTTPUpstreamSilent
from .mock_rtsp import (
    MockRTSPServer,
    MockRTSPServerNoMedia,
    MockRTSPServerNoTeardownResponse,
    MockRTSPServerSilent,
    MockRTSPServerUDP,
    MockRTSPServerZTE,
)
from .mock_stun import MockSTUNServer
from .native import build_preload_env, run_native_test
from .ports import (
    find_free_port,
    find_free_udp_port,
    find_free_udp_port_pair,
    ipv6_loopback_available,
    wait_for_port,
    wait_for_unix_socket,
    worker_port_range,
)
from .r2h_process import R2HProcess, make_m3u_rtsp_config
from .rtp import TS_NULL_PACKET, ZX_HEADER, MulticastSender, make_rtp_packet
from .rtp_fec import make_fec_packets
from .upnp import (
    CONNECTION_MANAGER,
    CONTENT_DIRECTORY,
    MEDIA_SERVER,
    NAMESPACES,
    SSDP_ADDRESS,
    BrowseResult,
    EventReceiver,
    SOAPError,
    SSDPMessage,
    SSDPMonitor,
    UPnPDevice,
    http_exchange,
    is_container,
    read_upnp_request,
    soap_envelope,
    ssdp_search,
    ssdp_socket,
    subscribe,
    title,
    wait_until,
)

__all__ = [
    "BINARY_PATH",
    "CONNECTION_MANAGER",
    "CONTENT_DIRECTORY",
    "FIXTURES_DIR",
    "LOOPBACK_IF",
    "MCAST_ADDR",
    "MEDIA_SERVER",
    "NAMESPACES",
    "PROJECT_ROOT",
    "SSDP_ADDRESS",
    "TS_NULL_PACKET",
    "ZX_HEADER",
    "BrowseResult",
    "EventReceiver",
    "MockDMR",
    "MockFCCServer",
    "MockHTTPUpstream",
    "MockHTTPUpstreamSilent",
    "MockRTSPServer",
    "MockRTSPServerNoMedia",
    "MockRTSPServerNoTeardownResponse",
    "MockRTSPServerSilent",
    "MockRTSPServerUDP",
    "MockRTSPServerZTE",
    "MockSTUNServer",
    "MulticastSender",
    "R2HProcess",
    "SOAPError",
    "SSDPMessage",
    "SSDPMonitor",
    "UPnPDevice",
    "assert_etag_cache_behavior",
    "assert_head_matches_get",
    "build_config",
    "build_preload_env",
    "build_single_service_config",
    "extract_catchup_source",
    "find_free_port",
    "find_free_udp_port",
    "find_free_udp_port_pair",
    "get_header",
    "get_status_payload",
    "get_upstream_path",
    "http_exchange",
    "http_get",
    "http_request",
    "ipv6_loopback_available",
    "is_container",
    "make_fec_packets",
    "make_m3u_rtsp_config",
    "make_rtp_packet",
    "raw_http_request",
    "read_upnp_request",
    "run_native_test",
    "soap_envelope",
    "ssdp_search",
    "ssdp_socket",
    "stream_get",
    "subscribe",
    "title",
    "unix_http_get",
    "unix_http_request",
    "wait_for_http_body",
    "wait_for_port",
    "wait_for_status_payload",
    "wait_for_unix_socket",
    "wait_until",
    "worker_port_range",
    "write_temp_file",
]

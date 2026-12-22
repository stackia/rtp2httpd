"""
E2E tests for the r2h-seek-tz query parameter and the redirect seek-TZ marker.

r2h-seek-tz declares the time zone of zone-less seek times and overrides the
User-Agent TZ/ marker. When an HTTP proxy request has already resolved the
seek time zone, rewritten redirect Locations get r2h-seek-tz=UTC so the client's
follow-up request does not apply its User-Agent TZ/ a second time.
"""

import re
import time

import pytest
from helpers import (
    MockHTTPUpstream,
    MockRTSPServer,
    R2HProcess,
    find_free_port,
    get_upstream_path,
    http_get,
    make_m3u_rtsp_config,
    stream_get,
)

_TIMEOUT = 10.0
_STREAM_TIMEOUT = 20.0
_UA_CST = "TestPlayer/1.0 TZ/UTC+8"


@pytest.fixture(scope="module")
def shared_r2h(r2h_binary):
    """A single rtp2httpd instance shared by r2h-seek-tz tests."""
    port = find_free_port()
    r2h = R2HProcess(r2h_binary, port, extra_args=["-v", "4", "-m", "100"])
    r2h.start()
    yield r2h
    r2h.stop()


def _query_param(path, name):
    match = re.search(rf"[?&]{re.escape(name)}=([^&#]*)", path)
    assert match, f"Expected {name}= in {path}"
    return match.group(1)


def _get_location(hdrs):
    for k, v in hdrs.items():
        if k.lower() == "location":
            return str(v)
    return None


def _describe_uri(rtsp):
    reqs = [r for r in rtsp.requests_detailed if r["method"] == "DESCRIBE"]
    assert reqs, "Expected DESCRIBE request"
    return reqs[0]["uri"]


def _play_range(rtsp):
    reqs = [r for r in rtsp.requests_detailed if r["method"] == "PLAY"]
    assert reqs, "Expected PLAY request"
    return reqs[0]["headers"].get("Range")


def _fmt(ts, pattern="%Y%m%d%H%M%S"):
    return time.strftime(pattern, time.gmtime(ts))


def _rtsp_describe_for(r2h_port, rtsp, path, user_agent=None):
    headers = {"User-Agent": user_agent} if user_agent else None
    stream_get("127.0.0.1", r2h_port, path, read_bytes=4096, timeout=_STREAM_TIMEOUT, headers=headers)
    return _describe_uri(rtsp)


# ---------------------------------------------------------------------------
# r2h-seek-tz time-zone precedence
# ---------------------------------------------------------------------------


@pytest.mark.rtsp
class TestSeekTzRTSP:
    """r2h-seek-tz on RTSP passthrough and Range Seek paths."""

    @pytest.mark.parametrize(
        "seek_tz, user_agent, expected",
        [
            pytest.param("UTC%2B8", None, "20240101040000-20240101050000", id="explicit-plus-8-no-ua"),
            pytest.param("UTC", _UA_CST, "20240101120000-20240101130000", id="utc-overrides-ua"),
            pytest.param("UTC-5", _UA_CST, "20240101170000-20240101180000", id="minus-5-overrides-ua"),
            pytest.param("UTC+8", None, "20240101040000-20240101050000", id="literal-plus-accepted"),
            pytest.param("bogus", _UA_CST, "20240101040000-20240101050000", id="invalid-falls-back-to-ua"),
        ],
    )
    def test_seek_tz_precedence(self, shared_r2h, seek_tz, user_agent, expected):
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            path = f"/rtsp/127.0.0.1:{rtsp.port}/stream?playseek=20240101120000-20240101130000&r2h-seek-tz={seek_tz}"
            uri = _rtsp_describe_for(shared_r2h.port, rtsp, path, user_agent)
            assert _query_param(uri, "playseek") == expected
            assert "r2h-seek-tz" not in uri, f"r2h-seek-tz leaked upstream: {uri}"
        finally:
            rtsp.stop()

    def test_self_zoned_time_ignores_seek_tz(self, shared_r2h):
        """A GMT-suffixed time carries its own zone, so r2h-seek-tz is ignored."""
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            path = f"/rtsp/127.0.0.1:{rtsp.port}/stream?playseek=20240101120000GMT&r2h-seek-tz=UTC%2B8"
            uri = _rtsp_describe_for(shared_r2h.port, rtsp, path)
            assert _query_param(uri, "playseek") == "20240101120000GMT"
        finally:
            rtsp.stop()

    def test_seek_offset_still_applies(self, shared_r2h):
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            path = (
                f"/rtsp/127.0.0.1:{rtsp.port}/stream?playseek=20240101120000-20240101130000"
                "&r2h-seek-tz=UTC%2B8&r2h-seek-offset=60"
            )
            uri = _rtsp_describe_for(shared_r2h.port, rtsp, path, _UA_CST)
            assert _query_param(uri, "playseek") == "20240101040100-20240101050100"
        finally:
            rtsp.stop()

    def test_range_mode_inherits_seek_tz(self, shared_r2h):
        """range() without a TZ uses r2h-seek-tz instead of the User-Agent TZ/."""
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            start_ts = int(time.time()) - 1500
            cst = _fmt(start_ts + 8 * 3600)
            path = f"/rtsp/127.0.0.1:{rtsp.port}/stream?playseek={cst}&r2h-seek-mode=range(3600)&r2h-seek-tz=UTC%2B8"
            _rtsp_describe_for(shared_r2h.port, rtsp, path, "TestPlayer/1.0 TZ/UTC-5")
            assert _play_range(rtsp) == f"clock={_fmt(start_ts, '%Y%m%dT%H%M%SZ')}-"
        finally:
            rtsp.stop()

    def test_range_explicit_tz_beats_seek_tz(self, shared_r2h):
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            start_ts = int(time.time()) - 1500
            cst = _fmt(start_ts + 8 * 3600)
            path = (
                f"/rtsp/127.0.0.1:{rtsp.port}/stream?playseek={cst}&r2h-seek-mode=range(UTC%2B8/3600)&r2h-seek-tz=UTC"
            )
            _rtsp_describe_for(shared_r2h.port, rtsp, path)
            assert _play_range(rtsp) == f"clock={_fmt(start_ts, '%Y%m%dT%H%M%SZ')}-"
        finally:
            rtsp.stop()


@pytest.mark.rtsp
class TestSeekTzConfiguredMerge:
    """Configured-service r2h-seek-tz is a fallback; the request value wins."""

    @pytest.mark.parametrize(
        "configured_tz, request_suffix, expected",
        [
            pytest.param("UTC%2B8", "", "20240101040000", id="configured-plus-8"),
            pytest.param("UTC-5", "", "20240101170000", id="configured-minus-5"),
            pytest.param("UTC%2B8", "&r2h-seek-tz=UTC", "20240101120000", id="request-overrides"),
        ],
    )
    def test_configured_seek_tz(self, r2h_binary, configured_tz, request_suffix, expected):
        r2h_port = find_free_port()
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            config = make_m3u_rtsp_config(r2h_port, rtsp.port, "SeekTz", f"?r2h-seek-tz={configured_tz}")
            r2h = R2HProcess(r2h_binary, r2h_port, config_content=config)
            r2h.start()
            try:
                uri = _rtsp_describe_for(r2h_port, rtsp, f"/SeekTz?playseek=20240101120000{request_suffix}")
                assert _query_param(uri, "playseek") == expected
                assert "r2h-seek-tz" not in uri, f"r2h-seek-tz leaked upstream: {uri}"
            finally:
                r2h.stop()
        finally:
            rtsp.stop()


@pytest.mark.http_proxy
class TestSeekTzHTTP:
    """r2h-seek-tz on the HTTP proxy path."""

    def test_query_append_uses_seek_tz(self, shared_r2h):
        upstream = MockHTTPUpstream(routes={"/catchup": {"status": 200, "body": b"ok"}})
        upstream.start()
        try:
            path = f"/http/127.0.0.1:{upstream.port}/catchup?playseek=20240101120000-20240101130000&r2h-seek-tz=UTC"
            status, _, _ = http_get(
                "127.0.0.1", shared_r2h.port, path, timeout=_TIMEOUT, headers={"User-Agent": _UA_CST}
            )
            assert status == 200
            upstream_path = get_upstream_path(upstream)
            assert _query_param(upstream_path, "playseek") == "20240101120000-20240101130000"
            assert "r2h-seek-tz" not in upstream_path
        finally:
            upstream.stop()

    def test_local_template_uses_seek_tz_frame(self, shared_r2h):
        """Local-time placeholders render in the r2h-seek-tz frame; |UTC ones in UTC."""
        expected = "/p/20240101120000/20240101040000"
        upstream = MockHTTPUpstream(routes={expected: {"status": 200, "body": b"ok"}})
        upstream.start()
        try:
            path = (
                f"/http/127.0.0.1:{upstream.port}/p/${{(b)yyyyMMddHHmmss}}/${{(b)yyyyMMddHHmmss|UTC}}"
                "?playseek=20240101120000&r2h-seek-tz=UTC%2B8"
            )
            status, _, _ = http_get(
                "127.0.0.1",
                shared_r2h.port,
                path,
                timeout=_TIMEOUT,
                headers={"User-Agent": "TestPlayer/1.0 TZ/UTC-5"},
            )
            assert status == 200
            assert get_upstream_path(upstream) == expected
        finally:
            upstream.stop()


# ---------------------------------------------------------------------------
# Redirect Location seek-TZ marker
# ---------------------------------------------------------------------------


def _redirect_location(r2h_port, location, request_query, user_agent=None):
    """Proxy a request to an upstream that 302s to `location`; return
    (rewritten Location, path the upstream received)."""
    upstream = MockHTTPUpstream(routes={"/catchup": {"status": 302, "body": b"", "headers": {"Location": location}}})
    upstream.start()
    try:
        headers = {"User-Agent": user_agent} if user_agent else None
        status, hdrs, _ = http_get(
            "127.0.0.1",
            r2h_port,
            f"/http/127.0.0.1:{upstream.port}/catchup{request_query}",
            timeout=_TIMEOUT,
            headers=headers,
        )
        assert status == 302
        return _get_location(hdrs), get_upstream_path(upstream)
    finally:
        upstream.stop()


@pytest.mark.http_proxy
class TestRedirectSeekTzMarker:
    """Rewritten redirect Locations are marked UTC once the seek TZ is resolved."""

    def test_converted_seek_marks_rtsp_location(self, shared_r2h):
        location, upstream_path = _redirect_location(
            shared_r2h.port,
            "rtsp://10.0.0.1:554/catchup?Playseek=20261212001600-20261212015000",
            "?playseek=20261212081600-20261212095000",
            _UA_CST,
        )
        assert _query_param(upstream_path, "playseek") == "20261212001600-20261212015000"
        assert location == "/rtsp/10.0.0.1:554/catchup?Playseek=20261212001600-20261212015000&r2h-seek-tz=UTC"

    def test_converted_seek_marks_http_location(self, shared_r2h):
        location, _ = _redirect_location(
            shared_r2h.port,
            "http://10.0.0.1:8080/auth/play",
            "?playseek=20261212081600-20261212095000",
            _UA_CST,
        )
        assert location == "/http/10.0.0.1:8080/auth/play?r2h-seek-tz=UTC"

    def test_explicit_seek_tz_marks_location_for_chains(self, shared_r2h):
        """An explicit r2h-seek-tz (even UTC, which converts nothing) keeps the
        marker propagating down multi-hop redirect chains."""
        location, _ = _redirect_location(
            shared_r2h.port,
            "rtsp://10.0.0.1:554/catchup?playseek=20261212001600",
            "?playseek=20261212001600&r2h-seek-tz=UTC",
            _UA_CST,
        )
        assert location == "/rtsp/10.0.0.1:554/catchup?playseek=20261212001600&r2h-seek-tz=UTC"

    def test_marker_inserted_before_fragment(self, shared_r2h):
        location, _ = _redirect_location(
            shared_r2h.port,
            "rtsp://10.0.0.1:554/catchup?auth=1#frag",
            "?playseek=20261212081600",
            _UA_CST,
        )
        assert location == "/rtsp/10.0.0.1:554/catchup?auth=1&r2h-seek-tz=UTC#frag"

    @pytest.mark.parametrize(
        "request_query, user_agent",
        [
            pytest.param("?ch=6&start=20261212081600", _UA_CST, id="no-recognized-seek"),
            pytest.param("?playseek=20261212081600", "TestPlayer/1.0", id="no-ua-tz"),
            pytest.param("?playseek=20261212081600", "TestPlayer/1.0 TZ/UTC", id="ua-tz-zero"),
            pytest.param("?playseek=20261212001600GMT", _UA_CST, id="self-zoned-seek"),
            pytest.param("?playseek=1765498560", _UA_CST, id="unix-timestamp"),
        ],
    )
    def test_unresolved_seek_tz_leaves_location_unmarked(self, shared_r2h, request_query, user_agent):
        location, _ = _redirect_location(
            shared_r2h.port, "rtsp://10.0.0.1:554/catchup?playseek=20261212081600", request_query, user_agent
        )
        assert location == "/rtsp/10.0.0.1:554/catchup?playseek=20261212081600"

    @pytest.mark.parametrize(
        "upstream_location, expected",
        [
            pytest.param(
                "rtsp://10.0.0.1:554/c?playseek=20261212081600&r2h-seek-tz=UTC%2B8",
                "/rtsp/10.0.0.1:554/c?playseek=20261212081600&r2h-seek-tz=UTC%2B8",
                id="existing-seek-tz-kept",
            ),
            pytest.param(
                "/rtsp/10.0.0.1:554/c?playseek=20261212001600",
                "/rtsp/10.0.0.1:554/c?playseek=20261212001600",
                id="root-relative-unchanged",
            ),
            pytest.param("rtp://239.0.0.1:1234", "/rtp/239.0.0.1:1234", id="rtp-unmarked"),
            pytest.param("https://cdn.example.com/a.m3u8", "https://cdn.example.com/a.m3u8", id="https-unchanged"),
        ],
    )
    def test_location_kinds_not_marked(self, shared_r2h, upstream_location, expected):
        location, _ = _redirect_location(shared_r2h.port, upstream_location, "?playseek=20261212081600", _UA_CST)
        assert location == expected

    @pytest.mark.rtsp
    def test_followed_redirect_keeps_utc_playseek(self, shared_r2h):
        """Issue #830: a player with TZ/UTC+8 follows the rewritten Location; the
        operator RTSP server must receive the UTC Playseek the catchup service
        returned, not one shifted by another 8 hours."""
        rtsp = MockRTSPServer(num_packets=500)
        rtsp.start()
        try:
            location, _ = _redirect_location(
                shared_r2h.port,
                f"rtsp://127.0.0.1:{rtsp.port}/catchup?Playseek=20261212001600-20261212015000",
                "?playseek=20261212081600-20261212095000",
                _UA_CST,
            )
            assert location is not None
            uri = _rtsp_describe_for(shared_r2h.port, rtsp, location, _UA_CST)
            assert _query_param(uri, "Playseek") == "20261212001600-20261212015000"
            assert "r2h-seek-tz" not in uri
        finally:
            rtsp.stop()

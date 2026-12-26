"""
E2E tests for r2h-token authentication.

Tests verify token validation via query parameter, cookie, and User-Agent,
as well as rejection on mismatch or absence.
"""

from urllib.parse import quote

import pytest
from helpers import (
    MockHTTPUpstream,
    R2HProcess,
    find_free_port,
    get_header,
    http_get,
    raw_http_request,
)

SECRET = "semi;and&tilde~dollar$token"
SECRET_ENCODED = quote(SECRET, safe="")


# ---------------------------------------------------------------------------
# Module-scoped shared fixtures
# ---------------------------------------------------------------------------


@pytest.fixture(scope="module")
def token_r2h(r2h_binary):
    """A single rtp2httpd instance with -T token for auth tests."""
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        extra_args=["-v", "4", "-m", "100", "-T", SECRET],
    )
    r2h.start()
    yield r2h
    r2h.stop()


# ---------------------------------------------------------------------------
# No auth configured
# ---------------------------------------------------------------------------


class TestNoAuth:
    """Without -T, all endpoints should be accessible."""

    def test_status_without_token(self, r2h_binary):
        port = find_free_port()
        r2h = R2HProcess(r2h_binary, port, extra_args=["-v", "4", "-m", "100"])
        try:
            r2h.start()
            status, _, _ = http_get("127.0.0.1", port, "/status")
            assert status == 200
        finally:
            r2h.stop()


# ---------------------------------------------------------------------------
# Token required
# ---------------------------------------------------------------------------


class TestAuthRequired:
    """With -T, requests without a valid token should be rejected."""

    def test_missing_token_401(self, token_r2h):
        status, _, _ = http_get("127.0.0.1", token_r2h.port, "/status")
        assert status == 401

    def test_wrong_token_401(self, token_r2h):
        status, _, _ = http_get(
            "127.0.0.1",
            token_r2h.port,
            "/status?r2h-token=wrong-token",
        )
        assert status == 401


# ---------------------------------------------------------------------------
# Query parameter auth
# ---------------------------------------------------------------------------


class TestAuthQueryParam:
    """Token provided via ?r2h-token=."""

    def test_valid_query_token(self, token_r2h):
        status, _, _ = http_get(
            "127.0.0.1",
            token_r2h.port,
            f"/status?r2h-token={SECRET_ENCODED}",
        )
        assert status == 200

    def test_query_token_sets_cookie(self, token_r2h):
        """Successful query-param auth should set an r2h-token cookie."""
        status, hdrs, _ = http_get(
            "127.0.0.1",
            token_r2h.port,
            f"/status?r2h-token={SECRET_ENCODED}",
        )
        assert status == 200
        set_cookie = hdrs.get("Set-Cookie", hdrs.get("set-cookie", ""))
        assert f"r2h-token={SECRET_ENCODED}" in set_cookie
        assert "%3B" in set_cookie
        assert "%26" in set_cookie
        assert "%24" in set_cookie
        assert "~" in set_cookie


# ---------------------------------------------------------------------------
# Cookie auth
# ---------------------------------------------------------------------------


class TestAuthCookie:
    """Token provided via Cookie header."""

    def test_valid_cookie(self, token_r2h):
        status, _, _ = http_get(
            "127.0.0.1",
            token_r2h.port,
            "/status",
            headers={"Cookie": f"r2h-token={SECRET_ENCODED}"},
        )
        assert status == 200

    def test_wrong_cookie_401(self, token_r2h):
        status, _, _ = http_get(
            "127.0.0.1",
            token_r2h.port,
            "/status",
            headers={"Cookie": "r2h-token=bad"},
        )
        assert status == 401


# ---------------------------------------------------------------------------
# User-Agent auth (R2HTOKEN/)
# ---------------------------------------------------------------------------


class TestAuthUserAgent:
    """Token embedded in User-Agent as R2HTOKEN/<token>."""

    def test_valid_user_agent_token(self, token_r2h):
        status, _, _ = http_get(
            "127.0.0.1",
            token_r2h.port,
            "/status",
            headers={"User-Agent": f"R2HTOKEN/{SECRET}"},
        )
        assert status == 200

    def test_wrong_user_agent_token_401(self, token_r2h):
        status, _, _ = http_get(
            "127.0.0.1",
            token_r2h.port,
            "/status",
            headers={"User-Agent": "R2HTOKEN/wrong"},
        )
        assert status == 401

    @pytest.mark.http_proxy
    @pytest.mark.parametrize(
        ("user_agent", "forwarded"),
        [
            (f"R2HTOKEN/{SECRET}", ""),
            (f"TestPlayer/1.0 R2HTOKEN/{SECRET}", "TestPlayer/1.0"),
        ],
    )
    def test_user_agent_token_not_forwarded_upstream(self, token_r2h, user_agent, forwarded):
        upstream = MockHTTPUpstream(routes={"/data": {"status": 200, "body": b"ok"}})
        upstream.start()
        try:
            status, _, body = http_get(
                "127.0.0.1",
                token_r2h.port,
                f"/http/127.0.0.1:{upstream.port}/data",
                headers={"User-Agent": user_agent},
            )
            assert status == 200
            assert body == b"ok"
            assert get_header(upstream.requests_log[0]["headers"], "User-Agent") == forwarded
        finally:
            upstream.stop()


# ---------------------------------------------------------------------------
# Long tokens
# ---------------------------------------------------------------------------


def test_long_token_cookie_keeps_stream_headers_terminated(r2h_binary):
    """The longest token, fully percent-encoded in Set-Cookie, next to every optional stream header."""
    token = "!" * 255
    origin = f"https://{'a' * 200}.example"
    port = find_free_port()
    r2h = R2HProcess(r2h_binary, port, extra_args=["-v", "4", "-T", token, "-O", origin])
    try:
        r2h.start()
        filename = quote("\u9891" * 55)
        status, headers, _ = raw_http_request(
            "127.0.0.1", port, "HEAD", f"/rtp/239.0.0.1:1234?r2h-filename={filename}&r2h-token={token}"
        )
        assert status == 200
        assert quote(token, safe="") in headers["set-cookie"]
        assert headers["access-control-allow-origin"] == origin
        assert filename in headers["content-disposition"]
        assert "r2h-upstream-protocol" in headers
        assert "R2H-FCC-Status" in headers["access-control-expose-headers"]
    finally:
        r2h.stop()


# ---------------------------------------------------------------------------
# Auth on M3U endpoint
# ---------------------------------------------------------------------------


class TestAuthM3U:
    """The playlist endpoint should also respect r2h-token."""

    def test_m3u_requires_token(self, r2h_binary):
        port = find_free_port()
        config = f"""\
[global]
verbosity = 4
r2h-token = {SECRET}

[bind]
* {port}

[services]
#EXTM3U
#EXTINF:-1,Secured Channel
rtp://239.0.0.1:1234
"""
        r2h = R2HProcess(r2h_binary, port, config_content=config)
        try:
            r2h.start()
            # Without token
            status_noauth, _, _ = http_get("127.0.0.1", port, "/playlist.m3u")
            assert status_noauth == 401

            # With valid token
            status_auth, _, body = http_get(
                "127.0.0.1",
                port,
                f"/playlist.m3u?r2h-token={SECRET_ENCODED}",
            )
            assert status_auth == 200
            assert b"Secured Channel" in body
        finally:
            r2h.stop()

    def test_m3u_token_in_transformed_urls(self, r2h_binary):
        """When r2h-token is configured, transformed M3U URLs should include it."""
        port = find_free_port()
        config = f"""\
[global]
verbosity = 4
r2h-token = {SECRET}

[bind]
* {port}

[services]
#EXTM3U
#EXTINF:-1,Token Channel
rtp://239.0.0.1:1234
"""
        r2h = R2HProcess(r2h_binary, port, config_content=config)
        try:
            r2h.start()
            status, _, body = http_get(
                "127.0.0.1",
                port,
                f"/playlist.m3u?r2h-token={SECRET_ENCODED}",
            )
            assert status == 200
            text = body.decode()
            # The rewritten URLs should contain the token
            assert "r2h-token=" in text
        finally:
            r2h.stop()

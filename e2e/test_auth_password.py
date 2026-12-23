"""
E2E tests for built-in username/password authentication (auth-mode / auth-users).

Covers session cookie login/logout, HTTP Basic, per-resource protection,
r2h-token coexistence, brute-force lockout and credential stripping when
proxying to upstream HTTP servers.
"""

import base64
import time
from urllib.parse import urlencode

import pytest
from helpers import (
    MockHTTPUpstream,
    R2HProcess,
    find_free_port,
    get_header,
    http_get,
    http_request,
)

# openssl passwd -6 -salt testsalt secret
ADMIN_HASH = "$6$testsalt$51yaaBMXXXt5vK522YOlIMZ267vqHtMIzc2klcsu3EEv/bkRDU9g3UmkypXf.NvlpPpIPK1nX5zdbCeJBiQbB/"
# openssl passwd -6 -salt othersalt otherpass
GUEST_HASH = "$6$othersalt$0uJfZ4M7IQsIqsGfd6pfJgIInm48Zs2.VzRLHr8jNBnHOc5PSUSMmsQQc2Swxw59/p6AmPZhZbwHdPoxDdgDq0"

INLINE_M3U = "#EXTM3U\n#EXTINF:-1,Auth Test\nrtp://239.0.0.1:1234\n"


def _write_users(path, lines=None):
    path.write_text("\n".join(lines or [f"admin:{ADMIN_HASH}", f"guest:{GUEST_HASH}"]) + "\n")
    return path


def _make_config(port, users_path, extra_lines=None):
    lines = [
        "[global]",
        "verbosity = 4",
        f"auth-users = {users_path.as_posix()}",
    ]
    if extra_lines is not None:
        lines.extend(extra_lines)
    lines.extend(["", "[bind]", f"127.0.0.1 {port}", "", "[services]", INLINE_M3U.rstrip()])
    return "\n".join(lines) + "\n"


def _basic_header(user, password):
    token = base64.b64encode(f"{user}:{password}".encode()).decode()
    return {"Authorization": f"Basic {token}"}


def _post_form(port, path, fields):
    return http_request(
        "127.0.0.1",
        port,
        "POST",
        path,
        headers={"Content-Type": "application/x-www-form-urlencoded"},
        body=urlencode(fields).encode(),
    )


def _login(port, user, password, next_path="/status"):
    return _post_form(port, "/login", {"username": user, "password": password, "next": next_path})


def _cookie_pair(headers):
    raw = get_header(headers, "Set-Cookie")
    assert "r2h_session=" in raw, f"missing session cookie in {raw!r}"
    return raw.split(";", 1)[0]


@pytest.fixture(scope="module")
def users_file(tmp_path_factory):
    return _write_users(tmp_path_factory.mktemp("auth_users") / "users.conf")


@pytest.fixture(scope="module")
def session_r2h(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(port, users_file, ["auth-mode = session", "auth-session-timeout = 3600"]),
    )
    r2h.start()
    yield r2h
    r2h.stop()


@pytest.fixture(scope="module")
def basic_r2h(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(r2h_binary, port, config_content=_make_config(port, users_file, ["auth-mode = basic"]))
    r2h.start()
    yield r2h
    r2h.stop()


# ---------------------------------------------------------------------------
# Session mode
# ---------------------------------------------------------------------------


class TestSessionMode:
    def test_unauthenticated_player_redirects_to_login(self, session_r2h):
        status, hdrs, _ = http_get("127.0.0.1", session_r2h.port, "/player")
        assert status == 302
        location = get_header(hdrs, "Location")
        assert location in ("/login?next=/player", "/login?next=%2Fplayer")

    def test_unauthenticated_stream_gets_basic_challenge(self, session_r2h):
        status, hdrs, _ = http_get("127.0.0.1", session_r2h.port, "/playlist.m3u")
        assert status == 401
        assert get_header(hdrs, "WWW-Authenticate").startswith("Basic")

    def test_login_page_is_public(self, session_r2h):
        status, _, body = http_get("127.0.0.1", session_r2h.port, "/login?next=%2Fplayer")
        assert status == 200
        assert b'name="username"' in body
        assert b'name="password"' in body
        assert b'value="/player"' in body

    def test_login_success_sets_cookie_and_grants_access(self, session_r2h):
        status, hdrs, _ = _login(session_r2h.port, "admin", "secret", "/player")
        assert status == 302
        assert get_header(hdrs, "Location") == "/player"
        set_cookie = get_header(hdrs, "Set-Cookie")
        assert "r2h_session=" in set_cookie
        assert "HttpOnly" in set_cookie
        assert "SameSite=Lax" in set_cookie
        assert "Path=/" in set_cookie
        assert "Max-Age=3600" in set_cookie

        cookie = _cookie_pair(hdrs)
        for path in ("/player", "/status", "/playlist.m3u", "/assets/icon-192.png", "/status.webmanifest"):
            status, _, _ = http_get("127.0.0.1", session_r2h.port, path, headers={"Cookie": cookie})
            assert status == 200, f"{path} should be accessible with a valid session"

    def test_login_without_next_redirects_to_status(self, session_r2h):
        status, hdrs, _ = _post_form(session_r2h.port, "/login", {"username": "admin", "password": "secret"})
        assert status == 302
        assert get_header(hdrs, "Location") == "/status"

    def test_login_rejects_open_redirects(self, session_r2h):
        for target in ("//evil.example/path", "https://evil.example/", "/\\evil.example"):
            status, hdrs, _ = _login(session_r2h.port, "admin", "secret", target)
            assert status == 302
            assert get_header(hdrs, "Location") == "/status"

    def test_second_user_can_login(self, session_r2h):
        status, hdrs, _ = _login(session_r2h.port, "guest", "otherpass")
        assert status == 302
        cookie = _cookie_pair(hdrs)
        status, _, _ = http_get("127.0.0.1", session_r2h.port, "/status", headers={"Cookie": cookie})
        assert status == 200

    def test_wrong_password_returns_401_and_no_cookie(self, session_r2h):
        status, hdrs, body = _login(session_r2h.port, "admin", "wrong-password")
        assert status == 401
        assert "r2h_session=" not in get_header(hdrs, "Set-Cookie")
        assert b"Invalid username or password" in body
        # Successful login clears the failure counter and keeps shared fixture usable.
        status, _, _ = _login(session_r2h.port, "admin", "secret")
        assert status == 302

    def test_basic_auth_also_works_in_session_mode(self, session_r2h):
        status, _, _ = http_get("127.0.0.1", session_r2h.port, "/status", headers=_basic_header("guest", "otherpass"))
        assert status == 200

    def test_tampered_cookie_is_rejected(self, session_r2h):
        _, hdrs, _ = _login(session_r2h.port, "admin", "secret")
        cookie = _cookie_pair(hdrs)
        name, value = cookie.split("=", 1)
        # Flip one hex character in the signature.
        tampered = value[:-1] + ("0" if value[-1] != "0" else "1")
        status, _, _ = http_get("127.0.0.1", session_r2h.port, "/status", headers={"Cookie": f"{name}={tampered}"})
        assert status == 302

    def test_forged_expiry_is_rejected(self, session_r2h):
        _, hdrs, _ = _login(session_r2h.port, "admin", "secret")
        value = _cookie_pair(hdrs).split("=", 1)[1]
        parts = value.split(".")
        parts[1] = str(int(parts[1]) + 3600)
        forged = ".".join(parts)
        status, _, _ = http_get("127.0.0.1", session_r2h.port, "/status", headers={"Cookie": f"r2h_session={forged}"})
        assert status == 302

    def test_logout_clears_cookie(self, session_r2h):
        _, hdrs, _ = _login(session_r2h.port, "admin", "secret")
        cookie = _cookie_pair(hdrs)
        status, hdrs, _ = http_get("127.0.0.1", session_r2h.port, "/logout", headers={"Cookie": cookie})
        assert status == 302
        assert get_header(hdrs, "Location") == "/login"
        set_cookie = get_header(hdrs, "Set-Cookie")
        assert set_cookie.startswith("r2h_session=;")
        assert "Max-Age=0" in set_cookie


def test_session_expires_after_timeout(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(port, users_file, ["auth-mode = session", "auth-session-timeout = 1"]),
    )
    try:
        r2h.start()
        status, hdrs, _ = _login(port, "admin", "secret")
        assert status == 302
        cookie = _cookie_pair(hdrs)
        status, _, _ = http_get("127.0.0.1", port, "/status", headers={"Cookie": cookie})
        assert status == 200
        time.sleep(1.5)
        status, _, _ = http_get("127.0.0.1", port, "/status", headers={"Cookie": cookie})
        assert status == 302
    finally:
        r2h.stop()


def test_session_mode_under_app_path_prefix(r2h_binary, users_file):
    prefix = "/app/rtp2httpd"
    port = find_free_port()
    config = _make_config(port, users_file, ["auth-mode = session", f"app-path-prefix = {prefix}"])
    r2h = R2HProcess(r2h_binary, port, config_content=config)
    try:
        r2h.start()
        status, hdrs, _ = http_get("127.0.0.1", port, f"{prefix}/player")
        assert status == 302
        assert get_header(hdrs, "Location") == f"{prefix}/login?next={prefix}/player"
        status, _, body = http_get("127.0.0.1", port, f"{prefix}/login")
        assert status == 200
        assert f'action="{prefix}/login"'.encode() in body
        status, hdrs, _ = _post_form(
            port, f"{prefix}/login", {"username": "admin", "password": "secret", "next": f"{prefix}/player"}
        )
        assert status == 302
        assert get_header(hdrs, "Location") == f"{prefix}/player"
        assert f"Path={prefix}" in get_header(hdrs, "Set-Cookie")
        cookie = _cookie_pair(hdrs)
        status, _, _ = http_get("127.0.0.1", port, f"{prefix}/status", headers={"Cookie": cookie})
        assert status == 200
        status, hdrs, _ = http_get("127.0.0.1", port, f"{prefix}/logout", headers={"Cookie": cookie})
        assert status == 302
        assert get_header(hdrs, "Location") == f"{prefix}/login"
    finally:
        r2h.stop()


# ---------------------------------------------------------------------------
# Basic mode
# ---------------------------------------------------------------------------


class TestBasicMode:
    def test_missing_credentials_returns_basic_challenge(self, basic_r2h):
        status, hdrs, _ = http_get("127.0.0.1", basic_r2h.port, "/status")
        assert status == 401
        assert get_header(hdrs, "WWW-Authenticate") == 'Basic realm="rtp2httpd", charset="UTF-8"'

    def test_valid_credentials(self, basic_r2h):
        for user, password in (("admin", "secret"), ("guest", "otherpass")):
            status, _, body = http_get(
                "127.0.0.1", basic_r2h.port, "/status", headers=_basic_header(user, password)
            )
            assert status == 200
            assert body

    def test_wrong_credentials(self, basic_r2h):
        headers = (
            _basic_header("admin", "wrong"),
            _basic_header("ghost", "secret"),
            {"Authorization": "Basic !!!"},
        )
        for header in headers:
            status, hdrs, _ = http_get("127.0.0.1", basic_r2h.port, "/status", headers=header)
            assert status == 401
            assert get_header(hdrs, "WWW-Authenticate").startswith("Basic")
        # Reset the shared fixture's failure counter.
        status, _, _ = http_get(
            "127.0.0.1", basic_r2h.port, "/status", headers=_basic_header("admin", "secret")
        )
        assert status == 200

    def test_login_route_not_exposed_in_basic_mode(self, basic_r2h):
        status, _, _ = http_get("127.0.0.1", basic_r2h.port, "/login")
        assert status == 401


def test_r2h_token_and_builtin_auth_coexist(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(
            port, users_file, ["auth-mode = basic", "r2h-token = legacy-secret"]
        ),
    )
    try:
        r2h.start()
        status, _, _ = http_get("127.0.0.1", port, "/status")
        assert status == 401
        status, _, _ = http_get("127.0.0.1", port, "/status?r2h-token=legacy-secret")
        assert status == 200
        status, _, _ = http_get("127.0.0.1", port, "/status", headers=_basic_header("admin", "secret"))
        assert status == 200
        status, _, _ = http_get(
            "127.0.0.1", port, "/status?r2h-token=wrong", headers=_basic_header("admin", "secret")
        )
        assert status == 200
        status, _, _ = http_get("127.0.0.1", port, "/status?r2h-token=legacy-secret")
        assert status == 200
    finally:
        r2h.stop()


# ---------------------------------------------------------------------------
# Per-resource protection
# ---------------------------------------------------------------------------


def test_auth_protect_only_selected_resources(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(port, users_file, ["auth-mode = session", "auth-protect = player,status"]),
    )
    try:
        r2h.start()
        status, hdrs, _ = http_get("127.0.0.1", port, "/player")
        assert status == 302
        assert get_header(hdrs, "Location").startswith("/login")
        status, hdrs, _ = http_get("127.0.0.1", port, "/status/api/log-level")
        assert status == 401
        # Resources outside auth-protect remain public.
        status, _, _ = http_get("127.0.0.1", port, "/playlist.m3u")
        assert status == 200
        status, _, _ = http_get("127.0.0.1", port, "/assets/icon-192.png")
        assert status == 200
        status, _, _ = http_get("127.0.0.1", port, "/epg.xml")
        assert status not in (401, 302)
    finally:
        r2h.stop()


def test_auth_protect_static_and_playlist(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(
            port, users_file, ["auth-mode = basic", "auth-protect = playlist,static"]
        ),
    )
    try:
        r2h.start()
        status, _, _ = http_get("127.0.0.1", port, "/assets/icon-192.png")
        assert status == 401
        status, _, _ = http_get("127.0.0.1", port, "/playlist.m3u")
        assert status == 401
        status, _, _ = http_get("127.0.0.1", port, "/player")
        assert status == 200
        status, _, _ = http_get(
            "127.0.0.1", port, "/assets/icon-192.png", headers=_basic_header("admin", "secret")
        )
        assert status == 200
        status, _, _ = http_get("127.0.0.1", port, "/playlist.m3u", headers=_basic_header("admin", "secret"))
        assert status == 200
    finally:
        r2h.stop()


def test_auth_protect_stream_blocks_unknown_service(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(port, users_file, ["auth-mode = basic", "auth-protect = stream"]),
    )
    try:
        r2h.start()
        status, _, _ = http_get("127.0.0.1", port, "/does-not-exist")
        # Gate runs before route matching, so protected stream namespace never reveals 404.
        assert status == 401
        status, _, _ = http_get("127.0.0.1", port, "/status")
        assert status == 200
    finally:
        r2h.stop()


# ---------------------------------------------------------------------------
# Brute-force protection
# ---------------------------------------------------------------------------


def test_login_lockout_after_repeated_failures(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary, port, config_content=_make_config(port, users_file, ["auth-mode = session"])
    )
    try:
        r2h.start()
        for _ in range(5):
            status, _, _ = _login(port, "admin", "wrong-password")
            assert status == 401
        # Even the correct password is rejected while the client IP is locked.
        status, hdrs, _ = _login(port, "admin", "secret")
        assert status == 429
        assert int(get_header(hdrs, "Retry-After")) > 0
        status, _, _ = http_get("127.0.0.1", port, "/status", headers=_basic_header("admin", "secret"))
        assert status == 429
        # The login page itself remains reachable.
        status, _, _ = http_get("127.0.0.1", port, "/login")
        assert status == 200
    finally:
        r2h.stop()


# ---------------------------------------------------------------------------
# Private/LAN bypass
# ---------------------------------------------------------------------------


def test_skip_private_allows_lan_peer_without_credentials(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(port, users_file, ["auth-mode = basic", "auth-skip-private = yes"]),
    )
    try:
        r2h.start()
        for path in ("/status", "/playlist.m3u", "/assets/icon-192.png"):
            status, _, _ = http_get("127.0.0.1", port, path)
            assert status == 200
        # Even invalid Basic credentials are ignored for a trusted LAN client.
        status, _, _ = http_get("127.0.0.1", port, "/status", headers=_basic_header("admin", "wrong"))
        assert status == 200
        # X-Forwarded-For is ignored unless xff is enabled: loopback peer still wins.
        status, _, _ = http_get("127.0.0.1", port, "/status", headers={"X-Forwarded-For": "8.8.8.8"})
        assert status == 200
    finally:
        r2h.stop()


def test_skip_private_uses_trusted_forwarded_addresses(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(
            port, users_file, ["auth-mode = basic", "auth-skip-private = yes", "xff = yes"]
        ),
    )
    lan_clients = (
        "127.0.0.1",
        "10.0.0.8",
        "172.16.5.4",
        "172.31.255.254",
        "192.168.1.5",
        "169.254.1.2",
        "100.64.1.2",
        "::1",
        "fd00::1",
        "fe80::1",
        "::ffff:192.168.1.5",
    )
    public_clients = (
        "8.8.8.8",
        "172.15.0.1",
        "172.32.0.1",
        "192.0.2.1",
        "100.128.0.1",
        "2001:4860:4860::8888",
        "not-an-ip",
    )
    try:
        r2h.start()
        for ip in lan_clients:
            status, _, _ = http_get("127.0.0.1", port, "/status", headers={"X-Forwarded-For": ip})
            assert status == 200, f"{ip} should skip authentication"
        # The first address in a proxy chain is the client; trailing proxy hops are ignored.
        status, _, _ = http_get(
            "127.0.0.1", port, "/status", headers={"X-Forwarded-For": "192.168.1.5, 10.0.0.1"}
        )
        assert status == 200
        for ip in public_clients:
            status, _, _ = http_get("127.0.0.1", port, "/status", headers={"X-Forwarded-For": ip})
            assert status == 401, f"{ip} must still require authentication"
        # Public clients can still authenticate normally.
        status, _, _ = http_get(
            "127.0.0.1",
            port,
            "/status",
            headers={"X-Forwarded-For": "8.8.8.8", **_basic_header("admin", "secret")},
        )
        assert status == 200
    finally:
        r2h.stop()


def test_skip_private_keeps_configured_token_required(r2h_binary, users_file):
    port = find_free_port()
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=_make_config(
            port,
            users_file,
            ["auth-mode = basic", "auth-skip-private = yes", "xff = yes", "r2h-token = legacy-secret"],
        ),
    )
    lan = {"X-Forwarded-For": "192.168.1.5"}
    public = {"X-Forwarded-For": "8.8.8.8"}
    try:
        r2h.start()
        # LAN skips password auth, but an explicitly configured token is still enforced.
        status, hdrs, _ = http_get("127.0.0.1", port, "/status", headers=lan)
        assert status == 401
        assert get_header(hdrs, "WWW-Authenticate") == "Bearer"
        status, _, _ = http_get("127.0.0.1", port, "/status?r2h-token=legacy-secret", headers=lan)
        assert status == 200
        # Valid credentials also satisfy the gate for LAN clients without a token.
        status, _, _ = http_get("127.0.0.1", port, "/status", headers={**lan, **_basic_header("admin", "secret")})
        assert status == 200
        # Public clients still need either a token or valid credentials.
        status, hdrs, _ = http_get("127.0.0.1", port, "/status", headers=public)
        assert status == 401
        assert get_header(hdrs, "WWW-Authenticate").startswith("Basic")
        status, _, _ = http_get("127.0.0.1", port, "/status?r2h-token=legacy-secret", headers=public)
        assert status == 200
        status, _, _ = http_get(
            "127.0.0.1", port, "/status", headers={**public, **_basic_header("admin", "secret")}
        )
        assert status == 200
    finally:
        r2h.stop()


def test_auth_cli_options(r2h_binary, users_file):
    port = find_free_port()
    base_config = f"[global]\nverbosity = 4\n\n[bind]\n127.0.0.1 {port}\n\n[services]\n{INLINE_M3U.rstrip()}\n"
    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=base_config,
        extra_args=[
            "--auth-mode",
            "basic",
            "--auth-users",
            users_file.as_posix(),
            "--auth-protect",
            "playlist",
        ],
    )
    try:
        r2h.start()
        status, _, _ = http_get("127.0.0.1", port, "/status")
        assert status == 200
        status, _, _ = http_get("127.0.0.1", port, "/playlist.m3u")
        assert status == 401
        status, _, _ = http_get("127.0.0.1", port, "/playlist.m3u", headers=_basic_header("admin", "secret"))
        assert status == 200
    finally:
        r2h.stop()

    r2h = R2HProcess(
        r2h_binary,
        port,
        config_content=base_config,
        extra_args=[
            "--auth-mode",
            "basic",
            "--auth-users",
            users_file.as_posix(),
            "--auth-protect",
            "playlist",
            "--auth-skip-private",
        ],
    )
    try:
        r2h.start()
        status, _, _ = http_get("127.0.0.1", port, "/playlist.m3u")
        assert status == 200
    finally:
        r2h.stop()


# ---------------------------------------------------------------------------
# Credential isolation when proxying
# ---------------------------------------------------------------------------


def test_proxy_strips_auth_credentials(r2h_binary, users_file):
    upstream = MockHTTPUpstream(
        routes={"/hello": {"status": 200, "body": b"ok", "headers": {"Content-Type": "text/plain"}}}
    )
    upstream.start()
    port = find_free_port()
    r2h = R2HProcess(r2h_binary, port, config_content=_make_config(port, users_file, ["auth-mode = basic"]))
    try:
        r2h.start()
        headers = _basic_header("admin", "secret")
        headers["Cookie"] = "r2h_session=leaked; other=keep"
        status, _, body = http_get(
            "127.0.0.1",
            port,
            f"/http/127.0.0.1:{upstream.port}/hello",
            headers=headers,
        )
        assert status == 200
        assert body == b"ok"
        assert upstream.requests_log, "expected upstream HTTP request"
        forwarded = {k.lower(): v for k, v in upstream.requests_log[0]["headers"].items()}
        assert "authorization" not in forwarded
        assert "r2h_session" not in forwarded.get("cookie", "")
        assert "other=keep" in forwarded.get("cookie", "")
    finally:
        r2h.stop()
        upstream.stop()


# ---------------------------------------------------------------------------
# Configuration robustness
# ---------------------------------------------------------------------------


def test_missing_users_file_fails_closed(r2h_binary, tmp_path):
    missing = tmp_path / "does-not-exist.users"
    port = find_free_port()
    r2h = R2HProcess(r2h_binary, port, config_content=_make_config(port, missing, ["auth-mode = basic"]))
    try:
        r2h.start()
        status, _, _ = http_get("127.0.0.1", port, "/status")
        assert status == 401
        status, _, _ = http_get("127.0.0.1", port, "/status", headers=_basic_header("admin", "secret"))
        assert status == 401
    finally:
        r2h.stop()


def test_plaintext_password_line_is_ignored(r2h_binary, tmp_path):
    users = _write_users(tmp_path / "users.conf", ["admin:secret"])
    port = find_free_port()
    r2h = R2HProcess(r2h_binary, port, config_content=_make_config(port, users, ["auth-mode = basic"]))
    try:
        r2h.start()
        status, _, _ = http_get("127.0.0.1", port, "/status", headers=_basic_header("admin", "secret"))
        assert status == 401
    finally:
        r2h.stop()

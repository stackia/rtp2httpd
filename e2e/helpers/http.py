"""HTTP client helpers for E2E tests."""

from __future__ import annotations

import http.client
import json
import re
import socket
import time


def get_status_payload(host: str, port: int, timeout: float = 3.0, status_path: str = "/status") -> dict | None:
    """Return the first JSON payload from the status SSE endpoint."""
    sock = socket.create_connection((host, port), timeout=timeout)
    data = b""
    try:
        request = "GET {}/sse HTTP/1.0\r\nHost: {}\r\n\r\n".format(status_path.rstrip("/"), host)
        sock.sendall(request.encode())
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            sock.settimeout(min(1.0, max(0.1, deadline - time.monotonic())))
            try:
                chunk = sock.recv(65536)
            except TimeoutError:
                continue
            if not chunk:
                break
            data += chunk
            for line in data.decode(errors="replace").splitlines():
                if line.startswith("data: {"):
                    return json.loads(line[len("data: ") :])
    finally:
        sock.close()
    return None


def wait_for_status_payload(
    host: str, port: int, predicate, timeout: float = 6.0, status_path: str = "/status"
) -> dict:
    """Poll status SSE until predicate(payload) succeeds."""
    deadline = time.monotonic() + timeout
    last_payload = None
    while time.monotonic() < deadline:
        try:
            last_payload = get_status_payload(
                host, port, timeout=min(2.0, max(0.2, deadline - time.monotonic())), status_path=status_path
            )
        except OSError, TimeoutError, json.JSONDecodeError:
            last_payload = None
        if last_payload is not None and predicate(last_payload):
            return last_payload
        time.sleep(0.05)
    raise AssertionError(f"Status predicate not satisfied; last payload: {last_payload!r}")


def http_get(
    host: str,
    port: int,
    path: str,
    timeout: float = 5.0,
    headers: dict | None = None,
) -> tuple[int, dict, bytes]:
    """Simple blocking HTTP GET.  Returns (status, headers_dict, body)."""
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        conn.request("GET", path, headers=headers or {})
        resp = conn.getresponse()
        body = resp.read()
        return resp.status, dict(resp.getheaders()), body
    finally:
        conn.close()


def wait_for_http_body(port: int, path: str, needle: bytes, timeout: float = 10.0) -> tuple[int, dict, bytes]:
    """Poll *path* until it returns 200 with *needle* in the body, for content that loads after startup."""
    deadline = time.monotonic() + timeout
    while True:
        status, headers, body = http_get("127.0.0.1", port, path)
        if status == 200 and needle in body:
            return status, headers, body
        assert time.monotonic() < deadline, f"{path} did not return {needle!r}: {status} {body[:200]!r}"
        time.sleep(0.05)


def http_request(
    host: str,
    port: int,
    method: str,
    path: str,
    timeout: float = 5.0,
    headers: dict | None = None,
    body: bytes | None = None,
) -> tuple[int, dict, bytes]:
    """Arbitrary HTTP request.  Returns (status, headers_dict, body)."""
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        conn.request(method, path, body=body, headers=headers or {})
        resp = conn.getresponse()
        rbody = resp.read()
        return resp.status, dict(resp.getheaders()), rbody
    finally:
        conn.close()


def get_header(headers: dict, name: str, default: str = "") -> str:
    """Return a response header by case-insensitive name."""
    wanted = name.lower()
    for key, value in headers.items():
        if key.lower() == wanted:
            return value
    return default


def assert_etag_cache_behavior(host: str, port: int, path: str) -> None:
    """Assert basic ETag and If-None-Match behavior for a stable endpoint."""
    status, hdrs, body = http_get(host, port, path)
    assert status == 200
    assert body
    etag = get_header(hdrs, "ETag")
    assert etag, "ETag header expected"

    status, _, body = http_get(host, port, path, headers={"If-None-Match": etag})
    assert status == 304
    assert len(body) == 0

    status, _, body = http_get(host, port, path, headers={"If-None-Match": '"wrong-etag"'})
    assert status == 200
    assert len(body) > 0

    _, h1, _ = http_get(host, port, path)
    _, h2, _ = http_get(host, port, path)
    e1 = get_header(h1, "ETag")
    e2 = get_header(h2, "ETag")
    assert e1 == e2 and e1 != ""


def get_upstream_path(upstream) -> str:
    """Return the full path from the first MockHTTPUpstream request."""
    assert len(upstream.requests_log) > 0, "Expected at least one request to upstream"
    return upstream.requests_log[0]["path"]


def _parse_raw_http_response(data: bytes, lower_header_names: bool = False) -> tuple[int, dict, bytes]:
    header_end = data.find(b"\r\n\r\n")
    if header_end < 0:
        return 0, {}, b""

    header_text = data[:header_end].decode(errors="replace")
    body = data[header_end + 4 :]
    parts = header_text.split("\r\n")
    status_line = parts[0].split()
    if len(status_line) < 2:
        return 0, {}, b""
    try:
        status_code = int(status_line[1])
    except ValueError:
        return 0, {}, b""

    hdrs: dict[str, str] = {}
    for line in parts[1:]:
        if ":" in line:
            k, v = line.split(":", 1)
            key = k.strip().lower() if lower_header_names else k.strip()
            hdrs[key] = v.strip()

    return status_code, hdrs, body


def raw_http_request(
    host: str,
    port: int,
    method: str,
    path: str,
    timeout: float = 5.0,
) -> tuple[int, dict, bytes]:
    """Send a request over a bare socket and return the response verbatim.

    Unlike ``http_request``, this does not use ``http.client``, which silently
    treats HEAD responses as bodiless.  Use it to assert that a HEAD response
    really carries no content (RFC 9110 9.3.2).
    """
    sock = socket.create_connection((host, port), timeout=timeout)
    try:
        sock.sendall((f"{method} {path} HTTP/1.1\r\nHost: {host}\r\n\r\n").encode())
        data = b""
        while True:
            try:
                chunk = sock.recv(4096)
            except TimeoutError:
                break
            if not chunk:
                break
            data += chunk
    finally:
        sock.close()

    return _parse_raw_http_response(data, lower_header_names=True)


def assert_head_matches_get(host: str, port: int, path: str) -> None:
    """Assert that HEAD returns the headers of GET, including Content-Length, but no content."""
    get_status, get_headers, get_body = raw_http_request(host, port, "GET", path)
    assert get_status == 200
    assert int(get_headers["content-length"]) == len(get_body) > 0

    head_status, head_headers, head_body = raw_http_request(host, port, "HEAD", path)
    assert head_status == 200
    assert head_headers == get_headers
    assert head_body == b""


def unix_http_request(
    socket_path: str,
    method: str,
    path: str,
    timeout: float = 5.0,
    headers: dict | None = None,
    body: bytes | None = None,
) -> tuple[int, dict, bytes]:
    """HTTP request over a Unix domain socket. Returns (status, headers, body)."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    try:
        sock.connect(socket_path)
        req_lines = [f"{method} {path} HTTP/1.0", "Host: localhost"]
        payload = body or b""
        for k, v in (headers or {}).items():
            req_lines.append(f"{k}: {v}")
        if payload:
            req_lines.append(f"Content-Length: {len(payload)}")
        req_lines.append("")
        req_lines.append("")
        sock.sendall("\r\n".join(req_lines).encode() + payload)

        data = b""
        while True:
            try:
                chunk = sock.recv(4096)
            except TimeoutError:
                break
            if not chunk:
                break
            data += chunk
        return _parse_raw_http_response(data)
    finally:
        sock.close()


def unix_http_get(
    socket_path: str,
    path: str,
    timeout: float = 5.0,
    headers: dict | None = None,
) -> tuple[int, dict, bytes]:
    """HTTP GET over a Unix domain socket. Returns (status, headers, body)."""
    return unix_http_request(socket_path, "GET", path, timeout=timeout, headers=headers)


def extract_catchup_source(playlist_text, channel_name):
    """Extract catchup-source URL from the EXTINF line for a channel.

    Returns ``(line, catchup_source_url)``.
    """
    for line in playlist_text.splitlines():
        if channel_name in line and "catchup-source=" in line:
            match = re.search(r'catchup-source="([^"]+)"', line)
            assert match, f"Expected catchup-source in line: {line}"
            return line, match.group(1)
    raise AssertionError(f"Expected catchup-source line for channel: {channel_name}")


def stream_get(
    host: str,
    port: int,
    path: str,
    read_bytes: int = 8192,
    timeout: float = 10.0,
    headers: dict | None = None,
) -> tuple[int, dict, bytes]:
    """HTTP GET that reads up to *read_bytes* from a streaming response.

    Uses HTTP/1.0 raw sockets with a short per-recv timeout so the loop
    keeps retrying until the overall *timeout* deadline expires.  This
    handles servers that take several seconds to produce the first byte
    (e.g. rtp2httpd RTSP proxy on macOS can take ~7 s for TCP interleaved
    transport setup).

    Returns ``(status, headers_dict, body_bytes)`` or ``(0, {}, b"")``
    on total failure.
    """
    try:
        sock = socket.create_connection((host, port), timeout=timeout)
    except TimeoutError, OSError:
        return 0, {}, b""
    try:
        host_hdr = f"[{host}]" if ":" in host and not host.startswith("[") else host
        req_lines = [f"GET {path} HTTP/1.0", f"Host: {host_hdr}"]
        for k, v in (headers or {}).items():
            req_lines.append(f"{k}: {v}")
        req_lines.append("")
        req_lines.append("")
        sock.sendall("\r\n".join(req_lines).encode())

        data = b""
        deadline = time.monotonic() + timeout
        target = read_bytes + 4096  # headroom for HTTP headers
        while len(data) < target:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            # Use short per-recv timeout so we keep retrying within deadline
            sock.settimeout(min(remaining, 1.0))
            try:
                chunk = sock.recv(4096)
            except TimeoutError:
                continue  # keep trying until deadline
            if not chunk:
                break
            data += chunk

        return _parse_raw_http_response(data, lower_header_names=True)
    except TimeoutError, OSError:
        return 0, {}, b""
    finally:
        sock.close()

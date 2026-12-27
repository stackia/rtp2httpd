"""
E2E tests for EPG (Electronic Program Guide) serving.

Tests cover:
- Uncompressed XML EPG via http://
- Gzipped XML EPG via http://
- /epg.xml and /epg.xml.gz endpoint routing logic
- ETag caching (304 Not Modified)
- M3U x-tvg-url rewriting (points to /epg.xml or /epg.xml.gz based on source)
- r2h-token propagation in EPG URLs within M3U
- 404 when no EPG is configured or when .gz is requested but source is plain XML
- file:// EPG loading (via auth fixture)

Four module-scoped rtp2httpd instances are used (one per distinct EPG config):
- no_epg_r2h:    no x-tvg-url configured
- plain_epg_r2h: uncompressed XML loaded from HTTP upstream
- gz_epg_r2h:    gzipped XML loaded from HTTP upstream
- auth_epg_r2h:  uncompressed XML loaded from file:// with r2h-token
"""

import gzip
import os
import time

import pytest
from helpers import (
    MockHTTPUpstream,
    R2HProcess,
    assert_etag_cache_behavior,
    assert_head_matches_get,
    find_free_port,
    http_get,
    wait_for_http_body,
    write_temp_file,
)

SAMPLE_EPG_XML = """\
<?xml version="1.0" encoding="UTF-8"?>
<tv generator-info-name="test">
  <channel id="CH1">
    <display-name>Channel 1</display-name>
  </channel>
  <programme start="20260101000000 +0000" stop="20260101010000 +0000" channel="CH1">
    <title>Test Programme</title>
  </programme>
</tv>
"""

SECRET = "s3cret-t0ken"


# ---------------------------------------------------------------------------
# Module-scoped shared fixtures (4 rtp2httpd instances)
# ---------------------------------------------------------------------------


@pytest.fixture(scope="module")
def no_epg_r2h(r2h_binary):
    """rtp2httpd with M3U but no x-tvg-url (no EPG)."""
    port = find_free_port()
    config = f"""\
[global]
verbosity = 4

[bind]
* {port}

[services]
#EXTM3U
#EXTINF:-1,Channel
rtp://239.0.0.1:1234
"""
    r2h = R2HProcess(r2h_binary, port, config_content=config)
    r2h.start()
    yield r2h
    r2h.stop()


@pytest.fixture(scope="module")
def plain_epg_r2h(r2h_binary):
    """rtp2httpd with uncompressed EPG loaded from HTTP upstream."""
    upstream = MockHTTPUpstream(
        routes={
            "/epg.xml": {
                "status": 200,
                "body": SAMPLE_EPG_XML,
                "headers": {"Content-Type": "application/xml"},
            },
        }
    )
    upstream.start()

    port = find_free_port()
    m3u_content = (
        f'#EXTM3U x-tvg-url="http://127.0.0.1:{upstream.port}/epg.xml"\n#EXTINF:-1,Channel\nrtp://239.0.0.1:1234\n'
    )
    upstream.routes["/m3u"] = {
        "status": 200,
        "body": m3u_content,
        "headers": {"Content-Type": "audio/x-mpegurl"},
    }
    r2h = R2HProcess(
        r2h_binary,
        port,
        extra_args=[
            "-v",
            "4",
            "-m",
            "100",
            "-M",
            f"http://127.0.0.1:{upstream.port}/m3u",
        ],
    )
    r2h.start()
    wait_for_http_body(port, "/epg.xml", b"Test Programme")
    yield r2h
    r2h.stop()
    upstream.stop()


@pytest.fixture(scope="module")
def gz_epg_r2h(r2h_binary):
    """rtp2httpd with gzipped EPG loaded from HTTP upstream."""
    gz_data = gzip.compress(SAMPLE_EPG_XML.encode())
    upstream = MockHTTPUpstream(
        routes={
            "/epg.xml.gz": {
                "status": 200,
                "body": gz_data,
                "headers": {"Content-Type": "application/gzip"},
            },
        }
    )
    upstream.start()

    port = find_free_port()
    m3u_content = (
        f'#EXTM3U x-tvg-url="http://127.0.0.1:{upstream.port}/epg.xml.gz"\n#EXTINF:-1,Channel\nrtp://239.0.0.1:1234\n'
    )
    upstream.routes["/m3u"] = {
        "status": 200,
        "body": m3u_content,
        "headers": {"Content-Type": "audio/x-mpegurl"},
    }
    r2h = R2HProcess(
        r2h_binary,
        port,
        extra_args=[
            "-v",
            "4",
            "-m",
            "100",
            "-M",
            f"http://127.0.0.1:{upstream.port}/m3u",
        ],
    )
    r2h.start()
    wait_for_http_body(port, "/epg.xml.gz", gz_data)
    yield r2h
    r2h.stop()
    upstream.stop()


@pytest.fixture(scope="module")
def auth_epg_r2h(r2h_binary):
    """rtp2httpd with uncompressed EPG from file:// and r2h-token."""
    epg_path = write_temp_file(SAMPLE_EPG_XML.encode(), suffix=".xml", prefix="r2h_epg_")
    port = find_free_port()
    config = f"""\
[global]
verbosity = 4
r2h-token = {SECRET}

[bind]
* {port}

[services]
#EXTM3U x-tvg-url="file://{epg_path}"
#EXTINF:-1,Channel
rtp://239.0.0.1:1234
"""
    r2h = R2HProcess(r2h_binary, port, config_content=config)
    r2h.start()
    wait_for_http_body(port, f"/epg.xml?r2h-token={SECRET}", b"Test Programme")
    yield r2h
    r2h.stop()
    os.unlink(epg_path)


# ---------------------------------------------------------------------------
# No EPG configured
# ---------------------------------------------------------------------------


class TestNoEPG:
    """Without x-tvg-url, /epg.xml and /epg.xml.gz should return 404."""

    def test_epg_xml_404(self, no_epg_r2h):
        status, _, _ = http_get("127.0.0.1", no_epg_r2h.port, "/epg.xml")
        assert status == 404

    def test_epg_xml_gz_404(self, no_epg_r2h):
        status, _, _ = http_get("127.0.0.1", no_epg_r2h.port, "/epg.xml.gz")
        assert status == 404


# ---------------------------------------------------------------------------
# Uncompressed EPG
# ---------------------------------------------------------------------------


class TestUncompressedEPG:
    """EPG loaded as plain XML (via HTTP upstream)."""

    def test_epg_xml_served(self, plain_epg_r2h):
        """GET /epg.xml should return plain XML content."""
        status, hdrs, body = http_get(
            "127.0.0.1",
            plain_epg_r2h.port,
            "/epg.xml",
        )
        assert status == 200
        ct = hdrs.get("Content-Type", "")
        assert "xml" in ct.lower()
        ce = hdrs.get("Content-Encoding", "")
        assert ce == "", "Plain XML should not have Content-Encoding"
        assert b"Test Programme" in body

    def test_epg_xml_gz_returns_404(self, plain_epg_r2h):
        """GET /epg.xml.gz should return 404 when source is not gzipped."""
        status, _, _ = http_get(
            "127.0.0.1",
            plain_epg_r2h.port,
            "/epg.xml.gz",
        )
        assert status == 404

    def test_m3u_tvg_url_points_to_epg_xml(self, plain_epg_r2h):
        """M3U x-tvg-url should be rewritten to /epg.xml for plain source."""
        status, _, body = http_get(
            "127.0.0.1",
            plain_epg_r2h.port,
            "/playlist.m3u",
        )
        text = body.decode()
        assert status == 200
        assert "epg.xml" in text
        assert "epg.xml.gz" not in text


# ---------------------------------------------------------------------------
# Gzipped EPG
# ---------------------------------------------------------------------------


class TestGzippedEPG:
    """EPG loaded as gzip-compressed data (via HTTP upstream)."""

    def test_epg_xml_served_with_content_encoding(self, gz_epg_r2h):
        """GET /epg.xml should return Content-Encoding: gzip."""
        status, hdrs, body = http_get(
            "127.0.0.1",
            gz_epg_r2h.port,
            "/epg.xml",
        )
        assert status == 200
        ct = hdrs.get("Content-Type", "")
        assert "xml" in ct.lower()
        ce = hdrs.get("Content-Encoding", "")
        assert "gzip" in ce.lower(), "Gzipped source served via /epg.xml should have Content-Encoding: gzip"
        decompressed = gzip.decompress(body)
        assert b"Test Programme" in decompressed

    def test_epg_xml_gz_served(self, gz_epg_r2h):
        """GET /epg.xml.gz should return raw gzip data as application/gzip."""
        status, hdrs, body = http_get(
            "127.0.0.1",
            gz_epg_r2h.port,
            "/epg.xml.gz",
        )
        assert status == 200
        ct = hdrs.get("Content-Type", "")
        assert "gzip" in ct.lower()
        ce = hdrs.get("Content-Encoding", "")
        assert "gzip" not in ce.lower(), "/epg.xml.gz should not add Content-Encoding: gzip"
        decompressed = gzip.decompress(body)
        assert b"Test Programme" in decompressed

    def test_m3u_tvg_url_points_to_epg_xml_gz(self, gz_epg_r2h):
        """M3U x-tvg-url should be rewritten to /epg.xml.gz for gzipped source."""
        status, _, body = http_get(
            "127.0.0.1",
            gz_epg_r2h.port,
            "/playlist.m3u",
        )
        text = body.decode()
        assert status == 200
        assert "epg.xml.gz" in text


# ---------------------------------------------------------------------------
# ETag caching (shares plain_epg_r2h)
# ---------------------------------------------------------------------------


class TestEPGHead:
    """HEAD carries the headers of GET without the EPG data."""

    def test_uncompressed(self, plain_epg_r2h):
        assert_head_matches_get("127.0.0.1", plain_epg_r2h.port, "/epg.xml")

    @pytest.mark.parametrize("path", ["/epg.xml", "/epg.xml.gz"])
    def test_gzipped(self, gz_epg_r2h, path):
        assert_head_matches_get("127.0.0.1", gz_epg_r2h.port, path)


class TestEPGETag:
    """ETag-based caching on EPG endpoints."""

    def test_etag_cache_behavior(self, plain_epg_r2h):
        """EPG endpoint should implement stable ETag cache semantics."""
        assert_etag_cache_behavior("127.0.0.1", plain_epg_r2h.port, "/epg.xml")


# ---------------------------------------------------------------------------
# r2h-token authentication (also tests file:// loading path)
# ---------------------------------------------------------------------------


class TestEPGAuth:
    """EPG endpoints should respect r2h-token authentication."""

    def test_epg_requires_token(self, auth_epg_r2h):
        """GET /epg.xml without token should return 401."""
        status, _, _ = http_get("127.0.0.1", auth_epg_r2h.port, "/epg.xml")
        assert status == 401

    def test_epg_with_valid_token(self, auth_epg_r2h):
        """GET /epg.xml with valid token should return 200."""
        status, _, body = http_get(
            "127.0.0.1",
            auth_epg_r2h.port,
            f"/epg.xml?r2h-token={SECRET}",
        )
        assert status == 200
        assert b"Test Programme" in body

    def test_m3u_tvg_url_includes_token(self, auth_epg_r2h):
        """M3U x-tvg-url should include r2h-token when auth is configured."""
        status, _, body = http_get(
            "127.0.0.1",
            auth_epg_r2h.port,
            f"/playlist.m3u?r2h-token={SECRET}",
        )
        assert status == 200
        text = body.decode()
        assert "x-tvg-url=" in text
        assert "r2h-token=" in text


# ---------------------------------------------------------------------------
# EPG URL named by the external M3U
# ---------------------------------------------------------------------------


class TestEPGURLSource:
    """Only playlists that are local files themselves may name a local EPG file."""

    @staticmethod
    def _start(r2h_binary, m3u_url):
        port = find_free_port()
        r2h = R2HProcess(r2h_binary, port, extra_args=["-v", "4", "-M", m3u_url], capture_log=True)
        r2h.start()
        return r2h, port

    @staticmethod
    def _wait_for_log(r2h, text):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and text not in r2h.read_log():
            time.sleep(0.05)
        assert text in r2h.read_log()

    @pytest.mark.parametrize("scheme", ["file://", "FILE://", "--output=", ""])
    def test_remote_playlist_is_limited_to_http(self, r2h_binary, scheme):
        epg_path = write_temp_file(SAMPLE_EPG_XML.encode(), suffix=".xml")
        upstream = MockHTTPUpstream(
            routes={"/m3u": {"body": f'#EXTM3U x-tvg-url="{scheme}{epg_path}"\n#EXTINF:-1,A\nrtp://239.0.0.1:1234\n'}}
        )
        upstream.start()
        r2h, port = self._start(r2h_binary, f"http://127.0.0.1:{upstream.port}/m3u")
        try:
            self._wait_for_log(r2h, "External M3U reloaded successfully")
            assert "Starting async EPG fetch" not in r2h.read_log()
            assert http_get("127.0.0.1", port, "/epg.xml")[0] == 404
            assert b"/A" in http_get("127.0.0.1", port, "/playlist.m3u")[2]
        finally:
            r2h.stop()
            upstream.stop()
            os.unlink(epg_path)

    def test_local_playlist_may_use_a_local_file(self, r2h_binary):
        epg_path = write_temp_file(SAMPLE_EPG_XML.encode(), suffix=".xml")
        m3u = f'#EXTM3U x-tvg-url="file://{epg_path}"\n#EXTINF:-1,A\nrtp://239.0.0.1:1234\n'
        m3u_path = write_temp_file(m3u.encode(), suffix=".m3u")
        r2h, port = self._start(r2h_binary, f"file://{m3u_path}")
        try:
            self._wait_for_log(r2h, "External M3U reloaded successfully")
            deadline = time.monotonic() + 5
            while (response := http_get("127.0.0.1", port, "/epg.xml"))[0] != 200 and time.monotonic() < deadline:
                time.sleep(0.05)
            assert response[0] == 200
            assert b"Test Programme" in response[2]
        finally:
            r2h.stop()
            os.unlink(m3u_path)
            os.unlink(epg_path)

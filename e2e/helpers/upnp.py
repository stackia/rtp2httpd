"""Mock UPnP control point: SSDP, SOAP and event subscriptions on loopback."""

from __future__ import annotations

import http.client
import re
import socket
import threading
import time
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urljoin, urlsplit
from xml.sax.saxutils import escape

from .ports import find_free_port

SSDP_ADDRESS = "239.255.255.250"
MEDIA_SERVER = "urn:schemas-upnp-org:device:MediaServer:1"
CONTENT_DIRECTORY = "urn:schemas-upnp-org:service:ContentDirectory:1"
CONNECTION_MANAGER = "urn:schemas-upnp-org:service:ConnectionManager:1"

NAMESPACES = {
    "s": "http://schemas.xmlsoap.org/soap/envelope/",
    "c": "urn:schemas-upnp-org:control-1-0",
    "d": "urn:schemas-upnp-org:device-1-0",
    "e": "urn:schemas-upnp-org:event-1-0",
    "didl": "urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/",
    "dc": "http://purl.org/dc/elements/1.1/",
    "upnp": "urn:schemas-upnp-org:metadata-1-0/upnp/",
}


@dataclass
class SSDPMessage:
    start_line: str
    headers: dict[str, str]
    source: tuple[str, int]

    @classmethod
    def parse(cls, data: bytes, source: tuple[str, int]) -> SSDPMessage:
        lines = data.decode().split("\r\n")
        headers = {}
        for line in lines[1:]:
            name, separator, value = line.partition(":")
            if separator:
                headers[name.strip().lower()] = value.strip()
        return cls(lines[0], headers, source)


def wait_until(condition, timeout: float = 8.0) -> None:
    deadline = time.monotonic() + timeout
    while not condition():
        assert time.monotonic() < deadline, "condition not met in time"
        time.sleep(0.05)


class SSDPMonitor:
    """Collects everything sent to the SSDP group on loopback."""

    def __init__(self, port: int):
        self.port = port
        self.messages: list[SSDPMessage] = []
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, "SO_REUSEPORT"):
            self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
        self._sock.bind((SSDP_ADDRESS, port))
        self._sock.setsockopt(
            socket.IPPROTO_IP,
            socket.IP_ADD_MEMBERSHIP,
            socket.inet_aton(SSDP_ADDRESS) + socket.inet_aton("127.0.0.1"),
        )
        self._sock.settimeout(0.1)
        self._running = True
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def _run(self) -> None:
        while self._running:
            try:
                data, source = self._sock.recvfrom(4096)
            except TimeoutError:
                continue
            except OSError:
                return
            self.messages.append(SSDPMessage.parse(data, source))

    def notifications(self, kind: str) -> list[SSDPMessage]:
        return [m for m in list(self.messages) if m.headers.get("nts") == kind]

    def wait_for(self, kind: str, count: int = 1, timeout: float = 5.0) -> list[SSDPMessage]:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            found = self.notifications(kind)
            if len(found) >= count:
                return found
            time.sleep(0.05)
        raise AssertionError(f"expected {count} {kind}, got {self.notifications(kind)}")

    def clear(self) -> None:
        self.messages.clear()

    def close(self) -> None:
        self._running = False
        self._thread.join(timeout=2)
        self._sock.close()


def ssdp_socket() -> socket.socket:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
    sock.bind(("127.0.0.1", 0))
    return sock


def ssdp_search(
    port: int,
    target: str,
    mx: int | None = 1,
    man: str | None = '"ssdp:discover"',
    wait: float = 1.3,
    repeat: int = 1,
) -> list[SSDPMessage]:
    """Send M-SEARCH and return every response within *wait* seconds."""
    lines = ["M-SEARCH * HTTP/1.1", f"HOST: {SSDP_ADDRESS}:{port}", f"ST: {target}"]
    if man is not None:
        lines.append(f"MAN: {man}")
    if mx is not None:
        lines.append(f"MX: {mx}")
    responses = []
    with ssdp_socket() as sock:
        for _ in range(repeat):
            sock.sendto(("\r\n".join(lines) + "\r\n\r\n").encode(), (SSDP_ADDRESS, port))
        deadline = time.monotonic() + wait
        while (remaining := deadline - time.monotonic()) > 0:
            sock.settimeout(remaining)
            try:
                data, source = sock.recvfrom(4096)
            except TimeoutError:
                break
            responses.append(SSDPMessage.parse(data, source))
    return responses


class SOAPError(Exception):
    def __init__(self, status: int, code: int, description: str):
        super().__init__(f"HTTP {status}, UPnP error {code}: {description}")
        self.status = status
        self.code = code
        self.description = description


@dataclass
class BrowseResult:
    objects: list[ET.Element]
    returned: int
    total: int
    update_id: int

    @property
    def titles(self) -> list[str]:
        return [title(o) for o in self.objects]


def title(element: ET.Element) -> str:
    return element.findtext("dc:title", namespaces=NAMESPACES) or ""


def is_container(element: ET.Element) -> bool:
    return element.tag == f"{{{NAMESPACES['didl']}}}container"


def soap_envelope(service: str, action: str, arguments: dict[str, object]) -> bytes:
    args = "".join(f"<{k}>{escape(str(v))}</{k}>" for k, v in arguments.items())
    return (
        f'<?xml version="1.0"?><s:Envelope xmlns:s="{NAMESPACES["s"]}">'
        f'<s:Body><u:{action} xmlns:u="{service}">{args}</u:{action}></s:Body></s:Envelope>'
    ).encode()


def http_exchange(
    method: str, url: str, body: bytes | None = None, headers: dict[str, str] | None = None, timeout: float = 5.0
) -> tuple[int, http.client.HTTPMessage, bytes]:
    """Like http_request(), but for a complete URL and any method."""
    parts = urlsplit(url)
    connection = http.client.HTTPConnection(parts.hostname or "", parts.port, timeout=timeout)
    try:
        path = parts.path + (f"?{parts.query}" if parts.query else "")
        connection.request(method, path, body=body, headers=headers or {})
        response = connection.getresponse()
        return response.status, response.headers, response.read()
    finally:
        connection.close()


@dataclass
class UPnPDevice:
    """A device known by the URL of its description."""

    location: str
    description: ET.Element = field(init=False)
    services: dict[str, dict[str, str]] = field(init=False)

    def __post_init__(self) -> None:
        status, _, body = http_exchange("GET", self.location)
        assert status == 200, body
        self.description = ET.fromstring(body)
        self.services = {}
        for service in self.description.iterfind(".//d:service", NAMESPACES):
            urls = {
                name: urljoin(self.location, service.findtext(f"d:{name}", namespaces=NAMESPACES) or "")
                for name in ("SCPDURL", "controlURL", "eventSubURL")
            }
            self.services[service.findtext("d:serviceType", namespaces=NAMESPACES) or ""] = urls

    def text(self, name: str) -> str:
        return self.description.findtext(f"d:device/d:{name}", namespaces=NAMESPACES) or ""

    def call(self, service: str, action: str, **arguments: object) -> dict[str, str]:
        status, _, body = http_exchange(
            "POST",
            self.services[service]["controlURL"],
            soap_envelope(service, action, arguments),
            {"Content-Type": 'text/xml; charset="utf-8"', "SOAPACTION": f'"{service}#{action}"'},
        )
        root = ET.fromstring(body)
        error = root.find(".//c:UPnPError", NAMESPACES)
        if error is not None:
            code = int(error.findtext("c:errorCode", namespaces=NAMESPACES) or 0)
            raise SOAPError(status, code, error.findtext("c:errorDescription", namespaces=NAMESPACES) or "")
        assert status == 200
        response = root.find(f"s:Body/{{{service}}}{action}Response", NAMESPACES)
        assert response is not None, body
        return {child.tag: child.text or "" for child in response}

    def browse(
        self, object_id: str = "0", metadata: bool = False, start: int = 0, count: int = 0, filter: str = "*"
    ) -> BrowseResult:
        result = self.call(
            CONTENT_DIRECTORY,
            "Browse",
            ObjectID=object_id,
            BrowseFlag="BrowseMetadata" if metadata else "BrowseDirectChildren",
            Filter=filter,
            StartingIndex=start,
            RequestedCount=count,
            SortCriteria="",
        )
        return self._objects(result)

    def search(
        self, criteria: str, container_id: str = "0", start: int = 0, count: int = 0, filter: str = "*"
    ) -> BrowseResult:
        result = self.call(
            CONTENT_DIRECTORY,
            "Search",
            ContainerID=container_id,
            SearchCriteria=criteria,
            Filter=filter,
            StartingIndex=start,
            RequestedCount=count,
            SortCriteria="",
        )
        return self._objects(result)

    @staticmethod
    def _objects(result: dict[str, str]) -> BrowseResult:
        objects = list(ET.fromstring(result["Result"]))
        assert len(objects) == int(result["NumberReturned"])
        return BrowseResult(objects, len(objects), int(result["TotalMatches"]), int(result["UpdateID"]))

    def browse_all(self, object_id: str = "0") -> list[ET.Element]:
        """Fetch page after page, as devices do."""
        objects: list[ET.Element] = []
        while True:
            page = self.browse(object_id, start=len(objects))
            objects += page.objects
            if len(objects) >= page.total:
                return objects
            assert page.returned > 0


class _UPnPBuilder(ET.TreeBuilder):
    def doctype(self, name: str, pubid: str | None, system: str | None) -> None:
        raise ET.ParseError("UPnP messages must not declare a DTD")


def read_upnp_request(handler: BaseHTTPRequestHandler) -> ET.Element | None:
    """Read a bounded SOAP or GENA request and reject DTDs before entity expansion."""
    try:
        size = int(handler.headers.get("Content-Length", "0"))
        if not 0 < size <= 65536:
            handler.send_error(400, "Invalid UPnP request size")
            return None
        parser = ET.XMLParser(target=_UPnPBuilder())
        parser.feed(handler.rfile.read(size))
        return parser.close()
    except ValueError, LookupError, ET.ParseError:
        handler.send_error(400, "Invalid UPnP request")
        return None


class EventReceiver:
    """HTTP server receiving GENA notifications."""

    def __init__(self, status: int = 200):
        self.status = status
        self.port = find_free_port()
        self.events: list[dict] = []
        receiver = self

        class Handler(BaseHTTPRequestHandler):
            def do_NOTIFY(self) -> None:
                root = read_upnp_request(self)
                if root is None:
                    return
                properties = {}
                for prop in root.iterfind("e:property", NAMESPACES):
                    for child in prop:
                        properties[child.tag] = child.text or ""
                receiver.events.append(
                    {
                        "path": self.path,
                        "sid": self.headers["SID"],
                        "seq": int(self.headers["SEQ"]),
                        "nt": self.headers["NT"],
                        "nts": self.headers["NTS"],
                        "properties": properties,
                    }
                )
                self.send_response(receiver.status)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def log_message(self, format: str, *args: object) -> None:
                pass

        self._server = ThreadingHTTPServer(("127.0.0.1", self.port), Handler)
        self._server.daemon_threads = True
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)
        self._thread.start()

    def url(self, path: str = "/event") -> str:
        return f"http://127.0.0.1:{self.port}{path}"

    def wait_for(self, count: int, timeout: float = 5.0) -> list[dict]:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if len(self.events) >= count:
                return list(self.events)
            time.sleep(0.05)
        raise AssertionError(f"expected {count} events, got {self.events}")

    def close(self) -> None:
        self._server.shutdown()
        self._server.server_close()
        self._thread.join(timeout=2)


def subscribe(event_url: str, callback: str, timeout: str = "Second-300") -> tuple[int, str, int]:
    """@return HTTP status, SID and granted timeout in seconds"""
    status, headers, _ = http_exchange(
        "SUBSCRIBE", event_url, headers={"CALLBACK": f"<{callback}>", "NT": "upnp:event", "TIMEOUT": timeout}
    )
    granted = re.fullmatch(r"Second-(\d+)", headers.get("TIMEOUT", ""))
    return status, headers.get("SID", ""), int(granted.group(1)) if granted else 0

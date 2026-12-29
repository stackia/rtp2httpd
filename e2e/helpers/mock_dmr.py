"""Mock DLNA MediaRenderer: SSDP on loopback, description, AVTransport and stream playback."""

from __future__ import annotations

import socket
import struct
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from xml.sax.saxutils import escape

from .ports import find_free_port
from .upnp import read_upnp_request

SSDP_GROUP = "239.255.255.250"
RENDERER_TYPE = "urn:schemas-upnp-org:device:MediaRenderer:1"
AV_TRANSPORT = "urn:schemas-upnp-org:service:AVTransport:1"
SOAP_ENV = "http://schemas.xmlsoap.org/soap/envelope/"


class MockDMR:
    """A TV on 127.0.0.1 that fetches the URL it is given.

    *ssdp_port* must match ``RTP2HTTPD_SSDP_PORT`` of the daemon under test.
    *control_url* and *url_base* go into the description verbatim.
    *description* replaces the whole response body of the description.
    *faults* maps an action to UPnP error codes, consumed one per call.
    *hang* names actions that are never answered.
    *drop_reply* maps actions to seconds to wait after executing them before closing without a reply.
    """

    def __init__(
        self,
        ssdp_port: int,
        name: str = "Mock TV",
        udn: str = "uuid:11111111-2222-3333-4444-555555555555",
        control_url: str = "/upnp/control/avt",
        url_base: str | None = None,
        description: bytes | None = None,
        description_redirect: str | None = None,
        max_age: int = 1800,
        faults: dict[str, list[int]] | None = None,
        hang: set[str] | None = None,
        drop_reply: dict[str, float] | None = None,
        answer_search: bool = True,
    ):
        self.ssdp_port = ssdp_port
        self.name = name
        self.udn = udn
        self.control_url = control_url
        self.url_base = url_base
        self.description = description
        self.description_redirect = description_redirect
        self.max_age = max_age
        self.faults = faults or {}
        self.hang = hang or set()
        self.drop_reply = drop_reply or {}
        self.answer_search = answer_search
        self.port = find_free_port()

        self.searches = 0
        self.foreign_announcements: list[bytes] = []
        self.description_requests: list[str] = []
        self.actions: list[tuple[str, dict[str, str]]] = []
        self.control_paths: list[str] = []
        self.state = "NO_MEDIA_PRESENT"
        self.forced_state: str | None = None
        self.rel_time: str | None = None
        self.uri = ""
        self.play_status: int | None = None
        self.bytes_played = 0

        self._stop = threading.Event()
        self._playback: threading.Event | None = None
        self._server: ThreadingHTTPServer | None = None
        self._sock: socket.socket | None = None
        self._threads: list[threading.Thread] = []

    @property
    def location(self) -> str:
        return f"http://127.0.0.1:{self.port}/dev/description.xml"

    def start(self) -> None:
        self.start_http()
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, "SO_REUSEPORT"):
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
        # Bound to the group, so datagrams for the daemon's sockets never land here
        sock.bind((SSDP_GROUP, self.ssdp_port))
        membership = struct.pack("4s4s", socket.inet_aton(SSDP_GROUP), socket.inet_aton("127.0.0.1"))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, membership)
        sock.settimeout(0.1)
        self._sock = sock
        self._spawn(self._ssdp_loop)

    def start_http(self) -> None:
        handler = type("_DMRHandler", (_Handler,), {"dmr": self})
        server = ThreadingHTTPServer(("127.0.0.1", self.port), handler)
        server.daemon_threads = True
        self._server = server
        self._spawn(lambda: server.serve_forever(poll_interval=0.05))

    def stop_http(self) -> None:
        """Vanish from the network without saying goodbye."""
        self.stop_playback()
        if self._server:
            self._server.shutdown()
            self._server.server_close()
            self._server = None

    def stop(self) -> None:
        self._stop.set()
        self.stop_http()
        for thread in self._threads:
            thread.join(timeout=3)
        if self._sock:
            self._sock.close()

    def notify(self, kind: str = "ssdp:alive", location: str | None = None) -> None:
        lines = [
            "NOTIFY * HTTP/1.1",
            f"HOST: {SSDP_GROUP}:{self.ssdp_port}",
            f"NT: {RENDERER_TYPE}",
            f"NTS: {kind}",
            f"USN: {self.udn}::{RENDERER_TYPE}",
        ]
        if kind != "ssdp:byebye":
            lines += [f"CACHE-CONTROL: max-age={self.max_age}", f"LOCATION: {location or self.location}"]
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
            sock.sendto(("\r\n".join(lines) + "\r\n\r\n").encode(), (SSDP_GROUP, self.ssdp_port))

    def search_all(self, timeout: float = 2.0) -> list[bytes]:
        """Search for every kind of device and return the answers, except those of mock renderers."""
        request = (
            f'M-SEARCH * HTTP/1.1\r\nHOST: {SSDP_GROUP}:{self.ssdp_port}\r\nMAN: "ssdp:discover"\r\n'
            "MX: 1\r\nST: ssdp:all\r\n\r\n"
        )
        answers = []
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
            sock.sendto(request.encode(), (SSDP_GROUP, self.ssdp_port))
            deadline = time.monotonic() + timeout
            while (remaining := deadline - time.monotonic()) > 0:
                sock.settimeout(remaining)
                try:
                    answers.append(sock.recv(4096))
                except TimeoutError:
                    break
        return answers

    def action_names(self, polls: bool = False) -> list[str]:
        return [name for name, _ in list(self.actions) if polls or name != "GetTransportInfo"]

    def wait_for(self, predicate, timeout: float = 10.0) -> None:
        deadline = time.monotonic() + timeout
        while not predicate(self):
            assert time.monotonic() < deadline, f"renderer: {self.state}, {self.actions}"
            time.sleep(0.05)

    # -- internals -----------------------------------------------------------

    def _spawn(self, target) -> None:
        thread = threading.Thread(target=target, daemon=True)
        thread.start()
        self._threads.append(thread)

    def _ssdp_loop(self) -> None:
        assert self._sock is not None
        while not self._stop.is_set():
            try:
                data, peer = self._sock.recvfrom(4096)
            except TimeoutError:
                continue
            except OSError:
                return
            if data.startswith(b"NOTIFY") and self.udn.encode() not in data:
                self.foreign_announcements.append(data)
            if not data.startswith(b"M-SEARCH") or RENDERER_TYPE.encode() not in data:
                continue
            self.searches += 1
            if not self.answer_search:
                continue
            response = (
                "HTTP/1.1 200 OK\r\n"
                f"CACHE-CONTROL: max-age={self.max_age}\r\nEXT:\r\nLOCATION: {self.location}\r\n"
                f"SERVER: Mock/1.0 UPnP/1.0\r\nST: {RENDERER_TYPE}\r\nUSN: {self.udn}::{RENDERER_TYPE}\r\n\r\n"
            )
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reply:
                reply.bind(("127.0.0.1", 0))
                reply.sendto(response.encode(), peer)

    def build_description(self) -> bytes:
        if self.description is not None:
            return self.description
        url_base = f"<URLBase>{escape(self.url_base)}</URLBase>" if self.url_base else ""
        return f"""<?xml version="1.0" encoding="utf-8"?>
<root xmlns="urn:schemas-upnp-org:device-1-0"><specVersion><major>1</major><minor>0</minor></specVersion>{url_base}
<device><deviceType>{RENDERER_TYPE}</deviceType><friendlyName>{escape(self.name)}</friendlyName>
<manufacturer>Mock</manufacturer><modelName>Model &amp; One</modelName><UDN>{self.udn}</UDN><serviceList>
<service><serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>
<serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId><SCPDURL>/rc.xml</SCPDURL>
<controlURL>/upnp/control/rc</controlURL><eventSubURL>/upnp/event/rc</eventSubURL></service>
<service><serviceType>{AV_TRANSPORT}</serviceType><serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>
<SCPDURL>/avt.xml</SCPDURL><controlURL>{escape(self.control_url)}</controlURL>
<eventSubURL>/upnp/event/avt</eventSubURL></service></serviceList></device></root>""".encode()

    def handle_action(self, name: str, args: dict[str, str]) -> tuple[int, dict[str, str]]:
        """Return the UPnP error (0 if none) and the response arguments."""
        self.actions.append((name, args))
        if self.faults.get(name):
            return self.faults[name].pop(0), {}
        if name == "Stop":
            if self.state == "NO_MEDIA_PRESENT":
                return 701, {}
            self.stop_playback()
        elif name == "SetAVTransportURI":
            self.uri = args["CurrentURI"]
            self.state = "STOPPED"
        elif name == "Play":
            self.state = "TRANSITIONING"
            self._playback = threading.Event()
            stop = self._playback
            uri = self.uri
            self._spawn(lambda: self._play(uri, stop))
        elif name == "GetPositionInfo" and self.rel_time is not None:
            return 0, {"RelTime": self.rel_time}
        elif name == "GetTransportInfo":
            return 0, {
                "CurrentTransportState": self.forced_state or self.state,
                "CurrentTransportStatus": "OK",
                "CurrentSpeed": "1",
            }
        else:
            return 401, {}
        return 0, {}

    def stop_playback(self) -> None:
        if self._playback:
            self._playback.set()
            self._playback = None
            self.state = "STOPPED"

    def _play(self, uri: str, stop: threading.Event) -> None:
        self.bytes_played = 0
        try:
            with urllib.request.urlopen(uri, timeout=5) as response:
                self.play_status = response.status
                while not stop.is_set() and not self._stop.is_set():
                    data = response.read1(65536)
                    if not data:
                        break
                    self.bytes_played += len(data)
                    if not stop.is_set():
                        self.state = "PLAYING"
        except urllib.error.HTTPError as error:
            self.play_status = error.code
        except OSError:
            pass
        if not stop.is_set():
            self.state = "STOPPED"


class _Handler(BaseHTTPRequestHandler):
    dmr: MockDMR

    def do_GET(self) -> None:
        self.dmr.description_requests.append(self.path)
        if self.dmr.description_redirect:
            self.send_response(302)
            self.send_header("Location", self.dmr.description_redirect)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if self.path != "/dev/description.xml":
            self.send_error(404)
            return
        self._reply(200, self.dmr.build_description())

    def do_POST(self) -> None:
        root = read_upnp_request(self)
        if root is None:
            return
        self.dmr.control_paths.append(self.path)
        request = root.find(f"{{{SOAP_ENV}}}Body")
        assert request is not None
        action = request[0].tag.removeprefix(f"{{{AV_TRANSPORT}}}")
        assert self.headers["SOAPACTION"] == f'"{AV_TRANSPORT}#{action}"'
        if action in self.dmr.hang:
            self.dmr.actions.append((action, {}))
            self.dmr._stop.wait(30)
            return
        error, values = self.dmr.handle_action(action, {arg.tag: arg.text or "" for arg in request[0]})
        if action in self.dmr.drop_reply:
            self.dmr._stop.wait(self.dmr.drop_reply[action])
            self.close_connection = True
            return
        if error:
            content = (
                "<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
                f'<UPnPError xmlns="urn:schemas-upnp-org:control-1-0"><errorCode>{error}</errorCode>'
                "<errorDescription>mock</errorDescription></UPnPError></detail></s:Fault>"
            )
        else:
            arguments = "".join(f"<{key}>{escape(value)}</{key}>" for key, value in values.items())
            content = f'<u:{action}Response xmlns:u="{AV_TRANSPORT}">{arguments}</u:{action}Response>'
        self._reply(
            500 if error else 200,
            f'<?xml version="1.0"?><s:Envelope xmlns:s="{SOAP_ENV}"><s:Body>{content}</s:Body></s:Envelope>'.encode(),
        )

    def _reply(self, status: int, body: bytes) -> None:
        self.send_response(status)
        self.send_header("Content-Type", 'text/xml; charset="utf-8"')
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except OSError:
            pass  # The client gave up, e.g. on an oversized body

    def log_message(self, format, *args) -> None:
        pass

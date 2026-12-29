"""DLNA media server: device description, browsing, streaming and SOAP errors."""

import http.client
import socket
import xml.etree.ElementTree as ET

import pytest
from helpers import (
    CONNECTION_MANAGER,
    CONTENT_DIRECTORY,
    LOOPBACK_IF,
    MCAST_ADDR,
    MEDIA_SERVER,
    NAMESPACES,
    TS_NULL_PACKET,
    MockHTTPUpstream,
    MulticastSender,
    R2HProcess,
    SOAPError,
    UPnPDevice,
    build_config,
    find_free_port,
    find_free_udp_port,
    http_exchange,
    is_container,
    soap_envelope,
    stream_get,
    title,
)

pytestmark = pytest.mark.multicast

PROTOCOL_INFO = "http-get:*:video/mpeg:DLNA.ORG_OP=00;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=8D100000000000000000000000000000"

SERVICES = """#EXTM3U
#EXTINF:-1 tvg-chno="5" tvg-logo="http://192.0.2.1/logo.png?a=1&b=2" group-title="News & <More>" catchup="default" catchup-source="rtsp://192.0.2.1/tvod?playseek=${{(b)yyyyMMddHHmmss}}-${{(e)yyyyMMddHHmmss}}",First "1"
rtp://{mcast}:{mcast_port}$HD
rtp://{mcast}:{mcast_port}$Backup
http://192.0.2.1/hidden.m3u8
#EXTINF:-1 group-title="Sports",Match
http://127.0.0.1:{http_port}/live.ts
#EXTINF:-1 group-title="News & <More>",Second
rtp://239.255.7.1:5000
#EXTINF:-1 group-title="News & <More>",First "1"
rtp://239.255.7.2:5000
#EXTINF:-1 tvg-logo="data:image/png;base64,AA",Ungrouped
rtp://239.255.7.3:5000
#EXTINF:-1 group-title="Playlists only",Segmented
http://192.0.2.1/index.m3u8
"""


def device_url(port: int, prefix: str = "") -> str:
    return f"http://127.0.0.1:{port}{prefix}/dlna/device.xml"


def make_dms(binary, port: int, services: str, extra: list[str] | None = None) -> R2HProcess:
    """A server confined to loopback, with an SSDP port of its own."""
    config = build_config(
        port,
        global_lines=["dlna-dms = yes", f"lan-interface = {LOOPBACK_IF}", "maxclients = 20", *(extra or [])],
        services_content=services,
    )
    return R2HProcess(binary, port, config_content=config, env={"RTP2HTTPD_SSDP_PORT": str(find_free_udp_port())})


@pytest.fixture(scope="module")
def sender():
    sender = MulticastSender()
    sender.start()
    yield sender
    sender.stop()


@pytest.fixture(scope="module")
def upstream():
    upstream = MockHTTPUpstream(
        routes={"/live.ts": {"body": TS_NULL_PACKET * 50, "headers": {"Content-Type": "application/octet-stream"}}}
    )
    upstream.start()
    yield upstream
    upstream.stop()


@pytest.fixture(scope="module")
def dms(r2h_binary, sender, upstream):
    port = find_free_port()
    services = SERVICES.format(mcast=MCAST_ADDR, mcast_port=sender.port, http_port=upstream.port)
    extra = [
        "workers = 3",
        "lan-device-name = Living <Room> & Co",
        f"upstream-interface-multicast = {LOOPBACK_IF}",
    ]
    r2h = make_dms(r2h_binary, port, services, extra)
    try:
        r2h.start()
        yield UPnPDevice(device_url(port))
    finally:
        r2h.stop()


def find(objects: list[ET.Element], name: str) -> ET.Element:
    return next(o for o in objects if title(o) == name)


def group_id(device: UPnPDevice, name: str) -> str:
    return find(device.browse().objects, name).attrib["id"]


def resource(element: ET.Element) -> ET.Element:
    resources = element.findall("didl:res", NAMESPACES)
    assert len(resources) == 1
    return resources[0]


def resource_url(element: ET.Element) -> str:
    return resource(element).text or ""


class TestDescription:
    def test_device(self, dms):
        assert dms.text("deviceType") == MEDIA_SERVER
        assert dms.text("friendlyName") == "Living <Room> & Co"
        assert dms.text("UDN").startswith("uuid:")
        assert set(dms.services) == {CONTENT_DIRECTORY, CONNECTION_MANAGER}

    def test_same_identity_in_every_worker(self, dms):
        assert {UPnPDevice(dms.location).text("UDN") for _ in range(12)} == {dms.text("UDN")}

    @pytest.mark.parametrize("service", [CONTENT_DIRECTORY, CONNECTION_MANAGER])
    def test_scpd_is_consistent(self, dms, service):
        status, headers, body = http_exchange("GET", dms.services[service]["SCPDURL"])
        ns = {"x": "urn:schemas-upnp-org:service-1-0"}
        scpd = ET.fromstring(body)
        variables = {v.text for v in scpd.iterfind(".//x:stateVariable/x:name", ns)}
        related = {v.text for v in scpd.iterfind(".//x:relatedStateVariable", ns)}
        assert status == 200
        assert headers["Content-Type"] == 'text/xml; charset="utf-8"'
        assert related <= variables

    def test_head_has_no_body(self, dms):
        status, headers, body = http_exchange("HEAD", dms.location)
        assert (status, body) == (200, b"")
        assert int(headers["Content-Length"]) > 0


class TestBrowse:
    def test_root_metadata(self, dms):
        root = dms.browse(metadata=True)
        assert root.returned == root.total == 1
        assert root.objects[0].attrib["id"] == "0"
        assert root.objects[0].attrib["parentID"] == "-1"
        assert root.objects[0].attrib["childCount"] == "3"

    def test_root_lists_groups_then_ungrouped_channels(self, dms):
        root = dms.browse()
        assert root.titles == ["News & <More>", "Sports", "Ungrouped"]
        assert [is_container(o) for o in root.objects] == [True, True, False]
        assert [o.attrib.get("childCount") for o in root.objects] == ["2", "1", None]
        assert {o.attrib["parentID"] for o in root.objects} == {"0"}

    def test_group_has_neither_catchup_nor_duplicate_lines(self, dms):
        news = dms.browse(group_id(dms, "News & <More>"))
        assert news.titles == ['First "1"', "Second"]
        assert news.total == 2

    def test_item_metadata_matches_listing(self, dms):
        group = group_id(dms, "News & <More>")
        folder = dms.browse(group).objects[0]
        assert is_container(folder) and folder.attrib["childCount"] == "3"
        assert folder.attrib["parentID"] == group
        assert ET.tostring(dms.browse(folder.attrib["id"], metadata=True).objects[0]) == ET.tostring(folder)
        sources = dms.browse(folder.attrib["id"])
        assert sources.titles == ["HD", "Backup", "线路 4"]
        assert len({resource_url(item) for item in sources.objects}) == 3
        assert dms.browse(folder.attrib["id"], start=1, count=1).titles == ["Backup"]
        listed = sources.objects[0]
        metadata = dms.browse(listed.attrib["id"], metadata=True)
        assert ET.tostring(metadata.objects[0]) == ET.tostring(listed)
        assert listed.attrib["parentID"] == folder.attrib["id"]
        assert listed.findtext("upnp:class", namespaces=NAMESPACES) == "object.item.videoItem.videoBroadcast"
        assert listed.findtext("upnp:channelNr", namespaces=NAMESPACES) == "5"
        assert listed.findtext("upnp:albumArtURI", namespaces=NAMESPACES) == "http://192.0.2.1/logo.png?a=1&b=2"
        assert resource(listed).attrib["protocolInfo"] == PROTOCOL_INFO

    def test_logo_must_be_a_web_url(self, dms):
        ungrouped = find(dms.browse().objects, "Ungrouped")
        assert ungrouped.find("upnp:albumArtURI", NAMESPACES) is None

    def test_filter(self, dms):
        item = find(dms.browse(filter="upnp:albumArtURI").objects, "Ungrouped")
        assert item.find("didl:res", NAMESPACES) is None
        assert item.find("upnp:class", NAMESPACES) is not None
        item = find(dms.browse(filter="dc:title,res@protocolInfo").objects, "Ungrouped")
        assert item.find("didl:res", NAMESPACES) is not None

    @pytest.mark.parametrize(
        ("start", "count", "expected"),
        [
            (0, 1, ["News & <More>"]),
            (1, 1, ["Sports"]),
            (1, 0, ["Sports", "Ungrouped"]),
            (2, 100, ["Ungrouped"]),
            (3, 1, []),
            (4294967295, 4294967295, []),
        ],
    )
    def test_paging(self, dms, start, count, expected):
        page = dms.browse(start=start, count=count)
        assert page.titles == expected
        assert page.total == 3

    def test_update_id_is_shared_by_workers(self, dms):
        ids = {dms.browse().update_id for _ in range(12)}
        ids.add(int(dms.call(CONTENT_DIRECTORY, "GetSystemUpdateID")["Id"]))
        assert len(ids) == 1

    def test_capabilities(self, dms):
        assert dms.call(CONTENT_DIRECTORY, "GetSearchCapabilities") == {"SearchCaps": ""}
        assert dms.call(CONTENT_DIRECTORY, "GetSortCapabilities") == {"SortCaps": ""}


class TestConnectionManager:
    def test_protocol_info(self, dms):
        assert dms.call(CONNECTION_MANAGER, "GetProtocolInfo") == {"Source": PROTOCOL_INFO, "Sink": ""}

    def test_connection(self, dms):
        assert dms.call(CONNECTION_MANAGER, "GetCurrentConnectionIDs") == {"ConnectionIDs": "0"}
        info = dms.call(CONNECTION_MANAGER, "GetCurrentConnectionInfo", ConnectionID=0)
        assert (info["Direction"], info["Status"]) == ("Output", "OK")
        with pytest.raises(SOAPError) as error:
            dms.call(CONNECTION_MANAGER, "GetCurrentConnectionInfo", ConnectionID=1)
        assert error.value.code == 706


class TestStream:
    def fetch(self, url: str) -> tuple[int, dict, bytes]:
        host, _, path = url.removeprefix("http://").partition("/")
        name, _, port = host.partition(":")
        return stream_get(name, int(port), f"/{path}", read_bytes=188 * 20)

    @pytest.mark.parametrize(("group", "channel"), [("News & <More>", 'First "1"'), ("Sports", "Match")])
    def test_plays_mpegts(self, dms, group, channel):
        """Both a multicast and an HTTP source answer as the item announced."""
        item = find(dms.browse(group_id(dms, group)).objects, channel)
        if is_container(item):
            item = dms.browse(item.attrib["id"]).objects[0]
        url = resource_url(item)
        status, headers, body = self.fetch(url)
        assert status == 200
        assert headers["content-type"] == "video/mpeg"
        assert headers["transfermode.dlna.org"] == "Streaming"
        assert headers["contentfeatures.dlna.org"] == PROTOCOL_INFO.split(":", 3)[3]
        assert body[0] == body[188] == 0x47

    def test_head(self, dms):
        url = resource_url(find(dms.browse().objects, "Ungrouped"))
        status, headers, body = http_exchange("HEAD", url)
        assert (status, body) == (200, b"")
        assert headers["Content-Type"] == "video/mpeg"
        assert headers["contentFeatures.dlna.org"]

    def test_ordinary_streams_are_unchanged(self, dms):
        port = int(dms.location.split(":")[2].split("/")[0])
        status, headers, _ = http_exchange("HEAD", f"http://127.0.0.1:{port}/Ungrouped")
        assert status == 200
        assert headers["Content-Type"] == "video/mp2t"
        assert headers["contentFeatures.dlna.org"] is None


class TestErrors:
    @pytest.mark.parametrize(
        ("arguments", "code"),
        [
            ({"object_id": "missing"}, 701),
            ({"object_id": "c0123456789abcdef"}, 701),
            ({"object_id": "g0123456789abcdef", "metadata": True}, 701),
            ({"object_id": ""}, 701),
            ({"start": -1}, 402),
            ({"count": 4294967296}, 402),
        ],
    )
    def test_browse_arguments(self, dms, arguments, code):
        with pytest.raises(SOAPError) as error:
            dms.browse(**arguments)
        assert (error.value.status, error.value.code) == (500, code)

    def test_children_of_an_item(self, dms):
        item = find(dms.browse().objects, "Ungrouped")
        with pytest.raises(SOAPError) as error:
            dms.browse(item.attrib["id"])
        assert error.value.code == 701

    def test_unknown_browse_flag_and_missing_arguments(self, dms):
        for arguments in ({"ObjectID": "0", "BrowseFlag": "Other", "StartingIndex": 0, "RequestedCount": 0}, {}):
            with pytest.raises(SOAPError) as error:
                dms.call(CONTENT_DIRECTORY, "Browse", **arguments)
            assert error.value.code == 402

    def test_unknown_action(self, dms):
        for service in (CONTENT_DIRECTORY, CONNECTION_MANAGER):
            with pytest.raises(SOAPError) as error:
                dms.call(service, "Destroy")
            assert (error.value.status, error.value.code) == (500, 401)

    def post(self, device: UPnPDevice, body: bytes, headers: dict[str, str] | None = None) -> tuple[int, bytes]:
        status, _, response = http_exchange(
            "POST", device.services[CONTENT_DIRECTORY]["controlURL"], body, headers or {}
        )
        return status, response

    def test_soapaction_must_match_the_body(self, dms):
        body = soap_envelope(CONTENT_DIRECTORY, "GetSystemUpdateID", {})
        assert self.post(dms, body)[0] == 200
        assert self.post(dms, body, {"SOAPACTION": f'"{CONTENT_DIRECTORY}#GetSystemUpdateID"'})[0] == 200
        for wrong in (f'"{CONTENT_DIRECTORY}#Browse"', f'"{CONTENT_DIRECTORY}#GetSystemUpdateID', '"', "x"):
            status, response = self.post(dms, body, {"SOAPACTION": wrong})
            assert status == 500
            assert b"<errorCode>401</errorCode>" in response

    def test_action_of_another_service(self, dms):
        status, response = self.post(dms, soap_envelope(CONNECTION_MANAGER, "GetProtocolInfo", {}))
        assert status == 500
        assert b"<errorCode>401</errorCode>" in response

    def test_foreign_namespace_prefixes(self, dms):
        body = (
            f'<Envelope xmlns="{NAMESPACES["s"]}"><Body><Browse xmlns="{CONTENT_DIRECTORY}">'
            "<ObjectID><![CDATA[0]]></ObjectID><BrowseFlag>Browse&#77;etadata</BrowseFlag><Filter/>"
            "<StartingIndex>0</StartingIndex><RequestedCount>0</RequestedCount><SortCriteria>+dc:title</SortCriteria>"
            "</Browse></Body></Envelope>"
        ).encode()
        assert self.post(dms, body)[0] == 200

    @pytest.mark.parametrize(
        "body",
        [
            b"",
            b"not xml",
            b"<a/>",
            b"<" * 5000,
            b"<a>" * 5000,
            b'<!DOCTYPE x [<!ENTITY a "b">]>' + soap_envelope(CONTENT_DIRECTORY, "GetSystemUpdateID", {}),
            soap_envelope(CONTENT_DIRECTORY, "Browse", {"ObjectID": "x" * 20000}),
            soap_envelope(CONTENT_DIRECTORY, "Browse", {"ObjectID": "x" * 100000}),
            soap_envelope(CONTENT_DIRECTORY, "GetSystemUpdateID", {})[:-5],
        ],
        ids=["empty", "text", "no-envelope", "markup", "deep", "doctype", "long-value", "large", "truncated"],
    )
    def test_malformed_requests(self, dms, body):
        assert self.post(dms, body)[0] == 400
        assert dms.browse().total == 3

    @pytest.mark.parametrize(
        ("method", "path"),
        [
            ("POST", "device.xml"),
            ("POST", "ContentDirectory.xml"),
            ("GET", "control/ContentDirectory"),
            ("GET", "event/ContentDirectory"),
        ],
    )
    def test_wrong_method(self, dms, method, path):
        status, headers, _ = http_exchange(method, dms.location.replace("device.xml", path))
        assert status == 405
        assert headers["Allow"]

    def test_unknown_path(self, dms):
        assert http_exchange("GET", dms.location.replace("device.xml", "other"))[0] == 404

    @pytest.mark.parametrize("host", ["evil.example", "localhost", "127.0.0.2", "127.0.0.1.evil.example"])
    def test_foreign_host_is_rejected(self, dms, host):
        """A web page rebinding its own name to this server cannot use it."""
        assert http_exchange("GET", dms.location, headers={"Host": host})[0] == 403


class TestConfiguration:
    def test_disabled_by_default(self, r2h_binary):
        port = find_free_port()
        r2h = R2HProcess(r2h_binary, port, config_content=build_config(port, services_content=SERVICES))
        try:
            r2h.start()
            assert http_exchange("GET", device_url(port))[0] == 404
        finally:
            r2h.stop()

    def test_not_started_with_token(self, r2h_binary):
        """Devices cannot authenticate, and anonymous access would bypass the token."""
        port = find_free_port()
        r2h = make_dms(r2h_binary, port, SERVICES, ["r2h-token = secret"])
        try:
            r2h.start()
            assert http_exchange("GET", device_url(port))[0] == 401
            assert http_exchange("GET", device_url(port) + "?r2h-token=secret")[0] == 404
            assert "Not starting the DLNA media server" in r2h.read_log()
        finally:
            r2h.stop()

    def test_prefix_and_hostname(self, r2h_binary):
        """The configured public name does not lock out devices using the address."""
        port = find_free_port()
        r2h = make_dms(
            r2h_binary,
            port,
            "#EXTM3U\n#EXTINF:-1,One\nrtp://239.255.7.1:5000\n",
            ["hostname = https://tv.example/iptv", "app-path-prefix = /a&b"],
        )
        try:
            r2h.start()
            device = UPnPDevice(device_url(port, "/a&b"))
            item = device.browse().objects[0]
            assert resource_url(item).startswith(f"http://127.0.0.1:{port}/a&b/live/")
            assert http_exchange("HEAD", resource_url(item))[0] == 200
            # Pages that are not meant for devices still insist on the name
            assert http_exchange("GET", f"http://127.0.0.1:{port}/a&b/playlist.m3u")[0] == 400
        finally:
            r2h.stop()

    def test_empty_playlist(self, r2h_binary):
        port = find_free_port()
        r2h = make_dms(r2h_binary, port, "#EXTM3U\n")
        try:
            r2h.start()
            root = UPnPDevice(device_url(port)).browse()
            assert (root.returned, root.total) == (0, 0)
        finally:
            r2h.stop()

    def test_large_playlist_is_split_into_pages(self, r2h_binary):
        """No response grows without bound, yet every channel can be reached."""
        names = [f"Channel {i} " + "&" * 40 for i in range(3000)]
        services = "#EXTM3U\n" + "".join(
            f'#EXTINF:-1 group-title="All",{name}\nrtp://239.255.{i // 250}.{i % 250 + 1}:5000\n'
            for i, name in enumerate(names)
        )
        port = find_free_port()
        r2h = make_dms(r2h_binary, port, services)
        try:
            r2h.start()
            device = UPnPDevice(device_url(port))
            group = device.browse().objects[0].attrib["id"]
            first = device.browse(group)
            assert first.total == 3000
            assert 100 < first.returned < 3000
            assert [title(o) for o in device.browse_all(group)] == names
        finally:
            r2h.stop()

    def test_client_closing_early(self, r2h_binary):
        port = find_free_port()
        r2h = make_dms(r2h_binary, port, "#EXTM3U\n#EXTINF:-1,One\nrtp://239.255.7.1:5000\n")
        try:
            r2h.start()
            for payload in (b"POST /dlna/control/ContentDirectory HTTP/1.1\r\nContent-Length: 999\r\n\r\n<a", b"POST"):
                with socket.create_connection(("127.0.0.1", port)) as sock:
                    sock.sendall(payload)
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
            connection.request("GET", "/dlna/device.xml")
            connection.close()
            assert UPnPDevice(device_url(port)).browse().total == 1
            assert r2h.process is not None and r2h.process.poll() is None
        finally:
            r2h.stop()

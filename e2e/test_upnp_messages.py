"""Check the XML, SOAP, DIDL-Lite and URL handling shared by the DLNA features."""

from helpers import run_native_test


def test_upnp_messages(tmp_path):
    run_native_test(
        tmp_path,
        "upnp_messages",
        ["src/upnp_xml.c", "src/upnp_soap.c", "src/upnp_didl.c", "src/upnp_url.c"],
    )

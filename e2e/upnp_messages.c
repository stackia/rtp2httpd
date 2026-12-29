/* Exercise the UPnP message layer: XML, SOAP, DIDL-Lite and device URLs. */
#include "upnp_didl.h"
#include "upnp_soap.h"
#include "upnp_url.h"
#include "upnp_xml.h"
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ENVELOPE(body)                                                                                                 \
  "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"                          \
  "<s:Header><ignored/></s:Header><s:Body>" body "</s:Body></s:Envelope>"
#define CDS "urn:schemas-upnp-org:service:ContentDirectory:1"

/* Read a document from an exactly sized heap block, so that sanitizers notice
 * reads past its end. @return Final token */
static xml_token_t scan(const char *text, size_t len) {
  char *copy = malloc(len ? len : 1);
  xml_reader_t reader;
  xml_token_t token;

  assert(copy);
  memcpy(copy, text, len);
  xml_reader_init(&reader, copy, len);
  do {
    token = xml_reader_next(&reader);
  } while (token != XML_TOKEN_EOF && token != XML_TOKEN_ERROR);
  assert(xml_reader_next(&reader) == token);
  free(copy);
  return token;
}

static void expect_scan(const char *text, xml_token_t expected) { assert(scan(text, strlen(text)) == expected); }

static void test_wellformedness(void) {
  static const char document[] =
      "<?xml version=\"1.0\"?>\n<!-- c --><a x='1' y=\"2\"><b/><c>t<![CDATA[<raw>]]></c></a>\n";

  expect_scan(document, XML_TOKEN_EOF);
  expect_scan("\xEF\xBB\xBF<a/>", XML_TOKEN_EOF);
  assert(scan("<a/>\0\0", 6) == XML_TOKEN_EOF);
  /* Every truncated prefix is an error rather than a partial success */
  for (size_t len = 0; len < strlen(document) - 1; len++)
    assert(scan(document, len) == XML_TOKEN_ERROR);

  expect_scan("", XML_TOKEN_ERROR);
  expect_scan("text", XML_TOKEN_ERROR);
  expect_scan("<a></b>", XML_TOKEN_ERROR);
  expect_scan("<a/><b/>", XML_TOKEN_ERROR);
  expect_scan("<a/>tail", XML_TOKEN_ERROR);
  expect_scan("<a x='1' x='2'/>", XML_TOKEN_ERROR);
  expect_scan("<a x=1/>", XML_TOKEN_ERROR);
  expect_scan("<a x='<'/>", XML_TOKEN_ERROR);
  expect_scan("<a x='1'y='2'/>", XML_TOKEN_ERROR);
  expect_scan("<!DOCTYPE a [<!ENTITY e \"x\">]><a>&e;</a>", XML_TOKEN_ERROR);
  expect_scan("<a><!DOCTYPE b></a>", XML_TOKEN_ERROR);
}

static void test_limits(void) {
  upnp_buf_t buf;

  for (int depth = XML_MAX_DEPTH; depth <= XML_MAX_DEPTH + 1; depth++) {
    upnp_buf_init(&buf, 4096);
    for (int i = 0; i < depth; i++)
      upnp_buf_append_str(&buf, "<a>");
    for (int i = 0; i < depth; i++)
      upnp_buf_append_str(&buf, "</a>");
    expect_scan(buf.data, depth <= XML_MAX_DEPTH ? XML_TOKEN_EOF : XML_TOKEN_ERROR);
    upnp_buf_free(&buf);
  }

  for (int kind = 0; kind < 2; kind++) {
    int limit = kind ? XML_MAX_NAMESPACES : XML_MAX_ATTRIBUTES;
    for (int count = limit; count <= limit + 1; count++) {
      upnp_buf_init(&buf, 4096);
      upnp_buf_append_str(&buf, "<a");
      for (int i = 0; i < count; i++)
        upnp_buf_appendf(&buf, " %sn%d='v'", kind ? "xmlns:" : "", i);
      upnp_buf_append_str(&buf, "/>");
      expect_scan(buf.data, count <= limit ? XML_TOKEN_EOF : XML_TOKEN_ERROR);
      upnp_buf_free(&buf);
    }
  }
}

static void test_namespaces(void) {
  static const char document[] = "<a xmlns='urn:one' xmlns:p='urn:two'><p:b/><c xmlns='urn:three'><d/></c><e/>"
                                 "<f xmlns=''/><x:g/></a>";
  static const char *const expected[][2] = {{"urn:one", "a"}, {"urn:two", "b"}, {"urn:three", "c"}, {"urn:three", "d"},
                                            {"urn:one", "e"}, {"", "f"},        {"", "g"}};
  xml_reader_t reader;
  size_t count = 0;

  xml_reader_init(&reader, document, strlen(document));
  for (xml_token_t token; (token = xml_reader_next(&reader)) != XML_TOKEN_EOF;) {
    assert(token != XML_TOKEN_ERROR);
    if (token != XML_TOKEN_START)
      continue;
    assert(xml_reader_is(&reader, expected[count][0], expected[count][1]));
    assert(xml_reader_is(&reader, NULL, expected[count][1]));
    assert(!xml_reader_is(&reader, "urn:other", expected[count][1]));
    count++;
  }
  assert(count == sizeof(expected) / sizeof(expected[0]));
}

static void expect_text(const char *document, const char *expected) {
  char out[64];
  xml_reader_t reader;

  xml_reader_init(&reader, document, strlen(document));
  assert(xml_reader_next(&reader) == XML_TOKEN_START);
  assert(xml_reader_text_to(&reader, out, sizeof(out)) == 0);
  assert(strcmp(out, expected) == 0);
  assert(xml_reader_next(&reader) == XML_TOKEN_EOF);
}

static void test_text(void) {
  char out[8];
  xml_reader_t reader;

  expect_text("<a/>", "");
  expect_text("<a>x&amp;&lt;&gt;&quot;&apos;y</a>", "x&<>\"'y");
  expect_text("<a>&#65;&#x4e2d;&#x1F600;</a>", "A\xE4\xB8\xAD\xF0\x9F\x98\x80");
  expect_text("<a>1<b>skipped</b>2<![CDATA[&amp;<]]>3</a>", "12&amp;<3");
  /* Not references: kept as they are */
  expect_text("<a>A & B &unknown; &#0; &#xD800; &#99999999999; &</a>",
              "A & B &unknown; &#0; &#xD800; &#99999999999; &");

  xml_reader_init(&reader, "<a>12345678</a>", 15);
  xml_reader_next(&reader);
  assert(xml_reader_text_to(&reader, out, sizeof(out)) == -1);

  xml_reader_init(&reader, "<a k='&lt;v&gt;' p:k='w'/>", 26);
  xml_reader_next(&reader);
  assert(xml_reader_attribute(&reader, "k", out, sizeof(out)) == 0 && strcmp(out, "<v>") == 0);
  assert(xml_reader_attribute(&reader, "k", out, 3) == -1);
  assert(xml_reader_attribute(&reader, "missing", out, sizeof(out)) == -1);
}

static void test_escape(void) {
  char storage[128];
  upnp_buf_t buf;

  upnp_buf_init_fixed(&buf, storage, sizeof(storage));
  assert(upnp_buf_append_xml(&buf, "<a href=\"x\">'&'</a>\t\xE4\xB8\xAD") == 0);
  assert(strcmp(storage, "&lt;a href=&quot;x&quot;&gt;&apos;&amp;&apos;&lt;/a&gt;\t\xE4\xB8\xAD") == 0);

  /* Control characters, a stray byte, an overlong form, a surrogate and a cut sequence */
  upnp_buf_init_fixed(&buf, storage, sizeof(storage));
  assert(upnp_buf_append_xml(&buf, "\x01|\xFF|\xC0\xAF|\xED\xA0\x80|\xE4\xB8") == 0);
#define BAD "\xEF\xBF\xBD"
  assert(strcmp(storage, BAD "|" BAD "|" BAD BAD "|" BAD BAD BAD "|" BAD BAD) == 0);

  /* Failure is sticky and never overruns the storage */
  upnp_buf_init_fixed(&buf, storage, 6);
  assert(upnp_buf_append_str(&buf, "1234") == 0);
  assert(upnp_buf_append_xml(&buf, "&") == -1);
  assert(upnp_buf_append_str(&buf, "5") == -1);
  assert(strcmp(storage, "1234") == 0);

  upnp_buf_init(&buf, 5000);
  for (int i = 0; i < 5000; i++)
    assert(upnp_buf_append_str(&buf, "x") == 0);
  assert(buf.len == 5000 && upnp_buf_appendf(&buf, "%d", 1) == -1 && buf.failed);
  upnp_buf_free(&buf);
}

static void test_soap_parse(void) {
  static const char call[] = ENVELOPE("<u:Browse xmlns:u=\"" CDS "\"><ObjectID>0</ObjectID><Filter>a&amp;b</Filter>"
                                      "<Empty/><Count> 12 </Count><Bad>-1</Bad><Big>4294967296</Big></u:Browse>");
  static const char fault[] =
      ENVELOPE("<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
               "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>701</errorCode>"
               "<errorDescription>No such object</errorDescription></UPnPError></detail></s:Fault>");
  static const char *const malformed[] = {
      "",
      "<a/>",
      "<Envelope><Body><Browse/></Body></Envelope>", /* No namespace */
      ENVELOPE(""),
      ENVELOPE("<u:Browse xmlns:u=\"x\"><A/><A/></u:Browse>"), /* Repeated argument */
      ENVELOPE("<u:Browse xmlns:u=\"x\"><A></u:Browse>"),
  };
  soap_message_t msg;
  unsigned int number = 0;

  assert(soap_parse(call, strlen(call), 1024, &msg) == 0);
  assert(strcmp(msg.service, CDS) == 0 && strcmp(msg.action, "Browse") == 0 && !msg.is_response && !msg.is_fault);
  assert(strcmp(soap_arg(&msg, "ObjectID"), "0") == 0 && strcmp(soap_arg(&msg, "Filter"), "a&b") == 0);
  assert(strcmp(soap_arg(&msg, "Empty"), "") == 0 && soap_arg(&msg, "Missing") == NULL);
  assert(soap_arg_ui4(&msg, "Count", &number) == 0 && number == 12);
  assert(soap_arg_ui4(&msg, "Bad", &number) == -1 && soap_arg_ui4(&msg, "Big", &number) == -1);
  assert(soap_arg_ui4(&msg, "Empty", &number) == -1 && soap_arg_ui4(&msg, "Missing", &number) == -1);
  soap_message_free(&msg);
  assert(soap_parse(call, strlen(call), 8, &msg) == -1); /* Over the text limit */

  assert(soap_parse(fault, strlen(fault), 1024, &msg) == 0);
  assert(msg.is_fault && msg.error_code == 701 && strcmp(msg.error_description, "No such object") == 0);
  soap_message_free(&msg);

  for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++)
    assert(soap_parse(malformed[i], strlen(malformed[i]), 1024, &msg) == -1);
  for (size_t len = 0; len < strlen(call); len++)
    assert(soap_parse(call, len, 1024, &msg) == -1);
}

static void test_soap_build(void) {
  const soap_param_t params[] = {{"Result", "<DIDL-Lite a=\"&amp;\"/>"}, {"NumberReturned", "1"}};
  soap_message_t msg;
  upnp_buf_t buf;

  upnp_buf_init(&buf, 65536);
  assert(soap_build_request(&buf, CDS, "Browse", params, 2) == 0);
  assert(soap_parse(buf.data, buf.len, 1024, &msg) == 0);
  assert(!msg.is_response && strcmp(msg.action, "Browse") == 0 && strcmp(msg.service, CDS) == 0);
  assert(strcmp(soap_arg(&msg, "Result"), params[0].value) == 0);
  soap_message_free(&msg);

  upnp_buf_truncate(&buf, 0);
  assert(soap_build_response(&buf, CDS, "Browse", params, 2) == 0);
  assert(soap_parse(buf.data, buf.len, 1024, &msg) == 0);
  assert(msg.is_response && strcmp(msg.action, "Browse") == 0);
  assert(strcmp(soap_arg(&msg, "Result"), params[0].value) == 0);
  soap_message_free(&msg);

  upnp_buf_truncate(&buf, 0);
  assert(soap_build_fault(&buf, 720, "<bad>") == 0);
  assert(soap_parse(buf.data, buf.len, 1024, &msg) == 0);
  assert(msg.is_fault && msg.error_code == 720 && strcmp(msg.error_description, "<bad>") == 0);
  soap_message_free(&msg);
  upnp_buf_free(&buf);
}

static void test_didl(void) {
  const didl_item_t item = {.id = "c\"1",
                            .parent_id = "0",
                            .title = "A & <B>",
                            .logo_url = "http://h/l?a=1&b=2",
                            .channel_number = "5.1",
                            .url = "http://192.0.2.1:5140/live/1.ts?a&b"};
  const didl_container_t container = {.id = "g", .parent_id = "0", .title = "G", .child_count = 3};
  upnp_buf_t buf;

  upnp_buf_init(&buf, 65536);
  didl_begin(&buf);
  didl_append_container(&buf, &container, "*");
  didl_append_item(&buf, &item, NULL);
  didl_end(&buf);
  assert(!buf.failed);
  expect_scan(buf.data, XML_TOKEN_EOF);
  assert(strstr(buf.data, "<item id=\"c&quot;1\" parentID=\"0\" restricted=\"1\">"));
  assert(strstr(buf.data, "<dc:title>A &amp; &lt;B&gt;</dc:title>"));
  assert(
      strstr(buf.data, "<res protocolInfo=\"" UPNP_LIVE_PROTOCOL_INFO "\">http://192.0.2.1:5140/live/1.ts?a&amp;b<"));
  assert(strstr(buf.data, "childCount=\"3\"") && strstr(buf.data, "l?a=1&amp;b=2</upnp:albumArtURI>"));
  assert(!strstr(buf.data, "channelNr")); /* Not an integer */

  upnp_buf_truncate(&buf, 0);
  didl_append_item(&buf, &item, "dc:title,upnp:class");
  assert(!strstr(buf.data, "<res") && !strstr(buf.data, "albumArtURI") && strstr(buf.data, "<dc:title>"));
  upnp_buf_free(&buf);

  assert(didl_filter_selects("dc:title, res@size", "res") && didl_filter_selects("*", "res"));
  assert(!didl_filter_selects("", "res") && !didl_filter_selects("resolution", "res"));
}

static void expect_url(const char *text, const char *expected) {
  char out[UPNP_URL_SIZE];
  upnp_url_t url;

  if (!expected) {
    assert(upnp_url_parse(text, &url) == -1);
    return;
  }
  assert(upnp_url_parse(text, &url) == 0);
  assert(upnp_url_format(&url, out, sizeof(out)) == 0 && strcmp(out, expected) == 0);
}

static void expect_resolved(const char *reference, const char *expected) {
  char out[UPNP_URL_SIZE];
  upnp_url_t base, url;

  assert(upnp_url_parse("http://192.0.2.1:8080/dir/desc.xml?q=/x", &base) == 0);
  if (!expected) {
    assert(upnp_url_resolve(&base, reference, &url) == -1);
    return;
  }
  assert(upnp_url_resolve(&base, reference, &url) == 0);
  assert(upnp_url_format(&url, out, sizeof(out)) == 0 && strcmp(out, expected) == 0);
}

static void test_url(void) {
  char longest[UPNP_URL_SIZE + 64];

  expect_url("http://192.0.2.1", "http://192.0.2.1:80/");
  expect_url("HTTP://192.0.2.1:8080/a?b#c", "http://192.0.2.1:8080/a?b");
  expect_url("http://192.0.2.1:/a", "http://192.0.2.1:80/a");
  expect_url("http://192.0.2.1?q", "http://192.0.2.1:80/?q");
  expect_url("https://192.0.2.1/", NULL);
  expect_url("http://device.local/", NULL);
  expect_url("http://user@192.0.2.1/", NULL);
  expect_url("http://192.0.2.1:80@evil/", NULL);
  expect_url("http://192.0.2.1:0/", NULL);
  expect_url("http://192.0.2.1:65536/", NULL);
  expect_url("http://192.0.2.1:8a/", NULL);
  expect_url("http://[::1]/", NULL);
  expect_url("http://2130706433/", NULL);
  expect_url("http://192.0.2.1/a b", NULL);
  expect_url("http://192.0.2.1/a\r\nX: y", NULL);
  memset(longest, 'a', sizeof(longest));
  memcpy(longest, "http://192.0.2.1/", 17);
  longest[sizeof(longest) - 1] = '\0';
  expect_url(longest, NULL);

  expect_resolved("", "http://192.0.2.1:8080/dir/desc.xml?q=/x");
  expect_resolved("/ctl", "http://192.0.2.1:8080/ctl");
  expect_resolved("ctl?u=http://x/", "http://192.0.2.1:8080/dir/ctl?u=http://x/");
  expect_resolved("../ctl", "http://192.0.2.1:8080/ctl");
  expect_resolved("../../a/./b/../ctl?u=../x", "http://192.0.2.1:8080/a/ctl?u=../x");
  expect_resolved("a/..", "http://192.0.2.1:8080/dir/");
  expect_resolved("/a/../.hidden/..x/.", "http://192.0.2.1:8080/.hidden/..x/");
  expect_resolved("?z", "http://192.0.2.1:8080/dir/desc.xml?z");
  expect_resolved("http://192.0.2.9/ctl", "http://192.0.2.9:80/ctl");
  expect_resolved("//192.0.2.9/ctl", NULL);
  expect_resolved("ftp://192.0.2.9/ctl", NULL);
  expect_resolved("a b", NULL);
}

int main(void) {
  test_wellformedness();
  test_limits();
  test_namespaces();
  test_text();
  test_escape();
  test_soap_parse();
  test_soap_build();
  test_didl();
  test_url();
  return 0;
}

#include "hdhomerun.h"
#include "channel.h"
#include "configuration.h"
#include "http.h"
#include "lan.h"
#include "lan_media.h"
#include "lan_services.h"
#include "rtp2httpd.h"
#include "upnp_xml.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* A widely emulated model without the legacy control protocol */
#define HDHR_MANUFACTURER "Silicondust"
#define HDHR_MODEL "HDTC-2US"
#define HDHR_FIRMWARE_NAME "hdhomeruntc_atsc"
#define HDHR_FIRMWARE_VERSION "20150826"
#define HDHR_DEVICE_ID_PREFIX 0x105u

#define MAX_RESPONSE_SIZE (16 * 1024 * 1024)

#define KEY_PREFIX "hdhomerun/"
#define KEY_LEN 32
#define KEY_ROUNDS 4096

/* ---------- Identity ---------- */

/* The last digit is a checksum that libhdhomerun verifies */
static uint32_t device_id(void) {
  static const uint8_t lookup[16] = {0xA, 0x5, 0xF, 0x6, 0x7, 0xC, 0x1, 0xB, 0x9, 0x2, 0x8, 0xD, 0x4, 0x3, 0xE, 0x0};
  uint8_t hash[16];
  uint32_t id;
  uint8_t checksum = 0;

  lan_device_hash("hdhomerun", hash);
  id = HDHR_DEVICE_ID_PREFIX << 20 | (uint32_t)hash[0] << 12 | (uint32_t)hash[1] << 4;
  for (int shift = 28; shift > 0; shift -= 8) {
    checksum ^= lookup[(id >> shift) & 0x0F];
    checksum ^= (id >> (shift - 4)) & 0x0F;
  }
  return id | checksum;
}

/* Derive the path key from the token. The rounds slow down guessing a weak
 * token from a key that leaked. */
static const char *access_key(void) {
  static char key[KEY_LEN + 1];
  static char *key_token = NULL;

  if (!key_token || strcmp(key_token, config.r2h_token) != 0) {
    static const char context[] = "rtp2httpd-hdhomerun";
    const uint8_t *token = (const uint8_t *)config.r2h_token;
    size_t token_len = strlen(config.r2h_token);
    uint8_t digest[16];

    hmac_md5(token, token_len, (const uint8_t *)context, sizeof(context), digest);
    for (int i = 1; i < KEY_ROUNDS; i++) {
      uint8_t next[16];
      hmac_md5(token, token_len, digest, sizeof(digest), next);
      memcpy(digest, next, sizeof(digest));
    }
    md5_to_hex(digest, key);
    free(key_token);
    key_token = strdup(config.r2h_token);
  }
  return key;
}

static void send_text(connection_t *c, upnp_buf_t *text, const char *content_type) {
  lan_send_text(c, STATUS_200, content_type, "Cache-Control: no-store\r\n", text);
}

/* ---------- HTTP API ---------- */

/* Base URL of the emulated device, without trailing slash. With a token it
 * includes the key: whoever may read this response knows the token or the key. */
static int request_base_url(const connection_t *c, char *out, size_t out_size) {
  char *base =
      build_absolute_base_url(c->http_req->hostname, c->http_req->x_forwarded_host, c->http_req->x_forwarded_proto);
  int written;

  if (!base)
    return -1;
  if (lan_token_required())
    written = snprintf(out, out_size, "%s" KEY_PREFIX "%s", base, access_key());
  else
    written = snprintf(out, out_size, "%.*s", (int)strlen(base) - 1, base);
  free(base);
  return written > 0 && (size_t)written < out_size ? 0 : -1;
}

static void send_discover(connection_t *c, const char *base) {
  char id[9], lineup[1100];
  const char *const fields[][2] = {{"FriendlyName", lan_device_name()},
                                   {"Manufacturer", HDHR_MANUFACTURER},
                                   {"ModelNumber", HDHR_MODEL},
                                   {"FirmwareName", HDHR_FIRMWARE_NAME},
                                   {"FirmwareVersion", HDHR_FIRMWARE_VERSION},
                                   {"DeviceID", id},
                                   {"DeviceAuth", ""},
                                   {"BaseURL", base},
                                   {"LineupURL", lineup}};
  upnp_buf_t text;

  snprintf(id, sizeof(id), "%08X", (unsigned)device_id());
  snprintf(lineup, sizeof(lineup), "%s/lineup.json", base);
  upnp_buf_init(&text, MAX_RESPONSE_SIZE);
  upnp_buf_append_str(&text, "{");
  for (size_t i = 0; i < ARRAY_SIZE(fields); i++) {
    lan_append_json(&text, fields[i][0], fields[i][1]);
    upnp_buf_append_str(&text, ",");
  }
  upnp_buf_appendf(&text, "\"TunerCount\":%d}", config.maxclients);
  send_text(c, &text, "application/json");
}

static void send_lineup(connection_t *c, const char *base) {
  upnp_buf_t text;
  int first = 1;

  /* An empty lineup would make the client drop its channels */
  if (!channel_index_ready()) {
    http_send_503(c);
    return;
  }

  upnp_buf_init(&text, MAX_RESPONSE_SIZE);
  upnp_buf_append_str(&text, "[");
  for (size_t i = 0; i < channel_count(); i++) {
    const channel_t *channel = channel_at(i);
    const channel_format_t *format = channel_preferred_source(channel)->format;
    char url[1100];

    upnp_buf_append_str(&text, first ? "{" : ",{");
    first = 0;
    lan_append_json(&text, "GuideNumber", channel->number);
    upnp_buf_append_str(&text, ",");
    lan_append_json(&text, "GuideName", channel->name);
    /* The ID survives renumbering, unlike auto/v<number> */
    snprintf(url, sizeof(url), "%s/live/%s%s", base, channel->id, format ? format->suffix : ".ts");
    upnp_buf_append_str(&text, ",");
    lan_append_json(&text, "URL", url);
    upnp_buf_append_str(&text, "}");
  }
  upnp_buf_append_str(&text, "]");
  send_text(c, &text, "application/json");
}

/* The lineup always reflects the playlist, so there is nothing to scan. Only
 * the first load of an external M3U is reported as a scan in progress. */
static void send_lineup_status(connection_t *c) {
  upnp_buf_t text;

  upnp_buf_init(&text, MAX_RESPONSE_SIZE);
  upnp_buf_append_str(&text, channel_index_ready() ? "{\"ScanInProgress\":0," : "{\"ScanInProgress\":1,");
  upnp_buf_append_str(&text, "\"ScanPossible\":1,\"Source\":\"Cable\",\"SourceList\":[\"Cable\"]}");
  send_text(c, &text, "application/json");
}

static void handle_scan(connection_t *c, const char *query) {
  char action[16];

  if (strcasecmp(c->http_req->method, "POST") != 0) {
    http_send_405(c, "POST");
    return;
  }
  if (!query || http_parse_query_param(query + 1, "scan", action, sizeof(action)) != 0 ||
      (strcmp(action, "start") != 0 && strcmp(action, "abort") != 0)) {
    http_send_400(c);
    return;
  }
  http_send_response(c, STATUS_200, NULL, NULL, NULL, 0);
}

static void send_device_xml(connection_t *c, const char *base) {
  upnp_buf_t text;
  char uuid[LAN_UUID_SIZE];
  char value[64];

  upnp_buf_init(&text, MAX_RESPONSE_SIZE);
  upnp_buf_append_str(&text, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                             "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
                             "<specVersion><major>1</major><minor>0</minor></specVersion>");
  upnp_buf_append_element(&text, "URLBase", base);
  upnp_buf_append_str(&text, "<device><deviceType>urn:schemas-upnp-org:device:MediaServer:1</deviceType>");
  upnp_buf_append_element(&text, "friendlyName", lan_device_name());
  upnp_buf_append_element(&text, "manufacturer", HDHR_MANUFACTURER);
  upnp_buf_append_element(&text, "modelName", HDHR_MODEL);
  upnp_buf_append_element(&text, "modelNumber", HDHR_MODEL);
  snprintf(value, sizeof(value), "%08X", (unsigned)device_id());
  upnp_buf_append_element(&text, "serialNumber", value);
  lan_device_uuid("hdhomerun", uuid);
  snprintf(value, sizeof(value), "uuid:%s", uuid);
  upnp_buf_append_element(&text, "UDN", value);
  upnp_buf_append_str(&text, "</device></root>\n");
  send_text(c, &text, "application/xml");
}

/* Compare a path with a length to a string */
static int is_path(const char *path, size_t path_len, const char *expected) {
  return strlen(expected) == path_len && memcmp(path, expected, path_len) == 0;
}

static int starts_with(const char *path, size_t path_len, const char *prefix) {
  size_t prefix_len = strlen(prefix);
  return path_len > prefix_len && memcmp(path, prefix, prefix_len) == 0;
}

static int is_endpoint(const char *path, size_t path_len) {
  static const char *const names[] = {"discover.json", "lineup.json", "lineup_status.json", "lineup.post",
                                      "device.xml"};

  for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
    if (is_path(path, path_len, names[i]))
      return 1;
  }
  return starts_with(path, path_len, "auto/v");
}

/* Strip "hdhomerun/<key>/" with the right key from a path. Returns 0 if done. */
static int strip_key(const char **path, size_t *path_len) {
  const size_t full_len = strlen(KEY_PREFIX) + KEY_LEN + 1;
  char key[KEY_LEN + 1];

  if (!lan_token_required() || *path_len <= full_len || !starts_with(*path, *path_len, KEY_PREFIX) ||
      (*path)[full_len - 1] != '/')
    return -1;
  snprintf(key, sizeof(key), "%.*s", KEY_LEN, *path + strlen(KEY_PREFIX));
  if (!constant_time_equal(key, access_key()))
    return -1;
  *path += full_len;
  *path_len -= full_len;
  return 0;
}

int hdhomerun_match(const char *path, size_t path_len) {
  if (!config.hdhomerun)
    return 0;
  if (is_endpoint(path, path_len))
    return LAN_ROUTE_DEVICE;
  /* Anything else below a valid key ends in a 404, not in a service or page */
  return strip_key(&path, &path_len) == 0 ? LAN_ROUTE_DEVICE | LAN_ROUTE_AUTHORIZED : 0;
}

static void serve_channel_number(connection_t *c, const char *path, size_t path_len, const char *client_addr) {
  char number[CHANNEL_NUMBER_SIZE];
  const channel_source_t *source;

  if (path_len >= sizeof(number)) {
    http_send_404(c);
    return;
  }
  snprintf(number, sizeof(number), "%.*s", (int)path_len, path);
  source = channel_preferred_source(channel_find_by_number(number));
  if (!source) {
    http_send_404(c);
    return;
  }
  lan_media_serve_live(c, source, client_addr);
}

int hdhomerun_route(connection_t *c, const char *path, size_t path_len, const char *query, const char *client_addr) {
  char base[1024];
  int has_key = config.hdhomerun && strip_key(&path, &path_len) == 0;

  if (!config.hdhomerun || (!has_key && !is_endpoint(path, path_len)))
    return 0;
  if (is_path(path, path_len, "lineup.post")) {
    handle_scan(c, query);
  } else if (strcasecmp(c->http_req->method, "GET") != 0 && strcasecmp(c->http_req->method, "HEAD") != 0) {
    http_send_405(c, "GET, HEAD");
  } else if (is_path(path, path_len, "lineup_status.json")) {
    send_lineup_status(c);
  } else if (starts_with(path, path_len, "auto/v")) {
    serve_channel_number(c, path + strlen("auto/v"), path_len - strlen("auto/v"), client_addr);
  } else if (has_key && is_path(path, path_len, "epg.xml")) {
    connection_serve_epg(c, 0);
  } else if (has_key && is_path(path, path_len, "epg.xml.gz")) {
    connection_serve_epg(c, 1);
  } else if (!is_endpoint(path, path_len)) {
    /* Only live channels, the key does not open catch-up */
    if (!starts_with(path, path_len, "live/") || !lan_media_route(c, path, path_len, client_addr))
      http_send_404(c);
  } else if (request_base_url(c, base, sizeof(base)) != 0) {
    http_send_500(c);
  } else if (is_path(path, path_len, "discover.json")) {
    send_discover(c, base);
  } else if (is_path(path, path_len, "lineup.json")) {
    send_lineup(c, base);
  } else {
    send_device_xml(c, base);
  }
  return 1;
}

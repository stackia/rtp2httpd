#include "hdhomerun.h"
#include "channel.h"
#include "configuration.h"
#include "http.h"
#include "lan.h"
#include "lan_media.h"
#include "lan_services.h"
#include "poller.h"
#include "rtp2httpd.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include "worker.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

/* A widely emulated model without the legacy control protocol */
#define HDHR_MANUFACTURER "Silicondust"
#define HDHR_MODEL "HDTC-2US"
#define HDHR_FIRMWARE_NAME "hdhomeruntc_atsc"
#define HDHR_FIRMWARE_VERSION "20150826"
#define HDHR_DEVICE_ID_PREFIX 0x105u

#define KEY_PREFIX "hdhomerun/"
#define KEY_LEN 32
#define KEY_ROUNDS 4096

/* Discovery protocol, see hdhomerun_pkt.h in libhdhomerun */
#define DISCOVERY_PORT 65001
#define DISCOVERY_RETRY_MS 10000
#define DISCOVERY_MAX_BATCH 32
#define PKT_HEADER_SIZE 4
#define PKT_CRC_SIZE 4
#define PKT_MAX_SIZE 1460
#define PKT_TYPE_DISCOVER_REQ 0x0002
#define PKT_TYPE_DISCOVER_RPY 0x0003
#define TAG_DEVICE_TYPE 0x01
#define TAG_DEVICE_ID 0x02
#define TAG_TUNER_COUNT 0x10
#define TAG_LINEUP_URL 0x27
#define TAG_BASE_URL 0x2A
#define TAG_MULTI_TYPE 0x2D
#define DEVICE_TYPE_TUNER 0x00000001u
#define DISCOVER_WILDCARD 0xFFFFFFFFu

static int discovery_fd = -1;
static int64_t discovery_retry_at = 0;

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

static int token_required(void) { return config.r2h_token && config.r2h_token[0] != '\0'; }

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

/* ---------- Response text ---------- */

typedef struct {
  char *data;
  size_t len;
  size_t size;
  int failed;
} text_t;

static void text_reserve(text_t *text, size_t extra) {
  size_t size = text->size ? text->size : 1024;
  char *data;

  if (text->failed || text->len + extra + 1 <= text->size)
    return;
  while (size < text->len + extra + 1)
    size *= 2;
  data = realloc(text->data, size);
  if (!data) {
    text->failed = 1;
    return;
  }
  text->data = data;
  text->size = size;
}

static void text_append(text_t *text, const char *value) {
  size_t len = strlen(value);

  text_reserve(text, len);
  if (text->failed)
    return;
  memcpy(text->data + text->len, value, len + 1);
  text->len += len;
}

/* Append a quoted JSON string */
static void text_append_json(text_t *text, const char *value) {
  text_append(text, "\"");
  for (; *value; value++) {
    unsigned char ch = (unsigned char)*value;
    char escaped[8];
    if (ch == '"' || ch == '\\')
      snprintf(escaped, sizeof(escaped), "\\%c", ch);
    else if (ch < 0x20 || ch == 0x7F)
      snprintf(escaped, sizeof(escaped), "\\u%04x", ch);
    else
      snprintf(escaped, sizeof(escaped), "%c", ch);
    text_append(text, escaped);
  }
  text_append(text, "\"");
}

static void text_append_json_field(text_t *text, const char *name, const char *value) {
  text_append_json(text, name);
  text_append(text, ":");
  text_append_json(text, value);
  text_append(text, ",");
}

static void text_append_xml(text_t *text, const char *tag, const char *value) {
  text_append(text, "<");
  text_append(text, tag);
  text_append(text, ">");
  for (; *value; value++) {
    char plain[2] = {*value, '\0'};
    /* XML 1.0 has no representation for control characters */
    text_append(text, *value == '&'                                 ? "&amp;"
                      : *value == '<'                               ? "&lt;"
                      : *value == '>'                               ? "&gt;"
                      : (unsigned char)*value < 0x20 ? " "
                                                                    : plain);
  }
  text_append(text, "</");
  text_append(text, tag);
  text_append(text, ">");
}

/* Send the text and release it */
static void send_text(connection_t *c, text_t *text, const char *content_type) {
  char headers[64];

  if (text->failed) {
    http_send_500(c);
  } else {
    snprintf(headers, sizeof(headers), "Content-Length: %zu\r\nCache-Control: no-cache\r\n", text->len);
    send_http_headers(c, STATUS_200, content_type, headers);
    http_send_body(c, (const uint8_t *)text->data, text->len);
  }
  free(text->data);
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
  if (token_required())
    written = snprintf(out, out_size, "%s" KEY_PREFIX "%s", base, access_key());
  else
    written = snprintf(out, out_size, "%.*s", (int)strlen(base) - 1, base);
  free(base);
  return written > 0 && (size_t)written < out_size ? 0 : -1;
}

static void send_discover(connection_t *c, const char *base) {
  text_t text = {0};
  char value[1100];

  text_append(&text, "{");
  text_append_json_field(&text, "FriendlyName", lan_device_name());
  text_append_json_field(&text, "Manufacturer", HDHR_MANUFACTURER);
  text_append_json_field(&text, "ModelNumber", HDHR_MODEL);
  text_append_json_field(&text, "FirmwareName", HDHR_FIRMWARE_NAME);
  text_append_json_field(&text, "FirmwareVersion", HDHR_FIRMWARE_VERSION);
  snprintf(value, sizeof(value), "%08X", (unsigned)device_id());
  text_append_json_field(&text, "DeviceID", value);
  text_append_json_field(&text, "DeviceAuth", "");
  text_append_json_field(&text, "BaseURL", base);
  snprintf(value, sizeof(value), "%s/lineup.json", base);
  text_append_json_field(&text, "LineupURL", value);
  snprintf(value, sizeof(value), "\"TunerCount\":%d}", config.maxclients);
  text_append(&text, value);
  send_text(c, &text, "application/json");
}

static void send_lineup(connection_t *c, const char *base) {
  text_t text = {0};
  int first = 1;

  /* An empty lineup would make the client drop its channels */
  if (!channel_index_ready()) {
    http_send_503(c);
    return;
  }

  text_append(&text, "[");
  for (size_t i = 0; i < channel_count(); i++) {
    const channel_t *channel = channel_at(i);
    char url[1100];

    if (!channel_preferred_source(channel))
      continue;
    text_append(&text, first ? "{" : ",{");
    first = 0;
    text_append_json_field(&text, "GuideNumber", channel->number);
    text_append_json_field(&text, "GuideName", channel->name);
    /* The ID survives renumbering, unlike auto/v<number> */
    snprintf(url, sizeof(url), "%s/live/%s.ts", base, channel->id);
    text_append(&text, "\"URL\":");
    text_append_json(&text, url);
    text_append(&text, "}");
  }
  text_append(&text, "]");
  send_text(c, &text, "application/json");
}

/* The lineup always reflects the playlist, so there is nothing to scan. Only
 * the first load of an external M3U is reported as a scan in progress. */
static void send_lineup_status(connection_t *c) {
  text_t text = {0};

  text_append(&text, channel_index_ready() ? "{\"ScanInProgress\":0," : "{\"ScanInProgress\":1,");
  text_append(&text, "\"ScanPossible\":1,\"Source\":\"Cable\",\"SourceList\":[\"Cable\"]}");
  send_text(c, &text, "application/json");
}

static void handle_scan(connection_t *c, const char *query) {
  char action[16];

  if (strcasecmp(c->http_req->method, "POST") != 0) {
    send_http_headers(c, STATUS_405, NULL, "Allow: POST\r\nContent-Length: 0\r\n");
    connection_queue_output_and_flush(c, NULL, 0);
    return;
  }
  if (!query || http_parse_query_param(query + 1, "scan", action, sizeof(action)) != 0 ||
      (strcmp(action, "start") != 0 && strcmp(action, "abort") != 0)) {
    http_send_400(c);
    return;
  }
  send_http_headers(c, STATUS_200, NULL, "Content-Length: 0\r\n");
  connection_queue_output_and_flush(c, NULL, 0);
}

static void send_device_xml(connection_t *c, const char *base) {
  text_t text = {0};
  char uuid[LAN_UUID_SIZE];
  char value[64];

  text_append(&text, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                     "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
                     "<specVersion><major>1</major><minor>0</minor></specVersion>");
  text_append_xml(&text, "URLBase", base);
  text_append(&text, "<device><deviceType>urn:schemas-upnp-org:device:MediaServer:1</deviceType>");
  text_append_xml(&text, "friendlyName", lan_device_name());
  text_append_xml(&text, "manufacturer", HDHR_MANUFACTURER);
  text_append_xml(&text, "modelName", HDHR_MODEL);
  text_append_xml(&text, "modelNumber", HDHR_MODEL);
  snprintf(value, sizeof(value), "%08X", (unsigned)device_id());
  text_append_xml(&text, "serialNumber", value);
  lan_device_uuid("hdhomerun", uuid);
  snprintf(value, sizeof(value), "uuid:%s", uuid);
  text_append_xml(&text, "UDN", value);
  text_append(&text, "</device></root>\n");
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

  if (!token_required() || *path_len <= full_len || !starts_with(*path, *path_len, KEY_PREFIX) ||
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
  c->lan_media = 1;
  connection_serve_live(c, source->service_path, client_addr);
}

void hdhomerun_route(connection_t *c, const char *path, size_t path_len, const char *query, const char *client_addr) {
  char base[1024];
  int has_key = strip_key(&path, &path_len) == 0;

  if (is_path(path, path_len, "lineup.post")) {
    handle_scan(c, query);
  } else if (strcasecmp(c->http_req->method, "GET") != 0 && strcasecmp(c->http_req->method, "HEAD") != 0) {
    send_http_headers(c, STATUS_405, NULL, "Allow: GET, HEAD\r\nContent-Length: 0\r\n");
    connection_queue_output_and_flush(c, NULL, 0);
  } else if (is_path(path, path_len, "lineup_status.json")) {
    send_lineup_status(c);
  } else if (starts_with(path, path_len, "auto/v")) {
    serve_channel_number(c, path + strlen("auto/v"), path_len - strlen("auto/v"), client_addr);
  } else if (has_key && is_path(path, path_len, "epg.xml")) {
    connection_serve_epg(c, 0);
  } else if (has_key && is_path(path, path_len, "epg.xml.gz")) {
    connection_serve_epg(c, 1);
  } else if (has_key && lan_media_match(path, path_len)) {
    lan_media_route(c, path, path_len, client_addr);
  } else if (!is_endpoint(path, path_len)) {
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
}

/* ---------- Discovery ---------- */

static uint32_t read_u32(const uint8_t *p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* CRC-32 as used by Ethernet */
static uint32_t packet_crc(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFu;

  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; bit++)
      crc = crc & 1 ? crc >> 1 ^ 0xEDB88320u : crc >> 1;
  }
  return crc ^ 0xFFFFFFFFu;
}

/* @return 1 if the packet is a valid discovery request that asks for us */
static int request_matches(const uint8_t *packet, size_t len) {
  size_t end = len - PKT_CRC_SIZE;
  size_t pos = PKT_HEADER_SIZE;
  uint32_t crc;

  if (len < PKT_HEADER_SIZE + PKT_CRC_SIZE || (packet[0] << 8 | packet[1]) != PKT_TYPE_DISCOVER_REQ ||
      (size_t)(packet[2] << 8 | packet[3]) != len - PKT_HEADER_SIZE - PKT_CRC_SIZE)
    return 0;
  crc = (uint32_t)packet[end] | (uint32_t)packet[end + 1] << 8 | (uint32_t)packet[end + 2] << 16 |
        (uint32_t)packet[end + 3] << 24;
  if (crc != packet_crc(packet, end))
    return 0;

  while (pos + 2 <= end) {
    uint8_t tag = packet[pos++];
    size_t value_len = packet[pos++];

    if (value_len & 0x80) {
      if (pos >= end)
        return 0;
      value_len = (value_len & 0x7F) | (size_t)packet[pos++] << 7;
    }
    if (value_len > end - pos)
      return 0;

    if (tag == TAG_DEVICE_TYPE || tag == TAG_MULTI_TYPE) {
      int found = 0;
      for (size_t i = 0; i + 4 <= value_len; i += 4) {
        uint32_t type = read_u32(packet + pos + i);
        found |= type == DEVICE_TYPE_TUNER || type == DISCOVER_WILDCARD;
      }
      if (!found)
        return 0;
    } else if (tag == TAG_DEVICE_ID && value_len == 4) {
      uint32_t id = read_u32(packet + pos);
      if (id != DISCOVER_WILDCARD && id != device_id())
        return 0;
    }
    pos += value_len;
  }
  return 1;
}

static size_t put_tag(uint8_t *packet, size_t pos, uint8_t tag, const void *value, size_t len) {
  packet[pos++] = tag;
  if (len > 0x7F) {
    packet[pos++] = (uint8_t)(len & 0x7F) | 0x80;
    packet[pos++] = (uint8_t)(len >> 7);
  } else {
    packet[pos++] = (uint8_t)len;
  }
  memcpy(packet + pos, value, len);
  return pos + len;
}

/* @return Packet length, 0 if the device is not reachable through this address */
static size_t build_reply(struct in_addr local, uint8_t packet[PKT_MAX_SIZE]) {
  uint32_t type = htonl(DEVICE_TYPE_TUNER);
  uint32_t id = htonl(device_id());
  uint8_t tuners = (uint8_t)(config.maxclients > 255 ? 255 : config.maxclients);
  char base[512];
  char lineup[600];
  size_t pos = PKT_HEADER_SIZE;
  uint32_t crc;

  if (lan_build_base_url(local, base, sizeof(base)) != 0)
    return 0;
  snprintf(lineup, sizeof(lineup), "%slineup.json", base);

  pos = put_tag(packet, pos, TAG_DEVICE_TYPE, &type, sizeof(type));
  pos = put_tag(packet, pos, TAG_DEVICE_ID, &id, sizeof(id));
  pos = put_tag(packet, pos, TAG_BASE_URL, base, strlen(base) - 1);
  pos = put_tag(packet, pos, TAG_TUNER_COUNT, &tuners, sizeof(tuners));
  pos = put_tag(packet, pos, TAG_LINEUP_URL, lineup, strlen(lineup));

  packet[0] = PKT_TYPE_DISCOVER_RPY >> 8;
  packet[1] = PKT_TYPE_DISCOVER_RPY & 0xFF;
  packet[2] = (uint8_t)((pos - PKT_HEADER_SIZE) >> 8);
  packet[3] = (uint8_t)(pos - PKT_HEADER_SIZE);
  crc = packet_crc(packet, pos);
  for (int i = 0; i < PKT_CRC_SIZE; i++)
    packet[pos++] = (uint8_t)(crc >> (8 * i));
  return pos;
}

static void handle_discovery(int fd, uint32_t events, void *user_data) {
  (void)events;
  (void)user_data;

  /* The socket is level-triggered, so the rest of a burst is reported again */
  for (int i = 0; i < DISCOVERY_MAX_BATCH; i++) {
    uint8_t packet[PKT_MAX_SIZE];
    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    lan_interface_t interface;
    size_t reply_len;
    ssize_t len = recvfrom(fd, packet, sizeof(packet), 0, (struct sockaddr *)&peer, &peer_len);

    if (len < 0) {
      if (errno == EINTR)
        continue;
      return;
    }
    if (peer.sin_family != AF_INET || !request_matches(packet, (size_t)len) ||
        lan_find_interface(peer.sin_addr, &interface) != 0)
      continue;

    reply_len = build_reply(interface.addr, packet);
    if (reply_len == 0)
      continue;
    logger(LOG_DEBUG, "HDHomeRun: discovery request from %s on %s", inet_ntoa(peer.sin_addr), interface.name);
    if (sendto(fd, packet, reply_len, 0, (struct sockaddr *)&peer, peer_len) < 0)
      logger(LOG_DEBUG, "HDHomeRun: failed to answer discovery request: %s", strerror(errno));
  }
}

static int open_discovery_socket(void) {
  struct sockaddr_in addr;
  const int on = 1;
  int fd = socket(AF_INET, SOCK_DGRAM, 0);

  if (fd < 0)
    return -1;
  /* Lets several instances on one machine receive the broadcasts */
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#if defined(SO_REUSEPORT) && !defined(__linux__)
  setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
#endif

  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(DISCOVERY_PORT);
  if (connection_set_nonblocking(fd) < 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      worker_add_fd(fd, POLLER_IN | POLLER_LEVEL, handle_discovery, NULL) < 0) {
    int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return -1;
  }
  return fd;
}

void hdhomerun_discovery_stop(void) {
  if (discovery_fd < 0)
    return;
  worker_remove_fd(discovery_fd);
  close(discovery_fd);
  discovery_fd = -1;
}

void hdhomerun_discovery_update(void) {
  int wanted = worker_id == LAN_OWNER_WORKER_ID && config.hdhomerun && config.hdhomerun_discovery;

  discovery_retry_at = 0;
  if (wanted && token_required()) {
    /* Announcing the key would hand it to everyone in the LAN */
    logger(LOG_WARN, "HDHomeRun discovery is unavailable while r2h-token is set, add the device manually");
    wanted = 0;
  }
  if (!wanted) {
    hdhomerun_discovery_stop();
    return;
  }
  if (discovery_fd >= 0)
    return;

  discovery_fd = open_discovery_socket();
  if (discovery_fd < 0) {
    logger(LOG_WARN, "HDHomeRun: cannot listen for discovery on UDP port %d: %s, retrying", DISCOVERY_PORT,
           strerror(errno));
    discovery_retry_at = get_time_ms() + DISCOVERY_RETRY_MS;
    return;
  }
  logger(LOG_INFO, "HDHomeRun: answering discovery on UDP port %d as device %08X", DISCOVERY_PORT,
         (unsigned)device_id());
}

void hdhomerun_discovery_tick(int64_t now) {
  if (discovery_retry_at > 0 && now >= discovery_retry_at)
    hdhomerun_discovery_update();
}

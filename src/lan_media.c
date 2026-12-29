#include "lan_media.h"
#include "channel.h"
#include "configuration.h"
#include "dlna_dmc.h"
#include "http.h"
#include "lan.h"
#include "lan_services.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LIVE_PREFIX "live/"
#define CATCHUP_PREFIX "catchup/"
#define MEDIA_SUFFIX ".ts"
#define TICKET_LEN 32

static int make_ticket(const char *id, char ticket[TICKET_LEN + 1]) {
  size_t secret_len;
  const uint8_t *secret = lan_secret(&secret_len);
  char message[LAN_MEDIA_ID_SIZE + 1024];
  uint8_t digest[16];
  int len;

  if (!secret)
    return -1;
  len = snprintf(message, sizeof(message), "%s\n%s", id, config.r2h_token);
  if (len < 0 || (size_t)len >= sizeof(message))
    return -1;
  hmac_md5(secret, secret_len, (const uint8_t *)message, (size_t)len, digest);
  md5_to_hex(digest, ticket);
  return 0;
}

int lan_media_build_url(const char *base_url, const char *id, char *out, size_t out_size) {
  char ticket[TICKET_LEN + 1] = "";
  int written;

  if (lan_token_required() && make_ticket(id, ticket) != 0)
    return -1;
  const char *prefix = strchr(id, '/') ? CATCHUP_PREFIX : LIVE_PREFIX;
  written = snprintf(out, out_size, "%s%s%s%s%s" MEDIA_SUFFIX, base_url, prefix, id, ticket[0] ? "/" : "", ticket);
  return written > 0 && (size_t)written < out_size ? 0 : -1;
}

int lan_media_valid_range(const char *range) {
  size_t first = strspn(range, "0123456789");
  if (!first || first > 10 || range[first] != '-')
    return 0;
  const char *end = range + first + 1;
  size_t last = strspn(end, "0123456789");
  if (!last || last > 10 || end[last])
    return 0;

  long long begin_time = strtoll(range, NULL, 10);
  long long end_time = strtoll(end, NULL, 10);
  return begin_time > 0 && begin_time < end_time && end_time <= (long long)time(NULL);
}

typedef struct {
  char id[LAN_MEDIA_ID_SIZE];
  char ticket[TICKET_LEN + 1];
  const char *range; /* Inside id, NULL for live */
  const char *service_path;
} media_request_t;

/* Parse the path only. A renderer must not be able to override the programme
 * through a query parameter or use a channel ID to select a different line. */
static int parse_path(const char *path, size_t path_len, media_request_t *request) {
  int catchup = config.dlna_dmc && path_len >= strlen(CATCHUP_PREFIX) &&
                memcmp(path, CATCHUP_PREFIX, strlen(CATCHUP_PREFIX)) == 0;
  const char *prefix = catchup ? CATCHUP_PREFIX : LIVE_PREFIX;
  size_t prefix_len = strlen(prefix);
  size_t suffix_len = strlen(MEDIA_SUFFIX);
  char source_id[CHANNEL_ID_LEN + 1];
  const channel_source_t *source;

  if (path_len < prefix_len + CHANNEL_ID_LEN + suffix_len || memcmp(path, prefix, prefix_len) != 0 ||
      memcmp(path + path_len - suffix_len, MEDIA_SUFFIX, suffix_len) != 0)
    return -1;
  path += prefix_len;
  size_t len = path_len - prefix_len - suffix_len;
  request->ticket[0] = '\0';
  if (len >= CHANNEL_ID_LEN + 1 + TICKET_LEN && path[len - TICKET_LEN - 1] == '/') {
    len -= TICKET_LEN + 1;
    snprintf(request->ticket, sizeof(request->ticket), "%.*s", TICKET_LEN, path + len + 1);
  }
  if (len >= sizeof(request->id) || (!catchup && len != CHANNEL_ID_LEN))
    return -1;
  snprintf(request->id, sizeof(request->id), "%.*s", (int)len, path);
  snprintf(source_id, sizeof(source_id), "%.*s", CHANNEL_ID_LEN, path);
  request->range = NULL;
  if (catchup) {
    if (request->id[CHANNEL_ID_LEN] != '/')
      return -1;
    request->range = request->id + CHANNEL_ID_LEN + 1;
    if (!lan_media_valid_range(request->range))
      return -1;
    source = channel_find_source(source_id, NULL);
    request->service_path = source ? source->catchup_path : NULL;
  } else {
    const channel_t *channel = channel_find(source_id);
    source = channel ? channel_preferred_source(channel) : channel_find_source(source_id, NULL);
    request->service_path = source ? source->service_path : NULL;
  }
  return request->service_path ? 0 : -1;
}

int lan_media_match(const char *path, size_t path_len) {
  media_request_t request;
  char expected[TICKET_LEN + 1];

  if (!config.hdhomerun && !config.dlna_dmc && (!config.dlna_dms || lan_token_required()))
    return 0;
  if (parse_path(path, path_len, &request) != 0)
    return 0;
  if (lan_token_required() && request.ticket[0] && make_ticket(request.id, expected) == 0 &&
      constant_time_equal(request.ticket, expected))
    return LAN_ROUTE_DEVICE | LAN_ROUTE_AUTHORIZED;
  return LAN_ROUTE_DEVICE;
}

void lan_media_route(connection_t *c, const char *path, size_t path_len, const char *client_addr) {
  media_request_t request;

  if (parse_path(path, path_len, &request) != 0) {
    http_send_404(c);
    return;
  }
  c->lan_media = 1;
  connection_serve_lan(c, request.service_path, request.range, client_addr);
  if (config.dlna_dmc && c->streaming)
    dlna_dmc_track_stream(c, request.id);
}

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

#define RESOURCE_PREFIX "hls/"
#define CAST_PREFIX "cast/"
#define LIVE_PREFIX "live/"
#define CATCHUP_PREFIX "catchup/"
#define MEDIA_SUFFIX ".ts"
#define TICKET_LEN 32
/* Scope of a resource: the media ID of a cast, or LIVE_PREFIX and a source ID */
#define SCOPE_SIZE (sizeof(LIVE_PREFIX) + LAN_MEDIA_ID_SIZE)

/* Whether any feature hands out live URLs */
static int live_enabled(void) {
  return config.hdhomerun || config.dlna_dmc || (config.dlna_dms && !lan_token_required());
}

static int make_ticket(const char *scope, const char *id, char ticket[TICKET_LEN + 1]) {
  size_t secret_len;
  const uint8_t *secret = lan_secret(&secret_len);
  char message[HTTP_URL_BUFFER_SIZE + 1024];
  uint8_t digest[16];
  int len;

  if (!secret)
    return -1;
  len = snprintf(message, sizeof(message), "%s%s\n%s", scope, id, lan_token_required() ? config.r2h_token : "");
  if (len < 0 || (size_t)len >= sizeof(message))
    return -1;
  hmac_md5(secret, secret_len, (const uint8_t *)message, (size_t)len, digest);
  md5_to_hex(digest, ticket);
  return 0;
}

int lan_media_build_url(const char *base_url, const char *id, const char *suffix, char *out, size_t out_size) {
  char ticket[TICKET_LEN + 1] = "";
  int written;

  if (lan_token_required() && make_ticket("", id, ticket) != 0)
    return -1;
  const char *prefix = strchr(id, '/') ? CATCHUP_PREFIX : suffix ? CAST_PREFIX : LIVE_PREFIX;
  written = snprintf(out, out_size, "%s%s%s%s%s%s", base_url, prefix, id, ticket[0] ? "/" : "", ticket,
                     suffix ? suffix : MEDIA_SUFFIX);
  return written > 0 && (size_t)written < out_size ? 0 : -1;
}

/* A playlist can outlive its HTTP connection and its children may land on
 * other workers. Sign each exact URI together with the original selection.
 * Never put the global token in the rewritten playlist. */
int lan_media_resource_url(const char *scope, const char *url, char *out, size_t size) {
  char payload[HTTP_URL_BUFFER_SIZE], ticket[TICKET_LEN + 1];
  if (strncasecmp(url, "http://", 7) != 0)
    return -1;
  char *encoded = http_url_encode_component(url + 7);
  if (!encoded)
    return -1;
  int n = snprintf(payload, sizeof(payload), "%s/%s", scope, encoded);
  free(encoded);
  if (n < 0 || (size_t)n >= sizeof(payload) || make_ticket(RESOURCE_PREFIX, payload, ticket) < 0)
    return -1;
  n = snprintf(out, size, "%s/" RESOURCE_PREFIX "%s/%s", config.app_path_prefix ? config.app_path_prefix : "", ticket,
               payload);
  return n > 0 && (size_t)n < size && n < HTTP_URL_BUFFER_SIZE ? 0 : -1;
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
  const channel_source_t *source;
  const char *service_path;
  int cast;
} media_request_t;

/* This route accepts only signed playlist children even without r2h-token. */
static int is_resource(const char *path, size_t len) {
  const size_t offset = strlen(RESOURCE_PREFIX);
  if (!live_enabled() || len <= offset + TICKET_LEN + 1 || memcmp(path, RESOURCE_PREFIX, offset) != 0 ||
      path[offset + TICKET_LEN] != '/')
    return 0;
  /* Resources of a cast must not outlast casting */
  if (!config.dlna_dmc && strncmp(path + offset + TICKET_LEN + 1, LIVE_PREFIX, strlen(LIVE_PREFIX)) != 0)
    return 0;
  char expected[TICKET_LEN + 1], ticket[TICKET_LEN + 1];
  snprintf(ticket, sizeof(ticket), "%.*s", TICKET_LEN, path + offset);
  if (path[len] || make_ticket(RESOURCE_PREFIX, path + offset + TICKET_LEN + 1, expected) < 0 ||
      !constant_time_equal(ticket, expected))
    return -1;
  return 1;
}

/* Parse the path only. A renderer must not be able to override the programme
 * through a query parameter or use a channel ID to select a different line. */
static int parse_path(const char *path, size_t path_len, media_request_t *request) {
  int catchup = config.dlna_dmc && path_len >= strlen(CATCHUP_PREFIX) &&
                memcmp(path, CATCHUP_PREFIX, strlen(CATCHUP_PREFIX)) == 0;
  int cast = config.dlna_dmc && path_len >= strlen(CAST_PREFIX) && memcmp(path, CAST_PREFIX, strlen(CAST_PREFIX)) == 0;
  request->cast = cast || catchup;
  const char *prefix = catchup ? CATCHUP_PREFIX : cast ? CAST_PREFIX : LIVE_PREFIX;
  size_t prefix_len = strlen(prefix);
  char source_id[CHANNEL_ID_LEN + 1];
  const channel_source_t *source;

  if (!live_enabled())
    return -1;
  if (path_len < prefix_len + CHANNEL_ID_LEN || memcmp(path, prefix, prefix_len) != 0)
    return -1;
  const char *dot = memchr(path, '.', path_len);
  if (!dot || dot - path < (ptrdiff_t)(prefix_len + CHANNEL_ID_LEN))
    return -1;
  size_t suffix_len = path_len - (size_t)(dot - path);
  if (suffix_len < 2 || memchr(dot, '/', suffix_len))
    return -1;
  path += prefix_len;
  size_t len = path_len - prefix_len - suffix_len;
  request->ticket[0] = '\0';
  if (len >= CHANNEL_ID_LEN + 1 + TICKET_LEN && path[len - TICKET_LEN - 1] == '/') {
    /* Only authenticated casts issue tickets. A shared /live/ route may
     * outlast casting when the tuner stays enabled across a reload. */
    if (!config.dlna_dmc || !lan_token_required())
      return -1;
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
    const channel_t *channel = cast ? NULL : channel_find(source_id);
    source = channel ? channel_preferred_source(channel) : channel_find_source(source_id, NULL);
    request->service_path = source ? source->service_path : NULL;
  }
  request->source = source;
  return request->service_path ? 0 : -1;
}

int lan_media_match(const char *path, size_t path_len) {
  media_request_t request;
  char expected[TICKET_LEN + 1];

  if (is_resource(path, path_len) > 0)
    return LAN_ROUTE_DEVICE | LAN_ROUTE_AUTHORIZED;
  if (parse_path(path, path_len, &request) != 0)
    return 0;
  if (request.ticket[0] && make_ticket("", request.id, expected) == 0 && constant_time_equal(request.ticket, expected))
    return LAN_ROUTE_DEVICE | LAN_ROUTE_AUTHORIZED;
  return LAN_ROUTE_DEVICE;
}

void lan_media_serve_live(connection_t *c, const channel_source_t *source, const char *client_addr) {
  char scope[SCOPE_SIZE];

  c->lan_media = 1;
  /* Answer HEAD as announced, without tuning in, unless the source names a
   * format whose headers only the upstream knows */
  if (source->format || strcmp(c->http_req->method, "HEAD") != 0) {
    snprintf(scope, sizeof(scope), LIVE_PREFIX "%s", source->id);
    if (!(c->media_id = strdup(scope))) {
      http_send_500(c);
      return;
    }
  }
  connection_serve_lan(c, source->service_path, NULL, client_addr);
}

int lan_media_route(connection_t *c, const char *path, size_t path_len, const char *client_addr) {
  media_request_t request;

  int resource = is_resource(path, path_len);
  if (resource < 0) {
    http_send_404(c);
    return 1;
  }
  if (!resource && parse_path(path, path_len, &request) != 0)
    return 0;
  if (strcmp(c->http_req->method, "GET") != 0 && strcmp(c->http_req->method, "HEAD") != 0) {
    http_send_405(c, "GET, HEAD");
    return 1;
  }
  c->lan_media = 1;
  if (resource) {
    const char *payload = path + strlen(RESOURCE_PREFIX) + TICKET_LEN + 1;
    const char *split = strrchr(payload, '/');
    char url[HTTP_URL_BUFFER_SIZE], scope[SCOPE_SIZE];
    if (!split || (size_t)(split - payload) >= sizeof(scope) || !split[1]) {
      http_send_400(c);
      return 1;
    }
    snprintf(scope, sizeof(scope), "%.*s", (int)(split - payload), payload);
    snprintf(url, sizeof(url), "http://%s", split + 1);
    if (http_url_decode_text(url) < 0 || !(c->media_id = strdup(scope))) {
      http_send_400(c);
      return 1;
    }
    c->media_resource = 1;
    connection_serve_media_resource(c, url, client_addr);
    return 1;
  }
  if (!request.cast) {
    lan_media_serve_live(c, request.source, client_addr);
  } else if ((c->media_id = strdup(request.id))) {
    connection_serve_lan(c, request.service_path, request.range, client_addr);
  } else {
    http_send_500(c);
  }
  if (config.dlna_dmc && c->streaming)
    dlna_dmc_track_stream(c, request.id);
  return 1;
}

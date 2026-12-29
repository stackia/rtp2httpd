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
#include <string.h>

#define LIVE_PREFIX "live/"
#define LIVE_SUFFIX ".ts"
#define TICKET_LEN 32

static int make_ticket(const char *id, char ticket[TICKET_LEN + 1]) {
  size_t secret_len;
  const uint8_t *secret = lan_secret(&secret_len);
  char message[CHANNEL_ID_LEN + 1 + 1024];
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
  written = snprintf(out, out_size, "%s" LIVE_PREFIX "%s%s%s" LIVE_SUFFIX, base_url, id, ticket[0] ? "/" : "", ticket);
  return written > 0 && (size_t)written < out_size ? 0 : -1;
}

/* Split "live/<id>[/<ticket>].ts" and look up the source the ID stands for. */
static const channel_source_t *parse_path(const char *path, size_t path_len, char id[CHANNEL_ID_LEN + 1],
                                          char ticket[TICKET_LEN + 1]) {
  const size_t prefix_len = strlen(LIVE_PREFIX);
  const size_t suffix_len = strlen(LIVE_SUFFIX);
  const channel_t *channel;
  size_t rest;

  if (path_len < prefix_len + CHANNEL_ID_LEN + suffix_len || memcmp(path, LIVE_PREFIX, prefix_len) != 0 ||
      memcmp(path + path_len - suffix_len, LIVE_SUFFIX, suffix_len) != 0)
    return NULL;
  path += prefix_len;
  snprintf(id, CHANNEL_ID_LEN + 1, "%.*s", CHANNEL_ID_LEN, path);

  rest = path_len - prefix_len - suffix_len - CHANNEL_ID_LEN;
  if (rest == 0)
    ticket[0] = '\0';
  else if (rest == TICKET_LEN + 1 && path[CHANNEL_ID_LEN] == '/')
    snprintf(ticket, TICKET_LEN + 1, "%.*s", TICKET_LEN, path + CHANNEL_ID_LEN + 1);
  else
    return NULL;

  channel = channel_find(id);
  return channel ? channel_preferred_source(channel) : channel_find_source(id, NULL);
}

int lan_media_match(const char *path, size_t path_len) {
  char id[CHANNEL_ID_LEN + 1];
  char ticket[TICKET_LEN + 1];
  char expected[TICKET_LEN + 1];

  if (!config.hdhomerun && !config.dlna_dmc && (!config.dlna_dms || lan_token_required()))
    return 0;
  if (!parse_path(path, path_len, id, ticket))
    return 0;
  if (lan_token_required() && ticket[0] && make_ticket(id, expected) == 0 && constant_time_equal(ticket, expected))
    return LAN_ROUTE_DEVICE | LAN_ROUTE_AUTHORIZED;
  return LAN_ROUTE_DEVICE;
}

void lan_media_route(connection_t *c, const char *path, size_t path_len, const char *client_addr) {
  char id[CHANNEL_ID_LEN + 1];
  char ticket[TICKET_LEN + 1];
  const channel_source_t *source = parse_path(path, path_len, id, ticket);

  if (!source) {
    http_send_404(c);
    return;
  }
  c->lan_media = 1;
  connection_serve_live(c, source->service_path, client_addr);
  if (config.dlna_dmc && c->streaming)
    dlna_dmc_track_stream(c, id);
}

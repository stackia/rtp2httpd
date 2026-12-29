#include "channel.h"
#include "configuration.h"
#include "dlna_dmc.h"
#include "http.h"
#include "lan.h"
#include "utils.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* HTTP API behind the cast button of the web player, below
 * <player-page-path>/api/cast. Requests have passed the hostname and r2h-token
 * checks when they get here. */

static const char *state_name(dmc_state_t state) {
  static const char *const names[] = {
      [DMC_STATE_IDLE] = "idle",       [DMC_STATE_CONNECTING] = "connecting", [DMC_STATE_BUFFERING] = "buffering",
      [DMC_STATE_PLAYING] = "playing", [DMC_STATE_PAUSED] = "paused",         [DMC_STATE_STOPPING] = "stopping",
      [DMC_STATE_STOPPED] = "stopped", [DMC_STATE_ERROR] = "error",
  };
  return names[state];
}

static const char *error_name(dmc_error_t error) {
  static const char *const names[] = {
      [DMC_ERROR_NONE] = "",
      [DMC_ERROR_UNREACHABLE] = "unreachable",
      [DMC_ERROR_TIMEOUT] = "timeout",
      [DMC_ERROR_REJECTED] = "rejected",
      [DMC_ERROR_FORMAT] = "format",
      [DMC_ERROR_PLAYBACK_FAILED] = "playback_failed",
      [DMC_ERROR_LOST] = "lost",
      [DMC_ERROR_STOP_FAILED] = "stop_failed",
      [DMC_ERROR_NO_LISTENER] = "no_listener",
  };
  return names[error];
}

#define MAX_LIST_SIZE (256 * 1024)
#define NO_STORE "Cache-Control: no-store\r\n"

static void send_success(connection_t *c) {
  static const char json[] = "{\"success\":true}";

  http_send_response(c, STATUS_200, "application/json", NO_STORE, json, sizeof(json) - 1);
}

static void send_error(connection_t *c, http_status_t status, const char *code) {
  char json[96];

  snprintf(json, sizeof(json), "{\"success\":false,\"error\":\"%s\"}", code);
  http_send_response(c, status, "application/json", NO_STORE, json, strlen(json));
}

/* Whether an Origin ("scheme://host[:port]") names the host of a Host header */
static int same_host(const char *origin, const char *host) {
  const char *authority = strstr(origin, "://");
  int is_https = strncasecmp(origin, "https://", 8) == 0;
  size_t len = strlen(host);

  if ((!is_https && strncasecmp(origin, "http://", 7) != 0) || !authority || host[0] == '\0')
    return 0;
  authority += 3;
  if (strcasecmp(authority, host) == 0)
    return 1;
  /* A default port may be spelled out in Host only */
  return strncasecmp(authority, host, strlen(authority)) == 0 && len > strlen(authority) &&
         strcmp(host + strlen(authority), is_https ? ":443" : ":80") == 0;
}

/* Reject requests made by other websites. Every browser labels cross-origin
 * requests with Origin; Sec-Fetch-Site is decisive where it is sent, because a
 * reverse proxy may have replaced Host. cors-allow-origin does not open this
 * API: it is meant for playing streams elsewhere, not for controlling a TV. */
static int is_same_origin(const connection_t *c) {
  const http_request_t *req = c->http_req;
  char fetch_site[32];
  char origin[512];

  /* An unreadable browser header is not evidence that the header was absent. */
  if (req->raw_headers_truncated)
    return 0;
  int site = http_request_get_header(req, "Sec-Fetch-Site", fetch_site, sizeof(fetch_site));
  if (site != -1)
    return site == 0 && (strcasecmp(fetch_site, "same-origin") == 0 || strcasecmp(fetch_site, "none") == 0);
  int result = http_request_get_header(req, "Origin", origin, sizeof(origin));
  if (result != 0)
    return result == -1;
  return same_host(origin, req->hostname) || (config.xff && same_host(origin, req->x_forwarded_host));
}

/* Commands need a header that a form or an image cannot send. Together with the
 * origin check this also covers browsers that omit Origin. */
static int is_command_allowed(connection_t *c) {
  char value[8];

  if (strcasecmp(c->http_req->method, "POST") != 0) {
    send_error(c, STATUS_405, "method_not_allowed");
    return 0;
  }
  if (http_request_get_header(c->http_req, "X-R2H-Cast", value, sizeof(value)) != 0 || strcmp(value, "1") != 0) {
    send_error(c, STATUS_403, "forbidden");
    return 0;
  }
  return 1;
}

static void handle_list(connection_t *c) {
  static dmc_device_info_t devices[DMC_MAX_DEVICES];
  upnp_buf_t json;
  int searching;
  int count;

  if (strcasecmp(c->http_req->method, "GET") != 0) {
    send_error(c, STATUS_405, "method_not_allowed");
    return;
  }

  count = dlna_dmc_list(devices, &searching);
  upnp_buf_init(&json, MAX_LIST_SIZE);
  upnp_buf_appendf(&json, "{\"searching\":%s,\"devices\":[", searching ? "true" : "false");
  for (int i = 0; i < count; i++) {
    const dmc_device_info_t *device = &devices[i];
    const char *range = strchr(device->media_id, '/');
    const char *const fields[][2] = {{"id", device->id},
                                     {"name", device->name},
                                     {"model", device->model},
                                     {"state", state_name(device->state)},
                                     {"source", device->source_path},
                                     {"title", device->title},
                                     {"catchup", range ? range + 1 : ""},
                                     {"error", error_name(device->error)}};

    upnp_buf_append_str(&json, i ? ",{" : "{");
    for (size_t f = 0; f < ARRAY_SIZE(fields); f++) {
      lan_append_json(&json, fields[f][0], fields[f][1]);
      upnp_buf_append_str(&json, ",");
    }
    upnp_buf_appendf(&json, "\"elapsedMs\":%lld,\"upnpError\":%d}", (long long)device->elapsed_ms, device->upnp_error);
  }
  upnp_buf_append_str(&json, "]}");
  lan_send_text(c, STATUS_200, "application/json", NO_STORE, &json);
}

/* @return 0 if the body names a well-formed device ID, -1 otherwise */
static int read_device_id(const connection_t *c, char id[CHANNEL_ID_LEN + 1]) {
  if (http_parse_query_param(c->http_req->body, "device", id, CHANNEL_ID_LEN + 1) != 0)
    return -1;
  return strspn(id, "0123456789abcdef") == CHANNEL_ID_LEN && id[CHANNEL_ID_LEN] == '\0' ? 0 : -1;
}

static void handle_play(connection_t *c) {
  char device_id[CHANNEL_ID_LEN + 1];
  char path[DMC_SOURCE_PATH_SIZE];
  char media_id[LAN_MEDIA_ID_SIZE];
  char range[LAN_RANGE_SIZE] = "";
  const channel_source_t *source;
  const channel_t *channel;

  if (read_device_id(c, device_id) != 0 ||
      http_parse_query_param(c->http_req->body, "source", path, sizeof(path)) != 0) {
    send_error(c, STATUS_400, "invalid_request");
    return;
  }

  /* Only allow a time range on an indexed source. Do not accept upstream
   * URLs, service paths for arbitrary replays, or query overrides. */
  for (const char *field = c->http_req->body; field && *field;) {
    if (strncasecmp(field, "catchup=", 8) == 0) {
      if (range[0] || http_parse_query_param(field, "catchup", range, sizeof(range)) != 0 ||
          !lan_media_valid_range(range)) {
        send_error(c, STATUS_400, "invalid_request");
        return;
      }
    }
    field = strchr(field, '&');
    if (field)
      field++;
  }

  source = channel_find_source_by_path(path, &channel);
  if (!source) {
    if (channel_index_ready())
      send_error(c, STATUS_404, "unknown_source");
    else
      send_error(c, STATUS_503, "not_ready");
    return;
  }
  if (range[0] && !source->catchup_path) {
    send_error(c, STATUS_400, "unsupported_source");
    return;
  }
  snprintf(media_id, sizeof(media_id), "%s%s%s", source->id, range[0] ? "/" : "", range);
  if (dlna_dmc_play(device_id, media_id, source->service_path, channel->name) != 0) {
    send_error(c, STATUS_404, "unknown_device");
    return;
  }
  send_success(c);
}

static void handle_stop(connection_t *c) {
  char device_id[CHANNEL_ID_LEN + 1];

  if (read_device_id(c, device_id) != 0)
    send_error(c, STATUS_400, "invalid_request");
  else if (dlna_dmc_stop(device_id) != 0)
    send_error(c, STATUS_404, "unknown_device");
  else
    send_success(c);
}

static void handle_search(connection_t *c) {
  dlna_dmc_search();
  send_success(c);
}

int dlna_dmc_route(connection_t *c, const char *path, size_t path_len) {
  static const struct {
    const char *name;
    void (*handler)(connection_t *c);
  } commands[] = {{"/search", handle_search}, {"/play", handle_play}, {"/stop", handle_stop}};
  const char *player_route = config.player_page_route ? config.player_page_route : "player";
  char prefix[HTTP_URL_BUFFER_SIZE];
  size_t prefix_len;

  if (!config.dlna_dmc)
    return 0;
  snprintf(prefix, sizeof(prefix), "%s%sapi/cast", player_route, player_route[0] ? "/" : "");
  prefix_len = strlen(prefix);
  if (path_len < prefix_len || memcmp(path, prefix, prefix_len) != 0 ||
      (path_len > prefix_len && path[prefix_len] != '/'))
    return 0;
  path += prefix_len;
  path_len -= prefix_len;

  if (!is_same_origin(c)) {
    logger(LOG_WARN, "DMC: Rejected a cast request from another website");
    send_error(c, STATUS_403, "forbidden");
    return 1;
  }
  if (path_len == 0) {
    handle_list(c);
    return 1;
  }
  for (size_t i = 0; i < ARRAY_SIZE(commands); i++) {
    if (strlen(commands[i].name) == path_len && memcmp(commands[i].name, path, path_len) == 0) {
      if (is_command_allowed(c))
        commands[i].handler(c);
      return 1;
    }
  }
  send_error(c, STATUS_404, "not_found");
  return 1;
}

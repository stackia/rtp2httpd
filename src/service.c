#include "service.h"
#include "fcc.h"
#include "http.h"
#include "timezone.h"
#include "url_template.h"
#include "utils.h"
#include "vendor/hashmap/hashmap.h"
#include <errno.h>
#include <limits.h>
#include <net/if.h>
#include <netdb.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>

/* GLOBALS */
service_t *services = NULL;

/* RTP URL parsing helper structure */
struct rtp_url_components {
  char multicast_addr[HTTP_ADDR_COMPONENT_SIZE];
  char multicast_port[HTTP_PORT_COMPONENT_SIZE];
  char source_addr[HTTP_ADDR_COMPONENT_SIZE];
  char source_port[HTTP_PORT_COMPONENT_SIZE];
  char fcc_addr[HTTP_ADDR_COMPONENT_SIZE];
  char fcc_port[HTTP_PORT_COMPONENT_SIZE];
  int has_source;
  int has_fcc;
  fcc_type_t fcc_type; /* FCC protocol type */
  uint16_t fec_port;   /* FEC multicast port (0 if not configured) */
};

/* Service lookup hashmap for O(1) service lookup by URL */
static struct hashmap *service_map = NULL;

static void service_hashmap_free(void);
static void service_hashmap_remove(service_t *service);

/* Split "addr[:port]" or "[ipv6][:port]"; port is empty when absent. */
static int parse_address_port(const char *input, char *addr, size_t addr_size, char *port, size_t port_size) {
  const char *port_start = NULL;
  const char *addr_end;

  if (input[0] == '[') {
    input++;
    addr_end = strchr(input, ']');
    if (!addr_end)
      return -1;
    if (addr_end[1] == ':')
      port_start = addr_end + 2;
    else if (addr_end[1] != '\0')
      return -1;
  } else {
    addr_end = strrchr(input, ':');
    if (addr_end)
      port_start = addr_end + 1;
    else
      addr_end = input + strlen(input);
  }

  if ((size_t)(addr_end - input) >= addr_size || (port_start && strlen(port_start) >= port_size))
    return -1;

  memcpy(addr, input, (size_t)(addr_end - input));
  addr[addr_end - input] = '\0';
  snprintf(port, port_size, "%s", port_start ? port_start : "");
  return 0;
}

/* Parse "[source@]multicast[:port][/][?query]". url_part is modified. */
static int parse_rtp_url_components(char *url_part, struct rtp_url_components *components) {
  char *query, *at_pos;
  const char *multicast = url_part;
  size_t len;

  memset(components, 0, sizeof(*components));
  components->fcc_type = FCC_TYPE_TELECOM;

  if (http_url_decode(url_part) != 0)
    return -1;

  query = strchr(url_part, '?');
  if (query) {
    char fcc_value[HTTP_ADDR_COMPONENT_SIZE + HTTP_PORT_COMPONENT_SIZE];
    char fcc_type_value[32];
    char fec_port_value[16];

    *query++ = '\0';

    if (http_parse_query_param(query, "fcc", fcc_value, sizeof(fcc_value)) == 0) {
      if (fcc_value[0] == '\0' || parse_address_port(fcc_value, components->fcc_addr, sizeof(components->fcc_addr),
                                                     components->fcc_port, sizeof(components->fcc_port)) != 0)
        return -1;
      components->has_fcc = 1;
    }

    /* Unrecognized fcc-type and fec values keep the defaults */
    if (http_parse_query_param(query, "fcc-type", fcc_type_value, sizeof(fcc_type_value)) == 0 &&
        strcasecmp(fcc_type_value, "huawei") == 0)
      components->fcc_type = FCC_TYPE_HUAWEI;

    if (http_parse_query_param(query, "fec", fec_port_value, sizeof(fec_port_value)) == 0) {
      char *endptr;
      long port = strtol(fec_port_value, &endptr, 10);
      if (*endptr == '\0' && port > 0 && port <= 65535)
        components->fec_port = (uint16_t)port;
    }
  }

  /* Accept a trailing slash, e.g. "239.253.64.120:5140/" */
  len = strlen(url_part);
  if (len > 0 && url_part[len - 1] == '/')
    url_part[len - 1] = '\0';

  at_pos = strrchr(url_part, '@');
  if (at_pos) {
    *at_pos = '\0';
    multicast = at_pos + 1;
    if (url_part[0] == '\0' || parse_address_port(url_part, components->source_addr, sizeof(components->source_addr),
                                                  components->source_port, sizeof(components->source_port)) != 0)
      return -1;
    components->has_source = 1;
  }

  if (multicast[0] == '\0' ||
      parse_address_port(multicast, components->multicast_addr, sizeof(components->multicast_addr),
                         components->multicast_port, sizeof(components->multicast_port)) != 0)
    return -1;

  if (components->multicast_port[0] == '\0')
    snprintf(components->multicast_port, sizeof(components->multicast_port), "1234");

  return 0;
}

/* Helper: remove a query parameter in-place from a query string.
 * query_start points to '?' (may be set to NULL if query becomes empty).
 * param_start points to the first char of the parameter name.
 * value_end points past the last char of the parameter value. */
static void remove_query_param(char **query_start, char *param_start, char *value_end) {
  char *qs = *query_start;

  if (param_start == qs + 1) {
    /* First parameter */
    if (*value_end == '&') {
      memmove(qs + 1, value_end + 1, strlen(value_end + 1) + 1);
    } else {
      *qs = '\0';
      *query_start = NULL;
    }
  } else {
    /* Not first parameter, remove including preceding '&' */
    char *amp = param_start - 1;
    if (*value_end == '&') {
      memmove(amp, value_end, strlen(value_end) + 1);
    } else {
      *amp = '\0';
    }
  }
}

/* Find first occurrence of `param_name=` in the query string anchored at qs
 * (the '?' character). Returns pointer to the start of the param name, or NULL.
 * Matching is case-insensitive because r2h control parameters are treated that
 * way throughout the request path. */
static char *find_query_param(char *qs, const char *param_name, size_t name_len) {
  char *p = qs;

  if (name_len == 0)
    return NULL;

  while ((p = strcasestr(p, param_name)) != NULL) {
    int leading_ok = (p == qs + 1) || (p > qs && *(p - 1) == '&');
    int trailing_ok = (p[name_len] == '=');
    if (leading_ok && trailing_ok) {
      return p;
    }
    p++;
  }
  return NULL;
}

/* Parse a complete "UTC", "UTC+N" or "UTC-N" value */
static int parse_exact_utc_offset(const char *value, int *offset_seconds) {
  const char *end = NULL;

  return timezone_parse_utc_offset(value, offset_seconds, &end) == 0 && *end == '\0' ? 0 : -1;
}

/**
 * Parse the value of r2h-seek-mode.
 * Recognized syntax:
 *   passthrough              -> SEEK_MODE_PASSTHROUGH
 *   range[(<TZ>[/<seconds>])]
 *     where <TZ> = "UTC" / "UTC+N" / "UTC-N" (optional; empty means inherit)
 *     and <seconds> is a positive integer (optional; defaults to
 *     SEEK_MODE_DEFAULT_WINDOW_SECONDS).
 * Anything unrecognized maps to SEEK_MODE_PASSTHROUGH with a warn log.
 */
static void parse_seek_mode_value(const char *value, seek_config_t *seek) {
  if (value[0] == '\0' || strcasecmp(value, "passthrough") == 0) {
    return;
  }

  if (strncasecmp(value, "range", 5) != 0) {
    logger(LOG_WARN, "Unrecognized r2h-seek-mode value '%s', falling back to passthrough", value);
    return;
  }

  const char *rest = value + 5;
  if (rest[0] == '\0') {
    seek->mode = SEEK_MODE_RANGE;
    return;
  }

  if (rest[0] != '(') {
    logger(LOG_WARN,
           "Invalid r2h-seek-mode value '%s' (expected 'range(...)' or 'range'), "
           "falling back to passthrough",
           value);
    return;
  }

  rest++;

  const char *close = strchr(rest, ')');
  if (!close) {
    logger(LOG_WARN, "Invalid r2h-seek-mode value '%s' (missing ')'), falling back to passthrough", value);
    return;
  }

  if (close[1] != '\0') {
    logger(LOG_WARN,
           "Invalid r2h-seek-mode value '%s' (trailing characters after ')'), "
           "falling back to passthrough",
           value);
    return;
  }

  size_t inner_len = (size_t)(close - rest);
  if (inner_len >= 64) {
    logger(LOG_WARN, "r2h-seek-mode '%s' too long, falling back to passthrough", value);
    return;
  }

  char inner[64];
  memcpy(inner, rest, inner_len);
  inner[inner_len] = '\0';

  if (inner[0] == '\0') {
    seek->mode = SEEK_MODE_RANGE;
    return;
  }

  int tz_explicit = 0;
  int tz_seconds = 0;
  int window_seconds = SEEK_MODE_DEFAULT_WINDOW_SECONDS;
  char *slash = strchr(inner, '/');
  char *tz_part;
  char *secs_part;

  if (slash) {
    *slash = '\0';
    tz_part = inner;
    secs_part = slash + 1;
  } else {
    /* No slash: distinguish "TZ only" from "seconds only" by the UTC prefix. */
    if (strncasecmp(inner, "UTC", 3) == 0) {
      tz_part = inner;
      secs_part = NULL;
    } else {
      tz_part = NULL;
      secs_part = inner;
    }
  }

  if (tz_part && tz_part[0] != '\0') {
    if (parse_exact_utc_offset(tz_part, &tz_seconds) != 0) {
      logger(LOG_WARN, "Invalid TZ '%s' in r2h-seek-mode, falling back to passthrough", tz_part);
      return;
    }
    tz_explicit = 1;
  }

  if (secs_part && secs_part[0] != '\0') {
    char *endptr;
    long window = strtol(secs_part, &endptr, 10);
    if (*endptr != '\0' || window <= 0 || window > SEEK_MODE_MAX_WINDOW_SECONDS) {
      logger(LOG_WARN, "Invalid window seconds '%s' in r2h-seek-mode (must be 1-%d), falling back to passthrough",
             secs_part, SEEK_MODE_MAX_WINDOW_SECONDS);
      return;
    }
    window_seconds = (int)window;
  }

  seek->mode = SEEK_MODE_RANGE;
  seek->mode_tz_explicit = tz_explicit;
  seek->mode_tz_offset_seconds = tz_seconds;
  seek->mode_window_seconds = window_seconds;
}

static int parse_seek_offset_component(const char *value, int *out_offset_seconds) {
  char *endptr;
  long offset_val;

  if (!value || !out_offset_seconds || value[0] == '\0')
    return -1;

  errno = 0;
  offset_val = strtol(value, &endptr, 10);
  if (errno == ERANGE || endptr == value || *endptr != '\0' || offset_val < INT_MIN || offset_val > INT_MAX)
    return -1;

  *out_offset_seconds = (int)offset_val;
  return 0;
}

static int parse_seek_offset_value(char *value, int *out_begin_offset_seconds, int *out_end_offset_seconds) {
  int begin_offset_seconds;
  int end_offset_seconds;
  char *comma;

  if (!value || !out_begin_offset_seconds || !out_end_offset_seconds)
    return -1;

  comma = strchr(value, ',');
  if (!comma) {
    if (parse_seek_offset_component(value, &begin_offset_seconds) != 0)
      return -1;
    *out_begin_offset_seconds = begin_offset_seconds;
    *out_end_offset_seconds = begin_offset_seconds;
    return 0;
  }

  if (strchr(comma + 1, ','))
    return -1;

  *comma = '\0';
  if (parse_seek_offset_component(value, &begin_offset_seconds) != 0 ||
      parse_seek_offset_component(comma + 1, &end_offset_seconds) != 0) {
    return -1;
  }

  *out_begin_offset_seconds = begin_offset_seconds;
  *out_end_offset_seconds = end_offset_seconds;
  return 0;
}

int service_extract_query_param(char **query_start_ptr, const char *param_name, char *out_value, size_t out_size) {
  if (!query_start_ptr || !*query_start_ptr || !param_name || !out_value || out_size == 0)
    return 0;

  size_t name_len = strlen(param_name);
  char *match = find_query_param(*query_start_ptr, param_name, name_len);
  if (!match)
    return 0;

  char *value_start = match + name_len + 1;
  char *value_end = strchr(value_start, '&');
  if (!value_end)
    value_end = value_start + strlen(value_start);

  size_t value_len = (size_t)(value_end - value_start);
  int rc = 1;
  if (value_len >= out_size) {
    logger(LOG_WARN, "Value for query param '%s' too long (max %zu bytes), ignoring", param_name, out_size - 1);
    out_value[0] = '\0';
    rc = -1;
  } else {
    memcpy(out_value, value_start, value_len);
    out_value[value_len] = '\0';
  }

  remove_query_param(query_start_ptr, match, value_end);

  /* Strip any duplicate occurrences. A misbehaving client sending the param
   * twice would otherwise leak the second copy into the upstream URI, where
   * it could even be re-parsed before the value we just extracted. */
  while (*query_start_ptr) {
    char *dup = find_query_param(*query_start_ptr, param_name, name_len);
    if (!dup)
      break;
    char *dup_value_end = strchr(dup + name_len + 1, '&');
    if (!dup_value_end)
      dup_value_end = dup + name_len + 1 + strlen(dup + name_len + 1);
    logger(LOG_WARN, "Duplicate query param '%s' stripped to avoid upstream leak", param_name);
    remove_query_param(query_start_ptr, dup, dup_value_end);
  }

  if (rc == 1 && http_url_decode_text(out_value) != 0) {
    logger(LOG_ERROR, "Failed to decode query param '%s'", param_name);
    out_value[0] = '\0';
    return -1;
  }

  return rc;
}

/* Take the seek time out of the query: every occurrence of the parameter is
 * removed, and the first value that is not an unfilled {placeholder} wins, or
 * the first one if all are. */
static int extract_seek_value(char **query, seek_config_t *seek) {
  size_t name_len = strlen(seek->param_name);
  char *match;

  while (*query && (match = find_query_param(*query, seek->param_name, name_len)) != NULL) {
    char *start = match + name_len + 1;
    char *end = start + strcspn(start, "&");
    char *value = strndup(start, (size_t)(end - start));

    if (!value || http_url_decode_text(value) != 0) {
      logger(LOG_ERROR, "Failed to decode %s parameter value", seek->param_name);
      free(value);
      return -1;
    }
    remove_query_param(query, match, end);

    if (!seek->param_value || (strpbrk(seek->param_value, "{}") && !strpbrk(value, "{}"))) {
      free(seek->param_value);
      seek->param_value = value;
    } else {
      free(value);
    }
  }
  return 0;
}

/* Take the seek parameters (r2h-seek-* and the seek time itself) out of the
 * query string that starts at the '?' in query. */
static int extract_seek_config(char *query, seek_config_t *seek) {
  char buf[128];
  char name[128];
  int has_name;

  seek->mode_window_seconds = SEEK_MODE_DEFAULT_WINDOW_SECONDS;

  has_name = service_extract_query_param(&query, "r2h-seek-name", name, sizeof(name)) == 1;

  if (service_extract_query_param(&query, "r2h-seek-offset", buf, 32) == 1 &&
      parse_seek_offset_value(buf, &seek->begin_offset_seconds, &seek->end_offset_seconds) != 0)
    logger(LOG_WARN, "Invalid r2h-seek-offset value, ignoring");

  if (service_extract_query_param(&query, "r2h-seek-mode", buf, 96) == 1)
    parse_seek_mode_value(buf, seek);

  /* Same syntax as the User-Agent TZ/ marker, which an invalid value leaves in
   * charge */
  if (service_extract_query_param(&query, "r2h-seek-tz", buf, 32) == 1) {
    int offset_seconds;
    if (parse_exact_utc_offset(buf, &offset_seconds) == 0) {
      seek->tz_explicit = 1;
      seek->tz_offset_seconds = offset_seconds;
    } else {
      logger(LOG_WARN, "Invalid r2h-seek-tz value '%s' (expected UTC, UTC+N or UTC-N), ignoring", buf);
    }
  }

  /* Without r2h-seek-name use playseek, then tvdr, spelled as in the URL */
  if (!has_name && query) {
    static const char *const known_names[] = {"playseek", "tvdr"};
    for (size_t i = 0; i < ARRAY_SIZE(known_names) && !has_name; i++) {
      size_t len = strlen(known_names[i]);
      const char *match = find_query_param(query, known_names[i], len);
      if (match) {
        snprintf(name, sizeof(name), "%.*s", (int)len, match);
        has_name = 1;
      }
    }
  }

  if (!has_name)
    return 0;

  seek->param_name = strdup(name);
  if (!seek->param_name || extract_seek_value(&query, seek) != 0)
    return -1;

  logger(LOG_DEBUG, "Seek parameter %s: %s (offset %+d,%+d s, mode %s)", name,
         seek->param_value ? seek->param_value : "none", seek->begin_offset_seconds, seek->end_offset_seconds,
         seek->mode == SEEK_MODE_RANGE ? "range" : "passthrough");
  return 0;
}

static void extract_ifname(char **query, const char *param_name, char **out_ifname) {
  char ifname[IFNAMSIZ];

  if (service_extract_query_param(query, param_name, ifname, sizeof(ifname)) == 1)
    *out_ifname = strdup(ifname);
}

/* Take the parameters that every service type supports out of the query */
static void extract_common_params(char *query, service_t *service) {
  char ignored[256];

  extract_ifname(&query, "r2h-ifname", &service->ifname);
  extract_ifname(&query, "r2h-ifname-fcc", &service->ifname_fcc);
  service_extract_query_param(&query, "r2h-token", ignored, sizeof(ignored));
  service_extract_query_param(&query, "r2h-filename", ignored, sizeof(ignored));
}

int service_append_seek_tz_utc(char *url, size_t url_size) {
  static const char param[] = "r2h-seek-tz=UTC";
  char *fragment;
  char *query;
  size_t url_len;
  size_t insert_pos;
  size_t insert_len;

  if (!url || url_size == 0)
    return -1;

  url_len = strlen(url);
  fragment = strchr(url, '#');
  insert_pos = fragment ? (size_t)(fragment - url) : url_len;

  query = memchr(url, '?', insert_pos);
  if (query) {
    char saved = url[insert_pos];
    int present;

    url[insert_pos] = '\0';
    present = find_query_param(query, "r2h-seek-tz", strlen("r2h-seek-tz")) != NULL;
    url[insert_pos] = saved;
    if (present)
      return 0;
  }

  /* Separator ('?' or '&') + parameter, skipping the '&' after a bare '?'. */
  insert_len = sizeof(param) - 1;
  if (!query || query + 1 != url + insert_pos)
    insert_len++;

  if (url_len + insert_len >= url_size) {
    logger(LOG_ERROR, "URL too long to append r2h-seek-tz");
    return -1;
  }

  memmove(url + insert_pos + insert_len, url + insert_pos, url_len - insert_pos + 1);
  if (insert_len > sizeof(param) - 1) {
    url[insert_pos] = query ? '&' : '?';
    memcpy(url + insert_pos + 1, param, sizeof(param) - 1);
  } else {
    memcpy(url + insert_pos, param, sizeof(param) - 1);
  }
  return 1;
}

static int is_valid_seek_time_value(const char *value) {
  time_t parsed_time;

  if (!value || value[0] == '\0')
    return 0;

  return timezone_parse_to_utc(value, 0, 0, &parsed_time) == 0;
}

static const char *find_seek_range_separator(const char *value) {
  const char *separator;

  if (!value)
    return NULL;

  separator = value;
  while ((separator = strchr(separator, '-')) != NULL) {
    char begin_candidate[128] = {0};
    size_t begin_len = (size_t)(separator - value);

    if (begin_len > 0 && begin_len < sizeof(begin_candidate)) {
      memcpy(begin_candidate, value, begin_len);
      begin_candidate[begin_len] = '\0';

      if (is_valid_seek_time_value(begin_candidate)) {
        const char *end_candidate = separator + 1;

        if (*end_candidate == '\0' || is_valid_seek_time_value(end_candidate)) {
          /* In "<time>-0530" the tail also parses as a Unix timestamp, but the
           * whole value is a single time with a negative ±HHMM suffix. */
          if (strlen(end_candidate) == 4 && is_valid_seek_time_value(value))
            return NULL;
          return separator;
        }
      }
    }

    separator++;
  }

  return NULL;
}

/* Convert a begin or end time. Returns 1 if it could be parsed, 0 if not. */
static int parse_seek_time(const char *text, int tz_offset_seconds, int offset_seconds, time_t *utc, struct tm *tm_utc,
                           struct tm *tm_local, int *tz_applied) {
  time_t unshifted, local;
  const struct tm *tm;

  if (text[0] == '\0' || timezone_parse_to_utc(text, tz_offset_seconds, offset_seconds, utc) != 0)
    return 0;

  /* A time that states its own zone parses the same under any time zone, so a
   * difference shows that the time zone was used. */
  if (timezone_parse_to_utc(text, 0, offset_seconds, &unshifted) == 0 && unshifted != *utc)
    *tz_applied = 1;

  tm = gmtime(utc);
  if (!tm)
    return 0;
  *tm_utc = *tm;

  local = *utc + tz_offset_seconds;
  tm = gmtime(&local);
  if (!tm)
    return 0;
  *tm_local = *tm;
  return 1;
}

void service_parse_seek_value(const seek_config_t *seek, const char *user_agent, seek_parse_result_t *result) {
  const char *separator;

  memset(result, 0, sizeof(*result));
  result->seek_begin_offset_seconds = seek->begin_offset_seconds;
  result->seek_end_offset_seconds = seek->end_offset_seconds;
  result->now_utc = time(NULL);

  /* r2h-seek-tz takes precedence over the User-Agent TZ/ marker. */
  if (seek->tz_explicit)
    result->tz_offset_seconds = seek->tz_offset_seconds;
  else if (user_agent)
    timezone_parse_from_user_agent(user_agent, &result->tz_offset_seconds);

  if (!seek->param_value || seek->param_value[0] == '\0')
    return;

  result->has_seek = 1;
  separator = find_seek_range_separator(seek->param_value);
  if (separator) {
    result->has_range_separator = 1;
    snprintf(result->begin_str, sizeof(result->begin_str), "%.*s", (int)(separator - seek->param_value),
             seek->param_value);
    snprintf(result->end_str, sizeof(result->end_str), "%s", separator + 1);
  } else {
    snprintf(result->begin_str, sizeof(result->begin_str), "%s", seek->param_value);
  }
  result->has_begin = result->begin_str[0] != '\0';
  result->has_end = result->end_str[0] != '\0';

  result->begin_parsed =
      parse_seek_time(result->begin_str, result->tz_offset_seconds, seek->begin_offset_seconds, &result->begin_utc,
                      &result->begin_tm_utc, &result->begin_tm_local, &result->tz_applied);
  result->end_parsed =
      parse_seek_time(result->end_str, result->tz_offset_seconds, seek->end_offset_seconds, &result->end_utc,
                      &result->end_tm_utc, &result->end_tm_local, &result->tz_applied);

  /* Recent-clock optimization: opt-in via r2h-seek-mode=range(...). An explicit
   * TZ in range() applies only here; the result is stored apart from
   * begin_tm_utc, which URL templates render and which must stay in the
   * passthrough time zone. */
  if (seek->mode == SEEK_MODE_RANGE && result->begin_parsed && result->now_utc != (time_t)-1) {
    int tz_offset_seconds = seek->mode_tz_explicit ? seek->mode_tz_offset_seconds : result->tz_offset_seconds;
    time_t begin_utc;
    const struct tm *tm;

    if (timezone_parse_to_utc(result->begin_str, tz_offset_seconds, seek->begin_offset_seconds, &begin_utc) == 0 &&
        begin_utc <= result->now_utc && result->now_utc - begin_utc < (time_t)seek->mode_window_seconds &&
        (tm = gmtime(&begin_utc)) != NULL) {
      result->is_recent = 1;
      result->recent_clock_tm_utc = *tm;
    }
  }
}

/* The normal player fills the seek parameter before issuing its request.
 * A TV gets only an opaque media path, so do that step here. Templates in
 * the upstream path or other parameters are still resolved by stream.c.
 * Offsets must be applied once, by the regular stream path. */
int service_set_catchup_range(service_t *service, const char *range) {
  seek_config_t *seek = &service->seek;
  char value[256];
  const char *upstream = service->rtsp_url ? service->rtsp_url : service->http_url;

  if (!upstream)
    return -1;
  if (!url_template_has_placeholders(upstream)) {
    snprintf(value, sizeof(value), "%s", range);
    seek_config_t input = {.param_value = value};
    seek_parse_result_t parsed;
    service_parse_seek_value(&input, NULL, &parsed);
    if (!parsed.begin_parsed || !parsed.end_parsed || !seek->param_value ||
        !url_template_has_placeholders(seek->param_value) ||
        url_template_resolve(seek->param_value, &parsed, value, sizeof(value)) != 0)
      return -1;
    range = value;
  }
  free(seek->param_value);
  seek->param_value = strdup(range);
  return seek->param_value ? 0 : -1;
}

/* Convert one seek time to UTC, or keep it as is if that is not possible */
static void convert_seek_time(const char *text, int tz_offset_seconds, int offset_seconds, char *output,
                              size_t output_size) {
  if (text[0] == '\0' ||
      timezone_convert_time_with_offset(text, tz_offset_seconds, offset_seconds, output, output_size) != 0)
    snprintf(output, output_size, "%s", text);
}

/* Format the seek value for the upstream query, with its times in UTC */
static void format_seek_value(const seek_parse_result_t *parse_result, char *output, size_t output_size) {
  char begin_utc[128];
  char end_utc[128];

  convert_seek_time(parse_result->begin_str, parse_result->tz_offset_seconds, parse_result->seek_begin_offset_seconds,
                    begin_utc, sizeof(begin_utc));
  convert_seek_time(parse_result->end_str, parse_result->tz_offset_seconds, parse_result->seek_end_offset_seconds,
                    end_utc, sizeof(end_utc));
  snprintf(output, output_size, "%s%s%s", begin_utc, parse_result->has_range_separator ? "-" : "", end_utc);

  logger(LOG_DEBUG, "UTC seek parameter: '%s'", output);
}

int service_format_recent_seek_range(const seek_parse_result_t *parse_result, char *output, size_t output_size) {
  if (!parse_result || !output || output_size == 0)
    return -1;

  output[0] = '\0';

  if (!parse_result->is_recent || !parse_result->begin_parsed)
    return 0;

  if (output_size < 17)
    return -1;

  if (strftime(output, output_size, "%Y%m%dT%H%M%SZ", &parse_result->recent_clock_tm_utc) == 0)
    return -1;

  return 1;
}

int service_resolve_upstream_url(const char *url, const char *seek_param_name, const seek_parse_result_t *parse_result,
                                 char *output, size_t output_size) {
  char value[256];
  size_t len;
  int failed;

  if (url_template_has_placeholders(url))
    return url_template_resolve(url, parse_result, output, output_size);

  len = strlen(url);
  if (len >= output_size) {
    logger(LOG_ERROR, "Upstream URL too long");
    return -1;
  }
  memcpy(output, url, len + 1);

  if (!seek_param_name || seek_param_name[0] == '\0' || !parse_result->has_seek)
    return 0;

  format_seek_value(parse_result, value, sizeof(value));
  failed = str_appendf(output, output_size, &len, "%c%s=", strchr(url, '?') ? '&' : '?', seek_param_name);

  /* The value was URL-decoded on input; a raw space ("... +0800") would break
   * the upstream request line. */
  for (const char *c = value; *c && !failed; c++)
    failed =
        *c == ' ' ? str_appendf(output, output_size, &len, "%%20") : str_appendf(output, output_size, &len, "%c", *c);

  if (failed) {
    logger(LOG_ERROR, "URL too long to append seek parameter");
    return -1;
  }
  return 0;
}

/* One "name[=value]" part of a query string */
typedef struct {
  const char *text;
  size_t len;
  size_t name_len;
} query_param_t;

static int next_param(const char **cursor, query_param_t *param) {
  if (!**cursor)
    return 0;

  param->text = *cursor;
  param->len = strcspn(param->text, "&");
  param->name_len = strcspn(param->text, "&=");
  *cursor += param->len;
  if (**cursor)
    (*cursor)++;
  return 1;
}

static int same_param_name(const query_param_t *a, const query_param_t *b) {
  return a->name_len == b->name_len && memcmp(a->text, b->text, a->name_len) == 0;
}

/* Does a parameter of that name occur in query, before position end if given? */
static int query_has_param(const char *query, const char *end, const query_param_t *param) {
  query_param_t other;

  while (next_param(&query, &other) && (!end || other.text < end)) {
    if (same_param_name(&other, param))
      return 1;
  }
  return 0;
}

static int append_param(char *output, size_t output_size, size_t *len, const query_param_t *param) {
  return str_appendf(output, output_size, len, "%s%.*s", *len > 0 ? "&" : "", (int)param->len, param->text);
}

/* Merge query strings (without the leading '?') with override semantics:
 * - For each param name in base: if override has the same name, ALL override
 *   instances replace ALL base instances (emitted at the first base position).
 * - Override params whose name doesn't appear in base are appended.
 * - Multiple same-name params in override are all preserved. */
static int merge_query_strings(const char *base_query, const char *override_query, char *output, size_t output_size) {
  const char *cursor = base_query;
  query_param_t param;
  size_t len = 0;

  if (output_size == 0)
    return -1;
  output[0] = '\0';

  while (next_param(&cursor, &param)) {
    if (!query_has_param(override_query, NULL, &param)) {
      if (append_param(output, output_size, &len, &param) != 0)
        return -1;
    } else if (!query_has_param(base_query, param.text, &param)) {
      const char *override_cursor = override_query;
      query_param_t other;
      while (next_param(&override_cursor, &other)) {
        if (same_param_name(&other, &param) && append_param(output, output_size, &len, &other) != 0)
          return -1;
      }
    }
  }

  cursor = override_query;
  while (next_param(&cursor, &param)) {
    if (!query_has_param(base_query, NULL, &param) && append_param(output, output_size, &len, &param) != 0)
      return -1;
  }
  return 0;
}

/* Rewrite "<path_prefix>rest" or "<url_prefix>rest" to "<scheme>rest". Returns
 * the position of rest in output, or NULL if url has neither prefix, has no
 * host or is too long. */
static char *normalize_service_url(const char *url, const char *path_prefix, const char *url_prefix, const char *scheme,
                                   char *output, size_t output_size) {
  const char *rest;

  if (strncmp(url, path_prefix, strlen(path_prefix)) == 0)
    rest = url + strlen(path_prefix);
  else if (strncmp(url, url_prefix, strlen(url_prefix)) == 0)
    rest = url + strlen(url_prefix);
  else
    return NULL;

  if (rest[0] == '\0' || rest[0] == '/' || strlen(scheme) + strlen(rest) >= output_size)
    return NULL;

  snprintf(output, output_size, "%s%s", scheme, rest);
  return output + strlen(scheme);
}

/* Create an RTSP or HTTP service */
static service_t *create_unicast_service(service_type_t type, const char *url, const char *path_prefix,
                                         const char *scheme) {
  char upstream_url[HTTP_URL_BUFFER_SIZE];
  char *authority, *query;
  service_t *service;
  char **url_field;

  authority = url ? normalize_service_url(url, path_prefix, scheme, scheme, upstream_url, sizeof(upstream_url)) : NULL;
  /* Accept percent-encoded IPv6 brackets (%5B...%5D) in the authority */
  if (!authority || url_normalize_encoded_ipv6_authority(authority) < 0) {
    logger(LOG_ERROR, "Invalid or too long %s URL: %s", scheme, url ? url : "(null)");
    return NULL;
  }

  service = calloc(1, sizeof(*service));
  if (!service) {
    logger(LOG_ERROR, "Failed to allocate memory for %s service", scheme);
    return NULL;
  }
  service->service_type = type;

  query = strchr(authority, '?');
  if (query) {
    if (extract_seek_config(query, &service->seek) != 0) {
      logger(LOG_ERROR, "Invalid seek parameters in %s URL: %s", scheme, url);
      service_free(service);
      return NULL;
    }
    extract_common_params(query, service);
  }

  url_field = type == SERVICE_RTSP ? &service->rtsp_url : &service->http_url;
  *url_field = strdup(upstream_url);
  service->url = strdup(url);
  if (!*url_field || !service->url) {
    logger(LOG_ERROR, "Failed to allocate memory for %s URL", scheme);
    service_free(service);
    return NULL;
  }

  logger(LOG_DEBUG, "Created service: %s -> %s", url, upstream_url);
  return service;
}

service_t *service_create_from_http_url(const char *http_url) {
  return create_unicast_service(SERVICE_HTTP, http_url, "/http/", "http://");
}

service_t *service_create_from_rtsp_url(const char *http_url) {
  return create_unicast_service(SERVICE_RTSP, http_url, "/rtsp/", "rtsp://");
}

service_t *service_create_from_udpxy_url(const char *url) {
  if (strncmp(url, "/rtp/", 5) == 0 || strncmp(url, "/udp/", 5) == 0)
    return service_create_from_rtp_url(url);
  if (strncmp(url, "/rtsp/", 6) == 0)
    return service_create_from_rtsp_url(url);
  if (strncmp(url, "/http/", 6) == 0)
    return service_create_from_http_url(url);

  logger(LOG_DEBUG, "Invalid URL format (must start with /rtp/, /udp/, /rtsp/, or /http/): %s", url);
  return NULL;
}

/* Append a configured r2h-* parameter to the merged URL unless the request
 * carries its own. */
static int append_configured_param(char *url, size_t url_size, char *request_query, const char *name,
                                   const char *value) {
  size_t len = strlen(url);

  if (find_query_param(request_query, name, strlen(name)))
    return 0;
  return str_appendf(url, url_size, &len, "%c%s=%s", strchr(url, '?') ? '&' : '?', name, value);
}

service_t *service_create_with_query_merge(service_t *configured_service, const char *request_url,
                                           service_type_t expected_type) {
  char merged_url[HTTP_URL_BUFFER_SIZE];
  char value[64];
  char *request_query;
  const seek_config_t *seek;
  const char *base_url, *base_query;
  size_t base_len;
  int failed;

  if (!configured_service || !request_url || configured_service->service_type != expected_type) {
    logger(LOG_ERROR, "Invalid parameters for query merge");
    return NULL;
  }

  base_url = expected_type == SERVICE_RTSP   ? configured_service->rtsp_url
             : expected_type == SERVICE_HTTP ? configured_service->http_url
                                             : configured_service->rtp_url;
  if (!base_url) {
    logger(LOG_ERROR, "Configured service has no upstream URL");
    return NULL;
  }

  /* NULL is reserved for failures, so that a caller never mistakes discarded
   * request parameters for a request without any. */
  request_query = strchr(request_url, '?');
  if (!request_query)
    return service_clone(configured_service);

  base_len = strcspn(base_url, "?");
  base_query = base_url[base_len] ? base_url + base_len + 1 : "";
  if (base_len + 1 >= sizeof(merged_url)) {
    logger(LOG_ERROR, "Upstream URL too long for merging");
    return NULL;
  }
  memcpy(merged_url, base_url, base_len);
  merged_url[base_len] = '?';
  failed =
      merge_query_strings(base_query, request_query + 1, merged_url + base_len + 1, sizeof(merged_url) - base_len - 1);

  /* The configured r2h-* parameters were taken out of the URL when the service
   * was created. Put back those the request does not override; creating the
   * service from the merged URL takes them out again, so none reach upstream. */
  seek = &configured_service->seek;
  if (seek->param_name)
    failed |= append_configured_param(merged_url, sizeof(merged_url), request_query, "r2h-seek-name", seek->param_name);
  if (seek->begin_offset_seconds != 0 || seek->end_offset_seconds != 0) {
    snprintf(value, sizeof(value), "%d,%d", seek->begin_offset_seconds, seek->end_offset_seconds);
    failed |= append_configured_param(merged_url, sizeof(merged_url), request_query, "r2h-seek-offset", value);
  }
  if (seek->mode == SEEK_MODE_RANGE) {
    if (seek->mode_tz_explicit)
      snprintf(value, sizeof(value), "range(UTC%+d/%d)", seek->mode_tz_offset_seconds / 3600,
               seek->mode_window_seconds);
    else
      snprintf(value, sizeof(value), "range(/%d)", seek->mode_window_seconds);
    failed |= append_configured_param(merged_url, sizeof(merged_url), request_query, "r2h-seek-mode", value);
  }
  if (seek->tz_explicit) {
    snprintf(value, sizeof(value), "UTC%+d", seek->tz_offset_seconds / 3600);
    failed |= append_configured_param(merged_url, sizeof(merged_url), request_query, "r2h-seek-tz", value);
  }
  if (configured_service->ifname)
    failed |= append_configured_param(merged_url, sizeof(merged_url), request_query, "r2h-ifname",
                                      configured_service->ifname);
  if (configured_service->ifname_fcc)
    failed |= append_configured_param(merged_url, sizeof(merged_url), request_query, "r2h-ifname-fcc",
                                      configured_service->ifname_fcc);

  if (failed) {
    logger(LOG_ERROR, "Merged %s URL too long",
           expected_type == SERVICE_RTSP   ? "RTSP"
           : expected_type == SERVICE_HTTP ? "HTTP"
                                           : "RTP");
    return NULL;
  }

  logger(LOG_DEBUG, "Creating service with merged URL: %s", merged_url);

  if (expected_type == SERVICE_RTSP)
    return service_create_from_rtsp_url(merged_url);
  if (expected_type == SERVICE_HTTP)
    return service_create_from_http_url(merged_url);
  return service_create_from_rtp_url(merged_url);
}

/* Clone addrinfo structure with embedded sockaddr */
static struct addrinfo *clone_addrinfo(const struct addrinfo *src) {
  struct addrinfo *cloned = malloc(sizeof(*cloned));

  if (!cloned)
    return NULL;

  *cloned = *src;
  cloned->ai_next = NULL;
  cloned->ai_canonname = NULL;
  cloned->ai_addr = malloc(src->ai_addrlen);
  if (!cloned->ai_addr) {
    free(cloned);
    return NULL;
  }
  memcpy(cloned->ai_addr, src->ai_addr, src->ai_addrlen);
  return cloned;
}

/* Free an addrinfo created by clone_addrinfo() */
static void free_cloned_addrinfo(struct addrinfo *ai) {
  if (ai)
    free(ai->ai_addr);
  free(ai);
}

/* Resolve a UDP endpoint, using the first result */
static struct addrinfo *resolve_address(const char *description, const char *addr, const char *port) {
  struct addrinfo hints = {0};
  struct addrinfo *res, *cloned;
  int r;

  hints.ai_socktype = SOCK_DGRAM;
  r = getaddrinfo(addr, port[0] ? port : NULL, &hints, &res);
  if (r != 0) {
    logger(LOG_ERROR, "Cannot resolve %s address %s:%s. GAI: %s", description, addr, port, gai_strerror(r));
    return NULL;
  }
  if (res->ai_next)
    logger(LOG_WARN, "%s address %s is ambiguous (multiple results)", description, addr);

  cloned = clone_addrinfo(res);
  freeaddrinfo(res);
  return cloned;
}

service_t *service_create_from_rtp_url(const char *http_url) {
  char rtp_url[HTTP_URL_BUFFER_SIZE];
  struct rtp_url_components components;
  char *url_part = NULL;
  char *query;
  service_t *service;

  if (http_url) {
    url_part = normalize_service_url(http_url, "/rtp/", "rtp://", "rtp://", rtp_url, sizeof(rtp_url));
    if (!url_part)
      url_part = normalize_service_url(http_url, "/udp/", "udp://", "rtp://", rtp_url, sizeof(rtp_url));
  }
  if (!url_part) {
    logger(LOG_ERROR, "Invalid or too long RTP/UDP URL: %s", http_url ? http_url : "(null)");
    return NULL;
  }

  service = calloc(1, sizeof(*service));
  if (!service) {
    logger(LOG_ERROR, "Failed to allocate memory for RTP service structure");
    return NULL;
  }
  service->service_type = SERVICE_MRTP;

  query = strchr(url_part, '?');
  if (query)
    extract_common_params(query, service);

  service->url = strdup(http_url);
  service->rtp_url = strdup(rtp_url);
  if (!service->url || !service->rtp_url) {
    logger(LOG_ERROR, "Failed to allocate memory for RTP URL");
    goto error;
  }

  if (parse_rtp_url_components(url_part, &components) != 0) {
    logger(LOG_ERROR, "Failed to parse RTP URL components: %s", http_url);
    goto error;
  }

  service->fcc_type = components.fcc_type;
  service->fec_port = components.fec_port;

  service->addr = resolve_address("multicast", components.multicast_addr, components.multicast_port);
  if (!service->addr)
    goto error;

  if (components.has_source) {
    service->msrc = strdup(components.source_addr);
    service->msrc_addr = resolve_address("source", components.source_addr, components.source_port);
    if (!service->msrc || !service->msrc_addr)
      goto error;
  }

  if (components.has_fcc) {
    service->fcc_addr = resolve_address("FCC", components.fcc_addr, components.fcc_port);
    if (!service->fcc_addr)
      goto error;

    /* FCC packets carry 4-byte IPv4 addresses in their body; there is no known
     * IPv6 variant of the protocol. */
    if (service->fcc_addr->ai_family != AF_INET || service->addr->ai_family != AF_INET) {
      logger(LOG_WARN, "FCC is IPv4-only (protocol limitation), ignoring fcc=%s:%s and falling back to plain multicast",
             components.fcc_addr, components.fcc_port);
      free_cloned_addrinfo(service->fcc_addr);
      service->fcc_addr = NULL;
    }
  }

  logger(LOG_DEBUG, "Created RTP service from URL: %s", http_url);
  return service;

error:
  service_free(service);
  return NULL;
}

/* The fields a service owns, for cloning and freeing */
static const size_t service_strings[] = {
    offsetof(service_t, url),
    offsetof(service_t, msrc),
    offsetof(service_t, rtp_url),
    offsetof(service_t, rtsp_url),
    offsetof(service_t, http_url),
    offsetof(service_t, seek) + offsetof(seek_config_t, param_name),
    offsetof(service_t, seek) + offsetof(seek_config_t, param_value),
    offsetof(service_t, user_agent),
    offsetof(service_t, ifname),
    offsetof(service_t, ifname_fcc),
};
static const size_t service_addresses[] = {
    offsetof(service_t, addr),
    offsetof(service_t, msrc_addr),
    offsetof(service_t, fcc_addr),
};

static void *service_field(service_t *service, size_t offset) { return (char *)service + offset; }

service_t *service_clone(service_t *service) {
  service_t *cloned;
  int failed = 0;

  if (!service)
    return NULL;

  cloned = malloc(sizeof(*cloned));
  if (!cloned) {
    logger(LOG_ERROR, "Failed to allocate memory for cloned service");
    return NULL;
  }

  *cloned = *service;
  cloned->next = NULL;

  for (size_t i = 0; i < ARRAY_SIZE(service_strings); i++) {
    char **field = service_field(cloned, service_strings[i]);
    if (*field && !(*field = strdup(*field)))
      failed = 1;
  }
  for (size_t i = 0; i < ARRAY_SIZE(service_addresses); i++) {
    struct addrinfo **field = service_field(cloned, service_addresses[i]);
    if (*field && !(*field = clone_addrinfo(*field)))
      failed = 1;
  }

  if (failed) {
    logger(LOG_ERROR, "Failed to clone service - out of memory");
    service_free(cloned);
    return NULL;
  }
  return cloned;
}

void service_free(service_t *service) {
  if (!service)
    return;

  for (size_t i = 0; i < ARRAY_SIZE(service_strings); i++)
    free(*(char **)service_field(service, service_strings[i]));
  for (size_t i = 0; i < ARRAY_SIZE(service_addresses); i++)
    free_cloned_addrinfo(*(struct addrinfo **)service_field(service, service_addresses[i]));
  free(service);
}

void service_free_list(service_t *head) {
  while (head) {
    service_t *next = head->next;
    service_free(head);
    head = next;
  }
}

service_t *service_clone_all(void) {
  service_t *cloned_head = NULL;
  service_t **tail = &cloned_head;

  for (service_t *current = services; current; current = current->next) {
    *tail = service_clone(current);
    if (!*tail) {
      service_free_list(cloned_head);
      return NULL;
    }
    tail = &(*tail)->next;
  }

  return cloned_head;
}

void service_replace_all(service_t *new_services) {
  service_free_all();
  services = new_services;

  service_hashmap_init();
  for (service_t *current = services; current; current = current->next) {
    service_hashmap_add(current);
  }
}

void service_free_external(void) {
  service_t **current_ptr = &services;
  service_t *current;
  int freed_count = 0;

  while (*current_ptr != NULL) {
    current = *current_ptr;

    /* If this service is from external M3U, remove it */
    if (current->source == SERVICE_SOURCE_EXTERNAL) {
      *current_ptr = current->next;    /* Remove from list */
      service_hashmap_remove(current); /* Remove from hashmap */
      service_free(current);
      freed_count++;
    } else {
      /* Keep this service, move to next */
      current_ptr = &(current->next);
    }
  }

  logger(LOG_INFO, "Freed %d external M3U services", freed_count);
}

void service_free_all(void) {
  service_hashmap_free();
  service_free_list(services);
  services = NULL;
}

/* ========== SERVICE HASHMAP IMPLEMENTATION ========== */

/**
 * Hash function for service URL
 * Uses the URL string as the key with xxhash3 for better performance
 * Note: item is a pointer to service_t* (i.e., service_t**)
 */
static uint64_t service_hash(const void *item, uint64_t seed0, uint64_t seed1) {
  service_t *service = *(service_t *const *)item;
  return hashmap_xxhash3(service->url, strlen(service->url), seed0, seed1);
}

/**
 * Compare function for service URL
 * Compares URL strings
 * Note: a and b are pointers to service_t* (i.e., service_t**)
 */
static int service_compare(const void *a, const void *b, void *udata) {
  service_t *sa = *(service_t *const *)a;
  service_t *sb = *(service_t *const *)b;
  (void)udata; /* Unused */
  return strcmp(sa->url, sb->url);
}

void service_hashmap_init(void) {
  if (service_map != NULL) {
    logger(LOG_WARN, "Service hashmap already initialized");
    return;
  }

  /* Create hashmap with initial capacity of 64
   * elsize is sizeof(service_t *) because we store pointers to services
   * We use random seeds for security
   */
  service_map = hashmap_new(sizeof(service_t *), 64, 0, 0, service_hash, service_compare, NULL, NULL);

  if (service_map == NULL) {
    logger(LOG_ERROR, "Failed to create service hashmap");
  } else {
    logger(LOG_DEBUG, "Service hashmap initialized");
  }
}

static void service_hashmap_free(void) {
  if (service_map != NULL) {
    hashmap_free(service_map);
    service_map = NULL;
    logger(LOG_DEBUG, "Service hashmap freed");
  }
}

void service_hashmap_add(service_t *service) {
  if (service_map == NULL) {
    logger(LOG_ERROR, "Service hashmap not initialized");
    return;
  }

  if (service == NULL || service->url == NULL) {
    logger(LOG_ERROR, "Invalid service for hashmap add");
    return;
  }

  /* Store pointer to the service in the hashmap
   * We pass &service because hashmap stores service_t* (pointer to service)
   * The hashmap will copy this pointer value into its internal storage */
  const void *old = hashmap_set(service_map, &service);

  if (hashmap_oom(service_map)) {
    logger(LOG_ERROR, "Out of memory when adding service to hashmap: %s", service->url);
  } else if (old != NULL) {
    logger(LOG_WARN, "Service URL already exists in hashmap (replaced): %s", service->url);
  }
}

static void service_hashmap_remove(service_t *service) {
  if (service_map == NULL) {
    logger(LOG_ERROR, "Service hashmap not initialized");
    return;
  }

  if (service == NULL || service->url == NULL) {
    logger(LOG_ERROR, "Invalid service for hashmap remove");
    return;
  }

  hashmap_delete(service_map, &service);
}

service_t *service_hashmap_get(const char *url) {
  if (service_map == NULL) {
    logger(LOG_ERROR, "Service hashmap not initialized");
    return NULL;
  }

  if (url == NULL) {
    return NULL;
  }

  /* Create a temporary service pointer to use as search key
   * We need to cast away const here because the hashmap expects a non-const
   * pointer, but we only use it for lookup, not modification */
  service_t key_service;
  memset(&key_service, 0, sizeof(key_service));
  key_service.url = (char *)(uintptr_t)url; /* Cast via uintptr_t to avoid warning */

  /* Pass pointer to the key service pointer (service_t**) */
  service_t *key_ptr = &key_service;
  const void *result = hashmap_get(service_map, &key_ptr);

  if (result == NULL) {
    return NULL;
  }

  return *(service_t *const *)result;
}

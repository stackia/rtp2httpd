#include "configuration.h"
#include "epg.h"
#include "http.h"
#include "m3u.h"
#include "service.h"
#include "utils.h"
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <libgen.h>
#include <limits.h>
#include <net/if.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAX_LINE 4096

/* GLOBAL */
config_t config;
bindaddr_t *bind_addresses = NULL;

/* Config file path for reload */
static char *config_file_path = NULL;

enum section_e { SEC_NONE = 0, SEC_BIND, SEC_SERVICES, SEC_GLOBAL };

enum long_option_e {
  OPT_APP_PATH_PREFIX = 1000,
  OPT_USE_RELATIVE_PATH_IN_M3U,
  OPT_ACCESS_LOG,
  OPT_LOG_FORMAT,
  OPT_PID_FILE,
  OPT_HDHOMERUN,
  OPT_DLNA_DMS,
  OPT_DLNA_DMC,
  OPT_LAN_INTERFACE,
  OPT_LAN_DEVICE_NAME,
  OPT_LAN_DEVICE_ID,
  OPT_STRIP_TS_NULL_PACKETS
};

typedef enum {
  OPTION_INT,            /* int within [min, max] */
  OPTION_BOOL,           /* int, 0 or 1 */
  OPTION_STRING,         /* char *, an empty value is stored as "" */
  OPTION_STRING_OR_NULL, /* char *, an empty value is stored as NULL */
  OPTION_IFNAME,         /* char[IFNAMSIZ] */
  OPTION_PORT_RANGE,     /* int pair: first and last port */
  OPTION_PAGE_PATH,      /* char * pair: "/path" and route "path"; must not be empty */
  OPTION_PATH_PREFIX     /* char * pair: "/path" and route "path"; empty means no prefix */
} option_type_t;

typedef struct option_def_s {
  const char *name; /* Key in the [global] section */
  int cli_opt;      /* getopt_long() return value */
  option_type_t type;
  size_t offset;             /* Field in config_t */
  size_t offset2;            /* Second field of the pair types */
  const char *default_value; /* Parsed like a configured value; NULL leaves the field zeroed */
  int min;
  int max;
} option_def_t;

#define FIELD(name) offsetof(config_t, name)

/* Every scalar and string option. Defaults, the config file, the command line,
 * reload and snapshots all walk this table, so an option added here gets the
 * same precedence and ownership rules as the others. */
static const option_def_t options[] = {
    {"verbosity", 'v', OPTION_INT, FIELD(verbosity), 0, "1", INT_MIN, INT_MAX},
    {"maxclients", 'm', OPTION_INT, FIELD(maxclients), 0, "5", 1, CONFIG_MAX_CLIENTS},
    {"workers", 'w', OPTION_INT, FIELD(workers), 0, "1", 1, CONFIG_MAX_WORKERS},
    {"buffer-pool-max-size", 'b', OPTION_INT, FIELD(buffer_pool_max_size), 0, "16384", 1, INT_MAX},
    {"udp-rcvbuf-size", 'B', OPTION_INT, FIELD(udp_rcvbuf_size), 0, "524288", 65536, INT_MAX},
    {"mcast-rejoin-interval", 'R', OPTION_INT, FIELD(mcast_rejoin_interval), 0, "0", 0, INT_MAX},
    {"external-m3u-update-interval", 'I', OPTION_INT, FIELD(external_m3u_update_interval), 0, "7200", 0, INT_MAX},
    {"udpxy", 'U', OPTION_BOOL, FIELD(udpxy), 0, "yes", 0, 0},
    {"xff", 'X', OPTION_BOOL, FIELD(xff), 0, "no", 0, 0},
    {"video-snapshot", 'S', OPTION_BOOL, FIELD(video_snapshot), 0, "no", 0, 0},
    {"strip-ts-null-packets", OPT_STRIP_TS_NULL_PACKETS, OPTION_BOOL, FIELD(strip_ts_null_packets), 0, "no", 0, 0},
    {"use-relative-path-in-m3u", OPT_USE_RELATIVE_PATH_IN_M3U, OPTION_BOOL, FIELD(use_relative_path_in_m3u), 0, "no", 0,
     0},
    {"hostname", 'H', OPTION_STRING, FIELD(hostname), 0, NULL, 0, 0},
    {"r2h-token", 'T', OPTION_STRING, FIELD(r2h_token), 0, NULL, 0, 0},
    {"ffmpeg-path", 'F', OPTION_STRING, FIELD(ffmpeg_path), 0, NULL, 0, 0},
    {"ffmpeg-args", 'A', OPTION_STRING, FIELD(ffmpeg_args), 0, "-hwaccel none", 0, 0},
    {"external-m3u", 'M', OPTION_STRING, FIELD(external_m3u_url), 0, NULL, 0, 0},
    {"cors-allow-origin", 'O', OPTION_STRING, FIELD(cors_allow_origin), 0, NULL, 0, 0},
    {"rtsp-stun-server", 'N', OPTION_STRING_OR_NULL, FIELD(rtsp_stun_server), 0, NULL, 0, 0},
    {"http-proxy-user-agent", 'g', OPTION_STRING_OR_NULL, FIELD(http_proxy_user_agent), 0, NULL, 0, 0},
    {"rtsp-user-agent", 'u', OPTION_STRING_OR_NULL, FIELD(rtsp_user_agent), 0, NULL, 0, 0},
    {"access-log", OPT_ACCESS_LOG, OPTION_STRING_OR_NULL, FIELD(access_log), 0, NULL, 0, 0},
    {"log-format", OPT_LOG_FORMAT, OPTION_STRING_OR_NULL, FIELD(log_format), 0, DEFAULT_ACCESS_LOG_FORMAT, 0, 0},
    {"pid-file", OPT_PID_FILE, OPTION_STRING_OR_NULL, FIELD(pid_file), 0, NULL, 0, 0},
    {"hdhomerun", OPT_HDHOMERUN, OPTION_BOOL, FIELD(hdhomerun), 0, "no", 0, 0},
    {"dlna-dms", OPT_DLNA_DMS, OPTION_BOOL, FIELD(dlna_dms), 0, "no", 0, 0},
    {"dlna-dmc", OPT_DLNA_DMC, OPTION_BOOL, FIELD(dlna_dmc), 0, "no", 0, 0},
    {"lan-interface", OPT_LAN_INTERFACE, OPTION_STRING_OR_NULL, FIELD(lan_interface), 0, NULL, 0, 0},
    {"lan-device-name", OPT_LAN_DEVICE_NAME, OPTION_STRING_OR_NULL, FIELD(lan_device_name), 0, NULL, 0, 0},
    {"lan-device-id", OPT_LAN_DEVICE_ID, OPTION_STRING_OR_NULL, FIELD(lan_device_id), 0, NULL, 0, 0},
    {"upstream-interface", 'i', OPTION_IFNAME, FIELD(upstream_interface), 0, NULL, 0, 0},
    {"upstream-interface-fcc", 'f', OPTION_IFNAME, FIELD(upstream_interface_fcc), 0, NULL, 0, 0},
    {"upstream-interface-rtsp", 't', OPTION_IFNAME, FIELD(upstream_interface_rtsp), 0, NULL, 0, 0},
    {"upstream-interface-multicast", 'r', OPTION_IFNAME, FIELD(upstream_interface_multicast), 0, NULL, 0, 0},
    {"upstream-interface-http", 'y', OPTION_IFNAME, FIELD(upstream_interface_http), 0, NULL, 0, 0},
    {"fcc-listen-port-range", 'P', OPTION_PORT_RANGE, FIELD(fcc_listen_port_min), FIELD(fcc_listen_port_max), NULL, 0,
     0},
    {"status-page-path", 's', OPTION_PAGE_PATH, FIELD(status_page_path), FIELD(status_page_route), "/status", 0, 0},
    {"player-page-path", 'p', OPTION_PAGE_PATH, FIELD(player_page_path), FIELD(player_page_route), "/player", 0, 0},
    {"app-path-prefix", OPT_APP_PATH_PREFIX, OPTION_PATH_PREFIX, FIELD(app_path_prefix), FIELD(app_path_route), "", 0,
     0},
};

#undef FIELD

/* Options given on the command line. They outrank the config file and survive a
 * reload. */
static bool option_from_cli[ARRAY_SIZE(options)];
static bool bind_from_cli = false;

/* Inline M3U collected from the [services] section(s) */
static char *inline_m3u_buffer = NULL;
static size_t inline_m3u_buffer_size = 0;
static size_t inline_m3u_buffer_used = 0;

/* Skip whitespace and extract next token */
static char *extract_token(char *line, int *pos) {
  int i = *pos;
  int j;

  while (isspace((unsigned char)line[i]))
    i++;
  j = i;
  while (line[j] != '\0' && !isspace((unsigned char)line[j]))
    j++;

  *pos = j;
  return strndup(line + i, j - i);
}

/* Parse boolean value from string */
static int parse_bool(const char *value) {
  return (strcasecmp("on", value) == 0) || (strcasecmp("true", value) == 0) || (strcasecmp("yes", value) == 0) ||
         (strcasecmp("1", value) == 0);
}

static void *option_field(config_t *target, size_t offset) { return (char *)target + offset; }

/* The strings an option owns: slot 0 and, for path pairs, slot 1. NULL when the
 * option has no such slot. */
static char **option_string(config_t *target, const option_def_t *opt, int slot) {
  switch (opt->type) {
  case OPTION_STRING:
  case OPTION_STRING_OR_NULL:
    return slot == 0 ? option_field(target, opt->offset) : NULL;
  case OPTION_PAGE_PATH:
  case OPTION_PATH_PREFIX:
    return option_field(target, slot == 0 ? opt->offset : opt->offset2);
  default:
    return NULL;
  }
}

static void set_string(char **dst, const char *value) {
  free(*dst);
  *dst = value ? strdup(value) : NULL;
}

/* Free the strings of a config; keep_cli spares those given on the command line. */
static void free_config_strings(config_t *target, bool keep_cli) {
  for (size_t i = 0; i < ARRAY_SIZE(options); i++) {
    if (keep_cli && option_from_cli[i])
      continue;
    for (int slot = 0; slot < 2; slot++) {
      char **str = option_string(target, &options[i], slot);
      if (str)
        set_string(str, NULL);
    }
  }
}

static int bind_path_is_valid(const char *path) {
  if (!path || path[0] != '/')
    return 0;
  return strpbrk(path, " \t\r\n") == NULL;
}

/* Prepend a bind address, taking ownership of the strings. */
static void add_bindaddr(bindaddr_type_t type, char *node, char *service, char *path) {
  bindaddr_t *ba = calloc(1, sizeof(*ba));
  if (!ba) {
    logger(LOG_ERROR, "Failed to allocate bind address");
    free(node);
    free(service);
    free(path);
    return;
  }
  ba->type = type;
  ba->node = node;
  ba->service = service;
  ba->path = path;
  ba->next = bind_addresses;
  bind_addresses = ba;
}

static int parse_port_range_value(const char *value, int *min_port, int *max_port) {
  char *endptr = NULL;
  long start = 0;
  long end = 0;

  if (!value || !min_port || !max_port)
    return -1;

  errno = 0;
  start = strtol(value, &endptr, 10);
  if (endptr == value)
    return -1;

  while (*endptr && isspace((unsigned char)*endptr))
    endptr++;

  if (*endptr == '\0') {
    end = start;
  } else if (*endptr == '-') {
    const char *end_str = endptr + 1;
    while (*end_str && isspace((unsigned char)*end_str))
      end_str++;
    if (*end_str == '\0') {
      return -1;
    }
    errno = 0;
    end = strtol(end_str, &endptr, 10);
    if (endptr == end_str || *endptr != '\0')
      return -1;
  } else {
    return -1;
  }

  if (errno != 0 || start < 1 || start > 65535 || end < 1 || end > 65535)
    return -1;

  if (end < start)
    return -1;

  *min_port = (int)start;
  *max_port = (int)end;
  return 0;
}

/* Normalize a path to one leading and no trailing slash, and store it together
 * with its slash-less route. Without any path component the result is the root
 * page "/" for a page path, and "" for a mount prefix. */
static int set_path_pair(const option_def_t *opt, const char *value) {
  char normalized[HTTP_URL_BUFFER_SIZE];
  char **path_ptr = option_string(&config, opt, 0);
  char **route_ptr = option_string(&config, opt, 1);
  char *path, *route;
  size_t len;

  if (opt->type == OPTION_PAGE_PATH && value[0] == '\0') {
    logger(LOG_ERROR, "%s cannot be empty, keeping previous value", opt->name);
    return -1;
  }

  value += strspn(value, "/");
  len = strlen(value);
  if (len + 1 >= sizeof(normalized)) {
    logger(LOG_ERROR, "%s is too long, keeping previous value", opt->name);
    return -1;
  }
  while (len > 0 && value[len - 1] == '/')
    len--;

  snprintf(normalized, sizeof(normalized), "/%.*s", (int)len, value);

  path = strdup(len == 0 && opt->type == OPTION_PATH_PREFIX ? "" : normalized);
  route = strdup(normalized + 1);
  if (!path || !route) {
    logger(LOG_ERROR, "Failed to allocate %s", opt->name);
    free(path);
    free(route);
    return -1;
  }

  free(*path_ptr);
  free(*route_ptr);
  *path_ptr = path;
  *route_ptr = route;
  return 0;
}

/* Parse a value into the global config. An invalid value is logged and leaves
 * the current one in place. */
static int option_apply(const option_def_t *opt, const char *value) {
  void *field = option_field(&config, opt->offset);

  switch (opt->type) {
  case OPTION_INT: {
    int number = atoi(value);
    if (number < opt->min || number > opt->max) {
      if (opt->max == INT_MAX)
        logger(LOG_ERROR, "Invalid %s value: %s (must be >= %d), ignoring", opt->name, value, opt->min);
      else
        logger(LOG_ERROR, "Invalid %s value: %s (must be between %d and %d), ignoring", opt->name, value, opt->min,
               opt->max);
      return -1;
    }
    *(int *)field = number;
    return 0;
  }
  case OPTION_BOOL:
    *(int *)field = parse_bool(value);
    return 0;
  case OPTION_STRING:
    set_string(field, value);
    return 0;
  case OPTION_STRING_OR_NULL:
    set_string(field, value[0] != '\0' ? value : NULL);
    return 0;
  case OPTION_IFNAME:
    snprintf(field, IFNAMSIZ, "%s", value);
    return 0;
  case OPTION_PORT_RANGE:
    if (parse_port_range_value(value, field, option_field(&config, opt->offset2)) != 0) {
      logger(LOG_ERROR, "Invalid %s value: %s, ignoring", opt->name, value);
      return -1;
    }
    return 0;
  case OPTION_PAGE_PATH:
  case OPTION_PATH_PREFIX:
    return set_path_pair(opt, value);
  }
  return -1;
}

/* Reset an option without a default value to zero. */
static void option_clear(const option_def_t *opt) {
  switch (opt->type) {
  case OPTION_STRING:
  case OPTION_STRING_OR_NULL:
    set_string(option_field(&config, opt->offset), NULL);
    break;
  case OPTION_IFNAME:
    memset(option_field(&config, opt->offset), 0, IFNAMSIZ);
    break;
  case OPTION_PORT_RANGE:
    *(int *)option_field(&config, opt->offset) = 0;
    *(int *)option_field(&config, opt->offset2) = 0;
    break;
  default:
    break;
  }
}

static const option_def_t *find_option_by_name(const char *name) {
  /* Legacy snake_case names kept working for existing files */
  if (strcasecmp(name, "access_log") == 0)
    name = "access-log";
  else if (strcasecmp(name, "log_format") == 0)
    name = "log-format";

  for (size_t i = 0; i < ARRAY_SIZE(options); i++) {
    if (strcasecmp(options[i].name, name) == 0)
      return &options[i];
  }
  return NULL;
}

/* Apply a command line option. Returns -1 if cli_opt is not in the table. */
static int option_apply_cli(int cli_opt, const char *value) {
  for (size_t i = 0; i < ARRAY_SIZE(options); i++) {
    if (options[i].cli_opt != cli_opt)
      continue;
    if (option_apply(&options[i], value ? value : "yes") == 0)
      option_from_cli[i] = true;
    return 0;
  }
  return -1;
}

static void parse_bind_sec(char *line) {
  int pos = 0;
  char *node, *service;

  node = extract_token(line, &pos);
  service = extract_token(line, &pos);

  if (!node || node[0] == '\0') {
    logger(LOG_ERROR, "Invalid empty bind address line");
    free(node);
    free(service);
    return;
  }

  if (node[0] == '/') {
    if (service && service[0] != '\0') {
      logger(LOG_ERROR, "Invalid Unix socket bind path (whitespace is not supported): %s", node);
      free(node);
      free(service);
      return;
    }
    if (!bind_path_is_valid(node)) {
      logger(LOG_ERROR, "Invalid Unix socket bind path: %s", node);
      free(node);
      free(service);
      return;
    }
    logger(LOG_DEBUG, "unix socket path: %s", node);
    add_bindaddr(BIND_ADDR_UNIX, NULL, NULL, node);
    free(service);
    return;
  }

  if (!service || service[0] == '\0') {
    logger(LOG_ERROR, "Invalid TCP bind address line: missing port for %s", node);
    free(node);
    free(service);
    return;
  }

  if (strcmp("*", node) == 0) {
    free(node);
    node = NULL;
  } else if (node[0] == '[') {
    /* Strip brackets from "[IPv6]" notation for getaddrinfo */
    char *closing = strchr(node, ']');
    if (closing) {
      *closing = '\0';
      memmove(node, node + 1, strlen(node + 1) + 1);
    }
  }
  logger(LOG_DEBUG, "node: %s, port: %s", node, service);

  add_bindaddr(BIND_ADDR_TCP, node, service, NULL);
}

/* Append a line to the inline M3U buffer */
static void inline_m3u_append(const char *line) {
  size_t line_len = strlen(line);
  size_t needed = inline_m3u_buffer_used + line_len + 2;

  if (needed > inline_m3u_buffer_size) {
    size_t new_size = inline_m3u_buffer_size ? inline_m3u_buffer_size : 8192;
    char *new_buf;

    while (new_size < needed)
      new_size *= 2;
    new_buf = realloc(inline_m3u_buffer, new_size);
    if (!new_buf) {
      logger(LOG_ERROR, "Failed to grow M3U buffer");
      return;
    }
    inline_m3u_buffer = new_buf;
    inline_m3u_buffer_size = new_size;
  }

  memcpy(inline_m3u_buffer + inline_m3u_buffer_used, line, line_len);
  inline_m3u_buffer_used += line_len;
  inline_m3u_buffer[inline_m3u_buffer_used++] = '\n';
  inline_m3u_buffer[inline_m3u_buffer_used] = '\0';
}

/* Create services from the collected inline M3U and release the buffer. EPG is
 * fetched later by the workers. */
static void inline_m3u_flush(void) {
  if (inline_m3u_buffer)
    m3u_parse_and_create_services(inline_m3u_buffer, "inline");
  free(inline_m3u_buffer);
  inline_m3u_buffer = NULL;
  inline_m3u_buffer_size = 0;
  inline_m3u_buffer_used = 0;
}

static void parse_services_sec(const char *line) {
  /* M3U content starts at the #EXTM3U header; from there on, keep tags and URLs */
  if (m3u_is_header(line) ||
      (inline_m3u_buffer &&
       (line[0] == '#' || strncmp(line, "rtp://", 6) == 0 || strncmp(line, "rtsp://", 7) == 0 ||
        strncmp(line, "udp://", 6) == 0 || strncmp(line, "http://", 7) == 0 || strncmp(line, "https://", 8) == 0))) {
    inline_m3u_append(line);
    return;
  }

  logger(LOG_DEBUG, "Ignoring unparsable line in [services]: '%s'", line);
}

static void parse_global_sec(char *line) {
  const option_def_t *opt;
  char *param, *value;
  char *ind;
  int i, j;

  /* Find the '=' sign first */
  ind = index(line, '=');
  if (ind == NULL) {
    logger(LOG_ERROR, "Unrecognised config line: %s", line);
    return;
  }

  /* Extract parameter name (from start to '=', trimming trailing whitespace) */
  j = ind - line;
  while (j > 0 && isspace((unsigned char)line[j - 1]))
    j--;
  param = strndupa(line, j);

  /* Extract value (from '=' to end of line, trimming surrounding whitespace) */
  i = ind - line + 1;
  while (isspace((unsigned char)line[i]))
    i++;
  j = i + (int)strcspn(line + i, "\r\n");
  while (j > i && isspace((unsigned char)line[j - 1]))
    j--;
  value = strndupa(line + i, j - i);

  opt = find_option_by_name(param);
  if (!opt) {
    logger(LOG_ERROR, "Unknown config parameter: %s", param);
    return;
  }

  if (option_from_cli[opt - options]) {
    logger(LOG_WARN, "Config file value \"%s\" ignored (already set on command line)", opt->name);
    return;
  }

  option_apply(opt, value);
}

static void parse_config_stream(FILE *cfile) {
  char line[MAX_LINE];
  int bind_msg_done = 0;
  enum section_e section = SEC_NONE;

  /* Preserve services from a preceding -c before starting another file. */
  inline_m3u_flush();
  /* Reset transformed M3U playlist buffer at start of config parsing */
  m3u_reset_transformed_playlist();

  while (fgets(line, MAX_LINE, cfile)) {
    char *text = line;

    while (isspace((unsigned char)*text))
      text++;

    /* Allow # comments in [services] section for M3U content, skip in other
     * sections */
    if ((*text == '#' || *text == ';') && section != SEC_SERVICES)
      continue;

    if (*text == '\0')
      continue;

    if (*text == '[') { /* section change */
      char *end = index(text, ']');
      if (!end) {
        logger(LOG_ERROR, "Unterminated section: %s", text);
        continue;
      }
      *end = '\0';
      if (strcasecmp("bind", text + 1) == 0)
        section = SEC_BIND;
      else if (strcasecmp("services", text + 1) == 0)
        section = SEC_SERVICES;
      else if (strcasecmp("global", text + 1) == 0)
        section = SEC_GLOBAL;
      else
        logger(LOG_ERROR, "Invalid section name: %s", text + 1);
      continue;
    }

    if (bind_from_cli && section == SEC_BIND) {
      if (!bind_msg_done) {
        logger(LOG_WARN, "Config file section \"[bind]\" ignored (already set "
                         "on command line)");
        bind_msg_done = 1;
      }
      continue;
    }

    switch (section) {
    case SEC_BIND:
      parse_bind_sec(text);
      break;
    case SEC_SERVICES:
      parse_services_sec(text);
      break;
    case SEC_GLOBAL:
      parse_global_sec(text);
      break;
    default:
      logger(LOG_ERROR, "Unrecognised config line: %s", line);
    }
  }
}

/* Returns 0 on success, -1 if the file cannot be opened */
static int parse_config_file(const char *path) {
  FILE *cfile;

  logger(LOG_DEBUG, "Opening %s", path);
  cfile = fopen(path, "r");
  if (cfile == NULL)
    return -1;

  parse_config_stream(cfile);
  fclose(cfile);
  return 0;
}

const char *bindaddr_first_port(void) {
  for (const bindaddr_t *ba = bind_addresses; ba; ba = ba->next) {
    if (ba->type == BIND_ADDR_TCP && ba->service)
      return ba->service;
  }
  return DEFAULT_PORT;
}

bindaddr_t *new_empty_bindaddr(void) {
  bindaddr_t *ba = calloc(1, sizeof(*ba));
  if (!ba)
    return NULL;
  ba->type = BIND_ADDR_TCP;
  ba->service = strdup(DEFAULT_PORT);
  return ba;
}

void free_bindaddr(bindaddr_t *ba) {
  while (ba) {
    bindaddr_t *next = ba->next;
    free(ba->node);
    free(ba->service);
    free(ba->path);
    free(ba);
    ba = next;
  }
}

/**
 * Deep copy a bind address list
 */
bindaddr_t *bindaddr_copy(bindaddr_t *src) {
  bindaddr_t *head = NULL;
  bindaddr_t **tail = &head;

  for (; src; src = src->next) {
    bindaddr_t *copy = calloc(1, sizeof(*copy));
    if (!copy) {
      free_bindaddr(head);
      return NULL;
    }
    copy->type = src->type;
    copy->node = src->node ? strdup(src->node) : NULL;
    copy->service = src->service ? strdup(src->service) : NULL;
    copy->path = src->path ? strdup(src->path) : NULL;
    *tail = copy;
    tail = &copy->next;
  }

  return head;
}

/* Equal strings, or both NULL */
static int nullable_equal(const char *a, const char *b) { return a && b ? strcmp(a, b) == 0 : a == b; }

static int bind_addresses_equal(const bindaddr_t *a, const bindaddr_t *b) {
  while (a && b) {
    if (a->type != b->type || !nullable_equal(a->node, b->node) || !nullable_equal(a->service, b->service) ||
        !nullable_equal(a->path, b->path))
      return 0;
    a = a->next;
    b = b->next;
  }

  return a == NULL && b == NULL;
}

void config_cleanup(bool force_free) {
  service_free_all();
  epg_cleanup();
  free_config_strings(&config, !force_free);

  if (!bind_from_cli || force_free) {
    free_bindaddr(bind_addresses);
    bind_addresses = NULL;
  }
}

int config_snapshot(config_t *snapshot) {
  int failed = 0;

  if (!snapshot)
    return -1;

  *snapshot = config;
  for (size_t i = 0; i < ARRAY_SIZE(options); i++) {
    for (int slot = 0; slot < 2; slot++) {
      char **str = option_string(snapshot, &options[i], slot);
      if (!str || !*str)
        continue;
      *str = strdup(*str);
      if (!*str)
        failed = 1;
    }
  }

  if (failed) {
    config_snapshot_free(snapshot);
    return -1;
  }
  return 0;
}

void config_snapshot_free(config_t *snapshot) {
  if (!snapshot)
    return;

  free_config_strings(snapshot, false);
  memset(snapshot, 0, sizeof(*snapshot));
}

void config_restore_snapshot(config_t *snapshot) {
  if (!snapshot)
    return;

  free_config_strings(&config, false);
  config = *snapshot;
  memset(snapshot, 0, sizeof(*snapshot));
}

/* Set every option not given on the command line to its default. */
static void config_init(void) {
  for (size_t i = 0; i < ARRAY_SIZE(options); i++) {
    if (option_from_cli[i])
      continue;
    if (options[i].default_value)
      option_apply(&options[i], options[i].default_value);
    else
      option_clear(&options[i]);
  }

  config.last_external_m3u_update_time = 0;

  service_hashmap_init();
}

int config_reload(int *out_bind_changed) {
  bindaddr_t *old_bind_addresses = NULL;
  FILE *cfile;

  if (!config_file_path) {
    logger(LOG_INFO, "Only reload M3U/EPG, skipping configuration reload "
                     "(config file path not set)");
    config.last_external_m3u_update_time = 0;
    return 0;
  }

  /* Opening the file is the only step that can fail, so do it before anything
   * of the running configuration is released. */
  cfile = fopen(config_file_path, "r");
  if (!cfile) {
    logger(LOG_ERROR, "Failed to open config file during reload: %s: %s", config_file_path, strerror(errno));
    return -1;
  }

  /* Addresses given on the command line stay in place and cannot change */
  if (!bind_from_cli) {
    old_bind_addresses = bind_addresses;
    bind_addresses = NULL;
  }

  config_cleanup(false);
  config_init();
  parse_config_stream(cfile);
  fclose(cfile);
  inline_m3u_flush();

  if (out_bind_changed)
    *out_bind_changed = !bind_from_cli && !bind_addresses_equal(bind_addresses, old_bind_addresses);
  free_bindaddr(old_bind_addresses);

  logger(LOG_INFO, "Configuration reloaded successfully from %s", config_file_path);
  return 0;
}

static void usage(FILE *f, char *progname) {
  char *prog = basename(progname);
  fprintf(f, PACKAGE " - Multicast RTP to Unicast HTTP stream convertor\n"
                     "\n"
                     "Version " VERSION
#if !ENABLE_WEB_PLAYER
                     " (without web player)"
#endif
                     "\n"
                     "\n"
                     "This program is free software; you can redistribute it and/or modify\n"
                     "it under the terms of the GNU General Public License version 2\n"
                     "as published by the Free Software Foundation.\n");
  fprintf(f,
          "\n"
          "Usage: %s [options]\n"
          "\n"
          "Options:\n"
          "\t-h --help            Show this help\n"
          "\t-v --verbose <level> Log verbosity (0=FATAL, 1=ERROR, 2=WARN, "
          "3=INFO, 4=DEBUG)\n"
          "\t-q --quiet           Report only fatal errors\n"
          "\t-U --noudpxy         Disable UDPxy compatibility\n"
          "\t-m --maxclients <n>  Serve max n requests simultaneously (default 5)\n"
          "\t-w --workers <n>     Number of worker processes with SO_REUSEPORT "
          "(default 1)\n"
          "\t-b --buffer-pool-max-size <n> Maximum number of buffers in "
          "pool (default 16384)\n"
          "\t-B --udp-rcvbuf-size <bytes> UDP socket receive buffer size for "
          "multicast/FCC/RTSP (default 524288 = 512KB)\n"
          "\t-l --listen [addr:]port|/path.sock  TCP address/port or Unix "
          "socket path to bind (default ANY:5140)\n"
          "\t-c --config <file>   Read this file for configuration (default " CONFIGFILE ")\n"
          "\t-C --noconfig        Do not read the default config\n"
          "\t   --pid-file <path> Write and lock the supervisor PID file\n"
          "\t-P --fcc-listen-port-range <start[-end]>  Restrict FCC UDP listen "
          "sockets to specific ports\n"
          "\t-H --hostname <hostname> Hostname to check in the Host: HTTP header "
          "(default none)\n"
          "\t-X --xff             Enable X-Forwarded-For header recognize "
          "(default: off)\n"
          "\t-T --r2h-token <token>   Authentication token for HTTP requests "
          "(default none)\n"
          "\t-i --upstream-interface <interface>  Default interface for all "
          "upstream traffic (lowest priority)\n"
          "\t-f --upstream-interface-fcc <interface>  Interface for FCC unicast "
          "traffic (overrides -i)\n"
          "\t-t --upstream-interface-rtsp <interface>  Interface for RTSP unicast "
          "traffic (overrides -i)\n"
          "\t-r --upstream-interface-multicast <interface>  Interface for "
          "multicast traffic (overrides -i)\n"
          "\t-y --upstream-interface-http <interface>  Interface for HTTP proxy "
          "upstream traffic (overrides -i)\n"
          "\t-R --mcast-rejoin-interval <seconds>  Periodic multicast rejoin "
          "interval (0=disabled, default 0)\n"
          "\t-F --ffmpeg-path <path>  Path to ffmpeg executable (default: ffmpeg)\n"
          "\t-A --ffmpeg-args <args>  Additional ffmpeg arguments (default: "
          "-hwaccel none)\n"
          "\t-S --video-snapshot      Enable video snapshot feature (default: "
          "off)\n"
          "\t   --strip-ts-null-packets  Strip MPEG-TS PID 0x1FFF null padding "
          "packets (default: off)\n"
          "\t-s --status-page-path <path>  HTTP path for status UI (default: "
          "/status)\n"
          "\t-p --player-page-path <path>  HTTP path for player UI (default: "
          "/player)\n"
          "\t   --app-path-prefix <path>  Public mount path prefix for all HTTP "
          "resources (default: none)\n"
          "\t   --use-relative-path-in-m3u  Use root-relative URLs in generated "
          "and rewritten M3U playlists (default: off)\n"
          "\t-M --external-m3u <url>  External M3U playlist URL (file://, http://, "
          "https://)\n"
          "\t-I --external-m3u-update-interval <seconds>  Auto-update interval "
          "(default: 7200 = 2h, 0=disabled)\n"
          "\t-g --http-proxy-user-agent <value>  Override User-Agent for upstream HTTP proxy requests\n"
          "\t-u --rtsp-user-agent <value>  User-Agent header for upstream RTSP requests "
          "(default: rtp2httpd/<version>)\n"
          "\t-N --rtsp-stun-server <host:port>  STUN server for RTSP NAT traversal "
          "(default: disabled)\n"
          "\t-O --cors-allow-origin <origin>  Set Access-Control-Allow-Origin header "
          "(default: disabled)\n"
          "\t   --hdhomerun         Enable HDHomeRun emulation (default: off)\n"
          "\t   --dlna-dms          Offer the channels as a DLNA media server "
          "(default: off; always off with r2h-token)\n"
          "\t   --dlna-dmc          Cast from the web player to DLNA renderers "
          "(default: off)\n"
          "\t   --lan-interface <name[,name]>  LAN interfaces for discovery and "
          "casting (default: auto)\n"
          "\t   --lan-device-name <name>  Name shown in device lists (default: rtp2httpd)\n"
          "\t   --lan-device-id <text>  Seed of the device identifiers (default: "
          "derived from the machine)\n"
          "\t   --access-log <path>  Write access logs to this file (default: disabled)\n"
          "\t   --log-format <format>  Access log format (nginx-style $variables)\n",
          prog);
}

static void parse_bind_cmd(char *arg) {
  char *p, *node, *service;

  if (arg && arg[0] == '/') {
    char *path;
    if (!bind_path_is_valid(arg)) {
      logger(LOG_ERROR, "Invalid Unix socket bind path: %s", arg);
      return;
    }
    path = strdup(arg);
    if (!path) {
      logger(LOG_ERROR, "Failed to allocate Unix socket bind path");
      return;
    }
    logger(LOG_DEBUG, "unix socket path: %s", path);
    add_bindaddr(BIND_ADDR_UNIX, NULL, NULL, path);
    return;
  }

  if (arg[0] == '[') {
    p = index(arg++, ']');
    if (p) {
      *p = '\0';
      p = rindex(++p, ':');
    }
  } else {
    p = rindex(arg, ':');
  }
  if (p) {
    *p = '\0';
    node = strdup(arg);
    service = strdup(p + 1);
  } else {
    node = NULL;
    service = strdup(arg);
  }

  logger(LOG_DEBUG, "node: %s, port: %s", node, service);
  add_bindaddr(BIND_ADDR_TCP, node, service, NULL);
}

void parse_cmd_line(int argc, char *argv[]) {
  const struct option longopts[] = {{"verbose", required_argument, 0, 'v'},
                                    {"quiet", no_argument, 0, 'q'},
                                    {"help", no_argument, 0, 'h'},
                                    {"noudpxy", no_argument, 0, 'U'},
                                    {"maxclients", required_argument, 0, 'm'},
                                    {"workers", required_argument, 0, 'w'},
                                    {"buffer-pool-max-size", required_argument, 0, 'b'},
                                    {"udp-rcvbuf-size", required_argument, 0, 'B'},
                                    {"listen", required_argument, 0, 'l'},
                                    {"config", required_argument, 0, 'c'},
                                    {"noconfig", no_argument, 0, 'C'},
                                    {"fcc-listen-port-range", required_argument, 0, 'P'},
                                    {"hostname", required_argument, 0, 'H'},
                                    {"xff", no_argument, 0, 'X'},
                                    {"r2h-token", required_argument, 0, 'T'},
                                    {"upstream-interface", required_argument, 0, 'i'},
                                    {"upstream-interface-fcc", required_argument, 0, 'f'},
                                    {"upstream-interface-rtsp", required_argument, 0, 't'},
                                    {"upstream-interface-multicast", required_argument, 0, 'r'},
                                    {"upstream-interface-http", required_argument, 0, 'y'},
                                    {"mcast-rejoin-interval", required_argument, 0, 'R'},
                                    {"ffmpeg-path", required_argument, 0, 'F'},
                                    {"ffmpeg-args", required_argument, 0, 'A'},
                                    {"video-snapshot", no_argument, 0, 'S'},
                                    {"status-page-path", required_argument, 0, 's'},
                                    {"player-page-path", required_argument, 0, 'p'},
                                    {"app-path-prefix", required_argument, 0, OPT_APP_PATH_PREFIX},
                                    {"use-relative-path-in-m3u", no_argument, 0, OPT_USE_RELATIVE_PATH_IN_M3U},
                                    {"external-m3u", required_argument, 0, 'M'},
                                    {"external-m3u-update-interval", required_argument, 0, 'I'},
                                    {"http-proxy-user-agent", required_argument, 0, 'g'},
                                    {"rtsp-stun-server", required_argument, 0, 'N'},
                                    {"rtsp-user-agent", required_argument, 0, 'u'},
                                    {"cors-allow-origin", required_argument, 0, 'O'},
                                    {"access-log", required_argument, 0, OPT_ACCESS_LOG},
                                    {"log-format", required_argument, 0, OPT_LOG_FORMAT},
                                    {"pid-file", required_argument, 0, OPT_PID_FILE},
                                    {"hdhomerun", no_argument, 0, OPT_HDHOMERUN},
                                    {"dlna-dms", no_argument, 0, OPT_DLNA_DMS},
                                    {"dlna-dmc", no_argument, 0, OPT_DLNA_DMC},
                                    {"lan-interface", required_argument, 0, OPT_LAN_INTERFACE},
                                    {"lan-device-name", required_argument, 0, OPT_LAN_DEVICE_NAME},
                                    {"lan-device-id", required_argument, 0, OPT_LAN_DEVICE_ID},
                                    {"strip-ts-null-packets", no_argument, 0, OPT_STRIP_TS_NULL_PACKETS},
                                    {0, 0, 0, 0}};

  const char short_opts[] = "v:qhUm:w:b:B:c:l:P:H:XT:i:f:t:r:y:R:F:A:s:p:M:I:SCg:N:u:O:";
  int option_index, opt;
  int configfile_failed = 1;

  /* Zero out config structure and initialize with defaults */
  memset(&config, 0, sizeof(config_t));
  config_init();

  while ((opt = getopt_long(argc, argv, short_opts, longopts, &option_index)) != -1) {
    switch (opt) {
    case 'q':
      option_apply_cli('v', "0");
      break;
    case 'h':
      usage(stdout, argv[0]);
      exit(EXIT_SUCCESS);
      break;
    case 'U':
      option_apply_cli('U', "no");
      break;
    case 'c':
      configfile_failed = parse_config_file(optarg);
      if (configfile_failed == 0)
        set_string(&config_file_path, optarg);
      break;
    case 'C':
      configfile_failed = 0;
      set_string(&config_file_path, NULL);
      break;
    case 'l':
      if (!bind_from_cli) {
        free_bindaddr(bind_addresses);
        bind_addresses = NULL;
      }
      parse_bind_cmd(optarg);
      bind_from_cli = true;
      break;
    default:
      if (option_apply_cli(opt, optarg) != 0) {
        logger(LOG_FATAL, "Unknown option! %d ", opt);
        usage(stderr, argv[0]);
        exit(EXIT_FAILURE);
      }
    }
  }
  if (configfile_failed) {
    configfile_failed = parse_config_file(CONFIGFILE);
    if (configfile_failed == 0)
      set_string(&config_file_path, CONFIGFILE);
  }
  if (configfile_failed) {
    logger(LOG_WARN, "No config file found");
    set_string(&config_file_path, NULL);
  }

  /* A LAN feature can be enabled after -c. Wait for the final options
   * before deciding whether to index the inline playlist. */
  inline_m3u_flush();

  /* External M3U is fetched asynchronously by the workers so that startup does
   * not wait for the network */
  if (config.external_m3u_url)
    logger(LOG_INFO, "External M3U configured: %s (will load asynchronously)", config.external_m3u_url);

  logger(LOG_DEBUG, "Verbosity: %d, Maxclients: %d, Workers: %d", config.verbosity, config.maxclients, config.workers);
}

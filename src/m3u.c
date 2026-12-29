#include "m3u.h"
#include "channel.h"
#include "configuration.h"
#include "epg.h"
#include "http.h"
#include "http_fetch.h"
#include "service.h"
#include "url_template.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>

#define MAX_M3U_LINE 4096
#define MAX_SERVICE_NAME 256
#define MAX_URL_LENGTH 2048
#define MAX_M3U_CONTENT (10 * 1024 * 1024) /* 10MB max */
#define M3U_BASE_URL_PLACEHOLDER "{BASE_URL}"

/* The #EXTINF entry being parsed */
typedef struct {
  char line[MAX_M3U_LINE];     /* Original #EXTINF line */
  char name[MAX_SERVICE_NAME]; /* Service name: group and channel name */
  char channel_name[MAX_SERVICE_NAME];
  char catchup_path[MAX_SERVICE_NAME + 32]; /* Shared by all URL lines of this EXTINF */
  char catchup_source[MAX_URL_LENGTH];      /* Empty if absent */
  int active;                               /* A valid #EXTINF is waiting for URL lines */
  int url_count;                            /* URL lines consumed so far */
} m3u_entry_t;

/* Global M3U cache for state tracking and transformed playlist */
static m3u_cache_t m3u_cache = {0};

static int append_path_with_trailing_slash(char *base, size_t base_size, const char *path) {
  size_t len;
  size_t path_len;
  int written;

  if (!base || base_size == 0 || !path)
    return -1;

  len = strlen(base);
  if (len >= base_size)
    return -1;

  path_len = strlen(path);
  written = snprintf(base + len, base_size - len, "%s%s", path, (path_len > 0 && path[path_len - 1] == '/') ? "" : "/");
  return (written >= 0 && (size_t)written < base_size - len) ? 0 : -1;
}

int m3u_is_header(const char *line) { return (strncmp(line, "#EXTM3U", 7) == 0); }

/* Copy an attribute value that starts at p, either quoted or ending at the next
 * whitespace. Returns 0 on success, -1 if it is unterminated or too long. */
static int copy_attribute_value(const char *p, char *value, size_t value_size) {
  const char *end;
  size_t len;

  while (isspace((unsigned char)*p))
    p++;

  if (*p == '"') {
    p++;
    end = strchr(p, '"');
    if (!end)
      return -1;
  } else {
    end = p;
    while (*end && !isspace((unsigned char)*end))
      end++;
  }

  len = (size_t)(end - p);
  if (len >= value_size)
    return -1;

  memcpy(value, p, len);
  value[len] = '\0';
  return 0;
}

/* Extract an attribute from an EXTINF line, e.g. catchup-source="rtsp://..." */
static int extract_attribute(const char *line, const char *attr_name, char *value, size_t value_size) {
  char pattern[128];
  const char *attr;

  snprintf(pattern, sizeof(pattern), "%s=", attr_name);
  attr = strstr(line, pattern);
  return attr ? copy_attribute_value(attr + strlen(pattern), value, value_size) : -1;
}

/* Extract the EPG URL (x-tvg-url or url-tvg, case insensitive) from an #EXTM3U line */
static int extract_tvg_url(const char *line, char *url, size_t url_size) {
  static const char *const names[] = {"x-tvg-url=", "url-tvg="};

  for (size_t i = 0; i < ARRAY_SIZE(names); i++) {
    const char *attr = strcasestr(line, names[i]);
    if (attr)
      return (copy_attribute_value(attr + strlen(names[i]), url, url_size) == 0 && url[0] != '\0') ? 0 : -1;
  }
  return -1;
}

static int is_http_url(const char *url) {
  return strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0;
}

/* Check if an IPv4 address is private (RFC 1918, RFC 6598)
 * Returns: 1 if private, 0 if public
 */
static int is_private_ipv4(const char *ip_str) {
  struct in_addr addr;
  uint32_t ip;

  if (inet_pton(AF_INET, ip_str, &addr) != 1) {
    return 0;
  }

  ip = ntohl(addr.s_addr);

  /* 10.0.0.0/8 */
  if ((ip & 0xFF000000) == 0x0A000000) {
    return 1;
  }

  /* 172.16.0.0/12 */
  if ((ip & 0xFFF00000) == 0xAC100000) {
    return 1;
  }

  /* 192.168.0.0/16 */
  if ((ip & 0xFFFF0000) == 0xC0A80000) {
    return 1;
  }

  /* 100.64.0.0/10 (Carrier-grade NAT) */
  if ((ip & 0xFFC00000) == 0x64400000) {
    return 1;
  }

  /* 169.254.0.0/16 (Link-local) */
  if ((ip & 0xFFFF0000) == 0xA9FE0000) {
    return 1;
  }

  return 0;
}

/* Preference among interface addresses, best first */
enum {
  ADDR_RANK_PRIVATE_IPV4,
  ADDR_RANK_PUBLIC_IPV4,
  ADDR_RANK_UPSTREAM_IPV4,
  ADDR_RANK_IPV6,
  ADDR_RANK_UPSTREAM_IPV6,
  ADDR_RANK_NONE,
};

static int is_upstream_interface(const char *ifname) {
  const char *const upstream[] = {config.upstream_interface, config.upstream_interface_fcc,
                                  config.upstream_interface_rtsp, config.upstream_interface_multicast,
                                  config.upstream_interface_http};

  for (size_t i = 0; i < ARRAY_SIZE(upstream); i++) {
    if (upstream[i][0] != '\0' && strcmp(ifname, upstream[i]) == 0)
      return 1;
  }
  return 0;
}

/* Pick the interface address clients are most likely to reach, else localhost */
static void select_local_host(char *host, size_t host_size) {
  struct ifaddrs *ifaddr, *ifa;
  int best_rank = ADDR_RANK_NONE;

  snprintf(host, host_size, "localhost");

  if (getifaddrs(&ifaddr) == -1) {
    logger(LOG_WARN, "Failed to get network interfaces, using localhost");
    return;
  }

  for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
    char addr[INET6_ADDRSTRLEN];
    int is_upstream, rank;

    if (!ifa->ifa_addr || (ifa->ifa_flags & IFF_LOOPBACK))
      continue;
    if (sockaddr_format_ip(ifa->ifa_addr, addr, sizeof(addr)) < 0)
      continue;

    is_upstream = is_upstream_interface(ifa->ifa_name);
    if (ifa->ifa_addr->sa_family == AF_INET) {
      rank = is_upstream ? ADDR_RANK_UPSTREAM_IPV4
                         : (is_private_ipv4(addr) ? ADDR_RANK_PRIVATE_IPV4 : ADDR_RANK_PUBLIC_IPV4);
    } else {
      struct sockaddr_in6 addr6;
      memcpy(&addr6, ifa->ifa_addr, sizeof(addr6));
      /* Link-local addresses are unusable without a zone ID */
      if (IN6_IS_ADDR_LINKLOCAL(&addr6.sin6_addr))
        continue;
      rank = is_upstream ? ADDR_RANK_UPSTREAM_IPV6 : ADDR_RANK_IPV6;
    }

    if (rank < best_rank) {
      best_rank = rank;
      snprintf(host, host_size, "%s", addr);
    }
  }

  freeifaddrs(ifaddr);
}

/* A configured hostname (optionally with protocol, port and path) wins over the
 * interface addresses. The app path prefix replaces any path in the hostname. */
char *get_server_address(void) {
  const char *server_port = "5140";
  char protocol[16] = {0};
  char host[256] = {0};
  char port[16] = {0};
  char path[1024] = {0};
  char host_formatted[300];
  char url[2048];
  int is_default_port;
  int written;

  /* Unix socket listeners do not provide a usable HTTP authority */
  for (bindaddr_t *ba = bind_addresses; ba; ba = ba->next) {
    if (ba->type == BIND_ADDR_TCP && ba->service) {
      server_port = ba->service;
      break;
    }
  }

  if (!config.hostname || config.hostname[0] == '\0') {
    select_local_host(host, sizeof(host));
  } else if (http_parse_url_components(config.hostname, protocol, host, port, path) != 0) {
    protocol[0] = port[0] = path[0] = '\0';
    snprintf(host, sizeof(host), "%s", config.hostname);
  }

  /* Without a protocol the URL points at this server; with one, at whatever the
   * user put in front of it, whose port is only known if given. */
  if (protocol[0] == '\0') {
    snprintf(protocol, sizeof(protocol), "http");
    if (port[0] == '\0')
      snprintf(port, sizeof(port), "%s", server_port);
  }

  if (format_host_for_url(host, host_formatted, sizeof(host_formatted)) != 0)
    return NULL;

  is_default_port = port[0] == '\0' || (strcmp(protocol, "http") == 0 && strcmp(port, "80") == 0) ||
                    (strcmp(protocol, "https") == 0 && strcmp(port, "443") == 0);
  written = snprintf(url, sizeof(url), "%s://%s%s%s", protocol, host_formatted, is_default_port ? "" : ":",
                     is_default_port ? "" : port);
  if (written < 0 || (size_t)written >= sizeof(url))
    return NULL;

  const char *url_path = path[0] ? path : "/";
  if (config.app_path_prefix && config.app_path_prefix[0] != '\0')
    url_path = config.app_path_prefix;

  if (append_path_with_trailing_slash(url, sizeof(url), url_path) != 0) {
    logger(LOG_ERROR, "Server address is too long");
    return NULL;
  }

  return strdup(url);
}

/* Extract service name from EXTINF line
 * Format: #EXTINF:-1 ... ,ServiceName
 * Returns the text after the last comma
 */
static int extract_service_name(const char *line, char *name, size_t name_size) {
  const char *comma_pos;
  const char *name_start;
  size_t name_len;

  comma_pos = strrchr(line, ',');
  if (!comma_pos) {
    return -1;
  }

  name_start = comma_pos + 1;

  /* Skip whitespace */
  while (isspace((unsigned char)*name_start)) {
    name_start++;
  }

  if (*name_start == '\0') {
    return -1;
  }

  /* Copy name and trim trailing whitespace/newline */
  strncpy(name, name_start, name_size - 1);
  name[name_size - 1] = '\0';

  /* Remove trailing whitespace and newline */
  name_len = strlen(name);
  while (name_len > 0 && isspace((unsigned char)name[name_len - 1])) {
    name[name_len - 1] = '\0';
    name_len--;
  }

  return 0;
}

static void rewrite_catchup_mode_for_proxy(const char *input_line, char *output_line, size_t output_size) {
  const char *append_mode;
  size_t prefix_len;

  if (!input_line || !output_line || output_size == 0)
    return;

  append_mode = strstr(input_line, "catchup=\"append\"");
  if (!append_mode) {
    strncpy(output_line, input_line, output_size - 1);
    output_line[output_size - 1] = '\0';
    return;
  }

  prefix_len = (size_t)(append_mode - input_line);
  if (snprintf(output_line, output_size, "%.*scatchup=\"default\"%s", (int)prefix_len, input_line,
               append_mode + strlen("catchup=\"append\"")) >= (int)output_size) {
    strncpy(output_line, input_line, output_size - 1);
    output_line[output_size - 1] = '\0';
  }
}

/* Extract dynamic query parameters (containing { or }) from URL
 * Returns: malloc'd string containing only dynamic params (caller must free),
 * or NULL if none
 */
static char *extract_dynamic_params(const char *url) {
  const char *query_start;
  const char *param_start;
  const char *param_end;
  const char *equals_pos;
  const char *value_start;
  int has_placeholder;
  char result[MAX_URL_LENGTH];
  size_t result_len = 0;
  int first_param = 1;

  query_start = strchr(url, '?');
  if (!query_start) {
    return NULL;
  }

  result[0] = '\0';
  param_start = query_start + 1;

  while (*param_start) {
    /* Find the end of this parameter */
    param_end = strchr(param_start, '&');
    if (!param_end) {
      param_end = param_start + strlen(param_start);
    }

    /* Find the equals sign */
    equals_pos = strchr(param_start, '=');
    if (equals_pos && equals_pos < param_end) {
      value_start = equals_pos + 1;

      /* Check if value contains { or } */
      has_placeholder = 0;
      for (const char *p = value_start; p < param_end; p++) {
        if (*p == '{' || *p == '}' || *p == '$') {
          has_placeholder = 1;
          break;
        }
      }

      if (has_placeholder) {
        /* Add this parameter to result */
        size_t param_len = param_end - param_start;
        if (result_len + param_len + 2 > sizeof(result)) {
          logger(LOG_WARN, "Dynamic params exceed buffer size, truncating");
          break;
        }
        if (!first_param) {
          result[result_len++] = '&';
        }
        memcpy(result + result_len, param_start, param_len);
        result_len += param_len;
        result[result_len] = '\0';
        first_param = 0;
      }
    }

    /* Move to next parameter */
    if (*param_end == '\0') {
      break;
    }
    param_start = param_end + 1;
  }

  if (result_len == 0) {
    return NULL;
  }

  return strdup(result);
}

static char *extract_catchup_template_query(const char *url) {
  url_template_analysis_t analysis;
  const char *begin_value;
  const char *end_value;
  const char *seek_param_name;
  char query[MAX_URL_LENGTH];

  if (!url)
    return NULL;

  if (url_template_analyze(url, &analysis) != 0) {
    return NULL;
  }

  if (!analysis.needs_begin && !analysis.needs_end)
    return NULL;

  begin_value = analysis.begin_template[0] ? analysis.begin_template : (analysis.needs_begin ? "${utc}" : "");
  end_value = analysis.end_template[0] ? analysis.end_template : (analysis.needs_end ? "${utcend}" : "");
  seek_param_name = analysis.seek_param_name[0] ? analysis.seek_param_name : "playseek";

  if (analysis.needs_end) {
    if (snprintf(query, sizeof(query), "%s=%s-%s", seek_param_name, begin_value, end_value) >= (int)sizeof(query)) {
      logger(LOG_WARN, "Catchup template query exceeds buffer size");
      return NULL;
    }
    return strdup(query);
  }

  if (snprintf(query, sizeof(query), "%s=%s", seek_param_name, begin_value) >= (int)sizeof(query)) {
    logger(LOG_WARN, "Catchup template query exceeds buffer size");
    return NULL;
  }

  return strdup(query);
}

static int build_appended_catchup_url(const char *base_url, const char *catchup_source, char *output,
                                      size_t output_size) {
  const char *separator;
  const char *suffix;
  int written;

  if (!base_url || !catchup_source || !output || output_size == 0)
    return -1;

  if (catchup_source[0] == '\0')
    return -1;

  separator = strchr(base_url, '?') ? "&" : "?";
  if (catchup_source[0] == '?' || catchup_source[0] == '&') {
    suffix = catchup_source + 1;
  } else {
    suffix = catchup_source;
  }

  written = snprintf(output, output_size, "%s%s%s", base_url, separator, suffix);
  if (written < 0 || (size_t)written >= output_size) {
    logger(LOG_WARN, "Appended catchup URL exceeds buffer size");
    return -1;
  }

  return 0;
}

/* Extract actual URL from http://host:port/protocol/actual_url format
 * Example: http://router.ccca.cc:5140/rtp/239.253.64.120:5140 ->
 * rtp://239.253.64.120:5140
 */
static int extract_wrapped_url(const char *url, char *extracted, size_t extracted_size) {
  const char *scheme_end;
  const char *host_start;
  const char *path_start;
  const char *protocol_end;
  char protocol[16];
  size_t protocol_len;

  /* Check if this is an HTTP(S) URL */
  if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) {
    return -1; /* Not an HTTP URL */
  }

  scheme_end = strstr(url, "://");
  if (!scheme_end) {
    return -1;
  }

  host_start = scheme_end + 3;

  /* Find path start (first / after host:port) */
  /* For IPv6, skip to closing bracket first */
  if (*host_start == '[') {
    const char *bracket_end = strchr(host_start, ']');
    if (!bracket_end) {
      return -1;
    }
    path_start = strchr(bracket_end, '/');
  } else {
    path_start = strchr(host_start, '/');
  }

  if (!path_start) {
    return -1; /* No path */
  }

  path_start++; /* Skip the slash */

  if (config.app_path_route && config.app_path_route[0] != '\0') {
    size_t prefix_len = strlen(config.app_path_route);
    if (strncmp(path_start, config.app_path_route, prefix_len) == 0 && path_start[prefix_len] == '/') {
      path_start += prefix_len + 1;
    }
  }

  /* Extract protocol (rtp, udp, rtsp) */
  protocol_end = strchr(path_start, '/');
  if (!protocol_end) {
    return -1; /* No protocol separator */
  }

  protocol_len = protocol_end - path_start;
  if (protocol_len >= sizeof(protocol)) {
    return -1; /* Protocol too long */
  }

  memcpy(protocol, path_start, protocol_len);
  protocol[protocol_len] = '\0';

  /* Check if protocol is supported */
  if (strcasecmp(protocol, "rtp") != 0 && strcasecmp(protocol, "udp") != 0 && strcasecmp(protocol, "rtsp") != 0 &&
      strcasecmp(protocol, "http") != 0) {
    return -1; /* Unsupported protocol */
  }

  /* Build extracted URL: protocol://rest_of_path */
  if (snprintf(extracted, extracted_size, "%s://%s", protocol, protocol_end + 1) >= (int)extracted_size) {
    return -1; /* Buffer too small */
  }

  return 0;
}

/* Build service URL for transformed M3U using placeholder
 * service_name: name of the service (will be URL encoded)
 * query_params: optional query parameters (can be NULL)
 * output: buffer to store URL
 * output_size: size of output buffer
 * Returns: 0 on success, -1 on error
 */
static int build_service_url(const char *service_name, const char *query_params, char *output, size_t output_size) {
  int has_query_params = query_params && query_params[0] != '\0';
  int has_r2h_token = config.r2h_token && config.r2h_token[0] != '\0';
  char *encoded_name = http_url_encode(service_name);
  char *encoded_token = has_r2h_token ? http_url_encode(config.r2h_token) : NULL;
  int result = -1;

  if (!encoded_name || (has_r2h_token && !encoded_token)) {
    logger(LOG_ERROR, "Failed to URL encode service name or r2h-token");
  } else {
    int written = snprintf(output, output_size, "%s%s%s%s%s%s", M3U_BASE_URL_PLACEHOLDER, encoded_name,
                           has_query_params ? "?" : "", has_query_params ? query_params : "",
                           has_r2h_token ? (has_query_params ? "&r2h-token=" : "?r2h-token=") : "",
                           has_r2h_token ? encoded_token : "");
    if (written < 0 || (size_t)written >= output_size)
      logger(LOG_ERROR, "Service URL too long: %s", service_name);
    else
      result = 0;
  }

  free(encoded_name);
  free(encoded_token);
  return result;
}

/* Check if URL can be recognized and converted to a service
 * Returns: 1 if URL can be handled, 0 otherwise
 */
static int is_url_recognizable(const char *url) {
  char extracted[MAX_URL_LENGTH];

  return extract_wrapped_url(url, extracted, sizeof(extracted)) == 0 || strncmp(url, "rtp://", 6) == 0 ||
         strncmp(url, "udp://", 6) == 0 || strncmp(url, "rtsp://", 7) == 0 || strncmp(url, "http://", 7) == 0;
}

/* Check whether a line looks like a stream URL (scheme://... or an absolute
 * path). Used to accept additional URL lines that follow an #EXTINF entry
 * whose first URL was already consumed, without picking up stray text. */
static int m3u_line_looks_like_url(const char *line) {
  if (line[0] == '/') {
    return 1;
  }
  return strstr(line, "://") != NULL;
}

/* Invalidate the cached content digest */
static void invalidate_m3u_digest(m3u_cache_t *cache) { cache->transformed_m3u_digest_valid = 0; }

/* Hash a string, distinguishing NULL from empty */
static void md5_update_string(MD5Context *ctx, const char *value) {
  uint8_t present = value ? 1 : 0;

  md5Update(ctx, &present, 1);
  if (value) {
    md5Update(ctx, (uint8_t *)(uintptr_t)value, strlen(value) + 1);
  }
}

/* Append a line and its terminator to the transformed M3U buffer */
static int append_m3u_line(const char *line) {
  size_t len = strlen(line);
  size_t needed = m3u_cache.transformed_m3u_used + len + 2;

  if (needed > m3u_cache.transformed_m3u_size) {
    size_t new_size = m3u_cache.transformed_m3u_size ? m3u_cache.transformed_m3u_size : 4096;
    while (new_size < needed)
      new_size *= 2;
    if (new_size > MAX_M3U_CONTENT) {
      logger(LOG_ERROR, "Transformed M3U too large");
      return -1;
    }

    char *new_buf = realloc(m3u_cache.transformed_m3u, new_size);
    if (!new_buf) {
      logger(LOG_ERROR, "Failed to grow transformed M3U buffer");
      return -1;
    }
    m3u_cache.transformed_m3u = new_buf;
    m3u_cache.transformed_m3u_size = new_size;
  }

  memcpy(m3u_cache.transformed_m3u + m3u_cache.transformed_m3u_used, line, len);
  m3u_cache.transformed_m3u_used += len;
  m3u_cache.transformed_m3u[m3u_cache.transformed_m3u_used++] = '\n';
  m3u_cache.transformed_m3u[m3u_cache.transformed_m3u_used] = '\0';

  invalidate_m3u_digest(&m3u_cache);
  return 0;
}

static void free_transformed_m3u_buffer(m3u_cache_t *cache) {
  free(cache->transformed_m3u);
  cache->transformed_m3u = NULL;
  cache->transformed_m3u_size = 0;
  cache->transformed_m3u_used = 0;
  cache->transformed_m3u_inline_end = 0;
  invalidate_m3u_digest(cache);
}

/* Find a unique service name by adding numeric suffix if needed
 * Returns: malloc'd string containing unique name (caller must free), or NULL
 * on error
 *
 * If service_name already exists:
 * - First occurrence keeps original name (no modification)
 * - Second occurrence gets name/2
 * - Third occurrence gets name/3, etc.
 * If service_name doesn't exist, returns copy of service_name
 */
static char *find_unique_service_name(const char *service_name) {
  service_t *existing;
  int max_suffix = 0;
  char test_name[MAX_SERVICE_NAME];
  int base_exists = 0;

  /* Check if base name exists and find max numbered suffix.
   * Service names use /label for $label differentiation (e.g.,
   * "group/channel/UHD"), so dedup is a simple string comparison. */
  for (existing = services; existing != NULL; existing = existing->next) {
    if (!existing->url)
      continue;

    /* Check for exact base name match */
    if (strcmp(existing->url, service_name) == 0) {
      base_exists = 1;
      /* Don't modify existing service, just note that base name is taken */
    }

    /* Check for numbered variants (name/2, name/3, etc.) */
    size_t base_len = strlen(service_name);
    if (strncmp(existing->url, service_name, base_len) == 0 && existing->url[base_len] == '/') {
      /* Extract the suffix number */
      const char *suffix_str = existing->url + base_len + 1;
      char *endptr;
      long suffix_num = strtol(suffix_str, &endptr, 10);

      /* Valid if entire remaining string is a number */
      if (*suffix_str != '\0' && *endptr == '\0' && suffix_num > 0 && suffix_num < 1000) {
        if (suffix_num > max_suffix) {
          max_suffix = (int)suffix_num;
        }
      }
    }
  }

  /* If no conflicts, use base name as-is */
  if (!base_exists && max_suffix == 0) {
    return strdup(service_name);
  }

  /* Base name is taken, assign next available number */
  int next_suffix = (max_suffix > 0) ? max_suffix + 1 : 2;
  snprintf(test_name, sizeof(test_name), "%s/%d", service_name, next_suffix);

  return strdup(test_name);
}

/* Create a service from name and URL
 * Returns: malloc'd string containing the actual unique service name used
 * (caller must free), or NULL on error
 */
static char *create_service_from_url(const char *service_name, const char *url, service_source_t source,
                                     int strip_url_label) {
  char normalized_url[MAX_URL_LENGTH];
  service_t *new_service = NULL;
  service_t **services_tail;
  char *unique_name = NULL;

  /* Try to extract wrapped URL (e.g., http://router:5140/rtp/239.x.x.x ->
   * rtp://239.x.x.x) */
  if (extract_wrapped_url(url, normalized_url, sizeof(normalized_url)) != 0) {
    if (strlen(url) >= sizeof(normalized_url)) {
      logger(LOG_WARN, "URL too long in M3U entry: %s", service_name);
      return NULL;
    }
    snprintf(normalized_url, sizeof(normalized_url), "%s", url);
  }

  /* Strip $label suffix only for main entry URLs.
   * catchup-source does not support $label semantics, so preserve it
   * literally when creating catchup services. */
  if (strip_url_label)
    http_strip_url_label(normalized_url);

  /* Find unique service name (handles duplicates automatically) */
  unique_name = find_unique_service_name(service_name);
  if (!unique_name) {
    logger(LOG_ERROR, "Failed to generate unique service name for: %s", service_name);
    return NULL;
  }

  logger(LOG_DEBUG, "Creating service from M3U: %s -> %s %s", service_name, unique_name, normalized_url);

  /* Create service based on URL type */
  if (strncmp(normalized_url, "rtp://", 6) == 0 || strncmp(normalized_url, "udp://", 6) == 0) {
    new_service = service_create_from_rtp_url(normalized_url);
  } else if (strncmp(normalized_url, "rtsp://", 7) == 0) {
    new_service = service_create_from_rtsp_url(normalized_url);
  } else if (strncmp(normalized_url, "http://", 7) == 0) {
    new_service = service_create_from_http_url(normalized_url);
  } else {
    logger(LOG_WARN, "Unsupported URL format in M3U: %s", normalized_url);
    free(unique_name);
    return NULL;
  }

  if (!new_service) {
    logger(LOG_ERROR, "Failed to create service from M3U entry: %s", service_name);
    free(unique_name);
    return NULL;
  }

  /* Set service URL (name) to unique name */
  /* Free the URL that was set by service_create_* functions */
  free(new_service->url);
  new_service->url = strdup(unique_name); /* Copy unique name to service */
  if (!new_service->url) {
    logger(LOG_ERROR, "Failed to allocate service URL");
    service_free(new_service);
    free(unique_name);
    return NULL;
  }

  /* Set service source */
  new_service->source = source;

  /* Add to global services list */
  services_tail = &services;
  while (*services_tail != NULL) {
    services_tail = &(*services_tail)->next;
  }
  *services_tail = new_service;
  new_service->next = NULL;

  /* Add to service hashmap for O(1) lookup */
  service_hashmap_add(new_service);

  logger(LOG_DEBUG, "Service created: %s [%s]", unique_name, source == SERVICE_SOURCE_INLINE ? "inline" : "external");

  /* Return the unique name for use in transformed M3U */
  return unique_name;
}

/* Copy the next line without its terminator and trailing whitespace, truncating
 * it if necessary. Returns the start of the following line. */
static const char *read_line(const char *content, char *line, size_t line_size) {
  size_t full_len = strcspn(content, "\n");
  size_t len = full_len < line_size ? full_len : line_size - 1;

  memcpy(line, content, len);
  while (len > 0 && isspace((unsigned char)line[len - 1]))
    len--;
  line[len] = '\0';

  return content + full_len + (content[full_len] == '\n');
}

/* Start a new entry from an #EXTINF line. The line is only written out together
 * with the first URL, once the unique service name is known. */
static void parse_extinf(const char *line, m3u_entry_t *entry) {
  char base_name[MAX_SERVICE_NAME];
  char group_title[MAX_SERVICE_NAME];

  memset(entry, 0, sizeof(*entry));

  if (extract_service_name(line, base_name, sizeof(base_name)) != 0) {
    logger(LOG_WARN, "Failed to extract service name from EXTINF line");
    return;
  }

  snprintf(entry->channel_name, sizeof(entry->channel_name), "%s", base_name);

  /* Service name is "group-title/name", shortening the group to make it fit */
  size_t group_room = sizeof(entry->name) - strlen(base_name) - 1;
  if (group_room > 1 && extract_attribute(line, "group-title", group_title, sizeof(group_title)) == 0 &&
      group_title[0] != '\0') {
    size_t group_len = strlen(group_title);
    if (group_len >= group_room) {
      group_len = group_room - 1;
      /* Do not cut a UTF-8 sequence in half */
      while (group_len > 0 && ((unsigned char)group_title[group_len] & 0xC0) == 0x80)
        group_len--;
      logger(LOG_WARN, "Group title truncated for service: %s", base_name);
    }
    group_title[group_len] = '\0';
    snprintf(entry->name, sizeof(entry->name), "%s/%s", group_title, base_name);
  } else {
    snprintf(entry->name, sizeof(entry->name), "%s", base_name);
  }

  if (extract_attribute(line, "catchup-source", entry->catchup_source, sizeof(entry->catchup_source)) != 0)
    entry->catchup_source[0] = '\0';

  snprintf(entry->line, sizeof(entry->line), "%s", line);
  entry->active = 1;
}

/* Create the catchup service of an entry and write its #EXTINF line pointing to
 * it. The original line is written if there is nothing to rewrite. */
static void append_extinf(m3u_entry_t *entry, const char *url, const char *service_name, service_source_t source) {
  char appended_url[MAX_URL_LENGTH];
  char name[MAX_SERVICE_NAME + 20];
  char rewritten[MAX_M3U_LINE];
  char proxy_url[MAX_URL_LENGTH];
  const char *catchup_url = entry->catchup_source;
  char *catchup_name = NULL;

  if (catchup_url[0] != '\0') {
    /* A source that is not a URL of its own is a suffix for the live URL */
    if (!is_url_recognizable(catchup_url))
      catchup_url =
          build_appended_catchup_url(url, catchup_url, appended_url, sizeof(appended_url)) == 0 ? appended_url : NULL;

    if (catchup_url) {
      snprintf(name, sizeof(name), "%s/catchup", service_name);
      catchup_name = create_service_from_url(name, catchup_url, source, 0);
    }
  }

  if (!catchup_name) {
    append_m3u_line(entry->line);
    return;
  }

  if (channel_url_is_mpegts(catchup_url) && url_template_has_placeholders(catchup_url) &&
      strlen(catchup_name) < sizeof(entry->catchup_path))
    snprintf(entry->catchup_path, sizeof(entry->catchup_path), "%s", catchup_name);

  rewrite_catchup_mode_for_proxy(entry->line, rewritten, sizeof(rewritten));

  char *query = extract_catchup_template_query(catchup_url);
  char *value = strstr(rewritten, "catchup-source=\"");
  if (value && build_service_url(catchup_name, query, proxy_url, sizeof(proxy_url)) == 0) {
    char final_line[MAX_M3U_LINE];
    value += strlen("catchup-source=\"");
    snprintf(final_line, sizeof(final_line), "%.*s%s%s", (int)(value - rewritten), rewritten, proxy_url,
             value + strcspn(value, "\""));
    append_m3u_line(final_line);
  } else {
    append_m3u_line(rewritten);
  }

  free(query);
  free(catchup_name);
}

/* Add the live service of a URL line to the channel index */
static void index_channel_source(const m3u_entry_t *entry, const char *service_name, const char *label, const char *url,
                                 service_source_t source) {
  char group[MAX_SERVICE_NAME], logo[MAX_URL_LENGTH], tvg_id[MAX_SERVICE_NAME], tvg_name[MAX_SERVICE_NAME],
      tvg_chno[64];
  const struct {
    const char *name;
    char *value;
    size_t size;
  } attributes[] = {
      {"group-title", group, sizeof(group)},    {"tvg-logo", logo, sizeof(logo)},
      {"tvg-id", tvg_id, sizeof(tvg_id)},       {"tvg-name", tvg_name, sizeof(tvg_name)},
      {"tvg-chno", tvg_chno, sizeof(tvg_chno)},
  };

  for (size_t i = 0; i < ARRAY_SIZE(attributes); i++) {
    if (extract_attribute(entry->line, attributes[i].name, attributes[i].value, attributes[i].size) != 0)
      attributes[i].value[0] = '\0';
  }

  channel_entry_t channel = {.name = entry->channel_name,
                             .group = group,
                             .logo = logo,
                             .tvg_id = tvg_id,
                             .tvg_name = tvg_name,
                             .tvg_chno = tvg_chno,
                             .catchup_path = entry->catchup_path[0] ? entry->catchup_path : NULL};
  channel_index_add(&channel, service_name, label[0] ? label + 1 : "", url, source == SERVICE_SOURCE_EXTERNAL);
}

/* Create the service for a URL line and write the line pointing to it. Lines
 * that cannot be proxied are written unchanged. */
static void process_url_line(m3u_entry_t *entry, const char *line, service_source_t source) {
  int first_url = entry->url_count++ == 0;
  char *service_name = NULL;
  const char *label = http_find_url_label(line);

  if (!label)
    label = "";

  if (is_url_recognizable(line)) {
    /* "$label" becomes "/label", so that sources of the same channel with
     * different labels get distinct paths */
    char name[MAX_SERVICE_NAME];
    snprintf(name, sizeof(name), "%s%s%s", entry->name, label[0] && label[1] ? "/" : "", label[0] ? label + 1 : "");
    service_name = create_service_from_url(name, line, source, 1);
  } else {
    logger(LOG_DEBUG, "Preserving unrecognizable URL: %s", line);
  }

  if (!service_name) {
    if (first_url)
      append_m3u_line(entry->line);
    append_m3u_line(line);
    return;
  }

  char url[MAX_M3U_LINE];
  snprintf(url, sizeof(url), "%s", line);
  http_strip_url_label(url);

  /* The #EXTINF line can carry only one catchup-source, so further URLs just
   * contribute their own live service. */
  if (first_url)
    append_extinf(entry, url, service_name, source);
  index_channel_source(entry, service_name, label, url, source);

  char proxy_url[MAX_URL_LENGTH + MAX_SERVICE_NAME];
  char *query = extract_dynamic_params(url);
  if (build_service_url(service_name, query, proxy_url, MAX_URL_LENGTH) == 0) {
    /* The raw $label stays the last part of the URL, after any query */
    size_t len = strlen(proxy_url);
    snprintf(proxy_url + len, sizeof(proxy_url) - len, "%s", label);
    append_m3u_line(proxy_url);
  } else {
    append_m3u_line(line);
  }

  free(query);
  free(service_name);
}

int m3u_parse_and_create_services(const char *content, const char *source_url) {
  service_source_t source =
      (!source_url || strcmp(source_url, "inline") == 0) ? SERVICE_SOURCE_INLINE : SERVICE_SOURCE_EXTERNAL;
  int is_remote = source == SERVICE_SOURCE_EXTERNAL && strncmp(source_url, "file://", 7) != 0;
  char line[MAX_M3U_LINE];
  m3u_entry_t entry = {0};
  /* Blank separator owed after the current entry. Writing it only before the
   * next tag keeps further URL lines of the same entry contiguous. */
  int pending_gap = 0;
  int entry_count = 0;

  if (strncmp(content, "\xEF\xBB\xBF", 3) == 0)
    content += 3;

  logger(LOG_INFO, "Parsing M3U content from: %s", source_url ? source_url : "inline");

  while (*content) {
    content = read_line(content, line, sizeof(line));
    if (line[0] == '\0')
      continue;

    if (line[0] == '#') {
      if (pending_gap)
        append_m3u_line("");
      pending_gap = 0;

      if (m3u_is_header(line)) {
        /* The header is generated per request, see m3u_generate_playlist() */
        char tvg_url[MAX_URL_LENGTH];
        if (extract_tvg_url(line, tvg_url, sizeof(tvg_url)) == 0) {
          /* Only the administrator's own playlists may name local files */
          if (is_remote && !is_http_url(tvg_url)) {
            logger(LOG_WARN, "Ignoring EPG URL of remote M3U, only http:// and https:// are allowed: %s", tvg_url);
          } else {
            logger(LOG_INFO, "Found EPG URL in M3U header: %s", tvg_url);
            epg_set_url(tvg_url);
          }
        }
      } else if (strncmp(line, "#EXTINF:", 8) == 0) {
        parse_extinf(line, &entry);
      } else {
        append_m3u_line(line);
      }
      continue;
    }

    /* After the first URL, only lines that look like URLs are accepted as
     * additional sources of the same entry */
    if (entry.active && (entry.url_count == 0 || m3u_line_looks_like_url(line))) {
      process_url_line(&entry, line, source);
      pending_gap = 1;
      entry_count++;
    }
  }

  if (pending_gap)
    append_m3u_line("");

  if (source == SERVICE_SOURCE_INLINE)
    m3u_cache.transformed_m3u_inline_end = m3u_cache.transformed_m3u_used;

  channel_index_commit();

  logger(LOG_INFO, "Parsed %d M3U entries, generated transformed playlist (%zu bytes)", entry_count,
         m3u_cache.transformed_m3u_used);

  return 0;
}

char *m3u_generate_playlist(const char *base_url) {
  const epg_cache_t *epg = epg_get_cache();
  const size_t placeholder_len = strlen(M3U_BASE_URL_PLACEHOLDER);
  const char *src = m3u_cache.transformed_m3u;
  char *encoded_token = NULL;
  char *result = NULL;

  if (!src || m3u_cache.transformed_m3u_used == 0 || !base_url)
    return NULL;

  if (config.r2h_token && config.r2h_token[0] != '\0') {
    encoded_token = http_url_encode(config.r2h_token);
    if (!encoded_token)
      logger(LOG_ERROR, "Failed to URL encode r2h-token for EPG URL");
  }

  size_t base_url_len = strlen(base_url);
  size_t size = m3u_cache.transformed_m3u_used + base_url_len + (encoded_token ? strlen(encoded_token) : 0) + 128;
  for (const char *p = src; (p = strstr(p, M3U_BASE_URL_PLACEHOLDER)) != NULL; p += placeholder_len)
    size += base_url_len;

  result = malloc(size);
  if (!result) {
    logger(LOG_ERROR, "Failed to allocate result buffer for M3U generation");
    free(encoded_token);
    return NULL;
  }

  size_t used = 0;
  if (epg->url) {
    str_appendf(result, size, &used, "#EXTM3U x-tvg-url=\"%sepg.xml%s%s%s\"\n\n", base_url,
                epg->is_gzipped ? ".gz" : "", encoded_token ? "?r2h-token=" : "", encoded_token ? encoded_token : "");
  } else {
    str_appendf(result, size, &used, "#EXTM3U\n\n");
  }
  free(encoded_token);

  const char *next;
  while ((next = strstr(src, M3U_BASE_URL_PLACEHOLDER)) != NULL) {
    memcpy(result + used, src, (size_t)(next - src));
    used += (size_t)(next - src);
    memcpy(result + used, base_url, base_url_len);
    used += base_url_len;
    src = next + placeholder_len;
  }
  memcpy(result + used, src, strlen(src) + 1);

  return result;
}

int m3u_get_etag(const char *base_url, char *etag, size_t etag_size) {
  MD5Context ctx;
  epg_cache_t *epg;
  uint8_t flags;

  if (!base_url || !etag || etag_size < 33 || !m3u_cache.transformed_m3u || m3u_cache.transformed_m3u_used == 0) {
    return -1;
  }

  /* The full-buffer hash only runs after the buffer changes */
  if (!m3u_cache.transformed_m3u_digest_valid) {
    md5Init(&ctx);
    md5Update(&ctx, (uint8_t *)m3u_cache.transformed_m3u, m3u_cache.transformed_m3u_used);
    md5Finalize(&ctx);
    memcpy(m3u_cache.transformed_m3u_digest, ctx.digest, sizeof(m3u_cache.transformed_m3u_digest));
    m3u_cache.transformed_m3u_digest_valid = 1;
  }

  /* Per request: hash the digest with the other inputs of
   * m3u_generate_playlist(), which together are only a few dozen bytes */
  epg = epg_get_cache();
  flags = (uint8_t)(((epg && epg->url) ? 0x01 : 0) | ((epg && epg->is_gzipped) ? 0x02 : 0));

  md5Init(&ctx);
  md5Update(&ctx, m3u_cache.transformed_m3u_digest, sizeof(m3u_cache.transformed_m3u_digest));
  md5Update(&ctx, &flags, 1);
  md5_update_string(&ctx, config.r2h_token);
  md5_update_string(&ctx, base_url);
  md5Finalize(&ctx);

  md5_to_hex(ctx.digest, etag);
  return 0;
}

void m3u_reset_transformed_playlist(void) {
  free_transformed_m3u_buffer(&m3u_cache);
  channel_index_clear();
}

int m3u_cache_snapshot(m3u_cache_t *snapshot) {
  if (!snapshot)
    return -1;

  *snapshot = m3u_cache;
  snapshot->transformed_m3u = NULL;
  snapshot->channels = channel_index_snapshot();
  if (!snapshot->channels) {
    memset(snapshot, 0, sizeof(*snapshot));
    return -1;
  }

  if (m3u_cache.transformed_m3u && m3u_cache.transformed_m3u_size > 0) {
    snapshot->transformed_m3u = malloc(m3u_cache.transformed_m3u_size);
    if (!snapshot->transformed_m3u) {
      channel_index_snapshot_free(snapshot->channels);
      memset(snapshot, 0, sizeof(*snapshot));
      return -1;
    }
    memcpy(snapshot->transformed_m3u, m3u_cache.transformed_m3u, m3u_cache.transformed_m3u_size);
  }

  return 0;
}

void m3u_cache_snapshot_free(m3u_cache_t *snapshot) {
  if (!snapshot)
    return;

  free_transformed_m3u_buffer(snapshot);
  channel_index_snapshot_free(snapshot->channels);
  memset(snapshot, 0, sizeof(*snapshot));
}

void m3u_cache_restore_snapshot(m3u_cache_t *snapshot) {
  if (!snapshot)
    return;

  free_transformed_m3u_buffer(&m3u_cache);
  m3u_cache = *snapshot;
  m3u_cache.channels = NULL;
  channel_index_restore(snapshot->channels);
  memset(snapshot, 0, sizeof(*snapshot));
}

/* Truncate the playlist to its inline content before an external reload */
static void m3u_reset_external_playlist(void) {
  channel_index_clear_external();
  if (m3u_cache.transformed_m3u && m3u_cache.transformed_m3u_inline_end < m3u_cache.transformed_m3u_used) {
    m3u_cache.transformed_m3u_used = m3u_cache.transformed_m3u_inline_end;
    m3u_cache.transformed_m3u[m3u_cache.transformed_m3u_used] = '\0';
    invalidate_m3u_digest(&m3u_cache);
  }
}

static void m3u_reload_async_callback(char *content, size_t content_size, void *user_data) {
  int epfd = (int)(intptr_t)user_data;

  (void)content_size;

  channel_index_set_external_loaded();

  if (!content) {
    int delay_sec = http_fetch_schedule_retry(&m3u_cache.retry_count, &m3u_cache.next_retry_time);
    if (delay_sec > 0) {
      logger(LOG_ERROR, "Async external M3U fetch failed: %s, will retry in %d seconds (retry %d/%d)",
             config.external_m3u_url, delay_sec, m3u_cache.retry_count, HTTP_FETCH_MAX_RETRY_COUNT);
    } else {
      logger(LOG_ERROR,
             "Async external M3U fetch failed: %s, max retries (%d) exceeded, will wait for next update interval",
             config.external_m3u_url, HTTP_FETCH_MAX_RETRY_COUNT);
    }
    return;
  }

  /* Replace the external services and their part of the playlist */
  service_free_external();
  m3u_reset_external_playlist();
  m3u_parse_and_create_services(content, config.external_m3u_url);
  free(content);

  if (epg_get_cache()->url)
    epg_fetch_async(epfd);

  m3u_cache.retry_count = 0;
  m3u_cache.next_retry_time = 0;

  logger(LOG_INFO, "External M3U reloaded successfully (async)");
}

int m3u_reload_external_async(int epfd) {
  if (!config.external_m3u_url) {
    logger(LOG_DEBUG, "No external M3U URL configured, skipping async reload");
    return -1;
  }

  logger(LOG_DEBUG, "Starting async reload of external M3U: %s", config.external_m3u_url);
  http_fetch_start_async(config.external_m3u_url, m3u_reload_async_callback, (void *)(intptr_t)epfd, epfd);
  return 0;
}

m3u_cache_t *m3u_get_cache(void) { return &m3u_cache; }

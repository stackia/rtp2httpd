#ifndef SERVICE_H
#define SERVICE_H

#include <netdb.h>
#include <stdint.h>

#include "url_template.h"

/* ========== HTTP/SERVICE BUFFER SIZE CONFIGURATION ========== */

/* HTTP URL component buffers - for parsing multicast URLs */
#ifndef HTTP_ADDR_COMPONENT_SIZE
#define HTTP_ADDR_COMPONENT_SIZE 256
#endif

#ifndef HTTP_PORT_COMPONENT_SIZE
#define HTTP_PORT_COMPONENT_SIZE 16
#endif

/* Service type enumeration */
typedef enum { SERVICE_MRTP = 0, SERVICE_RTSP, SERVICE_HTTP } service_type_t;

/* Service source enumeration - tracks where the service was created from */
typedef enum {
  SERVICE_SOURCE_INLINE = 0,  /* From inline M3U in config file */
  SERVICE_SOURCE_EXTERNAL = 1 /* From external M3U URL */
} service_source_t;

/* Seek mode enumeration - controls RTSP recent-clock optimization opt-in */
typedef enum {
  SEEK_MODE_PASSTHROUGH = 0, /* Default: never use Range: clock= path */
  SEEK_MODE_RANGE = 1        /* Opt-in: enable Range: clock= path when in window */
} seek_mode_t;

/* Default recency window when r2h-seek-mode=range is given without seconds */
#define SEEK_MODE_DEFAULT_WINDOW_SECONDS 3600
/* Upper bound on a configurable window — 24 hours */
#define SEEK_MODE_MAX_WINDOW_SECONDS 86400

/* Seek parameters, taken from the URL of a service or request */
typedef struct seek_config_s {
  char *param_name;           /* Name of the seek parameter (e.g., "playseek", "tvdr") */
  char *param_value;          /* Its value: a time or time range */
  int begin_offset_seconds;   /* Shift of the begin time from r2h-seek-offset */
  int end_offset_seconds;     /* Shift of the end time from r2h-seek-offset */
  seek_mode_t mode;           /* From r2h-seek-mode */
  int mode_tz_explicit;       /* 1 if range(...) explicitly specified a TZ */
  int mode_tz_offset_seconds; /* TZ offset from range(TZ/...) when explicit */
  int mode_window_seconds;    /* Recency window from range(.../seconds) */
  int tz_explicit;            /* 1 if r2h-seek-tz specified the seek time zone */
  int tz_offset_seconds;      /* TZ offset from r2h-seek-tz (overrides User-Agent TZ/) */
} seek_config_t;

/**
 * Service configuration structure
 * Represents a single media service (multicast RTP/UDP or RTSP stream)
 */
typedef struct service_s {
  char *url;
  char *msrc; /* Multicast source address (NULL if not source-specific) */
  service_type_t service_type;
  service_source_t source; /* Source of this service (inline or external) */
  struct addrinfo *addr;
  struct addrinfo *msrc_addr;
  struct addrinfo *fcc_addr;
  int fcc_type;       /* FCC protocol type */
  uint16_t fec_port;  /* FEC multicast port (0 if not configured) */
  char *rtp_url;      /* Full RTP URL for SERVICE_MRTP */
  char *rtsp_url;     /* Full RTSP URL for SERVICE_RTSP */
  char *http_url;     /* Full HTTP URL for SERVICE_HTTP */
  seek_config_t seek; /* Seek parameters (RTSP and HTTP) */
  char *user_agent;   /* User-Agent header for timezone detection */
  char *ifname;       /* Per-service upstream interface override (from r2h-ifname) */
  char *ifname_fcc;   /* Per-service FCC interface override (from r2h-ifname-fcc) */
  struct service_s *next;
} service_t;

/* GLOBALS */
extern service_t *services;

/**
 * Create service from UDPxy format URL
 * Format: /udp/multicast_addr:port or
 * /rtp/multicast_addr:port[@source_addr:port]
 *
 * @param url URL string to parse
 * @return Pointer to newly allocated service structure or NULL on failure
 */
service_t *service_create_from_udpxy_url(const char *url);

/**
 * Create service from RTSP URL
 * Accepts both HTTP request format and direct RTSP URL format
 * Extracts playseek parameter from query string
 *
 * Supported formats:
 *   - HTTP request format: /rtsp/server:port/path?query&playseek=...
 *   - Direct RTSP format: rtsp://server:port/path?query&playseek=...
 *
 * @param http_url URL to parse (either format)
 * @return Pointer to newly allocated service structure or NULL on failure
 */
service_t *service_create_from_rtsp_url(const char *http_url);

/**
 * Create service from RTP/UDP URL
 * Accepts both HTTP request format and direct URL format for RTP and UDP
 * Parses multicast address, source address, and FCC parameter from URL
 * Both RTP and UDP URLs are treated as SERVICE_MRTP
 *
 * Supported formats:
 *   - HTTP RTP format: /rtp/multicast_addr:port[@source]?fcc=...
 *   - HTTP UDP format: /udp/multicast_addr:port[@source]?fcc=...
 *   - Direct RTP format: rtp://multicast_addr:port[@source]?fcc=...
 *   - Direct UDP format: udp://multicast_addr:port[@source]?fcc=...
 *
 * @param http_url URL to parse (any of the above formats)
 * @return Pointer to newly allocated service structure or NULL on failure
 */
service_t *service_create_from_rtp_url(const char *http_url);

/**
 * Create service from HTTP proxy URL
 * Accepts format: /http/host:port/path?query
 *
 * @param http_url URL to parse
 * @return Pointer to newly allocated service structure or NULL on failure
 */
service_t *service_create_from_http_url(const char *http_url);

/**
 * Analyze a seek parameter once and reuse the result across RTSP/HTTP flows.
 * Times that cannot be parsed are reported through begin_parsed/end_parsed.
 *
 * @param seek Seek parameters of the service
 * @param user_agent User-Agent header for timezone detection (may be NULL)
 * @param result Output parse result structure
 */
void service_parse_seek_value(const seek_config_t *seek, const char *user_agent, seek_parse_result_t *result);

/**
 * Append r2h-seek-tz=UTC to a proxy URL unless it already carries r2h-seek-tz.
 * Used when rewriting redirect Locations after this request already resolved
 * the seek time zone, so the follow-up request does not re-apply the
 * User-Agent TZ/ to times that are already UTC.
 *
 * @param url URL to modify in place (query is inserted before any '#fragment')
 * @param url_size Size of the url buffer
 * @return 1 if appended, 0 if already present, -1 if the buffer is too small
 */
int service_append_seek_tz_utc(char *url, size_t url_size);

/**
 * Format a recent seek begin time for RTSP PLAY Range clock headers.
 *
 * @param parse_result Parsed seek value
 * @param output Output buffer for formatted yyyyMMddTHHmmssZ value
 * @param output_size Size of output buffer
 * @return 1 if seek is recent and formatted, 0 if not applicable, -1 on error
 */
int service_format_recent_seek_range(const seek_parse_result_t *parse_result, char *output, size_t output_size);

/**
 * Create a new service derived from a configured service, applying any
 * request-side query parameters with request-wins precedence over
 * M3U-configured r2h-* control parameters.
 *
 * Always returns a freshly allocated service on success: a deep clone of the
 * configured service when the request carries no query string, otherwise a
 * service rebuilt from the merged URL. Works for RTP, RTSP, and HTTP services
 * based on expected_type, merging into rtsp_url / http_url / rtp_url
 * accordingly.
 *
 * @param configured_service The configured service (RTP, RTSP, or HTTP)
 * @param request_url The HTTP request URL (may contain query params)
 * @param expected_type Expected service type (SERVICE_MRTP, SERVICE_RTSP, or
 *                      SERVICE_HTTP)
 * @return Newly allocated service on success; NULL strictly on failure (e.g.
 *         merged URL exceeds HTTP_URL_BUFFER_SIZE, allocation failure, type
 *         mismatch). Callers must treat NULL as a hard error and must not fall
 *         back to the configured service, otherwise the user's overrides would
 *         be silently dropped.
 */
service_t *service_create_with_query_merge(service_t *configured_service, const char *request_url,
                                           service_type_t expected_type);

/**
 * Clone a service structure (deep copy)
 * Creates a completely independent copy of the service with all fields
 * duplicated The cloned service is not added to the global services list
 *
 * @param service Service structure to clone
 * @return Pointer to newly allocated cloned service structure or NULL on
 * failure
 */
service_t *service_clone(service_t *service);

/** Set the Unix time range on a private copy of an M3U catch-up service. */
int service_set_catchup_range(service_t *service, const char *range);

/**
 * Free service structure allocated by service creation functions
 *
 * @param service Service structure to free
 */
void service_free(service_t *service);

/**
 * Free a linked list of services.
 *
 * @param head First service in the list
 */
void service_free_list(service_t *head);

/**
 * Clone the global services list.
 *
 * @return Pointer to cloned global services list or NULL if there are no services
 */
service_t *service_clone_all(void);

/**
 * Replace the global services list with a previously cloned list.
 * Rebuilds the service lookup hashmap for the new list.
 *
 * @param new_services New global services list, or NULL to clear services
 */
void service_replace_all(service_t *new_services);

/**
 * Free services from external M3U in the global services list
 * This preserves inline services from the configuration file
 * and only removes services loaded from external M3U URLs
 */
void service_free_external(void);

/**
 * Free all services in the global services list
 * Free hashmap, then frees all services (both inline and external)
 * Used during config reload
 */
void service_free_all(void);

/**
 * Initialize the service lookup hashmap
 * Must be called before any services are added
 */
void service_hashmap_init(void);

/**
 * Add a service to the lookup hashmap
 * Should be called whenever a service is added to the global services list
 *
 * @param service Service to add to the hashmap
 */
void service_hashmap_add(service_t *service);

/**
 * Lookup a service by URL in O(1) time using the hashmap
 *
 * @param url URL to lookup
 * @return Pointer to service structure or NULL if not found
 */
service_t *service_hashmap_get(const char *url);

/**
 * Resolve upstream URL by substituting template placeholders or appending
 * seek parameters (query-append mode).
 *
 * Template mode: if URL contains placeholders, substitute them using
 * begin/end times from parse_result.
 * Query-append mode: if no placeholders, append seek param as query parameter.
 *
 * @param url The upstream URL (may contain template placeholders)
 * @param seek_param_name Seek parameter name (e.g., "playseek")
 * @param parse_result Parsed seek value
 * @param output Output buffer for resolved URL
 * @param output_size Size of output buffer
 * @return 0 on success, -1 on error
 */
int service_resolve_upstream_url(const char *url, const char *seek_param_name, const seek_parse_result_t *parse_result,
                                 char *output, size_t output_size);

/**
 * Find a query parameter, copy its URL-decoded value into the caller's buffer,
 * and remove the parameter from the query string in place. If the parameter is
 * present multiple times, only the first occurrence's value is returned and
 * every subsequent duplicate is also stripped to prevent the leftover copies
 * from leaking into the upstream URI (where they could even override the value
 * we just extracted).
 *
 * @return  1 if the param was present and decoded successfully,
 *          0 if the param was absent,
 *         -1 on decode failure or value too long for the buffer (param is
 *            still removed from the query in those cases).
 */
int service_extract_query_param(char **query_start_ptr, const char *param_name, char *out_value, size_t out_size);

#endif /* SERVICE_H */

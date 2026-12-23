#ifndef __CONFIGURATION_H__
#define __CONFIGURATION_H__

#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#ifndef SYSCONFDIR
#define SYSCONFDIR "."
#endif /* SYSCONFDIR */

#define CONFIGFILE SYSCONFDIR "/rtp2httpd.conf"

#define DEFAULT_ACCESS_LOG_FORMAT "$client_addr [$time_iso8601] \"$service_url\" $service_type \"$upstream_url\""
#define CONFIG_MAX_CLIENTS 256
#define CONFIG_MAX_WORKERS 32

typedef enum loglevel {
  LOG_FATAL = 0, /* Always shown */
  LOG_ERROR,     /* Critical failures that prevent functionality */
  LOG_WARN,      /* Recoverable issues or unexpected conditions */
  LOG_INFO,      /* Important operational events (default verbosity) */
  LOG_DEBUG      /* Detailed diagnostic information */
} loglevel_t;

typedef enum { BIND_ADDR_TCP = 0, BIND_ADDR_UNIX } bindaddr_type_t;

/* Built-in HTTP authentication (see auth.h) */
typedef enum {
  AUTH_MODE_NONE = 0,
  AUTH_MODE_BASIC,
  AUTH_MODE_SESSION
} auth_mode_t;

#define AUTH_SCOPE_PLAYER (1u << 0)
#define AUTH_SCOPE_STATUS (1u << 1)
#define AUTH_SCOPE_PLAYLIST (1u << 2)
#define AUTH_SCOPE_EPG (1u << 3)
#define AUTH_SCOPE_STATIC (1u << 4)
#define AUTH_SCOPE_STREAM (1u << 5)
#define AUTH_SCOPE_ALL                                                                                                 \
  (AUTH_SCOPE_PLAYER | AUTH_SCOPE_STATUS | AUTH_SCOPE_PLAYLIST | AUTH_SCOPE_EPG | AUTH_SCOPE_STATIC | AUTH_SCOPE_STREAM)

/*
 * Linked list of addresses to bind
 */
typedef struct bindaddr_s {
  bindaddr_type_t type;
  char *node;
  char *service;
  char *path;
  struct bindaddr_s *next;
} bindaddr_t;

/**
 * Global configuration structure
 * Centralizes all runtime configuration parameters
 */
typedef struct {
  /* Logging settings */
  loglevel_t verbosity; /* Log verbosity level (LOG_FATAL to LOG_DEBUG) */
  char *access_log;     /* Access log file path (NULL=disabled) */
  char *log_format;     /* Access log format string */
  char *pid_file;       /* Supervisor PID file path (NULL=disabled) */

  /* Network and service settings */
  int udpxy;       /* Enable UDPxy URL format support (0=no, 1=yes) */
  int maxclients;  /* Maximum concurrent client connections */
  char *hostname;  /* Server hostname for URL generation (NULL=auto) */
  int xff;         /* Enable X-Forwarded-For header recognize (0=no, 1=yes) */
  char *r2h_token; /* Authentication token for HTTP requests (NULL=disabled) */

  /* Built-in HTTP authentication settings */
  int auth_mode;            /* auth_mode_t: none (default), basic, session */
  unsigned int auth_protect; /* AUTH_SCOPE_* bitmask of protected resources */
  char *auth_users_file;    /* Users file (username:password-hash per line, NULL=disabled) */
  int auth_session_timeout; /* Session lifetime in seconds */
  int auth_skip_private;    /* 1=private/LAN client IPs skip username/password auth */

  /* Worker and performance settings */
  int workers;              /* Number of worker threads (SO_REUSEPORT sharded), default 1 */
  int buffer_pool_max_size; /* Maximum number of buffers in buffer
                               pool, default 16384 */
  int udp_rcvbuf_size;      /* UDP socket receive buffer size in bytes for
                               multicast, FCC, and RTSP sockets. Default 512KB */

  /* FCC (Fast Channel Change) settings */
  int fcc_listen_port_min; /* Minimum UDP port for FCC sockets (0=any) */
  int fcc_listen_port_max; /* Maximum UDP port for FCC sockets (0=any) */

  /* Network interface settings */
  char upstream_interface[IFNAMSIZ];           /* Default interface for all upstream media
                                                  requests (lowest priority) */
  char upstream_interface_fcc[IFNAMSIZ];       /* Interface for FCC unicast media
                                                  requests (overrides
                                                  upstream_interface) */
  char upstream_interface_rtsp[IFNAMSIZ];      /* Interface for RTSP unicast media
                                                  requests (overrides
                                                  upstream_interface) */
  char upstream_interface_multicast[IFNAMSIZ]; /* Interface for upstream multicast media requests (overrides
                                                  upstream_interface) */
  char upstream_interface_http[IFNAMSIZ];      /* Interface for HTTP proxy upstream
                                                  requests (overrides
                                                  upstream_interface) */

  /* Multicast settings */
  int mcast_rejoin_interval; /* Periodic multicast rejoin interval in seconds
                                (0=disabled, default 0) */

  /* FFmpeg settings */
  char *ffmpeg_path; /* Path to ffmpeg executable (NULL=use system default
                        "ffmpeg") */
  char *ffmpeg_args; /* Additional ffmpeg arguments (default: "-hwaccel none") */

  /* Video snapshot settings */
  int video_snapshot; /* Enable video snapshot feature (0=off, 1=on) */

  /* Status page settings */
  char *status_page_path;  /* Absolute HTTP path for status page (leading slash) */
  char *status_page_route; /* Status page path without leading slash (may be
                              empty) */

  /* Player page settings */
  char *player_page_path;  /* Absolute HTTP path for player page (leading slash) */
  char *player_page_route; /* Player page path without leading slash (may be
                              empty) */

  /* Public app mount path settings */
  char *app_path_prefix;        /* Absolute public app path prefix, or empty string */
  char *app_path_route;         /* App path prefix without leading slash, or empty string */
  int use_relative_path_in_m3u; /* Use root-relative URLs in generated/rewritten M3U (0=no, 1=yes) */

  /* External M3U settings */
  char *external_m3u_url;                /* External M3U URL (NULL=none) */
  int external_m3u_update_interval;      /* Update interval in seconds (0=disabled)
                                          */
  int64_t last_external_m3u_update_time; /* Last update time in milliseconds */

  /* RTSP NAT traversal settings */
  char *rtsp_stun_server;      /* STUN server host:port for RTSP NAT traversal
                                  (NULL=disabled) */
  char *http_proxy_user_agent; /* Override User-Agent header for upstream HTTP
                                  proxy requests (NULL=disabled) */
  char *rtsp_user_agent;       /* User-Agent header for upstream RTSP requests
                                  (NULL=use default) */

  /* CORS settings */
  char *cors_allow_origin; /* CORS Access-Control-Allow-Origin value
                              (NULL=disabled) */
} config_t;

/* GLOBALS */
extern config_t config;
extern bindaddr_t *bind_addresses;

/* Configuration parsing functions */
void parse_bind_sec(char *line);
void parse_services_sec(char *line);
void parse_global_sec(char *line);

/**
 * Parse configuration file
 * @param path Path to configuration file
 * @return 0 on success, -1 on error (file not found or parse error)
 */
int parse_config_file(const char *path);

void usage(FILE *f, char *progname);
void parse_bind_cmd(char *optarg);

/* Command line parsing */
void parse_cmd_line(int argc, char *argv[]);

/* Memory management */
bindaddr_t *new_empty_bindaddr(void);
void free_bindaddr(bindaddr_t *);
bindaddr_t *bindaddr_copy(bindaddr_t *);

/* Configuration lifecycle */

/**
 * Initialize configuration with default values
 * Sets all config values to defaults. Respects cmd_*_set flags -
 * values set by command line are NOT reset.
 */
void config_init(void);

/**
 * Cleanup all configuration resources
 * Frees services, EPG cache, M3U cache, bind addresses, and config strings.
 * Respects cmd_*_set flags - resources set by command line are NOT freed.
 * If force_free is true, all resources are freed regardless of cmd_*_set flags.
 */
void config_cleanup(bool force_free);

/**
 * Create a restorable snapshot of the current scalar/string configuration.
 * Does not include bind addresses or services; snapshot/free those separately.
 *
 * @param snapshot Destination snapshot
 * @return 0 on success, -1 on allocation failure
 */
int config_snapshot(config_t *snapshot);

/**
 * Free resources owned by a configuration snapshot created by config_snapshot().
 *
 * @param snapshot Snapshot to free
 */
void config_snapshot_free(config_t *snapshot);

/**
 * Restore global configuration from a snapshot created by config_snapshot().
 * The snapshot ownership is moved into the global config.
 *
 * @param snapshot Snapshot to restore
 */
void config_restore_snapshot(config_t *snapshot);

/**
 * Reload configuration from file
 * Sequence: config_cleanup() -> config_init() -> parse_config_file()
 * Respects command line overrides (cmd_*_set flags).
 *
 * @param out_bind_changed If non-NULL, set to 1 if bind addresses changed
 * @return 0 on success, -1 on error (keeps old config)
 */
int config_reload(int *out_bind_changed);

/**
 * Get the config file path used during startup
 * @return Config file path or NULL if no config file
 */
const char *get_config_file_path(void);

/**
 * Set the config file path (stores a copy)
 * @param path Config file path or NULL to clear
 */
void set_config_file_path(const char *path);

/**
 * Compare two bind address lists for equality
 * @return 1 if equal, 0 if different
 */
int bind_addresses_equal(bindaddr_t *a, bindaddr_t *b);

#endif /* __CONFIGURATION_H__ */

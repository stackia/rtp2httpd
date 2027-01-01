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

#define DEFAULT_PORT "5140"

typedef enum { BIND_ADDR_TCP = 0, BIND_ADDR_UNIX } bindaddr_type_t;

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
  int strip_ts_null_packets; /* Strip MPEG-TS PID 0x1FFF null padding packets
                                (0=no, 1=yes, default 0) */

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

  /* Features for devices in the LAN */
  int hdhomerun;         /* Emulate the HDHomeRun HTTP API (0=no, 1=yes) */
  int dlna_dms;          /* DLNA media server with the channel list (0=no, 1=yes) */
  int dlna_dmc;          /* Cast from the web player to DLNA renderers (0=no, 1=yes) */
  char *lan_interface;   /* Comma-separated LAN interfaces (NULL=auto) */
  char *lan_device_name; /* Name in device lists (NULL=default) */
  char *lan_device_id;   /* Seed of the device identifiers (NULL=derive from the machine) */

  /* CORS settings */
  char *cors_allow_origin; /* CORS Access-Control-Allow-Origin value
                              (NULL=disabled) */
} config_t;

/* GLOBALS */
extern config_t config;
extern bindaddr_t *bind_addresses;

/* Command line parsing */
void parse_cmd_line(int argc, char *argv[]);

/* Memory management */
/** Port of the first TCP listener, or the default one. */
const char *bindaddr_first_port(void);
bindaddr_t *new_empty_bindaddr(void);
void free_bindaddr(bindaddr_t *);
bindaddr_t *bindaddr_copy(bindaddr_t *);

/* Configuration lifecycle */

/**
 * Cleanup all configuration resources
 * Frees services, EPG cache, bind addresses, and config strings. Values given on
 * the command line are kept unless force_free is true.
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
 * Reload configuration from file. Values given on the command line keep
 * precedence over the file.
 *
 * @param out_bind_changed If non-NULL, set to 1 if bind addresses changed
 * @return 0 on success, -1 if the file cannot be opened (current configuration
 *         left untouched)
 */
int config_reload(int *out_bind_changed);

#endif /* __CONFIGURATION_H__ */

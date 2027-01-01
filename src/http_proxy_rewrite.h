#ifndef __HTTP_PROXY_REWRITE_H__
#define __HTTP_PROXY_REWRITE_H__

#include <stddef.h>

/**
 * HTTP Proxy Content Rewriting Module
 *
 * This module provides URL rewriting capabilities for proxied content.
 * Currently supports M3U/HLS playlists, designed to be extensible for
 * future content types (HTML, CSS, etc.)
 */

/* Maximum body size for rewriting (prevent memory exhaustion) */
#define REWRITE_MAX_BODY_SIZE (2 * 1024 * 1024) /* 2MB */

/* Rewrite context - contains all information needed for URL rewriting */
typedef struct {
  /* Upstream server info (for resolving relative URLs) */
  const char *upstream_host;
  int upstream_port;
  const char *upstream_path; /* Current request path, for relative URL resolution
                              */

  /* Proxy base URL/path for generating playlist URLs */
  const char *media_id; /* Playlists of LAN devices issue scoped resource URLs. */
  const char *base_url; /* e.g., "http://router:5140/" or "/app/rtp2httpd/" */
} rewrite_context_t;

/**
 * Resolve a relative URL to an absolute http:// URL.
 * @param base_path Upstream request path, which may carry a query string
 * @return 0 on success, -1 if the result does not fit
 */
int rewrite_resolve_relative_url(const char *relative_url, const char *base_host, int base_port, const char *base_path,
                                 char *output, size_t output_size);

/* ========== M3U/HLS Rewriting ========== */

/**
 * Check if URL path ends with an M3U/M3U8 extension
 * Query strings and fragments are ignored.
 * @param url URL or request path
 * @return 1 if URL path ends with .m3u or .m3u8, 0 otherwise
 */
int rewrite_is_m3u_url(const char *url);

/**
 * Check if Content-Type indicates M3U/M3U8 playlist
 * @param content_type Content-Type header value
 * @return 1 if M3U type, 0 otherwise
 */
int rewrite_is_m3u_content_type(const char *content_type);

/**
 * Rewrite all URLs in M3U content
 * Handles:
 * - Absolute http://, rtsp://, rtp:// and udp:// URLs -> proxy format
 * - Relative URLs -> absolute proxy format
 * - URI attributes in HLS tags (#EXT-X-KEY, #EXT-X-MAP, etc.)
 * Any other scheme (https://, data:, ...) is left untouched.
 *
 * @param ctx Rewrite context
 * @param input Original M3U content (null-terminated)
 * @param output Pointer to receive rewritten content (malloc, caller must free)
 * @param output_size Pointer to receive output size
 * @return 0 on success, -1 on error
 */
int rewrite_m3u_content(const rewrite_context_t *ctx, const char *input, char **output, size_t *output_size);

#endif /* __HTTP_PROXY_REWRITE_H__ */

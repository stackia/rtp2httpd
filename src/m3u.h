#ifndef __M3U_H__
#define __M3U_H__

#include <stdint.h>
#include <stdio.h>

/* M3U cache structure for external M3U state tracking */
typedef struct {
  int retry_count;         /* Current retry count (0-8) */
  int64_t next_retry_time; /* Next retry time in milliseconds (0 if not retrying) */

  /* Transformed M3U playlist buffer */
  char *transformed_m3u;             /* Dynamic buffer for transformed playlist */
  size_t transformed_m3u_size;       /* Total allocated size */
  size_t transformed_m3u_used;       /* Used size (content length) */
  size_t transformed_m3u_inline_end; /* Marks end of inline content */
  int transformed_m3u_has_header;    /* 1 if #EXTM3U header was added, 0 otherwise
                                      */

  /* MD5 of the transformed M3U buffer, recomputed only when the buffer changes */
  uint8_t transformed_m3u_digest[16];
  int transformed_m3u_digest_valid; /* 1 if digest is valid, 0 otherwise */

  /* ETag for /playlist.m3u: content digest combined with the other inputs of
   * the generated response (EPG header state and URL-affecting config) */
  char transformed_m3u_etag[33];        /* MD5 hash as hex string */
  int transformed_m3u_etag_valid;       /* 1 if etag is valid, 0 otherwise */
  int transformed_m3u_etag_epg_url;     /* EPG URL presence the etag was built with */
  int transformed_m3u_etag_epg_gzipped; /* EPG gzip state the etag was built with */
} m3u_cache_t;

/* Parse M3U content and create services
 * content: M3U content as string
 * source_url: source URL of the M3U (for identification, can be NULL for
 * inline) Returns: 0 on success, -1 on error
 */
int m3u_parse_and_create_services(const char *content, const char *source_url);

/* Check if a line is an M3U header
 * line: line to check
 * Returns: 1 if line is #EXTM3U, 0 otherwise
 */
int m3u_is_header(const char *line);

/* Get the transformed M3U playlist
 * Returns: transformed M3U content (static buffer, valid until next parse)
 */
const char *m3u_get_transformed_playlist(void);

/* Generate complete M3U playlist dynamically based on request headers
 * host_header: HTTP Host header (can be NULL)
 * x_forwarded_host: X-Forwarded-Host header (can be NULL, only used when
 * xff=yes) x_forwarded_proto: X-Forwarded-Proto header (can be NULL, only used
 * when xff=yes) Returns: malloc'd complete M3U content with header and replaced
 * placeholders, caller must free
 */
char *m3u_generate_playlist(const char *host_header, const char *x_forwarded_host, const char *x_forwarded_proto);

/* Get the ETag for the generated /playlist.m3u response
 * Covers the transformed playlist content, the EPG header state and the
 * configuration that affects generated URLs. Host-derived base URLs are not
 * included because they are already part of the client's cache key.
 * Returns: ETag string (static buffer), or NULL if no playlist
 */
const char *m3u_get_etag(void);

/* Reset the transformed M3U playlist buffer
 * Called when configuration is reloaded
 */
void m3u_reset_transformed_playlist(void);

/* Reset only the external M3U playlist buffer
 * Called when external M3U is reloaded (keeps inline content)
 */
void m3u_reset_external_playlist(void);

/* Create a restorable snapshot of the M3U cache.
 * Returns 0 on success, -1 on allocation failure.
 */
int m3u_cache_snapshot(m3u_cache_t *snapshot);

/* Free resources owned by an M3U cache snapshot. */
void m3u_cache_snapshot_free(m3u_cache_t *snapshot);

/* Restore the global M3U cache from a snapshot.
 * The snapshot ownership is moved into the global cache.
 */
void m3u_cache_restore_snapshot(m3u_cache_t *snapshot);

/* Get server address as complete URL
 * Priority: hostname config > non-upstream interface private IP > non-upstream
 * interface public IP > upstream interface IP > localhost Returns: malloc'd
 * string containing complete URL (protocol://host:port/ or
 * protocol://host:port/path/) Always ends with trailing slash '/' Port is
 * omitted if it's 80 for http or 443 for https Caller must free the returned
 * string
 */
char *get_server_address(void);

/* Async external M3U reloading (non-blocking, for worker processes)
 * epfd: epoll file descriptor for async I/O
 * Returns: 0 if async fetch started, -1 on error or if not configured
 */
int m3u_reload_external_async(int epfd);

/* Get M3U cache for retry state tracking
 * Returns: pointer to m3u_cache_t structure
 */
m3u_cache_t *m3u_get_cache(void);

#endif /* __M3U_H__ */

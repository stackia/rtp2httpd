#include "epg.h"
#include "http_fetch.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* Global EPG cache */
static epg_cache_t epg_cache = {.data_fd = -1};
static int epg_fetch_in_flight = 0;
static int epg_reload_pending = 0;
static uintptr_t epg_generation = 0;
static int epg_last_epfd = -1;

/* Detect gzip-compressed data via gzip magic number (0x1f 0x8b) */
static int epg_fd_is_gzipped(int fd) {
  unsigned char magic[2];

  if (pread(fd, magic, sizeof(magic), 0) != sizeof(magic)) {
    return 0;
  }

  return (magic[0] == 0x1f && magic[1] == 0x8b);
}

/* Calculate MD5 hash of EPG data from file descriptor */
static void calculate_epg_etag(int fd, size_t size) {
  MD5Context ctx;
  uint8_t buffer[8192];
  size_t total_read = 0;

  epg_cache.etag_valid = 0;
  md5Init(&ctx);

  while (total_read < size) {
    size_t to_read = size - total_read < sizeof(buffer) ? size - total_read : sizeof(buffer);
    ssize_t bytes_read = pread(fd, buffer, to_read, (off_t)total_read);

    if (bytes_read <= 0) {
      logger(LOG_WARN, "Failed to read EPG data for ETag calculation");
      return;
    }

    md5Update(&ctx, buffer, (size_t)bytes_read);
    total_read += (size_t)bytes_read;
  }

  md5Finalize(&ctx);
  md5_to_hex(ctx.digest, epg_cache.etag);
  epg_cache.etag_valid = 1;
}

/* Async fetch completion callback (fd-based) */
static void epg_fetch_fd_callback(int fd, size_t content_size, void *user_data) {
  uintptr_t generation = (uintptr_t)user_data;

  epg_fetch_in_flight = 0;

  if (epg_reload_pending || generation != epg_generation || !epg_cache.url || epg_cache.url[0] == '\0') {
    int should_reload = epg_reload_pending && epg_cache.url && epg_cache.url[0] != '\0' && epg_last_epfd >= 0;
    epg_reload_pending = 0;
    if (fd >= 0)
      close(fd);
    if (should_reload) {
      epg_cache.retry_count = 0;
      epg_cache.next_retry_time = 0;
      epg_fetch_async(epg_last_epfd);
    }
    return;
  }

  if (fd < 0) {
    epg_cache.fetch_error_count++;

    int delay_sec = http_fetch_schedule_retry(&epg_cache.retry_count, &epg_cache.next_retry_time);
    if (delay_sec > 0) {
      logger(LOG_ERROR, "EPG fetch failed (error count: %d), will retry in %d seconds (retry %d/%d)",
             epg_cache.fetch_error_count, delay_sec, epg_cache.retry_count, HTTP_FETCH_MAX_RETRY_COUNT);
    } else {
      logger(LOG_ERROR,
             "EPG fetch failed (error count: %d), max retries (%d) exceeded, will wait for next update interval",
             epg_cache.fetch_error_count, HTTP_FETCH_MAX_RETRY_COUNT);
    }
    return;
  }

  /* Close old fd if present */
  if (epg_cache.data_fd >= 0) {
    close(epg_cache.data_fd);
  }

  /* Store new fd */
  epg_cache.data_fd = fd;
  epg_cache.data_size = content_size;
  epg_cache.is_gzipped = epg_fd_is_gzipped(fd);
  epg_cache.fetch_error_count = 0;

  /* Reset retry state on success */
  epg_cache.retry_count = 0;
  epg_cache.next_retry_time = 0;

  /* Calculate ETag for the fetched data */
  calculate_epg_etag(fd, content_size);

  logger(LOG_INFO, "EPG data cached: %zu bytes, fd=%d (%s), ETag=%s", content_size, fd,
         epg_cache.is_gzipped ? "gzipped" : "uncompressed", epg_cache.etag_valid ? epg_cache.etag : "none");
}

void epg_cleanup(void) {
  epg_generation++;
  epg_reload_pending = 0;
  if (epg_cache.url) {
    free(epg_cache.url);
    epg_cache.url = NULL;
  }
  if (epg_cache.data_fd >= 0) {
    close(epg_cache.data_fd);
    epg_cache.data_fd = -1;
  }
  epg_cache.data_size = 0;
  epg_cache.is_gzipped = 0;
  epg_cache.fetch_error_count = 0;
  epg_cache.etag_valid = 0;
  epg_cache.etag[0] = '\0';
  epg_cache.retry_count = 0;
  epg_cache.next_retry_time = 0;
  logger(LOG_DEBUG, "EPG cache cleaned up");
}

int epg_cache_snapshot(epg_cache_t *snapshot) {
  if (!snapshot)
    return -1;

  *snapshot = epg_cache;
  snapshot->url = NULL;
  snapshot->data_fd = -1;

  if (epg_cache.url) {
    snapshot->url = strdup(epg_cache.url);
    if (!snapshot->url) {
      epg_cache_snapshot_free(snapshot);
      return -1;
    }
  }

  if (epg_cache.data_fd >= 0) {
    snapshot->data_fd = dup(epg_cache.data_fd);
    if (snapshot->data_fd < 0) {
      logger(LOG_ERROR, "Failed to duplicate EPG cache fd: %s", strerror(errno));
      epg_cache_snapshot_free(snapshot);
      return -1;
    }
  }

  return 0;
}

void epg_cache_snapshot_free(epg_cache_t *snapshot) {
  if (!snapshot)
    return;

  if (snapshot->url) {
    free(snapshot->url);
    snapshot->url = NULL;
  }
  if (snapshot->data_fd >= 0) {
    close(snapshot->data_fd);
    snapshot->data_fd = -1;
  }
  memset(snapshot, 0, sizeof(*snapshot));
  snapshot->data_fd = -1;
}

void epg_cache_restore_snapshot(epg_cache_t *snapshot) {
  if (!snapshot)
    return;

  epg_cleanup();
  epg_cache = *snapshot;
  memset(snapshot, 0, sizeof(*snapshot));
  snapshot->data_fd = -1;
}

int epg_set_url(const char *url) {
  char *new_url = NULL;

  /* Handle NULL or empty URL - clear the URL */
  if (!url || strlen(url) == 0) {
    logger(LOG_INFO, "EPG URL cleared");
    if (epg_cache.url) {
      free(epg_cache.url);
      epg_cache.url = NULL;
    }
    return 0;
  }

  /* Check if URL actually changed */
  if (epg_cache.url && strcmp(epg_cache.url, url) == 0) {
    logger(LOG_DEBUG, "EPG URL unchanged: %s", url);
    return 0;
  }

  /* Allocate new URL */
  new_url = strdup(url);
  if (!new_url) {
    logger(LOG_ERROR, "Failed to allocate memory for EPG URL");
    return -1;
  }

  /* Free old URL and set new one */
  if (epg_cache.url) {
    free(epg_cache.url);
  }
  epg_cache.url = new_url;

  logger(LOG_INFO, "EPG URL set to: %s", url);
  return 0;
}

int epg_fetch_async(int epfd) {
  /* Check if URL is set */
  if (!epg_cache.url || epg_cache.url[0] == '\0') {
    logger(LOG_DEBUG, "No EPG URL configured, skipping async fetch");
    return -1;
  }

  if (epfd < 0) {
    logger(LOG_ERROR, "Invalid epoll fd for async EPG fetch");
    return -1;
  }

  epg_last_epfd = epfd;
  if (epg_fetch_in_flight) {
    logger(LOG_DEBUG, "Async EPG fetch already in progress, queuing reload");
    epg_reload_pending = 1;
    return 0;
  }

  logger(LOG_INFO, "Starting async EPG fetch from: %s", epg_cache.url);
  epg_fetch_in_flight = 1;
  http_fetch_start_async_fd(epg_cache.url, epg_fetch_fd_callback, (void *)epg_generation, epfd);
  return 0;
}

epg_cache_t *epg_get_cache(void) { return &epg_cache; }

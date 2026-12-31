#include "worker.h"
#include "access_log.h"
#include "configuration.h"
#include "connection.h"
#include "epg.h"
#include "http_fetch.h"
#include "lan_services.h"
#include "m3u.h"
#include "poller.h"
#include "rtp2httpd.h"
#include "send_queue.h"
#include "status.h"
#include "stream.h"
#include "utils.h"
#include "vendor/hashmap/hashmap.h"
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* fd -> connection map entry */
typedef struct {
  int fd;
  connection_t *conn;
} fdmap_entry_t;

/* fd -> connection map (hashmap-based for O(1) lookups) */
static struct hashmap *fd_map = NULL;

/* Descriptors registered through worker_add_fd() */
typedef struct {
  int fd;
  worker_fd_handler_t handler;
  void *user_data;
} fd_handler_t;

static struct hashmap *fd_handlers = NULL;
static int worker_epfd = -1;

/* Connection list head */
static connection_t *conn_head = NULL;
static connection_t *write_head = NULL;
static connection_t *write_tail = NULL;

/* Stop flag for graceful shutdown */
static volatile sig_atomic_t stop_flag = 0;

/* Reload flag for SIGHUP handling */
static volatile sig_atomic_t reload_flag = 0;

#define WORKER_MAX_WRITE_BATCH 128

/**
 * Hash function for file descriptors
 */
static uint64_t hash_fd(const void *item, uint64_t seed0, uint64_t seed1) {
  const fdmap_entry_t *entry = item;
  return hashmap_xxhash3(&entry->fd, sizeof(int), seed0, seed1);
}

/**
 * Compare function for file descriptors
 */
static int compare_fds(const void *a, const void *b, void *udata) {
  const fdmap_entry_t *ea = a;
  const fdmap_entry_t *eb = b;
  (void)udata; /* unused */
  return ea->fd - eb->fd;
}

/**
 * Initialize the fd map (hashmap-based)
 */
static void fdmap_init(void) {
  if (fd_map)
    hashmap_free(fd_map);

  fd_map = hashmap_new(sizeof(fdmap_entry_t), /* element size */
                       0,                     /* initial capacity */
                       0, 0,                  /* seeds (use default) */
                       hash_fd,               /* hash function */
                       compare_fds,           /* compare function */
                       NULL,                  /* no element free function */
                       NULL                   /* no udata */
  );

  if (!fd_map) {
    logger(LOG_FATAL, "Failed to create fd map hashmap");
    exit(1);
  }
}

int worker_add_fd(int fd, uint32_t events, worker_fd_handler_t handler, void *user_data) {
  fd_handler_t entry = {.fd = fd, .handler = handler, .user_data = user_data};

  if (worker_epfd < 0)
    return -1;
  /* fd is the first member, so the fd map functions apply */
  if (!fd_handlers)
    fd_handlers = hashmap_new(sizeof(fd_handler_t), 0, 0, 0, hash_fd, compare_fds, NULL, NULL);
  if (!fd_handlers)
    return -1;
  hashmap_set(fd_handlers, &entry);
  if (hashmap_oom(fd_handlers))
    return -1;
  if (poller_add(worker_epfd, fd, events) < 0) {
    hashmap_delete(fd_handlers, &entry);
    return -1;
  }
  return 0;
}

void worker_remove_fd(int fd) {
  fd_handler_t key = {.fd = fd};

  if (fd_handlers && hashmap_delete(fd_handlers, &key))
    poller_del(worker_epfd, fd);
}

static void dispatch_fd_handler(int fd, uint32_t events) {
  fd_handler_t key = {.fd = fd};
  const fd_handler_t *entry = fd_handlers ? hashmap_get(fd_handlers, &key) : NULL;

  if (entry)
    entry->handler(fd, events, entry->user_data);
}

/**
 * Set fd -> connection mapping
 */
void fdmap_set(int fd, connection_t *c) {
  if (fd < 0 || !fd_map)
    return;

  fdmap_entry_t entry = {.fd = fd, .conn = c};
  hashmap_set(fd_map, &entry);
}

/**
 * Get connection by fd
 */
static connection_t *fdmap_get(int fd) {
  if (fd < 0 || !fd_map)
    return NULL;

  fdmap_entry_t key = {.fd = fd};
  const fdmap_entry_t *entry = hashmap_get(fd_map, &key);
  return entry ? entry->conn : NULL;
}

/**
 * Delete fd from map
 */
static void fdmap_del(int fd) {
  if (fd < 0 || !fd_map)
    return;

  fdmap_entry_t key = {.fd = fd};
  hashmap_delete(fd_map, &key);
}

/**
 * Cleanup and free the fd map
 */
static void fdmap_cleanup(void) {
  if (fd_map) {
    hashmap_free(fd_map);
    fd_map = NULL;
  }
}

void worker_cleanup_socket_from_epoll(int epoll_fd, int sock) {
  if (sock < 0) {
    return;
  }

  /* Remove from fdmap first */
  fdmap_del(sock);

  /* Remove from poller */
  if (epoll_fd >= 0) {
    if (poller_del(epoll_fd, sock) < 0) {
      /* Log but continue - socket might not be in poller */
      logger(LOG_DEBUG, "Worker: poller_del failed for fd %d: %s (continuing)", sock, strerror(errno));
    }
  }

  /* Close socket */
  close(sock);
}

static void remove_connection_from_list(connection_t *c) {
  if (!c)
    return;
  if (conn_head == c) {
    conn_head = c->next;
    return;
  }
  for (connection_t *p = conn_head; p; p = p->next) {
    if (p->next == c) {
      p->next = c->next;
      return;
    }
  }
}

void worker_queue_write(connection_t *c) {
  if (!c || c->write_queue_pending)
    return;
  c->write_queue_pending = 1;
  c->write_queue_next = NULL;
  if (write_tail)
    write_tail->write_queue_next = c;
  else
    write_head = c;
  write_tail = c;
}

static void worker_cancel_write(connection_t *c) {
  if (!c->write_queue_pending)
    return;
  connection_t *previous = NULL;
  for (connection_t *entry = write_head; entry; entry = entry->write_queue_next) {
    if (entry == c) {
      if (previous)
        previous->write_queue_next = c->write_queue_next;
      else
        write_head = c->write_queue_next;
      if (write_tail == c)
        write_tail = previous;
      break;
    }
    previous = entry;
  }
  c->write_queue_pending = 0;
  c->write_queue_next = NULL;
}

/* Close a connection and free it, or keep it listed until an asynchronous RTSP
 * TEARDOWN completes. The stream event handler or tick then returns -1, which
 * leads back here for the final cleanup. */
static void worker_close_and_free_connection(connection_t *c) {
  int async_cleanup = 0;

  worker_cancel_write(c);

  /* The stream must be torn down first: a TEARDOWN response arriving after the
   * connection was freed would be a use-after-free. */
  if (c->streaming) {
    async_cleanup = stream_context_cleanup(&c->stream);
    c->streaming = 0;
  }

  /* Unregister before close() so a reused fd never maps to this connection. */
  worker_cleanup_socket_from_epoll(c->epfd, c->fd);
  c->fd = -1;

  if (async_cleanup) {
    logger(LOG_DEBUG, "Worker: Deferred cleanup - waiting for RTSP TEARDOWN completion");
    c->state = CONN_CLOSING;
    return;
  }

  remove_connection_from_list(c);
  connection_cleanup(c);
}

static void worker_drain_writes(void) {
  for (int i = 0; write_head && i < WORKER_MAX_WRITE_BATCH; i++) {
    connection_t *c = write_head;
    write_head = c->write_queue_next;
    if (!write_head)
      write_tail = NULL;
    c->write_queue_pending = 0;
    c->write_queue_next = NULL;
    connection_write_status_t status = connection_handle_write(c);
    if (status == CONNECTION_WRITE_CLOSED)
      worker_close_and_free_connection(c);
    else if (status == CONNECTION_WRITE_PENDING)
      worker_queue_write(c);
  }
}

static void term_handler(int signum) {
  (void)signum;
  stop_flag = 1;
}

static void sighup_handler(int signum) {
  (void)signum;
  reload_flag = 1;
}

void worker_install_sighup_handler(void) { signal(SIGHUP, &sighup_handler); }

/* Close clients of this worker whose disconnect was requested through the API */
static void close_disconnected_clients(void) {
  connection_t *next;

  for (connection_t *c = conn_head; c; c = next) {
    next = c->next;
    if (c->status_index < 0)
      continue;

    client_stats_t *client = &status_shared->clients[c->status_index];
    uint32_t requested = atomic_load_explicit(&client->disconnect_requested, memory_order_acquire);
    if (requested == 0 || requested != atomic_load_explicit(&client->generation, memory_order_acquire) ||
        !atomic_load_explicit(&client->active, memory_order_acquire))
      continue;

    logger(LOG_INFO, "Disconnect requested for status slot %d via API", c->status_index);
    worker_close_and_free_connection(c);
  }
}

/* Each SSE connection has its own log cursors, so payloads cannot be shared.
 * A connection whose send queue cannot accept an update is dropped: leaving it
 * open makes every later status update retry the same full queue, and the WARN
 * from that failure triggers another status update from the logger. */
static void send_sse_updates(void) {
  connection_t *next;

  for (connection_t *c = conn_head; c; c = next) {
    next = c->next;
    if (c->state != CONN_SSE)
      continue;

    if (status_send_sse_update(c) < 0) {
      logger(LOG_DEBUG, "Closing SSE connection: send queue full");
      worker_close_and_free_connection(c);
    }
  }
}

static void handle_notifications(int notif_fd) {
  uint8_t events[256];
  ssize_t bytes_read;
  int has_sse_update = 0;

  while ((bytes_read = read(notif_fd, events, sizeof(events))) > 0) {
    if (memchr(events, STATUS_EVENT_SSE_UPDATE, (size_t)bytes_read))
      has_sse_update = 1;
  }

  if (has_sse_update)
    send_sse_updates();

  /* Checked on every wakeup: the event byte itself is lost if the pipe was full. */
  close_disconnected_clients();
}

static void accept_clients(int epfd, int listen_fd) {
  struct sockaddr_storage client;

  for (;;) {
    socklen_t alen = sizeof(client);
    int cfd = accept(listen_fd, (struct sockaddr *)&client, &alen);
    if (cfd < 0) {
      /* The listener is edge-triggered, so stopping here for an error that only
       * concerns one call would strand the clients queued behind it. */
      if (errno == EINTR || errno == ECONNABORTED)
        continue;
      if (errno != EAGAIN)
        logger(LOG_ERROR, "accept failed: %s", strerror(errno));
      return;
    }

    connection_set_nonblocking(cfd);
    if (client.ss_family == AF_INET || client.ss_family == AF_INET6)
      connection_set_tcp_nodelay(cfd);

    connection_t *c = connection_create(cfd, epfd, &client, alen);
    if (!c) {
      close(cfd);
      continue;
    }

    c->next = conn_head;
    conn_head = c;

    if (poller_add(epfd, cfd, POLLER_IN | POLLER_RDHUP | POLLER_HUP | POLLER_ERR) < 0) {
      logger(LOG_ERROR, "poller_add client failed: %s", strerror(errno));
      worker_close_and_free_connection(c);
    } else {
      fdmap_set(cfd, c);
    }
  }
}

/* Drain input that arrives after routing. The request parser and its buffer may
 * already be released.
 * @return -1 if the client closed the connection, 0 otherwise */
static int discard_client_input(connection_t *c) {
  char discard_buffer[1024];

  for (;;) {
    ssize_t bytes = recv(c->fd, discard_buffer, sizeof(discard_buffer), 0);
    if (bytes > 0) {
      logger(LOG_DEBUG, "Client sent %zd bytes during streaming (discarded)", bytes);
      continue;
    }
    if (bytes == 0) {
      logger(LOG_DEBUG, "Client disconnected gracefully during streaming");
      return -1;
    }
    if (errno != EAGAIN) {
      logger(LOG_DEBUG, "Client socket error during streaming: %s", strerror(errno));
      return -1;
    }
    return 0;
  }
}

static void handle_client_event(connection_t *c, uint32_t events) {
  if (events & POLLER_ERR) {
    int socket_error = 0;
    socklen_t errlen = sizeof(socket_error);
    if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &socket_error, &errlen) < 0 || socket_error != 0) {
      logger(LOG_DEBUG, "Client connection error: %s", strerror(socket_error ? socket_error : errno));
      worker_close_and_free_connection(c);
      return;
    }
  }

  if (events & (POLLER_HUP | POLLER_RDHUP)) {
    logger(LOG_DEBUG, "Client disconnected");
    worker_close_and_free_connection(c);
    return;
  }

  /* POLLER_IN and POLLER_OUT are not mutually exclusive */
  if (events & POLLER_IN) {
    if (c->state != CONN_READ_REQUEST) {
      if (discard_client_input(c) < 0) {
        worker_close_and_free_connection(c);
        return;
      }
    } else {
      connection_handle_read(c);
      if (c->state == CONN_CLOSING && !c->send_queue.head) {
        worker_close_and_free_connection(c);
        return;
      }
    }
  }

  if (events & POLLER_OUT)
    worker_queue_write(c);
}

static void handle_stream_event(connection_t *c, int fd, uint32_t events, int64_t now) {
  int result = stream_handle_fd_event(&c->stream, fd, events, now);
  if (result >= 0)
    return;

  if (result == STREAM_EVENT_DURATION_READY) {
    char response[64];

    snprintf(response, sizeof(response), "{\"duration\": \"%0.3f\"}", c->stream.rtsp->r2h_duration_value);
    send_http_headers(c, STATUS_200, "application/json", NULL);
    connection_queue_output_and_flush(c, (const uint8_t *)response, strlen(response));
  } else if (result == STREAM_EVENT_METADATA_READY) {
    /* A metadata probe has no RTSP media session to tear down. Close and
     * unregister its control socket before queuing the HEAD response so a
     * later upstream HUP cannot close the client. */
    if (stream_context_cleanup(&c->stream) != 0) {
      logger(LOG_ERROR, "Worker: Metadata probe unexpectedly required async cleanup");
      http_send_503(c);
      return;
    }
    c->streaming = 0;
    stream_send_http_headers(c, "video/mp2t", NULL);
    connection_queue_output_and_flush(c, NULL, 0);
  } else if (!c->headers_sent && c->state != CONN_CLOSING) {
    /* No data ever arrived */
    http_send_503(c);
  } else {
    worker_close_and_free_connection(c);
  }
}

static void tick_connections(int64_t now) {
  connection_t *next;

  for (connection_t *c = conn_head; c; c = next) {
    next = c->next;
    connection_report_queue(c);

    if (c->streaming) {
      if (stream_tick(&c->stream, now) < 0) {
        /* No data ever arrived: the 503 response closes the connection once it
         * is flushed. Otherwise the stream timed out or failed. */
        if (!c->headers_sent)
          http_send_503(c);
        else
          worker_close_and_free_connection(c);
      }
    } else if (c->state == CONN_CLOSING && c->stream.rtsp && c->stream.rtsp->initialized) {
      if (rtsp_session_tick(c->stream.rtsp, now) < 0)
        worker_close_and_free_connection(c);
    } else if (c->state == CONN_SSE) {
      status_handle_sse_heartbeat(c, now);
    }
  }
}

/* Refresh the external M3U, or only the EPG when the playlist is inline. Every
 * worker keeps its own copy; loads are staggered by one second per worker. */
static void tick_playlist_refresh(int epfd, int64_t now) {
  m3u_cache_t *m3u_cache = m3u_get_cache();
  epg_cache_t *epg_cache = epg_get_cache();
  int64_t last_update = config.last_external_m3u_update_time;
  int64_t interval_ms = (int64_t)config.external_m3u_update_interval * 1000;
  int64_t worker_offset_ms = (int64_t)worker_id * 1000;
  int is_initial = last_update == 0;
  int due;

  if ((!config.external_m3u_url && !epg_cache->url) || interval_ms < 0)
    return;

  /* Clear a scheduled retry before attempting it; a failure schedules the next */
  if (config.external_m3u_url && m3u_cache->next_retry_time > 0 && now >= m3u_cache->next_retry_time) {
    logger(LOG_INFO, "M3U retry scheduled, attempting fetch (retry %d)", m3u_cache->retry_count);
    m3u_cache->next_retry_time = 0;
    m3u_reload_external_async(epfd);
    return;
  }
  if (epg_cache->url && epg_cache->next_retry_time > 0 && now >= epg_cache->next_retry_time) {
    logger(LOG_INFO, "EPG retry scheduled, attempting fetch (retry %d)", epg_cache->retry_count);
    epg_cache->next_retry_time = 0;
    epg_fetch_async(epfd);
    return;
  }

  if (is_initial)
    due = get_realtime_ms() - status_shared->server_start_time >= worker_offset_ms;
  else
    due = interval_ms > 0 && now - last_update >= interval_ms + worker_offset_ms;
  if (!due)
    return;

  /* Updated regardless of the outcome, which also prevents reentry while the
   * fetch is running and repeated requests to a failing server. */
  config.last_external_m3u_update_time = now;

  if (config.external_m3u_url) {
    /* Also fetches the EPG if the M3U references one */
    logger(is_initial ? LOG_INFO : LOG_DEBUG, "%s external M3U load for worker %d", is_initial ? "Initial" : "Periodic",
           worker_id);
    if (!is_initial) {
      m3u_cache->retry_count = 0;
      m3u_cache->next_retry_time = 0;
    }
    m3u_reload_external_async(epfd);
  } else {
    logger(is_initial ? LOG_INFO : LOG_DEBUG, "%s EPG load (from inline M3U) for worker %d",
           is_initial ? "Initial" : "Periodic", worker_id);
    if (!is_initial) {
      epg_cache->retry_count = 0;
      epg_cache->next_retry_time = 0;
    }
    epg_fetch_async(epfd);
  }
}

static int is_listener(const int *listen_sockets, int num_sockets, int fd) {
  for (int i = 0; i < num_sockets; i++) {
    if (listen_sockets[i] == fd)
      return 1;
  }
  return 0;
}

int worker_run_event_loop(int *listen_sockets, int num_sockets, int notif_fd) {
  poller_event_t events[1024];

  fdmap_init();

  int epfd = poller_create();
  if (epfd < 0) {
    logger(LOG_FATAL, "poller_create failed: %s", strerror(errno));
    return -1;
  }

  for (int i = 0; i < num_sockets; i++) {
    connection_set_nonblocking(listen_sockets[i]);
    if (poller_add(epfd, listen_sockets[i], POLLER_IN) < 0) {
      logger(LOG_FATAL, "poller_add failed: %s", strerror(errno));
      poller_close(epfd);
      return -1;
    }
  }

  if (notif_fd >= 0 && poller_add(epfd, notif_fd, POLLER_IN) < 0)
    logger(LOG_ERROR, "poller_add notif_fd failed: %s", strerror(errno));

  signal(SIGTERM, &term_handler);
  signal(SIGINT, &term_handler);
  /* sendfile has no MSG_NOSIGNAL flag. A disconnected viewer must only
   * produce EPIPE, never terminate a worker serving other viewers. */
  signal(SIGPIPE, SIG_IGN);
  worker_install_sighup_handler();

  worker_epfd = epfd;
  lan_services_apply_config();

  int64_t last_tick = get_time_ms();

  while (!stop_flag) {
    int timeout_ms = write_head ? 0 : mcast_worker_timeout(get_time_ms(), 100);
    int n = poller_wait(epfd, events, (int)ARRAY_SIZE(events), timeout_ms);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      logger(LOG_FATAL, "poller_wait failed: %s", strerror(errno));
      break;
    }

    int64_t now = get_time_ms();

    if (reload_flag) {
      reload_flag = 0;
      logger(LOG_INFO, "Received SIGHUP, reloading configuration");
      if (config_reload(NULL) != 0)
        logger(LOG_ERROR, "Configuration reload failed, keeping old config");
      else
        lan_services_apply_config();
      access_log_reopen();
    }

    for (int e = 0; e < n; e++) {
      int fd = events[e].fd;

      if (fd == notif_fd) {
        handle_notifications(notif_fd);
        continue;
      }
      if (is_listener(listen_sockets, num_sockets, fd)) {
        accept_clients(epfd, fd);
        continue;
      }

      http_fetch_ctx_t *fetch_ctx = http_fetch_find_by_fd(fd);
      if (fetch_ctx) {
        /* The fetch cleans up after itself on completion and on error */
        (void)http_fetch_handle_event(fetch_ctx);
        continue;
      }

      connection_t *c = fdmap_get(fd);
      if (!c) {
        dispatch_fd_handler(fd, events[e].events);
        continue;
      }
      if (fd == c->fd)
        handle_client_event(c, events[e].events);
      else
        handle_stream_event(c, fd, events[e].events, now);
    }

    mcast_worker_receive(now);

    if (now - last_tick >= 100) {
      last_tick = now;
      /* Reclaim idle segments after transient startup/buffering bursts, even
       * when long-lived streaming clients remain connected. */
      buffer_pool_try_shrink();
      tick_connections(now);
      tick_playlist_refresh(epfd, now);
      lan_services_tick(now);
    }
    worker_drain_writes();
  }

  while (conn_head)
    worker_close_and_free_connection(conn_head);

  lan_services_worker_stop();
  worker_epfd = -1;
  if (fd_handlers)
    hashmap_free(fd_handlers);
  fd_handlers = NULL;

  mcast_worker_cleanup();
  fdmap_cleanup();

  if (notif_fd >= 0)
    close(notif_fd);
  poller_close(epfd);
  for (int i = 0; i < num_sockets; i++)
    close(listen_sockets[i]);

  return 0;
}

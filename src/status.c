#include "status.h"
#include "connection.h"
#include "http.h"
#include "rtp2httpd.h"
#include "supervisor.h"
#include "utils.h"
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

/* Global pointer to shared memory */
status_shared_t *status_shared = NULL;
/* Private to each process; refreshed in the child's post-fork initialization. */
static uint32_t status_process_pid;

/* Per-worker notification pipes. Created before fork so every process inherits
 * all write ends; each process tracks its own copies of the descriptors. */
static int notif_read_fds[STATUS_MAX_WORKERS];
static int notif_write_fds[STATUS_MAX_WORKERS];

typedef enum { STATUS_LOG_EVENT_ADD = 1 } status_log_event_type_t;

typedef enum { STATUS_CONTROL_EVENT_CLEAR_LOGS = 1 } status_control_event_type_t;

typedef struct {
  uint32_t type;
  int64_t timestamp;
  loglevel_t level;
  char message[STATUS_LOG_ENTRY_LEN];
} status_log_event_t;

typedef struct {
  uint32_t type;
} status_control_event_t;

static int log_event_recv_fd = -1;
static int log_event_send_fd = -1;
static int control_event_recv_fd = -1;
static int control_event_send_fd = -1;

static void reset_client_payload(client_stats_t *client) {
  memset(&client->payload, 0, sizeof(client->payload));
  client->payload.worker_index = -1;
  client->payload.state = CLIENT_STATE_DISCONNECTED;
  atomic_store_explicit(&client->disconnect_requested, 0, memory_order_relaxed);
  atomic_store_explicit(&client->data_version, 0, memory_order_relaxed);
}

/* Short cross-process guards in shared memory. The holder's PID is the lock
 * value, so the supervisor can release a guard held by a dead worker. */
static void lock_shared_guard(_Atomic uint32_t *guard) {
  uint32_t expected_owner = 0;
  while (!atomic_compare_exchange_weak_explicit(guard, &expected_owner, status_process_pid, memory_order_acquire,
                                                memory_order_relaxed)) {
    expected_owner = 0;
    usleep(100);
  }
}

static void unlock_shared_guard(_Atomic uint32_t *guard, uint32_t owner_pid) {
  uint32_t expected_owner = owner_pid;
  atomic_compare_exchange_strong_explicit(guard, &expected_owner, 0, memory_order_release, memory_order_relaxed);
}

/* Extract the IP (or "localhost") from a status client address string. */
static int extract_client_ip(const char *client_addr, char *ip, size_t ip_size) {
  size_t addr_len;

  if (!client_addr || !ip || ip_size == 0)
    return -1;

  ip[0] = '\0';
  if (client_addr[0] == '\0' || strcmp(client_addr, "unknown") == 0)
    return -1;

  if (client_addr[0] == '[') {
    const char *end = strchr(client_addr, ']');
    if (!end)
      return -1;
    addr_len = (size_t)(end - client_addr - 1);
    if (addr_len == 0 || addr_len >= ip_size)
      return -1;
    memcpy(ip, client_addr + 1, addr_len);
    ip[addr_len] = '\0';
  } else {
    const char *first_colon = strchr(client_addr, ':');
    const char *last_colon = strrchr(client_addr, ':');
    if (first_colon && first_colon == last_colon) {
      addr_len = (size_t)(last_colon - client_addr);
      if (addr_len == 0 || addr_len >= ip_size)
        return -1;
      memcpy(ip, client_addr, addr_len);
      ip[addr_len] = '\0';
    } else {
      strncpy(ip, client_addr, ip_size - 1);
      ip[ip_size - 1] = '\0';
    }
  }

  /* Normalize IPv4-mapped IPv6 so ::ffff:1.2.3.4 matches 1.2.3.4 */
  if (strncasecmp(ip, "::ffff:", 7) == 0 && strchr(ip + 7, ':') == NULL) {
    size_t mapped_len = strlen(ip + 7);
    if (mapped_len == 0)
      return -1;
    memmove(ip, ip + 7, mapped_len + 1);
  }

  return ip[0] != '\0' ? 0 : -1;
}

/**
 * Block new connections from the IP in a status client address string
 * (formats: "IP:port", "[IPv6]:port", "localhost", or a bare X-Forwarded-For IP)
 * for STATUS_DISCONNECT_IP_BLOCK_MS. Re-blocking the same IP refreshes expiry.
 */
static void block_client_addr(const char *client_addr) {
  char ip[STATUS_BLOCKED_IP_LEN];
  int64_t now_ms;
  int64_t expires_at_ms;
  int match_index = -1;
  int free_index = -1;
  int oldest_index = 0;

  if (extract_client_ip(client_addr, ip, sizeof(ip)) != 0)
    return;

  now_ms = get_time_ms();
  expires_at_ms = now_ms + STATUS_DISCONNECT_IP_BLOCK_MS;

  lock_shared_guard(&status_shared->blocked_ip_owner_pid);
  for (int i = 0; i < STATUS_MAX_BLOCKED_IPS; i++) {
    blocked_ip_entry_t *entry = &status_shared->blocked_ips[i];
    int expired = entry->expires_at_ms <= now_ms;

    if (entry->ip[0] != '\0' && !expired && strcasecmp(entry->ip, ip) == 0) {
      match_index = i;
      break;
    }
    if (free_index < 0 && (entry->ip[0] == '\0' || expired))
      free_index = i;
    if (entry->expires_at_ms < status_shared->blocked_ips[oldest_index].expires_at_ms)
      oldest_index = i;
  }

  if (match_index < 0)
    match_index = free_index >= 0 ? free_index : oldest_index;

  strncpy(status_shared->blocked_ips[match_index].ip, ip, sizeof(status_shared->blocked_ips[match_index].ip) - 1);
  status_shared->blocked_ips[match_index].ip[sizeof(status_shared->blocked_ips[match_index].ip) - 1] = '\0';
  status_shared->blocked_ips[match_index].expires_at_ms = expires_at_ms;
  unlock_shared_guard(&status_shared->blocked_ip_owner_pid, status_process_pid);

  logger(LOG_INFO, "Temporarily blocking client IP %s for %d ms after disconnect", ip, STATUS_DISCONNECT_IP_BLOCK_MS);
}

int status_client_addr_is_blocked(const char *client_addr, int *retry_after_sec) {
  char ip[STATUS_BLOCKED_IP_LEN];
  int64_t now_ms;
  int blocked = 0;
  int remaining_sec = 0;

  if (retry_after_sec)
    *retry_after_sec = 0;

  if (extract_client_ip(client_addr, ip, sizeof(ip)) != 0)
    return 0;

  now_ms = get_time_ms();

  lock_shared_guard(&status_shared->blocked_ip_owner_pid);
  for (int i = 0; i < STATUS_MAX_BLOCKED_IPS; i++) {
    blocked_ip_entry_t *entry = &status_shared->blocked_ips[i];
    int64_t remaining_ms;

    if (entry->ip[0] == '\0' || strcasecmp(entry->ip, ip) != 0)
      continue;

    remaining_ms = entry->expires_at_ms - now_ms;
    if (remaining_ms <= 0) {
      entry->ip[0] = '\0';
      entry->expires_at_ms = 0;
      break;
    }

    blocked = 1;
    remaining_sec = (int)((remaining_ms + 999) / 1000);
    break;
  }
  unlock_shared_guard(&status_shared->blocked_ip_owner_pid, status_process_pid);

  if (blocked && retry_after_sec)
    *retry_after_sec = remaining_sec > 0 ? remaining_sec : 1;
  return blocked;
}

static int client_capacity_is_available(void) {
  uint32_t reserved_slots = 0;

  for (int client_index = 0; client_index < STATUS_MAX_CLIENTS; client_index++) {
    if (atomic_load_explicit(&status_shared->clients[client_index].owner_pid, memory_order_acquire) != 0)
      reserved_slots++;
  }

  return reserved_slots < (uint32_t)config.maxclients;
}

static void client_write_begin(client_stats_t *client) {
  atomic_fetch_add_explicit(&client->data_version, 1, memory_order_acq_rel);
}

static void client_write_end(client_stats_t *client) {
  atomic_fetch_add_explicit(&client->data_version, 1, memory_order_release);
}

static int snapshot_client(const client_stats_t *client, client_stats_payload_t *snapshot, uint32_t *owner_pid,
                           uint32_t *generation) {
  for (int attempt = 0; attempt < 3; attempt++) {
    if (!atomic_load_explicit(&client->active, memory_order_acquire))
      return 0;
    uint32_t version_before = atomic_load_explicit(&client->data_version, memory_order_acquire);
    if (version_before & 1U)
      continue;
    uint32_t generation_before = atomic_load_explicit(&client->generation, memory_order_acquire);
    *owner_pid = atomic_load_explicit(&client->owner_pid, memory_order_relaxed);
    memcpy(snapshot, &client->payload, sizeof(*snapshot));
    atomic_thread_fence(memory_order_acq_rel);
    uint32_t version_after = atomic_load_explicit(&client->data_version, memory_order_acquire);
    uint32_t generation_after = atomic_load_explicit(&client->generation, memory_order_acquire);
    if (version_before == version_after && !(version_after & 1U) && generation_before == generation_after &&
        atomic_load_explicit(&client->active, memory_order_acquire)) {
      if (generation)
        *generation = generation_after;
      return 1;
    }
  }
  return 0;
}

static void invalidate_log_ring(void) {
  for (int i = 0; i < STATUS_MAX_LOG_ENTRIES; i++)
    atomic_store_explicit(&status_shared->log_entries[i].sequence, 0, memory_order_relaxed);
}

static void clear_log_ring(void) {
  invalidate_log_ring();
  atomic_store_explicit(&status_shared->log_sequence, 0, memory_order_release);
  uint32_t epoch = atomic_fetch_add_explicit(&status_shared->log_epoch, 1, memory_order_acq_rel) + 1;
  if (epoch == 0)
    atomic_store_explicit(&status_shared->log_epoch, 1, memory_order_release);
}

static void append_log_entry(int64_t timestamp, loglevel_t level, const char *message) {
  uint32_t sequence = atomic_load_explicit(&status_shared->log_sequence, memory_order_relaxed);
  if (sequence == UINT32_MAX) {
    clear_log_ring();
    sequence = 0;
  }
  sequence++;
  log_entry_t *entry = &status_shared->log_entries[(sequence - 1) % STATUS_MAX_LOG_ENTRIES];
  atomic_store_explicit(&entry->sequence, 0, memory_order_release);
  entry->timestamp = timestamp;
  entry->level = level;
  strncpy(entry->message, message, sizeof(entry->message) - 1);
  entry->message[sizeof(entry->message) - 1] = '\0';
  atomic_store_explicit(&entry->sequence, sequence, memory_order_release);
  atomic_store_explicit(&status_shared->log_sequence, sequence, memory_order_release);
}

static void close_fd(int *fd) {
  if (*fd >= 0) {
    close(*fd);
    *fd = -1;
  }
}

static void close_status_fds(void) {
  close_fd(&log_event_recv_fd);
  close_fd(&log_event_send_fd);
  close_fd(&control_event_recv_fd);
  close_fd(&control_event_send_fd);
  for (int i = 0; i < STATUS_MAX_WORKERS; i++) {
    close_fd(&notif_read_fds[i]);
    close_fd(&notif_write_fds[i]);
  }
}

static int create_event_socketpair(int *recv_fd, int *send_fd) {
  int fds[2];

  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) < 0)
    return -1;
  *recv_fd = fds[0];
  *send_fd = fds[1];
  connection_set_nonblocking(fds[0]);
  connection_set_nonblocking(fds[1]);
  return 0;
}

/* Pipes exist for all possible workers, so a config reload can change the
 * worker count without recreating them. */
static int create_notification_pipes(void) {
  for (int i = 0; i < STATUS_MAX_WORKERS; i++) {
    int fds[2];

    if (pipe(fds) < 0)
      return -1;
    notif_read_fds[i] = fds[0];
    notif_write_fds[i] = fds[1];
    /* The write end must not block either: a worker that stopped draining its
     * pipe would otherwise stall the supervisor and every other worker. */
    if (connection_set_nonblocking(fds[0]) < 0 || connection_set_nonblocking(fds[1]) < 0)
      return -1;
  }
  return 0;
}

int status_init(void) {
  status_shared_t *shared;

  status_process_pid = (uint32_t)getpid();
  for (int i = 0; i < STATUS_MAX_WORKERS; i++) {
    notif_read_fds[i] = -1;
    notif_write_fds[i] = -1;
  }

  /* Workers inherit this mapping through fork(). It starts out zero-filled. */
  shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (shared == MAP_FAILED) {
    logger(LOG_ERROR, "Failed to map shared memory: %s", strerror(errno));
    return -1;
  }

  if (!atomic_is_lock_free(&shared->client_admission_owner_pid)) {
    logger(LOG_ERROR, "Required 32-bit shared-memory atomics are not lock-free");
    goto error;
  }

  if (create_event_socketpair(&log_event_recv_fd, &log_event_send_fd) < 0 ||
      create_event_socketpair(&control_event_recv_fd, &control_event_send_fd) < 0) {
    logger(LOG_ERROR, "Failed to create status event socketpair: %s", strerror(errno));
    goto error;
  }

  if (create_notification_pipes() < 0) {
    logger(LOG_ERROR, "Failed to create worker notification pipes: %s", strerror(errno));
    goto error;
  }

  shared->server_start_time = get_realtime_ms();
  shared->current_log_level = config.verbosity;
  atomic_init(&shared->log_epoch, 1);
  for (int i = 0; i < STATUS_MAX_CLIENTS; i++)
    shared->clients[i].payload.worker_index = -1;

  /* logger() starts using the shared state as soon as this is set. */
  status_shared = shared;

  logger(LOG_INFO, "Status tracking initialized");
  return 0;

error:
  close_status_fds();
  munmap(shared, sizeof(*shared));
  return -1;
}

/**
 * Cleanup status tracking system
 *
 * Called by each process on exit. Descriptors and the mapping were duplicated
 * by fork(), so releasing them only affects the calling process.
 */
void status_cleanup(void) {
  status_supervisor_drain_logs();
  close_status_fds();

  if (status_shared) {
    munmap(status_shared, sizeof(*status_shared));
    status_shared = NULL;
  }
  logger(LOG_DEBUG, "Status tracking cleaned up");
}

static void status_trigger_event(status_event_type_t event_type) {
  uint8_t event_byte = (uint8_t)event_type;

  if (!status_shared)
    return;

  /* Best effort: a full pipe already guarantees that the worker wakes up. */
  for (int i = 0; i < config.workers && i < STATUS_MAX_WORKERS; i++) {
    if (notif_write_fds[i] >= 0) {
      ssize_t ret = write(notif_write_fds[i], &event_byte, 1);
      (void)ret;
    }
  }
}

/* The published client slot at status_index if this process owns it. */
static client_stats_t *owned_client(int status_index) {
  client_stats_t *client;

  if (status_index < 0 || status_index >= STATUS_MAX_CLIENTS)
    return NULL;

  client = &status_shared->clients[status_index];
  if (atomic_load_explicit(&client->owner_pid, memory_order_acquire) != status_process_pid ||
      !atomic_load_explicit(&client->active, memory_order_acquire))
    return NULL;
  return client;
}

void status_worker_init(void) {
  status_process_pid = (uint32_t)getpid();
  close_fd(&log_event_recv_fd);
  close_fd(&control_event_recv_fd);
}

int status_register_client(const char *client_addr_str, const char *service_url) {
  int status_index = -1;

  lock_shared_guard(&status_shared->client_admission_owner_pid);
  if (!client_capacity_is_available()) {
    unlock_shared_guard(&status_shared->client_admission_owner_pid, status_process_pid);
    logger(LOG_WARN, "Maximum client limit reached");
    return -1;
  }

  /* Reserve a slot by PID. owner_pid remains set while the slot is being
   * initialized so the supervisor can recover a worker killed mid-register. */
  for (int i = 0; i < STATUS_MAX_CLIENTS; i++) {
    client_stats_t *client = &status_shared->clients[i];
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&client->owner_pid, &expected, status_process_pid,
                                                 memory_order_acq_rel, memory_order_relaxed))
      continue;

    status_index = i;
    break;
  }
  unlock_shared_guard(&status_shared->client_admission_owner_pid, status_process_pid);

  if (status_index < 0) {
    logger(LOG_ERROR, "No free client slots in status tracking");
    return -1;
  }

  client_stats_t *client = &status_shared->clients[status_index];
  reset_client_payload(client);
  uint32_t generation = atomic_fetch_add_explicit(&client->generation, 1, memory_order_acq_rel) + 1;
  if (generation == 0)
    atomic_fetch_add_explicit(&client->generation, 1, memory_order_acq_rel);
  client->payload.worker_index = worker_id;
  client->payload.connect_time = get_realtime_ms();
  client->payload.state = CLIENT_STATE_CONNECTING;

  /* Copy client address string (format: "IP:port", "[IPv6]:port", or
   * "localhost" for Unix socket clients) */
  strncpy(client->payload.client_addr, client_addr_str, sizeof(client->payload.client_addr) - 1);
  client->payload.client_addr[sizeof(client->payload.client_addr) - 1] = '\0';

  /* Generate unique client ID: "IP:port-workerN-seqM"
   * (the address is the X-Forwarded-For value when that is accepted) */
  uint64_t seq = 0;
  if (worker_id >= 0 && worker_id < STATUS_MAX_WORKERS)
    seq = status_shared->worker_stats[worker_id].client_id_counter++;
  snprintf(client->payload.client_id, sizeof(client->payload.client_id), "%s-worker%d-seq%llu", client_addr_str,
           worker_id, (unsigned long long)seq);

  /* Copy service URL */
  if (service_url) {
    strncpy(client->payload.service_url, service_url, sizeof(client->payload.service_url) - 1);
    client->payload.service_url[sizeof(client->payload.service_url) - 1] = '\0';
  }

  atomic_store_explicit(&client->active, 1, memory_order_release);

  /* Trigger event notification for new client */
  status_trigger_event(STATUS_EVENT_SSE_UPDATE);

  return status_index;
}

void status_unregister_client(int status_index) {
  if (status_index < 0 || status_index >= STATUS_MAX_CLIENTS)
    return;

  client_stats_t *client = &status_shared->clients[status_index];
  if (atomic_load_explicit(&client->owner_pid, memory_order_acquire) != status_process_pid)
    return;

  if (!atomic_exchange_explicit(&client->active, 0, memory_order_acq_rel))
    return;

  /* Accumulate this client's bytes_sent in its single-writer worker shard. */
  int client_worker_index = client->payload.worker_index;
  uint64_t bytes_sent = client->payload.bytes_sent;

  if (client_worker_index >= 0 && client_worker_index < STATUS_MAX_WORKERS) {
    status_shared->client_bytes_cumulative[client_worker_index] += bytes_sent;
  }

  reset_client_payload(client);
  atomic_store_explicit(&client->owner_pid, 0, memory_order_seq_cst);

  /* Trigger event notification for client disconnect */
  status_trigger_event(STATUS_EVENT_SSE_UPDATE);
}

void status_reap_worker(pid_t dead_pid, int worker_index) {
  uint32_t dead_owner = (uint32_t)dead_pid;
  int reclaimed = 0;
  for (int i = 0; i < STATUS_MAX_CLIENTS; i++) {
    client_stats_t *client = &status_shared->clients[i];
    if (atomic_load_explicit(&client->owner_pid, memory_order_acquire) != dead_owner)
      continue;

    if (atomic_exchange_explicit(&client->active, 0, memory_order_acq_rel)) {
      int client_worker_index = client->payload.worker_index;
      if (client_worker_index >= 0 && client_worker_index < STATUS_MAX_WORKERS)
        status_shared->client_bytes_cumulative[client_worker_index] += client->payload.bytes_sent;
    }
    reset_client_payload(client);
    atomic_store_explicit(&client->owner_pid, 0, memory_order_seq_cst);
    reclaimed++;
  }

  /* A guard left behind by a crash would hang every other worker. */
  unlock_shared_guard(&status_shared->client_admission_owner_pid, dead_owner);
  unlock_shared_guard(&status_shared->blocked_ip_owner_pid, dead_owner);

  if (worker_index >= 0 && worker_index < STATUS_MAX_WORKERS &&
      status_shared->worker_stats[worker_index].worker_pid == dead_pid) {
    memset(&status_shared->worker_stats[worker_index], 0, sizeof(worker_stats_t));
  }

  if (reclaimed > 0) {
    logger(LOG_INFO, "Reclaimed %d status client slot(s) from worker %d (pid %d)", reclaimed, worker_index,
           (int)dead_pid);
    status_trigger_event(STATUS_EVENT_SSE_UPDATE);
  }
}

int status_worker_take_notif_fd(void) {
  int notif_fd;

  if (worker_id < 0 || worker_id >= STATUS_MAX_WORKERS)
    return -1;

  notif_fd = notif_read_fds[worker_id];
  notif_read_fds[worker_id] = -1;
  for (int i = 0; i < STATUS_MAX_WORKERS; i++)
    close_fd(&notif_read_fds[i]);

  return notif_fd;
}

void status_update_client_bytes(int status_index, uint64_t bytes_sent, uint32_t current_bandwidth) {
  client_stats_t *client = owned_client(status_index);
  if (!client)
    return;

  client_write_begin(client);
  client->payload.bytes_sent = bytes_sent;
  client->payload.current_bandwidth = current_bandwidth;
  client_write_end(client);
}

int status_client_transferring(int status_index, uint32_t generation) {
  client_stats_payload_t snapshot;
  uint32_t owner_pid, current;

  return generation && status_index >= 0 && status_index < STATUS_MAX_CLIENTS &&
         snapshot_client(&status_shared->clients[status_index], &snapshot, &owner_pid, &current) &&
         current == generation && snapshot.current_bandwidth > 0;
}

void status_update_client_state(int status_index, client_state_type_t state) {
  client_stats_t *client = owned_client(status_index);
  if (!client)
    return;

  client_write_begin(client);
  client->payload.state = state;
  client_write_end(client);

  /* Always trigger event notification */
  status_trigger_event(STATUS_EVENT_SSE_UPDATE);
}

void status_update_client_queue(int status_index, size_t queue_bytes, size_t queue_limit_bytes,
                                size_t queue_bytes_highwater, uint64_t dropped_bytes, int slow_active) {
  client_stats_t *client = owned_client(status_index);
  if (!client)
    return;

  client_write_begin(client);
  client->payload.queue_bytes = queue_bytes;
  client->payload.queue_limit_bytes = queue_limit_bytes;
  client->payload.queue_bytes_highwater = queue_bytes_highwater;
  client->payload.dropped_bytes = dropped_bytes;
  client->payload.slow_active = slow_active;
  client_write_end(client);
}

void status_add_log_entry(enum loglevel level, const char *message) {
  if (!status_shared || !message)
    return;

  if (worker_id == SUPERVISOR_WORKER_ID) {
    append_log_entry(get_realtime_ms(), level, message);
    status_trigger_event(STATUS_EVENT_SSE_UPDATE);
    return;
  }

  if (log_event_send_fd < 0)
    return;

  status_log_event_t event;
  memset(&event, 0, sizeof(event));
  event.type = STATUS_LOG_EVENT_ADD;
  event.timestamp = get_realtime_ms();
  event.level = level;
  strncpy(event.message, message, sizeof(event.message) - 1);
  (void)send(log_event_send_fd, &event, sizeof(event), MSG_DONTWAIT);
}

void status_supervisor_drain_logs(void) {
  if (!status_shared || worker_id != SUPERVISOR_WORKER_ID)
    return;

  int changed = 0;
  if (log_event_recv_fd >= 0) {
    for (;;) {
      status_log_event_t event;
      ssize_t received = recv(log_event_recv_fd, &event, sizeof(event), MSG_DONTWAIT);
      if (received < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if ((size_t)received != sizeof(event))
        continue;
      if (event.type == STATUS_LOG_EVENT_ADD) {
        event.message[sizeof(event.message) - 1] = '\0';
        append_log_entry(event.timestamp, event.level, event.message);
        changed = 1;
      }
    }
  }

  if (control_event_recv_fd >= 0) {
    for (;;) {
      status_control_event_t event;
      ssize_t received = recv(control_event_recv_fd, &event, sizeof(event), MSG_DONTWAIT);
      if (received < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if ((size_t)received != sizeof(event))
        continue;
      if (event.type == STATUS_CONTROL_EVENT_CLEAR_LOGS) {
        clear_log_ring();
        changed = 1;
      }
    }
  }

  if (changed)
    status_trigger_event(STATUS_EVENT_SSE_UPDATE);
}

static const char *log_level_name(enum loglevel level) {
  switch (level) {
  case LOG_FATAL:
    return "FATAL";
  case LOG_ERROR:
    return "ERROR";
  case LOG_WARN:
    return "WARN";
  case LOG_INFO:
    return "INFO";
  case LOG_DEBUG:
    return "DEBUG";
  default:
    return "UNKNOWN";
  }
}

/**
 * Build the status event for one SSE connection. Logs are sent in full on the
 * first event and incrementally afterwards, following the connection's cursors.
 * @return Number of bytes written, 0 if the payload does not fit
 */
static size_t build_sse_json(connection_t *c, char *buffer, size_t buffer_capacity) {
  int i;
  uint64_t total_bytes = 0;
  uint32_t total_bw = 0;
  int streams_count = 0;
  uint64_t worker_active_bytes[STATUS_MAX_WORKERS];
  uint64_t worker_bandwidth_sum[STATUS_MAX_WORKERS];
  uint32_t worker_active_clients[STATUS_MAX_WORKERS];

  memset(worker_active_bytes, 0, sizeof(worker_active_bytes));
  memset(worker_bandwidth_sum, 0, sizeof(worker_bandwidth_sum));
  memset(worker_active_clients, 0, sizeof(worker_active_clients));

  int64_t current_time = get_realtime_ms();
  int64_t uptime_ms = current_time - status_shared->server_start_time;

  size_t len = 0;
  if (str_appendf(buffer, buffer_capacity, &len,
                  "data: "
                  "{\"serverStartTime\":%lld,\"uptimeMs\":%lld,\"currentLogLevel\":%d,"
                  "\"version\":\"%s\",\"maxClients\":%d,\"clients\":[",
                  (long long)status_shared->server_start_time, (long long)uptime_ms, status_shared->current_log_level,
                  VERSION, config.maxclients) < 0)
    return 0;

  /* Add client data (only real media streams: have a service_url) */
  int first_client = 1;
  for (i = 0; i < STATUS_MAX_CLIENTS; i++) {
    client_stats_payload_t client;
    uint32_t owner_pid = 0;
    if (snapshot_client(&status_shared->clients[i], &client, &owner_pid, NULL) && client.service_url[0] != '\0') {
      if (!first_client && str_appendf(buffer, buffer_capacity, &len, ",") < 0)
        return 0;
      first_client = 0;

      int64_t duration_ms = current_time - client.connect_time;

      /* Escape client-controlled strings before embedding them in JSON. */
      char escaped_client_id[sizeof(client.client_id) * 6 + 1];
      char escaped_client_addr[sizeof(client.client_addr) * 6 + 1];
      char escaped_service_url[sizeof(client.service_url) * 6 + 1];
      json_escape_string_to_buffer(client.client_id, escaped_client_id, sizeof(escaped_client_id));
      json_escape_string_to_buffer(client.client_addr, escaped_client_addr, sizeof(escaped_client_addr));
      json_escape_string_to_buffer(client.service_url, escaped_service_url, sizeof(escaped_service_url));

      if (str_appendf(buffer, buffer_capacity, &len,
                      "{\"clientId\":\"%s\",\"workerPid\":%d,\"durationMs\":%lld,"
                      "\"clientAddr\":\"%s\","
                      "\"serviceUrl\":\"%s\",\"state\":%d,\"bytesSent\":%llu,"
                      "\"currentBandwidth\":%u,\"queueBytes\":%zu,"
                      "\"queueLimitBytes\":%zu,\"queueBytesHighwater\":%zu,"
                      "\"droppedBytes\":%llu,\"slow\":%d}",
                      escaped_client_id, (int)owner_pid, (long long)duration_ms, escaped_client_addr,
                      escaped_service_url, (int)client.state, (unsigned long long)client.bytes_sent,
                      client.current_bandwidth, client.queue_bytes, client.queue_limit_bytes,
                      client.queue_bytes_highwater, (unsigned long long)client.dropped_bytes, client.slow_active) < 0)
        return 0;

      streams_count++;
      total_bytes += client.bytes_sent;
      total_bw += client.current_bandwidth;

      int worker_index = client.worker_index;
      if (worker_index >= 0 && worker_index < STATUS_MAX_WORKERS) {
        worker_active_clients[worker_index]++;
        worker_active_bytes[worker_index] += client.bytes_sent;
        worker_bandwidth_sum[worker_index] += client.current_bandwidth;
      }
    }
  }

  /* Close clients array and add computed totals
   * total_bytes_sent = accumulated bytes from disconnected clients + current
   * active clients */
  uint64_t total_bytes_sent = total_bytes;
  for (i = 0; i < STATUS_MAX_WORKERS; i++)
    total_bytes_sent += status_shared->client_bytes_cumulative[i];
  if (str_appendf(buffer, buffer_capacity, &len, "],\"totalClients\":%d,\"totalBytesSent\":%llu,\"totalBandwidth\":%u",
                  streams_count, (unsigned long long)total_bytes_sent, total_bw) < 0)
    return 0;

  /* Add per-worker breakdown */
  if (str_appendf(buffer, buffer_capacity, &len, ",\"workers\":[") < 0)
    return 0;
  int first_worker_entry = 1;
  for (i = 0; i < config.workers && i < STATUS_MAX_WORKERS; i++) {
    worker_stats_t *ws = &status_shared->worker_stats[i];
    if (!first_worker_entry && str_appendf(buffer, buffer_capacity, &len, ",") < 0)
      return 0;
    first_worker_entry = 0;

    uint64_t w_pool_total = ws->pool_total_buffers;
    uint64_t w_pool_free = ws->pool_free_buffers;
    uint64_t w_pool_used = w_pool_total > w_pool_free ? w_pool_total - w_pool_free : 0;
    uint64_t w_ctrl_total = ws->control_pool_total_buffers;
    uint64_t w_ctrl_free = ws->control_pool_free_buffers;
    uint64_t w_ctrl_used = w_ctrl_total > w_ctrl_free ? w_ctrl_total - w_ctrl_free : 0;
    uint32_t w_active = worker_active_clients[i];
    uint64_t w_bandwidth = worker_bandwidth_sum[i];
    /* The shared shard also includes bytes from clients reclaimed after a
     * worker crash, while worker_stats can be reset during reaping. */
    uint64_t w_total_bytes = status_shared->client_bytes_cumulative[i] + worker_active_bytes[i];

    if (str_appendf(buffer, buffer_capacity, &len,
                    "{\"id\":%d,\"pid\":%d,\"activeClients\":%u,\"totalBandwidth\":%llu,"
                    "\"totalBytes\":%llu,"
                    "\"send\":{\"total\":%llu,"
                    "\"eagain\":%llu,\"enobufs\":%llu,\"batch\":%llu},"
                    "\"pool\":{\"total\":%llu,\"free\":%llu,\"used\":%llu,\"max\":%llu,"
                    "\"expansions\":%llu,\"exhaustions\":%llu,\"shrinks\":%llu,"
                    "\"utilization\":%.1f},"
                    "\"controlPool\":{\"total\":%llu,\"free\":%llu,\"used\":%llu,\"max\":%"
                    "llu,\"expansions\":%llu,\"exhaustions\":%llu,\"shrinks\":%llu,"
                    "\"utilization\":%.1f}}",
                    i, (int)ws->worker_pid, (unsigned int)w_active, (unsigned long long)w_bandwidth,
                    (unsigned long long)w_total_bytes, (unsigned long long)ws->total_sends,
                    (unsigned long long)ws->eagain_count, (unsigned long long)ws->enobufs_count,
                    (unsigned long long)ws->batch_sends, (unsigned long long)w_pool_total,
                    (unsigned long long)w_pool_free, (unsigned long long)w_pool_used,
                    (unsigned long long)ws->pool_max_buffers, (unsigned long long)ws->pool_expansions,
                    (unsigned long long)ws->pool_exhaustions, (unsigned long long)ws->pool_shrinks,
                    w_pool_total > 0 ? (100.0 * w_pool_used / w_pool_total) : 0.0, (unsigned long long)w_ctrl_total,
                    (unsigned long long)w_ctrl_free, (unsigned long long)w_ctrl_used,
                    (unsigned long long)ws->control_pool_max_buffers, (unsigned long long)ws->control_pool_expansions,
                    (unsigned long long)ws->control_pool_exhaustions, (unsigned long long)ws->control_pool_shrinks,
                    w_ctrl_total > 0 ? (100.0 * w_ctrl_used / w_ctrl_total) : 0.0) < 0)
      return 0;
  }
  if (str_appendf(buffer, buffer_capacity, &len, "]") < 0)
    return 0;

  uint32_t current_log_epoch = atomic_load_explicit(&status_shared->log_epoch, memory_order_acquire);
  uint32_t current_log_sequence = atomic_load_explicit(&status_shared->log_sequence, memory_order_acquire);
  int full_logs = !c->sse_sent_initial || current_log_epoch != c->sse_last_log_epoch ||
                  current_log_sequence < c->sse_last_log_sequence ||
                  current_log_sequence - c->sse_last_log_sequence > STATUS_MAX_LOG_ENTRIES;
  uint32_t first_sequence = 0;
  if (full_logs) {
    first_sequence = current_log_sequence > STATUS_MAX_LOG_ENTRIES ? current_log_sequence - STATUS_MAX_LOG_ENTRIES + 1
                                                                   : (current_log_sequence > 0 ? 1 : 0);
  } else if (current_log_sequence > c->sse_last_log_sequence) {
    first_sequence = c->sse_last_log_sequence + 1;
  }
  const char *logs_mode = full_logs ? "full" : (first_sequence ? "incremental" : "none");

  /* Add logs section */
  if (str_appendf(buffer, buffer_capacity, &len, ",\"logsMode\":\"%s\",\"logs\":[", logs_mode) < 0)
    return 0;

  int first_log = 1;
  for (uint32_t sequence = first_sequence; sequence > 0 && sequence <= current_log_sequence; sequence++) {
    log_entry_t *entry = &status_shared->log_entries[(sequence - 1) % STATUS_MAX_LOG_ENTRIES];
    uint32_t sequence_before = atomic_load_explicit(&entry->sequence, memory_order_acquire);
    if (sequence_before != sequence)
      continue;
    int64_t timestamp = entry->timestamp;
    loglevel_t level = entry->level;
    char message[STATUS_LOG_ENTRY_LEN];
    memcpy(message, entry->message, sizeof(message));
    message[sizeof(message) - 1] = '\0';
    atomic_thread_fence(memory_order_acq_rel);
    if (atomic_load_explicit(&entry->sequence, memory_order_acquire) != sequence)
      continue;

    if (!first_log && str_appendf(buffer, buffer_capacity, &len, ",") < 0)
      return 0;
    first_log = 0;
    char escaped[STATUS_LOG_ENTRY_LEN * 2];
    json_escape_string_to_buffer(message, escaped, sizeof(escaped));
    if (str_appendf(buffer, buffer_capacity, &len,
                    "{\"timestamp\":%lld,\"level\":%d,\"levelName\":\"%s\",\"message\":\"%s\"}", (long long)timestamp,
                    level, log_level_name(level), escaped) < 0)
      return 0;
  }

  if (str_appendf(buffer, buffer_capacity, &len, "]}\n\n") < 0)
    return 0;

  c->sse_sent_initial = 1;
  c->sse_last_log_epoch = current_log_epoch;
  c->sse_last_log_sequence = current_log_sequence;
  return len;
}

/* Send {"success":true,"message":...} or {"success":false,"error":...}. The
 * text is embedded verbatim and must not need JSON escaping. */
static void api_reply(connection_t *c, http_status_t status, int success, const char *format, ...)
    __attribute__((format(printf, 4, 5)));

static void api_reply(connection_t *c, http_status_t status, int success, const char *format, ...) {
  char text[256];
  char response[320];
  va_list arguments;

  va_start(arguments, format);
  vsnprintf(text, sizeof(text), format, arguments);
  va_end(arguments);
  snprintf(response, sizeof(response), "{\"success\":%s,\"%s\":\"%s\"}", success ? "true" : "false",
           success ? "message" : "error", text);

  send_http_headers(c, status, "application/json", NULL);
  http_send_body(c, (const uint8_t *)response, strlen(response));
}

/* Check the request method, answering the request when it is not allowed.
 * alternative may be NULL. */
static int api_method_allowed(connection_t *c, const char *method, const char *alternative) {
  if (strcasecmp(c->http_req->method, method) == 0 ||
      (alternative && strcasecmp(c->http_req->method, alternative) == 0))
    return 1;

  api_reply(c, STATUS_400, 0, "Method not allowed. Use %s%s%s", method, alternative ? " or " : "",
            alternative ? alternative : "");
  return 0;
}

/* Read a form parameter from the request body, answering the request when it is
 * missing. */
static int api_body_param(connection_t *c, const char *name, char *value, size_t value_size) {
  if (c->http_req->body_len == 0) {
    api_reply(c, STATUS_400, 0, "Missing request body");
    return -1;
  }
  if (http_parse_query_param(c->http_req->body, name, value, value_size) != 0) {
    api_reply(c, STATUS_400, 0, "Missing '%s' parameter in request body", name);
    return -1;
  }
  return 0;
}

void handle_disconnect_client(connection_t *c) {
  int found = 0;
  char client_id_str[256] = {0};

  if (!api_method_allowed(c, "POST", "DELETE") ||
      api_body_param(c, "client_id", client_id_str, sizeof(client_id_str)) < 0)
    return;

  if (client_id_str[0] == '\0') {
    api_reply(c, STATUS_400, 0, "Empty client_id");
    return;
  }

  /* Find client by client_id string */
  for (int i = 0; i < STATUS_MAX_CLIENTS; i++) {
    client_stats_payload_t client;
    uint32_t owner_pid;
    uint32_t generation;
    if (!snapshot_client(&status_shared->clients[i], &client, &owner_pid, &generation))
      continue;
    logger(LOG_DEBUG, "Checking client slot %d: active=1, client_id=%s, to match=%s", i, client.client_id,
           client_id_str);
    if (strcmp(client.client_id, client_id_str) == 0) {
      client_stats_t *shared_client = &status_shared->clients[i];
      atomic_store_explicit(&shared_client->disconnect_requested, generation, memory_order_release);

      found = atomic_load_explicit(&shared_client->active, memory_order_acquire) &&
              atomic_load_explicit(&shared_client->generation, memory_order_acquire) == generation;
      if (!found)
        continue;

      block_client_addr(client.client_addr);

      /* Trigger disconnect request event to wake up workers */
      status_trigger_event(STATUS_EVENT_DISCONNECT_REQUEST);
      break;
    }
  }

  if (found)
    api_reply(c, STATUS_200, 1, "Disconnect request sent");
  else
    api_reply(c, STATUS_200, 0, "Client not found or already disconnected");
}

void handle_clear_logs(connection_t *c) {
  status_control_event_t event;

  if (!api_method_allowed(c, "POST", NULL))
    return;

  memset(&event, 0, sizeof(event));
  event.type = STATUS_CONTROL_EVENT_CLEAR_LOGS;
  if (control_event_send_fd < 0 ||
      send(control_event_send_fd, &event, sizeof(event), MSG_DONTWAIT) != (ssize_t)sizeof(event)) {
    api_reply(c, STATUS_503, 0, "Failed to queue log clear request");
    return;
  }

  /* Trigger SSE update to notify clients */
  status_trigger_event(STATUS_EVENT_SSE_UPDATE);
  api_reply(c, STATUS_200, 1, "Logs cleared");
}

void status_set_log_level(loglevel_t level) { status_shared->current_log_level = level; }

void handle_set_log_level(connection_t *c) {
  int new_level;
  char level_str[32] = {0};

  if (!api_method_allowed(c, "PUT", "PATCH") || api_body_param(c, "level", level_str, sizeof(level_str)) < 0)
    return;

  new_level = atoi(level_str);
  if (new_level < LOG_FATAL || new_level > LOG_DEBUG) {
    api_reply(c, STATUS_400, 0, "Invalid log level (must be 0-4)");
    return;
  }

  status_set_log_level(new_level);
  api_reply(c, STATUS_200, 1, "Log level changed to %s", log_level_name(new_level));
}

static void signal_supervisor(connection_t *c, int signum, const char *success_message) {
  if (!api_method_allowed(c, "POST", NULL))
    return;

  if (kill(getppid(), signum) == 0)
    api_reply(c, STATUS_200, 1, "%s", success_message);
  else
    api_reply(c, STATUS_500, 0, "Failed to send signal to supervisor: %s", strerror(errno));
}

void handle_reload_config(connection_t *c) { signal_supervisor(c, SIGHUP, "Configuration reload triggered"); }

void handle_restart_workers(connection_t *c) { signal_supervisor(c, SIGUSR1, "Worker restart triggered"); }

static void send_sse_update(connection_t *c) {
  char payload[SSE_BUFFER_SIZE];
  size_t len = build_sse_json(c, payload, sizeof(payload));

  if (len == 0)
    return;

  /* A failure may leave a truncated event in the queue and has already moved
   * the log cursors, so the stream cannot continue. EventSource reconnects and
   * starts over with a full snapshot. */
  if (connection_queue_output(c, (const uint8_t *)payload, len) < 0)
    connection_begin_drain_close(c);
  else
    connection_schedule_write(c);
}

void status_handle_sse_init(connection_t *c) {
  send_http_headers(c, STATUS_200, "text/event-stream", NULL);

  c->sse_sent_initial = 0;
  c->sse_last_log_epoch = 0;
  c->sse_last_log_sequence = 0;
  c->next_sse_ts = get_time_ms();
  c->state = CONN_SSE;

  send_sse_update(c);
}

void status_handle_sse_notification(connection_t *conn_head) {
  /* Each connection has its own log cursors, so payloads cannot be shared. */
  for (connection_t *c = conn_head; c; c = c->next) {
    /* Skip clients that have not taken the previous update yet. Every update
     * carries the current state and all logs since the last one sent, so the
     * heartbeat catches up once the queue has drained. */
    if (c->state == CONN_SSE && !c->send_queue.head)
      send_sse_update(c);
  }
}

void status_handle_sse_heartbeat(connection_t *c, int64_t now) {
  if (c->next_sse_ts > now)
    return;

  status_trigger_event(STATUS_EVENT_SSE_UPDATE);
  c->next_sse_ts = now + 1000;
}

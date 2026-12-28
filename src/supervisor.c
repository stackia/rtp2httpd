#include "supervisor.h"
#include "access_log.h"
#include "configuration.h"
#include "epg.h"
#include "m3u.h"
#include "pid_file.h"
#include "platform_compat.h"
#include "rtp2httpd.h"
#include "send_queue.h"
#include "service.h"
#include "status.h"
#include "unix_socket.h"
#include "utils.h"
#include "worker.h"
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_S 32

/* A worker that exits unexpectedly is restarted at most this often */
#define RESTART_WINDOW_SEC 5
#define MAX_RESTARTS_IN_WINDOW 3

/* Delay before retrying a failed fork(), doubled on every further failure */
#define FORK_RETRY_MIN_MS 1000
#define FORK_RETRY_MAX_MS 30000

#define SHUTDOWN_TIMEOUT_MS 5000
#define POLL_INTERVAL_MS 100

/* Worker process information, indexed by worker ID */
typedef struct {
  pid_t pid;                                     /* Worker PID, 0 if not running */
  int64_t restart_times[MAX_RESTARTS_IN_WINDOW]; /* Recent restart timestamps, 0 if unused */
  int exited;                                    /* 1 while an exited worker waits for its restart */
  int retiring;                                  /* 1 when removed by a worker-count reduction */
} worker_info_t;

/* State needed to undo a failed configuration reload */
typedef struct {
  config_t config;
  m3u_cache_t m3u_cache;
  epg_cache_t epg_cache;
  service_t *services;
  bindaddr_t *bind_addresses;
} reload_snapshot_t;

/* Supervisor state */
static worker_info_t workers[STATUS_MAX_WORKERS];
static int desired_workers = 0;
static volatile sig_atomic_t supervisor_stop_flag = 0;
static volatile sig_atomic_t supervisor_reload_flag = 0;
static volatile sig_atomic_t supervisor_restart_workers_flag = 0;
static volatile sig_atomic_t supervisor_reload_m3u_flag = 0;

/* fork() fails for lack of system-wide resources, so all workers share the backoff */
static int64_t fork_retry_at = 0;
static int fork_retry_delay_ms = 0;

static int run_worker(void);

/**
 * Signal handler for supervisor process (SIGTERM/SIGINT)
 */
static void supervisor_signal_handler(int signum) {
  (void)signum;
  supervisor_stop_flag = 1;
}

/**
 * Signal handler for SIGHUP (config reload)
 */
static void supervisor_sighup_handler(int signum) {
  (void)signum;
  supervisor_reload_flag = 1;
}

/**
 * Signal handler for SIGUSR1 (restart all workers)
 */
static void supervisor_sigusr1_handler(int signum) {
  (void)signum;
  supervisor_restart_workers_flag = 1;
}

/**
 * Signal handler for SIGUSR2 (reload M3U/EPG)
 */
static void supervisor_sigusr2_handler(int signum) {
  (void)signum;
  supervisor_reload_m3u_flag = 1;
}

static void install_signal_handler(int signum, void (*handler)(int)) {
  struct sigaction sa;

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = handler;
  sigemptyset(&sa.sa_mask);
  sigaction(signum, &sa, NULL);
}

static void supervisor_install_signal_handlers(void) {
  install_signal_handler(SIGTERM, supervisor_signal_handler);
  install_signal_handler(SIGINT, supervisor_signal_handler);
  install_signal_handler(SIGHUP, supervisor_sighup_handler);
  install_signal_handler(SIGUSR1, supervisor_sigusr1_handler);
  install_signal_handler(SIGUSR2, supervisor_sigusr2_handler);

  /* We use waitpid() to collect children. */
  signal(SIGCHLD, SIG_DFL);
}

static void worker_restore_default_signal_handlers(void) {
  signal(SIGTERM, SIG_DFL);
  signal(SIGINT, SIG_DFL);
  signal(SIGHUP, SIG_DFL);
  signal(SIGUSR1, SIG_DFL);
  signal(SIGUSR2, SIG_DFL);
}

/**
 * Check if restart is allowed (rate limiting)
 * Returns 1 if restart is allowed, 0 if rate limited
 */
static int restart_allowed(const worker_info_t *w) {
  int64_t window_start = get_time_ms() - (RESTART_WINDOW_SEC * 1000);
  int recent_restarts = 0;

  for (int i = 0; i < MAX_RESTARTS_IN_WINDOW; i++) {
    if (w->restart_times[i] > 0 && w->restart_times[i] >= window_start)
      recent_restarts++;
  }

  return recent_restarts < MAX_RESTARTS_IN_WINDOW;
}

/**
 * Record a restart event
 */
static void record_restart(worker_info_t *w) {
  /* Shift old times and add new one */
  for (int i = MAX_RESTARTS_IN_WINDOW - 1; i > 0; i--) {
    w->restart_times[i] = w->restart_times[i - 1];
  }
  w->restart_times[0] = get_time_ms();
}

/**
 * Spawn a worker process
 * @param worker_idx Worker ID, also the index in the workers array
 * @return 0 on success, -1 on error
 */
static int spawn_worker(int worker_idx) {
  sigset_t previous_mask;
  sigset_t worker_sig_mask;
  pid_t supervisor_pid = getpid();
  int fork_errno;

  /* Keep SIGHUP and SIGUSR2 pending until the child has installed its worker handlers. */
  sigemptyset(&worker_sig_mask);
  sigaddset(&worker_sig_mask, SIGHUP);
  sigaddset(&worker_sig_mask, SIGUSR2);
  if (sigprocmask(SIG_BLOCK, &worker_sig_mask, &previous_mask) < 0) {
    logger(LOG_ERROR, "Failed to block worker signals before forking worker %d: %s", worker_idx, strerror(errno));
    return -1;
  }

  pid_t pid = fork();
  fork_errno = errno;

  if (pid < 0) {
    sigprocmask(SIG_SETMASK, &previous_mask, NULL);
    errno = fork_errno;
    logger(LOG_ERROR, "Failed to fork worker %d: %s", worker_idx, strerror(errno));
    return -1;
  }

  if (pid == 0) {
    /* Child process: become a worker */

    worker_restore_default_signal_handlers();
    worker_install_signal_handlers();
    if (sigprocmask(SIG_SETMASK, &previous_mask, NULL) < 0)
      _exit(EXIT_FAILURE);

    /* PID file ownership and locking belong to the supervisor only. */
    pid_file_close_in_worker();

    /* Ensure child dies when parent (supervisor) exits */
    platform_set_parent_death_signal(SIGTERM);

    /* Check if parent already exited (race condition protection) */
    if (getppid() != supervisor_pid) {
      /* Parent already exited, exit immediately */
      _exit(EXIT_FAILURE);
    }

    /* Set worker ID */
    worker_id = worker_idx;
    status_worker_init();

    /* Run worker business logic */
    int result = run_worker();

    /* Clean exit */
    _exit(result);
  }

  if (sigprocmask(SIG_SETMASK, &previous_mask, NULL) < 0)
    logger(LOG_ERROR, "Failed to restore signal mask after forking worker %d: %s", worker_idx, strerror(errno));

  /* Parent: record worker info */
  workers[worker_idx].pid = pid;
  workers[worker_idx].exited = 0;

  logger(LOG_INFO, "Spawned worker %d with pid %d", worker_idx, (int)pid);

  return 0;
}

/**
 * Broadcast a signal to all running workers
 * @param signum Signal number to send
 * @param reason Log message describing why the signal is being sent
 */
static void broadcast_signal_to_workers(int signum, const char *reason) {
  logger(LOG_INFO, "%s, sending %s to tracked workers", reason,
         signum == SIGTERM   ? "SIGTERM"
         : signum == SIGHUP  ? "SIGHUP"
         : signum == SIGUSR2 ? "SIGUSR2"
                             : "signal");
  for (int i = 0; i < STATUS_MAX_WORKERS; i++) {
    if (workers[i].pid > 0) {
      kill(workers[i].pid, signum);
    }
  }
}

/**
 * Find worker by PID
 * @return worker index, or -1 if not found
 */
static int find_worker_by_pid(pid_t pid) {
  for (int i = 0; i < STATUS_MAX_WORKERS; i++) {
    if (workers[i].pid == pid) {
      return i;
    }
  }
  return -1;
}

static int count_running_workers(void) {
  int count = 0;
  for (int i = 0; i < STATUS_MAX_WORKERS; i++) {
    if (workers[i].pid > 0)
      count++;
  }
  return count;
}

static void free_reload_snapshot(reload_snapshot_t *snapshot) {
  if (snapshot->bind_addresses)
    free_bindaddr(snapshot->bind_addresses);
  if (snapshot->services)
    service_free_list(snapshot->services);
  config_snapshot_free(&snapshot->config);
  m3u_cache_snapshot_free(&snapshot->m3u_cache);
  epg_cache_snapshot_free(&snapshot->epg_cache);
}

static int take_reload_snapshot(reload_snapshot_t *snapshot) {
  const char *failed = NULL;

  memset(snapshot, 0, sizeof(*snapshot));
  snapshot->epg_cache.data_fd = -1;

  if (config_snapshot(&snapshot->config) < 0)
    failed = "configuration";
  else if (m3u_cache_snapshot(&snapshot->m3u_cache) < 0)
    failed = "M3U cache";
  else if (epg_cache_snapshot(&snapshot->epg_cache) < 0)
    failed = "EPG cache";
  else if (services && !(snapshot->services = service_clone_all()))
    failed = "services";
  else if (bind_addresses && !(snapshot->bind_addresses = bindaddr_copy(bind_addresses)))
    failed = "bind addresses";

  if (failed) {
    logger(LOG_ERROR, "Failed to snapshot %s, not reloading", failed);
    free_reload_snapshot(snapshot);
    return -1;
  }
  return 0;
}

/* Put the snapshot back in place. Its contents are consumed. */
static void restore_reload_snapshot(reload_snapshot_t *snapshot) {
  if (snapshot->bind_addresses) {
    free_bindaddr(bind_addresses);
    bind_addresses = snapshot->bind_addresses;
    snapshot->bind_addresses = NULL;
  }

  if (snapshot->services) {
    service_replace_all(snapshot->services);
    snapshot->services = NULL;
  }

  config_restore_snapshot(&snapshot->config);
  m3u_cache_restore_snapshot(&snapshot->m3u_cache);
  epg_cache_restore_snapshot(&snapshot->epg_cache);
}

/* Start every desired worker that is not running: new ones after startup or a
 * worker-count increase, and exited ones within the restart rate limit. */
static void ensure_workers_running(void) {
  for (int i = 0; i < desired_workers && !supervisor_stop_flag; i++) {
    worker_info_t *w = &workers[i];
    int is_restart = w->exited;

    if (w->pid > 0 || w->retiring || (is_restart && !restart_allowed(w)))
      continue;

    if (get_time_ms() < fork_retry_at)
      return;

    if (is_restart)
      logger(LOG_INFO, "Restarting worker %d", i);
    if (spawn_worker(i) < 0) {
      fork_retry_delay_ms = fork_retry_delay_ms ? fork_retry_delay_ms * 2 : FORK_RETRY_MIN_MS;
      if (fork_retry_delay_ms > FORK_RETRY_MAX_MS)
        fork_retry_delay_ms = FORK_RETRY_MAX_MS;
      fork_retry_at = get_time_ms() + fork_retry_delay_ms;
      logger(LOG_ERROR, "Retrying to start worker %d in %d ms", i, fork_retry_delay_ms);
      return;
    }

    fork_retry_delay_ms = 0;
    if (is_restart)
      record_restart(w);
  }
}

static void reap_workers(void) {
  loglevel_t log_level = supervisor_stop_flag ? LOG_INFO : LOG_WARN;
  int status;
  pid_t pid;

  while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
    int worker_idx = find_worker_by_pid(pid);
    if (worker_idx < 0)
      continue;

    /* Reclaim shared status state before this worker index can be reused. */
    status_reap_worker(pid, worker_idx);
    workers[worker_idx].pid = 0;
    workers[worker_idx].exited = !workers[worker_idx].retiring;

    if (WIFEXITED(status))
      logger(log_level, "Worker %d (pid %d) exited with status %d", worker_idx, (int)pid, WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
      logger(log_level, "Worker %d (pid %d) killed by signal %d", worker_idx, (int)pid, WTERMSIG(status));

    if (!supervisor_stop_flag && workers[worker_idx].exited && !restart_allowed(&workers[worker_idx]))
      logger(LOG_ERROR, "Worker %d restart rate limited (%d restarts in %d seconds)", worker_idx,
             MAX_RESTARTS_IN_WINDOW, RESTART_WINDOW_SEC);
  }
}

/* Workers are only told about a new configuration after the supervisor has
 * validated and applied it itself; any failure keeps the old one. */
static void reload_config(void) {
  reload_snapshot_t snapshot;
  int bind_changed = 0;
  int previous_desired = desired_workers;

  if (take_reload_snapshot(&snapshot) < 0)
    return;

  if (config_reload(&bind_changed) != 0)
    goto rollback;

  if (pid_file_prepare(config.pid_file) < 0) {
    logger(LOG_ERROR, "Failed to prepare PID file after configuration reload");
    goto rollback;
  }

  if (bind_changed && unix_socket_listeners_replace(bind_addresses) < 0) {
    logger(LOG_ERROR, "Failed to set up Unix socket listeners after configuration reload");
    pid_file_rollback();
    goto rollback;
  }
  pid_file_commit();

  /* The effective log level may have been changed through the API since the
   * last (re)load. Only an edited verbosity overrides that choice; reloading
   * for an unrelated reason keeps it. */
  if (config.verbosity != snapshot.config.verbosity)
    status_set_log_level(config.verbosity);

  free_reload_snapshot(&snapshot);

  desired_workers = config.workers;
  if (desired_workers < previous_desired)
    logger(LOG_INFO, "Reducing worker count from %d to %d", previous_desired, desired_workers);

  /* Slots stay tracked until waitpid() confirms the exit. */
  for (int i = 0; i < STATUS_MAX_WORKERS; i++) {
    workers[i].retiring = i >= desired_workers;
    if (workers[i].retiring && workers[i].pid > 0) {
      logger(LOG_INFO, "Sending SIGTERM to excess worker %d (pid %d)", i, (int)workers[i].pid);
      kill(workers[i].pid, SIGTERM);
    }
  }

  /* Workers started afterwards already have the new configuration. */
  if (bind_changed)
    broadcast_signal_to_workers(SIGTERM, "Bind addresses changed");
  else
    broadcast_signal_to_workers(SIGHUP, "Forwarding config reload");
  ensure_workers_running();
  return;

rollback:
  restore_reload_snapshot(&snapshot);
  free_reload_snapshot(&snapshot);
  logger(LOG_ERROR, "Configuration reload failed, keeping existing workers and listeners");
}

static void shutdown_workers(void) {
  int64_t deadline = get_time_ms() + SHUTDOWN_TIMEOUT_MS;
  int remaining;

  broadcast_signal_to_workers(SIGTERM, "Received stop signal, shutting down");

  for (;;) {
    reap_workers();
    status_supervisor_drain_logs();
    remaining = count_running_workers();
    if (remaining == 0 || get_time_ms() >= deadline)
      break;
    usleep(POLL_INTERVAL_MS * 1000);
  }

  if (remaining > 0) {
    logger(LOG_WARN, "%d workers didn't exit gracefully, sending SIGKILL", remaining);
    for (int i = 0; i < STATUS_MAX_WORKERS; i++) {
      pid_t pid = workers[i].pid;
      if (pid <= 0)
        continue;
      kill(pid, SIGKILL);
      waitpid(pid, NULL, 0);
      status_reap_worker(pid, i);
      workers[i].pid = 0;
    }
  }

  logger(LOG_INFO, "All workers stopped, cleaning up");
}

int supervisor_run(void) {
  desired_workers = config.workers;

  if (bind_addresses == NULL)
    bind_addresses = new_empty_bindaddr();

  supervisor_install_signal_handlers();

  if (unix_socket_listeners_replace(bind_addresses) < 0) {
    status_cleanup();
    return -1;
  }

  if (pid_file_activate(config.pid_file) < 0) {
    unix_socket_listeners_cleanup();
    status_cleanup();
    return -1;
  }

  logger(LOG_INFO, "Entering monitoring loop");

  while (!supervisor_stop_flag) {
    status_supervisor_drain_logs();
    reap_workers();
    ensure_workers_running();

    if (supervisor_reload_flag) {
      supervisor_reload_flag = 0;
      logger(LOG_INFO, "Received SIGHUP, reloading configuration");
      reload_config();
    }

    if (supervisor_restart_workers_flag) {
      supervisor_restart_workers_flag = 0;
      broadcast_signal_to_workers(SIGTERM, "Received SIGUSR1, restarting workers");
    }

    if (supervisor_reload_m3u_flag) {
      supervisor_reload_m3u_flag = 0;
      broadcast_signal_to_workers(SIGUSR2, "Received SIGUSR2, reloading M3U/EPG");
    }

    status_supervisor_drain_logs();
    usleep(POLL_INTERVAL_MS * 1000);
  }

  shutdown_workers();

  /* Close supervisor-owned Unix listeners and remove socket paths */
  unix_socket_listeners_cleanup();
  status_cleanup();
  pid_file_cleanup();

  return 0;
}

/* Create a listening TCP socket. SO_REUSEPORT lets every worker bind its own.
 * @return Socket, or -1 on error */
static int open_tcp_listener(const struct addrinfo *ai) {
  char hbuf[NI_MAXHOST], sbuf[NI_MAXSERV];
  const int on = 1;
  int r;
  int sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);

  if (sock < 0)
    return -1;

  if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0)
    logger(LOG_ERROR, "SO_REUSEADDR failed: %s", strerror(errno));
#ifdef SO_REUSEPORT
  if (setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) < 0)
    logger(LOG_ERROR, "SO_REUSEPORT failed: %s", strerror(errno));
#endif
#ifdef IPV6_V6ONLY
  if (ai->ai_family == AF_INET6 && setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on)) < 0)
    logger(LOG_ERROR, "IPV6_V6ONLY failed: %s", strerror(errno));
#endif

  if (bind(sock, ai->ai_addr, ai->ai_addrlen) < 0) {
    logger(LOG_ERROR, "Cannot bind: %s", strerror(errno));
    close(sock);
    return -1;
  }
  if (listen(sock, 128) < 0) {
    logger(LOG_ERROR, "Cannot listen: %s", strerror(errno));
    close(sock);
    return -1;
  }

  r = getnameinfo(ai->ai_addr, ai->ai_addrlen, hbuf, sizeof(hbuf), sbuf, sizeof(sbuf), NI_NUMERICHOST | NI_NUMERICSERV);
  if (r)
    logger(LOG_ERROR, "getnameinfo failed: %s", gai_strerror(r));
  else
    logger(LOG_INFO, "Listening on %s port %s", hbuf, sbuf);
  return sock;
}

/* Worker process main function, called after fork()
 * @return Process exit status */
static int run_worker(void) {
  struct addrinfo hints, *res;
  int s[MAX_S];
  int maxs = 0;
  int nfds = -1;
  int max_tcp_sockets = MAX_S - unix_socket_listeners_count();
  int notif_fd = status_worker_take_notif_fd();

  if (notif_fd < 0)
    logger(LOG_ERROR, "Failed to get worker notification pipe");
  status_shared->worker_stats[worker_id].worker_pid = getpid();

  logger(LOG_INFO, "Worker %d started (pid=%d)", worker_id, (int)getpid());

  memset(&hints, 0, sizeof(hints));
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;

  for (bindaddr_t *bind_addr = bind_addresses; bind_addr; bind_addr = bind_addr->next) {
    if (bind_addr->type == BIND_ADDR_UNIX)
      continue;

    int r = getaddrinfo(bind_addr->node, bind_addr->service, &hints, &res);
    if (r) {
      logger(LOG_FATAL, "GAI: %s", gai_strerror(r));
      return EXIT_FAILURE;
    }

    for (const struct addrinfo *ai = res; ai && maxs < max_tcp_sockets; ai = ai->ai_next) {
      int sock = open_tcp_listener(ai);
      if (sock < 0)
        continue;
      if (sock > nfds)
        nfds = sock;
      s[maxs++] = sock;
    }
    freeaddrinfo(res);
  }

  if (unix_socket_listeners_append(s, MAX_S, &maxs, &nfds) < 0) {
    logger(LOG_FATAL, "Too many listening sockets (max %d)", MAX_S);
    return EXIT_FAILURE;
  }

  if (maxs == 0) {
    logger(LOG_FATAL, "No socket to listen!");
    return EXIT_FAILURE;
  }

  /* Initialize buffered output infrastructure for this worker (mandatory) */
  if (send_buffer_init() != 0) {
    logger(LOG_FATAL, "Failed to initialize buffered output infrastructure");
    return EXIT_FAILURE;
  }

  logger(LOG_INFO, "Server initialization complete, ready to accept connections");

  int result = worker_run_event_loop(s, maxs, notif_fd);

  access_log_cleanup();
  send_buffer_cleanup();
  status_cleanup();
  config_cleanup(true);

  return result;
}

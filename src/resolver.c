#include "resolver.h"
#include "connection.h"
#include "poller.h"
#include "utils.h"
#include "worker.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* An abandoned lookup keeps its thread until getaddrinfo() gives up, so clients
 * retrying against a dead DNS server could otherwise pile up threads. */
#define RESOLVER_MAX_THREADS 64

/* Shared by the event loop and the lookup thread; the last one to let go frees
 * it. The thread must not touch anything else, nor log: the session may be gone
 * by the time the lookup returns. */
typedef struct resolver_job_s {
  atomic_int refs;
  atomic_int done; /* Publishes error and results */
  int notify_fd;   /* Write end of the pipe, owned by the thread */
  int socktype;
  int error; /* getaddrinfo() result */
  struct addrinfo *results;
  char port[12];
  char host[];
} resolver_job_t;

static atomic_int resolver_threads;

static int resolver_lookup(const char *host, const char *port, int socktype, int flags, struct addrinfo **results) {
  struct addrinfo hints;

  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = socktype;
  hints.ai_flags = flags;
  return getaddrinfo(host, port, &hints, results);
}

static void resolver_job_release(resolver_job_t *job) {
  if (atomic_fetch_sub_explicit(&job->refs, 1, memory_order_acq_rel) != 1)
    return;
  if (job->results)
    freeaddrinfo(job->results);
  free(job);
}

static void *resolver_thread(void *arg) {
  resolver_job_t *job = arg;
  int notify_fd = job->notify_fd;
  struct addrinfo *results = NULL;

  job->error = resolver_lookup(job->host, job->port, job->socktype, 0, &results);
  job->results = job->error == 0 ? results : NULL;
  atomic_store_explicit(&job->done, 1, memory_order_release);

  /* Closing the last write end wakes the reader */
  close(notify_fd);
  resolver_job_release(job);
  atomic_fetch_sub_explicit(&resolver_threads, 1, memory_order_relaxed);
  return NULL;
}

/* @return 0 on success, otherwise the error number */
static int resolver_spawn(resolver_job_t *job) {
  pthread_attr_t attr;
  pthread_t thread;
  sigset_t all_signals;
  sigset_t old_mask;
  int error;

  error = pthread_attr_init(&attr);
  if (error != 0)
    return error;
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

  /* Signals are for the event loop; the thread inherits a full mask */
  sigfillset(&all_signals);
  pthread_sigmask(SIG_SETMASK, &all_signals, &old_mask);
  error = pthread_create(&thread, &attr, resolver_thread, job);
  pthread_sigmask(SIG_SETMASK, &old_mask, NULL);

  pthread_attr_destroy(&attr);
  return error;
}

int resolver_start(resolver_t *resolver, const char *host, int port, int socktype, int epoll_fd,
                   struct connection_s *conn, struct addrinfo **results) {
  char port_str[sizeof(((resolver_job_t *)0)->port)];
  size_t host_size = strlen(host) + 1;
  resolver_job_t *job;
  int pipe_fds[2];
  int error;

  resolver_cancel(resolver);
  *results = NULL;

  snprintf(port_str, sizeof(port_str), "%d", port);
  if (resolver_lookup(host, port_str, socktype, AI_NUMERICHOST, results) == 0)
    return 1;
  *results = NULL;

  if (atomic_load_explicit(&resolver_threads, memory_order_relaxed) >= RESOLVER_MAX_THREADS) {
    logger(LOG_ERROR, "DNS: Too many lookups in progress, cannot resolve %s", host);
    return -1;
  }

  job = calloc(1, sizeof(*job) + host_size);
  if (!job) {
    logger(LOG_ERROR, "DNS: Out of memory resolving %s", host);
    return -1;
  }
  if (pipe(pipe_fds) < 0) {
    logger(LOG_ERROR, "DNS: Failed to create pipe: %s", strerror(errno));
    free(job);
    return -1;
  }
  /* A child process holding the write end would delay the wake-up */
  fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC);

  atomic_init(&job->refs, 2);
  atomic_init(&job->done, 0);
  job->notify_fd = pipe_fds[1];
  job->socktype = socktype;
  snprintf(job->port, sizeof(job->port), "%s", port_str);
  memcpy(job->host, host, host_size);

  if (poller_add(epoll_fd, pipe_fds[0], POLLER_IN | POLLER_HUP | POLLER_ERR) < 0) {
    logger(LOG_ERROR, "DNS: Failed to add lookup to poller: %s", strerror(errno));
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    free(job);
    return -1;
  }
  fdmap_set(pipe_fds[0], conn);

  atomic_fetch_add_explicit(&resolver_threads, 1, memory_order_relaxed);
  error = resolver_spawn(job);
  if (error != 0) {
    logger(LOG_ERROR, "DNS: Failed to start lookup thread: %s", strerror(error));
    atomic_fetch_sub_explicit(&resolver_threads, 1, memory_order_relaxed);
    worker_cleanup_socket_from_epoll(epoll_fd, pipe_fds[0]);
    close(pipe_fds[1]);
    free(job);
    return -1;
  }

  resolver->job = job;
  resolver->fd = pipe_fds[0];
  resolver->epoll_fd = epoll_fd;
  logger(LOG_DEBUG, "DNS: Resolving %s", host);
  return 0;
}

int resolver_has_fd(const resolver_t *resolver, int fd) { return resolver->job && resolver->fd == fd; }

int resolver_finish(resolver_t *resolver, struct addrinfo **results) {
  resolver_job_t *job = resolver->job;

  *results = NULL;
  if (!job)
    return -1;

  /* An event left over from a closed descriptor with the same number */
  if (!atomic_load_explicit(&job->done, memory_order_acquire))
    return 0;

  if (job->error != 0) {
    logger(LOG_ERROR, "DNS: Cannot resolve hostname %s: %s", job->host, gai_strerror(job->error));
  } else {
    *results = job->results;
    job->results = NULL;
  }
  resolver_cancel(resolver);
  return *results ? 1 : -1;
}

void resolver_cancel(resolver_t *resolver) {
  if (!resolver->job)
    return;
  worker_cleanup_socket_from_epoll(resolver->epoll_fd, resolver->fd);
  resolver_job_release(resolver->job);
  resolver->job = NULL;
}

const struct addrinfo *resolver_find_family(const struct addrinfo *results, int family) {
  while (results && results->ai_family != family)
    results = results->ai_next;
  return results;
}

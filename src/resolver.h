#ifndef __RESOLVER_H__
#define __RESOLVER_H__

struct addrinfo;
struct connection_s;
struct resolver_job_s;

/**
 * Host name lookup that does not block the worker's event loop.
 *
 * getaddrinfo() runs on a short-lived thread. Its completion makes a
 * descriptor readable, which is registered with the poller and the fd map like
 * any other socket of the connection. Numeric addresses are answered at once.
 *
 * A zeroed structure is idle.
 */
typedef struct {
  struct resolver_job_s *job; /* Lookup in progress, or NULL */
  int fd;                     /* Valid only while a lookup is in progress */
  int epoll_fd;
} resolver_t;

/**
 * Look up a host. Cancels a lookup still in progress.
 * @param socktype SOCK_STREAM or SOCK_DGRAM
 * @param results Receives the addresses when they are known at once; release
 * them with freeaddrinfo()
 * @return 1 if *results is set, 0 if the lookup is in progress, -1 on error
 */
int resolver_start(resolver_t *resolver, const char *host, int port, int socktype, int epoll_fd,
                   struct connection_s *conn, struct addrinfo **results);

/** @return non-zero if fd reports the completion of this lookup */
int resolver_has_fd(const resolver_t *resolver, int fd);

/**
 * Collect the result after resolver_has_fd() matched an event.
 * @return 1 if *results is set, 0 if the lookup is still in progress, -1 if the
 * host cannot be resolved
 */
int resolver_finish(resolver_t *resolver, struct addrinfo **results);

/** Abandon the lookup, if any. The thread cleans up after itself. */
void resolver_cancel(resolver_t *resolver);

/** @return the first address of the given family, or NULL */
const struct addrinfo *resolver_find_family(const struct addrinfo *results, int family);

#endif /* __RESOLVER_H__ */

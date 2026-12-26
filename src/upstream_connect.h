#ifndef __UPSTREAM_CONNECT_H__
#define __UPSTREAM_CONNECT_H__

#include "resolver.h"
#include <stdint.h>

struct addrinfo;
struct connection_s;

/**
 * Non-blocking TCP connect to an upstream host, trying the resolved addresses
 * one after another in resolver order (dual-stack fallback).
 *
 * The owner keeps the socket and its state machine; this module only tracks
 * which addresses are left to try.
 */
typedef struct {
  const char *tag;  /* Log prefix */
  const char *host; /* Borrowed; must outlive the connect attempt */
  int port;
  resolver_t resolver;
  struct addrinfo *results; /* Owned address list */
  struct addrinfo *next;    /* Next untried address, NULL when exhausted */
  int last_errno;
} upstream_connect_t;

/**
 * Resolve host and prepare to try its addresses. Replaces any previous attempt.
 * @return 1 if the addresses are known, 0 if the lookup is in progress (call
 * upstream_connect_resolved() once resolver_has_fd() matches), -1 on error
 */
int upstream_connect_start(upstream_connect_t *uc, const char *tag, const char *host, int port, int epoll_fd,
                           struct connection_s *conn);

/**
 * Collect the addresses of a finished lookup.
 * @return 1 if the addresses are known, 0 if the lookup is still in progress,
 * -1 on error
 */
int upstream_connect_resolved(upstream_connect_t *uc);

/**
 * Start connecting to the next address and register the socket with the poller
 * and the fd map. Completion is always reported as POLLER_OUT, even when
 * connect() succeeds immediately; pass that event to upstream_connect_check().
 * @param ifname Upstream interface to bind to, or NULL
 * @param family_out Receives the address family being tried (may be NULL)
 * @return Socket with a connect in progress, or -1 when no address is left
 */
int upstream_connect_next(upstream_connect_t *uc, const char *ifname, int epoll_fd, struct connection_s *conn,
                          int *family_out);

/**
 * Evaluate the first poller event of a connecting socket.
 * @return 0 if connected, otherwise the errno describing the failure
 */
int upstream_connect_check(int fd, uint32_t events);

/**
 * Give up on the current address: record the error and close its socket.
 * Continue with upstream_connect_next().
 */
void upstream_connect_fail(upstream_connect_t *uc, int epoll_fd, int fd, int error);

/** Abandon a pending lookup and release the address list. Safe to call repeatedly. */
void upstream_connect_free(upstream_connect_t *uc);

#endif /* __UPSTREAM_CONNECT_H__ */

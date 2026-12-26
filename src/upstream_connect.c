#include "upstream_connect.h"
#include "connection.h"
#include "platform_compat.h"
#include "poller.h"
#include "utils.h"
#include "worker.h"
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int upstream_connect_resolve(upstream_connect_t *uc, const char *tag, const char *host, int port) {
  struct addrinfo hints;
  char port_str[16];
  int gai_result;

  upstream_connect_free(uc);
  uc->tag = tag;
  uc->host = host;
  uc->port = port;
  uc->last_errno = 0;

  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  snprintf(port_str, sizeof(port_str), "%d", port);

  gai_result = getaddrinfo(host, port_str, &hints, &uc->results);
  if (gai_result != 0) {
    logger(LOG_ERROR, "%s: Cannot resolve hostname %s: %s", tag, host, gai_strerror(gai_result));
    uc->results = NULL;
    return -1;
  }

  uc->next = uc->results;
  return 0;
}

int upstream_connect_next(upstream_connect_t *uc, const char *ifname, int epoll_fd, struct connection_s *conn,
                          int *family_out) {
  while (uc->next) {
    struct addrinfo *addr = uc->next;
    const char *family_name = addr->ai_family == AF_INET6 ? "IPv6" : "IPv4";
    uc->next = addr->ai_next;

    int sock = socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
    if (sock < 0) {
      uc->last_errno = errno;
      continue;
    }
    platform_set_nosigpipe(sock);

    if (connection_set_nonblocking(sock) < 0) {
      uc->last_errno = errno;
      close(sock);
      continue;
    }

    bind_to_upstream_interface(sock, ifname);

    if (connect(sock, addr->ai_addr, addr->ai_addrlen) < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) {
      uc->last_errno = errno;
      logger(LOG_DEBUG, "%s: connect() to %s:%d failed (%s): %s", uc->tag, uc->host, uc->port, family_name,
             strerror(errno));
      close(sock);
      continue;
    }

    if (poller_add(epoll_fd, sock, POLLER_IN | POLLER_OUT | POLLER_HUP | POLLER_ERR | POLLER_RDHUP) < 0) {
      uc->last_errno = errno;
      logger(LOG_ERROR, "%s: Failed to add socket to poller: %s", uc->tag, strerror(errno));
      close(sock);
      continue;
    }
    fdmap_set(sock, conn);

    logger(LOG_DEBUG, "%s: Connection to %s:%d in progress (%s)", uc->tag, uc->host, uc->port, family_name);
    if (family_out)
      *family_out = addr->ai_family;
    return sock;
  }

  logger(LOG_ERROR, "%s: Failed to connect to %s:%d: %s", uc->tag, uc->host, uc->port,
         uc->last_errno ? strerror(uc->last_errno) : "no usable address");
  upstream_connect_free(uc);
  return -1;
}

int upstream_connect_check(int fd, uint32_t events) {
  int sock_error = 0;
  socklen_t error_len = sizeof(sock_error);

  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &sock_error, &error_len) < 0)
    return errno;

  /* Error or hangup without writability means the connect failed even though
   * no definite error was reported */
  if (sock_error == 0 && (events & (POLLER_ERR | POLLER_HUP | POLLER_RDHUP)) && !(events & POLLER_OUT))
    return ECONNREFUSED;
  return sock_error;
}

void upstream_connect_fail(upstream_connect_t *uc, int epoll_fd, int fd, int error) {
  uc->last_errno = error;
  logger(LOG_DEBUG, "%s: Async connect to %s:%d failed: %s", uc->tag, uc->host, uc->port, strerror(error));
  worker_cleanup_socket_from_epoll(epoll_fd, fd);
}

void upstream_connect_free(upstream_connect_t *uc) {
  if (uc->results)
    freeaddrinfo(uc->results);
  uc->results = NULL;
  uc->next = NULL;
}

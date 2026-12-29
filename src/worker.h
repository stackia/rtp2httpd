#ifndef WORKER_H
#define WORKER_H

#include "connection.h"

/**
 * fd -> connection map using hashmap for O(1) lookups
 */

/**
 * Set fd -> connection mapping
 * @param fd File descriptor
 * @param c Connection pointer
 */
void fdmap_set(int fd, connection_t *c);

/** Install the worker SIGHUP and SIGUSR2 handlers before startup signals are unblocked. */
void worker_install_signal_handlers(void);

/**
 * Run the worker event loop
 * @param listen_sockets Array of listening socket fds
 * @param num_sockets Number of listening sockets
 * @param notif_fd Notification pipe fd for SSE events (-1 if disabled)
 * @return 0 on clean exit, non-zero on error
 */
int worker_run_event_loop(int *listen_sockets, int num_sockets, int notif_fd);

/* Enqueue one write attempt without changing the socket poller registration. */
void worker_queue_write(connection_t *c);

/**
 * Safely cleanup a socket from epoll and fdmap
 * Order: fdmap_del -> epoll_ctl -> close
 * @param epoll_fd Epoll file descriptor
 * @param sock Socket file descriptor to cleanup
 */
void worker_cleanup_socket_from_epoll(int epoll_fd, int sock);

#endif /* WORKER_H */

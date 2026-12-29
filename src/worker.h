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

/**
 * Callback for descriptors that belong neither to a client nor to a stream. The
 * poller is edge-triggered: read or write until EAGAIN.
 */
typedef void (*worker_fd_handler_t)(int fd, uint32_t events, void *user_data);

/**
 * Watch a descriptor in the event loop of this worker. The descriptor must be
 * removed with worker_remove_fd() before it is closed; both may happen inside a
 * callback.
 * @param events Bitmask of POLLER_* events
 * @return 0 on success, -1 on error
 */
int worker_add_fd(int fd, uint32_t events, worker_fd_handler_t handler, void *user_data);
int worker_mod_fd(int fd, uint32_t events);
void worker_remove_fd(int fd);

/** Install the worker SIGHUP handler before startup signals are unblocked. */
void worker_install_sighup_handler(void);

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

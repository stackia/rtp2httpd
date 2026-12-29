#ifndef __LAN_SERVICES_H__
#define __LAN_SERVICES_H__

#include "connection.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/**
 * Lifecycle and routing of the features that serve devices in the LAN:
 * HDHomeRun, DLNA DMS and DLNA DMC. Each hook calls the modules in turn, and
 * each module checks its own configuration switch.
 */

/* The worker that owns the discovery sockets. A crashed worker is restarted
 * under the same ID and takes them over again. */
#define LAN_OWNER_WORKER_ID 0

/* Classification of a request path */
#define LAN_ROUTE_DEVICE 0x1     /* Device endpoint: lan_request_allowed() may stand in for the hostname check */
#define LAN_ROUTE_AUTHORIZED 0x2 /* The path carries a valid ticket or key, r2h-token is not needed */

/** Allocate shared memory and secrets. Called in the supervisor before the first fork(). */
int lan_services_init(void);

/** Start in a worker, once its event loop accepts worker_add_fd(). */
void lan_services_worker_start(void);

/** Apply a changed configuration. Also called when only the playlist is reloaded. */
void lan_services_reload(void);

/** Called about every 100 ms in every worker. @param now get_time_ms() */
void lan_services_tick(int64_t now);

/** Say goodbye and close sockets, when a worker exits. */
void lan_services_worker_stop(void);

/** Called in the supervisor after waitpid() confirmed the death of a worker. */
void lan_services_reap_worker(pid_t pid, int worker_index);

/**
 * Classify a request path before the hostname and token checks.
 * @param path Path without app prefix, leading and trailing slash
 * @return Bitmask of LAN_ROUTE_*, 0 if the path belongs to none of the features
 */
int lan_services_match(const char *path, size_t path_len);

/**
 * Serve a request that passed the hostname and token checks.
 * @param query Query string including the leading '?', or NULL
 * @param client_addr Client address for status display and access log
 * @return 1 if the request was handled, 0 otherwise
 */
int lan_services_route(connection_t *c, const char *path, size_t path_len, const char *query, const char *client_addr);

#endif /* __LAN_SERVICES_H__ */

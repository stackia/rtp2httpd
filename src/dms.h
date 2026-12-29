#ifndef __DMS_H__
#define __DMS_H__

#include "connection.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* DLNA Digital Media Server: a UPnP MediaServer:1 below /dlna/ that lets
 * televisions and players browse the channels and play them over HTTP.
 *
 * Devices cannot send r2h-token, and requests passed on by a reverse proxy in
 * the LAN look like theirs. The server therefore stays off while a token is
 * configured. */

/** Allocate shared memory before fork(). @return 0 on success, -1 on error */
int dms_init(void);

/** Start, stop or update the server after the configuration was (re)loaded. */
void dms_apply_config(void);

void dms_tick(int64_t now);
void dms_worker_stop(void);
void dms_reap_worker(pid_t pid);

/** @return Bitmask of LAN_ROUTE_*, 0 if the path is not one of the server's */
int dms_match(const char *path, size_t path_len);

/** Serve a path for which dms_match() returned non-zero. */
void dms_route(connection_t *c, const char *path, size_t path_len);

#endif /* __DMS_H__ */

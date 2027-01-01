#ifndef __DMS_H__
#define __DMS_H__

#include "connection.h"
#include <stddef.h>
#include <stdint.h>

/* DLNA Digital Media Server: a UPnP MediaServer:1 below /dlna/ that lets
 * televisions and players browse the channels and play them over HTTP.
 *
 * Devices cannot send r2h-token, and requests passed on by a reverse proxy in
 * the LAN look like theirs. The server therefore stays off while a token is
 * configured. */

/** Whether the configuration has the server on. */
int dms_configured(void);

/** Start, stop or update the server after the configuration was (re)loaded.
 * @param is_owner Whether this is the worker that announces it */
void dms_apply_config(int is_owner);

/** Only for the owner. */
void dms_tick(int64_t now);

/** @return Bitmask of LAN_ROUTE_*, 0 if the path is not one of the server's */
int dms_match(const char *path, size_t path_len);

/** @return 1 if the request was handled, 0 if the path is not one of the server's */
int dms_route(connection_t *c, const char *path, size_t path_len);

#endif /* __DMS_H__ */

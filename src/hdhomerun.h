#ifndef __HDHOMERUN_H__
#define __HDHOMERUN_H__

#include "connection.h"
#include <stddef.h>
#include <stdint.h>

/**
 * Emulation of an HDHomeRun network tuner, for Plex and other DVR software.
 *
 * The HTTP API lives in the root of the app path, where clients expect it:
 * discover.json, lineup.json, lineup_status.json, lineup.post, device.xml and
 * auto/v<number>. If r2h-token is configured, clients that cannot send it use
 * the same endpoints below "hdhomerun/<key>/". The key is derived from the
 * token, stays valid across restarts, and opens only live channels and the EPG.
 */

/** Classify a request path. @return Bitmask of LAN_ROUTE_*, see lan_services.h */
int hdhomerun_match(const char *path, size_t path_len);

/** @return 1 if the request was handled, 0 if the path is none of the device's */
int hdhomerun_route(connection_t *c, const char *path, size_t path_len, const char *query, const char *client_addr);

#endif /* __HDHOMERUN_H__ */

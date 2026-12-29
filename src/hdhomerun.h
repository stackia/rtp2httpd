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
 *
 * With hdhomerun-discovery the native protocol on UDP port 65001 is answered
 * too, and the device is announced through SSDP without a device type. It is
 * separate from the DLNA media server, which has its own UUID and paths.
 */

/** Classify a request path. @return Bitmask of LAN_ROUTE_*, see lan_services.h */
int hdhomerun_match(const char *path, size_t path_len);

/** Serve a path for which hdhomerun_match() returned non-zero. */
void hdhomerun_route(connection_t *c, const char *path, size_t path_len, const char *query, const char *client_addr);

/** Start or stop discovery to match the configuration. */
void hdhomerun_discovery_update(void);

/** Retry a discovery socket that could not be opened. */
void hdhomerun_discovery_tick(int64_t now);

void hdhomerun_discovery_stop(void);

#endif /* __HDHOMERUN_H__ */

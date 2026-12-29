#ifndef __LAN_MEDIA_H__
#define __LAN_MEDIA_H__

#include "connection.h"
#include <stddef.h>

/**
 * Live stream URLs for devices that can neither send r2h-token nor should learn
 * it: "live/<id>.ts", where id is a channel or source ID. If r2h-token is
 * configured the form is "live/<id>/<ticket>.ts"; the ticket opens this ID only
 * and is void after a restart or a change of the token.
 *
 * The endpoint exists while HDHomeRun, DMS or DMC is in effect.
 */

/** Large enough for any URL built by lan_media_build_url() */
#define LAN_MEDIA_URL_SIZE 1024

/**
 * @param base_url Base URL including the trailing slash
 * @param id Channel ID (plays its preferred source) or source ID
 * @return 0 on success, -1 on error
 */
int lan_media_build_url(const char *base_url, const char *id, char *out, size_t out_size);

/** Classify a request path. @return Bitmask of LAN_ROUTE_*, see lan_services.h */
int lan_media_match(const char *path, size_t path_len);

/** Serve a path for which lan_media_match() returned non-zero. */
void lan_media_route(connection_t *c, const char *path, size_t path_len, const char *client_addr);

#endif /* __LAN_MEDIA_H__ */

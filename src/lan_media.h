#ifndef __LAN_MEDIA_H__
#define __LAN_MEDIA_H__

#include "channel.h"
#include "connection.h"
#include <stddef.h>

/**
 * Live stream URLs for devices that can neither send r2h-token nor should learn
 * it: "live/<id>.ts", where id is a channel or source ID. If r2h-token is
 * configured the form is "live/<id>/<ticket>.ts"; the ticket opens this ID only
 * and is void after a restart or a change of the token.
 *
 * DMC uses "cast/<source>[/<ticket>].<ext>" for HTTP live streams and
 * "catchup/<source>/<start>-<end>[/<ticket>].<ext>" for replays.
 * The time range in Unix seconds is part of the signed media ID. Only
 * the live endpoint is available through an HDHomeRun key.
 */

/** Large enough for any URL built by lan_media_build_url() */
#define LAN_MEDIA_URL_SIZE 1024
#define LAN_RANGE_SIZE 22 /* two Unix timestamps of up to ten digits and '-' */
#define LAN_MEDIA_ID_SIZE (CHANNEL_ID_LEN + 1 + LAN_RANGE_SIZE)

/* Issue a URL for an HTTP resource referenced by a cast playlist. */
int lan_media_resource_url(const char *id, const char *url, char *out, size_t size);

int lan_media_valid_range(const char *range);

/**
 * @param base_url Base URL including the trailing slash
 * @param id Channel ID (plays its preferred source) or a source ID with optional /<range>
 * @param suffix HTTP cast extension with leading dot, NULL for MPEG-TS delivery
 * @return 0 on success, -1 on error
 */
int lan_media_build_url(const char *base_url, const char *id, const char *suffix, char *out, size_t out_size);

/** Classify a request path. @return Bitmask of LAN_ROUTE_*, see lan_services.h */
int lan_media_match(const char *path, size_t path_len);

/** @return 1 if the request was handled, 0 if the path is not a media URL */
int lan_media_route(connection_t *c, const char *path, size_t path_len, const char *client_addr);

#endif /* __LAN_MEDIA_H__ */

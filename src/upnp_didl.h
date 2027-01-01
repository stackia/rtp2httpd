#ifndef __UPNP_DIDL_H__
#define __UPNP_DIDL_H__

#include "upnp_xml.h"

/* Live MPEG-TS over HTTP. The codecs inside are unknown, so no DLNA media
 * profile (DLNA.ORG_PN) is claimed.
 *   DLNA.ORG_OP=00     neither time nor byte seek
 *   DLNA.ORG_CI=0      not transcoded
 *   DLNA.ORG_FLAGS     sender paced, both ends of the content move, streaming
 *                      transfer mode, DLNA 1.5 */
#define UPNP_LIVE_MIME_TYPE "video/mpeg"
#define UPNP_LIVE_CONTENT_FEATURES "DLNA.ORG_OP=00;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=8D100000000000000000000000000000"
#define UPNP_LIVE_PROTOCOL_INFO "http-get:*:" UPNP_LIVE_MIME_TYPE ":" UPNP_LIVE_CONTENT_FEATURES

/* Everything a server may offer: other formats are passed on as they are */
#define UPNP_SOURCE_PROTOCOL_INFO UPNP_LIVE_PROTOCOL_INFO ",http-get:*:*:*"

/* Sent with the stream itself, along with UPNP_LIVE_MIME_TYPE */
#define UPNP_LIVE_RESPONSE_HEADERS                                                                                     \
  "transferMode.dlna.org: Streaming\r\ncontentFeatures.dlna.org: " UPNP_LIVE_CONTENT_FEATURES "\r\n"

#define DIDL_CLASS_CONTAINER "object.container.storageFolder"
#define DIDL_CLASS_LIVE_ITEM "object.item.videoItem.videoBroadcast"

/* Optional members may be NULL or empty */
typedef struct {
  const char *id;
  const char *parent_id;
  const char *ref_id; /* Optional, the item this one repeats */
  const char *title;
  const char *logo_url;       /* Optional */
  const char *channel_number; /* Optional, only written if it is a number */
  const char *mime;           /* Optional non-TS type */
  const char *url;            /* Media URL */
} didl_item_t;

typedef struct {
  const char *id;
  const char *parent_id;
  const char *title;
  unsigned int child_count;
} didl_container_t;

/** @param mime As in didl_item_t */
const char *didl_item_class(const char *mime);

/**
 * Whether a Browse filter selects an optional property.
 * @param filter "*", a comma-separated list, or NULL to select everything
 */
int didl_filter_selects(const char *filter, const char *property);

/* A document is didl_begin(), any number of objects, didl_end(). Errors stick
 * to buf, see upnp_buf_t. */
void didl_begin(upnp_buf_t *buf);
void didl_append_item(upnp_buf_t *buf, const didl_item_t *item, const char *filter);
void didl_append_container(upnp_buf_t *buf, const didl_container_t *container, const char *filter);
void didl_end(upnp_buf_t *buf);

#endif /* __UPNP_DIDL_H__ */

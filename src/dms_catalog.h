#ifndef __DMS_CATALOG_H__
#define __DMS_CATALOG_H__

#include "channel.h"
#include <stddef.h>

/* The channel index seen as a ContentDirectory tree: groups are containers below
 * the root in playlist order, followed by the channels without a group. Sources
 * of every format are listed. A channel in several groups is an object of its own
 * in each of them, so every object has exactly one parent. */

/* Prefix, ID and, below any but the first group, "-" and the group ID */
#define DMS_OBJECT_ID_SIZE (1 + CHANNEL_ID_LEN + 1 + CHANNEL_ID_LEN + 1)

typedef struct {
  char id[DMS_OBJECT_ID_SIZE];
  char parent_id[DMS_OBJECT_ID_SIZE];
  char ref_id[DMS_OBJECT_ID_SIZE]; /* The same item in its first group, empty if this is it */
  const char *title;               /* NULL for the root */
  const channel_t *channel;        /* Set for a channel and its source items */
  const channel_group_t *group;    /* The group itself or the one the channel is listed in, NULL if none */
  const char *media_id;            /* NULL for a container */
  const channel_format_t *format;  /* Of the media, NULL for MPEG-TS */
  char fallback[32];               /* Backs title for a source without a label */
  unsigned int child_count;
} dms_object_t;

/* Pointers returned through dms_object_t are valid until the next poller event */

/** @return 0 if found, -1 otherwise */
int dms_catalog_find(const char *object_id, dms_object_t *out);

/**
 * List the children of a container.
 * @param position 0 for the first child, advanced by each call
 * @return 0 on success, -1 after the last child
 */
int dms_catalog_next(const dms_object_t *parent, size_t *position, dms_object_t *out);

#endif /* __DMS_CATALOG_H__ */

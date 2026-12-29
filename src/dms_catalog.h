#ifndef __DMS_CATALOG_H__
#define __DMS_CATALOG_H__

#include "channel.h"
#include <stddef.h>

/* The channel index arranged as a ContentDirectory tree: groups are containers
 * below the root in playlist order, followed by the channels without a group.
 * Channels without an MPEG-TS source are left out, and every object has exactly
 * one parent. */

#define DMS_ROOT_ID "0"
#define DMS_OBJECT_ID_SIZE (CHANNEL_ID_LEN + 2)

typedef struct {
  char id[DMS_OBJECT_ID_SIZE];
  char parent_id[DMS_OBJECT_ID_SIZE];
  const char *title;        /* NULL for the root */
  const channel_t *channel; /* NULL for a container */
  size_t child_count;
} dms_object_t;

/* Pointers returned through dms_object_t are valid until the next poller event */

/** @return 0 if found, -1 otherwise */
int dms_catalog_find(const char *object_id, dms_object_t *out);

/** @return 0 on success, -1 if index is not below parent->child_count */
int dms_catalog_child(const dms_object_t *parent, size_t index, dms_object_t *out);

void dms_catalog_cleanup(void);

#endif /* __DMS_CATALOG_H__ */

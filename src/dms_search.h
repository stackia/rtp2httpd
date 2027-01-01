#ifndef __DMS_SEARCH_H__
#define __DMS_SEARCH_H__

#include "dms_catalog.h"

/* The ContentDirectory Search action: every object below a container that meets
 * the criteria, each container before its contents. */

/* Properties that criteria may refer to, as returned by GetSearchCapabilities */
#define DMS_SEARCH_CAPABILITIES "dc:title,upnp:class,@id,@parentID,@refID"

/* Name of a channel followed by that of a source, both from one playlist line */
#define DMS_SEARCH_TITLE_SIZE 4608

typedef struct {
  const char *criteria;
  dms_object_t parents[3]; /* Root, group, channel */
  size_t positions[3];
  int depth;
  char title[DMS_SEARCH_TITLE_SIZE];
} dms_search_t;

/** @param criteria Kept by reference. @return 0 on success, -1 if it is not valid */
int dms_search_init(dms_search_t *search, const dms_object_t *container, const char *criteria);

/** Find the next match. Its title may point into search until the next call.
 * @return 0 on success, -1 after the last one */
int dms_search_next(dms_search_t *search, dms_object_t *out);

#endif /* __DMS_SEARCH_H__ */

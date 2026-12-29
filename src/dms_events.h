#ifndef __DMS_EVENTS_H__
#define __DMS_EVENTS_H__

#include "connection.h"
#include <stdint.h>
#include <sys/types.h>

/* Event subscriptions (GENA) and the update ID of the media server. A device
 * may reach any worker, so both live in shared memory; worker 0 sends the
 * notifications. */

typedef enum {
  DMS_SERVICE_CONTENT_DIRECTORY,
  DMS_SERVICE_CONNECTION_MANAGER,
} dms_service_t;

/** Allocate shared memory before fork(). @return 0 on success, -1 on error */
int dms_events_init(void);

/** Handle SUBSCRIBE and UNSUBSCRIBE from a LAN client. */
void dms_events_handle_request(connection_t *c, dms_service_t service);

/** SystemUpdateID, also used for each container. */
uint32_t dms_events_update_id(void);

/** Track playlist changes and send notifications. Only acts in worker 0. */
void dms_events_tick(int64_t now);

/** Abort notifications in progress. Subscriptions survive a worker restart. */
void dms_events_worker_stop(void);

/** Drop all subscriptions, when the server is switched off. */
void dms_events_clear(void);

/** Release what a dead worker left half-written. */
void dms_events_reap_worker(pid_t pid);

#endif /* __DMS_EVENTS_H__ */

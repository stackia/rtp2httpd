#ifndef __DLNA_DMC_H__
#define __DLNA_DMC_H__

#include "connection.h"
#include "lan_media.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* DLNA Digital Media Controller: finds MediaRenderers (TVs) on the LAN and has
 * them play a live channel or catch-up programme, which they fetch from this server themselves.
 *
 * Discovery and control run in worker 0. The device table is in shared memory,
 * so that every worker can list the devices and leave a command for worker 0. */

#define DMC_MAX_DEVICES 16
#define DMC_DEVICE_ID_LEN 16
#define DMC_SOURCE_PATH_SIZE 512
#define DMC_TITLE_SIZE 256

typedef enum {
  DMC_STATE_IDLE = 0,   /* Nothing cast by this server */
  DMC_STATE_CONNECTING, /* Handing the channel over to the device */
  DMC_STATE_BUFFERING,  /* Accepted by the device, no picture yet */
  DMC_STATE_PLAYING,
  DMC_STATE_PAUSED, /* Paused at the device */
  DMC_STATE_STOPPING,
  DMC_STATE_STOPPED, /* Playback ended at the device */
  DMC_STATE_ERROR
} dmc_state_t;

typedef enum {
  DMC_ERROR_NONE = 0,
  DMC_ERROR_UNREACHABLE,     /* No connection to the device */
  DMC_ERROR_TIMEOUT,         /* The device did not answer a command */
  DMC_ERROR_REJECTED,        /* The device refused the channel or to play it */
  DMC_ERROR_FORMAT,          /* The device does not support the format */
  DMC_ERROR_PLAYBACK_FAILED, /* Accepted, but playback did not start */
  DMC_ERROR_LOST,            /* The device disappeared during playback */
  DMC_ERROR_STOP_FAILED,     /* The device may still be playing */
  DMC_ERROR_NO_LISTENER      /* This server does not listen on the device's network */
} dmc_error_t;

/* Copy of a device for display */
typedef struct {
  char id[DMC_DEVICE_ID_LEN + 1];
  char name[128];
  char model[96];
  dmc_state_t state;
  dmc_error_t error;
  int64_t elapsed_ms; /* Since start of this media range, excluding pauses */
  int upnp_error;     /* Error code reported by the device, 0 if none */
  char source_path[DMC_SOURCE_PATH_SIZE];
  char media_id[LAN_MEDIA_ID_SIZE]; /* source ID and optional catch-up range */
  char title[DMC_TITLE_SIZE];
} dmc_device_info_t;

/** Map the device table. Called by the supervisor before it forks workers. */
int dlna_dmc_init(void);

/* Worker lifecycle, all no-ops outside worker 0 */
void dlna_dmc_worker_start(void);
void dlna_dmc_reload(void);
void dlna_dmc_tick(int64_t now);
void dlna_dmc_worker_stop(void);

/** Release the table lock if a worker died holding it. */
void dlna_dmc_reap_worker(pid_t dead_pid);

/* The following may be called in any worker. Commands are carried out by worker
 * 0; the latest one for a device wins. */

/**
 * List the known devices.
 * @param searching Set to 1 while answers to a search are awaited
 * @return Number of devices
 */
int dlna_dmc_list(dmc_device_info_t devices[DMC_MAX_DEVICES], int *searching);

/** Look for devices now. Requests in quick succession share one search. */
void dlna_dmc_search(void);

/** @return 0 on success, -1 if the device is not known */
int dlna_dmc_play(const char *device_id, const char *media_id, const char *source_path, const char *title);
int dlna_dmc_stop(const char *device_id);

/** Associate an incoming stream with a pending cast, in any worker. */
void dlna_dmc_track_stream(const connection_t *c, const char *media_id);

/**
 * Serve the cast API of the web player.
 * @param path Request path without the leading slash
 * @return 1 if the request was handled, 0 otherwise
 */
int dlna_dmc_route(connection_t *c, const char *path, size_t path_len);

#endif /* __DLNA_DMC_H__ */

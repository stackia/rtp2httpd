#include "dlna_dmc.h"
#include "channel.h"
#include "configuration.h"
#include "lan.h"
#include "lan_media.h"
#include "lan_services.h"
#include "rtp2httpd.h"
#include "ssdp.h"
#include "status.h"
#include "upnp_client.h"
#include "upnp_didl.h"
#include "upnp_soap.h"
#include "upnp_url.h"
#include "upnp_xml.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <unistd.h>

#define RENDERER_TYPE_PREFIX "urn:schemas-upnp-org:device:MediaRenderer:"
#define TRANSPORT_TYPE_PREFIX "urn:schemas-upnp-org:service:AVTransport:"
#define DEVICE_NS "urn:schemas-upnp-org:device-1-0"

#define MAX_NESTED_DEVICES 8
#define MAX_DESCRIPTION_SIZE (128 * 1024)
#define MAX_SOAP_SIZE (32 * 1024)
#define DESCRIPTION_TIMEOUT_MS 5000
/* Some devices open the stream before they answer SetAVTransportURI */
#define ACTION_TIMEOUT_MS 10000
#define POLL_TIMEOUT_MS 5000
#define POSITION_TIMEOUT_MS 1000

#define SEARCH_MIN_INTERVAL_MS 3000
#define SEARCH_WINDOW_MS 4000 /* Devices that did not answer by then are gone */
#define MIN_MAX_AGE_SEC 60
#define MAX_MAX_AGE_SEC 3600
#define DESCRIPTION_REFRESH_MS (5 * 60 * 1000)
#define DESCRIPTION_RETRY_MS 10000
#define MAX_PENDING_DESCRIPTIONS 8
#define FINISHED_STATE_KEEP_MS 30000

#define POLL_STARTING_MS 1000
#define POLL_PLAYING_MS 4000
#define START_TIMEOUT_MS 30000
/* Devices may still report the old state right after Play */
#define START_GRACE_MS 8000
#define PLAY_RETRY_MS 500
#define MAX_PLAY_RETRIES 6
#define MAX_POLL_FAILURES 3

typedef enum { COMMAND_NONE = 0, COMMAND_PLAY, COMMAND_STOP } dmc_command_t;

typedef struct {
  int used;
  dmc_device_info_t info;

  /* Written by worker 0 */
  char udn[128];
  char location[512];
  char service_type[64];
  upnp_url_t control_url;
  int64_t seen_at;
  int64_t expires_at;
  int64_t described_at;
  int64_t state_changed_at;

  /* Latest command. The sequence tells worker 0 about a new one. */
  uint32_t command_seq;
  dmc_command_t command;
  int stream_index;
  uint32_t stream_generation; /* Zero until the renderer opens the selected source */
} dmc_device_t;

typedef struct {
  _Atomic uint32_t lock_pid;
  /* 64-bit atomics are not available everywhere, so the table lock covers all
   * members but this one */
  _Atomic uint32_t search_requested;
  int64_t searched_at; /* 0 if never */
  dmc_device_t devices[DMC_MAX_DEVICES];
} dmc_shared_t;

typedef enum {
  STEP_NONE = 0,
  STEP_HALT, /* Stop whatever the device plays before handing over a channel */
  STEP_SET_URI,
  STEP_PLAY,
  STEP_MONITOR,
  STEP_POSITION, /* Optional clock correction for catch-up */
  STEP_STOP,
} dmc_step_t;

/* Control state of a device, private to worker 0 */
typedef struct {
  uint32_t handled_seq;
  dmc_step_t step;
  upnp_request_t *request;
  int64_t next_at; /* When to run the step, 0 if it waits for a response */
  int64_t started_at;
  struct in_addr local_addr;
  int without_metadata;
  int retries;
  int failures;
  int unconfirmed_start;
  int has_played;
  int stopped_polls;
  int position_unavailable;
  int64_t last_position;
} dmc_control_t;

/* A description being fetched, or recently fetched without success */
typedef struct {
  char udn[128];
  char location[512];
  int max_age;
  upnp_request_t *request;
  int64_t retry_at;
} dmc_description_t;

static dmc_shared_t *shared = NULL;
static dmc_control_t controls[DMC_MAX_DEVICES];
static dmc_description_t descriptions[MAX_PENDING_DESCRIPTIONS];
static int running = 0;

static int is_owner(void) { return shared && worker_id == LAN_OWNER_WORKER_ID; }

/* Held only for copying, so waiting is short. The value is the holder's PID,
 * which lets the supervisor release the lock of a dead worker. */
static void lock_table(void) {
  uint32_t expected = 0;
  while (!atomic_compare_exchange_weak_explicit(&shared->lock_pid, &expected, (uint32_t)getpid(), memory_order_acquire,
                                                memory_order_relaxed)) {
    expected = 0;
    usleep(100);
  }
}

static void unlock_table(void) { atomic_store_explicit(&shared->lock_pid, 0, memory_order_release); }

void dlna_dmc_reap_worker(pid_t dead_pid) {
  uint32_t expected = (uint32_t)dead_pid;
  if (shared)
    atomic_compare_exchange_strong(&shared->lock_pid, &expected, 0);
}

int dlna_dmc_init(void) {
  void *mapping = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) {
    logger(LOG_ERROR, "DMC: Failed to map the device table: %s", strerror(errno));
    return -1;
  }
  shared = mapping;
  return 0;
}

/* Copy device-supplied text on one line, cut at a character boundary */
static void copy_text(char *out, size_t size, const char *text) {
  size_t len = strlen(text);

  if (len >= size) {
    len = size - 1;
    while (len > 0 && ((unsigned char)text[len] & 0xC0) == 0x80)
      len--;
  }
  for (size_t i = 0; i < len; i++)
    out[i] = (unsigned char)text[i] < ' ' || text[i] == 0x7f ? ' ' : text[i];
  out[len] = '\0';
}

static int state_is_active(dmc_state_t state) { return state >= DMC_STATE_CONNECTING && state <= DMC_STATE_STOPPING; }

/* ── Shared interface ──────────────────────────────────────────────── */

/* Under the table lock. Renderers that omit RelTime still get a shared
 * playback clock, including across page reloads and worker changes. */
static int64_t elapsed_ms(const dmc_device_t *device, int64_t now) {
  return device->info.elapsed_ms + (device->info.state == DMC_STATE_PLAYING ? now - device->state_changed_at : 0);
}

int dlna_dmc_list(dmc_device_info_t devices[DMC_MAX_DEVICES], int *searching) {
  int count = 0;

  lock_table();
  *searching = atomic_load(&shared->search_requested) != 0 ||
               (shared->searched_at != 0 && get_time_ms() - shared->searched_at < SEARCH_WINDOW_MS);
  for (int i = 0; i < DMC_MAX_DEVICES; i++) {
    const dmc_device_t *device = &shared->devices[i];
    if (device->used) {
      devices[count] = device->info;
      devices[count++].elapsed_ms = elapsed_ms(device, get_time_ms());
    }
  }
  unlock_table();
  return count;
}

void dlna_dmc_search(void) { atomic_store(&shared->search_requested, 1); }

/* Leave a command for worker 0. The state changes right away, so that a client
 * never sees the previous session after its request was accepted. */
static int post_command(const char *device_id, dmc_command_t command, const char *media_id, const char *source_path,
                        const char *title) {
  int found = 0;

  lock_table();
  for (int i = 0; i < DMC_MAX_DEVICES && !found; i++) {
    dmc_device_t *device = &shared->devices[i];
    if (!device->used || strcmp(device->info.id, device_id) != 0)
      continue;
    found = 1;
    device->command = command;
    device->command_seq++;
    device->stream_generation = 0;
    int64_t now = get_time_ms();
    device->info.elapsed_ms = command == COMMAND_PLAY ? 0 : elapsed_ms(device, now);
    device->state_changed_at = now;
    device->info.state = command == COMMAND_PLAY ? DMC_STATE_CONNECTING : DMC_STATE_STOPPING;
    device->info.error = DMC_ERROR_NONE;
    device->info.upnp_error = 0;
    if (command == COMMAND_PLAY) {
      snprintf(device->info.media_id, sizeof(device->info.media_id), "%s", media_id);
      snprintf(device->info.source_path, sizeof(device->info.source_path), "%s", source_path);
      copy_text(device->info.title, sizeof(device->info.title), title);
    }
  }
  unlock_table();
  return found ? 0 : -1;
}

int dlna_dmc_play(const char *device_id, const char *media_id, const char *source_path, const char *title) {
  return post_command(device_id, COMMAND_PLAY, media_id, source_path, title);
}

int dlna_dmc_stop(const char *device_id) { return post_command(device_id, COMMAND_STOP, NULL, NULL, NULL); }

void dlna_dmc_track_stream(const connection_t *c, const char *media_id) {
  struct sockaddr_in peer;

  if (!shared || c->client_addr.ss_family != AF_INET || c->status_index < 0)
    return;
  memcpy(&peer, &c->client_addr, sizeof(peer));
  lock_table();
  for (int i = 0; i < DMC_MAX_DEVICES; i++) {
    dmc_device_t *device = &shared->devices[i];
    if (device->used && device->command == COMMAND_PLAY && state_is_active(device->info.state) &&
        device->control_url.addr.sin_addr.s_addr == peer.sin_addr.s_addr &&
        strcmp(device->info.media_id, media_id) == 0) {
      device->stream_index = c->status_index;
      device->stream_generation = atomic_load(&status_shared->clients[c->status_index].generation);
    }
  }
  unlock_table();
}

static int renderer_receiving(int index) {
  const dmc_device_t *device = &shared->devices[index];
  lock_table();
  int slot = device->stream_index;
  uint32_t generation = device->stream_generation;
  unlock_table();
  return status_client_transferring(slot, generation);
}

/* ── Control ───────────────────────────────────────────────────────── */

/* Publish a state unless a newer command has already replaced it */
static void set_state(int index, dmc_state_t state, dmc_error_t error, int upnp_error) {
  dmc_device_t *device = &shared->devices[index];

  lock_table();
  if (device->command_seq == controls[index].handled_seq) {
    if (device->info.state != state) {
      int64_t now = get_time_ms();
      device->info.elapsed_ms = state == DMC_STATE_IDLE ? 0 : elapsed_ms(device, now);
      device->state_changed_at = now;
    }
    device->info.state = state;
    device->info.error = error;
    device->info.upnp_error = upnp_error;
    if (state == DMC_STATE_IDLE)
      device->info.media_id[0] = device->info.source_path[0] = device->info.title[0] = '\0';
  }
  unlock_table();
}

static void go_to(int index, dmc_step_t step, int64_t delay_ms) {
  controls[index].step = step;
  controls[index].next_at = step == STEP_NONE ? 0 : get_time_ms() + delay_ms;
}

static void fail(int index, dmc_error_t error, int upnp_error) {
  logger(LOG_WARN, "DMC: Casting to \"%s\" failed (reason %d, UPnP error %d)", shared->devices[index].info.name,
         (int)error, upnp_error);
  set_state(index, DMC_STATE_ERROR, error, upnp_error);
  go_to(index, STEP_NONE, 0);
}

/* Give up on playback that did not start. The device is told to stop, or it
 * could start playing later, when the viewer has moved on. */
static void fail_start(int index, dmc_error_t error, int upnp_error) {
  fail(index, error, upnp_error);
  go_to(index, STEP_HALT, 0);
}

static dmc_error_t transport_error(upnp_result_t result) {
  return result == UPNP_RESULT_CONNECT_FAILED ? DMC_ERROR_UNREACHABLE : DMC_ERROR_TIMEOUT;
}

static dmc_error_t fault_error(int upnp_error) {
  /* Format not supported for playback, illegal MIME type */
  return upnp_error == 704 || upnp_error == 714 ? DMC_ERROR_FORMAT : DMC_ERROR_REJECTED;
}

static void begin_command(int index) {
  dmc_control_t *control = &controls[index];
  dmc_device_t *device = &shared->devices[index];
  dmc_command_t command;

  lock_table();
  control->handled_seq = device->command_seq;
  command = device->command;
  unlock_table();

  control->without_metadata = 0;
  control->retries = 0;
  control->failures = 0;
  control->unconfirmed_start = 0;
  control->has_played = 0;
  control->position_unavailable = 0;
  control->last_position = 0;
  control->stopped_polls = 0;
  logger(LOG_INFO, "DMC: %s \"%s\"%s%s", command == COMMAND_PLAY ? "Casting to" : "Stopping", device->info.name,
         command == COMMAND_PLAY ? ": " : "", command == COMMAND_PLAY ? device->info.source_path : "");
  go_to(index, command == COMMAND_PLAY ? STEP_HALT : STEP_STOP, 0);
}

static void schedule_playback_poll(int index) {
  if (!controls[index].position_unavailable && strchr(shared->devices[index].info.media_id, '/'))
    go_to(index, STEP_POSITION, 0);
  else
    go_to(index, STEP_MONITOR, POLL_PLAYING_MS);
}

/* RelTime refers to the current URI, which starts at the last seek point.
 * Ignore unsupported values, zero clocks and times outside the requested range. */
static void sync_position(int index, const char *value) {
  unsigned hours, minutes, seconds;
  int used = 0;
  if (!value || sscanf(value, "%5u:%2u:%2u%n", &hours, &minutes, &seconds, &used) != 3 ||
      (value[used] &&
       (value[used] != '.' || !value[used + 1] || value[used + 1 + strspn(value + used + 1, "0123456789")])) ||
      hours > 99999 || minutes >= 60 || seconds >= 60)
    return;
  int64_t position = hours * 3600 + minutes * 60 + seconds;
  /* Some renderers return a fixed clock while the video keeps moving. */
  if (!position || position == controls[index].last_position)
    return;

  dmc_device_t *device = &shared->devices[index];
  lock_table();
  const char *range = strchr(device->info.media_id, '/');
  if (device->command_seq == controls[index].handled_seq && range) {
    char *end;
    long long start = strtoll(range + 1, &end, 10);
    if (*end == '-' && position < strtoll(end + 1, NULL, 10) - start) {
      controls[index].last_position = position;
      device->info.elapsed_ms = position * 1000;
      device->state_changed_at = get_time_ms();
    }
  }
  unlock_table();
}

static void monitor_result(int index, const char *state, const char *status) {
  dmc_control_t *control = &controls[index];
  int64_t elapsed = get_time_ms() - control->started_at;

  /* Some LG renderers never finish Play and keep reporting a transition
   * while receiving media. Only infer playback for this command's stream. */
  int transitioning = strcmp(state, "TRANSITIONING") == 0 || strcmp(state, "LG_TRANSITIONING") == 0;
  int receiving = transitioning && renderer_receiving(index);
  if (strcmp(state, "PLAYING") == 0 || receiving) {
    if (receiving && !control->has_played)
      logger(LOG_INFO, "DMC: Renderer is receiving the requested stream while reporting %s", state);
    control->unconfirmed_start = receiving;
    control->has_played = 1;
    control->stopped_polls = 0;
    set_state(index, DMC_STATE_PLAYING, DMC_ERROR_NONE, 0);
    schedule_playback_poll(index);
    return;
  }

  if (strncmp(state, "PAUSED", 6) == 0) {
    control->unconfirmed_start = 0;
    control->stopped_polls = 0;
    set_state(index, DMC_STATE_PAUSED, DMC_ERROR_NONE, 0);
    schedule_playback_poll(index);
    return;
  }

  if (strcmp(state, "STOPPED") == 0 || strcmp(state, "NO_MEDIA_PRESENT") == 0 ||
      (control->unconfirmed_start && control->has_played && transitioning)) {
    if (control->has_played) {
      /* Asked twice, since a device may briefly stop while it reconnects */
      if (++control->stopped_polls >= 2) {
        logger(LOG_INFO, "DMC: \"%s\" stopped playing", shared->devices[index].info.name);
        set_state(index, DMC_STATE_STOPPED, DMC_ERROR_NONE, 0);
        go_to(index, STEP_NONE, 0);
        return;
      }
    } else if (control->unconfirmed_start) {
      fail(index, DMC_ERROR_TIMEOUT, 0);
      return;
    } else if (elapsed >= START_GRACE_MS || strcmp(status, "ERROR_OCCURRED") == 0) {
      fail_start(index, DMC_ERROR_PLAYBACK_FAILED, 0);
      return;
    }
  } else {
    control->stopped_polls = 0;
    set_state(index, DMC_STATE_BUFFERING, DMC_ERROR_NONE, 0);
    if (!control->has_played && elapsed >= START_TIMEOUT_MS) {
      if (control->unconfirmed_start)
        fail(index, DMC_ERROR_TIMEOUT, 0);
      else
        fail_start(index, DMC_ERROR_PLAYBACK_FAILED, 0);
      return;
    }
  }
  go_to(index, STEP_MONITOR, POLL_STARTING_MS);
}

static void handle_action_result(int index, const upnp_response_t *response, const soap_message_t *message) {
  dmc_control_t *control = &controls[index];
  dmc_device_t *device = &shared->devices[index];
  int failed = response->result != UPNP_RESULT_RESPONSE;
  int fault = !failed && (response->status != 200 || !message || message->is_fault);
  int upnp_error = message && message->is_fault ? message->error_code : 0;

  /* A renderer may already be playing when the HTTP reply is lost. Check
   * transport state before reporting a failure. An unsolicited Stop here
   * would tear down exactly the stream the viewer just requested. */
  if ((control->step == STEP_SET_URI || control->step == STEP_PLAY) &&
      (response->result == UPNP_RESULT_TIMEOUT || response->result == UPNP_RESULT_INVALID)) {
    logger(LOG_INFO, "DMC: %s reply from \"%s\" %s, checking transport state",
           control->step == STEP_PLAY ? "Play" : "SetAVTransportURI", device->info.name,
           response->result == UPNP_RESULT_TIMEOUT ? "timed out" : "incomplete");
    control->unconfirmed_start = 1;
    control->started_at = get_time_ms();
    if (!control->has_played)
      set_state(index, DMC_STATE_BUFFERING, DMC_ERROR_NONE, 0);
    go_to(index, STEP_MONITOR, POLL_STARTING_MS / 2);
    return;
  }

  switch (control->step) {
  case STEP_HALT:
    if (device->info.state == DMC_STATE_ERROR) {
      /* Cleaning up after a failed start, whatever the outcome */
      go_to(index, STEP_NONE, 0);
    } else if (failed) {
      fail(index, transport_error(response->result), 0);
    } else {
      /* A device that plays nothing answers with a fault */
      go_to(index, STEP_SET_URI, 0);
    }
    break;

  case STEP_SET_URI:
    if (failed) {
      fail_start(index, transport_error(response->result), 0);
    } else if (fault && !control->without_metadata) {
      /* Some devices only refuse the metadata */
      control->without_metadata = 1;
      go_to(index, STEP_SET_URI, 0);
    } else if (fault) {
      fail(index, fault_error(upnp_error), upnp_error);
    } else {
      go_to(index, STEP_PLAY, 0);
    }
    break;

  case STEP_PLAY:
    if (failed) {
      fail_start(index, transport_error(response->result), 0);
    } else if (upnp_error == 701 && control->retries < MAX_PLAY_RETRIES) {
      /* Transition not available: still loading the channel */
      control->retries++;
      go_to(index, STEP_PLAY, PLAY_RETRY_MS);
    } else if (fault) {
      fail_start(index, fault_error(upnp_error), upnp_error);
    } else {
      control->started_at = get_time_ms();
      if (!control->has_played)
        set_state(index, DMC_STATE_BUFFERING, DMC_ERROR_NONE, 0);
      go_to(index, STEP_MONITOR, POLL_STARTING_MS / 2);
    }
    break;

  case STEP_POSITION:
    if (fault || failed)
      control->position_unavailable = 1;
    else
      sync_position(index, soap_arg(message, "RelTime"));
    go_to(index, STEP_MONITOR, POLL_PLAYING_MS);
    break;

  case STEP_MONITOR: {
    const char *state = fault || failed ? NULL : soap_arg(message, "CurrentTransportState");
    const char *status = fault || failed ? NULL : soap_arg(message, "CurrentTransportStatus");

    if (state) {
      control->failures = 0;
      lock_table();
      device->seen_at = get_time_ms();
      if (device->expires_at < device->seen_at + MIN_MAX_AGE_SEC * 1000)
        device->expires_at = device->seen_at + MIN_MAX_AGE_SEC * 1000;
      unlock_table();
      monitor_result(index, state, status ? status : "");
    } else if (++control->failures < MAX_POLL_FAILURES) {
      go_to(index, STEP_MONITOR, POLL_STARTING_MS);
    } else {
      fail(index, control->unconfirmed_start && !control->has_played ? DMC_ERROR_TIMEOUT : DMC_ERROR_LOST, upnp_error);
    }
    break;
  }

  case STEP_STOP:
    /* Transition not available: nothing is playing */
    if (failed || (fault && upnp_error != 701)) {
      fail(index, response->result == UPNP_RESULT_CONNECT_FAILED ? DMC_ERROR_UNREACHABLE : DMC_ERROR_STOP_FAILED,
           upnp_error);
    } else {
      set_state(index, DMC_STATE_IDLE, DMC_ERROR_NONE, 0);
      go_to(index, STEP_NONE, 0);
    }
    break;

  case STEP_NONE:
    break;
  }
}

static void on_action_response(const upnp_response_t *response, void *user_data) {
  int index = (int)(intptr_t)user_data;
  dmc_control_t *control = &controls[index];
  soap_message_t message;
  int parsed = 0;

  control->request = NULL;
  if (response->local_addr.s_addr != 0)
    control->local_addr = response->local_addr;

  /* Superseded while it was under way; the next tick starts the new command */
  if (shared->devices[index].command_seq != control->handled_seq)
    return;

  if (response->result == UPNP_RESULT_RESPONSE)
    parsed = soap_parse(response->body, response->body_len, MAX_SOAP_SIZE, &message) == 0;
  handle_action_result(index, response, parsed ? &message : NULL);
  if (parsed)
    soap_message_free(&message);
}

/* @return 0 if the action is under way, -1 otherwise */
static int send_action(int index, const char *action, const soap_param_t *params, int param_count) {
  dmc_control_t *control = &controls[index];
  const dmc_device_t *device = &shared->devices[index];
  char headers[256];
  upnp_buf_t body;

  snprintf(headers, sizeof(headers), "Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPACTION: \"%s#%s\"\r\n",
           device->service_type, action);
  upnp_buf_init(&body, MAX_SOAP_SIZE);
  if (soap_build_request(&body, device->service_type, action, params, param_count) == 0) {
    upnp_request_params_t request = {
        .method = "POST",
        .addr = device->control_url.addr,
        .path = device->control_url.path,
        .headers = headers,
        .body = body.data,
        .max_body = MAX_SOAP_SIZE,
        .timeout_ms = control->step == STEP_POSITION  ? POSITION_TIMEOUT_MS
                      : control->step == STEP_MONITOR ? POLL_TIMEOUT_MS
                                                      : ACTION_TIMEOUT_MS,
    };
    control->request = upnp_request_start(&request, on_action_response, (void *)(intptr_t)index);
  }
  upnp_buf_free(&body);
  return control->request ? 0 : -1;
}

/* @return 0 if the action is under way, -1 otherwise */
static int send_set_uri(int index) {
  dmc_control_t *control = &controls[index];
  const dmc_device_t *device = &shared->devices[index];
  char base_url[512];
  char url[LAN_MEDIA_URL_SIZE];
  upnp_buf_t metadata;
  int result = -1;

  if (lan_build_base_url(control->local_addr, base_url, sizeof(base_url)) != 0 ||
      lan_media_build_url(base_url, device->info.media_id, url, sizeof(url)) != 0) {
    fail(index, DMC_ERROR_NO_LISTENER, 0);
    return 0;
  }

  upnp_buf_init(&metadata, MAX_SOAP_SIZE / 4);
  if (!control->without_metadata) {
    didl_item_t item = {.id = device->info.media_id, .parent_id = "0", .title = device->info.title, .url = url};
    didl_begin(&metadata);
    didl_append_item(&metadata, &item, NULL);
    didl_end(&metadata);
  }
  if (!metadata.failed) {
    const soap_param_t params[] = {
        {"InstanceID", "0"}, {"CurrentURI", url}, {"CurrentURIMetaData", metadata.data ? metadata.data : ""}};
    result = send_action(index, "SetAVTransportURI", params, ARRAY_SIZE(params));
  }
  upnp_buf_free(&metadata);
  return result;
}

static void run_step(int index) {
  static const soap_param_t params[] = {{"InstanceID", "0"}, {"Speed", "1"}};
  dmc_control_t *control = &controls[index];
  int result = 0;

  control->next_at = 0;
  switch (control->step) {
  case STEP_HALT:
  case STEP_STOP:
    result = send_action(index, "Stop", params, 1);
    break;
  case STEP_SET_URI:
    result = send_set_uri(index);
    break;
  case STEP_PLAY:
    result = send_action(index, "Play", params, 2);
    break;
  case STEP_POSITION:
    result = send_action(index, "GetPositionInfo", params, 1);
    break;
  case STEP_MONITOR:
    result = send_action(index, "GetTransportInfo", params, 1);
    break;
  case STEP_NONE:
    break;
  }

  if (result < 0) {
    static const upnp_response_t unreachable = {.result = UPNP_RESULT_CONNECT_FAILED, .body = ""};
    handle_action_result(index, &unreachable, NULL);
  }
}

/* ── Discovery ─────────────────────────────────────────────────────── */

static int find_device(const char *udn) {
  for (int i = 0; i < DMC_MAX_DEVICES; i++) {
    if (shared->devices[i].used && strcmp(shared->devices[i].udn, udn) == 0)
      return i;
  }
  return -1;
}

static void remove_device(int index) {
  logger(LOG_INFO, "DMC: Device \"%s\" is gone", shared->devices[index].info.name);
  upnp_request_cancel(controls[index].request);
  memset(&controls[index], 0, sizeof(controls[index]));
  lock_table();
  memset(&shared->devices[index], 0, sizeof(shared->devices[index]));
  unlock_table();
}

static void refresh_device(int index, int max_age) {
  int64_t now = get_time_ms();

  max_age = max_age < MIN_MAX_AGE_SEC ? MIN_MAX_AGE_SEC : max_age > MAX_MAX_AGE_SEC ? MAX_MAX_AGE_SEC : max_age;
  lock_table();
  shared->devices[index].seen_at = now;
  shared->devices[index].expires_at = now + (int64_t)max_age * 1000;
  unlock_table();
}

/* The parts of a <device> element that matter here */
typedef struct {
  char type[128];
  char udn[128];
  char name[256];
  char model[256];
  char service_type[64];
  char control_url[512];
} renderer_t;

/* Text that does not fit is no reason to give up on the document */
static void read_text(xml_reader_t *reader, char *out, size_t size) {
  upnp_buf_t text;

  upnp_buf_init(&text, 2048);
  if (xml_reader_text(reader, &text) == 0 && text.data) {
    const char *start = text.data + strspn(text.data, " \t\r\n");
    size_t len = strlen(start);
    while (len > 0 && strchr(" \t\r\n", start[len - 1]))
      len--;
    text.data[(size_t)(start - text.data) + len] = '\0';
    copy_text(out, size, start);
  }
  upnp_buf_free(&text);
}

static void read_service(xml_reader_t *reader, renderer_t *device) {
  char type[64] = "";
  char control_url[512] = "";

  for (;;) {
    xml_token_t token = xml_reader_next(reader);
    if (token == XML_TOKEN_ERROR || token == XML_TOKEN_EOF ||
        (token == XML_TOKEN_END && xml_reader_is(reader, DEVICE_NS, "service")))
      break;
    if (token != XML_TOKEN_START)
      continue;
    if (xml_reader_is(reader, DEVICE_NS, "serviceType"))
      read_text(reader, type, sizeof(type));
    else if (xml_reader_is(reader, DEVICE_NS, "controlURL"))
      read_text(reader, control_url, sizeof(control_url));
  }

  if (strncmp(type, TRANSPORT_TYPE_PREFIX, strlen(TRANSPORT_TYPE_PREFIX)) == 0 && !device->control_url[0]) {
    snprintf(device->service_type, sizeof(device->service_type), "%s", type);
    snprintf(device->control_url, sizeof(device->control_url), "%s", control_url);
  }
}

/* Find the MediaRenderer with the given UDN, which may be an embedded device,
 * or else the first one.
 * @return 0 if one that can be controlled was found, -1 otherwise */
static int parse_description(const char *data, size_t len, const char *udn, renderer_t *renderer, char *url_base,
                             size_t url_base_size) {
  renderer_t *stack = calloc(MAX_NESTED_DEVICES, sizeof(*stack));
  xml_reader_t reader;
  int depth = 0;
  int found = 0;
  xml_token_t token;

  if (!stack)
    return -1;

  xml_reader_init(&reader, data, len);
  while ((token = xml_reader_next(&reader)) != XML_TOKEN_EOF && token != XML_TOKEN_ERROR) {
    renderer_t *device = depth > 0 ? &stack[depth - 1] : NULL;

    if (token == XML_TOKEN_END && device && xml_reader_is(&reader, DEVICE_NS, "device")) {
      int matches = strcmp(device->udn, udn) == 0;
      if (strncmp(device->type, RENDERER_TYPE_PREFIX, strlen(RENDERER_TYPE_PREFIX)) == 0 && device->control_url[0] &&
          (matches || !found)) {
        *renderer = *device;
        found = 1;
        if (matches)
          break;
      }
      depth--;
      continue;
    }
    if (token != XML_TOKEN_START)
      continue;

    if (xml_reader_is(&reader, DEVICE_NS, "device")) {
      if (depth == MAX_NESTED_DEVICES)
        break;
      memset(&stack[depth++], 0, sizeof(*stack));
    } else if (!device) {
      if (xml_reader_is(&reader, DEVICE_NS, "URLBase"))
        read_text(&reader, url_base, url_base_size);
    } else if (xml_reader_is(&reader, DEVICE_NS, "deviceType")) {
      read_text(&reader, device->type, sizeof(device->type));
    } else if (xml_reader_is(&reader, DEVICE_NS, "UDN")) {
      read_text(&reader, device->udn, sizeof(device->udn));
    } else if (xml_reader_is(&reader, DEVICE_NS, "friendlyName")) {
      read_text(&reader, device->name, sizeof(device->name));
    } else if (xml_reader_is(&reader, DEVICE_NS, "modelName")) {
      read_text(&reader, device->model, sizeof(device->model));
    } else if (xml_reader_is(&reader, DEVICE_NS, "service")) {
      read_service(&reader, device);
    }
  }
  free(stack);
  return found ? 0 : -1;
}

/* Resolve the control URL. It has to stay on the host the device was
 * discovered at, so a description cannot direct requests elsewhere. */
static int resolve_control_url(const char *location, const char *url_base, const char *control_url, upnp_url_t *out) {
  upnp_url_t base;
  in_addr_t host;

  if (upnp_url_parse(location, &base) != 0)
    return -1;
  host = base.addr.sin_addr.s_addr;
  if (url_base[0] && upnp_url_resolve(&base, url_base, &base) != 0)
    return -1;
  return upnp_url_resolve(&base, control_url, out) == 0 && out->addr.sin_addr.s_addr == host ? 0 : -1;
}

static int add_device(const dmc_description_t *description, const char *data, size_t len) {
  renderer_t renderer;
  char url_base[512] = "";
  upnp_url_t control_url;
  int index = find_device(description->udn);
  int is_new = index < 0;
  dmc_device_t *device;

  if (parse_description(data, len, description->udn, &renderer, url_base, sizeof(url_base)) != 0) {
    logger(LOG_INFO, "DMC: No usable MediaRenderer in %s", description->location);
    return -1;
  }
  if (resolve_control_url(description->location, url_base, renderer.control_url, &control_url) != 0) {
    logger(LOG_WARN, "DMC: Ignoring %s, its control URL is not on the same host", description->location);
    return -1;
  }

  for (int i = 0; i < DMC_MAX_DEVICES && index < 0; i++) {
    if (!shared->devices[i].used)
      index = i;
  }
  if (index < 0) {
    logger(LOG_WARN, "DMC: Ignoring %s, already %d devices known", description->location, DMC_MAX_DEVICES);
    return 0;
  }

  device = &shared->devices[index];
  lock_table();
  if (is_new) {
    MD5Context md5;
    char hex[33];

    memset(device, 0, sizeof(*device));
    md5Init(&md5);
    md5Update(&md5, (uint8_t *)(uintptr_t)description->udn, strlen(description->udn));
    md5Finalize(&md5);
    md5_to_hex(md5.digest, hex);
    snprintf(device->info.id, sizeof(device->info.id), "%.*s", DMC_DEVICE_ID_LEN, hex);
    snprintf(device->udn, sizeof(device->udn), "%s", description->udn);
    device->used = 1;
  }
  copy_text(device->info.name, sizeof(device->info.name), renderer.name[0] ? renderer.name : "MediaRenderer");
  copy_text(device->info.model, sizeof(device->info.model), renderer.model);
  snprintf(device->location, sizeof(device->location), "%s", description->location);
  snprintf(device->service_type, sizeof(device->service_type), "%s", renderer.service_type);
  device->control_url = control_url;
  device->described_at = get_time_ms();
  unlock_table();

  if (is_new) {
    memset(&controls[index], 0, sizeof(controls[index]));
    logger(LOG_INFO, "DMC: Found \"%s\" at %s", device->info.name, description->location);
  }
  refresh_device(index, description->max_age);
  return 0;
}

static void on_description_response(const upnp_response_t *response, void *user_data) {
  dmc_description_t *description = user_data;
  int result = -1;

  description->request = NULL;
  if (response->result == UPNP_RESULT_RESPONSE && response->status == 200)
    result = add_device(description, response->body, response->body_len);
  else
    logger(LOG_INFO, "DMC: Failed to fetch %s (result %d, status %d)", description->location, (int)response->result,
           response->status);

  if (result == 0)
    memset(description, 0, sizeof(*description));
  else
    description->retry_at = get_time_ms() + DESCRIPTION_RETRY_MS;
}

static void fetch_description(const char *udn, const char *location, int max_age) {
  int64_t now = get_time_ms();
  dmc_description_t *slot = NULL;
  upnp_url_t url;

  for (size_t i = 0; i < ARRAY_SIZE(descriptions); i++) {
    dmc_description_t *entry = &descriptions[i];
    if (strcmp(entry->udn, udn) == 0 && (entry->request || now < entry->retry_at))
      return;
    if (!entry->request && (!slot || entry->retry_at < slot->retry_at))
      slot = entry;
  }
  if (!slot || strlen(location) >= sizeof(slot->location) || upnp_url_parse(location, &url) != 0)
    return;

  memset(slot, 0, sizeof(*slot));
  snprintf(slot->udn, sizeof(slot->udn), "%s", udn);
  snprintf(slot->location, sizeof(slot->location), "%s", location);
  slot->max_age = max_age;

  upnp_request_params_t request = {
      .method = "GET",
      .addr = url.addr,
      .path = url.path,
      .max_body = MAX_DESCRIPTION_SIZE,
      .timeout_ms = DESCRIPTION_TIMEOUT_MS,
  };
  slot->request = upnp_request_start(&request, on_description_response, slot);
  if (!slot->request)
    slot->retry_at = now + DESCRIPTION_RETRY_MS;
}

static void on_ssdp_message(const ssdp_message_t *message, void *user_data) {
  const char *type = message->target;
  char udn[128];
  size_t udn_len;
  int index;

  (void)user_data;
  if (!running || !type || strncmp(type, RENDERER_TYPE_PREFIX, strlen(RENDERER_TYPE_PREFIX)) != 0)
    return;

  /* uuid:...::urn:schemas-upnp-org:device:MediaRenderer:1 */
  udn_len = message->usn ? strcspn(message->usn, ":") : 0;
  if (udn_len != 4 || strncasecmp(message->usn, "uuid", 4) != 0)
    return;
  udn_len = strstr(message->usn, "::") ? (size_t)(strstr(message->usn, "::") - message->usn) : strlen(message->usn);
  if (udn_len >= sizeof(udn))
    return;
  memcpy(udn, message->usn, udn_len);
  udn[udn_len] = '\0';
  index = find_device(udn);

  if (message->kind == SSDP_MESSAGE_BYEBYE) {
    if (index >= 0) {
      /* A session decides for itself whether the device is gone */
      lock_table();
      shared->devices[index].expires_at = 0;
      unlock_table();
      if (controls[index].step == STEP_MONITOR && !controls[index].request)
        go_to(index, STEP_MONITOR, 0);
    }
    return;
  }

  /* ssdp.c has checked that the location is on the host that sent this */
  if (!message->location)
    return;

  if (index >= 0) {
    const dmc_device_t *device = &shared->devices[index];
    int same_location = strcmp(device->location, message->location) == 0;
    int64_t now = get_time_ms();

    /* A device with several addresses announces all of them. Stay with the
     * first one for as long as it is announced. */
    if (!same_location && device->control_url.addr.sin_addr.s_addr != message->from.sin_addr.s_addr &&
        now - device->seen_at < MIN_MAX_AGE_SEC * 1000)
      return;
    if (same_location) {
      refresh_device(index, message->max_age);
      if (now - device->described_at < DESCRIPTION_REFRESH_MS)
        return;
    }
  }
  fetch_description(udn, message->location, message->max_age);
}

static void expire_devices(int64_t now) {
  int64_t searched_at = shared->searched_at;

  for (int i = 0; i < DMC_MAX_DEVICES; i++) {
    const dmc_device_t *device = &shared->devices[i];
    int silent = searched_at != 0 && now - searched_at >= SEARCH_WINDOW_MS && device->seen_at < searched_at;

    if (!device->used || state_is_active(device->info.state) || (now < device->expires_at && !silent))
      continue;
    /* Leave the result of a session on display for a moment */
    if (device->info.state != DMC_STATE_IDLE && now - device->state_changed_at < FINISHED_STATE_KEEP_MS)
      continue;
    remove_device(i);
  }
}

/* ── Lifecycle ─────────────────────────────────────────────────────── */

static void stop_requests(void) {
  for (int i = 0; i < DMC_MAX_DEVICES; i++) {
    upnp_request_cancel(controls[i].request);
    memset(&controls[i], 0, sizeof(controls[i]));
  }
  for (size_t i = 0; i < ARRAY_SIZE(descriptions); i++) {
    upnp_request_cancel(descriptions[i].request);
    memset(&descriptions[i], 0, sizeof(descriptions[i]));
  }
}

static void start(void) {
  running = 1;
  ssdp_add_listener(on_ssdp_message, NULL);
  dlna_dmc_search();

  /* Pick up the sessions of a predecessor that exited: follow what is playing
   * and repeat a command that was under way. */
  for (int i = 0; i < DMC_MAX_DEVICES; i++) {
    dmc_device_t *device = &shared->devices[i];
    dmc_state_t state = device->info.state;

    if (!device->used)
      continue;
    if (state == DMC_STATE_PLAYING || state == DMC_STATE_PAUSED) {
      controls[i].handled_seq = device->command_seq;
      controls[i].has_played = 1;
      go_to(i, STEP_MONITOR, 0);
    } else {
      controls[i].handled_seq = device->command_seq - (state_is_active(state) ? 1 : 0);
    }
  }
}

static void stop(void) {
  running = 0;
  ssdp_remove_listener(on_ssdp_message, NULL);
  stop_requests();
}

void dlna_dmc_worker_start(void) {
  if (!is_owner())
    return;
  if (config.dlna_dmc)
    start();
}

void dlna_dmc_worker_stop(void) {
  if (is_owner())
    stop();
}

void dlna_dmc_reload(void) {
  if (!is_owner())
    return;

  if (running && !config.dlna_dmc) {
    stop();
    lock_table();
    memset(shared->devices, 0, sizeof(shared->devices));
    unlock_table();
    return;
  }
  if (!running && config.dlna_dmc) {
    start();
    return;
  }
  if (running) {
    /* The selected interfaces may have changed */
    for (int i = 0; i < DMC_MAX_DEVICES; i++) {
      if (shared->devices[i].used && lan_find_interface(shared->devices[i].control_url.addr.sin_addr, NULL) != 0)
        remove_device(i);
    }
    ssdp_add_listener(on_ssdp_message, NULL); /* Has it look at the interfaces again */
    dlna_dmc_search();
  }
}

void dlna_dmc_tick(int64_t now) {
  if (!is_owner() || !running)
    return;

  if (atomic_load(&shared->search_requested) &&
      (shared->searched_at == 0 || now - shared->searched_at >= SEARCH_MIN_INTERVAL_MS)) {
    lock_table();
    shared->searched_at = now;
    atomic_store(&shared->search_requested, 0);
    unlock_table();
    ssdp_search(SSDP_TARGET_MEDIA_RENDERER);
  }
  expire_devices(now);

  for (int i = 0; i < DMC_MAX_DEVICES; i++) {
    dmc_control_t *control = &controls[i];
    if (!shared->devices[i].used)
      continue;
    if (shared->devices[i].command_seq != control->handled_seq) {
      /* A seek, channel change or Stop must not wait for a stale SOAP reply. */
      upnp_request_cancel(control->request);
      control->request = NULL;
      begin_command(i);
    }
    if (control->request) {
      /* LG can start streaming without ever answering Play. Leave the request
       * open for a late reply but publish playback as soon as data is flowing. */
      if (control->step == STEP_PLAY && !control->has_played && renderer_receiving(i)) {
        control->has_played = 1;
        control->unconfirmed_start = 1;
        set_state(i, DMC_STATE_PLAYING, DMC_ERROR_NONE, 0);
      }
      continue;
    }
    if (control->next_at != 0 && now >= control->next_at)
      run_step(i);
  }
}

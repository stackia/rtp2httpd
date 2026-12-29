#include "dms_events.h"
#include "channel.h"
#include "configuration.h"
#include "lan.h"
#include "lan_services.h"
#include "rtp2httpd.h"
#include "ssdp.h"
#include "upnp_client.h"
#include "upnp_didl.h"
#include "upnp_url.h"
#include "upnp_xml.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include <errno.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_SUBSCRIPTIONS 32
#define MAX_SUBSCRIPTIONS_PER_PEER 8
#define SID_SIZE 48
#define MIN_TIMEOUT_SEC 60
#define MAX_TIMEOUT_SEC 1800
#define NOTIFY_TIMEOUT_MS 5000
#define MAX_NOTIFY_RESPONSE 4096
/* A subscriber that keeps failing is gone */
#define MAX_NOTIFY_FAILURES 3
/* Lets the response to SUBSCRIBE arrive before the first event */
#define FIRST_EVENT_DELAY_MS 100
/* The playlist must be stable this long before a change is announced */
#define UPDATE_SETTLE_MS 2000

/* Slot states besides the PID of the worker that is filling the slot */
#define SLOT_FREE 0u
#define SLOT_ACTIVE UINT32_MAX

/* Only 32-bit atomics: several embedded targets have no others */
typedef struct {
  _Atomic uint32_t state;
  _Atomic uint32_t expires_at;         /* Seconds, monotonic */
  _Atomic uint32_t next_sequence;      /* 0 until the initial event was sent */
  _Atomic uint32_t notified_update_id; /* Last one sent to a ContentDirectory subscriber */
  /* Constant while the slot is active */
  uint32_t created_at; /* Milliseconds, truncated */
  dms_service_t service;
  upnp_url_t callback;
  char sid[SID_SIZE];
} subscription_t;

typedef struct {
  _Atomic uint32_t update_id;
  _Atomic uint32_t revision; /* channel_index_revision() that update_id stands for */
  _Atomic uint32_t has_revision;
  subscription_t subscriptions[MAX_SUBSCRIPTIONS];
} shared_t;

/* Delivery state of worker 0, by slot */
typedef struct {
  upnp_request_t *request; /* In progress, NULL if idle */
  char sid[SID_SIZE];      /* Whom failures belongs to */
  int failures;
} delivery_t;

static shared_t *shared = NULL;
static delivery_t deliveries[MAX_SUBSCRIPTIONS];
static uint32_t candidate_revision;
static int64_t candidate_since = 0;

int dms_events_init(void) {
  void *memory;

  if (shared)
    return 0;
  memory = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (memory == MAP_FAILED) {
    logger(LOG_ERROR, "DMS: Failed to allocate shared memory: %s", strerror(errno));
    return -1;
  }
  shared = memory;
  /* Differs from the previous run, whose content devices may have cached */
  atomic_init(&shared->update_id, (uint32_t)(get_realtime_ms() / 1000));
  return 0;
}

uint32_t dms_events_update_id(void) { return atomic_load(&shared->update_id); }

static uint32_t now_seconds(void) { return (uint32_t)(get_time_ms() / 1000); }

static int is_expired(const subscription_t *subscription) {
  return (int32_t)(now_seconds() - atomic_load(&subscription->expires_at)) >= 0;
}

/* ── Subscribing ───────────────────────────────────────────────────── */

static void create_sid(char out[SID_SIZE]) {
  static uint32_t counter = 0;
  struct {
    int64_t time;
    pid_t pid;
    uint32_t counter;
  } unique;
  const uint8_t *d;
  MD5Context ctx;
  size_t secret_len;
  const uint8_t *secret = lan_secret(&secret_len);

  memset(&unique, 0, sizeof(unique));
  unique.time = get_realtime_ms();
  unique.pid = getpid();
  unique.counter = counter++;

  md5Init(&ctx);
  if (secret)
    md5Update(&ctx, (uint8_t *)(uintptr_t)secret, secret_len);
  md5Update(&ctx, (uint8_t *)&unique, sizeof(unique));
  md5Finalize(&ctx);
  d = ctx.digest;
  snprintf(out, SID_SIZE, "uuid:%02x%02x%02x%02x-%02x%02x-4%01x%02x-a%01x%02x-%02x%02x%02x%02x%02x%02x", d[0], d[1],
           d[2], d[3], d[4], d[5], d[6] & 0xF, d[7], d[8] & 0xF, d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
}

static uint32_t requested_timeout(const http_request_t *req) {
  char value[64];
  long seconds;

  if (http_request_get_header(req, "TIMEOUT", value, sizeof(value)) != 0 || strncasecmp(value, "Second-", 7) != 0)
    return MAX_TIMEOUT_SEC;
  seconds = strtol(value + 7, NULL, 10);
  /* "Second-infinite" gives 0 */
  if (seconds <= 0 || seconds > MAX_TIMEOUT_SEC)
    return MAX_TIMEOUT_SEC;
  return seconds < MIN_TIMEOUT_SEC ? MIN_TIMEOUT_SEC : (uint32_t)seconds;
}

/* Pick the first usable URL of "<url><url>...". It has to belong to the
 * subscriber itself: a foreign callback would turn this server into a tool for
 * sending requests to third parties. */
static int parse_callback(const char *value, struct in_addr peer, upnp_url_t *out) {
  while ((value = strchr(value, '<')) != NULL) {
    char url[UPNP_URL_SIZE];
    size_t len = strcspn(++value, ">");

    if (value[len] == '>' && len < sizeof(url)) {
      memcpy(url, value, len);
      url[len] = '\0';
      if (upnp_url_parse(url, out) == 0 && out->addr.sin_addr.s_addr == peer.s_addr)
        return 0;
    }
    value += len;
  }
  return -1;
}

static void send_status(connection_t *c, http_status_t status, const char *headers) {
  char extra[512];

  snprintf(extra, sizeof(extra), "Content-Length: 0\r\nSERVER: %s\r\n%s", ssdp_server_name(), headers ? headers : "");
  send_http_headers(c, status, NULL, extra);
  connection_queue_output_and_flush(c, NULL, 0);
}

static void send_subscribed(connection_t *c, const char *sid, uint32_t timeout) {
  char headers[128];

  snprintf(headers, sizeof(headers), "SID: %s\r\nTIMEOUT: Second-%u\r\n", sid, (unsigned int)timeout);
  send_status(c, STATUS_200, headers);
}

static subscription_t *find_subscription(const char *sid, dms_service_t service) {
  for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
    subscription_t *entry = &shared->subscriptions[i];
    if (atomic_load(&entry->state) == SLOT_ACTIVE && entry->service == service && strcmp(entry->sid, sid) == 0 &&
        !is_expired(entry))
      return entry;
  }
  return NULL;
}

static void subscribe(connection_t *c, dms_service_t service, struct in_addr peer) {
  char value[2 * UPNP_URL_SIZE];
  upnp_url_t callback;
  uint32_t timeout = requested_timeout(c->http_req);
  int peer_count = 0;

  if (http_request_get_header(c->http_req, "NT", value, sizeof(value)) != 0 || strcmp(value, "upnp:event") != 0 ||
      http_request_get_header(c->http_req, "CALLBACK", value, sizeof(value)) != 0 ||
      parse_callback(value, peer, &callback) < 0) {
    send_status(c, STATUS_412, NULL);
    return;
  }

  for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
    const subscription_t *entry = &shared->subscriptions[i];
    if (atomic_load(&entry->state) == SLOT_ACTIVE && entry->callback.addr.sin_addr.s_addr == peer.s_addr &&
        !is_expired(entry))
      peer_count++;
  }

  for (int i = 0; i < MAX_SUBSCRIPTIONS && peer_count < MAX_SUBSCRIPTIONS_PER_PEER; i++) {
    subscription_t *entry = &shared->subscriptions[i];
    uint32_t expected = SLOT_FREE;
    char sid[SID_SIZE];

    if (!atomic_compare_exchange_strong(&entry->state, &expected, (uint32_t)getpid()))
      continue;
    create_sid(sid);
    memcpy(entry->sid, sid, sizeof(sid));
    entry->service = service;
    entry->callback = callback;
    entry->created_at = (uint32_t)get_time_ms();
    atomic_store(&entry->next_sequence, 0);
    atomic_store(&entry->notified_update_id, 0);
    atomic_store(&entry->expires_at, now_seconds() + timeout);
    atomic_store(&entry->state, SLOT_ACTIVE);
    send_subscribed(c, sid, timeout);
    return;
  }

  logger(LOG_WARN, "DMS: Too many event subscriptions, rejecting a new one");
  send_status(c, STATUS_503, NULL);
}

void dms_events_handle_request(connection_t *c, dms_service_t service) {
  char sid[SID_SIZE], other[16];
  const http_request_t *req = c->http_req;
  struct sockaddr_in peer;
  subscription_t *entry;
  int is_subscribe = strcasecmp(req->method, "SUBSCRIBE") == 0;
  int has_sid = http_request_get_header(req, "SID", sid, sizeof(sid)) == 0;

  if (!is_subscribe && strcasecmp(req->method, "UNSUBSCRIBE") != 0) {
    send_status(c, STATUS_405, "Allow: SUBSCRIBE, UNSUBSCRIBE\r\n");
    return;
  }

  memcpy(&peer, &c->client_addr, sizeof(peer));
  if (is_subscribe && !has_sid) {
    subscribe(c, service, peer.sin_addr);
    return;
  }
  if (has_sid && http_request_get_header(req, "NT", other, sizeof(other)) == 0) {
    send_status(c, STATUS_400, NULL);
    return;
  }

  entry = has_sid ? find_subscription(sid, service) : NULL;
  if (!entry) {
    send_status(c, STATUS_412, NULL);
  } else if (is_subscribe) {
    uint32_t timeout = requested_timeout(req);
    atomic_store(&entry->expires_at, now_seconds() + timeout);
    send_subscribed(c, sid, timeout);
  } else {
    uint32_t expected = SLOT_ACTIVE;
    atomic_compare_exchange_strong(&entry->state, &expected, SLOT_FREE);
    send_status(c, STATUS_200, NULL);
  }
}

/* ── Notifying ─────────────────────────────────────────────────────── */

static void release_slot(int slot) {
  uint32_t expected = SLOT_ACTIVE;
  atomic_compare_exchange_strong(&shared->subscriptions[slot].state, &expected, SLOT_FREE);
}

static void notify_done(const upnp_response_t *response, void *user_data) {
  int slot = (int)(intptr_t)user_data;
  delivery_t *delivery = &deliveries[slot];
  const subscription_t *entry = &shared->subscriptions[slot];

  delivery->request = NULL;
  if (response->result == UPNP_RESULT_RESPONSE && response->status == 200) {
    delivery->failures = 0;
    return;
  }

  logger(LOG_DEBUG, "DMS: Event delivery failed (result %d, status %d)", (int)response->result, response->status);
  /* 412 means the subscriber does not know the subscription (any more) */
  if (++delivery->failures < MAX_NOTIFY_FAILURES &&
      !(response->result == UPNP_RESULT_RESPONSE && response->status == 412))
    return;
  if (atomic_load(&entry->state) == SLOT_ACTIVE && strcmp(entry->sid, delivery->sid) == 0) {
    logger(LOG_INFO, "DMS: Dropping an event subscription that cannot be delivered");
    release_slot(slot);
  }
}

static void append_property(upnp_buf_t *buf, const char *name, const char *value) {
  upnp_buf_appendf(buf, "<e:property><%s>", name);
  upnp_buf_append_xml(buf, value);
  upnp_buf_appendf(buf, "</%s></e:property>", name);
}

static void notify(int slot, uint32_t update_id) {
  subscription_t *entry = &shared->subscriptions[slot];
  delivery_t *delivery = &deliveries[slot];
  uint32_t sequence = atomic_load(&entry->next_sequence);
  char headers[256];
  upnp_buf_t body;
  upnp_request_params_t params;

  if (strcmp(delivery->sid, entry->sid) != 0) {
    memcpy(delivery->sid, entry->sid, sizeof(delivery->sid));
    delivery->failures = 0;
  }

  upnp_buf_init(&body, 4096);
  upnp_buf_append_str(&body, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                             "<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">");
  if (entry->service == DMS_SERVICE_CONTENT_DIRECTORY) {
    char number[16];
    snprintf(number, sizeof(number), "%u", (unsigned int)update_id);
    append_property(&body, "SystemUpdateID", number);
  } else {
    append_property(&body, "SourceProtocolInfo", UPNP_LIVE_PROTOCOL_INFO);
    append_property(&body, "SinkProtocolInfo", "");
    append_property(&body, "CurrentConnectionIDs", "0");
  }
  upnp_buf_append_str(&body, "</e:propertyset>\r\n");

  snprintf(headers, sizeof(headers),
           "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\nNT: upnp:event\r\nNTS: upnp:propchange\r\nSID: %s\r\n"
           "SEQ: %u\r\n",
           delivery->sid, (unsigned int)sequence);

  memset(&params, 0, sizeof(params));
  params.method = "NOTIFY";
  params.addr = entry->callback.addr;
  params.path = entry->callback.path;
  params.headers = headers;
  params.body = body.data;
  params.max_body = MAX_NOTIFY_RESPONSE;
  params.timeout_ms = NOTIFY_TIMEOUT_MS;

  if (!body.failed)
    delivery->request = upnp_request_start(&params, notify_done, (void *)(intptr_t)slot);
  if (!delivery->request)
    logger(LOG_WARN, "DMS: Failed to send an event");
  upnp_buf_free(&body);

  /* A lost event is not repeated, the gap in the sequence tells the subscriber.
   * 0 is reserved for the initial event. */
  atomic_store(&entry->notified_update_id, update_id);
  atomic_store(&entry->next_sequence, sequence == UINT32_MAX ? 1 : sequence + 1);
}

/* Raise the update ID once a changed playlist has settled. Workers load the
 * external playlist one second apart, so a device told earlier could still get
 * the old content from another worker. */
static void track_revision(int64_t now) {
  uint32_t revision;
  int64_t settle_ms = UPDATE_SETTLE_MS;

  if (!channel_index_ready()) {
    candidate_since = 0;
    return;
  }

  revision = channel_index_revision();
  if (!atomic_load(&shared->has_revision)) {
    atomic_store(&shared->revision, revision);
    atomic_store(&shared->has_revision, 1);
  }
  if (revision == atomic_load(&shared->revision)) {
    candidate_since = 0;
    return;
  }
  if (candidate_since == 0 || revision != candidate_revision) {
    candidate_revision = revision;
    candidate_since = now;
    return;
  }

  if (config.external_m3u_url)
    settle_ms += (int64_t)(config.workers - 1) * 1000;
  if (now - candidate_since < settle_ms)
    return;
  candidate_since = 0;
  atomic_store(&shared->revision, revision);
  atomic_fetch_add(&shared->update_id, 1);
  logger(LOG_INFO, "DMS: Channel list changed, update ID is now %u", (unsigned int)dms_events_update_id());
}

void dms_events_tick(int64_t now) {
  uint32_t update_id;

  if (worker_id != LAN_OWNER_WORKER_ID)
    return;

  track_revision(now);
  update_id = dms_events_update_id();

  for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
    const subscription_t *entry = &shared->subscriptions[i];

    if (atomic_load(&entry->state) != SLOT_ACTIVE)
      continue;
    if (is_expired(entry)) {
      release_slot(i);
      continue;
    }
    if (deliveries[i].request)
      continue;
    if (atomic_load(&entry->next_sequence) == 0) {
      if ((uint32_t)now - entry->created_at >= FIRST_EVENT_DELAY_MS)
        notify(i, update_id);
    } else if (entry->service == DMS_SERVICE_CONTENT_DIRECTORY &&
               atomic_load(&entry->notified_update_id) != update_id) {
      notify(i, update_id);
    }
  }
}

void dms_events_worker_stop(void) {
  for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
    if (deliveries[i].request)
      upnp_request_cancel(deliveries[i].request);
    memset(&deliveries[i], 0, sizeof(deliveries[i]));
  }
}

void dms_events_clear(void) {
  dms_events_worker_stop();
  for (int i = 0; i < MAX_SUBSCRIPTIONS; i++)
    release_slot(i);
}

void dms_events_reap_worker(pid_t pid) {
  for (int i = 0; shared && i < MAX_SUBSCRIPTIONS; i++) {
    uint32_t expected = (uint32_t)pid;
    atomic_compare_exchange_strong(&shared->subscriptions[i].state, &expected, SLOT_FREE);
  }
}

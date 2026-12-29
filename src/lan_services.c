#include "lan_services.h"
#include "dlna_dmc.h"
#include "dms.h"
#include "dms_events.h"
#include "hdhomerun.h"
#include "lan.h"
#include "lan_media.h"
#include "rtp2httpd.h"
#include "ssdp.h"
#include "upnp_client.h"

int lan_services_init(void) {
  lan_init();
  return dms_events_init() < 0 || dlna_dmc_init() < 0 ? -1 : 0;
}

/* Worker 0 owns the discovery sockets and controls devices. If it crashes, it is
 * restarted under the same ID and takes them over again. */
static int is_owner(void) { return worker_id == 0; }

void lan_services_apply_config(void) {
  dms_apply_config(is_owner());
  if (is_owner())
    dlna_dmc_apply_config();
}

void lan_services_tick(int64_t now) {
  if (!is_owner())
    return;
  dms_tick(now);
  dlna_dmc_tick(now);
  ssdp_tick(now);
  upnp_client_tick(now);
}

/* The modules use the HTTP client and say goodbye through SSDP */
void lan_services_worker_stop(void) {
  if (!is_owner())
    return;
  dlna_dmc_worker_stop();
  dms_events_worker_stop();
  upnp_client_cleanup();
  ssdp_stop();
}

void lan_services_reap_worker(pid_t pid) {
  dms_events_reap_worker(pid);
  dlna_dmc_reap_worker(pid);
}

int lan_services_match(const char *path, size_t path_len) {
  return lan_media_match(path, path_len) | hdhomerun_match(path, path_len) | dms_match(path, path_len);
}

int lan_services_route(connection_t *c, const char *path, size_t path_len, const char *query, const char *client_addr) {
  return lan_media_route(c, path, path_len, client_addr) || hdhomerun_route(c, path, path_len, query, client_addr) ||
         dms_route(c, path, path_len) || dlna_dmc_route(c, path, path_len);
}

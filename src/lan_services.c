#include "lan_services.h"
#include "dlna_dmc.h"
#include "dms.h"
#include "hdhomerun.h"
#include "lan.h"
#include "lan_media.h"
#include "ssdp.h"
#include "upnp_client.h"

int lan_services_init(void) {
  lan_init();
  if (ssdp_shared_init() < 0 || dms_init() < 0 || dlna_dmc_init() < 0)
    return -1;
  return 0;
}

void lan_services_worker_start(void) {
  hdhomerun_discovery_update();
  dms_apply_config();
  dlna_dmc_worker_start();
}

void lan_services_reload(void) {
  hdhomerun_discovery_update();
  dms_apply_config();
  dlna_dmc_reload();
}

void lan_services_tick(int64_t now) {
  hdhomerun_discovery_tick(now);
  dms_tick(now);
  dlna_dmc_tick(now);
  ssdp_tick(now);
  upnp_client_tick(now);
}

/* The modules use the HTTP client and say goodbye through SSDP */
void lan_services_worker_stop(void) {
  dlna_dmc_worker_stop();
  dms_worker_stop();
  hdhomerun_discovery_stop();
  upnp_client_cleanup();
  ssdp_stop();
}

void lan_services_reap_worker(pid_t pid, int worker_index) {
  (void)worker_index;
  dms_reap_worker(pid);
  dlna_dmc_reap_worker(pid);
}

int lan_services_match(const char *path, size_t path_len) {
  return lan_media_match(path, path_len) | hdhomerun_match(path, path_len) | dms_match(path, path_len);
}

int lan_services_route(connection_t *c, const char *path, size_t path_len, const char *query, const char *client_addr) {
  if (lan_media_match(path, path_len)) {
    lan_media_route(c, path, path_len, client_addr);
    return 1;
  }
  if (hdhomerun_match(path, path_len)) {
    hdhomerun_route(c, path, path_len, query, client_addr);
    return 1;
  }
  if (dms_match(path, path_len)) {
    dms_route(c, path, path_len);
    return 1;
  }
  return dlna_dmc_route(c, path, path_len);
}

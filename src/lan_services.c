#include "lan_services.h"
#include "hdhomerun.h"
#include "lan.h"
#include "lan_media.h"
#include "ssdp.h"

int lan_services_init(void) {
  lan_init();
  if (ssdp_shared_init() < 0)
    return -1;
  return 0;
}

void lan_services_worker_start(void) { hdhomerun_discovery_update(); }

void lan_services_reload(void) { hdhomerun_discovery_update(); }

void lan_services_tick(int64_t now) {
  hdhomerun_discovery_tick(now);
  ssdp_tick(now);
}

/* The modules say goodbye through SSDP, so it stops last */
void lan_services_worker_stop(void) {
  hdhomerun_discovery_stop();
  ssdp_stop();
}

void lan_services_reap_worker(pid_t pid, int worker_index) {
  (void)pid;
  (void)worker_index;
}

int lan_services_match(const char *path, size_t path_len) {
  return lan_media_match(path, path_len) | hdhomerun_match(path, path_len);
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
  return 0;
}

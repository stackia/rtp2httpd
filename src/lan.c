#include "lan.h"
#include "configuration.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/if_packet.h>
#else
#include <net/if_dl.h>
#endif

#define LAN_DEFAULT_DEVICE_NAME "rtp2httpd"

static uint8_t secret[32];
static int secret_valid = 0;

void lan_init(void) {
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  size_t len = 0;

  while (fd >= 0 && len < sizeof(secret)) {
    ssize_t n = read(fd, secret + len, sizeof(secret) - len);
    if (n <= 0 && errno != EINTR)
      break;
    if (n > 0)
      len += (size_t)n;
  }
  if (fd >= 0)
    close(fd);
  secret_valid = len == sizeof(secret);
  if (!secret_valid)
    logger(LOG_ERROR, "Failed to read /dev/urandom, LAN media tickets are unavailable");
}

const uint8_t *lan_secret(size_t *len) {
  *len = sizeof(secret);
  return secret_valid ? secret : NULL;
}

/* RFC 1918 and link-local addresses. The carrier-grade NAT range is left out:
 * it belongs to providers and overlay networks, not to a home LAN. */
static int is_lan_address(struct in_addr addr) {
  uint32_t ip = ntohl(addr.s_addr);

  return (ip & 0xFF000000) == 0x0A000000 || (ip & 0xFFF00000) == 0xAC100000 || (ip & 0xFFFF0000) == 0xC0A80000 ||
         (ip & 0xFFFF0000) == 0xA9FE0000;
}

static int is_upstream_interface(const char *name) {
  const char *const upstream[] = {config.upstream_interface, config.upstream_interface_fcc,
                                  config.upstream_interface_rtsp, config.upstream_interface_multicast,
                                  config.upstream_interface_http};

  for (size_t i = 0; i < ARRAY_SIZE(upstream); i++) {
    if (upstream[i][0] != '\0' && strcmp(name, upstream[i]) == 0)
      return 1;
  }
  return 0;
}

/* Look a name up in a comma-separated list */
static int list_contains(const char *list, const char *name) {
  size_t name_len = strlen(name);

  while (*list) {
    size_t len;
    list += strspn(list, ", \t");
    len = strcspn(list, ", \t");
    if (len == name_len && len > 0 && memcmp(list, name, len) == 0)
      return 1;
    list += len;
  }
  return 0;
}

static int is_selected(const struct ifaddrs *ifa, struct in_addr addr) {
  if (!(ifa->ifa_flags & IFF_UP))
    return 0;
  if (config.lan_interface && config.lan_interface[0] != '\0')
    return list_contains(config.lan_interface, ifa->ifa_name);
  return !(ifa->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) && (ifa->ifa_flags & IFF_MULTICAST) &&
         is_lan_address(addr) && !is_upstream_interface(ifa->ifa_name);
}

int lan_get_interfaces(lan_interface_t *out, int max) {
  struct ifaddrs *list;
  int count = 0;

  if (getifaddrs(&list) != 0) {
    logger(LOG_ERROR, "Failed to list network interfaces: %s", strerror(errno));
    return 0;
  }

  for (const struct ifaddrs *ifa = list; ifa && count < max; ifa = ifa->ifa_next) {
    struct sockaddr_in addr, netmask;

    if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET || !ifa->ifa_netmask)
      continue;
    memcpy(&addr, ifa->ifa_addr, sizeof(addr));
    memcpy(&netmask, ifa->ifa_netmask, sizeof(netmask));
    if (!is_selected(ifa, addr.sin_addr))
      continue;

    memset(&out[count], 0, sizeof(out[count]));
    snprintf(out[count].name, sizeof(out[count].name), "%s", ifa->ifa_name);
    out[count].index = if_nametoindex(ifa->ifa_name);
    out[count].addr = addr.sin_addr;
    out[count].netmask = netmask.sin_addr;
    count++;
  }

  freeifaddrs(list);
  return count;
}

int lan_contains(struct in_addr addr) {
  lan_interface_t interfaces[LAN_MAX_INTERFACES];
  int count = lan_get_interfaces(interfaces, LAN_MAX_INTERFACES);

  for (int i = 0; i < count; i++) {
    if (lan_in_subnet(&interfaces[i], addr))
      return 1;
  }
  return 0;
}

int lan_token_required(void) { return config.r2h_token && config.r2h_token[0] != '\0'; }

int lan_build_base_url(struct in_addr local, char *out, size_t out_size) {
  const char *prefix = config.app_path_prefix ? config.app_path_prefix : "";
  char ip[INET_ADDRSTRLEN];

  out[0] = '\0';
  if (!inet_ntop(AF_INET, &local, ip, sizeof(ip)))
    return -1;

  for (const bindaddr_t *ba = bind_addresses; ba; ba = ba->next) {
    struct in_addr bound;
    int written;

    if (ba->type != BIND_ADDR_TCP)
      continue;
    if (ba->node && (inet_pton(AF_INET, ba->node, &bound) != 1 ||
                     (bound.s_addr != htonl(INADDR_ANY) && bound.s_addr != local.s_addr)))
      continue;
    written = snprintf(out, out_size, "http://%s:%s%s/", ip, ba->service ? ba->service : DEFAULT_PORT, prefix);
    if (written > 0 && (size_t)written < out_size)
      return 0;
    out[0] = '\0';
    return -1;
  }
  return -1;
}

int lan_local_address(const connection_t *c, struct in_addr *out) {
  struct sockaddr_storage local;
  struct sockaddr_in local4;
  socklen_t len = sizeof(local);

  if (getsockname(c->fd, (struct sockaddr *)&local, &len) != 0 || local.ss_family != AF_INET)
    return -1;
  memcpy(&local4, &local, sizeof(local4));
  *out = local4.sin_addr;
  return 0;
}

int lan_request_allowed(const connection_t *c) {
  struct in_addr local;
  struct sockaddr_in peer;
  char ip[INET_ADDRSTRLEN];
  size_t ip_len;

  if (c->client_addr_len == 0 || c->client_addr.ss_family != AF_INET || !c->http_req)
    return 0;
  if (lan_local_address(c, &local) != 0 || !inet_ntop(AF_INET, &local, ip, sizeof(ip)))
    return 0;
  ip_len = strlen(ip);
  if (strncmp(c->http_req->hostname, ip, ip_len) != 0 ||
      (c->http_req->hostname[ip_len] != '\0' && c->http_req->hostname[ip_len] != ':'))
    return 0;

  memcpy(&peer, &c->client_addr, sizeof(peer));
  return lan_contains(peer.sin_addr);
}

/* Read the first line of a file. Returns 0 if it is not empty. */
static int read_first_line(const char *path, char *out, size_t out_size) {
  FILE *file = fopen(path, "r");
  int result = -1;

  if (!file)
    return -1;
  if (fgets(out, (int)out_size, file)) {
    out[strcspn(out, "\r\n")] = '\0';
    result = out[0] != '\0' ? 0 : -1;
  }
  fclose(file);
  return result;
}

/* Smallest universally administered MAC address. Bridges, containers and
 * tunnels use locally administered ones, which may change at every boot. */
static int read_mac_address(char *out, size_t out_size) {
  struct ifaddrs *list;
  uint8_t best[6];
  int found = 0;

  if (getifaddrs(&list) != 0)
    return -1;

  for (const struct ifaddrs *ifa = list; ifa; ifa = ifa->ifa_next) {
    uint8_t mac[6];

    if (!ifa->ifa_addr || (ifa->ifa_flags & IFF_LOOPBACK))
      continue;
#ifdef __linux__
    struct sockaddr_ll link;
    if (ifa->ifa_addr->sa_family != AF_PACKET)
      continue;
    memcpy(&link, ifa->ifa_addr, sizeof(link));
    if (link.sll_halen != sizeof(mac))
      continue;
    memcpy(mac, link.sll_addr, sizeof(mac));
#else
    const struct sockaddr_dl *link = (const struct sockaddr_dl *)(const void *)ifa->ifa_addr;
    if (ifa->ifa_addr->sa_family != AF_LINK || link->sdl_alen != sizeof(mac))
      continue;
    memcpy(mac, link->sdl_data + link->sdl_nlen, sizeof(mac));
#endif
    if ((mac[0] & 0x03) != 0 || (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0)
      continue;
    if (!found || memcmp(mac, best, sizeof(best)) < 0)
      memcpy(best, mac, sizeof(best));
    found = 1;
  }
  freeifaddrs(list);

  if (!found)
    return -1;
  snprintf(out, out_size, "%02x%02x%02x%02x%02x%02x", best[0], best[1], best[2], best[3], best[4], best[5]);
  return 0;
}

static void read_machine_id(char *out, size_t out_size) {
  static const char *const files[] = {"/etc/machine-id", "/var/lib/dbus/machine-id", "/etc/hostid"};

  for (size_t i = 0; i < ARRAY_SIZE(files); i++) {
    if (read_first_line(files[i], out, out_size) == 0)
      return;
  }
  if (read_mac_address(out, out_size) == 0)
    return;
  if (gethostname(out, out_size) != 0)
    snprintf(out, out_size, "localhost");
  out[out_size - 1] = '\0';
}

void lan_device_hash(const char *role, uint8_t out[16]) {
  MD5Context ctx;
  char seed[512];

  if (config.lan_device_id && config.lan_device_id[0] != '\0') {
    snprintf(seed, sizeof(seed), "id:%s", config.lan_device_id);
  } else {
    /* The port tells several instances on one machine apart */
    char machine[256];
    read_machine_id(machine, sizeof(machine));
    snprintf(seed, sizeof(seed), "machine:%s:%s", machine, bindaddr_first_port());
  }

  md5Init(&ctx);
  md5Update(&ctx, (uint8_t *)(uintptr_t)"rtp2httpd-device", sizeof("rtp2httpd-device"));
  md5Update(&ctx, (uint8_t *)(uintptr_t)role, strlen(role) + 1);
  md5Update(&ctx, (uint8_t *)seed, strlen(seed));
  md5Finalize(&ctx);
  memcpy(out, ctx.digest, 16);
}

void lan_format_uuid(const uint8_t hash[16], int version, char out[LAN_UUID_SIZE]) {
  size_t used = 0;

  for (int i = 0; i < 16; i++) {
    unsigned int byte = hash[i];
    if (i == 6)
      byte = (byte & 0x0F) | (unsigned int)version << 4;
    else if (i == 8) /* Variant */
      byte = (byte & 0x3F) | 0x80;
    str_appendf(out, LAN_UUID_SIZE, &used, "%s%02x", i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "", byte);
  }
}

void lan_device_uuid(const char *role, char out[LAN_UUID_SIZE]) {
  uint8_t hash[16];

  lan_device_hash(role, hash);
  lan_format_uuid(hash, 3, out); /* Name-based, MD5 */
}

const char *lan_device_name(void) {
  return config.lan_device_name && config.lan_device_name[0] != '\0' ? config.lan_device_name : LAN_DEFAULT_DEVICE_NAME;
}

void lan_append_json(upnp_buf_t *buf, const char *const fields[][2], size_t count) {
  for (size_t i = 0; i < count; i++) {
    char *escaped = json_escape_string(fields[i][1]);

    if (escaped)
      upnp_buf_appendf(buf, "%s\"%s\":\"%s\"", i ? "," : "", fields[i][0], escaped);
    else
      buf->failed = 1;
    free(escaped);
  }
}

void lan_send_text(connection_t *c, http_status_t status, const char *content_type, const char *extra_headers,
                   upnp_buf_t *text) {
  if (text->failed) {
    logger(LOG_ERROR, "Failed to build a response for a LAN client");
    http_send_500(c);
  } else {
    http_send_response(c, status, content_type, extra_headers, text->data, text->len);
  }
  upnp_buf_free(text);
}

#include "ssdp.h"
#include "connection.h"
#include "http_headers.h"
#include "platform_compat.h"
#include "poller.h"
#include "upnp_url.h"
#include "utils.h"
#include "worker.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#ifdef __FreeBSD__
#include <net/if_dl.h>
#endif

#define SSDP_ADDRESS "239.255.255.250"
#define SSDP_PORT 1900
#define SSDP_TTL 2
#define ROOT_DEVICE "upnp:rootdevice"
#define MEDIA_RENDERER "urn:schemas-upnp-org:device:MediaRenderer:1"

#define MAX_PENDING 64
#define MAX_DATAGRAM 2048
/* Datagrams read per wakeup. The rest is reported again by the poller. */
#define MAX_READ_BATCH 32

#define MAX_AGE_SEC 1800
#define DEFAULT_PEER_MAX_AGE_SEC 1800
#define MAX_PEER_MAX_AGE_SEC 86400
/* UDP is unreliable, so everything unsolicited is sent twice */
#define REPEAT_DELAY_MS 400
#define SEARCH_MX_SEC 2
#define MAX_RESPONSE_DELAY_SEC 3
#define INTERFACE_REFRESH_MS 10000

typedef struct {
  lan_interface_t interface;
  char base_url[1100]; /* Empty if the HTTP server is not reachable through it */
  int fd;              /* Sends everything on this interface, receives search responses; -1 on failure */
} endpoint_t;

/* A response held back for the random delay requested through MX */
typedef struct {
  uint32_t targets; /* Bit per target index, 0 if unused */
  int endpoint;
  struct sockaddr_in peer;
  int64_t due;
} pending_response_t;

static const ssdp_device_t *device = NULL;
static int64_t next_alive;
static int initial_alives; /* Announcements left of the initial burst */
static ssdp_listener_t listener = NULL;
static endpoint_t endpoints[LAN_MAX_INTERFACES];
static int endpoint_count = 0;
static pending_response_t pending[MAX_PENDING];
static int64_t next_search;
static int searches_left;
static int active = 0; /* Whether the sockets are wanted */
static int multicast_fd = -1;
static int64_t next_interface_refresh = 0;

static struct sockaddr_in ssdp_group(void) {
  static uint16_t port = 0;
  struct sockaddr_in group;

  if (port == 0) {
    /* Lets tests run isolated from each other and from the host's SSDP traffic */
    const char *override = getenv("RTP2HTTPD_SSDP_PORT");
    int value = override ? atoi(override) : 0;
    port = value > 0 && value <= 65535 ? (uint16_t)value : SSDP_PORT;
  }

  memset(&group, 0, sizeof(group));
  group.sin_family = AF_INET;
  group.sin_port = htons(port);
  inet_pton(AF_INET, SSDP_ADDRESS, &group.sin_addr);
  return group;
}

/* Spreads traffic in time, so it does not need to be unpredictable */
static int64_t random_ms(int64_t limit) {
  static int seeded = 0;

  if (!seeded) {
    srand((unsigned int)get_realtime_ms() ^ (unsigned int)getpid());
    seeded = 1;
  }
  return limit > 0 ? rand() % limit : 0;
}

const char *ssdp_server_name(void) {
  static char server[160];

  if (!server[0]) {
    struct utsname system;
    if (uname(&system) < 0)
      snprintf(system.sysname, sizeof(system.sysname), "Unix");
    snprintf(server, sizeof(server), "%.64s/1.0 UPnP/1.0 " PACKAGE "/" VERSION, system.sysname);
  }
  return server;
}

/* ── Sending ───────────────────────────────────────────────────────── */

static void send_datagram(const endpoint_t *endpoint, const char *data, size_t len, const struct sockaddr_in *to) {
  if (endpoint->fd >= 0 && sendto(endpoint->fd, data, len, MSG_NOSIGNAL, (const struct sockaddr *)to, sizeof(*to)) < 0)
    logger(LOG_DEBUG, "SSDP: Failed to send on %s: %s", endpoint->interface.name, strerror(errno));
}

/* The target with the given index, or NULL past the last one */
static const char *device_target(int index, char *buffer, size_t size) {
  if (index == 0)
    return ROOT_DEVICE;
  if (index == 1) {
    snprintf(buffer, size, "uuid:%s", device->uuid);
    return buffer;
  }
  return index < SSDP_MAX_TYPES + 2 ? device->types[index - 2] : NULL;
}

static void format_usn(int index, const char *target, char *out, size_t size) {
  if (index == 1)
    snprintf(out, size, "uuid:%s", device->uuid);
  else
    snprintf(out, size, "uuid:%s::%s", device->uuid, target);
}

static void send_notify(const endpoint_t *endpoint, int alive) {
  struct sockaddr_in group = ssdp_group();
  char target_buffer[64];
  const char *target;

  if (!endpoint->base_url[0])
    return;

  for (int i = 0; (target = device_target(i, target_buffer, sizeof(target_buffer))) != NULL; i++) {
    char message[MAX_DATAGRAM];
    char usn[160];
    size_t len = 0;

    format_usn(i, target, usn, sizeof(usn));
    str_appendf(message, sizeof(message), &len, "NOTIFY * HTTP/1.1\r\nHOST: " SSDP_ADDRESS ":%u\r\n",
                (unsigned int)ntohs(group.sin_port));
    if (alive)
      str_appendf(message, sizeof(message), &len, "CACHE-CONTROL: max-age=%d\r\nLOCATION: %s%s\r\nSERVER: %s\r\n",
                  MAX_AGE_SEC, endpoint->base_url, device->location_path, ssdp_server_name());
    if (str_appendf(message, sizeof(message), &len, "NT: %s\r\nNTS: %s\r\nUSN: %s\r\n\r\n", target,
                    alive ? "ssdp:alive" : "ssdp:byebye", usn) == 0)
      send_datagram(endpoint, message, len, &group);
  }
}

static void notify_all_endpoints(int alive) {
  for (int i = 0; i < endpoint_count; i++)
    send_notify(&endpoints[i], alive);
}

static void send_response(const pending_response_t *response) {
  const endpoint_t *endpoint = &endpoints[response->endpoint];
  char date[64] = "";
  char target_buffer[64];
  const char *target;
  time_t now = time(NULL);
  struct tm utc;

  if (gmtime_r(&now, &utc))
    strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &utc);

  for (int i = 0; (target = device_target(i, target_buffer, sizeof(target_buffer))) != NULL; i++) {
    char message[MAX_DATAGRAM];
    char usn[160];
    size_t len = 0;

    if (!(response->targets & (1u << i)))
      continue;
    format_usn(i, target, usn, sizeof(usn));
    if (str_appendf(message, sizeof(message), &len,
                    "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=%d\r\nDATE: %s\r\nEXT:\r\nLOCATION: %s%s\r\n"
                    "SERVER: %s\r\nST: %s\r\nUSN: %s\r\nCONTENT-LENGTH: 0\r\n\r\n",
                    MAX_AGE_SEC, date, endpoint->base_url, device->location_path, ssdp_server_name(), target, usn) == 0)
      send_datagram(endpoint, message, len, &response->peer);
  }
}

static void send_search(void) {
  struct sockaddr_in group = ssdp_group();
  char message[512];
  size_t len = 0;

  str_appendf(message, sizeof(message), &len,
              "M-SEARCH * HTTP/1.1\r\nHOST: " SSDP_ADDRESS ":%u\r\nMAN: \"ssdp:discover\"\r\nMX: %d\r\nST: %s\r\n"
              "USER-AGENT: %s\r\n\r\n",
              (unsigned int)ntohs(group.sin_port), SEARCH_MX_SEC, MEDIA_RENDERER, ssdp_server_name());
  for (int i = 0; i < endpoint_count; i++)
    send_datagram(&endpoints[i], message, len, &group);
}

/* ── Receiving ─────────────────────────────────────────────────────── */

/* Repeated searches of a peer whose response is still pending are merged, and a
 * full queue drops the search, which bounds the traffic a peer can cause. */
static void queue_response(int endpoint, uint32_t targets, const struct sockaddr_in *peer, int64_t due) {
  pending_response_t *slot = NULL;

  for (size_t i = 0; i < ARRAY_SIZE(pending); i++) {
    pending_response_t *entry = &pending[i];
    if (!entry->targets) {
      if (!slot)
        slot = entry;
    } else if (entry->endpoint == endpoint && entry->peer.sin_addr.s_addr == peer->sin_addr.s_addr &&
               entry->peer.sin_port == peer->sin_port) {
      entry->targets |= targets;
      return;
    }
  }

  if (!slot) {
    logger(LOG_DEBUG, "SSDP: Too many pending search responses, ignoring a search");
    return;
  }
  slot->endpoint = endpoint;
  slot->targets = targets;
  slot->peer = *peer;
  slot->due = due;
}

static void handle_search(const struct phr_header *headers, size_t header_count, const struct sockaddr_in *from,
                          int endpoint) {
  char man[32], target[128], buffer[64];
  const char *candidate;
  uint32_t targets = 0;
  long mx = 1;

  if (!device || !endpoints[endpoint].base_url[0])
    return;
  if (http_headers_copy(headers, header_count, "MAN", man, sizeof(man)) != 0 || !strstr(man, "ssdp:discover"))
    return;
  if (http_headers_copy(headers, header_count, "ST", target, sizeof(target)) != 0)
    return;
  http_headers_get_long(headers, header_count, "MX", &mx);
  if (mx < 0)
    mx = 0;
  if (mx > MAX_RESPONSE_DELAY_SEC)
    mx = MAX_RESPONSE_DELAY_SEC;

  for (int i = 0; (candidate = device_target(i, buffer, sizeof(buffer))) != NULL; i++) {
    if (strcmp(target, "ssdp:all") == 0 || strcasecmp(target, candidate) == 0)
      targets |= 1u << i;
  }
  /* Keep a margin before MX, when the peer stops listening */
  if (targets)
    queue_response(endpoint, targets, from, get_time_ms() + random_ms(mx * 800));
}

static int parse_max_age(const struct phr_header *headers, size_t header_count) {
  char value[128];
  const char *directive;
  long max_age;

  if (http_headers_copy(headers, header_count, "CACHE-CONTROL", value, sizeof(value)) != 0)
    return DEFAULT_PEER_MAX_AGE_SEC;
  directive = strcasestr(value, "max-age");
  if (!directive)
    return DEFAULT_PEER_MAX_AGE_SEC;
  directive += strlen("max-age");
  directive += strspn(directive, " \t=");
  max_age = strtol(directive, NULL, 10);
  if (max_age <= 0)
    return DEFAULT_PEER_MAX_AGE_SEC;
  return max_age > MAX_PEER_MAX_AGE_SEC ? MAX_PEER_MAX_AGE_SEC : (int)max_age;
}

static void dispatch_message(const struct phr_header *headers, size_t header_count, ssdp_message_kind_t kind,
                             const char *target_header, struct in_addr from) {
  char target[256], usn[256], location[UPNP_URL_SIZE] = "";
  ssdp_message_t message = {.kind = kind, .target = target, .usn = usn, .location = location, .from = from};
  upnp_url_t url;

  if (!listener)
    return;

  if (http_headers_copy(headers, header_count, target_header, target, sizeof(target)) != 0 ||
      http_headers_copy(headers, header_count, "USN", usn, sizeof(usn)) != 0 || strncasecmp(usn, "uuid:", 5) != 0)
    return;

  if (kind != SSDP_MESSAGE_BYEBYE) {
    /* A device can only announce itself. Otherwise any host on the LAN could
     * make this server connect to an address of its choice. */
    if (http_headers_copy(headers, header_count, "LOCATION", location, sizeof(location)) != 0 ||
        upnp_url_parse(location, &url) < 0 || url.addr.sin_addr.s_addr != from.s_addr) {
      logger(LOG_DEBUG, "SSDP: Ignoring message with unacceptable location: %s", location);
      return;
    }
    message.max_age = parse_max_age(headers, header_count);
  }
  listener(&message);
}

static void handle_datagram(char *data, size_t len, const struct sockaddr_in *from, int endpoint) {
  struct phr_header headers[32];
  size_t header_count = ARRAY_SIZE(headers);
  const char *text, *path;
  size_t text_len, path_len;
  int minor_version, status;

  /* Tolerate a missing blank line, which some devices leave out. The buffer has
   * room for it. */
  memcpy(data + len, "\r\n\r\n", 4);
  len += 4;

  if (len > 5 && memcmp(data, "HTTP/", 5) == 0) {
    if (phr_parse_response(data, len, &minor_version, &status, &text, &text_len, headers, &header_count) > 0 &&
        status == 200)
      dispatch_message(headers, header_count, SSDP_MESSAGE_ALIVE, "ST", from->sin_addr);
    return;
  }

  if (phr_parse_request(data, len, &text, &text_len, &path, &path_len, &minor_version, headers, &header_count) <= 0)
    return;
  if (text_len == 8 && memcmp(text, "M-SEARCH", 8) == 0) {
    handle_search(headers, header_count, from, endpoint);
  } else if (text_len == 6 && memcmp(text, "NOTIFY", 6) == 0) {
    char type[32];
    if (http_headers_copy(headers, header_count, "NTS", type, sizeof(type)) != 0)
      return;
    if (strcasecmp(type, "ssdp:alive") == 0 || strcasecmp(type, "ssdp:update") == 0)
      dispatch_message(headers, header_count, SSDP_MESSAGE_ALIVE, "NT", from->sin_addr);
    else if (strcasecmp(type, "ssdp:byebye") == 0)
      dispatch_message(headers, header_count, SSDP_MESSAGE_BYEBYE, "NT", from->sin_addr);
  }
}

/* Index of the interface a datagram was received on, 0 if unknown */
static unsigned int received_interface(struct msghdr *message) {
  for (struct cmsghdr *header = CMSG_FIRSTHDR(message); header; header = CMSG_NXTHDR(message, header)) {
    if (header->cmsg_level != IPPROTO_IP)
      continue;
#ifdef __FreeBSD__
    if (header->cmsg_type == IP_RECVIF) {
      struct sockaddr_dl link;
      memcpy(&link, CMSG_DATA(header), offsetof(struct sockaddr_dl, sdl_data));
      return link.sdl_index;
    }
#else
    if (header->cmsg_type == IP_PKTINFO) {
      struct in_pktinfo info;
      memcpy(&info, CMSG_DATA(header), sizeof(info));
      return (unsigned int)info.ipi_ifindex;
    }
#endif
  }
  return 0;
}

static void handle_socket(int fd, uint32_t events, void *user_data) {
  (void)events;
  (void)user_data;

  for (int i = 0; i < MAX_READ_BATCH; i++) {
    char data[MAX_DATAGRAM + 4];
    union {
      struct cmsghdr align;
      char buffer[256];
    } control;
    struct sockaddr_in from;
    struct iovec iov = {.iov_base = data, .iov_len = MAX_DATAGRAM};
    struct msghdr message;
    unsigned int ifindex;
    ssize_t len;

    memset(&message, 0, sizeof(message));
    memset(&from, 0, sizeof(from));
    message.msg_name = &from;
    message.msg_namelen = sizeof(from);
    message.msg_iov = &iov;
    message.msg_iovlen = 1;
    message.msg_control = control.buffer;
    message.msg_controllen = sizeof(control.buffer);

    len = recvmsg(fd, &message, 0);
    if (len < 0) {
      if (errno == EINTR)
        continue;
      if (errno != EAGAIN)
        logger(LOG_DEBUG, "SSDP: Receive failed: %s", strerror(errno));
      return;
    }
    if (from.sin_family != AF_INET || (message.msg_flags & MSG_TRUNC))
      continue;

    /* Everything has to come from the subnet of the interface it arrived on */
    ifindex = fd == multicast_fd ? received_interface(&message) : 0;
    for (int e = 0; e < endpoint_count; e++) {
      if (fd == multicast_fd ? (ifindex != 0 && ifindex != endpoints[e].interface.index) : fd != endpoints[e].fd)
        continue;
      if (lan_in_subnet(&endpoints[e].interface, from.sin_addr)) {
        handle_datagram(data, (size_t)len, &from, e);
        break;
      }
    }
    /* A listener may have closed the sockets */
    if (!active)
      return;
  }
}

/* ── Sockets ───────────────────────────────────────────────────────── */

static int open_udp_socket(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);

  if (fd < 0)
    return -1;
  if (connection_set_nonblocking(fd) < 0) {
    close(fd);
    return -1;
  }
  platform_set_nosigpipe(fd);
  return fd;
}

static void close_socket(int *fd) {
  if (*fd < 0)
    return;
  worker_remove_fd(*fd);
  close(*fd);
  *fd = -1;
}

static int open_endpoint(endpoint_t *endpoint, const lan_interface_t *interface) {
  struct sockaddr_in local;
  unsigned char ttl = SSDP_TTL;

  memset(endpoint, 0, sizeof(*endpoint));
  endpoint->interface = *interface;
  if (lan_build_base_url(interface->addr, endpoint->base_url, sizeof(endpoint->base_url)) < 0)
    endpoint->base_url[0] = '\0';

  endpoint->fd = open_udp_socket();
  if (endpoint->fd < 0)
    return -1;

  memset(&local, 0, sizeof(local));
  local.sin_family = AF_INET;
  local.sin_addr = interface->addr;
  if (bind(endpoint->fd, (struct sockaddr *)&local, sizeof(local)) < 0 ||
      setsockopt(endpoint->fd, IPPROTO_IP, IP_MULTICAST_IF, &interface->addr, sizeof(interface->addr)) < 0 ||
      setsockopt(endpoint->fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) < 0 ||
      worker_add_fd(endpoint->fd, POLLER_IN | POLLER_LEVEL, handle_socket, NULL) < 0) {
    int error = errno;
    close(endpoint->fd);
    endpoint->fd = -1;
    errno = error;
    return -1;
  }
  return 0;
}

/* Without this socket searches still work, but devices are neither found by
 * others nor noticed when they announce themselves. */
static void open_multicast_socket(void) {
  struct sockaddr_in group = ssdp_group();
  struct sockaddr_in local = group;
  const int on = 1;
#ifdef __linux__
  const int off = 0;
#endif

  multicast_fd = open_udp_socket();
  if (multicast_fd < 0)
    goto failed;

  /* Other UPnP software on this host listens on the same port */
  setsockopt(multicast_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#ifdef SO_REUSEPORT
  setsockopt(multicast_fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
#endif
#ifdef __FreeBSD__
  setsockopt(multicast_fd, IPPROTO_IP, IP_RECVIF, &on, sizeof(on));
#else
  setsockopt(multicast_fd, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on));
#endif
#ifdef __linux__
  /* Only groups joined by this socket, not by any other on this host */
  setsockopt(multicast_fd, IPPROTO_IP, IP_MULTICAST_ALL, &off, sizeof(off));
#endif

  local.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(multicast_fd, (struct sockaddr *)&local, sizeof(local)) < 0)
    goto failed;

  for (int i = 0; i < endpoint_count; i++) {
    const lan_interface_t *interface = &endpoints[i].interface;
    if (platform_mcast_join(multicast_fd, AF_INET, (struct sockaddr *)&group, sizeof(group), NULL, 0,
                            interface->index) < 0 &&
        errno != EADDRINUSE) /* Joined already for another address of the interface */
      logger(LOG_WARN, "SSDP: Failed to join multicast group on %s: %s", interface->name, strerror(errno));
  }

  if (worker_add_fd(multicast_fd, POLLER_IN | POLLER_LEVEL, handle_socket, NULL) < 0)
    goto failed;
  return;

failed:
  logger(LOG_WARN, "SSDP: Cannot listen on UDP port %u, this server will not be discoverable: %s",
         (unsigned int)ntohs(group.sin_port), strerror(errno));
  if (multicast_fd >= 0)
    close(multicast_fd);
  multicast_fd = -1;
}

static void schedule_initial_alives(void) {
  initial_alives = 2;
  next_alive = get_time_ms() + random_ms(100);
}

static void send_byebye(void) {
  /* Not needed if the device was never announced */
  if (device && initial_alives < 2)
    notify_all_endpoints(0);
  memset(pending, 0, sizeof(pending));
}

static void close_sockets(void) {
  send_byebye();
  for (int i = 0; i < endpoint_count; i++)
    close_socket(&endpoints[i].fd);
  endpoint_count = 0;
  close_socket(&multicast_fd);
}

static void open_sockets(const lan_interface_t *interfaces, int count) {
  for (int i = 0; i < count; i++) {
    /* Unusable interfaces stay listed, so that only a change opens them again */
    if (open_endpoint(&endpoints[i], &interfaces[i]) < 0)
      logger(LOG_WARN, "SSDP: Cannot use interface %s: %s", interfaces[i].name, strerror(errno));
    else
      logger(LOG_INFO, "SSDP: Using interface %s%s", interfaces[i].name,
             endpoints[i].base_url[0] ? "" : " for searches only, the HTTP server does not listen on its address");
  }
  endpoint_count = count;

  if (endpoint_count > 0)
    open_multicast_socket();
  schedule_initial_alives();
}

/* Follow address changes, e.g. of a bridge that comes up after this server */
static void refresh_interfaces(int64_t now) {
  lan_interface_t interfaces[LAN_MAX_INTERFACES];
  int count = lan_get_interfaces(interfaces, LAN_MAX_INTERFACES);
  int changed;

  if (next_interface_refresh == 0 && count == 0)
    logger(LOG_WARN, "SSDP: No usable LAN interface found, waiting for one");
  next_interface_refresh = now + INTERFACE_REFRESH_MS;

  changed = count != endpoint_count;
  for (int i = 0; i < count && !changed; i++) {
    char base_url[sizeof(endpoints[i].base_url)] = "";

    if (lan_build_base_url(interfaces[i].addr, base_url, sizeof(base_url)) < 0)
      base_url[0] = '\0';
    changed = memcmp(&endpoints[i].interface, &interfaces[i], sizeof(interfaces[i])) != 0 ||
              strcmp(endpoints[i].base_url, base_url) != 0;
  }
  if (!changed)
    return;

  close_sockets();
  open_sockets(interfaces, count);
}

/* Open or close the sockets depending on whether anyone needs them */
static void update_active(void) {
  int wanted = device || listener;

  if (wanted && !active) {
    next_interface_refresh = 0;
  } else if (!wanted && active) {
    close_sockets();
  } else if (next_interface_refresh) {
    /* The configuration may have changed. 0 would report the first look. */
    next_interface_refresh = 1;
  }
  active = wanted;
}

/* ── Public interface ──────────────────────────────────────────────── */

void ssdp_publish(const ssdp_device_t *new_device) {
  if (new_device != device) {
    send_byebye();
    device = new_device;
    schedule_initial_alives();
  }
  update_active();
}

void ssdp_set_listener(ssdp_listener_t new_listener) {
  listener = new_listener;
  update_active();
}

void ssdp_search(void) {
  searches_left = 2;
  next_search = 0;
}

void ssdp_tick(int64_t now) {
  if (!active)
    return;

  if (now >= next_interface_refresh)
    refresh_interfaces(now);
  if (endpoint_count == 0)
    return;

  if (device && now >= next_alive) {
    notify_all_endpoints(1);
    if (initial_alives > 0)
      initial_alives--;
    /* Refresh at least twice within the lifetime, in case one gets lost */
    next_alive =
        now + (initial_alives > 0 ? REPEAT_DELAY_MS : MAX_AGE_SEC * 1000 / 4 + random_ms(MAX_AGE_SEC * 1000 / 6));
  }

  for (size_t i = 0; i < ARRAY_SIZE(pending); i++) {
    if (pending[i].targets && now >= pending[i].due) {
      send_response(&pending[i]);
      pending[i].targets = 0;
    }
  }

  if (searches_left > 0 && now >= next_search) {
    searches_left--;
    next_search = now + REPEAT_DELAY_MS;
    send_search();
  }
}

void ssdp_stop(void) {
  close_sockets();
  device = NULL;
  listener = NULL;
  active = 0;
}

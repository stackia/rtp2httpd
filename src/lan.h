#ifndef __LAN_H__
#define __LAN_H__

#include "connection.h"
#include "http.h"
#include "upnp_xml.h"
#include <net/if.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Local network helpers shared by the HDHomeRun and DLNA features. IPv4 only.
 */

#define LAN_MAX_INTERFACES 16
#define LAN_UUID_SIZE 37
/* Large enough for any URL built by lan_build_base_url() */
#define LAN_BASE_URL_SIZE 1100

/* An address of a selected interface. An interface with several addresses
 * appears once for each of them. */
typedef struct {
  char name[IFNAMSIZ];
  unsigned index;
  struct in_addr addr;
  struct in_addr netmask;
} lan_interface_t;

/**
 * Create the secret behind the media tickets. Call once before fork().
 */
void lan_init(void);

/**
 * List the interfaces the LAN features may use: those named by lan-interface,
 * or by default every multicast-capable interface with a private address that
 * is neither loopback nor used for upstream traffic. Reads the current system
 * state.
 * @return Number of entries written
 */
int lan_get_interfaces(lan_interface_t *out, int max);

/** Whether an address is in the subnet of an interface. */
static inline int lan_in_subnet(const lan_interface_t *interface, struct in_addr addr) {
  return ((interface->addr.s_addr ^ addr.s_addr) & interface->netmask.s_addr) == 0;
}

/** Whether an address is in the subnet of any selected interface. */
int lan_contains(struct in_addr addr);

/**
 * Build the base URL under which LAN clients reach this server through a local
 * address: "http://ip:port[/prefix]/".
 * @return 0 on success, -1 with an empty string if no TCP listener covers the address
 */
int lan_build_base_url(struct in_addr local, char *out, size_t out_size);

/** Get the local address of a connection. @return 0 on success, -1 if it is not IPv4 */
int lan_local_address(const connection_t *c, struct in_addr *out);

/**
 * Check whether a request reached this server directly from the LAN: the peer
 * is in the subnet of a selected interface and the Host header is the literal
 * local address of the connection. Such a request cannot result from DNS
 * rebinding, so device endpoints accept it even if hostname names another host.
 * It says nothing about authentication: a reverse proxy in the LAN looks alike.
 */
int lan_request_allowed(const connection_t *c);

/**
 * Check whether r2h-token is set. Features that would disclose channels or
 * credentials to devices that cannot send it are then disabled, whatever their
 * own switch says: the DLNA media server.
 */
int lan_token_required(void);

/**
 * Hash identifying this server and a role such as "hdhomerun" or "dms". Stable
 * across restarts and the same in all workers: derived from lan-device-id, or
 * else from the machine and the first listening port.
 */
void lan_device_hash(const char *role, uint8_t out[16]);

/** Format a hash as a UUID of the given version (RFC 9562). */
void lan_format_uuid(const uint8_t hash[16], int version, char out[LAN_UUID_SIZE]);

/** Format lan_device_hash() as a UUID without the "uuid:" prefix. */
void lan_device_uuid(const char *role, char out[LAN_UUID_SIZE]);

/** Name shown to users in device lists. */
const char *lan_device_name(void);

/**
 * Random secret of this server run, for tokens that need not outlive it.
 * @return NULL if the system could not provide one
 */
const uint8_t *lan_secret(size_t *len);

/** Append '"name":"value"' pairs separated by commas, with the values escaped. */
void lan_append_json(upnp_buf_t *buf, const char *const fields[][2], size_t count);

/** Send the text, or a 500 response if building it has failed, and release it. */
void lan_send_text(connection_t *c, http_status_t status, const char *content_type, const char *extra_headers,
                   upnp_buf_t *text);

#endif /* __LAN_H__ */

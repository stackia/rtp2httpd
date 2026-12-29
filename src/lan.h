#ifndef __LAN_H__
#define __LAN_H__

#include "connection.h"
#include <net/if.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Local network helpers shared by the HDHomeRun and DLNA features. IPv4 only.
 */

#define LAN_MAX_INTERFACES 16
#define LAN_UUID_SIZE 37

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

/**
 * Find the selected interface whose subnet contains an address.
 * @param out May be NULL
 * @return 0 if found, -1 if the address is not on the LAN
 */
int lan_find_interface(struct in_addr peer, lan_interface_t *out);

/**
 * Build the base URL under which LAN clients reach this server through a local
 * address: "http://ip:port[/prefix]/".
 * @return 0 on success, -1 if no TCP listener covers the address
 */
int lan_build_base_url(struct in_addr local, char *out, size_t out_size);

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
 * own switch says: HDHomeRun discovery and the DLNA media server.
 */
int lan_token_required(void);

/**
 * Hash identifying this server and a role such as "hdhomerun" or "dms". Stable
 * across restarts and the same in all workers: derived from lan-device-id, or
 * else from the machine and the first listening port.
 */
void lan_device_hash(const char *role, uint8_t out[16]);

/** Format lan_device_hash() as a UUID without the "uuid:" prefix. */
void lan_device_uuid(const char *role, char out[LAN_UUID_SIZE]);

/** Name shown to users in device lists. */
const char *lan_device_name(void);

/**
 * Random secret of this server run, for tokens that need not outlive it.
 * @return NULL if the system could not provide one
 */
const uint8_t *lan_secret(size_t *len);

#endif /* __LAN_H__ */

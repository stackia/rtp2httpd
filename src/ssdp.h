#ifndef __SSDP_H__
#define __SSDP_H__

#include "lan.h"
#include <netinet/in.h>
#include <stdint.h>

/* SSDP (UDP 1900) for the DLNA media server and controller. Only worker 0 calls
 * these functions, so any number of workers looks like one host on the network.
 * The sockets are open while there is a published device or a listener, on the
 * interfaces chosen by lan_get_interfaces(). */

#define SSDP_MAX_TYPES 3

/* The root device. upnp:rootdevice and uuid:<uuid> are always announced. */
typedef struct {
  const char *uuid;                  /* Without the "uuid:" prefix */
  const char *location_path;         /* Description, relative to lan_build_base_url() */
  const char *types[SSDP_MAX_TYPES]; /* Device and service types */
} ssdp_device_t;

typedef enum {
  SSDP_MESSAGE_ALIVE,  /* ssdp:alive, ssdp:update or an answer to ssdp_search() */
  SSDP_MESSAGE_BYEBYE, /* Without location and max_age */
} ssdp_message_kind_t;

/* A message from another device. Its source is in the subnet of the interface
 * that received it, and the location is an http URL whose host is that same
 * source address. */
typedef struct {
  ssdp_message_kind_t kind;
  const char *target; /* ST or NT */
  const char *usn;
  const char *location;
  int max_age; /* Seconds */
  struct in_addr from;
} ssdp_message_t;

/* Strings are only valid during the call */
typedef void (*ssdp_listener_t)(const ssdp_message_t *message);

/**
 * Announce a device and answer searches for it, or send byebye for it. Also
 * looks at the interfaces again.
 * @param device Must stay valid and unchanged until replaced. NULL for none
 */
void ssdp_publish(const ssdp_device_t *device);

/**
 * Receive search responses and announcements, NULL to stop. Also looks at the
 * interfaces again.
 */
void ssdp_set_listener(ssdp_listener_t listener);

/** Search for media renderers from the next tick on. Responses arrive within
 * three seconds. */
void ssdp_search(void);

/** Drive announcements, delayed responses and searches; about every 100 ms. */
void ssdp_tick(int64_t now);

/** Product string for the SERVER header of HTTP responses and SSDP messages. For
 * any worker. */
const char *ssdp_server_name(void);

/** Send byebye for the device, drop the listener and close the sockets. */
void ssdp_stop(void);

#endif /* __SSDP_H__ */

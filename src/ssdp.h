#ifndef __SSDP_H__
#define __SSDP_H__

#include "lan.h"
#include <netinet/in.h>
#include <stdint.h>

/* SSDP (UDP 1900) for every UPnP feature. Only worker 0 opens sockets, so any
 * number of workers looks like one host on the network. It does so while there
 * is a published device or a listener, on the interfaces chosen by
 * lan_get_interfaces(). */

#define SSDP_MAX_DEVICES 4
#define SSDP_MAX_TYPES 6
#define SSDP_UUID_SIZE 37

/* Targets accepted by ssdp_search() */
#define SSDP_TARGET_ALL "ssdp:all"
#define SSDP_TARGET_ROOT_DEVICE "upnp:rootdevice"
#define SSDP_TARGET_MEDIA_RENDERER "urn:schemas-upnp-org:device:MediaRenderer:1"

/* A root device. upnp:rootdevice and uuid:<uuid> are always announced. */
typedef struct {
  const char *uuid;                  /* Without the "uuid:" prefix */
  const char *location_path;         /* Description, relative to lan_build_base_url() */
  const char *types[SSDP_MAX_TYPES]; /* Device and service types, NULL-terminated if fewer */
} ssdp_device_t;

typedef enum {
  SSDP_MESSAGE_RESPONSE, /* Answer to ssdp_search() */
  SSDP_MESSAGE_ALIVE,    /* ssdp:alive or ssdp:update */
  SSDP_MESSAGE_BYEBYE,   /* Without location, server and max_age */
} ssdp_message_kind_t;

/* A message from another device. Its source is in the subnet of the interface
 * that received it, and the location is an http URL whose host is that same
 * source address. */
typedef struct {
  ssdp_message_kind_t kind;
  const char *target; /* ST or NT */
  const char *usn;
  const char *location;
  const char *server;
  int max_age; /* Seconds */
  struct sockaddr_in from;
  lan_interface_t interface;
} ssdp_message_t;

/* Strings are only valid during the call */
typedef void (*ssdp_listener_t)(const ssdp_message_t *message, void *user_data);

/** Allocate the memory shared by all workers. Called once before fork().
 * @return 0 on success, -1 on error */
int ssdp_shared_init(void);

/**
 * Announce a device and answer searches for it until ssdp_withdraw() or
 * ssdp_stop(). Publishing the same UUID again replaces it, which does nothing if
 * it is unchanged. A no-op in workers other than 0.
 * @return 0 on success, -1 if there are too many devices or a string is too long
 */
int ssdp_publish(const ssdp_device_t *device);

/** Send byebye for a device and forget it. Unknown UUIDs are ignored. */
void ssdp_withdraw(const char *uuid);

/**
 * Receive search responses and announcements. Adding the same listener twice has
 * no effect. A no-op in workers other than 0.
 * @return 0 on success, -1 if there are too many listeners
 */
int ssdp_add_listener(ssdp_listener_t listener, void *user_data);
void ssdp_remove_listener(ssdp_listener_t listener, void *user_data);

/**
 * Request a search. May be called in any worker; worker 0 sends it on its next
 * tick, at most once per second and target. Responses arrive during the
 * following three seconds.
 * @param target One of SSDP_TARGET_*
 * @return 0 on success, -1 for any other target
 */
int ssdp_search(const char *target);

/** Drive announcements, delayed responses and searches; about every 100 ms. */
void ssdp_tick(int64_t now);

/** Product string for the SERVER header of HTTP responses and SSDP messages. */
const char *ssdp_server_name(void);

/** Send byebye for every device, drop the listeners and close the sockets. */
void ssdp_stop(void);

#endif /* __SSDP_H__ */

#ifndef __UPNP_URL_H__
#define __UPNP_URL_H__

#include <netinet/in.h>
#include <stddef.h>

#define UPNP_URL_PATH_SIZE 1024
#define UPNP_URL_SIZE (UPNP_URL_PATH_SIZE + 32) /* "http://255.255.255.255:65535" + path */

/* An http:// URL of a device on the LAN */
typedef struct {
  struct sockaddr_in addr;
  char path[UPNP_URL_PATH_SIZE]; /* Path and query, starts with '/' */
} upnp_url_t;

/**
 * Parse a URL announced by a UPnP device. Only http:// with an IPv4 literal is
 * accepted: names are never resolved, so the host can be compared with the
 * address a message came from. User info, control characters and spaces are
 * rejected, a fragment is dropped.
 * @return 0 on success, -1 if the URL is not acceptable
 */
int upnp_url_parse(const char *url, upnp_url_t *out);

/**
 * Resolve a URL found in a description against the URL it was loaded from. An
 * absolute reference may point to another host; checking that is up to the
 * caller.
 * @return 0 on success, -1 if the result is not acceptable
 */
int upnp_url_resolve(const upnp_url_t *base, const char *reference, upnp_url_t *out);

/** @return 0 on success, -1 if out is too small */
int upnp_url_format(const upnp_url_t *url, char *out, size_t out_size);

#endif /* __UPNP_URL_H__ */

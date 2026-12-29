#include "upnp_url.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>

/* Copy path and query up to a fragment */
static int copy_path(char *out, size_t out_size, const char *path) {
  size_t len = strcspn(path, "#");

  if (len >= out_size)
    return -1;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)path[i];
    if (c <= ' ' || c == 0x7f)
      return -1;
  }
  memcpy(out, path, len);
  out[len] = '\0';
  return 0;
}

int upnp_url_parse(const char *url, upnp_url_t *out) {
  char host[INET_ADDRSTRLEN];
  const char *authority;
  size_t authority_len, host_len;
  unsigned long port = 80;

  memset(out, 0, sizeof(*out));
  if (strncasecmp(url, "http://", 7) != 0)
    return -1;

  authority = url + 7;
  authority_len = strcspn(authority, "/?#");
  host_len = strcspn(authority, ":/?#");
  if (host_len == 0 || host_len >= sizeof(host))
    return -1;
  memcpy(host, authority, host_len);
  host[host_len] = '\0';
  if (inet_pton(AF_INET, host, &out->addr.sin_addr) != 1)
    return -1;

  if (host_len < authority_len) {
    const char *digits = authority + host_len + 1;
    size_t digits_len = authority_len - host_len - 1;

    if (digits_len > 5 || strspn(digits, "0123456789") < digits_len)
      return -1;
    if (digits_len > 0)
      port = strtoul(digits, NULL, 10);
    if (port == 0 || port > 65535)
      return -1;
  }
  out->addr.sin_family = AF_INET;
  out->addr.sin_port = htons((uint16_t)port);

  out->path[0] = '/';
  return copy_path(out->path + (authority[authority_len] == '/' ? 0 : 1),
                   sizeof(out->path) - (authority[authority_len] == '/' ? 0 : 1), authority + authority_len);
}

/* Remove the segments "." and ".." from a path that starts with '/', leaving the
 * query alone (RFC 3986, section 5.2.4) */
static void remove_dot_segments(char *path) {
  char *end = path + strcspn(path, "?");
  char *in = path;
  char *out = path;

  while (in < end) {
    size_t len = 1 + strcspn(in + 1, "/?");
    int up = len == 3 && memcmp(in, "/..", 3) == 0;

    if (up || (len == 2 && memcmp(in, "/.", 2) == 0)) {
      while (up && out > path && *--out != '/')
        ;
      if (in + len == end)
        *out++ = '/';
    } else {
      memmove(out, in, len);
      out += len;
    }
    in += len;
  }
  memmove(out, end, strlen(end) + 1);
}

int upnp_url_resolve(const upnp_url_t *base, const char *reference, upnp_url_t *out) {
  size_t keep;

  if (strstr(reference, "://") && strcspn(reference, "/?#") > 0 &&
      reference + strcspn(reference, "/?#") == strstr(reference, "://") + 1)
    return upnp_url_parse(reference, out);
  if (strncmp(reference, "//", 2) == 0)
    return -1;

  *out = *base;
  if (reference[0] == '\0')
    return 0;
  if (reference[0] == '/') {
    if (copy_path(out->path, sizeof(out->path), reference) != 0)
      return -1;
    remove_dot_segments(out->path);
    return 0;
  }

  /* Relative to the directory of the base path */
  out->path[strcspn(out->path, "?")] = '\0';
  keep = reference[0] == '?' ? strlen(out->path) : (size_t)(strrchr(out->path, '/') - out->path) + 1;
  if (copy_path(out->path + keep, sizeof(out->path) - keep, reference) != 0)
    return -1;
  remove_dot_segments(out->path);
  return 0;
}

int upnp_url_format(const upnp_url_t *url, char *out, size_t out_size) {
  char host[INET_ADDRSTRLEN];
  int written;

  if (!inet_ntop(AF_INET, &url->addr.sin_addr, host, sizeof(host)))
    return -1;
  written = snprintf(out, out_size, "http://%s:%u%s", host, (unsigned int)ntohs(url->addr.sin_port), url->path);
  return written >= 0 && (size_t)written < out_size ? 0 : -1;
}

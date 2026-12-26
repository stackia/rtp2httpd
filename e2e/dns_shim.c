/*
 * Preloaded getaddrinfo() for deterministic lookups without a DNS server:
 *   delay-<ms>.test  resolves to 127.0.0.1 after blocking for <ms>
 *   missing.test     does not exist
 * Everything else, numeric hosts included, goes to the system resolver.
 */
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

typedef int (*getaddrinfo_fn)(const char *, const char *, const struct addrinfo *, struct addrinfo **);

static int shim_lookup(getaddrinfo_fn real, const char *node, const char *service, const struct addrinfo *hints,
                       struct addrinfo **res) {
  int delay_ms;
  int numeric_only = hints && (hints->ai_flags & AI_NUMERICHOST);

  if (node && !numeric_only) {
    if (strcmp(node, "missing.test") == 0)
      return EAI_NONAME;
    if (sscanf(node, "delay-%d.test", &delay_ms) == 1) {
      struct timespec delay = {delay_ms / 1000, (long)(delay_ms % 1000) * 1000000L};
      nanosleep(&delay, NULL);
      node = "127.0.0.1";
    }
  }
  return real(node, service, hints, res);
}

#ifdef __APPLE__
static int shim_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                            struct addrinfo **res) {
  return shim_lookup(getaddrinfo, node, service, hints, res);
}

__attribute__((used, section("__DATA,__interpose"))) static struct {
  const void *replacement;
  const void *original;
} interposers[] = {{(const void *)shim_getaddrinfo, (const void *)getaddrinfo}};
#else
#include <dlfcn.h>

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
  return shim_lookup((getaddrinfo_fn)dlsym(RTLD_NEXT, "getaddrinfo"), node, service, hints, res);
}
#endif

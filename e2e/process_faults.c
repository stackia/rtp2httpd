/* Preloaded into rtp2httpd to inject libc failures that cannot be provoked from
 * outside. Each fault is off unless its environment variable is set. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static int fault_value(const char *name) {
  const char *value = getenv(name);
  return value ? atoi(value) : 0;
}

#ifdef __APPLE__
/* Calls made from the interposing image itself reach the real functions. */
#define REAL(name) name
#define REPLACEMENT(name) fault_##name
#define INTERPOSE(name)                                                                                                \
  __attribute__((used, section("__DATA,__interpose"))) static const struct {                                           \
    const void *replacement;                                                                                           \
    const void *original;                                                                                              \
  } interpose_##name = {(const void *)fault_##name, (const void *)name};
#else
#include <dlfcn.h>
#define REAL(name) ((__typeof__(&name))dlsym(RTLD_NEXT, #name))
#define REPLACEMENT(name) name
#define INTERPOSE(name)
#endif

pid_t REPLACEMENT(fork)(void);
int REPLACEMENT(pipe)(int fds[2]);
int REPLACEMENT(accept)(int fd, struct sockaddr *address, socklen_t *length);

/* R2H_FAULT_FORK_FAILURES=N: the first N calls fail */
pid_t REPLACEMENT(fork)(void) {
  static int calls;

  if (calls++ < fault_value("R2H_FAULT_FORK_FAILURES")) {
    errno = EAGAIN;
    return -1;
  }
  return REAL(fork)();
}
INTERPOSE(fork)

/* R2H_FAULT_FULL_PIPES=1: pipes start out full, as if the reader had stalled */
int REPLACEMENT(pipe)(int fds[2]) {
  static const char zeros[512];
  int flags;

  if (REAL(pipe)(fds) < 0)
    return -1;
  if (!fault_value("R2H_FAULT_FULL_PIPES"))
    return 0;

  flags = fcntl(fds[1], F_GETFL, 0);
  fcntl(fds[1], F_SETFL, flags | O_NONBLOCK);
  while (write(fds[1], zeros, sizeof(zeros)) > 0)
    ;
  while (write(fds[1], zeros, 1) > 0)
    ;
  fcntl(fds[1], F_SETFL, flags);
  return 0;
}
INTERPOSE(pipe)

/* R2H_FAULT_ACCEPT_ABORTS=1: every other call fails as if the first queued
 * client had already gone away */
int REPLACEMENT(accept)(int fd, struct sockaddr *address, socklen_t *length) {
  static int calls;

  if (fault_value("R2H_FAULT_ACCEPT_ABORTS") && calls++ % 2 == 0) {
    errno = ECONNABORTED;
    return -1;
  }
  return REAL(accept)(fd, address, length);
}
INTERPOSE(accept)

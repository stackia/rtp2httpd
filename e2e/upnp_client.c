/* Drives src/upnp_client.c against scripted servers on loopback. */
#include "upnp_client.h"
#include "configuration.h"
#include "poller.h"
#include "utils.h"
#include "worker.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition)                                                                                               \
  do {                                                                                                                 \
    if (!(condition)) {                                                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                                  \
      exit(1);                                                                                                         \
    }                                                                                                                  \
  } while (0)

/* The parts of the daemon the client depends on */
int logger(loglevel_t level, const char *format, ...) {
  (void)level;
  (void)format;
  return 0;
}
int64_t get_time_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int epfd;
static int watched_fd = -1;
static worker_fd_handler_t watched_handler;
static void *watched_user_data;
int worker_add_fd(int fd, uint32_t events, worker_fd_handler_t handler, void *user_data) {
  CHECK(watched_fd == -1);
  watched_fd = fd;
  watched_handler = handler;
  watched_user_data = user_data;
  return poller_add(epfd, fd, events);
}
void worker_remove_fd(int fd) {
  CHECK(watched_fd == fd);
  watched_fd = -1;
  poller_del(epfd, fd);
}
int connection_set_nonblocking(int fd) { return fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }
int str_appendf(char *buf, size_t size, size_t *len, const char *format, ...) {
  va_list arguments;
  va_start(arguments, format);
  int written = vsnprintf(buf + *len, size - *len, format, arguments);
  va_end(arguments);
  if (written < 0 || (size_t)written >= size - *len)
    return -1;
  *len += (size_t)written;
  return 0;
}

typedef struct {
  int calls;
  upnp_result_t result;
  int status;
  char body[256];
  size_t body_len;
  struct in_addr local;
} outcome_t;

static void record(const upnp_response_t *response, void *user_data) {
  outcome_t *outcome = user_data;
  outcome->calls++;
  outcome->result = response->result;
  outcome->status = response->status;
  outcome->body_len = response->body_len;
  outcome->local = response->local_addr;
  snprintf(outcome->body, sizeof(outcome->body), "%s", response->body);
  CHECK(strlen(response->body) == response->body_len);
}

/* Answer one connection with the pieces of a reply, a pause between them. The
 * server exits with success only if the request contained expected. */
static pid_t serve(int listener, const char *expected, const char *const *pieces, int hold_open) {
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid > 0)
    return pid;

  char request[4096] = "";
  size_t len = 0;
  int fd = accept(listener, NULL, NULL);
  while (!strstr(request, expected)) {
    ssize_t received = read(fd, request + len, sizeof(request) - 1 - len);
    if (received <= 0)
      _exit(1);
    len += (size_t)received;
    request[len] = '\0';
  }
  for (; *pieces; pieces++) {
    if (write(fd, *pieces, strlen(*pieces)) < 0)
      break;
    usleep(20000);
  }
  if (hold_open)
    pause();
  _exit(0);
}

static outcome_t exchange(const char *const *pieces, int hold_open, size_t max_body, int timeout_ms) {
  static const char body[] = "<body/>";
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  socklen_t addr_len = sizeof(addr);
  int listener = socket(AF_INET, SOCK_STREAM, 0);
  outcome_t outcome = {0};
  int status;

  epfd = poller_create();
  CHECK(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(listener, 1) == 0);
  CHECK(getsockname(listener, (struct sockaddr *)&addr, &addr_len) == 0);
  pid_t server = serve(listener, "NT: test\r\n\r\n<body/>", pieces, hold_open);
  close(listener);

  upnp_request_params_t params = {.method = "NOTIFY",
                                  .addr = addr,
                                  .path = "/event?x=1",
                                  .headers = "NT: test\r\n",
                                  .body = body,
                                  .max_body = max_body,
                                  .timeout_ms = timeout_ms};
  CHECK(upnp_request_start(&params, record, &outcome));
  CHECK(outcome.calls == 0);
  while (!outcome.calls) {
    poller_event_t events[4];
    int count = poller_wait(epfd, events, 4, 20);
    for (int i = 0; i < count; i++) {
      if (events[i].fd == watched_fd)
        watched_handler(watched_fd, events[i].events, watched_user_data);
    }
    upnp_client_tick(get_time_ms());
  }
  CHECK(outcome.calls == 1 && watched_fd == -1);

  if (hold_open)
    kill(server, SIGKILL);
  CHECK(waitpid(server, &status, 0) == server);
  CHECK(hold_open || (WIFEXITED(status) && WEXITSTATUS(status) == 0));
  poller_close(epfd);
  return outcome;
}

#define PIECES(...) ((const char *const[]){__VA_ARGS__, NULL})

int main(void) {
  outcome_t got;

  signal(SIGPIPE, SIG_IGN);

  /* Content-Length ends the body although the connection stays open */
  got = exchange(PIECES("HTTP/1.1 200 OK\r\nContent-", "Length: 5\r\n\r\nhe", "llo-ignored"), 1, 100, 3000);
  CHECK(got.result == UPNP_RESULT_RESPONSE && got.status == 200 && strcmp(got.body, "hello") == 0);
  CHECK(got.local.s_addr == htonl(INADDR_LOOPBACK));

  got = exchange(PIECES("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nab", "c\r\n2\r\nde\r\n0\r\n\r\n"), 1,
                 5, 3000);
  CHECK(got.result == UPNP_RESULT_RESPONSE && strcmp(got.body, "abcde") == 0);

  /* Interim response, then a body that ends with the connection */
  got = exchange(PIECES("HTTP/1.1 100 Continue\r\n\r\n", "HTTP/1.1 500 Fault\r\n\r\nfault"), 0, 100, 3000);
  CHECK(got.result == UPNP_RESULT_RESPONSE && got.status == 500 && strcmp(got.body, "fault") == 0);

  /* Redirects are reported, not followed */
  got = exchange(PIECES("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:1/\r\nContent-Length: 0\r\n\r\n"), 0, 100,
                 3000);
  CHECK(got.result == UPNP_RESULT_RESPONSE && got.status == 302);

  got = exchange(PIECES("HTTP/1.1 200 OK\r\nContent-Length: 101\r\n\r\n"), 0, 100, 3000);
  CHECK(got.result == UPNP_RESULT_TOO_LARGE);
  got = exchange(PIECES("HTTP/1.1 200 OK\r\n\r\n0123456789", "0"), 0, 10, 3000);
  CHECK(got.result == UPNP_RESULT_TOO_LARGE);
  got = exchange(PIECES("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n", "b\r\n0123456789a\r\n0\r\n\r\n"), 0,
                 10, 3000);
  CHECK(got.result == UPNP_RESULT_TOO_LARGE);

  got = exchange(PIECES("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhe"), 0, 100, 3000);
  CHECK(got.result == UPNP_RESULT_INVALID);
  got = exchange(PIECES("not http\r\n\r\n"), 0, 100, 3000);
  CHECK(got.result == UPNP_RESULT_INVALID);

  got = exchange(PIECES("HTTP/1.1 200 OK\r\n"), 1, 100, 200);
  CHECK(got.result == UPNP_RESULT_TIMEOUT && got.status == 0);

  return 0;
}

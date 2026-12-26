/* Exercise snapshot descriptor ownership when its temporary file cannot be sized. */
#include "configuration.h"
#include "connection.h"
#include "http.h"
#include "snapshot.h"
#include "utils.h"
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

config_t config;

int logger(loglevel_t level, const char *format, ...) {
  (void)level;
  (void)format;
  return 0;
}

int64_t get_time_ms(void) { return 0; }
void http_send_500(connection_t *conn) { (void)conn; }
void send_buffer_register_stream_client(void) {}

void stream_send_http_headers(connection_t *conn, const char *content_type, const char *extra_headers) {
  (void)conn;
  (void)content_type;
  (void)extra_headers;
}

int connection_queue_file(connection_t *conn, int file_fd, off_t file_offset, size_t file_size) {
  (void)conn;
  (void)file_fd;
  (void)file_offset;
  (void)file_size;
  return -1;
}

int main(void) {
  signal(SIGXFSZ, SIG_IGN);
  struct rlimit limit;
  assert(getrlimit(RLIMIT_FSIZE, &limit) == 0);
  limit.rlim_cur = 4096;
  assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);

  snapshot_context_t snapshot;
  assert(snapshot_init(&snapshot) == -1);
  /* Take every descriptor number the failed setup may have given back. Cleanup
   * must not close one that belongs to someone else by now. */
  int fds[16];
  for (int i = 0; i < 16; i++) {
    fds[i] = open("/dev/null", O_RDONLY);
    assert(fds[i] >= 0);
  }
  snapshot_cleanup(&snapshot);
  for (int i = 0; i < 16; i++)
    assert(fcntl(fds[i], F_GETFD) >= 0);
  return 0;
}

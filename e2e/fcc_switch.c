/* Exercise the switch from FCC unicast to multicast with a controlled clock. */
#include "buffer_pool.h"
#include "connection.h"
#include "fcc.h"
#include "fcc_huawei.h"
#include "fcc_telecom.h"
#include "poller.h"
#include "rtp.h"
#include "send_queue.h"
#include "status.h"
#include "stream.h"
#include "utils.h"
#include "worker.h"
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define PAYLOAD_LEN 32
#define MAX_OUTPUT 64
#define MEDIA 33

config_t config;
status_shared_t *status_shared;
int worker_id = -1;

static int64_t now;
static connection_t client;
static service_t service;
static struct sockaddr_in server;
static stream_context_t ctx;
static int server_sock;
static int joins;
static int terminations;
static uint16_t termination_seq;
static char last_reason[64]; /* Reason of the last state change */
static uint16_t output[MAX_OUTPUT];
static int output_count;

int64_t get_time_ms(void) { return now; }

int logger(loglevel_t level, const char *format, ...) {
  (void)level;
  if (strncmp(format, "FCC State:", 10) == 0) {
    va_list args;
    va_start(args, format);
    (void)va_arg(args, const char *);
    (void)va_arg(args, const char *);
    snprintf(last_reason, sizeof(last_reason), "%s", va_arg(args, const char *));
    va_end(args);
  }
  return 0;
}

int mcast_session_join(mcast_session_t *session, stream_context_t *context) {
  (void)session;
  (void)context;
  joins++;
  return 0;
}

int fcc_telecom_send_term_packet(fcc_session_t *fcc, service_t *svc, uint16_t seqn, const char *reason) {
  (void)fcc;
  (void)svc;
  (void)reason;
  terminations++;
  termination_seq = seqn;
  return 0;
}

void worker_cleanup_socket_from_epoll(int epoll_fd, int sock) {
  (void)epoll_fd;
  close(sock);
}

static void record_output(const uint8_t *data) {
  assert(output_count < MAX_OUTPUT);
  output[output_count++] = (uint16_t)((data[0] << 8) | data[1]);
}

int connection_queue_buffer(connection_t *conn, buffer_ref_t *buf) {
  (void)conn;
  record_output((const uint8_t *)buf->data + buf->data_offset);
  return 0;
}

int connection_queue_output(connection_t *conn, const uint8_t *data, size_t len) {
  (void)conn;
  (void)len;
  record_output(data);
  return 0;
}

int stream_process_rtp_payload(stream_context_t *context, buffer_ref_t *buf, stream_media_origin_t origin) {
  (void)origin;
  uint8_t *payload;
  int len;
  uint16_t seq;
  int type = rtp_get_payload((uint8_t *)buf->data + buf->data_offset, (int)buf->data_size, &payload, &len, &seq);
  if (type == 2)
    return 0;
  assert(type == 1);
  buf->data_offset = payload - (uint8_t *)buf->data;
  buf->data_size = (size_t)len;
  return rtp_reorder_insert(&context->reorder, buf, seq, context->conn, 0, NULL);
}

/* Referenced by the linked sources but not reached by the switch */
void status_update_client_state(int status_index, client_state_type_t state) {
  (void)status_index;
  (void)state;
}

void stream_send_http_headers(connection_t *conn, const char *content_type, const char *extra_headers) {
  (void)conn;
  (void)content_type;
  (void)extra_headers;
}

int snapshot_process_packet(snapshot_context_t *snapshot, const uint8_t *payload, int payload_len, connection_t *conn) {
  (void)snapshot;
  (void)payload;
  (void)payload_len;
  (void)conn;
  abort();
}

int connection_set_nonblocking(int fd) {
  (void)fd;
  abort();
}

int set_socket_rcvbuf(int fd, int size) {
  (void)fd;
  (void)size;
  abort();
}

void bind_to_upstream_interface(int sock, const char *ifname) {
  (void)sock;
  (void)ifname;
  abort();
}

const char *get_upstream_interface_for_fcc(const char *override, const char *override_fcc) {
  (void) override;
  (void)override_fcc;
  abort();
}

int poller_add(int pfd, int fd, uint32_t events) {
  (void)pfd;
  (void)fd;
  (void)events;
  abort();
}

void fdmap_set(int fd, connection_t *conn) {
  (void)fd;
  (void)conn;
  abort();
}

int fcc_telecom_initialize_and_request(stream_context_t *context) {
  (void)context;
  abort();
}

int fcc_telecom_handle_server_response(stream_context_t *context, uint8_t *buf, size_t buf_len) {
  (void)context;
  (void)buf;
  (void)buf_len;
  abort();
}

int fcc_huawei_initialize_and_request(stream_context_t *context) {
  (void)context;
  abort();
}

int fcc_huawei_handle_server_response(stream_context_t *context, uint8_t *buf, int buf_len) {
  (void)context;
  (void)buf;
  (void)buf_len;
  abort();
}

int fcc_huawei_send_term_packet(fcc_session_t *fcc, service_t *svc, uint16_t seqn, const char *reason) {
  (void)fcc;
  (void)svc;
  (void)seqn;
  (void)reason;
  abort();
}

static size_t make_rtp(uint8_t *packet, uint8_t payload_type, uint16_t seq) {
  memset(packet, 0, 12 + PAYLOAD_LEN);
  packet[0] = 0x80;
  packet[1] = payload_type;
  packet[2] = packet[12] = (uint8_t)(seq >> 8);
  packet[3] = packet[13] = (uint8_t)seq;
  return 12 + PAYLOAD_LEN;
}

static void unicast(uint8_t payload_type, uint16_t seq) {
  uint8_t packet[12 + PAYLOAD_LEN];
  size_t len = make_rtp(packet, payload_type, seq);
  assert(send(server_sock, packet, len, 0) == (ssize_t)len);
  assert(fcc_handle_socket_event(&ctx, ctx.fcc.fcc_sock, now) == 0);
}

static void unicast_range(uint16_t first, uint16_t last) {
  for (uint16_t seq = first; seq != (uint16_t)(last + 1); seq++)
    unicast(MEDIA, seq);
}

static void multicast(uint8_t payload_type, uint16_t seq) {
  buffer_ref_t *buf = buffer_pool_alloc();
  assert(buf);
  buf->data_size = make_rtp(buf->data, payload_type, seq);
  if (ctx.fcc.state == FCC_STATE_MCAST_ACTIVE)
    assert(fcc_handle_mcast_active(&ctx, buf) == 0);
  else
    assert(fcc_handle_mcast_transition(&ctx, buf) == 0);
  buffer_ref_put(buf);
}

static void tick_at(int64_t time) {
  now = time;
  assert(fcc_session_tick(&ctx, now) == 0);
}

static void expect_switched(const char *reason) {
  assert(ctx.fcc.state == FCC_STATE_MCAST_ACTIVE);
  assert(strcmp(last_reason, reason) == 0);
}

/* The client must have received first..last in order, without the lost sequences. */
static void expect_output(uint16_t first, uint16_t last, uint16_t lost_first, uint16_t lost_count) {
  int n = 0;
  for (uint16_t seq = first; seq != (uint16_t)(last + 1); seq++) {
    if ((uint16_t)(seq - lost_first) < lost_count)
      continue;
    assert(n < output_count);
    assert(output[n++] == seq);
  }
  assert(n == output_count);
}

/* A session whose server has accepted the request, at time 1000 */
static void start(void) {
  int socks[2];
  assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, socks) == 0);
  assert(fcntl(socks[0], F_SETFL, O_NONBLOCK) == 0);
  server_sock = socks[1];

  now = 1000;
  joins = terminations = output_count = 0;
  last_reason[0] = '\0';
  client.headers_sent = 1;
  memset(&ctx, 0, sizeof(ctx));
  ctx.conn = &client;
  ctx.service = &service;
  assert(rtp_reorder_init(&ctx.reorder, 0) == 0);
  fcc_session_init(&ctx.fcc);
  ctx.fcc.type = FCC_TYPE_TELECOM;
  ctx.fcc.fcc_sock = socks[0];
  ctx.fcc.fcc_server = &server;
  ctx.fcc.last_data_time = now;
  fcc_session_set_state(&ctx.fcc, FCC_STATE_UNICAST_PENDING, "Accepted");
}

static void stop(void) {
  fcc_session_cleanup(&ctx.fcc, &service, -1);
  rtp_reorder_cleanup(&ctx.reorder);
  close(server_sock);
  assert(terminations == 1); /* Sent exactly once in every case */
  assert(send_buffer_state.pool.num_free == send_buffer_state.pool.num_buffers);
}

static void sync_received(void) {
  assert(fcc_handle_sync_notification(&ctx, 0) == 0);
  assert(ctx.fcc.state == FCC_STATE_MCAST_REQUESTED);
  assert(joins == 1);
}

/* Unicast from first, multicast from first + 20: the switch happens at the packet before
 * the first multicast one, and the client gets every packet once. */
static void switches_at_termination_sequence(uint16_t first) {
  uint16_t mcast = (uint16_t)(first + 20);
  start();
  unicast_range(first, (uint16_t)(first + 9));
  sync_received();
  multicast(MEDIA, mcast);
  assert(terminations == 1);
  assert(termination_seq == (uint16_t)(mcast + 2));
  multicast(MEDIA, (uint16_t)(mcast + 1));
  unicast_range((uint16_t)(first + 10), (uint16_t)(mcast - 2));
  assert(ctx.fcc.state == FCC_STATE_MCAST_REQUESTED);
  unicast(MEDIA, (uint16_t)(mcast - 1));
  expect_switched("Reached termination sequence");

  /* The FCC sockets stay until the packets held back during the transition are sent */
  tick_at(now + 1);
  assert(ctx.fcc.fcc_sock >= 0);
  multicast(MEDIA, (uint16_t)(mcast + 2));
  expect_output(first, (uint16_t)(mcast + 2), 0, 0);
  tick_at(now + 1);
  assert(ctx.fcc.fcc_sock < 0);
  stop();
}

/* The packet before the first multicast one is lost, but a later one shows that unicast is past it. */
static void switches_despite_loss_before_termination(void) {
  start();
  unicast_range(100, 109);
  sync_received();
  multicast(MEDIA, 120);
  unicast_range(110, 118);
  assert(ctx.fcc.state == FCC_STATE_MCAST_REQUESTED);
  unicast(MEDIA, 120);
  expect_switched("Reached termination sequence");
  multicast(MEDIA, 121);
  expect_output(100, 121, 119, 1);
  stop();
}

static void switches_when_unicast_is_already_ahead(void) {
  start();
  unicast_range(100, 125);
  sync_received();
  multicast(MEDIA, 120);
  expect_switched("Reached termination sequence");
  for (uint16_t seq = 121; seq <= 127; seq++)
    multicast(MEDIA, seq);
  expect_output(100, 127, 0, 0);
  stop();
}

/* FEC packets have their own numbering, on both unicast and multicast. */
static void ignores_fec_sequences(void) {
  start();
  unicast_range(100, 109);
  sync_received();
  multicast(FEC_PAYLOAD_TYPE_1, 105);
  assert(terminations == 0);
  multicast(MEDIA, 120);
  assert(termination_seq == 122);
  unicast(FEC_PAYLOAD_TYPE_1, 500);
  unicast(FEC_PAYLOAD_TYPE_2, 119);
  assert(ctx.fcc.state == FCC_STATE_MCAST_REQUESTED);
  unicast_range(110, 119);
  expect_switched("Reached termination sequence");
  multicast(MEDIA, 121);
  expect_output(100, 121, 0, 0);
  stop();
}

/* The end of the burst is lost: the switch waits for 100 ms without unicast. */
static void switches_after_tail_loss(void) {
  start();
  unicast_range(100, 109);
  sync_received();
  now = 2000;
  multicast(MEDIA, 120);
  now = 2060;
  unicast_range(110, 115);
  tick_at(2159);
  assert(ctx.fcc.state == FCC_STATE_MCAST_REQUESTED);
  tick_at(2160);
  expect_switched("Unicast tail timeout");
  assert(joins == 1);
  for (uint16_t seq = 121; seq <= 160; seq++)
    multicast(MEDIA, seq);
  expect_output(100, 160, 116, 4);
  stop();
}

/* A gap before the termination does not count towards the 100 ms. */
static void tail_timeout_starts_at_termination(void) {
  start();
  unicast_range(100, 109);
  sync_received();
  tick_at(1900);
  assert(ctx.fcc.state == FCC_STATE_MCAST_REQUESTED);
  multicast(MEDIA, 120);
  tick_at(1999);
  assert(ctx.fcc.state == FCC_STATE_MCAST_REQUESTED);
  tick_at(2000);
  expect_switched("Unicast tail timeout");
  stop();
}

/* Without a termination nothing says that the burst is over, so only an interruption of a
 * second ends it. */
static void falls_back_when_unicast_is_interrupted(int synced) {
  start();
  unicast_range(100, 109);
  if (synced)
    sync_received();
  fcc_state_t state = ctx.fcc.state;
  tick_at(1999);
  assert(ctx.fcc.state == state);
  assert(terminations == 0);
  tick_at(2000);
  expect_switched("Unicast interrupted");
  assert(terminations == 1);
  assert(termination_seq == 0);
  assert(joins > 0);
  stop();
}

int main(void) {
  config.buffer_pool_max_size = 4096;
  assert(send_buffer_init() == 0);
  switches_at_termination_sequence(100);
  switches_at_termination_sequence(65520); /* The sequence wraps before the first multicast packet */
  switches_at_termination_sequence(65516); /* The first multicast packet is sequence 0 */
  switches_despite_loss_before_termination();
  switches_when_unicast_is_already_ahead();
  ignores_fec_sequences();
  switches_after_tail_loss();
  tail_timeout_starts_at_termination();
  falls_back_when_unicast_is_interrupted(0);
  falls_back_when_unicast_is_interrupted(1);
  send_buffer_cleanup();
  return 0;
}

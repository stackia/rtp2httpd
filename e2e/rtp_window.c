/* Exercise the RTP reorder window and FEC recovery with real pool buffers. */
#include <stdlib.h>

/* Fail window allocations on demand to check that streaming survives them. */
static int fail_calloc;
static void *test_calloc(size_t count, size_t size) { return fail_calloc ? NULL : calloc(count, size); }
#define calloc test_calloc
#include "../src/rtp_reorder.c"
#undef calloc

#include "rs_fec.h"
#include "send_queue.h"
#include "status.h"
#include <assert.h>

#define PAYLOAD_LEN 32
#define RTP_LEN (12 + PAYLOAD_LEN)
#define MAX_OUTPUT 4096

config_t config;
status_shared_t *status_shared;
int worker_id = -1;

static connection_t client;
static uint16_t output[MAX_OUTPUT];
static int output_count;

int logger(loglevel_t level, const char *format, ...) {
  (void)level;
  (void)format;
  return 0;
}

void stream_send_http_headers(connection_t *conn, const char *content_type, const char *extra_headers) {
  (void)conn;
  (void)content_type;
  (void)extra_headers;
}

int stream_payload_is_mpegts(const uint8_t *payload, int payload_len) {
  (void)payload;
  (void)payload_len;
  return 0;
}

int snapshot_process_packet(snapshot_context_t *ctx, const uint8_t *payload, int payload_len, connection_t *conn) {
  (void)ctx;
  (void)payload;
  (void)payload_len;
  (void)conn;
  return -1;
}

/* Payload bytes depend on both sequence and position, so a mixed-up packet or a
 * wrong recovery cannot pass. */
static uint8_t payload_byte(uint16_t seq, int i) { return (uint8_t)(seq * 7 + (seq >> 8) + i * 13); }

static void record_output(const uint8_t *data, size_t len) {
  assert(len == PAYLOAD_LEN);
  uint16_t seq = (uint16_t)((data[0] << 8) | data[1]);
  for (int i = 2; i < PAYLOAD_LEN; i++)
    assert(data[i] == payload_byte(seq, i));
  assert(output_count < MAX_OUTPUT);
  output[output_count++] = seq;
}

int connection_queue_buffer(connection_t *conn, buffer_ref_t *buf) {
  (void)conn;
  record_output((const uint8_t *)buf->data + buf->data_offset, buf->data_size);
  return 0;
}

int connection_queue_output(connection_t *conn, const uint8_t *data, size_t len) {
  (void)conn;
  record_output(data, len);
  return 0;
}

static void make_rtp(uint8_t *packet, uint16_t seq) {
  memset(packet, 0, 12);
  packet[0] = 0x80;
  packet[1] = 33;
  packet[2] = packet[12] = (uint8_t)(seq >> 8);
  packet[3] = packet[13] = (uint8_t)seq;
  for (int i = 2; i < PAYLOAD_LEN; i++)
    packet[12 + i] = payload_byte(seq, i);
}

typedef struct {
  rtp_reorder_t reorder;
  fec_context_t fec;
} stream_t;

static void stream_start(stream_t *s, uint16_t fec_port) {
  output_count = 0;
  client.headers_sent = 1;
  assert(rtp_reorder_init(&s->reorder, fec_port > 0) == 0);
  fec_init(&s->fec, fec_port, &s->reorder);
}

static void stream_stop(stream_t *s) {
  fec_cleanup(&s->fec);
  rtp_reorder_cleanup(&s->reorder);
  assert(send_buffer_state.pool.num_free == send_buffer_state.pool.num_buffers);
}

static void feed(stream_t *s, uint16_t seq) {
  buffer_ref_t *buf = buffer_pool_alloc();
  assert(buf);
  make_rtp(buf->data, seq);
  buf->data_offset = 12;
  buf->data_size = PAYLOAD_LEN;
  rtp_reorder_insert(&s->reorder, buf, seq, &client, 0, s->fec.initialized ? &s->fec : NULL);
  buffer_ref_put(buf);
}

static void feed_fec(stream_t *s, uint16_t begin, uint16_t end, uint8_t m, uint8_t index, const uint8_t *parity) {
  uint8_t packet[12 + sizeof(fec_packet_header_t) + RTP_LEN] = {0x80, FEC_PAYLOAD_TYPE_1};
  fec_packet_header_t header = {.rtp_begin_seq = htons(begin),
                                .rtp_end_seq = htons(end),
                                .redund_num = m,
                                .redund_idx = index,
                                .fec_len = htons(RTP_LEN),
                                .rtp_len = htons(RTP_LEN)};
  memcpy(packet + 12, &header, sizeof(header));
  if (parity)
    memcpy(packet + 12 + sizeof(header), parity, RTP_LEN);
  assert(fec_process_packet(&s->fec, packet, sizeof(packet)) == 0);
}

static uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t product = 0;
  for (; b; b >>= 1) {
    if (b & 1)
      product ^= a;
    a = (uint8_t)((a << 1) ^ (a & 0x80 ? 0x1d : 0));
  }
  return product;
}

/* Send the m parity packets for the group starting at begin */
static void feed_parity(stream_t *s, uint16_t begin, int k, int m) {
  rs_fec_t *code = rs_fec_new(k, m);
  assert(code);
  for (int row = 0; row < m; row++) {
    uint8_t parity[RTP_LEN] = {0};
    for (int col = 0; col < k; col++) {
      uint8_t packet[RTP_LEN];
      make_rtp(packet, (uint16_t)(begin + col));
      for (int i = 0; i < RTP_LEN; i++)
        parity[i] ^= gf_mul(code->en_GM[row][col], packet[i]);
    }
    feed_fec(s, begin, (uint16_t)(begin + k - 1), (uint8_t)m, (uint8_t)row, parity);
  }
  rs_fec_free(code);
}

/* The output must be first..last in order without the listed sequences. */
static void expect_output(uint16_t first, uint16_t last, const uint16_t *missing, int missing_count) {
  int n = 0;
  for (uint16_t seq = first;; seq++) {
    int skip = 0;
    for (int i = 0; i < missing_count; i++)
      skip |= missing[i] == seq;
    if (!skip) {
      assert(n < output_count);
      assert(output[n] == seq);
      n++;
    }
    if (seq == last)
      break;
  }
  assert(n == output_count);
}

/* FEC keeps delivered packets in their slots. A lost packet must not be
 * replaced by the one delivered there a full window earlier. */
static void skipped_loss_does_not_replay(void) {
  stream_t s;
  stream_start(&s, 5000);
  for (int seq = 0; seq < 2000; seq++) {
    if (seq != 700)
      feed(&s, (uint16_t)seq);
  }
  expect_output(0, 1999, (uint16_t[]){700}, 1);
  assert(s.reorder.count == 0);
  assert(s.fec.packets_lost == 1);
  stream_stop(&s);
}

static void without_fec_window_stays_small(void) {
  stream_t s;
  stream_start(&s, 0);
  for (int seq = 0; seq < 200; seq++) {
    if (seq != 50)
      feed(&s, (uint16_t)seq);
  }
  expect_output(0, 199, (uint16_t[]){50}, 1);
  assert(s.reorder.window_size == RTP_REORDER_WINDOW_SIZE_SMALL);
  assert(send_buffer_state.pool.num_free == send_buffer_state.pool.num_buffers); /* Nothing is retained */
  stream_stop(&s);
}

/* The first FEC packet arrives while the window holds out-of-order packets
 * around a sequence wrap. */
static void activation_keeps_buffered_packets(int collecting) {
  const uint16_t start = 65516;
  const int sent = collecting ? 4 : 30;
  stream_t s;
  stream_start(&s, 0);
  for (int i = 0; i < sent; i++) {
    if (i != 2 && i != 10)
      feed(&s, (uint16_t)(start + i));
    if (i == 9 || (collecting && i == 3))
      feed(&s, (uint16_t)(start + 2));
  }
  uint16_t count = s.reorder.count;
  uint8_t phase = s.reorder.phase;
  assert(count > 0 && phase == (collecting ? 1 : 2));
  feed_fec(&s, (uint16_t)(start - 100), (uint16_t)(start - 91), 1, 0, NULL); /* Expired group */
  assert(s.reorder.window_size == RTP_REORDER_WINDOW_SIZE_LARGE);
  assert(s.reorder.count == count && s.reorder.phase == phase);
  for (int i = sent; i < 60; i++) {
    if (i != 10)
      feed(&s, (uint16_t)(start + i));
  }
  feed(&s, (uint16_t)(start + 10));
  expect_output(start, (uint16_t)(start + 59), NULL, 0);
  stream_stop(&s);
}

static void failed_growth_keeps_streaming(void) {
  stream_t s;
  stream_start(&s, 0);
  for (int seq = 0; seq < 20; seq++) {
    if (seq != 15)
      feed(&s, (uint16_t)seq);
  }
  fail_calloc = 1;
  feed_fec(&s, 0, 9, 1, 0, NULL);
  fail_calloc = 0;
  assert(s.reorder.window_size == RTP_REORDER_WINDOW_SIZE_SMALL);
  for (int seq = 20; seq < 200; seq++) {
    if (seq != 100)
      feed(&s, (uint16_t)seq);
  }
  expect_output(0, 199, (uint16_t[]){15, 100}, 2);
  feed_fec(&s, 100, 109, 1, 0, NULL);
  assert(s.reorder.window_size == RTP_REORDER_WINDOW_SIZE_LARGE);
  for (int seq = 200; seq < 800; seq++)
    feed(&s, (uint16_t)seq);
  expect_output(0, 799, (uint16_t[]){15, 100}, 2);
  stream_stop(&s);
}

/* Parity mixed into the media port repairs groups wider than the small window. */
static void inband_fec_recovers(int k, int m) {
  stream_t s;
  stream_start(&s, 0);
  uint16_t begin = (uint16_t)(65536 - k - k / 2); /* A repaired group crosses the wrap */
  for (int group = 0; group < 6; group++) {
    for (int i = 0; i < k; i++) {
      if (group == 0 || (i < 3 || i >= 3 + m))
        feed(&s, (uint16_t)(begin + group * k + i));
    }
    feed_parity(&s, (uint16_t)(begin + group * k), k, m);
  }
  for (int i = 0; i < m; i++) /* Recovery runs when media arrives */
    feed(&s, (uint16_t)(begin + 6 * k + i));
  expect_output(begin, (uint16_t)(begin + 6 * k + m - 1), NULL, 0);
  assert(s.fec.recovery_successes == (uint64_t)(5 * m));
  assert(s.fec.packets_lost == 0);
  stream_stop(&s);
}

/* Many small groups behind an unrecoverable hole evict the group with the hole,
 * whose other packets still have to be delivered. */
static void evicted_group_keeps_undelivered_packets(void) {
  stream_t s;
  stream_start(&s, 5000);
  for (int seq = 0; seq < 1200; seq++) {
    if (seq != 100 && seq != 101)
      feed(&s, (uint16_t)seq);
    if (seq % 10 == 9)
      feed_parity(&s, (uint16_t)(seq - 9), 10, 1);
  }
  expect_output(0, 1199, (uint16_t[]){100, 101}, 2);
  assert(s.reorder.count == 0);
  stream_stop(&s);
}

/* Packets of one group may disagree about m; indexes beyond the first one's
 * have no slot. */
static void inconsistent_group_size_is_ignored(void) {
  stream_t s;
  stream_start(&s, 5000);
  for (int seq = 0; seq < 8; seq++)
    feed(&s, (uint16_t)seq);
  feed_fec(&s, 0, 99, 1, 0, NULL);
  feed_fec(&s, 0, 99, 200, 150, NULL);
  assert(s.fec.groups[0].m == 1 && s.fec.groups[0].fec_received == 1);
  stream_stop(&s);
}

static void clone_continues_at_the_same_position(void) {
  stream_t source;
  stream_start(&source, 0);
  for (int seq = 0; seq < 20; seq++) {
    if (seq != 12)
      feed(&source, (uint16_t)seq);
  }
  stream_t copy = {0};
  assert(rtp_reorder_clone(&copy.reorder, &source.reorder) == 0);
  rtp_reorder_cleanup(&source.reorder);
  for (int seq = 20; seq < 30; seq++)
    feed(&copy, (uint16_t)seq);
  feed(&copy, 12);
  expect_output(0, 29, NULL, 0);
  rtp_reorder_cleanup(&copy.reorder);
  assert(send_buffer_state.pool.num_free == send_buffer_state.pool.num_buffers);
}

int main(void) {
  config.buffer_pool_max_size = 4096;
  assert(send_buffer_init() == 0);
  skipped_loss_does_not_replay();
  without_fec_window_stays_small();
  activation_keeps_buffered_packets(0);
  activation_keeps_buffered_packets(1);
  failed_growth_keeps_streaming();
  inband_fec_recovers(100, 5);
  inband_fec_recovers(40, 3);
  evicted_group_keeps_undelivered_packets();
  inconsistent_group_size_is_ignored();
  clone_continues_at_the_same_position();
  send_buffer_cleanup();
  return 0;
}

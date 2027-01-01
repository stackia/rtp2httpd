#include "rtp.h"
#include "configuration.h"
#include "connection.h"
#include "rtp_fec.h"
#include "stream.h"
#include "utils.h"
#include <stdint.h>
#include <string.h>

#define TS_NULL_PID 0x1FFF

/* Some ZTE catch-up servers put an 8-byte private header starting with "ZX"
 * in front of the TS packets of every datagram. */
#define ZX_HEADER_SIZE 8

static inline void rtp_skip_zx_header(uint8_t **payload, int *size) {
  uint8_t *data = *payload;
  int ts_size = *size - ZX_HEADER_SIZE;

  /* MPEG-TS starts with 0x47, so regular media stops at the first byte. */
  if (likely(ts_size < TS_PACKET_SIZE || data[0] != 'Z'))
    return;
  if (data[1] != 'X' || ts_size % TS_PACKET_SIZE != 0 || !stream_payload_is_mpegts(data + ZX_HEADER_SIZE, ts_size))
    return;

  *payload = data + ZX_HEADER_SIZE;
  *size = ts_size;
}

int rtp_get_payload(uint8_t *buf, int recv_len, uint8_t **payload, int *size, uint16_t *seqn) {
  int payloadstart, payloadlength;
  uint8_t flags;
  uint8_t payload_type;

  /* Check if this is an RTP packet (version 2, minimum size 12 bytes) */
  if (likely(recv_len >= 12) && likely((buf[0] & 0xC0) == 0x80)) {
    /* RTP packet detected - strip RTP header and return payload */

    /* Extract and check payload type */
    payload_type = buf[1] & 0x7F;
    if (unlikely(fec_is_payload_type(payload_type))) {
      /* FEC packet detected - return special code for caller to handle */
      *payload = buf;
      *size = recv_len;
      return 2; /* FEC packet */
    }

    /* Extract sequence number if requested */
    if (seqn) {
      uint16_t seq_be;
      memcpy(&seq_be, buf + 2, sizeof(seq_be));
      *seqn = ntohs(seq_be);
    }

    /* Cache first byte to reduce memory access */
    flags = buf[0];

    payloadstart = 12;                  /* basic RTP header length */
    payloadstart += (flags & 0x0F) * 4; /*CSRC headers*/
    if (unlikely(payloadstart > recv_len)) {
      logger(LOG_DEBUG, "Malformed RTP packet: CSRC headers exceed packet size");
      return -1;
    }

    /* Extension header is uncommon in most RTP streams */
    if (unlikely(flags & 0x10)) { /*Extension header*/
      /* Validate extension header doesn't exceed packet bounds */
      if (unlikely(payloadstart + 4 > recv_len)) {
        logger(LOG_DEBUG, "Malformed RTP packet: extension header truncated");
        return -1;
      }
      uint16_t ext_len_be;
      memcpy(&ext_len_be, buf + payloadstart + 2, sizeof(ext_len_be));
      uint16_t ext_len = ntohs(ext_len_be);
      if (unlikely(ext_len > (recv_len - payloadstart - 4) / 4)) {
        logger(LOG_DEBUG, "Malformed RTP packet: extension data truncated");
        return -1;
      }
      payloadstart += 4 + 4 * ext_len;
    }

    payloadlength = recv_len - payloadstart;

    /* Padding is uncommon in most RTP streams */
    if (unlikely(flags & 0x20)) { /*Padding*/
      payloadlength -= buf[recv_len - 1];
      /*last octet indicate padding length*/
    }

    /* Validate final payload bounds */
    if (unlikely(payloadlength <= 0) || unlikely(payloadstart + payloadlength > recv_len)) {
      logger(LOG_DEBUG, "Malformed RTP packet: invalid payload length");
      return -1;
    }

    *payload = buf + payloadstart;
    *size = payloadlength;
    rtp_skip_zx_header(payload, size);
    return 1; /* RTP packet */
  } else {
    /* Not an RTP packet - treat entire packet as payload */
    *payload = buf;
    *size = recv_len;
    rtp_skip_zx_header(payload, size);
    return 0; /* Non-RTP packet */
  }
}

static int ts_payload_has_null_packets(const uint8_t *data, size_t len) {
  if (!data || len < TS_PACKET_SIZE || (len % TS_PACKET_SIZE) != 0 || data[0] != TS_SYNC_BYTE)
    return 0;

  int has_null = 0;
  for (size_t off = 0; off < len; off += TS_PACKET_SIZE) {
    if (unlikely(data[off] != TS_SYNC_BYTE))
      return 0;
    uint16_t pid = (uint16_t)(((data[off + 1] & 0x1F) << 8) | data[off + 2]);
    if (pid == TS_NULL_PID)
      has_null = 1;
  }
  return has_null;
}

size_t rtp_copy_strip_ts_nulls(uint8_t *dst, const uint8_t *src, size_t len) {
  if (!ts_payload_has_null_packets(src, len)) {
    memcpy(dst, src, len);
    return len;
  }

  size_t out_len = 0;
  for (size_t off = 0; off < len; off += TS_PACKET_SIZE) {
    uint16_t pid = (uint16_t)(((src[off + 1] & 0x1F) << 8) | src[off + 2]);
    if (pid == TS_NULL_PID)
      continue;
    memcpy(dst + out_len, src + off, TS_PACKET_SIZE);
    out_len += TS_PACKET_SIZE;
  }
  return out_len;
}

int rtp_queue_raw_payload(connection_t *conn, const uint8_t *data, size_t len) {
  if (!data || len == 0)
    return 0;

  if (config.strip_ts_null_packets && ts_payload_has_null_packets(data, len)) {
    uint8_t scratch[TS_PACKET_SIZE * 8];
    size_t out_len = 0;
    size_t total_queued = 0;

    for (size_t off = 0; off < len; off += TS_PACKET_SIZE) {
      uint16_t pid = (uint16_t)(((data[off + 1] & 0x1F) << 8) | data[off + 2]);
      if (pid == TS_NULL_PID)
        continue;
      memcpy(scratch + out_len, data + off, TS_PACKET_SIZE);
      out_len += TS_PACKET_SIZE;
      if (out_len == sizeof(scratch)) {
        if (!conn->headers_sent)
          stream_send_http_headers(conn, "video/mp2t", NULL);
        if (connection_queue_output(conn, scratch, out_len) < 0)
          return -1;
        total_queued += out_len;
        out_len = 0;
      }
    }

    if (out_len > 0) {
      if (!conn->headers_sent)
        stream_send_http_headers(conn, "video/mp2t", NULL);
      if (connection_queue_output(conn, scratch, out_len) < 0)
        return -1;
      total_queued += out_len;
    }
    return (int)total_queued;
  }

  if (!conn->headers_sent) {
    stream_send_http_headers(conn, "video/mp2t", NULL);
  }
  return connection_queue_output(conn, data, len) == 0 ? (int)len : -1;
}

int rtp_queue_buf_direct(connection_t *conn, buffer_ref_t *buf_ref) {
  if (config.strip_ts_null_packets) {
    const uint8_t *data = (const uint8_t *)buf_ref->data + buf_ref->data_offset;
    if (ts_payload_has_null_packets(data, buf_ref->data_size)) {
      return rtp_queue_raw_payload(conn, data, buf_ref->data_size);
    }
  }

  /* Send headers lazily on first data packet */
  if (!conn->headers_sent) {
    stream_send_http_headers(conn, "video/mp2t", NULL);
  }

  /* Queue for sending */
  if (connection_queue_buffer(conn, buf_ref) == 0) {
    return (int)buf_ref->data_size;
  }
  return -1;
}

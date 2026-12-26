#include "rtp_reorder.h"
#include "connection.h"
#include "http.h"
#include "rtp.h"
#include "rtp_fec.h"
#include "snapshot.h"
#include "stream.h"
#include "utils.h"
#include <stdlib.h>
#include <string.h>

int rtp_reorder_init(rtp_reorder_t *r, int use_fec) {
  memset(r, 0, sizeof(*r));

  r->window_size = use_fec ? RTP_REORDER_WINDOW_SIZE_LARGE : RTP_REORDER_WINDOW_SIZE_SMALL;
  r->window_mask = r->window_size - 1;

  /* Allocate slot arrays */
  r->slots = calloc(r->window_size, sizeof(buffer_ref_t *));
  if (!r->slots) {
    return -1;
  }

  r->seq = calloc(r->window_size, sizeof(uint16_t));
  if (!r->seq) {
    free(r->slots);
    r->slots = NULL;
    return -1;
  }

  r->name = "client";
  r->initialized = 1;
  /* phase starts at 0, transitions to 1 (collecting) then 2 (active)
   * when packets arrive */
  return 0;
}

/* Log the pending run of lost packets as a single line */
static void loss_log_flush(rtp_reorder_t *r) {
  if (!r->lost_run)
    return;
  if (r->quiet) {
    /* Reported by the window this one duplicates */
  } else if (r->lost_run == 1) {
    logger(LOG_DEBUG, "RTP reorder (%s): Lost 1 packet (seq %u)", r->name, r->lost_first);
  } else {
    logger(LOG_DEBUG, "RTP reorder (%s): Lost %u packets (seq %u-%u)", r->name, r->lost_run, r->lost_first,
           r->lost_last);
  }
  r->lost_run = 0;
}

/* Record a skipped sequence. Consecutive skips across calls (a large gap is
 * skipped one slot per arriving packet) extend the same run. */
static void loss_note(rtp_reorder_t *r, uint16_t seq) {
  if (r->lost_run && seq == (uint16_t)(r->lost_last + 1)) {
    r->lost_last = seq;
    r->lost_run++;
    return;
  }
  loss_log_flush(r);
  r->lost_first = seq;
  r->lost_last = seq;
  r->lost_run = 1;
}

void rtp_reorder_cleanup(rtp_reorder_t *r) {
  /* Skip if never initialized */
  if (!r->initialized) {
    return;
  }

  loss_log_flush(r);

  if (r->slots) {
    for (int i = 0; i < r->window_size; i++) {
      if (r->slots[i]) {
        buffer_ref_put(r->slots[i]);
        r->slots[i] = NULL;
      }
    }
    free(r->slots);
    r->slots = NULL;
  }

  if (r->seq) {
    free(r->seq);
    r->seq = NULL;
  }

  r->count = 0;
  r->phase = 0;
  r->initialized = 0;
}

int rtp_reorder_grow(rtp_reorder_t *r) {
  if (!r->initialized || r->window_size >= RTP_REORDER_WINDOW_SIZE_LARGE)
    return 0;

  uint16_t new_mask = RTP_REORDER_WINDOW_SIZE_LARGE - 1;
  buffer_ref_t **new_slots = calloc(RTP_REORDER_WINDOW_SIZE_LARGE, sizeof(*new_slots));
  uint16_t *new_seq = calloc(RTP_REORDER_WINDOW_SIZE_LARGE, sizeof(*new_seq));
  if (!new_slots || !new_seq) {
    free(new_slots);
    free(new_seq);
    logger(LOG_WARN, "RTP reorder (%s): Cannot widen window for FEC, recovery is limited", r->name);
    return -1;
  }

  /* Sequences in different slots of the small ring also differ modulo the
   * larger power of two, so they cannot collide. */
  for (int i = 0; i < r->window_size; i++) {
    if (!r->slots[i])
      continue;
    int slot = r->seq[i] & new_mask;
    new_slots[slot] = r->slots[i];
    new_seq[slot] = r->seq[i];
  }
  free(r->slots);
  free(r->seq);
  r->slots = new_slots;
  r->seq = new_seq;

  logger(LOG_DEBUG, "RTP reorder (%s): Window widened from %u to %d packets for FEC", r->name, r->window_size,
         RTP_REORDER_WINDOW_SIZE_LARGE);
  r->window_size = RTP_REORDER_WINDOW_SIZE_LARGE;
  r->window_mask = new_mask;
  return 0;
}

int rtp_reorder_clone(rtp_reorder_t *dst, const rtp_reorder_t *src) {
  if (rtp_reorder_init(dst, src->window_size == RTP_REORDER_WINDOW_SIZE_LARGE) < 0)
    return -1;

  dst->base_seq = src->base_seq;
  dst->phase = src->phase;
  dst->count = src->count;
  for (int i = 0; i < src->window_size; i++) {
    if (!src->slots[i])
      continue;
    dst->seq[i] = src->seq[i];
    dst->slots[i] = buffer_ref_view(src->slots[i]);
    if (!dst->slots[i]) {
      rtp_reorder_cleanup(dst);
      return -1;
    }
  }
  return 0;
}

/* Put an undelivered packet into its slot, replacing a delivered one that was
 * kept there for FEC */
static inline void store_packet(rtp_reorder_t *r, buffer_ref_t *buf_ref, uint16_t seqn) {
  int slot = seqn & r->window_mask;
  buffer_ref_put(r->slots[slot]);
  buffer_ref_get(buf_ref);
  r->slots[slot] = buf_ref;
  r->seq[slot] = seqn;
  r->count++;
}

/* Deliver single packet from buffer_ref */
static int deliver_packet(rtp_reorder_t *r, buffer_ref_t *buf, connection_t *conn, int is_snapshot) {
  if (unlikely(r->lost_run))
    loss_log_flush(r);
  if (r->deliver)
    return r->deliver(r->deliver_arg, buf);
  if (is_snapshot) {
    return snapshot_process_packet(&conn->stream.snapshot, (uint8_t *)buf->data + buf->data_offset, (int)buf->data_size,
                                   conn);
  }
  return rtp_queue_buf_direct(conn, buf);
}

/* Deliver raw packet data (used for FEC-recovered packets) */
static int deliver_raw_packet(uint8_t *data, int len, connection_t *conn, int is_snapshot) {
  if (is_snapshot) {
    return snapshot_process_packet(&conn->stream.snapshot, data, len, conn);
  }
  /* Send headers lazily on first data packet (same as rtp_queue_buf_direct) */
  if (!conn->headers_sent) {
    stream_send_http_headers(conn, "video/mp2t", NULL);
  }
  return connection_queue_output(conn, data, len) == 0 ? len : -1;
}

/* Flush consecutive packets, stop at hole
 * log_recovery: if true, log "Recovered" message (for Phase 2 reordering)
 * fec: FEC context, if non-NULL and enabled, keep buffer refs for FEC recovery */
static int flush_consecutive(rtp_reorder_t *r, connection_t *conn, int is_snapshot, int log_recovery,
                             fec_context_t *fec) {
  int total_bytes = 0;
  int flushed = 0;
  uint16_t start_seq = r->base_seq;
  int keep_for_fec = fec && fec_is_enabled(fec);

  while (r->count > 0) {
    int slot = r->base_seq & r->window_mask;
    buffer_ref_t *buf = r->slots[slot];

    /* Hole, stop. With FEC, delivered buffers stay in their slots until the
     * ring wraps, so a slot only counts if it holds this sequence. */
    if (!buf || r->seq[slot] != r->base_seq)
      break;

    int bytes = deliver_packet(r, buf, conn, is_snapshot);
    if (bytes > 0)
      total_bytes += bytes;

    if (keep_for_fec) {
      /* FEC enabled: keep buffer in slot for potential FEC recovery.
       * Slot will be overwritten when ring buffer wraps around. */
    } else {
      /* FEC disabled: release buffer immediately for efficiency */
      buffer_ref_put(buf);
      r->slots[slot] = NULL;
    }
    r->base_seq++;
    r->count--;
    flushed++;
  }

  if (log_recovery && flushed > 1 && !r->quiet) {
    logger(LOG_DEBUG, "RTP reorder (%s): Recovered %d out-of-order packets (seq %u-%u)", r->name, flushed, start_seq,
           (uint16_t)(r->base_seq - 1));
  }

  /* Release expired FEC groups when base_seq advances past their end_seq.
   * This frees both FEC parity data and RTP buffers that are no longer needed. */
  if (fec && fec->min_end_seq_valid && (int16_t)(r->base_seq - fec->min_end_seq) > 0) {
    fec_release_expired_groups(fec, r->base_seq);
  }

  return total_bytes;
}

/* Force flush to make room */
static int force_flush_until(rtp_reorder_t *r, uint16_t target_seq, connection_t *conn, int is_snapshot,
                             fec_context_t *fec) {
  int total_bytes = 0;
  int lost_count = 0;

  while ((int16_t)(target_seq - r->base_seq) >= r->window_size) {
    int slot = r->base_seq & r->window_mask;
    buffer_ref_t *buf = r->slots[slot];

    /* With FEC, a missing sequence can find the delivered packet from the
     * previous ring turn in its slot */
    if (buf && r->seq[slot] == r->base_seq) {
      int bytes = deliver_packet(r, buf, conn, is_snapshot);
      if (bytes > 0)
        total_bytes += bytes;
      r->count--;
    } else {
      loss_note(r, r->base_seq);
      lost_count++;
    }
    buffer_ref_put(buf);
    r->slots[slot] = NULL;

    r->base_seq++;
  }

  if (lost_count > 0 && fec) {
    fec->packets_lost += lost_count;
  }

  return total_bytes;
}

int rtp_reorder_insert(rtp_reorder_t *r, buffer_ref_t *buf_ref, uint16_t seqn, connection_t *conn, int is_snapshot,
                       fec_context_t *fec) {
  int total_bytes = 0;
  int slot = seqn & r->window_mask;

  /* Phase 0/1: collect initial packets. base_seq dynamically tracks the minimum
   * sequence seen so far. */
  if (unlikely(r->phase < 2)) {
    if (r->phase == 0) {
      r->base_seq = seqn;
      r->phase = 1;
    }

    if (!r->slots[slot]) {
      store_packet(r, buf_ref, seqn);
      if ((int16_t)(seqn - r->base_seq) < 0)
        r->base_seq = seqn;
    }

    /* Collected enough? Start delivering from base_seq */
    if (r->count >= RTP_REORDER_INIT_COLLECT) {
      r->phase = 2; /* Enter active phase */

      logger(LOG_DEBUG, "RTP reorder (%s): Init complete, base_seq=%u (%d packets collected)", r->name, r->base_seq,
             r->count);

      /* Flush consecutive from base_seq (already the minimum)
       * Don't log "Recovered" - this is normal init, not reordering */
      total_bytes += flush_consecutive(r, conn, is_snapshot, 0, fec);
    }
    return total_bytes;
  }

  /* Phase 2: Active reordering (phase == 2) */
  int16_t seq_diff = (int16_t)(seqn - r->base_seq);

  /* Case 1: Expected sequence -> store and flush */
  if (likely(seq_diff == 0)) {
    /* In-order traffic without FEC has nothing to retain in the window. */
    if (likely(r->count == 0) && !(fec && fec_is_enabled(fec)) && !r->slots[slot]) {
      int bytes = deliver_packet(r, buf_ref, conn, is_snapshot);
      r->base_seq++;
      return bytes;
    }
    store_packet(r, buf_ref, seqn);

    /* flush_consecutive will deliver this packet and any following ones */
    return flush_consecutive(r, conn, is_snapshot, 1, fec);
  }

  /* Case 2: Late/duplicate packet -> silently drop */
  if (seq_diff < 0) {
    return 0;
  }

  /* Case 3: Beyond window -> force flush */
  if (seq_diff >= r->window_size) {
    total_bytes += force_flush_until(r, seqn, conn, is_snapshot, fec);
  }

  /* Duplicate packet -> silently drop. This is normal in some network
   * environments where upstream devices send redundant packets for reliability. */
  if (r->slots[slot] && r->seq[slot] == seqn) {
    return total_bytes;
  }
  store_packet(r, buf_ref, seqn);

  /* A forced flush can leave base_seq on a packet that has already arrived.
   * Deliver from there; otherwise every later packet would arrive exactly one
   * window ahead and stay on the forced path, adding a window of latency for
   * the rest of the stream. */
  int base_slot = r->base_seq & r->window_mask;
  if (r->slots[base_slot] && r->seq[base_slot] == r->base_seq) {
    total_bytes += flush_consecutive(r, conn, is_snapshot, 0, fec);
  }

  /* Case 4: Try FEC recovery for base_seq (hole detected)
   * Now that this packet is stored, we have more data available for recovery.
   * Try to recover the missing base_seq packet using FEC. */
  if (fec && fec_is_enabled(fec) && r->count > 0) {
    uint8_t *recovered_data = NULL;
    int recovered_len = 0;

    if (fec_attempt_recovery(fec, r->base_seq, &recovered_data, &recovered_len) == 0) {
      /* Recovery succeeded! Deliver the recovered packet */
      int bytes = deliver_raw_packet(recovered_data, recovered_len, conn, is_snapshot);
      if (bytes > 0)
        total_bytes += bytes;
      free(recovered_data);

      /* Advance base_seq past the recovered packet */
      r->base_seq++;

      /* Flush consecutive packets (including the just-stored packet if now
       * consecutive) */
      total_bytes += flush_consecutive(r, conn, is_snapshot, 0, fec);
    }
  }

  return total_bytes;
}

int rtp_reorder_drain(rtp_reorder_t *r, connection_t *conn, int is_snapshot, fec_context_t *fec) {
  if (!r->initialized || r->phase == 0) {
    return 0;
  }

  int total_bytes = 0;
  int lost_count = 0;
  int keep_for_fec = fec && fec_is_enabled(fec);

  /* count tracks undelivered packets; delivered ones may stay in slots for FEC,
   * so match the slot's sequence before delivering. */
  for (int i = 0; i < r->window_size && r->count > 0; i++) {
    int slot = r->base_seq & r->window_mask;
    buffer_ref_t *buf = r->slots[slot];

    if (buf && r->seq[slot] == r->base_seq) {
      int bytes = deliver_packet(r, buf, conn, is_snapshot);
      if (bytes > 0)
        total_bytes += bytes;
      if (!keep_for_fec) {
        buffer_ref_put(buf);
        r->slots[slot] = NULL;
      }
      r->count--;
    } else {
      loss_note(r, r->base_seq);
      lost_count++;
    }
    r->base_seq++;
  }

  r->phase = 2;
  loss_log_flush(r);

  if (lost_count > 0 && fec) {
    fec->packets_lost += lost_count;
  }

  return total_bytes;
}

buffer_ref_t *rtp_reorder_get(rtp_reorder_t *r, uint16_t seq) {
  int slot = seq & r->window_mask;
  if (r->slots[slot] && r->seq[slot] == seq) {
    return r->slots[slot];
  }
  return NULL;
}

void rtp_reorder_release_range(rtp_reorder_t *r, uint16_t begin_seq, uint16_t end_seq) {
  for (uint16_t seq = begin_seq;; seq++) {
    int slot = seq & r->window_mask;
    /* Packets at or after base_seq still have to be delivered. An evicted group
     * can contain them; an expired one cannot. */
    if (r->slots[slot] && r->seq[slot] == seq && (int16_t)(seq - r->base_seq) < 0) {
      buffer_ref_put(r->slots[slot]);
      r->slots[slot] = NULL;
    }
    if (seq == end_seq)
      break; /* Handle wrap-around */
  }
}

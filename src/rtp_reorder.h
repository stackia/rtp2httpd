#ifndef RTP_REORDER_H
#define RTP_REORDER_H

#include "buffer_pool.h"
#include "rtp_fec.h"
#include <stdint.h>

/* Window sizes must be power of 2 for fast modulo (seq & mask) */
#define RTP_REORDER_WINDOW_SIZE_SMALL 32 /* Without FEC: minimal reordering */
/* With FEC: a whole group (k <= 255) must stay buffered until the parity that
 * follows it has arrived and the next packet triggers recovery */
#define RTP_REORDER_WINDOW_SIZE_LARGE 512

/*
 * Number of packets to collect before determining base sequence.
 *
 * Some upstream multicast devices (e.g., Huawei switches) may forward
 * the first packet via software path while subsequent packets go through
 * hardware fast-path, causing the first few packets to arrive out of order.
 * By collecting initial packets before deciding the base sequence, we can
 * properly reorder them and avoid losing important data like TS PAT/PMT.
 *
 * Reference: https://support.huawei.com/enterprise/zh/doc/EDOC1100334292/9ab6bfc1
 */
#define RTP_REORDER_INIT_COLLECT 8

typedef struct stream_context_s stream_context_t;
typedef struct connection_s connection_t;

typedef struct rtp_reorder_s {
  buffer_ref_t **slots; /* RTP payload buffers (dynamically allocated) */
  uint16_t *seq;        /* Sequence number per slot (dynamically allocated) */
  uint16_t window_size; /* Current window size (32 or 512) */
  uint16_t window_mask; /* Fast modulo mask (window_size - 1) */
  uint16_t base_seq;    /* Next expected sequence for delivery */
  uint16_t count;       /* Number of buffered packets */
  uint8_t initialized;  /* Flag: context has been initialized */
  uint8_t phase;        /* 0=not started, 1=collecting, 2=active */
  /* Optional shared-source output. NULL preserves per-client delivery. */
  int (*deliver)(void *arg, buffer_ref_t *buf);
  void *deliver_arg;
  const char *name; /* Log label: "client" or "multicast source" */
  int quiet;        /* Do not log: another window handles the same packets */
  /* Current run of lost sequences, logged as one line once the run ends */
  uint16_t lost_first;
  uint16_t lost_last;
  uint32_t lost_run;
} rtp_reorder_t;

/**
 * Initialize reorder context
 * @param r Reorder context
 * @param use_fec If true, use large window (512) for FEC; otherwise small (32)
 * @return 0 on success, -1 on memory allocation failure
 */
int rtp_reorder_init(rtp_reorder_t *r, int use_fec);
void rtp_reorder_cleanup(rtp_reorder_t *r);

/**
 * Widen a live window to the FEC size
 *
 * Buffered packets, the delivery position and loss accounting are kept, so the
 * output is unaffected. No-op if the window is already large.
 *
 * @return 0 on success, -1 on memory allocation failure (the window still works
 * at its current size)
 */
int rtp_reorder_grow(rtp_reorder_t *r);

/**
 * Initialize dst as an independent window at the same position as src
 *
 * Buffered packets are shared through views. Output target, log label and
 * loss accounting of src are not copied.
 *
 * @return 0 on success, -1 on memory allocation failure (dst is left
 * uninitialized)
 */
int rtp_reorder_clone(rtp_reorder_t *dst, const rtp_reorder_t *src);

/**
 * Process RTP packet with reordering
 * @param r Reorder context
 * @param buf_ref Buffer reference (already pointing to RTP payload)
 * @param seqn RTP sequence number
 * @param conn Connection object for delivery
 * @param is_snapshot Whether in snapshot mode
 * @param fec FEC context for packet recovery (may be NULL)
 * @return Total bytes delivered, -1 on error
 */
int rtp_reorder_insert(rtp_reorder_t *r, buffer_ref_t *buf_ref, uint16_t seqn, connection_t *conn, int is_snapshot,
                       fec_context_t *fec);

/**
 * Deliver every buffered packet in sequence order, skipping holes
 *
 * Used when no more packets will arrive to fill the holes (e.g. FCC unicast
 * has ended). Afterwards base_seq points past the last delivered packet.
 *
 * @return Total bytes delivered
 */
int rtp_reorder_drain(rtp_reorder_t *r, connection_t *conn, int is_snapshot, fec_context_t *fec);

/**
 * Get packet by sequence number (for FEC recovery)
 * @param r Reorder context
 * @param seq Sequence number to look up
 * @return Buffer reference if found and seq matches, NULL otherwise
 */
buffer_ref_t *rtp_reorder_get(rtp_reorder_t *r, uint16_t seq);

/**
 * Release already delivered RTP buffers in a specific sequence range
 * Used by FEC to free buffers when a group expires or is evicted.
 * @param r Reorder context
 * @param begin_seq First sequence number to release
 * @param end_seq Last sequence number to release (inclusive)
 */
void rtp_reorder_release_range(rtp_reorder_t *r, uint16_t begin_seq, uint16_t end_seq);

#endif /* RTP_REORDER_H */

/**
 * RTP Forward Error Correction (FEC) Module
 *
 * Handles FEC packet reception, group management, and packet recovery
 * for RTP streams that use Reed-Solomon FEC, on a separate multicast port or
 * mixed into the media port.
 */

#include "rtp_fec.h"

#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

#include "buffer_pool.h"
#include "rtp.h"
#include "rtp_reorder.h"
#include "utils.h"

/* Sequence number helpers */
#define SEQ_DIFF(a, b) ((int16_t)((a) - (b)))
#define SEQ_IN_RANGE(seq, begin, end) (SEQ_DIFF((seq), (begin)) >= 0 && SEQ_DIFF((end), (seq)) >= 0)

/**
 * Recalculate min_end_seq from all active groups
 */
static void fec_recalc_min_end_seq(fec_context_t *ctx) {
  ctx->min_end_seq_valid = 0;

  for (int i = 0; i < FEC_MAX_GROUPS; i++) {
    fec_group_t *grp = &ctx->groups[i];
    if (!grp->fec_slots)
      continue;

    if (!ctx->min_end_seq_valid || SEQ_DIFF(grp->end_seq, ctx->min_end_seq) < 0) {
      ctx->min_end_seq = grp->end_seq;
      ctx->min_end_seq_valid = 1;
    }
  }
}

/**
 * Free resources of a single FEC group
 */
static void fec_free_group(fec_group_t *grp) {
  if (!grp->fec_slots)
    return;

  for (int i = 0; i < grp->m; i++)
    free(grp->fec_slots[i].data);
  free(grp->fec_slots);
  grp->fec_slots = NULL;
}

/**
 * Find or create FEC group for given sequence range
 */
static fec_group_t *fec_find_or_create_group(fec_context_t *ctx, uint16_t begin_seq, uint16_t end_seq, int k, int m,
                                             uint16_t rtp_len) {
  /* Skip if group is already expired (base_seq > end_seq).
   * This happens when FEC packets arrive late, after all RTP packets
   * in the group have already been delivered. Creating such a group
   * would be wasteful as it would be immediately released. */
  if (ctx->reorder && SEQ_DIFF(ctx->reorder->base_seq, end_seq) > 0) {
    return NULL;
  }

  if (!ctx->groups) {
    ctx->groups = calloc(FEC_MAX_GROUPS, sizeof(*ctx->groups));
    if (!ctx->groups)
      return NULL;
  }

  /* Look for existing group */
  for (int i = 0; i < FEC_MAX_GROUPS; i++) {
    fec_group_t *grp = &ctx->groups[i];
    if (grp->fec_slots && grp->begin_seq == begin_seq && grp->end_seq == end_seq) {
      return grp;
    }
  }

  /* Find empty slot */
  fec_group_t *new_grp = NULL;
  for (int i = 0; i < FEC_MAX_GROUPS; i++) {
    if (!ctx->groups[i].fec_slots) {
      new_grp = &ctx->groups[i];
      break;
    }
  }

  /* If no empty slot, evict oldest (lowest begin_seq) */
  int evicted = 0;
  if (!new_grp) {
    int oldest_idx = 0;
    int16_t max_diff = 0;
    for (int i = 0; i < FEC_MAX_GROUPS; i++) {
      /* Find group with smallest begin_seq relative to new group */
      int16_t diff = (int16_t)(begin_seq - ctx->groups[i].begin_seq);
      if (diff > max_diff) {
        max_diff = diff;
        oldest_idx = i;
      }
    }
    new_grp = &ctx->groups[oldest_idx];

    /* Release RTP buffers for evicted group */
    if (ctx->reorder) {
      rtp_reorder_release_range(ctx->reorder, new_grp->begin_seq, new_grp->end_seq);
    }

    fec_free_group(new_grp);
    evicted = 1;
  }

  /* Initialize new group */
  memset(new_grp, 0, sizeof(*new_grp));
  new_grp->begin_seq = begin_seq;
  new_grp->end_seq = end_seq;
  new_grp->k = k;
  new_grp->m = m;
  new_grp->rtp_len = rtp_len;

  /* Allocate FEC slots (marks group as active) */
  new_grp->fec_slots = calloc(m, sizeof(fec_packet_t));
  if (!new_grp->fec_slots) {
    return NULL;
  }

  /* Update min_end_seq: new group may have smaller end_seq */
  if (!ctx->min_end_seq_valid || SEQ_DIFF(end_seq, ctx->min_end_seq) < 0) {
    ctx->min_end_seq = end_seq;
    ctx->min_end_seq_valid = 1;
  } else if (evicted) {
    /* Evicted a group, need to recalculate min_end_seq */
    fec_recalc_min_end_seq(ctx);
  }

  return new_grp;
}

void fec_init(fec_context_t *ctx, uint16_t fec_port, rtp_reorder_t *reorder) {
  memset(ctx, 0, sizeof(*ctx));
  ctx->initialized = 1;
  ctx->reorder = reorder;
  ctx->fec_port = fec_port;
}

void fec_cleanup(fec_context_t *ctx) {
  /* Skip if never initialized */
  if (!ctx->initialized) {
    return;
  }

  if (ctx->groups) {
    for (int i = 0; i < FEC_MAX_GROUPS; i++)
      fec_free_group(&ctx->groups[i]);
    free(ctx->groups);
    ctx->groups = NULL;
  }

  /* Free RS decoder */
  if (ctx->rs_decoder) {
    rs_fec_free(ctx->rs_decoder);
    ctx->rs_decoder = NULL;
  }

  /* Log statistics only if FEC was enabled */
  if (fec_is_enabled(ctx) && (ctx->packets_lost > 0 || ctx->recovery_successes > 0)) {
    uint64_t total_loss = ctx->packets_lost + ctx->recovery_successes;
    int recovery_pct = total_loss > 0 ? (int)(ctx->recovery_successes * 100 / total_loss) : 0;
    logger(LOG_INFO, "FEC stats: %lu total loss, %lu recovered (%d%%)", (unsigned long)total_loss,
           (unsigned long)ctx->recovery_successes, recovery_pct);
  }

  /* Mark as not initialized */
  ctx->initialized = 0;
}

/* Fields of a validated FEC packet, in host byte order */
typedef struct {
  uint16_t begin_seq;
  uint16_t end_seq;
  int k;
  int m;
  int redund_idx;
  uint16_t rtp_len;
  uint16_t parity_len;
  const uint8_t *parity;
} fec_packet_info_t;

static int fec_parse_packet(const uint8_t *data, int len, fec_packet_info_t *info) {
  /* Validate minimum length: RTP header (12) + FEC header (12) */
  if (len < 24)
    return -1;

  if ((data[0] & 0xC0) != 0x80 || !fec_is_payload_type(data[1] & 0x7F))
    return -1;

  /* Skip RTP header to get FEC header */
  int rtp_header_len = 12;
  rtp_header_len += (data[0] & 0x0F) * 4; /* CSRC */
  if (data[0] & 0x10) {                   /* Extension */
    if (rtp_header_len + 4 > len) {
      return -1;
    }
    uint16_t ext_len;
    memcpy(&ext_len, data + rtp_header_len + 2, sizeof(ext_len));
    rtp_header_len += 4 + 4 * ntohs(ext_len);
  }

  size_t parity_offset = (size_t)rtp_header_len + sizeof(fec_packet_header_t);
  if (parity_offset > (size_t)len)
    return -1;

  const fec_packet_header_t *hdr = (const fec_packet_header_t *)(data + rtp_header_len);

  info->begin_seq = ntohs(hdr->rtp_begin_seq);
  info->end_seq = ntohs(hdr->rtp_end_seq);
  info->k = SEQ_DIFF(info->end_seq, info->begin_seq) + 1;
  info->m = hdr->redund_num;
  info->redund_idx = hdr->redund_idx;
  info->rtp_len = ntohs(hdr->rtp_len);
  info->parity_len = ntohs(hdr->fec_len);
  info->parity = data + parity_offset;

  if (info->rtp_len < 12 || info->rtp_len > BUFFER_POOL_BUFFER_SIZE) {
    logger(LOG_DEBUG, "FEC: Invalid RTP packet length %u", info->rtp_len);
    return -1;
  }
  if (info->k <= 0 || info->m <= 0) {
    logger(LOG_DEBUG, "FEC: Invalid k=%d or m=%d", info->k, info->m);
    return -1;
  }
  if (info->redund_idx >= info->m) {
    logger(LOG_DEBUG, "FEC: Invalid redund_idx=%d >= m=%d", info->redund_idx, info->m);
    return -1;
  }
  if (parity_offset + info->parity_len > (size_t)len) {
    logger(LOG_DEBUG, "FEC: Truncated FEC data");
    return -1;
  }
  return 0;
}

int fec_packet_is_valid(const uint8_t *data, int len) {
  fec_packet_info_t info;
  return fec_parse_packet(data, len, &info) == 0;
}

void fec_activate(fec_context_t *ctx) {
  if (!ctx->fec_active) {
    ctx->fec_active = 1;
    logger(LOG_INFO, "FEC: Activated (first FEC packet received)");
  }
  if (ctx->reorder)
    rtp_reorder_grow(ctx->reorder);
}

int fec_process_packet(fec_context_t *ctx, const uint8_t *data, int len) {
  fec_packet_info_t info;

  if (fec_parse_packet(data, len, &info) < 0)
    return -1;

  /* Expired groups are not created below, but still prove that FEC is in use. */
  fec_activate(ctx);

  fec_group_t *grp = fec_find_or_create_group(ctx, info.begin_seq, info.end_seq, info.k, info.m, info.rtp_len);
  if (!grp) {
    /* NULL is returned for expired groups (base_seq > end_seq) or allocation
     * failure. Expired groups are common and expected - silently ignore. */
    return 0;
  }

  /* Another packet of this group may have announced a smaller m */
  if (info.redund_idx >= grp->m)
    return 0;

  fec_packet_t *slot = &grp->fec_slots[info.redund_idx];
  if (!slot->received) {
    slot->data = malloc(info.parity_len);
    if (slot->data) {
      memcpy(slot->data, info.parity, info.parity_len);
      slot->data_len = info.parity_len;
      slot->received = 1;
      grp->fec_received++;
    }
  }

  return 0;
}

int fec_attempt_recovery(fec_context_t *ctx, uint16_t seq, uint8_t **recovered_data, int *recovered_len) {
  if (!fec_is_enabled(ctx) || !ctx->reorder || !ctx->groups) {
    return -1;
  }

  rtp_reorder_t *reorder = ctx->reorder;

  /* Find group containing this sequence */
  fec_group_t *grp = NULL;
  for (int i = 0; i < FEC_MAX_GROUPS; i++) {
    if (ctx->groups[i].fec_slots && SEQ_IN_RANGE(seq, ctx->groups[i].begin_seq, ctx->groups[i].end_seq)) {
      grp = &ctx->groups[i];
      break;
    }
  }

  /* No FEC group covers this sequence when FEC packets arrive late or the loss
   * is outside FEC-protected ranges. A group wider than the window can never be
   * held completely; the window stays small only if widening it failed. */
  if (!grp || grp->k > reorder->window_size || grp->k > RS_FEC_MAX_DATA) {
    return -1;
  }

  /* Check if we have enough packets for recovery */
  int available = grp->fec_received;
  for (int i = 0; i < grp->k; i++) {
    if (rtp_reorder_get(reorder, (uint16_t)(grp->begin_seq + i)))
      available++;
  }
  if (available < grp->k) {
    return -1;
  }

  /* Get or create RS decoder */
  if (!ctx->rs_decoder || ctx->rs_k != grp->k || ctx->rs_m != grp->m) {
    rs_fec_free(ctx->rs_decoder);
    ctx->rs_decoder = rs_fec_new(grp->k, grp->m);
    if (!ctx->rs_decoder) {
      logger(LOG_ERROR, "FEC: Failed to create RS decoder for k=%d m=%d", grp->k, grp->m);
      return -1;
    }
    ctx->rs_k = grp->k;
    ctx->rs_m = grp->m;
  }

  int result = -1;
  int target = SEQ_DIFF(seq, grp->begin_seq);
  uint8_t *payload;
  int payload_len;
  uint8_t **data_ptrs = calloc(grp->k, sizeof(uint8_t *));
  uint8_t **fec_ptrs = calloc(grp->m, sizeof(uint8_t *));
  int *lost_map = calloc(grp->k + grp->m, sizeof(int)); /* 1 = received, 0 = lost */
  uint8_t **allocated = calloc(grp->k, sizeof(uint8_t *));

  if (!data_ptrs || !fec_ptrs || !lost_map || !allocated) {
    goto done;
  }

  /* Prepare RTP data pointers from reorder buffer.
   * IMPORTANT: FEC encoding uses COMPLETE RTP packets (header + payload).
   * The buffer stores payload only (data_offset points past RTP header),
   * so we need to access the original data from offset 0.
   * Complete RTP packet size = data_offset + data_size */
  for (int i = 0; i < grp->k; i++) {
    buffer_ref_t *ref = rtp_reorder_get(reorder, (uint16_t)(grp->begin_seq + i));
    size_t rtp_packet_size = ref ? ref->data_offset + ref->data_size : 0;

    lost_map[i] = ref != NULL;
    if (ref && rtp_packet_size >= grp->rtp_len) {
      data_ptrs[i] = (uint8_t *)ref->data;
      continue;
    }

    /* Lost packets need an output buffer, and packets shorter than rtp_len were
     * zero-padded to it during encoding. */
    allocated[i] = calloc(1, grp->rtp_len);
    if (!allocated[i]) {
      goto done;
    }
    if (ref)
      memcpy(allocated[i], ref->data, rtp_packet_size);
    data_ptrs[i] = allocated[i];
  }

  /* Prepare FEC data pointers */
  for (int i = 0; i < grp->m; i++) {
    if (!grp->fec_slots[i].received)
      continue;
    if (grp->fec_slots[i].data_len < grp->rtp_len) {
      logger(LOG_DEBUG, "FEC: Parity data size mismatch (%u < %u)", grp->fec_slots[i].data_len, grp->rtp_len);
      goto done;
    }
    fec_ptrs[i] = grp->fec_slots[i].data;
    lost_map[grp->k + i] = 1;
  }

  /* Attempt RS decode */
  if (rs_fec_decode(ctx->rs_decoder, data_ptrs, fec_ptrs, lost_map, grp->rtp_len) != 0) {
    logger(LOG_DEBUG, "FEC: RS decode failed");
    goto done;
  }

  /* The caller asks for a hole, so the target is one of the allocated buffers.
   * Return it without the RTP header. */
  if (!allocated[target] || rtp_get_payload(allocated[target], grp->rtp_len, &payload, &payload_len, NULL) != 1) {
    logger(LOG_DEBUG, "FEC: Recovered data is not valid RTP");
    goto done;
  }

  memmove(allocated[target], payload, payload_len);
  *recovered_data = allocated[target];
  *recovered_len = payload_len;
  allocated[target] = NULL;
  ctx->recovery_successes++;
  result = 0;

  logger(LOG_DEBUG, "FEC: Recovered seq=%u payload_len=%d", seq, payload_len);

done:
  for (int i = 0; allocated && i < grp->k; i++)
    free(allocated[i]);
  free(allocated);
  free(data_ptrs);
  free(fec_ptrs);
  free(lost_map);

  return result;
}

void fec_release_expired_groups(fec_context_t *ctx, uint16_t base_seq) {
  if (!ctx->groups)
    return;
  /* Release all expired groups */
  for (int i = 0; i < FEC_MAX_GROUPS; i++) {
    fec_group_t *grp = &ctx->groups[i];
    if (!grp->fec_slots)
      continue;

    /* Group expired if base_seq > end_seq */
    if (SEQ_DIFF(base_seq, grp->end_seq) > 0) {
      /* Release RTP buffers in this range */
      if (ctx->reorder) {
        rtp_reorder_release_range(ctx->reorder, grp->begin_seq, grp->end_seq);
      }

      /* Free group */
      fec_free_group(grp);
    }
  }

  /* Recalculate min_end_seq from remaining groups */
  fec_recalc_min_end_seq(ctx);
}

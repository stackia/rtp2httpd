#ifndef __HLGFIX_H__
#define __HLGFIX_H__

#include <stddef.h>
#include <stdint.h>

/*
 * HLG ATC-SEI rewrite.
 *
 * Some encoders label HEVC as "unspecified" transfer characteristics and only
 * signal HLG inside an ATC (Alternative Transfer Characteristics) SEI message.
 * Players then classify an HDR stream as SDR.  This module rewrites that single
 * SEI payload value (0 = unspecified -> 18 = HLG, ARIB STD-B67) in place for
 * streams the user explicitly opts in, until the encoder gets fixed.
 *
 * The list file holds one URL substring per line ('#' starts a comment), e.g.
 *   # 4K channels of the local IPTV plant
 *   239.94.0.114:5140
 * The substring is matched against the upstream request URL, so a single line
 * covers /udp/, /rtp/, FCC and RTSP variants of the same stream.
 */

/* Per-stream rewrite state; owned by stream_context_t. */
typedef struct hlgfix_ctx_s {
  uint8_t carry[7]; /* Trailing bytes kept to catch a signature split across slices */
  size_t carry_len;
  unsigned long patched;
} hlgfix_ctx_t;

/* Load the rewrite list.  Returns 0 on success (even for an empty list) and -1
 * when the file cannot be read; the caller decides how loudly to report it.
 * Must be called before any stream is created (workers inherit the list). */
int hlgfix_init(const char *list_path);

/* Number of patterns currently loaded (0 = rewrite disabled). */
int hlgfix_pattern_count(void);

/* Drop the loaded patterns.  Safe to call when hlgfix_init() was never called. */
void hlgfix_shutdown(void);

/* Create a rewrite context for a stream whose identifier (request URL) matches
 * one of the listed patterns.  Returns NULL when the feature is disabled or the
 * stream is not listed, so callers can keep the check on the hot path cheap. */
hlgfix_ctx_t *hlgfix_open(const char *stream_id);

/* Rewrite ATC SEI values in place: payload value 0 becomes 18 (HLG).
 * Length, framing and timing stay untouched, so the buffer can be any
 * consecutive slice of the MPEG-TS payload, including datagrams that split a
 * SEI message in half (the tail of the previous slice is carried over).
 * Returns the number of values rewritten in this slice. */
int hlgfix_rewrite(hlgfix_ctx_t *h, uint8_t *buf, size_t len);

/* Release the context, logging the number of rewritten values when non-zero. */
void hlgfix_close(hlgfix_ctx_t *h);

#endif /* __HLGFIX_H__ */

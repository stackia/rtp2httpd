/* @(#) HLG ATC-SEI rewrite for rtp2httpd - interface
 *
 *  This file is part of rtp2httpd.
 *
 *  rtp2httpd is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 2 of the License, or
 *  (at your option) any later version.
 */

#ifndef HLGFIX_H
#define HLGFIX_H

#include <stddef.h>
#include <stdint.h>

struct hlgfix_ctx;

/*
 * Create an auto-detect rewrite context for a stream.  Returns NULL when the
 * global --hlg-fix switch is off.  The context starts in VUI probe mode and
 * assembles the HEVC SPS of each PID; the ATC rewrite is armed only after
 * that PID's VUI positively identifies BT.2020 / HLG.
 */
struct hlgfix_ctx *hlgfix_open(const char *stream_id);

/*
 * Rewrite ATC (Alternative Transfer Characteristics) SEI values in place:
 * payload value 0 ("unspecified") becomes 18 (HLG, ARIB STD-B67).
 *
 * The rewrite is gated by the HEVC SPS VUI of the same PID: it is armed
 * only when the SPS colour description says primaries=9 (BT.2020),
 * transfer=18 (HLG) and matrix=9.  SDR/PQ streams, streams without a
 * colour description and non-TS payloads are passed through untouched.
 *
 * Returns the number of rewritten occurrences in this chunk.
 */
int hlgfix_rewrite(struct hlgfix_ctx *h, uint8_t *buf, size_t len);

/* Release the context and log a summary (patched count or passthrough). */
void hlgfix_close(struct hlgfix_ctx *h);

#endif /* HLGFIX_H */

/* @(#) HLG ATC-SEI rewrite for rtp2httpd - implementation
 *
 *  This file is part of rtp2httpd.
 *
 *  rtp2httpd is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 2 of the License, or
 *  (at your option) any later version.
 */

/*  Rationale
 *
 *  Some IPTV encoders emit HEVC with a colour description that claims
 *  "unspecified" transfer characteristics and carry the real one only
 *  inside an ATC (Alternative Transfer Characteristics) SEI message.
 *  In the streams we see, the SPS VUI already says BT.2020 / HLG
 *  (primaries 9, transfer 18, matrix 9), but the ATC SEI contradicts it
 *  with value 0 ("unspecified"), and players such as Kodi then fall back
 *  to SDR.
 *
 *  The relay therefore only rewrites an ATC SEI value 0 to 18 (HLG,
 *  ARIB STD-B67) when the SPS VUI of the same PID positively identifies
 *  HLG.  SDR streams (BT.709 VUI), PQ streams and streams without a
 *  colour description are left byte-for-byte untouched, even if they
 *  happen to carry an ATC SEI with value 0.
 *
 *  There is no stream list and no per-stream URL matching.  The feature is
 *  armed globally with --hlg-fix.  Per PID the relay:
 *    1. assembles the HEVC SPS from TS payload and parses its VUI;
 *    2. arms the ATC rewrite only when VUI is primaries=9, transfer=18,
 *       matrix=9;
 *    3. rewrites ATC value 0 to 18 in that PID, and stops scanning once
 *       it sees an ATC value 18 without a value 0 in the same chunk.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "configuration.h"
#include "hlgfix.h"
#include "utils.h"

/* value written into the ATC SEI payload: 18 = HLG (ARIB STD-B67) */
#define HLG_VALUE 0x12

/* ATC SEI prefix: NAL(39) + payloadType(147) + payloadSize(1);
 * the following byte is the transfer_characteristics value */
#define HLG_PREFIX_LEN 7
#define HLG_SIG_LEN (HLG_PREFIX_LEN + 1)

static const unsigned char HLG_PREFIX[HLG_PREFIX_LEN] = {
    0x00, 0x00, 0x01, /* NAL unit start code */
    0x4E, 0x01,       /* HEVC NAL header: type 39, prefix SEI */
    0x93,             /* SEI payloadType 147 (ATC) */
    0x01              /* SEI payloadSize 1 */
};

/* bytes of a chunk tail kept to catch a signature split across chunks */
#define HLG_CARRY (HLG_SIG_LEN - 1)

#define TS_SIZE 188
#define MAX_PIDS 16
#define SPS_MAX 256
#define RBSP_MAX 256

struct vui_info {
  int present; /* colour_description_present_flag */
  int primaries;
  int transfer;
  int matrix;
  int hlg_ok; /* present && 9/18/9 */
};

struct pid_state {
  uint16_t pid;
  uint8_t used;
  uint8_t vui;  /* 0 unknown, 1 HLG confirmed, 2 not HLG */
  uint8_t mode; /* 0 probe, 1 rewrite, 2 already HLG, 3 disabled */
  uint8_t collecting;
  uint16_t sps_len;
  uint8_t sps[SPS_MAX];
  uint8_t carry[HLG_CARRY];
  uint8_t carry_len;
};

struct hlgfix_ctx {
  unsigned long patched;
  uint64_t scanned;
  int active;
  int non_ts_logged;
  char *stream_id;
  struct pid_state pids[MAX_PIDS];
};

/* ------------------------------------------------------------------ */
/* bit reader                                                          */
/* ------------------------------------------------------------------ */

struct br {
  const uint8_t *data;
  size_t bits;
  size_t pos;
  int err;
};

static unsigned br_u(struct br *b, unsigned n) {
  unsigned v = 0;

  if (b->err || n > 32 || b->pos + n > b->bits) {
    b->err = 1;
    return 0;
  }
  while (n--) {
    v = (v << 1) | ((b->data[b->pos >> 3] >> (7 - (b->pos & 7))) & 1);
    ++b->pos;
  }
  return v;
}

static void br_skip(struct br *b, unsigned n) {
  if (b->err || b->pos + n > b->bits) {
    b->err = 1;
    return;
  }
  b->pos += n;
}

static unsigned br_ue(struct br *b) {
  unsigned zeros = 0;
  unsigned v;

  while (0 == br_u(b, 1)) {
    if (b->err)
      return 0;
    if (++zeros > 31) {
      b->err = 1;
      return 0;
    }
  }
  if (0 == zeros)
    return 0;
  v = (1u << zeros) - 1;
  return v + br_u(b, zeros);
}

static int br_se(struct br *b) {
  unsigned k = br_ue(b);

  if (b->err)
    return 0;
  return (k & 1) ? (int)((k + 1) >> 1) : -(int)(k >> 1);
}

/* ------------------------------------------------------------------ */
/* HEVC SPS -> VUI colour description                                  */
/* ------------------------------------------------------------------ */

static size_t rbsp_unescape(const uint8_t *in, size_t len, uint8_t *out,
                            size_t cap) {
  size_t i = 0, o = 0;

  while (i < len && o < cap) {
    if (i + 2 < len && in[i] == 0x00 && in[i + 1] == 0x00 &&
        in[i + 2] == 0x03) {
      out[o++] = 0x00;
      if (o < cap)
        out[o++] = 0x00;
      i += 3;
    } else {
      out[o++] = in[i++];
    }
  }
  return o;
}

static void profile_tier_level(struct br *b, unsigned max_sub_layers_minus1) {
  unsigned sub_profile[8] = {0};
  unsigned sub_level[8] = {0};
  unsigned i;

  br_skip(b, 2 + 1 + 5 + 32 + 4 + 44 + 8);
  for (i = 0; i < max_sub_layers_minus1; ++i) {
    sub_profile[i] = br_u(b, 1);
    sub_level[i] = br_u(b, 1);
  }
  if (max_sub_layers_minus1 > 0) {
    for (i = max_sub_layers_minus1; i < 8; ++i)
      br_skip(b, 2);
  }
  for (i = 0; i < max_sub_layers_minus1; ++i) {
    if (sub_profile[i])
      br_skip(b, 2 + 1 + 5 + 32 + 4 + 44);
    if (sub_level[i])
      br_skip(b, 8);
  }
}

static void scaling_list_data(struct br *b) {
  unsigned size_id, matrix_id;

  for (size_id = 0; size_id < 4; ++size_id) {
    unsigned matrices = (size_id == 3) ? 3 : 6;

    for (matrix_id = 0; matrix_id < matrices; ++matrix_id) {
      if (br_u(b, 1)) {
        unsigned coef_num = 1u << (4 + (size_id << 1));
        unsigned i;

        if (coef_num > 64)
          coef_num = 64;
        if (size_id != 2)
          (void)br_se(b);
        for (i = 0; i < coef_num; ++i)
          (void)br_se(b);
      } else {
        (void)br_ue(b);
      }
    }
  }
}

static void st_ref_pic_set(struct br *b, unsigned idx, unsigned num_sets,
                           int *ndp) {
  int inter = idx ? br_u(b, 1) : 0;

  (void)num_sets;
  if (inter) {
    int prev = (idx > 0) ? ndp[idx - 1] : 0;
    int j, count = 0;

    br_u(b, 1);     /* delta_rps_sign */
    (void)br_ue(b); /* abs_delta_rps_minus1 */
    if (prev > 64)
      prev = 64;
    for (j = 0; j <= prev; ++j) {
      int used = br_u(b, 1);
      if (!used)
        br_u(b, 1);
      ++count;
    }
    ndp[idx] = count;
  } else {
    unsigned neg = br_ue(b);
    unsigned pos = br_ue(b);
    unsigned i;

    if (neg > 64 || pos > 64) {
      b->err = 1;
      return;
    }
    for (i = 0; i < neg; ++i) {
      (void)br_ue(b);
      br_u(b, 1);
    }
    for (i = 0; i < pos; ++i) {
      (void)br_ue(b);
      br_u(b, 1);
    }
    ndp[idx] = (int)(neg + pos);
  }
}

/* Parse an HEVC SPS NAL (including its 2-byte NAL header) far enough to
 * read the VUI colour description.  Returns 0 on malformed/truncated data. */
static int parse_sps_vui(const uint8_t *nal, size_t len, struct vui_info *out) {
  uint8_t rbsp[RBSP_MAX];
  size_t rlen;
  struct br b;
  unsigned max_sub;
  unsigned log2_poc;
  unsigned num_sets;

  (void)memset(out, 0, sizeof(*out));
  out->primaries = out->transfer = out->matrix = -1;
  if (len < 3)
    return 0;

  rlen = rbsp_unescape(nal + 2, len - 2, rbsp, sizeof(rbsp));
  b.data = rbsp;
  b.bits = rlen * 8;
  b.pos = 0;
  b.err = 0;

  br_u(&b, 4); /* sps_video_parameter_set_id */
  max_sub = br_u(&b, 3);
  br_u(&b, 1); /* sps_temporal_id_nesting_flag */
  profile_tier_level(&b, max_sub);
  (void)br_ue(&b); /* sps_seq_parameter_set_id */
  {
    unsigned chroma = br_ue(&b);

    if (chroma == 3)
      br_u(&b, 1); /* separate_colour_plane_flag */
  }
  (void)br_ue(&b); /* pic_width_in_luma_samples */
  (void)br_ue(&b); /* pic_height_in_luma_samples */
  if (br_u(&b, 1)) {
    (void)br_ue(&b);
    (void)br_ue(&b);
    (void)br_ue(&b);
    (void)br_ue(&b);
  }
  (void)br_ue(&b); /* bit_depth_luma_minus8 */
  (void)br_ue(&b); /* bit_depth_chroma_minus8 */
  log2_poc = br_ue(&b);
  {
    unsigned order_present = br_u(&b, 1);
    unsigned start = order_present ? 0 : max_sub;
    unsigned i;

    for (i = start; i <= max_sub; ++i) {
      (void)br_ue(&b); /* max_dec_pic_buffering_minus1 */
      (void)br_ue(&b); /* num_reorder_pics */
      (void)br_ue(&b); /* max_latency_increase_plus1 */
    }
  }
  (void)br_ue(&b);   /* log2_min_luma_coding_block_size_minus3 */
  (void)br_ue(&b);   /* log2_diff_max_min_luma_coding_block_size */
  (void)br_ue(&b);   /* log2_min_luma_transform_block_size_minus2 */
  (void)br_ue(&b);   /* log2_diff_max_min_luma_transform_block_size */
  (void)br_ue(&b);   /* max_transform_hierarchy_depth_inter */
  (void)br_ue(&b);   /* max_transform_hierarchy_depth_intra */
  if (br_u(&b, 1)) { /* scaling_list_enabled_flag */
    if (br_u(&b, 1))
      scaling_list_data(&b);
  }
  br_u(&b, 1);       /* amp_enabled_flag */
  br_u(&b, 1);       /* sample_adaptive_offset_enabled_flag */
  if (br_u(&b, 1)) { /* pcm_enabled_flag */
    br_u(&b, 4);     /* pcm_sample_bit_depth_luma_minus1 */
    br_u(&b, 4);     /* pcm_sample_bit_depth_chroma_minus1 */
    (void)br_ue(&b);
    (void)br_ue(&b);
    br_u(&b, 1);
  }
  num_sets = br_ue(&b);
  if (num_sets > 64) {
    b.err = 1;
  } else {
    int ndp[64];
    unsigned i;

    (void)memset(ndp, 0, sizeof(ndp));
    for (i = 0; i < num_sets; ++i)
      st_ref_pic_set(&b, i, num_sets, ndp);
  }
  if (br_u(&b, 1)) { /* long_term_ref_pics_present_flag */
    unsigned nlt = br_ue(&b);

    if (nlt > 64) {
      b.err = 1;
    } else {
      unsigned i;

      for (i = 0; i < nlt; ++i) {
        br_skip(&b, log2_poc + 4);
        br_u(&b, 1);
      }
    }
  }
  br_u(&b, 1);         /* sps_temporal_mvp_enabled_flag */
  br_u(&b, 1);         /* strong_intra_smoothing_enabled_flag */
  if (br_u(&b, 1)) {   /* vui_parameters_present_flag */
    if (br_u(&b, 1)) { /* aspect_ratio_info_present_flag */
      unsigned idc = br_u(&b, 8);

      if (idc == 255) {
        br_skip(&b, 16);
        br_skip(&b, 16);
      }
    }
    if (br_u(&b, 1)) { /* overscan_info_present_flag */
      br_u(&b, 1);
    }
    if (br_u(&b, 1)) {   /* video_signal_type_present_flag */
      br_u(&b, 3);       /* video_format */
      br_u(&b, 1);       /* video_full_range_flag */
      if (br_u(&b, 1)) { /* colour_description_present_flag */
        out->present = 1;
        out->primaries = (int)br_u(&b, 8);
        out->transfer = (int)br_u(&b, 8);
        out->matrix = (int)br_u(&b, 8);
      }
    }
  }

  if (b.err)
    return 0;
  out->hlg_ok = out->present && out->primaries == 9 && out->transfer == 18 &&
                out->matrix == 9;
  return 1;
}

/* ------------------------------------------------------------------ */
/* TS payload -> per-PID SPS assembly and ATC rewrite                  */
/* ------------------------------------------------------------------ */

static size_t find_start_code(const uint8_t *buf, size_t from, size_t len) {
  size_t i;

  for (i = from; i + 3 <= len; ++i) {
    if (buf[i] == 0x00 && buf[i + 1] == 0x00 && buf[i + 2] == 0x01)
      return i;
  }
  return len;
}

static struct pid_state *pid_get(struct hlgfix_ctx *h, uint16_t pid) {
  unsigned i;

  for (i = 0; i < MAX_PIDS; ++i) {
    if (h->pids[i].used && h->pids[i].pid == pid)
      return &h->pids[i];
  }
  for (i = 0; i < MAX_PIDS; ++i) {
    if (!h->pids[i].used) {
      h->pids[i].used = 1;
      h->pids[i].pid = pid;
      h->pids[i].vui = 0;
      h->pids[i].mode = 0;
      return &h->pids[i];
    }
  }
  return NULL;
}

static void sps_append(struct pid_state *ps, const uint8_t *buf, size_t len) {
  if (ps->sps_len + len > SPS_MAX) {
    ps->collecting = 0;
    ps->sps_len = 0;
    return;
  }
  (void)memcpy(ps->sps + ps->sps_len, buf, len);
  ps->sps_len = (uint16_t)(ps->sps_len + len);
}

static void sps_try_parse(struct hlgfix_ctx *h, struct pid_state *ps) {
  struct vui_info v;

  if (ps->sps_len < 4) {
    ps->collecting = 0;
    ps->sps_len = 0;
    return;
  }
  if (!parse_sps_vui(ps->sps, ps->sps_len, &v)) {
    logger(LOG_DEBUG,
           "hlgfix: [%s] PID 0x%04x SPS parse failed (%u bytes), VUI unknown",
           h->stream_id, ps->pid, (unsigned)ps->sps_len);
    ps->collecting = 0;
    ps->sps_len = 0;
    return;
  }
  if (v.hlg_ok) {
    if (ps->vui != 1)
      logger(LOG_INFO,
             "hlgfix: [%s] PID 0x%04x VUI HLG confirmed (primaries=%d "
             "transfer=%d matrix=%d), ATC rewrite armed",
             h->stream_id, ps->pid, v.primaries, v.transfer, v.matrix);
    ps->vui = 1;
    if (ps->mode == 3)
      ps->mode = 0;
  } else {
    if (ps->vui != 2)
      logger(LOG_INFO,
             "hlgfix: [%s] PID 0x%04x VUI not HLG (primaries=%d transfer=%d "
             "matrix=%d), ATC left untouched",
             h->stream_id, ps->pid, v.primaries, v.transfer, v.matrix);
    ps->vui = 2;
    ps->mode = 3;
  }
  ps->collecting = 0;
  ps->sps_len = 0;
}

static void pid_sps_feed(struct hlgfix_ctx *h, struct pid_state *ps,
                         const uint8_t *payload, size_t len, int pusi) {
  size_t i = 0;

  /* Once the VUI is known (HLG or not), there is nothing left to learn
   * from later SPS repeats; stop parsing this PID. */
  if (ps->vui != 0)
    return;

  if (pusi) {
    ps->collecting = 0;
    ps->sps_len = 0;
  }

  while (i < len) {
    size_t j = find_start_code(payload, i, len);

    if (ps->collecting) {
      if (j >= len) {
        sps_append(ps, payload + i, len - i);
        return;
      }
      sps_append(ps, payload + i, j - i);
      sps_try_parse(h, ps);
      i = j;
      continue;
    }

    if (j >= len)
      return;
    if (j + 4 > len)
      return;

    /* H.264 SPS/PPS starts with 0x67/0x68.  No HEVC VUI here; stop
     * looking so H.264 PIDs cost nothing after the first NAL. */
    if (payload[j + 3] == 0x67 || payload[j + 3] == 0x68) {
      if (ps->vui != 2)
        logger(LOG_INFO, "hlgfix: [%s] PID 0x%04x H.264 detected, VUI gate N/A",
               h->stream_id, ps->pid);
      ps->vui = 2;
      ps->mode = 3;
      return;
    }

    if (((payload[j + 3] >> 1) & 0x3f) == 33) { /* HEVC SPS */
      size_t st = j + 3;
      size_t next = find_start_code(payload, st + 2, len);

      ps->collecting = 1;
      ps->sps_len = 0;
      if (next >= len) {
        sps_append(ps, payload + st, len - st);
        return;
      }
      sps_append(ps, payload + st, next - st);
      sps_try_parse(h, ps);
      i = next;
    } else {
      i = j + 3;
    }
  }
}

static int atc_scan_pid(struct hlgfix_ctx *h, struct pid_state *ps,
                        uint8_t *buf, size_t len) {
  int n = 0;
  int saw_hlg = 0;
  size_t c, i, start;

  if (ps->mode >= 2 || ps->vui != 1)
    return 0;

  c = ps->carry_len;

  for (start = 0; (0 < c) && (start < c); ++start) {
    size_t from_carry = c - start;
    size_t need;
    unsigned char tmp[HLG_SIG_LEN];

    if (from_carry >= HLG_SIG_LEN)
      continue;
    need = HLG_SIG_LEN - from_carry;
    if (need > len)
      break;

    (void)memcpy(tmp, ps->carry + start, from_carry);
    (void)memcpy(tmp + from_carry, buf, need);
    if (0 == memcmp(tmp, HLG_PREFIX, HLG_PREFIX_LEN)) {
      uint8_t *v = &buf[need - 1];

      if (0x00 == *v) {
        *v = HLG_VALUE;
        ++n;
      } else if (HLG_VALUE == *v) {
        saw_hlg = 1;
      }
    }
  }

  i = 0;
  while ((i + HLG_SIG_LEN) <= len) {
    uint8_t *p = (uint8_t *)memchr(buf + i, 0x00, len - i - (HLG_SIG_LEN - 1));

    if (!p)
      break;
    if (0 == memcmp(p, HLG_PREFIX, HLG_PREFIX_LEN)) {
      uint8_t *v = p + HLG_PREFIX_LEN;

      if (0x00 == *v) {
        *v = HLG_VALUE;
        ++n;
      } else if (HLG_VALUE == *v) {
        saw_hlg = 1;
      }
    }
    i = (size_t)(p - buf) + 1;
  }

  if (saw_hlg && ps->mode == 0 && 0 == n) {
    ps->mode = 2;
    logger(LOG_INFO,
           "hlgfix: [%s] PID 0x%04x already HLG (value 18), left untouched",
           h->stream_id, ps->pid);
    return 0;
  }

  if (len >= HLG_CARRY) {
    (void)memcpy(ps->carry, buf + len - HLG_CARRY, HLG_CARRY);
    ps->carry_len = HLG_CARRY;
  } else {
    size_t total = ps->carry_len + len;
    size_t keep = (total > HLG_CARRY) ? (HLG_CARRY - len) : ps->carry_len;

    if (keep > 0)
      (void)memcpy(ps->carry, ps->carry + (ps->carry_len - keep), keep);
    (void)memcpy(ps->carry + keep, buf, len);
    ps->carry_len = (uint8_t)((total > HLG_CARRY) ? HLG_CARRY : total);
  }

  if (n > 0) {
    h->active = 1;
    h->patched += (unsigned long)n;
    if (ps->mode == 0) {
      ps->mode = 1;
      logger(LOG_INFO,
             "hlgfix: [%s] PID 0x%04x first ATC SEI rewritten after %llu KB",
             h->stream_id, ps->pid, (unsigned long long)(h->scanned / 1024));
    }
    logger(
        LOG_DEBUG,
        "hlgfix: [%s] PID 0x%04x rewritten [%d] ATC SEI value(s), total=[%lu]",
        h->stream_id, ps->pid, n, h->patched);
  }
  return n;
}

static size_t ts_offset(const uint8_t *buf, size_t len) {
  size_t i;

  if (len < TS_SIZE)
    return len;
  for (i = 0; i < TS_SIZE && i + TS_SIZE <= len; ++i) {
    if (buf[i] == 0x47 && (i + TS_SIZE == len || buf[i + TS_SIZE] == 0x47))
      return i;
  }
  return len;
}

struct hlgfix_ctx *hlgfix_open(const char *stream_id) {
  struct hlgfix_ctx *h;
  const char *id = (stream_id && *stream_id) ? stream_id : "(unknown)";
  size_t len = strlen(id);

  if (!config.hlg_fix)
    return NULL;

  h = (struct hlgfix_ctx *)calloc(1, sizeof(*h));
  if (!h)
    return NULL;

  h->stream_id = (char *)calloc(len + 1, 1);
  if (!h->stream_id) {
    free(h);
    return NULL;
  }
  (void)memcpy(h->stream_id, id, len);

  logger(LOG_INFO, "hlgfix: probe enabled (SPS/VUI gated) for [%s]",
         h->stream_id);
  return h;
}

int hlgfix_rewrite(struct hlgfix_ctx *h, uint8_t *buf, size_t len) {
  int n = 0;
  size_t off;

  if (!h || !buf || 0 == len)
    return 0;

  h->scanned += len;
  off = ts_offset(buf, len);
  if (off >= len) {
    if (!h->non_ts_logged) {
      h->non_ts_logged = 1;
      logger(
          LOG_DEBUG,
          "hlgfix: [%s] non-TS payload, VUI gate unavailable, passed through",
          h->stream_id);
    }
    return 0;
  }

  for (; off + TS_SIZE <= len; off += TS_SIZE) {
    uint8_t *p = buf + off;
    uint16_t pid;
    unsigned afc;
    size_t poff;
    int pusi;
    struct pid_state *ps;

    if (p[0] != 0x47)
      break;
    pid = (uint16_t)(((p[1] & 0x1f) << 8) | p[2]);
    if (pid == 0x1fff)
      continue;

    afc = (p[3] >> 4) & 0x3;
    poff = 4;
    if (afc & 0x2) {
      if (poff >= TS_SIZE)
        continue;
      poff = 5 + p[4];
      if (poff > TS_SIZE)
        continue;
    }
    if (!(afc & 0x1) || poff >= TS_SIZE)
      continue;

    pusi = (p[1] & 0x40) != 0;
    ps = pid_get(h, pid);
    if (!ps)
      continue;

    pid_sps_feed(h, ps, p + poff, TS_SIZE - poff, pusi);
    n += atc_scan_pid(h, ps, (uint8_t *)(p + poff), TS_SIZE - poff);
  }

  return n;
}

void hlgfix_close(struct hlgfix_ctx *h) {
  unsigned i;
  int any_done = 0;

  if (!h)
    return;

  for (i = 0; i < MAX_PIDS; ++i) {
    if (h->pids[i].used && h->pids[i].mode == 2)
      any_done = 1;
  }
  if (h->active)
    logger(LOG_INFO, "hlgfix: [%s] closed, ATC SEI rewritten=[%lu]",
           h->stream_id, h->patched);
  else if (any_done)
    logger(LOG_INFO,
           "hlgfix: [%s] closed, already HLG (value 18), left untouched",
           h->stream_id);
  else
    logger(LOG_INFO, "hlgfix: [%s] closed, no ATC SEI rewritten in %llu KB",
           h->stream_id, (unsigned long long)(h->scanned / 1024));

  free(h->stream_id);
  h->stream_id = NULL;
  free(h);
}

/* __EOF__ */

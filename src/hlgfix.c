#include "hlgfix.h"
#include "utils.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* SEI payload value written into the ATC message: 18 = HLG (ARIB STD-B67). */
#define HLG_TC_HLG 0x12

/*
 * The ATC SEI message emitted by the encoders we have seen is byte-exact:
 *
 *   00 00 01          NAL unit start code
 *   4E 01             HEVC NAL header: type 39 (prefix SEI), layer 0, TID 1
 *   93                SEI payloadType 147 (ATC)
 *   01                SEI payloadSize 1
 *   00                transfer_characteristics: unspecified
 *
 * Rewriting the last byte keeps the message syntactically valid, so the
 * substitution is invisible to every parser except the colour classifier.
 */
#define HLG_SIG_LEN 8
static const uint8_t HLG_SIG[HLG_SIG_LEN] = {0x00, 0x00, 0x01, 0x4E, 0x01, 0x93, 0x01, 0x00};

/* Bytes of a slice tail kept around to catch a signature split across slices. */
#define HLG_CARRY (HLG_SIG_LEN - 1)

#define HLG_LINE_MAX 512

static char **hlg_patterns;
static int hlg_pattern_count;

int hlgfix_init(const char *list_path) {
  FILE *f;
  char line[HLG_LINE_MAX];
  int capacity = 0;

  hlgfix_shutdown();

  if (!list_path || '\0' == *list_path)
    return -1;

  f = fopen(list_path, "r");
  if (!f)
    return -1;

  while (fgets(line, sizeof(line), f)) {
    char *s = line;
    char *e;
    int i;

    while ('\0' != *s && isspace((unsigned char)*s))
      ++s;
    if ('\0' == *s || '#' == *s)
      continue;

    e = s + strlen(s);
    while (e > s && isspace((unsigned char)*(e - 1)))
      --e;
    *e = '\0';
    if ('\0' == *s)
      continue;

    for (i = 0; i < hlg_pattern_count; ++i) {
      if (0 == strcmp(hlg_patterns[i], s))
        break;
    }
    if (i < hlg_pattern_count)
      continue;

    if (hlg_pattern_count == capacity) {
      char **grown;
      capacity = capacity ? capacity * 2 : 8;
      grown = (char **)realloc(hlg_patterns, (size_t)capacity * sizeof(char *));
      if (!grown) {
        logger(LOG_ERROR, "hlgfix: out of memory while reading [%s]", list_path);
        break;
      }
      hlg_patterns = grown;
    }

    hlg_patterns[hlg_pattern_count] = strdup(s);
    if (!hlg_patterns[hlg_pattern_count]) {
      logger(LOG_ERROR, "hlgfix: out of memory while reading [%s]", list_path);
      break;
    }
    ++hlg_pattern_count;
  }

  (void)fclose(f);

  if (0 == hlg_pattern_count) {
    logger(LOG_INFO, "hlgfix: list [%s] has no usable pattern, rewrite disabled", list_path);
    return 0;
  }

  logger(LOG_INFO, "hlgfix: %d pattern(s) loaded from [%s]", hlg_pattern_count, list_path);
  return 0;
}

int hlgfix_pattern_count(void) { return hlg_pattern_count; }

void hlgfix_shutdown(void) {
  int i;

  for (i = 0; i < hlg_pattern_count; ++i)
    free(hlg_patterns[i]);
  free(hlg_patterns);
  hlg_patterns = NULL;
  hlg_pattern_count = 0;
}

static int hlgfix_is_listed(const char *stream_id) {
  int i;

  if (!stream_id || '\0' == *stream_id || 0 == hlg_pattern_count)
    return 0;

  for (i = 0; i < hlg_pattern_count; ++i) {
    if (strstr(stream_id, hlg_patterns[i]))
      return 1;
  }
  return 0;
}

hlgfix_ctx_t *hlgfix_open(const char *stream_id) {
  hlgfix_ctx_t *h;

  if (0 == hlgfix_is_listed(stream_id))
    return NULL;

  h = (hlgfix_ctx_t *)calloc(1, sizeof(*h));
  if (!h)
    return NULL;

  logger(LOG_INFO, "hlgfix: enabled for [%s]", stream_id);
  return h;
}

int hlgfix_rewrite(hlgfix_ctx_t *h, uint8_t *buf, size_t len) {
  uint8_t probe[HLG_SIG_LEN];
  size_t start;
  size_t i;
  int n = 0;

  if (!h || !buf || 0 == len)
    return 0;

  /* 1) A signature may begin in the carried tail and end in this slice. */
  for (start = 0; start < h->carry_len && h->carry_len - start < HLG_SIG_LEN; ++start) {
    size_t from_carry = h->carry_len - start;
    size_t need = HLG_SIG_LEN - from_carry;

    if (need > len)
      break; /* Not enough bytes yet, the carry keeps them for the next slice. */

    (void)memcpy(probe, h->carry + start, from_carry);
    (void)memcpy(probe + from_carry, buf, need);

    if (0 == memcmp(probe, HLG_SIG, HLG_SIG_LEN)) {
      buf[need - 1] = HLG_TC_HLG; /* The value byte is the last one matched. */
      ++n;
    }
  }

  /* 2) Signatures fully contained in this slice.  The scan looks for the first
   * byte of the start code only, which keeps it at a couple of lookups per
   * 188-byte TS packet on the hot path. */
  i = 0;
  while (i + HLG_SIG_LEN <= len) {
    uint8_t *p = (uint8_t *)memchr(buf + i, 0x00, len - i - (HLG_SIG_LEN - 1));

    if (!p)
      break;

    if (0 == memcmp(p, HLG_SIG, HLG_SIG_LEN)) {
      p[HLG_SIG_LEN - 1] = HLG_TC_HLG;
      ++n;
    }

    i = (size_t)(p - buf) + 1;
  }

  /* 3) Keep the last HLG_CARRY bytes seen so far, independent of the slice
   * size, so small datagrams cannot lose the head of a signature. */
  if (len >= HLG_CARRY) {
    (void)memcpy(h->carry, buf + len - HLG_CARRY, HLG_CARRY);
    h->carry_len = HLG_CARRY;
  } else {
    size_t keep = h->carry_len;

    if (keep > HLG_CARRY - len)
      keep = HLG_CARRY - len;

    if (keep > 0)
      (void)memmove(h->carry, h->carry + (h->carry_len - keep), keep);
    (void)memcpy(h->carry + keep, buf, len);
    h->carry_len = keep + len;
  }

  h->patched += (unsigned long)n;

  if (n > 0)
    logger(LOG_DEBUG, "hlgfix: rewritten %d ATC SEI value(s), total=%lu", n, h->patched);

  return n;
}

void hlgfix_close(hlgfix_ctx_t *h) {
  if (!h)
    return;

  if (0 < h->patched)
    logger(LOG_INFO, "hlgfix: stream closed, ATC SEI rewritten=%lu", h->patched);

  free(h);
}

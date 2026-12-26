/*
 * timezone.c - Timezone handling utilities for RTSP time conversion
 */

#include "timezone.h"
#include "utils.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_TIMEZONE_OFFSET_SECONDS (TIMEZONE_MAX_OFFSET_HOURS * 3600)
#define MIN_TIMEZONE_OFFSET_SECONDS (TIMEZONE_MIN_OFFSET_HOURS * 3600)

int timezone_parse_utc_offset(const char *str, int *tz_offset_seconds, const char **endptr_out) {
  if (!str || !tz_offset_seconds) {
    return -1;
  }

  *tz_offset_seconds = 0;
  if (endptr_out) {
    *endptr_out = str;
  }

  if (strncmp(str, "UTC", 3) != 0) {
    return -1;
  }

  str += 3;
  if (endptr_out) {
    *endptr_out = str;
  }

  if (*str == '\0') {
    return 0;
  }

  /* Bare "UTC" followed by anything other than +/- means the offset spec ended. */
  if (*str != '+' && *str != '-') {
    return 0;
  }

  int sign = (*str == '+') ? 1 : -1;
  str++;

  char *endptr;
  long offset_hours = strtol(str, &endptr, 10);
  if (endptr == str) {
    return -1;
  }

  if (offset_hours < 0 || offset_hours > TIMEZONE_MAX_OFFSET_HOURS) {
    return -1;
  }

  int seconds = (int)(sign * offset_hours * 3600);
  if (seconds < MIN_TIMEZONE_OFFSET_SECONDS || seconds > MAX_TIMEZONE_OFFSET_SECONDS) {
    return -1;
  }

  *tz_offset_seconds = seconds;
  if (endptr_out) {
    *endptr_out = endptr;
  }
  return 0;
}

/*
 * Parse timezone information from User-Agent header
 * Supports patterns like: TZ/UTC+8, TZ/UTC-5, TZ/UTC
 * Returns 0 on success, -1 if no timezone found (defaults to UTC)
 */
int timezone_parse_from_user_agent(const char *user_agent, int *tz_offset_seconds) {
  const char *tz_marker;

  /* Validate required output parameter */
  if (!tz_offset_seconds) {
    logger(LOG_ERROR, "Timezone: NULL pointer for tz_offset_seconds");
    return -1;
  }

  /* Default to UTC */
  *tz_offset_seconds = 0;

  if (!user_agent) {
    logger(LOG_DEBUG, "Timezone: NULL User-Agent");
    return -1;
  }

  /* Look for TZ/ marker in User-Agent */
  tz_marker = strstr(user_agent, "TZ/");
  if (!tz_marker) {
    logger(LOG_DEBUG, "Timezone: No TZ marker in User-Agent");
    return -1;
  }

  tz_marker += 3; /* Skip "TZ/" */

  if (timezone_parse_utc_offset(tz_marker, tz_offset_seconds, NULL) != 0) {
    logger(LOG_INFO, "Timezone: Failed to parse timezone from User-Agent");
    *tz_offset_seconds = 0;
    return -1;
  }

  logger(LOG_DEBUG, "Timezone: Parsed timezone offset: UTC%+d (%d seconds)", *tz_offset_seconds / 3600,
         *tz_offset_seconds);
  return 0;
}

/*
 * Parse a numeric time zone suffix (±HH:MM or ±HHMM) spanning the rest of str.
 * suffix_out receives the suffix in the same notation as the input.
 */
static int parse_numeric_tz_suffix(const char *str, int *offset_seconds, char *suffix_out, size_t suffix_size) {
  int hours;
  int minutes;
  int is_compact;

  if (*str != '+' && *str != '-')
    return -1;

  is_compact = strlen(str) == 5 && strspn(str + 1, "0123456789") == 4;
  if (sscanf(str + 1, is_compact ? "%2d%2d" : "%2d:%2d", &hours, &minutes) != 2)
    return -1;

  if (hours < 0 || hours > TIMEZONE_MAX_OFFSET_HOURS || minutes < 0 || minutes > 59)
    return -1;

  *offset_seconds = (*str == '-' ? -1 : 1) * (hours * 3600 + minutes * 60);
  snprintf(suffix_out, suffix_size, is_compact ? "%c%02d%02d" : "%c%02d:%02d", *str, hours, minutes);
  return 0;
}

/*
 * Format time as ISO 8601 string
 */
int timezone_format_time_iso8601(const struct tm *tm, int milliseconds, const char *timezone_suffix, char *output,
                                 size_t output_size) {
  int written;

  /* Validate inputs */
  if (!tm || !timezone_suffix || !output) {
    logger(LOG_ERROR, "Timezone: NULL pointer in timezone_format_time_iso8601");
    return -1;
  }

  if (output_size < 30) {
    logger(LOG_ERROR, "Timezone: Output buffer too small (%zu bytes, need at least 30)", output_size);
    return -1;
  }

  /* Validate milliseconds */
  if (milliseconds < -1 || milliseconds > 999) {
    logger(LOG_ERROR, "Timezone: Invalid milliseconds %d (must be -1 to 999)", milliseconds);
    return -1;
  }

  /* Format base time: YYYY-MM-DDTHH:MM:SS */
  if (milliseconds >= 0) {
    /* Include milliseconds: YYYY-MM-DDTHH:MM:SS.sss */
    written = snprintf(output, output_size, "%04d-%02d-%02dT%02d:%02d:%02d.%03d%s", tm->tm_year + 1900, tm->tm_mon + 1,
                       tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec, milliseconds, timezone_suffix);
  } else {
    /* No milliseconds: YYYY-MM-DDTHH:MM:SS */
    written = snprintf(output, output_size, "%04d-%02d-%02dT%02d:%02d:%02d%s", tm->tm_year + 1900, tm->tm_mon + 1,
                       tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec, timezone_suffix);
  }

  if (written < 0 || (size_t)written >= output_size) {
    logger(LOG_ERROR, "Timezone: Output buffer too small for ISO 8601 format");
    return -1;
  }

  return 0;
}

typedef enum {
  TIME_FORMAT_EPOCH,     /* Unix timestamp, up to 10 digits */
  TIME_FORMAT_COMPACT,   /* yyyyMMddHHmmss, optionally with GMT or ±HHMM */
  TIME_FORMAT_BASIC_ISO, /* yyyyMMddTHHmmss, optionally with Z, ±HH:MM or ±HHMM */
  TIME_FORMAT_ISO,       /* yyyy-MM-ddTHH:mm:ss[.sss], optionally with Z, ±HH:MM or ±HHMM */
  TIME_FORMAT_UNKNOWN
} time_format_t;

typedef struct parsed_time_s {
  time_format_t format;
  time_t wall_clock;   /* The date/time fields read as if they were UTC */
  int milliseconds;    /* -1 if not present */
  int has_timezone;    /* The value states its own zone */
  int timezone_offset; /* That zone in seconds east of UTC */
  char suffix[16];     /* Zone notation to reproduce when formatting */
} parsed_time_t;

/* Parse the zone notation ending an ISO 8601 time. Without one the caller's
 * time zone applies. */
static int parse_iso_suffix(const char *str, parsed_time_t *out) {
  if (*str == '\0')
    return 0;

  if (*str == 'Z')
    snprintf(out->suffix, sizeof(out->suffix), "Z");
  else if (parse_numeric_tz_suffix(str, &out->timezone_offset, out->suffix, sizeof(out->suffix)) != 0)
    return -1;

  out->has_timezone = 1;
  return 0;
}

/* Parse the zone notation after yyyyMMddHHmmss: "GMT", or ±HHMM with an
 * optional separating space (the XMLTV notation). */
static int parse_compact_suffix(const char *str, parsed_time_t *out) {
  const char *number = *str == ' ' ? str + 1 : str;
  char normalized[8];

  if (*str == '\0')
    return 0;

  if (strcmp(str, "GMT") != 0 &&
      (strlen(number) != 5 || strspn(number + 1, "0123456789") != 4 ||
       parse_numeric_tz_suffix(number, &out->timezone_offset, normalized, sizeof(normalized)) != 0))
    return -1;

  snprintf(out->suffix, sizeof(out->suffix), "%s", str);
  out->has_timezone = 1;
  return 0;
}

/* Detect the format of a time string and parse it. Returns 0 on success and for
 * TIME_FORMAT_UNKNOWN, -1 if the value is malformed or out of range. */
static int parse_time(const char *input, parsed_time_t *out) {
  size_t digit_count = strspn(input, "0123456789");
  size_t input_len = strlen(input);
  struct tm tm = {0};
  int consumed = 0;

  memset(out, 0, sizeof(*out));
  out->milliseconds = -1;

  if (input_len <= 10 && digit_count == input_len) {
    out->format = TIME_FORMAT_EPOCH;
    out->wall_clock = (time_t)atoll(input);
    out->has_timezone = 1;
    return 0;
  }

  if (digit_count == 14 && parse_compact_suffix(input + 14, out) == 0) {
    out->format = TIME_FORMAT_COMPACT;
    sscanf(input, "%4d%2d%2d%2d%2d%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
  } else if (digit_count == 8 && input[8] == 'T' && strspn(input + 9, "0123456789") >= 6) {
    out->format = TIME_FORMAT_BASIC_ISO;
    sscanf(input, "%4d%2d%2dT%2d%2d%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
    if (parse_iso_suffix(input + 15, out) != 0) {
      logger(LOG_ERROR, "Timezone: Invalid suffix in basic ISO 8601 time: %s", input);
      return -1;
    }
  } else if (strchr(input, 'T') != NULL) {
    const char *suffix;

    out->format = TIME_FORMAT_ISO;
    if (sscanf(input, "%4d-%2d-%2dT%2d:%2d:%2d%n", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
               &tm.tm_sec, &consumed) != 6) {
      logger(LOG_ERROR, "Timezone: Failed to parse ISO 8601 time: %s", input);
      return -1;
    }

    suffix = input + consumed;
    if (*suffix == '.') {
      int value, digits;
      suffix++;
      if (sscanf(suffix, "%3d%n", &value, &digits) == 1) {
        out->milliseconds = digits == 1 ? value * 100 : digits == 2 ? value * 10 : value;
        suffix += digits;
      }
    }
    if (parse_iso_suffix(suffix, out) != 0) {
      logger(LOG_ERROR, "Timezone: Invalid suffix in ISO 8601 time: %s", input);
      return -1;
    }
  } else {
    out->format = TIME_FORMAT_UNKNOWN;
    return 0;
  }

  /* 60 allows for leap seconds */
  if (tm.tm_year < 1900 || tm.tm_mon < 1 || tm.tm_mon > 12 || tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour < 0 ||
      tm.tm_hour > 23 || tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 || tm.tm_sec > 60) {
    logger(LOG_ERROR, "Timezone: Date or time out of range: %s", input);
    return -1;
  }

  tm.tm_year -= 1900;
  tm.tm_mon -= 1;
  out->wall_clock = timegm(&tm);
  if (out->wall_clock == (time_t)-1) {
    logger(LOG_ERROR, "Timezone: Failed to convert time to timestamp: %s", input);
    return -1;
  }
  return 0;
}

int timezone_convert_time_with_offset(const char *input_time, int tz_offset_seconds, int additional_offset_seconds,
                                      char *output_time, size_t output_size) {
  parsed_time_t parsed;
  time_t timestamp;
  struct tm *tm;
  char compact[32];
  int written;

  if (!input_time || !output_time || parse_time(input_time, &parsed) != 0)
    return -1;

  /* A value with its own zone is reproduced in that zone, so the caller's time
   * zone is ignored. The additional offset is a deliberate shift, not a zone
   * correction, and always applies. */
  timestamp = parsed.wall_clock + additional_offset_seconds;
  if (!parsed.has_timezone)
    timestamp -= tz_offset_seconds;

  tm = gmtime(&timestamp);
  if (!tm) {
    logger(LOG_ERROR, "Timezone: Failed to convert timestamp to UTC");
    return -1;
  }

  switch (parsed.format) {
  case TIME_FORMAT_EPOCH:
    written = snprintf(output_time, output_size, "%lld", (long long)timestamp);
    break;
  case TIME_FORMAT_COMPACT:
  case TIME_FORMAT_BASIC_ISO:
    if (strftime(compact, sizeof(compact), parsed.format == TIME_FORMAT_COMPACT ? "%Y%m%d%H%M%S" : "%Y%m%dT%H%M%S",
                 tm) == 0)
      return -1;
    written = snprintf(output_time, output_size, "%s%s", compact, parsed.suffix);
    break;
  case TIME_FORMAT_ISO:
    return timezone_format_time_iso8601(tm, parsed.milliseconds, parsed.suffix, output_time, output_size);
  default:
    written = snprintf(output_time, output_size, "%s", input_time);
    break;
  }

  if (written < 0 || (size_t)written >= output_size) {
    logger(LOG_ERROR, "Timezone: Output buffer too small (%zu bytes)", output_size);
    return -1;
  }

  logger(LOG_DEBUG, "Timezone: '%s' (TZ offset %d%s) + seek offset %d = '%s'", input_time, tz_offset_seconds,
         parsed.has_timezone ? ", ignored" : "", additional_offset_seconds, output_time);
  return 0;
}

int timezone_parse_to_utc(const char *input_time, int tz_offset_seconds, int additional_offset_seconds,
                          time_t *out_utc) {
  parsed_time_t parsed;

  if (!input_time || !out_utc || parse_time(input_time, &parsed) != 0 || parsed.format == TIME_FORMAT_UNKNOWN)
    return -1;

  *out_utc = parsed.wall_clock - (parsed.has_timezone ? parsed.timezone_offset : tz_offset_seconds) +
             additional_offset_seconds;
  return 0;
}

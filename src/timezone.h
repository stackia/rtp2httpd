/*
 * timezone.h - Timezone handling utilities for RTSP time conversion
 *
 * This module provides timezone-aware time conversion functions for RTSP
 * playseek parameters. It supports:
 * - Parsing timezone information from User-Agent headers
 * - Converting Unix timestamps to UTC with configurable format
 * - Converting date/time strings with timezone awareness
 */

#ifndef TIMEZONE_H
#define TIMEZONE_H

#include <stddef.h>
#include <time.h>

/* Constants */
#define TIMEZONE_MAX_OFFSET_HOURS 14  /* Maximum timezone offset (UTC+14) */
#define TIMEZONE_MIN_OFFSET_HOURS -12 /* Minimum timezone offset (UTC-12) */

/*
 * Parse a UTC offset string like "UTC", "UTC+8", "UTC-5".
 *
 * Recognized syntax: literal "UTC" optionally followed by '+' or '-' and an
 * integer hour count. The accepted hour range is
 * [TIMEZONE_MIN_OFFSET_HOURS, TIMEZONE_MAX_OFFSET_HOURS] (i.e., -12 to +14).
 *
 * Parsing is lenient: it stops at the first character that is not part of the
 * spec and reports success. Callers that need strict full-token validation
 * should pass a non-NULL endptr_out and verify it points to the expected
 * terminator (e.g., '\0').
 *
 * Thread Safety: Thread-safe
 *
 * @param str Input pointer to the start of the offset spec (must not be NULL).
 * @param tz_offset_seconds Output: timezone offset in seconds from UTC.
 *                          Must not be NULL.
 * @param endptr_out Optional output: set to the first character not consumed
 *                   by parsing. May be NULL if not needed.
 * @return 0 on success, -1 on parse failure or out-of-range value.
 */
int timezone_parse_utc_offset(const char *str, int *tz_offset_seconds, const char **endptr_out);

/*
 * Parse timezone information from User-Agent header
 *
 * Supports patterns like:
 * - TZ/UTC+8, TZ/UTC-5, TZ/UTC (numeric offsets from -12 to +14)
 *
 * Thread Safety: Thread-safe
 *
 * @param user_agent User-Agent header string (can be NULL, defaults to UTC)
 * @param tz_offset_seconds Output: timezone offset in seconds from UTC
 *                          (positive for east, negative for west)
 *                          Must not be NULL. Range: [-43200, 50400] seconds
 * @return 0 on success, -1 if no timezone found (defaults to UTC with offset=0)
 *
 * Example:
 *   int offset;
 *   if (timezone_parse_from_user_agent("MyApp/1.0 TZ/UTC+8", &offset) == 0) {
 *       printf("Offset: %d seconds (%+.1f hours)\n", offset, offset/3600.0);
 *   }
 */
int timezone_parse_from_user_agent(const char *user_agent, int *tz_offset_seconds);

/*
 * Convert a time string to UTC, preserving its format.
 *
 * Supports:
 * - Unix timestamp of up to 10 digits
 * - yyyyMMddHHmmss, optionally followed by GMT or ±HHMM (which may be separated
 *   by a space)
 * - yyyyMMddTHHmmss and yyyy-MM-ddTHH:mm:ss[.sss], optionally followed by Z,
 *   ±HH:MM or ±HHMM
 *
 * A value that states its own zone (including Unix timestamps) keeps it and
 * ignores tz_offset_seconds. A value in any other format is copied unchanged.
 *
 * @param input_time Input time string (must not be NULL)
 * @param tz_offset_seconds Time zone of values without their own zone, in
 *                          seconds east of UTC
 * @param additional_offset_seconds Shift applied to every recognized format
 * @param output_time Output buffer (must not be NULL)
 * @param output_size Size of output buffer; 64 bytes fit every recognized format
 * @return 0 on success, -1 on a malformed or out-of-range time
 *
 * Examples with tz_offset_seconds = 8*3600, additional_offset_seconds = 3600:
 *   "1696089600"                -> "1696093200"
 *   "20250930150000"            -> "20250930080000"
 *   "20250930150000GMT"         -> "20250930160000GMT"
 *   "2025-09-30T15:00:00"       -> "2025-09-30T08:00:00"
 *   "2025-09-30T15:00:00+08:00" -> "2025-09-30T16:00:00+08:00"
 */
int timezone_convert_time_with_offset(const char *input_time, int tz_offset_seconds, int additional_offset_seconds,
                                      char *output_time, size_t output_size);

/*
 * Format time as ISO 8601 string
 *
 * Thread Safety: Thread-safe
 *
 * @param tm Time structure (must not be NULL)
 * @param milliseconds Milliseconds (0-999), or -1 to omit milliseconds
 * @param timezone_suffix Timezone suffix to append (e.g., "", "Z", "+08:00")
 * (must not be NULL)
 * @param output Output buffer (must not be NULL)
 * @param output_size Size of output buffer (minimum 30 bytes for full format)
 * @return 0 on success, -1 on error
 */
int timezone_format_time_iso8601(const struct tm *tm, int milliseconds, const char *timezone_suffix, char *output,
                                 size_t output_size);

/*
 * Parse a time string to a UTC epoch value.
 *
 * Accepts the formats of timezone_convert_time_with_offset(), but fails on any
 * other format.
 *
 * @param input_time Input time string (must not be NULL)
 * @param tz_offset_seconds Time zone of values without their own zone, in
 *                          seconds east of UTC
 * @param additional_offset_seconds Shift applied to the result
 * @param out_utc Output: resulting UTC epoch value (must not be NULL)
 * @return 0 on success, -1 on error
 */
int timezone_parse_to_utc(const char *input_time, int tz_offset_seconds, int additional_offset_seconds,
                          time_t *out_utc);

#endif /* TIMEZONE_H */

#include "url_template.h"
#include "timezone.h"
#include "utils.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

/* Placeholders come in two forms: ${...} with long time patterns (yyyyMMdd) and
 * {...} with short ones (Ymd). */
typedef struct {
  const char *long_name;
  const char *short_name;
} time_component_def_t;

static const time_component_def_t time_components[] = {{"yyyy", "Y"}, {"MM", "m"}, {"dd", "d"}, {"HH", "H"},
                                                       {"mm", "M"},   {"ss", "S"}, {NULL, NULL}};

typedef enum {
  KEYWORD_NONE = 0,
  KEYWORD_BEGIN,     /* Begin time, optionally with ":pattern" */
  KEYWORD_END,       /* End time, optionally with ":pattern" */
  KEYWORD_NOW,       /* Current time, optionally with ":pattern" */
  KEYWORD_NOW_EPOCH, /* Current Unix timestamp, or current time with ":pattern" */
  KEYWORD_DURATION,
  KEYWORD_OFFSET,
  KEYWORD_COMPONENT /* A single component of the begin time */
} keyword_t;

static const struct {
  const char *name;
  keyword_t keyword;
} keywords[] = {{"utc", KEYWORD_BEGIN},
                {"start", KEYWORD_BEGIN},
                {"utcend", KEYWORD_END},
                {"end", KEYWORD_END},
                {"lutc", KEYWORD_NOW},
                {"now", KEYWORD_NOW},
                {"timestamp", KEYWORD_NOW_EPOCH},
                {"duration", KEYWORD_DURATION},
                {"offset", KEYWORD_OFFSET}};

static int find_time_component(const char *name, size_t name_len, int use_short) {
  for (int i = 0; time_components[i].long_name; i++) {
    const char *candidate = use_short ? time_components[i].short_name : time_components[i].long_name;
    if (strlen(candidate) == name_len && memcmp(candidate, name, name_len) == 0)
      return i;
  }
  return -1;
}

static keyword_t find_keyword(const char *name, size_t name_len, int use_short) {
  for (size_t i = 0; i < ARRAY_SIZE(keywords); i++) {
    if (strlen(keywords[i].name) == name_len && memcmp(keywords[i].name, name, name_len) == 0)
      return keywords[i].keyword;
  }
  return find_time_component(name, name_len, use_short) >= 0 ? KEYWORD_COMPONENT : KEYWORD_NONE;
}

static int keyword_takes_pattern(keyword_t keyword) {
  return keyword == KEYWORD_BEGIN || keyword == KEYWORD_END || keyword == KEYWORD_NOW || keyword == KEYWORD_NOW_EPOCH;
}

/* Is inner (the text after the opening brace) a "(b)pattern" or "(e)pattern"? */
static int is_be_placeholder(const char *inner) {
  return inner[0] == '(' && (inner[1] == 'b' || inner[1] == 'e') && inner[2] == ')';
}

static int append_template_fragment(char *buffer, size_t buffer_size, size_t *buffer_len, const char *fragment_start,
                                    size_t fragment_len) {
  if (!buffer || !buffer_len || !fragment_start)
    return -1;

  if (*buffer_len + fragment_len >= buffer_size) {
    logger(LOG_WARN, "Template fragments exceed buffer size");
    return -1;
  }

  memcpy(buffer + *buffer_len, fragment_start, fragment_len);
  *buffer_len += fragment_len;
  buffer[*buffer_len] = '\0';
  return 0;
}

static int copy_template_value(char *buffer, size_t buffer_size, const char *value_start, size_t value_len) {
  if (!buffer || !value_start || value_len >= buffer_size)
    return -1;

  memcpy(buffer, value_start, value_len);
  buffer[value_len] = '\0';
  return 0;
}

/* Which seek times a piece of a URL refers to */
typedef struct {
  int has_begin;
  int has_end;
  int needs_begin; /* Includes duration and offset, which render no time themselves */
  int needs_end;
} template_usage_t;

static void classify_placeholder(const char *inner, size_t inner_len, int use_short, template_usage_t *usage) {
  keyword_t keyword;

  if (inner_len >= 3 && is_be_placeholder(inner)) {
    keyword = inner[1] == 'b' ? KEYWORD_BEGIN : KEYWORD_END;
  } else {
    const char *colon = memchr(inner, ':', inner_len);
    size_t name_len = colon ? (size_t)(colon - inner) : inner_len;

    keyword = find_keyword(inner, name_len, use_short);
    /* {yyyy} and the other long components count as begin times here, although
     * rendering leaves them in place for the player to fill in. */
    if (keyword == KEYWORD_NONE && use_short)
      keyword = find_keyword(inner, name_len, 0);
  }

  memset(usage, 0, sizeof(*usage));
  usage->has_begin = keyword == KEYWORD_BEGIN || keyword == KEYWORD_COMPONENT;
  usage->has_end = keyword == KEYWORD_END;
  usage->needs_begin = usage->has_begin || keyword == KEYWORD_DURATION || keyword == KEYWORD_OFFSET;
  usage->needs_end = usage->has_end || keyword == KEYWORD_DURATION;
}

/* Find the next ${...} or {...} in [*cursor, end) and advance the cursor past
 * it. start is the beginning of the scanned text. Returns the placeholder's
 * first character, or NULL when there are no more. */
static const char *next_placeholder(const char *start, const char *end, const char **cursor, template_usage_t *usage) {
  const char *p = *cursor;

  while (p < end) {
    int dollar = *p == '$' && p + 1 < end && p[1] == '{';

    if (dollar || (*p == '{' && (p == start || p[-1] != '$'))) {
      const char *inner = p + (dollar ? 2 : 1);
      const char *closing = memchr(inner, '}', (size_t)(end - inner));

      if (closing) {
        classify_placeholder(inner, (size_t)(closing - inner), !dollar, usage);
        *cursor = closing + 1;
        return p;
      }
    }
    p++;
  }

  *cursor = end;
  return NULL;
}

static void add_usage(template_usage_t *total, const template_usage_t *usage) {
  total->has_begin |= usage->has_begin;
  total->has_end |= usage->has_end;
  total->needs_begin |= usage->needs_begin;
  total->needs_end |= usage->needs_end;
}

static template_usage_t scan_usage(const char *start, const char *end) {
  template_usage_t total = {0};
  template_usage_t usage;
  const char *cursor = start;

  while (next_placeholder(start, end, &cursor, &usage))
    add_usage(&total, &usage);
  return total;
}

/* Find the '-' of a "begin-end" value */
static const char *find_template_range_separator(const char *value, const char *end) {
  for (const char *p = value; (p = memchr(p, '-', (size_t)(end - p))) != NULL; p++) {
    template_usage_t left = scan_usage(value, p);
    if (left.has_begin && !left.has_end && scan_usage(p + 1, end).has_end)
      return p;
  }
  return NULL;
}

/* Collect the begin and end placeholders of the path, dropping the text around
 * them. */
static int analyze_path(const char *path, const char *end, url_template_analysis_t *analysis, template_usage_t *total) {
  const char *cursor = path;
  const char *placeholder;
  template_usage_t usage;
  size_t begin_len = 0;
  size_t end_len = 0;

  while ((placeholder = next_placeholder(path, end, &cursor, &usage)) != NULL) {
    size_t len = (size_t)(cursor - placeholder);

    add_usage(total, &usage);
    if (usage.has_begin && append_template_fragment(analysis->begin_template, sizeof(analysis->begin_template),
                                                    &begin_len, placeholder, len) != 0)
      return -1;
    if (usage.has_end && append_template_fragment(analysis->end_template, sizeof(analysis->end_template), &end_len,
                                                  placeholder, len) != 0)
      return -1;
  }
  return 0;
}

/* Take the begin and end templates from the first query parameters that carry
 * them; they override those of the path. */
static int analyze_query(const char *query, url_template_analysis_t *analysis, template_usage_t *total) {
  static const char seek_name_param[] = "r2h-seek-name";
  char range_name[sizeof(analysis->seek_param_name)] = "";
  char explicit_name[sizeof(analysis->seek_param_name)] = "";
  int found_begin = 0;
  int found_end = 0;

  while (*query) {
    const char *end = query + strcspn(query, "&");
    const char *equals = memchr(query, '=', (size_t)(end - query));

    if (equals) {
      const char *value = equals + 1;
      size_t name_len = (size_t)(equals - query);
      template_usage_t usage = scan_usage(value, end);
      const char *begin_end = end;
      const char *end_start = value;

      if (!explicit_name[0] && name_len == sizeof(seek_name_param) - 1 &&
          strncasecmp(query, seek_name_param, name_len) == 0 &&
          copy_template_value(explicit_name, sizeof(explicit_name), value, (size_t)(end - value)) != 0)
        return -1;

      add_usage(total, &usage);

      if (usage.has_begin && usage.has_end) {
        const char *separator = find_template_range_separator(value, end);
        if (separator) {
          begin_end = separator;
          end_start = separator + 1;
          if (!range_name[0])
            copy_template_value(range_name, sizeof(range_name), query, name_len);
        } else {
          usage.has_begin = usage.has_end = 0;
        }
      }

      if (usage.has_begin && !found_begin) {
        if (copy_template_value(analysis->begin_template, sizeof(analysis->begin_template), value,
                                (size_t)(begin_end - value)) != 0)
          return -1;
        found_begin = 1;
      }
      if (usage.has_end && !found_end) {
        if (copy_template_value(analysis->end_template, sizeof(analysis->end_template), end_start,
                                (size_t)(end - end_start)) != 0)
          return -1;
        found_end = 1;
      }
    }

    query = *end ? end + 1 : end;
  }

  /* The parameter holding the range is the seek parameter only if it is named
   * as such, explicitly or by convention. */
  if (explicit_name[0] ? strcasecmp(range_name, explicit_name) == 0
                       : strcasecmp(range_name, "playseek") == 0 || strcasecmp(range_name, "tvdr") == 0)
    snprintf(analysis->seek_param_name, sizeof(analysis->seek_param_name), "%s", range_name);
  return 0;
}

static int append_output_string(char *output, size_t output_size, size_t *output_pos, const char *value) {
  size_t value_len;

  if (!output || !output_pos || !value)
    return -1;

  value_len = strlen(value);
  if (*output_pos + value_len >= output_size) {
    logger(LOG_ERROR, "Resolved URL too long");
    return -1;
  }

  memcpy(output + *output_pos, value, value_len);
  *output_pos += value_len;
  output[*output_pos] = '\0';
  return 0;
}

static int get_tm_component(const struct tm *t, int index) {
  switch (index) {
  case 0:
    return t->tm_year + 1900;
  case 1:
    return t->tm_mon + 1;
  case 2:
    return t->tm_mday;
  case 3:
    return t->tm_hour;
  case 4:
    return t->tm_min;
  case 5:
    return t->tm_sec;
  default:
    return -1;
  }
}

static int format_time_by_pattern(const struct tm *t, const char *fmt, int use_short, char *output,
                                  size_t output_size) {
  size_t pos = 0;
  const char *p = fmt;
  int i;

  while (*p && pos < output_size - 1) {
    int matched = 0;

    for (i = 0; time_components[i].long_name; i++) {
      const char *name = use_short ? time_components[i].short_name : time_components[i].long_name;
      size_t name_len = strlen(name);

      if (strncmp(p, name, name_len) == 0) {
        int comp = get_tm_component(t, i);
        int width = (i == 0) ? 4 : 2;
        int n = snprintf(output + pos, output_size - pos, "%0*d", width, comp);
        if (n < 0 || (size_t)n >= output_size - pos)
          return -1;
        pos += (size_t)n;
        p += name_len;
        matched = 1;
        break;
      }
    }

    if (!matched)
      output[pos++] = *p++;
  }

  if (pos >= output_size)
    return -1;
  output[pos] = '\0';
  return 0;
}

/* Render "(b)pattern" or "(e)pattern". inner is modified. */
static int render_be_format(char *inner, int use_short, const seek_parse_result_t *ctx, char *val, size_t val_size) {
  int is_begin = inner[1] == 'b';
  char *pattern = inner + 3;
  size_t pattern_len = strlen(pattern);
  const struct tm *tm_utc = is_begin ? &ctx->begin_tm_utc : &ctx->end_tm_utc;
  const struct tm *tm = is_begin ? &ctx->begin_tm_local : &ctx->end_tm_local;

  if (is_begin ? !ctx->begin_parsed : !ctx->end_parsed) {
    logger(LOG_ERROR, "Template requires %s time but seek value does not provide it", is_begin ? "begin" : "end");
    return -1;
  }

  if (pattern_len == 0)
    return timezone_format_time_iso8601(tm_utc, 0, "Z", val, val_size);

  /* "|UTC" and ":utc" both force UTC output. */
  if (pattern_len >= 4 &&
      (strcasecmp(pattern + pattern_len - 4, "|UTC") == 0 || strcasecmp(pattern + pattern_len - 4, ":UTC") == 0)) {
    pattern[pattern_len - 4] = '\0';
    tm = tm_utc;
  }

  if (strcmp(pattern, "timestamp") == 0) {
    snprintf(val, val_size, "%lld", (long long)(is_begin ? ctx->begin_utc : ctx->end_utc));
    return 0;
  }

  return format_time_by_pattern(tm, pattern, use_short, val, val_size);
}

/* Render "keyword" or "keyword:pattern". inner is modified. Returns 1 if
 * rendered, 0 if inner is not a known placeholder, -1 on error. */
static int render_keyword(char *inner, int use_short, const seek_parse_result_t *ctx, const struct tm *now_tm,
                          char *val, size_t val_size) {
  char *pattern = strchr(inner, ':');
  const struct tm *tm = now_tm;
  keyword_t keyword;
  int rc;

  if (pattern)
    *pattern++ = '\0';

  keyword = find_keyword(inner, strlen(inner), use_short);
  if (keyword == KEYWORD_NONE || (pattern && !keyword_takes_pattern(keyword)))
    return 0;

  if ((keyword == KEYWORD_END || keyword == KEYWORD_DURATION) && !ctx->end_parsed)
    return -1;
  if ((keyword == KEYWORD_BEGIN || keyword == KEYWORD_COMPONENT || keyword == KEYWORD_DURATION ||
       keyword == KEYWORD_OFFSET) &&
      !ctx->begin_parsed)
    return -1;

  if (keyword == KEYWORD_DURATION) {
    snprintf(val, val_size, "%lld", (long long)(ctx->end_utc - ctx->begin_utc));
    return 1;
  }
  if (keyword == KEYWORD_OFFSET) {
    snprintf(val, val_size, "%lld", (long long)(ctx->now_utc - ctx->begin_utc));
    return 1;
  }
  if (keyword == KEYWORD_NOW_EPOCH && !pattern) {
    snprintf(val, val_size, "%lld", (long long)ctx->now_utc);
    return 1;
  }

  if (keyword == KEYWORD_BEGIN || keyword == KEYWORD_COMPONENT)
    tm = &ctx->begin_tm_utc;
  else if (keyword == KEYWORD_END)
    tm = &ctx->end_tm_utc;

  /* A lone component is a pattern of its own */
  if (keyword == KEYWORD_COMPONENT)
    pattern = inner;

  rc = pattern ? format_time_by_pattern(tm, pattern, use_short, val, val_size)
               : timezone_format_time_iso8601(tm, 0, "Z", val, val_size);
  return rc == 0 ? 1 : -1;
}

/* Render the placeholder whose text starts at inner. Returns the number of
 * characters consumed from inner up to and including the closing brace, 0 if it
 * is not a known placeholder, -1 on error. */
static int render_placeholder(const char *inner_start, int use_short, const seek_parse_result_t *ctx,
                              const struct tm *now_tm, char *output, size_t output_size, size_t *output_pos) {
  const char *closing = strchr(inner_start, '}');
  char inner[128];
  char val[128];

  if (!closing)
    return 0;
  if (copy_template_value(inner, sizeof(inner), inner_start, (size_t)(closing - inner_start)) != 0)
    return -1;

  if (is_be_placeholder(inner)) {
    if (render_be_format(inner, use_short, ctx, val, sizeof(val)) != 0)
      return -1;
  } else {
    int rc = render_keyword(inner, use_short, ctx, now_tm, val, sizeof(val));
    if (rc <= 0)
      return rc;
  }

  if (append_output_string(output, output_size, output_pos, val) != 0)
    return -1;
  return (int)(closing + 1 - inner_start);
}

static int render_template_url(const char *url, const seek_parse_result_t *ctx, char *output, size_t output_size) {
  size_t output_pos = 0;
  const char *p = url;
  struct tm now_tm;
  const struct tm *tmp = gmtime(&ctx->now_utc);

  if (!tmp)
    return -1;
  now_tm = *tmp;

  output[0] = '\0';
  while (*p) {
    int dollar = p[0] == '$' && p[1] == '{';

    if (dollar || (*p == '{' && (p == url || p[-1] != '$'))) {
      const char *inner = p + (dollar ? 2 : 1);
      int consumed = render_placeholder(inner, !dollar, ctx, &now_tm, output, output_size, &output_pos);
      if (consumed < 0)
        return -1;
      if (consumed > 0) {
        p = inner + consumed;
        continue;
      }
    }

    if (output_pos + 1 >= output_size) {
      logger(LOG_ERROR, "Resolved URL too long");
      return -1;
    }
    output[output_pos++] = *p++;
    output[output_pos] = '\0';
  }

  return 0;
}

int url_template_analyze(const char *url, url_template_analysis_t *analysis) {
  template_usage_t total = {0};
  const char *path_end;

  if (!url || !analysis)
    return -1;

  memset(analysis, 0, sizeof(*analysis));

  path_end = url + strcspn(url, "?");
  if (analyze_path(url, path_end, analysis, &total) != 0)
    return -1;
  if (*path_end == '?' && analyze_query(path_end + 1, analysis, &total) != 0)
    return -1;

  analysis->needs_begin = total.needs_begin;
  analysis->needs_end = total.needs_end;
  return 0;
}

int url_template_has_placeholders(const char *url) {
  if (!url)
    return 0;

  /* Any ${...} counts, known or not */
  if (strstr(url, "${"))
    return 1;

  for (const char *p = url; (p = strchr(p, '{')) != NULL;) {
    size_t name_len;
    keyword_t keyword;

    p++;
    if (is_be_placeholder(p))
      return 1;

    name_len = strcspn(p, ":}");
    keyword = find_keyword(p, name_len, 1);
    if (keyword != KEYWORD_NONE &&
        (p[name_len] == '}' || (p[name_len] == ':' && keyword_takes_pattern(keyword) && strchr(p, '}'))))
      return 1;
  }

  return 0;
}

int url_template_resolve(const char *url, const seek_parse_result_t *parse_result, char *output, size_t output_size) {
  if (!url || !parse_result || !output || output_size == 0)
    return -1;

  if (!parse_result->has_seek) {
    strncpy(output, url, output_size - 1);
    output[output_size - 1] = '\0';
    return 0;
  }

  if (parse_result->has_begin && !parse_result->begin_parsed) {
    logger(LOG_ERROR, "Failed to parse begin time '%s' for template", parse_result->begin_str);
    return -1;
  }

  if (parse_result->has_end && !parse_result->end_parsed) {
    logger(LOG_ERROR, "Failed to parse end time '%s' for template", parse_result->end_str);
    return -1;
  }

  return render_template_url(url, parse_result, output, output_size);
}

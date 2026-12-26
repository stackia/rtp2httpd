/**
 * HTTP Proxy Content Rewriting Module
 *
 * Provides URL rewriting capabilities for proxied content.
 * Currently supports M3U/HLS playlists with extensible architecture
 * for future content types (HTML, CSS, etc.)
 */

#include "http_proxy_rewrite.h"
#include "configuration.h"
#include "http_proxy.h"
#include "utils.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ========== M3U Detection ========== */

int rewrite_is_m3u_url(const char *url) {
  if (!url)
    return 0;

  const char *path_end = strpbrk(url, "?#");
  if (!path_end)
    path_end = url + strlen(url);

  size_t path_len = (size_t)(path_end - url);
  if (path_len >= 5 && strncasecmp(path_end - 5, ".m3u8", 5) == 0)
    return 1;
  if (path_len >= 4 && strncasecmp(path_end - 4, ".m3u", 4) == 0)
    return 1;

  return 0;
}

int rewrite_is_m3u_content_type(const char *content_type) {
  if (!content_type)
    return 0;

  /* Skip leading whitespace */
  while (*content_type && isspace((unsigned char)*content_type))
    content_type++;

  /* Check for known M3U MIME types */
  if (strncasecmp(content_type, "application/vnd.apple.mpegurl", 29) == 0)
    return 1;
  if (strncasecmp(content_type, "application/x-mpegurl", 21) == 0)
    return 1;
  if (strncasecmp(content_type, "audio/x-mpegurl", 15) == 0)
    return 1;
  if (strncasecmp(content_type, "audio/mpegurl", 13) == 0)
    return 1;

  return 0;
}

/* ========== URL Resolution Helpers ========== */

/**
 * Resolve a relative URL to an absolute http:// URL.
 * base_path is the upstream request path, which may carry a query string.
 */
static int rewrite_resolve_relative_url(const char *relative_url, const char *base_host, int base_port,
                                        const char *base_path, char *output, size_t output_size) {
  int result;
  char authority[HTTP_PROXY_HOST_SIZE + 16];

  /* Build host[:port] authority with IPv6 brackets, omitting default port */
  if (format_host_port_for_url(base_host, base_port, 80, authority, sizeof(authority)) < 0) {
    logger(LOG_ERROR, "rewrite_resolve_relative_url: authority too long");
    return -1;
  }

  if (relative_url[0] == '/') {
    /* Absolute path - use host:port directly */
    result = snprintf(output, output_size, "http://%s%s", authority, relative_url);
  } else {
    /* Relative path - keep base_path up to its last directory separator;
     * slashes inside the query string do not count */
    size_t dir_len = strcspn(base_path, "?#");
    while (dir_len > 0 && base_path[dir_len - 1] != '/')
      dir_len--;

    result = snprintf(output, output_size, "http://%s%.*s%s", authority, dir_len > 0 ? (int)dir_len : 1,
                      dir_len > 0 ? base_path : "/", relative_url);
  }

  if (result < 0 || (size_t)result >= output_size) {
    logger(LOG_ERROR, "rewrite_resolve_relative_url: buffer too small");
    return -1;
  }

  return 0;
}

/* Absolute references: "scheme://..." and the opaque "data:" form used by inline keys */
static int url_is_absolute(const char *url) {
  if (strncasecmp(url, "data:", 5) == 0)
    return 1;
  if (!isalpha((unsigned char)*url))
    return 0;
  while (isalnum((unsigned char)*url) || *url == '+' || *url == '-' || *url == '.')
    url++;
  return strncmp(url, "://", 3) == 0;
}

/**
 * Rewrite a single URL to proxy format
 * @return 0 on success, -1 if the URL must be left as it is
 */
static int rewrite_url_to_proxy_format(const rewrite_context_t *ctx, const char *url, char *output,
                                       size_t output_size) {
  char absolute_url[HTTP_PROXY_PATH_SIZE * 2];

  if (url[0] == '\0')
    return -1;

  if (!url_is_absolute(url)) {
    if (rewrite_resolve_relative_url(url, ctx->upstream_host, ctx->upstream_port, ctx->upstream_path, absolute_url,
                                     sizeof(absolute_url)) < 0)
      return -1;
    url = absolute_url;
  }

  /* Fails for schemes the proxy does not serve, such as https */
  return http_proxy_build_url(url, ctx->base_url, output, output_size);
}

/* ========== M3U Line Rewriting (Internal) ========== */

/**
 * Check if a line is a comment line (starts with #)
 */
static int is_comment_line(const char *line) {
  while (*line && isspace((unsigned char)*line))
    line++;
  return *line == '#';
}

/**
 * Find and extract URI attribute value from a comment line
 * Returns pointer to start of URI value and sets end pointer
 * Handles both URI="value" and URI=value formats
 * Only matches URI= that appears to be an HLS attribute (preceded by comma, colon, or start)
 */
static const char *find_uri_attribute(const char *line, const char **value_end, int *has_quotes) {
  const char *uri_pos = line;

  while ((uri_pos = strcasestr(uri_pos, "URI=")) != NULL) {
    /* Check that this is an attribute, not part of a URL */
    /* URI= should be preceded by comma, colon, space, or be at start */
    if (uri_pos > line) {
      char prev = *(uri_pos - 1);
      if (prev != ',' && prev != ':' && prev != ' ' && prev != '\t') {
        uri_pos++;
        continue;
      }
    }

    const char *value_start = uri_pos + 4; /* Skip "URI=" */

    if (*value_start == '"') {
      /* Quoted value */
      *has_quotes = 1;
      value_start++;
      const char *end = strchr(value_start, '"');
      if (end) {
        *value_end = end;
        return value_start;
      }
    } else {
      /* Unquoted value - ends at comma, space, or end of line */
      *has_quotes = 0;
      const char *end = value_start;
      while (*end && *end != ',' && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n') {
        end++;
      }
      if (end > value_start) {
        *value_end = end;
        return value_start;
      }
    }
    uri_pos++;
  }

  return NULL;
}

/**
 * Rewrite all URI attributes in a comment line (non-recursive)
 * @return New malloc'd string with rewritten URIs, or NULL if no rewrite needed
 */
static char *rewrite_uri_attributes(const rewrite_context_t *ctx, const char *line) {
  char *current = strdup(line);
  if (!current)
    return NULL;

  int modified = 0;
  size_t search_offset = 0;

  while (1) {
    const char *value_end;
    int has_quotes;
    const char *uri_value = find_uri_attribute(current + search_offset, &value_end, &has_quotes);

    if (!uri_value)
      break;

    /* Adjust pointers to be relative to current (not current + search_offset) */
    size_t value_offset = (size_t)(uri_value - current);
    size_t value_end_offset = (size_t)(value_end - current);

    /* Extract URI value */
    size_t uri_len = value_end_offset - value_offset;
    char *original_uri = malloc(uri_len + 1);
    if (!original_uri)
      break;
    memcpy(original_uri, current + value_offset, uri_len);
    original_uri[uri_len] = '\0';

    /* Rewrite the URI, or move the search past one that is left alone */
    char rewritten_uri[HTTP_PROXY_PATH_SIZE * 2];
    if (rewrite_url_to_proxy_format(ctx, original_uri, rewritten_uri, sizeof(rewritten_uri)) < 0) {
      free(original_uri);
      search_offset = value_end_offset + (has_quotes ? 1 : 0);
      continue;
    }

    free(original_uri);

    /* Build new line with rewritten URI */
    size_t prefix_len = value_offset;
    if (has_quotes)
      prefix_len--; /* Include opening quote position */
    size_t suffix_start = value_end_offset;
    if (has_quotes)
      suffix_start++; /* Skip closing quote */
    size_t suffix_len = strlen(current + suffix_start);
    size_t rewritten_len = strlen(rewritten_uri);

    size_t new_line_len = prefix_len + (has_quotes ? 1 : 0) + rewritten_len + (has_quotes ? 1 : 0) + suffix_len + 1;
    char *new_line = malloc(new_line_len);
    if (!new_line)
      break;

    char *ptr = new_line;
    memcpy(ptr, current, prefix_len);
    ptr += prefix_len;
    if (has_quotes)
      *ptr++ = '"';
    memcpy(ptr, rewritten_uri, rewritten_len);
    ptr += rewritten_len;
    if (has_quotes)
      *ptr++ = '"';
    memcpy(ptr, current + suffix_start, suffix_len + 1);

    /* Update search offset to point past the rewritten URI */
    search_offset = prefix_len + (has_quotes ? 1 : 0) + rewritten_len + (has_quotes ? 1 : 0);

    free(current);
    current = new_line;
    modified = 1;
  }

  if (modified) {
    return current;
  } else {
    free(current);
    return NULL;
  }
}

/**
 * Rewrite a single M3U line
 * @return New malloc'd string with rewritten content, or NULL if no changes
 */
static char *rewrite_m3u_line(const rewrite_context_t *ctx, const char *line, size_t line_len) {
  /* Skip empty lines */
  if (line_len == 0)
    return NULL;

  /* Make null-terminated copy for processing */
  char *line_copy = malloc(line_len + 1);
  if (!line_copy)
    return NULL;
  memcpy(line_copy, line, line_len);
  line_copy[line_len] = '\0';

  /* Remove trailing \r\n for processing */
  size_t process_len = line_len;
  while (process_len > 0 && (line_copy[process_len - 1] == '\r' || line_copy[process_len - 1] == '\n')) {
    line_copy[--process_len] = '\0';
  }

  char *result = NULL;

  if (is_comment_line(line_copy)) {
    /* Comment line - check for URI attributes */
    result = rewrite_uri_attributes(ctx, line_copy);
  } else if (process_len > 0) {
    /* Regular URL line */
    const char *url = line_copy;
    /* Skip leading whitespace */
    while (*url && isspace((unsigned char)*url))
      url++;

    char rewritten[HTTP_PROXY_PATH_SIZE * 2];
    if (rewrite_url_to_proxy_format(ctx, url, rewritten, sizeof(rewritten)) == 0)
      result = strdup(rewritten);
  }

  free(line_copy);
  return result;
}

/* ========== Main M3U Rewriting Function ========== */

int rewrite_m3u_content(const rewrite_context_t *ctx, const char *input, char **output, size_t *output_size) {
  if (!ctx || !input || !output || !output_size)
    return -1;

  size_t input_len = strlen(input);

  /* Limit body size to prevent memory exhaustion */
  if (input_len > REWRITE_MAX_BODY_SIZE) {
    logger(LOG_ERROR, "M3U content too large for rewriting: %zu bytes", input_len);
    return -1;
  }

  /* Estimate output size - rewritten URLs are typically longer */
  /* Assume worst case: every line is a URL that doubles in length */
  size_t estimated_size = input_len * 3;
  char *result = malloc(estimated_size);
  if (!result) {
    logger(LOG_ERROR, "Failed to allocate M3U rewrite buffer");
    return -1;
  }

  char *out_ptr = result;
  size_t remaining = estimated_size;
  const char *line_start = input;
  const char *input_end = input + input_len;

  while (line_start < input_end) {
    /* Find end of line */
    const char *line_end = line_start;
    while (line_end < input_end && *line_end != '\n')
      line_end++;

    /* Include the newline if present */
    if (line_end < input_end)
      line_end++;

    size_t line_len = (size_t)(line_end - line_start);

    /* Try to rewrite this line */
    char *rewritten = rewrite_m3u_line(ctx, line_start, line_len);

    if (rewritten) {
      /* Use rewritten line */
      size_t rewritten_len = strlen(rewritten);

      /* Check if we need to grow the buffer */
      while (rewritten_len + 2 > remaining) {
        size_t used = (size_t)(out_ptr - result);
        size_t new_size = estimated_size * 2;
        char *new_result = realloc(result, new_size);
        if (!new_result) {
          free(rewritten);
          free(result);
          logger(LOG_ERROR, "Failed to grow M3U rewrite buffer");
          return -1;
        }
        result = new_result;
        out_ptr = result + used;
        remaining = new_size - used;
        estimated_size = new_size;
      }

      memcpy(out_ptr, rewritten, rewritten_len);
      out_ptr += rewritten_len;
      remaining -= rewritten_len;

      /* Add line ending if original had one but rewritten doesn't */
      if (line_len > 0 && line_start[line_len - 1] == '\n' &&
          (rewritten_len == 0 || rewritten[rewritten_len - 1] != '\n')) {
        *out_ptr++ = '\n';
        remaining--;
      }

      free(rewritten);
    } else {
      /* Keep original line */
      if (line_len + 1 > remaining) {
        size_t used = (size_t)(out_ptr - result);
        size_t new_size = estimated_size * 2;
        char *new_result = realloc(result, new_size);
        if (!new_result) {
          free(result);
          logger(LOG_ERROR, "Failed to grow M3U rewrite buffer");
          return -1;
        }
        result = new_result;
        out_ptr = result + used;
        remaining = new_size - used;
        estimated_size = new_size;
      }

      memcpy(out_ptr, line_start, line_len);
      out_ptr += line_len;
      remaining -= line_len;
    }

    line_start = line_end;
  }

  *out_ptr = '\0';
  *output = result;
  *output_size = (size_t)(out_ptr - result);

  logger(LOG_DEBUG, "M3U rewrite: %zu bytes -> %zu bytes", input_len, *output_size);
  return 0;
}

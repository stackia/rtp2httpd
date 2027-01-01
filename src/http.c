#include "http.h"
#include "configuration.h"
#include "connection.h"
#include "http_headers.h"
#include "utils.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* Maximum allowed request body size (4MB) to prevent OOM from malicious
 * requests */
#define HTTP_REQUEST_BODY_MAX_SIZE (4 * 1024 * 1024)

static const char *const status_lines[] = {
    [STATUS_200] = "200 OK",
    [STATUS_204] = "204 No Content",
    [STATUS_304] = "304 Not Modified",
    [STATUS_400] = "400 Bad Request",
    [STATUS_401] = "401 Unauthorized",
    [STATUS_403] = "403 Forbidden",
    [STATUS_404] = "404 Not Found",
    [STATUS_405] = "405 Method Not Allowed",
    [STATUS_412] = "412 Precondition Failed",
    [STATUS_415] = "415 Unsupported Media Type",
    [STATUS_429] = "429 Too Many Requests",
    [STATUS_500] = "500 Internal Server Error",
    [STATUS_503] = "503 Service Unavailable",
};

void send_http_headers(connection_t *c, http_status_t status, const char *content_type, const char *extra_headers) {
  /* Fits the longest accepted r2h-token fully percent-encoded in Set-Cookie
   * next to a complete set of stream metadata headers. */
  char headers[4096];
  /* Room for the blank line is reserved, so the block is always terminated
   * even when a header has to be dropped. */
  const size_t size = sizeof(headers) - 2;
  size_t len = 0;
  int dropped = 0;

  str_appendf(headers, size, &len, "HTTP/1.1 %s\r\n", status_lines[status]);

  /* Content-Type (skip for 304 responses which have no body, or if NULL) */
  if (status != STATUS_304 && content_type && content_type[0])
    dropped |= str_appendf(headers, size, &len, "Content-Type: %s\r\n", content_type);

  if (content_type && strcmp(content_type, "text/event-stream") == 0) {
    /* SSE needs keep-alive and cache control */
    dropped |= str_appendf(headers, size, &len, "Cache-Control: no-cache\r\nConnection: keep-alive\r\n");
  } else {
    /* No keep-alive support for non-SSE responses */
    dropped |= str_appendf(headers, size, &len, "Connection: close\r\n");
  }

  /* Set-Cookie for r2h-token if needed (token was provided via URL query) */
  if (c->should_set_r2h_cookie && config.r2h_token && config.r2h_token[0] != '\0') {
    const char *cookie_path =
        (config.app_path_prefix && config.app_path_prefix[0] != '\0') ? config.app_path_prefix : "/";
    int cookie_len = http_build_r2h_token_cookie_header(headers + len, size - len, cookie_path);
    if (cookie_len >= 0) {
      len += (size_t)cookie_len;
    } else {
      headers[len] = '\0';
      dropped = 1;
    }
    c->should_set_r2h_cookie = 0; /* Only set once */
  }

  if (config.cors_allow_origin && config.cors_allow_origin[0])
    dropped |= str_appendf(headers, size, &len, "Access-Control-Allow-Origin: %s\r\n", config.cors_allow_origin);

  if (extra_headers && extra_headers[0])
    dropped |= str_appendf(headers, size, &len, "%s", extra_headers);

  if (dropped)
    logger(LOG_ERROR, "Response headers exceed %zu bytes, some were omitted", size);

  memcpy(headers + len, "\r\n", 2);
  len += 2;

  connection_queue_output(c, (const uint8_t *)headers, len);
  c->headers_sent = 1;
}

static int http_response_omits_body(const connection_t *c) {
  /* The parsed request may already be released, which leaves only the flag. */
  return c->request_is_head || (c->http_req && strcasecmp(c->http_req->method, "HEAD") == 0);
}

int http_send_body(connection_t *c, const uint8_t *body, size_t body_len) {
  if (http_response_omits_body(c))
    body_len = 0;

  return connection_queue_output_and_flush(c, body_len ? body : NULL, body_len);
}

void http_send_response(connection_t *c, http_status_t status, const char *content_type, const char *extra_headers,
                        const char *body, size_t body_len) {
  char headers[1024];

  snprintf(headers, sizeof(headers), "Content-Length: %zu\r\n%s", body_len, extra_headers ? extra_headers : "");
  send_http_headers(c, status, content_type, headers);
  http_send_body(c, (const uint8_t *)body, body_len);
}

void http_send_405(connection_t *c, const char *allow) {
  char headers[128];

  snprintf(headers, sizeof(headers), "Allow: %s\r\n", allow);
  http_send_response(c, STATUS_405, NULL, headers, NULL, 0);
}

int http_require_get(connection_t *c) {
  if (strcasecmp(c->http_req->method, "GET") == 0 || strcasecmp(c->http_req->method, "HEAD") == 0)
    return 1;
  http_send_405(c, "GET, HEAD");
  return 0;
}

int http_path_equals(const char *path, size_t path_len, const char *expected) {
  return strlen(expected) == path_len && memcmp(path, expected, path_len) == 0;
}

int http_path_has_prefix(const char *path, size_t path_len, const char *prefix) {
  size_t prefix_len = strlen(prefix);
  return path_len >= prefix_len && memcmp(path, prefix, prefix_len) == 0;
}

int http_send_file_body(connection_t *c, int file_fd, size_t file_size) {
  int dup_fd;

  if (http_response_omits_body(c))
    return connection_queue_output_and_flush(c, NULL, 0);

  /* The send queue closes the descriptor it is given. */
  dup_fd = dup(file_fd);
  if (dup_fd < 0) {
    logger(LOG_ERROR, "Failed to dup fd for file transmission: %s", strerror(errno));
    c->state = CONN_CLOSING;
    return -1;
  }

  if (connection_queue_file(c, dup_fd, 0, file_size) < 0) {
    logger(LOG_ERROR, "Failed to queue file for transmission");
    close(dup_fd);
    c->state = CONN_CLOSING;
    return -1;
  }
  return 0;
}

int http_url_decode(char *str) {
  char *src = str;
  char *dst = str;
  unsigned int hex_value;

  if (!str)
    return -1;

  while (*src) {
    if (*src == '%') {
      if (isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2]) &&
          sscanf(src + 1, "%2x", &hex_value) == 1) {
        *dst++ = (char)hex_value;
        src += 3;
      } else {
        return -1;
      }
    } else {
      *dst++ = *src++;
    }
  }

  *dst = '\0';
  return 0;
}

int http_url_decode_text(char *str) {
  if (http_url_decode(str) != 0)
    return -1;

  for (const char *p = str; *p; p++) {
    if (iscntrl((unsigned char)*p))
      return -1;
  }
  return 0;
}

static char *encode_url(const char *str, int keep_slash) {
  static const char hex_chars[] = "0123456789ABCDEF";
  size_t len;
  size_t encoded_len = 0;
  char *encoded;
  size_t i, j;

  if (!str)
    return NULL;

  len = strlen(str);

  /* Calculate required buffer size */
  for (i = 0; i < len; i++) {
    unsigned char c = (unsigned char)str[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || (keep_slash && c == '/')) {
      encoded_len++;
    } else {
      encoded_len += 3; /* %XX */
    }
  }

  encoded = malloc(encoded_len + 1);
  if (!encoded) {
    return NULL;
  }

  /* Encode the string */
  for (i = 0, j = 0; i < len; i++) {
    unsigned char c = (unsigned char)str[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || (keep_slash && c == '/')) {
      encoded[j++] = c;
    } else {
      encoded[j++] = '%';
      encoded[j++] = hex_chars[c >> 4];
      encoded[j++] = hex_chars[c & 0x0F];
    }
  }
  encoded[j] = '\0';

  return encoded;
}

char *http_url_encode(const char *str) { return encode_url(str, 1); }
char *http_url_encode_component(const char *str) { return encode_url(str, 0); }

static int http_filename_forbidden_char(unsigned char c) {
  return c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
         c == '>' || c == '|';
}

static size_t http_utf8_char_len(unsigned char c) {
  if ((c & 0x80) == 0)
    return 1;
  if ((c & 0xE0) == 0xC0)
    return 2;
  if ((c & 0xF0) == 0xE0)
    return 3;
  if ((c & 0xF8) == 0xF0)
    return 4;
  return 0;
}

static int http_filename_has_ts_suffix(const char *name, size_t len) {
  return len >= 3 && strcasecmp(name + len - 3, ".ts") == 0;
}

int http_sanitize_download_filename(const char *input, char *output, size_t output_size) {
  char tmp[HTTP_DOWNLOAD_FILENAME_MAX + 8];
  size_t out_len = 0;
  size_t i = 0;
  int pending_sep = 1;
  size_t name_len;

  if (!input || !output || output_size < 5)
    return -1;

  while (input[i] && out_len < HTTP_DOWNLOAD_FILENAME_MAX) {
    unsigned char c = (unsigned char)input[i];
    size_t char_len;

    if (http_filename_forbidden_char(c)) {
      if (!pending_sep && out_len + 1 <= HTTP_DOWNLOAD_FILENAME_MAX) {
        tmp[out_len++] = '_';
        pending_sep = 1;
      }
      i++;
      continue;
    }

    char_len = http_utf8_char_len(c);
    if (char_len == 0) {
      i++;
      continue;
    }
    if (out_len + char_len > HTTP_DOWNLOAD_FILENAME_MAX)
      break;

    memcpy(tmp + out_len, input + i, char_len);
    out_len += char_len;
    i += char_len;
    pending_sep = (c == '_' || c == ' ' || c == '.');
  }

  while (out_len > 0) {
    char tail = tmp[out_len - 1];
    if (tail == '_' || tail == '.' || tail == ' ')
      out_len--;
    else
      break;
  }

  if (out_len == 0)
    return -1;

  tmp[out_len] = '\0';

  if (!http_filename_has_ts_suffix(tmp, out_len)) {
    if (out_len + 3 >= sizeof(tmp))
      out_len = HTTP_DOWNLOAD_FILENAME_MAX - 3;
    tmp[out_len++] = '.';
    tmp[out_len++] = 't';
    tmp[out_len++] = 's';
    tmp[out_len] = '\0';
  }

  name_len = strlen(tmp);
  if (name_len + 1 > output_size)
    return -1;
  memcpy(output, tmp, name_len + 1);
  return 0;
}

static int http_is_rfc5987_attr_char(unsigned char c) {
  return isalnum((int)c) || c == '!' || c == '#' || c == '$' || c == '&' || c == '+' || c == '-' || c == '.' ||
         c == '^' || c == '_' || c == '`' || c == '|' || c == '~';
}

int http_build_content_disposition_header(const char *filename, char *output, size_t output_size) {
  char ascii[HTTP_DOWNLOAD_FILENAME_MAX + 8];
  char encoded[(HTTP_DOWNLOAD_FILENAME_MAX + 8) * 3];
  static const char hex_chars[] = "0123456789ABCDEF";
  size_t i;
  size_t ascii_len = 0;
  size_t encoded_len = 0;
  int has_non_ascii = 0;
  int ascii_has_alnum = 0;
  int written;

  if (!filename || !filename[0] || !output || output_size == 0)
    return -1;

  for (i = 0; filename[i]; i++) {
    unsigned char c = (unsigned char)filename[i];
    if (c >= 0x80) {
      has_non_ascii = 1;
      if (ascii_len + 1 < sizeof(ascii))
        ascii[ascii_len++] = '_';
    } else if (c != '"') {
      if (ascii_len + 1 < sizeof(ascii))
        ascii[ascii_len++] = (char)c;
      if (isalnum((int)c))
        ascii_has_alnum = 1;
    }
  }
  ascii[ascii_len] = '\0';
  if (!ascii_has_alnum)
    snprintf(ascii, sizeof(ascii), "download.ts");

  if (!has_non_ascii) {
    written = snprintf(output, output_size, "Content-Disposition: attachment; filename=\"%s\"\r\n", filename);
    if (written < 0 || (size_t)written >= output_size)
      return -1;
    return written;
  }

  for (i = 0; filename[i]; i++) {
    unsigned char c = (unsigned char)filename[i];
    if (http_is_rfc5987_attr_char(c)) {
      if (encoded_len + 1 >= sizeof(encoded))
        return -1;
      encoded[encoded_len++] = (char)c;
    } else {
      if (encoded_len + 3 >= sizeof(encoded))
        return -1;
      encoded[encoded_len++] = '%';
      encoded[encoded_len++] = hex_chars[c >> 4];
      encoded[encoded_len++] = hex_chars[c & 0x0F];
    }
  }
  encoded[encoded_len] = '\0';

  written = snprintf(output, output_size, "Content-Disposition: attachment; filename=\"%s\"; filename*=UTF-8''%s\r\n",
                     ascii, encoded);
  if (written < 0 || (size_t)written >= output_size)
    return -1;
  return written;
}

int http_build_r2h_token_cookie_header(char *buffer, size_t buffer_size, const char *path) {
  char *encoded_token;
  int written;

  if (!buffer || buffer_size == 0)
    return -1;

  if (!config.r2h_token || config.r2h_token[0] == '\0')
    return 0;

  encoded_token = http_url_encode(config.r2h_token);
  if (!encoded_token)
    return -1;

  written = snprintf(buffer, buffer_size,
                     "Set-Cookie: r2h-token=%s; Path=%s; HttpOnly; "
                     "SameSite=Strict\r\n",
                     encoded_token, path && path[0] ? path : "/");
  free(encoded_token);

  if (written < 0 || (size_t)written >= buffer_size)
    return -1;

  return written;
}

void http_request_init(http_request_t *req) {
  if (!req)
    return;
  memset(req, 0, sizeof(*req));
  req->parse_state = HTTP_PARSE_HEADERS;
  req->content_length = -1;
}

void http_request_cleanup(http_request_t *req) {
  if (!req)
    return;
  if (req->body) {
    free(req->body);
    req->body = NULL;
  }
  req->body_len = 0;
}

/**
 * Filter Cookie header to remove a specific cookie (case-insensitive name)
 * Cookie format: "name1=value1; name2=value2; ..."
 * @return Length of output string, or -1 on error
 */
static int http_filter_cookie(const char *cookie_header, const char *exclude_name, char *output, size_t output_size) {
  if (!cookie_header || !exclude_name || !output || output_size == 0) {
    return -1;
  }

  size_t exclude_len = strlen(exclude_name);
  size_t out_len = 0;
  const char *pos = cookie_header;
  int first_cookie = 1;

  output[0] = '\0';

  while (*pos) {
    /* Skip leading whitespace */
    while (*pos == ' ' || *pos == '\t')
      pos++;

    if (*pos == '\0')
      break;

    /* Find end of current cookie (semicolon or end of string) */
    const char *cookie_end = strchr(pos, ';');
    size_t cookie_len = cookie_end ? (size_t)(cookie_end - pos) : strlen(pos);

    /* Check if this cookie matches the one to exclude */
    int should_exclude = 0;
    if (cookie_len > exclude_len && pos[exclude_len] == '=' && strncasecmp(pos, exclude_name, exclude_len) == 0) {
      should_exclude = 1;
    }

    if (!should_exclude && cookie_len > 0) {
      /* Add separator if not first cookie */
      if (!first_cookie) {
        if (out_len + 2 >= output_size) {
          return -1; /* Buffer too small */
        }
        output[out_len++] = ';';
        output[out_len++] = ' ';
      }

      /* Copy cookie */
      if (out_len + cookie_len >= output_size) {
        return -1; /* Buffer too small */
      }
      memcpy(output + out_len, pos, cookie_len);
      out_len += cookie_len;
      first_cookie = 0;
    }

    /* Move to next cookie */
    if (cookie_end) {
      pos = cookie_end + 1;
    } else {
      break;
    }
  }

  output[out_len] = '\0';
  return (int)out_len;
}

static void http_request_append_raw_header(http_request_t *req, const struct phr_header *header, const char *value,
                                           size_t value_len) {
  size_t header_line_len = header->name_len + 2 + value_len + 2; /* "Name: Value\r\n" */

  if (!value || value_len == 0)
    return;
  if (req->raw_headers_len + header_line_len >= sizeof(req->raw_headers) - 1)
    return;

  str_appendf(req->raw_headers, sizeof(req->raw_headers), &req->raw_headers_len, "%.*s: %.*s\r\n",
              (int)header->name_len, header->name, (int)value_len, value);
}

int http_request_get_header(const http_request_t *req, const char *name, char *out, size_t out_size) {
  size_t name_len = strlen(name);
  const char *line = req->raw_headers;

  while (*line) {
    size_t line_len = strcspn(line, "\r\n");
    if (line_len >= name_len + 2 && strncasecmp(line, name, name_len) == 0 && line[name_len] == ':') {
      size_t value_len = line_len - name_len - 2;
      if (value_len >= out_size)
        return -2;
      memcpy(out, line + name_len + 2, value_len);
      out[value_len] = '\0';
      return 0;
    }
    line += line_len;
    line += strspn(line, "\r\n");
  }
  return -1;
}

static int http_header_is_forwarded(const struct phr_header *header) {
  /* Host, Connection, Content-Length and Transfer-Encoding are generated for
   * the upstream request. Accept-Encoding would allow compressed responses that
   * break rewriting, and X-Forwarded-* only describes the client side. */
  static const char *const excluded[] = {
      "Host",
      "Connection",
      "Content-Length",
      "Transfer-Encoding",
      "Accept-Encoding",
      "X-Forwarded-For",
      "X-Forwarded-Host",
      "X-Forwarded-Proto",
  };

  for (size_t i = 0; i < ARRAY_SIZE(excluded); i++) {
    if (http_header_name_is(header, excluded[i]))
      return 0;
  }
  return 1;
}

/* Save a header for proxy forwarding. The r2h-token can travel in Cookie and
 * User-Agent and must never reach the upstream. */
static void http_request_save_raw_header(http_request_t *req, const struct phr_header *header) {
  int is_cookie = http_header_name_is(header, "Cookie");
  char value[HTTP_COOKIE_BUFFER_SIZE];
  char filtered[HTTP_COOKIE_BUFFER_SIZE];
  int filtered_len;

  if (!http_header_is_forwarded(header))
    return;

  if (!config.r2h_token || config.r2h_token[0] == '\0' || (!is_cookie && !http_header_name_is(header, "User-Agent"))) {
    http_request_append_raw_header(req, header, header->value, header->value_len);
    return;
  }

  http_headers_copy_token(value, sizeof(value), header->value, header->value_len);
  filtered_len = is_cookie ? http_filter_cookie(value, "r2h-token", filtered, sizeof(filtered))
                           : http_filter_user_agent_token(value, filtered, sizeof(filtered));
  /* An empty result means the header held nothing but the token. */
  if (filtered_len > 0)
    http_request_append_raw_header(req, header, filtered, (size_t)filtered_len);
  else if (filtered_len < 0)
    logger(LOG_WARN, "Dropping %.*s header after r2h-token filtering failed", (int)header->name_len, header->name);
}

static void http_request_consume_header(http_request_t *req, const struct phr_header *header) {
  if (!header->name)
    return;

  http_request_save_raw_header(req, header);

  if (http_header_name_is(header, "Host")) {
    http_headers_copy_token(req->hostname, sizeof(req->hostname), header->value, header->value_len);
  } else if (http_header_name_is(header, "User-Agent")) {
    http_headers_copy_token(req->user_agent, sizeof(req->user_agent), header->value, header->value_len);
  } else if (http_header_name_is(header, "Accept")) {
    http_headers_copy_token(req->accept, sizeof(req->accept), header->value, header->value_len);
  } else if (http_header_name_is(header, "If-None-Match")) {
    http_headers_copy_token(req->if_none_match, sizeof(req->if_none_match), header->value, header->value_len);
  } else if (http_header_name_is(header, "X-Request-Snapshot")) {
    req->x_request_snapshot = (header->value_len > 0 && header->value[0] == '1');
  } else if (http_header_name_is(header, "X-Forwarded-For")) {
    const char *comma = memchr(header->value, ',', header->value_len);
    size_t ip_len = comma ? (size_t)(comma - header->value) : header->value_len;
    while (ip_len > 0 && (header->value[ip_len - 1] == ' ' || header->value[ip_len - 1] == '\t'))
      ip_len--;
    http_headers_copy_token(req->x_forwarded_for, sizeof(req->x_forwarded_for), header->value, ip_len);
  } else if (http_header_name_is(header, "X-Forwarded-Host")) {
    http_headers_copy_token(req->x_forwarded_host, sizeof(req->x_forwarded_host), header->value, header->value_len);
  } else if (http_header_name_is(header, "X-Forwarded-Proto")) {
    http_headers_copy_token(req->x_forwarded_proto, sizeof(req->x_forwarded_proto), header->value, header->value_len);
  } else if (http_header_name_is(header, "Content-Length")) {
    long cl;
    if (http_header_value_long(header, &cl) != 0 || cl < 0 || cl > INT_MAX)
      req->content_length = 0;
    else
      req->content_length = (int)cl;
  } else if (http_header_name_is(header, "Cookie")) {
    http_headers_copy_token(req->cookie, sizeof(req->cookie), header->value, header->value_len);
  } else if (http_header_name_is(header, "Access-Control-Request-Method")) {
    http_headers_copy_token(req->access_control_request_method, sizeof(req->access_control_request_method),
                            header->value, header->value_len);
  } else if (http_header_name_is(header, "Access-Control-Request-Headers")) {
    http_headers_copy_token(req->access_control_request_headers, sizeof(req->access_control_request_headers),
                            header->value, header->value_len);
  }
}

int http_parse_request(char *inbuf, int *in_len, http_request_t *req) {
  if (!inbuf || !in_len || !req)
    return -1;

  if (req->parse_state == HTTP_PARSE_HEADERS) {
    struct phr_header headers[HTTP_HEADERS_MAX];
    size_t num_headers = HTTP_HEADERS_MAX;
    const char *method = NULL;
    const char *path = NULL;
    size_t method_len = 0;
    size_t path_len = 0;
    int minor_version = -1;
    int pret;
    size_t leftover;

    pret = phr_parse_request(inbuf, (size_t)*in_len, &method, &method_len, &path, &path_len, &minor_version, headers,
                             &num_headers);
    if (pret == -2) {
      if (*in_len >= INBUF_SIZE)
        return -1; /* Headers do not fit in the input buffer */
      return 0;
    }
    if (pret < 0)
      return -1;
    if ((size_t)pret > (size_t)*in_len)
      return -1;

    http_headers_copy_token(req->method, sizeof(req->method), method, method_len);
    http_headers_copy_token(req->url, sizeof(req->url), path, path_len);

    for (size_t i = 0; i < num_headers; i++)
      http_request_consume_header(req, &headers[i]);

    leftover = (size_t)*in_len - (size_t)pret;
    memmove(inbuf, inbuf + pret, leftover);
    *in_len = (int)leftover;

    if (req->content_length > 0) {
      req->parse_state = HTTP_PARSE_BODY;
    } else {
      req->parse_state = HTTP_PARSE_COMPLETE;
      return 1;
    }
  }

  /* Parse body if needed */
  if (req->parse_state == HTTP_PARSE_BODY) {
    size_t body_size = (size_t)req->content_length;

    /* Check body size limit to prevent OOM from malicious requests */
    if (body_size > HTTP_REQUEST_BODY_MAX_SIZE) {
      return -1; /* Body too large */
    }

    /* Allocate body buffer if not already done */
    if (!req->body) {
      req->body = malloc(body_size + 1); /* +1 for null terminator */
      if (!req->body) {
        return -1; /* Allocation failed */
      }
      req->body_len = 0;
    }

    /* Calculate how much more we need */
    size_t remaining = body_size - req->body_len;
    size_t available = (size_t)*in_len;
    size_t to_copy = (available < remaining) ? available : remaining;

    if (to_copy > 0) {
      memcpy(req->body + req->body_len, inbuf, to_copy);
      req->body_len += to_copy;

      /* Shift buffer */
      memmove(inbuf, inbuf + to_copy, *in_len - (int)to_copy);
      *in_len -= (int)to_copy;
    }

    if (req->body_len >= body_size) {
      /* We have the full body */
      req->body[req->body_len] = '\0';
      req->parse_state = HTTP_PARSE_COMPLETE;
      return 1; /* Request complete */
    } else {
      return 0; /* Need more data */
    }
  }

  return 0;
}

/**
 * Find parameter in query/form string (case-insensitive)
 * @param query_string Query or form data string
 * @param param_name Parameter name to search for
 * @param param_len Length of parameter name
 * @return Pointer to parameter start, or NULL if not found
 */
static const char *find_query_param(const char *query_string, const char *param_name, size_t param_len) {
  const char *pos = query_string;

  while (pos && *pos) {
    /* Check if this position matches our parameter */
    if (strncasecmp(pos, param_name, param_len) == 0 && pos[param_len] == '=') {
      return pos;
    }

    /* Move to next parameter (find next &) */
    pos = strchr(pos, '&');
    if (pos) {
      pos++; /* Skip the & */
    }
  }

  return NULL;
}

int http_parse_query_param(const char *query_string, const char *param_name, char *value_buf, size_t value_size) {
  const char *param_start, *value_start, *value_end;
  size_t param_len = strlen(param_name);
  size_t value_len;

  if (!query_string || !param_name || !value_buf) {
    return -1;
  }

  /* Find parameter in query string (case-insensitive) */
  param_start = find_query_param(query_string, param_name, param_len);
  if (!param_start) {
    return -1; /* Parameter not found */
  }

  /* Find value start */
  value_start = param_start + param_len + 1; /* Skip "param=" */

  /* Find value end (next & or end of string) */
  value_end = strchr(value_start, '&');
  if (!value_end) {
    value_end = value_start + strlen(value_start);
  }

  /* Check value length */
  value_len = value_end - value_start;
  if (value_len >= value_size) {
    return -1; /* Value too long */
  }

  /* Copy value */
  strncpy(value_buf, value_start, value_len);
  value_buf[value_len] = '\0';

  /* URL decode the value in-place */
  if (http_url_decode(value_buf) != 0) {
    return -1; /* Invalid URL encoding */
  }

  return 0;
}

const char *http_find_url_label(const char *url) {
  const char *p;
  size_t len;

  if (!url) {
    return NULL;
  }

  len = strlen(url);
  if (len == 0) {
    return NULL;
  }

  /* Search backwards for '$' */
  p = url + len;
  while (p > url) {
    p--;
    if (*p == '$') {
      /* '$' at the very end of string (no label text after it) - not a label */
      if (p[1] == '\0') {
        continue;
      }
      /* '${' is a placeholder pattern, not a label */
      if (p[1] == '{') {
        continue;
      }
      return p;
    }
  }

  return NULL;
}

void http_strip_url_label(char *url) {
  const char *label = http_find_url_label(url);
  if (label) {
    /* Truncate at the '$' position */
    url[label - url] = '\0';
  }
}

int http_filter_user_agent_token(const char *user_agent, char *output, size_t output_size) {
  if (!user_agent || !output || output_size == 0) {
    return -1;
  }

  const char *token_start = strcasestr(user_agent, "R2HTOKEN/");
  if (!token_start) {
    /* No token found, copy as-is */
    size_t len = strlen(user_agent);
    if (len >= output_size) {
      return -1;
    }
    memcpy(output, user_agent, len + 1);
    return (int)len;
  }

  /* Find end of token (space or end of string) */
  const char *token_end = token_start + 9; /* Skip "R2HTOKEN/" */
  while (*token_end && *token_end != ' ' && *token_end != '\t')
    token_end++;

  /* Determine if there's a space before and after the token.
   * We want to remove exactly one space to avoid double spaces or missing spaces.
   * If token is at start: "R2HTOKEN/xxx suffix" -> "suffix"
   * If token is at end: "prefix R2HTOKEN/xxx" -> "prefix"
   * If token is in middle: "prefix R2HTOKEN/xxx suffix" -> "prefix suffix"
   */
  int has_leading_space = (token_start > user_agent && (*(token_start - 1) == ' ' || *(token_start - 1) == '\t'));
  int has_trailing_space = (*token_end == ' ' || *token_end == '\t');

  /* Determine prefix end point */
  const char *prefix_end = token_start;
  if (has_leading_space && has_trailing_space) {
    /* Token in middle: remove leading space, keep trailing space */
    prefix_end--;
  } else if (has_leading_space) {
    /* Token at end: remove leading space */
    prefix_end--;
  }
  /* If only trailing space or no spaces: prefix_end stays at token_start */

  /* Determine suffix start point */
  const char *suffix_start = token_end;
  if (!has_leading_space && has_trailing_space) {
    /* Token at start: skip trailing space */
    suffix_start++;
  }
  /* If token in middle or at end: suffix_start stays at token_end */

  /* Calculate output: prefix + suffix */
  size_t prefix_len = (size_t)(prefix_end - user_agent);
  size_t suffix_len = strlen(suffix_start);
  size_t total_len = prefix_len + suffix_len;

  if (total_len >= output_size) {
    return -1;
  }

  /* Copy prefix */
  if (prefix_len > 0) {
    memcpy(output, user_agent, prefix_len);
  }

  /* Copy suffix */
  if (suffix_len > 0) {
    memcpy(output + prefix_len, suffix_start, suffix_len);
  }

  output[total_len] = '\0';
  return (int)total_len;
}

int http_filter_query_param(const char *query_string, const char *exclude_param, char *output, size_t output_size) {
  if (!query_string || !exclude_param || !output || output_size == 0) {
    return -1;
  }

  size_t exclude_len = strlen(exclude_param);
  size_t out_len = 0;
  const char *pos = query_string;
  int first_param = 1;

  output[0] = '\0';

  while (pos && *pos) {
    /* Find end of current parameter */
    const char *param_end = strchr(pos, '&');
    size_t param_len = param_end ? (size_t)(param_end - pos) : strlen(pos);

    /* Check if this parameter matches the one to exclude */
    int should_exclude = 0;
    if (param_len > exclude_len && pos[exclude_len] == '=' && strncasecmp(pos, exclude_param, exclude_len) == 0) {
      should_exclude = 1;
    }

    if (!should_exclude && param_len > 0) {
      /* Add separator if not first parameter */
      if (!first_param) {
        if (out_len + 1 >= output_size) {
          return -1; /* Buffer too small */
        }
        output[out_len++] = '&';
      }

      /* Copy parameter */
      if (out_len + param_len >= output_size) {
        return -1; /* Buffer too small */
      }
      memcpy(output + out_len, pos, param_len);
      out_len += param_len;
      first_param = 0;
    }

    /* Move to next parameter */
    if (param_end) {
      pos = param_end + 1;
    } else {
      break;
    }
  }

  output[out_len] = '\0';
  return (int)out_len;
}

static void http_send_error(connection_t *conn, http_status_t status, const char *extra_headers, const char *body,
                            size_t body_len) {
  send_http_headers(conn, status, "text/html; charset=utf-8", extra_headers);
  http_send_body(conn, (const uint8_t *)body, body_len);
}

void http_send_400(connection_t *conn) {
  static const char body[] = "<!doctype html><title>400</title>Bad Request";

  http_send_error(conn, STATUS_400, NULL, body, sizeof(body) - 1);
}

void http_send_404(connection_t *conn) {
  static const char body[] = "<!doctype html><title>404</title>Not Found";

  http_send_error(conn, STATUS_404, NULL, body, sizeof(body) - 1);
}

void http_send_500(connection_t *conn) {
  static const char body[] = "<!doctype html><title>500</title>Internal Server Error";

  http_send_error(conn, STATUS_500, NULL, body, sizeof(body) - 1);
}

void http_send_503(connection_t *conn) {
  static const char body[] = "<!doctype html><title>503</title>Service Unavailable";

  http_send_error(conn, STATUS_503, NULL, body, sizeof(body) - 1);
}

void http_send_401(connection_t *conn) {
  static const char body[] = "<!doctype html><title>401</title>Unauthorized";

  http_send_error(conn, STATUS_401, "WWW-Authenticate: Bearer\r\n", body, sizeof(body) - 1);
}

void http_send_429(connection_t *conn, int retry_after_sec) {
  static const char body[] = "<!doctype html><title>429</title>Too Many Requests";
  char extra_headers[64];

  if (retry_after_sec < 1)
    retry_after_sec = 1;
  snprintf(extra_headers, sizeof(extra_headers), "Retry-After: %d\r\n", retry_after_sec);
  http_send_error(conn, STATUS_429, extra_headers, body, sizeof(body) - 1);
}

int http_parse_url_components(const char *url, char *protocol, char *host, char *port, char *path) {
  const char *p = url;
  size_t len;

  if (!url || !url[0])
    return -1;

  /* Initialize outputs */
  if (protocol)
    protocol[0] = '\0';
  if (host)
    host[0] = '\0';
  if (port)
    port[0] = '\0';
  if (path)
    path[0] = '\0';

  /* Check for protocol (http:// or https://) */
  const char *scheme_end = strstr(p, "://");
  if (scheme_end) {
    /* Extract protocol */
    len = scheme_end - p;
    if (protocol && len < 16) {
      strncpy(protocol, p, len);
      protocol[len] = '\0';
    }
    p = scheme_end + 3; /* Skip "://" */
  }

  /* Find end of host:port (either '/' or end of string) */
  const char *path_start = strchr(p, '/');
  const char *host_end = path_start ? path_start : (p + strlen(p));

  /* Extract path if present */
  if (path_start && path) {
    strncpy(path, path_start, 2047);
    path[2047] = '\0';
  }

  /* Parse host:port */
  const char *port_start = NULL;

  /* Handle IPv6 addresses [host]:port */
  if (*p == '[') {
    const char *bracket_end = strchr(p, ']');
    if (!bracket_end || bracket_end >= host_end)
      return -1;

    /* Extract IPv6 host */
    len = bracket_end - p - 1; /* Exclude brackets */
    if (host && len < 256) {
      strncpy(host, p + 1, len);
      host[len] = '\0';
    }

    /* Check for port after bracket */
    if (bracket_end + 1 < host_end && bracket_end[1] == ':') {
      port_start = bracket_end + 2;
    }
  } else {
    /* IPv4 or hostname - find last colon for port */
    /* But be careful: IPv6 without brackets has multiple colons */
    const char *first_colon = strchr(p, ':');
    const char *last_colon = NULL;

    if (first_colon && first_colon < host_end) {
      /* Check if there's another colon (IPv6 indicator) */
      const char *second_colon = strchr(first_colon + 1, ':');
      if (second_colon && second_colon < host_end) {
        /* Multiple colons = IPv6 without brackets, no port */
        len = host_end - p;
        if (host && len < 256) {
          strncpy(host, p, len);
          host[len] = '\0';
        }
      } else {
        /* Single colon = hostname:port or IPv4:port */
        last_colon = first_colon;
        len = last_colon - p;
        if (host && len < 256) {
          strncpy(host, p, len);
          host[len] = '\0';
        }
        port_start = last_colon + 1;
      }
    } else {
      /* No colon, just host */
      len = host_end - p;
      if (host && len < 256) {
        strncpy(host, p, len);
        host[len] = '\0';
      }
    }
  }

  /* Extract port if found */
  if (port_start && port) {
    len = host_end - port_start;
    if (len < 16) {
      strncpy(port, port_start, len);
      port[len] = '\0';
    }
  }

  return 0;
}

int http_match_host_header(const char *request_host_header, const char *expected_host) {
  char request_hostname[256];
  char expected_hostname[256];

  if (!request_host_header || !expected_host)
    return -1;

  /* Extract hostname from Host header (ignore port part).  Handles
   * "[IPv6]:port", bracketed/bare IPv6 literals, hostnames, and IPv4. */
  if (parse_host_port(request_host_header, request_hostname, sizeof(request_hostname), NULL) != 0)
    return 0;

  /* Normalize expected host: strip brackets if configured as "[IPv6]" */
  if (parse_host_port(expected_host, expected_hostname, sizeof(expected_hostname), NULL) != 0)
    return 0;

  /* Compare only the hostname parts (case-insensitive) */
  return (strcasecmp(request_hostname, expected_hostname) == 0) ? 1 : 0;
}

/**
 * Check if client-provided ETag matches server ETag
 * Supports wildcards, weak ETags (W/"..."), and comma-separated lists
 * @param if_none_match The If-None-Match header value from client
 * @param etag The server's ETag value
 * @return 1 if matches, 0 otherwise
 */
static int etag_matches(const char *if_none_match, const char *etag) {
  const char *p;
  size_t etag_len;

  if (!if_none_match || !if_none_match[0] || !etag)
    return 0;

  /* Check for wildcard */
  if (if_none_match[0] == '*' && if_none_match[1] == '\0')
    return 1;

  /* Parse comma-separated ETag list */
  p = if_none_match;
  etag_len = strlen(etag);

  while (*p) {
    const char *token_start;
    const char *token_end;
    size_t token_len;
    const char *candidate;
    size_t candidate_len;

    /* Skip whitespace and commas */
    while (*p == ' ' || *p == '\t' || *p == ',')
      p++;

    if (*p == '\0')
      break;

    token_start = p;
    while (*p && *p != ',')
      p++;
    token_end = p;

    /* Trim trailing whitespace */
    while (token_end > token_start && (token_end[-1] == ' ' || token_end[-1] == '\t'))
      token_end--;

    token_len = (size_t)(token_end - token_start);
    if (token_len == 0)
      continue;

    /* Check for wildcard */
    if (token_len == 1 && token_start[0] == '*')
      return 1;

    candidate = token_start;
    candidate_len = token_len;

    /* Handle weak ETags (W/) */
    if (candidate_len > 2 && candidate[0] == 'W' && candidate[1] == '/') {
      candidate += 2;
      candidate_len -= 2;

      while (candidate_len > 0 && (*candidate == ' ' || *candidate == '\t')) {
        candidate++;
        candidate_len--;
      }
    }

    /* Remove surrounding quotes from ETag if present */
    if (candidate_len > 2 && candidate[0] == '"' && candidate[candidate_len - 1] == '"') {
      candidate++;
      candidate_len -= 2;
    }

    /* Compare ETags */
    if (candidate_len == etag_len && strncmp(candidate, etag, etag_len) == 0)
      return 1;
  }

  return 0;
}

int http_check_etag_and_send_304(connection_t *c, const char *etag, const char *content_type) {
  char extra_headers[256];

  /* If no ETag provided or no If-None-Match header, cannot use caching */
  if (!c || !etag || !c->http_req || c->http_req->if_none_match[0] == '\0') {
    return 0;
  }

  /* Check if client's ETag matches server's current ETag */
  if (!etag_matches(c->http_req->if_none_match, etag)) {
    return 0; /* No match, content should be sent */
  }

  /* ETag matches - send 304 Not Modified response */
  snprintf(extra_headers, sizeof(extra_headers),
           "ETag: \"%s\"\r\n"
           "Content-Length: 0\r\n"
           "Cache-Control: no-cache\r\n",
           etag);

  send_http_headers(c, STATUS_304, content_type, extra_headers);
  connection_queue_output_and_flush(c, NULL, 0);

  return 1; /* 304 was sent */
}

int http_build_etag_headers(char *buffer, size_t buffer_size, size_t content_length, const char *etag,
                            const char *additional_headers) {
  int written = 0;

  if (!buffer || buffer_size == 0) {
    return -1;
  }

  /* Start with Content-Length */
  written = snprintf(buffer, buffer_size, "Content-Length: %zu\r\n", content_length);
  if (written < 0 || (size_t)written >= buffer_size) {
    return -1;
  }

  /* Add ETag and Cache-Control if ETag is provided */
  if (etag) {
    int etag_written = snprintf(buffer + written, buffer_size - written,
                                "ETag: \"%s\"\r\n"
                                "Cache-Control: no-cache\r\n",
                                etag);
    if (etag_written < 0 || (size_t)(written + etag_written) >= buffer_size) {
      return -1;
    }
    written += etag_written;
  }

  /* Add any additional headers */
  if (additional_headers && additional_headers[0] != '\0') {
    int add_written = snprintf(buffer + written, buffer_size - written, "%s\r\n", additional_headers);
    if (add_written < 0 || (size_t)(written + add_written) >= buffer_size) {
      return -1;
    }
    written += add_written;
  }

  return written;
}

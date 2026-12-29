#include "upnp_client.h"
#include "connection.h"
#include "http_chunked_decoder.h"
#include "http_headers.h"
#include "platform_compat.h"
#include "poller.h"
#include "utils.h"
#include "worker.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define UPNP_MAX_HEADER_SIZE 8192
#define UPNP_READ_SIZE 4096

struct upnp_request_s {
  int fd;
  int64_t deadline;
  upnp_response_cb callback;
  void *user_data;
  struct in_addr local_addr;

  char *output;
  size_t output_len;
  size_t output_sent;

  /* Header bytes until the header block is complete, then the decoded body */
  char *input;
  size_t input_len;
  size_t max_body;
  int status; /* 0 until the final response header was parsed */
  int is_chunked;
  long content_length; /* -1 if unknown */
  http_chunked_decoder_t decoder;

  struct upnp_request_s *next;
};

static upnp_request_t *requests = NULL;

static void request_free(upnp_request_t *request) {
  for (upnp_request_t **link = &requests; *link; link = &(*link)->next) {
    if (*link == request) {
      *link = request->next;
      break;
    }
  }
  if (request->fd >= 0) {
    worker_remove_fd(request->fd);
    close(request->fd);
  }
  free(request->output);
  free(request->input);
  free(request);
}

static void request_finish(upnp_request_t *request, upnp_result_t result) {
  upnp_response_cb callback = request->callback;
  void *user_data = request->user_data;
  char *input = request->input;
  upnp_response_t response = {
      .result = result,
      .status = result == UPNP_RESULT_RESPONSE ? request->status : 0,
      .body = result == UPNP_RESULT_RESPONSE ? input : "",
      .body_len = result == UPNP_RESULT_RESPONSE ? request->input_len : 0,
      .local_addr = request->local_addr,
  };

  /* Released first, so the callback can start the next request freely */
  request->input = NULL;
  request_free(request);
  callback(&response, user_data);
  free(input);
}

static int append_body(void *opaque, const uint8_t *data, size_t len) {
  upnp_request_t *request = opaque;

  if (len > request->max_body - request->input_len)
    return -1;
  memcpy(request->input + request->input_len, data, len);
  request->input_len += len;
  return 0;
}

/* Feed body bytes.
 * @return 1 when the body is complete, 0 to read on, -1 if it is invalid, -2 if
 *         it is too large */
static int receive_body(upnp_request_t *request, const uint8_t *data, size_t len) {
  if (request->is_chunked) {
    size_t consumed = 0;
    size_t before = request->input_len;
    http_chunked_decode_result_t result =
        http_chunked_decoder_feed(&request->decoder, data, len, append_body, request, &consumed);

    if (result == HTTP_CHUNKED_DECODE_ERROR)
      return request->max_body - before < len ? -2 : -1;
    return result == HTTP_CHUNKED_DECODE_DONE;
  }

  if (request->content_length >= 0 && len > (size_t)request->content_length - request->input_len)
    len = (size_t)request->content_length - request->input_len;
  if (append_body(request, data, len) < 0)
    return -2;
  return request->content_length >= 0 && request->input_len == (size_t)request->content_length;
}

/* Parse the header block once it is complete, skipping interim responses.
 * @return Same as receive_body() */
static int receive_header(upnp_request_t *request) {
  struct phr_header headers[HTTP_HEADERS_MAX];
  const struct phr_header *encoding;
  uint8_t rest[UPNP_READ_SIZE];
  size_t num_headers, rest_len;
  const char *message;
  size_t message_len;
  int minor_version, status, header_len;

  for (;;) {
    num_headers = HTTP_HEADERS_MAX;
    header_len = phr_parse_response(request->input, request->input_len, &minor_version, &status, &message, &message_len,
                                    headers, &num_headers);
    if (header_len == -2)
      return request->input_len >= UPNP_MAX_HEADER_SIZE ? -2 : 0;
    if (header_len < 0)
      return -1;
    if (status >= 200)
      break;
    request->input_len -= (size_t)header_len;
    memmove(request->input, request->input + header_len, request->input_len);
  }

  /* The header block grew by at most one read since the last attempt */
  rest_len = request->input_len - (size_t)header_len;
  if (rest_len > sizeof(rest))
    return -1;
  memcpy(rest, request->input + header_len, rest_len);

  encoding = http_headers_find(headers, num_headers, "Transfer-Encoding");
  if (encoding) {
    if (encoding->value_len != 7 || strncasecmp(encoding->value, "chunked", 7) != 0)
      return -1;
    request->is_chunked = 1;
    http_chunked_decoder_init(&request->decoder);
  } else if (http_headers_find(headers, num_headers, "Content-Length")) {
    if (http_headers_get_long(headers, num_headers, "Content-Length", &request->content_length) != 0 ||
        request->content_length < 0)
      return -1;
    if ((unsigned long)request->content_length > request->max_body)
      return -2;
  }
  if (status == 204 || status == 304)
    request->content_length = 0;

  request->status = status;
  request->input_len = 0;
  return receive_body(request, rest, rest_len);
}

static int send_output(upnp_request_t *request) {
  while (request->output_sent < request->output_len) {
    ssize_t sent = send(request->fd, request->output + request->output_sent, request->output_len - request->output_sent,
                        MSG_NOSIGNAL);
    if (sent < 0) {
      if (errno == EINTR)
        continue;
      return errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN ? 0 : -1;
    }
    request->output_sent += (size_t)sent;
  }
  return 0;
}

static void request_progress(int fd, uint32_t events, void *user_data) {
  upnp_request_t *request = user_data;
  struct sockaddr_in local;
  socklen_t local_len = sizeof(local);
  int socket_error = 0;
  socklen_t error_len = sizeof(socket_error);

  (void)events; /* Sending and receiving find out what is possible */
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_len) < 0 || socket_error != 0) {
    request_finish(request, request->output_sent ? UPNP_RESULT_INVALID : UPNP_RESULT_CONNECT_FAILED);
    return;
  }
  if (request->local_addr.s_addr == 0 && getsockname(request->fd, (struct sockaddr *)&local, &local_len) == 0)
    request->local_addr = local.sin_addr;

  /* A device may answer and close before it has read everything, so a failed
   * send still leaves the response to be read. */
  int send_failed = send_output(request) < 0;

  for (;;) {
    uint8_t buffer[UPNP_READ_SIZE];
    ssize_t received = recv(request->fd, buffer, sizeof(buffer), 0);
    int result;

    if (received < 0) {
      if (errno == EINTR)
        continue;
      if ((errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN) && !send_failed)
        return;
      request_finish(request, UPNP_RESULT_INVALID);
      return;
    }
    if (received == 0) {
      /* Without any length the end of the connection ends the body */
      int complete = request->status && !request->is_chunked && request->content_length < 0;
      request->input[request->input_len] = '\0';
      request_finish(request, complete ? UPNP_RESULT_RESPONSE : UPNP_RESULT_INVALID);
      return;
    }

    if (request->status) {
      result = receive_body(request, buffer, (size_t)received);
    } else {
      size_t room = UPNP_MAX_HEADER_SIZE - request->input_len;
      if ((size_t)received > room) {
        result = -2;
      } else {
        memcpy(request->input + request->input_len, buffer, (size_t)received);
        request->input_len += (size_t)received;
        result = receive_header(request);
      }
    }

    if (result != 0) {
      if (result > 0)
        request->input[request->input_len] = '\0';
      request_finish(request, result > 0    ? UPNP_RESULT_RESPONSE
                              : result < -1 ? UPNP_RESULT_TOO_LARGE
                                            : UPNP_RESULT_INVALID);
      return;
    }
  }
}

upnp_request_t *upnp_request_start(const upnp_request_params_t *params, upnp_response_cb callback, void *user_data) {
  upnp_request_t *request = calloc(1, sizeof(*request));
  size_t body_len = params->body ? strlen(params->body) : 0;
  size_t output_size;
  char host[INET_ADDRSTRLEN];
  char content_length[48] = "";

  if (!request)
    return NULL;

  request->fd = -1;
  request->callback = callback;
  request->user_data = user_data;
  request->max_body = params->max_body;
  request->content_length = -1;
  request->deadline = get_time_ms() + params->timeout_ms;

  output_size = strlen(params->path) + (params->headers ? strlen(params->headers) : 0) + body_len + 256;
  request->output = malloc(output_size);
  /* Room for the larger of the two uses, plus the terminator */
  request->input = malloc((params->max_body > UPNP_MAX_HEADER_SIZE ? params->max_body : UPNP_MAX_HEADER_SIZE) + 1);
  if (!request->output || !request->input || !inet_ntop(AF_INET, &params->addr.sin_addr, host, sizeof(host)))
    goto fail;

  if (params->body)
    snprintf(content_length, sizeof(content_length), "Content-Length: %zu\r\n", body_len);
  if (str_appendf(request->output, output_size, &request->output_len,
                  "%s %s HTTP/1.1\r\nHost: %s:%d\r\nUser-Agent: " PACKAGE "/" VERSION
                  " UPnP/1.0\r\nConnection: close\r\n%s%s\r\n%s",
                  params->method, params->path, host, ntohs(params->addr.sin_port), content_length,
                  params->headers ? params->headers : "", params->body ? params->body : "") < 0)
    goto fail;

  request->fd = socket(AF_INET, SOCK_STREAM, 0);
  if (request->fd < 0)
    goto fail;
  platform_set_nosigpipe(request->fd);
  if (connection_set_nonblocking(request->fd) < 0 ||
      (connect(request->fd, (const struct sockaddr *)&params->addr, sizeof(params->addr)) < 0 &&
       errno != EINPROGRESS)) {
    logger(LOG_DEBUG, "UPnP: connect to %s:%d failed: %s", host, ntohs(params->addr.sin_port), strerror(errno));
    goto fail;
  }
  if (worker_add_fd(request->fd, POLLER_IN | POLLER_OUT | POLLER_HUP | POLLER_ERR | POLLER_RDHUP, request_progress,
                    request) < 0) {
    close(request->fd);
    request->fd = -1;
    goto fail;
  }

  request->next = requests;
  requests = request;
  return request;

fail:
  if (request->fd >= 0) {
    close(request->fd);
    request->fd = -1;
  }
  request_free(request);
  return NULL;
}

void upnp_request_cancel(upnp_request_t *request) {
  if (request)
    request_free(request);
}

void upnp_client_tick(int64_t now) {
  /* A callback can start or cancel any request, so restart after each one */
  for (upnp_request_t *request = requests; request;) {
    if (now < request->deadline) {
      request = request->next;
      continue;
    }
    request_finish(request, UPNP_RESULT_TIMEOUT);
    request = requests;
  }
}

void upnp_client_cleanup(void) {
  while (requests)
    request_free(requests);
}

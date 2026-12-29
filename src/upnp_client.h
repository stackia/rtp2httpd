#ifndef __UPNP_CLIENT_H__
#define __UPNP_CLIENT_H__

#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>

/* Non-blocking HTTP client for UPnP devices on the LAN: device descriptions and
 * SOAP actions. Hosts are IPv4 literals, redirects are never followed, and
 * every exchange is bounded in size and time. State is local to the worker. */

typedef enum {
  UPNP_RESULT_RESPONSE = 0, /* A complete response arrived; check the status */
  UPNP_RESULT_CONNECT_FAILED,
  UPNP_RESULT_TIMEOUT,
  UPNP_RESULT_TOO_LARGE,
  UPNP_RESULT_INVALID /* Not a complete HTTP response */
} upnp_result_t;

typedef struct {
  upnp_result_t result;
  int status;       /* HTTP status, 0 without a response */
  const char *body; /* NUL-terminated, never NULL */
  size_t body_len;
  struct in_addr local_addr; /* Our address on the route to the device */
} upnp_response_t;

/** Receives the outcome of a request, whose handle is already invalid. */
typedef void (*upnp_response_cb)(const upnp_response_t *response, void *user_data);

typedef struct {
  const char *method;
  struct sockaddr_in addr;
  const char *path;
  const char *headers; /* Extra header lines including CRLF, or NULL */
  const char *body;    /* NULL if none */
  size_t max_body;     /* Largest response body accepted */
  int timeout_ms;      /* For the whole exchange */
} upnp_request_params_t;

typedef struct upnp_request_s upnp_request_t;

/**
 * Start a request. Its callback only runs the event loop or
 * upnp_client_tick(), never from this function.
 * @return Request handle, or NULL if it could not be started
 */
upnp_request_t *upnp_request_start(const upnp_request_params_t *params, upnp_response_cb callback, void *user_data);

/** Abort a request without running its callback. NULL is allowed. */
void upnp_request_cancel(upnp_request_t *request);

/** Expire requests that ran out of time. */
void upnp_client_tick(int64_t now);

/** Abort every request, without running callbacks. */
void upnp_client_cleanup(void);

#endif /* __UPNP_CLIENT_H__ */

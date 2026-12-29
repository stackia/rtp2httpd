#ifndef __UPNP_SOAP_H__
#define __UPNP_SOAP_H__

#include "upnp_xml.h"
#include <stddef.h>

#define SOAP_MAX_ARGS 32
#define SOAP_NAME_SIZE 64
#define SOAP_SERVICE_SIZE 128

/* UPnP error codes defined by the device architecture */
#define UPNP_ERROR_INVALID_ACTION 401
#define UPNP_ERROR_INVALID_ARGS 402
#define UPNP_ERROR_ACTION_FAILED 501

typedef struct {
  char name[SOAP_NAME_SIZE];
  const char *value; /* Unescaped, never NULL */
} soap_arg_t;

/* An action call, its response or a fault */
typedef struct {
  char service[SOAP_SERVICE_SIZE]; /* Service type, i.e. the action's namespace. Empty for a fault. */
  char action[SOAP_NAME_SIZE];     /* Without the "Response" suffix. Empty for a fault. */
  int is_response;
  int is_fault;
  int error_code; /* UPnP error of a fault, 0 if it carries none */
  char error_description[256];
  soap_arg_t args[SOAP_MAX_ARGS];
  int arg_count;
  char *storage; /* Backs the argument values */
} soap_message_t;

/* Argument passed to the builders. The value is escaped by them. */
typedef struct {
  const char *name;
  const char *value;
} soap_param_t;

/**
 * Parse a SOAP 1.1 envelope.
 * @param max_text Upper bound for the total size of the argument values
 * @return 0 on success (including faults), -1 if it is not a valid envelope,
 *         has repeated arguments or exceeds a limit. msg needs no cleanup then.
 */
int soap_parse(const char *body, size_t body_len, size_t max_text, soap_message_t *msg);

void soap_message_free(soap_message_t *msg);

/** @return The argument's value, or NULL if it is missing */
const char *soap_arg(const soap_message_t *msg, const char *name);

/**
 * Read an argument as an unsigned 32-bit integer.
 * @return 0 on success, -1 if it is missing or not a valid ui4
 */
int soap_arg_ui4(const soap_message_t *msg, const char *name, unsigned int *out);

/** Build an envelope. @return 0 on success, -1 if buf has failed */
int soap_build_request(upnp_buf_t *buf, const char *service, const char *action, const soap_param_t *params,
                       int param_count);
int soap_build_response(upnp_buf_t *buf, const char *service, const char *action, const soap_param_t *params,
                        int param_count);
int soap_build_fault(upnp_buf_t *buf, int error_code, const char *error_description);

#endif /* __UPNP_SOAP_H__ */

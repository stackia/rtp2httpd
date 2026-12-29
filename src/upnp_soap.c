#include "upnp_soap.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NS_ENVELOPE "http://schemas.xmlsoap.org/soap/envelope/"
#define NS_CONTROL "urn:schemas-upnp-org:control-1-0"

#define ENVELOPE_START                                                                                                 \
  "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"                                                                     \
  "<s:Envelope xmlns:s=\"" NS_ENVELOPE "\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
#define ENVELOPE_END "</s:Body></s:Envelope>\r\n"

static int copy_slice(char *out, size_t out_size, xml_slice_t slice) {
  if (slice.len >= out_size)
    return -1;
  memcpy(out, slice.ptr, slice.len);
  out[slice.len] = '\0';
  return 0;
}

/* Advance to the next child of the element at parent_depth.
 * @return 1 at the start of a child, 0 at the end of the parent, -1 on error */
static int next_child(xml_reader_t *reader, int parent_depth) {
  for (;;) {
    switch (xml_reader_next(reader)) {
    case XML_TOKEN_START:
      return 1;
    case XML_TOKEN_END:
      if (reader->depth < parent_depth)
        return 0;
      break;
    case XML_TOKEN_TEXT:
      break;
    default:
      return -1;
    }
  }
}

/* Read <UPnPError> wherever it is below <s:Fault>. Its elements are matched by
 * local name, because devices commonly get the namespace wrong. */
static int parse_fault(xml_reader_t *reader, soap_message_t *msg) {
  int depth = reader->depth;
  char code[16];

  msg->is_fault = 1;
  for (;;) {
    switch (xml_reader_next(reader)) {
    case XML_TOKEN_START:
      if (xml_reader_is(reader, NULL, "errorCode")) {
        if (xml_reader_text_to(reader, code, sizeof(code)) < 0)
          return -1;
        msg->error_code = atoi(code);
      } else if (xml_reader_is(reader, NULL, "errorDescription")) {
        upnp_buf_t text;
        upnp_buf_init(&text, 4096);
        if (xml_reader_text(reader, &text) < 0) {
          upnp_buf_free(&text);
          return -1;
        }
        snprintf(msg->error_description, sizeof(msg->error_description), "%s", text.data ? text.data : "");
        upnp_buf_free(&text);
      }
      break;
    case XML_TOKEN_END:
      if (reader->depth < depth)
        return 0;
      break;
    case XML_TOKEN_TEXT:
      break;
    default:
      return -1;
    }
  }
}

static int parse_action(xml_reader_t *reader, soap_message_t *msg, upnp_buf_t *text) {
  static const char suffix[] = "Response";
  size_t offsets[SOAP_MAX_ARGS];
  size_t action_len;
  int depth = reader->depth;
  int result;

  if (copy_slice(msg->service, sizeof(msg->service), reader->name.ns) < 0 ||
      copy_slice(msg->action, sizeof(msg->action), reader->name.local) < 0)
    return -1;

  action_len = strlen(msg->action);
  if (action_len >= sizeof(suffix) && strcmp(msg->action + action_len - (sizeof(suffix) - 1), suffix) == 0) {
    msg->action[action_len - (sizeof(suffix) - 1)] = '\0';
    msg->is_response = 1;
  }

  while ((result = next_child(reader, depth)) == 1) {
    soap_arg_t *arg = &msg->args[msg->arg_count];

    if (msg->arg_count >= SOAP_MAX_ARGS || copy_slice(arg->name, sizeof(arg->name), reader->name.local) < 0)
      return -1;
    for (int i = 0; i < msg->arg_count; i++) {
      if (strcmp(msg->args[i].name, arg->name) == 0)
        return -1;
    }

    offsets[msg->arg_count++] = text->len;
    if (xml_reader_text(reader, text) < 0 || upnp_buf_append(text, "", 1) < 0)
      return -1;
  }

  /* The buffer no longer moves */
  for (int i = 0; i < msg->arg_count; i++)
    msg->args[i].value = text->data + offsets[i];
  return result;
}

int soap_parse(const char *body, size_t body_len, size_t max_text, soap_message_t *msg) {
  xml_reader_t reader;
  upnp_buf_t text;
  int found = 0;
  int result;

  memset(msg, 0, sizeof(*msg));
  upnp_buf_init(&text, max_text);
  xml_reader_init(&reader, body, body_len);

  if (xml_reader_next(&reader) != XML_TOKEN_START || !xml_reader_is(&reader, NS_ENVELOPE, "Envelope"))
    return -1;

  while ((result = next_child(&reader, 1)) == 1) {
    if (found || !xml_reader_is(&reader, NS_ENVELOPE, "Body")) {
      result = xml_reader_skip(&reader);
    } else if ((result = next_child(&reader, 2)) == 1) {
      found = 1;
      result =
          xml_reader_is(&reader, NS_ENVELOPE, "Fault") ? parse_fault(&reader, msg) : parse_action(&reader, msg, &text);
      /* Further entries of the body are not part of a UPnP message */
      while (result == 0 && (result = next_child(&reader, 2)) == 1)
        result = xml_reader_skip(&reader);
    }
    if (result < 0)
      break;
  }

  if (result < 0 || !found || xml_reader_next(&reader) != XML_TOKEN_EOF) {
    upnp_buf_free(&text);
    memset(msg, 0, sizeof(*msg));
    return -1;
  }
  msg->storage = text.data;
  return 0;
}

void soap_message_free(soap_message_t *msg) {
  free(msg->storage);
  memset(msg, 0, sizeof(*msg));
}

const char *soap_arg(const soap_message_t *msg, const char *name) {
  for (int i = 0; i < msg->arg_count; i++) {
    if (strcmp(msg->args[i].name, name) == 0)
      return msg->args[i].value;
  }
  return NULL;
}

int soap_arg_ui4(const soap_message_t *msg, const char *name, unsigned int *out) {
  const char *value = soap_arg(msg, name);
  unsigned long long number;
  size_t digits;

  if (!value)
    return -1;
  value += strspn(value, " \t\r\n");
  digits = strspn(value, "0123456789");
  if (digits == 0 || value[digits + strspn(value + digits, " \t\r\n")] != '\0')
    return -1;

  errno = 0;
  number = strtoull(value, NULL, 10);
  if (errno != 0 || number > UINT32_MAX)
    return -1;
  *out = (unsigned int)number;
  return 0;
}

static int build_action(upnp_buf_t *buf, const char *service, const char *action, const char *suffix,
                        const soap_param_t *params, int param_count) {
  upnp_buf_append_str(buf, ENVELOPE_START);
  upnp_buf_appendf(buf, "<u:%s%s xmlns:u=\"", action, suffix);
  upnp_buf_append_xml(buf, service);
  upnp_buf_append_str(buf, "\">");
  for (int i = 0; i < param_count; i++) {
    upnp_buf_appendf(buf, "<%s>", params[i].name);
    upnp_buf_append_xml(buf, params[i].value);
    upnp_buf_appendf(buf, "</%s>", params[i].name);
  }
  upnp_buf_appendf(buf, "</u:%s%s>", action, suffix);
  return upnp_buf_append_str(buf, ENVELOPE_END);
}

int soap_build_request(upnp_buf_t *buf, const char *service, const char *action, const soap_param_t *params,
                       int param_count) {
  return build_action(buf, service, action, "", params, param_count);
}

int soap_build_response(upnp_buf_t *buf, const char *service, const char *action, const soap_param_t *params,
                        int param_count) {
  return build_action(buf, service, action, "Response", params, param_count);
}

int soap_build_fault(upnp_buf_t *buf, int error_code, const char *error_description) {
  upnp_buf_append_str(buf, ENVELOPE_START "<s:Fault><faultcode>s:Client</faultcode>"
                                          "<faultstring>UPnPError</faultstring><detail>"
                                          "<UPnPError xmlns=\"" NS_CONTROL "\">");
  upnp_buf_appendf(buf, "<errorCode>%d</errorCode><errorDescription>", error_code);
  upnp_buf_append_xml(buf, error_description);
  return upnp_buf_append_str(buf, "</errorDescription></UPnPError></detail></s:Fault>" ENVELOPE_END);
}

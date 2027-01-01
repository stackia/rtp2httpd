#include "dms.h"
#include "configuration.h"
#include "dms_catalog.h"
#include "dms_events.h"
#include "dms_search.h"
#include "embedded_web.h"
#include "http.h"
#include "lan.h"
#include "lan_media.h"
#include "lan_services.h"
#include "m3u.h"
#include "ssdp.h"
#include "upnp_didl.h"
#include "upnp_soap.h"
#include "upnp_xml.h"
#include "utils.h"
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define DEVICE_TYPE "urn:schemas-upnp-org:device:MediaServer:1"
#define CONTENT_DIRECTORY_TYPE "urn:schemas-upnp-org:service:ContentDirectory:1"
#define CONNECTION_MANAGER_TYPE "urn:schemas-upnp-org:service:ConnectionManager:1"

#define DESCRIPTION_PATH "dlna/device.xml"
#define ICON_PATH "dlna/icon.png"
#define ICON_FILE "/assets/icon-192.png"

#define MAX_REQUEST_BODY 65536
#define MAX_REQUEST_TEXT 16384
/* Upper bound for the escaped DIDL-Lite document of one Browse response, less if
 * the send queue is short of memory. Devices fetch the rest page by page. */
#define MAX_RESULT_SIZE (512 * 1024)
/* Send queue space left for headers, envelope and partly filled buffers */
#define RESPONSE_OVERHEAD (8 * 1024)

/* Error codes of the services */
#define ERROR_NO_SUCH_OBJECT 701
#define ERROR_INVALID_CONNECTION_REFERENCE 706
#define ERROR_INVALID_SEARCH_CRITERIA 708
#define ERROR_NO_SUCH_CONTAINER 710

typedef enum {
  ENDPOINT_DESCRIPTION,
  ENDPOINT_SCPD,
  ENDPOINT_CONTROL,
  ENDPOINT_EVENTS,
  ENDPOINT_ICON,
} endpoint_t;

typedef struct {
  const char *path;
  endpoint_t endpoint;
  dms_service_t service;
} route_t;

static const route_t routes[] = {
    {DESCRIPTION_PATH, ENDPOINT_DESCRIPTION, DMS_SERVICE_CONTENT_DIRECTORY},
    {ICON_PATH, ENDPOINT_ICON, DMS_SERVICE_CONTENT_DIRECTORY},
    {"dlna/ContentDirectory.xml", ENDPOINT_SCPD, DMS_SERVICE_CONTENT_DIRECTORY},
    {"dlna/ConnectionManager.xml", ENDPOINT_SCPD, DMS_SERVICE_CONNECTION_MANAGER},
    {"dlna/control/ContentDirectory", ENDPOINT_CONTROL, DMS_SERVICE_CONTENT_DIRECTORY},
    {"dlna/control/ConnectionManager", ENDPOINT_CONTROL, DMS_SERVICE_CONNECTION_MANAGER},
    {"dlna/event/ContentDirectory", ENDPOINT_EVENTS, DMS_SERVICE_CONTENT_DIRECTORY},
    {"dlna/event/ConnectionManager", ENDPOINT_EVENTS, DMS_SERVICE_CONNECTION_MANAGER},
};

static const char *const service_types[] = {
    [DMS_SERVICE_CONTENT_DIRECTORY] = CONTENT_DIRECTORY_TYPE,
    [DMS_SERVICE_CONNECTION_MANAGER] = CONNECTION_MANAGER_TYPE,
};

/* clang-format off */
#define SCPD_START                                                                                                     \
  "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"                                                                     \
  "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion>"
#define SCPD_END "</scpd>\r\n"
#define ACTION(name, arguments)                                                                                        \
  "<action><name>" name "</name><argumentList>" arguments "</argumentList></action>"
#define ARGUMENT(name, direction, variable)                                                                            \
  "<argument><name>" name "</name><direction>" direction "</direction>"                                                \
  "<relatedStateVariable>" variable "</relatedStateVariable></argument>"
#define VARIABLE(name, type, events, extra)                                                                            \
  "<stateVariable sendEvents=\"" events "\"><name>" name "</name><dataType>" type "</dataType>" extra "</stateVariable>"
/* Common to Browse and Search */
#define LIST_ARGUMENTS                                                                                                 \
  ARGUMENT("Filter", "in", "A_ARG_TYPE_Filter")                                                                        \
  ARGUMENT("StartingIndex", "in", "A_ARG_TYPE_Index")                                                                  \
  ARGUMENT("RequestedCount", "in", "A_ARG_TYPE_Count")                                                                 \
  ARGUMENT("SortCriteria", "in", "A_ARG_TYPE_SortCriteria")                                                            \
  ARGUMENT("Result", "out", "A_ARG_TYPE_Result")                                                                       \
  ARGUMENT("NumberReturned", "out", "A_ARG_TYPE_Count")                                                                \
  ARGUMENT("TotalMatches", "out", "A_ARG_TYPE_Count")                                                                  \
  ARGUMENT("UpdateID", "out", "A_ARG_TYPE_UpdateID")
#define ALLOWED(value) "<allowedValue>" value "</allowedValue>"

static const char content_directory_scpd[] =
    SCPD_START "<actionList>"
    ACTION("GetSearchCapabilities", ARGUMENT("SearchCaps", "out", "SearchCapabilities"))
    ACTION("GetSortCapabilities", ARGUMENT("SortCaps", "out", "SortCapabilities"))
    ACTION("GetSystemUpdateID", ARGUMENT("Id", "out", "SystemUpdateID"))
    ACTION("Browse",
           ARGUMENT("ObjectID", "in", "A_ARG_TYPE_ObjectID")
           ARGUMENT("BrowseFlag", "in", "A_ARG_TYPE_BrowseFlag")
           LIST_ARGUMENTS)
    ACTION("Search",
           ARGUMENT("ContainerID", "in", "A_ARG_TYPE_ObjectID")
           ARGUMENT("SearchCriteria", "in", "A_ARG_TYPE_SearchCriteria")
           LIST_ARGUMENTS)
    "</actionList><serviceStateTable>"
    VARIABLE("SearchCapabilities", "string", "no", "")
    VARIABLE("SortCapabilities", "string", "no", "")
    VARIABLE("SystemUpdateID", "ui4", "yes", "")
    VARIABLE("A_ARG_TYPE_ObjectID", "string", "no", "")
    VARIABLE("A_ARG_TYPE_Result", "string", "no", "")
    VARIABLE("A_ARG_TYPE_BrowseFlag", "string", "no",
             "<allowedValueList>" ALLOWED("BrowseMetadata") ALLOWED("BrowseDirectChildren") "</allowedValueList>")
    VARIABLE("A_ARG_TYPE_SearchCriteria", "string", "no", "")
    VARIABLE("A_ARG_TYPE_Filter", "string", "no", "")
    VARIABLE("A_ARG_TYPE_SortCriteria", "string", "no", "")
    VARIABLE("A_ARG_TYPE_Index", "ui4", "no", "")
    VARIABLE("A_ARG_TYPE_Count", "ui4", "no", "")
    VARIABLE("A_ARG_TYPE_UpdateID", "ui4", "no", "")
    "</serviceStateTable>" SCPD_END;

static const char connection_manager_scpd[] =
    SCPD_START "<actionList>"
    ACTION("GetProtocolInfo",
           ARGUMENT("Source", "out", "SourceProtocolInfo")
           ARGUMENT("Sink", "out", "SinkProtocolInfo"))
    ACTION("GetCurrentConnectionIDs", ARGUMENT("ConnectionIDs", "out", "CurrentConnectionIDs"))
    ACTION("GetCurrentConnectionInfo",
           ARGUMENT("ConnectionID", "in", "A_ARG_TYPE_ConnectionID")
           ARGUMENT("RcsID", "out", "A_ARG_TYPE_RcsID")
           ARGUMENT("AVTransportID", "out", "A_ARG_TYPE_AVTransportID")
           ARGUMENT("ProtocolInfo", "out", "A_ARG_TYPE_ProtocolInfo")
           ARGUMENT("PeerConnectionManager", "out", "A_ARG_TYPE_ConnectionManager")
           ARGUMENT("PeerConnectionID", "out", "A_ARG_TYPE_ConnectionID")
           ARGUMENT("Direction", "out", "A_ARG_TYPE_Direction")
           ARGUMENT("Status", "out", "A_ARG_TYPE_ConnectionStatus"))
    "</actionList><serviceStateTable>"
    VARIABLE("SourceProtocolInfo", "string", "yes", "")
    VARIABLE("SinkProtocolInfo", "string", "yes", "")
    VARIABLE("CurrentConnectionIDs", "string", "yes", "")
    VARIABLE("A_ARG_TYPE_ConnectionStatus", "string", "no",
             "<allowedValueList>" ALLOWED("OK") ALLOWED("ContentFormatMismatch") ALLOWED("InsufficientBandwidth")
             ALLOWED("UnreliableChannel") ALLOWED("Unknown") "</allowedValueList>")
    VARIABLE("A_ARG_TYPE_ConnectionManager", "string", "no", "")
    VARIABLE("A_ARG_TYPE_Direction", "string", "no",
             "<allowedValueList>" ALLOWED("Input") ALLOWED("Output") "</allowedValueList>")
    VARIABLE("A_ARG_TYPE_ProtocolInfo", "string", "no", "")
    VARIABLE("A_ARG_TYPE_ConnectionID", "i4", "no", "")
    VARIABLE("A_ARG_TYPE_AVTransportID", "i4", "no", "")
    VARIABLE("A_ARG_TYPE_RcsID", "i4", "no", "")
    "</serviceStateTable>" SCPD_END;
/* clang-format on */

static int enabled = 0;

/* ── Responses ─────────────────────────────────────────────────────── */

static void send_xml(connection_t *c, http_status_t status, upnp_buf_t *buf) {
  char headers[256];

  snprintf(headers, sizeof(headers), "EXT:\r\nSERVER: %s\r\n", ssdp_server_name());
  lan_send_text(c, status, "text/xml; charset=\"utf-8\"", headers, buf);
}

static void send_fault(connection_t *c, int code, const char *description) {
  upnp_buf_t buf;

  logger(LOG_DEBUG, "DMS: Request failed: %d %s", code, description);
  upnp_buf_init(&buf, 4096);
  soap_build_fault(&buf, code, description);
  send_xml(c, STATUS_500, &buf);
}

static void send_response(connection_t *c, const soap_message_t *request, const soap_param_t *params, int count) {
  upnp_buf_t buf;

  upnp_buf_init(&buf, MAX_RESULT_SIZE + 4096);
  soap_build_response(&buf, request->service, request->action, params, count);
  send_xml(c, STATUS_200, &buf);
}

static void append_service(upnp_buf_t *buf, const char *prefix, const char *name) {
  upnp_buf_appendf(buf,
                   "<service><serviceType>urn:schemas-upnp-org:service:%s:1</serviceType>"
                   "<serviceId>urn:upnp-org:serviceId:%s</serviceId>",
                   name, name);
  upnp_buf_append_str(buf, "<SCPDURL>");
  upnp_buf_append_xml(buf, prefix);
  upnp_buf_appendf(buf, "/dlna/%s.xml</SCPDURL><controlURL>", name);
  upnp_buf_append_xml(buf, prefix);
  upnp_buf_appendf(buf, "/dlna/control/%s</controlURL><eventSubURL>", name);
  upnp_buf_append_xml(buf, prefix);
  upnp_buf_appendf(buf, "/dlna/event/%s</eventSubURL></service>", name);
}

/* Base URL at the address the device has used for its request */
static int request_base_url(const connection_t *c, char out[LAN_BASE_URL_SIZE]) {
  struct in_addr local;

  return lan_local_address(c, &local) < 0 ? -1 : lan_build_base_url(local, out, LAN_BASE_URL_SIZE);
}

/* Web page that control points offer to open for the device */
static void append_presentation_url(upnp_buf_t *buf, const connection_t *c) {
#if ENABLE_WEB_PLAYER
  char local_url[LAN_BASE_URL_SIZE];
  /* Unlike device endpoints, pages insist on a configured hostname */
  char *public_url = config.hostname && config.hostname[0] ? get_server_address() : NULL;

  if (public_url || request_base_url(c, local_url) == 0) {
    upnp_buf_append_str(buf, "<presentationURL>");
    upnp_buf_append_xml(buf, public_url ? public_url : local_url);
    upnp_buf_append_xml(buf, config.player_page_route ? config.player_page_route : "player");
    upnp_buf_append_str(buf, "</presentationURL>");
  }
  free(public_url);
#else
  (void)buf;
  (void)c;
#endif
}

static void send_description(connection_t *c) {
  const char *prefix = config.app_path_prefix ? config.app_path_prefix : "";
  char uuid[LAN_UUID_SIZE];
  upnp_buf_t buf;

  lan_device_uuid("dms", uuid);
  upnp_buf_init(&buf, 16384);
  upnp_buf_append_str(&buf, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                            "<root xmlns=\"urn:schemas-upnp-org:device-1-0\" xmlns:dlna=\"urn:schemas-dlna-org:"
                            "device-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion>"
                            "<device><deviceType>" DEVICE_TYPE "</deviceType><friendlyName>");
  upnp_buf_append_xml(&buf, lan_device_name());
  upnp_buf_append_str(&buf, "</friendlyName><manufacturer>rtp2httpd</manufacturer>"
                            "<manufacturerURL>https://github.com/stackia/rtp2httpd</manufacturerURL>"
                            "<modelDescription>IPTV media server</modelDescription>"
                            "<modelName>rtp2httpd</modelName><modelNumber>" VERSION "</modelNumber>");
  upnp_buf_appendf(&buf, "<UDN>uuid:%s</UDN><dlna:X_DLNADOC>DMS-1.50</dlna:X_DLNADOC>", uuid);
  upnp_buf_append_str(&buf, "<iconList><icon><mimetype>image/png</mimetype><width>192</width><height>192</height>"
                            "<depth>8</depth><url>");
  upnp_buf_append_xml(&buf, prefix);
  upnp_buf_append_str(&buf, "/" ICON_PATH "</url></icon></iconList><serviceList>");
  append_service(&buf, prefix, "ContentDirectory");
  append_service(&buf, prefix, "ConnectionManager");
  upnp_buf_append_str(&buf, "</serviceList>");
  append_presentation_url(&buf, c);
  upnp_buf_append_str(&buf, "</device></root>\r\n");
  send_xml(c, STATUS_200, &buf);
}

/* ── ContentDirectory ──────────────────────────────────────────────── */

static void append_object(upnp_buf_t *buf, const dms_object_t *object, const char *base_url, const char *filter) {
  if (!object->media_id) {
    didl_container_t container = {.id = object->id,
                                  .parent_id = object->parent_id,
                                  .title = object->title ? object->title : lan_device_name(),
                                  .child_count = object->child_count};
    didl_append_container(buf, &container, filter);
  } else {
    char url[LAN_MEDIA_URL_SIZE];
    const char *logo = object->channel->logo;
    didl_item_t item = {.id = object->id,
                        .parent_id = object->parent_id,
                        .ref_id = object->ref_id,
                        .title = object->title,
                        .channel_number = object->channel->number,
                        .mime = channel_format_mime(object->format),
                        .url = url};

    /* No ticket: the media server never runs with a token */
    if (snprintf(url, sizeof(url), "%slive/%s%s", base_url, object->media_id, channel_format_suffix(object->format)) >=
        (int)sizeof(url)) {
      buf->failed = 1;
      return;
    }
    /* Anything else is only meaningful to players of the playlist */
    if (logo && (strncasecmp(logo, "http://", 7) == 0 || strncasecmp(logo, "https://", 8) == 0))
      item.logo_url = logo;
    didl_append_item(buf, &item, filter);
  }
}

/* Objects of a response */
typedef struct {
  enum { LIST_OBJECT, LIST_CHILDREN, LIST_MATCHES } kind;
  dms_object_t object; /* The object itself or the container */
  size_t position;
  dms_search_t search;
} dms_list_t;

static int list_next(dms_list_t *list, dms_object_t *out) {
  if (list->kind == LIST_MATCHES)
    return dms_search_next(&list->search, out);
  if (list->kind == LIST_CHILDREN)
    return dms_catalog_next(&list->object, &list->position, out);
  *out = list->object;
  return list->position++ == 0 ? 0 : -1;
}

/* Append the requested page of a list, as far as it fits.
 * @param total Set to the length of the list
 * @return Number of objects written */
static unsigned int append_page(upnp_buf_t *buf, dms_list_t *list, unsigned int start, unsigned int requested,
                                size_t max_size, const char *base_url, const char *filter, unsigned int *total) {
  size_t used = upnp_xml_escaped_size(buf->data);
  unsigned int returned = 0;
  int is_full = 0;
  dms_object_t object;

  for (*total = 0; list_next(list, &object) == 0; (*total)++) {
    size_t before = buf->len;

    if (*total < start)
      continue;
    /* 0 requests all of them */
    if (is_full || (requested > 0 && returned == requested)) {
      if (list->kind == LIST_MATCHES) /* Only going through them tells how many there are */
        continue;
      *total = list->object.child_count;
      break;
    }
    append_object(buf, &object, base_url, filter);
    if (buf->failed)
      return 0;
    used += upnp_xml_escaped_size(buf->data + before);
    if (used > max_size && returned > 0) {
      upnp_buf_truncate(buf, before);
      is_full = 1;
    } else {
      returned++;
    }
  }
  return returned;
}

static void send_list(connection_t *c, const soap_message_t *request, dms_list_t *list) {
  char returned_text[16], total_text[16], update_id[16];
  char base_url[LAN_BASE_URL_SIZE];
  unsigned int start, requested, returned = 0, total = 0;
  size_t max_size;
  upnp_buf_t didl;

  if (soap_arg_ui4(request, "StartingIndex", &start) < 0 || soap_arg_ui4(request, "RequestedCount", &requested) < 0) {
    send_fault(c, UPNP_ERROR_INVALID_ARGS, "Invalid Args");
    return;
  }
  if (list->kind == LIST_OBJECT)
    start = requested = 0;
  if (request_base_url(c, base_url) < 0) {
    send_fault(c, UPNP_ERROR_ACTION_FAILED, "Action Failed");
    return;
  }

  max_size = connection_queue_available(c);
  max_size = max_size > RESPONSE_OVERHEAD ? max_size - RESPONSE_OVERHEAD : 0;
  if (max_size > MAX_RESULT_SIZE)
    max_size = MAX_RESULT_SIZE;

  upnp_buf_init(&didl, MAX_RESULT_SIZE + 65536);
  didl_begin(&didl);
  if (!didl.failed)
    returned = append_page(&didl, list, start, requested, max_size, base_url, soap_arg(request, "Filter"), &total);
  didl_end(&didl);
  if (didl.failed) {
    upnp_buf_free(&didl);
    send_fault(c, UPNP_ERROR_ACTION_FAILED, "Action Failed");
    return;
  }

  snprintf(returned_text, sizeof(returned_text), "%u", returned);
  snprintf(total_text, sizeof(total_text), "%u", total);
  snprintf(update_id, sizeof(update_id), "%u", (unsigned int)dms_events_update_id());
  {
    const soap_param_t params[] = {{"Result", didl.data},
                                   {"NumberReturned", returned_text},
                                   {"TotalMatches", total_text},
                                   {"UpdateID", update_id}};
    send_response(c, request, params, (int)ARRAY_SIZE(params));
  }
  upnp_buf_free(&didl);
}

/* SortCriteria is not evaluated by either action. The order is always that of
 * the playlist, and devices send criteria although GetSortCapabilities returns
 * none. */
static void handle_browse(connection_t *c, const soap_message_t *request) {
  const char *object_id = soap_arg(request, "ObjectID");
  const char *flag = soap_arg(request, "BrowseFlag");
  dms_list_t list = {.kind = LIST_CHILDREN};

  if (flag && strcmp(flag, "BrowseMetadata") == 0)
    list.kind = LIST_OBJECT;
  else if (!flag || strcmp(flag, "BrowseDirectChildren") != 0)
    object_id = NULL;
  if (!object_id)
    send_fault(c, UPNP_ERROR_INVALID_ARGS, "Invalid Args");
  else if (dms_catalog_find(object_id, &list.object) < 0 || (list.kind == LIST_CHILDREN && list.object.media_id))
    send_fault(c, ERROR_NO_SUCH_OBJECT, "No such object");
  else
    send_list(c, request, &list);
}

static void handle_search(connection_t *c, const soap_message_t *request) {
  const char *container_id = soap_arg(request, "ContainerID");
  const char *criteria = soap_arg(request, "SearchCriteria");
  dms_list_t list = {.kind = LIST_MATCHES};

  if (!container_id || !criteria)
    send_fault(c, UPNP_ERROR_INVALID_ARGS, "Invalid Args");
  else if (dms_catalog_find(container_id, &list.object) < 0 || list.object.media_id)
    send_fault(c, ERROR_NO_SUCH_CONTAINER, "No such container");
  else if (dms_search_init(&list.search, &list.object, criteria) < 0)
    send_fault(c, ERROR_INVALID_SEARCH_CRITERIA, "Unsupported or invalid search criteria");
  else
    send_list(c, request, &list);
}

static void handle_content_directory(connection_t *c, const soap_message_t *request) {
  if (strcmp(request->action, "Browse") == 0) {
    handle_browse(c, request);
  } else if (strcmp(request->action, "Search") == 0) {
    handle_search(c, request);
  } else if (strcmp(request->action, "GetSystemUpdateID") == 0) {
    char update_id[16];
    const soap_param_t params[] = {{"Id", update_id}};
    snprintf(update_id, sizeof(update_id), "%u", (unsigned int)dms_events_update_id());
    send_response(c, request, params, 1);
  } else if (strcmp(request->action, "GetSearchCapabilities") == 0) {
    const soap_param_t params[] = {{"SearchCaps", DMS_SEARCH_CAPABILITIES}};
    send_response(c, request, params, 1);
  } else if (strcmp(request->action, "GetSortCapabilities") == 0) {
    const soap_param_t params[] = {{"SortCaps", ""}};
    send_response(c, request, params, 1);
  } else {
    send_fault(c, UPNP_ERROR_INVALID_ACTION, "Invalid Action");
  }
}

/* ── ConnectionManager ─────────────────────────────────────────────── */

/* Without PrepareForConnection there is only the static connection 0 */
static void handle_connection_manager(connection_t *c, const soap_message_t *request) {
  if (strcmp(request->action, "GetProtocolInfo") == 0) {
    const soap_param_t params[] = {{"Source", UPNP_SOURCE_PROTOCOL_INFO}, {"Sink", ""}};
    send_response(c, request, params, (int)ARRAY_SIZE(params));
  } else if (strcmp(request->action, "GetCurrentConnectionIDs") == 0) {
    const soap_param_t params[] = {{"ConnectionIDs", "0"}};
    send_response(c, request, params, 1);
  } else if (strcmp(request->action, "GetCurrentConnectionInfo") == 0) {
    static const soap_param_t params[] = {
        {"RcsID", "-1"},
        {"AVTransportID", "-1"},
        {"ProtocolInfo", UPNP_LIVE_PROTOCOL_INFO},
        {"PeerConnectionManager", ""},
        {"PeerConnectionID", "-1"},
        {"Direction", "Output"},
        {"Status", "OK"},
    };
    const char *id = soap_arg(request, "ConnectionID");
    if (!id)
      send_fault(c, UPNP_ERROR_INVALID_ARGS, "Invalid Args");
    else if (strcmp(id, "0") != 0)
      send_fault(c, ERROR_INVALID_CONNECTION_REFERENCE, "Invalid connection reference");
    else
      send_response(c, request, params, (int)ARRAY_SIZE(params));
  } else {
    send_fault(c, UPNP_ERROR_INVALID_ACTION, "Invalid Action");
  }
}

/* ── Requests ──────────────────────────────────────────────────────── */

/* Check the SOAPACTION header, "<service type>#<action>" in quotes, against the
 * body. Devices leaving it out are tolerated, as the body says the same. */
static int soap_action_matches(const http_request_t *req, const soap_message_t *request) {
  char header[256], expected[256];

  if (http_request_get_header(req, "SOAPACTION", header, sizeof(header)) != 0)
    return 1;
  snprintf(expected, sizeof(expected), "%s#%s", request->service, request->action);
  if (header[0] == '"') {
    size_t len = strlen(header);
    if (len < 2 || header[len - 1] != '"')
      return 0;
    header[len - 1] = '\0';
    return strcmp(header + 1, expected) == 0;
  }
  return strcmp(header, expected) == 0;
}

static void handle_control(connection_t *c, dms_service_t service) {
  const http_request_t *req = c->http_req;
  soap_message_t request;

  if (strcasecmp(req->method, "POST") != 0) {
    http_send_405(c, "POST");
    return;
  }
  if (!req->body || req->body_len == 0 || req->body_len > MAX_REQUEST_BODY ||
      soap_parse(req->body, req->body_len, MAX_REQUEST_TEXT, &request) < 0) {
    http_send_400(c);
    return;
  }

  if (request.is_fault || request.is_response || strcmp(request.service, service_types[service]) != 0 ||
      !soap_action_matches(req, &request))
    send_fault(c, UPNP_ERROR_INVALID_ACTION, "Invalid Action");
  else if (service == DMS_SERVICE_CONTENT_DIRECTORY)
    handle_content_directory(c, &request);
  else
    handle_connection_manager(c, &request);
  soap_message_free(&request);
}

static const route_t *find_route(const char *path, size_t path_len) {
  for (size_t i = 0; i < ARRAY_SIZE(routes); i++) {
    if (http_path_equals(path, path_len, routes[i].path))
      return &routes[i];
  }
  return NULL;
}

int dms_match(const char *path, size_t path_len) {
  return enabled && find_route(path, path_len) ? LAN_ROUTE_DEVICE : 0;
}

static void send_scpd(connection_t *c, const char *scpd) {
  upnp_buf_t buf;

  upnp_buf_init(&buf, 16384);
  upnp_buf_append_str(&buf, scpd);
  send_xml(c, STATUS_200, &buf);
}

int dms_route(connection_t *c, const char *path, size_t path_len) {
  const route_t *route = enabled ? find_route(path, path_len) : NULL;

  if (!route)
    return 0;

  /* Every URL handed out names this server by its LAN address. Requiring that
   * keeps web pages out that reach it through DNS rebinding. */
  if (!lan_request_allowed(c)) {
    logger(LOG_WARN, "DMS: Rejecting a request that does not come directly from the LAN");
    http_send_response(c, STATUS_403, NULL, NULL, NULL, 0);
    return 1;
  }

  switch (route->endpoint) {
  case ENDPOINT_DESCRIPTION:
    if (http_require_get(c))
      send_description(c);
    break;
  case ENDPOINT_SCPD:
    if (http_require_get(c))
      send_scpd(c, route->service == DMS_SERVICE_CONTENT_DIRECTORY ? content_directory_scpd : connection_manager_scpd);
    break;
  case ENDPOINT_CONTROL:
    handle_control(c, route->service);
    break;
  case ENDPOINT_ICON:
    if (http_require_get(c))
      handle_embedded_file(c, ICON_FILE);
    break;
  case ENDPOINT_EVENTS:
    dms_events_handle_request(c, route->service);
    break;
  }
  return 1;
}

/* ── Lifecycle ─────────────────────────────────────────────────────── */

/* A configured token wins over dlna-dms, which takes effect again without it */
int dms_configured(void) { return config.dlna_dms && !lan_token_required(); }

void dms_apply_config(int is_owner) {
  static char uuid[LAN_UUID_SIZE];
  static const ssdp_device_t device = {.uuid = uuid,
                                       .location_path = DESCRIPTION_PATH,
                                       .types = {DEVICE_TYPE, CONTENT_DIRECTORY_TYPE, CONNECTION_MANAGER_TYPE}};
  int was_enabled = enabled;
  char new_uuid[LAN_UUID_SIZE];

  enabled = dms_configured();
  if (!is_owner)
    return;
  if (!enabled) {
    if (config.dlna_dms)
      logger(LOG_WARN, "DMS: Not starting the DLNA media server, because devices cannot send the configured r2h-token");
    if (was_enabled) {
      ssdp_publish(NULL);
      dms_events_clear();
    }
    return;
  }

  lan_device_uuid("dms", new_uuid);
  if (strcmp(uuid, new_uuid) != 0) {
    ssdp_publish(NULL);
    memcpy(uuid, new_uuid, sizeof(uuid));
  }
  ssdp_publish(&device);
}

void dms_tick(int64_t now) {
  if (enabled)
    dms_events_tick(now);
}

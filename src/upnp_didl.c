#include "upnp_didl.h"
#include <string.h>

int didl_filter_selects(const char *filter, const char *property) {
  size_t property_len = strlen(property);

  if (!filter)
    return 1;

  while (*filter) {
    size_t len;

    filter += strspn(filter, ", \t\r\n");
    len = strcspn(filter, ", \t\r\n");
    if (len == 1 && *filter == '*')
      return 1;
    if (len >= property_len && strncmp(filter, property, property_len) == 0) {
      /* "res@size" also selects the element carrying the attribute */
      if (len == property_len || filter[property_len] == '@')
        return 1;
    }
    filter += len;
  }
  return 0;
}

const char *didl_item_class(const char *mime) {
  return mime && !strncmp(mime, "audio/", 6) ? "object.item.audioItem" : DIDL_CLASS_LIVE_ITEM;
}

static void append_object_start(upnp_buf_t *buf, const char *element, const char *id, const char *parent_id) {
  upnp_buf_appendf(buf, "<%s id=\"", element);
  upnp_buf_append_xml(buf, id);
  upnp_buf_append_str(buf, "\" parentID=\"");
  upnp_buf_append_xml(buf, parent_id);
  upnp_buf_append_str(buf, "\" restricted=\"1\"");
}

void didl_begin(upnp_buf_t *buf) {
  upnp_buf_append_str(buf, "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\""
                           " xmlns:dc=\"http://purl.org/dc/elements/1.1/\""
                           " xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">");
}

void didl_end(upnp_buf_t *buf) { upnp_buf_append_str(buf, "</DIDL-Lite>"); }

void didl_append_item(upnp_buf_t *buf, const didl_item_t *item, const char *filter) {
  append_object_start(buf, "item", item->id, item->parent_id);
  if (item->ref_id && item->ref_id[0] &&
      (didl_filter_selects(filter, "@refID") || didl_filter_selects(filter, "item@refID"))) {
    upnp_buf_append_str(buf, " refID=\"");
    upnp_buf_append_xml(buf, item->ref_id);
    upnp_buf_append_str(buf, "\"");
  }
  upnp_buf_append_str(buf, ">");
  upnp_buf_append_element(buf, "dc:title", item->title);
  upnp_buf_append_element(buf, "upnp:class", didl_item_class(item->mime));

  if (didl_filter_selects(filter, "upnp:channelName"))
    upnp_buf_append_element(buf, "upnp:channelName", item->title);
  /* The schema only allows an integer */
  if (item->channel_number && item->channel_number[0] && strlen(item->channel_number) <= 9 &&
      item->channel_number[strspn(item->channel_number, "0123456789")] == '\0' &&
      didl_filter_selects(filter, "upnp:channelNr"))
    upnp_buf_append_element(buf, "upnp:channelNr", item->channel_number);
  if (item->logo_url && item->logo_url[0] && didl_filter_selects(filter, "upnp:albumArtURI"))
    upnp_buf_append_element(buf, "upnp:albumArtURI", item->logo_url);

  if (didl_filter_selects(filter, "res")) {
    if (item->mime)
      upnp_buf_appendf(buf, "<res protocolInfo=\"http-get:*:%s:*\">", item->mime);
    else
      upnp_buf_append_str(buf, "<res protocolInfo=\"" UPNP_LIVE_PROTOCOL_INFO "\">");
    upnp_buf_append_xml(buf, item->url);
    upnp_buf_append_str(buf, "</res>");
  }
  upnp_buf_append_str(buf, "</item>");
}

void didl_append_container(upnp_buf_t *buf, const didl_container_t *container, const char *filter) {
  append_object_start(buf, "container", container->id, container->parent_id);
  if (didl_filter_selects(filter, "@searchable") || didl_filter_selects(filter, "container@searchable"))
    upnp_buf_append_str(buf, " searchable=\"1\"");
  if (didl_filter_selects(filter, "@childCount") || didl_filter_selects(filter, "container@childCount"))
    upnp_buf_appendf(buf, " childCount=\"%u\"", container->child_count);
  upnp_buf_append_str(buf, ">");
  upnp_buf_append_element(buf, "dc:title", container->title);
  upnp_buf_append_element(buf, "upnp:class", DIDL_CLASS_CONTAINER);
  upnp_buf_append_str(buf, "</container>");
}

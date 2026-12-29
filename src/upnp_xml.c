#include "upnp_xml.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* U+FFFD REPLACEMENT CHARACTER */
#define REPLACEMENT_CHARACTER "\xEF\xBF\xBD"

void upnp_buf_init(upnp_buf_t *buf, size_t max_len) {
  memset(buf, 0, sizeof(*buf));
  buf->max_len = max_len;
}

void upnp_buf_init_fixed(upnp_buf_t *buf, char *storage, size_t size) {
  memset(buf, 0, sizeof(*buf));
  if (size == 0) {
    buf->failed = 1;
    return;
  }
  buf->data = storage;
  buf->capacity = size;
  buf->max_len = size - 1;
  buf->fixed = 1;
  storage[0] = '\0';
}

void upnp_buf_free(upnp_buf_t *buf) {
  if (!buf->fixed)
    free(buf->data);
  memset(buf, 0, sizeof(*buf));
}

void upnp_buf_truncate(upnp_buf_t *buf, size_t len) {
  if (!buf->data || len > buf->len)
    return;
  buf->len = len;
  buf->data[len] = '\0';
}

/* Make room for len more bytes and the terminator */
static int reserve(upnp_buf_t *buf, size_t len) {
  size_t needed;
  size_t capacity;
  char *data;

  if (buf->failed || len > buf->max_len - buf->len) {
    buf->failed = 1;
    return -1;
  }

  needed = buf->len + len + 1;
  if (needed <= buf->capacity)
    return 0;

  capacity = buf->capacity ? buf->capacity : 1024;
  while (capacity < needed)
    capacity *= 2;
  if (capacity > buf->max_len + 1)
    capacity = buf->max_len + 1;

  data = realloc(buf->data, capacity);
  if (!data) {
    buf->failed = 1;
    return -1;
  }
  buf->data = data;
  buf->capacity = capacity;
  return 0;
}

int upnp_buf_append(upnp_buf_t *buf, const char *data, size_t len) {
  if (reserve(buf, len) < 0)
    return -1;
  if (len > 0)
    memcpy(buf->data + buf->len, data, len);
  buf->len += len;
  buf->data[buf->len] = '\0';
  return 0;
}

int upnp_buf_append_str(upnp_buf_t *buf, const char *str) { return upnp_buf_append(buf, str, strlen(str)); }

int upnp_buf_appendf(upnp_buf_t *buf, const char *format, ...) {
  va_list args;
  int len;

  va_start(args, format);
  len = vsnprintf(NULL, 0, format, args);
  va_end(args);
  if (len < 0) {
    buf->failed = 1;
    return -1;
  }
  if (reserve(buf, (size_t)len) < 0)
    return -1;

  va_start(args, format);
  vsnprintf(buf->data + buf->len, (size_t)len + 1, format, args);
  va_end(args);
  buf->len += (size_t)len;
  return 0;
}

/* Whether XML 1.0 allows a code point in a document */
static int is_xml_char(uint32_t code) {
  return code == '\t' || code == '\n' || code == '\r' || (code >= 0x20 && code <= 0xD7FF) ||
         (code >= 0xE000 && code <= 0xFFFD) || (code >= 0x10000 && code <= 0x10FFFF);
}

/* Length of the UTF-8 sequence at p if it encodes a valid XML character, else 0 */
static size_t xml_char_len(const char *p, size_t available) {
  const unsigned char *s = (const unsigned char *)p;
  uint32_t code, min;
  size_t len;

  if (s[0] < 0x80)
    return is_xml_char(s[0]) ? 1 : 0;

  if ((s[0] & 0xE0) == 0xC0) {
    len = 2;
    code = s[0] & 0x1F;
    min = 0x80;
  } else if ((s[0] & 0xF0) == 0xE0) {
    len = 3;
    code = s[0] & 0x0F;
    min = 0x800;
  } else if ((s[0] & 0xF8) == 0xF0) {
    len = 4;
    code = s[0] & 0x07;
    min = 0x10000;
  } else {
    return 0;
  }

  if (len > available)
    return 0;
  for (size_t i = 1; i < len; i++) {
    if ((s[i] & 0xC0) != 0x80)
      return 0;
    code = (code << 6) | (s[i] & 0x3F);
  }
  return code >= min && is_xml_char(code) ? len : 0;
}

int upnp_buf_append_xml_len(upnp_buf_t *buf, const char *text, size_t len) {
  size_t start = 0;
  size_t i = 0;

  while (i < len) {
    const char *replacement = NULL;
    size_t char_len = 1;

    switch (text[i]) {
    case '&':
      replacement = "&amp;";
      break;
    case '<':
      replacement = "&lt;";
      break;
    case '>':
      replacement = "&gt;";
      break;
    case '"':
      replacement = "&quot;";
      break;
    case '\'':
      replacement = "&apos;";
      break;
    default:
      char_len = xml_char_len(text + i, len - i);
      if (char_len == 0) {
        replacement = REPLACEMENT_CHARACTER;
        char_len = 1;
      }
      break;
    }

    if (replacement) {
      upnp_buf_append(buf, text + start, i - start);
      upnp_buf_append_str(buf, replacement);
      start = i + char_len;
    }
    i += char_len;
  }

  return upnp_buf_append(buf, text + start, len - start);
}

int upnp_buf_append_xml(upnp_buf_t *buf, const char *text) { return upnp_buf_append_xml_len(buf, text, strlen(text)); }

int xml_slice_equals(xml_slice_t slice, const char *str) {
  return strlen(str) == slice.len && memcmp(slice.ptr, str, slice.len) == 0;
}

static int slices_equal(xml_slice_t a, xml_slice_t b) { return a.len == b.len && memcmp(a.ptr, b.ptr, a.len) == 0; }

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static int is_name_char(char c) {
  return (unsigned char)c >= 0x80 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
         c == '_' || c == '-' || c == '.' || c == ':';
}

static void skip_space(xml_reader_t *reader) {
  while (reader->pos < reader->end && is_space(*reader->pos))
    reader->pos++;
}

static int starts_with(const xml_reader_t *reader, const char *str) {
  size_t len = strlen(str);
  return (size_t)(reader->end - reader->pos) >= len && memcmp(reader->pos, str, len) == 0;
}

static const char *find(const char *pos, const char *end, const char *needle) {
  size_t len = strlen(needle);

  for (; (size_t)(end - pos) >= len; pos++) {
    if (memcmp(pos, needle, len) == 0)
      return pos;
  }
  return NULL;
}

static int read_name(xml_reader_t *reader, xml_slice_t *name) {
  char first = reader->pos < reader->end ? *reader->pos : '\0';

  if (!is_name_char(first) || first == '-' || first == '.' || (first >= '0' && first <= '9'))
    return -1;
  name->ptr = reader->pos;
  while (reader->pos < reader->end && is_name_char(*reader->pos))
    reader->pos++;
  name->len = (size_t)(reader->pos - name->ptr);
  return 0;
}

/* Split "prefix:local". The prefix is empty if there is none. */
static void split_qname(xml_slice_t qname, xml_slice_t *prefix, xml_slice_t *local) {
  const char *colon = memchr(qname.ptr, ':', qname.len);

  prefix->ptr = qname.ptr;
  prefix->len = colon ? (size_t)(colon - qname.ptr) : 0;
  local->ptr = colon ? colon + 1 : qname.ptr;
  local->len = qname.len - (size_t)(local->ptr - qname.ptr);
}

static xml_name_t resolve_name(const xml_reader_t *reader, xml_slice_t qname) {
  xml_name_t name = {.ns = {.ptr = "", .len = 0}};
  xml_slice_t prefix;

  split_qname(qname, &prefix, &name.local);
  for (int i = reader->namespace_count - 1; i >= 0; i--) {
    if (slices_equal(reader->namespaces[i].prefix, prefix)) {
      name.ns = reader->namespaces[i].uri;
      break;
    }
  }
  return name;
}

static int bind_namespace(xml_reader_t *reader, xml_slice_t prefix, xml_slice_t uri) {
  if (reader->namespace_count >= XML_MAX_NAMESPACES)
    return -1;
  reader->namespaces[reader->namespace_count].prefix = prefix;
  reader->namespaces[reader->namespace_count].uri = uri;
  reader->namespace_count++;
  return 0;
}

static int read_attribute(xml_reader_t *reader) {
  static const xml_slice_t default_prefix = {.ptr = "", .len = 0};
  xml_slice_t qname, value, prefix, local;
  const char *close;
  char quote;

  if (read_name(reader, &qname) < 0)
    return -1;
  skip_space(reader);
  if (reader->pos >= reader->end || *reader->pos != '=')
    return -1;
  reader->pos++;
  skip_space(reader);
  if (reader->pos >= reader->end || (*reader->pos != '"' && *reader->pos != '\''))
    return -1;

  quote = *reader->pos++;
  close = memchr(reader->pos, quote, (size_t)(reader->end - reader->pos));
  if (!close || memchr(reader->pos, '<', (size_t)(close - reader->pos)))
    return -1;
  value.ptr = reader->pos;
  value.len = (size_t)(close - reader->pos);
  reader->pos = close + 1;

  split_qname(qname, &prefix, &local);
  if (xml_slice_equals(prefix, "xmlns"))
    return bind_namespace(reader, local, value);
  if (xml_slice_equals(qname, "xmlns"))
    return bind_namespace(reader, default_prefix, value);

  for (int i = 0; i < reader->attribute_count; i++) {
    if (slices_equal(reader->attributes[i].qname, qname))
      return -1;
  }
  if (reader->attribute_count >= XML_MAX_ATTRIBUTES)
    return -1;
  reader->attributes[reader->attribute_count].qname = qname;
  reader->attributes[reader->attribute_count].value = value;
  reader->attribute_count++;
  return 0;
}

static xml_token_t read_start_tag(xml_reader_t *reader) {
  xml_slice_t qname;
  int namespace_count = reader->namespace_count;

  if (reader->depth >= XML_MAX_DEPTH || (reader->depth == 0 && reader->seen_root))
    return XML_TOKEN_ERROR;

  reader->pos++;
  if (read_name(reader, &qname) < 0)
    return XML_TOKEN_ERROR;

  reader->attribute_count = 0;
  for (;;) {
    const char *before = reader->pos;

    skip_space(reader);
    if (reader->pos >= reader->end)
      return XML_TOKEN_ERROR;
    if (*reader->pos == '>') {
      reader->pos++;
      break;
    }
    if (starts_with(reader, "/>")) {
      reader->pos += 2;
      reader->self_closing = 1;
      break;
    }
    if (reader->pos == before || read_attribute(reader) < 0)
      return XML_TOKEN_ERROR;
  }

  reader->open[reader->depth].qname = qname;
  reader->open[reader->depth].namespace_count = namespace_count;
  reader->depth++;
  reader->seen_root = 1;
  reader->name = resolve_name(reader, qname);
  return XML_TOKEN_START;
}

/* Report the end of the innermost element. Its own namespace declarations are
 * still needed to resolve the name. */
static xml_token_t close_element(xml_reader_t *reader) {
  reader->depth--;
  reader->attribute_count = 0;
  reader->name = resolve_name(reader, reader->open[reader->depth].qname);
  reader->namespace_count = reader->open[reader->depth].namespace_count;
  return XML_TOKEN_END;
}

static xml_token_t read_end_tag(xml_reader_t *reader) {
  xml_slice_t qname;

  reader->pos += 2;
  if (reader->depth == 0 || read_name(reader, &qname) < 0 ||
      !slices_equal(qname, reader->open[reader->depth - 1].qname))
    return XML_TOKEN_ERROR;
  skip_space(reader);
  if (reader->pos >= reader->end || *reader->pos != '>')
    return XML_TOKEN_ERROR;
  reader->pos++;
  return close_element(reader);
}

static xml_token_t read_token(xml_reader_t *reader) {
  if (reader->self_closing) {
    reader->self_closing = 0;
    return close_element(reader);
  }

  for (;;) {
    const char *close;

    if (reader->pos >= reader->end)
      return reader->depth == 0 && reader->seen_root ? XML_TOKEN_EOF : XML_TOKEN_ERROR;

    if (*reader->pos != '<') {
      close = memchr(reader->pos, '<', (size_t)(reader->end - reader->pos));
      if (!close)
        close = reader->end;

      if (reader->depth == 0) {
        /* Only white space may surround the root element */
        for (; reader->pos < close; reader->pos++) {
          if (!is_space(*reader->pos))
            return XML_TOKEN_ERROR;
        }
        continue;
      }

      reader->text.ptr = reader->pos;
      reader->text.len = (size_t)(close - reader->pos);
      reader->text_is_cdata = 0;
      reader->pos = close;
      return XML_TOKEN_TEXT;
    }

    if (starts_with(reader, "<?")) {
      close = find(reader->pos, reader->end, "?>");
      if (!close)
        return XML_TOKEN_ERROR;
      reader->pos = close + 2;
    } else if (starts_with(reader, "<!--")) {
      close = find(reader->pos + 4, reader->end, "-->");
      if (!close)
        return XML_TOKEN_ERROR;
      reader->pos = close + 3;
    } else if (starts_with(reader, "<![CDATA[") && reader->depth > 0) {
      reader->pos += 9;
      close = find(reader->pos, reader->end, "]]>");
      if (!close)
        return XML_TOKEN_ERROR;
      reader->text.ptr = reader->pos;
      reader->text.len = (size_t)(close - reader->pos);
      reader->text_is_cdata = 1;
      reader->pos = close + 3;
      return XML_TOKEN_TEXT;
    } else if (starts_with(reader, "</")) {
      return read_end_tag(reader);
    } else {
      /* Anything else starting with "<!", including a DOCTYPE, is not a name */
      return read_start_tag(reader);
    }
  }
}

void xml_reader_init(xml_reader_t *reader, const char *data, size_t len) {
  memset(reader, 0, sizeof(*reader));
  reader->pos = data;
  reader->end = data + len;
  if (starts_with(reader, "\xEF\xBB\xBF"))
    reader->pos += 3;
  /* Some devices terminate the document with NUL bytes */
  while (reader->end > reader->pos && reader->end[-1] == '\0')
    reader->end--;
}

xml_token_t xml_reader_next(xml_reader_t *reader) {
  if (reader->token != XML_TOKEN_ERROR && reader->token != XML_TOKEN_EOF)
    reader->token = read_token(reader);
  return reader->token;
}

int xml_reader_is(const xml_reader_t *reader, const char *ns, const char *local) {
  return xml_slice_equals(reader->name.local, local) && (!ns || xml_slice_equals(reader->name.ns, ns));
}

static int append_code_point(upnp_buf_t *buf, uint32_t code) {
  char out[4];
  size_t len;

  if (code < 0x80) {
    out[0] = (char)code;
    len = 1;
  } else if (code < 0x800) {
    out[0] = (char)(0xC0 | (code >> 6));
    out[1] = (char)(0x80 | (code & 0x3F));
    len = 2;
  } else if (code < 0x10000) {
    out[0] = (char)(0xE0 | (code >> 12));
    out[1] = (char)(0x80 | ((code >> 6) & 0x3F));
    out[2] = (char)(0x80 | (code & 0x3F));
    len = 3;
  } else {
    out[0] = (char)(0xF0 | (code >> 18));
    out[1] = (char)(0x80 | ((code >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((code >> 6) & 0x3F));
    out[3] = (char)(0x80 | (code & 0x3F));
    len = 4;
  }
  return upnp_buf_append(buf, out, len);
}

/* Parse the reference in text[0..len), without '&' and ';'.
 * @return Code point, 0 if it is not a valid character reference */
static uint32_t parse_reference(const char *text, size_t len) {
  static const struct {
    const char *name;
    char value;
  } predefined[] = {{"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}};
  xml_slice_t name = {.ptr = text, .len = len};
  uint32_t code = 0;
  uint32_t base = 10;
  size_t i = 1;

  for (size_t n = 0; n < sizeof(predefined) / sizeof(predefined[0]); n++) {
    if (xml_slice_equals(name, predefined[n].name))
      return (unsigned char)predefined[n].value;
  }

  if (len < 2 || text[0] != '#')
    return 0;
  if (text[1] == 'x') {
    base = 16;
    i = 2;
  }
  if (i >= len)
    return 0;
  for (; i < len; i++) {
    uint32_t digit;

    if (text[i] >= '0' && text[i] <= '9')
      digit = (uint32_t)(text[i] - '0');
    else if (text[i] >= 'a' && text[i] <= 'f')
      digit = (uint32_t)(text[i] - 'a') + 10;
    else if (text[i] >= 'A' && text[i] <= 'F')
      digit = (uint32_t)(text[i] - 'A') + 10;
    else
      return 0;
    if (digit >= base)
      return 0;
    code = code * base + digit;
    if (code > 0x10FFFF)
      return 0;
  }
  return is_xml_char(code) ? code : 0;
}

/* Embedded device firmware often forgets to escape '&', so what is not a valid
 * reference is kept as is. */
static int append_unescaped(upnp_buf_t *buf, xml_slice_t raw) {
  const char *pos = raw.ptr;
  const char *end = raw.ptr + raw.len;

  while (pos < end) {
    const char *amp = memchr(pos, '&', (size_t)(end - pos));
    const char *semicolon;
    uint32_t code;

    if (!amp)
      break;
    upnp_buf_append(buf, pos, (size_t)(amp - pos));

    semicolon = memchr(amp, ';', (size_t)(end - amp));
    code = semicolon ? parse_reference(amp + 1, (size_t)(semicolon - amp - 1)) : 0;
    if (code) {
      append_code_point(buf, code);
      pos = semicolon + 1;
    } else {
      upnp_buf_append(buf, "&", 1);
      pos = amp + 1;
    }
  }
  return upnp_buf_append(buf, pos, (size_t)(end - pos));
}

int xml_reader_attribute(const xml_reader_t *reader, const char *name, char *out, size_t out_size) {
  for (int i = 0; i < reader->attribute_count; i++) {
    if (xml_slice_equals(reader->attributes[i].qname, name)) {
      upnp_buf_t buf;
      upnp_buf_init_fixed(&buf, out, out_size);
      return append_unescaped(&buf, reader->attributes[i].value);
    }
  }
  return -1;
}

int xml_reader_text(xml_reader_t *reader, upnp_buf_t *buf) {
  int depth = reader->depth;

  if (reader->token != XML_TOKEN_START)
    return -1;

  for (;;) {
    switch (xml_reader_next(reader)) {
    case XML_TOKEN_TEXT:
      if (reader->depth != depth)
        break;
      if (reader->text_is_cdata)
        upnp_buf_append(buf, reader->text.ptr, reader->text.len);
      else
        append_unescaped(buf, reader->text);
      break;
    case XML_TOKEN_END:
      if (reader->depth < depth)
        return buf->failed ? -1 : 0;
      break;
    case XML_TOKEN_START:
      break;
    default:
      return -1;
    }
  }
}

int xml_reader_text_to(xml_reader_t *reader, char *out, size_t out_size) {
  upnp_buf_t buf;

  upnp_buf_init_fixed(&buf, out, out_size);
  return xml_reader_text(reader, &buf);
}

int xml_reader_skip(xml_reader_t *reader) {
  int depth = reader->depth;

  if (reader->token != XML_TOKEN_START)
    return -1;

  for (;;) {
    xml_token_t token = xml_reader_next(reader);

    if (token == XML_TOKEN_END && reader->depth < depth)
      return 0;
    if (token == XML_TOKEN_ERROR || token == XML_TOKEN_EOF)
      return -1;
  }
}

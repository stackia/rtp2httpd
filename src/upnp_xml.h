#ifndef __UPNP_XML_H__
#define __UPNP_XML_H__

#include <stddef.h>

/* ── Output buffer ─────────────────────────────────────────────────── */

/* Growable text buffer with an upper bound. After the first failed append the
 * buffer stays failed and ignores further data, so a builder can check once at
 * the end. The content is always NUL-terminated when data is non-NULL. */
typedef struct {
  char *data;
  size_t len;
  size_t capacity;
  size_t max_len; /* Upper bound for len */
  int fixed;      /* data is caller-provided storage */
  int failed;
} upnp_buf_t;

void upnp_buf_init(upnp_buf_t *buf, size_t max_len);

/** Use caller-provided storage; at most size - 1 bytes are written. */
void upnp_buf_init_fixed(upnp_buf_t *buf, char *storage, size_t size);

void upnp_buf_free(upnp_buf_t *buf);

/** Drop everything after len, which must not exceed the current length. */
void upnp_buf_truncate(upnp_buf_t *buf, size_t len);

/** @return 0 on success, -1 once the buffer has failed */
int upnp_buf_append(upnp_buf_t *buf, const char *data, size_t len);
int upnp_buf_append_str(upnp_buf_t *buf, const char *str);
int upnp_buf_appendf(upnp_buf_t *buf, const char *format, ...) __attribute__((format(printf, 2, 3)));

/**
 * Append text escaped for XML content and quoted attributes. Characters XML 1.0
 * does not allow and invalid UTF-8 are replaced, so arbitrary input always gives
 * a well-formed document.
 */
int upnp_buf_append_xml(upnp_buf_t *buf, const char *text);
int upnp_buf_append_xml_len(upnp_buf_t *buf, const char *text, size_t len);

/* ── Pull parser ───────────────────────────────────────────────────── */

/* Documents beyond these limits are rejected */
#define XML_MAX_DEPTH 32
#define XML_MAX_ATTRIBUTES 32
#define XML_MAX_NAMESPACES 32

typedef enum {
  XML_TOKEN_NONE = 0,
  XML_TOKEN_START, /* Start of an element, name and attributes are valid */
  XML_TOKEN_END,   /* End of an element, name is valid */
  XML_TOKEN_TEXT,  /* Character data, read it through xml_reader_text() */
  XML_TOKEN_EOF,   /* End of a well-formed document */
  XML_TOKEN_ERROR,
} xml_token_t;

/* Part of the parsed document, not NUL-terminated */
typedef struct {
  const char *ptr;
  size_t len;
} xml_slice_t;

typedef struct {
  xml_slice_t ns; /* Namespace URI, empty if none or undeclared */
  xml_slice_t local;
} xml_name_t;

typedef struct {
  xml_slice_t qname;
  xml_slice_t value; /* Still escaped */
} xml_attribute_t;

/* Non-validating, namespace-aware UTF-8 reader over a complete document. It
 * neither allocates nor modifies the input. Document type declarations are
 * rejected, so there are no entities to expand beyond the predefined ones. */
typedef struct {
  const char *pos;
  const char *end;
  xml_token_t token;
  xml_name_t name;
  int depth; /* Open elements, including the one that just started */

  xml_slice_t text;
  int text_is_cdata;

  xml_attribute_t attributes[XML_MAX_ATTRIBUTES];
  int attribute_count;

  int self_closing; /* The END of an empty element is still to be reported */
  int seen_root;

  struct {
    xml_slice_t qname;
    int namespace_count; /* Bindings to keep once the element ends */
  } open[XML_MAX_DEPTH];

  struct {
    xml_slice_t prefix;
    xml_slice_t uri;
  } namespaces[XML_MAX_NAMESPACES];
  int namespace_count;
} xml_reader_t;

void xml_reader_init(xml_reader_t *reader, const char *data, size_t len);

/** Advance to the next token. ERROR and EOF are final. */
xml_token_t xml_reader_next(xml_reader_t *reader);

/**
 * Compare the name of the current element.
 * @param ns Namespace URI, or NULL to match any namespace
 */
int xml_reader_is(const xml_reader_t *reader, const char *ns, const char *local);

/**
 * Read an unprefixed attribute of the element that just started.
 * @return 0 on success, -1 if it is missing, malformed or does not fit
 */
int xml_reader_attribute(const xml_reader_t *reader, const char *name, char *out, size_t out_size);

/**
 * With an element just started, append its unescaped character data to buf and
 * advance to its end. Child elements are skipped.
 * @return 0 on success, -1 if the document is malformed or buf is full
 */
int xml_reader_text(xml_reader_t *reader, upnp_buf_t *buf);

/** Same as xml_reader_text() into an array. Too long content is an error. */
int xml_reader_text_to(xml_reader_t *reader, char *out, size_t out_size);

/**
 * With an element just started, advance to its end.
 * @return 0 on success, -1 if the document is malformed
 */
int xml_reader_skip(xml_reader_t *reader);

int xml_slice_equals(xml_slice_t slice, const char *str);

#endif /* __UPNP_XML_H__ */

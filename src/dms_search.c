#include "dms_search.h"
#include "upnp_didl.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* Criteria are evaluated from the text for every object, so they are bounded */
#define MAX_CRITERIA 1024
#define MAX_NESTING 16
#define MAX_PROPERTY 64

typedef struct {
  const char *pos;
  const dms_object_t *object;
  int nesting;
} parser_t;

static int parse_or(parser_t *parser);

static void skip_space(parser_t *parser) {
  while (isspace((unsigned char)*parser->pos))
    parser->pos++;
}

/* Consume a word, which must not continue with another letter */
static int accept_word(parser_t *parser, const char *word) {
  size_t len = strlen(word);

  skip_space(parser);
  if (strncasecmp(parser->pos, word, len) != 0 || isalnum((unsigned char)parser->pos[len]))
    return 0;
  parser->pos += len;
  return 1;
}

static int accept_symbol(parser_t *parser, const char *symbol) {
  size_t len = strlen(symbol);

  skip_space(parser);
  if (strncmp(parser->pos, symbol, len) != 0)
    return 0;
  parser->pos += len;
  return 1;
}

/* A quoted string, in which a backslash escapes quotes and itself */
static int parse_string(parser_t *parser, char out[MAX_CRITERIA]) {
  size_t len = 0;

  if (!accept_symbol(parser, "\""))
    return -1;
  while (*parser->pos && *parser->pos != '"') {
    if (*parser->pos == '\\' && parser->pos[1])
      parser->pos++;
    out[len++] = *parser->pos++;
  }
  out[len] = '\0';
  return accept_symbol(parser, "\"") ? 0 : -1;
}

/* NULL if the object does not have the property */
static const char *property_value(const dms_object_t *object, const char *name) {
  if (strcmp(name, "dc:title") == 0)
    return object->title;
  if (strcmp(name, "upnp:class") == 0)
    return object->media_id ? didl_item_class(object->format ? object->format->mime : NULL) : DIDL_CLASS_CONTAINER;
  if (strcmp(name, "@id") == 0)
    return object->id;
  if (strcmp(name, "@parentID") == 0)
    return object->parent_id;
  if (strcmp(name, "@refID") == 0)
    return object->ref_id[0] ? object->ref_id : NULL;
  return NULL;
}

static int is_derived_from(const char *value, const char *base) {
  size_t len = strlen(base);
  return strncasecmp(value, base, len) == 0 && (value[len] == '\0' || value[len] == '.');
}

/* All parse functions return whether the object matches, or -1 for a syntax
 * error. Both sides of an operator are always parsed. */
static int parse_relation(parser_t *parser) {
  static const char *const symbols[] = {"!=", "<=", ">=", "=", "<", ">"};
  char name[MAX_PROPERTY], expected[MAX_CRITERIA];
  const char *value;
  size_t len;
  int order;

  skip_space(parser);
  len = strcspn(parser->pos, " \t\r\n\v\f!<>=()\"");
  if (len == 0 || len >= sizeof(name))
    return -1;
  snprintf(name, sizeof(name), "%.*s", (int)len, parser->pos);
  parser->pos += len;
  value = property_value(parser->object, name);

  if (accept_word(parser, "exists")) {
    if (accept_word(parser, "true"))
      return value != NULL;
    return accept_word(parser, "false") ? value == NULL : -1;
  }
  if (accept_word(parser, "contains"))
    return parse_string(parser, expected) < 0 ? -1 : value && strcasestr(value, expected);
  if (accept_word(parser, "doesNotContain"))
    return parse_string(parser, expected) < 0 ? -1 : value && !strcasestr(value, expected);
  if (accept_word(parser, "derivedfrom"))
    return parse_string(parser, expected) < 0 ? -1 : value && is_derived_from(value, expected);

  for (size_t i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++) {
    if (!accept_symbol(parser, symbols[i]))
      continue;
    if (parse_string(parser, expected) < 0)
      return -1;
    if (!value)
      return 0;
    order = strcasecmp(value, expected);
    switch (i) {
    case 0:
      return order != 0;
    case 1:
      return order <= 0;
    case 2:
      return order >= 0;
    case 3:
      return order == 0;
    case 4:
      return order < 0;
    default:
      return order > 0;
    }
  }
  return -1;
}

static int parse_term(parser_t *parser) {
  int result;

  if (!accept_symbol(parser, "("))
    return parse_relation(parser);
  if (++parser->nesting > MAX_NESTING)
    return -1;
  result = parse_or(parser);
  parser->nesting--;
  return result >= 0 && accept_symbol(parser, ")") ? result : -1;
}

static int parse_and(parser_t *parser) {
  int result = parse_term(parser);

  while (result >= 0 && accept_word(parser, "and")) {
    int right = parse_term(parser);
    result = right < 0 ? -1 : result && right;
  }
  return result;
}

static int parse_or(parser_t *parser) {
  int result = parse_and(parser);

  while (result >= 0 && accept_word(parser, "or")) {
    int right = parse_and(parser);
    result = right < 0 ? -1 : result || right;
  }
  return result;
}

static int matches(const dms_object_t *object, const char *criteria) {
  parser_t parser = {.pos = criteria, .object = object};
  int result = accept_symbol(&parser, "*") ? 1 : parse_or(&parser);

  skip_space(&parser);
  return *parser.pos ? -1 : result;
}

int dms_search_init(dms_search_t *search, const dms_object_t *container, const char *criteria) {
  if (strlen(criteria) >= MAX_CRITERIA || matches(container, criteria) < 0)
    return -1;
  search->criteria = criteria;
  search->parents[0] = *container;
  search->positions[0] = 0;
  search->depth = 0;
  return 0;
}

int dms_search_next(dms_search_t *search, dms_object_t *out) {
  while (search->depth >= 0) {
    const dms_object_t *parent = &search->parents[search->depth];

    if (dms_catalog_next(parent, &search->positions[search->depth], out) < 0) {
      search->depth--;
      continue;
    }
    if (parent->channel) {
      /* "HD" says nothing in a list that is not inside the channel */
      snprintf(search->title, sizeof(search->title), "%s %s", parent->title, out->title);
      out->title = search->title;
    } else if (!out->media_id) {
      search->depth++;
      search->parents[search->depth] = *out;
      search->positions[search->depth] = 0;
    }
    if (matches(out, search->criteria) > 0)
      return 0;
  }
  return -1;
}

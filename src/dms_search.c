#include "dms_search.h"
#include "upnp_didl.h"
#include "utils.h"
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

typedef enum {
  OP_NOT_EQUAL,
  OP_LESS_EQUAL,
  OP_GREATER_EQUAL,
  OP_EQUAL,
  OP_LESS,
  OP_GREATER,
  OP_CONTAINS,
  OP_NOT_CONTAINS,
  OP_DERIVED_FROM,
  OP_COUNT,
} operator_t;

static int parse_or(parser_t *parser);

static void skip_space(parser_t *parser) {
  while (isspace((unsigned char)*parser->pos))
    parser->pos++;
}

/* Consume a word or symbol. A word must not go on with another letter. */
static int accept_token(parser_t *parser, const char *token) {
  size_t len = strlen(token);

  skip_space(parser);
  if (strncasecmp(parser->pos, token, len) != 0 ||
      (isalpha((unsigned char)token[0]) && isalnum((unsigned char)parser->pos[len])))
    return 0;
  parser->pos += len;
  return 1;
}

/* A quoted string, in which a backslash escapes quotes and itself */
static int parse_string(parser_t *parser, char out[MAX_CRITERIA]) {
  size_t len = 0;

  if (!accept_token(parser, "\""))
    return -1;
  while (*parser->pos && *parser->pos != '"') {
    if (*parser->pos == '\\' && parser->pos[1])
      parser->pos++;
    out[len++] = *parser->pos++;
  }
  out[len] = '\0';
  return accept_token(parser, "\"") ? 0 : -1;
}

/* NULL if the object does not have the property */
static const char *property_value(const dms_object_t *object, const char *name) {
  if (strcmp(name, "dc:title") == 0)
    return object->title;
  if (strcmp(name, "upnp:class") == 0)
    return object->media_id ? didl_item_class(channel_format_mime(object->format)) : DIDL_CLASS_CONTAINER;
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
  /* Longer ones before those they start with */
  static const char *const operators[OP_COUNT] = {
      [OP_NOT_EQUAL] = "!=",
      [OP_LESS_EQUAL] = "<=",
      [OP_GREATER_EQUAL] = ">=",
      [OP_EQUAL] = "=",
      [OP_LESS] = "<",
      [OP_GREATER] = ">",
      [OP_CONTAINS] = "contains",
      [OP_NOT_CONTAINS] = "doesNotContain",
      [OP_DERIVED_FROM] = "derivedfrom",
  };
  char name[MAX_PROPERTY], expected[MAX_CRITERIA];
  const char *value;
  size_t len;
  int op = 0;

  skip_space(parser);
  len = strcspn(parser->pos, " \t\r\n\v\f!<>=()\"");
  if (len == 0 || len >= sizeof(name))
    return -1;
  snprintf(name, sizeof(name), "%.*s", (int)len, parser->pos);
  parser->pos += len;
  value = property_value(parser->object, name);

  if (accept_token(parser, "exists")) {
    if (accept_token(parser, "true"))
      return value != NULL;
    return accept_token(parser, "false") ? value == NULL : -1;
  }

  while (op < OP_COUNT && !accept_token(parser, operators[op]))
    op++;
  if (op == OP_COUNT || parse_string(parser, expected) < 0)
    return -1;
  if (!value)
    return 0;
  switch ((operator_t)op) {
  case OP_NOT_EQUAL:
    return strcasecmp(value, expected) != 0;
  case OP_LESS_EQUAL:
    return strcasecmp(value, expected) <= 0;
  case OP_GREATER_EQUAL:
    return strcasecmp(value, expected) >= 0;
  case OP_EQUAL:
    return strcasecmp(value, expected) == 0;
  case OP_LESS:
    return strcasecmp(value, expected) < 0;
  case OP_GREATER:
    return strcasecmp(value, expected) > 0;
  case OP_CONTAINS:
    return strcasestr(value, expected) != NULL;
  case OP_NOT_CONTAINS:
    return strcasestr(value, expected) == NULL;
  default:
    return is_derived_from(value, expected);
  }
}

static int parse_term(parser_t *parser) {
  int result;

  if (!accept_token(parser, "("))
    return parse_relation(parser);
  if (++parser->nesting > MAX_NESTING)
    return -1;
  result = parse_or(parser);
  parser->nesting--;
  return result >= 0 && accept_token(parser, ")") ? result : -1;
}

static int parse_and(parser_t *parser) {
  int result = parse_term(parser);

  while (result >= 0 && accept_token(parser, "and")) {
    int right = parse_term(parser);
    result = right < 0 ? -1 : result && right;
  }
  return result;
}

static int parse_or(parser_t *parser) {
  int result = parse_and(parser);

  while (result >= 0 && accept_token(parser, "or")) {
    int right = parse_and(parser);
    result = right < 0 ? -1 : result || right;
  }
  return result;
}

static int matches(const dms_object_t *object, const char *criteria) {
  parser_t parser = {.pos = criteria, .object = object};
  int result = accept_token(&parser, "*") ? 1 : parse_or(&parser);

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

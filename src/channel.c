#include "channel.h"
#include "configuration.h"
#include "utils.h"
#include "vendor/hashmap/hashmap.h"
#include "vendor/md5/md5.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Logo and tvg-chno are taken from the first entry that has them */
typedef struct {
  channel_t channel;
  char tvg_chno[CHANNEL_NUMBER_SIZE]; /* Normalized, empty if absent or invalid */
  uint8_t external_logo;              /* 1 if it came from the external M3U */
  uint8_t external_chno;
} channel_item_t;

struct channel_index_s {
  channel_item_t *items;
  size_t count;
  size_t capacity;
  uint32_t revision;
  int references;
};

static channel_index_t *channel_index; /* NULL while there are no channels */
static int external_loaded;

/* The terminators are included, so that ("a", "bc") and ("ab", "c") differ */
void channel_make_id(const char *a, const char *b, char id[CHANNEL_ID_LEN + 1]) {
  MD5Context ctx;
  char hex[33];

  md5Init(&ctx);
  md5Update(&ctx, (uint8_t *)(uintptr_t)a, strlen(a) + 1);
  if (b)
    md5Update(&ctx, (uint8_t *)(uintptr_t)b, strlen(b) + 1);
  md5Finalize(&ctx);
  md5_to_hex(ctx.digest, hex);
  snprintf(id, CHANNEL_ID_LEN + 1, "%.*s", CHANNEL_ID_LEN, hex);
}

/* Accept "5", "005", "5.1" and "5-1", and write them as "5" or "5.1".
 * Returns -1 for anything else, including channel 0. */
static int normalize_number(const char *value, char *out, size_t out_size) {
  char *end;
  unsigned long major, minor;

  while (isspace((unsigned char)*value))
    value++;
  if (!isdigit((unsigned char)*value) || strlen(value) > 12)
    return -1;
  major = strtoul(value, &end, 10);
  if (major == 0 || major > 99999)
    return -1;
  if ((*end == '.' || *end == '-') && isdigit((unsigned char)end[1])) {
    minor = strtoul(end + 1, &end, 10);
    if (minor > 999)
      return -1;
    snprintf(out, out_size, "%lu.%lu", major, minor);
  } else {
    snprintf(out, out_size, "%lu", major);
  }
  while (isspace((unsigned char)*end))
    end++;
  if (*end == '\0')
    return 0;
  out[0] = '\0';
  return -1;
}

/* Judge the container by the file extension; without a known one, IPTV sources
 * are MPEG-TS. */
const channel_format_t *channel_format(const char *url) {
  static const channel_format_t formats[] = {{".m3u8", "application/vnd.apple.mpegurl"},
                                             {".m3u", "application/vnd.apple.mpegurl"},
                                             {".mpd", "application/dash+xml"},
                                             {".flv", "video/x-flv"},
                                             {".mp4", "video/mp4"},
                                             {".m4s", "video/iso.segment"},
                                             {".mkv", "video/x-matroska"},
                                             {".webm", "video/webm"},
                                             {".ism", "application/vnd.ms-sstr+xml"},
                                             {".mp3", "audio/mpeg"},
                                             {".aac", "audio/aac"},
                                             {".m4a", "audio/mp4"},
                                             {".mov", "video/quicktime"},
                                             {".avi", "video/x-msvideo"},
                                             {".ogg", "audio/ogg"},
                                             {".wav", "audio/wav"},
                                             {".flac", "audio/flac"}};
  size_t len = strcspn(url, "?#");
  for (size_t i = 0; i < ARRAY_SIZE(formats); i++) {
    size_t n = strlen(formats[i].suffix);
    if (len >= n && strncasecmp(url + len - n, formats[i].suffix, n) == 0)
      return &formats[i];
  }
  return NULL;
}

const char *channel_format_suffix(const channel_format_t *format) { return format ? format->suffix : ".ts"; }

const char *channel_format_mime(const channel_format_t *format) { return format ? format->mime : NULL; }

static void free_source(channel_source_t *source) {
  free(source->label);
  free(source->service_path);
  free(source->catchup_path);
}

static void free_item(channel_item_t *item) {
  for (size_t i = 0; i < item->channel.source_count; i++)
    free_source(&item->channel.sources[i]);
  free(item->channel.sources);
  free(item->channel.name);
  for (size_t i = 0; i < item->channel.group_count; i++)
    free(item->channel.groups[i].name);
  free(item->channel.groups);
  free(item->channel.logo);
}

static channel_item_t *append_item(void) {
  if (!channel_index) {
    channel_index = calloc(1, sizeof(*channel_index));
    if (!channel_index)
      return NULL;
    channel_index->references = 1;
  }
  if (channel_index->count == channel_index->capacity) {
    size_t capacity = channel_index->capacity ? channel_index->capacity * 2 : 32;
    channel_item_t *items = realloc(channel_index->items, capacity * sizeof(*items));
    if (!items)
      return NULL;
    channel_index->items = items;
    channel_index->capacity = capacity;
  }
  memset(&channel_index->items[channel_index->count], 0, sizeof(*channel_index->items));
  return &channel_index->items[channel_index->count++];
}

static int append_source(channel_t *channel, const char *service_path, const channel_entry_t *entry,
                         const channel_format_t *format, int is_external) {
  channel_source_t *sources = realloc(channel->sources, (channel->source_count + 1) * sizeof(*sources));
  channel_source_t *source;

  if (!sources)
    return -1;
  channel->sources = sources;

  source = &sources[channel->source_count];
  channel_make_id(service_path, NULL, source->id);
  source->format = format;
  source->is_external = (uint8_t)(is_external != 0);
  source->service_path = strdup(service_path);
  source->label = entry->label[0] ? strdup(entry->label) : NULL;
  source->catchup_path = entry->catchup_path[0] ? strdup(entry->catchup_path) : NULL;
  if (!source->service_path || (entry->label[0] && !source->label) ||
      (entry->catchup_path[0] && !source->catchup_path)) {
    free_source(source);
    return -1;
  }
  channel->source_count++;
  return 0;
}

/* Split a group-title like the web player does: trimmed, without empty and
 * repeated ones. Whatever differs only in that gets the same channel ID. */
static int set_groups(channel_t *channel, const char *titles) {
  while (*titles && channel->group_count < CHANNEL_MAX_GROUPS) {
    size_t len = strcspn(titles, ";");
    const char *name = titles;
    size_t name_len = len;
    size_t known = 0;

    titles += len + (titles[len] == ';');
    while (name_len > 0 && isspace((unsigned char)*name))
      name++, name_len--;
    while (name_len > 0 && isspace((unsigned char)name[name_len - 1]))
      name_len--;
    while (known < channel->group_count &&
           (strncmp(channel->groups[known].name, name, name_len) != 0 || channel->groups[known].name[name_len] != '\0'))
      known++;
    if (name_len == 0 || known < channel->group_count)
      continue;

    channel_group_t *groups = realloc(channel->groups, (channel->group_count + 1) * sizeof(*groups));
    if (!groups)
      return -1;
    channel->groups = groups;
    groups[channel->group_count].name = strndup(name, name_len);
    if (!groups[channel->group_count].name)
      return -1;
    channel_make_id(groups[channel->group_count].name, NULL, groups[channel->group_count].id);
    channel->group_count++;
  }
  return 0;
}

static int set_identity(channel_t *channel, const channel_entry_t *entry) {
  size_t size = strlen(entry->group) + 1;
  size_t len = 0;
  char *joined;

  channel->name = strdup(entry->name);
  if (!channel->name || set_groups(channel, entry->group) != 0 || !(joined = calloc(1, size)))
    return -1;
  for (size_t i = 0; i < channel->group_count; i++)
    str_appendf(joined, size, &len, "%s%s", i ? ";" : "", channel->groups[i].name);
  channel_make_id(joined, channel->name, channel->id);
  free(joined);
  return 0;
}

int channel_index_add(const channel_entry_t *entry, const char *service_path, const char *http_url, int is_external) {
  channel_item_t *item = append_item();
  int created = 1;

  if (!item || set_identity(&item->channel, entry) != 0)
    goto oom;
  for (size_t i = 0; i + 1 < channel_index->count; i++) {
    if (strcmp(channel_index->items[i].channel.id, item->channel.id) == 0) {
      free_item(item);
      channel_index->count--;
      item = &channel_index->items[i];
      created = 0;
      break;
    }
  }

  if (append_source(&item->channel, service_path, entry, http_url ? channel_format(http_url) : NULL, is_external) != 0)
    goto oom;

  if (!item->channel.logo && entry->logo[0]) {
    item->channel.logo = strdup(entry->logo);
    item->external_logo = (uint8_t)(is_external != 0);
  }
  if (!item->tvg_chno[0] && entry->tvg_chno[0]) {
    if (normalize_number(entry->tvg_chno, item->tvg_chno, sizeof(item->tvg_chno)) != 0)
      logger(LOG_WARN, "Ignoring invalid tvg-chno \"%s\" of channel: %s", entry->tvg_chno, entry->name);
    item->external_chno = (uint8_t)(is_external != 0);
  }
  return 0;

oom:
  logger(LOG_ERROR, "Failed to add channel to index: %s", entry->name);
  if (item && created) {
    free_item(item);
    channel_index->count--;
  }
  return -1;
}

static uint64_t hash_number(const void *item, uint64_t seed0, uint64_t seed1) {
  const char *number = *(const char *const *)item;
  return hashmap_xxhash3(number, strlen(number), seed0, seed1);
}

static int compare_numbers(const void *a, const void *b, void *udata) {
  (void)udata;
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* tvg-chno wins, the first channel keeping a number several ask for. The others
 * get the lowest free integers in playlist order. */
static void assign_numbers(void) {
  struct hashmap *used =
      hashmap_new(sizeof(const char *), channel_count(), 0, 0, hash_number, compare_numbers, NULL, NULL);
  unsigned next = 1;

  if (!used) {
    logger(LOG_ERROR, "Failed to allocate channel numbers");
    return;
  }

  for (size_t i = 0; i < channel_count(); i++) {
    channel_item_t *item = &channel_index->items[i];
    const char *number = item->channel.number;

    memcpy(item->channel.number, item->tvg_chno, sizeof(item->channel.number));
    if (!number[0])
      continue;
    if (hashmap_get(used, &number)) {
      logger(LOG_WARN, "tvg-chno %s of channel \"%s\" is already in use, assigning another number", number,
             item->channel.name);
      item->channel.number[0] = '\0';
      continue;
    }
    hashmap_set(used, &number);
  }

  for (size_t i = 0; i < channel_count(); i++) {
    char *number = channel_index->items[i].channel.number;
    if (number[0])
      continue;
    do {
      snprintf(number, CHANNEL_NUMBER_SIZE, "%u", next++);
    } while (hashmap_get(used, &number));
  }

  hashmap_free(used);
}

static void digest_string(MD5Context *ctx, const char *value) {
  uint8_t present = value != NULL;

  md5Update(ctx, &present, 1);
  if (value)
    md5Update(ctx, (uint8_t *)(uintptr_t)value, strlen(value) + 1);
}

void channel_index_commit(void) {
  MD5Context ctx;

  if (!channel_index)
    return;
  assign_numbers();

  md5Init(&ctx);
  for (size_t i = 0; i < channel_count(); i++) {
    const channel_t *channel = channel_at(i);
    digest_string(&ctx, channel->id);
    digest_string(&ctx, channel->number);
    digest_string(&ctx, channel->logo);
    for (size_t s = 0; s < channel->source_count; s++) {
      digest_string(&ctx, channel->sources[s].id);
      digest_string(&ctx, channel->sources[s].label);
      digest_string(&ctx, channel->sources[s].format ? channel->sources[s].format->suffix : NULL);
    }
  }
  md5Finalize(&ctx);
  memcpy(&channel_index->revision, ctx.digest, sizeof(channel_index->revision));
}

channel_index_t *channel_index_retain(void) {
  if (channel_index)
    channel_index->references++;
  return channel_index;
}

void channel_index_release(channel_index_t *index) {
  if (!index || --index->references > 0)
    return;
  for (size_t i = 0; i < index->count; i++)
    free_item(&index->items[i]);
  free(index->items);
  free(index);
}

void channel_index_restore(channel_index_t *index) {
  channel_index_release(channel_index);
  channel_index = index;
}

void channel_index_clear(void) {
  channel_index_restore(NULL);
  external_loaded = 0;
}

void channel_index_clear_external(void) {
  size_t kept_items = 0;

  for (size_t i = 0; i < channel_count(); i++) {
    channel_item_t *item = &channel_index->items[i];
    channel_t *channel = &item->channel;
    size_t kept = 0;

    for (size_t s = 0; s < channel->source_count; s++) {
      if (channel->sources[s].is_external)
        free_source(&channel->sources[s]);
      else
        channel->sources[kept++] = channel->sources[s];
    }
    channel->source_count = kept;

    if (kept == 0) {
      free_item(item);
      continue;
    }
    if (item->external_logo) {
      free(channel->logo);
      channel->logo = NULL;
    }
    if (item->external_chno)
      item->tvg_chno[0] = '\0';
    channel_index->items[kept_items++] = *item;
  }
  if (channel_index)
    channel_index->count = kept_items;
}

void channel_index_set_external_loaded(void) { external_loaded = 1; }

int channel_index_ready(void) {
  return !config.external_m3u_url || config.external_m3u_url[0] == '\0' || external_loaded;
}

size_t channel_count(void) { return channel_index ? channel_index->count : 0; }

const channel_t *channel_at(size_t index) {
  return index < channel_count() ? &channel_index->items[index].channel : NULL;
}

const channel_t *channel_find(const char *channel_id) {
  for (size_t i = 0; i < channel_count(); i++) {
    if (strcmp(channel_at(i)->id, channel_id) == 0)
      return channel_at(i);
  }
  return NULL;
}

const channel_t *channel_find_by_number(const char *number) {
  for (size_t i = 0; i < channel_count(); i++) {
    if (strcmp(channel_at(i)->number, number) == 0)
      return channel_at(i);
  }
  return NULL;
}

const channel_source_t *channel_find_source(const char *source_id, const channel_t **channel) {
  for (size_t i = 0; i < channel_count(); i++) {
    const channel_t *candidate = channel_at(i);
    for (size_t s = 0; s < candidate->source_count; s++) {
      if (strcmp(candidate->sources[s].id, source_id) == 0) {
        if (channel)
          *channel = candidate;
        return &candidate->sources[s];
      }
    }
  }
  return NULL;
}

const channel_source_t *channel_find_source_by_path(const char *service_path, const channel_t **channel) {
  char id[CHANNEL_ID_LEN + 1];

  channel_make_id(service_path, NULL, id);
  return channel_find_source(id, channel);
}

const channel_source_t *channel_preferred_source(const channel_t *channel) {
  for (size_t s = 0; channel && s < channel->source_count; s++) {
    if (!channel->sources[s].format)
      return &channel->sources[s];
  }
  return channel && channel->source_count > 0 ? channel->sources : NULL;
}

uint32_t channel_index_revision(void) { return channel_index ? channel_index->revision : 0; }

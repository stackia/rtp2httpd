#include "channel.h"
#include "configuration.h"
#include "http.h"
#include "utils.h"
#include "vendor/hashmap/hashmap.h"
#include "vendor/md5/md5.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Optional strings of a channel, taken from the first entry that has them */
enum { META_LOGO, META_TVG_ID, META_TVG_NAME, META_TVG_CHNO, META_COUNT };

typedef struct {
  channel_t channel;
  char *tvg_chno;          /* Normalized tvg-chno, NULL if absent or invalid */
  unsigned external_meta;  /* Bitmask of META_* that came from the external M3U */
  uint8_t *source_origins; /* 1 for each source from the external M3U */
} channel_item_t;

struct channel_index_s {
  channel_item_t *items;
  size_t count;
  size_t capacity;
  uint32_t revision;
  int external_loaded;
};

static channel_index_t channel_index;

static char **meta_field(channel_item_t *item, int meta) {
  switch (meta) {
  case META_LOGO:
    return &item->channel.logo;
  case META_TVG_ID:
    return &item->channel.tvg_id;
  case META_TVG_NAME:
    return &item->channel.tvg_name;
  default:
    return &item->tvg_chno;
  }
}

/* Hash strings into an ID. The terminators are included, so that ("a", "bc")
 * and ("ab", "c") differ. */
static void make_id(const char *a, const char *b, char id[CHANNEL_ID_LEN + 1]) {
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
  return *end == '\0' ? 0 : -1;
}

/* Judge the container by the file extension; without a known one, IPTV sources
 * are MPEG-TS. */
int channel_url_is_mpegts(const char *url) {
  static const char *const other[] = {".m3u8", ".m3u", ".mpd", ".flv", ".mp4", ".m4s", ".mkv",
                                      ".webm", ".ism", ".mp3", ".aac", ".m4a", ".mov"};
  size_t len = strcspn(url, "?#");
  const char *label = http_find_url_label(url);
  if (label && (size_t)(label - url) < len)
    len = (size_t)(label - url);

  for (size_t i = 0; i < ARRAY_SIZE(other); i++) {
    size_t ext_len = strlen(other[i]);
    if (len > ext_len && strncasecmp(url + len - ext_len, other[i], ext_len) == 0)
      return 0;
  }
  return 1;
}

static void free_item(channel_item_t *item) {
  for (size_t i = 0; i < item->channel.source_count; i++) {
    free(item->channel.sources[i].label);
    free(item->channel.sources[i].service_path);
    free(item->channel.sources[i].catchup_path);
  }
  free(item->channel.sources);
  free(item->source_origins);
  free(item->channel.name);
  free(item->channel.group);
  for (int meta = 0; meta < META_COUNT; meta++)
    free(*meta_field(item, meta));
}

static void clear_index(channel_index_t *index) {
  for (size_t i = 0; i < index->count; i++)
    free_item(&index->items[i]);
  free(index->items);
  memset(index, 0, sizeof(*index));
}

static channel_item_t *append_item(channel_index_t *index) {
  if (index->count == index->capacity) {
    size_t capacity = index->capacity ? index->capacity * 2 : 32;
    channel_item_t *items = realloc(index->items, capacity * sizeof(*items));
    if (!items)
      return NULL;
    index->items = items;
    index->capacity = capacity;
  }
  memset(&index->items[index->count], 0, sizeof(*index->items));
  return &index->items[index->count++];
}

static int append_source(channel_item_t *item, const char *service_path, const char *label, int is_mpegts,
                         const char *catchup_path, int is_external) {
  size_t count = item->channel.source_count;
  channel_source_t *sources = realloc(item->channel.sources, (count + 1) * sizeof(*sources));
  uint8_t *origins;
  channel_source_t *source;

  if (!sources)
    return -1;
  item->channel.sources = sources;
  origins = realloc(item->source_origins, count + 1);
  if (!origins)
    return -1;
  item->source_origins = origins;

  source = &sources[count];
  memset(source, 0, sizeof(*source));
  make_id(service_path, NULL, source->id);
  source->is_mpegts = is_mpegts;
  source->service_path = strdup(service_path);
  source->label = label && label[0] ? strdup(label) : NULL;
  source->catchup_path = catchup_path ? strdup(catchup_path) : NULL;
  if ((catchup_path && !source->catchup_path) || !source->service_path || (label && label[0] && !source->label)) {
    free(source->service_path);
    free(source->label);
    free(source->catchup_path);
    return -1;
  }
  origins[count] = (uint8_t)(is_external != 0);
  item->channel.source_count++;
  return 0;
}

int channel_index_add(const channel_entry_t *entry, const char *service_path, const char *label, const char *url,
                      int is_external) {
  const char *group = entry->group ? entry->group : "";
  const char *values[META_COUNT] = {entry->logo, entry->tvg_id, entry->tvg_name, NULL};
  char number[CHANNEL_NUMBER_SIZE];
  char id[CHANNEL_ID_LEN + 1];
  channel_item_t *item = NULL;
  int created = 0;

  if (entry->tvg_chno && entry->tvg_chno[0]) {
    if (normalize_number(entry->tvg_chno, number, sizeof(number)) == 0)
      values[META_TVG_CHNO] = number;
    else
      logger(LOG_WARN, "Ignoring invalid tvg-chno \"%s\" of channel: %s", entry->tvg_chno, entry->name);
  }

  make_id(group, entry->name, id);
  for (size_t i = 0; i < channel_index.count && !item; i++) {
    if (memcmp(channel_index.items[i].channel.id, id, sizeof(id)) == 0)
      item = &channel_index.items[i];
  }

  if (!item) {
    item = append_item(&channel_index);
    if (!item)
      goto oom;
    created = 1;
    memcpy(item->channel.id, id, sizeof(id));
    item->channel.name = strdup(entry->name);
    item->channel.group = group[0] ? strdup(group) : NULL;
    if (!item->channel.name || (group[0] && !item->channel.group))
      goto oom;
  }

  if (append_source(item, service_path, label, channel_url_is_mpegts(url), entry->catchup_path, is_external) != 0)
    goto oom;

  for (int meta = 0; meta < META_COUNT; meta++) {
    char **field = meta_field(item, meta);
    if (*field || !values[meta] || !values[meta][0])
      continue;
    *field = strdup(values[meta]);
    if (*field && is_external)
      item->external_meta |= 1u << meta;
  }
  return 0;

oom:
  logger(LOG_ERROR, "Failed to add channel to index: %s", entry->name);
  if (created) {
    free_item(item);
    channel_index.count--;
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
      hashmap_new(sizeof(const char *), channel_index.count, 0, 0, hash_number, compare_numbers, NULL, NULL);
  unsigned next = 1;

  if (!used) {
    logger(LOG_ERROR, "Failed to allocate channel numbers");
    return;
  }

  for (size_t i = 0; i < channel_index.count; i++) {
    channel_item_t *item = &channel_index.items[i];
    const char *number = item->channel.number;

    item->channel.number[0] = '\0';
    if (!item->tvg_chno)
      continue;
    if (hashmap_get(used, &item->tvg_chno)) {
      logger(LOG_WARN, "tvg-chno %s of channel \"%s\" is already in use, assigning another number", item->tvg_chno,
             item->channel.name);
      continue;
    }
    snprintf(item->channel.number, sizeof(item->channel.number), "%s", item->tvg_chno);
    hashmap_set(used, &number);
  }

  for (size_t i = 0; i < channel_index.count; i++) {
    char *number = channel_index.items[i].channel.number;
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

  assign_numbers();

  md5Init(&ctx);
  for (size_t i = 0; i < channel_index.count; i++) {
    const channel_t *channel = &channel_index.items[i].channel;
    digest_string(&ctx, channel->id);
    digest_string(&ctx, channel->number);
    digest_string(&ctx, channel->name);
    digest_string(&ctx, channel->group);
    digest_string(&ctx, channel->logo);
    digest_string(&ctx, channel->tvg_id);
    digest_string(&ctx, channel->tvg_name);
    for (size_t s = 0; s < channel->source_count; s++) {
      uint8_t is_mpegts = (uint8_t)channel->sources[s].is_mpegts;
      digest_string(&ctx, channel->sources[s].service_path);
      digest_string(&ctx, channel->sources[s].label);
      digest_string(&ctx, channel->sources[s].catchup_path);
      md5Update(&ctx, &is_mpegts, 1);
    }
  }
  md5Finalize(&ctx);
  memcpy(&channel_index.revision, ctx.digest, sizeof(channel_index.revision));
}

void channel_index_clear(void) { clear_index(&channel_index); }

void channel_index_clear_external(void) {
  size_t kept_items = 0;

  for (size_t i = 0; i < channel_index.count; i++) {
    channel_item_t *item = &channel_index.items[i];
    size_t kept = 0;

    for (size_t s = 0; s < item->channel.source_count; s++) {
      if (item->source_origins[s]) {
        free(item->channel.sources[s].label);
        free(item->channel.sources[s].service_path);
        free(item->channel.sources[s].catchup_path);
        continue;
      }
      item->channel.sources[kept] = item->channel.sources[s];
      item->source_origins[kept++] = 0;
    }
    item->channel.source_count = kept;

    if (kept == 0) {
      free_item(item);
      continue;
    }
    for (int meta = 0; meta < META_COUNT; meta++) {
      if (item->external_meta & (1u << meta)) {
        free(*meta_field(item, meta));
        *meta_field(item, meta) = NULL;
      }
    }
    item->external_meta = 0;
    channel_index.items[kept_items++] = *item;
  }
  channel_index.count = kept_items;
}

void channel_index_set_external_loaded(void) { channel_index.external_loaded = 1; }

int channel_index_ready(void) {
  return !config.external_m3u_url || config.external_m3u_url[0] == '\0' || channel_index.external_loaded;
}

static int copy_string(char **dst, const char *src) {
  *dst = src ? strdup(src) : NULL;
  return src && !*dst ? -1 : 0;
}

channel_index_t *channel_index_snapshot(void) {
  channel_index_t *snapshot = calloc(1, sizeof(*snapshot));

  if (!snapshot)
    return NULL;
  snapshot->revision = channel_index.revision;
  snapshot->external_loaded = channel_index.external_loaded;

  for (size_t i = 0; i < channel_index.count; i++) {
    channel_item_t *src = &channel_index.items[i];
    channel_item_t *dst = append_item(snapshot);
    if (!dst)
      goto fail;
    memcpy(dst->channel.id, src->channel.id, sizeof(dst->channel.id));
    memcpy(dst->channel.number, src->channel.number, sizeof(dst->channel.number));
    dst->external_meta = src->external_meta;
    if (copy_string(&dst->channel.name, src->channel.name) != 0 ||
        copy_string(&dst->channel.group, src->channel.group) != 0)
      goto fail;
    for (int meta = 0; meta < META_COUNT; meta++) {
      if (copy_string(meta_field(dst, meta), *meta_field(src, meta)) != 0)
        goto fail;
    }
    for (size_t s = 0; s < src->channel.source_count; s++) {
      const channel_source_t *source = &src->channel.sources[s];
      if (append_source(dst, source->service_path, source->label, source->is_mpegts, source->catchup_path,
                        src->source_origins[s]) != 0)
        goto fail;
    }
  }
  return snapshot;

fail:
  channel_index_snapshot_free(snapshot);
  return NULL;
}

void channel_index_snapshot_free(channel_index_t *snapshot) {
  if (!snapshot)
    return;
  clear_index(snapshot);
  free(snapshot);
}

void channel_index_restore(channel_index_t *snapshot) {
  if (!snapshot)
    return;
  clear_index(&channel_index);
  channel_index = *snapshot;
  free(snapshot);
}

size_t channel_count(void) { return channel_index.count; }

const channel_t *channel_at(size_t index) {
  return index < channel_index.count ? &channel_index.items[index].channel : NULL;
}

const channel_t *channel_find(const char *channel_id) {
  for (size_t i = 0; channel_id && i < channel_index.count; i++) {
    if (strcmp(channel_index.items[i].channel.id, channel_id) == 0)
      return &channel_index.items[i].channel;
  }
  return NULL;
}

const channel_t *channel_find_by_number(const char *number) {
  for (size_t i = 0; number && i < channel_index.count; i++) {
    if (strcmp(channel_index.items[i].channel.number, number) == 0)
      return &channel_index.items[i].channel;
  }
  return NULL;
}

const channel_source_t *channel_find_source(const char *source_id, const channel_t **channel) {
  for (size_t i = 0; source_id && i < channel_index.count; i++) {
    const channel_t *candidate = &channel_index.items[i].channel;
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

  if (!service_path)
    return NULL;
  make_id(service_path, NULL, id);
  return channel_find_source(id, channel);
}

const channel_source_t *channel_preferred_source(const channel_t *channel) {
  for (size_t s = 0; channel && s < channel->source_count; s++) {
    if (channel->sources[s].is_mpegts)
      return &channel->sources[s];
  }
  return NULL;
}

uint32_t channel_index_revision(void) { return channel_index.revision; }

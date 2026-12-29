#include "dms_catalog.h"
#include "utils.h"
#include "vendor/md5/md5.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GROUP_PREFIX 'g'
#define CHANNEL_PREFIX 'c'

typedef struct {
  char id[DMS_OBJECT_ID_SIZE];
  char *name;
  size_t first; /* Position of its first channel in catalog.channels */
  size_t count;
} group_t;

/* Positions rather than pointers into the channel index, because an equal
 * revision only promises equal content */
static struct {
  int valid;
  uint32_t revision;
  group_t *groups;
  size_t group_count;
  size_t *channels; /* Channel indexes ordered by group, those without one last */
  size_t channel_count;
  size_t ungrouped_first;
} catalog;

void dms_catalog_cleanup(void) {
  for (size_t i = 0; i < catalog.group_count; i++)
    free(catalog.groups[i].name);
  free(catalog.groups);
  free(catalog.channels);
  memset(&catalog, 0, sizeof(catalog));
}

static int has_group(const channel_t *channel) { return channel->group && channel->group[0] != '\0'; }

/* @return Group index, or -1 on allocation failure */
static int find_or_add_group(const char *name, size_t *last) {
  MD5Context ctx;
  group_t *groups;
  group_t *group;
  char *copy;

  /* Channels of a group are usually next to each other */
  if (*last < catalog.group_count && strcmp(catalog.groups[*last].name, name) == 0)
    return 0;
  for (size_t i = 0; i < catalog.group_count; i++) {
    if (strcmp(catalog.groups[i].name, name) == 0) {
      *last = i;
      return 0;
    }
  }

  if (catalog.group_count % 32 == 0) {
    groups = realloc(catalog.groups, (catalog.group_count + 32) * sizeof(*groups));
    if (!groups)
      return -1;
    catalog.groups = groups;
  }
  copy = strdup(name);
  if (!copy)
    return -1;

  group = &catalog.groups[catalog.group_count];
  memset(group, 0, sizeof(*group));
  group->name = copy;
  md5Init(&ctx);
  md5Update(&ctx, (uint8_t *)copy, strlen(copy));
  md5Finalize(&ctx);
  group->id[0] = GROUP_PREFIX;
  for (size_t i = 0; i < CHANNEL_ID_LEN / 2; i++)
    snprintf(group->id + 1 + i * 2, 3, "%02x", ctx.digest[i]);
  *last = catalog.group_count++;
  return 0;
}

static int build(void) {
  size_t total = channel_count();
  size_t *group_of = NULL; /* Group index per channel, SIZE_MAX to leave it out */
  size_t last = 0;
  size_t position = 0;
  int result = -1;

  dms_catalog_cleanup();
  if (total > 0) {
    group_of = malloc(total * sizeof(*group_of));
    catalog.channels = malloc(total * sizeof(*catalog.channels));
    if (!group_of || !catalog.channels)
      goto done;
  }

  for (size_t i = 0; i < total; i++) {
    const channel_t *channel = channel_at(i);

    group_of[i] = SIZE_MAX;
    if (!channel_preferred_source(channel))
      continue;
    catalog.channel_count++;
    if (!has_group(channel))
      continue;
    if (find_or_add_group(channel->group, &last) < 0)
      goto done;
    group_of[i] = last;
    catalog.groups[last].count++;
  }

  for (size_t g = 0; g < catalog.group_count; g++) {
    catalog.groups[g].first = position;
    position += catalog.groups[g].count;
    catalog.groups[g].count = 0;
  }
  catalog.ungrouped_first = position;
  for (size_t i = 0; i < total; i++) {
    const channel_t *channel = channel_at(i);

    if (group_of[i] != SIZE_MAX) {
      group_t *group = &catalog.groups[group_of[i]];
      catalog.channels[group->first + group->count++] = i;
    } else if (!has_group(channel) && channel_preferred_source(channel)) {
      catalog.channels[position++] = i;
    }
  }

  catalog.revision = channel_index_revision();
  catalog.valid = 1;
  result = 0;

done:
  free(group_of);
  if (result < 0) {
    logger(LOG_ERROR, "DMS: Failed to allocate the channel catalog");
    dms_catalog_cleanup();
  }
  return result;
}

static int refresh(void) {
  if (catalog.valid && catalog.revision == channel_index_revision())
    return 0;
  return build();
}

static void set_root(dms_object_t *out) {
  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), DMS_ROOT_ID);
  snprintf(out->parent_id, sizeof(out->parent_id), "-1");
  out->child_count = catalog.group_count + catalog.channel_count - catalog.ungrouped_first;
}

static void set_group(dms_object_t *out, const group_t *group) {
  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), "%s", group->id);
  snprintf(out->parent_id, sizeof(out->parent_id), DMS_ROOT_ID);
  out->title = group->name;
  out->child_count = group->count;
}

static void set_channel(dms_object_t *out, const channel_t *channel, const char *parent_id) {
  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), "%c%s", CHANNEL_PREFIX, channel->id);
  snprintf(out->parent_id, sizeof(out->parent_id), "%s", parent_id);
  out->title = channel->name;
  out->channel = channel;
}

int dms_catalog_find(const char *object_id, dms_object_t *out) {
  if (refresh() < 0)
    return -1;

  if (strcmp(object_id, DMS_ROOT_ID) == 0) {
    set_root(out);
    return 0;
  }
  if (object_id[0] == GROUP_PREFIX) {
    for (size_t i = 0; i < catalog.group_count; i++) {
      if (strcmp(catalog.groups[i].id, object_id) == 0) {
        set_group(out, &catalog.groups[i]);
        return 0;
      }
    }
  } else if (object_id[0] == CHANNEL_PREFIX) {
    const channel_t *channel = channel_find(object_id + 1);
    const char *parent_id = DMS_ROOT_ID;

    if (!channel || !channel_preferred_source(channel))
      return -1;
    if (has_group(channel)) {
      for (size_t i = 0; i < catalog.group_count; i++) {
        if (strcmp(catalog.groups[i].name, channel->group) == 0)
          parent_id = catalog.groups[i].id;
      }
    }
    set_channel(out, channel, parent_id);
    return 0;
  }
  return -1;
}

int dms_catalog_child(const dms_object_t *parent, size_t index, dms_object_t *out) {
  size_t position;

  if (index >= parent->child_count || refresh() < 0)
    return -1;

  if (strcmp(parent->id, DMS_ROOT_ID) == 0) {
    if (index < catalog.group_count) {
      set_group(out, &catalog.groups[index]);
      return 0;
    }
    position = catalog.ungrouped_first + index - catalog.group_count;
  } else {
    size_t g = 0;
    while (g < catalog.group_count && strcmp(catalog.groups[g].id, parent->id) != 0)
      g++;
    if (g == catalog.group_count)
      return -1;
    position = catalog.groups[g].first + index;
  }

  if (position >= catalog.channel_count)
    return -1;
  set_channel(out, channel_at(catalog.channels[position]), parent->id);
  return 0;
}

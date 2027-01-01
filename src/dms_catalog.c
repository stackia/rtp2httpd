#include "dms_catalog.h"
#include <stdio.h>
#include <string.h>

#define ROOT_ID "0"
#define GROUP_PREFIX 'g'
#define CHANNEL_PREFIX 'c'
#define SOURCE_PREFIX 's'

static const channel_group_t *find_group(const channel_t *channel, const char *group_id) {
  for (size_t i = 0; i < channel->group_count; i++) {
    if (strcmp(channel->groups[i].id, group_id) == 0)
      return &channel->groups[i];
  }
  return NULL;
}

/* Whether a channel is the one that puts a group on the list */
static int is_first_of_group(size_t index, const char *group_id) {
  /* Backwards, because channels of a group are usually next to each other */
  while (index-- > 0) {
    if (find_group(channel_at(index), group_id))
      return 0;
  }
  return 1;
}

/* The root goes through the channels twice: for each group of each channel, and
 * for the channels without one.
 * @param group Set to the next group of the root, otherwise to that of the channel
 * @return Next child, or the first channel of the next group. NULL at the end */
static const channel_t *next_child(const dms_object_t *parent, size_t *position, const channel_group_t **group) {
  size_t total = channel_count();

  if (parent->group) {
    while (*position < total) {
      const channel_t *channel = channel_at((*position)++);
      if ((*group = find_group(channel, parent->group->id)))
        return channel;
    }
    return NULL;
  }

  while (*position < total * CHANNEL_MAX_GROUPS) {
    size_t index = *position / CHANNEL_MAX_GROUPS;
    size_t group_index = *position % CHANNEL_MAX_GROUPS;
    const channel_t *channel = channel_at(index);

    if (group_index >= channel->group_count) {
      *position = (index + 1) * CHANNEL_MAX_GROUPS;
      continue;
    }
    (*position)++;
    *group = &channel->groups[group_index];
    if (is_first_of_group(index, (*group)->id))
      return channel;
  }
  *group = NULL;
  while (*position < total * (CHANNEL_MAX_GROUPS + 1)) {
    const channel_t *channel = channel_at((*position)++ - total * CHANNEL_MAX_GROUPS);
    if (channel->group_count == 0)
      return channel;
  }
  return NULL;
}

/* @param group NULL for the root */
static void set_container(dms_object_t *out, const channel_group_t *group) {
  const channel_group_t *child_group;
  size_t position = 0;

  memset(out, 0, sizeof(*out));
  if (group) {
    snprintf(out->id, sizeof(out->id), "%c%s", GROUP_PREFIX, group->id);
    snprintf(out->parent_id, sizeof(out->parent_id), ROOT_ID);
    out->title = group->name;
    out->group = group;
  } else {
    snprintf(out->id, sizeof(out->id), ROOT_ID);
    snprintf(out->parent_id, sizeof(out->parent_id), "-1");
  }
  while (next_child(out, &position, &child_group))
    out->child_count++;
}

/* ID of a channel or source, as listed in a group */
static void format_id(char out[DMS_OBJECT_ID_SIZE], char prefix, const char *id, const channel_t *channel,
                      const channel_group_t *group) {
  int is_first = !group || group == channel->groups;

  snprintf(out, DMS_OBJECT_ID_SIZE, "%c%s%s%s", prefix, id, is_first ? "" : "-", is_first ? "" : group->id);
}

static void set_item(dms_object_t *out, char prefix, const char *id, const channel_format_t *format) {
  out->media_id = id;
  out->format = format;
  if (out->group && out->group != out->channel->groups)
    format_id(out->ref_id, prefix, id, out->channel, NULL);
}

static void set_channel(dms_object_t *out, const channel_t *channel, const channel_group_t *group) {
  memset(out, 0, sizeof(*out));
  format_id(out->id, CHANNEL_PREFIX, channel->id, channel, group);
  if (group)
    snprintf(out->parent_id, sizeof(out->parent_id), "%c%s", GROUP_PREFIX, group->id);
  else
    snprintf(out->parent_id, sizeof(out->parent_id), ROOT_ID);
  out->title = channel->name;
  out->channel = channel;
  out->group = group;
  if (channel->source_count == 1)
    set_item(out, CHANNEL_PREFIX, channel->id, channel->sources[0].format);
  else
    out->child_count = (unsigned int)channel->source_count;
}

static void set_source(dms_object_t *out, const channel_t *channel, const channel_group_t *group, size_t index) {
  const channel_source_t *source = &channel->sources[index];

  memset(out, 0, sizeof(*out));
  format_id(out->id, SOURCE_PREFIX, source->id, channel, group);
  format_id(out->parent_id, CHANNEL_PREFIX, channel->id, channel, group);
  out->channel = channel;
  out->group = group;
  if (!source->label)
    snprintf(out->fallback, sizeof(out->fallback), "线路 %zu", index + 1);
  out->title = source->label ? source->label : out->fallback;
  set_item(out, SOURCE_PREFIX, source->id, source->format);
}

int dms_catalog_find(const char *object_id, dms_object_t *out) {
  const channel_t *channel = NULL;
  const channel_source_t *source = NULL;
  const channel_group_t *group = NULL;
  const char *separator;
  char id[CHANNEL_ID_LEN + 1];

  if (strcmp(object_id, ROOT_ID) == 0) {
    set_container(out, NULL);
    return 0;
  }
  if (object_id[0] == GROUP_PREFIX) {
    for (size_t i = 0; i < channel_count() && !group; i++)
      group = find_group(channel_at(i), object_id + 1);
    if (!group)
      return -1;
    set_container(out, group);
    return 0;
  }
  if (object_id[0] != CHANNEL_PREFIX && object_id[0] != SOURCE_PREFIX)
    return -1;

  separator = strchr(object_id, '-');
  if ((separator ? (size_t)(separator - object_id) : strlen(object_id)) != 1 + CHANNEL_ID_LEN)
    return -1;
  snprintf(id, sizeof(id), "%.*s", CHANNEL_ID_LEN, object_id + 1);
  if (object_id[0] == SOURCE_PREFIX)
    source = channel_find_source(id, &channel);
  else
    channel = channel_find(id);
  if (!channel)
    return -1;
  /* The ID in the first group has no suffix */
  group = separator ? find_group(channel, separator + 1) : channel->groups;
  if (separator && (!group || group == channel->groups))
    return -1;

  if (!source) {
    set_channel(out, channel, group);
    return 0;
  }
  if (channel->source_count == 1) /* Single-source channels have no child IDs. */
    return -1;
  set_source(out, channel, group, (size_t)(source - channel->sources));
  return 0;
}

int dms_catalog_next(const dms_object_t *parent, size_t *position, dms_object_t *out) {
  const channel_group_t *group;
  const channel_t *channel;

  if (parent->channel) {
    if (*position >= parent->channel->source_count)
      return -1;
    set_source(out, parent->channel, parent->group, (*position)++);
    return 0;
  }
  channel = next_child(parent, position, &group);
  if (!channel)
    return -1;
  if (!parent->group && group)
    set_container(out, group);
  else
    set_channel(out, channel, group);
  return 0;
}

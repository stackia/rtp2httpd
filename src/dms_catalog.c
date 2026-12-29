#include "dms_catalog.h"
#include <stdio.h>
#include <string.h>

#define ROOT_ID "0"
#define GROUP_PREFIX 'g'
#define CHANNEL_PREFIX 'c'
#define SOURCE_PREFIX 's'

/* Whether a channel is the one that puts its group on the list */
static int is_first_of_group(size_t index) {
  const char *group_id = channel_at(index)->group_id;

  if (!group_id[0])
    return 0;
  /* Backwards, because channels of a group are usually next to each other */
  while (index-- > 0) {
    if (strcmp(channel_at(index)->group_id, group_id) == 0 && channel_preferred_source(channel_at(index)))
      return 0;
  }
  return 1;
}

/* The root goes through the channels twice, for the groups and for the channels
 * without one. @return Next child, or the first channel of the next group */
static const channel_t *next_child(const dms_object_t *parent, size_t *position) {
  size_t total = channel_count();
  int is_root = !parent->title;

  while (*position < (is_root ? 2 * total : total)) {
    size_t index = (*position)++;
    const channel_t *channel = channel_at(index % total);
    int matches = !is_root        ? strcmp(channel->group_id, parent->id + 1) == 0
                  : index < total ? is_first_of_group(index)
                                  : !channel->group;

    if (matches && channel_preferred_source(channel))
      return channel;
  }
  return NULL;
}

static void set_container(dms_object_t *out, const char *id, const char *parent_id, const char *title) {
  size_t position = 0;

  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), "%s", id);
  snprintf(out->parent_id, sizeof(out->parent_id), "%s", parent_id);
  out->title = title;
  while (next_child(out, &position))
    out->child_count++;
}

/* The container a channel belongs to */
static void format_group_id(const channel_t *channel, char out[DMS_OBJECT_ID_SIZE]) {
  if (channel->group)
    snprintf(out, DMS_OBJECT_ID_SIZE, "%c%s", GROUP_PREFIX, channel->group_id);
  else
    snprintf(out, DMS_OBJECT_ID_SIZE, ROOT_ID);
}

static void set_channel(dms_object_t *out, const channel_t *channel) {
  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), "%c%s", CHANNEL_PREFIX, channel->id);
  format_group_id(channel, out->parent_id);
  out->title = channel->name;
  out->channel = channel;
  for (size_t i = 0; i < channel->source_count; i++)
    out->child_count += channel->sources[i].is_mpegts;
  if (out->child_count == 1) {
    out->child_count = 0;
    out->media_id = channel->id;
  }
}

static void set_source(dms_object_t *out, const channel_t *channel, size_t index) {
  const channel_source_t *source = &channel->sources[index];
  memset(out, 0, sizeof(*out));
  snprintf(out->id, sizeof(out->id), "%c%s", SOURCE_PREFIX, source->id);
  snprintf(out->parent_id, sizeof(out->parent_id), "%c%s", CHANNEL_PREFIX, channel->id);
  out->channel = channel;
  out->media_id = source->id;
  if (!source->label)
    snprintf(out->fallback, sizeof(out->fallback), "线路 %zu", index + 1);
  out->title = source->label ? source->label : out->fallback;
}

int dms_catalog_find(const char *object_id, dms_object_t *out) {
  if (strcmp(object_id, ROOT_ID) == 0) {
    set_container(out, ROOT_ID, "-1", NULL);
    return 0;
  }
  if (object_id[0] == SOURCE_PREFIX) {
    const channel_t *channel;
    const channel_source_t *source = channel_find_source(object_id + 1, &channel);
    if (!source || !source->is_mpegts)
      return -1;
    set_channel(out, channel);
    if (out->media_id) /* Single-source channels have no child IDs. */
      return -1;
    set_source(out, channel, (size_t)(source - channel->sources));
    return 0;
  }
  if (object_id[0] == CHANNEL_PREFIX) {
    const channel_t *channel = channel_find(object_id + 1);

    if (!channel_preferred_source(channel))
      return -1;
    set_channel(out, channel);
    return 0;
  }
  for (size_t i = 0; object_id[0] == GROUP_PREFIX && object_id[1] && i < channel_count(); i++) {
    const channel_t *channel = channel_at(i);

    if (strcmp(channel->group_id, object_id + 1) != 0)
      continue;
    set_container(out, object_id, ROOT_ID, channel->group);
    return out->child_count > 0 ? 0 : -1;
  }
  return -1;
}

int dms_catalog_next(const dms_object_t *parent, size_t *position, dms_object_t *out) {
  if (parent->channel) {
    while (*position < parent->channel->source_count) {
      size_t index = (*position)++;
      if (parent->channel->sources[index].is_mpegts) {
        set_source(out, parent->channel, index);
        return 0;
      }
    }
    return -1;
  }
  const channel_t *channel = next_child(parent, position);
  char id[DMS_OBJECT_ID_SIZE];

  if (!channel)
    return -1;
  if (parent->title || !channel->group) {
    set_channel(out, channel);
  } else {
    format_group_id(channel, id);
    set_container(out, id, ROOT_ID, channel->group);
  }
  return 0;
}

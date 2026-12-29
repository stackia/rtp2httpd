#ifndef __CHANNEL_H__
#define __CHANNEL_H__

#include <stddef.h>
#include <stdint.h>

/* Length of a channel or source ID: 16 lowercase hex digits */
#define CHANNEL_ID_LEN 16
#define CHANNEL_NUMBER_SIZE 16

/**
 * Index of the live channels in the configured playlists.
 *
 * Built while the inline and external M3U are parsed. Entries with the same
 * group and name form one channel with several sources, and catchup services
 * are left out. Every worker owns a copy; IDs, numbers and the revision depend
 * only on the playlist content and are the same in all of them.
 *
 * Returned pointers are valid until the playlist is next reloaded. Keep the ID,
 * not the pointer, across poller events.
 */

/* One live line of a channel */
typedef struct {
  char id[CHANNEL_ID_LEN + 1]; /* Derived from service_path */
  char *label;                 /* $label of the URL, NULL if none */
  char *service_path;          /* Name of the service, as in service_t.url */
  char *catchup_path;          /* Registered MPEG-TS catch-up service for this line, or NULL */
  int is_mpegts;               /* 0 if the URL names another container, e.g. .m3u8 or .flv */
} channel_source_t;

typedef struct {
  char id[CHANNEL_ID_LEN + 1];      /* Derived from group and name */
  char number[CHANNEL_NUMBER_SIZE]; /* "5" or "5.1", unique: tvg-chno or assigned */
  char *name;
  char *group;    /* NULL if none, like all following strings */
  char *logo;     /* tvg-logo */
  char *tvg_id;   /* tvg-id */
  char *tvg_name; /* tvg-name */
  channel_source_t *sources;
  size_t source_count; /* At least 1 */
} channel_t;

int channel_url_is_mpegts(const char *url);
size_t channel_count(void);

/** Channel in playlist order, or NULL if index is out of range. */
const channel_t *channel_at(size_t index);

const channel_t *channel_find(const char *channel_id);
const channel_t *channel_find_by_number(const char *number);

/** @param channel Set to the channel of the source; may be NULL */
const channel_source_t *channel_find_source(const char *source_id, const channel_t **channel);

/**
 * Find a source by its URL-decoded service path, i.e. the path below the base
 * URL in the generated playlist, without $label. Catchup services do not match.
 */
const channel_source_t *channel_find_source_by_path(const char *service_path, const channel_t **channel);

/** First MPEG-TS source of a channel, or NULL if it has none. */
const channel_source_t *channel_preferred_source(const channel_t *channel);

/** Digest of the index. Changes whenever its content does. */
uint32_t channel_index_revision(void);

/** 0 while the first load of the external M3U is outstanding, 1 otherwise. */
int channel_index_ready(void);

/* ---------- Maintained by m3u.c ---------- */

/* An M3U entry. Strings may be NULL or empty except for name. */
typedef struct {
  const char *name;
  const char *group;
  const char *logo;
  const char *tvg_id;
  const char *tvg_name;
  const char *tvg_chno;
  const char *catchup_path;
} channel_entry_t;

typedef struct channel_index_s channel_index_t;

/** Add a source, creating the channel of the entry or merging into it. */
int channel_index_add(const channel_entry_t *entry, const char *service_path, const char *label, const char *url,
                      int is_external);

/** Assign numbers and update the revision after entries were added. */
void channel_index_commit(void);

void channel_index_clear(void);

/** Remove everything that came from the external M3U. */
void channel_index_clear_external(void);

/** Record that the external M3U was loaded, or that the attempt failed. */
void channel_index_set_external_loaded(void);

/** Copy the index, NULL on allocation failure. */
channel_index_t *channel_index_snapshot(void);
void channel_index_snapshot_free(channel_index_t *snapshot);

/** Replace the index with a snapshot, taking ownership of it. */
void channel_index_restore(channel_index_t *snapshot);

#endif /* __CHANNEL_H__ */

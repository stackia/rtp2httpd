#ifndef __CHANNEL_H__
#define __CHANNEL_H__

#include <stddef.h>
#include <stdint.h>

/* Length of a channel or source ID: 16 lowercase hex digits */
#define CHANNEL_ID_LEN 16
#define CHANNEL_NUMBER_SIZE 16
#define CHANNEL_MAX_GROUPS 64

/**
 * Index of the live channels in the configured playlists.
 *
 * Built while the inline and external M3U are parsed. Entries with the same
 * groups and name form one channel with several sources, and catchup services
 * are left out. Every worker owns a copy; IDs, numbers and the revision depend
 * only on the playlist content and are the same in all of them.
 *
 * Returned pointers are valid until the playlist is next reloaded. Keep the ID,
 * not the pointer, across poller events.
 */

/* Known non-TS formats. NULL means use the default MPEG-TS profile. */
typedef struct {
  const char *suffix;
  const char *mime;
} channel_format_t;

/** Guess the format from the file extension. It is a hint only: the response of
 * the upstream decides what a device gets. */
const channel_format_t *channel_format(const char *url);

/** File extension with leading dot. @param format NULL for MPEG-TS */
const char *channel_format_suffix(const channel_format_t *format);

/** MIME type, or NULL for MPEG-TS, whose type depends on who serves it. */
const char *channel_format_mime(const channel_format_t *format);

/* One live line of a channel */
typedef struct {
  char id[CHANNEL_ID_LEN + 1];    /* Derived from service_path */
  uint8_t is_external;            /* Comes from the external M3U */
  const channel_format_t *format; /* NULL if the URL does not name another format, e.g. .m3u8 or .flv */
  char *label;                    /* Optional $label from the playlist */
  char *service_path;             /* Name of the service, as in service_t.url */
  char *catchup_path;             /* Registered catch-up service for this line, or NULL */
} channel_source_t;

typedef struct {
  char id[CHANNEL_ID_LEN + 1]; /* Derived from name */
  char *name;
} channel_group_t;

typedef struct {
  char id[CHANNEL_ID_LEN + 1];      /* Derived from groups and name */
  char number[CHANNEL_NUMBER_SIZE]; /* "5" or "5.1", unique: tvg-chno or assigned */
  char *name;
  char *logo;              /* tvg-logo, NULL if none */
  channel_group_t *groups; /* Distinct, in the order of group-title; NULL if none */
  size_t group_count;      /* At most CHANNEL_MAX_GROUPS */
  channel_source_t *sources;
  size_t source_count; /* At least 1 */
} channel_t;

/** Hash strings into an ID. b may be NULL. */
void channel_make_id(const char *a, const char *b, char id[CHANNEL_ID_LEN + 1]);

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

/** First MPEG-TS source of a channel, otherwise its first one. NULL if channel is NULL. */
const channel_source_t *channel_preferred_source(const channel_t *channel);

/** Digest of the channels as devices see them. 0 if there are none. */
uint32_t channel_index_revision(void);

/** 0 while the first load of the external M3U is outstanding, 1 otherwise. */
int channel_index_ready(void);

/* ---------- Maintained by m3u.c ---------- */

/* An M3U entry. Strings may be empty except for name. */
typedef struct {
  const char *name;
  const char *group; /* Several are separated by semicolons */
  const char *logo;
  const char *tvg_chno;
  const char *label;
  const char *catchup_path;
} channel_entry_t;

typedef struct channel_index_s channel_index_t;

/** Add a source, creating the channel of the entry or merging into it.
 * @param http_url Upstream URL, NULL if it is not HTTP */
int channel_index_add(const channel_entry_t *entry, const char *service_path, const char *http_url, int is_external);

/** Assign numbers and update the revision after entries were added. */
void channel_index_commit(void);

void channel_index_clear(void);

/** Remove everything that came from the external M3U. */
void channel_index_clear_external(void);

/** Record that the external M3U was loaded, or that the attempt failed. */
void channel_index_set_external_loaded(void);

/** Keep the index beyond channel_index_clear(), which then starts a new one. It
 * must not be added to in between. NULL if it is empty. */
channel_index_t *channel_index_retain(void);
void channel_index_release(channel_index_t *index);

/** Replace the index with a retained one, taking over the reference. */
void channel_index_restore(channel_index_t *index);

#endif /* __CHANNEL_H__ */

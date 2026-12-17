#ifndef EMBEDDED_WEB_H
#define EMBEDDED_WEB_H

#include "connection.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Built-in web player (player page, its manifest and player-only assets).
 * CMake sets this from the ENABLE_WEB_PLAYER option. */
#ifndef ENABLE_WEB_PLAYER
#define ENABLE_WEB_PLAYER 1
#endif

/* Embedded file structure */
typedef struct {
  const char *path;
  const char *mime_type;
  const char *etag;
  const uint8_t *data;
  size_t size;
  bool has_hash;
  bool gzip_encoded;
} embedded_file_t;

/**
 * Handle embedded static file request
 * @param c The connection
 * @param path The requested path
 */
void handle_embedded_file(connection_t *c, const char *path);

/**
 * Generate and serve a Web App Manifest for an embedded page.
 * @param c The connection
 * @param player_page true for the player page, false for the status page
 */
void handle_web_app_manifest(connection_t *c, bool player_page);

#endif /* EMBEDDED_WEB_H */

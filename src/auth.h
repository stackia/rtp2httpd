#ifndef __AUTH_H__
#define __AUTH_H__

#include "configuration.h"
#include "http.h"
#include <stddef.h>

/**
 * Generate the process-wide session signing key and load configured users.
 * Must be called once in the supervisor before workers are forked so that
 * every worker shares the same key.
 */
void auth_init(void);

/**
 * Reload the users file selected by config.auth_users_file.
 * Keeps the existing signing key so active sessions survive SIGHUP.
 */
void auth_reload_config(void);

/**
 * Map a request path (without leading slash and query) to one of the
 * AUTH_SCOPE_* categories.
 */
unsigned int auth_scope_for_path(const char *service_path, size_t path_len);

/**
 * Gate a protected request. Accepts a valid session cookie or HTTP Basic
 * credentials and answers the request itself on failure.
 *
 * @param c Connection
 * @param public_url Original request URL including the app path prefix
 * @param service_path Internal request path without leading slash or query
 * @param path_len Length of service_path
 * @param token_required_here Non-zero when r2h-token is also required for this request
 * @return 1 if authorized by credentials, 2 if authorized only by
 *         auth-skip-private (no credentials checked), 0 if a response was
 *         already sent (caller stops)
 */
int auth_request_gate(connection_t *c, const char *public_url, const char *service_path, size_t path_len,
                      int token_required_here);

/**
 * Handle GET/POST <app>/login in session mode.
 * @return 0 on success (response sent)
 */
int auth_handle_login(connection_t *c, const char *query_string);

/**
 * Handle <app>/logout in session mode: clears the cookie and redirects.
 */
int auth_handle_logout(connection_t *c);

#endif /* __AUTH_H__ */

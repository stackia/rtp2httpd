#ifndef __HTTP_FETCH_H__
#define __HTTP_FETCH_H__

#include <stddef.h>
#include <stdint.h>

#define HTTP_FETCH_MAX_RETRY_COUNT 8

/* Async HTTP fetch context (opaque) */
typedef struct http_fetch_ctx_s http_fetch_ctx_t;

/**
 * Completion callback with the content in memory
 *
 * @param content NUL-terminated content (caller must free), or NULL on error
 * @param content_size Size of content in bytes (0 on error)
 * @param user_data User data passed to http_fetch_start_async
 */
typedef void (*http_fetch_callback_t)(char *content, size_t content_size, void *user_data);

/**
 * Completion callback with the content as a file descriptor
 *
 * A downloaded file is unlinked once the callback returns, so its storage is
 * released when the last descriptor is closed.
 *
 * @param fd Readable file descriptor (caller must close), or -1 on error
 * @param content_size Size of the file in bytes (0 on error)
 * @param user_data User data passed to http_fetch_start_async_fd
 */
typedef void (*http_fetch_fd_callback_t)(int fd, size_t content_size, void *user_data);

/**
 * Fetch a URL without blocking, using curl, uclient-fetch or wget.
 *
 * The callback is invoked exactly once. For file:// URLs, and for fetches that
 * cannot be started, that happens before this function returns.
 *
 * @param url URL to fetch (http://, https://, or file://)
 * @param callback Completion callback
 * @param user_data Passed to the callback
 * @param epfd Poller the fetch is registered with
 */
void http_fetch_start_async(const char *url, http_fetch_callback_t callback, void *user_data, int epfd);

/** Same as http_fetch_start_async(), delivering a file descriptor. */
void http_fetch_start_async_fd(const char *url, http_fetch_fd_callback_t callback, void *user_data, int epfd);

/**
 * Schedule the next attempt after a failed fetch, backing off 2, 4, ... 256
 * seconds. Once the attempts are used up the state is reset, leaving the next
 * attempt to the regular update interval.
 *
 * @param retry_count Retries scheduled so far (in/out)
 * @param next_retry_time Monotonic time of the next attempt in ms, 0 if none
 * @return Delay in seconds, or 0 if no retry was scheduled
 */
int http_fetch_schedule_retry(int *retry_count, int64_t *next_retry_time);

/**
 * Find the fetch that owns a file descriptor
 *
 * @return Fetch context, or NULL if fd does not belong to a fetch
 */
http_fetch_ctx_t *http_fetch_find_by_fd(int fd);

/**
 * Handle a poller event on a fetch
 *
 * @return 0 if more data is expected, 1 if the fetch completed, -1 if it
 *         failed. The context is freed in the last two cases.
 */
int http_fetch_handle_event(http_fetch_ctx_t *ctx);

#endif /* __HTTP_FETCH_H__ */

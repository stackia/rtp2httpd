#include "http_fetch.h"
#include "connection.h"
#include "poller.h"
#include "utils.h"
#include "vendor/hashmap/hashmap.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HTTP_FETCH_BUFFER_SIZE 8192         /* Read buffer size for async fetch */
#define MAX_HTTP_CONTENT (20 * 1024 * 1024) /* 20MB max */
#define MAX_URL_LENGTH 2048

typedef struct {
  const char *name;
  const char *options;     /* ends with the flag that takes the timeout */
  const char *output_flag; /* flag that takes the output file */
} http_fetch_tool_t;

/* Tools in order of preference */
static const http_fetch_tool_t fetch_tools[] = {
    {"curl", "-L -f -s -S -k --connect-timeout 10 --max-time", "-o"},
    {"uclient-fetch", "--no-check-certificate -q -T", "-O"},
    {"wget", "--no-check-certificate -q -T", "-O"},
};

/* Async HTTP fetch context */
struct http_fetch_ctx_s {
  FILE *pipe_fp;                        /* popen file pointer */
  int pipe_fd;                          /* pipe file descriptor for epoll */
  int epfd;                             /* epoll fd */
  char *url;                            /* URL being fetched */
  char *temp_file;                      /* temporary file path */
  char *buffer;                         /* accumulated data buffer */
  size_t buffer_size;                   /* allocated buffer size */
  size_t buffer_used;                   /* bytes written to buffer */
  http_fetch_callback_t callback;       /* in-memory completion callback, NULL if fd_callback is set */
  http_fetch_fd_callback_t fd_callback; /* fd-based completion callback */
  void *user_data;                      /* user-provided data */
};

/* Global hashmap for fast fd-based lookup */
static struct hashmap *fetch_fd_map = NULL;

/* Hash function for fd-based hashmap lookup */
static uint64_t hash_fetch_fd(const void *item, uint64_t seed0, uint64_t seed1) {
  http_fetch_ctx_t *const *ctx_ptr = item;
  http_fetch_ctx_t *ctx = *ctx_ptr;
  return hashmap_xxhash3(&ctx->pipe_fd, sizeof(int), seed0, seed1);
}

/* Compare function for fd-based hashmap lookup */
static int compare_fetch_fds(const void *a, const void *b, void *udata) {
  http_fetch_ctx_t *const *ctx_a = a;
  http_fetch_ctx_t *const *ctx_b = b;
  (void)udata; /* unused */
  return (*ctx_a)->pipe_fd - (*ctx_b)->pipe_fd;
}

/* Initialize hashmap for fd-based lookup */
static void http_fetch_init_map(void) {
  if (fetch_fd_map)
    return;

  /* Create hashmap with initial capacity of 8 */
  fetch_fd_map = hashmap_new(sizeof(http_fetch_ctx_t *), /* element size: pointer to context */
                             0,                          /* initial capacity */
                             0, 0,                       /* seeds (use default) */
                             hash_fetch_fd,              /* hash function */
                             compare_fetch_fds,          /* compare function */
                             NULL,                       /* no element free function */
                             NULL                        /* no user data */
  );
}

/* Detect the available HTTP fetch tool once, NULL if there is none */
static const http_fetch_tool_t *detect_http_fetch_tool(void) {
  static const http_fetch_tool_t *detected_tool = NULL;
  static int detection_done = 0;

  if (detection_done)
    return detected_tool;
  detection_done = 1;

  for (size_t i = 0; i < ARRAY_SIZE(fetch_tools); i++) {
    char command[64];
    snprintf(command, sizeof(command), "which %s >/dev/null 2>&1", fetch_tools[i].name);
    if (system(command) == 0) {
      detected_tool = &fetch_tools[i];
      logger(LOG_INFO, "HTTP fetch tool detected: %s", detected_tool->name);
      return detected_tool;
    }
  }

  logger(LOG_ERROR, "No HTTP fetch tool found. Please install curl, uclient-fetch or wget.");
  return NULL;
}

/* Escape a string for safe embedding in single-quoted shell arguments.
 * Replaces each ' with '\'' . Returns 0 on success, -1 if output too small. */
static int shell_escape_single_quote(const char *input, char *output, size_t output_size) {
  size_t j = 0;
  for (size_t i = 0; input[i] != '\0'; i++) {
    if (input[i] == '\'') {
      if (j + 4 >= output_size)
        return -1;
      output[j++] = '\'';
      output[j++] = '\\';
      output[j++] = '\'';
      output[j++] = '\'';
    } else {
      if (j + 1 >= output_size)
        return -1;
      output[j++] = input[i];
    }
  }
  if (j >= output_size)
    return -1;
  output[j] = '\0';
  return 0;
}

/* Build fetch command based on available tool */
static int build_fetch_command(char *buf, size_t bufsize, const char *url, const char *output_file, int timeout) {
  const http_fetch_tool_t *tool = detect_http_fetch_tool();
  char escaped_url[4096];
  int ret;

  if (!tool) {
    logger(LOG_ERROR, "No HTTP fetch tool available");
    return -1;
  }

  /* Escape single quotes in url to prevent shell injection */
  if (shell_escape_single_quote(url, escaped_url, sizeof(escaped_url)) < 0) {
    logger(LOG_ERROR, "Fetch URL too long: %s", url);
    return -1;
  }

  ret = snprintf(buf, bufsize, "%s %s %d %s '%s' '%s' 2>&1; echo \"EXIT_CODE:$?\"", tool->name, tool->options, timeout,
                 tool->output_flag, output_file, escaped_url);
  if (ret < 0 || ret >= (int)bufsize) {
    logger(LOG_ERROR, "Fetch command too long for URL: %s", url);
    return -1;
  }

  return 0;
}

/* Find HTTP fetch context by file descriptor */
http_fetch_ctx_t *http_fetch_find_by_fd(int fd) {
  if (!fetch_fd_map)
    return NULL;

  /* Create a temporary context with the fd we're looking for */
  http_fetch_ctx_t temp_ctx = {.pipe_fd = fd};
  http_fetch_ctx_t *temp_ptr = &temp_ctx;

  /* Look up in hashmap */
  const void *result = hashmap_get(fetch_fd_map, &temp_ptr);
  if (!result)
    return NULL;

  return *(http_fetch_ctx_t *const *)result;
}

/* Remove context from hashmap */
static void http_fetch_remove_from_map(http_fetch_ctx_t *ctx) {
  if (!ctx)
    return;

  /* Remove from hashmap if pipe_fd is valid */
  if (fetch_fd_map && ctx->pipe_fd >= 0) {
    hashmap_delete(fetch_fd_map, &ctx);
  }
}

/* Cleanup and free fetch context */
static void http_fetch_free(http_fetch_ctx_t *ctx) {
  if (!ctx)
    return;

  /* Remove from poller if registered */
  if (ctx->epfd >= 0 && ctx->pipe_fd >= 0) {
    poller_del(ctx->epfd, ctx->pipe_fd);
  }

  /* Close pipe */
  if (ctx->pipe_fp) {
    pclose(ctx->pipe_fp);
    ctx->pipe_fp = NULL;
    ctx->pipe_fd = -1;
  }

  /* Remove temporary file if exists */
  if (ctx->temp_file) {
    unlink(ctx->temp_file);
    free(ctx->temp_file);
  }

  free(ctx->url);
  free(ctx->buffer);
  free(ctx);
}

/* Open a fetched file and get its size. Returns the fd, or -1 on error. */
static int open_fetched_file(const http_fetch_ctx_t *ctx, const char *path, size_t *size) {
  struct stat st;
  int fd = open(path, O_RDONLY);

  if (fd < 0) {
    logger(LOG_ERROR, "Failed to open file: %s - %s", path, strerror(errno));
    return -1;
  }

  if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
    logger(LOG_ERROR, "Failed to get size of file: %s", path);
    close(fd);
    return -1;
  }

  /* A local file handed over as an fd is neither copied nor buffered here, so
   * only downloads and in-memory content are bounded. */
  if (st.st_size > MAX_HTTP_CONTENT && (ctx->temp_file || !ctx->fd_callback)) {
    logger(LOG_ERROR, "File too large (%lld bytes, max %d): %s", (long long)st.st_size, MAX_HTTP_CONTENT, path);
    close(fd);
    return -1;
  }

  *size = (size_t)st.st_size;
  return fd;
}

/* Read a whole file into a NUL-terminated buffer. Returns NULL on error. */
static char *read_fetched_file(int fd, size_t *size) {
  char *content = malloc(*size + 1);
  size_t used = 0;

  if (!content) {
    logger(LOG_ERROR, "Failed to allocate %zu bytes for fetched content", *size);
    return NULL;
  }

  while (used < *size) {
    ssize_t nread = read(fd, content + used, *size - used);
    if (nread < 0) {
      if (errno == EINTR)
        continue;
      logger(LOG_ERROR, "Failed to read fetched content: %s", strerror(errno));
      free(content);
      return NULL;
    }
    if (nread == 0)
      break;
    used += (size_t)nread;
  }

  content[used] = '\0';
  *size = used;
  return content;
}

/* Complete a fetch: report the content of path, or a failure if path is NULL or
 * unreadable, through the callback and free the context. Every started fetch
 * ends here exactly once, because callers schedule their retry from the
 * failure callback. */
static int http_fetch_finish(http_fetch_ctx_t *ctx, const char *path) {
  size_t size = 0;
  int fd = path ? open_fetched_file(ctx, path, &size) : -1;
  int success = fd >= 0;

  http_fetch_remove_from_map(ctx);

  if (ctx->fd_callback) {
    ctx->fd_callback(fd, size, ctx->user_data);
  } else {
    char *content = NULL;
    if (fd >= 0) {
      content = read_fetched_file(fd, &size);
      close(fd);
    }
    success = content != NULL;
    ctx->callback(content, success ? size : 0, ctx->user_data);
  }

  if (success)
    logger(LOG_DEBUG, "Fetch completed (%zu bytes): %s", size, ctx->url);

  http_fetch_free(ctx);
  return success ? 1 : -1;
}

/* Spawn the fetch tool and register its output pipe. Returns 0 on success. */
static int http_fetch_spawn(http_fetch_ctx_t *ctx, int epfd) {
  char fetch_cmd[MAX_URL_LENGTH + 256];
  char temp_file[] = "/tmp/rtp2httpd_http_fetch_XXXXXX";
  int temp_fd = mkstemp(temp_file);

  if (temp_fd == -1) {
    logger(LOG_ERROR, "Failed to create temporary file for async HTTP fetch: %s", strerror(errno));
    return -1;
  }
  close(temp_fd);

  ctx->temp_file = strdup(temp_file);
  if (!ctx->temp_file) {
    unlink(temp_file);
    return -1;
  }

  if (build_fetch_command(fetch_cmd, sizeof(fetch_cmd), ctx->url, ctx->temp_file, 30) < 0)
    return -1;

  /* Buffer for tool output (errors and exit code) */
  ctx->buffer_size = HTTP_FETCH_BUFFER_SIZE;
  ctx->buffer = malloc(ctx->buffer_size);
  if (!ctx->buffer) {
    logger(LOG_ERROR, "Failed to allocate buffer for async HTTP fetch");
    return -1;
  }

  ctx->pipe_fp = popen(fetch_cmd, "r");
  if (!ctx->pipe_fp) {
    logger(LOG_ERROR, "Failed to start fetch process: %s", strerror(errno));
    return -1;
  }
  ctx->pipe_fd = fileno(ctx->pipe_fp);

  if (connection_set_nonblocking(ctx->pipe_fd) < 0) {
    logger(LOG_ERROR, "Failed to set non-blocking mode on pipe: %s", strerror(errno));
    return -1;
  }

  if (poller_add(epfd, ctx->pipe_fd, POLLER_IN | POLLER_HUP | POLLER_ERR) < 0) {
    logger(LOG_ERROR, "Failed to add async HTTP fetch to poller: %s", strerror(errno));
    return -1;
  }
  ctx->epfd = epfd;

  http_fetch_init_map();
  if (!fetch_fd_map)
    return -1;
  hashmap_set(fetch_fd_map, &ctx);

  logger(LOG_DEBUG, "Async HTTP fetch started, pipe_fd=%d", ctx->pipe_fd);
  return 0;
}

static void http_fetch_start(const char *url, http_fetch_callback_t callback, http_fetch_fd_callback_t fd_callback,
                             void *user_data, int epfd) {
  http_fetch_ctx_t *ctx = calloc(1, sizeof(*ctx));

  if (ctx)
    ctx->url = strdup(url);
  if (!ctx || !ctx->url) {
    logger(LOG_ERROR, "Failed to allocate HTTP fetch context");
    free(ctx);
    if (fd_callback)
      fd_callback(-1, 0, user_data);
    else
      callback(NULL, 0, user_data);
    return;
  }

  ctx->callback = callback;
  ctx->fd_callback = fd_callback;
  ctx->user_data = user_data;
  ctx->epfd = -1;
  ctx->pipe_fd = -1;

  logger(LOG_DEBUG, "Starting fetch: %s", url);

  if (strncmp(url, "file://", 7) == 0)
    http_fetch_finish(ctx, url + 7);
  else if (http_fetch_spawn(ctx, epfd) < 0)
    http_fetch_finish(ctx, NULL);
}

/* Handle epoll event for async HTTP fetch */
int http_fetch_handle_event(http_fetch_ctx_t *ctx) {
  char read_buf[HTTP_FETCH_BUFFER_SIZE];
  ssize_t nread;

  if (!ctx)
    return -1;

  /* Read available data from pipe (curl stderr output) */
  while ((nread = read(ctx->pipe_fd, read_buf, sizeof(read_buf))) > 0) {
    /* Grow buffer if needed */
    while (ctx->buffer_used + nread + 1 > ctx->buffer_size) {
      size_t new_size = ctx->buffer_size * 2;
      if (new_size > MAX_HTTP_CONTENT) {
        logger(LOG_ERROR, "Async HTTP fetch output too large");
        return http_fetch_finish(ctx, NULL);
      }
      char *new_buf = realloc(ctx->buffer, new_size);
      if (!new_buf) {
        logger(LOG_ERROR, "Failed to grow buffer for async HTTP fetch");
        return http_fetch_finish(ctx, NULL);
      }
      ctx->buffer = new_buf;
      ctx->buffer_size = new_size;
    }

    /* Append to buffer */
    memcpy(ctx->buffer + ctx->buffer_used, read_buf, nread);
    ctx->buffer_used += nread;
  }

  if (nread < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
    logger(LOG_ERROR, "Error reading from async HTTP fetch pipe: %s", strerror(errno));
    return http_fetch_finish(ctx, NULL);
  }

  /* Pipe closed: the fetch tool has finished */
  if (nread == 0) {
    int exit_code = -1;

    ctx->buffer[ctx->buffer_used] = '\0';
    char *exit_marker = strstr(ctx->buffer, "EXIT_CODE:");
    if (exit_marker)
      exit_code = atoi(exit_marker + 10);

    if (exit_code != 0) {
      logger(LOG_ERROR, "Async HTTP fetch failed (exit code %d): %s", exit_code, ctx->url);
      logger(LOG_DEBUG, "Fetch output: %s", ctx->buffer);
      return http_fetch_finish(ctx, NULL);
    }

    return http_fetch_finish(ctx, ctx->temp_file);
  }

  /* More data expected */
  return 0;
}

void http_fetch_start_async(const char *url, http_fetch_callback_t callback, void *user_data, int epfd) {
  http_fetch_start(url, callback, NULL, user_data, epfd);
}

void http_fetch_start_async_fd(const char *url, http_fetch_fd_callback_t callback, void *user_data, int epfd) {
  http_fetch_start(url, NULL, callback, user_data, epfd);
}

int http_fetch_schedule_retry(int *retry_count, int64_t *next_retry_time) {
  if (*retry_count >= HTTP_FETCH_MAX_RETRY_COUNT) {
    *retry_count = 0;
    *next_retry_time = 0;
    return 0;
  }

  int delay_sec = 2 << *retry_count;
  (*retry_count)++;
  *next_retry_time = get_time_ms() + (int64_t)delay_sec * 1000;
  return delay_sec;
}

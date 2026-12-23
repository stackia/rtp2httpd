#include "auth.h"
#include "configuration.h"
#include "connection.h"
#include "http.h"
#include "sha256.h"
#include "utils.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__linux__) || defined(__FreeBSD__)
#include <crypt.h>
#endif

#define AUTH_MAX_USERS 32
#define AUTH_USERNAME_MAX 31
#define AUTH_HASH_MAX 255
#define AUTH_COOKIE_NAME "r2h_session"
#define AUTH_COOKIE_VALUE_MAX 256
#define AUTH_NEXT_MAX 512

/* Brute-force protection: per-client failure window and lockout. */
#define AUTH_MAX_FAILURES 5
#define AUTH_FAIL_WINDOW_MS (5 * 60 * 1000LL)
#define AUTH_LOCKOUT_MS (5 * 60 * 1000LL)
#define AUTH_RATE_SLOTS 64
#define AUTH_RATE_IP_MAX 64

/* Keep redirect headers comfortably below send_http_headers()'s 2KB buffer. */
#define AUTH_REDIRECT_BUDGET 1700

/* A fixed $6$ setting used to equalise timing for unknown usernames. */
#define AUTH_DUMMY_CRYPT_SETTING "$6$rounds=5000$r2pDummySalt$"

typedef struct {
  char name[AUTH_USERNAME_MAX + 1];
  char hash[AUTH_HASH_MAX + 1];
} auth_user_t;

typedef struct {
  char ip[AUTH_RATE_IP_MAX];
  int failures;
  int64_t window_start_ms;
  int64_t blocked_until_ms;
  int64_t last_seen_ms;
} auth_rate_entry_t;

static auth_user_t auth_users[AUTH_MAX_USERS];
static int auth_user_count = 0;
static uint8_t auth_hmac_key[32];
static int auth_hmac_key_ready = 0;
/* ponytail: per-worker rate-limit table; move to shared memory if global lockout across workers is required. */
static auth_rate_entry_t auth_rate_table[AUTH_RATE_SLOTS];

/* -------------------------------------------------------------------------- */
/* Small helpers                                                              */
/* -------------------------------------------------------------------------- */

static int constant_time_equal(const void *a, const void *b, size_t len) {
  const volatile uint8_t *pa = (const volatile uint8_t *)a;
  const volatile uint8_t *pb = (const volatile uint8_t *)b;
  uint8_t diff = 0;

  for (size_t i = 0; i < len; i++)
    diff |= (uint8_t)(pa[i] ^ pb[i]);
  return diff == 0;
}

static int fill_random(uint8_t *buf, size_t len) {
  int fd = open("/dev/urandom", O_RDONLY);
  size_t total = 0;

  if (fd < 0)
    return -1;
  while (total < len) {
    ssize_t n = read(fd, buf + total, len - total);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      close(fd);
      return -1;
    }
    if (n == 0) {
      close(fd);
      return -1;
    }
    total += (size_t)n;
  }
  close(fd);
  return 0;
}

static void bytes_to_hex(const uint8_t *in, size_t len, char *out) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < len; i++) {
    out[i * 2] = hex[in[i] >> 4];
    out[i * 2 + 1] = hex[in[i] & 0x0f];
  }
  out[len * 2] = '\0';
}

static const char *app_prefix(void) {
  return (config.app_path_prefix && config.app_path_prefix[0]) ? config.app_path_prefix : "";
}

static char *html_escape_alloc(const char *src) {
  size_t len = 0;
  char *out;
  char *p;

  if (!src)
    src = "";
  for (const char *s = src; *s; s++) {
    switch (*s) {
    case '&':
      len += 5;
      break;
    case '<':
    case '>':
      len += 4;
      break;
    case '"':
    case '\'':
      len += 6;
      break;
    default:
      len++;
      break;
    }
  }
  out = malloc(len + 1);
  if (!out)
    return NULL;
  p = out;
  for (const char *s = src; *s; s++) {
    switch (*s) {
    case '&':
      memcpy(p, "&amp;", 5);
      p += 5;
      break;
    case '<':
      memcpy(p, "&lt;", 4);
      p += 4;
      break;
    case '>':
      memcpy(p, "&gt;", 4);
      p += 4;
      break;
    case '"':
      memcpy(p, "&quot;", 6);
      p += 6;
      break;
    case '\'':
      memcpy(p, "&#39;", 5);
      p += 5;
      break;
    default:
      *p++ = *s;
      break;
    }
  }
  *p = '\0';
  return out;
}

/* -------------------------------------------------------------------------- */
/* Configuration and users                                                    */
/* -------------------------------------------------------------------------- */

static int username_is_valid(const char *name, size_t len) {
  if (len == 0 || len > AUTH_USERNAME_MAX)
    return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)name[i];
    if (!(isalnum(c) || c == '_' || c == '-' || c == '.' || c == '@'))
      return 0;
  }
  return 1;
}

void auth_reload_config(void) {
  FILE *fp;
  char line[512];
  int lineno = 0;

  auth_user_count = 0;
  memset(auth_users, 0, sizeof(auth_users));

  if (config.auth_mode == AUTH_MODE_NONE)
    return;

  if (!auth_hmac_key_ready) {
    logger(LOG_ERROR, "Authentication enabled but session key generation failed; sessions are unavailable");
  }

  if (!config.auth_users_file || config.auth_users_file[0] == '\0') {
    logger(LOG_ERROR, "Authentication enabled but auth-users is not configured; all protected requests will fail");
    return;
  }

  fp = fopen(config.auth_users_file, "r");
  if (!fp) {
    logger(LOG_ERROR, "Failed to open auth-users file %s: %s; all protected requests will fail",
           config.auth_users_file, strerror(errno));
    return;
  }

  while (fgets(line, sizeof(line), fp)) {
    char *start = line;
    char *end;
    char *colon;
    size_t name_len;
    size_t hash_len;

    lineno++;
    end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1]))
      *--end = '\0';
    while (*start && isspace((unsigned char)*start))
      start++;
    if (*start == '\0' || *start == '#')
      continue;

    colon = strchr(start, ':');
    if (!colon) {
      logger(LOG_WARN, "Ignoring malformed line %d in auth-users file (expected username:hash)", lineno);
      continue;
    }
    *colon = '\0';
    name_len = strlen(start);
    if (!username_is_valid(start, name_len)) {
      logger(LOG_WARN, "Ignoring line %d in auth-users file: invalid username", lineno);
      continue;
    }
    end = colon + 1;
    while (*end == ' ' || *end == '\t')
      end++;
    hash_len = strlen(end);
    /* Only crypt(3) modular hashes ($id$...) are accepted, never plaintext. */
    if (hash_len < 4 || hash_len > AUTH_HASH_MAX || end[0] != '$') {
      logger(LOG_WARN, "Ignoring line %d in auth-users file: password hash must use crypt(3) format ($id$...)",
             lineno);
      continue;
    }
    int duplicate = 0;
    for (int i = 0; i < auth_user_count; i++) {
      if (strcmp(auth_users[i].name, start) == 0)
        duplicate = 1;
    }
    if (duplicate) {
      logger(LOG_WARN, "Ignoring duplicate user on line %d in auth-users file", lineno);
      continue;
    }
    if (auth_user_count >= AUTH_MAX_USERS) {
      logger(LOG_WARN, "Too many users in auth-users file (max %d); ignoring remaining lines", AUTH_MAX_USERS);
      break;
    }
    snprintf(auth_users[auth_user_count].name, sizeof(auth_users[auth_user_count].name), "%s", start);
    snprintf(auth_users[auth_user_count].hash, sizeof(auth_users[auth_user_count].hash), "%s", end);
    auth_user_count++;
  }
  fclose(fp);

  if (auth_user_count == 0)
    logger(LOG_ERROR, "No valid users loaded from %s; all protected requests will fail", config.auth_users_file);
  else
    logger(LOG_INFO, "Loaded %d authentication user(s) from %s", auth_user_count, config.auth_users_file);
}

void auth_init(void) {
  if (!auth_hmac_key_ready) {
    if (fill_random(auth_hmac_key, sizeof(auth_hmac_key)) == 0)
      auth_hmac_key_ready = 1;
    else
      logger(LOG_ERROR, "Failed to generate session signing key from /dev/urandom");
  }
  auth_reload_config();
}

/* -------------------------------------------------------------------------- */
/* Password verification (system crypt(3), e.g. $6$ SHA-512)                  */
/* -------------------------------------------------------------------------- */

static const char *find_user_hash(const char *username) {
  for (int i = 0; i < auth_user_count; i++) {
    if (strcmp(auth_users[i].name, username) == 0)
      return auth_users[i].hash;
  }
  return NULL;
}

static int verify_password(const char *username, const char *password) {
  const char *stored = find_user_hash(username);
  char setting[AUTH_HASH_MAX + 1];
  const char *computed;

  if (!stored) {
    /* Burn comparable CPU for unknown users to avoid timing-based enumeration. */
    (void)crypt(password, AUTH_DUMMY_CRYPT_SETTING);
    return 0;
  }
  snprintf(setting, sizeof(setting), "%s", stored);
  computed = crypt(password, setting);
  if (!computed || computed[0] == '*')
    return 0;
  if (strlen(computed) != strlen(stored))
    return 0;
  return constant_time_equal(computed, stored, strlen(stored));
}

/* -------------------------------------------------------------------------- */
/* Rate limiting (per worker; see ponytail note below)                        */
/* -------------------------------------------------------------------------- */

typedef enum { AUTH_PEER_OTHER = 0, AUTH_PEER_PRIVATE, AUTH_PEER_LOOPBACK } auth_peer_class_t;

static auth_peer_class_t sockaddr_peer_class(const struct sockaddr_storage *addr, socklen_t addr_len);
static int normalize_ip_token(const char *text, char *out, size_t out_size);

static void auth_client_ip(connection_t *c, char *out, size_t out_size) {
  char peer[NI_MAXHOST] = "";

  out[0] = '\0';
  if (c && c->client_addr_len > 0 && c->client_addr.ss_family != AF_UNIX) {
    if (getnameinfo((struct sockaddr *)&c->client_addr, c->client_addr_len, peer, sizeof(peer), NULL, 0,
                    NI_NUMERICHOST) == 0) {
      /* Only a local/LAN intermediary may supply the forwarded client address
       * for rate-limit bucketing. Direct public peers must not spoof it. */
      if (config.xff && sockaddr_peer_class(&c->client_addr, c->client_addr_len) != AUTH_PEER_OTHER &&
          c->http_req && c->http_req->x_forwarded_for_last[0] != '\0' &&
          normalize_ip_token(c->http_req->x_forwarded_for_last, out, out_size))
        return;
      snprintf(out, out_size, "%s", peer);
    }
  }
  if (out[0] == '\0')
    snprintf(out, out_size, "%s", "local");
}

/*
 * Peer classification for auth-skip-private and rate limiting.
 * Private/LAN: 10/8, 172.16/12, 192.168/16, 169.254/16, 100.64/10 (CGNAT),
 * IPv6 fe80::/10, fc00::/7 and IPv4-mapped private addresses.
 * Loopback (127/8, ::1) is deliberately a separate class: it is commonly a
 * same-host reverse proxy/intermediary and must never be trusted for bypass.
 */
static auth_peer_class_t ipv4_peer_class(uint32_t addr_host_order) {
  if ((addr_host_order & 0xff000000u) == 0x7f000000u) /* 127.0.0.0/8 */
    return AUTH_PEER_LOOPBACK;
  if (((addr_host_order & 0xff000000u) == 0x0a000000u) || /* 10.0.0.0/8 */
      ((addr_host_order & 0xfff00000u) == 0xac100000u) || /* 172.16.0.0/12 */
      ((addr_host_order & 0xffff0000u) == 0xc0a80000u) || /* 192.168.0.0/16 */
      ((addr_host_order & 0xffff0000u) == 0xa9fe0000u) || /* 169.254.0.0/16 */
      ((addr_host_order & 0xffc00000u) == 0x64400000u))   /* 100.64.0.0/10 */
    return AUTH_PEER_PRIVATE;
  return AUTH_PEER_OTHER;
}

static auth_peer_class_t ipv6_peer_class(const struct in6_addr *addr) {
  const uint8_t *b = addr->s6_addr;
  int i;

  /* ::ffff:a.b.c.d (IPv4-mapped IPv6) */
  for (i = 0; i < 10; i++) {
    if (b[i] != 0)
      break;
  }
  if (i == 10 && b[10] == 0xff && b[11] == 0xff) {
    uint32_t v4 = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) | ((uint32_t)b[14] << 8) | (uint32_t)b[15];
    return ipv4_peer_class(v4);
  }
  /* ::1 loopback */
  for (i = 0; i < 15; i++) {
    if (b[i] != 0)
      break;
  }
  if (i == 15 && b[15] == 1)
    return AUTH_PEER_LOOPBACK;
  /* fe80::/10 link-local */
  if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80)
    return AUTH_PEER_PRIVATE;
  /* fc00::/7 unique local addresses (fd00::/8 is the commonly used half). */
  if ((b[0] & 0xfe) == 0xfc)
    return AUTH_PEER_PRIVATE;
  return AUTH_PEER_OTHER;
}

static auth_peer_class_t sockaddr_peer_class(const struct sockaddr_storage *addr, socklen_t addr_len) {
  if (!addr || addr_len == 0)
    return AUTH_PEER_OTHER;
  if (addr->ss_family == AF_INET && addr_len >= sizeof(struct sockaddr_in)) {
    const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;
    return ipv4_peer_class(ntohl(sin->sin_addr.s_addr));
  }
  if (addr->ss_family == AF_INET6 && addr_len >= sizeof(struct sockaddr_in6)) {
    const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)addr;
    return ipv6_peer_class(&sin6->sin6_addr);
  }
  /* AF_UNIX and unknown families must not silently bypass authentication. */
  return AUTH_PEER_OTHER;
}

/* Normalize an IP literal (optionally bracketed or with :port) into out. */
static int normalize_ip_token(const char *text, char *out, size_t out_size) {
  char buf[INET6_ADDRSTRLEN + 1];
  const char *start = text;
  size_t len;
  struct in_addr v4;
  struct in6_addr v6;

  if (!text)
    return 0;
  while (*start == ' ' || *start == '\t')
    start++;
  len = strlen(start);
  while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t'))
    len--;
  if (len == 0 || len >= sizeof(buf))
    return 0;

  if (start[0] == '[') {
    /* [IPv6] or [IPv6]:port */
    const char *end = memchr(start, ']', len);
    if (!end)
      return 0;
    len = (size_t)(end - start - 1);
    start++;
  } else {
    /* Strip :port from an IPv4 address or IPv4-mapped IPv6 form. */
    const char *first_colon = memchr(start, ':', len);
    const char *last_colon = NULL;
    for (size_t i = 0; i < len; i++) {
      if (start[i] == ':')
        last_colon = start + i;
    }
    if (first_colon && first_colon == last_colon) {
      len = (size_t)(first_colon - start);
    }
  }
  if (len == 0 || len >= sizeof(buf))
    return 0;
  memcpy(buf, start, len);
  buf[len] = '\0';
  if (inet_pton(AF_INET, buf, &v4) == 1)
    return inet_ntop(AF_INET, &v4, out, (socklen_t)out_size) != NULL;
  if (inet_pton(AF_INET6, buf, &v6) == 1)
    return inet_ntop(AF_INET6, &v6, out, (socklen_t)out_size) != NULL;
  return 0;
}

/*
 * Only a direct, non-loopback private/LAN TCP peer may skip username/password
 * authentication. Requests carrying X-Forwarded-For come from (or pretend to
 * come from) an intermediary and fail closed; loopback peers are usually
 * local reverse proxies, NAT hairpins, or container port mappings and also
 * fail closed.
 */
static int auth_client_is_lan(connection_t *c) {
  if (!c || !c->http_req)
    return 0;
  if (c->http_req->x_forwarded_for_last[0] != '\0')
    return 0;
  return sockaddr_peer_class(&c->client_addr, c->client_addr_len) == AUTH_PEER_PRIVATE;
}

static auth_rate_entry_t *rate_find(const char *ip, int create) {
  auth_rate_entry_t *oldest = NULL;

  for (int i = 0; i < AUTH_RATE_SLOTS; i++) {
    if (auth_rate_table[i].ip[0] != '\0' && strcmp(auth_rate_table[i].ip, ip) == 0)
      return &auth_rate_table[i];
    if (auth_rate_table[i].ip[0] == '\0') {
      if (create) {
        snprintf(auth_rate_table[i].ip, sizeof(auth_rate_table[i].ip), "%s", ip);
        return &auth_rate_table[i];
      }
    } else if (!oldest || auth_rate_table[i].last_seen_ms < oldest->last_seen_ms) {
      oldest = &auth_rate_table[i];
    }
  }
  if (create && oldest) {
    memset(oldest, 0, sizeof(*oldest));
    snprintf(oldest->ip, sizeof(oldest->ip), "%s", ip);
    return oldest;
  }
  return NULL;
}

static int rate_block_remaining_sec(const char *ip) {
  auth_rate_entry_t *slot = rate_find(ip, 0);
  int64_t now = get_time_ms();

  if (!slot)
    return 0;
  if (slot->blocked_until_ms > now)
    return (int)((slot->blocked_until_ms - now + 999) / 1000);
  if (slot->blocked_until_ms != 0) {
    memset(slot, 0, sizeof(*slot));
    return 0;
  }
  if (slot->window_start_ms != 0 && now - slot->window_start_ms >= AUTH_FAIL_WINDOW_MS) {
    slot->failures = 0;
    slot->window_start_ms = 0;
  }
  return 0;
}

static void rate_record_failure(const char *ip) {
  auth_rate_entry_t *slot = rate_find(ip, 1);
  int64_t now = get_time_ms();

  if (!slot)
    return;
  if (slot->window_start_ms == 0 || now - slot->window_start_ms >= AUTH_FAIL_WINDOW_MS) {
    slot->window_start_ms = now;
    slot->failures = 0;
  }
  slot->last_seen_ms = now;
  slot->failures++;
  if (slot->failures >= AUTH_MAX_FAILURES) {
    slot->blocked_until_ms = now + AUTH_LOCKOUT_MS;
    slot->window_start_ms = 0;
    slot->failures = 0;
  }
}

static void rate_reset(const char *ip) {
  auth_rate_entry_t *slot = rate_find(ip, 0);
  if (slot)
    memset(slot, 0, sizeof(*slot));
}

typedef enum { AUTH_RESULT_OK = 0, AUTH_RESULT_BAD, AUTH_RESULT_LOCKED } auth_result_t;

static auth_result_t authenticate_credentials(connection_t *c, const char *username, const char *password,
                                              int *retry_after) {
  char ip[AUTH_RATE_IP_MAX];
  int wait;

  auth_client_ip(c, ip, sizeof(ip));
  wait = rate_block_remaining_sec(ip);
  if (wait > 0) {
    *retry_after = wait;
    return AUTH_RESULT_LOCKED;
  }
  if (verify_password(username, password)) {
    rate_reset(ip);
    return AUTH_RESULT_OK;
  }
  rate_record_failure(ip);
  return AUTH_RESULT_BAD;
}

/* -------------------------------------------------------------------------- */
/* Session cookies                                                            */
/* -------------------------------------------------------------------------- */

static int auth_cookie_get(const char *cookie_header, const char *name, char *out, size_t out_size) {
  size_t name_len = strlen(name);
  const char *p = cookie_header;

  if (!cookie_header || !out || out_size == 0)
    return -1;
  while (*p) {
    while (*p == ' ' || *p == '\t')
      p++;
    if (strncasecmp(p, name, name_len) == 0 && p[name_len] == '=') {
      const char *v = p + name_len + 1;
      const char *e = strchr(v, ';');
      size_t len = e ? (size_t)(e - v) : strlen(v);
      while (len > 0 && (v[len - 1] == ' ' || v[len - 1] == '\t'))
        len--;
      if (len >= out_size)
        return -1;
      memcpy(out, v, len);
      out[len] = '\0';
      return 0;
    }
    while (*p && *p != ';')
      p++;
    if (*p == ';')
      p++;
  }
  return -1;
}

static int create_session_token(char *out, size_t out_size, const char *username, const char *pwhash) {
  int64_t expires = get_realtime_ms() / 1000 + config.auth_session_timeout;
  char message[512];
  uint8_t mac[32];
  char mac_hex[65];
  int msg_len;
  int written;

  if (!auth_hmac_key_ready)
    return -1;
  msg_len = snprintf(message, sizeof(message), "v1.%lld.%s.%s", (long long)expires, username, pwhash);
  if (msg_len < 0 || (size_t)msg_len >= sizeof(message))
    return -1;
  hmac_sha256(auth_hmac_key, sizeof(auth_hmac_key), (const uint8_t *)message, (size_t)msg_len, mac);
  bytes_to_hex(mac, sizeof(mac), mac_hex);
  written = snprintf(out, out_size, "v1.%lld.%s.%s", (long long)expires, username, mac_hex);
  if (written < 0 || (size_t)written >= out_size)
    return -1;
  return 0;
}

static int validate_session_token(const char *token, char *username_out, size_t username_size) {
  const char *p;
  const char *dot;
  const char *user_start;
  const char *last_dot;
  const char *sig;
  char exp_buf[16];
  size_t exp_len;
  size_t user_len;
  char *endptr = NULL;
  long long expires;
  const char *pwhash;
  char message[512];
  uint8_t mac[32];
  char mac_hex[65];
  int msg_len;

  if (!auth_hmac_key_ready || !token || strncmp(token, "v1.", 3) != 0)
    return 0;
  p = token + 3;
  dot = strchr(p, '.');
  if (!dot || dot == p)
    return 0;
  exp_len = (size_t)(dot - p);
  if (exp_len >= sizeof(exp_buf))
    return 0;
  memcpy(exp_buf, p, exp_len);
  exp_buf[exp_len] = '\0';
  for (size_t i = 0; i < exp_len; i++) {
    if (!isdigit((unsigned char)exp_buf[i]))
      return 0;
  }
  errno = 0;
  expires = strtoll(exp_buf, &endptr, 10);
  if (errno != 0 || !endptr || *endptr != '\0')
    return 0;
  if (expires <= get_realtime_ms() / 1000)
    return 0;

  user_start = dot + 1;
  last_dot = strrchr(user_start, '.');
  if (!last_dot || last_dot == user_start)
    return 0;
  user_len = (size_t)(last_dot - user_start);
  if (!username_is_valid(user_start, user_len))
    return 0;
  sig = last_dot + 1;
  if (strlen(sig) != 64)
    return 0;

  char username[AUTH_USERNAME_MAX + 1];
  memcpy(username, user_start, user_len);
  username[user_len] = '\0';
  pwhash = find_user_hash(username);
  if (!pwhash) {
    /* Burn the same HMAC work as an existing user to avoid timing-based user enumeration. */
    uint8_t dummy_mac[32];
    int dummy_len = snprintf(message, sizeof(message), "v1.%lld.%s.$6$r2pDummySalt$", expires, username);
    if (dummy_len > 0 && (size_t)dummy_len < sizeof(message))
      hmac_sha256(auth_hmac_key, sizeof(auth_hmac_key), (const uint8_t *)message, (size_t)dummy_len, dummy_mac);
    return 0;
  }

  msg_len = snprintf(message, sizeof(message), "v1.%lld.%s.%s", expires, username, pwhash);
  if (msg_len < 0 || (size_t)msg_len >= sizeof(message))
    return 0;
  hmac_sha256(auth_hmac_key, sizeof(auth_hmac_key), (const uint8_t *)message, (size_t)msg_len, mac);
  bytes_to_hex(mac, sizeof(mac), mac_hex);
  if (!constant_time_equal(mac_hex, sig, 64))
    return 0;
  if (username_out && username_size > 0)
    snprintf(username_out, username_size, "%s", username);
  return 1;
}

static void append_session_cookie(char *buf, size_t buf_size, connection_t *c, const char *value, int max_age) {
  const char *path = app_prefix()[0] ? app_prefix() : "/";
  const char *secure = "";
  if (c && c->http_req && strcasecmp(c->http_req->x_forwarded_proto, "https") == 0)
    secure = "; Secure";
  snprintf(buf, buf_size,
           "Set-Cookie: " AUTH_COOKIE_NAME "=%s; Path=%s; Max-Age=%d; HttpOnly; SameSite=Lax%s\r\n", value, path,
           max_age, secure);
}

/* -------------------------------------------------------------------------- */
/* HTTP response helpers                                                      */
/* -------------------------------------------------------------------------- */

static int request_is_head(connection_t *c) {
  return c && c->http_req && strcasecmp(c->http_req->method, "HEAD") == 0;
}

static void send_auth_body(connection_t *c, http_status_t status, const char *content_type, const char *extra_headers,
                           const char *body, size_t body_len) {
  send_http_headers(c, status, content_type, extra_headers);
  if (request_is_head(c))
    body_len = 0;
  connection_queue_output_and_flush(c, body_len ? (const uint8_t *)body : NULL, body_len);
}

static void send_basic_challenge(connection_t *c) {
  static const char body[] = "<!doctype html><title>401</title>Unauthorized";
  send_auth_body(c, STATUS_401, "text/html; charset=utf-8",
                 "WWW-Authenticate: Basic realm=\"rtp2httpd\", charset=\"UTF-8\"\r\n", body, sizeof(body) - 1);
}

static void send_redirect(connection_t *c, const char *location, const char *cookie_header) {
  char extra[2304];
  snprintf(extra, sizeof(extra), "Location: %s\r\nContent-Length: 0\r\nCache-Control: no-store\r\n%s",
           location ? location : "/", cookie_header ? cookie_header : "");
  send_http_headers(c, STATUS_302, NULL, extra);
  connection_queue_output_and_flush(c, NULL, 0);
}

static int next_path_is_safe(const char *next) {
  size_t len;

  if (!next || next[0] != '/')
    return 0;
  if (next[1] == '/' || next[1] == '\\')
    return 0;
  len = strlen(next);
  if (len > AUTH_NEXT_MAX)
    return 0;
  for (size_t i = 0; i < len; i++) {
    unsigned char ch = (unsigned char)next[i];
    if (ch < 0x20 || ch == 0x7f || ch == '\\')
      return 0;
  }
  return 1;
}

static void default_next_path(char *out, size_t out_size) {
  const char *status_path =
      (config.status_page_path && config.status_page_path[0]) ? config.status_page_path : "/status";
  snprintf(out, out_size, "%s%s", app_prefix(), status_path);
}

static void send_login_redirect(connection_t *c, const char *public_url) {
  char login_path[HTTP_URL_BUFFER_SIZE];
  char location[HTTP_URL_BUFFER_SIZE];
  char *encoded = NULL;

  snprintf(login_path, sizeof(login_path), "%s/login", app_prefix());
  snprintf(location, sizeof(location), "%s", login_path);
  if (public_url && public_url[0] && strlen(public_url) <= AUTH_NEXT_MAX) {
    encoded = http_url_encode(public_url);
    if (encoded && strlen(login_path) + strlen(encoded) + 64 <= AUTH_REDIRECT_BUDGET)
      snprintf(location, sizeof(location), "%s?next=%s", login_path, encoded);
  }
  free(encoded);
  send_redirect(c, location, NULL);
}

/* -------------------------------------------------------------------------- */
/* Route classification                                                       */
/* -------------------------------------------------------------------------- */

static int path_equals(const char *service_path, size_t path_len, const char *route) {
  size_t len = strlen(route);
  return len == path_len && strncmp(service_path, route, path_len) == 0;
}

static int path_has_prefix(const char *service_path, size_t path_len, const char *prefix) {
  size_t len = strlen(prefix);
  return path_len >= len && strncmp(service_path, prefix, len) == 0;
}

static int is_status_route(const char *service_path, size_t path_len) {
  const char *status_route = config.status_page_route ? config.status_page_route : "status";
  char sse_route[HTTP_URL_BUFFER_SIZE];
  char api_prefix[HTTP_URL_BUFFER_SIZE];

  if (path_equals(service_path, path_len, "status.webmanifest"))
    return 1;
  if (status_route[0]) {
    snprintf(sse_route, sizeof(sse_route), "%s/sse", status_route);
    snprintf(api_prefix, sizeof(api_prefix), "%s/api/", status_route);
    if (path_equals(service_path, path_len, status_route) || path_equals(service_path, path_len, sse_route) ||
        path_has_prefix(service_path, path_len, api_prefix))
      return 1;
  } else {
    if (path_len == 0 || path_equals(service_path, path_len, "sse") || path_has_prefix(service_path, path_len, "api/"))
      return 1;
  }
  return 0;
}

static int is_player_route(const char *service_path, size_t path_len) {
  const char *player_route = config.player_page_route ? config.player_page_route : "player";

  if (path_equals(service_path, path_len, "player.webmanifest") || path_equals(service_path, path_len, "player.html"))
    return 1;
#if ENABLE_WEB_PLAYER
  if (path_equals(service_path, path_len, player_route))
    return 1;
#endif
  (void)player_route;
  return 0;
}

unsigned int auth_scope_for_path(const char *service_path, size_t path_len) {
  if (path_has_prefix(service_path, path_len, "assets/"))
    return AUTH_SCOPE_STATIC;
  if (is_status_route(service_path, path_len))
    return AUTH_SCOPE_STATUS;
  if (is_player_route(service_path, path_len))
    return AUTH_SCOPE_PLAYER;
  if (path_equals(service_path, path_len, "playlist.m3u"))
    return AUTH_SCOPE_PLAYLIST;
  if (path_equals(service_path, path_len, "epg.xml") || path_equals(service_path, path_len, "epg.xml.gz"))
    return AUTH_SCOPE_EPG;
  return AUTH_SCOPE_STREAM;
}

static int is_html_page(const char *service_path, size_t path_len) {
  const char *status_route = config.status_page_route ? config.status_page_route : "status";
  const char *player_route = config.player_page_route ? config.player_page_route : "player";

  if (status_route[0] == '\0') {
    if (path_len == 0)
      return 1;
  } else if (path_equals(service_path, path_len, status_route)) {
    return 1;
  }
#if ENABLE_WEB_PLAYER
  if (path_equals(service_path, path_len, player_route))
    return 1;
#else
  (void)player_route;
#endif
  return 0;
}

static int accept_prefers_html(connection_t *c) {
  const char *accept;
  size_t needle_len = strlen("text/html");

  if (!c || !c->http_req)
    return 0;
  accept = c->http_req->accept;
  for (const char *p = accept; *p; p++) {
    if (strncasecmp(p, "text/html", needle_len) == 0)
      return 1;
  }
  return 0;
}

/* -------------------------------------------------------------------------- */
/* Basic auth                                                                 */
/* -------------------------------------------------------------------------- */

static int base64_decode(const char *in, uint8_t *out, size_t out_size) {
  int val = 0;
  int bits = 0;
  size_t out_len = 0;

  for (const char *p = in; *p; p++) {
    unsigned char ch = (unsigned char)*p;
    int v;
    if (ch == '=')
      break;
    if (ch >= 'A' && ch <= 'Z')
      v = ch - 'A';
    else if (ch >= 'a' && ch <= 'z')
      v = ch - 'a' + 26;
    else if (ch >= '0' && ch <= '9')
      v = ch - '0' + 52;
    else if (ch == '+')
      v = 62;
    else if (ch == '/')
      v = 63;
    else
      return -1;
    val = (val << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (out_len >= out_size)
        return -1;
      out[out_len++] = (uint8_t)((val >> bits) & 0xff);
      val &= (1 << bits) - 1;
    }
  }
  return (int)out_len;
}

static int parse_basic_authorization(const char *header, char *username, size_t username_size, char *password,
                                     size_t password_size) {
  uint8_t decoded[384];
  const uint8_t *colon;
  int len;
  size_t user_len;
  size_t pass_len;

  if (!header || strncasecmp(header, "Basic", 5) != 0 || (header[5] != ' ' && header[5] != '\t'))
    return -1;
  while (header[5] == ' ' || header[5] == '\t')
    header++;
  /* After skipping whitespace, header[5] is the first base64 character. */
  len = base64_decode(header + 5, decoded, sizeof(decoded));
  if (len <= 0)
    return -1;
  if (memchr(decoded, '\0', (size_t)len))
    return -1;
  colon = memchr(decoded, ':', (size_t)len);
  if (!colon)
    return -1;
  user_len = (size_t)(colon - decoded);
  pass_len = (size_t)len - user_len - 1;
  if (user_len >= username_size || pass_len >= password_size)
    return -1;
  memcpy(username, decoded, user_len);
  username[user_len] = '\0';
  memcpy(password, colon + 1, pass_len);
  password[pass_len] = '\0';
  return 0;
}

/* -------------------------------------------------------------------------- */
/* Request gate                                                               */
/* -------------------------------------------------------------------------- */

int auth_request_gate(connection_t *c, const char *public_url, const char *service_path, size_t path_len,
                      int token_required_here) {
  char cookie[AUTH_COOKIE_VALUE_MAX];
  char username[AUTH_USERNAME_MAX + 1];
  char basic_user[64];
  char basic_pass[256];
  int retry_after = 0;
  auth_result_t result;

  /* 1. Existing session cookie. */
  if (auth_cookie_get(c->http_req->cookie, AUTH_COOKIE_NAME, cookie, sizeof(cookie)) == 0 &&
      validate_session_token(cookie, username, sizeof(username))) {
    logger(LOG_DEBUG, "Request authenticated by session cookie (user: %s)", username);
    return 1;
  }

  /* 2. Direct private/LAN peers skip username/password verification. */
  if (config.auth_skip_private && auth_client_is_lan(c)) {
    char client_ip[AUTH_RATE_IP_MAX];
    auth_client_ip(c, client_ip, sizeof(client_ip));
    logger(LOG_DEBUG, "Private/LAN client %s skips username/password authentication", client_ip);
    /* r2h-token stays mandatory: valid Basic credentials may still substitute
     * it, otherwise return 2 so the caller answers with the token challenge
     * instead of prompting for a password. Failures here are not counted. */
    if (token_required_here && c->http_req->authorization[0] &&
        parse_basic_authorization(c->http_req->authorization, basic_user, sizeof(basic_user), basic_pass,
                                  sizeof(basic_pass)) == 0 &&
        verify_password(basic_user, basic_pass)) {
      logger(LOG_DEBUG, "Private/LAN client authenticated by HTTP Basic (user: %s)", basic_user);
      return 1;
    }
    return 2;
  }

  /* 3. HTTP Basic credentials (always accepted in both modes). */
  if (c->http_req->authorization[0] &&
      parse_basic_authorization(c->http_req->authorization, basic_user, sizeof(basic_user), basic_pass,
                                sizeof(basic_pass)) == 0) {
    result = authenticate_credentials(c, basic_user, basic_pass, &retry_after);
    if (result == AUTH_RESULT_OK) {
      logger(LOG_DEBUG, "Request authenticated by HTTP Basic (user: %s)", basic_user);
      return 1;
    }
    if (result == AUTH_RESULT_LOCKED) {
      logger(LOG_WARN, "Authentication locked for client after repeated failures (retry after %d sec)", retry_after);
      http_send_429(c, retry_after);
      return 0;
    }
    logger(LOG_WARN, "HTTP Basic authentication failed for user: %s", basic_user[0] ? basic_user : "(empty)");
  }

  /* 4. Unauthenticated. */
  if (config.auth_mode == AUTH_MODE_SESSION) {
    int is_get = strcasecmp(c->http_req->method, "GET") == 0 || strcasecmp(c->http_req->method, "HEAD") == 0;
    if (is_get && (is_html_page(service_path, path_len) || accept_prefers_html(c))) {
      send_login_redirect(c, public_url);
      return 0;
    }
  }
  send_basic_challenge(c);
  return 0;
}

/* -------------------------------------------------------------------------- */
/* Login / logout                                                             */
/* -------------------------------------------------------------------------- */

static const char LOGIN_PAGE_FMT[] =
    "<!doctype html>\n"
    "<html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>rtp2httpd - Sign in</title><style>"
    "*{box-sizing:border-box}"
    "body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;"
    "background:#090b1a;color:#e5e7eb;font-family:system-ui,-apple-system,Segoe UI,sans-serif}"
    "main{width:20rem;max-width:90vw;padding:1.5rem;border:1px solid #2b3040;border-radius:.75rem;background:#11152a}"
    "h1{margin:0 0 .25rem;font-size:1.4rem}.sub{margin:0 0 1.25rem;color:#9ca3af;font-size:.9rem}"
    "label{display:block;margin-bottom:.9rem;font-size:.85rem;color:#cbd5e1}"
    "input[type=text],input[type=password]{display:block;width:17rem;max-width:17rem;margin-top:.35rem;"
    "padding:.55rem .65rem;border:1px solid #374151;border-radius:.4rem;background:#0b0f1f;color:#f9fafb}"
    "button{width:17rem;max-width:17rem;padding:.6rem;border:0;border-radius:.4rem;background:#2563eb;"
    "color:#fff;font-weight:600;cursor:pointer}"
    ".err{padding:.55rem .7rem;margin:0 0 1rem;border-radius:.4rem;background:#451a1a;color:#fca5a5;font-size:.85rem}"
    "</style></head><body><main><h1>rtp2httpd</h1><p class=\"sub\">Sign in to continue</p>"
    "%s"
    "<form method=\"post\" action=\"%s\">"
    "<input type=\"hidden\" name=\"next\" value=\"%s\">"
    "<label>Username<input type=\"text\" name=\"username\" autocomplete=\"username\" maxlength=\"31\" required autofocus></label>"
    "<label>Password<input type=\"password\" name=\"password\" autocomplete=\"current-password\" required></label>"
    "<button type=\"submit\">Sign in</button>"
    "</form></main></body></html>\n";

static void render_login_page(connection_t *c, http_status_t status, const char *next, const char *error) {
  char action_plain[HTTP_URL_BUFFER_SIZE];
  char error_html[256];
  char content_length[96];
  char *action = NULL;
  char *next_escaped = NULL;
  char *page = NULL;
  size_t capacity;
  int written;

  snprintf(action_plain, sizeof(action_plain), "%s/login", app_prefix());
  action = html_escape_alloc(action_plain);
  next_escaped = html_escape_alloc(next ? next : "");
  if (!action || !next_escaped) {
    free(action);
    free(next_escaped);
    http_send_500(c);
    return;
  }
  if (error && error[0])
    snprintf(error_html, sizeof(error_html), "<p class=\"err\">%s</p>\n", error);
  else
    error_html[0] = '\0';

  capacity = sizeof(LOGIN_PAGE_FMT) + strlen(error_html) + strlen(action) + strlen(next_escaped) + 16;
  page = malloc(capacity);
  if (!page) {
    free(action);
    free(next_escaped);
    http_send_500(c);
    return;
  }
  written = snprintf(page, capacity, LOGIN_PAGE_FMT, error_html, action, next_escaped);
  free(action);
  free(next_escaped);
  if (written < 0 || (size_t)written >= capacity) {
    free(page);
    http_send_500(c);
    return;
  }
  snprintf(content_length, sizeof(content_length), "Content-Length: %d\r\nCache-Control: no-store\r\n", written);
  send_auth_body(c, status, "text/html; charset=utf-8", content_length, page, (size_t)written);
  free(page);
}

/* Decode one application/x-www-form-urlencoded field into out. */
static int form_get_field(const char *body, size_t body_len, const char *name, char *out, size_t out_size) {
  size_t name_len = strlen(name);
  size_t pos = 0;
  size_t out_len = 0;

  while (pos < body_len) {
    size_t end = pos;
    while (end < body_len && body[end] != '&')
      end++;
    if (end - pos > name_len && memcmp(body + pos, name, name_len) == 0 && body[pos + name_len] == '=') {
      size_t i = pos + name_len + 1;
      while (i < end) {
        unsigned char ch = (unsigned char)body[i];
        unsigned char decoded;
        if (ch == '+') {
          decoded = ' ';
          i++;
        } else if (ch == '%') {
          if (i + 2 >= end)
            return -1;
          int hi = isxdigit((unsigned char)body[i + 1]) ? (isdigit((unsigned char)body[i + 1])
                                                                ? body[i + 1] - '0'
                                                                : (tolower((unsigned char)body[i + 1]) - 'a' + 10))
                                                         : -1;
          int lo = isxdigit((unsigned char)body[i + 2]) ? (isdigit((unsigned char)body[i + 2])
                                                                ? body[i + 2] - '0'
                                                                : (tolower((unsigned char)body[i + 2]) - 'a' + 10))
                                                         : -1;
          if (hi < 0 || lo < 0)
            return -1;
          decoded = (unsigned char)((hi << 4) | lo);
          i += 3;
        } else {
          decoded = ch;
          i++;
        }
        if (out_len + 1 >= out_size)
          return -1;
        out[out_len++] = (char)decoded;
      }
      out[out_len] = '\0';
      return 0;
    }
    pos = end + 1;
  }
  return -1;
}

int auth_handle_login(connection_t *c, const char *query_string) {
  const char *method = c->http_req->method;
  char next[AUTH_NEXT_MAX + 1];
  char username[64];
  char password[256];
  char token[AUTH_COOKIE_VALUE_MAX];
  char cookie_header[512];
  char location[AUTH_NEXT_MAX + 64];

  next[0] = '\0';
  if (query_string && query_string[0])
    (void)http_parse_query_param(query_string, "next", next, sizeof(next));
  if (!next_path_is_safe(next))
    next[0] = '\0';

  if (strcasecmp(method, "GET") == 0 || strcasecmp(method, "HEAD") == 0) {
    render_login_page(c, STATUS_200, next, NULL);
    return 0;
  }
  if (strcasecmp(method, "POST") != 0) {
    http_send_400(c);
    return 0;
  }
  if (!c->http_req->body || c->http_req->body_len == 0 || c->http_req->body_len > 4096) {
    http_send_400(c);
    return 0;
  }
  if (form_get_field(c->http_req->body, c->http_req->body_len, "next", next, sizeof(next)) != 0 ||
      !next_path_is_safe(next))
    next[0] = '\0';
  if (form_get_field(c->http_req->body, c->http_req->body_len, "username", username, sizeof(username)) != 0 ||
      form_get_field(c->http_req->body, c->http_req->body_len, "password", password, sizeof(password)) != 0 ||
      username[0] == '\0' || password[0] == '\0') {
    render_login_page(c, STATUS_401, next, "Enter your username and password.");
    return 0;
  }

  int retry_after = 0;
  auth_result_t result = authenticate_credentials(c, username, password, &retry_after);
  if (result == AUTH_RESULT_LOCKED) {
    logger(LOG_WARN, "Login locked for client after repeated failures (retry after %d sec)", retry_after);
    http_send_429(c, retry_after);
    return 0;
  }
  if (result == AUTH_RESULT_BAD) {
    logger(LOG_WARN, "Login failed for user: %s", username);
    render_login_page(c, STATUS_401, next, "Invalid username or password.");
    return 0;
  }

  const char *pwhash = find_user_hash(username);
  if (!pwhash || create_session_token(token, sizeof(token), username, pwhash) != 0) {
    logger(LOG_ERROR, "Failed to create session token for user %s", username);
    http_send_500(c);
    return 0;
  }
  append_session_cookie(cookie_header, sizeof(cookie_header), c, token, config.auth_session_timeout);
  if (next[0] == '\0')
    default_next_path(next, sizeof(next));
  snprintf(location, sizeof(location), "%s", next);
  logger(LOG_INFO, "Login succeeded for user: %s", username);
  send_redirect(c, location, cookie_header);
  return 0;
}

int auth_handle_logout(connection_t *c) {
  char cookie_header[256];
  char location[HTTP_URL_BUFFER_SIZE];

  append_session_cookie(cookie_header, sizeof(cookie_header), c, "", 0);
  snprintf(location, sizeof(location), "%s/login", app_prefix());
  logger(LOG_INFO, "Session logout requested");
  send_redirect(c, location, cookie_header);
  return 0;
}

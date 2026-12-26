/**
 * STUN (Session Traversal Utilities for NAT) client implementation
 * RFC 5389 compliant for NAT traversal in RTSP UDP transport
 */

#include "stun.h"
#include "configuration.h"
#include "utils.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* STUN protocol constants (RFC 5389) */
#define STUN_MSG_BINDING_REQUEST 0x0001
#define STUN_MSG_BINDING_SUCCESS 0x0101
#define STUN_ATTR_MAPPED_ADDR 0x0001
#define STUN_ATTR_XOR_MAPPED_ADDR 0x0020
#define STUN_MAGIC_COOKIE 0x2112A442
#define STUN_HEADER_SIZE 20

/* STUN address family */
#define STUN_ADDR_FAMILY_IPV4 0x01
#define STUN_ADDR_FAMILY_IPV6 0x02

/**
 * Generate random transaction ID
 */
static void stun_gen_transaction_id(unsigned char tid[STUN_TRANSACTION_ID_SIZE]) {
  static int seeded = 0;
  if (!seeded) {
    srand((unsigned)(time(NULL) ^ getpid()));
    seeded = 1;
  }
  for (int i = 0; i < STUN_TRANSACTION_ID_SIZE; i++) {
    tid[i] = rand() & 0xFF;
  }
}

/* Remember the first server address the socket can reach. Takes ownership of
 * results. */
static int stun_set_server(stun_state_t *state, struct addrinfo *results, int family) {
  const struct addrinfo *addr = resolver_find_family(results, family);

  if (addr) {
    memcpy(&state->server_addr, addr->ai_addr, addr->ai_addrlen);
    state->server_addr_len = addr->ai_addrlen;
  } else {
    logger(LOG_WARN, "STUN: Server has no %s address", family == AF_INET6 ? "IPv6" : "IPv4");
  }
  freeaddrinfo(results);
  return addr ? 0 : -1;
}

static int stun_send_request(stun_state_t *state, int socket_fd) {
  uint8_t request[STUN_HEADER_SIZE];
  ssize_t sent;

  /* Generate transaction ID */
  stun_gen_transaction_id(state->transaction_id);

  /* Build STUN Binding Request (20 bytes) */
  memset(request, 0, sizeof(request));

  /* Message Type: Binding Request (0x0001) */
  request[0] = (STUN_MSG_BINDING_REQUEST >> 8) & 0xFF;
  request[1] = STUN_MSG_BINDING_REQUEST & 0xFF;

  /* Message Length: 0 (no attributes in request) */
  request[2] = 0;
  request[3] = 0;

  /* Magic Cookie: 0x2112A442 */
  request[4] = (STUN_MAGIC_COOKIE >> 24) & 0xFF;
  request[5] = (STUN_MAGIC_COOKIE >> 16) & 0xFF;
  request[6] = (STUN_MAGIC_COOKIE >> 8) & 0xFF;
  request[7] = STUN_MAGIC_COOKIE & 0xFF;

  /* Transaction ID (12 bytes) */
  memcpy(request + 8, state->transaction_id, STUN_TRANSACTION_ID_SIZE);

  /* Send request */
  sent = sendto(socket_fd, request, sizeof(request), 0, (const struct sockaddr *)&state->server_addr,
                state->server_addr_len);

  if (sent != sizeof(request)) {
    logger(LOG_WARN, "STUN: Failed to send request: %s", strerror(errno));
    return -1;
  }

  state->in_progress = 1;
  state->request_time_ms = get_time_ms();

  logger(LOG_DEBUG, "STUN: Sent Binding Request (attempt %d/%d)", state->retry_count + 1, STUN_MAX_RETRIES + 1);

  return 0;
}

int stun_start(stun_state_t *state, int socket_fd, int family, int epoll_fd, struct connection_s *conn) {
  char host[256];
  int port = STUN_DEFAULT_PORT;
  struct addrinfo *results;
  int result;

  stun_reset(state);

  if (parse_host_port(config.rtsp_stun_server, host, sizeof(host), &port) < 0) {
    logger(LOG_WARN, "STUN: Failed to parse server address: %s", config.rtsp_stun_server);
    return -1;
  }

  result = resolver_start(&state->resolver, host, port, SOCK_DGRAM, epoll_fd, conn, &results);
  if (result < 0)
    return -1;
  if (result > 0)
    return stun_set_server(state, results, family) < 0 ? -1 : stun_send_request(state, socket_fd);

  state->in_progress = 1;
  state->request_time_ms = get_time_ms();
  return 0;
}

int stun_handle_resolved(stun_state_t *state, int socket_fd, int family) {
  struct addrinfo *results;
  int result = resolver_finish(&state->resolver, &results);

  if (result == 0)
    return 0;
  if (result > 0 && stun_set_server(state, results, family) == 0 && stun_send_request(state, socket_fd) == 0)
    return 0;

  logger(LOG_WARN, "STUN: Server unavailable, using local port");
  state->in_progress = 0;
  state->completed = 1;
  return 1;
}

void stun_reset(stun_state_t *state) {
  resolver_cancel(&state->resolver);
  memset(state, 0, sizeof(*state));
}

int stun_parse_response(stun_state_t *state, const uint8_t *data, size_t len) {
  uint16_t msg_type, msg_len;
  uint32_t magic;
  size_t offset;

  if (!state || !data || len < STUN_HEADER_SIZE) {
    return -1;
  }
  /* Nothing has been asked yet, so there is no transaction ID to match */
  if (state->server_addr_len == 0)
    return -1;

  /* Parse header */
  msg_type = ((uint16_t)data[0] << 8) | data[1];
  msg_len = ((uint16_t)data[2] << 8) | data[3];
  magic = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16) | ((uint32_t)data[6] << 8) | data[7];

  /* Validate message type */
  if (msg_type != STUN_MSG_BINDING_SUCCESS) {
    logger(LOG_DEBUG, "STUN: Not a Binding Success response: 0x%04x", msg_type);
    return -1;
  }

  /* Validate magic cookie */
  if (magic != STUN_MAGIC_COOKIE) {
    logger(LOG_DEBUG, "STUN: Invalid magic cookie: 0x%08x", magic);
    return -1;
  }

  /* Validate transaction ID */
  if (memcmp(data + 8, state->transaction_id, STUN_TRANSACTION_ID_SIZE) != 0) {
    logger(LOG_DEBUG, "STUN: Transaction ID mismatch");
    return -1;
  }

  /* Parse attributes */
  offset = STUN_HEADER_SIZE;
  while (offset + 4 <= (size_t)(STUN_HEADER_SIZE + msg_len) && offset + 4 <= len) {
    uint16_t attr_type = ((uint16_t)data[offset] << 8) | data[offset + 1];
    uint16_t attr_len = ((uint16_t)data[offset + 2] << 8) | data[offset + 3];
    size_t val_off = offset + 4;

    if (val_off + attr_len > len) {
      break;
    }

    /* XOR-MAPPED-ADDRESS (preferred) */
    if (attr_type == STUN_ATTR_XOR_MAPPED_ADDR && attr_len >= 8) {
      uint8_t family = data[val_off + 1];
      uint16_t xport = ((uint16_t)data[val_off + 2] << 8) | data[val_off + 3];
      uint16_t port = xport ^ (STUN_MAGIC_COOKIE >> 16);

      if (family == STUN_ADDR_FAMILY_IPV4) {
        uint32_t xaddr = ((uint32_t)data[val_off + 4] << 24) | ((uint32_t)data[val_off + 5] << 16) |
                         ((uint32_t)data[val_off + 6] << 8) | data[val_off + 7];
        uint32_t addr = xaddr ^ STUN_MAGIC_COOKIE;

        /* Log the mapped address */
        struct in_addr ina;
        ina.s_addr = htonl(addr);
        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &ina, ip_str, sizeof(ip_str));

        state->mapped_rtp_port = port;
        state->mapped_ip4 = ina;
        state->in_progress = 0;
        state->completed = 1;

        logger(LOG_INFO, "STUN: Discovered mapped address %s:%d", ip_str, port);
        return 0;
      }

      if (family == STUN_ADDR_FAMILY_IPV6 && attr_len >= 20) {
        /* IPv6: address is XORed with magic cookie || transaction ID */
        struct in6_addr in6;
        uint8_t xor_key[16];
        xor_key[0] = (STUN_MAGIC_COOKIE >> 24) & 0xFF;
        xor_key[1] = (STUN_MAGIC_COOKIE >> 16) & 0xFF;
        xor_key[2] = (STUN_MAGIC_COOKIE >> 8) & 0xFF;
        xor_key[3] = STUN_MAGIC_COOKIE & 0xFF;
        memcpy(xor_key + 4, state->transaction_id, STUN_TRANSACTION_ID_SIZE);
        for (int i = 0; i < 16; i++) {
          in6.s6_addr[i] = data[val_off + 4 + i] ^ xor_key[i];
        }

        state->mapped_rtp_port = port;
        state->in_progress = 0;
        state->completed = 1;

        char ip_str[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &in6, ip_str, sizeof(ip_str));

        logger(LOG_INFO, "STUN: Discovered mapped address [%s]:%d", ip_str, port);
        return 0;
      }
    }

    /* MAPPED-ADDRESS (fallback for older servers) */
    if (attr_type == STUN_ATTR_MAPPED_ADDR && attr_len >= 8) {
      uint8_t family = data[val_off + 1];
      if (family == STUN_ADDR_FAMILY_IPV4 || (family == STUN_ADDR_FAMILY_IPV6 && attr_len >= 20)) {
        uint16_t port = ((uint16_t)data[val_off + 2] << 8) | data[val_off + 3];

        state->mapped_rtp_port = port;
        if (family == STUN_ADDR_FAMILY_IPV4) {
          /* MAPPED-ADDRESS carries the address unobfuscated */
          memcpy(&state->mapped_ip4.s_addr, data + val_off + 4, 4);
        }
        state->in_progress = 0;
        state->completed = 1;

        logger(LOG_INFO, "STUN: Discovered mapped port %d (MAPPED-ADDRESS)", port);
        return 0;
      }
    }

    /* Advance to next attribute (4-byte aligned) */
    size_t advance = 4 + attr_len;
    if (attr_len % 4) {
      advance += (4 - (attr_len % 4));
    }
    offset += advance;
  }

  logger(LOG_DEBUG, "STUN: No valid mapped address in response");
  return -1;
}

int stun_check_timeout(stun_state_t *state, int socket_fd) {
  int64_t now;
  int64_t elapsed;

  if (!state || !state->in_progress) {
    return 0;
  }

  now = get_time_ms();
  elapsed = now - state->request_time_ms;

  if (elapsed >= STUN_TIMEOUT_MS) {
    state->retry_count++;

    if (state->retry_count > STUN_MAX_RETRIES) {
      /* Give up, proceed without STUN */
      logger(LOG_WARN, "STUN: Timeout after %d attempts, using local port", state->retry_count);
      resolver_cancel(&state->resolver);
      state->in_progress = 0;
      state->completed = 1;
      return 1;
    }

    if (state->server_addr_len == 0) {
      /* Still looking up the server */
      state->request_time_ms = now;
      return 0;
    }

    /* Retry */
    logger(LOG_DEBUG, "STUN: Timeout, retrying (attempt %d/%d)", state->retry_count + 1, STUN_MAX_RETRIES + 1);

    stun_send_request(state, socket_fd);
  }

  return 0;
}

uint16_t stun_get_mapped_port(const stun_state_t *state) {
  if (!state) {
    return 0;
  }
  return state->mapped_rtp_port;
}

struct in_addr stun_get_mapped_ipv4(const stun_state_t *state) {
  struct in_addr none;

  if (state)
    return state->mapped_ip4;
  none.s_addr = INADDR_ANY;
  return none;
}

int stun_is_stun_packet(const uint8_t *data, size_t len) {
  if (!data || len < 20) {
    return 0;
  }
  /* STUN messages have first two bits as 00 */
  return (data[0] & 0xC0) == 0x00;
}

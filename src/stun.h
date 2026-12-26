/**
 * STUN (Session Traversal Utilities for NAT) client implementation
 * RFC 5389 compliant for NAT traversal in RTSP UDP transport
 */

#ifndef __STUN_H__
#define __STUN_H__

#include "resolver.h"
#include <netinet/in.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>

/* STUN protocol constants */
#define STUN_DEFAULT_PORT 3478
#define STUN_TIMEOUT_MS 1000
#define STUN_MAX_RETRIES 2
#define STUN_TRANSACTION_ID_SIZE 12

/**
 * STUN state structure for tracking NAT traversal
 * Embedded in rtsp_session_t for per-session STUN handling
 */
typedef struct {
  int in_progress;                                        /* Server lookup or request is pending */
  int completed;                                          /* STUN completed (success or failure) */
  resolver_t resolver;                                    /* Server lookup */
  struct sockaddr_storage server_addr;                    /* STUN server */
  socklen_t server_addr_len;                              /* 0 until the server is known */
  int64_t request_time_ms;                                /* Timestamp of the current attempt */
  int retry_count;                                        /* Number of retries attempted */
  uint16_t mapped_rtp_port;                               /* Discovered mapped RTP port (0=none) */
  struct in_addr mapped_ip4;                              /* Discovered mapped IPv4 address (INADDR_ANY=none) */
  unsigned char transaction_id[STUN_TRANSACTION_ID_SIZE]; /* Transaction ID */
} stun_state_t;

/**
 * Start discovering the public mapping of a UDP socket. The configured server
 * may need a lookup first, which counts against the retry budget.
 * @param state STUN state structure
 * @param socket_fd UDP socket to send from (typically RTP socket)
 * @param family Address family of the socket
 * @param epoll_fd Poller for the server lookup
 * @param conn Connection that receives the lookup event
 * @return 0 if discovery is in progress, -1 on error
 */
int stun_start(stun_state_t *state, int socket_fd, int family, int epoll_fd, struct connection_s *conn);

/**
 * Continue once the server has been looked up. Call for events on the
 * descriptor of state->resolver.
 * @return 0 if still in progress, 1 if STUN completed without a mapping
 */
int stun_handle_resolved(stun_state_t *state, int socket_fd, int family);

/** Abandon any discovery and forget the mapping */
void stun_reset(stun_state_t *state);

/**
 * Parse STUN Binding Response and extract mapped address
 * Supports both XOR-MAPPED-ADDRESS (RFC 5389) and MAPPED-ADDRESS (RFC 3489)
 * @param state STUN state structure
 * @param data Received UDP packet data
 * @param len Length of received data
 * @return 0 on success (mapped address extracted), -1 on error/invalid
 */
int stun_parse_response(stun_state_t *state, const uint8_t *data, size_t len);

/**
 * Check if STUN request has timed out and handle retry/abort
 * Should be called periodically while in_progress is true
 * @param state STUN state structure
 * @param socket_fd UDP socket to send from (typically RTP socket)
 * @return Return values:
 *   0: Still in progress (waiting for response or retry sent)
 *   1: STUN completed (timeout after max retries, proceed without mapped port)
 */
int stun_check_timeout(stun_state_t *state, int socket_fd);

/**
 * Get the discovered mapped RTP port
 * @param state STUN state structure
 * @return Mapped port number, or 0 if not discovered
 */
uint16_t stun_get_mapped_port(const stun_state_t *state);

/**
 * Get the discovered mapped IPv4 address
 * @param state STUN state structure
 * @return Mapped IPv4 address, or INADDR_ANY if not discovered (or IPv6)
 */
struct in_addr stun_get_mapped_ipv4(const stun_state_t *state);

/**
 * Check if a UDP packet looks like a STUN response
 * STUN messages have first two bits as 00
 * @param data Packet data
 * @param len Packet length
 * @return 1 if likely STUN, 0 otherwise
 */
int stun_is_stun_packet(const uint8_t *data, size_t len);

#endif /* __STUN_H__ */

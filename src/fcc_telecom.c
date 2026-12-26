#include "fcc_telecom.h"
#include "multicast.h"
#include "service.h"
#include "stream.h"
#include "utils.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Request packet (FMT 2). fcc_client_nport is in network byte order. */
static void build_fcc_request_pk_telecom(uint8_t *pk, struct addrinfo *maddr, uint16_t fcc_client_nport) {
  struct sockaddr_in *maddr_sin = (struct sockaddr_in *)(uintptr_t)maddr->ai_addr;

  fcc_init_rtcp_header(pk, FCC_PK_LEN_REQ_TELECOM, FCC_FMT_TELECOM_REQ, maddr);

  // FCI - Feedback Control Information
  // pk[12-15]: Version 0, Reserved 3 bytes
  memcpy(pk + 16, &fcc_client_nport,
         sizeof(fcc_client_nport)); // FCC client port
  memcpy(pk + 18, &maddr_sin->sin_port,
         sizeof(maddr_sin->sin_port)); // Mcast group port
  memcpy(pk + 20, &maddr_sin->sin_addr.s_addr,
         sizeof(maddr_sin->sin_addr.s_addr)); // Mcast group IP
}

/* Termination packet (FMT 5). seqn is the first multicast sequence, 0 to force a stop. */
static void build_fcc_term_pk_telecom(uint8_t *pk, struct addrinfo *maddr, uint16_t seqn) {
  fcc_init_rtcp_header(pk, FCC_PK_LEN_TERM_TELECOM, FCC_FMT_TELECOM_TERM, maddr);

  // FCI - Feedback Control Information
  pk[12] = seqn ? 0 : 1; // Stop bit, 0 = normal, 1 = force
  // pk[13]: Reserved
  uint16_t seq_be = htons(seqn); // First multicast packet sequence
  memcpy(pk + 14, &seq_be, sizeof(seq_be));
}

static void format_bitrate(uint32_t bps, char *buf, size_t size) {
  if (bps >= 1048576)
    snprintf(buf, size, "%.2f Mbps", bps / 1048576.0);
  else if (bps >= 1024)
    snprintf(buf, size, "%.2f Kbps", bps / 1024.0);
  else
    snprintf(buf, size, "%u bps", bps);
}

int fcc_telecom_initialize_and_request(stream_context_t *ctx) {
  fcc_session_t *fcc = &ctx->fcc;
  uint8_t pk[FCC_PK_LEN_REQ_TELECOM];

  /* Telecom FCC: Send standard request (FMT 2) */
  build_fcc_request_pk_telecom(pk, ctx->service->addr, fcc->fcc_client.sin_port);
  if (sendto_triple(fcc->fcc_sock, pk, sizeof(pk), fcc->fcc_server) < 0) {
    logger(LOG_ERROR, "FCC (Telecom): Unable to send request message: %s", strerror(errno));
    return -1;
  }
  logger(LOG_DEBUG, "FCC (Telecom): Request (FMT 2) sent to server %s:%u", inet_ntoa(fcc->fcc_server->sin_addr),
         ntohs(fcc->fcc_server->sin_port));

  return 0;
}

int fcc_telecom_handle_server_response(stream_context_t *ctx, uint8_t *buf, size_t buf_len) {
  /* Minimum RTCP header: V/P/FMT(1) + PT(1) + Length(2) + SSRC(4) = 8 bytes,
   * but we also need media SSRC at offset 8, so require at least 12 bytes */
  if (buf_len < 12) {
    logger(LOG_WARN, "FCC Telecom: response too short (%zu bytes)", buf_len);
    return 0;
  }

  fcc_session_t *fcc = &ctx->fcc;
  uint8_t fmt = buf[0] & 0x1F;

  /* Check FMT type and dispatch */
  if (fmt == FCC_FMT_TELECOM_SYN) {
    /* FMT 4 - Sync notification (12 bytes is sufficient) */
    return fcc_handle_sync_notification(ctx, 0);
  } else if (fmt == FCC_FMT_TELECOM_RESP) {
    /* FMT 3 - Server Response: needs FCI fields up to offset 35 */
    if (buf_len < 36) {
      logger(LOG_WARN, "FCC Telecom: FMT 3 response too short (%zu bytes, need 36)", buf_len);
      return 0;
    }

    if (fcc->state != FCC_STATE_REQUESTED)
      return 0;

    if (buf[1] != 205) {
      logger(LOG_DEBUG, "FCC (Telecom): Unrecognized payload type: %u", buf[1]);
      return 0;
    }
  } else {
    logger(LOG_DEBUG, "FCC (Telecom): Unrecognized FMT: %u", fmt);
    return 0;
  }

  /* Handle FMT 3 - Telecom Server Response */
  uint8_t result_code = buf[12];
  uint8_t type = buf[13];
  uint16_t new_signal_port_be;
  memcpy(&new_signal_port_be, buf + 14, sizeof(new_signal_port_be));
  uint16_t new_media_port_be;
  memcpy(&new_media_port_be, buf + 16, sizeof(new_media_port_be));
  uint32_t new_fcc_ip_be;
  memcpy(&new_fcc_ip_be, buf + 20, sizeof(new_fcc_ip_be));
  uint32_t valid_time_be;
  memcpy(&valid_time_be, buf + 24, sizeof(valid_time_be));
  uint32_t valid_time = ntohl(valid_time_be);
  uint32_t speed_be;
  memcpy(&speed_be, buf + 28, sizeof(speed_be)); // bitrate in bps
  uint32_t speed = ntohl(speed_be);
  uint32_t speed_after_sync_be;
  memcpy(&speed_after_sync_be, buf + 32,
         sizeof(speed_after_sync_be)); // bitrate in bps
  uint32_t speed_after_sync = ntohl(speed_after_sync_be);

  /* Log response for debugging */
  char speed_str[32];
  char speed_after_sync_str[32];
  format_bitrate(speed, speed_str, sizeof(speed_str));
  format_bitrate(speed_after_sync, speed_after_sync_str, sizeof(speed_after_sync_str));
  logger(LOG_DEBUG,
         "FCC Response: FMT=3, result=%u, signal_port=%u, media_port=%u, "
         "valid_time=%u, speed=%s, speed_after_sync=%s",
         result_code, ntohs(new_signal_port_be), ntohs(new_media_port_be), valid_time, speed_str, speed_after_sync_str);

  if (result_code != 0) {
    logger(LOG_WARN,
           "FCC (Telecom): Server response error code: %u, falling back to "
           "multicast",
           result_code);
    return fcc_fallback_to_multicast(ctx, "Server error");
  }

  /* Update server endpoints if provided */
  int signal_port_changed = 0, media_port_changed = 0;
  uint32_t redirect_ip = new_fcc_ip_be != 0 ? new_fcc_ip_be : fcc->fcc_server->sin_addr.s_addr;
  uint16_t redirect_port = new_signal_port_be != 0 ? new_signal_port_be : fcc->fcc_server->sin_port;

  if (type == 3 && fcc->redirect_count > 0 && redirect_ip == fcc->fcc_server->sin_addr.s_addr &&
      redirect_port == fcc->fcc_server->sin_port) {
    return 0;
  }

  if (new_signal_port_be && new_signal_port_be != fcc->fcc_server->sin_port) {
    fcc->fcc_server->sin_port = new_signal_port_be;
    logger(LOG_DEBUG, "FCC (Telecom): Server provided new signal port: %u", ntohs(fcc->fcc_server->sin_port));
    signal_port_changed = 1;
  }

  if (new_media_port_be && new_media_port_be == fcc->fcc_client.sin_port) {
    /* Some servers echo the request's client port here instead of announcing the port
     * they will send unicast from, so a NAT/firewall pinhole cannot be opened for it. */
    logger(LOG_WARN,
           "FCC (Telecom): Server returned our local port %u as media port and did not announce its unicast "
           "source port; if unicast never arrives, a firewall/NAT is likely dropping it. Allow inbound UDP to "
           "the FCC listen port (see fcc-listen-port-range)",
           ntohs(new_media_port_be));
    new_media_port_be = 0;
  }

  if (new_media_port_be && new_media_port_be != fcc->media_port) {
    fcc->media_port = new_media_port_be;
    logger(LOG_DEBUG, "FCC (Telecom): Server provided new media port: %u", ntohs(fcc->media_port));
    media_port_changed = 1;
  }

  if (new_fcc_ip_be != 0) {
    fcc->verify_server_ip = true;
    if (new_fcc_ip_be != fcc->fcc_server->sin_addr.s_addr) {
      fcc->fcc_server->sin_addr.s_addr = new_fcc_ip_be;
      logger(LOG_DEBUG, "FCC (Telecom): Server provided new IP: %s", inet_ntoa(fcc->fcc_server->sin_addr));
      signal_port_changed = 1;
      media_port_changed = 1;
    }
  }

  /* Handle different action codes */
  if (type == 1) {
    /* Join multicast immediately */
    logger(LOG_INFO, "FCC (Telecom): Server says no unicast needed, joining multicast");
    return fcc_fallback_to_multicast(ctx, "No unicast needed");
  } else if (type == 2) {
    /* Normal FCC flow - server will start unicast stream */
    if (media_port_changed && fcc->media_port) {
      struct sockaddr_in sintmp = *fcc->fcc_server;
      sintmp.sin_port = fcc->media_port;
      sendto_triple(fcc->fcc_sock, NULL, 0, &sintmp);
    }
    if (signal_port_changed) {
      sendto_triple(fcc->fcc_sock, NULL, 0, fcc->fcc_server);
    }

    /* Record start time for unicast phase (for sync wait timeout) */
    fcc->unicast_start_time = get_time_ms();
    fcc_session_set_state(fcc, FCC_STATE_UNICAST_PENDING, "Server accepted request");
    logger(LOG_DEBUG, "FCC (Telecom): Server accepted request, waiting for unicast stream");
  } else if (type == 3) {
    /* Redirect to new FCC server */
    fcc->redirect_count++;
    if (fcc->redirect_count > FCC_MAX_REDIRECTS) {
      logger(LOG_WARN, "FCC (Telecom): Too many redirects (%d), falling back to multicast", fcc->redirect_count);
      return fcc_fallback_to_multicast(ctx, "Too many redirects");
    }
    logger(LOG_DEBUG,
           "FCC (Telecom): Server requests redirection to new server %s:%u "
           "(redirect #%d)",
           inet_ntoa(fcc->fcc_server->sin_addr), ntohs(fcc->fcc_server->sin_port), fcc->redirect_count);
    fcc_session_set_state(fcc, FCC_STATE_INIT, "Server redirect");
    return 1;
  } else {
    logger(LOG_WARN, "FCC (Telecom): Unsupported type=%u, falling back to multicast", type);
    return fcc_fallback_to_multicast(ctx, "Unsupported type");
  }

  return 0;
}

int fcc_telecom_send_term_packet(fcc_session_t *fcc, service_t *service, uint16_t seqn, const char *reason) {
  uint8_t pk[FCC_PK_LEN_TERM_TELECOM];

  /* Telecom FCC: Send standard termination packet (FMT 5) */
  build_fcc_term_pk_telecom(pk, service->addr, seqn);
  if (sendto_triple(fcc->fcc_sock, pk, sizeof(pk), fcc->fcc_server) < 0) {
    logger(LOG_ERROR, "FCC (Telecom): Unable to send termination packet (FMT 5) (%s): %s", reason, strerror(errno));
    return -1;
  }
  logger(LOG_DEBUG, "FCC (Telecom): Termination packet (FMT 5) sent (%s), seqn=%u", reason, seqn);

  return 0;
}

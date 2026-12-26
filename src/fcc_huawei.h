#ifndef __FCC_HUAWEI_H__
#define __FCC_HUAWEI_H__

#include "fcc.h"
#include <stdint.h>

/* Huawei FCC Packet Lengths */
#define FCC_PK_LEN_REQ_HUAWEI 32  /* Huawei request packet (FMT 5) */
#define FCC_PK_LEN_NAT_HUAWEI 8   /* Huawei NAT traversal packet (FMT 12) */
#define FCC_PK_LEN_TERM_HUAWEI 16 /* Huawei termination packet (FMT 9) */

/* Huawei FCC FMT Types */
#define FCC_FMT_HUAWEI_REQ 5  /* RTCP Request */
#define FCC_FMT_HUAWEI_RESP 6 /* RTCP Response */
#define FCC_FMT_HUAWEI_SYN 8  /* RTCP Sync Notification */
#define FCC_FMT_HUAWEI_TERM 9 /* RTCP Termination */

/**
 * Initialize and send Huawei FCC request
 *
 * @param ctx Stream context
 * @return 0 on success, -1 on error
 */
int fcc_huawei_initialize_and_request(stream_context_t *ctx);

/**
 * Handle Huawei FCC server response (FMT 6)
 *
 * @param ctx Stream context
 * @param buf Response buffer
 * @param buf_len Buffer length
 * @return 0 to keep reading, 1 to repeat the request at the redirected server,
 * -1 to close the stream (multicast fallback failed)
 */
int fcc_huawei_handle_server_response(stream_context_t *ctx, uint8_t *buf, int buf_len);

/**
 * Send Huawei FCC termination packet
 *
 * @param fcc FCC session
 * @param service Service structure
 * @param seqn Sequence number
 * @param reason Reason for termination
 * @return 0 on success, -1 on error
 */
int fcc_huawei_send_term_packet(fcc_session_t *fcc, service_t *service, uint16_t seqn, const char *reason);

#endif /* __FCC_HUAWEI_H__ */

/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Clean-room Wi-Fi Display (WFD) RTSP M1-M7 + M8 TEARDOWN + M16 keepalive
 * Sink state machine with strict header, CSeq, Content-Length, and state checks.
 */

#ifndef LUME_MIRACAST_RTSP_H
#define LUME_MIRACAST_RTSP_H

#include "lume_miracast_wfd_caps.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_WFD_RTSP_DEFAULT_PORT     7236u
#define LUME_WFD_RTP_DEFAULT_PORT      15550u
#define LUME_WFD_RTSP_MAX_MESSAGE      8192u
#define LUME_WFD_RTSP_MAX_HEADERS      32u
#define LUME_WFD_RTSP_MAX_LINE         512u
#define LUME_WFD_RTSP_URL_MAX          256u
#define LUME_WFD_RTSP_SESSION_ID_MAX   64u

typedef enum LumeWfdRtspState {
    LUME_WFD_RTSP_INIT = 0,
    LUME_WFD_RTSP_M1_DONE,
    LUME_WFD_RTSP_M2_SENT,
    LUME_WFD_RTSP_M2_DONE,
    LUME_WFD_RTSP_M3_DONE,
    LUME_WFD_RTSP_M4_DONE,
    LUME_WFD_RTSP_M5_DONE,
    LUME_WFD_RTSP_M6_SENT,
    LUME_WFD_RTSP_M6_DONE,
    LUME_WFD_RTSP_M7_SENT,
    LUME_WFD_RTSP_PLAYING,
    LUME_WFD_RTSP_TEARDOWN_SENT,
    LUME_WFD_RTSP_CLOSED
} LumeWfdRtspState;

typedef struct LumeWfdRtspSession {
    LumeWfdRtspState state;
    LumeWfdVideoProfile profile;
    uint16_t client_rtp_port;
    uint16_t server_rtp_port;
    uint32_t next_cseq;
    uint32_t pending_req_cseq;
    char presentation_url[LUME_WFD_RTSP_URL_MAX];
    char session_id[LUME_WFD_RTSP_SESSION_ID_MAX];
    LumeWfdNegotiatedVideo negotiated_video;
    bool has_negotiated_video;
    bool audio_enabled; /* Initialized true, set false when no audio route is available. */
    bool audio_lpcm_selected;
    uint64_t keepalive_count;
    uint64_t last_keepalive_us;
} LumeWfdRtspSession;

/* Initializes a WFD RTSP Sink state machine. */
int lume_wfd_rtsp_init(LumeWfdRtspSession *s,
                       LumeWfdVideoProfile profile,
                       uint16_t client_rtp_port);

/* Finds one complete RTSP frame at the start of a TCP buffer. -EAGAIN means incomplete. */
int lume_wfd_rtsp_peek_message_size(const char *buf, size_t len, size_t *message_len);

/* Processes one complete incoming RTSP message (request or response) from the Source.
 * If a synchronous reply must be sent (e.g. 200 OK to M1/M3/M4/M5/M16, or 400/455 error),
 * writes it into reply_buf and sets *reply_len > 0.
 * Returns 0 on valid transition, or negative -errno on malformed/rejected input (still
 * emitting an RTSP error response in reply_buf when appropriate for requests). */
int lume_wfd_rtsp_handle_incoming(LumeWfdRtspSession *s,
                                  const char *msg,
                                  size_t msg_len,
                                  uint64_t now_us,
                                  char *reply_buf,
                                  size_t reply_cap,
                                  size_t *reply_len);

/* Emits the next Sink-initiated RTSP request for the current state:
 *   M1_DONE -> M2 OPTIONS
 *   M5_DONE -> M6 SETUP
 *   M6_DONE -> M7 PLAY
 * Returns 1 if a request was written to out_buf, 0 if no request is pending, or -errno. */
int lume_wfd_rtsp_build_next_request(LumeWfdRtspSession *s,
                                     char *out_buf,
                                     size_t out_cap,
                                     size_t *out_len);

/* Emits an immediate M8 TEARDOWN request (e.g. on Contract 3 source.evict or close)
 * and transitions the session to TEARDOWN_SENT (or CLOSED if no presentation URL yet). */
int lume_wfd_rtsp_build_teardown(LumeWfdRtspSession *s,
                                 char *out_buf,
                                 size_t out_cap,
                                 size_t *out_len);

const char *lume_wfd_rtsp_state_str(LumeWfdRtspState state);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MIRACAST_RTSP_H */

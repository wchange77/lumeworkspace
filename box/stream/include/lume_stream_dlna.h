/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Lightweight GPL-3.0-compatible separate-process DLNA DMR receiver:
 *   - SSDP M-SEARCH / NOTIFY (MediaRenderer:1, AVTransport:1, RenderingControl:1)
 *   - UPnP AVTransport/RenderingControl SOAP XML handler with strict XXE/DTD rejection
 *   - Mandatory Contract 3 Security Gate: protocol="dlna", auth_strength="none",
 *     fail-closed until single-use `allow`, rejecting `allow_remember`, immediate
 *     teardown on `source.evict`.
 */
#ifndef LUME_STREAM_DLNA_H
#define LUME_STREAM_DLNA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_stream_lifecycle.h"
#include "lume_stream_url.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_DLNA_MAX_SOAP_BYTES    65536u
#define LUME_DLNA_MAX_METADATA_LEN  2048u
#define LUME_DLNA_SSDP_MCAST_ADDR   "239.255.255.250"
#define LUME_DLNA_SSDP_PORT         1900u

typedef enum LumeDlnaTransportState {
    LUME_DLNA_STATE_STOPPED         = 0,
    LUME_DLNA_STATE_TRANSITIONING   = 1,
    LUME_DLNA_STATE_PLAYING         = 2,
    LUME_DLNA_STATE_PAUSED_PLAYBACK = 3
} LumeDlnaTransportState;

typedef enum LumeDlnaConsentState {
    LUME_DLNA_CONSENT_NONE    = 0,
    LUME_DLNA_CONSENT_PENDING = 1,
    LUME_DLNA_CONSENT_ALLOWED = 2,
    LUME_DLNA_CONSENT_DENIED  = 3,
    LUME_DLNA_CONSENT_EVICTED = 4
} LumeDlnaConsentState;

typedef enum LumeDlnaSoapAction {
    LUME_DLNA_ACTION_UNKNOWN           = 0,
    LUME_DLNA_ACTION_SET_AV_URI        = 1,
    LUME_DLNA_ACTION_PLAY              = 2,
    LUME_DLNA_ACTION_PAUSE             = 3,
    LUME_DLNA_ACTION_STOP              = 4,
    LUME_DLNA_ACTION_GET_TRANSPORT_INFO = 5,
    LUME_DLNA_ACTION_GET_POSITION_INFO = 6,
    LUME_DLNA_ACTION_GET_VOLUME        = 7,
    LUME_DLNA_ACTION_SET_VOLUME        = 8,
    LUME_DLNA_ACTION_GET_MUTE          = 9,
    LUME_DLNA_ACTION_SET_MUTE          = 10
} LumeDlnaSoapAction;

typedef struct LumeDlnaSoapRequest {
    LumeDlnaSoapAction action;
    uint32_t instance_id;
    char current_uri[LUME_STREAM_URL_MAX + 1u];
    char title[LUME_STREAM_LABEL_MAX + 1u];
    char speed[16];
    uint32_t volume;
    bool mute;
} LumeDlnaSoapRequest;

typedef struct LumeDlnaDeviceConfig {
    char friendly_name[65];
    char udn[65];         /* e.g. "uuid:..." */
    char advertise_host[64];
    uint16_t http_port;
    uint32_t tile_id;
    uint32_t url_flags;   /* e.g. LUME_URL_FLAG_DENY_METADATA */
} LumeDlnaDeviceConfig;

/* errorDescription of the UPnP fault a renderer without a playback pipeline returns. */
#define LUME_DLNA_NOT_ENABLED_DESC "Action Failed: DLNA playback is not enabled on this device"

typedef struct LumeDlnaCallbacks {
    void *ctx;
    /* Called whenever DMR must emit a Contract 3 NDJSON message to hub/. */
    int (*emit_bus_json)(void *ctx, const char *ndjson_line, size_t len);
    /* Called ONLY after single-use consent approval + Play. Leave NULL when there is no
     * playback pipeline: SetAVTransportURI and Play are then answered with UPnP error 501
     * (LUME_DLNA_NOT_ENABLED_DESC) before any consent request is emitted. */
    int (*start_playback)(void *ctx, uint32_t tile_id, const char *url, const char *title);
    int (*pause_playback)(void *ctx, uint32_t tile_id);
    int (*stop_playback)(void *ctx, uint32_t tile_id);
} LumeDlnaCallbacks;

typedef struct LumeDlnaDmr {
    LumeDlnaDeviceConfig cfg;
    LumeDlnaCallbacks cb;
    LumeDlnaTransportState transport_state;
    LumeDlnaConsentState consent_state;
    char pending_req_id[LUME_STREAM_REQ_ID_MAX + 1u];
    char current_uri[LUME_STREAM_URL_MAX + 1u];
    char current_title[LUME_STREAM_LABEL_MAX + 1u];
    char peer_id[LUME_STREAM_PEER_ID_MAX + 1u];
    bool play_requested;
    bool playback_active;
    uint32_t volume;
    bool muted;
    uint64_t req_seq;
    uint64_t position_sec;
    uint64_t duration_sec;
    int http_listen_fd;
    uint16_t bound_http_port;
} LumeDlnaDmr;

const char *lume_dlna_transport_state_str(LumeDlnaTransportState state);

/* ---- SSDP & UPnP Description XML ---- */

int lume_dlna_build_description_xml(const LumeDlnaDeviceConfig *cfg,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len);

/* Parses an SSDP M-SEARCH datagram; returns 1 if matched and response written, 0 if ignored, -EINVAL if malformed. */
int lume_dlna_ssdp_handle_msearch(const LumeDlnaDeviceConfig *cfg,
                                  const char *packet,
                                  size_t packet_len,
                                  char *resp_out,
                                  size_t resp_cap,
                                  size_t *resp_len);

/* Builds SSDP NOTIFY (ssdp:alive if alive==true, else ssdp:byebye) for target `nt`. */
int lume_dlna_ssdp_build_notify(const LumeDlnaDeviceConfig *cfg,
                                const char *nt,
                                bool alive,
                                char *out,
                                size_t out_cap,
                                size_t *out_len);

/* ---- SOAP XML Security & Parsing ---- */

/* Strictly checks XML for XXE / <!DOCTYPE / <!ENTITY / DTD / unknown entities / NUL / oversize. */
int lume_dlna_xml_security_check(const char *xml, size_t xml_len);

int lume_dlna_parse_soap_request(const char *soap_action_hdr,
                                 const char *body,
                                 size_t body_len,
                                 uint32_t url_flags,
                                 LumeDlnaSoapRequest *out);

/* ---- DLNA DMR Session & Mandatory Contract 3 Security Gate ---- */

int lume_dlna_dmr_init(LumeDlnaDmr *dmr,
                       const LumeDlnaDeviceConfig *cfg,
                       const LumeDlnaCallbacks *cb);

/*
 * Handles an AVTransport/RenderingControl SOAP action from `remote_peer`.
 * On SetAVTransportURI/Play, strictly emits Contract 3 source.request with
 * protocol="dlna" and auth_strength="none", keeping playback fail-closed until
 * approved via lume_dlna_dmr_on_bus_event().
 * Writes a SOAP XML response (or SOAP Fault) into resp_xml_out and HTTP status into *http_status_out.
 */
int lume_dlna_dmr_handle_soap(LumeDlnaDmr *dmr,
                              const char *remote_peer,
                              const char *soap_action_hdr,
                              const char *body,
                              size_t body_len,
                              int *http_status_out,
                              char *resp_xml_out,
                              size_t resp_xml_cap,
                              size_t *resp_xml_len);

/* Handles Contract 3 source.decision (rejecting allow_remember!) and source.evict (immediate stop). */
int lume_dlna_dmr_on_bus_event(LumeDlnaDmr *dmr, const LumeBusEvent *ev);

/* Loopback/LAN HTTP server helpers for standalone lume-dlna-dmr and integration tests. */
int lume_dlna_dmr_bind_http(LumeDlnaDmr *dmr, const char *bind_addr, uint16_t port);
int lume_dlna_dmr_poll_http_once(LumeDlnaDmr *dmr, int timeout_ms);
void lume_dlna_dmr_close(LumeDlnaDmr *dmr);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_DLNA_H */

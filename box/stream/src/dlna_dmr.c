/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_stream_dlna.h"
#include "stream_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

const char *lume_dlna_transport_state_str(LumeDlnaTransportState state) {
    switch (state) {
        case LUME_DLNA_STATE_STOPPED:         return "STOPPED";
        case LUME_DLNA_STATE_TRANSITIONING:   return "TRANSITIONING";
        case LUME_DLNA_STATE_PLAYING:         return "PLAYING";
        case LUME_DLNA_STATE_PAUSED_PLAYBACK: return "PAUSED_PLAYBACK";
        default:                              return "STOPPED";
    }
}

int lume_dlna_dmr_init(LumeDlnaDmr *dmr,
                       const LumeDlnaDeviceConfig *cfg,
                       const LumeDlnaCallbacks *cb) {
    if (!dmr || !cfg || cfg->tile_id == 0u || cfg->friendly_name[0] == '\0' || cfg->udn[0] == '\0') {
        return -EINVAL;
    }
    memset(dmr, 0, sizeof(*dmr));
    dmr->cfg = *cfg;
    if (cb) dmr->cb = *cb;
    dmr->transport_state = LUME_DLNA_STATE_STOPPED;
    dmr->consent_state = LUME_DLNA_CONSENT_NONE;
    dmr->volume = 80u;
    dmr->muted = false;
    dmr->http_listen_fd = -1;
    return 0;
}

static void format_hms(uint64_t secs, char out[16]) {
    uint64_t h = secs / 3600u;
    uint64_t m = (secs % 3600u) / 60u;
    uint64_t s = secs % 60u;
    if (h > 99u) h = 99u;
    snprintf(out, 16u, "%02llu:%02llu:%02llu",
             (unsigned long long)h, (unsigned long long)m, (unsigned long long)s);
}

static int format_soap_fault(int upnp_code,
                             const char *desc,
                             char *out,
                             size_t cap,
                             size_t *out_len) {
    int n = snprintf(
        out,
        cap,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
        "<s:Body>\n"
        "  <s:Fault>\n"
        "    <faultcode>s:Client</faultcode>\n"
        "    <faultstring>UPnPError</faultstring>\n"
        "    <detail>\n"
        "      <UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">\n"
        "        <errorCode>%d</errorCode>\n"
        "        <errorDescription>%s</errorDescription>\n"
        "      </UPnPError>\n"
        "    </detail>\n"
        "  </s:Fault>\n"
        "</s:Body>\n"
        "</s:Envelope>\n",
        upnp_code,
        desc);
    if (n < 0 || (size_t)n >= cap) return -ENOBUFS;
    if (out_len) *out_len = (size_t)n;
    return 0;
}

static int emit_tile_upsert(LumeDlnaDmr *dmr, bool online) {
    if (!dmr->cb.emit_bus_json) return 0;
    const char *label = (dmr->current_title[0] != '\0') ? dmr->current_title : dmr->cfg.friendly_name;
    char line[512];
    size_t len = 0u;
    int rc = lume_stream_bus_format_tile_upsert(dmr->cfg.tile_id,
                                                "dlna",
                                                label,
                                                online ? 1920u : 0u,
                                                online ? 1080u : 0u,
                                                online,
                                                online && !dmr->muted,
                                                line,
                                                sizeof(line),
                                                &len);
    if (rc != 0) return rc;
    return dmr->cb.emit_bus_json(dmr->cb.ctx, line, len);
}

static void sanitize_peer_id(const char *raw, char out[LUME_STREAM_PEER_ID_MAX + 1u]) {
    const char *src = (raw && raw[0] != '\0') ? raw : "dlna-lan-peer";
    size_t w = 0u;
    for (size_t i = 0u; src[i] != '\0' && w < LUME_STREAM_PEER_ID_MAX; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c >= 0x21u && c <= 0x7Eu) {
            out[w++] = (char)c;
        }
    }
    if (w == 0u) {
        snprintf(out, LUME_STREAM_PEER_ID_MAX + 1u, "%s", "dlna-lan-peer");
    } else {
        out[w] = '\0';
    }
}

/* Emits mandatory Contract 3 source.request with protocol="dlna" and auth_strength="none". */
static int emit_dlna_consent_request(LumeDlnaDmr *dmr) {
    dmr->req_seq++;
    snprintf(dmr->pending_req_id, sizeof(dmr->pending_req_id), "dlna-%llu",
             (unsigned long long)dmr->req_seq);
    dmr->consent_state = LUME_DLNA_CONSENT_PENDING;

    char label[LUME_STREAM_LABEL_MAX + 1u];
    if (dmr->current_title[0] != '\0') {
        snprintf(label, sizeof(label), "%s", dmr->current_title);
    } else {
        snprintf(label, sizeof(label), "DLNA Cast (%.110s)", dmr->peer_id);
    }

    char line[768];
    size_t len = 0u;
    int rc = lume_stream_bus_format_source_request(dmr->pending_req_id,
                                                   "dlna",
                                                   dmr->peer_id,
                                                   label,
                                                   line,
                                                   sizeof(line),
                                                   &len);
    if (rc != 0) return rc;
    if (dmr->cb.emit_bus_json) {
        return dmr->cb.emit_bus_json(dmr->cb.ctx, line, len);
    }
    return 0;
}

static int start_approved_playback(LumeDlnaDmr *dmr) {
    if (dmr->consent_state != LUME_DLNA_CONSENT_ALLOWED || dmr->current_uri[0] == '\0') {
        return -EACCES;
    }
    /* Never report PLAYING for media nothing is going to show. */
    if (!dmr->cb.start_playback) return -ENOTSUP;
    if (!dmr->playback_active) {
        int rc = dmr->cb.start_playback(dmr->cb.ctx,
                                        dmr->cfg.tile_id,
                                        dmr->current_uri,
                                        dmr->current_title[0] ? dmr->current_title
                                                              : dmr->cfg.friendly_name);
        if (rc != 0) return rc;
        dmr->playback_active = true;
        (void)emit_tile_upsert(dmr, true);
    }
    dmr->transport_state = LUME_DLNA_STATE_PLAYING;
    return 0;
}

static void stop_active_playback(LumeDlnaDmr *dmr) {
    if (dmr->playback_active) {
        if (dmr->cb.stop_playback) {
            (void)dmr->cb.stop_playback(dmr->cb.ctx, dmr->cfg.tile_id);
        }
        dmr->playback_active = false;
        (void)emit_tile_upsert(dmr, false);
    }
    dmr->play_requested = false;
    dmr->transport_state = LUME_DLNA_STATE_STOPPED;
    /* Single-use consent invariant: Stop revokes consent so future Play requires fresh approval. */
    dmr->consent_state = LUME_DLNA_CONSENT_NONE;
    dmr->pending_req_id[0] = '\0';
}

int lume_dlna_dmr_handle_soap(LumeDlnaDmr *dmr,
                              const char *remote_peer,
                              const char *soap_action_hdr,
                              const char *body,
                              size_t body_len,
                              int *http_status_out,
                              char *resp_xml_out,
                              size_t resp_xml_cap,
                              size_t *resp_xml_len) {
    if (!dmr || !http_status_out || !resp_xml_out || resp_xml_cap == 0u) return -EINVAL;

    LumeDlnaSoapRequest req;
    int rc = lume_dlna_parse_soap_request(soap_action_hdr, body, body_len, dmr->cfg.url_flags, &req);
    if (rc != 0) {
        *http_status_out = (rc == -EMSGSIZE) ? 413 : 500;
        int code = (rc == -EACCES) ? 716 : 402;
        const char *msg = (rc == -EACCES) ? "Forbidden XML or URI" : "Invalid Args";
        (void)format_soap_fault(code, msg, resp_xml_out, resp_xml_cap, resp_xml_len);
        return rc;
    }

    int n = 0;
    *http_status_out = 200;

    /* A renderer with no playback pipeline behind it refuses a cast up front. Accepting
     * the URI would put a consent card in front of the user for media that can never
     * be shown, and Play would then sit in TRANSITIONING forever. */
    if (!dmr->cb.start_playback &&
        (req.action == LUME_DLNA_ACTION_SET_AV_URI || req.action == LUME_DLNA_ACTION_PLAY)) {
        *http_status_out = 500;
        (void)format_soap_fault(501, LUME_DLNA_NOT_ENABLED_DESC,
                                resp_xml_out, resp_xml_cap, resp_xml_len);
        return -ENOTSUP;
    }

    switch (req.action) {
        case LUME_DLNA_ACTION_SET_AV_URI: {
            stop_active_playback(dmr);
            sanitize_peer_id(remote_peer, dmr->peer_id);
            snprintf(dmr->current_uri, sizeof(dmr->current_uri), "%s", req.current_uri);
            if (req.title[0] != '\0') {
                snprintf(dmr->current_title, sizeof(dmr->current_title), "%s", req.title);
            } else {
                (void)lume_stream_derive_title(dmr->current_uri, dmr->current_title,
                                               sizeof(dmr->current_title));
            }
            dmr->position_sec = 0u;
            /* Mandatory fail-closed gate: every new URI requires fresh single-use consent. */
            rc = emit_dlna_consent_request(dmr);
            if (rc != 0) {
                *http_status_out = 500;
                (void)format_soap_fault(501, "Action Failed", resp_xml_out, resp_xml_cap, resp_xml_len);
                return rc;
            }
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:SetAVTransportURIResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body>\n"
                "</s:Envelope>\n");
            break;
        }

        case LUME_DLNA_ACTION_PLAY: {
            if (dmr->current_uri[0] == '\0') {
                *http_status_out = 500;
                (void)format_soap_fault(701, "Transition not available", resp_xml_out, resp_xml_cap, resp_xml_len);
                return -EINVAL;
            }
            if (dmr->consent_state == LUME_DLNA_CONSENT_DENIED ||
                dmr->consent_state == LUME_DLNA_CONSENT_EVICTED) {
                *http_status_out = 500;
                (void)format_soap_fault(701, "Consent required", resp_xml_out, resp_xml_cap, resp_xml_len);
                return -EACCES;
            }

            char caller_peer[LUME_STREAM_PEER_ID_MAX + 1u];
            sanitize_peer_id(remote_peer, caller_peer);
            if (dmr->peer_id[0] != '\0' && strcmp(caller_peer, dmr->peer_id) != 0) {
                /* Different LAN peer must not hijack an approved session; require fresh consent. */
                stop_active_playback(dmr);
                snprintf(dmr->peer_id, sizeof(dmr->peer_id), "%s", caller_peer);
            }

            dmr->play_requested = true;
            if (dmr->consent_state == LUME_DLNA_CONSENT_NONE) {
                snprintf(dmr->peer_id, sizeof(dmr->peer_id), "%s", caller_peer);
                rc = emit_dlna_consent_request(dmr);
                if (rc != 0) {
                    dmr->play_requested = false;
                    dmr->consent_state = LUME_DLNA_CONSENT_NONE;
                    *http_status_out = 500;
                    (void)format_soap_fault(501, "Action Failed", resp_xml_out, resp_xml_cap, resp_xml_len);
                    return rc;
                }
                dmr->transport_state = LUME_DLNA_STATE_TRANSITIONING;
            } else if (dmr->consent_state == LUME_DLNA_CONSENT_PENDING) {
                /* Fail-closed: remain TRANSITIONING and do NOT start media playback. */
                dmr->transport_state = LUME_DLNA_STATE_TRANSITIONING;
            } else if (dmr->consent_state == LUME_DLNA_CONSENT_ALLOWED) {
                rc = start_approved_playback(dmr);
                if (rc != 0) {
                    *http_status_out = 500;
                    (void)format_soap_fault(501, "Action Failed", resp_xml_out, resp_xml_cap, resp_xml_len);
                    return rc;
                }
            }
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:PlayResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body>\n"
                "</s:Envelope>\n");
            break;
        }

        case LUME_DLNA_ACTION_PAUSE: {
            if (dmr->playback_active && dmr->cb.pause_playback) {
                (void)dmr->cb.pause_playback(dmr->cb.ctx, dmr->cfg.tile_id);
            }
            if (dmr->transport_state == LUME_DLNA_STATE_PLAYING) {
                dmr->transport_state = LUME_DLNA_STATE_PAUSED_PLAYBACK;
            }
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:PauseResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body>\n"
                "</s:Envelope>\n");
            break;
        }

        case LUME_DLNA_ACTION_STOP: {
            stop_active_playback(dmr);
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:StopResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body>\n"
                "</s:Envelope>\n");
            break;
        }

        case LUME_DLNA_ACTION_GET_TRANSPORT_INFO: {
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:GetTransportInfoResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">\n"
                "  <CurrentTransportState>%s</CurrentTransportState>\n"
                "  <CurrentTransportStatus>OK</CurrentTransportStatus>\n"
                "  <CurrentSpeed>1</CurrentSpeed>\n"
                "</u:GetTransportInfoResponse></s:Body>\n"
                "</s:Envelope>\n",
                lume_dlna_transport_state_str(dmr->transport_state));
            break;
        }

        case LUME_DLNA_ACTION_GET_POSITION_INFO: {
            char dur[16], rel[16];
            char esc_uri[LUME_STREAM_URL_MAX * 2u + 1u];
            format_hms(dmr->duration_sec, dur);
            format_hms(dmr->position_sec, rel);
            (void)lume_stream_xml_escape(esc_uri, sizeof(esc_uri),
                                         dmr->current_uri, strlen(dmr->current_uri));
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:GetPositionInfoResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">\n"
                "  <Track>%u</Track>\n"
                "  <TrackDuration>%s</TrackDuration>\n"
                "  <TrackMetaData></TrackMetaData>\n"
                "  <TrackURI>%s</TrackURI>\n"
                "  <RelTime>%s</RelTime>\n"
                "  <AbsTime>%s</AbsTime>\n"
                "  <RelCount>2147483647</RelCount>\n"
                "  <AbsCount>2147483647</AbsCount>\n"
                "</u:GetPositionInfoResponse></s:Body>\n"
                "</s:Envelope>\n",
                dmr->current_uri[0] ? 1u : 0u,
                dur,
                esc_uri,
                rel,
                rel);
            break;
        }

        case LUME_DLNA_ACTION_GET_VOLUME:
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:GetVolumeResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
                "<CurrentVolume>%u</CurrentVolume>"
                "</u:GetVolumeResponse></s:Body>\n"
                "</s:Envelope>\n",
                dmr->volume);
            break;

        case LUME_DLNA_ACTION_SET_VOLUME:
            dmr->volume = req.volume;
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:SetVolumeResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\"/></s:Body>\n"
                "</s:Envelope>\n");
            break;

        case LUME_DLNA_ACTION_GET_MUTE:
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:GetMuteResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
                "<CurrentMute>%u</CurrentMute>"
                "</u:GetMuteResponse></s:Body>\n"
                "</s:Envelope>\n",
                dmr->muted ? 1u : 0u);
            break;

        case LUME_DLNA_ACTION_SET_MUTE:
            dmr->muted = req.mute;
            n = snprintf(
                resp_xml_out, resp_xml_cap,
                "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
                "<s:Body><u:SetMuteResponse "
                "xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\"/></s:Body>\n"
                "</s:Envelope>\n");
            break;

        default:
            *http_status_out = 500;
            (void)format_soap_fault(401, "Invalid Action", resp_xml_out, resp_xml_cap, resp_xml_len);
            return -EPROTONOSUPPORT;
    }

    if (n < 0 || (size_t)n >= resp_xml_cap) return -ENOBUFS;
    if (resp_xml_len) *resp_xml_len = (size_t)n;
    return 0;
}

int lume_dlna_dmr_on_bus_event(LumeDlnaDmr *dmr, const LumeBusEvent *ev) {
    if (!dmr || !ev) return -EINVAL;

    if (ev->type == LUME_BUS_EVENT_SOURCE_DECISION) {
        if (dmr->consent_state != LUME_DLNA_CONSENT_PENDING ||
            strcmp(ev->req_id, dmr->pending_req_id) != 0) {
            return -ENOENT;
        }
        /* Contract 3 v0.3 hard invariant: DLNA has auth_strength="none", so
         * allow_remember MUST be rejected (remember_forbidden) while keeping pending state. */
        if (ev->consent_action == LUME_CONSENT_ALLOW_REMEMBER) {
            return -EACCES;
        }
        if (ev->consent_action == LUME_CONSENT_ALLOW) {
            dmr->consent_state = LUME_DLNA_CONSENT_ALLOWED;
            if (dmr->play_requested) {
                return start_approved_playback(dmr);
            }
            return 0;
        }
        if (ev->consent_action == LUME_CONSENT_DENY) {
            stop_active_playback(dmr);
            dmr->consent_state = LUME_DLNA_CONSENT_DENIED;
            dmr->current_uri[0] = '\0';
            dmr->pending_req_id[0] = '\0';
            return 0;
        }
        return -EINVAL;
    }

    if (ev->type == LUME_BUS_EVENT_SOURCE_EVICT) {
        if (ev->tile_id == dmr->cfg.tile_id) {
            stop_active_playback(dmr);
            dmr->consent_state = LUME_DLNA_CONSENT_EVICTED;
            dmr->current_uri[0] = '\0';
            dmr->pending_req_id[0] = '\0';
        }
        return 0;
    }

    return 0;
}

int lume_dlna_dmr_bind_http(LumeDlnaDmr *dmr, const char *bind_addr, uint16_t port) {
    if (!dmr) return -EINVAL;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    lume_stream_set_cloexec(fd);
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (!bind_addr || bind_addr[0] == '\0' || strcmp(bind_addr, "0.0.0.0") == 0) {
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, bind_addr, &sa.sin_addr) != 1) {
        close(fd);
        return -EINVAL;
    }

    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    if (listen(fd, 8) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }

    socklen_t slen = sizeof(sa);
    if (getsockname(fd, (struct sockaddr *)&sa, &slen) == 0) {
        dmr->bound_http_port = ntohs(sa.sin_port);
        if (dmr->cfg.http_port == 0u) {
            dmr->cfg.http_port = dmr->bound_http_port;
        }
    }
    dmr->http_listen_fd = fd;
    return 0;
}

static const char *k_avt_scpd_xml =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion>"
    "<actionList>"
    "<action><name>SetAVTransportURI</name></action>"
    "<action><name>Play</name></action>"
    "<action><name>Pause</name></action>"
    "<action><name>Stop</name></action>"
    "<action><name>GetTransportInfo</name></action>"
    "<action><name>GetPositionInfo</name></action>"
    "</actionList><serviceStateTable/></scpd>\n";

static const char *k_rc_scpd_xml =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion>"
    "<actionList>"
    "<action><name>GetVolume</name></action>"
    "<action><name>SetVolume</name></action>"
    "<action><name>GetMute</name></action>"
    "<action><name>SetMute</name></action>"
    "</actionList><serviceStateTable/></scpd>\n";

static bool ci_name_eq(const char *line, size_t name_len, const char *target) {
    size_t tlen = strlen(target);
    if (name_len != tlen) return false;
    for (size_t i = 0u; i < tlen; i++) {
        if (tolower((unsigned char)line[i]) != tolower((unsigned char)target[i])) {
            return false;
        }
    }
    return true;
}

static int parse_strict_content_length(const char *val, size_t len, size_t *out) {
    while (len > 0u && (*val == ' ' || *val == '\t')) {
        val++;
        len--;
    }
    while (len > 0u && (val[len - 1u] == ' ' || val[len - 1u] == '\t')) {
        len--;
    }
    if (len == 0u || len > 16u) return 400;
    uint64_t v = 0u;
    for (size_t i = 0u; i < len; i++) {
        if (val[i] < '0' || val[i] > '9') return 400;
        v = v * 10u + (uint64_t)(val[i] - '0');
        if (v > LUME_DLNA_MAX_SOAP_BYTES) return 413;
    }
    *out = (size_t)v;
    return 0;
}

typedef struct DlnaHttpHeaderInfo {
    bool has_content_length;
    size_t content_length;
    char soap_action[128];
} DlnaHttpHeaderInfo;

/* Strictly parses HTTP headers (rejecting Transfer-Encoding, duplicate/invalid Content-Length).
 * Returns 0 on success or an HTTP error status (400 / 413 / 501). */
static int parse_http_headers(const char *hdr, size_t hdr_len, DlnaHttpHeaderInfo *out) {
    memset(out, 0, sizeof(*out));
    const char *p = hdr;
    const char *end = hdr + hdr_len;
    /* Skip request line */
    const char *first_nl = memchr(p, '\n', (size_t)(end - p));
    if (!first_nl) return 400;
    p = first_nl + 1;

    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen > 0u && p[llen - 1u] == '\r') llen--;
        if (llen == 0u) break;

        const char *colon = memchr(p, ':', llen);
        if (!colon || colon == p) return 400;
        size_t nlen = (size_t)(colon - p);
        const char *val = colon + 1;
        size_t vlen = (size_t)((p + llen) - val);

        if (ci_name_eq(p, nlen, "Transfer-Encoding")) {
            return 501; /* Chunked / TE smuggling disallowed on local UPnP control */
        }
        if (ci_name_eq(p, nlen, "Content-Length")) {
            if (out->has_content_length) return 400; /* Duplicate Content-Length */
            int err = parse_strict_content_length(val, vlen, &out->content_length);
            if (err != 0) return err;
            out->has_content_length = true;
        } else if (ci_name_eq(p, nlen, "SOAPACTION")) {
            while (vlen > 0u && (*val == ' ' || *val == '\t')) {
                val++;
                vlen--;
            }
            while (vlen > 0u && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t')) {
                vlen--;
            }
            size_t copy = vlen < sizeof(out->soap_action) - 1u ? vlen : sizeof(out->soap_action) - 1u;
            memcpy(out->soap_action, val, copy);
            out->soap_action[copy] = '\0';
        }

        if (!nl) break;
        p = nl + 1;
    }
    return 0;
}

static void send_simple_http_status(int cfd, int status, const char *reason) {
    char msg[256];
    int n = snprintf(msg, sizeof(msg),
                     "HTTP/1.1 %d %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                     status, reason);
    if (n > 0 && (size_t)n < sizeof(msg)) {
        (void)lume_stream_write_all(cfd, msg, (size_t)n);
    }
}

int lume_dlna_dmr_poll_http_once(LumeDlnaDmr *dmr, int timeout_ms) {
    if (!dmr || dmr->http_listen_fd < 0) return -EINVAL;

    struct pollfd pfd;
    pfd.fd = dmr->http_listen_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr;
    do {
        pr = poll(&pfd, 1, timeout_ms);
    } while (pr < 0 && errno == EINTR);
    if (pr < 0) return -errno;
    if (pr == 0) return 0;

    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int cfd = accept(dmr->http_listen_fd, (struct sockaddr *)&peer, &plen);
    if (cfd < 0) return -errno;
    lume_stream_set_cloexec(cfd);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    char peer_ip[INET_ADDRSTRLEN] = "dlna-peer";
    (void)inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));

    const size_t max_hdr = 4096u;
    const size_t max_req = LUME_DLNA_MAX_SOAP_BYTES + max_hdr;
    char *req = (char *)malloc(max_req + 1u);
    if (!req) {
        close(cfd);
        return -ENOMEM;
    }

    size_t used = 0u;
    size_t hdr_end = 0u;
    bool have_hdr = false;
    DlnaHttpHeaderInfo hinfo;
    memset(&hinfo, 0, sizeof(hinfo));
    uint64_t deadline = lume_stream_mono_ms() + 2000u;

    while (used < max_req) {
        uint64_t now = lume_stream_mono_ms();
        int rem = (now < deadline) ? (int)(deadline - now) : 0;
        struct pollfd cpfd = { cfd, POLLIN, 0 };
        int cpr;
        do {
            cpr = poll(&cpfd, 1, rem);
        } while (cpr < 0 && errno == EINTR);
        if (cpr <= 0) break;

        size_t want = have_hdr ? ((hdr_end + hinfo.content_length > used)
                                      ? (hdr_end + hinfo.content_length - used)
                                      : 0u)
                               : (max_hdr - used);
        if (want == 0u) break;
        if (used + want > max_req) want = max_req - used;

        ssize_t n;
        do {
            n = read(cfd, req + used, want);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) break;
        used += (size_t)n;
        req[used] = '\0';

        if (!have_hdr) {
            const char *sep = strstr(req, "\r\n\r\n");
            if (sep) {
                hdr_end = (size_t)(sep - req) + 4u;
                if (hdr_end > max_hdr) {
                    send_simple_http_status(cfd, 431, "Request Header Fields Too Large");
                    free(req);
                    close(cfd);
                    return 1;
                }
                int herr = parse_http_headers(req, hdr_end - 4u, &hinfo);
                if (herr != 0) {
                    const char *reason = (herr == 413) ? "Payload Too Large"
                                       : ((herr == 501) ? "Not Implemented" : "Bad Request");
                    send_simple_http_status(cfd, herr, reason);
                    free(req);
                    close(cfd);
                    return 1;
                }
                have_hdr = true;
                if (strncmp(req, "POST ", 5u) == 0 && !hinfo.has_content_length) {
                    send_simple_http_status(cfd, 411, "Length Required");
                    free(req);
                    close(cfd);
                    return 1;
                }
                if (hdr_end + hinfo.content_length > max_req) {
                    send_simple_http_status(cfd, 413, "Payload Too Large");
                    free(req);
                    close(cfd);
                    return 1;
                }
            } else if (used >= max_hdr) {
                send_simple_http_status(cfd, 431, "Request Header Fields Too Large");
                free(req);
                close(cfd);
                return 1;
            }
        }
        if (have_hdr && used >= hdr_end + hinfo.content_length) {
            break;
        }
    }

    if (!have_hdr || (used - hdr_end) < hinfo.content_length) {
        send_simple_http_status(cfd, 400, "Bad Request");
        free(req);
        close(cfd);
        return 1;
    }

    char resp_body[8192];
    size_t resp_body_len = 0u;
    int status = 400;
    const char *status_text = "Bad Request";

    if (strncmp(req, "GET /description.xml ", 21u) == 0) {
        if (lume_dlna_build_description_xml(&dmr->cfg, resp_body, sizeof(resp_body), &resp_body_len) == 0) {
            status = 200;
            status_text = "OK";
        }
    } else if (strncmp(req, "GET /AVTransport/scpd.xml ", 26u) == 0) {
        resp_body_len = strlen(k_avt_scpd_xml);
        memcpy(resp_body, k_avt_scpd_xml, resp_body_len + 1u);
        status = 200;
        status_text = "OK";
    } else if (strncmp(req, "GET /RenderingControl/scpd.xml ", 31u) == 0) {
        resp_body_len = strlen(k_rc_scpd_xml);
        memcpy(resp_body, k_rc_scpd_xml, resp_body_len + 1u);
        status = 200;
        status_text = "OK";
    } else if (strncmp(req, "POST /AVTransport/control ", 26u) == 0 ||
               strncmp(req, "POST /RenderingControl/control ", 31u) == 0) {
        (void)lume_dlna_dmr_handle_soap(dmr,
                                        peer_ip,
                                        hinfo.soap_action,
                                        req + hdr_end,
                                        hinfo.content_length,
                                        &status,
                                        resp_body,
                                        sizeof(resp_body),
                                        &resp_body_len);
        status_text = (status == 200) ? "OK" : ((status == 413) ? "Payload Too Large" : "Internal Server Error");
    } else {
        status = 404;
        status_text = "Not Found";
    }

    char hdr_out[512];
    int hlen = snprintf(hdr_out, sizeof(hdr_out),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: text/xml; charset=\"utf-8\"\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n",
                        status, status_text, resp_body_len);
    if (hlen > 0 && (size_t)hlen < sizeof(hdr_out)) {
        (void)lume_stream_write_all(cfd, hdr_out, (size_t)hlen);
        if (resp_body_len > 0u) {
            (void)lume_stream_write_all(cfd, resp_body, resp_body_len);
        }
    }

    free(req);
    close(cfd);
    return 1;
}

void lume_dlna_dmr_close(LumeDlnaDmr *dmr) {
    if (!dmr) return;
    stop_active_playback(dmr);
    if (dmr->http_listen_fd >= 0) {
        close(dmr->http_listen_fd);
        dmr->http_listen_fd = -1;
    }
    dmr->bound_http_port = 0u;
}

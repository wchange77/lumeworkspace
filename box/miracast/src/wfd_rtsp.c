/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_rtsp.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    bool is_response;
    char method[32];
    char uri[LUME_WFD_RTSP_URL_MAX];
    int status_code;
    bool has_cseq;
    uint32_t cseq;
    bool has_content_length;
    size_t content_length;
    bool has_session;
    char session_id[LUME_WFD_RTSP_SESSION_ID_MAX];
    char transport[LUME_WFD_RTSP_MAX_LINE + 1u];
    const char *body;
    size_t body_len;
} ParsedRtspMsg;

static bool ascii_ieq_n(const char *a, const char *b, size_t n) {
    for (size_t i = 0u; i < n; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool parse_strict_u32(const char *s, size_t len, uint32_t *out) {
    if (!s || len == 0u || len > 10u) {
        return false;
    }
    uint64_t v = 0u;
    for (size_t i = 0u; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10u + (uint64_t)(s[i] - '0');
        if (v > UINT32_MAX) {
            return false;
        }
    }
    *out = (uint32_t)v;
    return true;
}

static bool valid_rtsp_token(const char *s, size_t len, size_t max_len) {
    if (!s || len == 0u || len > max_len) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20u || c >= 0x7Fu) {
            return false;
        }
    }
    return true;
}

static int parse_rtsp_message(const char *msg, size_t msg_len, ParsedRtspMsg *out,
                              size_t *message_len) {
    if (!msg || !out || msg_len > LUME_WFD_RTSP_MAX_MESSAGE) {
        return -EBADMSG;
    }
    memset(out, 0, sizeof(*out));

    /* Locate mandatory CRLFCRLF header terminator. */
    size_t hdr_end = 0u;
    bool found_end = false;
    for (size_t i = 0u; i + 3u < msg_len; i++) {
        if (msg[i] == '\r' && msg[i + 1u] == '\n' &&
            msg[i + 2u] == '\r' && msg[i + 3u] == '\n') {
            hdr_end = i;
            found_end = true;
            break;
        }
    }
    if (!found_end) {
        return msg_len == LUME_WFD_RTSP_MAX_MESSAGE ? -EMSGSIZE : -EAGAIN;
    }
    size_t header_len = hdr_end + 4u;
    if (memchr(msg, '\0', header_len) != NULL) {
        return -EBADMSG;
    }

    /* Parse start line. */
    size_t line_start = 0u;
    size_t line_end = 0u;
    bool found_first_crlf = false;
    for (size_t i = 0u; i + 1u < hdr_end + 2u; i++) {
        if (msg[i] == '\r' && msg[i + 1u] == '\n') {
            line_end = i;
            found_first_crlf = true;
            break;
        }
        if (msg[i] == '\r' || msg[i] == '\n') {
            return -EBADMSG; /* Bare CR/LF smuggling rejected */
        }
    }
    if (!found_first_crlf || line_end == 0u || line_end > LUME_WFD_RTSP_MAX_LINE) {
        return -EBADMSG;
    }

    const char *sl = msg;
    size_t sl_len = line_end;
    if (sl_len >= 12u && strncmp(sl, "RTSP/1.0 ", 9) == 0) {
        out->is_response = true;
        uint32_t code = 0u;
        if (!parse_strict_u32(sl + 9, 3u, &code) || code < 100u || code > 599u) {
            return -EBADMSG;
        }
        if (sl_len > 12u && sl[12] != ' ') {
            return -EBADMSG;
        }
        out->status_code = (int)code;
    } else {
        out->is_response = false;
        const char *sp1 = memchr(sl, ' ', sl_len);
        if (!sp1 || sp1 == sl) {
            return -EBADMSG;
        }
        size_t mlen = (size_t)(sp1 - sl);
        if (mlen >= sizeof(out->method) || !valid_rtsp_token(sl, mlen, sizeof(out->method) - 1u)) {
            return -EBADMSG;
        }
        const char *u_start = sp1 + 1;
        size_t rem = sl_len - mlen - 1u;
        const char *sp2 = memchr(u_start, ' ', rem);
        if (!sp2 || sp2 == u_start) {
            return -EBADMSG;
        }
        size_t ulen = (size_t)(sp2 - u_start);
        if (ulen >= sizeof(out->uri) || !valid_rtsp_token(u_start, ulen, sizeof(out->uri) - 1u)) {
            return -EBADMSG;
        }
        const char *ver = sp2 + 1;
        size_t vlen = sl_len - (size_t)(ver - sl);
        if (vlen != 8u || memcmp(ver, "RTSP/1.0", 8) != 0) {
            return -EBADMSG;
        }
        memcpy(out->method, sl, mlen);
        out->method[mlen] = '\0';
        memcpy(out->uri, u_start, ulen);
        out->uri[ulen] = '\0';
    }

    /* Parse headers strictly. */
    line_start = line_end + 2u;
    size_t hdr_count = 0u;
    while (line_start < hdr_end) {
        size_t next_end = line_start;
        bool found = false;
        while (next_end + 1u < hdr_end + 2u) {
            if (msg[next_end] == '\r' && msg[next_end + 1u] == '\n') {
                found = true;
                break;
            }
            if (msg[next_end] == '\r' || msg[next_end] == '\n') {
                return -EBADMSG;
            }
            next_end++;
        }
        if (!found) {
            return -EBADMSG;
        }
        size_t hlen = next_end - line_start;
        if (hlen == 0u || hlen > LUME_WFD_RTSP_MAX_LINE) {
            return -EBADMSG;
        }
        if (++hdr_count > LUME_WFD_RTSP_MAX_HEADERS) {
            return -E2BIG;
        }

        const char *h = msg + line_start;
        const char *colon = memchr(h, ':', hlen);
        if (!colon || colon == h) {
            return -EBADMSG;
        }
        size_t klen = (size_t)(colon - h);
        if (!valid_rtsp_token(h, klen, LUME_WFD_RTSP_MAX_LINE) ||
            (klen == 17u && ascii_ieq_n(h, "Transfer-Encoding", 17u))) {
            return -EBADMSG;
        }
        const char *val = colon + 1;
        size_t vlen = hlen - klen - 1u;
        while (vlen > 0u && (*val == ' ' || *val == '\t')) {
            val++;
            vlen--;
        }
        while (vlen > 0u && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t')) {
            vlen--;
        }

        if (klen == 4u && ascii_ieq_n(h, "CSeq", 4u)) {
            if (out->has_cseq || !parse_strict_u32(val, vlen, &out->cseq)) {
                return -EBADMSG;
            }
            out->has_cseq = true;
        } else if (klen == 14u && ascii_ieq_n(h, "Content-Length", 14u)) {
            uint32_t cl = 0u;
            if (out->has_content_length || !parse_strict_u32(val, vlen, &cl) ||
                cl > LUME_WFD_RTSP_MAX_MESSAGE) {
                return -EBADMSG;
            }
            out->has_content_length = true;
            out->content_length = (size_t)cl;
        } else if (klen == 7u && ascii_ieq_n(h, "Session", 7u)) {
            if (out->has_session) {
                return -EBADMSG;
            }
            /* Strip optional `;timeout=...` parameter. */
            const char *semi = memchr(val, ';', vlen);
            size_t sid_len = semi ? (size_t)(semi - val) : vlen;
            while (sid_len > 0u && (val[sid_len - 1u] == ' ' || val[sid_len - 1u] == '\t')) {
                sid_len--;
            }
            if (!valid_rtsp_token(val, sid_len, sizeof(out->session_id) - 1u)) {
                return -EBADMSG;
            }
            memcpy(out->session_id, val, sid_len);
            out->session_id[sid_len] = '\0';
            out->has_session = true;
        } else if (klen == 9u && ascii_ieq_n(h, "Transport", 9u)) {
            if (out->transport[0] != '\0' || vlen == 0u || vlen >= sizeof(out->transport)) {
                return -EBADMSG;
            }
            memcpy(out->transport, val, vlen);
        }

        line_start = next_end + 2u;
    }

    if (!out->has_cseq) {
        return -EBADMSG;
    }
    size_t total = header_len + out->content_length;
    if (total > LUME_WFD_RTSP_MAX_MESSAGE) {
        return -EMSGSIZE;
    }
    if (msg_len < total) {
        return -EAGAIN;
    }
    out->body = msg + header_len;
    out->body_len = out->content_length;
    if (memchr(out->body, '\0', out->body_len) != NULL) {
        return -EBADMSG;
    }
    *message_len = total;
    return 0;
}

int lume_wfd_rtsp_peek_message_size(const char *buf, size_t len, size_t *message_len) {
    if (!message_len) {
        return -EINVAL;
    }
    ParsedRtspMsg parsed;
    return parse_rtsp_message(buf, len, &parsed, message_len);
}

static int emit_rtsp_reply(char *reply_buf,
                           size_t reply_cap,
                           size_t *reply_len,
                           int status_code,
                           const char *reason,
                           uint32_t cseq,
                           const char *extra_headers,
                           const char *body) {
    if (!reply_buf || reply_cap == 0u || !reply_len) {
        return -EINVAL;
    }
    size_t blen = body ? strlen(body) : 0u;
    int n;
    if (blen > 0u) {
        n = snprintf(
            reply_buf, reply_cap,
            "RTSP/1.0 %d %s\r\n"
            "CSeq: %u\r\n"
            "%s"
            "Content-Type: text/parameters\r\n"
            "Content-Length: %zu\r\n"
            "\r\n"
            "%s",
            status_code, reason,
            (unsigned)cseq,
            extra_headers ? extra_headers : "",
            blen,
            body);
    } else {
        n = snprintf(
            reply_buf, reply_cap,
            "RTSP/1.0 %d %s\r\n"
            "CSeq: %u\r\n"
            "%s"
            "\r\n",
            status_code, reason,
            (unsigned)cseq,
            extra_headers ? extra_headers : "");
    }
    if (n < 0 || (size_t)n >= reply_cap) {
        reply_buf[0] = '\0';
        *reply_len = 0u;
        return -ENOBUFS;
    }
    *reply_len = (size_t)n;
    return 0;
}

static bool body_requests_param(const char *body, size_t body_len, const char *key) {
    size_t klen = strlen(key);
    size_t pos = 0u;
    while (pos < body_len) {
        size_t end = pos;
        while (end < body_len && body[end] != '\r' && body[end] != '\n') {
            end++;
        }
        size_t len = end - pos;
        const char *line = body + pos;
        while (len > 0u && (*line == ' ' || *line == '\t')) {
            line++;
            len--;
        }
        while (len > 0u && (line[len - 1u] == ' ' || line[len - 1u] == '\t')) {
            len--;
        }
        if (len == klen && memcmp(line, key, klen) == 0) {
            return true;
        }
        pos = end;
        while (pos < body_len && (body[pos] == '\r' || body[pos] == '\n')) {
            pos++;
        }
    }
    return false;
}

static int body_extract_param(const char *body,
                               size_t body_len,
                               const char *key,
                               char *out,
                               size_t out_cap) {
    size_t klen = strlen(key);
    size_t pos = 0u;
    bool found = false;
    while (pos < body_len) {
        size_t end = pos;
        while (end < body_len && body[end] != '\r' && body[end] != '\n') {
            end++;
        }
        size_t len = end - pos;
        const char *line = body + pos;
        while (len > 0u && (*line == ' ' || *line == '\t')) {
            line++;
            len--;
        }
        if (len > klen && memcmp(line, key, klen) == 0 && line[klen] == ':') {
            const char *v = line + klen + 1u;
            size_t vlen = len - klen - 1u;
            while (vlen > 0u && (*v == ' ' || *v == '\t')) {
                v++;
                vlen--;
            }
            while (vlen > 0u && (v[vlen - 1u] == ' ' || v[vlen - 1u] == '\t')) {
                vlen--;
            }
            if (found || vlen == 0u || vlen >= out_cap) return -EBADMSG;
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            found = true;
        }
        pos = end;
        while (pos < body_len && (body[pos] == '\r' || body[pos] == '\n')) {
            pos++;
        }
    }
    return found ? 1 : 0;
}

static int append_str(char *dst, size_t cap, size_t *len, const char *s) {
    size_t slen = strlen(s);
    if (*len + slen >= cap) {
        return -ENOBUFS;
    }
    memcpy(dst + *len, s, slen);
    *len += slen;
    dst[*len] = '\0';
    return 0;
}

int lume_wfd_rtsp_init(LumeWfdRtspSession *s,
                       LumeWfdVideoProfile profile,
                       uint16_t client_rtp_port) {
    if (!s || client_rtp_port == 0u) {
        return -EINVAL;
    }
    if (profile != LUME_WFD_PROFILE_720P30 && profile != LUME_WFD_PROFILE_1080P) {
        return -EINVAL;
    }
    memset(s, 0, sizeof(*s));
    s->state = LUME_WFD_RTSP_INIT;
    s->profile = profile;
    s->client_rtp_port = client_rtp_port;
    s->audio_enabled = true;
    s->next_cseq = 1u;
    return 0;
}

static int handle_m3_get_parameter(LumeWfdRtspSession *s,
                                   const ParsedRtspMsg *p,
                                   char *reply_buf,
                                   size_t reply_cap,
                                   size_t *reply_len) {
    char vcaps[160];
    char acaps[128];
    if (lume_wfd_format_video_caps(s->profile, vcaps, sizeof(vcaps), NULL) != 0 ||
        lume_wfd_format_audio_caps(acaps, sizeof(acaps), NULL) != 0) {
        return -ENOBUFS;
    }

    char body[2048];
    body[0] = '\0';
    size_t blen = 0u;
    char line[256];

    bool specific = (p->body_len > 0u);
    if (!specific || body_requests_param(p->body, p->body_len, "wfd_video_formats")) {
        snprintf(line, sizeof(line), "wfd_video_formats: %s\r\n", vcaps);
        if (append_str(body, sizeof(body), &blen, line) != 0) return -ENOBUFS;
    }
    if (!specific || body_requests_param(p->body, p->body_len, "wfd_audio_codecs")) {
        snprintf(line, sizeof(line), "wfd_audio_codecs: %s\r\n", s->audio_enabled ? acaps : "none");
        if (append_str(body, sizeof(body), &blen, line) != 0) return -ENOBUFS;
    }
    if (!specific || body_requests_param(p->body, p->body_len, "wfd_client_rtp_ports")) {
        snprintf(line, sizeof(line), "wfd_client_rtp_ports: RTP/AVP/UDP;unicast %u 0 mode=play\r\n",
                 (unsigned)s->client_rtp_port);
        if (append_str(body, sizeof(body), &blen, line) != 0) return -ENOBUFS;
    }
    if (!specific || body_requests_param(p->body, p->body_len, "wfd_uibc_capability")) {
        if (append_str(body, sizeof(body), &blen, "wfd_uibc_capability: none\r\n") != 0) return -ENOBUFS;
    }
    if (body_requests_param(p->body, p->body_len, "wfd_content_protection")) {
        if (append_str(body, sizeof(body), &blen, "wfd_content_protection: none\r\n") != 0) return -ENOBUFS;
    }
    if (body_requests_param(p->body, p->body_len, "wfd_3d_video_formats")) {
        if (append_str(body, sizeof(body), &blen, "wfd_3d_video_formats: none\r\n") != 0) return -ENOBUFS;
    }
    if (body_requests_param(p->body, p->body_len, "wfd_coupled_sink")) {
        if (append_str(body, sizeof(body), &blen, "wfd_coupled_sink: none\r\n") != 0) return -ENOBUFS;
    }
    if (body_requests_param(p->body, p->body_len, "wfd_display_edid")) {
        if (append_str(body, sizeof(body), &blen, "wfd_display_edid: none\r\n") != 0) return -ENOBUFS;
    }
    if (body_requests_param(p->body, p->body_len, "wfd_standby_resume_capability")) {
        if (append_str(body, sizeof(body), &blen, "wfd_standby_resume_capability: none\r\n") != 0) return -ENOBUFS;
    }

    if (s->state == LUME_WFD_RTSP_M2_DONE) s->state = LUME_WFD_RTSP_M3_DONE;
    return emit_rtsp_reply(reply_buf, reply_cap, reply_len, 200, "OK", p->cseq, NULL, body);
}


static int handle_m4_set_parameter(LumeWfdRtspSession *s,
                                   const ParsedRtspMsg *p,
                                   char *reply_buf,
                                   size_t reply_cap,
                                   size_t *reply_len) {
    /* M4 can span several requests. Commit only after validating this entire request. */
    LumeWfdRtspSession next = *s;
    int failure = -EBADMSG;
    char value[384];
    int rc = body_extract_param(p->body, p->body_len, "wfd_video_formats", value, sizeof(value));
    if (rc < 0) goto rejected;
    if (rc > 0) {
        if (lume_wfd_validate_negotiated_video(s->profile, value, &next.negotiated_video) != 0) {
            goto rejected;
        }
        next.has_negotiated_video = true;
    }

    rc = body_extract_param(p->body, p->body_len, "wfd_presentation_URL", value, sizeof(value));
    if (rc < 0) goto rejected;
    if (rc > 0) {
        size_t n = strcspn(value, " \t");
        if (n < 8u || strncmp(value, "rtsp://", 7u) != 0 ||
            !valid_rtsp_token(value, n, sizeof(next.presentation_url) - 1u)) {
            goto rejected;
        }
        memcpy(next.presentation_url, value, n);
        next.presentation_url[n] = '\0';
    }

    rc = body_extract_param(p->body, p->body_len, "wfd_audio_codecs", value, sizeof(value));
    if (rc < 0) goto rejected;
    if (rc > 0) {
        rc = lume_wfd_validate_negotiated_audio(value, &next.audio_lpcm_selected);
        if (rc != 0 || (next.audio_lpcm_selected && !next.audio_enabled)) {
            failure = rc != 0 ? rc : -ENOTSUP;
            goto rejected;
        }
    }

    rc = body_extract_param(p->body, p->body_len, "wfd_content_protection", value, sizeof(value));
    if (rc < 0 || (rc > 0 && strcmp(value, "none") != 0)) goto rejected;

    rc = body_extract_param(p->body, p->body_len, "wfd_client_rtp_ports", value, sizeof(value));
    if (rc < 0) goto rejected;
    if (rc > 0) {
        char ports[80];
        snprintf(ports, sizeof(ports), "RTP/AVP/UDP;unicast %u 0 mode=play", (unsigned)s->client_rtp_port);
        if (strcmp(value, ports) != 0) goto rejected;
    }

    if (next.has_negotiated_video && next.presentation_url[0]) next.state = LUME_WFD_RTSP_M4_DONE;
    rc = emit_rtsp_reply(reply_buf, reply_cap, reply_len, 200, "OK", p->cseq, NULL, NULL);
    if (rc == 0) *s = next;
    return rc;

rejected:
    (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 400, "Bad Request", p->cseq, NULL, NULL);
    return failure;
}

static bool parse_rtp_port(const char *value, size_t len, uint16_t *port) {
    const char *dash = memchr(value, '-', len);
    uint32_t first, second;
    size_t first_len = dash ? (size_t)(dash - value) : len;
    if (!parse_strict_u32(value, first_len, &first) || first == 0u || first > UINT16_MAX) {
        return false;
    }
    if (dash && (!parse_strict_u32(dash + 1, len - first_len - 1u, &second) ||
                 second != first + 1u || second > UINT16_MAX)) {
        return false;
    }
    *port = (uint16_t)first;
    return true;
}

static bool parse_setup_transport(const char *value, uint16_t client_port, uint16_t *server_port) {
    const char *semi = strchr(value, ';');
    size_t profile_len = semi ? (size_t)(semi - value) : 0u;
    if (!((profile_len == 11u && ascii_ieq_n(value, "RTP/AVP/UDP", 11u)) ||
          (profile_len == 7u && ascii_ieq_n(value, "RTP/AVP", 7u))) || strchr(value, ',')) {
        return false;
    }

    bool unicast = false;
    bool have_client = false;
    uint16_t server = 0u;
    while (semi) {
        const char *param = semi + 1;
        semi = strchr(param, ';');
        size_t len = semi ? (size_t)(semi - param) : strlen(param);
        if (len == 7u && ascii_ieq_n(param, "unicast", len)) {
            unicast = true;
        } else if (len > 12u && ascii_ieq_n(param, "server_port=", 12u)) {
            if (server != 0u || !parse_rtp_port(param + 12u, len - 12u, &server)) return false;
        } else if (len > 12u && ascii_ieq_n(param, "client_port=", 12u)) {
            uint16_t selected;
            if (have_client || !parse_rtp_port(param + 12u, len - 12u, &selected) ||
                selected != client_port) return false;
            have_client = true;
        } else if (len == 9u && ascii_ieq_n(param, "multicast", len)) {
            return false;
        }
    }
    if (!unicast || server == 0u) return false;
    *server_port = server;
    return true;
}

int lume_wfd_rtsp_handle_incoming(LumeWfdRtspSession *s,
                                  const char *msg,
                                  size_t msg_len,
                                  uint64_t now_us,
                                  char *reply_buf,
                                  size_t reply_cap,
                                  size_t *reply_len) {
    if (!s || !reply_len) {
        return -EINVAL;
    }
    *reply_len = 0u;
    if (reply_buf && reply_cap > 0u) {
        reply_buf[0] = '\0';
    }
    if (s->state == LUME_WFD_RTSP_CLOSED) {
        return -EPIPE;
    }

    ParsedRtspMsg p;
    size_t frame_len = 0u;
    int rc = parse_rtsp_message(msg, msg_len, &p, &frame_len);
    if (rc != 0 || frame_len != msg_len) {
        if (reply_buf && reply_cap > 0u) {
            (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 400, "Bad Request", 0u, NULL, NULL);
        }
        return -EBADMSG;
    }

    if (p.is_response) {
        if (p.cseq != s->pending_req_cseq) {
            return -EBADMSG;
        }
        if (p.status_code != 200) {
            return -EPROTO;
        }
        switch (s->state) {
            case LUME_WFD_RTSP_M2_SENT:
                s->state = LUME_WFD_RTSP_M2_DONE;
                return 0;
            case LUME_WFD_RTSP_M6_SENT:
                if (!p.has_session ||
                    (p.transport[0] && !parse_setup_transport(p.transport, s->client_rtp_port,
                                                             &s->server_rtp_port))) {
                    return -EBADMSG;
                }
                memcpy(s->session_id, p.session_id, sizeof(s->session_id));
                s->state = LUME_WFD_RTSP_M6_DONE;
                return 0;
            case LUME_WFD_RTSP_M7_SENT:
                if (p.has_session && strcmp(p.session_id, s->session_id) != 0) return -EBADMSG;
                s->state = LUME_WFD_RTSP_PLAYING;
                s->last_keepalive_us = now_us;
                return 0;
            case LUME_WFD_RTSP_TEARDOWN_SENT:
                s->state = LUME_WFD_RTSP_CLOSED;
                return 0;
            default:
                return -EPROTO;
        }
    }

    /* Handle Source-initiated RTSP requests. */
    if (strcmp(p.method, "OPTIONS") == 0) {
        if (s->state != LUME_WFD_RTSP_INIT) {
            (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 455,
                                  "Method Not Valid In This State", p.cseq, NULL, NULL);
            return -EPROTO;
        }
        s->state = LUME_WFD_RTSP_M1_DONE;
        return emit_rtsp_reply(
            reply_buf, reply_cap, reply_len, 200, "OK", p.cseq,
            "Public: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n", NULL);
    }

    if (strcmp(p.method, "GET_PARAMETER") == 0) {
        if (s->state == LUME_WFD_RTSP_M2_DONE || s->state == LUME_WFD_RTSP_M3_DONE ||
            s->state == LUME_WFD_RTSP_M4_DONE) {
            return handle_m3_get_parameter(s, &p, reply_buf, reply_cap, reply_len);
        }
        if (s->state == LUME_WFD_RTSP_PLAYING) {
            /* M16 comes over the existing source connection. Check Session when present. */
            if (p.body_len != 0u) {
                (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 400, "Bad Request",
                                      p.cseq, NULL, NULL);
                return -EBADMSG;
            }
            if (p.has_session && strcmp(p.session_id, s->session_id) != 0) {
                (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 454, "Session Not Found",
                                      p.cseq, NULL, NULL);
                return -ENOENT;
            }
            s->keepalive_count++;
            s->last_keepalive_us = now_us;
            char sess_hdr[96];
            snprintf(sess_hdr, sizeof(sess_hdr), "Session: %s\r\n", s->session_id);
            return emit_rtsp_reply(reply_buf, reply_cap, reply_len, 200, "OK", p.cseq, sess_hdr, NULL);
        }
        (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 455,
                              "Method Not Valid In This State", p.cseq, NULL, NULL);
        return -EPROTO;
    }

    if (strcmp(p.method, "SET_PARAMETER") == 0) {
        char trig[32];
        int triggered = body_extract_param(p.body, p.body_len, "wfd_trigger_method", trig, sizeof(trig));
        if (triggered < 0) return triggered;
        if (triggered == 0 &&
            (s->state == LUME_WFD_RTSP_M3_DONE || s->state == LUME_WFD_RTSP_M4_DONE)) {
            return handle_m4_set_parameter(s, &p, reply_buf, reply_cap, reply_len);
        }
        if (triggered > 0) {
            if (strcmp(trig, "SETUP") == 0 && s->state == LUME_WFD_RTSP_M4_DONE) {
                s->state = LUME_WFD_RTSP_M5_DONE;
                return emit_rtsp_reply(reply_buf, reply_cap, reply_len, 200, "OK", p.cseq, NULL, NULL);
            }
            if (strcmp(trig, "TEARDOWN") == 0 && s->state == LUME_WFD_RTSP_PLAYING) {
                if (!p.has_session || strcmp(p.session_id, s->session_id) != 0) {
                    (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 454, "Session Not Found",
                                          p.cseq, NULL, NULL);
                    return -ENOENT;
                }
                s->state = LUME_WFD_RTSP_CLOSED;
                return emit_rtsp_reply(reply_buf, reply_cap, reply_len, 200, "OK", p.cseq, NULL, NULL);
            }
        }
        (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 455,
                              "Method Not Valid In This State", p.cseq, NULL, NULL);
        return -EPROTO;
    }

    if (strcmp(p.method, "TEARDOWN") == 0) {
        if (s->session_id[0] != '\0' &&
            (!p.has_session || strcmp(p.session_id, s->session_id) != 0)) {
            (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 454, "Session Not Found",
                                  p.cseq, NULL, NULL);
            return -ENOENT;
        }
        s->state = LUME_WFD_RTSP_CLOSED;
        return emit_rtsp_reply(reply_buf, reply_cap, reply_len, 200, "OK", p.cseq, NULL, NULL);
    }

    (void)emit_rtsp_reply(reply_buf, reply_cap, reply_len, 501, "Not Implemented", p.cseq, NULL, NULL);
    return -ENOTSUP;
}

int lume_wfd_rtsp_build_next_request(LumeWfdRtspSession *s,
                                     char *out_buf,
                                     size_t out_cap,
                                     size_t *out_len) {
    if (!s || !out_buf || out_cap == 0u || !out_len) {
        return -EINVAL;
    }
    *out_len = 0u;
    out_buf[0] = '\0';

    int n = 0;
    uint32_t cseq = s->next_cseq;

    if (s->state == LUME_WFD_RTSP_M1_DONE) {
        n = snprintf(out_buf, out_cap,
                     "OPTIONS * RTSP/1.0\r\n"
                     "CSeq: %u\r\n"
                     "Require: org.wfa.wfd1.0\r\n"
                     "\r\n",
                     (unsigned)cseq);
        if (n < 0 || (size_t)n >= out_cap) {
            out_buf[0] = '\0';
            return -ENOBUFS;
        }
        s->pending_req_cseq = cseq;
        s->next_cseq++;
        s->state = LUME_WFD_RTSP_M2_SENT;
        *out_len = (size_t)n;
        return 1;
    }

    if (s->state == LUME_WFD_RTSP_M5_DONE) {
        if (s->presentation_url[0] == '\0') {
            return -EPROTO;
        }
        n = snprintf(out_buf, out_cap,
                     "SETUP %s RTSP/1.0\r\n"
                     "CSeq: %u\r\n"
                     "Transport: RTP/AVP/UDP;unicast;client_port=%u\r\n"
                     "\r\n",
                     s->presentation_url,
                     (unsigned)cseq,
                     (unsigned)s->client_rtp_port);
        if (n < 0 || (size_t)n >= out_cap) {
            out_buf[0] = '\0';
            return -ENOBUFS;
        }
        s->pending_req_cseq = cseq;
        s->next_cseq++;
        s->state = LUME_WFD_RTSP_M6_SENT;
        *out_len = (size_t)n;
        return 1;
    }

    if (s->state == LUME_WFD_RTSP_M6_DONE) {
        if (s->presentation_url[0] == '\0' || s->session_id[0] == '\0') {
            return -EPROTO;
        }
        n = snprintf(out_buf, out_cap,
                     "PLAY %s RTSP/1.0\r\n"
                     "CSeq: %u\r\n"
                     "Session: %s\r\n"
                     "\r\n",
                     s->presentation_url,
                     (unsigned)cseq,
                     s->session_id);
        if (n < 0 || (size_t)n >= out_cap) {
            out_buf[0] = '\0';
            return -ENOBUFS;
        }
        s->pending_req_cseq = cseq;
        s->next_cseq++;
        s->state = LUME_WFD_RTSP_M7_SENT;
        *out_len = (size_t)n;
        return 1;
    }

    return 0;
}

int lume_wfd_rtsp_build_teardown(LumeWfdRtspSession *s,
                                 char *out_buf,
                                 size_t out_cap,
                                 size_t *out_len) {
    if (!s || !out_buf || out_cap == 0u || !out_len) {
        return -EINVAL;
    }
    *out_len = 0u;
    out_buf[0] = '\0';

    if (s->state == LUME_WFD_RTSP_CLOSED) {
        return 0;
    }
    const char *uri = (s->presentation_url[0] != '\0') ? s->presentation_url : "*";
    uint32_t cseq = s->next_cseq;
    int n;
    if (s->session_id[0] != '\0') {
        n = snprintf(out_buf, out_cap,
                     "TEARDOWN %s RTSP/1.0\r\n"
                     "CSeq: %u\r\n"
                     "Session: %s\r\n"
                     "\r\n",
                     uri, (unsigned)cseq, s->session_id);
    } else {
        n = snprintf(out_buf, out_cap,
                     "TEARDOWN %s RTSP/1.0\r\n"
                     "CSeq: %u\r\n"
                     "\r\n",
                     uri, (unsigned)cseq);
    }
    if (n < 0 || (size_t)n >= out_cap) {
        out_buf[0] = '\0';
        return -ENOBUFS;
    }
    s->pending_req_cseq = cseq;
    s->next_cseq++;
    s->state = (s->presentation_url[0] != '\0') ? LUME_WFD_RTSP_TEARDOWN_SENT : LUME_WFD_RTSP_CLOSED;
    *out_len = (size_t)n;
    return 1;
}

const char *lume_wfd_rtsp_state_str(LumeWfdRtspState state) {
    switch (state) {
        case LUME_WFD_RTSP_INIT:          return "init";
        case LUME_WFD_RTSP_M1_DONE:       return "m1_done";
        case LUME_WFD_RTSP_M2_SENT:       return "m2_sent";
        case LUME_WFD_RTSP_M2_DONE:       return "m2_done";
        case LUME_WFD_RTSP_M3_DONE:       return "m3_done";
        case LUME_WFD_RTSP_M4_DONE:       return "m4_done";
        case LUME_WFD_RTSP_M5_DONE:       return "m5_done";
        case LUME_WFD_RTSP_M6_SENT:       return "m6_sent";
        case LUME_WFD_RTSP_M6_DONE:       return "m6_done";
        case LUME_WFD_RTSP_M7_SENT:       return "m7_sent";
        case LUME_WFD_RTSP_PLAYING:       return "playing";
        case LUME_WFD_RTSP_TEARDOWN_SENT: return "teardown_sent";
        case LUME_WFD_RTSP_CLOSED:        return "closed";
        default:                          return "unknown";
    }
}

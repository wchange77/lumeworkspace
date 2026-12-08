/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_ml_backend.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef LUME_HAVE_MOONLIGHT_COMMON_C
#include <Limelight.h>
#endif

/* ---- Stream Config Validation & >64 Slice Dispatcher ---- */

static bool bytes_all_zero(const uint8_t *buf, size_t len) {
    uint8_t acc = 0u;
    for (size_t i = 0u; i < len; i++) {
        acc = (uint8_t)(acc | buf[i]);
    }
    return acc == 0u;
}

static uint32_t default_scm_for_codec(LumeMlVideoCodec codec) {
    switch (codec) {
        case LUME_ML_CODEC_AV1:  return LUME_ML_SCM_AV1_MAIN8 | LUME_ML_SCM_HEVC | LUME_ML_SCM_H264;
        case LUME_ML_CODEC_H265: return LUME_ML_SCM_HEVC | LUME_ML_SCM_H264;
        case LUME_ML_CODEC_H264:
        default:                 return LUME_ML_SCM_H264;
    }
}

static bool is_local_ipv4(const uint8_t b[4]) {
    uint32_t addr = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                    ((uint32_t)b[2] << 8) | (uint32_t)b[3];
    /* 127.0.0.0/8 loopback, RFC 1918 (10/8, 172.16/12, 192.168/16), RFC 3927 link-local (169.254/16).
     * Excludes CGNAT/Tailscale 100.64.0.0/10 to match moonlight-common-c's remote MTU cap. */
    if ((addr & 0xFF000000u) == 0x7F000000u) return true;
    if ((addr & 0xFF000000u) == 0x0A000000u) return true;
    if ((addr & 0xFFF00000u) == 0xAC100000u) return true;
    if ((addr & 0xFFFF0000u) == 0xC0A80000u) return true;
    if ((addr & 0xFFFF0000u) == 0xA9FE0000u) return true;
    return false;
}

static bool is_loopback_v6(const uint8_t b[16]) {
    for (size_t i = 0u; i < 15u; i++) {
        if (b[i] != 0u) return false;
    }
    return b[15] == 1u;
}

static bool is_ipv4_mapped_v6(const uint8_t b[16]) {
    for (size_t i = 0u; i < 10u; i++) {
        if (b[i] != 0u) return false;
    }
    return b[10] == 0xFFu && b[11] == 0xFFu;
}

static bool is_well_known_nat64_v6(const uint8_t b[16]) {
    /* RFC 6052 well-known prefix 64:ff9b::/96 */
    if (b[0] == 0x00u && b[1] == 0x64u && b[2] == 0xFFu && b[3] == 0x9Bu &&
        b[4] == 0x00u && b[5] == 0x00u && b[6] == 0x00u && b[7] == 0x00u &&
        b[8] == 0x00u && b[9] == 0x00u && b[10] == 0x00u && b[11] == 0x00u) {
        return true;
    }
    /* RFC 8215 local-use NAT64 prefix 64:ff9b:1::/48 */
    if (b[0] == 0x00u && b[1] == 0x64u && b[2] == 0xFFu && b[3] == 0x9Bu &&
        b[4] == 0x00u && b[5] == 0x01u) {
        return true;
    }
    return false;
}

static bool parse_ipv6_literal(const char *addr, struct in6_addr *out) {
    if (!addr || !out) return false;
    const char *pct = strchr(addr, '%');
    if (!pct) {
        return inet_pton(AF_INET6, addr, out) == 1;
    }
    /* Scoped IPv6 literal from getnameinfo(NI_NUMERICHOST), e.g. "fe80::1%eth0". */
    if (pct == addr || pct[1] == '\0' || strchr(pct + 1, '%') != NULL) return false;
    size_t ip_len = (size_t)(pct - addr);
    char buf[INET6_ADDRSTRLEN];
    if (ip_len >= sizeof(buf)) return false;
    memcpy(buf, addr, ip_len);
    buf[ip_len] = '\0';
    return inet_pton(AF_INET6, buf, out) == 1;
}

/* Resolves LUME_ML_STREAM_CFG_AUTO purely locally (zero DNS) into LOCAL or REMOTE and applies
 * the remote MTU packet-size cap (1024 for IPv4/NAT64/non-numeric, 1184 for end-to-end IPv6).
 * Upstream moonlight-common-c's STREAM_CFG_AUTO runs a synchronous getaddrinfo("ipv4only.arpa.")
 * NAT64 probe on every IPv6 address that ignores LiInterruptConnection and would block QUIT /
 * hub-disconnect teardown if DNS is unresponsive.
 * shortcut: skips ipv4only.arpa. DNS discovery so custom ULA NAT64 prefixes are treated as LOCAL;
 * upgrade only if non-blocking cancellable NAT64 prefix discovery is ever required. */
static void resolve_auto_streaming_mode(const char *server_address,
                                        int *mode_out,
                                        uint32_t *packet_size_inout) {
    struct in_addr in4;
    if (inet_pton(AF_INET, server_address, &in4) == 1) {
        uint8_t b[4];
        memcpy(b, &in4, sizeof(b));
        if (is_local_ipv4(b)) {
            *mode_out = LUME_ML_STREAM_CFG_LOCAL;
        } else {
            *mode_out = LUME_ML_STREAM_CFG_REMOTE;
            if (*packet_size_inout > 1024u) *packet_size_inout = 1024u;
        }
        return;
    }

    struct in6_addr in6;
    if (parse_ipv6_literal(server_address, &in6)) {
        const uint8_t *b = in6.s6_addr;
        if (is_ipv4_mapped_v6(b)) {
            if (is_local_ipv4(b + 12)) {
                *mode_out = LUME_ML_STREAM_CFG_LOCAL;
            } else {
                *mode_out = LUME_ML_STREAM_CFG_REMOTE;
                if (*packet_size_inout > 1024u) *packet_size_inout = 1024u;
            }
            return;
        }
        bool is_link_local = (b[0] == 0xFEu && (b[1] & 0xC0u) == 0x80u); /* fe80::/10 */
        bool is_site_local = (b[0] == 0xFEu && (b[1] & 0xC0u) == 0xC0u); /* fec0::/10 */
        bool is_ula = ((b[0] & 0xFEu) == 0xFCu);                         /* fc00::/7 */
        if (is_loopback_v6(b) || is_link_local || is_site_local || is_ula) {
            *mode_out = LUME_ML_STREAM_CFG_LOCAL;
        } else {
            *mode_out = LUME_ML_STREAM_CFG_REMOTE;
            uint32_t cap = is_well_known_nat64_v6(b) ? 1024u : 1184u;
            if (*packet_size_inout > cap) *packet_size_inout = cap;
        }
        return;
    }

    /* Non-numeric fallback: never leave AUTO unresolved (conservative REMOTE + 1024 MTU cap). */
    *mode_out = LUME_ML_STREAM_CFG_REMOTE;
    if (*packet_size_inout > 1024u) *packet_size_inout = 1024u;
}

int lume_ml_stream_config_prepare(const LumeMlStreamConfig *in, LumeMlStreamConfig *out) {
    if (!in || !out) return -EINVAL;
    if (!in->server_address || in->server_address[0] == '\0') return -EINVAL;
    if (in->width == 0u || in->height == 0u || in->fps == 0u || in->bitrate_kbps == 0u) {
        return -EINVAL;
    }
    if (in->codec != LUME_ML_CODEC_H264 &&
        in->codec != LUME_ML_CODEC_H265 &&
        in->codec != LUME_ML_CODEC_AV1) {
        return -EINVAL;
    }
    if (bytes_all_zero(in->aes_key, sizeof(in->aes_key)) ||
        bytes_all_zero(in->aes_iv, sizeof(in->aes_iv))) {
        return -EINVAL;
    }

    LumeMlStreamConfig prep = *in;
    if (!prep.server_app_version || prep.server_app_version[0] == '\0') {
        prep.server_app_version = LUME_ML_DEFAULT_APP_VERSION;
    }
    if (prep.server_codec_mode_support == 0u) {
        prep.server_codec_mode_support = default_scm_for_codec(prep.codec);
    }
    if (prep.packet_size == 0u) {
        prep.packet_size = LUME_ML_DEFAULT_PACKET_SIZE;
    }
    if (prep.packet_size < LUME_ML_MIN_PACKET_SIZE ||
        prep.packet_size > LUME_ML_MAX_PACKET_SIZE) {
        return -EINVAL;
    }
    if (prep.encryption_flags == 0u) {
        prep.encryption_flags = LUME_ML_ENCFLG_ALL;
    }
    if (prep.streaming_remotely != LUME_ML_STREAM_CFG_AUTO &&
        prep.streaming_remotely != LUME_ML_STREAM_CFG_LOCAL &&
        prep.streaming_remotely != LUME_ML_STREAM_CFG_REMOTE) {
        return -EINVAL;
    }
    if (prep.streaming_remotely == LUME_ML_STREAM_CFG_AUTO) {
        resolve_auto_streaming_mode(prep.server_address, &prep.streaming_remotely, &prep.packet_size);
    }

    *out = prep;
    return 0;
}

int lume_ml_backend_dispatch_slices(int frame_number,
                                    int frame_type,
                                    uint64_t receive_time_us,
                                    uint64_t enqueue_time_us,
                                    uint64_t presentation_time_us,
                                    const uint8_t *const *slice_ptrs,
                                    const size_t *slice_lens,
                                    const int *slice_types,
                                    size_t slice_count,
                                    int (*submit_cb)(void *ctx, const LumeMlDecodeUnit *du),
                                    void *submit_ctx) {
    if (!submit_cb || !slice_ptrs || !slice_lens || !slice_types) {
        return LUME_ML_DR_NEED_IDR;
    }
    if (slice_count == 0u || slice_count > LUME_ML_MAX_DECODE_UNIT_ENTRIES) {
        return LUME_ML_DR_NEED_IDR;
    }

    LumeMlBufferEntry stack_entries[64];
    LumeMlBufferEntry *entries = stack_entries;
    LumeMlBufferEntry *heap_entries = NULL;
    if (slice_count > 64u) {
        heap_entries = (LumeMlBufferEntry *)calloc(slice_count, sizeof(*heap_entries));
        if (!heap_entries) return LUME_ML_DR_NEED_IDR;
        entries = heap_entries;
    }

    size_t full_len = 0u;
    for (size_t i = 0u; i < slice_count; i++) {
        entries[i].data = slice_ptrs[i];
        entries[i].length = slice_lens[i];
        entries[i].buffer_type = slice_types[i];
        entries[i].next = (i + 1u < slice_count) ? &entries[i + 1u] : NULL;
        full_len += slice_lens[i];
    }

    LumeMlDecodeUnit du;
    memset(&du, 0, sizeof(du));
    du.frame_number = frame_number;
    du.frame_type = frame_type;
    du.receive_time_us = receive_time_us;
    du.enqueue_time_us = enqueue_time_us;
    du.presentation_time_us = presentation_time_us;
    du.full_length = full_len;
    du.buffer_list = &entries[0];

    int rc = submit_cb(submit_ctx, &du);
    free(heap_entries);
    return rc;
}

/* ---- Built-in Thread-Safe Mock / Loopback Backend ---- */

static uint64_t mock_next_seq_locked(LumeMlMockBackend *m) {
    if (m->shared_seq_counter) {
        return __atomic_add_fetch(m->shared_seq_counter, 1u, __ATOMIC_SEQ_CST);
    }
    return ++m->local_seq_counter;
}

static void mock_record_locked(LumeMlMockBackend *m,
                               LumeMlMockEventKind kind,
                               int32_t a, int32_t b, int32_t c, int32_t d,
                               int32_t e, int32_t f, int32_t g,
                               const char *text, size_t text_len) {
    if (!m || m->event_count >= LUME_ML_MOCK_MAX_EVENTS) return;
    LumeMlMockEvent *ev = &m->events[m->event_count++];
    memset(ev, 0, sizeof(*ev));
    ev->seq = mock_next_seq_locked(m);
    ev->kind = kind;
    ev->a = a;
    ev->b = b;
    ev->c = c;
    ev->d = d;
    ev->e = e;
    ev->f = f;
    ev->g = g;
    if (text && text_len > 0u) {
        size_t cp = text_len < (sizeof(ev->text) - 1u) ? text_len : (sizeof(ev->text) - 1u);
        memcpy(ev->text, text, cp);
        ev->text[cp] = '\0';
    }
}

static int mock_start(void *ctx, const LumeMlStreamConfig *cfg, const LumeMlStreamCallbacks *cbs) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !cfg || !cbs) return -EINVAL;

    LumeMlStreamConfig prep;
    int rc = lume_ml_stream_config_prepare(cfg, &prep);
    if (rc != 0) return rc;

    /* Test seam: a slow connect that the runtime must be able to abort via interrupt_connection. */
    pthread_mutex_lock(&m->mu);
    uint32_t delay_ms = m->start_delay_ms;
    pthread_mutex_unlock(&m->mu);
    for (uint32_t waited = 0u; waited < delay_ms; waited += 2u) {
        pthread_mutex_lock(&m->mu);
        bool intr = m->interrupted;
        pthread_mutex_unlock(&m->mu);
        if (intr) return -ECANCELED;
        struct timespec ts = { 0, 2000000L };
        nanosleep(&ts, NULL);
    }

    pthread_mutex_lock(&m->mu);
    if (m->interrupted) {
        pthread_mutex_unlock(&m->mu);
        return -ECANCELED;
    }
    m->last_cfg = prep;
    /* The mock's strings are borrowed from the caller; keep none of them past this call. */
    m->last_cfg.server_address = NULL;
    m->last_cfg.server_app_version = NULL;
    m->last_cfg.server_gfe_version = NULL;
    m->last_cfg.rtsp_session_url = NULL;
    snprintf(m->last_server_address, sizeof(m->last_server_address), "%s",
             prep.server_address ? prep.server_address : "");
    snprintf(m->last_rtsp_url, sizeof(m->last_rtsp_url), "%s", prep.rtsp_session_url ? prep.rtsp_session_url : "");
    snprintf(m->last_gfe_version, sizeof(m->last_gfe_version), "%s", prep.server_gfe_version ? prep.server_gfe_version : "");
    snprintf(m->last_app_version, sizeof(m->last_app_version), "%s", prep.server_app_version ? prep.server_app_version : "");
    m->cbs = *cbs;
    m->connected = true;
    mock_record_locked(m, LUME_ML_MOCK_EV_START, (int32_t)prep.width, (int32_t)prep.height,
                       (int32_t)prep.fps, (int32_t)prep.codec, 0, 0, 0, NULL, 0u);
    LumeMlStreamCallbacks local_cbs = m->cbs;
    pthread_mutex_unlock(&m->mu);

    if (local_cbs.on_video_setup) {
        rc = local_cbs.on_video_setup(local_cbs.ctx, prep.codec, prep.width, prep.height, prep.fps);
        if (rc != 0) {
            pthread_mutex_lock(&m->mu);
            m->connected = false;
            pthread_mutex_unlock(&m->mu);
            return rc;
        }
    }
    if (local_cbs.on_audio_init) {
        LumeMlOpusConfig oc;
        memset(&oc, 0, sizeof(oc));
        oc.sample_rate_hz = 48000u;
        oc.channels = 2u;
        oc.streams = 1u;
        oc.coupled_streams = 1u;
        oc.samples_per_frame = 240u;
        oc.mapping[0] = 0u;
        oc.mapping[1] = 1u;
        rc = local_cbs.on_audio_init(local_cbs.ctx, &oc);
        if (rc != 0) {
            pthread_mutex_lock(&m->mu);
            m->connected = false;
            pthread_mutex_unlock(&m->mu);
            return rc;
        }
    }
    if (local_cbs.on_connection_started) {
        local_cbs.on_connection_started(local_cbs.ctx);
    }
    return 0;
}

static void mock_stop(void *ctx) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    mock_record_locked(m, LUME_ML_MOCK_EV_STOP, 0, 0, 0, 0, 0, 0, 0, NULL, 0u);
    bool was_connected = m->connected;
    m->connected = false;
    LumeMlStreamCallbacks local_cbs = m->cbs;
    pthread_mutex_unlock(&m->mu);

    if (was_connected) {
        if (local_cbs.on_video_cleanup) local_cbs.on_video_cleanup(local_cbs.ctx);
        if (local_cbs.on_audio_cleanup) local_cbs.on_audio_cleanup(local_cbs.ctx);
    }
}

static void mock_interrupt(void *ctx) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return;
    pthread_mutex_lock(&m->mu);
    mock_record_locked(m, LUME_ML_MOCK_EV_INTERRUPT, 0, 0, 0, 0, 0, 0, 0, NULL, 0u);
    m->interrupted = true;
    pthread_mutex_unlock(&m->mu);
}

static const char *mock_launch_query(void *ctx) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    return m ? m->launch_query : "";
}

static int mock_send_key(void *ctx, int16_t key_code, int8_t action, int8_t modifiers) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return -EINVAL;
    pthread_mutex_lock(&m->mu);
    if (!m->connected) {
        pthread_mutex_unlock(&m->mu);
        return -ENOTCONN;
    }
    if (m->inject_send_error != 0) {
        int err = m->inject_send_error;
        pthread_mutex_unlock(&m->mu);
        return err;
    }
    mock_record_locked(m, LUME_ML_MOCK_EV_KEY, key_code, action, modifiers, 0, 0, 0, 0, NULL, 0u);
    pthread_mutex_unlock(&m->mu);
    return 0;
}

static int mock_send_mouse_move(void *ctx, int16_t dx, int16_t dy) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return -EINVAL;
    pthread_mutex_lock(&m->mu);
    if (!m->connected) {
        pthread_mutex_unlock(&m->mu);
        return -ENOTCONN;
    }
    if (m->inject_send_error != 0) {
        int err = m->inject_send_error;
        pthread_mutex_unlock(&m->mu);
        return err;
    }
    mock_record_locked(m, LUME_ML_MOCK_EV_MOUSE_MOVE, dx, dy, 0, 0, 0, 0, 0, NULL, 0u);
    pthread_mutex_unlock(&m->mu);
    return 0;
}

static int mock_send_mouse_pos(void *ctx, int16_t x, int16_t y, int16_t ref_w, int16_t ref_h) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return -EINVAL;
    pthread_mutex_lock(&m->mu);
    if (!m->connected) {
        pthread_mutex_unlock(&m->mu);
        return -ENOTCONN;
    }
    if (m->inject_send_error != 0) {
        int err = m->inject_send_error;
        pthread_mutex_unlock(&m->mu);
        return err;
    }
    mock_record_locked(m, LUME_ML_MOCK_EV_MOUSE_POS, x, y, ref_w, ref_h, 0, 0, 0, NULL, 0u);
    pthread_mutex_unlock(&m->mu);
    return 0;
}

static int mock_send_mouse_btn(void *ctx, int8_t action, int button) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return -EINVAL;
    pthread_mutex_lock(&m->mu);
    if (!m->connected) {
        pthread_mutex_unlock(&m->mu);
        return -ENOTCONN;
    }
    if (m->inject_send_error != 0) {
        int err = m->inject_send_error;
        pthread_mutex_unlock(&m->mu);
        return err;
    }
    mock_record_locked(m, LUME_ML_MOCK_EV_MOUSE_BTN, action, button, 0, 0, 0, 0, 0, NULL, 0u);
    pthread_mutex_unlock(&m->mu);
    return 0;
}

static int mock_send_scroll(void *ctx, int8_t scroll_clicks) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return -EINVAL;
    pthread_mutex_lock(&m->mu);
    if (!m->connected) {
        pthread_mutex_unlock(&m->mu);
        return -ENOTCONN;
    }
    if (m->inject_send_error != 0) {
        int err = m->inject_send_error;
        pthread_mutex_unlock(&m->mu);
        return err;
    }
    mock_record_locked(m, LUME_ML_MOCK_EV_SCROLL, scroll_clicks, 0, 0, 0, 0, 0, 0, NULL, 0u);
    pthread_mutex_unlock(&m->mu);
    return 0;
}

static int mock_send_text(void *ctx, const char *text, size_t len) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m || !text) return -EINVAL;
    pthread_mutex_lock(&m->mu);
    if (!m->connected) {
        pthread_mutex_unlock(&m->mu);
        return -ENOTCONN;
    }
    if (m->inject_send_error != 0) {
        int err = m->inject_send_error;
        pthread_mutex_unlock(&m->mu);
        return err;
    }
    mock_record_locked(m, LUME_ML_MOCK_EV_TEXT, (int32_t)len, 0, 0, 0, 0, 0, 0, text, len);
    pthread_mutex_unlock(&m->mu);
    return 0;
}

static int mock_send_controller(void *ctx,
                                int32_t button_flags,
                                uint8_t left_trigger,
                                uint8_t right_trigger,
                                int16_t left_stick_x,
                                int16_t left_stick_y,
                                int16_t right_stick_x,
                                int16_t right_stick_y) {
    LumeMlMockBackend *m = (LumeMlMockBackend *)ctx;
    if (!m) return -EINVAL;
    pthread_mutex_lock(&m->mu);
    if (!m->connected) {
        pthread_mutex_unlock(&m->mu);
        return -ENOTCONN;
    }
    if (m->inject_send_error != 0) {
        int err = m->inject_send_error;
        pthread_mutex_unlock(&m->mu);
        return err;
    }
    mock_record_locked(m, LUME_ML_MOCK_EV_CONTROLLER, button_flags, (int32_t)left_trigger,
                       (int32_t)right_trigger, left_stick_x, left_stick_y,
                       right_stick_x, right_stick_y, NULL, 0u);
    pthread_mutex_unlock(&m->mu);
    return 0;
}

void lume_ml_mock_backend_init(LumeMlMockBackend *mock,
                               uint64_t *shared_seq_counter,
                               LumeMlBackendOps *out_ops) {
    if (!mock || !out_ops) return;
    memset(mock, 0, sizeof(*mock));
    (void)pthread_mutex_init(&mock->mu, NULL);
    mock->mu_init = true;
    mock->shared_seq_counter = shared_seq_counter;
    out_ops->name = "mock-loopback";
    out_ops->ctx = mock;
    out_ops->start_connection = mock_start;
    out_ops->stop_connection = mock_stop;
    out_ops->interrupt_connection = mock_interrupt;
    out_ops->launch_url_query_params = mock_launch_query;
    out_ops->send_keyboard_event = mock_send_key;
    out_ops->send_mouse_move_event = mock_send_mouse_move;
    out_ops->send_mouse_position_event = mock_send_mouse_pos;
    out_ops->send_mouse_button_event = mock_send_mouse_btn;
    out_ops->send_scroll_event = mock_send_scroll;
    out_ops->send_utf8_text_event = mock_send_text;
    out_ops->send_controller_event = mock_send_controller;
}

void lume_ml_mock_backend_destroy(LumeMlMockBackend *mock) {
    if (!mock) return;
    if (mock->mu_init) {
        pthread_mutex_destroy(&mock->mu);
        mock->mu_init = false;
    }
}

int lume_ml_mock_inject_video(LumeMlMockBackend *mock, const LumeMlDecodeUnit *du) {
    if (!mock || !du) return -EINVAL;
    pthread_mutex_lock(&mock->mu);
    bool conn = mock->connected;
    LumeMlStreamCallbacks local_cbs = mock->cbs;
    pthread_mutex_unlock(&mock->mu);
    if (!conn || !local_cbs.on_video_decode_unit) return -EINVAL;

    int rc = local_cbs.on_video_decode_unit(local_cbs.ctx, du);
    pthread_mutex_lock(&mock->mu);
    mock->last_decode_unit_rc = rc;
    if (rc == LUME_ML_DR_NEED_IDR) {
        mock->idr_requests_observed++;
    }
    pthread_mutex_unlock(&mock->mu);
    return rc;
}

int lume_ml_mock_inject_audio(LumeMlMockBackend *mock, const uint8_t *data, size_t len, bool is_opus) {
    if (!mock || !data || len == 0u) return -EINVAL;
    pthread_mutex_lock(&mock->mu);
    bool conn = mock->connected;
    LumeMlStreamCallbacks local_cbs = mock->cbs;
    pthread_mutex_unlock(&mock->mu);
    if (!conn || !local_cbs.on_audio_packet) return -EINVAL;

    local_cbs.on_audio_packet(local_cbs.ctx, data, len, is_opus);
    return 0;
}

void lume_ml_mock_inject_disconnect(LumeMlMockBackend *mock, int error_code) {
    if (!mock) return;
    pthread_mutex_lock(&mock->mu);
    LumeMlStreamCallbacks local_cbs = mock->cbs;
    pthread_mutex_unlock(&mock->mu);
    /* The terminate callback runs while sends still succeed, so a held key's release is observable. */
    if (local_cbs.on_connection_terminated) {
        local_cbs.on_connection_terminated(local_cbs.ctx, error_code);
    }
    pthread_mutex_lock(&mock->mu);
    mock->connected = false;
    pthread_mutex_unlock(&mock->mu);
}

/* ---- Real Upstream moonlight-common-c (Limelight.h) Backend Bridge ---- */

#ifdef LUME_HAVE_MOONLIGHT_COMMON_C

static pthread_mutex_t g_li_mu = PTHREAD_MUTEX_INITIALIZER;
static LumeMlStreamCallbacks g_li_cbs;

static LumeMlStreamCallbacks li_snapshot_cbs(void) {
    LumeMlStreamCallbacks snap;
    pthread_mutex_lock(&g_li_mu);
    snap = g_li_cbs;
    pthread_mutex_unlock(&g_li_mu);
    return snap;
}

static LumeMlVideoCodec li_format_to_codec(int video_format) {
    if ((video_format & VIDEO_FORMAT_MASK_AV1) != 0) return LUME_ML_CODEC_AV1;
    if ((video_format & VIDEO_FORMAT_MASK_H265) != 0) return LUME_ML_CODEC_H265;
    return LUME_ML_CODEC_H264;
}

static int li_dr_setup(int video_format, int width, int height, int redraw_rate, void *context, int dr_flags) {
    (void)context;
    (void)dr_flags;
    LumeMlStreamCallbacks cbs = li_snapshot_cbs();
    if (!cbs.on_video_setup) return 0;
    return cbs.on_video_setup(cbs.ctx, li_format_to_codec(video_format),
                              (uint32_t)width, (uint32_t)height, (uint32_t)redraw_rate);
}

static void li_dr_start(void) {}
static void li_dr_stop(void) {}

static void li_dr_cleanup(void) {
    LumeMlStreamCallbacks cbs = li_snapshot_cbs();
    if (cbs.on_video_cleanup) cbs.on_video_cleanup(cbs.ctx);
}

static int li_dr_submit_decode_unit(PDECODE_UNIT du) {
    LumeMlStreamCallbacks cbs = li_snapshot_cbs();
    if (!du || !cbs.on_video_decode_unit) return DR_OK;

    /* Count linked buffers first; fail closed on empty or excessive chains (>4096). */
    size_t count = 0u;
    for (PLENTRY e = du->bufferList; e != NULL; e = e->next) {
        count++;
        if (count > LUME_ML_MAX_DECODE_UNIT_ENTRIES) {
            return DR_NEED_IDR;
        }
    }
    if (count == 0u) return DR_NEED_IDR;

    /* Fast path: <= 64 slices on stack; > 64 slices dynamically allocated (zero silent truncation). */
    LumeMlBufferEntry stack_entries[64];
    LumeMlBufferEntry *entries = stack_entries;
    LumeMlBufferEntry *heap_entries = NULL;
    if (count > 64u) {
        heap_entries = (LumeMlBufferEntry *)calloc(count, sizeof(*heap_entries));
        if (!heap_entries) return DR_NEED_IDR;
        entries = heap_entries;
    }

    size_t idx = 0u;
    for (PLENTRY e = du->bufferList; e != NULL && idx < count; e = e->next, idx++) {
        entries[idx].data = (const uint8_t *)e->data;
        entries[idx].length = (e->length > 0) ? (size_t)e->length : 0u;
        entries[idx].buffer_type = e->bufferType;
        entries[idx].next = (idx + 1u < count) ? &entries[idx + 1u] : NULL;
    }

    LumeMlDecodeUnit ml_du;
    memset(&ml_du, 0, sizeof(ml_du));
    ml_du.frame_number = du->frameNumber;
    ml_du.frame_type = (du->frameType == FRAME_TYPE_IDR) ? LUME_ML_FRAME_TYPE_IDR : LUME_ML_FRAME_TYPE_PFRAME;
    ml_du.receive_time_us = du->receiveTimeUs;
    ml_du.enqueue_time_us = du->enqueueTimeUs;
    ml_du.presentation_time_us = du->presentationTimeUs;
    ml_du.full_length = (du->fullLength > 0) ? (size_t)du->fullLength : 0u;
    ml_du.buffer_list = &entries[0];

    int rc = cbs.on_video_decode_unit(cbs.ctx, &ml_du);
    free(heap_entries);
    return (rc == LUME_ML_DR_OK) ? DR_OK : DR_NEED_IDR;
}

static int li_ar_init(int audio_config, const POPUS_MULTISTREAM_CONFIGURATION opus_cfg,
                      void *context, int ar_flags) {
    (void)audio_config;
    (void)context;
    (void)ar_flags;
    LumeMlStreamCallbacks cbs = li_snapshot_cbs();
    if (!cbs.on_audio_init) return 0;
    /* Hand the host's real Opus layout over (never assume stereo): the decoder must be built from it. */
    LumeMlOpusConfig oc;
    memset(&oc, 0, sizeof(oc));
    if (opus_cfg) {
        oc.sample_rate_hz = (uint32_t)opus_cfg->sampleRate;
        oc.channels = (uint32_t)opus_cfg->channelCount;
        oc.streams = (uint32_t)opus_cfg->streams;
        oc.coupled_streams = (uint32_t)opus_cfg->coupledStreams;
        oc.samples_per_frame = (uint32_t)opus_cfg->samplesPerFrame;
        for (size_t i = 0u; i < LUME_ML_OPUS_MAX_CHANNELS && i < sizeof(opus_cfg->mapping); i++) {
            oc.mapping[i] = opus_cfg->mapping[i];
        }
    } else {
        oc.sample_rate_hz = 48000u;
        oc.channels = 2u;
        oc.streams = 1u;
        oc.coupled_streams = 1u;
        oc.samples_per_frame = 240u;
        oc.mapping[1] = 1u;
    }
    return cbs.on_audio_init(cbs.ctx, &oc);
}

static void li_ar_start(void) {}
static void li_ar_stop(void) {}

static void li_ar_cleanup(void) {
    LumeMlStreamCallbacks cbs = li_snapshot_cbs();
    if (cbs.on_audio_cleanup) cbs.on_audio_cleanup(cbs.ctx);
}

static void li_ar_decode_and_play(char *sample_data, int sample_length) {
    LumeMlStreamCallbacks cbs = li_snapshot_cbs();
    if (!sample_data || sample_length <= 0 || !cbs.on_audio_packet) return;
    cbs.on_audio_packet(cbs.ctx, (const uint8_t *)sample_data, (size_t)sample_length, true);
}

static void li_cl_started(void) {
    LumeMlStreamCallbacks cbs = li_snapshot_cbs();
    if (cbs.on_connection_started) cbs.on_connection_started(cbs.ctx);
}

static void li_cl_terminated(int error_code) {
    LumeMlStreamCallbacks cbs = li_snapshot_cbs();
    if (cbs.on_connection_terminated) cbs.on_connection_terminated(cbs.ctx, error_code);
}

static int li_start(void *ctx, const LumeMlStreamConfig *cfg, const LumeMlStreamCallbacks *cbs) {
    (void)ctx;
    if (!cfg || !cbs) return -EINVAL;

    LumeMlStreamConfig prep;
    int rc = lume_ml_stream_config_prepare(cfg, &prep);
    if (rc != 0) return rc;

    pthread_mutex_lock(&g_li_mu);
    g_li_cbs = *cbs;
    pthread_mutex_unlock(&g_li_mu);

    SERVER_INFORMATION srv;
    LiInitializeServerInformation(&srv);
    srv.address = prep.server_address;
    srv.serverInfoAppVersion = prep.server_app_version;
    srv.serverInfoGfeVersion = (prep.server_gfe_version && prep.server_gfe_version[0] != '\0')
                                   ? prep.server_gfe_version
                                   : NULL;
    srv.rtspSessionUrl = prep.rtsp_session_url;
    srv.serverCodecModeSupport = (int)prep.server_codec_mode_support;

    STREAM_CONFIGURATION sc;
    LiInitializeStreamConfiguration(&sc);
    sc.width = (int)prep.width;
    sc.height = (int)prep.height;
    sc.fps = (int)prep.fps;
    sc.bitrate = (int)prep.bitrate_kbps;
    sc.packetSize = (int)prep.packet_size;
    sc.clientRefreshRateX100 = (int)(prep.fps * 100u);
    if (prep.streaming_remotely == LUME_ML_STREAM_CFG_LOCAL) {
        sc.streamingRemotely = STREAM_CFG_LOCAL;
    } else {
        /* lume_ml_stream_config_prepare() always resolves AUTO locally without DNS; never pass
         * STREAM_CFG_AUTO to LiStartConnection (it triggers synchronous ipv4only.arpa. DNS on IPv6). */
        sc.streamingRemotely = STREAM_CFG_REMOTE;
    }
    sc.encryptionFlags = (int)prep.encryption_flags;
    sc.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    if (prep.codec == LUME_ML_CODEC_AV1) {
        sc.supportedVideoFormats = VIDEO_FORMAT_AV1_MAIN8;
    } else if (prep.codec == LUME_ML_CODEC_H265) {
        sc.supportedVideoFormats = VIDEO_FORMAT_H265;
    } else {
        sc.supportedVideoFormats = VIDEO_FORMAT_H264;
    }
    memcpy(sc.remoteInputAesKey, prep.aes_key, sizeof(sc.remoteInputAesKey));
    memcpy(sc.remoteInputAesIv, prep.aes_iv, sizeof(sc.remoteInputAesIv));

    DECODER_RENDERER_CALLBACKS dr;
    LiInitializeVideoCallbacks(&dr);
    dr.setup = li_dr_setup;
    dr.start = li_dr_start;
    dr.stop = li_dr_stop;
    dr.cleanup = li_dr_cleanup;
    dr.submitDecodeUnit = li_dr_submit_decode_unit;
    dr.capabilities = CAPABILITY_DIRECT_SUBMIT;

    AUDIO_RENDERER_CALLBACKS ar;
    LiInitializeAudioCallbacks(&ar);
    ar.init = li_ar_init;
    ar.start = li_ar_start;
    ar.stop = li_ar_stop;
    ar.cleanup = li_ar_cleanup;
    ar.decodeAndPlaySample = li_ar_decode_and_play;
    ar.capabilities = CAPABILITY_DIRECT_SUBMIT;

    CONNECTION_LISTENER_CALLBACKS cl;
    LiInitializeConnectionCallbacks(&cl);
    cl.connectionStarted = li_cl_started;
    cl.connectionTerminated = li_cl_terminated;

    int start_rc = LiStartConnection(&srv, &sc, &cl, &dr, &ar, NULL, 0, NULL, 0);
    if (start_rc != 0) {
        pthread_mutex_lock(&g_li_mu);
        memset(&g_li_cbs, 0, sizeof(g_li_cbs));
        pthread_mutex_unlock(&g_li_mu);
    }
    return start_rc;
}

static void li_stop(void *ctx) {
    (void)ctx;
    LiStopConnection();
    pthread_mutex_lock(&g_li_mu);
    memset(&g_li_cbs, 0, sizeof(g_li_cbs));
    pthread_mutex_unlock(&g_li_mu);
}

static void li_interrupt(void *ctx) {
    (void)ctx;
    LiInterruptConnection();
}

static const char *li_launch_query(void *ctx) {
    (void)ctx;
    const char *q = LiGetLaunchUrlQueryParameters();
    return q ? q : "";
}

static int li_send_key(void *ctx, int16_t key_code, int8_t action, int8_t modifiers) {
    (void)ctx;
    return LiSendKeyboardEvent((short)key_code, (char)action, (char)modifiers);
}

static int li_send_mouse_move(void *ctx, int16_t dx, int16_t dy) {
    (void)ctx;
    return LiSendMouseMoveEvent((short)dx, (short)dy);
}

static int li_send_mouse_pos(void *ctx, int16_t x, int16_t y, int16_t ref_w, int16_t ref_h) {
    (void)ctx;
    return LiSendMousePositionEvent((short)x, (short)y, (short)ref_w, (short)ref_h);
}

static int li_send_mouse_btn(void *ctx, int8_t action, int button) {
    (void)ctx;
    return LiSendMouseButtonEvent((char)action, button);
}

static int li_send_scroll(void *ctx, int8_t scroll_clicks) {
    (void)ctx;
    return LiSendScrollEvent((signed char)scroll_clicks);
}

static int li_send_text(void *ctx, const char *text, size_t len) {
    (void)ctx;
    return LiSendUtf8TextEvent(text, (unsigned int)len);
}

static int li_send_controller(void *ctx, int32_t button_flags, uint8_t lt, uint8_t rt,
                              int16_t lx, int16_t ly, int16_t rx, int16_t ry) {
    (void)ctx;
    return LiSendControllerEvent((int)button_flags, lt, rt, lx, ly, rx, ry);
}

bool lume_ml_has_limelight_backend(void) {
    return true;
}

int lume_ml_limelight_backend_init(LumeMlBackendOps *out_ops) {
    if (!out_ops) return -EINVAL;
    out_ops->name = "moonlight-common-c";
    out_ops->ctx = NULL;
    out_ops->start_connection = li_start;
    out_ops->stop_connection = li_stop;
    out_ops->interrupt_connection = li_interrupt;
    out_ops->launch_url_query_params = li_launch_query;
    out_ops->send_keyboard_event = li_send_key;
    out_ops->send_mouse_move_event = li_send_mouse_move;
    out_ops->send_mouse_position_event = li_send_mouse_pos;
    out_ops->send_mouse_button_event = li_send_mouse_btn;
    out_ops->send_scroll_event = li_send_scroll;
    out_ops->send_utf8_text_event = li_send_text;
    out_ops->send_controller_event = li_send_controller;
    return 0;
}

#else

bool lume_ml_has_limelight_backend(void) {
    return false;
}

int lume_ml_limelight_backend_init(LumeMlBackendOps *out_ops) {
    (void)out_ops;
    return -ENOTSUP;
}

#endif

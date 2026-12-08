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

#include "runtime.h"

#include "cli.h"
#include "hub_bus.h"
#include "laf1_egress.h"
#include "lume_ml_crypto.h"
#include "lume_ml_lifecycle.h"
#include "ml_internal.h"
#include "opus_decode.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RT_POLL_MS 20            /* main loop tick: the hub gives a command 500 ms to be acked */
#define RT_HUB_TIMEOUT_MS 3000   /* one hub round trip while nothing else is pending */
#define RT_HB_SEND_MS 150        /* heartbeats are fire-and-forget inside the loop */
#define RT_ACK_SEND_MS 300       /* answering a hub command */
#define RT_MEDIA_RETRY_MS 250
#define RT_MEDIA_GIVEUP_MS 10000
#define RT_INTERRUPT_EVERY_MS 40 /* an interrupt that lands before LiStartConnection starts is lost: repeat */
#define RT_DEFAULT_CONSENT_MS 120000u

/* ---- State machine ---- */

#define BIT(s) (1u << (unsigned)(s))

static const unsigned k_next[LUME_ML_RT_STATE_COUNT] = {
    [LUME_ML_RT_STARTING] = BIT(LUME_ML_RT_AWAIT_CONSENT) | BIT(LUME_ML_RT_DRAINING) | BIT(LUME_ML_RT_STOPPED),
    [LUME_ML_RT_AWAIT_CONSENT] = BIT(LUME_ML_RT_LAUNCHING) | BIT(LUME_ML_RT_DRAINING),
    [LUME_ML_RT_LAUNCHING] = BIT(LUME_ML_RT_CONNECTING) | BIT(LUME_ML_RT_DRAINING),
    [LUME_ML_RT_CONNECTING] = BIT(LUME_ML_RT_STREAMING) | BIT(LUME_ML_RT_DRAINING),
    [LUME_ML_RT_STREAMING] = BIT(LUME_ML_RT_DRAINING),
    [LUME_ML_RT_DRAINING] = BIT(LUME_ML_RT_STOPPED),
    [LUME_ML_RT_STOPPED] = 0u,
};

bool lume_ml_rt_transition_allowed(LumeMlRtState from, LumeMlRtState to) {
    if ((unsigned)from >= LUME_ML_RT_STATE_COUNT || (unsigned)to >= LUME_ML_RT_STATE_COUNT) return false;
    return (k_next[from] & BIT(to)) != 0u;
}

const char *lume_ml_rt_state_name(LumeMlRtState s) {
    static const char *const names[LUME_ML_RT_STATE_COUNT] = {
        "starting", "await_consent", "launching", "connecting", "streaming", "draining", "stopped"
    };
    return (unsigned)s < LUME_ML_RT_STATE_COUNT ? names[s] : "?";
}

typedef struct {
    const char *reason;
    const char *detail;
    int exit_status;
} RtReasonInfo;

static const RtReasonInfo k_reasons[LUME_ML_RT_REASON_COUNT] = {
    [LUME_ML_RT_REASON_NONE] = { "none", NULL, 0 },
    [LUME_ML_RT_REASON_NOT_ENABLED] = { "not_enabled", NULL, 2 },
    [LUME_ML_RT_REASON_USAGE] = { "usage", NULL, 2 },
    [LUME_ML_RT_REASON_UNPAIRED] = { "refused", "unpaired", 3 },
    [LUME_ML_RT_REASON_CERT_MISMATCH] = { "refused", "cert_mismatch", 3 },
    [LUME_ML_RT_REASON_HOST_ID_MISMATCH] = { "refused", "host_id_mismatch", 3 },
    [LUME_ML_RT_REASON_TRUST_STORE] = { "refused", "trust_store", 3 },
    [LUME_ML_RT_REASON_HOST_BUSY] = { "host_busy", NULL, 3 },
    [LUME_ML_RT_REASON_CONSENT_DENIED] = { "consent_denied", NULL, 3 },
    [LUME_ML_RT_REASON_CONSENT_TIMEOUT] = { "consent_timeout", NULL, 3 },
    [LUME_ML_RT_REASON_HUB_UNAVAILABLE] = { "hub_unavailable", NULL, 1 },
    [LUME_ML_RT_REASON_HUB_AUTH] = { "hub_auth", NULL, 1 },
    [LUME_ML_RT_REASON_HUB_REJECTED] = { "hub_rejected", NULL, 1 },
    [LUME_ML_RT_REASON_HUB_LOST] = { "hub_lost", NULL, 1 },
    [LUME_ML_RT_REASON_HOST_UNREACHABLE] = { "host_unreachable", NULL, 1 },
    [LUME_ML_RT_REASON_HOST_ERROR] = { "host_error", NULL, 1 },
    [LUME_ML_RT_REASON_LAUNCH_FAILED] = { "launch_failed", NULL, 1 },
    [LUME_ML_RT_REASON_CONNECT_FAILED] = { "connect_failed", NULL, 1 },
    [LUME_ML_RT_REASON_MEDIA_UNAVAILABLE] = { "media_unavailable", NULL, 1 },
    [LUME_ML_RT_REASON_HOST_DISCONNECTED] = { "host_disconnected", NULL, 1 },
    [LUME_ML_RT_REASON_RESOURCE_LIMIT] = { "resource_limit", NULL, 1 },
    [LUME_ML_RT_REASON_INTERNAL] = { "internal", NULL, 1 },
    [LUME_ML_RT_REASON_EVICTED] = { "evicted", NULL, 0 },
    [LUME_ML_RT_REASON_QUIT] = { "quit", NULL, 0 },
    [LUME_ML_RT_REASON_CONTROL_CLOSED] = { "control_closed", NULL, 0 },
};

const char *lume_ml_rt_reason_name(LumeMlRtReason r) {
    return (unsigned)r < LUME_ML_RT_REASON_COUNT ? k_reasons[r].reason : "internal";
}

const char *lume_ml_rt_reason_detail(LumeMlRtReason r) {
    return (unsigned)r < LUME_ML_RT_REASON_COUNT ? k_reasons[r].detail : NULL;
}

int lume_ml_rt_reason_exit_status(LumeMlRtReason r) {
    return (unsigned)r < LUME_ML_RT_REASON_COUNT ? k_reasons[r].exit_status : 1;
}

/* ---- Runtime object ---- */

typedef struct LumeMlRuntime {
    const LumeMlRuntimeConfig *cfg;
    atomic_int state;
    LumeMlRtReason reason; /* first reason wins; set only on the main thread */
    int reason_code;

    /* effective configuration */
    uint32_t width, height, fps, bitrate_kbps, consent_ms, hb_ms;
    LumeMlVideoCodec codec;
    char label[LUME_ML_BUS_LABEL_MAX + 1u];
    LumeMlAdapterManifest manifest;

    /* trust and host */
    LumeMlTrustStore store;
    LumeMlTrustedHost trusted;
    char client_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    LumeMlGsHost host;
    LumeMlGsServerInfo info;
    uint32_t app_id;
    bool resume;

    /* hub */
    LumeMlHubKey *key;
    LumeMlHubConn *ctrl;
    LumeMlHubConn *attach;
    LumeMlLineBuf *ctl_lb;
    bool ctl_open;

    /* session */
    LumeMlAdapter ad;
    bool ad_init;
    LumeMlAudioPipeline ap;
    bool ap_init;
    LumeMlLaf1Egress *laf1;
    _Atomic(LumeMlOpusDecoder *) opus;
    LumeMlVideoPipeline *vp;
    atomic_bool attached;
    char req_id[LUME_ML_REQ_ID_MAX + 1u];
    bool evict_acked;

    /* connect worker */
    pthread_t worker;
    bool worker_started;
    atomic_int worker_done;
    int worker_rc;
    volatile int launch_cancel;
    char decision_line[LUME_ML_HUB_LINE_MAX + 1u];
    size_t decision_len;

    atomic_int host_terminated;
    atomic_int host_term_code;

    uint64_t consent_deadline_ms;
    uint64_t next_hb_ms;
    uint64_t next_media_try_ms;
    uint64_t media_giveup_ms;
    bool media_ready;
} LumeMlRuntime;

static LumeMlRtState rt_state(LumeMlRuntime *rt) {
    return (LumeMlRtState)atomic_load(&rt->state);
}

static bool rt_to(LumeMlRuntime *rt, LumeMlRtState to) {
    int from = atomic_load(&rt->state);
    for (;;) {
        if (!lume_ml_rt_transition_allowed((LumeMlRtState)from, to)) return false;
        if (atomic_compare_exchange_weak(&rt->state, &from, (int)to)) return true;
    }
}

static void rt_cancel_launch(LumeMlRuntime *rt) {
    __atomic_store_n(&rt->launch_cancel, 1, __ATOMIC_RELEASE);
}

static bool rt_launch_cancelled(const LumeMlRuntime *rt) {
    if (__atomic_load_n(&rt->launch_cancel, __ATOMIC_ACQUIRE) != 0) return true;
    if (rt->cfg && rt->cfg->stop_flag && *rt->cfg->stop_flag != 0) return true;
    return false;
}

/* Records why the session ends (the first call wins); the loop leaves as soon as it is set. */
static void rt_stop(LumeMlRuntime *rt, LumeMlRtReason reason, int code) {
    rt_cancel_launch(rt);
    if (rt->reason != LUME_ML_RT_REASON_NONE) return;
    rt->reason = reason;
    rt->reason_code = code;
}

static bool rt_stopping(const LumeMlRuntime *rt) {
    return rt->reason != LUME_ML_RT_REASON_NONE;
}

/* ---- Output: events and heartbeats ---- */

static void write_all(int fd, const char *s, size_t n) {
    while (n > 0u) {
        ssize_t w = write(fd, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return; /* events are best effort; the parent may be gone */
        s += w;
        n -= (size_t)w;
    }
}

static void emit_event(int fd, const char *json) {
    if (fd < 0) return;
    char line[512];
    int n = snprintf(line, sizeof(line), "%s\n", json);
    if (n > 0 && (size_t)n < sizeof(line)) write_all(fd, line, (size_t)n);
}

static void emit_stopped(int fd, LumeMlRtReason reason, int code) {
    char buf[256];
    const char *detail = lume_ml_rt_reason_detail(reason);
    int n = snprintf(buf, sizeof(buf), "{\"event\":\"stopped\",\"reason\":\"%s\"", lume_ml_rt_reason_name(reason));
    if (detail && n > 0 && (size_t)n < sizeof(buf)) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, ",\"detail\":\"%s\"", detail);
    }
    if (code != 0 && n > 0 && (size_t)n < sizeof(buf)) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, ",\"code\":%d", code);
    }
    if (n > 0 && (size_t)n < sizeof(buf)) snprintf(buf + n, sizeof(buf) - (size_t)n, "}");
    emit_event(fd, buf);
}

static LumeMlAdapterState hb_state_for(LumeMlRtState s) {
    switch (s) {
        case LUME_ML_RT_STREAMING: return LUME_ML_STATE_ACTIVE;
        case LUME_ML_RT_DRAINING: return LUME_ML_STATE_DRAINING;
        case LUME_ML_RT_STOPPED: return LUME_ML_STATE_STOPPED;
        default: return LUME_ML_STATE_STARTING;
    }
}

static bool rt_format_hb(LumeMlRuntime *rt, char *out, size_t cap) {
    LumeMlHeartbeat hb;
    memset(&hb, 0, sizeof(hb));
    snprintf(hb.adapter, sizeof(hb.adapter), "%s", LUME_ML_ADAPTER_NAME);
    hb.state = hb_state_for(rt_state(rt));
    hb.auth_strength = LUME_ML_AUTH_NONE;
    if (rt->ad_init) {
        pthread_mutex_lock(&rt->ad.mu);
        hb.auth_strength = rt->ad.lifecycle.active_auth_strength;
        hb.active_tiles = rt->ad.lifecycle.active_tiles;
        pthread_mutex_unlock(&rt->ad.mu);
    }
    (void)lume_ml_sample_resources(&hb.rss_mb, &hb.open_fds);
    return lume_ml_format_heartbeat_json(&hb, out, cap, NULL) == 0;
}

/* Waits for the hub's ack: only used while nothing else needs servicing (start-up, tear-down). */
static void rt_hb_sync(LumeMlRuntime *rt, int timeout_ms) {
    char msg[320];
    if (!rt->ctrl || !rt_format_hb(rt, msg, sizeof(msg))) return;
    (void)lume_ml_hub_request_ack(rt->ctrl, msg, timeout_ms, NULL, 0u);
}

/* Inside the loop a heartbeat must not stall the attach connection: send it, drop the ack later. */
static void rt_hb_async(LumeMlRuntime *rt) {
    char msg[320];
    if (!rt->ctrl || !rt_format_hb(rt, msg, sizeof(msg))) return;
    int rc = lume_ml_hub_send(rt->ctrl, msg, RT_HB_SEND_MS);
    if (rc == -EPIPE || rc == -ECONNRESET) rt_stop(rt, LUME_ML_RT_REASON_HUB_LOST, -rc);
}

/* ---- Small helpers ---- */

static bool label_ok(const char *s) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > LUME_ML_BUS_LABEL_MAX || !lume_ml_is_valid_utf8(s, len)) return false;
    bool visible = false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c == 0x7Fu) return false;
        if (c != ' ') visible = true;
    }
    return visible;
}

/* GameStream client error -> why the session ends (see lume_ml_gamestream.h). */
static LumeMlRtReason host_error_reason(int rc) {
    switch (rc) {
        case -EPERM: return LUME_ML_RT_REASON_CERT_MISMATCH;
        case -EACCES: return LUME_ML_RT_REASON_UNPAIRED;
        case -EBUSY: return LUME_ML_RT_REASON_HOST_BUSY;
        case -ECONNREFUSED:
        case -ETIMEDOUT:
        case -ECANCELED:
        case -EHOSTUNREACH:
        case -ENETUNREACH: return LUME_ML_RT_REASON_HOST_UNREACHABLE;
        default: return LUME_ML_RT_REASON_HOST_ERROR;
    }
}

/* ---- Hooks the adapter and the audio pipeline call back into ---- */

static int rt_launch_hook(void *ctx, const LumeMlLaunchRequest *req, LumeMlLaunchResult *out) {
    LumeMlRuntime *rt = (LumeMlRuntime *)ctx;
    if (rt_launch_cancelled(rt)) return -ECANCELED;
    const LumeMlRuntimeConfig *cfg = rt->cfg;
    LumeMlGsLaunchRequest greq;
    memset(&greq, 0, sizeof(greq));
    greq.app_id = rt->app_id;
    greq.width = req->width;
    greq.height = req->height;
    greq.fps = req->fps;
    memcpy(greq.ri_key, req->ri_key, sizeof(greq.ri_key));
    greq.ri_key_id = req->ri_key_id;
    greq.resume = rt->resume;
    greq.surround_audio_info = LUME_ML_GS_SURROUND_INFO_STEREO;
    greq.extra_query = req->query_params;
    greq.cancel_flag = &rt->launch_cancel;
    LumeMlGsLaunchResult gres;
    memset(&gres, 0, sizeof(gres));
    int rc = cfg->host_ops->launch(&rt->host, cfg->identity, rt->trusted.server_cert_fp, &greq, &gres);
    lume_ml_secure_zero(greq.ri_key, sizeof(greq.ri_key));
    if (rc != 0) return rc;
    /* Never proceed to streaming connect once shutdown or cancellation has begun. */
    if (rt_launch_cancelled(rt) || !rt_to(rt, LUME_ML_RT_CONNECTING) || rt_launch_cancelled(rt)) {
        return -ECANCELED;
    }
    snprintf(out->rtsp_session_url, sizeof(out->rtsp_session_url), "%s", gres.rtsp_session_url);
    snprintf(out->server_app_version, sizeof(out->server_app_version), "%s", rt->info.app_version);
    snprintf(out->server_gfe_version, sizeof(out->server_gfe_version), "%s", rt->info.gfe_version);
    out->server_codec_mode_support = rt->info.codec_mode_support;
    return 0;
}

static int rt_audio_init_hook(void *ctx, const LumeMlOpusConfig *oc) {
    LumeMlRuntime *rt = (LumeMlRuntime *)ctx;
    LumeMlOpusDecoder *dec = NULL;
    int rc = lume_ml_opus_decoder_create(oc, &dec);
    if (rc == -ENOTSUP) return 0; /* no libopus in this build: only PCM sources can play */
    if (rc != 0) return rc;
    lume_ml_opus_decoder_destroy(atomic_exchange(&rt->opus, dec));
    return 0;
}

static int rt_opus_decode_cb(void *ctx, const uint8_t *data, size_t len, int16_t *pcm, size_t max_frames) {
    LumeMlRuntime *rt = (LumeMlRuntime *)ctx;
    LumeMlOpusDecoder *dec = atomic_load(&rt->opus);
    if (!dec) return -EAGAIN;
    return lume_ml_opus_decode(dec, data, len, pcm, max_frames);
}

static int rt_audio_sink(void *ctx, const LumeAudioFrame *frame) {
    LumeMlRuntime *rt = (LumeMlRuntime *)ctx;
    /* Nothing leaves before the hub owns the tile, and only with an audio socket configured. */
    if (!rt->laf1 || !atomic_load(&rt->attached)) return 0;
    return lume_ml_laf1_send_frame(rt->laf1, frame);
}

static void rt_terminated_hook(void *ctx, int error_code) {
    LumeMlRuntime *rt = (LumeMlRuntime *)ctx;
    atomic_store(&rt->host_term_code, error_code);
    atomic_store(&rt->host_terminated, 1);
}

static void rt_evict_released_hook(void *ctx) {
    LumeMlRuntime *rt = (LumeMlRuntime *)ctx;
    /* release_all is flushed: answer the hub now, before the (possibly slow) backend stop. */
    if (rt->attach && lume_ml_hub_send_ack(rt->attach, true, NULL, RT_ACK_SEND_MS) == 0) {
        rt->evict_acked = true;
    }
}

/* ---- Steps 1 to 3: trust, hub, host ---- */

static bool rt_step_trust(LumeMlRuntime *rt) {
    const LumeMlRuntimeConfig *cfg = rt->cfg;
    int rc = lume_ml_trust_store_init(&rt->store, cfg->state_dir);
    if (rc == 0) rc = lume_ml_trust_store_load(&rt->store);
    if (rc != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_TRUST_STORE, -rc);
        return false;
    }
    const LumeMlTrustedHost *th = lume_ml_trust_store_find(&rt->store, cfg->host_id);
    if (!th) {
        rt_stop(rt, LUME_ML_RT_REASON_UNPAIRED, 0);
        return false;
    }
    rt->trusted = *th;
    rc = cfg->host_ops->identity_cert_fp(cfg->identity, rt->client_fp);
    if (rc != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_UNPAIRED, -rc);
        return false;
    }
    /* The pairing was made with another client certificate (identity regenerated): the host would
     * not know us any more, and the trust record no longer describes who we are. */
    if (!lume_ml_consttime_eq((const uint8_t *)rt->client_fp, (const uint8_t *)rt->trusted.client_cert_fp,
                              LUME_ML_SHA256_HEX_LEN)) {
        rt_stop(rt, LUME_ML_RT_REASON_UNPAIRED, 0);
        return false;
    }
    return true;
}

static bool rt_step_hub(LumeMlRuntime *rt) {
    const LumeMlRuntimeConfig *cfg = rt->cfg;
    int rc = lume_ml_hub_key_load(cfg->hub_keyfile, &rt->key);
    if (rc != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_HUB_AUTH, -rc);
        return false;
    }
    rc = lume_ml_hub_connect(cfg->hub_socket, rt->key, RT_HUB_TIMEOUT_MS, &rt->ctrl);
    if (rc != 0) {
        rt_stop(rt, rc == -EACCES ? LUME_ML_RT_REASON_HUB_AUTH : LUME_ML_RT_REASON_HUB_UNAVAILABLE, -rc);
        return false;
    }
    rt_hb_sync(rt, RT_HUB_TIMEOUT_MS); /* "starting", auth none */
    return true;
}

static bool rt_step_host(LumeMlRuntime *rt) {
    const LumeMlRuntimeConfig *cfg = rt->cfg;
    const char *fp = rt->trusted.server_cert_fp;

    int rc = cfg->host_ops->serverinfo(&rt->host, cfg->identity, fp, &rt->info);
    if (rc != 0) {
        rt_stop(rt, host_error_reason(rc), -rc);
        return false;
    }
    /* Reuse the numeric peer IP resolved during initial pinned /serverinfo so later /applist,
     * /launch, /resume and streaming connections never block on DNS (AI_NUMERICHOST). */
    if (rt->info.resolved_ip[0] != '\0') {
        snprintf(rt->host.connect_ip, sizeof(rt->host.connect_ip), "%s", rt->info.resolved_ip);
    }
    if (!rt->info.paired) { /* the host no longer lists this client */
        rt_stop(rt, LUME_ML_RT_REASON_UNPAIRED, 0);
        return false;
    }
    if (!lume_ml_valid_host_id(rt->info.unique_id) ||
        strcmp(rt->info.unique_id, rt->trusted.host_id) != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_HOST_ID_MISMATCH, 0);
        return false;
    }
    if (rt->codec == LUME_ML_CODEC_H265 && (rt->info.codec_mode_support & LUME_ML_SCM_HEVC) == 0u) {
        rt->codec = LUME_ML_CODEC_H264;
    }
    if (cfg->has_app_id) {
        rt->app_id = cfg->app_id;
    } else {
        rc = cfg->host_ops->find_app(&rt->host, cfg->identity, fp, cfg->app_title, &rt->app_id);
        if (rc != 0) {
            rt_stop(rt, rc == -ENOENT ? LUME_ML_RT_REASON_LAUNCH_FAILED : host_error_reason(rc), -rc);
            return false;
        }
    }
    /* Never take over what the user is running: another app is a refusal, ours is resumed. */
    if (rt->info.current_game != 0u) {
        if (rt->info.current_game != rt->app_id) {
            rt_stop(rt, LUME_ML_RT_REASON_HOST_BUSY, 0);
            return false;
        }
        rt->resume = true;
    }
    if (rt->label[0] == '\0') {
        snprintf(rt->label, sizeof(rt->label), "%s", rt->info.hostname);
        if (!label_ok(rt->label)) snprintf(rt->label, sizeof(rt->label), "%s", "Moonlight host");
    }
    return true;
}

/* ---- Step 4: adapter, consent request ---- */

static bool rt_step_request(LumeMlRuntime *rt) {
    const LumeMlRuntimeConfig *cfg = rt->cfg;

    LumeMlAudioConfig acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.tile_id = cfg->tile_id;
    acfg.samples_per_frame = 240u;
    acfg.opus_decode_cb = rt_opus_decode_cb;
    acfg.opus_decode_ctx = rt;
    acfg.frame_sink_cb = rt_audio_sink;
    acfg.frame_sink_ctx = rt;
    if (lume_ml_audio_init(&rt->ap, &acfg) != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_INTERNAL, 0);
        return false;
    }
    rt->ap_init = true;
    if (cfg->audio_socket && cfg->audio_socket[0] != '\0') {
        int rc = lume_ml_laf1_create(cfg->audio_socket, &rt->laf1);
        if (rc != 0) {
            rt_stop(rt, LUME_ML_RT_REASON_USAGE, -rc);
            return false;
        }
    }

    LumeMlAdapterConfig ac;
    memset(&ac, 0, sizeof(ac));
    ac.tile_id = cfg->tile_id;
    ac.width = rt->width;
    ac.height = rt->height;
    ac.fps = rt->fps;
    ac.bitrate_kbps = rt->bitrate_kbps;
    ac.manifest = &rt->manifest;
    ac.trust_store = &rt->store;
    ac.backend = cfg->backend;
    ac.audio = &rt->ap;
    ac.launch_fn = rt_launch_hook;
    ac.launch_ctx = rt;
    ac.audio_init_fn = rt_audio_init_hook;
    ac.audio_init_ctx = rt;
    ac.on_terminated = rt_terminated_hook;
    ac.on_terminated_ctx = rt;
    ac.on_evict_released = rt_evict_released_hook;
    ac.on_evict_released_ctx = rt;
    ac.flush_video_on_submit = true;
    ac.hold_video_until_bound = true;
    if (lume_ml_adapter_init(&rt->ad, &ac, lume_ml_mono_ms()) != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_INTERNAL, 0);
        return false;
    }
    rt->ad_init = true;

    uint8_t rnd[8];
    if (lume_ml_random_bytes(rnd, sizeof(rnd)) != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_INTERNAL, 0);
        return false;
    }
    char hex[2u * sizeof(rnd) + 1u];
    lume_ml_hex_encode(rnd, sizeof(rnd), hex);
    snprintf(rt->req_id, sizeof(rt->req_id), "ml-%s", hex);

    if (!lume_ml_valid_host_id(rt->info.unique_id) ||
        strcmp(rt->info.unique_id, rt->trusted.host_id) != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_HOST_ID_MISMATCH, 0);
        return false;
    }
    char req_json[512];
    const char *stream_addr = rt->host.connect_ip[0] != '\0' ? rt->host.connect_ip : cfg->host_address;
    int rc = lume_ml_adapter_open_session(&rt->ad, rt->req_id, rt->info.unique_id, rt->label, stream_addr,
                                          rt->info.server_cert_der, rt->info.server_cert_der_len,
                                          rt->codec, lume_ml_mono_ms(), req_json, sizeof(req_json));
    if (rc != 0) {
        /* The certificate the host presented is not the pinned one (or is missing): nothing is sent. */
        rt_stop(rt, rc == -EACCES || rc == -EINVAL ? LUME_ML_RT_REASON_CERT_MISMATCH
                                                    : LUME_ML_RT_REASON_INTERNAL, -rc);
        return false;
    }
    rc = lume_ml_hub_request_ack(rt->ctrl, req_json, RT_HUB_TIMEOUT_MS, NULL, 0u);
    if (rc != 0) {
        rt_stop(rt, rc == -EACCES ? LUME_ML_RT_REASON_HUB_REJECTED : LUME_ML_RT_REASON_HUB_LOST, -rc);
        return false;
    }
    (void)rt_to(rt, LUME_ML_RT_AWAIT_CONSENT);
    rt->consent_deadline_ms = lume_ml_mono_ms() + rt->consent_ms;

    char esc[LUME_ML_REQ_ID_MAX * 2u + 1u];
    (void)lume_ml_json_escape(esc, sizeof(esc), rt->req_id, strlen(rt->req_id));
    char ev[sizeof(esc) + 48u]; /* fits the escaped id: GCC checks this at -Wformat-truncation */
    snprintf(ev, sizeof(ev), "{\"event\":\"consent.pending\",\"req_id\":\"%s\"}", esc);
    emit_event(cfg->events_fd, ev);
    return true;
}

/* ---- Steps 5 and 6: consent decision, connect worker ---- */

static void *rt_worker_main(void *arg) {
    LumeMlRuntime *rt = (LumeMlRuntime *)arg;
    /* The allow decision runs the launch hook and then backend->start_connection, which blocks
     * for seconds: that is why it lives on its own thread. */
    rt->worker_rc = lume_ml_adapter_handle_bus_line(&rt->ad, rt->decision_line, rt->decision_len,
                                                    lume_ml_mono_ms());
    atomic_store(&rt->worker_done, 1);
    return NULL;
}

static void rt_join_worker(LumeMlRuntime *rt) {
    if (!rt->worker_started) return;
    (void)pthread_join(rt->worker, NULL);
    rt->worker_started = false;
}

static void rt_on_control_line(LumeMlRuntime *rt, const char *line, size_t len) {
    if (len == 0u) return;
    if (len == 4u && memcmp(line, "QUIT", 4u) == 0) {
        rt_stop(rt, LUME_ML_RT_REASON_QUIT, 0);
        return;
    }
    if (rt_state(rt) != LUME_ML_RT_AWAIT_CONSENT) return; /* decisions only matter while asking */
    LumeMlBusMsg msg;
    if (lume_ml_bus_parse_line(line, len, &msg) != 0 || msg.type != LUME_ML_BUS_SOURCE_DECISION ||
        strcmp(msg.req_id, rt->req_id) != 0) {
        return;
    }
    if (msg.consent_action == LUME_ML_CONSENT_DENY) {
        (void)lume_ml_adapter_handle_bus_line(&rt->ad, line, len, lume_ml_mono_ms());
        rt_stop(rt, LUME_ML_RT_REASON_CONSENT_DENIED, 0);
        return;
    }
    memcpy(rt->decision_line, line, len);
    rt->decision_line[len] = '\0';
    rt->decision_len = len;
    (void)rt_to(rt, LUME_ML_RT_LAUNCHING);
    atomic_store(&rt->worker_done, 0);
    if (pthread_create(&rt->worker, NULL, rt_worker_main, rt) != 0) {
        rt_stop(rt, LUME_ML_RT_REASON_INTERNAL, 0);
        return;
    }
    rt->worker_started = true;
}

/* ---- Step 7: attach, media ---- */

static bool rt_try_media(LumeMlRuntime *rt) {
    const LumeMlRuntimeConfig *cfg = rt->cfg;
    LumeMlVideoConfig vc;
    memset(&vc, 0, sizeof(vc));
    vc.tile_id = cfg->tile_id;
    vc.stream_id = (uint32_t)(lume_ml_mono_ms() & 0x7FFFFFFFu) | 1u;
    vc.codec = rt->codec;
    if (cfg->media_socket && cfg->media_socket[0] != '\0') {
        vc.egress_mode = LUME_ML_VIDEO_EGRESS_D2_LOCAL_SHM;
        vc.d2_unix_socket_path = cfg->media_socket;
    } else {
        vc.egress_mode = LUME_ML_VIDEO_EGRESS_LAU1_TCP;
        vc.lau1_host = cfg->lau1_host;
        vc.lau1_port = cfg->lau1_port;
    }
    LumeMlVideoPipeline *vp = NULL;
    if (lume_ml_video_create(&vc, &vp) != 0) return false;
    rt->vp = vp;
    lume_ml_adapter_set_video(&rt->ad, vp);
    rt->media_ready = true;
    return true;
}

static void rt_on_connected(LumeMlRuntime *rt) {
    const LumeMlRuntimeConfig *cfg = rt->cfg;
    int rc = lume_ml_hub_connect(cfg->hub_socket, rt->key, RT_HUB_TIMEOUT_MS, &rt->attach);
    if (rc != 0) {
        rt_stop(rt, rc == -EACCES ? LUME_ML_RT_REASON_HUB_AUTH : LUME_ML_RT_REASON_HUB_LOST, -rc);
        return;
    }
    char esc[LUME_ML_BUS_LABEL_MAX * 2u + 1u];
    (void)lume_ml_json_escape(esc, sizeof(esc), rt->label, strlen(rt->label));
    char msg[512];
    snprintf(msg, sizeof(msg),
             "{\"v\":1,\"type\":\"source.attach\",\"tile_id\":%u,\"kind\":\"moonlight\",\"label\":\"%s\","
             "\"width\":%u,\"height\":%u,\"online\":true,\"audio_active\":true,\"single_window\":false}",
             cfg->tile_id, esc, rt->width, rt->height);
    rc = lume_ml_hub_request_ack(rt->attach, msg, RT_HUB_TIMEOUT_MS, NULL, 0u);
    if (rc != 0) {
        rt_stop(rt, rc == -EACCES ? LUME_ML_RT_REASON_HUB_REJECTED : LUME_ML_RT_REASON_HUB_LOST, -rc);
        return;
    }
    (void)rt_to(rt, LUME_ML_RT_STREAMING);
    atomic_store(&rt->attached, true);
    uint64_t now = lume_ml_mono_ms();
    rt->media_giveup_ms = now + RT_MEDIA_GIVEUP_MS;
    (void)rt_try_media(rt);
    rt->next_media_try_ms = now + RT_MEDIA_RETRY_MS;
    char ev[96];
    snprintf(ev, sizeof(ev), "{\"event\":\"streaming\",\"tile_id\":%u}", cfg->tile_id);
    emit_event(cfg->events_fd, ev);
    rt_hb_async(rt); /* "active", cryptographic, one tile */
    rt->next_hb_ms = now + rt->hb_ms;
}

static void rt_on_worker_done(LumeMlRuntime *rt) {
    rt_join_worker(rt);
    int rc = rt->worker_rc;
    if (rt_stopping(rt)) return; /* teardown stops whatever was started */
    if (rc == 0) {
        rt_on_connected(rt);
        return;
    }
    int tcode = 0;
    if (lume_ml_adapter_host_terminated(&rt->ad, &tcode)) {
        rt_stop(rt, LUME_ML_RT_REASON_HOST_DISCONNECTED, tcode);
        return;
    }
    switch (lume_ml_adapter_start_failure(&rt->ad)) {
        case LUME_ML_START_FAIL_LAUNCH: {
            LumeMlRtReason r = host_error_reason(rc);
            if (r == LUME_ML_RT_REASON_HOST_UNREACHABLE || r == LUME_ML_RT_REASON_HOST_ERROR) {
                r = LUME_ML_RT_REASON_LAUNCH_FAILED;
            }
            rt_stop(rt, r, -rc);
            break;
        }
        case LUME_ML_START_FAIL_CONNECT:
            rt_stop(rt, LUME_ML_RT_REASON_CONNECT_FAILED, -rc);
            break;
        default:
            rt_stop(rt, LUME_ML_RT_REASON_INTERNAL, -rc);
            break;
    }
}

/* ---- Step 7: serving the hub's commands on the attach connection ---- */

static void rt_on_attach_line(LumeMlRuntime *rt, const char *line, size_t len) {
    LumeMlBusMsg msg;
    int pr = lume_ml_bus_parse_line(line, len, &msg);
    if (pr == -EPROTONOSUPPORT) { /* a type this adapter does not know: acknowledged, ignored */
        (void)lume_ml_hub_send_ack(rt->attach, true, NULL, RT_ACK_SEND_MS);
        return;
    }
    if (pr != 0) {
        (void)lume_ml_hub_send_ack(rt->attach, false, "invalid_payload", RT_ACK_SEND_MS);
        return;
    }
    if (msg.type == LUME_ML_BUS_ACK) return; /* an ack of ours needs no answer */

    bool is_evict = msg.type == LUME_ML_BUS_SOURCE_EVICT && msg.tile_id == rt->cfg->tile_id;
    rt->evict_acked = false;
    /* Input is applied only while connected and focused; a refusal there is not a protocol error,
     * so the hub gets its ack either way. For an evict the ack goes out from the hook, after
     * release_all and before the backend stop. */
    (void)lume_ml_adapter_handle_bus_line(&rt->ad, line, len, lume_ml_mono_ms());
    if (!rt->evict_acked) (void)lume_ml_hub_send_ack(rt->attach, true, NULL, RT_ACK_SEND_MS);
    if (is_evict) rt_stop(rt, LUME_ML_RT_REASON_EVICTED, 0);
}

static void rt_service_attach(LumeMlRuntime *rt) {
    char *line = (char *)malloc(LUME_ML_HUB_LINE_MAX + 1u);
    if (!line) {
        rt_stop(rt, LUME_ML_RT_REASON_INTERNAL, ENOMEM);
        return;
    }
    while (rt->attach && !rt_stopping(rt)) {
        int n = lume_ml_hub_recv_line(rt->attach, line, LUME_ML_HUB_LINE_MAX + 1u, 0);
        if (n == -ETIMEDOUT) break;
        if (n < 0) { /* closed, over-long line, or an I/O error: the hub link is gone */
            rt_stop(rt, LUME_ML_RT_REASON_HUB_LOST, -n);
            break;
        }
        if (n > 0) rt_on_attach_line(rt, line, (size_t)n);
    }
    free(line);
}

/* The control connection only carries acks of our requests; EOF means the hub is gone. */
static void rt_service_ctrl(LumeMlRuntime *rt) {
    char line[512];
    for (;;) {
        int n = lume_ml_hub_recv_line(rt->ctrl, line, sizeof(line), 0);
        if (n == -ETIMEDOUT) return;
        if (n == -EMSGSIZE) continue;
        if (n < 0) {
            rt_stop(rt, LUME_ML_RT_REASON_HUB_LOST, -n);
            return;
        }
    }
}

static void rt_service_control_fd(LumeMlRuntime *rt, short revents) {
    char *line = (char *)malloc(LUME_ML_HUB_LINE_MAX + 1u);
    if (!line) return;
    int n = (revents & (POLLIN | POLLHUP | POLLERR))
                ? lume_ml_linebuf_next(rt->ctl_lb, rt->cfg->control_fd, line, LUME_ML_HUB_LINE_MAX + 1u)
                : -EAGAIN;
    while (!rt_stopping(rt)) {
        if (n >= 0) {
            rt_on_control_line(rt, line, (size_t)n);
        } else if (n == -EAGAIN) {
            break;
        } else if (n != -EMSGSIZE) { /* EOF or a read error; an over-long line is simply skipped */
            rt->ctl_open = false; /* the parent closed our stdin */
            rt_stop(rt, LUME_ML_RT_REASON_CONTROL_CLOSED, 0);
            break;
        }
        n = lume_ml_linebuf_next(rt->ctl_lb, -1, line, LUME_ML_HUB_LINE_MAX + 1u);
    }
    free(line);
}

/* ---- Main loop (steps 5 to 9) ---- */

static void rt_loop(LumeMlRuntime *rt) {
    const LumeMlRuntimeConfig *cfg = rt->cfg;
    rt->next_hb_ms = lume_ml_mono_ms() + rt->hb_ms;

    while (!rt_stopping(rt)) {
        struct pollfd pfds[3];
        int control_idx = -1, ctrl_idx = -1;
        nfds_t np = 0;
        if (rt->ctl_open && cfg->control_fd >= 0) {
            control_idx = (int)np;
            pfds[np].fd = cfg->control_fd;
            pfds[np].events = POLLIN;
            pfds[np++].revents = 0;
        }
        if (rt->attach) {
            pfds[np].fd = lume_ml_hub_fd(rt->attach);
            pfds[np].events = POLLIN;
            pfds[np++].revents = 0;
        }
        if (rt->ctrl) {
            ctrl_idx = (int)np;
            pfds[np].fd = lume_ml_hub_fd(rt->ctrl);
            pfds[np].events = POLLIN;
            pfds[np++].revents = 0;
        }
        if (np > 0u) {
            if (poll(pfds, np, RT_POLL_MS) < 0 && errno != EINTR) {
                rt_stop(rt, LUME_ML_RT_REASON_INTERNAL, errno);
                break;
            }
        } else {
            struct timespec ts = { 0, RT_POLL_MS * 1000000L };
            nanosleep(&ts, NULL);
        }
        uint64_t now = lume_ml_mono_ms();

        /* The hub first: its commands have a 500 ms ack deadline. */
        if (rt->attach) rt_service_attach(rt);
        if (ctrl_idx >= 0 && (pfds[ctrl_idx].revents & (POLLIN | POLLHUP | POLLERR))) rt_service_ctrl(rt);
        if (control_idx >= 0) rt_service_control_fd(rt, pfds[control_idx].revents);
        if (rt_stopping(rt)) break;

        if (cfg->stop_flag && *cfg->stop_flag) {
            rt_stop(rt, LUME_ML_RT_REASON_QUIT, 0);
            break;
        }
        if (rt_state(rt) == LUME_ML_RT_AWAIT_CONSENT && now >= rt->consent_deadline_ms) {
            rt_stop(rt, LUME_ML_RT_REASON_CONSENT_TIMEOUT, 0);
            break;
        }
        if (rt->worker_started && atomic_load(&rt->worker_done)) rt_on_worker_done(rt);
        if (atomic_load(&rt->host_terminated) && !rt_stopping(rt)) {
            rt_stop(rt, LUME_ML_RT_REASON_HOST_DISCONNECTED, atomic_load(&rt->host_term_code));
        }
        if (rt_stopping(rt)) break;

        if (rt_state(rt) == LUME_ML_RT_STREAMING) {
            if (!rt->media_ready && now >= rt->next_media_try_ms) {
                if (!rt_try_media(rt)) {
                    rt->next_media_try_ms = now + RT_MEDIA_RETRY_MS;
                    if (now >= rt->media_giveup_ms) rt_stop(rt, LUME_ML_RT_REASON_MEDIA_UNAVAILABLE, 0);
                }
            }
            /* The receiver's key-frame requests ride the egress back channel. */
            if (rt->vp) (void)lume_ml_video_poll_key_request(rt->vp, 0);
        }

        if (now >= rt->next_hb_ms) {
            rt->next_hb_ms = now + rt->hb_ms;
            rt_hb_async(rt);
            uint32_t rss = 0u, fds = 0u;
            (void)lume_ml_sample_resources(&rss, &fds);
            if (rss > rt->manifest.max_rss_mb) {
                rt_stop(rt, LUME_ML_RT_REASON_RESOURCE_LIMIT, (int)rss);
            } else if (fds > rt->manifest.max_fds) {
                rt_stop(rt, LUME_ML_RT_REASON_RESOURCE_LIMIT, (int)fds);
            }
        }
    }
}

/* ---- Tear-down (step 9) ---- */

static void rt_teardown(LumeMlRuntime *rt) {
    rt_cancel_launch(rt);
    (void)rt_to(rt, LUME_ML_RT_DRAINING);
    rt_hb_sync(rt, 300); /* "draining" */

    /* A connect still in flight is aborted, then joined (launch_cancel unblocks an in-flight
     * HTTPS launch/resume; interrupt_connection unblocks the streaming backend). */
    if (rt->worker_started) {
        const LumeMlBackendOps *be = rt->cfg->backend;
        while (!atomic_load(&rt->worker_done)) {
            if (be->interrupt_connection) be->interrupt_connection(be->ctx);
            struct timespec ts = { 0, RT_INTERRUPT_EVERY_MS * 1000000L };
            nanosleep(&ts, NULL);
        }
        rt_join_worker(rt);
    }

    if (rt->ad_init) {
        /* Everything held on the host is released first, then the hub is let go, and only then
         * does the (slow) backend stop run, so the hub never waits on a stop. */
        (void)lume_ml_input_release_all(&rt->ad.input);
        atomic_store(&rt->attached, false);
        lume_ml_hub_close(rt->attach);
        rt->attach = NULL;
        lume_ml_adapter_teardown(&rt->ad,
                                 rt->reason == LUME_ML_RT_REASON_EVICTED ? LUME_ML_STOP_EVICTED : LUME_ML_STOP_SIGNAL,
                                 lume_ml_mono_ms());
        lume_ml_adapter_set_video(&rt->ad, NULL);
    }
    lume_ml_hub_close(rt->attach);
    rt->attach = NULL;

    /* The backend is stopped: no callback can reach the pipelines or the decoder any more. */
    if (rt->vp) {
        lume_ml_video_destroy(rt->vp);
        rt->vp = NULL;
    }
    if (rt->ap_init) {
        lume_ml_audio_destroy(&rt->ap);
        rt->ap_init = false;
    }
    lume_ml_opus_decoder_destroy(atomic_exchange(&rt->opus, NULL));
    lume_ml_laf1_destroy(rt->laf1);
    rt->laf1 = NULL;

    (void)rt_to(rt, LUME_ML_RT_STOPPED);
    rt_hb_sync(rt, 300); /* "stopped" */
    lume_ml_hub_close(rt->ctrl);
    rt->ctrl = NULL;
    lume_ml_hub_key_free(rt->key);
    rt->key = NULL;
    if (rt->ad_init) {
        lume_ml_adapter_destroy(&rt->ad);
        rt->ad_init = false;
    }
    lume_ml_linebuf_free(rt->ctl_lb);
    rt->ctl_lb = NULL;
    emit_stopped(rt->cfg->events_fd, rt->reason, rt->reason_code);
}

/* ---- Entry ---- */

static bool rt_configure(LumeMlRuntime *rt) {
    const LumeMlRuntimeConfig *cfg = rt->cfg;
    if (!cfg->backend || !cfg->backend->start_connection || !cfg->host_ops || !cfg->host_ops->serverinfo ||
        !cfg->host_ops->find_app || !cfg->host_ops->launch || !cfg->host_ops->identity_cert_fp ||
        !cfg->host_address || cfg->host_address[0] == '\0' ||
        strlen(cfg->host_address) >= sizeof(rt->host.address) ||
        !lume_ml_valid_host_id(cfg->host_id) || !cfg->state_dir || cfg->tile_id == 0u ||
        !cfg->hub_socket || cfg->hub_socket[0] == '\0' || !cfg->hub_keyfile || cfg->hub_keyfile[0] == '\0') {
        return false;
    }
    bool d2 = cfg->media_socket && cfg->media_socket[0] != '\0';
    bool lau1 = cfg->lau1_host && cfg->lau1_host[0] != '\0' && cfg->lau1_port != 0u;
    if (d2 == lau1) return false; /* exactly one media path */
    if (cfg->has_app_id && cfg->app_title) return false;
    if (cfg->label && !label_ok(cfg->label)) return false;

    rt->width = cfg->width ? cfg->width : 1920u;
    rt->height = cfg->height ? cfg->height : 1080u;
    rt->fps = cfg->fps ? cfg->fps : 60u;
    rt->bitrate_kbps = cfg->bitrate_kbps ? cfg->bitrate_kbps : 20000u;
    rt->consent_ms = cfg->consent_timeout_ms ? cfg->consent_timeout_ms : RT_DEFAULT_CONSENT_MS;
    rt->hb_ms = cfg->heartbeat_interval_ms ? cfg->heartbeat_interval_ms : LUME_ML_HB_DEFAULT_MS;
    if (rt->hb_ms < LUME_ML_HB_MIN_MS || rt->hb_ms > LUME_ML_HB_MAX_MS) return false;
    rt->codec = cfg->codec ? cfg->codec : LUME_ML_CODEC_H264;
    if (rt->codec != LUME_ML_CODEC_H264 && rt->codec != LUME_ML_CODEC_H265) return false;
    if (cfg->label) snprintf(rt->label, sizeof(rt->label), "%s", cfg->label);

    if (cfg->manifest) {
        rt->manifest = *cfg->manifest;
    } else {
        lume_ml_manifest_init_default(&rt->manifest);
    }
    rt->manifest.heartbeat_interval_ms = rt->hb_ms;
    if (lume_ml_manifest_validate(&rt->manifest) != 0) return false;

    snprintf(rt->host.address, sizeof(rt->host.address), "%s", cfg->host_address);
    rt->host.http_port = cfg->http_port;
    rt->host.https_port = cfg->https_port;
    rt->host.timeout_ms = LUME_ML_GS_DEFAULT_TIMEOUT_MS;
    return true;
}

int lume_ml_runtime_run(const LumeMlRuntimeConfig *cfg, LumeMlRuntimeResult *result) {
    LumeMlRuntime *rt = cfg ? (LumeMlRuntime *)calloc(1u, sizeof(*rt)) : NULL;
    if (!rt) {
        if (cfg) emit_stopped(cfg->events_fd, LUME_ML_RT_REASON_INTERNAL, ENOMEM);
        if (result) {
            result->reason = LUME_ML_RT_REASON_INTERNAL;
            result->exit_status = 1;
            result->code = ENOMEM;
        }
        return 1;
    }
    rt->cfg = cfg;
    atomic_init(&rt->state, (int)LUME_ML_RT_STARTING);
    atomic_init(&rt->worker_done, 0);
    atomic_init(&rt->host_terminated, 0);
    atomic_init(&rt->host_term_code, 0);
    atomic_init(&rt->attached, false);
    atomic_init(&rt->opus, NULL);
    rt->ctl_open = cfg->control_fd >= 0;
    rt->ctl_lb = lume_ml_linebuf_new();

    if (!rt->ctl_lb) {
        rt_stop(rt, LUME_ML_RT_REASON_INTERNAL, ENOMEM);
    } else if (!rt_configure(rt)) {
        rt_stop(rt, LUME_ML_RT_REASON_USAGE, 0);
    } else if (rt_step_trust(rt)       /* 1: refuse before anything is contacted */
               && rt_step_hub(rt)      /* 2: hub control connection, heartbeat "starting" */
               && rt_step_host(rt)     /* 3: serverinfo over pinned HTTPS, app, busy check */
               && rt_step_request(rt)) { /* 4: source.request, "consent.pending" */
        rt_loop(rt);                   /* 5 to 9 */
    }
    if (rt->reason == LUME_ML_RT_REASON_NONE) rt->reason = LUME_ML_RT_REASON_INTERNAL;
    rt_teardown(rt);

    int status = lume_ml_rt_reason_exit_status(rt->reason);
    if (result) {
        result->reason = rt->reason;
        result->exit_status = status;
        result->code = rt->reason_code;
    }
    free(rt);
    return status;
}

/* ---- lume-moonlight --run ---- */

static volatile sig_atomic_t g_stop_signal;

static void on_stop_signal(int sig) {
    (void)sig;
    g_stop_signal = 1;
}

static bool parse_u32(const char *s, uint32_t min, uint32_t max, uint32_t *out) {
    if (!s || s[0] < '0' || s[0] > '9') return false;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < min || v > max) return false;
    *out = (uint32_t)v;
    return true;
}

/* "HOST:PORT", "[v6]:PORT". Writes the host into host_out. */
static bool parse_host_port(const char *s, char *host_out, size_t cap, uint16_t *port_out) {
    const char *colon = s ? strrchr(s, ':') : NULL;
    if (!colon || colon == s) return false;
    size_t hl = (size_t)(colon - s);
    const char *h = s;
    if (hl >= 2u && s[0] == '[' && s[hl - 1u] == ']') {
        h++;
        hl -= 2u;
    }
    uint32_t port = 0u;
    if (hl == 0u || hl >= cap || !parse_u32(colon + 1, 1u, 65535u, &port)) return false;
    memcpy(host_out, h, hl);
    host_out[hl] = '\0';
    *port_out = (uint16_t)port;
    return true;
}

static int cli_usage(const char *why) {
    fprintf(stderr, "lume-moonlight --run: %s\n", why);
    fprintf(stderr,
            "usage: lume-moonlight --run --host ADDR --host-id ID --state-dir DIR --tile-id N\n"
            "         --hub-socket PATH --hub-keyfile PATH (--media-socket PATH | --lau1 HOST:PORT)\n"
            "         [--audio-socket PATH] [--label TEXT] [--width N] [--height N] [--fps N]\n"
            "         [--bitrate-kbps N] [--codec h264|h265] [--app-id N | --app-title TEXT]\n"
            "         [--http-port N] [--https-port N] [--consent-timeout-ms N]\n"
            "         [--heartbeat-interval-ms N]\n");
    emit_stopped(STDOUT_FILENO, LUME_ML_RT_REASON_USAGE, 0);
    return lume_ml_rt_reason_exit_status(LUME_ML_RT_REASON_USAGE);
}

int lume_ml_cli_run(int argc, char **argv) {
    /* A build without moonlight-common-c cannot stream: refuse at once, touch nothing. */
    if (!lume_ml_has_limelight_backend()) {
        emit_stopped(STDOUT_FILENO, LUME_ML_RT_REASON_NOT_ENABLED, 0);
        return lume_ml_rt_reason_exit_status(LUME_ML_RT_REASON_NOT_ENABLED);
    }

    LumeMlRuntimeConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    char lau1_host[128];
    lau1_host[0] = '\0';
    cfg.codec = LUME_ML_CODEC_H264;

    for (int i = 0; i < argc; i++) {
        const char *opt = argv[i];
        if (strncmp(opt, "--", 2) != 0 || i + 1 >= argc) return cli_usage("unknown option or missing value");
        const char *val = argv[++i];
        uint32_t u = 0u;
        if (strcmp(opt, "--host") == 0) cfg.host_address = val;
        else if (strcmp(opt, "--host-id") == 0) cfg.host_id = val;
        else if (strcmp(opt, "--state-dir") == 0) cfg.state_dir = val;
        else if (strcmp(opt, "--hub-socket") == 0) cfg.hub_socket = val;
        else if (strcmp(opt, "--hub-keyfile") == 0) cfg.hub_keyfile = val;
        else if (strcmp(opt, "--media-socket") == 0) cfg.media_socket = val;
        else if (strcmp(opt, "--audio-socket") == 0) cfg.audio_socket = val;
        else if (strcmp(opt, "--label") == 0) cfg.label = val;
        else if (strcmp(opt, "--app-title") == 0) cfg.app_title = val;
        else if (strcmp(opt, "--lau1") == 0) {
            if (!parse_host_port(val, lau1_host, sizeof(lau1_host), &cfg.lau1_port)) return cli_usage("bad --lau1 HOST:PORT");
            cfg.lau1_host = lau1_host;
        } else if (strcmp(opt, "--codec") == 0) {
            if (strcmp(val, "h264") == 0) cfg.codec = LUME_ML_CODEC_H264;
            else if (strcmp(val, "h265") == 0) cfg.codec = LUME_ML_CODEC_H265;
            else return cli_usage("--codec must be h264 or h265");
        } else if (strcmp(opt, "--tile-id") == 0) {
            if (!parse_u32(val, 1u, UINT32_MAX, &cfg.tile_id)) return cli_usage("bad --tile-id");
        } else if (strcmp(opt, "--width") == 0) {
            if (!parse_u32(val, 64u, 16384u, &cfg.width)) return cli_usage("bad --width");
        } else if (strcmp(opt, "--height") == 0) {
            if (!parse_u32(val, 64u, 16384u, &cfg.height)) return cli_usage("bad --height");
        } else if (strcmp(opt, "--fps") == 0) {
            if (!parse_u32(val, 1u, 480u, &cfg.fps)) return cli_usage("bad --fps");
        } else if (strcmp(opt, "--bitrate-kbps") == 0) {
            if (!parse_u32(val, 100u, 1000000u, &cfg.bitrate_kbps)) return cli_usage("bad --bitrate-kbps");
        } else if (strcmp(opt, "--app-id") == 0) {
            if (!parse_u32(val, 1u, UINT32_MAX, &cfg.app_id)) return cli_usage("bad --app-id");
            cfg.has_app_id = true;
        } else if (strcmp(opt, "--http-port") == 0) {
            if (!parse_u32(val, 1u, 65535u, &u)) return cli_usage("bad --http-port");
            cfg.http_port = (uint16_t)u;
        } else if (strcmp(opt, "--https-port") == 0) {
            if (!parse_u32(val, 1u, 65535u, &u)) return cli_usage("bad --https-port");
            cfg.https_port = (uint16_t)u;
        } else if (strcmp(opt, "--consent-timeout-ms") == 0) {
            if (!parse_u32(val, 1u, 3600000u, &cfg.consent_timeout_ms)) return cli_usage("bad --consent-timeout-ms");
        } else if (strcmp(opt, "--heartbeat-interval-ms") == 0) {
            if (!parse_u32(val, LUME_ML_HB_MIN_MS, LUME_ML_HB_MAX_MS, &cfg.heartbeat_interval_ms)) {
                return cli_usage("bad --heartbeat-interval-ms (500..10000)");
            }
        } else {
            return cli_usage("unknown option");
        }
    }
    if (!cfg.host_address || !cfg.host_id || !cfg.state_dir || cfg.tile_id == 0u || !cfg.hub_socket ||
        !cfg.hub_keyfile) {
        return cli_usage("--host, --host-id, --state-dir, --tile-id, --hub-socket and --hub-keyfile are required");
    }
    if ((cfg.media_socket != NULL) == (cfg.lau1_host != NULL)) return cli_usage("give exactly one of --media-socket and --lau1");
    if (cfg.has_app_id && cfg.app_title) return cli_usage("--app-id and --app-title exclude each other");

    LumeMlGsIdentity *identity = NULL;
    int rc = lume_ml_gs_identity_load_or_create(cfg.state_dir, &identity);
    if (rc != 0) {
        emit_stopped(STDOUT_FILENO, LUME_ML_RT_REASON_INTERNAL, -rc);
        return lume_ml_rt_reason_exit_status(LUME_ML_RT_REASON_INTERNAL);
    }

    LumeMlBackendOps backend;
    memset(&backend, 0, sizeof(backend));
    rc = lume_ml_limelight_backend_init(&backend);
    if (rc != 0) {
        lume_ml_gs_identity_free(identity);
        emit_stopped(STDOUT_FILENO, LUME_ML_RT_REASON_NOT_ENABLED, 0);
        return lume_ml_rt_reason_exit_status(LUME_ML_RT_REASON_NOT_ENABLED);
    }

    static const LumeMlRuntimeHostOps k_host_ops = {
        lume_ml_gs_identity_cert_fp, lume_ml_gs_serverinfo, lume_ml_gs_find_app, lume_ml_gs_launch
    };
    cfg.backend = &backend;
    cfg.host_ops = &k_host_ops;
    cfg.identity = identity;
    cfg.control_fd = STDIN_FILENO;
    cfg.events_fd = STDOUT_FILENO;
    cfg.stop_flag = &g_stop_signal;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    (void)sigaction(SIGPIPE, &sa, NULL);

    int status = lume_ml_runtime_run(&cfg, NULL);
    lume_ml_gs_identity_free(identity);
    return status;
}

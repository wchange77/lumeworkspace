/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_RUNTIME_H
#define LUME_ML_RUNTIME_H

#include "lume_ml_adapter.h"
#include "lume_ml_gamestream.h"

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One live session of lume-moonlight --run, from the first trust check to the clean exit.
 *
 * States (one explicit transition table, see lume_ml_rt_transition_allowed):
 *   STARTING -> AWAIT_CONSENT -> LAUNCHING -> CONNECTING -> STREAMING -> DRAINING -> STOPPED
 * Any state before STREAMING may also go straight to DRAINING (abort) and STARTING may go to
 * STOPPED (refused before anything was started). A terminal reason is recorded exactly once. */
typedef enum LumeMlRtState {
    LUME_ML_RT_STARTING = 0,
    LUME_ML_RT_AWAIT_CONSENT,
    LUME_ML_RT_LAUNCHING,
    LUME_ML_RT_CONNECTING,
    LUME_ML_RT_STREAMING,
    LUME_ML_RT_DRAINING,
    LUME_ML_RT_STOPPED,
    LUME_ML_RT_STATE_COUNT
} LumeMlRtState;

bool lume_ml_rt_transition_allowed(LumeMlRtState from, LumeMlRtState to);
const char *lume_ml_rt_state_name(LumeMlRtState s);

/* Why the session ended. Each maps to the "reason" (and optional "detail") of the final
 * {"event":"stopped"} line and to the process exit status of src/cli.h. */
typedef enum LumeMlRtReason {
    LUME_ML_RT_REASON_NONE = 0,
    LUME_ML_RT_REASON_NOT_ENABLED,        /* not_enabled              2 */
    LUME_ML_RT_REASON_USAGE,              /* usage                    2 */
    LUME_ML_RT_REASON_UNPAIRED,           /* refused / unpaired       3 (also: identity changed) */
    LUME_ML_RT_REASON_CERT_MISMATCH,      /* refused / cert_mismatch     3 */
    LUME_ML_RT_REASON_HOST_ID_MISMATCH,   /* refused / host_id_mismatch  3 */
    LUME_ML_RT_REASON_TRUST_STORE,        /* refused / trust_store       3 */
    LUME_ML_RT_REASON_HOST_BUSY,          /* host_busy                3 */
    LUME_ML_RT_REASON_CONSENT_DENIED,     /* consent_denied           3 */
    LUME_ML_RT_REASON_CONSENT_TIMEOUT,    /* consent_timeout          3 */
    LUME_ML_RT_REASON_HUB_UNAVAILABLE,    /* hub_unavailable          1 */
    LUME_ML_RT_REASON_HUB_AUTH,           /* hub_auth                 1 */
    LUME_ML_RT_REASON_HUB_REJECTED,       /* hub_rejected             1 */
    LUME_ML_RT_REASON_HUB_LOST,           /* hub_lost                 1 */
    LUME_ML_RT_REASON_HOST_UNREACHABLE,   /* host_unreachable         1 */
    LUME_ML_RT_REASON_HOST_ERROR,         /* host_error               1 */
    LUME_ML_RT_REASON_LAUNCH_FAILED,      /* launch_failed            1 */
    LUME_ML_RT_REASON_CONNECT_FAILED,     /* connect_failed           1 */
    LUME_ML_RT_REASON_MEDIA_UNAVAILABLE,  /* media_unavailable        1 */
    LUME_ML_RT_REASON_HOST_DISCONNECTED,  /* host_disconnected        1 */
    LUME_ML_RT_REASON_RESOURCE_LIMIT,     /* resource_limit           1 */
    LUME_ML_RT_REASON_INTERNAL,           /* internal                 1 */
    LUME_ML_RT_REASON_EVICTED,            /* evicted                  0 */
    LUME_ML_RT_REASON_QUIT,               /* quit (QUIT line, SIGINT, SIGTERM)  0 */
    LUME_ML_RT_REASON_CONTROL_CLOSED,     /* control_closed           0 */
    LUME_ML_RT_REASON_COUNT
} LumeMlRtReason;

const char *lume_ml_rt_reason_name(LumeMlRtReason r);   /* the "reason" field */
const char *lume_ml_rt_reason_detail(LumeMlRtReason r); /* the "detail" field, NULL if none */
int lume_ml_rt_reason_exit_status(LumeMlRtReason r);

/* The GameStream client, as function pointers with the shapes of lume_ml_gs_serverinfo /
 * lume_ml_gs_find_app / lume_ml_gs_launch / lume_ml_gs_identity_cert_fp (production binds the
 * real ones; tests bind fakes). The runtime never reaches the network any other way. */
typedef struct LumeMlRuntimeHostOps {
    int (*identity_cert_fp)(const LumeMlGsIdentity *id, char out_hex[LUME_ML_SHA256_HEX_LEN + 1u]);
    int (*serverinfo)(const LumeMlGsHost *host, const LumeMlGsIdentity *id,
                      const char *expected_server_fp, LumeMlGsServerInfo *out);
    int (*find_app)(const LumeMlGsHost *host, const LumeMlGsIdentity *id,
                    const char *expected_server_fp, const char *title, uint32_t *app_id_out);
    int (*launch)(const LumeMlGsHost *host, const LumeMlGsIdentity *id,
                  const char *expected_server_fp, const LumeMlGsLaunchRequest *req,
                  LumeMlGsLaunchResult *out);
} LumeMlRuntimeHostOps;

typedef struct LumeMlRuntimeConfig {
    /* Host and session (the CLI flags of --run). */
    const char *host_address;
    const char *host_id;
    const char *state_dir;      /* trust store lives here (client identity: see `identity`) */
    uint32_t tile_id;
    const char *hub_socket;
    const char *hub_keyfile;
    const char *media_socket;   /* D2 (SOCK_SEQPACKET + memfd, Linux), or ... */
    const char *lau1_host;      /* ... LAU1 over TCP (lau1_host:lau1_port) */
    uint16_t lau1_port;
    const char *audio_socket;   /* LAF1 over AF_UNIX; NULL = no audio egress */
    const char *label;          /* NULL = the host's name */
    uint32_t width, height, fps, bitrate_kbps; /* 0 = 1920x1080 @ 60, 20000 kbit/s */
    LumeMlVideoCodec codec;     /* 0 = H.264; H.265 falls back to H.264 on hosts without HEVC */
    bool has_app_id;
    uint32_t app_id;
    const char *app_title;      /* NULL = "Desktop" (when no app id) */
    uint16_t http_port, https_port; /* 0 = 47989 / 47984 */
    uint32_t consent_timeout_ms;    /* 0 = 120000 */
    uint32_t heartbeat_interval_ms; /* 0 = 2000, valid 500..10000 */

    /* Injected collaborators. */
    const LumeMlBackendOps *backend;      /* required (moonlight-common-c or the mock) */
    const LumeMlRuntimeHostOps *host_ops; /* required */
    const LumeMlGsIdentity *identity;     /* passed through to host_ops */
    const LumeMlAdapterManifest *manifest; /* NULL = Contract 6 default */
    int control_fd;             /* source.decision / QUIT lines in; -1 = none */
    int events_fd;              /* JSON event lines out; -1 = none */
    volatile sig_atomic_t *stop_flag; /* orderly stop once non-zero (set by SIGINT / SIGTERM) */
} LumeMlRuntimeConfig;

typedef struct LumeMlRuntimeResult {
    LumeMlRtReason reason;
    int exit_status;
    int code; /* host error code / errno behind the reason, 0 if none */
} LumeMlRuntimeResult;

/* Runs one session to the end; returns the exit status (also in result, which may be NULL). */
int lume_ml_runtime_run(const LumeMlRuntimeConfig *cfg, LumeMlRuntimeResult *result);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_RUNTIME_H */

/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_REMOTE_PLUGIN_H
#define LUME_REMOTE_PLUGIN_H

#include "lume_tile_fence.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_REMOTE_BUS_VERSION 1u
#define LUME_REMOTE_MAX_ARGV 16u
#define LUME_REMOTE_ARG_MAX 192u
#define LUME_REMOTE_MAX_HELD_KEYS 32u
#define LUME_REMOTE_AUDIT_MAX 64u
#define LUME_REMOTE_SHA256_HEX_LEN 64u

typedef enum LumeRemoteBackendKind {
    LUME_REMOTE_KIND_RDP = 1,
    LUME_REMOTE_KIND_VNC = 2,
    LUME_REMOTE_KIND_DESKFLOW = 3
} LumeRemoteBackendKind;

typedef enum LumeRemoteLicenseClass {
    LUME_REMOTE_LIC_APACHE_2_0 = 1,
    LUME_REMOTE_LIC_GPL_2_0_OR_LATER = 2,
    LUME_REMOTE_LIC_GPL_2_0_ONLY_PROCESS_ISOLATED = 3
} LumeRemoteLicenseClass;

typedef enum LumeRemoteAuthStrength {
    LUME_REMOTE_AUTH_NONE = 0,
    LUME_REMOTE_AUTH_TOKEN = 1,
    LUME_REMOTE_AUTH_CRYPTOGRAPHIC = 2
} LumeRemoteAuthStrength;

typedef enum LumeRemoteAdapterState {
    LUME_REMOTE_STATE_STARTING = 0,
    LUME_REMOTE_STATE_ACTIVE = 1,
    LUME_REMOTE_STATE_IDLE = 2,
    LUME_REMOTE_STATE_DRAINING = 3,
    LUME_REMOTE_STATE_STOPPED = 4
} LumeRemoteAdapterState;

typedef struct LumeRemoteManifest {
    char adapter[65];
    char activation[16];
    char isolation[24];
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_interval_ms;
    uint32_t max_rss_mb;
    uint32_t max_fds;
    char auth_strength[24];
} LumeRemoteManifest;

typedef struct LumeRemotePluginSpec {
    LumeRemoteBackendKind kind;
    const char *adapter_name;
    const char *tile_kind; /* "rdp", "vnc", or "" (Deskflow is input/control orchestration) */
    const char *license_spdx;
    LumeRemoteLicenseClass license_class;
    LumeRemoteAuthStrength max_auth_strength;
    bool separate_process_only;
    bool static_link_forbidden;
    bool gpl3_link_forbidden; /* Mandatory true for GPL-2.0-only Deskflow */
    const char *primary_binary;
    const char *fallback_binary;
} LumeRemotePluginSpec;

typedef struct LumeRemoteLaunchRequest {
    LumeRemoteBackendKind kind;
    const char *host;
    uint16_t port;
    const char *username;            /* Optional for RDP */
    const char *tls_cert_sha256_hex; /* Required for FreeRDP cryptographic & Deskflow TLS pin */
    bool nla_tls_verified;           /* FreeRDP: must be true to open cryptographic session */
    bool token_verified;             /* VNC: must be true for token auth */
    bool prefer_wayland;             /* FreeRDP: select wlfreerdp over xfreerdp */
    uint32_t width;
    uint32_t height;
} LumeRemoteLaunchRequest;

typedef struct LumeRemoteLaunchPlan {
    LumeRemoteBackendKind kind;
    LumeRemoteAuthStrength granted_auth_strength;
    size_t argc;
    char argv[LUME_REMOTE_MAX_ARGV][LUME_REMOTE_ARG_MAX];
} LumeRemoteLaunchPlan;

typedef enum LumeRemoteAuditKind {
    LUME_REMOTE_AUDIT_KEY_RELEASE = 1,
    LUME_REMOTE_AUDIT_MOUSE_RELEASE = 2,
    LUME_REMOTE_AUDIT_RELEASE_ALL_FLUSHED = 3,
    LUME_REMOTE_AUDIT_SOURCE_EVICT_ACKED = 4,
    LUME_REMOTE_AUDIT_PROCESS_TERMINATED = 5,
    LUME_REMOTE_AUDIT_RECLAIMED = 6
} LumeRemoteAuditKind;

typedef struct LumeRemoteAuditEntry {
    uint64_t seq;
    LumeRemoteAuditKind kind;
    uint32_t tile_id;
    uint32_t detail;
} LumeRemoteAuditEntry;

typedef void (*LumeRemoteReclaimCb)(void *ctx, uint32_t tile_id);

typedef struct LumeRemoteSession {
    LumeRemoteBackendKind kind;
    uint32_t tile_id;
    LumeRemoteManifest manifest;
    LumeRemoteAdapterState state;
    LumeRemoteAuthStrength active_auth_strength;
    bool process_running;
    bool focused;
    uint64_t idle_since_ms;

    uint32_t held_keys[LUME_REMOTE_MAX_HELD_KEYS];
    size_t held_key_count;
    uint8_t held_mouse_buttons;

    uint64_t seq_counter;
    LumeRemoteAuditEntry audit[LUME_REMOTE_AUDIT_MAX];
    size_t audit_count;

    LumeTileFence fence;
    LumeRemoteReclaimCb on_reclaimed;
    void *on_reclaimed_ctx;
    bool reclaimed;
} LumeRemoteSession;

/* ---- Contract 6 Manifest & Plugin Spec ---- */

const LumeRemotePluginSpec *lume_remote_get_spec(LumeRemoteBackendKind kind);
const char *lume_remote_auth_strength_str(LumeRemoteAuthStrength auth);
const char *lume_remote_state_str(LumeRemoteAdapterState st);

int lume_remote_manifest_validate(const LumeRemoteManifest *m);
int lume_remote_manifest_parse_json(const char *json, size_t len, LumeRemoteManifest *out);
int lume_remote_manifest_load_file(const char *path, LumeRemoteManifest *out);

/* Verifies that a plugin manifest strictly matches its plugin spec & Contract 6 isolation policy. */
int lume_remote_verify_manifest_for_kind(LumeRemoteBackendKind kind, const LumeRemoteManifest *m);

/* Scans a build-file snippet (e.g. CMakeLists.txt) to assert zero forbidden link directives
 * (-lfreerdp, target_link_libraries(... freerdp/libvncserver/deskflow/...)). */
int lume_remote_check_build_text_no_forbidden_links(const char *text, size_t len);

/* ---- External Process Boundary & Contract 3 Helpers ---- */

/* Builds an argv-only external-process launch plan (never uses a shell).
 * Fail-closed:
 *  - FreeRDP: requires nla_tls_verified==true + valid 64-hex TLS pin -> auth_strength:"cryptographic".
 *  - VNC:     requires token_verified==true -> auth_strength:"token" (NEVER cryptographic).
 *  - Deskflow: requires valid 64-hex TLS pin -> auth_strength:"cryptographic" + GPL-2.0-only boundary. */
int lume_remote_build_launch_plan(const LumeRemoteLaunchRequest *req, LumeRemoteLaunchPlan *out);

/* Emits Contract 3 tile.upsert for "rdp" or "vnc" (returns -EINVAL for non-video Deskflow). */
int lume_remote_format_tile_upsert(LumeRemoteBackendKind kind,
                                   uint32_t tile_id,
                                   const char *label,
                                   uint32_t width,
                                   uint32_t height,
                                   bool online,
                                   bool audio_active,
                                   char *out,
                                   size_t out_cap);

/* Evaluates Contract 3 consent decision: rejects allow_remember unless auth_strength==cryptographic. */
int lume_remote_check_consent_action(LumeRemoteAuthStrength auth, const char *action);

/* Formats Contract 6 adapter.heartbeat NDJSON. */
int lume_remote_format_heartbeat(const LumeRemoteSession *s,
                                 uint64_t now_ms,
                                 uint32_t rss_mb,
                                 uint32_t open_fds,
                                 char *out,
                                 size_t out_cap);

/* ---- Session Control, Anti-Stuck-Key & Dual-Fence Reclamation ---- */

int lume_remote_session_init(LumeRemoteSession *s,
                             LumeRemoteBackendKind kind,
                             uint32_t tile_id,
                             const LumeRemoteManifest *manifest,
                             uint64_t now_ms,
                             LumeRemoteReclaimCb on_reclaimed,
                             void *on_reclaimed_ctx);

int lume_remote_session_start(LumeRemoteSession *s,
                              const LumeRemoteLaunchRequest *req,
                              LumeRemoteLaunchPlan *plan_out,
                              uint64_t now_ms);

int lume_remote_session_key_event(LumeRemoteSession *s, uint32_t code, bool down);
int lume_remote_session_mouse_btn(LumeRemoteSession *s, uint8_t btn_idx, bool down);
int lume_remote_session_release_all(LumeRemoteSession *s);

/* Enforces hard invariant:
 *   all held keys/buttons released -> input.release_all flushed ->
 *   source.evict acked & BUS_EVICTED set -> external subprocess terminated. */
int lume_remote_session_handle_evict(LumeRemoteSession *s, uint32_t evict_reason, uint64_t now_ms);

uint32_t lume_remote_session_mark_render_released(LumeRemoteSession *s);
int lume_remote_session_try_reclaim(LumeRemoteSession *s);

#ifdef __cplusplus
}
#endif

#endif /* LUME_REMOTE_PLUGIN_H */

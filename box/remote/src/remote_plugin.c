/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_remote_plugin.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static const LumeRemotePluginSpec k_specs[3] = {
    {
        .kind = LUME_REMOTE_KIND_RDP,
        .adapter_name = "rdp",
        .tile_kind = "rdp",
        .license_spdx = "Apache-2.0",
        .license_class = LUME_REMOTE_LIC_APACHE_2_0,
        .max_auth_strength = LUME_REMOTE_AUTH_CRYPTOGRAPHIC,
        .separate_process_only = true,
        .static_link_forbidden = true,
        .gpl3_link_forbidden = false,
        .primary_binary = "xfreerdp",
        .fallback_binary = "wlfreerdp"
    },
    {
        .kind = LUME_REMOTE_KIND_VNC,
        .adapter_name = "vnc",
        .tile_kind = "vnc",
        .license_spdx = "GPL-2.0-or-later",
        .license_class = LUME_REMOTE_LIC_GPL_2_0_OR_LATER,
        .max_auth_strength = LUME_REMOTE_AUTH_TOKEN,
        .separate_process_only = true,
        .static_link_forbidden = true,
        .gpl3_link_forbidden = false,
        .primary_binary = "lume-vnc-worker",
        .fallback_binary = "vncviewer"
    },
    {
        .kind = LUME_REMOTE_KIND_DESKFLOW,
        .adapter_name = "deskflow",
        .tile_kind = "",
        .license_spdx = "GPL-2.0-only",
        .license_class = LUME_REMOTE_LIC_GPL_2_0_ONLY_PROCESS_ISOLATED,
        .max_auth_strength = LUME_REMOTE_AUTH_CRYPTOGRAPHIC,
        .separate_process_only = true,
        .static_link_forbidden = true,
        /* LEGAL ISOLATION INVARIANT: Deskflow is GPL-2.0-only (incompatible with GPL-3.0-only). */
        .gpl3_link_forbidden = true,
        .primary_binary = "deskflow-core",
        .fallback_binary = "deskflow-client"
    }
};

const LumeRemotePluginSpec *lume_remote_get_spec(LumeRemoteBackendKind kind) {
    for (size_t i = 0u; i < sizeof(k_specs) / sizeof(k_specs[0]); i++) {
        if (k_specs[i].kind == kind) return &k_specs[i];
    }
    return NULL;
}

const char *lume_remote_auth_strength_str(LumeRemoteAuthStrength auth) {
    switch (auth) {
        case LUME_REMOTE_AUTH_CRYPTOGRAPHIC: return "cryptographic";
        case LUME_REMOTE_AUTH_TOKEN:         return "token";
        case LUME_REMOTE_AUTH_NONE:
        default:                             return "none";
    }
}

const char *lume_remote_state_str(LumeRemoteAdapterState st) {
    switch (st) {
        case LUME_REMOTE_STATE_STARTING: return "starting";
        case LUME_REMOTE_STATE_ACTIVE:   return "active";
        case LUME_REMOTE_STATE_IDLE:     return "idle";
        case LUME_REMOTE_STATE_DRAINING: return "draining";
        case LUME_REMOTE_STATE_STOPPED:  return "stopped";
        default:                         return "stopped";
    }
}

static bool valid_token_arg(const char *s, size_t max_len) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > max_len) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' || c == ':';
        if (!ok) return false;
    }
    return true;
}

static bool valid_sha256_hex(const char *s) {
    if (!s || strlen(s) != LUME_REMOTE_SHA256_HEX_LEN) return false;
    for (size_t i = 0u; i < LUME_REMOTE_SHA256_HEX_LEN; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

static bool push_arg(LumeRemoteLaunchPlan *plan, const char *arg) {
    if (!plan || !arg || plan->argc >= LUME_REMOTE_MAX_ARGV) return false;
    int n = snprintf(plan->argv[plan->argc], LUME_REMOTE_ARG_MAX, "%s", arg);
    if (n <= 0 || (size_t)n >= LUME_REMOTE_ARG_MAX) return false;
    plan->argc++;
    return true;
}

int lume_remote_verify_manifest_for_kind(LumeRemoteBackendKind kind, const LumeRemoteManifest *m) {
    const LumeRemotePluginSpec *spec = lume_remote_get_spec(kind);
    if (!spec || !m) return -EINVAL;
    int rc = lume_remote_manifest_validate(m);
    if (rc != 0) return rc;
    if (strcmp(m->adapter, spec->adapter_name) != 0) return -EINVAL;
    if (strcmp(m->activation, "on_demand") != 0) return -EPERM;
    if (strcmp(m->isolation, "separate_process") != 0) return -EPERM;
    if (strcmp(m->auth_strength, lume_remote_auth_strength_str(spec->max_auth_strength)) != 0) {
        return -EPERM;
    }
    if (!spec->separate_process_only || !spec->static_link_forbidden) {
        return -EPERM;
    }
    if (kind == LUME_REMOTE_KIND_DESKFLOW && !spec->gpl3_link_forbidden) {
        return -EPERM;
    }
    return 0;
}

int lume_remote_build_launch_plan(const LumeRemoteLaunchRequest *req, LumeRemoteLaunchPlan *out) {
    if (!req || !out) return -EINVAL;
    const LumeRemotePluginSpec *spec = lume_remote_get_spec(req->kind);
    if (!spec) return -EINVAL;
    if (!valid_token_arg(req->host, 128u) || req->port == 0u) return -EINVAL;

    memset(out, 0, sizeof(*out));
    out->kind = req->kind;

    char buf[LUME_REMOTE_ARG_MAX];
    if (req->kind == LUME_REMOTE_KIND_RDP) {
        /* Fail-closed NLA + TLS verification: never escalate to cryptographic without verified TLS pin. */
        if (!req->nla_tls_verified || !valid_sha256_hex(req->tls_cert_sha256_hex)) {
            out->granted_auth_strength = LUME_REMOTE_AUTH_NONE;
            return -EACCES;
        }
        const char *bin = req->prefer_wayland ? spec->fallback_binary : spec->primary_binary;
        if (!push_arg(out, bin)) return -ENOBUFS;
        if (snprintf(buf, sizeof(buf), "/v:%s:%u", req->host, (unsigned)req->port) >= (int)sizeof(buf) ||
            !push_arg(out, buf)) return -ENOBUFS;
        if (!push_arg(out, "/sec:nla")) return -ENOBUFS;
        if (!push_arg(out, "/cert:tofu")) return -ENOBUFS;
        if (snprintf(buf, sizeof(buf), "/cert-fingerprint:sha256:%s", req->tls_cert_sha256_hex) >= (int)sizeof(buf) ||
            !push_arg(out, buf)) return -ENOBUFS;
        if (req->username && req->username[0] != '\0') {
            if (!valid_token_arg(req->username, 64u)) return -EINVAL;
            if (snprintf(buf, sizeof(buf), "/u:%s", req->username) >= (int)sizeof(buf) ||
                !push_arg(out, buf)) return -ENOBUFS;
        }
        uint32_t w = req->width ? req->width : 1920u;
        uint32_t h = req->height ? req->height : 1080u;
        if (snprintf(buf, sizeof(buf), "/size:%ux%u", (unsigned)w, (unsigned)h) >= (int)sizeof(buf) ||
            !push_arg(out, buf)) return -ENOBUFS;
        out->granted_auth_strength = LUME_REMOTE_AUTH_CRYPTOGRAPHIC;
        return 0;
    }

    if (req->kind == LUME_REMOTE_KIND_VNC) {
        if (!req->token_verified) {
            out->granted_auth_strength = LUME_REMOTE_AUTH_NONE;
            return -EACCES;
        }
        if (!push_arg(out, spec->primary_binary)) return -ENOBUFS;
        if (!push_arg(out, "--host")) return -ENOBUFS;
        if (!push_arg(out, req->host)) return -ENOBUFS;
        if (snprintf(buf, sizeof(buf), "%u", (unsigned)req->port) >= (int)sizeof(buf) ||
            !push_arg(out, "--port") || !push_arg(out, buf)) return -ENOBUFS;
        if (!push_arg(out, "--auth-mode") || !push_arg(out, "token")) return -ENOBUFS;
        /* VNC never escalates beyond token auth_strength. */
        out->granted_auth_strength = LUME_REMOTE_AUTH_TOKEN;
        return 0;
    }

    if (req->kind == LUME_REMOTE_KIND_DESKFLOW) {
        /* GPL-2.0-only external process boundary with mandatory TLS fingerprint pinning. */
        if (!valid_sha256_hex(req->tls_cert_sha256_hex)) {
            out->granted_auth_strength = LUME_REMOTE_AUTH_NONE;
            return -EACCES;
        }
        if (!push_arg(out, spec->primary_binary)) return -ENOBUFS;
        if (!push_arg(out, "client")) return -ENOBUFS;
        if (!push_arg(out, "--no-daemon")) return -ENOBUFS;
        if (!push_arg(out, "--enable-crypto")) return -ENOBUFS;
        if (snprintf(buf, sizeof(buf), "--tls-fingerprint=%s", req->tls_cert_sha256_hex) >= (int)sizeof(buf) ||
            !push_arg(out, buf)) return -ENOBUFS;
        if (snprintf(buf, sizeof(buf), "%s:%u", req->host, (unsigned)req->port) >= (int)sizeof(buf) ||
            !push_arg(out, buf)) return -ENOBUFS;
        out->granted_auth_strength = LUME_REMOTE_AUTH_CRYPTOGRAPHIC;
        return 0;
    }

    return -EINVAL;
}

int lume_remote_format_tile_upsert(LumeRemoteBackendKind kind,
                                   uint32_t tile_id,
                                   const char *label,
                                   uint32_t width,
                                   uint32_t height,
                                   bool online,
                                   bool audio_active,
                                   char *out,
                                   size_t out_cap) {
    if (!out || out_cap == 0u || tile_id == 0u || !label || label[0] == '\0') return -EINVAL;
    const LumeRemotePluginSpec *spec = lume_remote_get_spec(kind);
    if (!spec || spec->tile_kind[0] == '\0') return -EINVAL;
    if (online && (width == 0u || height == 0u)) return -EINVAL;

    for (const unsigned char *p = (const unsigned char *)label; *p != '\0'; p++) {
        if (*p < 0x20u || *p == 0x7Fu || *p == '"' || *p == '\\') return -EINVAL;
    }

    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"tile.upsert\",\"tile_id\":%u,\"kind\":\"%s\","
        "\"label\":\"%s\",\"width\":%u,\"height\":%u,\"online\":%s,"
        "\"audio_active\":%s,\"single_window\":false}",
        LUME_REMOTE_BUS_VERSION, tile_id, spec->tile_kind, label, width, height,
        online ? "true" : "false", audio_active ? "true" : "false");
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    return 0;
}

int lume_remote_check_consent_action(LumeRemoteAuthStrength auth, const char *action) {
    if (!action) return -EINVAL;
    if (strcmp(action, "allow") == 0 || strcmp(action, "deny") == 0) return 0;
    if (strcmp(action, "allow_remember") == 0) {
        return (auth == LUME_REMOTE_AUTH_CRYPTOGRAPHIC) ? 0 : -EPERM;
    }
    return -EINVAL;
}

int lume_remote_format_heartbeat(const LumeRemoteSession *s,
                                 uint64_t now_ms,
                                 uint32_t rss_mb,
                                 uint32_t open_fds,
                                 char *out,
                                 size_t out_cap) {
    if (!s || !out || out_cap == 0u) return -EINVAL;
    uint64_t idle_ms = (s->state == LUME_REMOTE_STATE_IDLE && now_ms >= s->idle_since_ms)
                           ? (now_ms - s->idle_since_ms)
                           : 0u;
    uint32_t active_tiles = s->process_running ? 1u : 0u;
    int n = snprintf(
        out, out_cap,
        "{\"v\":%u,\"type\":\"adapter.heartbeat\",\"adapter\":\"%s\",\"state\":\"%s\","
        "\"auth_strength\":\"%s\",\"idle_ms\":%llu,\"rss_mb\":%u,\"open_fds\":%u,"
        "\"active_tiles\":%u}",
        LUME_REMOTE_BUS_VERSION,
        s->manifest.adapter,
        lume_remote_state_str(s->state),
        lume_remote_auth_strength_str(s->active_auth_strength),
        (unsigned long long)idle_ms,
        rss_mb,
        open_fds,
        active_tiles);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    return 0;
}

/* ---- Session, Anti-Stuck-Key & Dual-Fence Reclamation ---- */

static void rec_audit(LumeRemoteSession *s, LumeRemoteAuditKind kind, uint32_t detail) {
    if (!s || s->audit_count >= LUME_REMOTE_AUDIT_MAX) return;
    LumeRemoteAuditEntry *e = &s->audit[s->audit_count++];
    e->seq = ++s->seq_counter;
    e->kind = kind;
    e->tile_id = s->tile_id;
    e->detail = detail;
}

static void on_remote_fence_reclaimed(void *ctx, uint32_t tile_id) {
    LumeRemoteSession *s = (LumeRemoteSession *)ctx;
    if (!s) return;
    s->reclaimed = true;
    rec_audit(s, LUME_REMOTE_AUDIT_RECLAIMED, 0u);
    if (s->on_reclaimed) {
        s->on_reclaimed(s->on_reclaimed_ctx, tile_id);
    }
}

int lume_remote_session_init(LumeRemoteSession *s,
                             LumeRemoteBackendKind kind,
                             uint32_t tile_id,
                             const LumeRemoteManifest *manifest,
                             uint64_t now_ms,
                             LumeRemoteReclaimCb on_reclaimed,
                             void *on_reclaimed_ctx) {
    if (!s || tile_id == 0u || !manifest) return -EINVAL;
    int rc = lume_remote_verify_manifest_for_kind(kind, manifest);
    if (rc != 0) return rc;

    memset(s, 0, sizeof(*s));
    s->kind = kind;
    s->tile_id = tile_id;
    s->manifest = *manifest;
    s->state = LUME_REMOTE_STATE_IDLE;
    s->active_auth_strength = LUME_REMOTE_AUTH_NONE;
    s->idle_since_ms = now_ms;
    s->on_reclaimed = on_reclaimed;
    s->on_reclaimed_ctx = on_reclaimed_ctx;

    return lume_tile_fence_init(&s->fence, tile_id, on_remote_fence_reclaimed, s);
}

int lume_remote_session_start(LumeRemoteSession *s,
                              const LumeRemoteLaunchRequest *req,
                              LumeRemoteLaunchPlan *plan_out,
                              uint64_t now_ms) {
    if (!s || !req || req->kind != s->kind) return -EINVAL;
    LumeRemoteLaunchPlan plan;
    int rc = lume_remote_build_launch_plan(req, &plan);
    if (rc != 0) {
        s->active_auth_strength = LUME_REMOTE_AUTH_NONE;
        s->process_running = false;
        return rc;
    }
    s->active_auth_strength = plan.granted_auth_strength;
    s->process_running = true;
    s->focused = true;
    s->state = LUME_REMOTE_STATE_ACTIVE;
    s->idle_since_ms = now_ms;
    if (plan_out) *plan_out = plan;
    return 0;
}

int lume_remote_session_key_event(LumeRemoteSession *s, uint32_t code, bool down) {
    if (!s || code == 0u) return -EINVAL;
    if (!s->process_running || !s->focused) return -EACCES;
    if (down) {
        for (size_t i = 0u; i < s->held_key_count; i++) {
            if (s->held_keys[i] == code) return 0;
        }
        if (s->held_key_count >= LUME_REMOTE_MAX_HELD_KEYS) return -ENOSPC;
        s->held_keys[s->held_key_count++] = code;
    } else {
        for (size_t i = 0u; i < s->held_key_count; i++) {
            if (s->held_keys[i] == code) {
                for (size_t j = i; j + 1u < s->held_key_count; j++) {
                    s->held_keys[j] = s->held_keys[j + 1u];
                }
                s->held_key_count--;
                s->held_keys[s->held_key_count] = 0u;
                break;
            }
        }
    }
    return 0;
}

int lume_remote_session_mouse_btn(LumeRemoteSession *s, uint8_t btn_idx, bool down) {
    if (!s || btn_idx >= 5u) return -EINVAL;
    if (!s->process_running || !s->focused) return -EACCES;
    uint8_t mask = (uint8_t)(1u << btn_idx);
    if (down) {
        s->held_mouse_buttons = (uint8_t)(s->held_mouse_buttons | mask);
    } else {
        s->held_mouse_buttons = (uint8_t)(s->held_mouse_buttons & (uint8_t)(~mask));
    }
    return 0;
}

int lume_remote_session_release_all(LumeRemoteSession *s) {
    if (!s) return -EINVAL;
    uint32_t released = 0u;
    for (size_t i = s->held_key_count; i > 0u; i--) {
        uint32_t code = s->held_keys[i - 1u];
        rec_audit(s, LUME_REMOTE_AUDIT_KEY_RELEASE, code);
        released++;
    }
    s->held_key_count = 0u;
    memset(s->held_keys, 0, sizeof(s->held_keys));

    for (uint8_t b = 0u; b < 5u; b++) {
        uint8_t mask = (uint8_t)(1u << b);
        if ((s->held_mouse_buttons & mask) != 0u) {
            rec_audit(s, LUME_REMOTE_AUDIT_MOUSE_RELEASE, (uint32_t)b);
            released++;
        }
    }
    s->held_mouse_buttons = 0u;
    rec_audit(s, LUME_REMOTE_AUDIT_RELEASE_ALL_FLUSHED, released);
    return 0;
}

int lume_remote_session_handle_evict(LumeRemoteSession *s, uint32_t evict_reason, uint64_t now_ms) {
    if (!s) return -EINVAL;
    /* Hard ordering invariant:
     * 1. Release all held keys/mouse buttons and flush input.release_all.
     * 2. Acknowledge source.evict and mark BUS_EVICTED fence.
     * 3. Terminate external subprocess boundary. */
    (void)lume_remote_session_release_all(s);
    s->focused = false;

    rec_audit(s, LUME_REMOTE_AUDIT_SOURCE_EVICT_ACKED, evict_reason);
    (void)lume_tile_fence_mark_bus_evicted(&s->fence);

    if (s->process_running) {
        s->process_running = false;
        rec_audit(s, LUME_REMOTE_AUDIT_PROCESS_TERMINATED, 0u);
    }
    s->state = LUME_REMOTE_STATE_DRAINING;
    s->idle_since_ms = now_ms;
    return 0;
}

uint32_t lume_remote_session_mark_render_released(LumeRemoteSession *s) {
    if (!s) return 0u;
    return lume_tile_fence_mark_render_released(&s->fence);
}

int lume_remote_session_try_reclaim(LumeRemoteSession *s) {
    if (!s) return -EINVAL;
    int rc = lume_tile_fence_try_destroy(&s->fence);
    if (rc == 0) {
        s->state = LUME_REMOTE_STATE_STOPPED;
    }
    return rc;
}

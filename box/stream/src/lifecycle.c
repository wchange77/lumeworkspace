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

#include "lume_stream_lifecycle.h"
#include "stream_internal.h"

#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

const char *lume_adapter_state_str(LumeAdapterState state) {
    switch (state) {
        case LUME_ADAPTER_STATE_STARTING: return "starting";
        case LUME_ADAPTER_STATE_ACTIVE:   return "active";
        case LUME_ADAPTER_STATE_IDLE:     return "idle";
        case LUME_ADAPTER_STATE_DRAINING: return "draining";
        case LUME_ADAPTER_STATE_STOPPED:  return "stopped";
        default:                          return "stopped";
    }
}

void lume_stream_manifest_init_default(LumeAdapterManifest *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    snprintf(out->adapter, sizeof(out->adapter), "%s", LUME_STREAM_ADAPTER_NAME);
    snprintf(out->activation, sizeof(out->activation), "%s", "on_demand");
    snprintf(out->isolation, sizeof(out->isolation), "%s", "separate_process");
    out->idle_timeout_ms = LUME_STREAM_IDLE_DEFAULT_MS;
    out->heartbeat_interval_ms = LUME_STREAM_HB_DEFAULT_MS;
    out->max_rss_mb = LUME_STREAM_RSS_DEFAULT_MB;
    out->max_fds = LUME_STREAM_FDS_DEFAULT;
    snprintf(out->auth_strength, sizeof(out->auth_strength), "%s", LUME_STREAM_AUTH_STRENGTH_NONE);
}

static bool valid_adapter_name(const char *s) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > 64u) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  (i > 0u && (c == '_' || c == '-'));
        if (!ok) return false;
    }
    return true;
}

static int validate_manifest(const LumeAdapterManifest *m) {
    if (!m) return -EINVAL;
    if (!valid_adapter_name(m->adapter)) return -EINVAL;
    if (strcmp(m->activation, "on_demand") != 0 && strcmp(m->activation, "always_on") != 0) {
        return -EINVAL;
    }
    if (strcmp(m->isolation, "separate_process") != 0) {
        return -EINVAL;
    }
    if (m->idle_timeout_ms < LUME_STREAM_IDLE_MIN_MS ||
        m->idle_timeout_ms > LUME_STREAM_IDLE_MAX_MS) {
        return -EINVAL;
    }
    if (m->heartbeat_interval_ms < LUME_STREAM_HB_MIN_MS ||
        m->heartbeat_interval_ms > LUME_STREAM_HB_MAX_MS) {
        return -EINVAL;
    }
    if (m->max_rss_mb < LUME_STREAM_RSS_MIN_MB || m->max_rss_mb > LUME_STREAM_RSS_MAX_MB) {
        return -EINVAL;
    }
    if (m->max_fds < LUME_STREAM_FDS_MIN || m->max_fds > LUME_STREAM_FDS_MAX) {
        return -EINVAL;
    }
    if (strcmp(m->auth_strength, "cryptographic") != 0 &&
        strcmp(m->auth_strength, "token") != 0 &&
        strcmp(m->auth_strength, "none") != 0) {
        return -EINVAL;
    }
    return 0;
}

int lume_stream_manifest_parse_json(const char *json, size_t json_len, LumeAdapterManifest *out) {
    if (!json || json_len == 0u || !out) return -EINVAL;
    LumeAdapterManifest tmp;
    memset(&tmp, 0, sizeof(tmp));

    LumeJsonCursor c = { json, json + json_len };
    if (!lume_json_consume_char(&c, '{')) return -EINVAL;

    uint32_t seen = 0u;
    if (!lume_json_consume_char(&c, '}')) {
        for (;;) {
            char key[64];
            if (lume_json_parse_string(&c, key, sizeof(key), NULL) != 0) return -EINVAL;
            if (!lume_json_consume_char(&c, ':')) return -EINVAL;

            uint32_t bit = 0u;
            if (strcmp(key, "adapter") == 0) {
                bit = 1u << 0;
                if (lume_json_parse_string(&c, tmp.adapter, sizeof(tmp.adapter), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "activation") == 0) {
                bit = 1u << 1;
                if (lume_json_parse_string(&c, tmp.activation, sizeof(tmp.activation), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "isolation") == 0) {
                bit = 1u << 2;
                if (lume_json_parse_string(&c, tmp.isolation, sizeof(tmp.isolation), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "idle_timeout_ms") == 0) {
                bit = 1u << 3;
                uint64_t v = 0u;
                if (lume_json_parse_uint64(&c, &v) != 0 || v > UINT32_MAX) return -EINVAL;
                tmp.idle_timeout_ms = (uint32_t)v;
            } else if (strcmp(key, "heartbeat_interval_ms") == 0) {
                bit = 1u << 4;
                uint64_t v = 0u;
                if (lume_json_parse_uint64(&c, &v) != 0 || v > UINT32_MAX) return -EINVAL;
                tmp.heartbeat_interval_ms = (uint32_t)v;
            } else if (strcmp(key, "max_rss_mb") == 0) {
                bit = 1u << 5;
                uint64_t v = 0u;
                if (lume_json_parse_uint64(&c, &v) != 0 || v > UINT32_MAX) return -EINVAL;
                tmp.max_rss_mb = (uint32_t)v;
            } else if (strcmp(key, "max_fds") == 0) {
                bit = 1u << 6;
                uint64_t v = 0u;
                if (lume_json_parse_uint64(&c, &v) != 0 || v > UINT32_MAX) return -EINVAL;
                tmp.max_fds = (uint32_t)v;
            } else if (strcmp(key, "auth_strength") == 0) {
                bit = 1u << 7;
                if (lume_json_parse_string(&c, tmp.auth_strength, sizeof(tmp.auth_strength), NULL) != 0) return -EINVAL;
            } else {
                /* Contract 6 schema enforces additionalProperties: false. */
                return -EINVAL;
            }

            if ((seen & bit) != 0u) return -EINVAL; /* duplicate key */
            seen |= bit;

            if (lume_json_consume_char(&c, '}')) break;
            if (!lume_json_consume_char(&c, ',')) return -EINVAL;
        }
    }

    lume_json_skip_ws(&c);
    if (c.p != c.end) return -EINVAL;
    if (seen != 0xFFu) return -EINVAL; /* all 8 required fields must be present */

    int rc = validate_manifest(&tmp);
    if (rc != 0) return rc;
    *out = tmp;
    return 0;
}

int lume_stream_manifest_load_file(const char *path, LumeAdapterManifest *out) {
    if (!path || !out) return -EINVAL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return -errno;
    char buf[4096];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, fp);
    int ferr = ferror(fp);
    bool eof = feof(fp) != 0;
    fclose(fp);
    if (ferr || (!eof && n == sizeof(buf) - 1u)) {
        return -EIO;
    }
    buf[n] = '\0';
    return lume_stream_manifest_parse_json(buf, n, out);
}

int lume_stream_lifecycle_init(LumeStreamLifecycle *lc,
                               const LumeAdapterManifest *manifest,
                               uint64_t now_ms) {
    if (!lc) return -EINVAL;
    LumeAdapterManifest m;
    if (manifest) {
        m = *manifest;
        int rc = validate_manifest(&m);
        if (rc != 0) return rc;
    } else {
        lume_stream_manifest_init_default(&m);
    }
    memset(lc, 0, sizeof(*lc));
    lc->manifest = m;
    lc->state = LUME_ADAPTER_STATE_STARTING;
    lc->stop_reason = LUME_STOP_NONE;
    lc->started_ms = now_ms;
    lc->idle_since_ms = now_ms;
    lc->last_heartbeat_ms = now_ms;
    return 0;
}

int lume_stream_lifecycle_mark_ready(LumeStreamLifecycle *lc, uint64_t now_ms) {
    if (!lc) return -EINVAL;
    if (lc->state != LUME_ADAPTER_STATE_STARTING) return -EINVAL;
    if (lc->active_tiles > 0u) {
        lc->state = LUME_ADAPTER_STATE_ACTIVE;
    } else {
        lc->state = LUME_ADAPTER_STATE_IDLE;
        lc->idle_since_ms = now_ms;
    }
    return 0;
}

int lume_stream_lifecycle_set_active_tiles(LumeStreamLifecycle *lc,
                                           uint32_t active_tiles,
                                           uint64_t now_ms) {
    if (!lc || active_tiles > LUME_STREAM_MAX_TILES) return -EINVAL;
    lc->active_tiles = active_tiles;
    if (lc->state == LUME_ADAPTER_STATE_DRAINING || lc->state == LUME_ADAPTER_STATE_STOPPED) {
        return 0;
    }
    if (active_tiles > 0u) {
        lc->state = LUME_ADAPTER_STATE_ACTIVE;
        lc->idle_since_ms = now_ms;
    } else if (lc->state == LUME_ADAPTER_STATE_ACTIVE) {
        lc->state = LUME_ADAPTER_STATE_IDLE;
        lc->idle_since_ms = now_ms;
    }
    return 0;
}

void lume_stream_lifecycle_request_drain(LumeStreamLifecycle *lc, LumeStreamStopReason reason) {
    if (!lc) return;
    if (lc->state != LUME_ADAPTER_STATE_STOPPED) {
        lc->state = LUME_ADAPTER_STATE_DRAINING;
        if (lc->stop_reason == LUME_STOP_NONE) {
            lc->stop_reason = reason;
        }
    }
}

void lume_stream_lifecycle_mark_stopped(LumeStreamLifecycle *lc) {
    if (!lc) return;
    lc->active_tiles = 0u;
    lc->state = LUME_ADAPTER_STATE_STOPPED;
}

int lume_stream_lifecycle_tick(LumeStreamLifecycle *lc,
                               uint64_t now_ms,
                               uint32_t rss_mb,
                               uint32_t open_fds,
                               bool *emit_hb_out,
                               LumeStreamHeartbeat *hb_out) {
    if (!lc) return -EINVAL;
    lc->last_rss_mb = rss_mb;
    lc->last_open_fds = open_fds;

    bool state_changed = false;
    if (lc->state != LUME_ADAPTER_STATE_DRAINING && lc->state != LUME_ADAPTER_STATE_STOPPED) {
        if (rss_mb > lc->manifest.max_rss_mb) {
            lc->state = LUME_ADAPTER_STATE_DRAINING;
            lc->stop_reason = LUME_STOP_RSS_LIMIT;
            state_changed = true;
        } else if (open_fds > lc->manifest.max_fds) {
            lc->state = LUME_ADAPTER_STATE_DRAINING;
            lc->stop_reason = LUME_STOP_FD_LIMIT;
            state_changed = true;
        } else if (lc->state == LUME_ADAPTER_STATE_IDLE &&
                   strcmp(lc->manifest.activation, "on_demand") == 0) {
            uint64_t idle_ms = (now_ms >= lc->idle_since_ms) ? (now_ms - lc->idle_since_ms) : 0u;
            if (idle_ms >= lc->manifest.idle_timeout_ms) {
                lc->state = LUME_ADAPTER_STATE_DRAINING;
                lc->stop_reason = LUME_STOP_IDLE_TIMEOUT;
                state_changed = true;
            }
        }
    }

    uint64_t idle_ms = 0u;
    if (lc->state == LUME_ADAPTER_STATE_IDLE ||
        (lc->state == LUME_ADAPTER_STATE_DRAINING && lc->active_tiles == 0u)) {
        idle_ms = (now_ms >= lc->idle_since_ms) ? (now_ms - lc->idle_since_ms) : 0u;
    }

    bool due = !lc->has_emitted_hb || state_changed ||
               (now_ms >= lc->last_heartbeat_ms &&
                (now_ms - lc->last_heartbeat_ms) >= lc->manifest.heartbeat_interval_ms);

    if (emit_hb_out) *emit_hb_out = due;
    if (due) {
        lc->has_emitted_hb = true;
        lc->last_heartbeat_ms = now_ms;
        if (hb_out) {
            memset(hb_out, 0, sizeof(*hb_out));
            snprintf(hb_out->adapter, sizeof(hb_out->adapter), "%s", lc->manifest.adapter);
            hb_out->state = lc->state;
            snprintf(hb_out->auth_strength, sizeof(hb_out->auth_strength), "%s",
                     lc->manifest.auth_strength);
            hb_out->idle_ms = idle_ms;
            hb_out->rss_mb = rss_mb;
            hb_out->open_fds = open_fds;
            hb_out->active_tiles = lc->active_tiles;
        }
    }
    return 0;
}

int lume_stream_sample_resources(uint32_t *rss_mb_out, uint32_t *open_fds_out) {
    uint32_t rss_mb = 0u;
    uint32_t open_fds = 0u;

#if defined(__linux__)
    FILE *fp = fopen("/proc/self/statm", "r");
    if (fp) {
        unsigned long size_pages = 0ul;
        unsigned long res_pages = 0ul;
        if (fscanf(fp, "%lu %lu", &size_pages, &res_pages) == 2) {
            long pg = sysconf(_SC_PAGESIZE);
            if (pg > 0) {
                uint64_t bytes = (uint64_t)res_pages * (uint64_t)pg;
                rss_mb = (uint32_t)(bytes / (1024u * 1024u));
            }
        }
        fclose(fp);
    }
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] != '.') {
                open_fds++;
            }
        }
        closedir(dir);
        if (open_fds > 0u) open_fds--; /* exclude dir fd itself */
    }
#elif defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
        rss_mb = (uint32_t)(info.resident_size / (1024u * 1024u));
    } else {
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) == 0) {
            rss_mb = (uint32_t)((uint64_t)ru.ru_maxrss / (1024u * 1024u));
        }
    }
    DIR *dir = opendir("/dev/fd");
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] != '.') {
                open_fds++;
            }
        }
        closedir(dir);
        if (open_fds > 0u) open_fds--;
    }
#else
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        rss_mb = (uint32_t)((uint64_t)ru.ru_maxrss / 1024u);
    }
    open_fds = 3u;
#endif

    if (rss_mb_out) *rss_mb_out = rss_mb;
    if (open_fds_out) *open_fds_out = open_fds;
    return 0;
}

int lume_stream_format_heartbeat_json(const LumeStreamHeartbeat *hb,
                                      char *out,
                                      size_t out_cap,
                                      size_t *out_len) {
    if (!hb || !out || out_cap == 0u) return -EINVAL;
    if (!valid_adapter_name(hb->adapter) || hb->active_tiles > LUME_STREAM_MAX_TILES) {
        return -EINVAL;
    }
    const char *auth = (hb->auth_strength[0] != '\0') ? hb->auth_strength : LUME_STREAM_AUTH_STRENGTH_NONE;
    if (strcmp(auth, "cryptographic") != 0 &&
        strcmp(auth, "token") != 0 &&
        strcmp(auth, "none") != 0) {
        return -EINVAL;
    }
    int n = snprintf(
        out,
        out_cap,
        "{\"v\":%u,\"type\":\"adapter.heartbeat\",\"adapter\":\"%s\",\"state\":\"%s\","
        "\"auth_strength\":\"%s\",\"idle_ms\":%llu,\"rss_mb\":%u,\"open_fds\":%u,"
        "\"active_tiles\":%u}",
        LUME_STREAM_BUS_VERSION,
        hb->adapter,
        lume_adapter_state_str(hb->state),
        auth,
        (unsigned long long)hb->idle_ms,
        hb->rss_mb,
        hb->open_fds,
        hb->active_tiles);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

static bool valid_req_id(const char *s) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > LUME_STREAM_REQ_ID_MAX) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x21u || c > 0x7Eu) return false;
    }
    return true;
}

static bool valid_text_field(const char *s, size_t max_len) {
    if (!s || s[0] == '\0') return false;
    size_t len = strlen(s);
    if (len > max_len || !lume_stream_is_valid_utf8(s, len)) return false;
    bool has_non_space = false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c == 0x7Fu) return false;
        if (c != ' ') has_non_space = true;
    }
    return has_non_space;
}

int lume_stream_bus_format_source_request(const char *req_id,
                                          const char *protocol,
                                          const char *peer_id,
                                          const char *label,
                                          char *out,
                                          size_t out_cap,
                                          size_t *out_len) {
    if (!out || out_cap == 0u || !protocol) return -EINVAL;
    if (strcmp(protocol, "dlna") != 0 && strcmp(protocol, "stream") != 0) {
        return -EINVAL;
    }
    if (!valid_req_id(req_id) ||
        !valid_text_field(peer_id, LUME_STREAM_PEER_ID_MAX) ||
        !valid_text_field(label, LUME_STREAM_LABEL_MAX)) {
        return -EINVAL;
    }

    char esc_req[LUME_STREAM_REQ_ID_MAX * 2u + 1u];
    char esc_peer[LUME_STREAM_PEER_ID_MAX * 2u + 1u];
    char esc_label[LUME_STREAM_LABEL_MAX * 2u + 1u];
    (void)lume_stream_json_escape(esc_req, sizeof(esc_req), req_id, strlen(req_id));
    (void)lume_stream_json_escape(esc_peer, sizeof(esc_peer), peer_id, strlen(peer_id));
    (void)lume_stream_json_escape(esc_label, sizeof(esc_label), label, strlen(label));

    /* Mandatory Contract 3 security invariant: DLNA and unauthenticated LAN streams
     * MUST always declare auth_strength:"none" so hub/ enforces single-use allow only. */
    int n = snprintf(
        out,
        out_cap,
        "{\"v\":%u,\"type\":\"source.request\",\"req_id\":\"%s\",\"protocol\":\"%s\","
        "\"peer_id\":\"%s\",\"label\":\"%s\",\"auth_strength\":\"none\"}",
        LUME_STREAM_BUS_VERSION,
        esc_req,
        protocol,
        esc_peer,
        esc_label);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

int lume_stream_bus_format_tile_upsert(uint32_t tile_id,
                                       const char *kind,
                                       const char *label,
                                       uint32_t width,
                                       uint32_t height,
                                       bool online,
                                       bool audio_active,
                                       char *out,
                                       size_t out_cap,
                                       size_t *out_len) {
    if (!out || out_cap == 0u || tile_id == 0u || !kind) return -EINVAL;
    if (strcmp(kind, "stream") != 0 && strcmp(kind, "dlna") != 0) return -EINVAL;
    if (!valid_text_field(label, LUME_STREAM_LABEL_MAX)) return -EINVAL;
    if (online && (width == 0u || height == 0u)) return -EINVAL;

    char esc_label[LUME_STREAM_LABEL_MAX * 2u + 1u];
    (void)lume_stream_json_escape(esc_label, sizeof(esc_label), label, strlen(label));

    int n = snprintf(
        out,
        out_cap,
        "{\"v\":%u,\"type\":\"tile.upsert\",\"tile_id\":%u,\"kind\":\"%s\","
        "\"label\":\"%s\",\"width\":%u,\"height\":%u,\"online\":%s,"
        "\"audio_active\":%s,\"single_window\":false}",
        LUME_STREAM_BUS_VERSION,
        tile_id,
        kind,
        esc_label,
        width,
        height,
        online ? "true" : "false",
        audio_active ? "true" : "false");
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

int lume_stream_bus_parse_event(const char *line, size_t line_len, LumeBusEvent *out) {
    if (!line || line_len == 0u || line_len > LUME_STREAM_BUS_LINE_MAX || !out) {
        return -EINVAL;
    }
    LumeBusEvent ev;
    memset(&ev, 0, sizeof(ev));

    LumeJsonCursor c = { line, line + line_len };
    if (!lume_json_consume_char(&c, '{')) return -EINVAL;

    uint64_t version = 0u;
    uint32_t seen = 0u;
    bool has_v = false;
    char msg_type[48] = {0};
    char action_str[32] = {0};
    char reason_str[32] = {0};
    bool has_ok = false;

    if (!lume_json_consume_char(&c, '}')) {
        for (;;) {
            char key[64];
            if (lume_json_parse_string(&c, key, sizeof(key), NULL) != 0) return -EINVAL;
            if (!lume_json_consume_char(&c, ':')) return -EINVAL;

            uint32_t bit = 0u;
            if (strcmp(key, "v") == 0) {
                bit = 1u << 0;
                if (lume_json_parse_uint64(&c, &version) != 0) return -EINVAL;
                has_v = true;
            } else if (strcmp(key, "type") == 0) {
                bit = 1u << 1;
                if (lume_json_parse_string(&c, msg_type, sizeof(msg_type), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "req_id") == 0) {
                bit = 1u << 2;
                if (lume_json_parse_string(&c, ev.req_id, sizeof(ev.req_id), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "action") == 0) {
                bit = 1u << 3;
                if (lume_json_parse_string(&c, action_str, sizeof(action_str), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "reason") == 0) {
                bit = 1u << 4;
                if (lume_json_parse_string(&c, reason_str, sizeof(reason_str), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "tile_id") == 0) {
                bit = 1u << 5;
                uint64_t v = 0u;
                if (lume_json_parse_uint64(&c, &v) != 0 || v > UINT32_MAX) return -EINVAL;
                ev.tile_id = (uint32_t)v;
            } else if (strcmp(key, "replaced_by_tile_id") == 0) {
                bit = 1u << 6;
                uint64_t v = 0u;
                if (lume_json_parse_uint64(&c, &v) != 0 || v > UINT32_MAX) return -EINVAL;
                ev.replaced_by_tile_id = (uint32_t)v;
            } else if (strcmp(key, "base_rev") == 0) {
                bit = 1u << 7;
                if (lume_json_parse_uint64(&c, &ev.base_rev) != 0) return -EINVAL;
            } else if (strcmp(key, "state_rev") == 0) {
                bit = 1u << 8;
                if (lume_json_parse_uint64(&c, &ev.state_rev) != 0) return -EINVAL;
            } else if (strcmp(key, "visibility") == 0) {
                bit = 1u << 9;
                if (lume_json_parse_string(&c, ev.visibility, sizeof(ev.visibility), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "ok") == 0) {
                bit = 1u << 10;
                if (lume_json_parse_bool(&c, &ev.ack_ok) != 0) return -EINVAL;
                has_ok = true;
            } else if (strcmp(key, "error_code") == 0) {
                bit = 1u << 11;
                if (lume_json_parse_string(&c, ev.error_code, sizeof(ev.error_code), NULL) != 0) return -EINVAL;
            } else {
                if (lume_json_skip_value(&c, 0) != 0) return -EINVAL;
            }

            if (bit != 0u) {
                if ((seen & bit) != 0u) return -EINVAL; /* reject duplicate keys */
                seen |= bit;
            }

            if (lume_json_consume_char(&c, '}')) break;
            if (!lume_json_consume_char(&c, ',')) return -EINVAL;
        }
    }

    lume_json_skip_ws(&c);
    if (c.p != c.end || !has_v || version != LUME_STREAM_BUS_VERSION) {
        return -EINVAL;
    }

    if (strcmp(msg_type, "source.decision") == 0) {
        if (!valid_req_id(ev.req_id)) return -EINVAL;
        if (strcmp(action_str, "allow") == 0) {
            ev.consent_action = LUME_CONSENT_ALLOW;
        } else if (strcmp(action_str, "allow_remember") == 0) {
            ev.consent_action = LUME_CONSENT_ALLOW_REMEMBER;
        } else if (strcmp(action_str, "deny") == 0) {
            ev.consent_action = LUME_CONSENT_DENY;
        } else {
            return -EINVAL;
        }
        ev.type = LUME_BUS_EVENT_SOURCE_DECISION;
    } else if (strcmp(msg_type, "source.evict") == 0) {
        if (ev.tile_id == 0u) return -EINVAL;
        if (ev.replaced_by_tile_id != 0u && ev.replaced_by_tile_id == ev.tile_id) return -EINVAL;
        if (strcmp(reason_str, "fifo_capacity") == 0) {
            ev.evict_reason = LUME_EVICT_FIFO_CAPACITY;
        } else if (strcmp(reason_str, "operator_close") == 0) {
            ev.evict_reason = LUME_EVICT_OPERATOR_CLOSE;
        } else if (strcmp(reason_str, "revoked") == 0) {
            ev.evict_reason = LUME_EVICT_REVOKED;
        } else {
            return -EINVAL;
        }
        ev.type = LUME_BUS_EVENT_SOURCE_EVICT;
    } else if (strcmp(msg_type, "tile.qos") == 0) {
        if (ev.tile_id == 0u) return -EINVAL;
        if (strcmp(ev.visibility, "focus") != 0 &&
            strcmp(ev.visibility, "peripheral") != 0 &&
            strcmp(ev.visibility, "hidden") != 0) {
            return -EINVAL;
        }
        ev.type = LUME_BUS_EVENT_TILE_QOS;
    } else if (strcmp(msg_type, "ack") == 0) {
        if (!has_ok) return -EINVAL;
        ev.type = LUME_BUS_EVENT_ACK;
    } else {
        return -EPROTONOSUPPORT;
    }

    *out = ev;
    return 0;
}

int lume_stream_bus_connect_unix(const char *socket_path) {
    if (!socket_path || socket_path[0] == '\0') return -EINVAL;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(socket_path) >= sizeof(addr.sun_path)) return -ENAMETOOLONG;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    lume_stream_set_cloexec(fd);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    return fd;
}

int lume_stream_bus_send_line(int fd, const char *json_line, size_t len) {
    if (fd < 0 || !json_line || len == 0u || len > LUME_STREAM_BUS_LINE_MAX) return -EINVAL;

    char nl = '\n';
    size_t total = len + 1u;
    size_t sent = 0u;
    bool use_writev = false;

    while (sent < total) {
        struct iovec iov[2];
        int iovcnt = 0;
        if (sent < len) {
            iov[iovcnt].iov_base = (void *)(json_line + sent);
            iov[iovcnt].iov_len = len - sent;
            iovcnt++;
            iov[iovcnt].iov_base = &nl;
            iov[iovcnt].iov_len = 1u;
            iovcnt++;
        } else {
            iov[iovcnt].iov_base = &nl;
            iov[iovcnt].iov_len = 1u;
            iovcnt++;
        }

        ssize_t n;
        do {
            if (!use_writev) {
                struct msghdr msg;
                memset(&msg, 0, sizeof(msg));
                msg.msg_iov = iov;
                msg.msg_iovlen = (size_t)iovcnt;
                n = sendmsg(fd, &msg, MSG_NOSIGNAL);
                if (n < 0 && errno == ENOTSOCK) {
                    use_writev = true;
                    n = writev(fd, iov, iovcnt);
                }
            } else {
                n = writev(fd, iov, iovcnt);
            }
        } while (n < 0 && errno == EINTR);

        if (n < 0) return -errno;
        if (n == 0) return -EPIPE;
        sent += (size_t)n;
    }
    return 0;
}

ssize_t lume_stream_bus_recv_line(int fd, char *buf, size_t cap, int timeout_ms) {
    if (fd < 0 || !buf || cap < 2u) return -EINVAL;
    size_t used = 0u;
    bool overflow = false;
    size_t drain_count = 0u;
    bool have_deadline = (timeout_ms > 0);
    uint64_t deadline = have_deadline ? (lume_stream_mono_ms() + (uint64_t)timeout_ms) : 0u;

    for (;;) {
        int rem;
        if (timeout_ms < 0) {
            rem = -1;
        } else if (have_deadline) {
            uint64_t now = lume_stream_mono_ms();
            rem = (now < deadline) ? (int)(deadline - now) : 0;
        } else {
            /* timeout_ms == 0 with no bytes read yet stays strictly 0-ms non-blocking. */
            rem = 0;
        }

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr;
        do {
            pr = poll(&pfd, 1, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr < 0) return -errno;
        if (pr == 0) {
            if (overflow) {
                buf[0] = '\0';
                return -EMSGSIZE;
            }
            if (used > 0u) {
                buf[0] = '\0';
                return -ETIMEDOUT;
            }
            return 0;
        }

        char ch = 0;
        ssize_t n;
        do {
            n = read(fd, &ch, 1u);
        } while (n < 0 && errno == EINTR);
        if (n < 0) return -errno;
        if (n == 0) {
            if (overflow) {
                buf[0] = '\0';
                return -EMSGSIZE;
            }
            if (used == 0u) {
                buf[0] = '\0';
                return -ECONNRESET;
            }
            break;
        }
        /* Once at least 1 byte of a line has arrived during a 0-ms poll, arm a short
         * bounded line-completion deadline (50 ms) so split writes finish cleanly. */
        if (!have_deadline && timeout_ms == 0) {
            have_deadline = true;
            deadline = lume_stream_mono_ms() + 50u;
        }
        if (ch == '\n') {
            if (overflow) {
                buf[0] = '\0';
                return -EMSGSIZE;
            }
            break;
        }
        if (ch == '\r') {
            continue;
        }
        if (overflow) {
            drain_count++;
            if (drain_count >= LUME_STREAM_BUS_LINE_MAX * 2u) {
                buf[0] = '\0';
                return -EMSGSIZE;
            }
            continue;
        }
        if (used + 1u >= cap) {
            overflow = true;
            drain_count = 1u;
            continue;
        }
        buf[used++] = ch;
    }

    buf[used] = '\0';
    return (ssize_t)used;
}

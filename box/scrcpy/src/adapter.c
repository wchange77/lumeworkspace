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

#include "lume_scrcpy_adapter.h"
#include "scrcpy_internal.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

size_t lume_scrcpy_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len) {
    if (!dst || dst_cap == 0u) {
        return 0u;
    }
    if (!src || src_len == 0u) {
        dst[0] = '\0';
        return 0u;
    }
    size_t out = 0u;
    size_t i = 0u;
    while (i < src_len && out + 1u < dst_cap) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (out + 2u >= dst_cap) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = (char)c;
            i++;
        } else if (c == '\n') {
            if (out + 2u >= dst_cap) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = 'n';
            i++;
        } else if (c == '\r') {
            if (out + 2u >= dst_cap) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = 'r';
            i++;
        } else if (c == '\t') {
            if (out + 2u >= dst_cap) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = 't';
            i++;
        } else if (c < 0x20u || c == 0x7Fu) {
            if (out + 6u >= dst_cap) {
                break;
            }
            char ubuf[16];
            int w = snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned int)c);
            if (w != 6) {
                break;
            }
            memcpy(dst + out, ubuf, 6u);
            out += 6u;
            i++;
        } else if (c >= 0x80u) {
            /* Strict UTF-8 validation: skip invalid lead/overlong/surrogate bytes
             * one byte at a time so an invalid lead byte can never swallow '"' or '\\'. */
            size_t seq_len = 0u;
            if (!lume_scrcpy_is_valid_utf8_seq((const unsigned char *)src + i, src_len - i, &seq_len)) {
                i++;
                continue;
            }
            if (out + seq_len >= dst_cap) {
                break;
            }
            memcpy(dst + out, src + i, seq_len);
            out += seq_len;
            i += seq_len;
        } else {
            dst[out++] = (char)c;
            i++;
        }
    }
    dst[out] = '\0';
    return out;
}

static bool validate_req_id(const char *id) {
    if (!id || id[0] == '\0') {
        return false;
    }
    size_t len = strlen(id);
    if (len > LUME_SCRCPY_REQ_ID_MAX) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        if (c < 0x21u || c > 0x7Eu) {
            return false;
        }
    }
    return true;
}

static bool validate_text_field(const char *val, size_t max_len) {
    if (!val || val[0] == '\0') {
        return false;
    }
    size_t len = strlen(val);
    if (len > max_len || !lume_scrcpy_is_valid_utf8(val, len)) {
        return false;
    }
    bool has_non_space = false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)val[i];
        if (c < 0x20u || c == 0x7Fu) {
            return false;
        }
        if (c != ' ') {
            has_non_space = true;
        }
    }
    return has_non_space;
}

bool lume_scrcpy_validate_auth_strength(const char *auth_strength) {
    if (!auth_strength) {
        return false;
    }
    return strcmp(auth_strength, "cryptographic") == 0 ||
           strcmp(auth_strength, "token") == 0 ||
           strcmp(auth_strength, "none") == 0;
}

bool lume_scrcpy_validate_idle_timeout_ms(uint32_t idle_timeout_ms) {
    return idle_timeout_ms >= LUME_SCRCPY_MIN_IDLE_TIMEOUT_MS &&
           idle_timeout_ms <= LUME_SCRCPY_MAX_IDLE_TIMEOUT_MS;
}

bool lume_scrcpy_validate_heartbeat_interval_ms(uint32_t heartbeat_interval_ms) {
    return heartbeat_interval_ms >= LUME_SCRCPY_MIN_HEARTBEAT_MS &&
           heartbeat_interval_ms <= LUME_SCRCPY_MAX_HEARTBEAT_MS;
}

const char *lume_scrcpy_lifecycle_state_str(LumeScrcpyLifecycleState state) {
    switch (state) {
    case LUME_SCRCPY_LIFECYCLE_STARTING:
        return "starting";
    case LUME_SCRCPY_LIFECYCLE_ACTIVE:
        return "active";
    case LUME_SCRCPY_LIFECYCLE_IDLE:
        return "idle";
    case LUME_SCRCPY_LIFECYCLE_DRAINING:
        return "draining";
    case LUME_SCRCPY_LIFECYCLE_STOPPED:
        return "stopped";
    default:
        return NULL;
    }
}

LumeScrcpyLifecycleState lume_scrcpy_adapter_lifecycle_state(const LumeScrcpyAdapter *adapter) {
    if (!adapter) {
        return LUME_SCRCPY_LIFECYCLE_STOPPED;
    }
    switch (adapter->state) {
    case LUME_SCRCPY_ADAPTER_IDLE:
        return LUME_SCRCPY_LIFECYCLE_IDLE;
    case LUME_SCRCPY_ADAPTER_CONSENT_PENDING:
        return LUME_SCRCPY_LIFECYCLE_STARTING;
    case LUME_SCRCPY_ADAPTER_ACTIVE:
        return LUME_SCRCPY_LIFECYCLE_ACTIVE;
    case LUME_SCRCPY_ADAPTER_DENIED:
    case LUME_SCRCPY_ADAPTER_EVICTED:
        return LUME_SCRCPY_LIFECYCLE_DRAINING;
    case LUME_SCRCPY_ADAPTER_STOPPED:
    default:
        return LUME_SCRCPY_LIFECYCLE_STOPPED;
    }
}

static uint32_t count_open_fds_dir(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) {
        return 0u;
    }
    uint32_t count = 0u;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') {
            count++;
        }
    }
    closedir(d);
    return count > 0u ? count - 1u : 0u;
}

void lume_scrcpy_probe_process_resources(uint32_t *out_rss_mb, uint32_t *out_open_fds) {
    uint32_t rss_mb = 0u;
    uint32_t open_fds = 0u;

#if defined(__linux__)
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long size_pages = 0ul;
        unsigned long rss_pages = 0ul;
        if (fscanf(f, "%lu %lu", &size_pages, &rss_pages) == 2) {
            long page_sz = sysconf(_SC_PAGESIZE);
            if (page_sz > 0) {
                uint64_t bytes = (uint64_t)rss_pages * (uint64_t)page_sz;
                rss_mb = (uint32_t)(bytes / (1024u * 1024u));
            }
        }
        fclose(f);
    }
    open_fds = count_open_fds_dir("/proc/self/fd");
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
    open_fds = count_open_fds_dir("/dev/fd");
#else
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        rss_mb = (uint32_t)((uint64_t)ru.ru_maxrss / 1024u);
    }
#endif

    if (out_rss_mb) {
        *out_rss_mb = rss_mb;
    }
    if (out_open_fds) {
        *out_open_fds = open_fds;
    }
}

int lume_scrcpy_bus_build_adapter_heartbeat(LumeScrcpyLifecycleState state,
                                            const char *auth_strength,
                                            uint64_t idle_ms,
                                            uint32_t rss_mb,
                                            uint32_t open_fds,
                                            uint32_t active_tiles,
                                            char *out,
                                            size_t out_cap,
                                            size_t *out_len) {
    if (!out || out_cap == 0u || active_tiles > LUME_SCRCPY_MAX_ACTIVE_TILES) {
        return -EINVAL;
    }
    const char *state_str = lume_scrcpy_lifecycle_state_str(state);
    if (!state_str) {
        return -EINVAL;
    }
    const char *auth = auth_strength ? auth_strength : LUME_SCRCPY_DEFAULT_AUTH_STRENGTH;
    if (!lume_scrcpy_validate_auth_strength(auth)) {
        return -EINVAL;
    }

    int n = snprintf(
        out,
        out_cap,
        "{\"v\":%u,\"type\":\"adapter.heartbeat\",\"adapter\":\"%s\",\"state\":\"%s\","
        "\"auth_strength\":\"%s\",\"idle_ms\":%llu,\"rss_mb\":%u,\"open_fds\":%u,"
        "\"active_tiles\":%u}",
        LUME_SCRCPY_BUS_VERSION,
        LUME_SCRCPY_ADAPTER_NAME,
        state_str,
        auth,
        (unsigned long long)idle_ms,
        (unsigned int)rss_mb,
        (unsigned int)open_fds,
        (unsigned int)active_tiles);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}

int lume_scrcpy_bus_build_source_request_ex(const char *req_id,
                                            const char *peer_id,
                                            const char *label,
                                            const char *auth_strength,
                                            char *out,
                                            size_t out_cap,
                                            size_t *out_len) {
    if (!out || out_cap == 0u) {
        return -EINVAL;
    }
    if (!validate_req_id(req_id) ||
        !validate_text_field(peer_id, LUME_SCRCPY_PEER_ID_MAX) ||
        !validate_text_field(label, LUME_SCRCPY_LABEL_MAX)) {
        return -EINVAL;
    }
    const char *auth = auth_strength ? auth_strength : LUME_SCRCPY_DEFAULT_AUTH_STRENGTH;
    if (!lume_scrcpy_validate_auth_strength(auth)) {
        return -EINVAL;
    }

    char esc_req[LUME_SCRCPY_REQ_ID_MAX * 2u + 1u];
    char esc_peer[LUME_SCRCPY_PEER_ID_MAX * 2u + 1u];
    char esc_label[LUME_SCRCPY_LABEL_MAX * 2u + 1u];
    (void)lume_scrcpy_json_escape(esc_req, sizeof(esc_req), req_id, strlen(req_id));
    (void)lume_scrcpy_json_escape(esc_peer, sizeof(esc_peer), peer_id, strlen(peer_id));
    (void)lume_scrcpy_json_escape(esc_label, sizeof(esc_label), label, strlen(label));

    int n = snprintf(
        out,
        out_cap,
        "{\"v\":%u,\"type\":\"source.request\",\"req_id\":\"%s\",\"protocol\":\"scrcpy\","
        "\"peer_id\":\"%s\",\"label\":\"%s\",\"auth_strength\":\"%s\"}",
        LUME_SCRCPY_BUS_VERSION,
        esc_req,
        esc_peer,
        esc_label,
        auth);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}

int lume_scrcpy_bus_build_source_request(const char *req_id,
                                         const char *peer_id,
                                         const char *label,
                                         char *out,
                                         size_t out_cap,
                                         size_t *out_len) {
    return lume_scrcpy_bus_build_source_request_ex(
        req_id, peer_id, label, LUME_SCRCPY_DEFAULT_AUTH_STRENGTH, out, out_cap, out_len);
}

static int build_tile(const char *type,
                                      uint32_t tile_id,
                                      const char *label,
                                      uint32_t width,
                                      uint32_t height,
                                      bool online,
                                      bool audio_active,
                                      char *out,
                                      size_t out_cap,
                                      size_t *out_len) {
    if (!out || out_cap == 0u || tile_id == 0u) {
        return -EINVAL;
    }
    if (!validate_text_field(label, LUME_SCRCPY_LABEL_MAX)) {
        return -EINVAL;
    }
    if (online && (width == 0u || height == 0u)) {
        return -EINVAL;
    }

    char esc_label[LUME_SCRCPY_LABEL_MAX * 2u + 1u];
    (void)lume_scrcpy_json_escape(esc_label, sizeof(esc_label), label, strlen(label));

    int n = snprintf(
        out,
        out_cap,
        "{\"v\":%u,\"type\":\"%s\",\"tile_id\":%u,\"kind\":\"scrcpy\","
        "\"label\":\"%s\",\"width\":%u,\"height\":%u,\"online\":%s,"
        "\"audio_active\":%s,\"single_window\":true}",
        LUME_SCRCPY_BUS_VERSION,
        type,
        tile_id,
        esc_label,
        width,
        height,
        online ? "true" : "false",
        audio_active ? "true" : "false");
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}

int lume_scrcpy_bus_build_tile_upsert(uint32_t tile_id,
                                      const char *label,
                                      uint32_t width,
                                      uint32_t height,
                                      bool online,
                                      bool audio_active,
                                      char *out,
                                      size_t out_cap,
                                      size_t *out_len) {
    return build_tile("tile.upsert", tile_id, label, width, height, online, audio_active,
                      out, out_cap, out_len);
}

int lume_scrcpy_bus_build_source_attach(uint32_t tile_id,
                                       const char *label,
                                       uint32_t width,
                                       uint32_t height,
                                       bool audio_active,
                                       char *out,
                                       size_t out_cap) {
    return build_tile("source.attach", tile_id, label, width, height, true, audio_active,
                      out, out_cap, NULL);
}

/* ---- Minimal strict JSON object reader for Contract 3 NDJSON frames ---- */

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return p;
}

static int hex_nibble(unsigned char c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static int append_utf8_cp(uint32_t cp, char *out, size_t out_cap, size_t *w) {
    if (!out || out_cap == 0u) {
        return 0;
    }
    uint8_t tmp[4];
    size_t n = 0u;
    if (cp < 0x80u) {
        tmp[0] = (uint8_t)cp;
        n = 1u;
    } else if (cp < 0x800u) {
        tmp[0] = (uint8_t)(0xC0u | (cp >> 6));
        tmp[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 2u;
    } else if (cp < 0x10000u) {
        tmp[0] = (uint8_t)(0xE0u | (cp >> 12));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 3u;
    } else if (cp <= 0x10FFFFu) {
        tmp[0] = (uint8_t)(0xF0u | (cp >> 18));
        tmp[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        n = 4u;
    } else {
        return -EBADMSG;
    }
    if (*w + n >= out_cap) {
        return -EMSGSIZE;
    }
    memcpy(out + *w, tmp, n);
    *w += n;
    return 0;
}

static int parse_json_string(const char **pp, char *out, size_t out_cap) {
    const char *p = *pp;
    if (*p != '"') {
        return -EBADMSG;
    }
    p++;
    size_t w = 0u;
    while (*p != '\0' && *p != '"') {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20u) {
            return -EBADMSG;
        }
        if (c == '\\') {
            p++;
            char esc = *p;
            if (esc == 'u') {
                p++;
                uint32_t u1 = 0u;
                for (int k = 0; k < 4; k++) {
                    int nib = hex_nibble((unsigned char)p[k]);
                    if (nib < 0) return -EBADMSG;
                    u1 = (u1 << 4) | (uint32_t)nib;
                }
                p += 4;
                uint32_t cp = u1;
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if (p[0] != '\\' || p[1] != 'u') return -EBADMSG;
                    p += 2;
                    uint32_t u2 = 0u;
                    for (int k = 0; k < 4; k++) {
                        int nib = hex_nibble((unsigned char)p[k]);
                        if (nib < 0) return -EBADMSG;
                        u2 = (u2 << 4) | (uint32_t)nib;
                    }
                    p += 4;
                    if (u2 < 0xDC00u || u2 > 0xDFFFu) return -EBADMSG;
                    cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                    return -EBADMSG;
                }
                if (cp == 0u) {
                    return -EBADMSG; /* Reject embedded NUL via \u0000 */
                }
                int rc = append_utf8_cp(cp, out, out_cap, &w);
                if (rc != 0) return rc;
                continue;
            }
            char decoded;
            if (esc == '"' || esc == '\\' || esc == '/') {
                decoded = esc;
            } else if (esc == 'b') {
                decoded = '\b';
            } else if (esc == 'f') {
                decoded = '\f';
            } else if (esc == 'n') {
                decoded = '\n';
            } else if (esc == 'r') {
                decoded = '\r';
            } else if (esc == 't') {
                decoded = '\t';
            } else {
                return -EBADMSG;
            }
            if (out && out_cap > 0u) {
                if (w + 1u >= out_cap) {
                    return -EMSGSIZE;
                }
                out[w++] = decoded;
            }
            p++;
        } else {
            if (out && out_cap > 0u) {
                if (w + 1u >= out_cap) {
                    return -EMSGSIZE;
                }
                out[w++] = (char)c;
            }
            p++;
        }
    }
    if (*p != '"') {
        return -EBADMSG;
    }
    p++;
    if (out && out_cap > 0u) {
        out[w] = '\0';
    }
    *pp = p;
    return 0;
}

static int skip_json_value(const char **pp, int depth) {
    if (depth > 8) {
        return -EBADMSG;
    }
    const char *p = skip_ws(*pp);
    if (*p == '"') {
        int rc = parse_json_string(&p, NULL, 0u);
        if (rc != 0) {
            return rc;
        }
        *pp = p;
        return 0;
    }
    if (*p == '{' || *p == '[') {
        char close_ch = (*p == '{') ? '}' : ']';
        p = skip_ws(p + 1);
        if (*p == close_ch) {
            *pp = p + 1;
            return 0;
        }
        while (*p != '\0') {
            if (close_ch == '}') {
                int rc = parse_json_string(&p, NULL, 0u);
                if (rc != 0) return rc;
                p = skip_ws(p);
                if (*p != ':') return -EBADMSG;
                p++;
            }
            int rc = skip_json_value(&p, depth + 1);
            if (rc != 0) return rc;
            p = skip_ws(p);
            if (*p == ',') {
                p = skip_ws(p + 1);
                continue;
            }
            if (*p == close_ch) {
                *pp = p + 1;
                return 0;
            }
            return -EBADMSG;
        }
        return -EBADMSG;
    }
    if (strncmp(p, "true", 4u) == 0) {
        *pp = p + 4;
        return 0;
    }
    if (strncmp(p, "false", 5u) == 0) {
        *pp = p + 5;
        return 0;
    }
    if (strncmp(p, "null", 4u) == 0) {
        *pp = p + 4;
        return 0;
    }
    /* Number */
    char *endptr = NULL;
    errno = 0;
    double val = strtod(p, &endptr);
    if (endptr == p || errno != 0 || !isfinite(val)) {
        return -EBADMSG;
    }
    *pp = endptr;
    return 0;
}

static int parse_json_u32(const char **pp, uint32_t *out) {
    const char *p = skip_ws(*pp);
    if (*p < '0' || *p > '9') {
        return -EBADMSG;
    }
    uint64_t v = 0u;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + (uint64_t)(*p - '0');
        if (v > UINT32_MAX) {
            return -ERANGE;
        }
        p++;
    }
    if (*p == '.' || *p == 'e' || *p == 'E') {
        return -EBADMSG;
    }
    *out = (uint32_t)v;
    *pp = p;
    return 0;
}

static int parse_json_double(const char **pp, double *out) {
    const char *p = skip_ws(*pp);
    if (!(*p == '-' || (*p >= '0' && *p <= '9'))) {
        return -EBADMSG;
    }
    char *endptr = NULL;
    errno = 0;
    double v = strtod(p, &endptr);
    if (endptr == p || errno != 0 || !isfinite(v)) {
        return -EBADMSG;
    }
    *out = v;
    *pp = endptr;
    return 0;
}

static int parse_json_bool(const char **pp, bool *out) {
    const char *p = skip_ws(*pp);
    if (strncmp(p, "true", 4u) == 0) {
        *out = true;
        *pp = p + 4;
        return 0;
    }
    if (strncmp(p, "false", 5u) == 0) {
        *out = false;
        *pp = p + 5;
        return 0;
    }
    return -EBADMSG;
}

int lume_scrcpy_bus_parse_line(const char *line, LumeScrcpyBusMsg *out) {
    if (!line || !out) {
        return -EINVAL;
    }
    size_t len = strlen(line);
    if (len == 0u || len > LUME_SCRCPY_BUS_LINE_MAX) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

    bool has_v = false;
    uint32_t v = 0u;
    bool has_type = false;
    char type_str[48];
    type_str[0] = '\0';

    bool has_req_id = false;
    char req_id[LUME_SCRCPY_REQ_ID_MAX + 1u];
    req_id[0] = '\0';

    bool has_action = false;
    char action_str[32];
    action_str[0] = '\0';

    bool has_tile_id = false;
    uint32_t tile_id = 0u;

    bool has_reason = false;
    char reason_str[32];
    reason_str[0] = '\0';

    uint32_t replaced_by_tile_id = 0u;

    bool has_kind = false;
    char kind_str[32];
    kind_str[0] = '\0';

    double nx = 0.0;
    double ny = 0.0;
    uint32_t code = 0u;
    bool down = false;
    bool has_ok = false;
    bool ok = false;
    char visibility[16] = {0};

    bool has_text = false;
    char text_buf[1025];
    text_buf[0] = '\0';

    const char *p = skip_ws(line);
    if (*p != '{') {
        return -EBADMSG;
    }
    p = skip_ws(p + 1);
    if (*p == '}') {
        return -EBADMSG;
    }

    bool closed = false;
    while (*p != '\0') {
        char key[48];
        int rc = parse_json_string(&p, key, sizeof(key));
        if (rc != 0) {
            return -EBADMSG;
        }
        p = skip_ws(p);
        if (*p != ':') {
            return -EBADMSG;
        }
        p = skip_ws(p + 1);

        if (strcmp(key, "v") == 0) {
            rc = parse_json_u32(&p, &v);
            has_v = true;
        } else if (strcmp(key, "type") == 0) {
            rc = parse_json_string(&p, type_str, sizeof(type_str));
            has_type = true;
        } else if (strcmp(key, "req_id") == 0) {
            rc = parse_json_string(&p, req_id, sizeof(req_id));
            has_req_id = true;
        } else if (strcmp(key, "action") == 0) {
            rc = parse_json_string(&p, action_str, sizeof(action_str));
            has_action = true;
        } else if (strcmp(key, "tile_id") == 0) {
            rc = parse_json_u32(&p, &tile_id);
            has_tile_id = true;
        } else if (strcmp(key, "reason") == 0) {
            rc = parse_json_string(&p, reason_str, sizeof(reason_str));
            has_reason = true;
        } else if (strcmp(key, "replaced_by_tile_id") == 0) {
            rc = parse_json_u32(&p, &replaced_by_tile_id);
        } else if (strcmp(key, "kind") == 0) {
            rc = parse_json_string(&p, kind_str, sizeof(kind_str));
            has_kind = true;
        } else if (strcmp(key, "nx") == 0) {
            rc = parse_json_double(&p, &nx);
        } else if (strcmp(key, "ny") == 0) {
            rc = parse_json_double(&p, &ny);
        } else if (strcmp(key, "code") == 0) {
            rc = parse_json_u32(&p, &code);
        } else if (strcmp(key, "down") == 0) {
            rc = parse_json_bool(&p, &down);
        } else if (strcmp(key, "ok") == 0) {
            rc = parse_json_bool(&p, &ok);
            has_ok = true;
        } else if (strcmp(key, "visibility") == 0) {
            rc = parse_json_string(&p, visibility, sizeof(visibility));
        } else if (strcmp(key, "text") == 0) {
            rc = parse_json_string(&p, text_buf, sizeof(text_buf));
            has_text = true;
        } else {
            rc = skip_json_value(&p, 0);
        }

        if (rc != 0) {
            return rc;
        }

        p = skip_ws(p);
        if (*p == ',') {
            p = skip_ws(p + 1);
            continue;
        }
        if (*p == '}') {
            closed = true;
            p = skip_ws(p + 1);
            break;
        }
        return -EBADMSG;
    }

    if (!closed || *p != '\0') {
        return -EBADMSG;
    }
    if (!has_v || v != LUME_SCRCPY_BUS_VERSION || !has_type) {
        return -EBADMSG;
    }

    if (strcmp(type_str, "source.decision") == 0) {
        if (!has_req_id || !validate_req_id(req_id) || !has_action) {
            return -EBADMSG;
        }
        LumeScrcpyConsentAction act = LUME_SCRCPY_CONSENT_UNKNOWN;
        if (strcmp(action_str, "allow") == 0) {
            act = LUME_SCRCPY_CONSENT_ALLOW;
        } else if (strcmp(action_str, "allow_remember") == 0) {
            act = LUME_SCRCPY_CONSENT_ALLOW_REMEMBER;
        } else if (strcmp(action_str, "deny") == 0) {
            act = LUME_SCRCPY_CONSENT_DENY;
        } else {
            return -EBADMSG;
        }
        out->type = LUME_SCRCPY_BUS_MSG_SOURCE_DECISION;
        memcpy(out->data.source_decision.req_id, req_id, strlen(req_id) + 1u);
        out->data.source_decision.action = act;
        return 0;
    }

    if (strcmp(type_str, "source.evict") == 0) {
        if (!has_tile_id || tile_id == 0u || !has_reason) {
            return -EBADMSG;
        }
        if (replaced_by_tile_id != 0u && replaced_by_tile_id == tile_id) {
            return -EBADMSG;
        }
        LumeScrcpyEvictReason reason = LUME_SCRCPY_EVICT_UNKNOWN;
        if (strcmp(reason_str, "fifo_capacity") == 0) {
            reason = LUME_SCRCPY_EVICT_FIFO_CAPACITY;
        } else if (strcmp(reason_str, "operator_close") == 0) {
            reason = LUME_SCRCPY_EVICT_OPERATOR_CLOSE;
        } else if (strcmp(reason_str, "revoked") == 0) {
            reason = LUME_SCRCPY_EVICT_REVOKED;
        } else {
            return -EBADMSG;
        }
        out->type = LUME_SCRCPY_BUS_MSG_SOURCE_EVICT;
        out->data.source_evict.tile_id = tile_id;
        out->data.source_evict.reason = reason;
        out->data.source_evict.replaced_by_tile_id = replaced_by_tile_id;
        return 0;
    }

    if (strcmp(type_str, "input.event") == 0) {
        if (!has_tile_id || tile_id == 0u || !has_kind) {
            return -EBADMSG;
        }
        LumeScrcpyInputKind kind = LUME_SCRCPY_INPUT_UNKNOWN;
        if (strcmp(kind_str, "pointer_abs") == 0) {
            if (nx < 0.0 || nx > 1.0 || ny < 0.0 || ny > 1.0) {
                return -EBADMSG;
            }
            kind = LUME_SCRCPY_INPUT_POINTER_ABS;
        } else if (strcmp(kind_str, "pointer_rel") == 0) {
            kind = LUME_SCRCPY_INPUT_POINTER_REL;
        } else if (strcmp(kind_str, "mouse_btn") == 0) {
            kind = LUME_SCRCPY_INPUT_MOUSE_BTN;
        } else if (strcmp(kind_str, "wheel") == 0) {
            kind = LUME_SCRCPY_INPUT_WHEEL;
        } else if (strcmp(kind_str, "key") == 0) {
            kind = LUME_SCRCPY_INPUT_KEY;
        } else if (strcmp(kind_str, "text") == 0) {
            size_t tlen = strlen(text_buf);
            if (!has_text || tlen == 0u || tlen > 1024u || !lume_scrcpy_is_valid_utf8(text_buf, tlen)) {
                return -EBADMSG;
            }
            kind = LUME_SCRCPY_INPUT_TEXT;
        } else {
            return -EBADMSG;
        }
        out->type = LUME_SCRCPY_BUS_MSG_INPUT_EVENT;
        out->data.input_event.tile_id = tile_id;
        out->data.input_event.kind = kind;
        out->data.input_event.nx = nx;
        out->data.input_event.ny = ny;
        out->data.input_event.code = code;
        out->data.input_event.down = down;
        return 0;
    }

    if (strcmp(type_str, "input.release_all") == 0 || strcmp(type_str, "source.reset") == 0) {
        out->type = LUME_SCRCPY_BUS_MSG_INPUT_RELEASE_ALL;
        out->data.input_release_all.tile_id = tile_id;
        return 0;
    }
    if (strcmp(type_str, "ack") == 0 && has_ok) {
        out->type = LUME_SCRCPY_BUS_MSG_ACK;
        out->data.ack_ok = ok;
        return 0;
    }
    if (strcmp(type_str, "source.ping") == 0) {
        out->type = LUME_SCRCPY_BUS_MSG_SOURCE_PING;
        return 0;
    }
    if (strcmp(type_str, "tile.qos") == 0 && tile_id != 0u) {
        bool hidden = strcmp(visibility, "hidden") == 0;
        if (!hidden && strcmp(visibility, "focus") != 0 && strcmp(visibility, "peripheral") != 0) {
            return -EBADMSG;
        }
        out->type = LUME_SCRCPY_BUS_MSG_TILE_QOS;
        out->data.tile_qos.tile_id = tile_id;
        out->data.tile_qos.hidden = hidden;
        return 0;
    }

    return -EPROTONOSUPPORT;
}

static int emit_ctrl_bytes(LumeScrcpyAdapter *adapter, const uint8_t *buf, size_t len) {
    if (!adapter || !adapter->write_cb) {
        return 0;
    }
    int rc = adapter->write_cb(adapter->write_ctx, buf, len);
    if (rc == 0) {
        adapter->ctrl_msgs_sent++;
    }
    return rc;
}

static int32_t clamp_double_to_delta(double v) {
    if (!isfinite(v)) {
        return 0;
    }
    if (v <= -127.0) {
        return -127;
    }
    if (v >= 127.0) {
        return 127;
    }
    return (int32_t)llround(v);
}

int lume_scrcpy_adapter_init(LumeScrcpyAdapter *adapter,
                             uint32_t tile_id,
                             const char *req_id,
                             bool uhid_enabled,
                             LumeScrcpyCtrlWriteFn write_cb,
                             void *write_ctx) {
    if (!adapter || tile_id == 0u) {
        return -EINVAL;
    }
    memset(adapter, 0, sizeof(*adapter));
    adapter->tile_id = tile_id;
    adapter->uhid_enabled = uhid_enabled;
    adapter->write_cb = write_cb;
    adapter->write_ctx = write_ctx;
    lume_scrcpy_uhid_kbd_init(&adapter->kbd);
    lume_scrcpy_uhid_mouse_init(&adapter->mouse);

    if (req_id && req_id[0] != '\0') {
        if (!validate_req_id(req_id)) {
            return -EINVAL;
        }
        memcpy(adapter->req_id, req_id, strlen(req_id) + 1u);
        adapter->state = LUME_SCRCPY_ADAPTER_CONSENT_PENDING;
    } else {
        adapter->state = LUME_SCRCPY_ADAPTER_ACTIVE;
    }
    return 0;
}

int lume_scrcpy_adapter_open_uhid(LumeScrcpyAdapter *adapter) {
    if (!adapter) {
        return -EINVAL;
    }
    if (!adapter->uhid_enabled) {
        return 0;
    }
    uint8_t msg[LUME_SCRCPY_CTRL_MAX_MSG_SIZE];
    size_t len = 0u;

    if (!adapter->kbd.created) {
        int rc = lume_scrcpy_ctrl_encode_uhid_create_keyboard(NULL, msg, sizeof(msg), &len);
        if (rc != 0) {
            return rc;
        }
        rc = emit_ctrl_bytes(adapter, msg, len);
        if (rc != 0) {
            return rc;
        }
        adapter->kbd.created = true;
    }

    if (!adapter->mouse.created) {
        int rc = lume_scrcpy_ctrl_encode_uhid_create_mouse(NULL, msg, sizeof(msg), &len);
        if (rc != 0) {
            return rc;
        }
        rc = emit_ctrl_bytes(adapter, msg, len);
        if (rc != 0) {
            return rc;
        }
        adapter->mouse.created = true;
    }
    return 0;
}

int lume_scrcpy_adapter_set_display_power(LumeScrcpyAdapter *adapter, bool on) {
    if (!adapter) {
        return -EINVAL;
    }
    uint8_t msg[8];
    size_t len = 0u;
    int rc = lume_scrcpy_ctrl_encode_set_display_power(on, msg, sizeof(msg), &len);
    if (rc != 0) {
        return rc;
    }
    return emit_ctrl_bytes(adapter, msg, len);
}

int lume_scrcpy_adapter_start_app(LumeScrcpyAdapter *adapter, const char *package_name) {
    if (!adapter || !package_name || package_name[0] == '\0') {
        return -EINVAL;
    }
    uint8_t msg[260];
    size_t len = 0u;
    int rc = lume_scrcpy_ctrl_encode_start_app(package_name, msg, sizeof(msg), &len);
    if (rc != 0) {
        return rc;
    }
    return emit_ctrl_bytes(adapter, msg, len);
}

int lume_scrcpy_adapter_reset_video(LumeScrcpyAdapter *adapter) {
    if (!adapter) {
        return -EINVAL;
    }
    uint8_t msg[4];
    size_t len = 0u;
    int rc = lume_scrcpy_ctrl_encode_reset_video(msg, sizeof(msg), &len);
    if (rc != 0) {
        return rc;
    }
    return emit_ctrl_bytes(adapter, msg, len);
}

void lume_scrcpy_adapter_set_reclaim_cb(LumeScrcpyAdapter *adapter,
                                        LumeScrcpyReclaimFn cb,
                                        void *ctx) {
    if (!adapter) {
        return;
    }
    adapter->reclaim_cb = cb;
    adapter->reclaim_ctx = ctx;
}

void lume_scrcpy_adapter_mark_bus_evicted(LumeScrcpyAdapter *adapter) {
    if (!adapter) {
        return;
    }
    adapter->bus_evicted = true;
}

void lume_scrcpy_adapter_mark_render_frames_released(LumeScrcpyAdapter *adapter) {
    if (!adapter) {
        return;
    }
    adapter->render_frames_released = true;
}

bool lume_scrcpy_adapter_can_reclaim(const LumeScrcpyAdapter *adapter) {
    return adapter != NULL &&
           adapter->bus_evicted &&
           adapter->render_frames_released &&
           !adapter->reclaimed;
}

bool lume_scrcpy_adapter_try_reclaim(LumeScrcpyAdapter *adapter) {
    if (!lume_scrcpy_adapter_can_reclaim(adapter)) {
        return false;
    }
    adapter->reclaimed = true;
    adapter->state = LUME_SCRCPY_ADAPTER_STOPPED;
    if (adapter->reclaim_cb) {
        adapter->reclaim_cb(adapter->reclaim_ctx);
    }
    return true;
}

int lume_scrcpy_adapter_release_all(LumeScrcpyAdapter *adapter) {
    if (!adapter) {
        return -EINVAL;
    }
    uint8_t msg[32];
    size_t len = 0u;
    int first_err = 0;

    if (adapter->kbd.created && lume_scrcpy_uhid_kbd_has_held(&adapter->kbd)) {
        uint8_t report[LUME_SCRCPY_UHID_KBD_REPORT_SIZE];
        (void)lume_scrcpy_uhid_kbd_release_all(&adapter->kbd, report);
        int rc = lume_scrcpy_ctrl_encode_uhid_input(
            LUME_SCRCPY_UHID_ID_KEYBOARD, report, (uint16_t)sizeof(report), msg, sizeof(msg), &len);
        if (rc == 0) {
            rc = emit_ctrl_bytes(adapter, msg, len);
        }
        if (rc != 0 && first_err == 0) {
            first_err = rc;
        }
    } else {
        uint8_t zero_kbd[LUME_SCRCPY_UHID_KBD_REPORT_SIZE];
        (void)lume_scrcpy_uhid_kbd_release_all(&adapter->kbd, zero_kbd);
    }

    if (adapter->mouse.created && lume_scrcpy_uhid_mouse_has_held(&adapter->mouse)) {
        uint8_t report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE];
        (void)lume_scrcpy_uhid_mouse_release_all(&adapter->mouse, report);
        int rc = lume_scrcpy_ctrl_encode_uhid_input(
            LUME_SCRCPY_UHID_ID_MOUSE, report, (uint16_t)sizeof(report), msg, sizeof(msg), &len);
        if (rc == 0) {
            rc = emit_ctrl_bytes(adapter, msg, len);
        }
        if (rc != 0 && first_err == 0) {
            first_err = rc;
        }
    } else {
        uint8_t zero_mouse[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE];
        (void)lume_scrcpy_uhid_mouse_release_all(&adapter->mouse, zero_mouse);
    }

    adapter->release_all_count++;
    return first_err;
}

int lume_scrcpy_adapter_close_uhid(LumeScrcpyAdapter *adapter) {
    if (!adapter) {
        return -EINVAL;
    }
    int first_err = lume_scrcpy_adapter_release_all(adapter);
    uint8_t msg[8];
    size_t len = 0u;

    if (adapter->kbd.created) {
        int rc = lume_scrcpy_ctrl_encode_uhid_destroy(
            LUME_SCRCPY_UHID_ID_KEYBOARD, msg, sizeof(msg), &len);
        if (rc == 0) {
            rc = emit_ctrl_bytes(adapter, msg, len);
        }
        adapter->kbd.created = false;
        if (rc != 0 && first_err == 0) {
            first_err = rc;
        }
    }
    if (adapter->mouse.created) {
        int rc = lume_scrcpy_ctrl_encode_uhid_destroy(
            LUME_SCRCPY_UHID_ID_MOUSE, msg, sizeof(msg), &len);
        if (rc == 0) {
            rc = emit_ctrl_bytes(adapter, msg, len);
        }
        adapter->mouse.created = false;
        if (rc != 0 && first_err == 0) {
            first_err = rc;
        }
    }
    return first_err;
}

int lume_scrcpy_adapter_handle_msg(LumeScrcpyAdapter *adapter, const LumeScrcpyBusMsg *msg) {
    if (!adapter || !msg) {
        return -EINVAL;
    }

    switch (msg->type) {
    case LUME_SCRCPY_BUS_MSG_SOURCE_DECISION:
        if (adapter->state != LUME_SCRCPY_ADAPTER_CONSENT_PENDING) {
            return -EALREADY;
        }
        if (strcmp(adapter->req_id, msg->data.source_decision.req_id) != 0) {
            return -ENOENT;
        }
        if (msg->data.source_decision.action == LUME_SCRCPY_CONSENT_ALLOW ||
            msg->data.source_decision.action == LUME_SCRCPY_CONSENT_ALLOW_REMEMBER) {
            adapter->state = LUME_SCRCPY_ADAPTER_ACTIVE;
            return 0;
        }
        if (msg->data.source_decision.action == LUME_SCRCPY_CONSENT_DENY) {
            adapter->state = LUME_SCRCPY_ADAPTER_DENIED;
            return lume_scrcpy_adapter_close_uhid(adapter);
        }
        return -EINVAL;

    case LUME_SCRCPY_BUS_MSG_INPUT_RELEASE_ALL:
        if (msg->data.input_release_all.tile_id != 0u &&
            msg->data.input_release_all.tile_id != adapter->tile_id) {
            return 0;
        }
        return lume_scrcpy_adapter_release_all(adapter);

    case LUME_SCRCPY_BUS_MSG_SOURCE_EVICT:
        if (msg->data.source_evict.tile_id != adapter->tile_id) {
            return 0;
        }
        adapter->last_evict_reason = msg->data.source_evict.reason;
        adapter->replaced_by_tile_id = msg->data.source_evict.replaced_by_tile_id;
        lume_scrcpy_adapter_mark_bus_evicted(adapter);
        {
            int rc = lume_scrcpy_adapter_close_uhid(adapter);
            adapter->state = LUME_SCRCPY_ADAPTER_EVICTED;
            return rc;
        }

    case LUME_SCRCPY_BUS_MSG_INPUT_EVENT:
        if (adapter->state != LUME_SCRCPY_ADAPTER_ACTIVE || !adapter->uhid_enabled) {
            return 0;
        }
        if (msg->data.input_event.tile_id != adapter->tile_id) {
            return 0;
        }
        if (msg->data.input_event.kind == LUME_SCRCPY_INPUT_KEY) {
            if (!adapter->kbd.created || msg->data.input_event.code > 0xFFu) {
                return 0;
            }
            uint8_t report[LUME_SCRCPY_UHID_KBD_REPORT_SIZE];
            int krc = lume_scrcpy_uhid_kbd_key(
                &adapter->kbd, (uint8_t)msg->data.input_event.code, msg->data.input_event.down, report);
            if (krc == -ENOSPC || krc == -EINVAL) {
                return 0;
            }
            uint8_t wire[32];
            size_t wire_len = 0u;
            int rc = lume_scrcpy_ctrl_encode_uhid_input(
                LUME_SCRCPY_UHID_ID_KEYBOARD, report, (uint16_t)sizeof(report), wire, sizeof(wire), &wire_len);
            if (rc != 0) {
                return rc;
            }
            return emit_ctrl_bytes(adapter, wire, wire_len);
        }
        if (msg->data.input_event.kind == LUME_SCRCPY_INPUT_MOUSE_BTN) {
            if (!adapter->mouse.created || msg->data.input_event.code >= LUME_SCRCPY_UHID_MAX_MOUSE_BUTTONS) {
                return 0;
            }
            uint8_t report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE];
            int mrc = lume_scrcpy_uhid_mouse_button(
                &adapter->mouse, (uint8_t)msg->data.input_event.code, msg->data.input_event.down, report);
            if (mrc != 0) {
                return 0;
            }
            uint8_t wire[32];
            size_t wire_len = 0u;
            int rc = lume_scrcpy_ctrl_encode_uhid_input(
                LUME_SCRCPY_UHID_ID_MOUSE, report, (uint16_t)sizeof(report), wire, sizeof(wire), &wire_len);
            if (rc != 0) {
                return rc;
            }
            return emit_ctrl_bytes(adapter, wire, wire_len);
        }
        if (msg->data.input_event.kind == LUME_SCRCPY_INPUT_POINTER_REL) {
            if (!adapter->mouse.created) {
                return 0;
            }
            uint8_t report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE];
            (void)lume_scrcpy_uhid_mouse_move(
                &adapter->mouse,
                clamp_double_to_delta(msg->data.input_event.nx),
                clamp_double_to_delta(msg->data.input_event.ny),
                0,
                report);
            uint8_t wire[32];
            size_t wire_len = 0u;
            int rc = lume_scrcpy_ctrl_encode_uhid_input(
                LUME_SCRCPY_UHID_ID_MOUSE, report, (uint16_t)sizeof(report), wire, sizeof(wire), &wire_len);
            if (rc != 0) {
                return rc;
            }
            return emit_ctrl_bytes(adapter, wire, wire_len);
        }
        if (msg->data.input_event.kind == LUME_SCRCPY_INPUT_WHEEL) {
            if (!adapter->mouse.created) {
                return 0;
            }
            uint8_t report[LUME_SCRCPY_UHID_MOUSE_REPORT_SIZE];
            (void)lume_scrcpy_uhid_mouse_move(
                &adapter->mouse,
                0,
                0,
                clamp_double_to_delta(msg->data.input_event.ny),
                report);
            uint8_t wire[32];
            size_t wire_len = 0u;
            int rc = lume_scrcpy_ctrl_encode_uhid_input(
                LUME_SCRCPY_UHID_ID_MOUSE, report, (uint16_t)sizeof(report), wire, sizeof(wire), &wire_len);
            if (rc != 0) {
                return rc;
            }
            return emit_ctrl_bytes(adapter, wire, wire_len);
        }
        return 0;

    default:
        return -EPROTONOSUPPORT;
    }
}

int lume_scrcpy_adapter_handle_line(LumeScrcpyAdapter *adapter, const char *ndjson_line) {
    LumeScrcpyBusMsg msg;
    int rc = lume_scrcpy_bus_parse_line(ndjson_line, &msg);
    if (rc != 0) {
        return rc;
    }
    return lume_scrcpy_adapter_handle_msg(adapter, &msg);
}

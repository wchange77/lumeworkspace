/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_mediamtx.h"
#include "lume_stream_url.h"
#include "stream_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define LUME_MEDIAMTX_HTTP_MAX_BYTES (256u * 1024u)

void lume_mediamtx_config_init_default(LumeMediaMtxConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->bind_host, sizeof(cfg->bind_host), "%s", "0.0.0.0");
    snprintf(cfg->api_host, sizeof(cfg->api_host), "%s", "127.0.0.1");
    cfg->api_port = LUME_MEDIAMTX_DEFAULT_API_PORT;
    cfg->rtsp_port = LUME_MEDIAMTX_DEFAULT_RTSP_PORT;
    cfg->rtmp_port = LUME_MEDIAMTX_DEFAULT_RTMP_PORT;
    cfg->srt_port = LUME_MEDIAMTX_DEFAULT_SRT_PORT;
    cfg->webrtc_port = LUME_MEDIAMTX_DEFAULT_WEBRTC_PORT;
    cfg->hls_port = LUME_MEDIAMTX_DEFAULT_HLS_PORT;
    cfg->mpegts_udp_port = 9000u;
    cfg->enable_rtsp = true;
    cfg->enable_rtmp = true;
    cfg->enable_srt = true;
    cfg->enable_webrtc = true;
    cfg->enable_hls = true;
    cfg->enable_mpegts = true;
}

static bool valid_bind_host(const char *host) {
    if (!host || host[0] == '\0') return false;
    size_t len = strlen(host);
    if (len >= 64u) return false;
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        return true;
    }
    struct in6_addr v6;
    if (inet_pton(AF_INET6, host, &v6) == 1) {
        return true;
    }
    return false;
}

static bool valid_path_name(const char *name) {
    if (!name || name[0] == '\0') return false;
    size_t len = strlen(name);
    if (len > LUME_MEDIAMTX_PATH_NAME_MAX) return false;
    if (name[0] == '/' || name[len - 1u] == '/' || name[0] == '.') return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        bool ok = (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.' || c == '/';
        if (!ok) return false;
        if (c == '/' && i + 1u < len && name[i + 1u] == '/') return false;
        if (c == '.' && i + 1u < len && name[i + 1u] == '.') return false;
    }
    if (strcmp(name, "all_others") == 0) return false;
    return true;
}

static bool valid_exec_path(const char *p) {
    if (!p || p[0] == '\0') return false;
    size_t len = strlen(p);
    if (len > 512u) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20u || c == 0x7Fu) return false;
    }
    return true;
}

int lume_mediamtx_config_validate(const LumeMediaMtxConfig *cfg) {
    if (!cfg) return -EINVAL;
    if (!valid_bind_host(cfg->bind_host) || !valid_bind_host(cfg->api_host)) {
        return -EINVAL;
    }
    if (cfg->api_port == 0u) return -EINVAL;

    uint16_t tcp_ports[6];
    size_t n_tcp = 0u;
    tcp_ports[n_tcp++] = cfg->api_port;
    if (cfg->enable_rtsp) {
        if (cfg->rtsp_port == 0u) return -EINVAL;
        tcp_ports[n_tcp++] = cfg->rtsp_port;
    }
    if (cfg->enable_rtmp) {
        if (cfg->rtmp_port == 0u) return -EINVAL;
        tcp_ports[n_tcp++] = cfg->rtmp_port;
    }
    if (cfg->enable_webrtc) {
        if (cfg->webrtc_port == 0u) return -EINVAL;
        tcp_ports[n_tcp++] = cfg->webrtc_port;
    }
    if (cfg->enable_hls) {
        if (cfg->hls_port == 0u) return -EINVAL;
        tcp_ports[n_tcp++] = cfg->hls_port;
    }
    for (size_t i = 0u; i < n_tcp; i++) {
        for (size_t j = i + 1u; j < n_tcp; j++) {
            if (tcp_ports[i] == tcp_ports[j]) return -EINVAL;
        }
    }

    if (cfg->enable_srt && cfg->srt_port == 0u) return -EINVAL;
    if (cfg->enable_mpegts && cfg->mpegts_udp_port == 0u) return -EINVAL;
    if (cfg->enable_srt && cfg->enable_mpegts && cfg->srt_port == cfg->mpegts_udp_port) {
        return -EINVAL;
    }

    if (cfg->static_path_count > LUME_MEDIAMTX_MAX_STATIC_PATHS) {
        return -EINVAL;
    }
    for (size_t i = 0u; i < cfg->static_path_count; i++) {
        const LumeMediaMtxStaticPath *sp = &cfg->static_paths[i];
        if (!valid_path_name(sp->name)) return -EINVAL;
        if (strcmp(sp->name, "mpegts_in") == 0 && cfg->enable_mpegts) return -EINVAL;
        for (size_t j = 0u; j < i; j++) {
            if (strcmp(sp->name, cfg->static_paths[j].name) == 0) return -EINVAL;
        }
        if (strcmp(sp->source_url, "publisher") != 0) {
            /* MediaMTX static sources accept standard pull schemes + udp:// (not mpegts://). */
            int rc = lume_stream_validate_url(sp->source_url,
                                              LUME_URL_MASK_FAVORITES | LUME_URL_SCHEME_UDP,
                                              LUME_URL_FLAG_DENY_METADATA,
                                              sizeof(sp->source_url) - 1u,
                                              NULL);
            if (rc != 0) return -EINVAL;
        }
    }
    return 0;
}

static int append_fmt(char *out, size_t cap, size_t *pos, const char *s) {
    size_t len = strlen(s);
    if (*pos + len >= cap) return -ENOBUFS;
    memcpy(out + *pos, s, len);
    *pos += len;
    out[*pos] = '\0';
    return 0;
}

static void format_host_port(const char *host, uint16_t port, char *buf, size_t cap) {
    if (strchr(host, ':') != NULL) {
        snprintf(buf, cap, "[%s]:%u", host, (unsigned)port);
    } else if (strcmp(host, "0.0.0.0") == 0) {
        snprintf(buf, cap, ":%u", (unsigned)port);
    } else {
        snprintf(buf, cap, "%s:%u", host, (unsigned)port);
    }
}

int lume_mediamtx_generate_yaml(const LumeMediaMtxConfig *cfg,
                                char *out,
                                size_t out_cap,
                                size_t *out_len) {
    if (!cfg || !out || out_cap == 0u) return -EINVAL;
    int rc = lume_mediamtx_config_validate(cfg);
    if (rc != 0) return rc;

    char api_addr[96];
    char rtsp_addr[96];
    char rtmp_addr[96];
    char srt_addr[96];
    char webrtc_addr[96];
    char hls_addr[96];

    format_host_port(cfg->api_host, cfg->api_port, api_addr, sizeof(api_addr));
    format_host_port(cfg->bind_host, cfg->rtsp_port, rtsp_addr, sizeof(rtsp_addr));
    format_host_port(cfg->bind_host, cfg->rtmp_port, rtmp_addr, sizeof(rtmp_addr));
    format_host_port(cfg->bind_host, cfg->srt_port, srt_addr, sizeof(srt_addr));
    format_host_port(cfg->bind_host, cfg->webrtc_port, webrtc_addr, sizeof(webrtc_addr));
    format_host_port(cfg->bind_host, cfg->hls_port, hls_addr, sizeof(hls_addr));

    size_t pos = 0u;
    out[0] = '\0';
    char line[1024];

    bool scoped_bind = (strcmp(cfg->bind_host, "0.0.0.0") != 0 && strcmp(cfg->bind_host, "::") != 0);
    snprintf(line, sizeof(line),
             "# Generated by LumeWorkspace box/stream (separate-process MediaMTX gateway)\n"
             "logLevel: \"info\"\n"
             "api: yes\n"
             "apiAddress: \"%s\"\n"
             "rtsp: %s\n"
             "rtspAddress: \"%s\"\n"
             "%s"
             "rtmp: %s\n"
             "rtmpAddress: \"%s\"\n"
             "srt: %s\n"
             "srtAddress: \"%s\"\n"
             "webrtc: %s\n"
             "webrtcAddress: \"%s\"\n"
             "moq: no\n"
             "hls: %s\n"
             "hlsAddress: \"%s\"\n"
             "%s"
             "paths:\n",
             api_addr,
             cfg->enable_rtsp ? "yes" : "no", rtsp_addr,
             (cfg->enable_rtsp && scoped_bind) ? "rtspTransports: [tcp]\n" : "",
             cfg->enable_rtmp ? "yes" : "no", rtmp_addr,
             cfg->enable_srt ? "yes" : "no", srt_addr,
             cfg->enable_webrtc ? "yes" : "no", webrtc_addr,
             cfg->enable_hls ? "yes" : "no", hls_addr,
             cfg->enable_hls ? "hlsAlwaysRemux: yes\n" : "");
    rc = append_fmt(out, out_cap, &pos, line);
    if (rc != 0) return rc;

    if (cfg->enable_mpegts) {
        snprintf(line, sizeof(line),
                 "  \"mpegts_in\":\n"
                 "    source: \"udp://127.0.0.1:%u\"\n",
                 (unsigned)cfg->mpegts_udp_port);
        rc = append_fmt(out, out_cap, &pos, line);
        if (rc != 0) return rc;
    }

    for (size_t i = 0u; i < cfg->static_path_count; i++) {
        snprintf(line, sizeof(line),
                 "  \"%s\":\n"
                 "    source: \"%s\"\n",
                 cfg->static_paths[i].name,
                 cfg->static_paths[i].source_url);
        rc = append_fmt(out, out_cap, &pos, line);
        if (rc != 0) return rc;
    }

    rc = append_fmt(out, out_cap, &pos,
                    "  all_others:\n"
                    "    source: \"publisher\"\n");
    if (rc != 0) return rc;

    if (out_len) *out_len = pos;
    return 0;
}

int lume_mediamtx_start(LumeMediaMtxProc *proc,
                        const char *binary_path,
                        const char *config_path) {
    if (!proc || !valid_exec_path(binary_path) || !valid_exec_path(config_path) ||
        binary_path[0] == '-' || config_path[0] == '-') {
        return -EINVAL;
    }
    if (proc->running && proc->pid > 0) {
        return -EBUSY;
    }

    posix_spawn_file_actions_t actions;
    int frc = posix_spawn_file_actions_init(&actions);
    if (frc != 0) {
        return -frc;
    }
    frc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (frc != 0) {
        (void)posix_spawn_file_actions_destroy(&actions);
        return -frc;
    }
    /* MediaMTX writes timestamped INF/ERR logs to stdout; redirect to stderr so
     * parent structured stdout streams (NDJSON/RPC) are never corrupted. */
    frc = posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO);
    if (frc != 0) {
        (void)posix_spawn_file_actions_destroy(&actions);
        return -frc;
    }

    char *argv_buf[3];
    argv_buf[0] = (char *)binary_path;
    argv_buf[1] = (char *)config_path;
    argv_buf[2] = NULL;

    pid_t child = -1;
    int rc = posix_spawn(&child, binary_path, &actions, NULL, argv_buf, environ);
    (void)posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) {
        return -rc;
    }
    proc->pid = child;
    proc->running = true;
    proc->last_exit_status = 0;
    return 0;
}

bool lume_mediamtx_is_running(LumeMediaMtxProc *proc) {
    if (!proc || !proc->running || proc->pid <= 0) return false;
    int status = 0;
    pid_t w = waitpid(proc->pid, &status, WNOHANG);
    if (w == 0) {
        return true;
    }
    if (w == proc->pid) {
        proc->running = false;
        proc->pid = -1;
        proc->last_exit_status = status;
        return false;
    }
    if (w < 0 && errno == ECHILD) {
        proc->running = false;
        proc->pid = -1;
        return false;
    }
    return true;
}

int lume_mediamtx_stop(LumeMediaMtxProc *proc, uint32_t grace_ms) {
    if (!proc) return -EINVAL;
    if (!proc->running || proc->pid <= 0) {
        proc->running = false;
        proc->pid = -1;
        return 0;
    }

    (void)kill(proc->pid, SIGTERM);
    uint64_t deadline = lume_stream_mono_ms() + (uint64_t)(grace_ms > 0u ? grace_ms : 1000u);
    int status = 0;
    for (;;) {
        pid_t w = waitpid(proc->pid, &status, WNOHANG);
        if (w == proc->pid) {
            proc->running = false;
            proc->pid = -1;
            proc->last_exit_status = status;
            return 0;
        }
        if (w < 0 && errno == ECHILD) {
            proc->running = false;
            proc->pid = -1;
            return 0;
        }
        if (lume_stream_mono_ms() >= deadline) {
            break;
        }
        lume_stream_sleep_ms(10u);
    }

    (void)kill(proc->pid, SIGKILL);
    pid_t w;
    do {
        w = waitpid(proc->pid, &status, 0);
    } while (w < 0 && errno == EINTR);
    proc->running = false;
    proc->pid = -1;
    proc->last_exit_status = status;
    return 0;
}

static int parse_source_object(LumeJsonCursor *c, char *type_out, size_t cap) {
    lume_json_skip_ws(c);
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "null", 4u) == 0) {
        c->p += 4;
        type_out[0] = '\0';
        return 0;
    }
    if (!lume_json_consume_char(c, '{')) return -EINVAL;
    if (lume_json_consume_char(c, '}')) return 0;
    for (;;) {
        char k[64];
        if (lume_json_parse_string(c, k, sizeof(k), NULL) != 0) return -EINVAL;
        if (!lume_json_consume_char(c, ':')) return -EINVAL;
        if (strcmp(k, "type") == 0) {
            if (lume_json_parse_string(c, type_out, cap, NULL) != 0) return -EINVAL;
        } else {
            if (lume_json_skip_value(c, 0) != 0) return -EINVAL;
        }
        if (lume_json_consume_char(c, '}')) break;
        if (!lume_json_consume_char(c, ',')) return -EINVAL;
    }
    return 0;
}

static int parse_tracks_array(LumeJsonCursor *c, char *summary_out, size_t cap) {
    summary_out[0] = '\0';
    lume_json_skip_ws(c);
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "null", 4u) == 0) {
        c->p += 4;
        return 0;
    }
    if (!lume_json_consume_char(c, '[')) return -EINVAL;
    if (lume_json_consume_char(c, ']')) return 0;
    size_t pos = 0u;
    for (;;) {
        char tr[48];
        if (lume_json_parse_string(c, tr, sizeof(tr), NULL) != 0) return -EINVAL;
        if (pos > 0u && pos + 2u < cap) {
            summary_out[pos++] = ',';
            summary_out[pos++] = ' ';
        }
        size_t tlen = strlen(tr);
        if (pos + tlen < cap) {
            memcpy(summary_out + pos, tr, tlen);
            pos += tlen;
            summary_out[pos] = '\0';
        }
        if (lume_json_consume_char(c, ']')) break;
        if (!lume_json_consume_char(c, ',')) return -EINVAL;
    }
    return 0;
}

static int parse_readers_array(LumeJsonCursor *c, uint32_t *count_out) {
    uint32_t cnt = 0u;
    lume_json_skip_ws(c);
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "null", 4u) == 0) {
        c->p += 4;
        *count_out = 0u;
        return 0;
    }
    if (!lume_json_consume_char(c, '[')) return -EINVAL;
    if (lume_json_consume_char(c, ']')) {
        *count_out = 0u;
        return 0;
    }
    for (;;) {
        if (lume_json_skip_value(c, 0) != 0) return -EINVAL;
        cnt++;
        if (lume_json_consume_char(c, ']')) break;
        if (!lume_json_consume_char(c, ',')) return -EINVAL;
    }
    *count_out = cnt;
    return 0;
}

int lume_mediamtx_parse_paths_json(const char *json,
                                   size_t json_len,
                                   const char *rtsp_host,
                                   uint16_t rtsp_port,
                                   LumeMediaMtxPath *out_items,
                                   size_t max_items,
                                   size_t *out_count) {
    if (!json || json_len == 0u || !out_count) return -EINVAL;
    *out_count = 0u;
    const char *host = (rtsp_host && rtsp_host[0] != '\0') ? rtsp_host : "127.0.0.1";
    uint16_t port = (rtsp_port != 0u) ? rtsp_port : LUME_MEDIAMTX_DEFAULT_RTSP_PORT;

    LumeJsonCursor c = { json, json + json_len };
    if (!lume_json_consume_char(&c, '{')) return -EINVAL;

    bool found_items = false;
    size_t count = 0u;
    if (!lume_json_consume_char(&c, '}')) {
        for (;;) {
            char key[64];
            if (lume_json_parse_string(&c, key, sizeof(key), NULL) != 0) return -EINVAL;
            if (!lume_json_consume_char(&c, ':')) return -EINVAL;

            if (strcmp(key, "items") == 0) {
                found_items = true;
                lume_json_skip_ws(&c);
                if ((size_t)(c.end - c.p) >= 4u && memcmp(c.p, "null", 4u) == 0) {
                    c.p += 4;
                } else {
                    if (!lume_json_consume_char(&c, '[')) return -EINVAL;
                    if (!lume_json_consume_char(&c, ']')) {
                        for (;;) {
                            LumeMediaMtxPath item;
                            memset(&item, 0, sizeof(item));
                            if (!lume_json_consume_char(&c, '{')) return -EINVAL;
                            if (!lume_json_consume_char(&c, '}')) {
                                for (;;) {
                                    char ik[64];
                                    if (lume_json_parse_string(&c, ik, sizeof(ik), NULL) != 0) return -EINVAL;
                                    if (!lume_json_consume_char(&c, ':')) return -EINVAL;
                                    if (strcmp(ik, "name") == 0) {
                                        if (lume_json_parse_string(&c, item.name, sizeof(item.name), NULL) != 0) {
                                            return -EINVAL;
                                        }
                                    } else if (strcmp(ik, "ready") == 0) {
                                        if (lume_json_parse_bool(&c, &item.ready) != 0) return -EINVAL;
                                    } else if (strcmp(ik, "source") == 0) {
                                        if (parse_source_object(&c, item.source_type, sizeof(item.source_type)) != 0) {
                                            return -EINVAL;
                                        }
                                    } else if (strcmp(ik, "tracks") == 0) {
                                        if (parse_tracks_array(&c, item.tracks_summary, sizeof(item.tracks_summary)) != 0) {
                                            return -EINVAL;
                                        }
                                    } else if (strcmp(ik, "bytesReceived") == 0) {
                                        if (lume_json_parse_uint64(&c, &item.bytes_received) != 0) return -EINVAL;
                                    } else if (strcmp(ik, "readers") == 0) {
                                        if (parse_readers_array(&c, &item.reader_count) != 0) return -EINVAL;
                                    } else {
                                        if (lume_json_skip_value(&c, 0) != 0) return -EINVAL;
                                    }
                                    if (lume_json_consume_char(&c, '}')) break;
                                    if (!lume_json_consume_char(&c, ',')) return -EINVAL;
                                }
                            }
                            if (valid_path_name(item.name)) {
                                char url_buf[512];
                                if (strchr(host, ':') != NULL) {
                                    snprintf(url_buf, sizeof(url_buf), "rtsp://[%s]:%u/%s",
                                             host, (unsigned)port, item.name);
                                } else {
                                    snprintf(url_buf, sizeof(url_buf), "rtsp://%s:%u/%s",
                                             host, (unsigned)port, item.name);
                                }
                                LumeStreamParsedUrl parsed;
                                if (lume_stream_validate_url(url_buf, LUME_URL_SCHEME_RTSP, 0u,
                                                             sizeof(item.pull_url) - 1u, &parsed) == 0) {
                                    snprintf(item.pull_url, sizeof(item.pull_url), "%.*s",
                                             (int)(sizeof(item.pull_url) - 1u), parsed.normalized);
                                    if (out_items && count < max_items) {
                                        out_items[count] = item;
                                    }
                                    count++;
                                }
                            }
                            if (lume_json_consume_char(&c, ']')) break;
                            if (!lume_json_consume_char(&c, ',')) return -EINVAL;
                        }
                    }
                }
            } else {
                if (lume_json_skip_value(&c, 0) != 0) return -EINVAL;
            }
            if (lume_json_consume_char(&c, '}')) break;
            if (!lume_json_consume_char(&c, ',')) return -EINVAL;
        }
    }

    lume_json_skip_ws(&c);
    if (c.p != c.end || !found_items) return -EINVAL;
    *out_count = (out_items && count > max_items) ? max_items : count;
    return 0;
}

static bool header_has_chunked(const char *hdr, size_t hdr_len) {
    const char *p = hdr;
    const char *end = hdr + hdr_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        size_t llen = (size_t)(line_end - p);
        if (llen >= 26u) {
            /* Case-insensitive check for Transfer-Encoding: chunked */
            bool match_hdr = true;
            const char *prefix = "transfer-encoding:";
            for (size_t i = 0u; i < 18u; i++) {
                if (tolower((unsigned char)p[i]) != prefix[i]) {
                    match_hdr = false;
                    break;
                }
            }
            if (match_hdr) {
                for (size_t i = 18u; i + 7u <= llen; i++) {
                    if (tolower((unsigned char)p[i]) == 'c' &&
                        tolower((unsigned char)p[i + 1u]) == 'h' &&
                        tolower((unsigned char)p[i + 2u]) == 'u' &&
                        tolower((unsigned char)p[i + 3u]) == 'n' &&
                        tolower((unsigned char)p[i + 4u]) == 'k' &&
                        tolower((unsigned char)p[i + 5u]) == 'e' &&
                        tolower((unsigned char)p[i + 6u]) == 'd') {
                        return true;
                    }
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static int decode_chunked_body(const char *src, size_t src_len, char *dst, size_t dst_cap, size_t *out_len) {
    size_t pos = 0u;
    size_t out = 0u;
    while (pos < src_len) {
        size_t line_start = pos;
        while (pos + 1u < src_len && !(src[pos] == '\r' && src[pos + 1u] == '\n')) {
            pos++;
        }
        if (pos + 1u >= src_len) return -EINVAL;
        size_t hex_len = pos - line_start;
        if (hex_len == 0u || hex_len > 16u) return -EINVAL;
        size_t chunk_sz = 0u;
        for (size_t i = 0u; i < hex_len; i++) {
            char ch = src[line_start + i];
            if (ch == ';') break;
            int v = -1;
            if (ch >= '0' && ch <= '9') v = ch - '0';
            else if (ch >= 'a' && ch <= 'f') v = ch - 'a' + 10;
            else if (ch >= 'A' && ch <= 'F') v = ch - 'A' + 10;
            else return -EINVAL;
            chunk_sz = (chunk_sz << 4) | (size_t)v;
            if (chunk_sz > dst_cap) return -EMSGSIZE;
        }
        pos += 2u; /* skip CRLF */
        if (chunk_sz == 0u) {
            *out_len = out;
            dst[out] = '\0';
            return 0;
        }
        if (pos + chunk_sz + 2u > src_len) return -EINVAL;
        if (out + chunk_sz >= dst_cap) return -EMSGSIZE;
        memcpy(dst + out, src + pos, chunk_sz);
        out += chunk_sz;
        pos += chunk_sz;
        if (src[pos] != '\r' || src[pos + 1u] != '\n') return -EINVAL;
        pos += 2u;
    }
    return -EINVAL;
}

int lume_mediamtx_query_paths(const char *api_host,
                              uint16_t api_port,
                              const char *rtsp_host,
                              uint16_t rtsp_port,
                              uint32_t timeout_ms,
                              LumeMediaMtxPath *out_items,
                              size_t max_items,
                              size_t *out_count) {
    if (!api_host || api_port == 0u || !out_count) return -EINVAL;
    *out_count = 0u;

    int fd = lume_stream_tcp_connect(api_host, api_port, timeout_ms > 0u ? timeout_ms : 2000u);
    if (fd < 0) return fd;

    char req[256];
    int rlen = snprintf(req, sizeof(req),
                        "GET /v3/paths/list HTTP/1.1\r\n"
                        "Host: %s:%u\r\n"
                        "Accept: application/json\r\n"
                        "Connection: close\r\n\r\n",
                        api_host, (unsigned)api_port);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
        close(fd);
        return -EINVAL;
    }
    int rc = lume_stream_write_all(fd, req, (size_t)rlen);
    if (rc != 0) {
        close(fd);
        return rc;
    }

    char *buf = (char *)malloc(LUME_MEDIAMTX_HTTP_MAX_BYTES + 1u);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }

    size_t used = 0u;
    uint64_t deadline = lume_stream_mono_ms() + (uint64_t)(timeout_ms > 0u ? timeout_ms : 2000u);
    while (used < LUME_MEDIAMTX_HTTP_MAX_BYTES) {
        uint64_t now = lume_stream_mono_ms();
        int rem = (now < deadline) ? (int)(deadline - now) : 0;
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr;
        do {
            pr = poll(&pfd, 1, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0) {
            if (used == 0u) {
                free(buf);
                close(fd);
                return (pr == 0) ? -ETIMEDOUT : -errno;
            }
            break;
        }
        ssize_t n;
        do {
            n = read(fd, buf + used, LUME_MEDIAMTX_HTTP_MAX_BYTES - used);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            int err = errno;
            free(buf);
            close(fd);
            return -err;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(fd);
    buf[used] = '\0';

    const char *sep = strstr(buf, "\r\n\r\n");
    if (!sep) {
        free(buf);
        return -EBADMSG;
    }
    size_t hdr_len = (size_t)(sep - buf);
    const char *first_eol = strstr(buf, "\r\n");
    size_t status_len = (first_eol && first_eol <= sep) ? (size_t)(first_eol - buf) : hdr_len;
    bool status_ok = (status_len >= 12u &&
                      memcmp(buf, "HTTP/1.", 7u) == 0 &&
                      (buf[7] == '0' || buf[7] == '1') &&
                      memcmp(buf + 8, " 200", 4u) == 0 &&
                      (status_len == 12u || buf[12] == ' '));
    if (!status_ok) {
        free(buf);
        return -EIO;
    }

    const char *body = sep + 4;
    size_t body_len = used - (hdr_len + 4u);

    if (header_has_chunked(buf, hdr_len)) {
        char *decoded = (char *)malloc(LUME_MEDIAMTX_HTTP_MAX_BYTES + 1u);
        if (!decoded) {
            free(buf);
            return -ENOMEM;
        }
        size_t dec_len = 0u;
        rc = decode_chunked_body(body, body_len, decoded, LUME_MEDIAMTX_HTTP_MAX_BYTES, &dec_len);
        if (rc == 0) {
            rc = lume_mediamtx_parse_paths_json(decoded, dec_len, rtsp_host, rtsp_port,
                                                out_items, max_items, out_count);
        }
        free(decoded);
    } else {
        rc = lume_mediamtx_parse_paths_json(body, body_len, rtsp_host, rtsp_port,
                                            out_items, max_items, out_count);
    }
    free(buf);
    return rc;
}

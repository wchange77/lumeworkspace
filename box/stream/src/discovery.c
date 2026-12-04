/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_discovery.h"
#include "stream_internal.h"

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

const char *lume_discovered_origin_str(LumeDiscoveredOrigin origin) {
    switch (origin) {
        case LUME_ORIGIN_MEDIAMTX: return "mediamtx";
        case LUME_ORIGIN_AVAHI:    return "avahi";
        case LUME_ORIGIN_DLNA:     return "dlna";
        default:                   return "unknown";
    }
}

static bool sanitize_fav_id(const char *raw, char out[LUME_HUD_FAV_ID_MAX + 1u]) {
    if (!raw) return false;
    while (*raw == ' ' || *raw == '\t') raw++;
    size_t len = strlen(raw);
    while (len > 0u && (raw[len - 1u] == ' ' || raw[len - 1u] == '\t')) len--;
    if (len == 0u || len > LUME_HUD_FAV_ID_MAX) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c < 0x21u || c > 0x7Eu) return false;
    }
    memcpy(out, raw, len);
    out[len] = '\0';
    return true;
}

static bool sanitize_fav_title(const char *raw, char out[LUME_HUD_FAV_TITLE_BYTES + 1u]) {
    if (!raw) return false;
    size_t w = 0u;
    size_t chars = 0u;
    size_t raw_len = strlen(raw);
    size_t i = 0u;
    while (i < raw_len && chars < LUME_HUD_FAV_TITLE_MAX) {
        unsigned char c = (unsigned char)raw[i];
        if (c < 0x20u || c == 0x7Fu) {
            i++;
            continue;
        }
        if (c >= 0x80u) {
            size_t sl = 0u;
            if (!lume_stream_is_valid_utf8_seq((const unsigned char *)raw + i, raw_len - i, &sl)) {
                i++;
                continue;
            }
            if (w + sl > LUME_HUD_FAV_TITLE_BYTES) break;
            memcpy(out + w, raw + i, sl);
            w += sl;
            i += sl;
            chars++;
        } else {
            if (w + 1u > LUME_HUD_FAV_TITLE_BYTES) break;
            out[w++] = (char)c;
            i++;
            chars++;
        }
    }
    out[w] = '\0';
    /* Trim leading/trailing spaces */
    size_t start = 0u;
    while (start < w && out[start] == ' ') start++;
    while (w > start && out[w - 1u] == ' ') w--;
    if (w == start) {
        out[0] = '\0';
        return false;
    }
    if (start > 0u) {
        memmove(out, out + start, w - start);
    }
    out[w - start] = '\0';
    return true;
}

static bool id_already_used(const LumeHudFavorite *items, size_t count, const char *id) {
    for (size_t i = 0u; i < count; i++) {
        if (strcmp(items[i].id, id) == 0) return true;
    }
    return false;
}

static bool url_already_used(const LumeHudFavorite *items, size_t count, const char *url) {
    for (size_t i = 0u; i < count; i++) {
        if (strcmp(items[i].url, url) == 0) return true;
    }
    return false;
}

int lume_hud_parse_favorites_json(const char *json,
                                  size_t json_len,
                                  LumeHudFavorite *out_items,
                                  size_t max_items,
                                  size_t *out_count) {
    if (!json || json_len == 0u || !out_count) return -EINVAL;
    *out_count = 0u;

    size_t cap = max_items;
    if (cap > LUME_HUD_MAX_FAVORITES) cap = LUME_HUD_MAX_FAVORITES;

    LumeJsonCursor c = { json, json + json_len };
    if (!lume_json_consume_char(&c, '[')) return -EINVAL;

    LumeHudFavorite local[LUME_HUD_MAX_FAVORITES];
    size_t count = 0u;
    uint64_t next_seq = 1u;

    if (!lume_json_consume_char(&c, ']')) {
        for (;;) {
            if (!lume_json_consume_char(&c, '{')) return -EINVAL;
            char raw_id[256] = {0};
            char raw_title[512] = {0};
            char raw_url[LUME_STREAM_URL_MAX + 1u] = {0};
            bool has_id = false, has_title = false, has_url = false;
            bool id_oversize = false;

            if (!lume_json_consume_char(&c, '}')) {
                for (;;) {
                    char key[32];
                    if (lume_json_parse_string(&c, key, sizeof(key), NULL) != 0) return -EINVAL;
                    if (!lume_json_consume_char(&c, ':')) return -EINVAL;
                    if (strcmp(key, "id") == 0) {
                        LumeJsonCursor save = c;
                        int prc = lume_json_parse_string(&c, raw_id, sizeof(raw_id), NULL);
                        if (prc == -ENOBUFS) {
                            /* Match favorites.rs: oversize id falls back to auto-allocated fav-N. */
                            c = save;
                            if (lume_json_parse_string(&c, NULL, 0u, NULL) != 0) return -EINVAL;
                            raw_id[0] = '\0';
                            id_oversize = true;
                        } else if (prc != 0) {
                            return -EINVAL;
                        }
                        has_id = true;
                    } else if (strcmp(key, "title") == 0) {
                        LumeJsonCursor save = c;
                        int prc = lume_json_parse_string(&c, raw_title, sizeof(raw_title), NULL);
                        if (prc == -ENOBUFS) {
                            c = save;
                            if (lume_json_parse_string(&c, NULL, 0u, NULL) != 0) return -EINVAL;
                            raw_title[0] = '\0';
                        } else if (prc != 0) {
                            return -EINVAL;
                        }
                        has_title = true;
                    } else if (strcmp(key, "url") == 0) {
                        LumeJsonCursor save = c;
                        int prc = lume_json_parse_string(&c, raw_url, sizeof(raw_url), NULL);
                        if (prc == -ENOBUFS) {
                            c = save;
                            if (lume_json_parse_string(&c, NULL, 0u, NULL) != 0) return -EINVAL;
                            raw_url[0] = '\0';
                        } else if (prc != 0) {
                            return -EINVAL;
                        }
                        has_url = true;
                    } else {
                        if (lume_json_skip_value(&c, 0) != 0) return -EINVAL;
                    }
                    if (lume_json_consume_char(&c, '}')) break;
                    if (!lume_json_consume_char(&c, ',')) return -EINVAL;
                }
            }

            if (has_id && has_title && has_url && count < LUME_HUD_MAX_FAVORITES) {
                LumeStreamParsedUrl parsed;
                if (raw_url[0] != '\0' &&
                    lume_stream_validate_url(raw_url,
                                             LUME_URL_MASK_FAVORITES,
                                             0u,
                                             LUME_STREAM_FAV_URL_MAX,
                                             &parsed) == 0 &&
                    !url_already_used(local, count, parsed.normalized)) {
                    LumeHudFavorite fav;
                    memset(&fav, 0, sizeof(fav));
                    snprintf(fav.url, sizeof(fav.url), "%.*s",
                             (int)(sizeof(fav.url) - 1u), parsed.normalized);
                    if (!sanitize_fav_title(raw_title, fav.title)) {
                        (void)lume_stream_derive_title(fav.url, fav.title, sizeof(fav.title));
                    }
                    if (id_oversize || !sanitize_fav_id(raw_id, fav.id) ||
                        id_already_used(local, count, fav.id)) {
                        do {
                            snprintf(fav.id, sizeof(fav.id), "fav-%llu",
                                     (unsigned long long)next_seq++);
                        } while (id_already_used(local, count, fav.id));
                    }
                    local[count++] = fav;
                }
            }

            if (lume_json_consume_char(&c, ']')) break;
            if (!lume_json_consume_char(&c, ',')) return -EINVAL;
        }
    }

    lume_json_skip_ws(&c);
    if (c.p != c.end) return -EINVAL;

    size_t out_n = count;
    if (out_items && out_n > cap) out_n = cap;
    if (out_items && out_n > 0u) {
        memcpy(out_items, local, out_n * sizeof(LumeHudFavorite));
    }
    *out_count = out_items ? out_n : count;
    return 0;
}

static void unescape_avahi_text(const char *src, size_t len, char *dst, size_t cap) {
    size_t w = 0u;
    for (size_t i = 0u; i < len && w + 1u < cap; i++) {
        if (src[i] == '\\' && i + 3u < len &&
            isdigit((unsigned char)src[i + 1u]) &&
            isdigit((unsigned char)src[i + 2u]) &&
            isdigit((unsigned char)src[i + 3u])) {
            unsigned int v = (unsigned int)(src[i + 1u] - '0') * 100u +
                             (unsigned int)(src[i + 2u] - '0') * 10u +
                             (unsigned int)(src[i + 3u] - '0');
            if (v >= 0x20u && v < 0x7Fu) {
                dst[w++] = (char)v;
            }
            i += 3u;
        } else if ((unsigned char)src[i] >= 0x20u && (unsigned char)src[i] != 0x7Fu) {
            dst[w++] = src[i];
        }
    }
    dst[w] = '\0';
}

static const char *scheme_for_avahi_service(const char *stype) {
    if (strcmp(stype, "_rtsp._tcp") == 0) return "rtsp";
    if (strcmp(stype, "_rtmp._tcp") == 0) return "rtmp";
    if (strcmp(stype, "_srt._udp") == 0)  return "srt";
    if (strcmp(stype, "_https._tcp") == 0) return "https";
    if (strcmp(stype, "_http._tcp") == 0)  return "http";
    return NULL;
}

/* Strictly bounded scan over [txt, txt + txt_len) — never assumes NUL termination. */
static void extract_txt_path(const char *txt, size_t txt_len, char *path_out, size_t cap) {
    if (!path_out || cap == 0u) return;
    path_out[0] = '\0';
    if (!txt || txt_len < 5u) return;

    for (size_t i = 0u; i + 5u <= txt_len; i++) {
        bool at_boundary = (i == 0u ||
                            txt[i - 1u] == '"' ||
                            txt[i - 1u] == ' ' ||
                            txt[i - 1u] == '\t' ||
                            txt[i - 1u] == ';');
        if (!at_boundary) continue;
        if (memcmp(txt + i, "path=", 5u) != 0) continue;

        size_t v = i + 5u;
        size_t w = 0u;
        while (v < txt_len &&
               txt[v] != '"' && txt[v] != ' ' && txt[v] != '\t' && txt[v] != ';' &&
               w + 1u < cap) {
            unsigned char c = (unsigned char)txt[v];
            if (c <= 0x20u || c == 0x7Fu) break;
            path_out[w++] = (char)c;
            v++;
        }
        path_out[w] = '\0';
        return;
    }
}

int lume_discovery_parse_avahi_parsable(const char *output,
                                        size_t output_len,
                                        LumeDiscoveredStream *out_items,
                                        size_t max_items,
                                        size_t *out_count) {
    if (!output || !out_count) return -EINVAL;
    *out_count = 0u;

    size_t count = 0u;
    const char *p = output;
    const char *end = output + output_len;

    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (llen > 0u && p[llen - 1u] == '\r') llen--;

        if (llen > 2u && p[0] == '=' && p[1] == ';') {
            /* Split up to 10 semicolon-separated fields:
             * 0:=, 1:iface, 2:proto, 3:name, 4:type, 5:domain, 6:host, 7:addr, 8:port, 9:txt */
            const char *f[10] = {0};
            size_t fl[10] = {0};
            size_t nf = 0u;
            const char *cur = p;
            const char *lend = p + llen;
            while (nf < 10u && cur <= lend) {
                f[nf] = cur;
                if (nf == 9u) {
                    fl[nf] = (size_t)(lend - cur);
                    nf++;
                    break;
                }
                const char *semi = memchr(cur, ';', (size_t)(lend - cur));
                if (!semi) {
                    fl[nf] = (size_t)(lend - cur);
                    nf++;
                    break;
                }
                fl[nf] = (size_t)(semi - cur);
                nf++;
                cur = semi + 1;
            }

            if (nf >= 9u) {
                char stype[48] = {0};
                char addr[128] = {0};
                char port_s[16] = {0};
                char title[LUME_HUD_FAV_TITLE_BYTES + 1u] = {0};
                char path[128] = {0};

                size_t tl = fl[4] < sizeof(stype) - 1u ? fl[4] : sizeof(stype) - 1u;
                memcpy(stype, f[4], tl);
                size_t al = fl[7] < sizeof(addr) - 1u ? fl[7] : sizeof(addr) - 1u;
                memcpy(addr, f[7], al);
                size_t pl = fl[8] < sizeof(port_s) - 1u ? fl[8] : sizeof(port_s) - 1u;
                memcpy(port_s, f[8], pl);

                const char *scheme = scheme_for_avahi_service(stype);
                if (scheme && addr[0] != '\0' && port_s[0] != '\0') {
                    unescape_avahi_text(f[3], fl[3], title, sizeof(title));
                    if (nf >= 10u && fl[9] > 0u) {
                        extract_txt_path(f[9], fl[9], path, sizeof(path));
                    }
                    char url_buf[LUME_STREAM_URL_MAX + 1u];
                    const char *slash = (path[0] == '\0' || path[0] == '/') ? "" : "/";
                    if (strchr(addr, ':') != NULL) {
                        snprintf(url_buf, sizeof(url_buf), "%s://[%s]:%s%s%s",
                                 scheme, addr, port_s, slash, path);
                    } else {
                        snprintf(url_buf, sizeof(url_buf), "%s://%s:%s%s%s",
                                 scheme, addr, port_s, slash, path);
                    }

                    LumeStreamParsedUrl parsed;
                    if (lume_stream_validate_url(url_buf,
                                                 LUME_URL_MASK_FAVORITES,
                                                 LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                                                 LUME_STREAM_URL_MAX,
                                                 &parsed) == 0) {
                        if (out_items && count < max_items) {
                            LumeDiscoveredStream *dst = &out_items[count];
                            memset(dst, 0, sizeof(*dst));
                            dst->origin = LUME_ORIGIN_AVAHI;
                            snprintf(dst->id, sizeof(dst->id), "avahi-%zu", count + 1u);
                            if (title[0] != '\0') {
                                snprintf(dst->title, sizeof(dst->title), "%s", title);
                            } else {
                                (void)lume_stream_derive_title(parsed.normalized,
                                                               dst->title, sizeof(dst->title));
                            }
                            snprintf(dst->url, sizeof(dst->url), "%s", parsed.normalized);
                            snprintf(dst->protocol, sizeof(dst->protocol), "%s", scheme);
                            dst->ready = true;
                        }
                        count++;
                    }
                }
            }
        }

        if (!nl) break;
        p = nl + 1;
    }

    *out_count = (out_items && count > max_items) ? max_items : count;
    return 0;
}

static bool valid_avahi_service_type(const char *s) {
    if (!s || s[0] != '_') return false;
    size_t len = strlen(s);
    if (len < 6u || len > 48u) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '.' || c == '-';
        if (!ok) return false;
    }
    return true;
}

static int relocate_pipe_fd_min(int *fd_ptr, int min_fd) {
    if (!fd_ptr || *fd_ptr < 0) return -EINVAL;
    if (*fd_ptr >= min_fd) return 0;
    int moved = fcntl(*fd_ptr, F_DUPFD_CLOEXEC, min_fd);
    if (moved < 0) return -errno;
    close(*fd_ptr);
    *fd_ptr = moved;
    return 0;
}

static pid_t waitpid_retry(pid_t pid, int *status, int options) {
    pid_t w;
    do {
        w = waitpid(pid, status, options);
    } while (w < 0 && errno == EINTR);
    return w;
}

int lume_discovery_probe_avahi(const char *service_type,
                               uint32_t timeout_ms,
                               LumeDiscoveredStream *out_items,
                               size_t max_items,
                               size_t *out_count) {
    if (!valid_avahi_service_type(service_type) || !out_count) return -EINVAL;
    *out_count = 0u;

    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) return -errno;
    lume_stream_set_cloexec(pfd[0]);
    lume_stream_set_cloexec(pfd[1]);
    int rc = relocate_pipe_fd_min(&pfd[0], 4);
    if (rc == 0) rc = relocate_pipe_fd_min(&pfd[1], 4);
    if (rc != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return rc;
    }

    posix_spawn_file_actions_t actions;
    int frc = posix_spawn_file_actions_init(&actions);
    if (frc != 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -frc;
    }
    frc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (frc == 0) frc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (frc == 0) frc = posix_spawn_file_actions_adddup2(&actions, pfd[1], STDOUT_FILENO);
    if (frc == 0) frc = posix_spawn_file_actions_addclose(&actions, pfd[0]);
    if (frc == 0) frc = posix_spawn_file_actions_addclose(&actions, pfd[1]);
    if (frc != 0) {
        (void)posix_spawn_file_actions_destroy(&actions);
        close(pfd[0]);
        close(pfd[1]);
        return -frc;
    }

    char *argv_buf[6];
    argv_buf[0] = (char *)"avahi-browse";
    argv_buf[1] = (char *)"-r";
    argv_buf[2] = (char *)"-p";
    argv_buf[3] = (char *)"-t";
    argv_buf[4] = (char *)service_type;
    argv_buf[5] = NULL;

    pid_t child = -1;
    rc = posix_spawnp(&child, "avahi-browse", &actions, NULL, argv_buf, environ);
    (void)posix_spawn_file_actions_destroy(&actions);
    close(pfd[1]);

    if (rc != 0) {
        close(pfd[0]);
        return -rc;
    }

    char *buf = (char *)malloc(65536u);
    if (!buf) {
        close(pfd[0]);
        (void)kill(child, SIGKILL);
        (void)waitpid_retry(child, NULL, 0);
        return -ENOMEM;
    }

    size_t used = 0u;
    uint64_t deadline = lume_stream_mono_ms() + (uint64_t)(timeout_ms > 0u ? timeout_ms : 1500u);
    while (used + 1u < 65536u) {
        uint64_t now = lume_stream_mono_ms();
        int rem = (now < deadline) ? (int)(deadline - now) : 0;
        struct pollfd fds = { pfd[0], POLLIN, 0 };
        int pr;
        do {
            pr = poll(&fds, 1, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr <= 0) break;
        ssize_t n;
        do {
            n = read(pfd[0], buf + used, 65535u - used);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(pfd[0]);
    buf[used] = '\0';

    int status = 0;
    if (waitpid_retry(child, &status, WNOHANG) == 0) {
        (void)kill(child, SIGTERM);
        lume_stream_sleep_ms(20u);
        if (waitpid_retry(child, &status, WNOHANG) == 0) {
            (void)kill(child, SIGKILL);
            (void)waitpid_retry(child, &status, 0);
        }
    }

    rc = lume_discovery_parse_avahi_parsable(buf, used, out_items, max_items, out_count);
    free(buf);
    return rc;
}

static const LumeHudFavorite *find_favorite_by_url(const LumeHudFavorite *favs,
                                                   size_t count,
                                                   const char *url) {
    for (size_t i = 0u; i < count; i++) {
        if (strcmp(favs[i].url, url) == 0) return &favs[i];
    }
    return NULL;
}

static bool catalog_has_url(const LumeStreamCatalog *cat, const char *url) {
    for (size_t i = 0u; i < cat->discovered_count; i++) {
        if (strcmp(cat->discovered[i].url, url) == 0) return true;
    }
    return false;
}

static void add_discovered_entry(LumeStreamCatalog *cat,
                                 const LumeDiscoveredStream *entry) {
    if (cat->discovered_count >= LUME_DISCOVERY_MAX_ITEMS) return;
    if (entry->url[0] == '\0' || catalog_has_url(cat, entry->url)) return;

    LumeDiscoveredStream copy = *entry;
    const LumeHudFavorite *fav = find_favorite_by_url(cat->favorites, cat->favorite_count, copy.url);
    if (fav) {
        copy.is_favorite = true;
        snprintf(copy.favorite_id, sizeof(copy.favorite_id), "%s", fav->id);
    }
    cat->discovered[cat->discovered_count++] = copy;
}

int lume_discovery_build_catalog(const LumeHudFavorite *favorites,
                                 size_t favorite_count,
                                 const LumeMediaMtxPath *mtx_paths,
                                 size_t mtx_count,
                                 const LumeDiscoveredStream *avahi_items,
                                 size_t avahi_count,
                                 const LumeDlnaDmr *dlna_opt,
                                 LumeStreamCatalog *out) {
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));

    if (favorites && favorite_count > 0u) {
        size_t n = favorite_count > LUME_HUD_MAX_FAVORITES ? LUME_HUD_MAX_FAVORITES : favorite_count;
        memcpy(out->favorites, favorites, n * sizeof(LumeHudFavorite));
        out->favorite_count = n;
    }

    if (mtx_paths && mtx_count > 0u) {
        for (size_t i = 0u; i < mtx_count; i++) {
            const LumeMediaMtxPath *mp = &mtx_paths[i];
            if (!mp->ready || mp->pull_url[0] == '\0') continue;
            LumeDiscoveredStream d;
            memset(&d, 0, sizeof(d));
            d.origin = LUME_ORIGIN_MEDIAMTX;
            snprintf(d.id, sizeof(d.id), "mtx-%.60s", mp->name);
            snprintf(d.title, sizeof(d.title), "%.*s", (int)(sizeof(d.title) - 1u), mp->name);
            snprintf(d.url, sizeof(d.url), "%.*s", (int)(sizeof(d.url) - 1u), mp->pull_url);
            snprintf(d.protocol, sizeof(d.protocol), "rtsp");
            d.ready = mp->ready;
            add_discovered_entry(out, &d);
        }
    }

    if (avahi_items && avahi_count > 0u) {
        for (size_t i = 0u; i < avahi_count; i++) {
            add_discovered_entry(out, &avahi_items[i]);
        }
    }

    if (dlna_opt && dlna_opt->current_uri[0] != '\0' &&
        (dlna_opt->consent_state == LUME_DLNA_CONSENT_ALLOWED ||
         dlna_opt->consent_state == LUME_DLNA_CONSENT_PENDING)) {
        LumeDiscoveredStream d;
        memset(&d, 0, sizeof(d));
        d.origin = LUME_ORIGIN_DLNA;
        snprintf(d.id, sizeof(d.id), "dlna-%u", dlna_opt->cfg.tile_id);
        snprintf(d.title, sizeof(d.title), "%.*s",
                 (int)(sizeof(d.title) - 1u),
                 dlna_opt->current_title[0] ? dlna_opt->current_title
                                            : dlna_opt->cfg.friendly_name);
        snprintf(d.url, sizeof(d.url), "%s", dlna_opt->current_uri);
        snprintf(d.protocol, sizeof(d.protocol), "dlna");
        d.ready = (dlna_opt->consent_state == LUME_DLNA_CONSENT_ALLOWED);
        add_discovered_entry(out, &d);
    }

    return 0;
}

static int json_append(char *out, size_t cap, size_t *pos, const char *s) {
    size_t len = strlen(s);
    if (*pos + len >= cap) return -ENOBUFS;
    memcpy(out + *pos, s, len);
    *pos += len;
    out[*pos] = '\0';
    return 0;
}

int lume_discovery_format_catalog_json(const LumeStreamCatalog *catalog,
                                       char *out,
                                       size_t out_cap,
                                       size_t *out_len) {
    if (!catalog || !out || out_cap == 0u) return -EINVAL;
    size_t pos = 0u;
    out[0] = '\0';

    if (json_append(out, out_cap, &pos, "{\"v\":1,\"type\":\"stream.catalog\",\"favorites\":[") != 0) {
        return -ENOBUFS;
    }

    for (size_t i = 0u; i < catalog->favorite_count; i++) {
        const LumeHudFavorite *f = &catalog->favorites[i];
        char eid[96], etitle[LUME_HUD_FAV_TITLE_BYTES * 2u + 1u];
        char eurl[LUME_STREAM_FAV_URL_MAX * 2u + 1u];
        (void)lume_stream_json_escape(eid, sizeof(eid), f->id, strlen(f->id));
        (void)lume_stream_json_escape(etitle, sizeof(etitle), f->title, strlen(f->title));
        (void)lume_stream_json_escape(eurl, sizeof(eurl), f->url, strlen(f->url));

        char item[2048];
        int n = snprintf(item, sizeof(item),
                         "%s{\"id\":\"%s\",\"title\":\"%s\",\"url\":\"%s\"}",
                         (i > 0u) ? "," : "", eid, etitle, eurl);
        if (n < 0 || (size_t)n >= sizeof(item)) return -ENOBUFS;
        if (json_append(out, out_cap, &pos, item) != 0) return -ENOBUFS;
    }

    if (json_append(out, out_cap, &pos, "],\"discovered\":[") != 0) return -ENOBUFS;

    for (size_t i = 0u; i < catalog->discovered_count; i++) {
        const LumeDiscoveredStream *d = &catalog->discovered[i];
        char eid[160], etitle[LUME_HUD_FAV_TITLE_BYTES * 2u + 1u];
        char eurl[LUME_STREAM_URL_MAX * 2u + 1u], efav[96], eproto[64];
        (void)lume_stream_json_escape(eid, sizeof(eid), d->id, strlen(d->id));
        (void)lume_stream_json_escape(etitle, sizeof(etitle), d->title, strlen(d->title));
        (void)lume_stream_json_escape(eurl, sizeof(eurl), d->url, strlen(d->url));
        (void)lume_stream_json_escape(efav, sizeof(efav), d->favorite_id, strlen(d->favorite_id));
        (void)lume_stream_json_escape(eproto, sizeof(eproto), d->protocol, strlen(d->protocol));

        char item[3200];
        int n = snprintf(item, sizeof(item),
                         "%s{\"id\":\"%s\",\"origin\":\"%s\",\"protocol\":\"%s\","
                         "\"title\":\"%s\",\"url\":\"%s\",\"ready\":%s,"
                         "\"is_favorite\":%s,\"favorite_id\":\"%s\"}",
                         (i > 0u) ? "," : "",
                         eid,
                         lume_discovered_origin_str(d->origin),
                         eproto,
                         etitle,
                         eurl,
                         d->ready ? "true" : "false",
                         d->is_favorite ? "true" : "false",
                         efav);
        if (n < 0 || (size_t)n >= sizeof(item)) return -ENOBUFS;
        if (json_append(out, out_cap, &pos, item) != 0) return -ENOBUFS;
    }

    if (json_append(out, out_cap, &pos, "]}") != 0) return -ENOBUFS;
    if (out_len) *out_len = pos;
    return 0;
}

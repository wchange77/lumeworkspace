/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_direct_window.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static bool is_blank_string(const char* s)
{
    if (s == NULL || s[0] == '\0') {
        return true;
    }
    for (const unsigned char* p = (const unsigned char*)s; *p != '\0'; ++p) {
        if (!isspace(*p)) {
            return false;
        }
    }
    return true;
}

static bool ascii_ieq(const char* a, const char* b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool ascii_icontains(const char* haystack, const char* needle)
{
    if (haystack == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (size_t i = 0; haystack[i] != '\0'; ++i) {
        size_t j = 0;
        while (j < nlen && haystack[i + j] != '\0' &&
               tolower((unsigned char)haystack[i + j]) == tolower((unsigned char)needle[j])) {
            ++j;
        }
        if (j == nlen) {
            return true;
        }
    }
    return false;
}

static bool json_escape_str(const char* src, char* dst, size_t cap, size_t* out_len)
{
    if (src == NULL || dst == NULL || cap == 0u) {
        return false;
    }
    size_t pos = 0;
    for (const unsigned char* p = (const unsigned char*)src; *p != '\0'; ++p) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            if (pos + 2u >= cap) {
                return false;
            }
            dst[pos++] = '\\';
            dst[pos++] = (char)c;
        } else if (c < 0x20u) {
            if (pos + 6u >= cap) {
                return false;
            }
            int w = snprintf(dst + pos, cap - pos, "\\u%04x", (unsigned int)c);
            if (w < 0 || (size_t)w >= cap - pos) {
                return false;
            }
            pos += (size_t)w;
        } else {
            if (pos + 1u >= cap) {
                return false;
            }
            dst[pos++] = (char)c;
        }
    }
    dst[pos] = '\0';
    if (out_len != NULL) {
        *out_len = pos;
    }
    return true;
}

static LumeDirectStatus format_offline_upsert_cached(const LumeDirectWindowTracker* tracker,
                                                     char* out_buf,
                                                     size_t out_cap,
                                                     size_t* out_len)
{
    if (tracker == NULL || out_buf == NULL || out_cap == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    char escaped[LUME_DIRECT_MAX_LABEL * 6u + 1u];
    if (!json_escape_str(tracker->label, escaped, sizeof(escaped), NULL)) {
        return LUME_DIRECT_ERR_BUFFER_SMALL;
    }
    int written = snprintf(
        out_buf,
        out_cap,
        "{\"v\":1,\"type\":\"tile.upsert\",\"tile_id\":%u,\"kind\":\"local\","
        "\"label\":\"%s\",\"width\":%u,\"height\":%u,\"online\":false,"
        "\"audio_active\":false,\"single_window\":true}",
        tracker->tile_id,
        escaped,
        tracker->width,
        tracker->height);
    if (written < 0 || (size_t)written >= out_cap) {
        return LUME_DIRECT_ERR_BUFFER_SMALL;
    }
    if (out_len != NULL) {
        *out_len = (size_t)written;
    }
    return LUME_DIRECT_OK;
}

const char* lume_window_platform_name(LumeWindowPlatform platform)
{
    switch (platform) {
    case LUME_WIN_PLAT_WINDOWS:
        return "windows";
    case LUME_WIN_PLAT_MACOS:
        return "macos";
    case LUME_WIN_PLAT_LINUX:
        return "linux";
    default:
        return "unknown";
    }
}

bool lume_window_is_capturable(const LumeWindowDescriptor* desc)
{
    if (desc == NULL) {
        return false;
    }
    if (desc->window_id == 0u || !desc->visible || desc->minimized || desc->cloaked) {
        return false;
    }
    if (desc->width == 0u || desc->height == 0u) {
        return false;
    }
    if (is_blank_string(desc->title)) {
        return false;
    }
    return true;
}

size_t lume_window_filter_catalog(const LumeWindowDescriptor* in,
                                  size_t in_count,
                                  LumeWindowDescriptor* out,
                                  size_t out_cap)
{
    if (in == NULL || out == NULL || out_cap == 0u) {
        return 0u;
    }
    size_t written = 0u;
    for (size_t i = 0; i < in_count && written < out_cap; ++i) {
        if (lume_window_is_capturable(&in[i])) {
            out[written++] = in[i];
        }
    }
    return written;
}

LumeDirectStatus lume_window_select_by_id(const LumeWindowDescriptor* list,
                                          size_t count,
                                          uint64_t window_id,
                                          LumeWindowDescriptor* out)
{
    if (list == NULL || out == NULL || window_id == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < count; ++i) {
        if (list[i].window_id == window_id && lume_window_is_capturable(&list[i])) {
            *out = list[i];
            return LUME_DIRECT_OK;
        }
    }
    return LUME_DIRECT_ERR_NOT_FOUND;
}

LumeDirectStatus lume_window_select_by_title(const LumeWindowDescriptor* list,
                                             size_t count,
                                             const char* title_query,
                                             LumeWindowDescriptor* out)
{
    if (list == NULL || out == NULL || is_blank_string(title_query)) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    const LumeWindowDescriptor* partial = NULL;
    for (size_t i = 0; i < count; ++i) {
        if (!lume_window_is_capturable(&list[i])) {
            continue;
        }
        if (ascii_ieq(list[i].title, title_query)) {
            *out = list[i];
            return LUME_DIRECT_OK;
        }
        if (partial == NULL && ascii_icontains(list[i].title, title_query)) {
            partial = &list[i];
        }
    }
    if (partial != NULL) {
        *out = *partial;
        return LUME_DIRECT_OK;
    }
    return LUME_DIRECT_ERR_NOT_FOUND;
}

LumeDirectStatus lume_window_select_by_app(const LumeWindowDescriptor* list,
                                           size_t count,
                                           const char* app_query,
                                           LumeWindowDescriptor* out)
{
    if (list == NULL || out == NULL || is_blank_string(app_query)) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    const LumeWindowDescriptor* partial = NULL;
    for (size_t i = 0; i < count; ++i) {
        if (!lume_window_is_capturable(&list[i]) || is_blank_string(list[i].app_name)) {
            continue;
        }
        if (ascii_ieq(list[i].app_name, app_query)) {
            *out = list[i];
            return LUME_DIRECT_OK;
        }
        if (partial == NULL && ascii_icontains(list[i].app_name, app_query)) {
            partial = &list[i];
        }
    }
    if (partial != NULL) {
        *out = *partial;
        return LUME_DIRECT_OK;
    }
    return LUME_DIRECT_ERR_NOT_FOUND;
}

LumeDirectStatus lume_window_map_normalized_input(const LumeWindowDescriptor* desc,
                                                  float nx,
                                                  float ny,
                                                  int32_t* out_x,
                                                  int32_t* out_y)
{
    if (desc == NULL || out_x == NULL || out_y == NULL ||
        desc->width == 0u || desc->height == 0u ||
        !isfinite(nx) || !isfinite(ny)) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    if (nx < 0.0f) {
        nx = 0.0f;
    } else if (nx > 1.0f) {
        nx = 1.0f;
    }
    if (ny < 0.0f) {
        ny = 0.0f;
    } else if (ny > 1.0f) {
        ny = 1.0f;
    }
    double max_dx = (desc->width > 1u) ? (double)(desc->width - 1u) : 0.0;
    double max_dy = (desc->height > 1u) ? (double)(desc->height - 1u) : 0.0;
    int64_t px = (int64_t)desc->x + llround((double)nx * max_dx);
    int64_t py = (int64_t)desc->y + llround((double)ny * max_dy);
    if (px < INT32_MIN || px > INT32_MAX || py < INT32_MIN || py > INT32_MAX) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    *out_x = (int32_t)px;
    *out_y = (int32_t)py;
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_window_format_catalog_json(const LumeWindowDescriptor* list,
                                                 size_t count,
                                                 char* out_buf,
                                                 size_t out_cap,
                                                 size_t* out_len)
{
    if ((list == NULL && count > 0u) || out_buf == NULL || out_cap < 3u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    size_t pos = 0u;
    out_buf[pos++] = '[';
    bool first = true;

    for (size_t i = 0; i < count; ++i) {
        if (!lume_window_is_capturable(&list[i])) {
            continue;
        }
        char esc_title[LUME_WINDOW_MAX_TITLE * 6u + 1u];
        char esc_app[LUME_WINDOW_MAX_APP * 6u + 1u];
        if (!json_escape_str(list[i].title, esc_title, sizeof(esc_title), NULL) ||
            !json_escape_str(list[i].app_name, esc_app, sizeof(esc_app), NULL)) {
            return LUME_DIRECT_ERR_BUFFER_SMALL;
        }
        if (!first) {
            if (pos + 1u >= out_cap) {
                return LUME_DIRECT_ERR_BUFFER_SMALL;
            }
            out_buf[pos++] = ',';
        }
        first = false;
        int w = snprintf(
            out_buf + pos,
            out_cap - pos,
            "{\"window_id\":%llu,\"pid\":%u,\"title\":\"%s\",\"app_name\":\"%s\","
            "\"x\":%d,\"y\":%d,\"width\":%u,\"height\":%u,\"dpi\":%u,"
            "\"visible\":true,\"minimized\":false,\"cloaked\":false,\"platform\":\"%s\"}",
            (unsigned long long)list[i].window_id,
            list[i].pid,
            esc_title,
            esc_app,
            list[i].x,
            list[i].y,
            list[i].width,
            list[i].height,
            list[i].dpi,
            lume_window_platform_name(list[i].platform));
        if (w < 0 || (size_t)w >= out_cap - pos) {
            return LUME_DIRECT_ERR_BUFFER_SMALL;
        }
        pos += (size_t)w;
    }

    if (pos + 2u > out_cap) {
        return LUME_DIRECT_ERR_BUFFER_SMALL;
    }
    out_buf[pos++] = ']';
    out_buf[pos] = '\0';
    if (out_len != NULL) {
        *out_len = pos;
    }
    return LUME_DIRECT_OK;
}

static size_t utf8_truncate_len(const char* s, size_t max_bytes)
{
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return len;
    }
    size_t n = max_bytes;
    /* Back off past any continuation bytes so we never split a multibyte UTF-8 scalar. */
    while (n > 0u && (((unsigned char)s[n]) & 0xC0u) == 0x80u) {
        --n;
    }
    /* Drop any incomplete trailing multibyte sequence at the end of the slice. */
    if (n > 0u) {
        size_t lead = n;
        while (lead > 0u && (((unsigned char)s[lead - 1u]) & 0xC0u) == 0x80u) {
            --lead;
        }
        if (lead > 0u) {
            unsigned char b = (unsigned char)s[lead - 1u];
            size_t seq_len = 1u;
            if ((b & 0x80u) == 0u) {
                seq_len = 1u;
            } else if ((b & 0xE0u) == 0xC0u) {
                seq_len = 2u;
            } else if ((b & 0xF0u) == 0xE0u) {
                seq_len = 3u;
            } else if ((b & 0xF8u) == 0xF0u) {
                seq_len = 4u;
            }
            if (lead - 1u + seq_len > n) {
                n = lead - 1u;
            }
        }
    }
    return n;
}

static void build_window_label(const LumeWindowDescriptor* win, char out[LUME_DIRECT_MAX_LABEL + 1u])
{
    size_t pos = 0u;
    if (!is_blank_string(win->app_name)) {
        size_t app_len = utf8_truncate_len(win->app_name, LUME_DIRECT_MAX_LABEL);
        memcpy(out, win->app_name, app_len);
        pos = app_len;
        if (pos + 2u < LUME_DIRECT_MAX_LABEL) {
            size_t title_fit = utf8_truncate_len(win->title, LUME_DIRECT_MAX_LABEL - pos - 2u);
            if (title_fit > 0u) {
                out[pos++] = ':';
                out[pos++] = ' ';
                memcpy(out + pos, win->title, title_fit);
                pos += title_fit;
            }
        }
        out[pos] = '\0';
        return;
    }
    size_t title_len = utf8_truncate_len(win->title, LUME_DIRECT_MAX_LABEL);
    if (title_len > 0u) {
        memcpy(out, win->title, title_len);
        pos = title_len;
    }
    out[pos] = '\0';
}

LumeDirectStatus lume_direct_window_attach(LumeDirectWindowTracker* tracker,
                                           LumeDirectSession* session,
                                           uint32_t tile_id,
                                           const LumeWindowDescriptor* win,
                                           LumePixelFormat format,
                                           LumeHandleKind handle_kind,
                                           uint32_t pool_capacity,
                                           LumeDirectSurfaceHooks hooks)
{
    if (tracker == NULL || session == NULL || tile_id == 0u || !lume_window_is_capturable(win)) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    memset(tracker, 0, sizeof(*tracker));
    build_window_label(win, tracker->label);

    LumeDirectTileConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tile_id = tile_id;
    cfg.width = win->width;
    cfg.height = win->height;
    cfg.format = format;
    cfg.handle_kind = handle_kind;
    cfg.pool_capacity = pool_capacity;
    cfg.label = tracker->label;
    cfg.single_window = true;
    cfg.hooks = hooks;

    LumeDirectStatus st = lume_direct_tile_attach(session, &cfg);
    if (st != LUME_DIRECT_OK) {
        memset(tracker, 0, sizeof(*tracker));
        return st;
    }

    tracker->session = session;
    tracker->tile_id = tile_id;
    tracker->window_id = win->window_id;
    tracker->platform = win->platform;
    tracker->state = LUME_WIN_STATE_ACTIVE;
    tracker->width = win->width;
    tracker->height = win->height;
    tracker->dpi = win->dpi ? win->dpi : 96u;
    tracker->attached = true;
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_direct_window_on_resize(LumeDirectWindowTracker* tracker,
                                              uint32_t new_width,
                                              uint32_t new_height,
                                              uint32_t new_dpi,
                                              char* out_upsert_buf,
                                              size_t out_cap,
                                              size_t* out_len)
{
    if (tracker == NULL || !tracker->attached || tracker->session == NULL ||
        tracker->state == LUME_WIN_STATE_CLOSED || new_width == 0u || new_height == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    LumeDirectStatus st = lume_direct_tile_reconfigure(
        tracker->session, tracker->tile_id, new_width, new_height, true);
    if (st != LUME_DIRECT_OK) {
        return st;
    }
    tracker->width = new_width;
    tracker->height = new_height;
    if (new_dpi > 0u) {
        tracker->dpi = new_dpi;
    }
    tracker->resize_count += 1u;
    if (tracker->state != LUME_WIN_STATE_MINIMIZED) {
        tracker->state = LUME_WIN_STATE_RESIZED;
    }

    if (out_upsert_buf != NULL) {
        return lume_direct_format_tile_upsert_ndjson(
            tracker->session, tracker->tile_id, true, out_upsert_buf, out_cap, out_len);
    }
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_direct_window_on_minimized(LumeDirectWindowTracker* tracker,
                                                 bool minimized)
{
    if (tracker == NULL || !tracker->attached || tracker->session == NULL ||
        tracker->state == LUME_WIN_STATE_CLOSED) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    if (minimized) {
        LumeDirectStatus st = lume_direct_tile_set_visibility(
            tracker->session, tracker->tile_id, LUME_DIRECT_VIS_HIDDEN);
        if (st != LUME_DIRECT_OK) {
            return st;
        }
        tracker->state = LUME_WIN_STATE_MINIMIZED;
        tracker->minimize_count += 1u;
        return LUME_DIRECT_OK;
    }
    LumeDirectStatus st = lume_direct_tile_set_visibility(
        tracker->session, tracker->tile_id, LUME_DIRECT_VIS_FOCUS);
    if (st != LUME_DIRECT_OK) {
        return st;
    }
    tracker->state = LUME_WIN_STATE_ACTIVE;
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_direct_window_on_close(LumeDirectWindowTracker* tracker,
                                             char* out_upsert_buf,
                                             size_t out_cap,
                                             size_t* out_len)
{
    if (tracker == NULL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    if (tracker->state == LUME_WIN_STATE_CLOSED && !tracker->attached) {
        if (out_upsert_buf != NULL) {
            return format_offline_upsert_cached(tracker, out_upsert_buf, out_cap, out_len);
        }
        return LUME_DIRECT_OK;
    }
    if (!tracker->attached || tracker->session == NULL) {
        return LUME_DIRECT_ERR_NOT_FOUND;
    }

    if (out_upsert_buf != NULL) {
        LumeDirectStatus fmt = lume_direct_format_tile_upsert_ndjson(
            tracker->session, tracker->tile_id, false, out_upsert_buf, out_cap, out_len);
        if (fmt != LUME_DIRECT_OK) {
            return fmt;
        }
    }

    LumeDirectStatus detach = lume_direct_tile_detach(tracker->session, tracker->tile_id);
    tracker->attached = false;
    tracker->state = LUME_WIN_STATE_CLOSED;
    return detach;
}

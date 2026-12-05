/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_direct_portal_linux.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __linux__
#include <dlfcn.h>
#include <sys/stat.h>
#endif

struct LumePortalSession {
    LumeDirectSession* direct;
    uint32_t tile_id;
    LumePortalOps ops;
    LumePortalState state;
    char session_handle[LUME_PORTAL_MAX_HANDLE];
    LumePortalStreamInfo stream;
    int pw_fd;
    bool tile_attached;
    char cached_offline_upsert[1024];
    size_t cached_offline_len;
    bool has_cached_offline;
    uint64_t frames_submitted;
    uint64_t resize_count;
};

static void dmabuf_close_release(void* ctx, int64_t native_handle)
{
    (void)ctx;
#ifndef _WIN32
    if (native_handle >= 0) {
        (void)close((int)native_handle);
    }
#else
    (void)native_handle;
#endif
}

LumeDirectSurfaceHooks lume_direct_dmabuf_close_hooks(void)
{
    LumeDirectSurfaceHooks hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.ctx = NULL;
    hooks.retain_handle = NULL;
    hooks.release_handle = dmabuf_close_release;
    return hooks;
}

void lume_portal_probe_runtime(LumePortalRuntimeProbe* out_probe)
{
    if (out_probe == NULL) {
        return;
    }
    memset(out_probe, 0, sizeof(*out_probe));

    const char* wayland = getenv("WAYLAND_DISPLAY");
    out_probe->wayland_display_available = (wayland != NULL && wayland[0] != '\0');

    const char* dbus = getenv("DBUS_SESSION_BUS_ADDRESS");
    out_probe->dbus_session_available = (dbus != NULL && dbus[0] != '\0');

#ifdef __linux__
    if (!out_probe->dbus_session_available) {
        char sock_path[128];
        snprintf(sock_path, sizeof(sock_path), "/run/user/%lu/bus", (unsigned long)getuid());
        struct stat st;
        if (stat(sock_path, &st) == 0) {
            out_probe->dbus_session_available = true;
        }
    }

    static const char* const kPipeWireCandidates[] = {
        "libpipewire-0.3.so.0",
        "libpipewire-0.3.so",
    };
    for (size_t i = 0; i < sizeof(kPipeWireCandidates) / sizeof(kPipeWireCandidates[0]); ++i) {
        void* handle = dlopen(kPipeWireCandidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (handle != NULL) {
            void* sym_init = dlsym(handle, "pw_init");
            void* sym_stream = dlsym(handle, "pw_stream_new_simple");
            if (sym_init != NULL && sym_stream != NULL) {
                out_probe->pipewire_lib_available = true;
                snprintf(out_probe->pipewire_soname,
                         sizeof(out_probe->pipewire_soname),
                         "%s",
                         kPipeWireCandidates[i]);
                dlclose(handle);
                break;
            }
            dlclose(handle);
        }
    }
#endif
}

static bool valid_portal_ops(const LumePortalOps* ops)
{
    return ops != NULL &&
           ops->create_session != NULL &&
           ops->select_sources != NULL &&
           ops->start != NULL &&
           ops->open_pipewire_remote != NULL &&
           ops->connect_pipewire_stream != NULL;
}

LumeDirectStatus lume_portal_session_create(LumeDirectSession* direct_session,
                                            uint32_t tile_id,
                                            const LumePortalOps* ops,
                                            LumePortalSession** out_portal)
{
    if (direct_session == NULL || tile_id == 0u || !valid_portal_ops(ops) || out_portal == NULL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    *out_portal = NULL;

    LumePortalSession* p = (LumePortalSession*)calloc(1u, sizeof(*p));
    if (p == NULL) {
        return LUME_DIRECT_ERR_OOM;
    }
    p->direct = direct_session;
    p->tile_id = tile_id;
    p->ops = *ops;
    p->state = LUME_PORTAL_STATE_IDLE;
    p->pw_fd = -1;
    *out_portal = p;
    return LUME_DIRECT_OK;
}

static void portal_cleanup_resources(LumePortalSession* portal)
{
    if (portal->tile_attached) {
        (void)lume_direct_tile_detach(portal->direct, portal->tile_id);
        portal->tile_attached = false;
    }
    if (portal->ops.close_session != NULL) {
        if (portal->session_handle[0] != '\0' || portal->pw_fd >= 0) {
            portal->ops.close_session(portal->ops.ctx, portal->session_handle, portal->pw_fd);
        }
    } else if (portal->pw_fd >= 0) {
#ifndef _WIN32
        (void)close(portal->pw_fd);
#endif
    }
    portal->session_handle[0] = '\0';
    portal->pw_fd = -1;
}

void lume_portal_session_destroy(LumePortalSession* portal)
{
    if (portal == NULL) {
        return;
    }
    portal_cleanup_resources(portal);
    portal->state = LUME_PORTAL_STATE_CLOSED;
    free(portal);
}

LumeDirectStatus lume_portal_session_start_window(LumePortalSession* portal,
                                                  const char* parent_window,
                                                  uint32_t cursor_mode)
{
    if (portal == NULL || portal->state != LUME_PORTAL_STATE_IDLE) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    if (cursor_mode == 0u) {
        cursor_mode = LUME_PORTAL_CURSOR_MODE_EMBEDDED;
    }

    /* Step 1: org.freedesktop.portal.ScreenCast.CreateSession */
    memset(portal->session_handle, 0, sizeof(portal->session_handle));
    if (portal->ops.create_session(
            portal->ops.ctx, portal->session_handle, sizeof(portal->session_handle)) != 0 ||
        portal->session_handle[0] == '\0') {
        portal->state = LUME_PORTAL_STATE_ERROR;
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    portal->session_handle[LUME_PORTAL_MAX_HANDLE - 1u] = '\0';
    portal->state = LUME_PORTAL_STATE_SESSION_CREATED;

    /* Step 2: org.freedesktop.portal.ScreenCast.SelectSources(types = WINDOW, multiple = false) */
    if (portal->ops.select_sources(portal->ops.ctx,
                                   portal->session_handle,
                                   LUME_PORTAL_SOURCE_TYPE_WINDOW,
                                   cursor_mode,
                                   false) != 0) {
        portal_cleanup_resources(portal);
        portal->state = LUME_PORTAL_STATE_ERROR;
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    portal->state = LUME_PORTAL_STATE_SOURCES_SELECTED;

    /* Step 3: org.freedesktop.portal.ScreenCast.Start -> negotiated PipeWire stream info */
    memset(&portal->stream, 0, sizeof(portal->stream));
    if (portal->ops.start(portal->ops.ctx,
                          portal->session_handle,
                          parent_window != NULL ? parent_window : "",
                          &portal->stream) != 0 ||
        portal->stream.node_id == 0u ||
        portal->stream.width == 0u ||
        portal->stream.height == 0u ||
        !portal->stream.is_window) {
        portal_cleanup_resources(portal);
        portal->state = LUME_PORTAL_STATE_ERROR;
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    if (portal->stream.label[0] == '\0') {
        snprintf(portal->stream.label, sizeof(portal->stream.label), "Linux Window %u", portal->stream.node_id);
    }
    portal->stream.label[LUME_DIRECT_MAX_LABEL] = '\0';
    portal->state = LUME_PORTAL_STATE_STARTED;

    /* Step 4: org.freedesktop.portal.ScreenCast.OpenPipeWireRemote */
    int pw_fd = -1;
    if (portal->ops.open_pipewire_remote(portal->ops.ctx, portal->session_handle, &pw_fd) != 0 ||
        pw_fd < 0) {
        portal_cleanup_resources(portal);
        portal->state = LUME_PORTAL_STATE_ERROR;
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    portal->pw_fd = pw_fd;

    /* Step 5: Connect PipeWire stream & attach DMA-BUF zero-copy tile to LumeDirectSession */
    if (portal->ops.connect_pipewire_stream(portal->ops.ctx, portal->pw_fd, &portal->stream) != 0) {
        portal_cleanup_resources(portal);
        portal->state = LUME_PORTAL_STATE_ERROR;
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    LumeDirectTileConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tile_id = portal->tile_id;
    cfg.width = portal->stream.width;
    cfg.height = portal->stream.height;
    cfg.format = portal->stream.format ? portal->stream.format : LUME_FMT_BGRA8;
    cfg.handle_kind = LUME_HANDLE_DMABUF_FD;
    cfg.pool_capacity = LUME_FRAME_POOL_MAX_IN_FLIGHT;
    cfg.label = portal->stream.label;
    cfg.single_window = true;
    cfg.hooks = portal->ops.dmabuf_hooks;

    LumeDirectStatus st = lume_direct_tile_attach(portal->direct, &cfg);
    if (st != LUME_DIRECT_OK) {
        portal_cleanup_resources(portal);
        portal->state = LUME_PORTAL_STATE_ERROR;
        return st;
    }

    portal->tile_attached = true;
    portal->state = LUME_PORTAL_STATE_STREAMING;
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_portal_session_on_resize(LumePortalSession* portal,
                                               uint32_t new_width,
                                               uint32_t new_height,
                                               char* out_upsert_buf,
                                               size_t out_cap,
                                               size_t* out_len)
{
    if (portal == NULL || portal->state != LUME_PORTAL_STATE_STREAMING || !portal->tile_attached ||
        new_width == 0u || new_height == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    LumeDirectStatus st = lume_direct_tile_reconfigure(
        portal->direct, portal->tile_id, new_width, new_height, true);
    if (st != LUME_DIRECT_OK) {
        return st;
    }
    portal->stream.width = new_width;
    portal->stream.height = new_height;
    portal->resize_count += 1u;

    if (out_upsert_buf != NULL) {
        return lume_direct_format_tile_upsert_ndjson(
            portal->direct, portal->tile_id, true, out_upsert_buf, out_cap, out_len);
    }
    return LUME_DIRECT_OK;
}

LumeDirectStatus lume_portal_session_submit_dmabuf(LumePortalSession* portal,
                                                   int dmabuf_fd,
                                                   uint32_t width,
                                                   uint32_t height,
                                                   uint32_t stride0,
                                                   uint32_t offset0,
                                                   uint64_t modifier,
                                                   uint64_t capture_ts_us,
                                                   uint64_t* out_frame_seq)
{
    if (portal == NULL || portal->state != LUME_PORTAL_STATE_STREAMING || !portal->tile_attached ||
        dmabuf_fd < 0 || width == 0u || height == 0u || stride0 == 0u) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }

    if (width != portal->stream.width || height != portal->stream.height) {
        LumeDirectStatus rst = lume_portal_session_on_resize(portal, width, height, NULL, 0u, NULL);
        if (rst != LUME_DIRECT_OK) {
            return rst;
        }
    }

    LumeDirectFrameInput in;
    memset(&in, 0, sizeof(in));
    in.native_handle = (int64_t)dmabuf_fd;
    in.capture_ts_us = capture_ts_us;
    in.width = width;
    in.height = height;
    in.stride[0] = stride0;
    in.offset[0] = offset0;
    in.modifier = modifier;

    LumeDirectStatus st = lume_direct_submit_frame(portal->direct, portal->tile_id, &in, out_frame_seq);
    if (st == LUME_DIRECT_OK) {
        portal->frames_submitted += 1u;
    }
    return st;
}

LumeDirectStatus lume_portal_session_on_stream_closed(LumePortalSession* portal,
                                                      char* out_upsert_buf,
                                                      size_t out_cap,
                                                      size_t* out_len)
{
    if (portal == NULL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    if (portal->tile_attached) {
        size_t cached_len = 0u;
        LumeDirectStatus fmt = lume_direct_format_tile_upsert_ndjson(
            portal->direct,
            portal->tile_id,
            false,
            portal->cached_offline_upsert,
            sizeof(portal->cached_offline_upsert),
            &cached_len);
        if (fmt != LUME_DIRECT_OK) {
            if (out_upsert_buf != NULL && out_cap > 0u) {
                out_upsert_buf[0] = '\0';
            }
            if (out_len != NULL) {
                *out_len = 0u;
            }
            return fmt;
        }
        portal->cached_offline_len = cached_len;
        portal->has_cached_offline = true;
        if (out_upsert_buf != NULL) {
            if (out_cap <= cached_len) {
                if (out_cap > 0u) {
                    out_upsert_buf[0] = '\0';
                }
                if (out_len != NULL) {
                    *out_len = 0u;
                }
                return LUME_DIRECT_ERR_BUFFER_SMALL;
            }
            memcpy(out_upsert_buf, portal->cached_offline_upsert, cached_len + 1u);
        }
        if (out_len != NULL) {
            *out_len = cached_len;
        }
        portal_cleanup_resources(portal);
        portal->state = LUME_PORTAL_STATE_CLOSED;
        return LUME_DIRECT_OK;
    }
    if (portal->has_cached_offline) {
        if (out_upsert_buf != NULL) {
            if (out_cap <= portal->cached_offline_len) {
                if (out_cap > 0u) {
                    out_upsert_buf[0] = '\0';
                }
                if (out_len != NULL) {
                    *out_len = 0u;
                }
                return LUME_DIRECT_ERR_BUFFER_SMALL;
            }
            memcpy(out_upsert_buf, portal->cached_offline_upsert, portal->cached_offline_len + 1u);
        }
        if (out_len != NULL) {
            *out_len = portal->cached_offline_len;
        }
        portal_cleanup_resources(portal);
        portal->state = LUME_PORTAL_STATE_CLOSED;
        return LUME_DIRECT_OK;
    }

    if (out_upsert_buf != NULL && out_cap > 0u) {
        out_upsert_buf[0] = '\0';
    }
    if (out_len != NULL) {
        *out_len = 0u;
    }
    portal_cleanup_resources(portal);
    portal->state = LUME_PORTAL_STATE_CLOSED;
    return LUME_DIRECT_ERR_NOT_FOUND;
}

LumeDirectStatus lume_portal_session_get_stats(const LumePortalSession* portal,
                                               LumePortalStats* out_stats)
{
    if (portal == NULL || out_stats == NULL) {
        return LUME_DIRECT_ERR_INVALID_ARG;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    out_stats->state = portal->state;
    out_stats->tile_id = portal->tile_id;
    out_stats->node_id = portal->stream.node_id;
    out_stats->width = portal->stream.width;
    out_stats->height = portal->stream.height;
    out_stats->pw_fd = portal->pw_fd;
    out_stats->frames_submitted = portal->frames_submitted;
    out_stats->resize_count = portal->resize_count;
    return LUME_DIRECT_OK;
}

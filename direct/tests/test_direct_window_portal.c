/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_direct_portal_linux.h"
#include "lume_direct_window.h"

#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <unistd.h>
#endif

typedef struct MockDmabufTracker {
    _Atomic int retained;
    _Atomic int released;
} MockDmabufTracker;

static bool mock_dmabuf_retain(void* ctx, int64_t handle)
{
    MockDmabufTracker* t = (MockDmabufTracker*)ctx;
    if (handle < 0) {
        return false;
    }
    atomic_fetch_add(&t->retained, 1);
    return true;
}

static void mock_dmabuf_release(void* ctx, int64_t handle)
{
    (void)handle;
    MockDmabufTracker* t = (MockDmabufTracker*)ctx;
    atomic_fetch_add(&t->released, 1);
}

static LumeWindowDescriptor make_win(uint64_t id,
                                     uint32_t pid,
                                     const char* title,
                                     const char* app,
                                     int32_t x,
                                     int32_t y,
                                     uint32_t w,
                                     uint32_t h,
                                     uint32_t dpi,
                                     bool visible,
                                     bool minimized,
                                     bool cloaked,
                                     LumeWindowPlatform plat)
{
    LumeWindowDescriptor d;
    memset(&d, 0, sizeof(d));
    d.window_id = id;
    d.pid = pid;
    if (title != NULL) {
        snprintf(d.title, sizeof(d.title), "%s", title);
    }
    if (app != NULL) {
        snprintf(d.app_name, sizeof(d.app_name), "%s", app);
    }
    d.x = x;
    d.y = y;
    d.width = w;
    d.height = h;
    d.dpi = dpi;
    d.visible = visible;
    d.minimized = minimized;
    d.cloaked = cloaked;
    d.platform = plat;
    return d;
}

static void test_window_catalog_filter_select_and_dpi_mapping(void)
{
    LumeWindowDescriptor raw[8] = {
        /* 0: invalid zero id */
        make_win(0u, 100u, "Zero ID", "App", 0, 0, 800u, 600u, 96u, true, false, false, LUME_WIN_PLAT_WINDOWS),
        /* 1: invisible */
        make_win(10u, 101u, "Hidden", "App", 0, 0, 800u, 600u, 96u, false, false, false, LUME_WIN_PLAT_WINDOWS),
        /* 2: minimized */
        make_win(11u, 102u, "Minimized", "App", 0, 0, 800u, 600u, 96u, true, true, false, LUME_WIN_PLAT_WINDOWS),
        /* 3: DWM cloaked UWP window */
        make_win(12u, 103u, "Cloaked", "Settings", 0, 0, 800u, 600u, 96u, true, false, true, LUME_WIN_PLAT_WINDOWS),
        /* 4: zero dimensions */
        make_win(13u, 104u, "ZeroDim", "App", 0, 0, 0u, 600u, 96u, true, false, false, LUME_WIN_PLAT_MACOS),
        /* 5: whitespace-only title */
        make_win(14u, 105u, "   \t ", "SystemUI", 0, 0, 800u, 600u, 192u, true, false, false, LUME_WIN_PLAT_MACOS),
        /* 6: valid IDE window */
        make_win(101u, 2001u, "main.c - LumeIDE", "Code", 120, 80, 1600u, 1000u, 144u, true, false, false, LUME_WIN_PLAT_WINDOWS),
        /* 7: valid Browser window */
        make_win(202u, 3002u, "Docs", "Firefox", -1920, 0, 1920u, 1080u, 96u, true, false, false, LUME_WIN_PLAT_LINUX),
    };

    LumeWindowDescriptor filtered[8];
    size_t n = lume_window_filter_catalog(raw, 8u, filtered, 8u);
    assert(n == 2u);
    assert(filtered[0].window_id == 101u);
    assert(filtered[1].window_id == 202u);

    /* Selection rejects non-capturable window even by exact ID. */
    LumeWindowDescriptor picked;
    assert(lume_window_select_by_id(raw, 8u, 12u, &picked) == LUME_DIRECT_ERR_NOT_FOUND);
    assert(lume_window_select_by_id(raw, 8u, 101u, &picked) == LUME_DIRECT_OK);
    assert(picked.pid == 2001u);

    /* Case-insensitive title & app selection. */
    assert(lume_window_select_by_title(raw, 8u, "lumeide", &picked) == LUME_DIRECT_OK);
    assert(picked.window_id == 101u);
    assert(lume_window_select_by_title(raw, 8u, "DOCS", &picked) == LUME_DIRECT_OK);
    assert(picked.window_id == 202u);
    assert(lume_window_select_by_app(raw, 8u, "firefox", &picked) == LUME_DIRECT_OK);
    assert(picked.window_id == 202u);
    assert(lume_window_select_by_app(raw, 8u, "nonexistent", &picked) == LUME_DIRECT_ERR_NOT_FOUND);

    /* JSON catalog export includes only capturable windows. */
    char json_buf[2048];
    size_t json_len = 0u;
    assert(lume_window_format_catalog_json(raw, 8u, json_buf, sizeof(json_buf), &json_len) == LUME_DIRECT_OK);
    assert(json_len > 2u);
    assert(strstr(json_buf, "\"window_id\":101") != NULL);
    assert(strstr(json_buf, "\"window_id\":202") != NULL);
    assert(strstr(json_buf, "\"platform\":\"windows\"") != NULL);
    assert(strstr(json_buf, "\"platform\":\"linux\"") != NULL);
    assert(strstr(json_buf, "Cloaked") == NULL);
    assert(strstr(json_buf, "Minimized") == NULL);

    /* DPI-aware normalized coordinate mapping across negative multi-monitor coordinates. */
    int32_t sx = 0, sy = 0;
    assert(lume_window_map_normalized_input(&filtered[0], 0.0f, 0.0f, &sx, &sy) == LUME_DIRECT_OK);
    assert(sx == 120 && sy == 80);
    assert(lume_window_map_normalized_input(&filtered[0], 1.0f, 1.0f, &sx, &sy) == LUME_DIRECT_OK);
    assert(sx == 120 + 1599 && sy == 80 + 999);
    assert(lume_window_map_normalized_input(&filtered[1], 0.5f, 0.5f, &sx, &sy) == LUME_DIRECT_OK);
    assert(sx == -1920 + 960 && sy == 540);
    assert(lume_window_map_normalized_input(&filtered[0], NAN, 0.5f, &sx, &sy) == LUME_DIRECT_ERR_INVALID_ARG);
    printf("  [PASS] single-window catalog filter, selection, JSON, and DPI coordinate mapping\n");
}

static void test_window_lifecycle_state_machine(void)
{
    LumeDirectSession* session = NULL;
    assert(lume_direct_session_create(&session) == LUME_DIRECT_OK);

    MockDmabufTracker tracker = {0};
    LumeDirectSurfaceHooks hooks = {
        .ctx = &tracker,
        .retain_handle = mock_dmabuf_retain,
        .release_handle = mock_dmabuf_release,
    };

    LumeWindowDescriptor win = make_win(
        777u, 4242u, "Editor", "Code", 0, 0, 1280u, 720u, 144u, true, false, false, LUME_WIN_PLAT_WINDOWS);
    LumeDirectWindowTracker wt;
    assert(lume_direct_window_attach(
               &wt, session, 5u, &win, LUME_FMT_BGRA8, LUME_HANDLE_DXGI_SHARED, 3u, hooks) == LUME_DIRECT_OK);
    assert(wt.state == LUME_WIN_STATE_ACTIVE && wt.attached);

    /* Submit one frame, then resize -> drains stale pending frame and emits updated tile.upsert. */
    LumeDirectFrameInput frame = {
        .native_handle = 42,
        .capture_ts_us = 1000u,
        .width = 1280u,
        .height = 720u,
        .stride = {1280u * 4u, 0u},
        .offset = {0u, 0u},
        .modifier = 0u,
    };
    uint64_t seq = 0u;
    assert(lume_direct_submit_frame(session, 5u, &frame, &seq) == LUME_DIRECT_OK);
    assert(atomic_load(&tracker.retained) == 1 && atomic_load(&tracker.released) == 0);

    char upsert[512];
    size_t upsert_len = 0u;
    assert(lume_direct_window_on_resize(&wt, 1920u, 1080u, 192u, upsert, sizeof(upsert), &upsert_len) == LUME_DIRECT_OK);
    assert(wt.state == LUME_WIN_STATE_RESIZED && wt.resize_count == 1u && wt.dpi == 192u);
    assert(atomic_load(&tracker.released) == 1); /* Stale-resolution frame drained cleanly. */
    assert(strstr(upsert, "\"width\":1920") != NULL && strstr(upsert, "\"height\":1080") != NULL);
    assert(strstr(upsert, "\"online\":true") != NULL && strstr(upsert, "\"single_window\":true") != NULL);

    /* Minimize -> pauses tile so submissions return LUME_DIRECT_ERR_PAUSED. */
    assert(lume_direct_window_on_minimized(&wt, true) == LUME_DIRECT_OK);
    assert(wt.state == LUME_WIN_STATE_MINIMIZED && wt.minimize_count == 1u);
    frame.width = 1920u;
    frame.height = 1080u;
    frame.stride[0] = 1920u * 4u;
    assert(lume_direct_submit_frame(session, 5u, &frame, &seq) == LUME_DIRECT_ERR_PAUSED);

    /* Restore -> active again and accepts frames. */
    assert(lume_direct_window_on_minimized(&wt, false) == LUME_DIRECT_OK);
    assert(wt.state == LUME_WIN_STATE_ACTIVE);
    assert(lume_direct_submit_frame(session, 5u, &frame, &seq) == LUME_DIRECT_OK);

    /* Close -> emits single_window:true, online:false NDJSON and detaches tile with 1:1 release. */
    assert(lume_direct_window_on_close(&wt, upsert, sizeof(upsert), &upsert_len) == LUME_DIRECT_OK);
    assert(wt.state == LUME_WIN_STATE_CLOSED && !wt.attached);
    assert(strstr(upsert, "\"single_window\":true") != NULL);
    assert(strstr(upsert, "\"online\":false") != NULL);
    assert(atomic_load(&tracker.retained) == atomic_load(&tracker.released));

    /* Post-close idempotence & detached tile check. */
    assert(lume_direct_submit_frame(session, 5u, &frame, &seq) == LUME_DIRECT_ERR_NOT_FOUND);
    assert(lume_direct_window_on_close(&wt, upsert, sizeof(upsert), &upsert_len) == LUME_DIRECT_OK);
    assert(strstr(upsert, "\"online\":false") != NULL);

    lume_direct_session_destroy(session);
    printf("  [PASS] single-window lifecycle ACTIVE -> RESIZED -> MINIMIZED -> ACTIVE -> CLOSED\n");
}

typedef struct MockPortalEnv {
    int fail_step; /* 0 = none, 1..5 = fail at step */
    int create_calls;
    int select_calls;
    int start_calls;
    int open_pw_calls;
    int connect_calls;
    int close_calls;
    uint32_t observed_source_types;
    bool observed_multiple;
    bool return_non_window;
    MockDmabufTracker dmabuf;
} MockPortalEnv;

static int mock_create_session(void* ctx, char* out_handle, size_t cap)
{
    MockPortalEnv* env = (MockPortalEnv*)ctx;
    env->create_calls++;
    if (env->fail_step == 1) {
        return -1;
    }
    snprintf(out_handle, cap, "/org/freedesktop/portal/desktop/session/1_42/lume_win");
    return 0;
}

static int mock_select_sources(void* ctx,
                               const char* session_handle,
                               uint32_t source_types,
                               uint32_t cursor_mode,
                               bool multiple)
{
    MockPortalEnv* env = (MockPortalEnv*)ctx;
    (void)cursor_mode;
    assert(session_handle != NULL && session_handle[0] != '\0');
    env->select_calls++;
    env->observed_source_types = source_types;
    env->observed_multiple = multiple;
    return (env->fail_step == 2) ? -1 : 0;
}

static int mock_start(void* ctx,
                      const char* session_handle,
                      const char* parent_window,
                      LumePortalStreamInfo* out_stream)
{
    MockPortalEnv* env = (MockPortalEnv*)ctx;
    (void)session_handle;
    (void)parent_window;
    env->start_calls++;
    if (env->fail_step == 3) {
        return -1;
    }
    out_stream->node_id = 77u;
    out_stream->width = 1600u;
    out_stream->height = 900u;
    out_stream->format = LUME_FMT_BGRA8;
    out_stream->modifier = 0x0100000000000001ull;
    out_stream->is_window = !env->return_non_window;
    snprintf(out_stream->label, sizeof(out_stream->label), "Wayland Terminal");
    return 0;
}

static int mock_open_pw(void* ctx, const char* session_handle, int* out_pw_fd)
{
    MockPortalEnv* env = (MockPortalEnv*)ctx;
    (void)session_handle;
    env->open_pw_calls++;
    if (env->fail_step == 4) {
        return -1;
    }
    *out_pw_fd = 19;
    return 0;
}

static int mock_connect_pw(void* ctx, int pw_fd, const LumePortalStreamInfo* stream)
{
    MockPortalEnv* env = (MockPortalEnv*)ctx;
    assert(pw_fd == 19 && stream->node_id == 77u);
    env->connect_calls++;
    return (env->fail_step == 5) ? -1 : 0;
}

static void mock_close_session(void* ctx, const char* session_handle, int pw_fd)
{
    MockPortalEnv* env = (MockPortalEnv*)ctx;
    (void)session_handle;
    (void)pw_fd;
    env->close_calls++;
}

static void test_linux_portal_pipewire_dmabuf_lifecycle(void)
{
    LumePortalRuntimeProbe probe;
    lume_portal_probe_runtime(&probe);
    /* Runtime probe must never crash on macOS or headless Linux. */
    (void)probe.pipewire_lib_available;

    LumeDirectSession* session = NULL;
    assert(lume_direct_session_create(&session) == LUME_DIRECT_OK);

    /* 1. Failure rollback at every ScreenCast negotiation step (1..5) + non-window rejection. */
    for (int step = 1; step <= 5; ++step) {
        MockPortalEnv env;
        memset(&env, 0, sizeof(env));
        env.fail_step = step;
        LumePortalOps ops = {
            .ctx = &env,
            .create_session = mock_create_session,
            .select_sources = mock_select_sources,
            .start = mock_start,
            .open_pipewire_remote = mock_open_pw,
            .connect_pipewire_stream = mock_connect_pw,
            .close_session = mock_close_session,
            .dmabuf_hooks = {&env.dmabuf, mock_dmabuf_retain, mock_dmabuf_release},
        };
        LumePortalSession* portal = NULL;
        assert(lume_portal_session_create(session, 2u, &ops, &portal) == LUME_DIRECT_OK);
        assert(lume_portal_session_start_window(portal, "", LUME_PORTAL_CURSOR_MODE_EMBEDDED) != LUME_DIRECT_OK);
        LumePortalStats st;
        assert(lume_portal_session_get_stats(portal, &st) == LUME_DIRECT_OK);
        assert(st.state == LUME_PORTAL_STATE_ERROR && st.pw_fd == -1);
        if (step >= 2) {
            assert(env.close_calls == 1);
        }
        lume_portal_session_destroy(portal);
    }

    /* 2. Full ScreenCast WINDOW negotiation + zero-copy DMA-BUF + resize + stream close. */
    MockPortalEnv env;
    memset(&env, 0, sizeof(env));
    LumePortalOps ops = {
        .ctx = &env,
        .create_session = mock_create_session,
        .select_sources = mock_select_sources,
        .start = mock_start,
        .open_pipewire_remote = mock_open_pw,
        .connect_pipewire_stream = mock_connect_pw,
        .close_session = mock_close_session,
        .dmabuf_hooks = {&env.dmabuf, mock_dmabuf_retain, mock_dmabuf_release},
    };
    LumePortalSession* portal = NULL;
    assert(lume_portal_session_create(session, 4u, &ops, &portal) == LUME_DIRECT_OK);
    assert(lume_portal_session_start_window(portal, "wayland:parent", LUME_PORTAL_CURSOR_MODE_EMBEDDED) == LUME_DIRECT_OK);
    assert(env.create_calls == 1 && env.select_calls == 1 && env.start_calls == 1 &&
           env.open_pw_calls == 1 && env.connect_calls == 1);
    assert(env.observed_source_types == LUME_PORTAL_SOURCE_TYPE_WINDOW);
    assert(env.observed_multiple == false);

    /* Submit DMA-BUF frame 1 -> consume -> verify Contract 1 descriptor fields -> release. */
    uint64_t seq = 0u;
    assert(lume_portal_session_submit_dmabuf(
               portal, 31, 1600u, 900u, 1600u * 4u, 0u, 0x0100000000000001ull, 50000u, &seq) == LUME_DIRECT_OK);
    assert(seq == 1u);
    assert(atomic_load(&env.dmabuf.retained) == 1 && atomic_load(&env.dmabuf.released) == 0);

    LumeFrameDescriptor desc;
    LumeFrameToken tok = LUME_FRAME_TOKEN_INVALID;
    assert(lume_direct_consume_latest(session, 4u, &desc, &tok) == LUME_DIRECT_OK);
    assert(desc.handle_kind == LUME_HANDLE_DMABUF_FD);
    assert(desc.native_handle == 31);
    assert(desc.width == 1600u && desc.height == 900u);
    assert(desc.modifier == 0x0100000000000001ull);
    assert(lume_direct_release_frame(session, 4u, tok) == LUME_DIRECT_OK);
    assert(atomic_load(&env.dmabuf.released) == 1);

    /* Submit DMA-BUF frame 2, then resize via frame 3 -> drains frame 2 and updates dimensions. */
    assert(lume_portal_session_submit_dmabuf(
               portal, 32, 1600u, 900u, 1600u * 4u, 0u, 0ull, 66667u, &seq) == LUME_DIRECT_OK);
    assert(lume_portal_session_submit_dmabuf(
               portal, 33, 1920u, 1200u, 1920u * 4u, 0u, 0ull, 83333u, &seq) == LUME_DIRECT_OK);
    assert(atomic_load(&env.dmabuf.retained) == 3);
    assert(atomic_load(&env.dmabuf.released) == 2); /* frame 2 drained on resize! */

    LumePortalStats st;
    assert(lume_portal_session_get_stats(portal, &st) == LUME_DIRECT_OK);
    assert(st.state == LUME_PORTAL_STATE_STREAMING && st.resize_count == 1u &&
           st.width == 1920u && st.height == 1200u && st.frames_submitted == 3u);

    /* Stream close -> emits single_window:true, online:false NDJSON and retires pending DMA-BUF 1:1. */
    char upsert[512];
    size_t n = 0u;
    assert(lume_portal_session_on_stream_closed(portal, upsert, sizeof(upsert), &n) == LUME_DIRECT_OK);
    assert(strstr(upsert, "\"tile_id\":4") != NULL);
    assert(strstr(upsert, "\"width\":1920") != NULL && strstr(upsert, "\"height\":1200") != NULL);
    assert(strstr(upsert, "\"single_window\":true") != NULL);
    assert(strstr(upsert, "\"online\":false") != NULL);
    assert(env.close_calls == 1);
    assert(atomic_load(&env.dmabuf.retained) == atomic_load(&env.dmabuf.released));

    lume_portal_session_destroy(portal);

#ifndef _WIN32
    /* 3. Verify default POSIX DMA-BUF close hook closes real transferred FDs cleanly. */
    int pipe_fds[2] = {-1, -1};
    assert(pipe(pipe_fds) == 0);
    LumeDirectTileConfig fd_cfg = {
        .tile_id = 6u,
        .width = 640u,
        .height = 480u,
        .format = LUME_FMT_BGRA8,
        .handle_kind = LUME_HANDLE_DMABUF_FD,
        .pool_capacity = 2u,
        .label = "RealFD Tile",
        .single_window = true,
        .hooks = lume_direct_dmabuf_close_hooks(),
    };
    assert(lume_direct_tile_attach(session, &fd_cfg) == LUME_DIRECT_OK);
    LumeDirectFrameInput fd_in = {
        .native_handle = (int64_t)pipe_fds[0],
        .capture_ts_us = 12345u,
        .width = 640u,
        .height = 480u,
        .stride = {640u * 4u, 0u},
        .offset = {0u, 0u},
        .modifier = 0u,
    };
    assert(lume_direct_submit_frame(session, 6u, &fd_in, &seq) == LUME_DIRECT_OK);
    assert(lume_direct_tile_detach(session, 6u) == LUME_DIRECT_OK);
    /* pipe_fds[0] was closed by release_cb; closing again must return -1 (EBADF). */
    assert(close(pipe_fds[0]) == -1);
    assert(close(pipe_fds[1]) == 0);
#endif

    lume_direct_session_destroy(session);
    printf("  [PASS] Linux xdg-desktop-portal ScreenCast + PipeWire DMA-BUF zero-copy lifecycle\n");
}

static bool is_valid_utf8(const char* s)
{
    const unsigned char* p = (const unsigned char*)s;
    while (*p != '\0') {
        if ((*p & 0x80u) == 0u) {
            p += 1;
        } else if ((*p & 0xE0u) == 0xC0u) {
            if ((p[1] & 0xC0u) != 0x80u) return false;
            p += 2;
        } else if ((*p & 0xF0u) == 0xE0u) {
            if ((p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u) return false;
            p += 3;
        } else if ((*p & 0xF8u) == 0xF0u) {
            if ((p[1] & 0xC0u) != 0x80u || (p[2] & 0xC0u) != 0x80u || (p[3] & 0xC0u) != 0x80u) {
                return false;
            }
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static void test_multibyte_utf8_window_label_truncation(void)
{
    LumeDirectSession* session = NULL;
    assert(lume_direct_session_create(&session) == LUME_DIRECT_OK);

    /* Construct an overlong Chinese + Emoji title (> 128 UTF-8 bytes) so naive truncation would split UTF-8. */
    char long_utf8_title[256];
    long_utf8_title[0] = '\0';
    for (int i = 0; i < 16; ++i) {
        strncat(long_utf8_title, "\xE6\xB5\x8B\xE8\xAF\x95\xF0\x9F\x9A\x80",
                sizeof(long_utf8_title) - strlen(long_utf8_title) - 1u);
    }
    assert(strlen(long_utf8_title) > LUME_DIRECT_MAX_LABEL);

    LumeWindowDescriptor win = make_win(
        888u, 5151u, long_utf8_title, "Lume\xE7\xAA\x97\xE5\x8F\xA3",
        0, 0, 1280u, 720u, 144u, true, false, false, LUME_WIN_PLAT_LINUX);
    LumeDirectSurfaceHooks no_hooks = {0};
    LumeDirectWindowTracker wt;
    assert(lume_direct_window_attach(
               &wt, session, 9u, &win, LUME_FMT_BGRA8, LUME_HANDLE_DMABUF_FD, 2u, no_hooks) == LUME_DIRECT_OK);
    assert(strlen(wt.label) <= LUME_DIRECT_MAX_LABEL);
    assert(strlen(wt.label) > 0u);
    assert(is_valid_utf8(wt.label));

    char upsert[1024];
    size_t upsert_len = 0u;
    assert(lume_direct_window_on_close(&wt, upsert, sizeof(upsert), &upsert_len) == LUME_DIRECT_OK);
    assert(is_valid_utf8(upsert));
    assert(strstr(upsert, "\"online\":false") != NULL);

    lume_direct_session_destroy(session);
    printf("  [PASS] multibyte UTF-8 window label boundary truncation (Chinese + Emoji)\n");
}

#ifndef _WIN32
typedef struct RealFdPortalEnv {
    int pw_fd;
    int fail_connect;
} RealFdPortalEnv;

static int realfd_create_session(void* ctx, char* out_handle, size_t cap)
{
    (void)ctx;
    snprintf(out_handle, cap, "/org/freedesktop/portal/desktop/session/realfd");
    return 0;
}

static int realfd_select_sources(void* ctx, const char* h, uint32_t st, uint32_t cm, bool m)
{
    (void)ctx; (void)h; (void)st; (void)cm; (void)m;
    return 0;
}

static int realfd_start(void* ctx, const char* h, const char* pw, LumePortalStreamInfo* out_stream)
{
    (void)ctx; (void)h; (void)pw;
    out_stream->node_id = 91u;
    out_stream->width = 800u;
    out_stream->height = 600u;
    out_stream->format = LUME_FMT_BGRA8;
    out_stream->is_window = true;
    snprintf(out_stream->label, sizeof(out_stream->label), "NullCloseSessionWindow");
    return 0;
}

static int realfd_open_pw(void* ctx, const char* h, int* out_pw_fd)
{
    RealFdPortalEnv* e = (RealFdPortalEnv*)ctx;
    (void)h;
    *out_pw_fd = e->pw_fd;
    return 0;
}

static int realfd_connect_pw(void* ctx, int pw_fd, const LumePortalStreamInfo* s)
{
    RealFdPortalEnv* e = (RealFdPortalEnv*)ctx;
    (void)pw_fd; (void)s;
    return e->fail_connect ? -1 : 0;
}
#endif

static void test_linux_portal_stream_closed_idempotence_and_fd_fallback(void)
{
    LumeDirectSession* session = NULL;
    assert(lume_direct_session_create(&session) == LUME_DIRECT_OK);

    /* 1. on_stream_closed on never-attached IDLE portal returns NOT_FOUND and NUL-terminates buffer. */
    MockPortalEnv idle_env;
    memset(&idle_env, 0, sizeof(idle_env));
    LumePortalOps idle_ops = {
        .ctx = &idle_env,
        .create_session = mock_create_session,
        .select_sources = mock_select_sources,
        .start = mock_start,
        .open_pipewire_remote = mock_open_pw,
        .connect_pipewire_stream = mock_connect_pw,
        .close_session = mock_close_session,
        .dmabuf_hooks = {&idle_env.dmabuf, mock_dmabuf_retain, mock_dmabuf_release},
    };
    LumePortalSession* idle_portal = NULL;
    assert(lume_portal_session_create(session, 11u, &idle_ops, &idle_portal) == LUME_DIRECT_OK);
    char dirty_buf[128];
    memset(dirty_buf, 'X', sizeof(dirty_buf));
    size_t out_len = 999u;
    assert(lume_portal_session_on_stream_closed(idle_portal, dirty_buf, sizeof(dirty_buf), &out_len) ==
           LUME_DIRECT_ERR_NOT_FOUND);
    assert(dirty_buf[0] == '\0' && out_len == 0u);
    lume_portal_session_destroy(idle_portal);

    /* 2. Repeated on_stream_closed on active portal is idempotent and returns cached offline upsert. */
    MockPortalEnv env;
    memset(&env, 0, sizeof(env));
    LumePortalOps ops = {
        .ctx = &env,
        .create_session = mock_create_session,
        .select_sources = mock_select_sources,
        .start = mock_start,
        .open_pipewire_remote = mock_open_pw,
        .connect_pipewire_stream = mock_connect_pw,
        .close_session = mock_close_session,
        .dmabuf_hooks = {&env.dmabuf, mock_dmabuf_retain, mock_dmabuf_release},
    };
    LumePortalSession* portal = NULL;
    assert(lume_portal_session_create(session, 12u, &ops, &portal) == LUME_DIRECT_OK);
    assert(lume_portal_session_start_window(portal, "", LUME_PORTAL_CURSOR_MODE_EMBEDDED) == LUME_DIRECT_OK);
    char first_upsert[512];
    char second_upsert[512];
    size_t first_len = 0u, second_len = 0u;
    assert(lume_portal_session_on_stream_closed(portal, first_upsert, sizeof(first_upsert), &first_len) ==
           LUME_DIRECT_OK);
    assert(lume_portal_session_on_stream_closed(portal, second_upsert, sizeof(second_upsert), &second_len) ==
           LUME_DIRECT_OK);
    assert(first_len > 0u && first_len == second_len && strcmp(first_upsert, second_upsert) == 0);
    assert(strstr(second_upsert, "\"online\":false") != NULL && strstr(second_upsert, "\"tile_id\":12") != NULL);
    lume_portal_session_destroy(portal);

#ifndef _WIN32
    /* 3. When ops.close_session == NULL, portal cleanup still closes pw_fd via POSIX close() (no FD leak). */
    int pw_pipe[2] = {-1, -1};
    assert(pipe(pw_pipe) == 0);
    RealFdPortalEnv rfe = {.pw_fd = pw_pipe[0], .fail_connect = 1};
    LumePortalOps null_close_ops = {
        .ctx = &rfe,
        .create_session = realfd_create_session,
        .select_sources = realfd_select_sources,
        .start = realfd_start,
        .open_pipewire_remote = realfd_open_pw,
        .connect_pipewire_stream = realfd_connect_pw,
        .close_session = NULL,
        .dmabuf_hooks = {0},
    };
    LumePortalSession* fd_portal = NULL;
    assert(lume_portal_session_create(session, 13u, &null_close_ops, &fd_portal) == LUME_DIRECT_OK);
    assert(lume_portal_session_start_window(fd_portal, "", LUME_PORTAL_CURSOR_MODE_EMBEDDED) != LUME_DIRECT_OK);
    /* pw_pipe[0] MUST have been closed by fallback close() during rollback cleanup. */
    assert(close(pw_pipe[0]) == -1);
    assert(close(pw_pipe[1]) == 0);
    lume_portal_session_destroy(fd_portal);
#endif

    lume_direct_session_destroy(session);
    printf("  [PASS] Linux portal on_stream_closed idempotence/NOT_FOUND & pw_fd fallback close\n");
}

int main(void)
{
    test_window_catalog_filter_select_and_dpi_mapping();
    test_window_lifecycle_state_machine();
    test_multibyte_utf8_window_label_truncation();
    test_linux_portal_pipewire_dmabuf_lifecycle();
    test_linux_portal_stream_closed_idempotence_and_fd_fallback();
    printf("[direct] ALL single-window & Linux portal/PipeWire tests passed.\n");
    return 0;
}

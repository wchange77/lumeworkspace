/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_BOX_ANDROID_H
#define LUME_BOX_ANDROID_H

#include <stddef.h>
#include <stdint.h>
#include "lume_frame_ingress.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ANativeWindow ANativeWindow;
typedef uint64_t LumeBoxHandle;

enum {
    LUME_BOX_ABI_VERSION = 1,
    LUME_BOX_OK = 0,
    LUME_BOX_SKIPPED = 1,
    LUME_BOX_INVALID_HANDLE = -1,
    LUME_BOX_INVALID_ARGUMENT = -2,
    LUME_BOX_BUSY = -3,
    LUME_BOX_HUB_ERROR = -4,
    LUME_BOX_POSE_ERROR = -5,
    LUME_BOX_RENDER_ERROR = -6,
    LUME_BOX_FRAME_SOURCE_ERROR = -7,
    LUME_BOX_UNSUPPORTED = -8,
    LUME_BOX_PANIC = -9          /* The runtime caught an unwinding Rust panic. */
};

typedef struct LumeBoxBytes {
    const uint8_t* data;
    size_t len;
} LumeBoxBytes;

/* Fills a 64-byte Ed25519 signature. The callback is used only during create. */
typedef int32_t (*LumeBoxSign)(void* ctx, const uint8_t* message, size_t len, uint8_t* signature);
typedef struct LumeBoxConfig {
    uint32_t abi_version;
    uint32_t imu_rate_hz;
    LumeBoxBytes profile_path;
    LumeBoxBytes hub_path;       /* Use a zero length for standalone mode. */
    LumeBoxBytes hub_device_id;  /* Required for a Hub connection. */
    void* sign_context;
    LumeBoxSign sign;
} LumeBoxConfig;

typedef struct LumeBoxImuSample {
    float gyro_rad_s[3];         /* Angular velocity in head coordinates. */
    float accel_m_s2[3];         /* Proper acceleration, +Y at rest when level. */
    uint64_t timestamp_ns;
} LumeBoxImuSample;

enum { LUME_BOX_LAYOUT_THEATER_ARC = 0, LUME_BOX_LAYOUT_DUAL_ROW = 1 };
typedef struct LumeBoxWorkspace {
    uint32_t layout;
    float distance_m;            /* 0.25 to 16. */
    float scale;                 /* 0.25 to 3. */
    float snap_rad;              /* 0 to 0.25. */
    uint64_t dwell_ns;           /* 0 to 2 seconds. */
} LumeBoxWorkspace;

typedef struct LumeBoxFrameSource {
    LumeFramePool* pool;
    LumePoolStatus (*consume_latest)(LumeFramePool*, LumeFrameDescriptor*, LumeFrameToken*);
    LumePoolStatus (*release_frame)(LumeFramePool*, LumeFrameToken);
} LumeBoxFrameSource;

typedef struct LumeBoxStats {
    uint64_t frames_submitted;
    uint64_t sensor_to_scanout_ns;  /* Estimate using the scheduled scanout midpoint. */
    uint64_t late_latch_delta_ns;   /* Sample age at the last submitted tick. */
    uint64_t released_tokens;
    uint64_t release_errors;
    uint32_t active_tiles;
    uint32_t reserved;
} LumeBoxStats;

typedef struct LumeBoxPresentationStats {
    uint64_t frames_submitted;  /* Scene draws accepted by the backend. */
    uint64_t present_requests;  /* Final present requests accepted by the driver. */
    uint64_t frames_skipped;    /* Display opportunities without an accepted present. */
} LumeBoxPresentationStats;

typedef struct LumeBoxVertex {
    float position[3];
    float uv[2];
} LumeBoxVertex;

typedef struct LumeBoxEyeView {
    uint32_t viewport[4];
    float clip_from_eye[4][4];   /* Column-major. */
    float eye_from_world[4][4];
} LumeBoxEyeView;

typedef struct LumeBoxTileDraw {
    uint32_t tile_id;
    uint32_t flags;
    uint64_t image;                  /* 0 when there is no fresh frame. */
    const LumeFrameDescriptor* frame; /* Borrowed. The runtime retires it. */
    const LumeBoxVertex* vertices;
    uint32_t vertex_count;
    const uint16_t* indices;
    uint32_t index_count;
} LumeBoxTileDraw;

typedef struct LumeBoxDraw {
    uint64_t vsync_ns;
    uint64_t scanout_midpoint_ns;
    const LumeBoxEyeView* eyes;
    uint32_t eye_count;
    const LumeBoxTileDraw* tiles;
    uint32_t tile_count;
} LumeBoxDraw;

enum { LUME_BOX_SAMPLE_RGBA = 0, LUME_BOX_SAMPLE_YCBCR = 1 };
enum { LUME_BOX_TILE_FOCUSED = 1, LUME_BOX_TILE_HEAD_LOCKED = 2 };

typedef struct LumeBoxTilePush {
    float clip_from_world[4][4]; /* clip_from_eye * eye_from_world, column-major */
    float style[4];             /* style[0] is 1 for focus, otherwise 0 */
} LumeBoxTilePush;

typedef struct LumeBoxWarpVertex {
    float display_ndc[2];
    float optical_uv[2];
} LumeBoxWarpVertex;

typedef struct LumeBoxWarpPush {
    float render_clip_from_final_ndc[4][4];
    float source_rect[4];      /* Packed-image UV origin and extent. */
} LumeBoxWarpPush;

typedef struct LumeBoxWarpEye {
    uint32_t viewport[4];
    const LumeBoxWarpVertex* vertices;
    uint32_t vertex_count;
    const uint16_t* indices;
    uint32_t index_count;
    LumeBoxWarpPush push;
} LumeBoxWarpEye;

typedef struct LumeBoxWarpDraw {
    uint64_t source_vsync_ns;
    uint64_t display_vsync_ns;
    const LumeBoxWarpEye* eyes;
    uint32_t eye_count;
} LumeBoxWarpDraw;

typedef int32_t (*LumeBoxPresentWarp)(void*, const LumeBoxWarpDraw*);

/* The host owns Vulkan dispatch, surfaces, its renderer, and this context.
 * Arrays and descriptors are borrowed only during the callback.
 * Return 0 for successful import/submit/set_window. Image and fence IDs must
 * be nonzero on success. There is no ownership transfer on error.
 * An import keeps its own native allocation reference. Synchronize each
 * producer handoff at submit, including when the image is already cached.
 * wait_idle must quiesce all GPU reads and presentation work before returning.
 * On Android set_window creates a surface from the retained window. A null
 * window destroys that surface and swapchain after wait_idle.
 */
typedef struct LumeBoxGpu {
    void* context;
    uint64_t (*allocation_id)(void*, const LumeFrameDescriptor*); /* Optional. 0 disables reuse. */
    int32_t (*import_image)(void*, const LumeFrameDescriptor*, uint32_t sampling, uint64_t* image);
    void (*destroy_image)(void*, uint64_t image);
    int32_t (*submit)(void*, const LumeBoxDraw*, uint64_t* fence);
    int32_t (*fence_status)(void*, uint64_t fence); /* 0 pending, 1 complete, negative on error. */
    void (*destroy_fence)(void*, uint64_t fence);
    void (*wait_idle)(void*);
    int32_t (*set_window)(void*, ANativeWindow*);   /* Required for Android native Vulkan. */
} LumeBoxGpu;

/* Call on the creating render thread. Callbacks must return normally without
 * re-entering the runtime. After LUME_BOX_PANIC on a live handle, destroy it.
 * Use a copied numeric handle and copied samples in JNI.
 */
int32_t lume_box_create(const LumeBoxConfig*, const LumeBoxGpu*, LumeBoxHandle* out);
/* UTF-8 GlassesProfile JSON, 1 to 4096 bytes. Set config.profile_path.len to zero. */
int32_t lume_box_create_json(const LumeBoxConfig*, LumeBoxBytes json, const LumeBoxGpu*, LumeBoxHandle* out);
/* Raw 32-byte Ed25519 seed and public key. Only the public key goes to the owner socket. */
int32_t lume_box_scene_public_key(LumeBoxBytes seed, uint8_t out[32]);
/* Authenticates both scene sockets. Two empty buffers detach and return to standalone mode. */
int32_t lume_box_attach_hub(LumeBoxHandle, LumeBoxBytes socket_path, LumeBoxBytes seed);
/* Drains one disconnect seen for a registered source. SKIPPED means the list is empty. */
int32_t lume_box_take_offline_tile(LumeBoxHandle, uint32_t* tile_id);
/* Consumes the handle even if detaching the window or returning a token fails. */
int32_t lume_box_destroy(LumeBoxHandle);
int32_t lume_box_push_imu(LumeBoxHandle, LumeBoxImuSample);
/* A null source unregisters it. Keep a pool alive until it is unregistered
 * or the runtime is destroyed. A token return failure during unregister or
 * replacement still removes the old source and leaves the replacement
 * unregistered. Invalid arguments leave an existing source registered.
 */
int32_t lume_box_set_frame_source(LumeBoxHandle, uint32_t tile_id, const LumeBoxFrameSource*);
int32_t lume_box_set_local_tile(LumeBoxHandle, uint32_t tile_id, uint32_t width,
                                uint32_t height, uint32_t online);
/* Standalone only. Removes the tile and unregisters its frame source. */
int32_t lume_box_remove_local_tile(LumeBoxHandle, uint32_t tile_id);
int32_t lume_box_configure_workspace(LumeBoxHandle, LumeBoxWorkspace);
int32_t lume_box_recenter_workspace(LumeBoxHandle);
int32_t lume_box_set_tile_anchor(LumeBoxHandle, uint32_t tile_id, uint32_t head_locked);
/* Obtain the window through the platform's native Surface bridge. */
int32_t lume_box_attach_window(LumeBoxHandle, ANativeWindow*);
int32_t lume_box_detach_window(LumeBoxHandle);
int32_t lume_box_step(LumeBoxHandle, uint64_t now_ns, uint64_t display_vsync_ns);
/* Optional final pass. The callback borrows the draw data and samples the
 * completed world/head layers identified by source_vsync_ns. It returns 0 on
 * success. The host retains those images through the final GPU read fence.
 */
int32_t lume_box_present_warp(LumeBoxHandle, uint64_t display_vsync_ns, LumeBoxPresentWarp, void*);
/* The callback may also return LUME_BOX_SKIPPED if no present request was accepted. */
int32_t lume_box_try_present_warp(LumeBoxHandle, uint64_t display_vsync_ns, LumeBoxPresentWarp, void*);
/* Use once if a display tick ends before present_warp. Returns LUME_BOX_SKIPPED. */
int32_t lume_box_skip_present(LumeBoxHandle);
int32_t lume_box_get_presentation_stats(LumeBoxHandle, LumeBoxPresentationStats* out);
int32_t lume_box_gaze_button(LumeBoxHandle, uint32_t code, uint32_t down);
int32_t lume_box_get_stats(LumeBoxHandle, LumeBoxStats* out);

#ifdef __cplusplus
}
#endif
#endif

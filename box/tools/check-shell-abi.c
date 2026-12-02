// SPDX-License-Identifier: GPL-3.0-only
#include "lume_box_android.h"

#define LAYOUT(type, bytes, alignment) \
    _Static_assert(sizeof(type) == bytes, #type " size"); \
    _Static_assert(_Alignof(type) == alignment, #type " alignment")
#define FIELD(type, field, offset) \
    _Static_assert(offsetof(type, field) == offset, #type "." #field)

LAYOUT(LumeFrameDescriptor, 96, 8);
_Static_assert(LUME_HANDLE_AHARDWAREBUFFER == 5, "AHardwareBuffer handle kind");
LAYOUT(LumeBoxBytes, 16, 8);
FIELD(LumeBoxBytes, data, 0);
FIELD(LumeBoxBytes, len, 8);
LAYOUT(LumeBoxConfig, 72, 8);
FIELD(LumeBoxConfig, abi_version, 0);
FIELD(LumeBoxConfig, imu_rate_hz, 4);
FIELD(LumeBoxConfig, profile_path, 8);
FIELD(LumeBoxConfig, hub_path, 24);
FIELD(LumeBoxConfig, hub_device_id, 40);
FIELD(LumeBoxConfig, sign_context, 56);
FIELD(LumeBoxConfig, sign, 64);
LAYOUT(LumeBoxImuSample, 32, 8);
FIELD(LumeBoxImuSample, gyro_rad_s, 0);
FIELD(LumeBoxImuSample, accel_m_s2, 12);
FIELD(LumeBoxImuSample, timestamp_ns, 24);
LAYOUT(LumeBoxWorkspace, 24, 8);
FIELD(LumeBoxWorkspace, layout, 0);
FIELD(LumeBoxWorkspace, distance_m, 4);
FIELD(LumeBoxWorkspace, scale, 8);
FIELD(LumeBoxWorkspace, snap_rad, 12);
FIELD(LumeBoxWorkspace, dwell_ns, 16);
LAYOUT(LumeBoxFrameSource, 24, 8);
FIELD(LumeBoxFrameSource, pool, 0);
FIELD(LumeBoxFrameSource, consume_latest, 8);
FIELD(LumeBoxFrameSource, release_frame, 16);
LAYOUT(LumeBoxStats, 48, 8);
FIELD(LumeBoxStats, frames_submitted, 0);
FIELD(LumeBoxStats, sensor_to_scanout_ns, 8);
FIELD(LumeBoxStats, late_latch_delta_ns, 16);
FIELD(LumeBoxStats, released_tokens, 24);
FIELD(LumeBoxStats, release_errors, 32);
FIELD(LumeBoxStats, active_tiles, 40);
FIELD(LumeBoxStats, reserved, 44);
LAYOUT(LumeBoxVertex, 20, 4);
FIELD(LumeBoxVertex, position, 0);
FIELD(LumeBoxVertex, uv, 12);
LAYOUT(LumeBoxEyeView, 144, 4);
FIELD(LumeBoxEyeView, viewport, 0);
FIELD(LumeBoxEyeView, clip_from_eye, 16);
FIELD(LumeBoxEyeView, eye_from_world, 80);
LAYOUT(LumeBoxTileDraw, 56, 8);
FIELD(LumeBoxTileDraw, tile_id, 0);
FIELD(LumeBoxTileDraw, flags, 4);
FIELD(LumeBoxTileDraw, image, 8);
FIELD(LumeBoxTileDraw, frame, 16);
FIELD(LumeBoxTileDraw, vertices, 24);
FIELD(LumeBoxTileDraw, vertex_count, 32);
FIELD(LumeBoxTileDraw, indices, 40);
FIELD(LumeBoxTileDraw, index_count, 48);
LAYOUT(LumeBoxDraw, 48, 8);
FIELD(LumeBoxDraw, vsync_ns, 0);
FIELD(LumeBoxDraw, scanout_midpoint_ns, 8);
FIELD(LumeBoxDraw, eyes, 16);
FIELD(LumeBoxDraw, eye_count, 24);
FIELD(LumeBoxDraw, tiles, 32);
FIELD(LumeBoxDraw, tile_count, 40);
LAYOUT(LumeBoxTilePush, 80, 4);
FIELD(LumeBoxTilePush, clip_from_world, 0);
FIELD(LumeBoxTilePush, style, 64);
LAYOUT(LumeBoxWarpVertex, 16, 4);
FIELD(LumeBoxWarpVertex, display_ndc, 0);
FIELD(LumeBoxWarpVertex, optical_uv, 8);
LAYOUT(LumeBoxWarpPush, 80, 4);
FIELD(LumeBoxWarpPush, render_clip_from_final_ndc, 0);
FIELD(LumeBoxWarpPush, source_rect, 64);
LAYOUT(LumeBoxWarpEye, 128, 8);
FIELD(LumeBoxWarpEye, viewport, 0);
FIELD(LumeBoxWarpEye, vertices, 16);
FIELD(LumeBoxWarpEye, vertex_count, 24);
FIELD(LumeBoxWarpEye, indices, 32);
FIELD(LumeBoxWarpEye, index_count, 40);
FIELD(LumeBoxWarpEye, push, 44);
LAYOUT(LumeBoxWarpDraw, 32, 8);
FIELD(LumeBoxWarpDraw, source_vsync_ns, 0);
FIELD(LumeBoxWarpDraw, display_vsync_ns, 8);
FIELD(LumeBoxWarpDraw, eyes, 16);
FIELD(LumeBoxWarpDraw, eye_count, 24);
LAYOUT(LumeBoxGpu, 72, 8);
FIELD(LumeBoxGpu, context, 0);
FIELD(LumeBoxGpu, allocation_id, 8);
FIELD(LumeBoxGpu, import_image, 16);
FIELD(LumeBoxGpu, destroy_image, 24);
FIELD(LumeBoxGpu, submit, 32);
FIELD(LumeBoxGpu, fence_status, 40);
FIELD(LumeBoxGpu, destroy_fence, 48);
FIELD(LumeBoxGpu, wait_idle, 56);
FIELD(LumeBoxGpu, set_window, 64);

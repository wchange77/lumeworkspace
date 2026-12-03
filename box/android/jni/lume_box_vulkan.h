/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_BOX_VULKAN_H
#define LUME_BOX_VULKAN_H

#include <stdbool.h>
#include "lume_box_android.h"

typedef struct BoxVulkan BoxVulkan;

BoxVulkan* box_vulkan_create(void);
void box_vulkan_destroy(BoxVulkan*);
LumeBoxGpu box_vulkan_callbacks(BoxVulkan*);
bool box_vulkan_video_supported(const BoxVulkan*);
bool box_vulkan_window_changed(const BoxVulkan*);
void box_vulkan_forget_tile(BoxVulkan*, uint32_t tile_id);
int32_t box_vulkan_present(void*, const LumeBoxWarpDraw*);

#endif

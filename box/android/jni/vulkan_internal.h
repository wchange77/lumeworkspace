/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_BOX_VULKAN_INTERNAL_H
#define LUME_BOX_VULKAN_INTERNAL_H

#define VK_USE_PLATFORM_ANDROID_KHR
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <vulkan/vulkan.h>

#include "lume_box_vulkan.h"

enum { BOX_MAX_TILES = 6, BOX_MESH_BYTES = 512 * 1024 };
#define BOX_COLOR VK_FORMAT_R8G8B8A8_UNORM
#define VK_OK(call) ((call) == VK_SUCCESS)

typedef struct BoxImage {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkFramebuffer framebuffer;
    VkExtent2D size;
} BoxImage;

typedef struct BoxPipeline {
    VkDescriptorSetLayout descriptors;
    VkPipelineLayout layout;
    VkPipeline pipeline;
} BoxPipeline;

typedef struct BoxTileImage {
    uint32_t id;
    BoxImage image;
    VkDescriptorSet set;
} BoxTileImage;

typedef struct BoxSwapImage {
    VkImageView view;
    VkFramebuffer framebuffer;
    VkSemaphore ready;
} BoxSwapImage;

enum { TILE_VERT, TILE_FRAG, WARP_VERT, WARP_FRAG, PREVIEW_FRAG, VIDEO_FRAG, SHADER_COUNT };

struct BoxVulkan {
    VkInstance instance;
    VkSurfaceKHR surface;
    VkPhysicalDevice physical;
    VkPhysicalDeviceMemoryProperties memory;
    VkDevice device;
    uint32_t family;
    VkQueue queue;
    PFN_vkGetAndroidHardwareBufferPropertiesANDROID ahb_properties;

    VkSwapchainKHR swapchain;
    VkExtent2D size;
    VkRenderPass display_pass, texture_pass;
    BoxSwapImage* swap_images;
    uint32_t swap_count;
    bool window_changed;

    VkCommandPool commands;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired;
    VkBuffer meshes;
    VkDeviceMemory mesh_memory;
    uint8_t* mapped;
    size_t offset;

    VkShaderModule shaders[SHADER_COUNT];
    VkPipelineCache pipeline_cache;
    VkSampler sampler;
    VkDescriptorPool sets;
    BoxPipeline tile, preview, warp;
    BoxImage layers[2];
    VkDescriptorSet layer_set;
    uint64_t scene_vsync;
    bool timing_enabled;
    BoxStageTiming scene_timing, last_present_timing;
    BoxTileImage cached_tiles[BOX_MAX_TILES];
};

bool box_vk_memory_type(BoxVulkan*, uint32_t bits, VkMemoryPropertyFlags, uint32_t*);
VkImageView box_vk_view(BoxVulkan*, VkImage, VkFormat, const void* next);
VkFramebuffer box_vk_framebuffer(BoxVulkan*, VkRenderPass, VkImageView, VkExtent2D);
bool box_vk_begin(BoxVulkan*);
bool box_vk_finish(BoxVulkan*, VkSemaphore wait, VkSemaphore signal, uint64_t* submit_ns);

bool box_vk_create_scene(BoxVulkan*);
void box_vk_destroy_scene(BoxVulkan*);
int32_t box_vk_import(void*, const LumeFrameDescriptor*, uint32_t sampling, uint64_t*);
void box_vk_drop_image(void*, uint64_t);
int32_t box_vk_submit(void*, const LumeBoxDraw*, uint64_t*);
int32_t box_vk_draw_warp(BoxVulkan*, const LumeBoxWarpDraw*, uint32_t image_index);

#endif

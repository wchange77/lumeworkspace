/* SPDX-License-Identifier: GPL-3.0-only */
#include "vulkan_internal.h"
#include "box_shaders.h"

#include <stdlib.h>
#include <string.h>

typedef struct BoxVideo {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkSamplerYcbcrConversion conversion;
    VkSampler sampler;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    BoxPipeline pipe;
    AHardwareBuffer* buffer;
    VkExtent2D size;
    float u, v;
} BoxVideo;

static void drop_image(BoxVulkan* gpu, BoxImage* image) {
    vkDestroyFramebuffer(gpu->device, image->framebuffer, NULL);
    vkDestroyImageView(gpu->device, image->view, NULL);
    vkDestroyImage(gpu->device, image->image, NULL);
    vkFreeMemory(gpu->device, image->memory, NULL);
    *image = (BoxImage){0};
}

static bool make_image(BoxVulkan* gpu, VkExtent2D size, BoxImage* image) {
    image->size = size;
    if (!VK_OK(vkCreateImage(gpu->device, &(VkImageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = BOX_COLOR, .extent = {size.width, size.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
    }, NULL, &image->image))) return false;
    VkMemoryRequirements memory;
    vkGetImageMemoryRequirements(gpu->device, image->image, &memory);
    uint32_t type;
    if (!box_vk_memory_type(gpu, memory.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) ||
        !VK_OK(vkAllocateMemory(gpu->device, &(VkMemoryAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = memory.size, .memoryTypeIndex = type,
        }, NULL, &image->memory)) ||
        !VK_OK(vkBindImageMemory(gpu->device, image->image, image->memory, 0))) return false;
    image->view = box_vk_view(gpu, image->image, BOX_COLOR, NULL);
    if (image->view == VK_NULL_HANDLE) return false;
    image->framebuffer = box_vk_framebuffer(gpu, gpu->texture_pass, image->view, size);
    return image->framebuffer != VK_NULL_HANDLE;
}

static void drop_pipeline(BoxVulkan* gpu, BoxPipeline pipe) {
    vkDestroyPipeline(gpu->device, pipe.pipeline, NULL);
    vkDestroyPipelineLayout(gpu->device, pipe.layout, NULL);
    vkDestroyDescriptorSetLayout(gpu->device, pipe.descriptors, NULL);
}

static bool make_pipeline(BoxVulkan* gpu, unsigned fragment, VkSampler immutable, BoxPipeline* pipe) {
    bool warp = fragment == WARP_FRAG;
    uint32_t bindings = warp ? 2 : fragment == PREVIEW_FRAG ? 0 : 1;
    VkDescriptorSetLayoutBinding desc[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
            immutable == VK_NULL_HANDLE ? NULL : &immutable},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    if (bindings != 0 && !VK_OK(vkCreateDescriptorSetLayout(gpu->device, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = bindings, .pBindings = desc,
    }, NULL, &pipe->descriptors))) return false;
    if (!VK_OK(vkCreatePipelineLayout(gpu->device, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = (uint32_t)(bindings != 0), .pSetLayouts = &pipe->descriptors,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &(VkPushConstantRange){
            .stageFlags = warp ? VK_SHADER_STAGE_FRAGMENT_BIT :
                VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
            .size = warp ? sizeof(LumeBoxWarpPush) : sizeof(LumeBoxTilePush),
        },
    }, NULL, &pipe->layout))) return false;
    const VkPipelineShaderStageCreateInfo stages[] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = gpu->shaders[warp ? WARP_VERT : TILE_VERT], .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = gpu->shaders[fragment], .pName = "main"},
    };
    VkVertexInputBindingDescription binding = {0, warp ? sizeof(LumeBoxWarpVertex) : sizeof(LumeBoxVertex),
        VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[] = {
        {0, 0, warp ? VK_FORMAT_R32G32_SFLOAT : VK_FORMAT_R32G32B32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, warp ? offsetof(LumeBoxWarpVertex, optical_uv) : offsetof(LumeBoxVertex, uv)},
    };
    const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    return VK_OK(vkCreateGraphicsPipelines(gpu->device, gpu->pipeline_cache, 1, &(VkGraphicsPipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = attrs,
        },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        },
        .pViewportState = &(VkPipelineViewportStateCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1,
        },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f,
        },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &(VkPipelineColorBlendAttachmentState){
                .blendEnable = fragment == TILE_FRAG,
                .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                    VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
            },
        },
        .pDynamicState = &(VkPipelineDynamicStateCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = states,
        },
        .layout = pipe->layout, .renderPass = warp ? gpu->display_pass : gpu->texture_pass,
    }, NULL, &pipe->pipeline));
}

static bool make_sampler(BoxVulkan* gpu, VkFilter filter, const void* next, VkSampler* sampler) {
    return VK_OK(vkCreateSampler(gpu->device, &(VkSamplerCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .pNext = next, .magFilter = filter, .minFilter = filter,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    }, NULL, sampler));
}

static bool make_pool(BoxVulkan* gpu, uint32_t sets, uint32_t descriptors, VkDescriptorPool* pool) {
    return VK_OK(vkCreateDescriptorPool(gpu->device, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = sets, .poolSizeCount = 1,
        .pPoolSizes = &(VkDescriptorPoolSize){VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, descriptors},
    }, NULL, pool));
}

static bool allocate_set(BoxVulkan* gpu, VkDescriptorPool pool, BoxPipeline pipe, VkDescriptorSet* set) {
    return VK_OK(vkAllocateDescriptorSets(gpu->device, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
        .descriptorSetCount = 1, .pSetLayouts = &pipe.descriptors,
    }, set));
}

static void write_texture(BoxVulkan* gpu, VkDescriptorSet set, unsigned binding, VkImageView view, VkSampler sampler) {
    vkUpdateDescriptorSets(gpu->device, 1, &(VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = binding,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &(VkDescriptorImageInfo){sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    }, 0, NULL);
}

bool box_vk_create_scene(BoxVulkan* gpu) {
    for (unsigned i = 0; i < SHADER_COUNT; ++i) {
        if (!VK_OK(vkCreateShaderModule(gpu->device, &(VkShaderModuleCreateInfo){
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = box_shaders[i].bytes, .pCode = box_shaders[i].words,
        }, NULL, &gpu->shaders[i]))) return false;
    }
    if (!VK_OK(vkCreatePipelineCache(gpu->device, &(VkPipelineCacheCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
    }, NULL, &gpu->pipeline_cache)) ||
        !make_sampler(gpu, VK_FILTER_LINEAR, NULL, &gpu->sampler) ||
        !make_pool(gpu, BOX_MAX_TILES + 1, BOX_MAX_TILES + 2, &gpu->sets) ||
        !make_pipeline(gpu, TILE_FRAG, VK_NULL_HANDLE, &gpu->tile) ||
        !make_pipeline(gpu, PREVIEW_FRAG, VK_NULL_HANDLE, &gpu->preview) ||
        !make_pipeline(gpu, WARP_FRAG, VK_NULL_HANDLE, &gpu->warp) ||
        !allocate_set(gpu, gpu->sets, gpu->warp, &gpu->layer_set)) return false;
    for (unsigned i = 0; i < 2; ++i) {
        if (!make_image(gpu, gpu->size, &gpu->layers[i])) return false;
        write_texture(gpu, gpu->layer_set, i, gpu->layers[i].view, gpu->sampler);
    }
    return true;
}

static void drop_cached(BoxVulkan* gpu, BoxTileImage* entry) {
    if (entry->set != VK_NULL_HANDLE) vkFreeDescriptorSets(gpu->device, gpu->sets, 1, &entry->set);
    drop_image(gpu, &entry->image);
    *entry = (BoxTileImage){0};
}

void box_vulkan_forget_tile(BoxVulkan* gpu, uint32_t tile_id) {
    for (unsigned i = 0; i < BOX_MAX_TILES; ++i) {
        if (gpu->cached_tiles[i].id == tile_id) drop_cached(gpu, &gpu->cached_tiles[i]);
    }
}

void box_vk_destroy_scene(BoxVulkan* gpu) {
    vkDestroyDescriptorPool(gpu->device, gpu->sets, NULL);
    for (unsigned i = 0; i < BOX_MAX_TILES; ++i) drop_image(gpu, &gpu->cached_tiles[i].image);
    for (unsigned i = 0; i < 2; ++i) drop_image(gpu, &gpu->layers[i]);
    drop_pipeline(gpu, gpu->warp);
    drop_pipeline(gpu, gpu->preview);
    drop_pipeline(gpu, gpu->tile);
    vkDestroySampler(gpu->device, gpu->sampler, NULL);
    vkDestroyPipelineCache(gpu->device, gpu->pipeline_cache, NULL);
    for (unsigned i = 0; i < SHADER_COUNT; ++i) vkDestroyShaderModule(gpu->device, gpu->shaders[i], NULL);
}

void box_vk_drop_image(void* context, uint64_t id) {
    BoxVulkan* gpu = context;
    BoxVideo* video = (BoxVideo*)(uintptr_t)id;
    vkDestroyDescriptorPool(gpu->device, video->pool, NULL);
    drop_pipeline(gpu, video->pipe);
    vkDestroySampler(gpu->device, video->sampler, NULL);
    vkDestroyImageView(gpu->device, video->view, NULL);
    vkDestroySamplerYcbcrConversion(gpu->device, video->conversion, NULL);
    vkDestroyImage(gpu->device, video->image, NULL);
    vkFreeMemory(gpu->device, video->memory, NULL);
    AHardwareBuffer_release(video->buffer);
    free(video);
}

static bool import_buffer(BoxVulkan* gpu, BoxVideo* video, uint32_t sampling, const AHardwareBuffer_Desc* desc) {
    VkAndroidHardwareBufferFormatPropertiesANDROID format = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
    };
    VkAndroidHardwareBufferPropertiesANDROID memory = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, .pNext = &format,
    };
    if (!VK_OK(gpu->ahb_properties(gpu->device, video->buffer, &memory)) ||
        (format.format == VK_FORMAT_UNDEFINED && format.externalFormat == 0) ||
        !(format.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return false;
    VkExternalFormatANDROID external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID, .externalFormat = format.externalFormat,
    };
    bool opaque = format.format == VK_FORMAT_UNDEFINED;
    if (!VK_OK(vkCreateImage(gpu->device, &(VkImageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &(VkExternalMemoryImageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .pNext = opaque ? &external : NULL,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
        },
        .imageType = VK_IMAGE_TYPE_2D, .format = format.format, .extent = {desc->width, desc->height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    }, NULL, &video->image))) return false;
    uint32_t type;
    if (!box_vk_memory_type(gpu, memory.memoryTypeBits, 0, &type) ||
        !VK_OK(vkAllocateMemory(gpu->device, &(VkMemoryAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &(VkImportAndroidHardwareBufferInfoANDROID){
                .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, .buffer = video->buffer,
                .pNext = &(VkMemoryDedicatedAllocateInfo){
                    .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = video->image,
                },
            },
            .allocationSize = memory.allocationSize, .memoryTypeIndex = type,
        }, NULL, &video->memory)) ||
        !VK_OK(vkBindImageMemory(gpu->device, video->image, video->memory, 0))) return false;
    bool convert = opaque || sampling == LUME_BOX_SAMPLE_YCBCR;
    if (convert && !VK_OK(vkCreateSamplerYcbcrConversion(gpu->device, &(VkSamplerYcbcrConversionCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO, .pNext = opaque ? &external : NULL,
        .format = format.format, .ycbcrModel = format.suggestedYcbcrModel, .ycbcrRange = format.suggestedYcbcrRange,
        .components = format.samplerYcbcrConversionComponents, .xChromaOffset = format.suggestedXChromaOffset,
        .yChromaOffset = format.suggestedYChromaOffset, .chromaFilter = VK_FILTER_NEAREST,
    }, NULL, &video->conversion))) return false;
    VkSamplerYcbcrConversionInfo conversion = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO, .conversion = video->conversion,
    };
    const void* next = convert ? &conversion : NULL;
    video->view = box_vk_view(gpu, video->image, format.format, next);
    return video->view != VK_NULL_HANDLE && make_sampler(gpu, VK_FILTER_NEAREST, next, &video->sampler) &&
        make_pipeline(gpu, VIDEO_FRAG, convert ? video->sampler : VK_NULL_HANDLE, &video->pipe) &&
        make_pool(gpu, 1, 16, &video->pool) && allocate_set(gpu, video->pool, video->pipe, &video->set);
}

int32_t box_vk_import(void* context, const LumeFrameDescriptor* frame, uint32_t sampling, uint64_t* result) {
    BoxVulkan* gpu = context;
    if (gpu->ahb_properties == NULL || frame->handle_kind != LUME_HANDLE_AHARDWAREBUFFER) return -1;
    AHardwareBuffer* buffer = (AHardwareBuffer*)(uintptr_t)frame->native_handle;
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(buffer, &desc);
    if (!(desc.usage & AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE) || desc.layers != 1 ||
        frame->width > desc.width || frame->height > desc.height) return -1;
    BoxVideo* video = calloc(1, sizeof *video);
    if (video == NULL) return -1;
    AHardwareBuffer_acquire(buffer);
    video->buffer = buffer;
    // shortcut: cache up to a 1080p-class tile, raise the cap after measuring memory on the box.
    uint32_t side = frame->width > frame->height ? frame->width : frame->height;
    uint32_t capped = side > 1920 ? 1920 : side;
    video->size = (VkExtent2D){
        (uint32_t)((uint64_t)frame->width * capped / side),
        (uint32_t)((uint64_t)frame->height * capped / side),
    };
    video->u = (float)frame->width / (float)desc.width;
    video->v = (float)frame->height / (float)desc.height;
    if (video->size.width == 0 || video->size.height == 0 || !import_buffer(gpu, video, sampling, &desc)) {
        box_vk_drop_image(gpu, (uint64_t)(uintptr_t)video);
        return -1;
    }
    write_texture(gpu, video->set, 0, video->view, video->sampler);
    *result = (uint64_t)(uintptr_t)video;
    return 0;
}

static void begin_pass(BoxVulkan* gpu, VkRenderPass pass, VkFramebuffer framebuffer, VkExtent2D size,
                       VkClearColorValue color) {
    vkCmdBeginRenderPass(gpu->cmd, &(VkRenderPassBeginInfo){
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass, .framebuffer = framebuffer,
        .renderArea = {{0, 0}, size}, .clearValueCount = 1, .pClearValues = &(VkClearValue){.color = color},
    }, VK_SUBPASS_CONTENTS_INLINE);
}

static void viewport(BoxVulkan* gpu, VkRect2D rect) {
    vkCmdSetViewport(gpu->cmd, 0, 1, &(VkViewport){
        (float)rect.offset.x, (float)rect.offset.y, (float)rect.extent.width, (float)rect.extent.height, 0, 1,
    });
    vkCmdSetScissor(gpu->cmd, 0, 1, &rect);
}

static VkRect2D eye_rect(BoxVulkan* gpu, uint32_t eye, uint32_t count) {
    uint32_t start = (uint32_t)((uint64_t)gpu->size.width * eye / count);
    uint32_t end = (uint32_t)((uint64_t)gpu->size.width * (eye + 1) / count);
    return (VkRect2D){{(int32_t)start, 0}, {end - start, gpu->size.height}};
}

static bool draw_mesh(BoxVulkan* gpu, const BoxPipeline* pipe, VkDescriptorSet set, const void* push,
                      bool warp, const void* vertices, size_t bytes, const uint16_t* indices, uint32_t count) {
    size_t vertex = (gpu->offset + 3) & ~(size_t)3;
    size_t index = (vertex + bytes + 1) & ~(size_t)1;
    size_t length = (size_t)count * sizeof(*indices);
    if (index > BOX_MESH_BYTES || length > BOX_MESH_BYTES - index) return false;
    memcpy(gpu->mapped + vertex, vertices, bytes);
    memcpy(gpu->mapped + index, indices, length);
    gpu->offset = index + length;
    vkCmdBindPipeline(gpu->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->pipeline);
    if (set != VK_NULL_HANDLE) {
        vkCmdBindDescriptorSets(gpu->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->layout, 0, 1, &set, 0, NULL);
    }
    vkCmdPushConstants(gpu->cmd, pipe->layout, warp ? VK_SHADER_STAGE_FRAGMENT_BIT :
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
        warp ? sizeof(LumeBoxWarpPush) : sizeof(LumeBoxTilePush), push);
    vkCmdBindVertexBuffers(gpu->cmd, 0, 1, &gpu->meshes, &(VkDeviceSize){vertex});
    vkCmdBindIndexBuffer(gpu->cmd, gpu->meshes, index, VK_INDEX_TYPE_UINT16);
    vkCmdDrawIndexed(gpu->cmd, count, 1, 0, 0, 0);
    return true;
}

static void transfer_decoder_image(BoxVulkan* gpu, VkImage image, bool acquire) {
    vkCmdPipelineBarrier(gpu->cmd,
        acquire ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        acquire ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0, 0, NULL, 0, NULL, 1, &(VkImageMemoryBarrier){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = acquire ? 0 : VK_ACCESS_SHADER_READ_BIT,
            .dstAccessMask = acquire ? VK_ACCESS_SHADER_READ_BIT : 0,
            .oldLayout = acquire ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .newLayout = acquire ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_FOREIGN_EXT : gpu->family,
            .dstQueueFamilyIndex = acquire ? gpu->family : VK_QUEUE_FAMILY_FOREIGN_EXT,
            .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        });
}

static BoxTileImage* find_cached_readonly(BoxVulkan* gpu, uint32_t tile) {
    for (unsigned i = 0; i < BOX_MAX_TILES; ++i) {
        if (gpu->cached_tiles[i].id == tile) return &gpu->cached_tiles[i];
    }
    return NULL;
}

static BoxTileImage* find_or_alloc_cached(BoxVulkan* gpu, uint32_t tile, const LumeBoxDraw* draw) {
    BoxTileImage* free_slot = NULL;
    for (unsigned i = 0; i < BOX_MAX_TILES; ++i) {
        BoxTileImage* entry = &gpu->cached_tiles[i];
        if (entry->id == tile) return entry;
        if (entry->id == 0 && free_slot == NULL) free_slot = entry;
    }
    if (free_slot != NULL) return free_slot;
    /* All slots occupied: reclaim an off-FOV slot only on demand so static screens
     * keep their last renderer-owned frame across brief head turns away and back. */
    for (unsigned i = 0; i < BOX_MAX_TILES; ++i) {
        BoxTileImage* entry = &gpu->cached_tiles[i];
        bool visible = false;
        for (unsigned t = 0; t < draw->tile_count; ++t) visible |= draw->tiles[t].tile_id == entry->id;
        if (!visible) {
            drop_cached(gpu, entry);
            return entry;
        }
    }
    return NULL;
}

static bool update_tile(BoxVulkan* gpu, const LumeBoxTileDraw* tile, const LumeBoxDraw* draw) {
    BoxVideo* video = (BoxVideo*)(uintptr_t)tile->image;
    BoxTileImage* entry = find_or_alloc_cached(gpu, tile->tile_id, draw);
    if (entry == NULL) return false;
    if (entry->image.size.width != video->size.width || entry->image.size.height != video->size.height) {
        drop_cached(gpu, entry);
        if (!make_image(gpu, video->size, &entry->image) ||
            !allocate_set(gpu, gpu->sets, gpu->tile, &entry->set)) {
            drop_cached(gpu, entry);
            return false;
        }
        entry->id = tile->tile_id;
        write_texture(gpu, entry->set, 0, entry->image.view, gpu->sampler);
    }
    const LumeBoxVertex quad[] = {
        {{-1, -1, 0}, {0, 0}}, {{1, -1, 0}, {video->u, 0}},
        {{-1, 1, 0}, {0, video->v}}, {{1, 1, 0}, {video->u, video->v}},
    };
    const uint16_t indices[] = {0, 1, 2, 2, 1, 3};
    const LumeBoxTilePush identity = {.clip_from_world = {{1,0,0,0}, {0,1,0,0}, {0,0,1,0}, {0,0,0,1}}};

    /* The synchronous AImageReader handoff waited for producer completion. Read
     * the imported allocation while leased and keep only renderer-owned pixels. */
    transfer_decoder_image(gpu, video->image, true);
    begin_pass(gpu, gpu->texture_pass, entry->image.framebuffer, video->size, (VkClearColorValue){0});
    viewport(gpu, (VkRect2D){{0, 0}, video->size});
    bool ok = draw_mesh(gpu, &video->pipe, video->set, &identity, false, quad, sizeof quad, indices, 6);
    vkCmdEndRenderPass(gpu->cmd);
    transfer_decoder_image(gpu, video->image, false);
    return ok;
}

static LumeBoxTilePush tile_push(const LumeBoxEyeView* eye, uint32_t flags) {
    LumeBoxTilePush push = {.style = {(flags & LUME_BOX_TILE_FOCUSED) ? 1.0f : 0.0f}};
    for (unsigned col = 0; col < 4; ++col) {
        for (unsigned row = 0; row < 4; ++row) {
            for (unsigned i = 0; i < 4; ++i) {
                push.clip_from_world[col][row] += eye->clip_from_eye[i][row] * eye->eye_from_world[col][i];
            }
        }
    }
    return push;
}

static bool draw_layer(BoxVulkan* gpu, const LumeBoxDraw* draw, unsigned layer) {
    // Pure black clears OLED birdbath optics to transparent so screens float cleanly without
    // illuminating the rectangular display border around the workspace.
    const VkClearColorValue clear = layer == 0 ? (VkClearColorValue){{0.0f, 0.0f, 0.0f, 1.0f}} :
        (VkClearColorValue){0};
    begin_pass(gpu, gpu->texture_pass, gpu->layers[layer].framebuffer, gpu->size, clear);
    for (uint32_t eye = 0; eye < draw->eye_count; ++eye) {
        viewport(gpu, eye_rect(gpu, eye, draw->eye_count));
        for (uint32_t i = 0; i < draw->tile_count; ++i) {
            const LumeBoxTileDraw* tile = &draw->tiles[i];
            if (((tile->flags & LUME_BOX_TILE_HEAD_LOCKED) != 0) != (layer != 0)) continue;
            BoxTileImage* cached = find_cached_readonly(gpu, tile->tile_id);
            VkDescriptorSet set = cached != NULL ? cached->set : VK_NULL_HANDLE;
            const BoxPipeline* pipe = set == VK_NULL_HANDLE ? &gpu->preview : &gpu->tile;
            LumeBoxTilePush push = tile_push(&draw->eyes[eye], tile->flags);
            if (!draw_mesh(gpu, pipe, set, &push, false, tile->vertices, tile->vertex_count * sizeof(*tile->vertices),
                           tile->indices, tile->index_count)) return false;
        }
    }
    vkCmdEndRenderPass(gpu->cmd);
    return true;
}

int32_t box_vk_submit(void* context, const LumeBoxDraw* draw, uint64_t* fence) {
    BoxVulkan* gpu = context;
    if (draw->eye_count < 1 || draw->eye_count > 2 || gpu->size.width < draw->eye_count ||
        draw->tile_count > BOX_MAX_TILES || !box_vk_begin(gpu)) return -1;
    for (uint32_t i = 0; i < draw->tile_count; ++i) {
        if (draw->tiles[i].image != 0 && !update_tile(gpu, &draw->tiles[i], draw)) return -1;
    }
    BoxStageTiming timing = {0};
    if (!draw_layer(gpu, draw, 0) || !draw_layer(gpu, draw, 1) ||
        !box_vk_finish(gpu, VK_NULL_HANDLE, VK_NULL_HANDLE,
                       gpu->timing_enabled ? &timing.scene_submit_ns : NULL)) return -1;
    if (gpu->timing_enabled) {
        for (uint32_t i = 0; i < draw->tile_count; ++i) {
            const LumeFrameDescriptor* frame = draw->tiles[i].frame;
            if (frame == NULL || frame->decode_done_ts_us > timing.scene_submit_ns / 1000) continue;
            uint64_t ready_ns = frame->decode_done_ts_us * 1000;
            if (ready_ns > timing.decode_ready_ns) {
                timing.decode_ready_ns = ready_ns;
                timing.tile_id = frame->tile_id;
                timing.frame_seq = frame->frame_seq;
            }
        }
        gpu->scene_timing = timing;
    }
    gpu->scene_vsync = draw->vsync_ns;
    *fence = draw->vsync_ns;
    return 0;
}

int32_t box_vk_draw_warp(BoxVulkan* gpu, const LumeBoxWarpDraw* draw, uint32_t index) {
    if (draw->eye_count < 1 || draw->eye_count > 2 || !box_vk_begin(gpu)) return -1;
    begin_pass(gpu, gpu->display_pass, gpu->swap_images[index].framebuffer, gpu->size, (VkClearColorValue){0});
    for (uint32_t eye = 0; eye < draw->eye_count; ++eye) {
        const LumeBoxWarpEye* mesh = &draw->eyes[eye];
        viewport(gpu, eye_rect(gpu, eye, draw->eye_count));
        if (!draw_mesh(gpu, &gpu->warp, gpu->layer_set, &mesh->push, true,
                       mesh->vertices, mesh->vertex_count * sizeof(*mesh->vertices),
                       mesh->indices, mesh->index_count)) return -1;
    }
    vkCmdEndRenderPass(gpu->cmd);
    return box_vk_finish(gpu, gpu->acquired, gpu->swap_images[index].ready, NULL) ? 0 : -1;
}

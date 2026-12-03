/* SPDX-License-Identifier: GPL-3.0-only */
#include "vulkan_internal.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static void wait_idle(void* context) {
    BoxVulkan* gpu = context;
    if (gpu->device != VK_NULL_HANDLE) vkDeviceWaitIdle(gpu->device);
}

static void close_window(BoxVulkan* gpu) {
    wait_idle(gpu);
    if (gpu->device != VK_NULL_HANDLE) {
        box_vk_destroy_scene(gpu);
        for (uint32_t i = 0; i < gpu->swap_count; ++i) {
            BoxSwapImage* image = &gpu->swap_images[i];
            vkDestroySemaphore(gpu->device, image->ready, NULL);
            vkDestroyFramebuffer(gpu->device, image->framebuffer, NULL);
            vkDestroyImageView(gpu->device, image->view, NULL);
        }
        free(gpu->swap_images);
        vkDestroyRenderPass(gpu->device, gpu->display_pass, NULL);
        vkDestroyRenderPass(gpu->device, gpu->texture_pass, NULL);
        vkDestroySwapchainKHR(gpu->device, gpu->swapchain, NULL);
        if (gpu->mapped != NULL) vkUnmapMemory(gpu->device, gpu->mesh_memory);
        vkDestroyBuffer(gpu->device, gpu->meshes, NULL);
        vkFreeMemory(gpu->device, gpu->mesh_memory, NULL);
        vkDestroySemaphore(gpu->device, gpu->acquired, NULL);
        vkDestroyFence(gpu->device, gpu->fence, NULL);
        vkDestroyCommandPool(gpu->device, gpu->commands, NULL);
        vkDestroyDevice(gpu->device, NULL);
    }
    if (gpu->instance != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(gpu->instance, gpu->surface, NULL);
        vkDestroyInstance(gpu->instance, NULL);
    }
    *gpu = (BoxVulkan){.timing_enabled = gpu->timing_enabled};
}

BoxVulkan* box_vulkan_create(void) {
    return calloc(1, sizeof(BoxVulkan));
}

void box_vulkan_destroy(BoxVulkan* gpu) {
    if (gpu == NULL) return;
    close_window(gpu);
    free(gpu);
}

bool box_vulkan_video_supported(const BoxVulkan* gpu) {
    return gpu->ahb_properties != NULL;
}

bool box_vulkan_window_changed(const BoxVulkan* gpu) {
    return gpu->window_changed;
}

void box_vulkan_set_timing(BoxVulkan* gpu, bool enabled) {
    gpu->timing_enabled = enabled;
    gpu->scene_timing = (BoxStageTiming){0};
    gpu->last_present_timing = (BoxStageTiming){0};
}

BoxStageTiming box_vulkan_timing(const BoxVulkan* gpu) {
    return gpu->last_present_timing;
}

static uint64_t monotonic_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

bool box_vk_memory_type(BoxVulkan* gpu, uint32_t bits, VkMemoryPropertyFlags required, uint32_t* index) {
    for (uint32_t i = 0; i < gpu->memory.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (gpu->memory.memoryTypes[i].propertyFlags & required) == required) {
            *index = i;
            return true;
        }
    }
    return false;
}

VkImageView box_vk_view(BoxVulkan* gpu, VkImage image, VkFormat format, const void* next) {
    VkImageView view = VK_NULL_HANDLE;
    vkCreateImageView(gpu->device, &(VkImageViewCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = next,
        .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    }, NULL, &view);
    return view;
}

VkFramebuffer box_vk_framebuffer(BoxVulkan* gpu, VkRenderPass pass, VkImageView view, VkExtent2D extent) {
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    vkCreateFramebuffer(gpu->device, &(VkFramebufferCreateInfo){
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
        .attachmentCount = 1, .pAttachments = &view, .width = extent.width,
        .height = extent.height, .layers = 1,
    }, NULL, &framebuffer);
    return framebuffer;
}

static VkRenderPass make_pass(BoxVulkan* gpu, VkFormat format, bool texture) {
    VkRenderPass pass = VK_NULL_HANDLE;
    VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDependency dependencies[] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                (texture ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : 0),
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = texture ? VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        },
        {
            .srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = texture ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = texture ? VK_ACCESS_SHADER_READ_BIT : 0,
        },
    };
    vkCreateRenderPass(gpu->device, &(VkRenderPassCreateInfo){
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &(VkAttachmentDescription){
            .format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = texture ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        },
        .subpassCount = 1, .pSubpasses = &(VkSubpassDescription){
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1, .pColorAttachments = &color,
        },
        .dependencyCount = 2, .pDependencies = dependencies,
    }, NULL, &pass);
    return pass;
}

static bool device_extensions(VkPhysicalDevice physical, bool* video) {
    uint32_t count = 0;
    if (!VK_OK(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, NULL)) ||
        count == 0 || count > 4096) return false;
    VkExtensionProperties* extensions = calloc(count, sizeof *extensions);
    if (extensions == NULL) return false;
    bool swapchain = false, ahb = false, foreign = false;
    if (VK_OK(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, extensions))) {
        for (uint32_t i = 0; i < count; ++i) {
            const char* name = extensions[i].extensionName;
            swapchain |= strcmp(name, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
            ahb |= strcmp(name, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) == 0;
            foreign |= strcmp(name, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) == 0;
        }
    }
    free(extensions);
    VkPhysicalDeviceSamplerYcbcrConversionFeatures conversion = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
    };
    vkGetPhysicalDeviceFeatures2(physical, &(VkPhysicalDeviceFeatures2){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &conversion,
    });
    *video = ahb && foreign && conversion.samplerYcbcrConversion;
    return swapchain;
}

static bool choose_device(BoxVulkan* gpu, bool* video) {
    VkPhysicalDevice devices[16];
    uint32_t count = 16;
    VkResult status = vkEnumeratePhysicalDevices(gpu->instance, &count, devices);
    if (status != VK_SUCCESS && status != VK_INCOMPLETE) return false;
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDevice device = devices[i];
        VkPhysicalDeviceProperties info;
        vkGetPhysicalDeviceProperties(device, &info);
        bool this_video = false;
        if (info.apiVersion < VK_API_VERSION_1_1 || !device_extensions(device, &this_video)) continue;
        VkQueueFamilyProperties families[32];
        uint32_t queue_count = 32;
        vkGetPhysicalDeviceQueueFamilyProperties(device, &queue_count, families);
        for (uint32_t q = 0; q < queue_count; ++q) {
            VkBool32 present = false;
            if (!(families[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) ||
                !VK_OK(vkGetPhysicalDeviceSurfaceSupportKHR(device, q, gpu->surface, &present)) || !present) continue;
            if (gpu->physical == VK_NULL_HANDLE || this_video) {
                gpu->physical = device;
                gpu->family = q;
                *video = this_video;
            }
            if (this_video) return true;
            break;
        }
    }
    return gpu->physical != VK_NULL_HANDLE;
}

static bool create_device(BoxVulkan* gpu) {
    bool video = false;
    if (!choose_device(gpu, &video)) return false;
    const char* extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
    VkPhysicalDeviceSamplerYcbcrConversionFeatures conversion = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
        .samplerYcbcrConversion = VK_TRUE,
    };
    if (!VK_OK(vkCreateDevice(gpu->physical, &(VkDeviceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = video ? &conversion : NULL,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = gpu->family,
            .queueCount = 1, .pQueuePriorities = &(float){1.0f},
        },
        .enabledExtensionCount = video ? 3 : 1, .ppEnabledExtensionNames = extensions,
    }, NULL, &gpu->device))) return false;
    vkGetDeviceQueue(gpu->device, gpu->family, 0, &gpu->queue);
    vkGetPhysicalDeviceMemoryProperties(gpu->physical, &gpu->memory);
    if (video) {
        gpu->ahb_properties = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)
            vkGetDeviceProcAddr(gpu->device, "vkGetAndroidHardwareBufferPropertiesANDROID");
    }
    return true;
}

static uint32_t clamp_extent(int value, uint32_t min, uint32_t max) {
    uint32_t positive = value > 0 ? (uint32_t)value : min;
    return positive < min ? min : positive > max ? max : positive;
}

static bool create_swapchain(BoxVulkan* gpu, ANativeWindow* window) {
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR formats[64];
    uint32_t count = 64;
    if (!VK_OK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu->physical, gpu->surface, &caps)) ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return false;
    VkResult status = vkGetPhysicalDeviceSurfaceFormatsKHR(gpu->physical, gpu->surface, &count, formats);
    if ((status != VK_SUCCESS && status != VK_INCOMPLETE) || count == 0) return false;
    VkSurfaceFormatKHR format = formats[0];
    for (uint32_t i = 0; i < count; ++i) {
        if ((formats[i].format == VK_FORMAT_R8G8B8A8_UNORM || formats[i].format == VK_FORMAT_B8G8R8A8_UNORM) &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            format = formats[i];
            break;
        }
    }
    if (format.format == VK_FORMAT_UNDEFINED) format.format = BOX_COLOR;
    gpu->size = caps.currentExtent;
    if (gpu->size.width == UINT32_MAX) {
        gpu->size.width = clamp_extent(ANativeWindow_getWidth(window), caps.minImageExtent.width, caps.maxImageExtent.width);
        gpu->size.height = clamp_extent(ANativeWindow_getHeight(window), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (gpu->size.width == 0 || gpu->size.height == 0) return false;
    uint32_t images = caps.minImageCount + 1;
    if (caps.maxImageCount != 0 && images > caps.maxImageCount) images = caps.maxImageCount;
    uint32_t alpha = caps.supportedCompositeAlpha;
    if (!VK_OK(vkCreateSwapchainKHR(gpu->device, &(VkSwapchainCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = gpu->surface,
        .minImageCount = images, .imageFormat = format.format, .imageColorSpace = format.colorSpace,
        .imageExtent = gpu->size, .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = (VkCompositeAlphaFlagBitsKHR)(alpha & (0u - alpha)),
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE,
    }, NULL, &gpu->swapchain))) return false;
    VkImage swap[32];
    count = 32;
    if (!VK_OK(vkGetSwapchainImagesKHR(gpu->device, gpu->swapchain, &count, swap)) || count == 0) return false;
    gpu->swap_images = calloc(count, sizeof *gpu->swap_images);
    if (gpu->swap_images == NULL) return false;
    gpu->swap_count = count;
    gpu->display_pass = make_pass(gpu, format.format, false);
    gpu->texture_pass = make_pass(gpu, BOX_COLOR, true);
    if (gpu->display_pass == VK_NULL_HANDLE || gpu->texture_pass == VK_NULL_HANDLE) return false;
    for (uint32_t i = 0; i < count; ++i) {
        BoxSwapImage* image = &gpu->swap_images[i];
        image->view = box_vk_view(gpu, swap[i], format.format, NULL);
        if (image->view == VK_NULL_HANDLE) return false;
        image->framebuffer = box_vk_framebuffer(gpu, gpu->display_pass, image->view, gpu->size);
        if (image->framebuffer == VK_NULL_HANDLE || !VK_OK(vkCreateSemaphore(gpu->device,
            &(VkSemaphoreCreateInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO},
            NULL, &image->ready))) return false;
    }
    return true;
}

static bool create_commands(BoxVulkan* gpu) {
    if (!VK_OK(vkCreateCommandPool(gpu->device, &(VkCommandPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = gpu->family,
    }, NULL, &gpu->commands)) ||
        !VK_OK(vkAllocateCommandBuffers(gpu->device, &(VkCommandBufferAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = gpu->commands,
            .commandBufferCount = 1,
        }, &gpu->cmd)) ||
        !VK_OK(vkCreateFence(gpu->device, &(VkFenceCreateInfo){
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        }, NULL, &gpu->fence)) ||
        !VK_OK(vkCreateSemaphore(gpu->device, &(VkSemaphoreCreateInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        }, NULL, &gpu->acquired)) ||
        !VK_OK(vkCreateBuffer(gpu->device, &(VkBufferCreateInfo){
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BOX_MESH_BYTES,
            .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        }, NULL, &gpu->meshes))) return false;
    VkMemoryRequirements memory;
    vkGetBufferMemoryRequirements(gpu->device, gpu->meshes, &memory);
    uint32_t index;
    void* mapped = NULL;
    if (!box_vk_memory_type(gpu, memory.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &index) ||
        !VK_OK(vkAllocateMemory(gpu->device, &(VkMemoryAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = memory.size,
            .memoryTypeIndex = index,
        }, NULL, &gpu->mesh_memory)) ||
        !VK_OK(vkBindBufferMemory(gpu->device, gpu->meshes, gpu->mesh_memory, 0)) ||
        !VK_OK(vkMapMemory(gpu->device, gpu->mesh_memory, 0, BOX_MESH_BYTES, 0, &mapped))) return false;
    gpu->mapped = mapped;
    return true;
}

static int32_t set_window(void* context, ANativeWindow* window) {
    BoxVulkan* gpu = context;
    close_window(gpu);
    if (window == NULL) return 0;
    const char* extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    if (VK_OK(vkCreateInstance(&(VkInstanceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &(VkApplicationInfo){
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "LumeBox",
            .apiVersion = VK_API_VERSION_1_1,
        }, .enabledExtensionCount = 2, .ppEnabledExtensionNames = extensions,
    }, NULL, &gpu->instance)) &&
        VK_OK(vkCreateAndroidSurfaceKHR(gpu->instance, &(VkAndroidSurfaceCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, .window = window,
        }, NULL, &gpu->surface)) &&
        create_device(gpu) && create_swapchain(gpu, window) && create_commands(gpu) &&
        box_vk_create_scene(gpu)) return 0;
    close_window(gpu);
    return -1;
}

bool box_vk_begin(BoxVulkan* gpu) {
    gpu->offset = 0;
    return VK_OK(vkResetCommandPool(gpu->device, gpu->commands, 0)) &&
        VK_OK(vkBeginCommandBuffer(gpu->cmd, &(VkCommandBufferBeginInfo){
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        }));
}

bool box_vk_finish(BoxVulkan* gpu, VkSemaphore wait, VkSemaphore signal, uint64_t* submit_ns) {
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (!VK_OK(vkEndCommandBuffer(gpu->cmd)) || !VK_OK(vkResetFences(gpu->device, 1, &gpu->fence))) return false;
    if (submit_ns != NULL) *submit_ns = monotonic_ns();
    if (!VK_OK(vkQueueSubmit(gpu->queue, 1, &(VkSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = wait != VK_NULL_HANDLE,
            .pWaitSemaphores = &wait, .pWaitDstStageMask = &stage,
            .commandBufferCount = 1, .pCommandBuffers = &gpu->cmd,
            .signalSemaphoreCount = signal != VK_NULL_HANDLE, .pSignalSemaphores = &signal,
        }, gpu->fence))) return false;
    if (VK_OK(vkWaitForFences(gpu->device, 1, &gpu->fence, VK_TRUE, 1000000000))) return true;
    wait_idle(gpu);
    return false;
}

static int32_t fence_status(void* context, uint64_t id) {
    (void)context;
    (void)id;
    /* shortcut: one synchronous scene pass, use per-flight fences when profiling requires overlap. */
    return 1;
}

static void destroy_fence(void* context, uint64_t id) {
    (void)context;
    (void)id;
}

static uint64_t allocation_id(void* context, const LumeFrameDescriptor* frame) {
    (void)context;
    /* Imports retain the allocation, so its address cannot be recycled in the cache. */
    return frame->handle_kind == LUME_HANDLE_AHARDWAREBUFFER ? (uint64_t)frame->native_handle : 0;
}

LumeBoxGpu box_vulkan_callbacks(BoxVulkan* gpu) {
    return (LumeBoxGpu){
        .context = gpu, .allocation_id = allocation_id, .import_image = box_vk_import, .destroy_image = box_vk_drop_image,
        .submit = box_vk_submit, .fence_status = fence_status, .destroy_fence = destroy_fence,
        .wait_idle = wait_idle, .set_window = set_window,
    };
}

int32_t box_vulkan_present(void* context, const LumeBoxWarpDraw* draw) {
    BoxVulkan* gpu = context;
    if (gpu->swapchain == VK_NULL_HANDLE) return -1;
    if (gpu->scene_vsync != draw->source_vsync_ns) return LUME_BOX_SKIPPED;
    uint32_t index;
    VkResult acquired = vkAcquireNextImageKHR(gpu->device, gpu->swapchain, 0, gpu->acquired, VK_NULL_HANDLE, &index);
    if (acquired == VK_NOT_READY || acquired == VK_TIMEOUT) return LUME_BOX_SKIPPED;
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR || acquired == VK_ERROR_SURFACE_LOST_KHR) {
        gpu->window_changed = true;
        return LUME_BOX_SKIPPED;
    }
    if (acquired != VK_SUBOPTIMAL_KHR && acquired != VK_SUCCESS) return -1;
    if (box_vk_draw_warp(gpu, draw, index) != 0) {
        // Acquisition may have signaled the semaphore without a matching queue wait.
        gpu->window_changed = true;
        return -1;
    }
    VkSemaphore ready = gpu->swap_images[index].ready;
    uint64_t request_ns = gpu->timing_enabled ? monotonic_ns() : 0;
    VkResult status = vkQueuePresentKHR(gpu->queue, &(VkPresentInfoKHR){
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &ready,
        .swapchainCount = 1, .pSwapchains = &gpu->swapchain, .pImageIndices = &index,
    });
    if (status == VK_ERROR_OUT_OF_DATE_KHR || status == VK_ERROR_SURFACE_LOST_KHR) {
        gpu->window_changed = true;
        return LUME_BOX_SKIPPED;
    }
    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) return LUME_BOX_RENDER_ERROR;
    if (gpu->timing_enabled) {
        gpu->last_present_timing = gpu->scene_timing;
        gpu->last_present_timing.present_request_ns = request_ns;
    }
    return LUME_BOX_OK;
}

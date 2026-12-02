// SPDX-License-Identifier: GPL-3.0-only
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

#include "lume_box_android.h"

#define CHECK(call) do { \
    VkResult result = (call); \
    if (result != VK_SUCCESS) { \
        fprintf(stderr, "%s returned %d\n", #call, (int) result); \
        exit(1); \
    } \
} while (0)

static VkShaderModule load_module(VkDevice device, const char *path)
{
    FILE *file = fopen(path, "rb");
    if (!file || fseek(file, 0, SEEK_END)) exit(1);
    long size = ftell(file);
    if (size <= 0 || size % 4 || fseek(file, 0, SEEK_SET)) exit(1);
    uint32_t *code = malloc((size_t) size);
    if (!code || fread(code, 1, (size_t) size, file) != (size_t) size) exit(1);
    fclose(file);
    VkShaderModule module;
    CHECK(vkCreateShaderModule(device, &(VkShaderModuleCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = (size_t) size, .pCode = code,
    }, NULL, &module));
    free(code);
    return module;
}

static VkPhysicalDevice choose_device(VkInstance instance, uint32_t *family,
                                      VkChromaLocation *chroma)
{
    uint32_t count = 0;
    CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
    VkPhysicalDevice *physical = calloc(count, sizeof(*physical));
    if (!physical || !count) exit(1);
    CHECK(vkEnumeratePhysicalDevices(instance, &count, physical));
    VkPhysicalDevice selected = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < count && !selected; i++) {
        VkPhysicalDevice device = physical[i];
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(device, &properties);
        if (properties.apiVersion < VK_API_VERSION_1_1) continue;
        VkPhysicalDeviceSamplerYcbcrConversionFeatures conversion = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
        };
        VkPhysicalDeviceFeatures2 features = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &conversion,
        };
        vkGetPhysicalDeviceFeatures2(device, &features);
        VkFormatProperties format;
        vkGetPhysicalDeviceFormatProperties(device, VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, &format);
        VkFormatFeatureFlags bits = format.optimalTilingFeatures;
        if (!conversion.samplerYcbcrConversion || !(bits & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
            || !(bits & (VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT
                         | VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT))) continue;
        *chroma = bits & VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT
            ? VK_CHROMA_LOCATION_MIDPOINT : VK_CHROMA_LOCATION_COSITED_EVEN;
        uint32_t queues = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(device, &queues, NULL);
        VkQueueFamilyProperties *properties_per_queue = calloc(queues, sizeof(*properties_per_queue));
        if (!properties_per_queue) exit(1);
        vkGetPhysicalDeviceQueueFamilyProperties(device, &queues, properties_per_queue);
        for (uint32_t j = 0; j < queues; j++) {
            if (properties_per_queue[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                *family = j;
                selected = device;
                break;
            }
        }
        free(properties_per_queue);
    }
    free(physical);
    if (!selected) {
        fputs("A Vulkan 1.1 graphics device with sampled two-plane YCbCr is required.\n", stderr);
        exit(1);
    }
    return selected;
}

static void check_pipeline(VkDevice device, VkRenderPass pass, VkShaderModule vertex,
                           VkShaderModule fragment, int warp, VkSampler immutable,
                           uint32_t descriptors)
{
    const VkDescriptorSetLayoutBinding bindings[] = {
        { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
          immutable ? &immutable : NULL },
        { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayout set_layout;
    CHECK(vkCreateDescriptorSetLayout(device, &(VkDescriptorSetLayoutCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = warp ? 2 : 1, .pBindings = bindings,
    }, NULL, &set_layout));
    const VkDescriptorPoolSize pool_size = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, descriptors };
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(device, &(VkDescriptorPoolCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size,
    }, NULL, &pool));
    VkDescriptorSet set;
    CHECK(vkAllocateDescriptorSets(device, &(VkDescriptorSetAllocateInfo) {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout,
    }, &set));

    const VkPushConstantRange push = {
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | (warp ? 0 : VK_SHADER_STAGE_VERTEX_BIT),
        .size = warp ? sizeof(LumeBoxWarpPush) : sizeof(LumeBoxTilePush),
    };
    VkPipelineLayout layout;
    CHECK(vkCreatePipelineLayout(device, &(VkPipelineLayoutCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    }, NULL, &layout));
    const VkPipelineShaderStageCreateInfo stages[] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertex, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragment, .pName = "main" },
    };
    const VkVertexInputBindingDescription binding = {
        0, warp ? sizeof(LumeBoxWarpVertex) : sizeof(LumeBoxVertex), VK_VERTEX_INPUT_RATE_VERTEX,
    };
    const VkVertexInputAttributeDescription attributes[] = {
        { 0, 0, warp ? VK_FORMAT_R32G32_SFLOAT : VK_FORMAT_R32G32B32_SFLOAT, 0 },
        { 1, 0, VK_FORMAT_R32G32_SFLOAT,
          warp ? offsetof(LumeBoxWarpVertex, optical_uv) : offsetof(LumeBoxVertex, uv) },
    };
    const VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = !warp,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                        | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    const VkDynamicState dynamic[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
            .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = attributes,
        },
        .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        },
        .pViewportState = &(VkPipelineViewportStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1, .scissorCount = 1,
        },
        .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .lineWidth = 1.0f,
        },
        .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
        },
        .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .attachmentCount = 1, .pAttachments = &blend,
        },
        .pDynamicState = &(VkPipelineDynamicStateCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = 2, .pDynamicStates = dynamic,
        },
        .layout = layout, .renderPass = pass,
    }, NULL, &pipeline));
    puts(warp ? "Vulkan warp pipeline passed" :
         immutable ? "Vulkan YCbCr immutable sampler pipeline passed" : "Vulkan RGBA pipeline passed");
    vkDestroyPipeline(device, pipeline, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyDescriptorPool(device, pool, NULL);
    vkDestroyDescriptorSetLayout(device, set_layout, NULL);
}

int main(int argc, char **argv)
{
    if (argc != 5) {
        fputs("Expected tile.vert, tile.frag, warp.vert and warp.frag SPIR-V modules.\n", stderr);
        return 2;
    }
    VkInstance instance;
    CHECK(vkCreateInstance(&(VkInstanceCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo) {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1,
        },
    }, NULL, &instance));
    uint32_t family = 0;
    VkChromaLocation chroma;
    VkPhysicalDevice physical = choose_device(instance, &family, &chroma);
    VkDevice device;
    CHECK(vkCreateDevice(physical, &(VkDeviceCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &(VkPhysicalDeviceSamplerYcbcrConversionFeatures) {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
            .samplerYcbcrConversion = VK_TRUE,
        },
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &(VkDeviceQueueCreateInfo) {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &(float){1.0f},
        },
    }, NULL, &device));
    VkRenderPass pass;
    CHECK(vkCreateRenderPass(device, &(VkRenderPassCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &(VkAttachmentDescription) {
            .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        },
        .subpassCount = 1,
        .pSubpasses = &(VkSubpassDescription) {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
            .pColorAttachments = &(VkAttachmentReference) { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
        },
    }, NULL, &pass));

    const VkFormat format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    VkSamplerYcbcrConversionImageFormatProperties image_conversion = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES,
    };
    CHECK(vkGetPhysicalDeviceImageFormatProperties2(physical, &(VkPhysicalDeviceImageFormatInfo2) {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .format = format, .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
    }, &(VkImageFormatProperties2) {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &image_conversion,
    }));
    VkSamplerYcbcrConversion conversion;
    CHECK(vkCreateSamplerYcbcrConversion(device, &(VkSamplerYcbcrConversionCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
        .format = format, .ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601,
        .ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW, .xChromaOffset = chroma,
        .yChromaOffset = chroma, .chromaFilter = VK_FILTER_NEAREST,
    }, NULL, &conversion));
    VkSampler sampler;
    CHECK(vkCreateSampler(device, &(VkSamplerCreateInfo) {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = &(VkSamplerYcbcrConversionInfo) {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO, .conversion = conversion,
        },
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    }, NULL, &sampler));
    VkShaderModule shaders[4];
    for (int i = 0; i < 4; i++) shaders[i] = load_module(device, argv[i + 1]);
    check_pipeline(device, pass, shaders[0], shaders[1], 0, VK_NULL_HANDLE, 1);
    check_pipeline(device, pass, shaders[0], shaders[1], 0, sampler,
                   image_conversion.combinedImageSamplerDescriptorCount);
    check_pipeline(device, pass, shaders[2], shaders[3], 1, VK_NULL_HANDLE, 2);
    for (int i = 0; i < 4; i++) vkDestroyShaderModule(device, shaders[i], NULL);
    vkDestroySampler(device, sampler, NULL);
    vkDestroySamplerYcbcrConversion(device, conversion, NULL);
    vkDestroyRenderPass(device, pass, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return 0;
}

// SPDX-License-Identifier: GPL-3.0-only
//! Real Mesa lavapipe CPU-only Vulkan backend implementing `lume_render::vulkan::VulkanBackend`.
//!
//! Safety invariants:
//! - Refuses to load Vulkan unless `VK_ICD_FILENAMES` or `VK_DRIVER_FILES` explicitly selects a
//!   lavapipe (`lvp_icd*`) JSON manifest (guarantees host NVIDIA/discrete GPUs are never probed).
//! - Refuses any `VkPhysicalDevice` whose `device_type != VK_PHYSICAL_DEVICE_TYPE_CPU`.
//! - Executes both real `lume-render` graphics passes (`tile.vert/frag` -> `world_layer`/`head_layer`,
//!   then `warp.vert/frag` -> offscreen scanout image) and reads back RGBA8 pixels for deterministic
//!   verification.

use std::collections::{BTreeMap, BTreeSet};
use std::ffi::CStr;
use std::path::Path;
use std::slice;
use std::sync::Arc;

use ash::vk;
use lume_box_linux::drm_kms::OLED_BLACK_VOID_RGBA;
use lume_render::vulkan::{
    FrameDraw, ImageImport, TilePush, Vertex, VulkanBackend, WarpFrame, WarpVertex, TILE_FOCUSED,
    TILE_HEAD_LOCKED,
};
use lume_render::{LumeFrameDescriptor, LUME_FMT_RGBA8, LUME_HANDLE_CPU_SHM};

const VERTEX_BUFFER_BYTES: vk::DeviceSize = 512 * 1024;
const INDEX_BUFFER_BYTES: vk::DeviceSize = 256 * 1024;

#[derive(Clone, Debug, serde::Serialize)]
pub struct VulkanDeviceSummary {
    pub device_name: String,
    pub device_type: String,
    pub api_version: String,
    pub headless_surface_verified: bool,
    pub ext_external_memory_fd: bool,
    pub ext_external_memory_dma_buf: bool,
    pub ext_sampler_ycbcr_conversion: bool,
    pub ext_image_drm_format_modifier: bool,
}

#[derive(Clone, Debug, serde::Serialize)]
pub struct FramePixelStats {
    pub width: u32,
    pub height: u32,
    pub corner_oled_black_void: bool,
    pub black_void_fraction: f32,
    pub non_black_pixels: u64,
    pub left_region_rgb: [f32; 3],
    pub center_region_rgb: [f32; 3],
    pub right_region_rgb: [f32; 3],
    pub left_eye_non_black: u64,
    pub right_eye_non_black: u64,
}

/// Validates that the environment pins Vulkan strictly to a lavapipe software ICD manifest
/// so host discrete GPUs are never touched.
pub fn validate_lavapipe_icd_env(
    vk_icd_filenames: Option<&str>,
    vk_driver_files: Option<&str>,
) -> Result<String, String> {
    let selected = vk_driver_files
        .filter(|s| !s.trim().is_empty())
        .or_else(|| vk_icd_filenames.filter(|s| !s.trim().is_empty()))
        .ok_or_else(|| {
            "refusing to initialize Vulkan: set VK_ICD_FILENAMES and VK_DRIVER_FILES to lvp_icd*.json"
                .to_string()
        })?;
    for entry in selected.split(':') {
        let lower = entry.to_ascii_lowercase();
        if !(lower.contains("lvp_icd") || lower.contains("lavapipe")) {
            return Err(format!(
                "refusing non-lavapipe Vulkan ICD entry {entry:?}; only lavapipe is allowed"
            ));
        }
        if !Path::new(entry).is_file() {
            return Err(format!("lavapipe ICD manifest does not exist: {entry}"));
        }
    }
    Ok(selected.to_string())
}

pub fn load_spirv_words(path: &Path) -> Result<Vec<u32>, String> {
    let bytes = std::fs::read(path)
        .map_err(|e| format!("failed to read SPIR-V {}: {e}", path.display()))?;
    if bytes.len() < 20 || bytes.len() % 4 != 0 {
        return Err(format!(
            "invalid SPIR-V byte length {} in {}",
            bytes.len(),
            path.display()
        ));
    }
    let words: Vec<u32> = bytes
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    if words[0] != 0x0723_0203 {
        return Err(format!(
            "invalid SPIR-V magic 0x{:08x} in {}",
            words[0],
            path.display()
        ));
    }
    Ok(words)
}

pub struct ShaderPaths<'a> {
    pub tile_vert: &'a Path,
    pub tile_frag: &'a Path,
    pub warp_vert: &'a Path,
    pub warp_frag: &'a Path,
}

struct SharedVkDevice {
    _entry: ash::Entry,
    instance: ash::Instance,
    device: ash::Device,
    queue: vk::Queue,
    command_pool: vk::CommandPool,
    descriptor_pool: vk::DescriptorPool,
    sampler: vk::Sampler,
}

impl Drop for SharedVkDevice {
    fn drop(&mut self) {
        unsafe {
            let _ = self.device.device_wait_idle();
            self.device.destroy_sampler(self.sampler, None);
            self.device
                .destroy_descriptor_pool(self.descriptor_pool, None);
            self.device.destroy_command_pool(self.command_pool, None);
            self.device.destroy_device(None);
            self.instance.destroy_instance(None);
        }
    }
}

pub struct LavapipeImage {
    vk: Arc<SharedVkDevice>,
    image: vk::Image,
    memory: vk::DeviceMemory,
    view: vk::ImageView,
    descriptor_set: vk::DescriptorSet,
}

impl Drop for LavapipeImage {
    fn drop(&mut self) {
        unsafe {
            let _ = self
                .vk
                .device
                .free_descriptor_sets(self.vk.descriptor_pool, &[self.descriptor_set]);
            self.vk.device.destroy_image_view(self.view, None);
            self.vk.device.destroy_image(self.image, None);
            self.vk.device.free_memory(self.memory, None);
        }
    }
}

struct RenderTarget {
    image: vk::Image,
    memory: vk::DeviceMemory,
    view: vk::ImageView,
    framebuffer: vk::Framebuffer,
}

struct HostBuffer {
    buffer: vk::Buffer,
    memory: vk::DeviceMemory,
    size: vk::DeviceSize,
}

pub struct LavapipeFence {
    vk: Arc<SharedVkDevice>,
    fence: vk::Fence,
    cmd: vk::CommandBuffer,
}

impl Drop for LavapipeFence {
    fn drop(&mut self) {
        unsafe {
            let _ = self.vk.device.wait_for_fences(&[self.fence], true, u64::MAX);
            self.vk.device.destroy_fence(self.fence, None);
            self.vk
                .device
                .free_command_buffers(self.vk.command_pool, &[self.cmd]);
        }
    }
}

pub struct LavapipeVulkanBackend {
    vk: Arc<SharedVkDevice>,
    memory_props: vk::PhysicalDeviceMemoryProperties,
    summary: VulkanDeviceSummary,
    width: u32,
    height: u32,

    tile_desc_layout: vk::DescriptorSetLayout,
    tile_pipeline_layout: vk::PipelineLayout,
    tile_render_pass: vk::RenderPass,
    tile_pipeline: vk::Pipeline,

    warp_desc_layout: vk::DescriptorSetLayout,
    warp_pipeline_layout: vk::PipelineLayout,
    warp_render_pass: vk::RenderPass,
    warp_pipeline: vk::Pipeline,
    warp_desc_set: vk::DescriptorSet,

    world_target: RenderTarget,
    head_target: RenderTarget,
    scanout_target: RenderTarget,

    vertex_buf: HostBuffer,
    index_buf: HostBuffer,
    readback_buf: HostBuffer,

    fallback_texture: LavapipeImage,
    cpu_textures: BTreeMap<i64, (u32, u32, Vec<u8>)>,
    submitted_pass1_count: u64,
    submitted_warp_count: u64,
}

impl LavapipeVulkanBackend {
    pub fn new(width: u32, height: u32, shaders: ShaderPaths<'_>) -> Result<Self, String> {
        let icd_env = std::env::var("VK_ICD_FILENAMES").ok();
        let driver_env = std::env::var("VK_DRIVER_FILES").ok();
        validate_lavapipe_icd_env(icd_env.as_deref(), driver_env.as_deref())?;

        let tile_vert_spv = load_spirv_words(shaders.tile_vert)?;
        let tile_frag_spv = load_spirv_words(shaders.tile_frag)?;
        let warp_vert_spv = load_spirv_words(shaders.warp_vert)?;
        let warp_frag_spv = load_spirv_words(shaders.warp_frag)?;

        let entry =
            unsafe { ash::Entry::load() }.map_err(|e| format!("failed to load libvulkan: {e}"))?;

        let inst_ext_props = unsafe { entry.enumerate_instance_extension_properties(None) }
            .map_err(|e| format!("vkEnumerateInstanceExtensionProperties failed: {e}"))?;
        let inst_exts: BTreeSet<String> = inst_ext_props
            .iter()
            .filter_map(|p| {
                unsafe { CStr::from_ptr(p.extension_name.as_ptr()) }
                    .to_str()
                    .ok()
                    .map(ToOwned::to_owned)
            })
            .collect();

        let has_surface = inst_exts.contains("VK_KHR_surface");
        let has_headless = inst_exts.contains("VK_EXT_headless_surface");
        let mut enabled_inst_exts: Vec<*const i8> = Vec::new();
        if has_surface && has_headless {
            enabled_inst_exts.push(ash::khr::surface::NAME.as_ptr());
            enabled_inst_exts.push(ash::ext::headless_surface::NAME.as_ptr());
        }

        let app_name = CStr::from_bytes_with_nul(b"lume-virt-lavapipe-box\0").unwrap();
        let app_info = vk::ApplicationInfo::default()
            .application_name(app_name)
            .application_version(vk::make_api_version(0, 0, 1, 0))
            .engine_name(app_name)
            .engine_version(vk::make_api_version(0, 0, 1, 0))
            .api_version(vk::API_VERSION_1_2);
        let inst_ci = vk::InstanceCreateInfo::default()
            .application_info(&app_info)
            .enabled_extension_names(&enabled_inst_exts);
        let instance = unsafe { entry.create_instance(&inst_ci, None) }
            .map_err(|e| format!("vkCreateInstance failed: {e}"))?;

        let physical_devices = unsafe { instance.enumerate_physical_devices() }
            .map_err(|e| format!("vkEnumeratePhysicalDevices failed: {e}"))?;

        let mut chosen_pd: Option<(vk::PhysicalDevice, vk::PhysicalDeviceProperties)> = None;
        for pd in physical_devices {
            let props = unsafe { instance.get_physical_device_properties(pd) };
            if props.device_type == vk::PhysicalDeviceType::CPU {
                chosen_pd = Some((pd, props));
                break;
            }
        }
        let Some((pd, props)) = chosen_pd else {
            unsafe { instance.destroy_instance(None) };
            return Err(
                "no CPU Vulkan physical device (Mesa lavapipe) found; refusing GPU fallback"
                    .to_string(),
            );
        };

        let device_name = unsafe { CStr::from_ptr(props.device_name.as_ptr()) }
            .to_string_lossy()
            .into_owned();
        let api_version = format!(
            "{}.{}.{}",
            vk::api_version_major(props.api_version),
            vk::api_version_minor(props.api_version),
            vk::api_version_patch(props.api_version),
        );

        let dev_ext_props = unsafe { instance.enumerate_device_extension_properties(pd) }
            .map_err(|e| format!("vkEnumerateDeviceExtensionProperties failed: {e}"))?;
        let dev_exts: BTreeSet<String> = dev_ext_props
            .iter()
            .filter_map(|p| {
                unsafe { CStr::from_ptr(p.extension_name.as_ptr()) }
                    .to_str()
                    .ok()
                    .map(ToOwned::to_owned)
            })
            .collect();

        let qfamilies = unsafe { instance.get_physical_device_queue_family_properties(pd) };
        let queue_family_index = qfamilies
            .iter()
            .enumerate()
            .find(|(_, q)| {
                q.queue_flags
                    .contains(vk::QueueFlags::GRAPHICS | vk::QueueFlags::TRANSFER)
            })
            .map(|(idx, _)| idx as u32)
            .ok_or_else(|| "no graphics+transfer queue family on lavapipe".to_string())?;

        // Exercise VK_EXT_headless_surface creation + capability query if supported.
        let mut headless_surface_verified = false;
        if has_surface && has_headless {
            let headless_ext = ash::ext::headless_surface::Instance::new(&entry, &instance);
            let surface_ext = ash::khr::surface::Instance::new(&entry, &instance);
            let hs_ci = vk::HeadlessSurfaceCreateInfoEXT::default();
            if let Ok(surf) = unsafe { headless_ext.create_headless_surface(&hs_ci, None) } {
                let supported = unsafe {
                    surface_ext
                        .get_physical_device_surface_support(pd, queue_family_index, surf)
                        .unwrap_or(false)
                };
                let caps_ok = unsafe {
                    surface_ext
                        .get_physical_device_surface_capabilities(pd, surf)
                        .is_ok()
                };
                let fmts_ok = unsafe {
                    surface_ext
                        .get_physical_device_surface_formats(pd, surf)
                        .map(|f| !f.is_empty())
                        .unwrap_or(false)
                };
                unsafe { surface_ext.destroy_surface(surf, None) };
                headless_surface_verified = supported && caps_ok && fmts_ok;
            }
        }

        let summary = VulkanDeviceSummary {
            device_name,
            device_type: "CPU".to_string(),
            api_version,
            headless_surface_verified,
            ext_external_memory_fd: dev_exts.contains("VK_KHR_external_memory_fd"),
            ext_external_memory_dma_buf: dev_exts.contains("VK_EXT_external_memory_dma_buf"),
            ext_sampler_ycbcr_conversion: dev_exts.contains("VK_KHR_sampler_ycbcr_conversion"),
            ext_image_drm_format_modifier: dev_exts.contains("VK_EXT_image_drm_format_modifier"),
        };

        let priorities = [1.0f32];
        let queue_ci = [vk::DeviceQueueCreateInfo::default()
            .queue_family_index(queue_family_index)
            .queue_priorities(&priorities)];
        let dev_ci = vk::DeviceCreateInfo::default().queue_create_infos(&queue_ci);
        let device = unsafe { instance.create_device(pd, &dev_ci, None) }
            .map_err(|e| format!("vkCreateDevice failed: {e}"))?;
        let queue = unsafe { device.get_device_queue(queue_family_index, 0) };
        let memory_props = unsafe { instance.get_physical_device_memory_properties(pd) };

        let pool_ci = vk::CommandPoolCreateInfo::default()
            .queue_family_index(queue_family_index)
            .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER);
        let command_pool = unsafe { device.create_command_pool(&pool_ci, None) }
            .map_err(|e| format!("vkCreateCommandPool failed: {e}"))?;

        let desc_sizes = [vk::DescriptorPoolSize {
            ty: vk::DescriptorType::COMBINED_IMAGE_SAMPLER,
            descriptor_count: 128,
        }];
        let desc_pool_ci = vk::DescriptorPoolCreateInfo::default()
            .flags(vk::DescriptorPoolCreateFlags::FREE_DESCRIPTOR_SET)
            .max_sets(64)
            .pool_sizes(&desc_sizes);
        let descriptor_pool = unsafe { device.create_descriptor_pool(&desc_pool_ci, None) }
            .map_err(|e| format!("vkCreateDescriptorPool failed: {e}"))?;

        let sampler_ci = vk::SamplerCreateInfo::default()
            .mag_filter(vk::Filter::LINEAR)
            .min_filter(vk::Filter::LINEAR)
            .mipmap_mode(vk::SamplerMipmapMode::NEAREST)
            .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
            .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE)
            .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE);
        let sampler = unsafe { device.create_sampler(&sampler_ci, None) }
            .map_err(|e| format!("vkCreateSampler failed: {e}"))?;

        let shared = Arc::new(SharedVkDevice {
            _entry: entry,
            instance,
            device,
            queue,
            command_pool,
            descriptor_pool,
            sampler,
        });

        let tile_render_pass =
            create_color_render_pass(&shared.device, vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)?;
        let warp_render_pass =
            create_color_render_pass(&shared.device, vk::ImageLayout::TRANSFER_SRC_OPTIMAL)?;

        let tile_bindings = [vk::DescriptorSetLayoutBinding::default()
            .binding(0)
            .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
            .descriptor_count(1)
            .stage_flags(vk::ShaderStageFlags::FRAGMENT)];
        let tile_desc_layout = unsafe {
            shared.device.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&tile_bindings),
                None,
            )
        }
        .map_err(|e| format!("tile descriptor set layout failed: {e}"))?;

        let tile_push_range = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT)
            .offset(0)
            .size(std::mem::size_of::<TilePush>() as u32)];
        let tile_layouts = [tile_desc_layout];
        let tile_pipeline_layout = unsafe {
            shared.device.create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&tile_layouts)
                    .push_constant_ranges(&tile_push_range),
                None,
            )
        }
        .map_err(|e| format!("tile pipeline layout failed: {e}"))?;

        let tile_pipeline = create_tile_pipeline(
            &shared.device,
            tile_render_pass,
            tile_pipeline_layout,
            &tile_vert_spv,
            &tile_frag_spv,
        )?;

        let warp_bindings = [
            vk::DescriptorSetLayoutBinding::default()
                .binding(0)
                .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
                .descriptor_count(1)
                .stage_flags(vk::ShaderStageFlags::FRAGMENT),
            vk::DescriptorSetLayoutBinding::default()
                .binding(1)
                .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
                .descriptor_count(1)
                .stage_flags(vk::ShaderStageFlags::FRAGMENT),
        ];
        let warp_desc_layout = unsafe {
            shared.device.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&warp_bindings),
                None,
            )
        }
        .map_err(|e| format!("warp descriptor set layout failed: {e}"))?;

        let warp_push_range = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::FRAGMENT)
            .offset(0)
            .size(std::mem::size_of::<lume_render::vulkan::WarpPush>() as u32)];
        let warp_layouts = [warp_desc_layout];
        let warp_pipeline_layout = unsafe {
            shared.device.create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&warp_layouts)
                    .push_constant_ranges(&warp_push_range),
                None,
            )
        }
        .map_err(|e| format!("warp pipeline layout failed: {e}"))?;

        let warp_pipeline = create_warp_pipeline(
            &shared.device,
            warp_render_pass,
            warp_pipeline_layout,
            &warp_vert_spv,
            &warp_frag_spv,
        )?;

        let world_target = create_render_target(
            &shared.device,
            &memory_props,
            tile_render_pass,
            width,
            height,
            vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::SAMPLED,
        )?;
        let head_target = create_render_target(
            &shared.device,
            &memory_props,
            tile_render_pass,
            width,
            height,
            vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::SAMPLED,
        )?;
        let scanout_target = create_render_target(
            &shared.device,
            &memory_props,
            warp_render_pass,
            width,
            height,
            vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::TRANSFER_SRC,
        )?;

        let warp_set_layouts = [warp_desc_layout];
        let warp_desc_set = unsafe {
            shared.device.allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(shared.descriptor_pool)
                    .set_layouts(&warp_set_layouts),
            )
        }
        .map_err(|e| format!("allocate warp descriptor set failed: {e}"))?[0];

        let world_img_info = [vk::DescriptorImageInfo::default()
            .sampler(shared.sampler)
            .image_view(world_target.view)
            .image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)];
        let head_img_info = [vk::DescriptorImageInfo::default()
            .sampler(shared.sampler)
            .image_view(head_target.view)
            .image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)];
        let writes = [
            vk::WriteDescriptorSet::default()
                .dst_set(warp_desc_set)
                .dst_binding(0)
                .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
                .image_info(&world_img_info),
            vk::WriteDescriptorSet::default()
                .dst_set(warp_desc_set)
                .dst_binding(1)
                .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
                .image_info(&head_img_info),
        ];
        unsafe { shared.device.update_descriptor_sets(&writes, &[]) };

        let vertex_buf = create_host_buffer(
            &shared.device,
            &memory_props,
            VERTEX_BUFFER_BYTES,
            vk::BufferUsageFlags::VERTEX_BUFFER,
        )?;
        let index_buf = create_host_buffer(
            &shared.device,
            &memory_props,
            INDEX_BUFFER_BYTES,
            vk::BufferUsageFlags::INDEX_BUFFER,
        )?;
        let readback_bytes = u64::from(width) * u64::from(height) * 4;
        let readback_buf = create_host_buffer(
            &shared.device,
            &memory_props,
            readback_bytes,
            vk::BufferUsageFlags::TRANSFER_DST,
        )?;

        let fallback_pixels = [40u8, 44, 56, 255].repeat(4 * 4);
        let fallback_texture = upload_rgba_texture(
            Arc::clone(&shared),
            &memory_props,
            tile_desc_layout,
            4,
            4,
            &fallback_pixels,
        )?;

        Ok(Self {
            vk: shared,
            memory_props,
            summary,
            width,
            height,
            tile_desc_layout,
            tile_pipeline_layout,
            tile_render_pass,
            tile_pipeline,
            warp_desc_layout,
            warp_pipeline_layout,
            warp_render_pass,
            warp_pipeline,
            warp_desc_set,
            world_target,
            head_target,
            scanout_target,
            vertex_buf,
            index_buf,
            readback_buf,
            fallback_texture,
            cpu_textures: BTreeMap::new(),
            submitted_pass1_count: 0,
            submitted_warp_count: 0,
        })
    }

    pub fn summary(&self) -> &VulkanDeviceSummary {
        &self.summary
    }

    pub fn submitted_pass1_count(&self) -> u64 {
        self.submitted_pass1_count
    }

    pub fn submitted_warp_count(&self) -> u64 {
        self.submitted_warp_count
    }

    /// Registers CPU RGBA8 pixels keyed by `native_handle` for `LUME_HANDLE_CPU_SHM` imports.
    pub fn register_cpu_rgba_texture(&mut self, handle: i64, width: u32, height: u32, rgba: Vec<u8>) {
        self.cpu_textures.insert(handle, (width, height, rgba));
    }

    /// Executes Pass 2 (`warp.vert` + `warp.frag`) over `world_layer` and `head_layer` and
    /// reads back the rendered RGBA8 scanout pixels from Mesa lavapipe.
    pub fn execute_warp_and_readback(&mut self, warp: &WarpFrame<'_>) -> Result<Vec<u8>, String> {
        let mut vb_bytes: Vec<u8> = Vec::new();
        let mut ib_bytes: Vec<u8> = Vec::new();
        let mut eye_spans: Vec<(u64, u64, u32)> = Vec::with_capacity(warp.eyes.len());

        for eye in &warp.eyes {
            let v_off = vb_bytes.len() as u64;
            let i_off = ib_bytes.len() as u64;
            vb_bytes.extend_from_slice(as_raw_bytes(&eye.mesh.vertices));
            ib_bytes.extend_from_slice(as_raw_bytes(&eye.mesh.indices));
            eye_spans.push((v_off, i_off, eye.mesh.indices.len() as u32));
        }
        write_host_buffer(&self.vk.device, &self.vertex_buf, &vb_bytes)?;
        write_host_buffer(&self.vk.device, &self.index_buf, &ib_bytes)?;

        let cmd = allocate_primary_cmd(&self.vk.device, self.vk.command_pool)?;
        let fence = unsafe {
            self.vk
                .device
                .create_fence(&vk::FenceCreateInfo::default(), None)
        }
        .map_err(|e| format!("create warp fence failed: {e}"))?;

        unsafe {
            self.vk
                .device
                .begin_command_buffer(
                    cmd,
                    &vk::CommandBufferBeginInfo::default()
                        .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
                )
                .map_err(|e| format!("begin warp cmd failed: {e}"))?;

            let clear_values = [vk::ClearValue {
                color: vk::ClearColorValue {
                    float32: OLED_BLACK_VOID_RGBA,
                },
            }];
            let rp_begin = vk::RenderPassBeginInfo::default()
                .render_pass(self.warp_render_pass)
                .framebuffer(self.scanout_target.framebuffer)
                .render_area(vk::Rect2D {
                    offset: vk::Offset2D { x: 0, y: 0 },
                    extent: vk::Extent2D {
                        width: self.width,
                        height: self.height,
                    },
                })
                .clear_values(&clear_values);
            self.vk
                .device
                .cmd_begin_render_pass(cmd, &rp_begin, vk::SubpassContents::INLINE);
            self.vk
                .device
                .cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, self.warp_pipeline);
            self.vk.device.cmd_bind_descriptor_sets(
                cmd,
                vk::PipelineBindPoint::GRAPHICS,
                self.warp_pipeline_layout,
                0,
                &[self.warp_desc_set],
                &[],
            );

            for (eye, &(v_off, i_off, idx_count)) in warp.eyes.iter().zip(&eye_spans) {
                let [vx, vy, vw, vh] = eye.viewport;
                let viewport = [vk::Viewport {
                    x: vx as f32,
                    y: vy as f32,
                    width: vw as f32,
                    height: vh as f32,
                    min_depth: 0.0,
                    max_depth: 1.0,
                }];
                let scissor = [vk::Rect2D {
                    offset: vk::Offset2D {
                        x: vx as i32,
                        y: vy as i32,
                    },
                    extent: vk::Extent2D {
                        width: vw,
                        height: vh,
                    },
                }];
                self.vk.device.cmd_set_viewport(cmd, 0, &viewport);
                self.vk.device.cmd_set_scissor(cmd, 0, &scissor);
                self.vk.device.cmd_push_constants(
                    cmd,
                    self.warp_pipeline_layout,
                    vk::ShaderStageFlags::FRAGMENT,
                    0,
                    as_raw_bytes(slice::from_ref(&eye.push)),
                );
                self.vk
                    .device
                    .cmd_bind_vertex_buffers(cmd, 0, &[self.vertex_buf.buffer], &[v_off]);
                self.vk.device.cmd_bind_index_buffer(
                    cmd,
                    self.index_buf.buffer,
                    i_off,
                    vk::IndexType::UINT16,
                );
                self.vk.device.cmd_draw_indexed(cmd, idx_count, 1, 0, 0, 0);
            }

            self.vk.device.cmd_end_render_pass(cmd);

            let region = [vk::BufferImageCopy::default()
                .buffer_offset(0)
                .buffer_row_length(0)
                .buffer_image_height(0)
                .image_subresource(vk::ImageSubresourceLayers {
                    aspect_mask: vk::ImageAspectFlags::COLOR,
                    mip_level: 0,
                    base_array_layer: 0,
                    layer_count: 1,
                })
                .image_offset(vk::Offset3D { x: 0, y: 0, z: 0 })
                .image_extent(vk::Extent3D {
                    width: self.width,
                    height: self.height,
                    depth: 1,
                })];
            self.vk.device.cmd_copy_image_to_buffer(
                cmd,
                self.scanout_target.image,
                vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
                self.readback_buf.buffer,
                &region,
            );
            self.vk
                .device
                .end_command_buffer(cmd)
                .map_err(|e| format!("end warp cmd failed: {e}"))?;

            let cmds = [cmd];
            let submit = [vk::SubmitInfo::default().command_buffers(&cmds)];
            self.vk
                .device
                .queue_submit(self.vk.queue, &submit, fence)
                .map_err(|e| format!("warp queue_submit failed: {e}"))?;
            self.vk
                .device
                .wait_for_fences(&[fence], true, u64::MAX)
                .map_err(|e| format!("warp wait_for_fences failed: {e}"))?;
            self.vk.device.destroy_fence(fence, None);
            self.vk
                .device
                .free_command_buffers(self.vk.command_pool, &[cmd]);
        }

        self.submitted_warp_count += 1;
        read_host_buffer(&self.vk.device, &self.readback_buf)
    }
}

impl VulkanBackend for LavapipeVulkanBackend {
    type Image = LavapipeImage;
    type Fence = LavapipeFence;
    type Error = String;

    fn image_identity(&mut self, descriptor: &LumeFrameDescriptor) -> Option<u64> {
        if descriptor.handle_kind == LUME_HANDLE_CPU_SHM && descriptor.native_handle > 0 {
            Some(descriptor.native_handle as u64)
        } else {
            None
        }
    }

    fn import_image(&mut self, request: ImageImport<'_>) -> Result<Self::Image, Self::Error> {
        let desc = request.descriptor;
        if desc.format != LUME_FMT_RGBA8 {
            return Err(format!(
                "lavapipe harness expects RGBA8 textures, got format {}",
                desc.format
            ));
        }
        let (w, h, pixels) = self
            .cpu_textures
            .get(&desc.native_handle)
            .ok_or_else(|| format!("missing registered CPU texture handle {}", desc.native_handle))?;
        upload_rgba_texture(
            Arc::clone(&self.vk),
            &self.memory_props,
            self.tile_desc_layout,
            *w,
            *h,
            pixels,
        )
    }

    fn submit(&mut self, frame: &FrameDraw<'_, Self::Image>) -> Result<Self::Fence, Self::Error> {
        let mut vb_bytes: Vec<u8> = Vec::new();
        let mut ib_bytes: Vec<u8> = Vec::new();

        struct DrawRec {
            head_locked: bool,
            eye_viewport: [u32; 4],
            push: TilePush,
            desc_set: vk::DescriptorSet,
            v_off: u64,
            i_off: u64,
            idx_count: u32,
        }

        let mut draws: Vec<DrawRec> = Vec::new();
        for eye in frame.eyes {
            for tile in frame.tiles {
                let v_off = vb_bytes.len() as u64;
                let i_off = ib_bytes.len() as u64;
                vb_bytes.extend_from_slice(as_raw_bytes(&tile.mesh.vertices));
                ib_bytes.extend_from_slice(as_raw_bytes(&tile.mesh.indices));
                let desc_set = tile
                    .image()
                    .map(|(_, img)| img.descriptor_set)
                    .unwrap_or(self.fallback_texture.descriptor_set);
                draws.push(DrawRec {
                    head_locked: (tile.flags & TILE_HEAD_LOCKED) != 0,
                    eye_viewport: eye.viewport,
                    push: TilePush::new(eye, (tile.flags & TILE_FOCUSED) != 0),
                    desc_set,
                    v_off,
                    i_off,
                    idx_count: tile.mesh.indices.len() as u32,
                });
            }
        }
        write_host_buffer(&self.vk.device, &self.vertex_buf, &vb_bytes)?;
        write_host_buffer(&self.vk.device, &self.index_buf, &ib_bytes)?;

        let cmd = allocate_primary_cmd(&self.vk.device, self.vk.command_pool)?;
        let fence = unsafe {
            self.vk
                .device
                .create_fence(&vk::FenceCreateInfo::default(), None)
        }
        .map_err(|e| format!("create pass1 fence failed: {e}"))?;

        unsafe {
            self.vk
                .device
                .begin_command_buffer(
                    cmd,
                    &vk::CommandBufferBeginInfo::default()
                        .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
                )
                .map_err(|e| format!("begin pass1 cmd failed: {e}"))?;

            // Subpass 1a: world-locked tiles cleared to pure OLED black void [0, 0, 0, 1].
            let world_clear = [vk::ClearValue {
                color: vk::ClearColorValue {
                    float32: OLED_BLACK_VOID_RGBA,
                },
            }];
            let world_rp = vk::RenderPassBeginInfo::default()
                .render_pass(self.tile_render_pass)
                .framebuffer(self.world_target.framebuffer)
                .render_area(vk::Rect2D {
                    offset: vk::Offset2D { x: 0, y: 0 },
                    extent: vk::Extent2D {
                        width: self.width,
                        height: self.height,
                    },
                })
                .clear_values(&world_clear);
            self.vk
                .device
                .cmd_begin_render_pass(cmd, &world_rp, vk::SubpassContents::INLINE);
            self.vk
                .device
                .cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, self.tile_pipeline);
            for d in draws.iter().filter(|d| !d.head_locked) {
                record_tile_draw(
                    &self.vk.device,
                    cmd,
                    self.tile_pipeline_layout,
                    self.vertex_buf.buffer,
                    self.index_buf.buffer,
                    d.eye_viewport,
                    &d.push,
                    d.desc_set,
                    d.v_off,
                    d.i_off,
                    d.idx_count,
                );
            }
            self.vk.device.cmd_end_render_pass(cmd);

            // Subpass 1b: head-locked layer cleared to transparent [0, 0, 0, 0].
            let head_clear = [vk::ClearValue {
                color: vk::ClearColorValue {
                    float32: [0.0, 0.0, 0.0, 0.0],
                },
            }];
            let head_rp = vk::RenderPassBeginInfo::default()
                .render_pass(self.tile_render_pass)
                .framebuffer(self.head_target.framebuffer)
                .render_area(vk::Rect2D {
                    offset: vk::Offset2D { x: 0, y: 0 },
                    extent: vk::Extent2D {
                        width: self.width,
                        height: self.height,
                    },
                })
                .clear_values(&head_clear);
            self.vk
                .device
                .cmd_begin_render_pass(cmd, &head_rp, vk::SubpassContents::INLINE);
            self.vk
                .device
                .cmd_bind_pipeline(cmd, vk::PipelineBindPoint::GRAPHICS, self.tile_pipeline);
            for d in draws.iter().filter(|d| d.head_locked) {
                record_tile_draw(
                    &self.vk.device,
                    cmd,
                    self.tile_pipeline_layout,
                    self.vertex_buf.buffer,
                    self.index_buf.buffer,
                    d.eye_viewport,
                    &d.push,
                    d.desc_set,
                    d.v_off,
                    d.i_off,
                    d.idx_count,
                );
            }
            self.vk.device.cmd_end_render_pass(cmd);

            self.vk
                .device
                .end_command_buffer(cmd)
                .map_err(|e| format!("end pass1 cmd failed: {e}"))?;

            let cmds = [cmd];
            let submit = [vk::SubmitInfo::default().command_buffers(&cmds)];
            self.vk
                .device
                .queue_submit(self.vk.queue, &submit, fence)
                .map_err(|e| format!("pass1 queue_submit failed: {e}"))?;
            // Wait synchronously on software lavapipe so prepare_warp immediately sees the completed layer.
            self.vk
                .device
                .wait_for_fences(&[fence], true, u64::MAX)
                .map_err(|e| format!("pass1 wait_for_fences failed: {e}"))?;
        }

        self.submitted_pass1_count += 1;
        Ok(LavapipeFence {
            vk: Arc::clone(&self.vk),
            fence,
            cmd,
        })
    }

    fn fence_complete(&mut self, fence: &Self::Fence) -> Result<bool, Self::Error> {
        unsafe { self.vk.device.get_fence_status(fence.fence) }
            .map_err(|e| format!("vkGetFenceStatus failed: {e}"))
    }

    fn wait_idle(&mut self) {
        unsafe {
            let _ = self.vk.device.device_wait_idle();
        }
    }
}

impl Drop for LavapipeVulkanBackend {
    fn drop(&mut self) {
        unsafe {
            let _ = self.vk.device.device_wait_idle();
            destroy_host_buffer(&self.vk.device, &self.readback_buf);
            destroy_host_buffer(&self.vk.device, &self.index_buf);
            destroy_host_buffer(&self.vk.device, &self.vertex_buf);
            let _ = self
                .vk
                .device
                .free_descriptor_sets(self.vk.descriptor_pool, &[self.warp_desc_set]);
            destroy_render_target(&self.vk.device, &self.scanout_target);
            destroy_render_target(&self.vk.device, &self.head_target);
            destroy_render_target(&self.vk.device, &self.world_target);
            self.vk.device.destroy_pipeline(self.warp_pipeline, None);
            self.vk
                .device
                .destroy_pipeline_layout(self.warp_pipeline_layout, None);
            self.vk
                .device
                .destroy_descriptor_set_layout(self.warp_desc_layout, None);
            self.vk
                .device
                .destroy_render_pass(self.warp_render_pass, None);
            self.vk.device.destroy_pipeline(self.tile_pipeline, None);
            self.vk
                .device
                .destroy_pipeline_layout(self.tile_pipeline_layout, None);
            self.vk
                .device
                .destroy_descriptor_set_layout(self.tile_desc_layout, None);
            self.vk
                .device
                .destroy_render_pass(self.tile_render_pass, None);
        }
    }
}

#[allow(clippy::too_many_arguments)]
unsafe fn record_tile_draw(
    device: &ash::Device,
    cmd: vk::CommandBuffer,
    layout: vk::PipelineLayout,
    vb: vk::Buffer,
    ib: vk::Buffer,
    eye_viewport: [u32; 4],
    push: &TilePush,
    desc_set: vk::DescriptorSet,
    v_off: u64,
    i_off: u64,
    idx_count: u32,
) {
    let [vx, vy, vw, vh] = eye_viewport;
    let viewport = [vk::Viewport {
        x: vx as f32,
        y: vy as f32,
        width: vw as f32,
        height: vh as f32,
        min_depth: 0.0,
        max_depth: 1.0,
    }];
    let scissor = [vk::Rect2D {
        offset: vk::Offset2D {
            x: vx as i32,
            y: vy as i32,
        },
        extent: vk::Extent2D {
            width: vw,
            height: vh,
        },
    }];
    unsafe {
        device.cmd_set_viewport(cmd, 0, &viewport);
        device.cmd_set_scissor(cmd, 0, &scissor);
        device.cmd_bind_descriptor_sets(
            cmd,
            vk::PipelineBindPoint::GRAPHICS,
            layout,
            0,
            &[desc_set],
            &[],
        );
        device.cmd_push_constants(
            cmd,
            layout,
            vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT,
            0,
            as_raw_bytes(slice::from_ref(push)),
        );
        device.cmd_bind_vertex_buffers(cmd, 0, &[vb], &[v_off]);
        device.cmd_bind_index_buffer(cmd, ib, i_off, vk::IndexType::UINT16);
        device.cmd_draw_indexed(cmd, idx_count, 1, 0, 0, 0);
    }
}

pub fn analyze_rgba_frame(width: u32, height: u32, rgba: &[u8]) -> Result<FramePixelStats, String> {
    let expected = width as usize * height as usize * 4;
    if rgba.len() != expected || width < 4 || height < 4 {
        return Err(format!(
            "invalid RGBA buffer length {} for {}x{}",
            rgba.len(),
            width,
            height
        ));
    }
    let pixel = |x: u32, y: u32| -> [u8; 4] {
        let off = (y as usize * width as usize + x as usize) * 4;
        [rgba[off], rgba[off + 1], rgba[off + 2], rgba[off + 3]]
    };
    let corners = [
        pixel(0, 0),
        pixel(width - 1, 0),
        pixel(0, height - 1),
        pixel(width - 1, height - 1),
    ];
    let corner_oled_black_void = corners.iter().all(|c| c[0] == 0 && c[1] == 0 && c[2] == 0);

    let mut black_count = 0u64;
    let mut non_black = 0u64;
    let mut left_eye_non_black = 0u64;
    let mut right_eye_non_black = 0u64;
    let half_w = width / 2;

    for y in 0..height {
        for x in 0..width {
            let p = pixel(x, y);
            if p[0] == 0 && p[1] == 0 && p[2] == 0 {
                black_count += 1;
            } else {
                non_black += 1;
                if x < half_w {
                    left_eye_non_black += 1;
                } else {
                    right_eye_non_black += 1;
                }
            }
        }
    }

    let mean_rgb_band = |x0: u32, x1: u32, y0: u32, y1: u32| -> [f32; 3] {
        let mut sums = [0u64; 3];
        let mut n = 0u64;
        for y in y0..y1 {
            for x in x0..x1 {
                let p = pixel(x, y);
                if p[0] != 0 || p[1] != 0 || p[2] != 0 {
                    sums[0] += u64::from(p[0]);
                    sums[1] += u64::from(p[1]);
                    sums[2] += u64::from(p[2]);
                    n += 1;
                }
            }
        }
        if n == 0 {
            return [0.0; 3];
        }
        [
            sums[0] as f32 / n as f32,
            sums[1] as f32 / n as f32,
            sums[2] as f32 / n as f32,
        ]
    };

    let y0 = height / 4;
    let y1 = (height * 3) / 4;
    let third = width / 3;
    let total = u64::from(width) * u64::from(height);
    Ok(FramePixelStats {
        width,
        height,
        corner_oled_black_void,
        black_void_fraction: black_count as f32 / total as f32,
        non_black_pixels: non_black,
        left_region_rgb: mean_rgb_band(0, third, y0, y1),
        center_region_rgb: mean_rgb_band(third, third * 2, y0, y1),
        right_region_rgb: mean_rgb_band(third * 2, width, y0, y1),
        left_eye_non_black,
        right_eye_non_black,
    })
}

pub fn count_changed_pixels(a: &[u8], b: &[u8]) -> usize {
    a.chunks_exact(4)
        .zip(b.chunks_exact(4))
        .filter(|(pa, pb)| pa != pb)
        .count()
}

fn as_raw_bytes<T>(items: &[T]) -> &[u8] {
    unsafe { slice::from_raw_parts(items.as_ptr().cast::<u8>(), std::mem::size_of_val(items)) }
}

fn find_memory_type(
    props: &vk::PhysicalDeviceMemoryProperties,
    type_bits: u32,
    flags: vk::MemoryPropertyFlags,
) -> Result<u32, String> {
    for i in 0..props.memory_type_count {
        if (type_bits & (1 << i)) != 0
            && props.memory_types[i as usize].property_flags.contains(flags)
        {
            return Ok(i);
        }
    }
    Err(format!(
        "no matching Vulkan memory type (bits=0x{type_bits:x}, flags=0x{:x})",
        flags.as_raw()
    ))
}

fn allocate_primary_cmd(
    device: &ash::Device,
    pool: vk::CommandPool,
) -> Result<vk::CommandBuffer, String> {
    let ai = vk::CommandBufferAllocateInfo::default()
        .command_pool(pool)
        .level(vk::CommandBufferLevel::PRIMARY)
        .command_buffer_count(1);
    unsafe { device.allocate_command_buffers(&ai) }
        .map(|mut v| v.remove(0))
        .map_err(|e| format!("allocate_command_buffers failed: {e}"))
}

fn create_host_buffer(
    device: &ash::Device,
    mem_props: &vk::PhysicalDeviceMemoryProperties,
    size: vk::DeviceSize,
    usage: vk::BufferUsageFlags,
) -> Result<HostBuffer, String> {
    let ci = vk::BufferCreateInfo::default()
        .size(size)
        .usage(usage)
        .sharing_mode(vk::SharingMode::EXCLUSIVE);
    let buffer = unsafe { device.create_buffer(&ci, None) }
        .map_err(|e| format!("create_buffer failed: {e}"))?;
    let req = unsafe { device.get_buffer_memory_requirements(buffer) };
    let mem_type = find_memory_type(
        mem_props,
        req.memory_type_bits,
        vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
    )?;
    let alloc = vk::MemoryAllocateInfo::default()
        .allocation_size(req.size)
        .memory_type_index(mem_type);
    let memory = unsafe { device.allocate_memory(&alloc, None) }
        .map_err(|e| format!("allocate buffer memory failed: {e}"))?;
    unsafe { device.bind_buffer_memory(buffer, memory, 0) }
        .map_err(|e| format!("bind_buffer_memory failed: {e}"))?;
    Ok(HostBuffer {
        buffer,
        memory,
        size,
    })
}

fn write_host_buffer(device: &ash::Device, buf: &HostBuffer, data: &[u8]) -> Result<(), String> {
    if data.len() as vk::DeviceSize > buf.size {
        return Err(format!(
            "host buffer overflow: {} > {}",
            data.len(),
            buf.size
        ));
    }
    if data.is_empty() {
        return Ok(());
    }
    unsafe {
        let ptr = device
            .map_memory(buf.memory, 0, data.len() as vk::DeviceSize, vk::MemoryMapFlags::empty())
            .map_err(|e| format!("map_memory write failed: {e}"))?;
        std::ptr::copy_nonoverlapping(data.as_ptr(), ptr.cast::<u8>(), data.len());
        device.unmap_memory(buf.memory);
    }
    Ok(())
}

fn read_host_buffer(device: &ash::Device, buf: &HostBuffer) -> Result<Vec<u8>, String> {
    let mut out = vec![0u8; buf.size as usize];
    unsafe {
        let ptr = device
            .map_memory(buf.memory, 0, buf.size, vk::MemoryMapFlags::empty())
            .map_err(|e| format!("map_memory read failed: {e}"))?;
        std::ptr::copy_nonoverlapping(ptr.cast::<u8>(), out.as_mut_ptr(), out.len());
        device.unmap_memory(buf.memory);
    }
    Ok(out)
}

unsafe fn destroy_host_buffer(device: &ash::Device, buf: &HostBuffer) {
    unsafe {
        device.destroy_buffer(buf.buffer, None);
        device.free_memory(buf.memory, None);
    }
}

fn create_color_render_pass(
    device: &ash::Device,
    final_layout: vk::ImageLayout,
) -> Result<vk::RenderPass, String> {
    let attachments = [vk::AttachmentDescription::default()
        .format(vk::Format::R8G8B8A8_UNORM)
        .samples(vk::SampleCountFlags::TYPE_1)
        .load_op(vk::AttachmentLoadOp::CLEAR)
        .store_op(vk::AttachmentStoreOp::STORE)
        .stencil_load_op(vk::AttachmentLoadOp::DONT_CARE)
        .stencil_store_op(vk::AttachmentStoreOp::DONT_CARE)
        .initial_layout(vk::ImageLayout::UNDEFINED)
        .final_layout(final_layout)];
    let color_refs = [vk::AttachmentReference {
        attachment: 0,
        layout: vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL,
    }];
    let subpasses = [vk::SubpassDescription::default()
        .pipeline_bind_point(vk::PipelineBindPoint::GRAPHICS)
        .color_attachments(&color_refs)];
    let (dst_stage, dst_access) = if final_layout == vk::ImageLayout::TRANSFER_SRC_OPTIMAL {
        (vk::PipelineStageFlags::TRANSFER, vk::AccessFlags::TRANSFER_READ)
    } else {
        (
            vk::PipelineStageFlags::FRAGMENT_SHADER,
            vk::AccessFlags::SHADER_READ,
        )
    };
    let deps = [vk::SubpassDependency::default()
        .src_subpass(0)
        .dst_subpass(vk::SUBPASS_EXTERNAL)
        .src_stage_mask(vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT)
        .src_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
        .dst_stage_mask(dst_stage)
        .dst_access_mask(dst_access)];
    let ci = vk::RenderPassCreateInfo::default()
        .attachments(&attachments)
        .subpasses(&subpasses)
        .dependencies(&deps);
    unsafe { device.create_render_pass(&ci, None) }
        .map_err(|e| format!("create_render_pass failed: {e}"))
}

fn create_render_target(
    device: &ash::Device,
    mem_props: &vk::PhysicalDeviceMemoryProperties,
    render_pass: vk::RenderPass,
    width: u32,
    height: u32,
    usage: vk::ImageUsageFlags,
) -> Result<RenderTarget, String> {
    let img_ci = vk::ImageCreateInfo::default()
        .image_type(vk::ImageType::TYPE_2D)
        .format(vk::Format::R8G8B8A8_UNORM)
        .extent(vk::Extent3D {
            width,
            height,
            depth: 1,
        })
        .mip_levels(1)
        .array_layers(1)
        .samples(vk::SampleCountFlags::TYPE_1)
        .tiling(vk::ImageTiling::OPTIMAL)
        .usage(usage)
        .sharing_mode(vk::SharingMode::EXCLUSIVE)
        .initial_layout(vk::ImageLayout::UNDEFINED);
    let image = unsafe { device.create_image(&img_ci, None) }
        .map_err(|e| format!("create_image target failed: {e}"))?;
    let req = unsafe { device.get_image_memory_requirements(image) };
    let mem_type = find_memory_type(
        mem_props,
        req.memory_type_bits,
        vk::MemoryPropertyFlags::DEVICE_LOCAL,
    )?;
    let memory = unsafe {
        device.allocate_memory(
            &vk::MemoryAllocateInfo::default()
                .allocation_size(req.size)
                .memory_type_index(mem_type),
            None,
        )
    }
    .map_err(|e| format!("allocate target memory failed: {e}"))?;
    unsafe { device.bind_image_memory(image, memory, 0) }
        .map_err(|e| format!("bind target memory failed: {e}"))?;
    let view = unsafe {
        device.create_image_view(
            &vk::ImageViewCreateInfo::default()
                .image(image)
                .view_type(vk::ImageViewType::TYPE_2D)
                .format(vk::Format::R8G8B8A8_UNORM)
                .subresource_range(vk::ImageSubresourceRange {
                    aspect_mask: vk::ImageAspectFlags::COLOR,
                    base_mip_level: 0,
                    level_count: 1,
                    base_array_layer: 0,
                    layer_count: 1,
                }),
            None,
        )
    }
    .map_err(|e| format!("create target image view failed: {e}"))?;
    let views = [view];
    let framebuffer = unsafe {
        device.create_framebuffer(
            &vk::FramebufferCreateInfo::default()
                .render_pass(render_pass)
                .attachments(&views)
                .width(width)
                .height(height)
                .layers(1),
            None,
        )
    }
    .map_err(|e| format!("create_framebuffer failed: {e}"))?;
    Ok(RenderTarget {
        image,
        memory,
        view,
        framebuffer,
    })
}

unsafe fn destroy_render_target(device: &ash::Device, t: &RenderTarget) {
    unsafe {
        device.destroy_framebuffer(t.framebuffer, None);
        device.destroy_image_view(t.view, None);
        device.destroy_image(t.image, None);
        device.free_memory(t.memory, None);
    }
}

fn upload_rgba_texture(
    vk_ctx: Arc<SharedVkDevice>,
    mem_props: &vk::PhysicalDeviceMemoryProperties,
    desc_layout: vk::DescriptorSetLayout,
    width: u32,
    height: u32,
    rgba: &[u8],
) -> Result<LavapipeImage, String> {
    let expected = width as usize * height as usize * 4;
    if rgba.len() != expected {
        return Err(format!(
            "texture size mismatch: got {}, expected {} for {}x{}",
            rgba.len(),
            expected,
            width,
            height
        ));
    }
    let staging = create_host_buffer(
        &vk_ctx.device,
        mem_props,
        expected as vk::DeviceSize,
        vk::BufferUsageFlags::TRANSFER_SRC,
    )?;
    write_host_buffer(&vk_ctx.device, &staging, rgba)?;

    let img_ci = vk::ImageCreateInfo::default()
        .image_type(vk::ImageType::TYPE_2D)
        .format(vk::Format::R8G8B8A8_UNORM)
        .extent(vk::Extent3D {
            width,
            height,
            depth: 1,
        })
        .mip_levels(1)
        .array_layers(1)
        .samples(vk::SampleCountFlags::TYPE_1)
        .tiling(vk::ImageTiling::OPTIMAL)
        .usage(vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::SAMPLED)
        .sharing_mode(vk::SharingMode::EXCLUSIVE)
        .initial_layout(vk::ImageLayout::UNDEFINED);
    let image = unsafe { vk_ctx.device.create_image(&img_ci, None) }
        .map_err(|e| format!("create texture image failed: {e}"))?;
    let req = unsafe { vk_ctx.device.get_image_memory_requirements(image) };
    let mem_type = find_memory_type(
        mem_props,
        req.memory_type_bits,
        vk::MemoryPropertyFlags::DEVICE_LOCAL,
    )?;
    let memory = unsafe {
        vk_ctx.device.allocate_memory(
            &vk::MemoryAllocateInfo::default()
                .allocation_size(req.size)
                .memory_type_index(mem_type),
            None,
        )
    }
    .map_err(|e| format!("allocate texture memory failed: {e}"))?;
    unsafe { vk_ctx.device.bind_image_memory(image, memory, 0) }
        .map_err(|e| format!("bind texture memory failed: {e}"))?;

    let cmd = allocate_primary_cmd(&vk_ctx.device, vk_ctx.command_pool)?;
    unsafe {
        vk_ctx
            .device
            .begin_command_buffer(
                cmd,
                &vk::CommandBufferBeginInfo::default()
                    .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
            )
            .map_err(|e| format!("begin upload cmd failed: {e}"))?;

        let subrange = vk::ImageSubresourceRange {
            aspect_mask: vk::ImageAspectFlags::COLOR,
            base_mip_level: 0,
            level_count: 1,
            base_array_layer: 0,
            layer_count: 1,
        };
        let to_dst = [vk::ImageMemoryBarrier::default()
            .old_layout(vk::ImageLayout::UNDEFINED)
            .new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .image(image)
            .subresource_range(subrange)
            .src_access_mask(vk::AccessFlags::empty())
            .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE)];
        vk_ctx.device.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::TOP_OF_PIPE,
            vk::PipelineStageFlags::TRANSFER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &to_dst,
        );
        let region = [vk::BufferImageCopy::default()
            .image_subresource(vk::ImageSubresourceLayers {
                aspect_mask: vk::ImageAspectFlags::COLOR,
                mip_level: 0,
                base_array_layer: 0,
                layer_count: 1,
            })
            .image_extent(vk::Extent3D {
                width,
                height,
                depth: 1,
            })];
        vk_ctx.device.cmd_copy_buffer_to_image(
            cmd,
            staging.buffer,
            image,
            vk::ImageLayout::TRANSFER_DST_OPTIMAL,
            &region,
        );
        let to_read = [vk::ImageMemoryBarrier::default()
            .old_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
            .new_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)
            .src_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .dst_queue_family_index(vk::QUEUE_FAMILY_IGNORED)
            .image(image)
            .subresource_range(subrange)
            .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
            .dst_access_mask(vk::AccessFlags::SHADER_READ)];
        vk_ctx.device.cmd_pipeline_barrier(
            cmd,
            vk::PipelineStageFlags::TRANSFER,
            vk::PipelineStageFlags::FRAGMENT_SHADER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &to_read,
        );
        vk_ctx
            .device
            .end_command_buffer(cmd)
            .map_err(|e| format!("end upload cmd failed: {e}"))?;
        let cmds = [cmd];
        vk_ctx
            .device
            .queue_submit(
                vk_ctx.queue,
                &[vk::SubmitInfo::default().command_buffers(&cmds)],
                vk::Fence::null(),
            )
            .map_err(|e| format!("upload queue_submit failed: {e}"))?;
        vk_ctx
            .device
            .queue_wait_idle(vk_ctx.queue)
            .map_err(|e| format!("upload queue_wait_idle failed: {e}"))?;
        vk_ctx
            .device
            .free_command_buffers(vk_ctx.command_pool, &[cmd]);
        destroy_host_buffer(&vk_ctx.device, &staging);
    }

    let view = unsafe {
        vk_ctx.device.create_image_view(
            &vk::ImageViewCreateInfo::default()
                .image(image)
                .view_type(vk::ImageViewType::TYPE_2D)
                .format(vk::Format::R8G8B8A8_UNORM)
                .subresource_range(vk::ImageSubresourceRange {
                    aspect_mask: vk::ImageAspectFlags::COLOR,
                    base_mip_level: 0,
                    level_count: 1,
                    base_array_layer: 0,
                    layer_count: 1,
                }),
            None,
        )
    }
    .map_err(|e| format!("create texture image view failed: {e}"))?;

    let layouts = [desc_layout];
    let descriptor_set = unsafe {
        vk_ctx.device.allocate_descriptor_sets(
            &vk::DescriptorSetAllocateInfo::default()
                .descriptor_pool(vk_ctx.descriptor_pool)
                .set_layouts(&layouts),
        )
    }
    .map_err(|e| format!("allocate tile descriptor set failed: {e}"))?[0];

    let img_info = [vk::DescriptorImageInfo::default()
        .sampler(vk_ctx.sampler)
        .image_view(view)
        .image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)];
    let writes = [vk::WriteDescriptorSet::default()
        .dst_set(descriptor_set)
        .dst_binding(0)
        .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
        .image_info(&img_info)];
    unsafe { vk_ctx.device.update_descriptor_sets(&writes, &[]) };

    Ok(LavapipeImage {
        vk: vk_ctx,
        image,
        memory,
        view,
        descriptor_set,
    })
}

fn create_tile_pipeline(
    device: &ash::Device,
    render_pass: vk::RenderPass,
    layout: vk::PipelineLayout,
    vert_spv: &[u32],
    frag_spv: &[u32],
) -> Result<vk::Pipeline, String> {
    let vert = unsafe {
        device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(vert_spv), None)
    }
    .map_err(|e| format!("tile vert shader module failed: {e}"))?;
    let frag = unsafe {
        device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(frag_spv), None)
    }
    .map_err(|e| format!("tile frag shader module failed: {e}"))?;

    let entry = CStr::from_bytes_with_nul(b"main\0").unwrap();
    let stages = [
        vk::PipelineShaderStageCreateInfo::default()
            .stage(vk::ShaderStageFlags::VERTEX)
            .module(vert)
            .name(entry),
        vk::PipelineShaderStageCreateInfo::default()
            .stage(vk::ShaderStageFlags::FRAGMENT)
            .module(frag)
            .name(entry),
    ];
    let bindings = [vk::VertexInputBindingDescription {
        binding: 0,
        stride: std::mem::size_of::<Vertex>() as u32,
        input_rate: vk::VertexInputRate::VERTEX,
    }];
    let attrs = [
        vk::VertexInputAttributeDescription {
            location: 0,
            binding: 0,
            format: vk::Format::R32G32B32_SFLOAT,
            offset: 0,
        },
        vk::VertexInputAttributeDescription {
            location: 1,
            binding: 0,
            format: vk::Format::R32G32_SFLOAT,
            offset: 12,
        },
    ];
    let blend_att = [vk::PipelineColorBlendAttachmentState::default()
        .blend_enable(true)
        .src_color_blend_factor(vk::BlendFactor::ONE)
        .dst_color_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA)
        .color_blend_op(vk::BlendOp::ADD)
        .src_alpha_blend_factor(vk::BlendFactor::ONE)
        .dst_alpha_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA)
        .alpha_blend_op(vk::BlendOp::ADD)
        .color_write_mask(vk::ColorComponentFlags::RGBA)];
    let res = build_graphics_pipeline(
        device,
        render_pass,
        layout,
        &stages,
        &bindings,
        &attrs,
        &blend_att,
    );
    unsafe {
        device.destroy_shader_module(frag, None);
        device.destroy_shader_module(vert, None);
    }
    res
}

fn create_warp_pipeline(
    device: &ash::Device,
    render_pass: vk::RenderPass,
    layout: vk::PipelineLayout,
    vert_spv: &[u32],
    frag_spv: &[u32],
) -> Result<vk::Pipeline, String> {
    let vert = unsafe {
        device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(vert_spv), None)
    }
    .map_err(|e| format!("warp vert shader module failed: {e}"))?;
    let frag = unsafe {
        device.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(frag_spv), None)
    }
    .map_err(|e| format!("warp frag shader module failed: {e}"))?;

    let entry = CStr::from_bytes_with_nul(b"main\0").unwrap();
    let stages = [
        vk::PipelineShaderStageCreateInfo::default()
            .stage(vk::ShaderStageFlags::VERTEX)
            .module(vert)
            .name(entry),
        vk::PipelineShaderStageCreateInfo::default()
            .stage(vk::ShaderStageFlags::FRAGMENT)
            .module(frag)
            .name(entry),
    ];
    let bindings = [vk::VertexInputBindingDescription {
        binding: 0,
        stride: std::mem::size_of::<WarpVertex>() as u32,
        input_rate: vk::VertexInputRate::VERTEX,
    }];
    let attrs = [
        vk::VertexInputAttributeDescription {
            location: 0,
            binding: 0,
            format: vk::Format::R32G32_SFLOAT,
            offset: 0,
        },
        vk::VertexInputAttributeDescription {
            location: 1,
            binding: 0,
            format: vk::Format::R32G32_SFLOAT,
            offset: 8,
        },
    ];
    let blend_att = [vk::PipelineColorBlendAttachmentState::default()
        .blend_enable(false)
        .color_write_mask(vk::ColorComponentFlags::RGBA)];
    let res = build_graphics_pipeline(
        device,
        render_pass,
        layout,
        &stages,
        &bindings,
        &attrs,
        &blend_att,
    );
    unsafe {
        device.destroy_shader_module(frag, None);
        device.destroy_shader_module(vert, None);
    }
    res
}

fn build_graphics_pipeline(
    device: &ash::Device,
    render_pass: vk::RenderPass,
    layout: vk::PipelineLayout,
    stages: &[vk::PipelineShaderStageCreateInfo<'_>],
    bindings: &[vk::VertexInputBindingDescription],
    attrs: &[vk::VertexInputAttributeDescription],
    blend_att: &[vk::PipelineColorBlendAttachmentState],
) -> Result<vk::Pipeline, String> {
    let vi = vk::PipelineVertexInputStateCreateInfo::default()
        .vertex_binding_descriptions(bindings)
        .vertex_attribute_descriptions(attrs);
    let ia = vk::PipelineInputAssemblyStateCreateInfo::default()
        .topology(vk::PrimitiveTopology::TRIANGLE_LIST);
    let vp = vk::PipelineViewportStateCreateInfo::default()
        .viewport_count(1)
        .scissor_count(1);
    let rast = vk::PipelineRasterizationStateCreateInfo::default()
        .polygon_mode(vk::PolygonMode::FILL)
        .cull_mode(vk::CullModeFlags::NONE)
        .front_face(vk::FrontFace::COUNTER_CLOCKWISE)
        .line_width(1.0);
    let ms = vk::PipelineMultisampleStateCreateInfo::default()
        .rasterization_samples(vk::SampleCountFlags::TYPE_1);
    let cb = vk::PipelineColorBlendStateCreateInfo::default().attachments(blend_att);
    let dyn_states = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR];
    let ds = vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dyn_states);

    let ci = [vk::GraphicsPipelineCreateInfo::default()
        .stages(stages)
        .vertex_input_state(&vi)
        .input_assembly_state(&ia)
        .viewport_state(&vp)
        .rasterization_state(&rast)
        .multisample_state(&ms)
        .color_blend_state(&cb)
        .dynamic_state(&ds)
        .layout(layout)
        .render_pass(render_pass)
        .subpass(0)];
    unsafe { device.create_graphics_pipelines(vk::PipelineCache::null(), &ci, None) }
        .map(|mut v| v.remove(0))
        .map_err(|(_, e)| format!("create_graphics_pipelines failed: {e}"))
}

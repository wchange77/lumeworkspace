//! Feature-gated Vulkan entry points. The host supplies native windows and Vulkan dispatch.

use std::ffi::CStr;
use std::ptr::NonNull;

use ash::{prelude::VkResult, vk, Entry, Instance};

use crate::{
    LUME_HANDLE_AHARDWAREBUFFER, LUME_HANDLE_DMABUF_FD, LUME_HANDLE_DXGI_SHARED,
    LUME_HANDLE_IOSURFACE,
};

pub enum NativeSurface<'a> {
    Android(NonNull<vk::ANativeWindow>),
    Win32 {
        hinstance: vk::HINSTANCE,
        hwnd: vk::HWND,
    },
    Metal(NonNull<vk::CAMetalLayer>),
    DisplayPlane(&'a vk::DisplaySurfaceCreateInfoKHR<'a>),
}

impl NativeSurface<'_> {
    pub fn instance_extension(&self) -> &'static CStr {
        match self {
            Self::Android(_) => ash::khr::android_surface::NAME,
            Self::Win32 { .. } => ash::khr::win32_surface::NAME,
            Self::Metal(_) => ash::ext::metal_surface::NAME,
            Self::DisplayPlane(_) => ash::khr::display::NAME,
        }
    }

    /// The preferred Contract 1 handle and device extensions for importing it.
    pub fn external_memory(&self) -> (u32, &'static [&'static CStr]) {
        match self {
            Self::Android(_) => (
                LUME_HANDLE_AHARDWAREBUFFER,
                &[
                    ash::android::external_memory_android_hardware_buffer::NAME,
                    ash::ext::queue_family_foreign::NAME,
                ],
            ),
            Self::Win32 { .. } => (
                LUME_HANDLE_DXGI_SHARED,
                &[ash::khr::external_memory_win32::NAME],
            ),
            Self::Metal(_) => (LUME_HANDLE_IOSURFACE, &[ash::ext::metal_objects::NAME]),
            Self::DisplayPlane(_) => (
                LUME_HANDLE_DMABUF_FD,
                &[
                    ash::khr::external_memory_fd::NAME,
                    ash::ext::external_memory_dma_buf::NAME,
                ],
            ),
        }
    }

    /// The returned surface is owned by the caller and destroyed with VK_KHR_surface.
    ///
    /// # Safety
    ///
    /// The instance must enable VK_KHR_surface and this surface's extension.
    /// The host must keep the native window, layer or display valid for the
    /// lifetime of the surface and call this on the matching platform.
    pub unsafe fn create(&self, entry: &Entry, instance: &Instance) -> VkResult<vk::SurfaceKHR> {
        match self {
            Self::Android(window) => {
                let info = vk::AndroidSurfaceCreateInfoKHR::default().window(window.as_ptr());
                unsafe {
                    ash::khr::android_surface::Instance::new(entry, instance)
                        .create_android_surface(&info, None)
                }
            }
            Self::Win32 { hinstance, hwnd } => {
                let info = vk::Win32SurfaceCreateInfoKHR::default()
                    .hinstance(*hinstance)
                    .hwnd(*hwnd);
                unsafe {
                    ash::khr::win32_surface::Instance::new(entry, instance)
                        .create_win32_surface(&info, None)
                }
            }
            Self::Metal(layer) => {
                let info = vk::MetalSurfaceCreateInfoEXT::default().layer(layer.as_ptr());
                unsafe {
                    ash::ext::metal_surface::Instance::new(entry, instance)
                        .create_metal_surface(&info, None)
                }
            }
            Self::DisplayPlane(info) => unsafe {
                ash::khr::display::Instance::new(entry, instance)
                    .create_display_plane_surface(info, None)
            },
        }
    }
}

pub struct AndroidBufferProperties {
    pub allocation_size: vk::DeviceSize,
    pub memory_type_bits: u32,
    pub format: vk::AndroidHardwareBufferFormatPropertiesANDROID<'static>,
}

impl AndroidBufferProperties {
    /// Chain the same external format to image creation and sampler conversion.
    pub fn external_format(&self) -> Option<vk::ExternalFormatANDROID<'static>> {
        (self.format.format == vk::Format::UNDEFINED && self.format.external_format != 0).then(
            || vk::ExternalFormatANDROID::default().external_format(self.format.external_format),
        )
    }

    /// Uses the driver's component swizzles, color model, range and chroma offsets.
    /// For external formats, the returned information borrows the supplied chain storage.
    pub fn ycbcr_conversion_info<'a>(
        &self,
        external: &'a mut vk::ExternalFormatANDROID<'static>,
    ) -> vk::SamplerYcbcrConversionCreateInfo<'a> {
        let format = &self.format;
        let filter = if format
            .format_features
            .contains(vk::FormatFeatureFlags::SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER)
        {
            vk::Filter::LINEAR
        } else {
            vk::Filter::NEAREST
        };
        let info = vk::SamplerYcbcrConversionCreateInfo::default()
            .format(format.format)
            .components(format.sampler_ycbcr_conversion_components)
            .ycbcr_model(format.suggested_ycbcr_model)
            .ycbcr_range(format.suggested_ycbcr_range)
            .x_chroma_offset(format.suggested_x_chroma_offset)
            .y_chroma_offset(format.suggested_y_chroma_offset)
            .chroma_filter(filter);
        match self.external_format() {
            Some(value) => {
                *external = value;
                info.push_next(external)
            }
            None => info,
        }
    }
}

/// Queries properties while the producer keeps the AHardwareBuffer alive.
///
/// # Safety
///
/// The device dispatch must have VK_ANDROID_external_memory_android_hardware_buffer
/// enabled and the pointer must refer to a valid buffer with GPU usage.
pub unsafe fn android_buffer_properties(
    device: &ash::android::external_memory_android_hardware_buffer::Device,
    buffer: NonNull<vk::AHardwareBuffer>,
) -> VkResult<AndroidBufferProperties> {
    let mut format = vk::AndroidHardwareBufferFormatPropertiesANDROID::default();
    let (allocation_size, memory_type_bits) = {
        let mut memory =
            vk::AndroidHardwareBufferPropertiesANDROID::default().push_next(&mut format);
        unsafe { device.get_android_hardware_buffer_properties(buffer.as_ptr(), &mut memory) }?;
        (memory.allocation_size, memory.memory_type_bits)
    };
    Ok(AndroidBufferProperties {
        allocation_size,
        memory_type_bits,
        format,
    })
}

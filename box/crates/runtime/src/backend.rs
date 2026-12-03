use std::ffi::c_void;
use std::ptr;

use lume_render::vulkan::{EyeView, FrameDraw, ImageImport, Sampling, Vertex, VulkanBackend};
use lume_render::LumeFrameDescriptor;

type AllocationId = unsafe extern "C" fn(*mut c_void, *const LumeFrameDescriptor) -> u64;
type ImportImage =
    unsafe extern "C" fn(*mut c_void, *const LumeFrameDescriptor, u32, *mut u64) -> i32;
type Submit = unsafe extern "C" fn(*mut c_void, *const LumeBoxDraw, *mut u64) -> i32;
type FenceStatus = unsafe extern "C" fn(*mut c_void, u64) -> i32;
type ResourceDrop = unsafe extern "C" fn(*mut c_void, u64);
type WaitIdle = unsafe extern "C" fn(*mut c_void);
type SetWindow = unsafe extern "C" fn(*mut c_void, *mut c_void) -> i32;

#[repr(C)]
pub struct LumeBoxTileDraw {
    pub tile_id: u32,
    pub flags: u32,
    pub image: u64,
    pub frame: *const LumeFrameDescriptor,
    pub vertices: *const Vertex,
    pub vertex_count: u32,
    pub indices: *const u16,
    pub index_count: u32,
}

#[repr(C)]
pub struct LumeBoxDraw {
    pub vsync_ns: u64,
    pub scanout_midpoint_ns: u64,
    pub eyes: *const EyeView,
    pub eye_count: u32,
    pub tiles: *const LumeBoxTileDraw,
    pub tile_count: u32,
}

#[derive(Clone, Copy)]
#[repr(C)]
pub struct LumeBoxGpu {
    pub context: *mut c_void,
    pub allocation_id: Option<AllocationId>,
    pub import_image: Option<ImportImage>,
    pub destroy_image: Option<ResourceDrop>,
    pub submit: Option<Submit>,
    pub fence_status: Option<FenceStatus>,
    pub destroy_fence: Option<ResourceDrop>,
    pub wait_idle: Option<WaitIdle>,
    pub set_window: Option<SetWindow>,
}

pub(crate) struct GpuResource {
    context: *mut c_void,
    id: u64,
    release: ResourceDrop,
}

impl Drop for GpuResource {
    fn drop(&mut self) {
        unsafe { (self.release)(self.context, self.id) };
    }
}

pub(crate) struct CBackend {
    context: *mut c_void,
    allocation_id: Option<AllocationId>,
    import_image: ImportImage,
    destroy_image: ResourceDrop,
    submit: Submit,
    fence_status: FenceStatus,
    destroy_fence: ResourceDrop,
    wait_idle: WaitIdle,
    #[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
    set_window: SetWindow,
    #[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
    window: Option<WindowRef>,
}

impl CBackend {
    pub(crate) fn new(table: LumeBoxGpu) -> Option<Self> {
        Some(Self {
            context: table.context,
            allocation_id: table.allocation_id,
            import_image: table.import_image?,
            destroy_image: table.destroy_image?,
            submit: table.submit?,
            fence_status: table.fence_status?,
            destroy_fence: table.destroy_fence?,
            wait_idle: table.wait_idle?,
            #[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
            set_window: table.set_window?,
            #[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
            window: None,
        })
    }

    /// Final teardown consumes the reference even when the host reports failure.
    pub(crate) fn finish_window(&mut self) -> Result<(), ()> {
        #[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
        if let Some(_window) = self.window.take() {
            return self.unbind_window();
        }
        Ok(())
    }

    #[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
    fn unbind_window(&self) -> Result<(), ()> {
        let status = unsafe { (self.set_window)(self.context, ptr::null_mut()) };
        if status == 0 {
            Ok(())
        } else {
            Err(())
        }
    }

    #[cfg(test)]
    pub(crate) unsafe fn set_test_window(
        &mut self,
        window: *mut c_void,
        release: unsafe extern "C" fn(*mut c_void),
    ) {
        self.window = Some(WindowRef { window, release });
    }
}

impl VulkanBackend for CBackend {
    type Image = GpuResource;
    type Fence = GpuResource;
    type Error = ();

    fn image_identity(&mut self, descriptor: &LumeFrameDescriptor) -> Option<u64> {
        let allocation_id = self.allocation_id?;
        let id = unsafe { allocation_id(self.context, descriptor) };
        (id != 0).then_some(id)
    }

    fn import_image(&mut self, request: ImageImport<'_>) -> Result<Self::Image, ()> {
        let mut id = 0;
        let sampling = match request.sampling {
            Sampling::Rgba => 0,
            Sampling::Ycbcr => 1,
        };
        let status =
            unsafe { (self.import_image)(self.context, request.descriptor, sampling, &mut id) };
        if status != 0 || id == 0 {
            return Err(());
        }
        Ok(GpuResource {
            id,
            context: self.context,
            release: self.destroy_image,
        })
    }

    fn submit(&mut self, frame: &FrameDraw<'_, Self::Image>) -> Result<Self::Fence, ()> {
        #[cfg(all(feature = "native-vulkan", target_os = "android"))]
        if self.window.is_none() {
            return Err(());
        }
        let tiles: Vec<_> = frame
            .tiles
            .iter()
            .map(|tile| {
                let (frame, image) = tile.image().map_or((ptr::null(), 0), |(desc, image)| {
                    (ptr::from_ref(desc), image.id)
                });
                LumeBoxTileDraw {
                    tile_id: tile.tile_id,
                    flags: tile.flags,
                    image,
                    frame,
                    vertices: tile.mesh.vertices.as_ptr(),
                    vertex_count: tile.mesh.vertices.len() as u32,
                    indices: tile.mesh.indices.as_ptr(),
                    index_count: tile.mesh.indices.len() as u32,
                }
            })
            .collect();
        let draw = LumeBoxDraw {
            vsync_ns: frame.plan.vsync_ns,
            scanout_midpoint_ns: frame.plan.scanout_midpoint_ns,
            eyes: frame.eyes.as_ptr(),
            eye_count: frame.eyes.len() as u32,
            tiles: tiles.as_ptr(),
            tile_count: tiles.len() as u32,
        };
        let mut id = 0;
        let status = unsafe { (self.submit)(self.context, &draw, &mut id) };
        if status != 0 || id == 0 {
            self.wait_idle();
            return Err(());
        }
        Ok(GpuResource {
            id,
            context: self.context,
            release: self.destroy_fence,
        })
    }

    fn fence_complete(&mut self, fence: &Self::Fence) -> Result<bool, ()> {
        match unsafe { (self.fence_status)(self.context, fence.id) } {
            0 => Ok(false),
            1 => Ok(true),
            _ => Err(()),
        }
    }

    fn wait_idle(&mut self) {
        unsafe { (self.wait_idle)(self.context) };
    }
}

#[cfg(all(feature = "native-vulkan", target_os = "android"))]
impl CBackend {
    pub(crate) unsafe fn attach_window(&mut self, window: *mut c_void) -> Result<(), ()> {
        if self.window.is_some() {
            return Err(());
        }
        unsafe { ANativeWindow_acquire(window) };
        let reference = WindowRef {
            window,
            release: ANativeWindow_release,
        };
        let status = unsafe { (self.set_window)(self.context, window) };
        if status != 0 {
            return Err(());
        }
        self.window = Some(reference);
        Ok(())
    }

    pub(crate) fn detach_window(&mut self) -> Result<(), ()> {
        if self.window.is_some() {
            self.unbind_window()?;
            self.window = None;
        }
        Ok(())
    }
}

#[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
impl Drop for CBackend {
    fn drop(&mut self) {
        if self.window.is_some() {
            self.wait_idle();
            let _ = self.finish_window();
        }
    }
}

#[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
struct WindowRef {
    window: *mut c_void,
    release: unsafe extern "C" fn(*mut c_void),
}

#[cfg(any(test, all(feature = "native-vulkan", target_os = "android")))]
impl Drop for WindowRef {
    fn drop(&mut self) {
        unsafe { (self.release)(self.window) };
    }
}

#[cfg(all(feature = "native-vulkan", target_os = "android"))]
#[link(name = "android")]
extern "C" {
    fn ANativeWindow_acquire(window: *mut c_void);
    fn ANativeWindow_release(window: *mut c_void);
}

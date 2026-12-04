use core::ffi::c_void;

pub const LUME_FRAME_INGRESS_ABI_VERSION: u32 = 2;

pub const LUME_FMT_NV12: u32 = 1;
pub const LUME_FMT_P010: u32 = 2;
pub const LUME_FMT_BGRA8: u32 = 3;
pub const LUME_FMT_RGBA8: u32 = 4;

pub const LUME_HANDLE_DMABUF_FD: u32 = 1;
pub const LUME_HANDLE_DXGI_SHARED: u32 = 2;
pub const LUME_HANDLE_IOSURFACE: u32 = 3;
pub const LUME_HANDLE_CPU_SHM: u32 = 4;
pub const LUME_HANDLE_AHARDWAREBUFFER: u32 = 5;

pub type FrameRelease = unsafe extern "C" fn(ctx: *mut c_void, frame_seq: u64);

/// Contract 1 descriptor. The C enums use 32-bit integers here so that ingress
/// can reject unknown discriminants before handing a descriptor to the renderer.
#[repr(C)]
#[derive(Debug, Default)]
pub struct LumeFrameDescriptor {
    pub tile_id: u32,
    pub frame_seq: u64,
    pub capture_ts_us: u64,
    pub decode_done_ts_us: u64,
    pub width: u32,
    pub height: u32,
    pub stride: [u32; 2],
    pub offset: [u32; 2],
    pub modifier: u64,
    pub format: u32,
    pub handle_kind: u32,
    pub native_handle: i64,
    pub release_cb: Option<FrameRelease>,
    pub release_ctx: *mut c_void,
    pub media_pts_us: u64,
}

impl LumeFrameDescriptor {
    /// Checks the descriptor fields before the backend interprets the handle.
    pub fn is_valid(&self) -> bool {
        if self.width == 0 || self.height == 0 || self.stride[0] == 0 {
            return false;
        }
        let valid_format = match self.format {
            LUME_FMT_NV12 | LUME_FMT_P010 => self.stride[1] != 0,
            LUME_FMT_BGRA8 | LUME_FMT_RGBA8 => true,
            _ => false,
        };
        let valid_handle = match self.handle_kind {
            LUME_HANDLE_DMABUF_FD => self.native_handle >= 0,
            LUME_HANDLE_AHARDWAREBUFFER => self.native_handle != 0,
            LUME_HANDLE_DXGI_SHARED | LUME_HANDLE_IOSURFACE | LUME_HANDLE_CPU_SHM => true,
            _ => false,
        };
        valid_format && valid_handle
    }
}

/// Unique ownership of the descriptor's retirement action on the render thread.
#[derive(Debug)]
pub struct FrameLease(LumeFrameDescriptor);

impl FrameLease {
    /// Takes ownership of a ready descriptor, including its release callback.
    ///
    /// # Safety
    ///
    /// Any callback and context must be valid for one call on this thread when
    /// the lease is dropped, even if it is dropped without submission. The
    /// caller transfers that call exclusively and the callback must return
    /// promptly without unwinding. A checkout from the C frame pool must use
    /// a callback that returns the checkout token to the pool.
    pub unsafe fn from_descriptor(descriptor: LumeFrameDescriptor) -> Self {
        Self(descriptor)
    }

    pub(crate) fn descriptor(&self) -> &LumeFrameDescriptor {
        &self.0
    }
}

impl Drop for FrameLease {
    fn drop(&mut self) {
        if let Some(release) = self.0.release_cb {
            // The constructor grants this lease exactly one callback invocation.
            unsafe { release(self.0.release_ctx, self.0.frame_seq) };
        }
    }
}

#[cfg(all(test, target_pointer_width = "64"))]
mod tests {
    use super::LumeFrameDescriptor;
    use core::mem::{align_of, offset_of, size_of};

    #[test]
    fn descriptor_matches_the_64_bit_c_layout() {
        assert_eq!(size_of::<LumeFrameDescriptor>(), 104);
        assert_eq!(align_of::<LumeFrameDescriptor>(), 8);
        assert_eq!(
            [
                offset_of!(LumeFrameDescriptor, tile_id),
                offset_of!(LumeFrameDescriptor, frame_seq),
                offset_of!(LumeFrameDescriptor, capture_ts_us),
                offset_of!(LumeFrameDescriptor, decode_done_ts_us),
                offset_of!(LumeFrameDescriptor, width),
                offset_of!(LumeFrameDescriptor, height),
                offset_of!(LumeFrameDescriptor, stride),
                offset_of!(LumeFrameDescriptor, offset),
                offset_of!(LumeFrameDescriptor, modifier),
                offset_of!(LumeFrameDescriptor, format),
                offset_of!(LumeFrameDescriptor, handle_kind),
                offset_of!(LumeFrameDescriptor, native_handle),
                offset_of!(LumeFrameDescriptor, release_cb),
                offset_of!(LumeFrameDescriptor, release_ctx),
                offset_of!(LumeFrameDescriptor, media_pts_us),
            ],
            [0, 8, 16, 24, 32, 36, 40, 48, 56, 64, 68, 72, 80, 88, 96]
        );
    }
}

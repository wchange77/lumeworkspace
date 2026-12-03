use std::cell::Cell;
use std::ffi::c_void;
use std::rc::Rc;

use lume_render::{FrameLease, LumeFrameDescriptor};

#[repr(C)]
pub struct LumeFramePool {
    _opaque: [u8; 0],
}

pub type LumeFrameToken = u64;
pub type ConsumeLatest =
    unsafe extern "C" fn(*mut LumeFramePool, *mut LumeFrameDescriptor, *mut LumeFrameToken) -> i32;
pub type ReleaseFrame = unsafe extern "C" fn(*mut LumeFramePool, LumeFrameToken) -> i32;

#[derive(Clone, Copy)]
#[repr(C)]
pub struct LumeBoxFrameSource {
    pub pool: *mut LumeFramePool,
    pub consume_latest: Option<ConsumeLatest>,
    pub release_frame: Option<ReleaseFrame>,
}

pub(crate) struct FrameSource {
    pool: *mut LumeFramePool,
    consume_latest: ConsumeLatest,
    release_frame: ReleaseFrame,
    #[cfg(unix)]
    pub(crate) saw_disconnect: bool,
}

impl FrameSource {
    pub(crate) fn new(table: LumeBoxFrameSource) -> Option<Self> {
        if table.pool.is_null() {
            return None;
        }
        Some(Self {
            pool: table.pool,
            consume_latest: table.consume_latest?,
            release_frame: table.release_frame?,
            #[cfg(unix)]
            saw_disconnect: false,
        })
    }

    /// The runtime's registration contract keeps the pool and callbacks alive.
    pub(crate) fn consume(
        &self,
        tile_id: u32,
        counts: &Rc<TokenCounts>,
    ) -> Result<Option<FrameLease>, ()> {
        let mut descriptor = LumeFrameDescriptor::default();
        let mut token = 0;
        match unsafe { (self.consume_latest)(self.pool, &mut descriptor, &mut token) } {
            0 if token != 0 => {}
            1 => return Ok(None),
            _ => return Err(()),
        }
        let valid_frame = descriptor.tile_id == tile_id && descriptor.is_valid();
        let retirement = Box::new(Retirement {
            pool: self.pool,
            release_frame: self.release_frame,
            token,
            counts: Rc::clone(counts),
        });
        // The pool owns the producer callback and invokes it when the token returns.
        descriptor.release_cb = Some(return_token);
        descriptor.release_ctx = Box::into_raw(retirement).cast();
        let lease = unsafe { FrameLease::from_descriptor(descriptor) };
        if !valid_frame {
            return Err(());
        }
        Ok(Some(lease))
    }
}

#[derive(Default)]
pub(crate) struct TokenCounts {
    pub released: Cell<u64>,
    pub failed: Cell<u64>,
}

struct Retirement {
    pool: *mut LumeFramePool,
    release_frame: ReleaseFrame,
    token: LumeFrameToken,
    counts: Rc<TokenCounts>,
}

unsafe extern "C" fn return_token(context: *mut c_void, _: u64) {
    let _ = crate::ffi::ffi_status(|| unsafe { retire(context) });
}

unsafe fn retire(context: *mut c_void) -> i32 {
    // FrameLease owns exactly one invocation for this allocation.
    let retirement = unsafe { Box::from_raw(context.cast::<Retirement>()) };
    let status = unsafe { (retirement.release_frame)(retirement.pool, retirement.token) };
    let counter = if status == 0 {
        &retirement.counts.released
    } else {
        &retirement.counts.failed
    };
    counter.set(counter.get().saturating_add(1));
    status
}

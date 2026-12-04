// SPDX-License-Identifier: GPL-3.0-only
//! End-to-end per-tile latency feedback matching Contract 5 (`LumeTileLatencyReport`).

use std::collections::BTreeMap;
use std::ffi::c_void;

/// Hard ceiling matching `LUME_AUDIO_MAX_TILE_LATENCY_US` in `box/audio/include/lume_audio_bus.h`.
pub const LUME_AUDIO_MAX_TILE_LATENCY_US: u32 = 500_000;

/// Contract 5 per-tile end-to-end latency report injected into the 48 kHz audio mixer.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct LumeTileLatencyReport {
    pub tile_id: u32,
    pub decode_ready_us: u32,
    pub sensor_to_scanout_us: u32,
    pub tile_latency_us: u32,
}

/// Optional C callback hook compatible with `lume_audio_bus_report_tile_latency`.
pub type TileLatencyReportFn =
    unsafe extern "C" fn(ctx: *mut c_void, report: *const LumeTileLatencyReport) -> i32;

/// Pure calculation + dispatch tracker for per-tile Contract 5 latency feedback.
#[derive(Default)]
pub struct TileLatencyFeedback {
    latest: BTreeMap<u32, LumeTileLatencyReport>,
    rust_hook: Option<Box<dyn FnMut(LumeTileLatencyReport)>>,
    c_hook: Option<(TileLatencyReportFn, *mut c_void)>,
}

impl TileLatencyFeedback {
    pub fn new() -> Self {
        Self::default()
    }

    /// Synthesizes a Contract 5 `LumeTileLatencyReport`:
    /// `tile_latency_us = clamp(decode_ready_us + sensor_to_scanout_ns / 1000, 0, 500_000)`.
    pub fn compute(
        tile_id: u32,
        decode_ready_us: u32,
        sensor_to_scanout_ns: u64,
    ) -> LumeTileLatencyReport {
        let sensor_us_u64 = sensor_to_scanout_ns / 1_000;
        let sensor_to_scanout_us = sensor_us_u64.min(u64::from(u32::MAX)) as u32;
        let total_us = u64::from(decode_ready_us).saturating_add(sensor_us_u64);
        let tile_latency_us = total_us.min(u64::from(LUME_AUDIO_MAX_TILE_LATENCY_US)) as u32;
        LumeTileLatencyReport {
            tile_id,
            decode_ready_us,
            sensor_to_scanout_us,
            tile_latency_us,
        }
    }

    /// Installs a safe Rust listener invoked on every valid `report_tile()` call.
    pub fn set_callback(&mut self, hook: impl FnMut(LumeTileLatencyReport) + 'static) {
        self.rust_hook = Some(Box::new(hook));
    }

    /// Installs a C callback hook (e.g., forwarding directly to `lume_audio_bus_report_tile_latency`).
    ///
    /// # Safety
    /// `ctx` must remain valid for every invocation until cleared or dropped, and `cb` must not unwind.
    pub unsafe fn set_c_callback(&mut self, cb: TileLatencyReportFn, ctx: *mut c_void) {
        self.c_hook = Some((cb, ctx));
    }

    pub fn clear_c_callback(&mut self) {
        self.c_hook = None;
    }

    /// Computes, caches, and dispatches a latency report for `tile_id` (ignores `tile_id == 0`).
    /// Returns `Err(status)` if the C hook returns a non-zero status code.
    pub fn report_tile(
        &mut self,
        tile_id: u32,
        decode_ready_us: u32,
        sensor_to_scanout_ns: u64,
    ) -> Result<Option<LumeTileLatencyReport>, i32> {
        if tile_id == 0 {
            return Ok(None);
        }
        let report = Self::compute(tile_id, decode_ready_us, sensor_to_scanout_ns);
        self.latest.insert(tile_id, report);
        if let Some(hook) = &mut self.rust_hook {
            hook(report);
        }
        if let Some((cb, ctx)) = self.c_hook {
            let status = unsafe { cb(ctx, &report) };
            if status != 0 {
                return Err(status);
            }
        }
        Ok(Some(report))
    }

    pub fn latest(&self, tile_id: u32) -> Option<LumeTileLatencyReport> {
        self.latest.get(&tile_id).copied()
    }

    pub fn remove_tile(&mut self, tile_id: u32) {
        self.latest.remove(&tile_id);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::RefCell;
    use std::mem::{align_of, offset_of, size_of};
    use std::rc::Rc;

    #[test]
    fn report_layout_matches_contract5_c_struct() {
        assert_eq!(size_of::<LumeTileLatencyReport>(), 16);
        assert_eq!(align_of::<LumeTileLatencyReport>(), 4);
        assert_eq!(offset_of!(LumeTileLatencyReport, tile_id), 0);
        assert_eq!(offset_of!(LumeTileLatencyReport, decode_ready_us), 4);
        assert_eq!(offset_of!(LumeTileLatencyReport, sensor_to_scanout_us), 8);
        assert_eq!(offset_of!(LumeTileLatencyReport, tile_latency_us), 12);
    }

    #[test]
    fn compute_combines_and_clamps_to_500ms_ceiling() {
        let normal = TileLatencyFeedback::compute(3, 18_250, 12_500_999);
        assert_eq!(
            normal,
            LumeTileLatencyReport {
                tile_id: 3,
                decode_ready_us: 18_250,
                sensor_to_scanout_us: 12_500,
                tile_latency_us: 30_750,
            }
        );

        let clamped = TileLatencyFeedback::compute(4, 350_000, 250_000_000);
        assert_eq!(clamped.sensor_to_scanout_us, 250_000);
        assert_eq!(clamped.tile_latency_us, LUME_AUDIO_MAX_TILE_LATENCY_US);

        let overflow = TileLatencyFeedback::compute(5, u32::MAX, u64::MAX);
        assert_eq!(overflow.sensor_to_scanout_us, u32::MAX);
        assert_eq!(overflow.tile_latency_us, LUME_AUDIO_MAX_TILE_LATENCY_US);
    }

    #[test]
    fn rust_and_c_callbacks_receive_computed_reports() {
        let seen_rust: Rc<RefCell<Vec<LumeTileLatencyReport>>> = Rc::default();
        let seen_c: RefCell<Vec<LumeTileLatencyReport>> = RefCell::default();

        unsafe extern "C" fn capture(
            ctx: *mut c_void,
            report: *const LumeTileLatencyReport,
        ) -> i32 {
            let log = unsafe { &*ctx.cast::<RefCell<Vec<LumeTileLatencyReport>>>() };
            let val = unsafe { *report };
            log.borrow_mut().push(val);
            0
        }

        let mut fb = TileLatencyFeedback::new();
        let sink = Rc::clone(&seen_rust);
        fb.set_callback(move |rep| sink.borrow_mut().push(rep));
        unsafe { fb.set_c_callback(capture, std::ptr::from_ref(&seen_c).cast_mut().cast()) };

        assert_eq!(fb.report_tile(0, 1_000, 2_000_000), Ok(None));
        let rep = fb.report_tile(2, 25_000, 15_000_000).unwrap().unwrap();
        assert_eq!(rep.tile_latency_us, 40_000);
        assert_eq!(fb.latest(2), Some(rep));
        assert_eq!(*seen_rust.borrow(), vec![rep]);
        assert_eq!(*seen_c.borrow(), vec![rep]);

        fb.remove_tile(2);
        assert_eq!(fb.latest(2), None);
        fb.clear_c_callback();
    }
}

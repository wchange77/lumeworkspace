// SPDX-License-Identifier: GPL-3.0-only
//! Dual-fence tile reclamation state machine aligned with `rtc/include/lume_tile_fence.h`.
//!
//! Native tile resources may only be reclaimed once BOTH fences are satisfied:
//! - `LUME_TILE_FENCE_BUS_EVICTED` (`1 << 0`)
//! - `LUME_TILE_FENCE_RENDER_FRAMES_RELEASED` (`1 << 1`)

use std::collections::BTreeMap;

pub const LUME_TILE_FENCE_BUS_EVICTED: u32 = 1 << 0;
pub const LUME_TILE_FENCE_RENDER_FRAMES_RELEASED: u32 = 1 << 1;
pub const LUME_TILE_FENCE_ALL: u32 =
    LUME_TILE_FENCE_BUS_EVICTED | LUME_TILE_FENCE_RENDER_FRAMES_RELEASED;

/// Error returned when attempting to reclaim a tile before both fences are set.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FenceBusy {
    pub tile_id: u32,
    pub mask: u32,
}

/// Per-tile dual-fence guard guaranteeing single-shot native resource reclamation.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DualFenceTileReclaim {
    tile_id: u32,
    mask: u32,
    reclaimed: bool,
}

impl DualFenceTileReclaim {
    pub const fn new(tile_id: u32) -> Self {
        Self {
            tile_id,
            mask: 0,
            reclaimed: false,
        }
    }

    pub const fn tile_id(&self) -> u32 {
        self.tile_id
    }

    pub const fn mask(&self) -> u32 {
        self.mask
    }

    pub const fn is_ready(&self) -> bool {
        (self.mask & LUME_TILE_FENCE_ALL) == LUME_TILE_FENCE_ALL
    }

    pub const fn is_reclaimed(&self) -> bool {
        self.reclaimed
    }

    pub fn mark_bus_evicted(&mut self) -> u32 {
        self.mask |= LUME_TILE_FENCE_BUS_EVICTED;
        self.mask
    }

    pub fn mark_render_frames_released(&mut self) -> u32 {
        self.mask |= LUME_TILE_FENCE_RENDER_FRAMES_RELEASED;
        self.mask
    }

    /// Runs `release_native` at most once when both fences are set.
    /// Returns `Ok(true)` if reclaimed on this call, `Ok(false)` if already reclaimed,
    /// or `Err(FenceBusy)` if either fence is still pending.
    pub fn try_reclaim<F: FnOnce(u32)>(&mut self, release_native: F) -> Result<bool, FenceBusy> {
        if self.reclaimed {
            return Ok(false);
        }
        if !self.is_ready() {
            return Err(FenceBusy {
                tile_id: self.tile_id,
                mask: self.mask,
            });
        }
        self.reclaimed = true;
        release_native(self.tile_id);
        Ok(true)
    }
}

/// Multi-tile coordinator tracking dual-fence reclamation across active tiles.
#[derive(Default, Debug)]
pub struct TileFenceTable {
    entries: BTreeMap<u32, DualFenceTileReclaim>,
}

impl TileFenceTable {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn register(&mut self, tile_id: u32) -> bool {
        if tile_id == 0 {
            return false;
        }
        self.entries
            .entry(tile_id)
            .or_insert_with(|| DualFenceTileReclaim::new(tile_id));
        true
    }

    pub fn mark_bus_evicted(&mut self, tile_id: u32) -> Option<u32> {
        self.entries
            .get_mut(&tile_id)
            .map(DualFenceTileReclaim::mark_bus_evicted)
    }

    pub fn mark_render_frames_released(&mut self, tile_id: u32) -> Option<u32> {
        self.entries
            .get_mut(&tile_id)
            .map(DualFenceTileReclaim::mark_render_frames_released)
    }

    pub fn try_reclaim<F: FnOnce(u32)>(
        &mut self,
        tile_id: u32,
        release_native: F,
    ) -> Result<bool, FenceBusy> {
        let Some(entry) = self.entries.get_mut(&tile_id) else {
            return Ok(false);
        };
        let reclaimed = entry.try_reclaim(release_native)?;
        self.entries.remove(&tile_id);
        Ok(reclaimed)
    }

    pub fn pending_count(&self) -> usize {
        self.entries.len()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bus_evicted_alone_returns_busy_and_does_not_release() {
        let mut f = DualFenceTileReclaim::new(11);
        let mut releases = 0u32;

        assert_eq!(
            f.try_reclaim(|_| releases += 1),
            Err(FenceBusy {
                tile_id: 11,
                mask: 0
            })
        );
        assert_eq!(f.mark_bus_evicted(), LUME_TILE_FENCE_BUS_EVICTED);
        assert_eq!(
            f.try_reclaim(|_| releases += 1),
            Err(FenceBusy {
                tile_id: 11,
                mask: LUME_TILE_FENCE_BUS_EVICTED
            })
        );
        assert_eq!(releases, 0);

        assert_eq!(f.mark_render_frames_released(), LUME_TILE_FENCE_ALL);
        assert_eq!(f.try_reclaim(|id| { assert_eq!(id, 11); releases += 1; }), Ok(true));
        assert_eq!(releases, 1);

        // Idempotent retry: zero double-release.
        assert_eq!(f.try_reclaim(|_| releases += 1), Ok(false));
        assert_eq!(releases, 1);
    }

    #[test]
    fn render_released_alone_returns_busy_and_reclaims_after_bus_evict() {
        let mut f = DualFenceTileReclaim::new(22);
        let mut releases = 0u32;

        assert_eq!(
            f.mark_render_frames_released(),
            LUME_TILE_FENCE_RENDER_FRAMES_RELEASED
        );
        assert_eq!(
            f.try_reclaim(|_| releases += 1),
            Err(FenceBusy {
                tile_id: 22,
                mask: LUME_TILE_FENCE_RENDER_FRAMES_RELEASED
            })
        );
        assert_eq!(releases, 0);

        assert_eq!(f.mark_bus_evicted(), LUME_TILE_FENCE_ALL);
        assert_eq!(f.try_reclaim(|id| { assert_eq!(id, 22); releases += 1; }), Ok(true));
        assert_eq!(releases, 1);
        assert_eq!(f.try_reclaim(|_| releases += 1), Ok(false));
        assert_eq!(releases, 1);
    }

    #[test]
    fn fence_table_tracks_multiple_tiles_across_both_orders() {
        let mut table = TileFenceTable::new();
        assert!(!table.register(0));
        assert!(table.register(1));
        assert!(table.register(2));
        assert_eq!(table.pending_count(), 2);

        let mut freed = Vec::new();
        table.mark_bus_evicted(1);
        assert!(table.try_reclaim(1, |id| freed.push(id)).is_err());
        table.mark_render_frames_released(2);
        assert!(table.try_reclaim(2, |id| freed.push(id)).is_err());
        assert!(freed.is_empty());

        table.mark_render_frames_released(1);
        assert_eq!(table.try_reclaim(1, |id| freed.push(id)), Ok(true));
        table.mark_bus_evicted(2);
        assert_eq!(table.try_reclaim(2, |id| freed.push(id)), Ok(true));

        assert_eq!(freed, vec![1, 2]);
        assert_eq!(table.pending_count(), 0);
        // Reclaiming already-removed tile is a safe no-op.
        assert_eq!(table.try_reclaim(1, |id| freed.push(id)), Ok(false));
        assert_eq!(freed, vec![1, 2]);
    }
}

// SPDX-License-Identifier: GPL-3.0-only

use std::{
    collections::BTreeMap,
    ffi::{c_char, c_void, CString},
    path::Path,
    ptr::NonNull,
};

use lume_glasses::GlassesProfile;
use lume_render::vulkan::{FrameDraw, Matrix4, Vertex};

use super::{os_result, LumeFrameDescriptor};

extern "C" {
    fn linux_scanout_open(
        path: *const c_char,
        width: u32,
        height: u32,
        hz: f64,
        out: *mut *mut c_void,
    ) -> i32;
    fn linux_scanout_close(scanout: *mut c_void);
    fn linux_scanout_texture(
        scanout: *mut c_void,
        desc: *const LumeFrameDescriptor,
        texture: *mut u32,
    ) -> i32;
    fn linux_scanout_delete_texture(texture: u32);
    fn linux_scanout_begin();
    fn linux_scanout_draw(
        scanout: *mut c_void,
        texture: u32,
        viewport: *const [u32; 4],
        clip: *const Matrix4,
        view: *const Matrix4,
        vertices: *const Vertex,
        indices: *const u16,
        count: i32,
    );
    fn linux_scanout_present(scanout: *mut c_void) -> i32;
}

pub(super) trait Scanout {
    fn import_texture(&mut self, desc: &LumeFrameDescriptor) -> std::io::Result<u32>;
    fn delete_texture(&mut self, texture: u32);
    fn begin(&mut self);
    fn draw(
        &mut self,
        texture: u32,
        viewport: &[u32; 4],
        clip: &Matrix4,
        view: &Matrix4,
        vertices: &[Vertex],
        indices: &[u16],
    );
    fn present(&mut self) -> std::io::Result<()>;
}

struct NativeScanout(NonNull<c_void>);

impl Scanout for NativeScanout {
    fn import_texture(&mut self, desc: &LumeFrameDescriptor) -> std::io::Result<u32> {
        let mut id = 0;
        let rc = unsafe { linux_scanout_texture(self.0.as_ptr(), desc, &mut id) };
        os_result(rc)?;
        Ok(id)
    }

    fn delete_texture(&mut self, texture: u32) {
        unsafe { linux_scanout_delete_texture(texture) };
    }

    fn begin(&mut self) {
        unsafe { linux_scanout_begin() };
    }

    fn draw(
        &mut self,
        texture: u32,
        viewport: &[u32; 4],
        clip: &Matrix4,
        view: &Matrix4,
        vertices: &[Vertex],
        indices: &[u16],
    ) {
        unsafe {
            linux_scanout_draw(
                self.0.as_ptr(),
                texture,
                viewport,
                clip,
                view,
                vertices.as_ptr(),
                indices.as_ptr(),
                indices.len() as i32,
            );
        }
    }

    fn present(&mut self) -> std::io::Result<()> {
        os_result(unsafe { linux_scanout_present(self.0.as_ptr()) })
    }
}

impl Drop for NativeScanout {
    fn drop(&mut self) {
        unsafe { linux_scanout_close(self.0.as_ptr()) };
    }
}

// shortcut: KMS/GBM uses EGL to sample DMA-BUF and keeps one GPU copy per
// visible tile. Import into Vulkan and add optical warp after display HIL.
pub(super) struct Kms {
    scanout: Box<dyn Scanout>,
    textures: BTreeMap<u32, u32>,
    failed: bool,
    presented: bool,
}

impl Kms {
    pub(super) fn open(node: Option<&Path>, profile: GlassesProfile) -> Result<Self, String> {
        if profile.distortion.into_iter().any(|d| !d.is_identity()) {
            return Err("DRM/KMS currently requires an identity distortion profile".into());
        }
        let node = node.unwrap_or_else(|| Path::new("/dev/dri/card0"));
        let path = CString::new(node.as_os_str().as_encoded_bytes()).map_err(|e| e.to_string())?;
        let display = profile.display;
        let mut handle = std::ptr::null_mut();
        let rc = unsafe {
            linux_scanout_open(
                path.as_ptr(),
                display.panel_width,
                display.panel_height,
                display.refresh_hz,
                &mut handle,
            )
        };
        os_result(rc).map_err(|e| format!(
            "DRM/KMS {} ({}x{} @ {} Hz): {e}. Check DRM master, the connected mode and EGL DMA-BUF support, or use --headless",
            node.display(), display.panel_width, display.panel_height, display.refresh_hz
        ))?;
        let handle = NonNull::new(handle).ok_or("DRM/KMS did not return a display")?;
        Ok(Self {
            scanout: Box::new(NativeScanout(handle)),
            textures: BTreeMap::new(),
            failed: false,
            presented: false,
        })
    }

    #[cfg(test)]
    pub(super) fn with_scanout(scanout: Box<dyn Scanout>) -> Self {
        Self {
            scanout,
            textures: BTreeMap::new(),
            failed: false,
            presented: false,
        }
    }

    pub(super) fn draw(&mut self, frame: &FrameDraw<'_, ()>) -> Result<(), String> {
        let mut stale = Vec::new();
        self.textures.retain(|id, texture| {
            let keep = frame.tiles.iter().any(|tile| tile.tile_id == *id);
            if !keep {
                stale.push(*texture);
            }
            keep
        });
        for texture in stale {
            self.scanout.delete_texture(texture);
        }
        for tile in frame.tiles {
            if let Some((desc, _)) = tile.image() {
                let id = self
                    .scanout
                    .import_texture(desc)
                    .map_err(|e| format!("KMS DMA-BUF import for tile {}: {e}", tile.tile_id))?;
                if let Some(old) = self.textures.insert(tile.tile_id, id) {
                    self.scanout.delete_texture(old);
                }
            }
        }
        self.scanout.begin();
        for eye in frame.eyes {
            let clip = egl_clip(eye.clip_from_eye);
            for tile in frame.tiles {
                if let Some(&texture) = self.textures.get(&tile.tile_id) {
                    self.scanout.draw(
                        texture,
                        &eye.viewport,
                        &clip,
                        &eye.eye_from_world,
                        &tile.mesh.vertices,
                        &tile.mesh.indices,
                    );
                }
            }
        }
        self.present()
            .map_err(|e| format!("DRM/KMS page flip: {e}"))
    }

    fn present(&mut self) -> std::io::Result<()> {
        self.scanout
            .present()
            .inspect_err(|_| self.failed = true)?;
        self.presented = true;
        Ok(())
    }

    pub(super) fn drop_tile_texture(&mut self, tile_id: u32) {
        if let Some(texture) = self.textures.remove(&tile_id) {
            self.scanout.delete_texture(texture);
        }
    }

    pub(super) fn clear(&mut self) {
        for (_, texture) in std::mem::take(&mut self.textures) {
            self.scanout.delete_texture(texture);
        }
        if self.presented && !self.failed {
            self.scanout.begin();
            let _ = self.present();
        }
    }
}

fn egl_clip(mut projection: Matrix4) -> Matrix4 {
    // The shared projection has Vulkan's downward viewport Y and [0, 1] depth.
    for column in &mut projection {
        column[1] = -column[1];
        column[2] = 2.0 * column[2] - column[3];
    }
    projection
}

impl Drop for Kms {
    fn drop(&mut self) {
        for (_, texture) in std::mem::take(&mut self.textures) {
            self.scanout.delete_texture(texture);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::drm_kms::{DisplaySelectionConfig, LinuxBoxTarget, VulkanDrmKmsBackend};

    #[test]
    fn egl_projection_matches_gl_viewport_and_depth() {
        let projection = egl_clip([
            [1.0, 0.0, 0.0, 0.0],
            [0.0, -2.0, 0.0, 0.0],
            [0.0, 0.0, 0.75, 1.0],
            [0.0, 0.0, 0.0, 1.0],
        ]);
        assert_eq!(projection[1][1], 2.0);
        assert_eq!(projection[2][2], 0.5);
        assert_eq!(projection[3][2], -1.0);
    }

    #[test]
    fn unavailable_drm_node_suggests_headless() {
        let profile = VulkanDrmKmsBackend::new_mock(
            LinuxBoxTarget::NucX86_64Vaapi,
            DisplaySelectionConfig::default(),
        )
        .unwrap()
        .glasses_profile();
        let path = std::env::temp_dir().join(format!("missing-lume-card-{}", std::process::id()));
        let err = Kms::open(Some(&path), profile)
            .err()
            .expect("missing card must fail");
        assert!(
            err.contains("DRM/KMS") && err.contains("--headless"),
            "{err}"
        );
    }
}

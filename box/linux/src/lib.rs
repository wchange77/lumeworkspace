// SPDX-License-Identifier: GPL-3.0-only
#![deny(unsafe_op_in_unsafe_fn)]

//! Linux AR Box runtime (`lume-box-linux`) for NUC (x86_64 VA-API) and RK3588 (ARM64 RKMPP).
//!
//! The Linux session connects the Hub scene, DMA-BUF decoders, hidraw pose, evdev
//! and Web remote to the shared compositor. The optional KMS backend submits to
//! a physical display and the headless backend runs the same loop without hardware.

pub mod decode_rkmpp;
pub mod decode_vaapi;
pub mod dmabuf;
pub mod drm_kms;
pub mod evdev_gpio;
pub mod hid_imu;
pub mod hud;
pub mod input_sm;
pub mod osk;
pub mod runtime;
#[cfg(target_os = "linux")]
pub mod session;
pub mod web_remote;

// SPDX-License-Identifier: GPL-3.0-only
#![deny(unsafe_op_in_unsafe_fn)]

//! Linux AR Box runtime (`lume-box-linux`) for NUC (x86_64 VA-API) and RK3588 (ARM64 RKMPP).
//!
//! Unifies Vulkan `DRM/KMS` direct scanout, zero-copy `DMA-BUF` decode pipelines, generic
//! USB HID (`hidraw` / `hidapi`) 3DoF IMU pose tracking, RK3566-parity two-layer button
//! navigation + 6-section HUD + D-pad OSK + Consent Card + evdev/GPIO + LAN QR web remote.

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
pub mod web_remote;

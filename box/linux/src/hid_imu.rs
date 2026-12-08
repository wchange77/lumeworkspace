// SPDX-License-Identifier: GPL-3.0-only
//! Generic USB HID (`hidraw` / `hidapi`) 3DoF IMU codec and Contract 2 `PoseProvider`.
//!
//! Matches composite USB AR-glasses devices purely by generic HID interface and endpoint
//! descriptors (64-byte 1–4 ms interrupt-IN IMU stream + 24-byte bidirectional HID command
//! interface) with zero hardcoded vendor VID/PIDs or NDA strings.

use std::collections::VecDeque;
use std::fmt;

use lume_pose::{
    predict_pose, HeadTracker, LumePoseSample, PoseError, PoseProvider, Vec3,
    DEFAULT_SAMPLING_RATE_HZ, MIN_SAMPLING_RATE_HZ,
};

use crate::drm_kms::{probe_shared_lib, SystemFsProbe};

pub const USB_CLASS_HID: u8 = 3;
pub const USB_ENDPOINT_XFER_INT: u8 = 3;
pub const USB_DIR_OUT: u8 = 0x00;
pub const USB_DIR_IN: u8 = 0x80;

pub const HID_IMU_MAX_PACKET_SIZE: usize = 64;
pub const HID_IMU_MIN_INTERVAL_MS: u8 = 1;
pub const HID_IMU_MAX_INTERVAL_MS: u8 = 4;
pub const HID_CMD_PACKET_SIZE: usize = 24;
pub const HID_AGM_PACKET_BYTES: usize = 50;
pub const HID_AGM_REPORT_ID: u8 = 0x02;
pub const HID_CMD_REPORT_DATA_TYPE: u8 = 0x17;
pub const HID_REPORT_TYPE_AGM: u8 = 0x01;

pub const STANDARD_GRAVITY_MPS2: f32 = 9.80665;
const DEG_TO_RAD_F: f32 = std::f32::consts::PI / 180.0;

const MAX_RAW_ACCEL_ABS: f32 = 200.0;
const MIN_RAW_ACCEL_NORM: f32 = 0.05;
const MAX_RAW_GYRO_DPS: f32 = 4000.0;
const ACCEL_G_UPPER_BOUND: f32 = 2.5;
const ACCEL_MPS2_LOWER_BOUND: f32 = 5.0;
const GRAVITY_PROXIMITY_REL_TOL: f32 = 0.25;

const CHECKSUM_LATCH_STREAK: u32 = 4;
const MIN_US_DELTA: u64 = 200;
const MAX_US_DELTA: u64 = 100_000;
const MIN_MS_DELTA: u64 = 1;
const MAX_MS_DELTA: u64 = 100;
const MAX_STEP_NS: u64 = 250_000_000;
const MAX_ACCUMULATED_NS: u64 = i64::MAX as u64 / 2;
const CLOCK_CAL_WINDOW_NS: u64 = 1_000_000_000;
const CLOCK_CAL_MIN_PACKETS: u64 = 150;
const CLOCK_CAL_MAX_JITTER_NS: u64 = 25_000_000;
const MIN_NS_PER_TICK: f64 = 1.0;
const MAX_NS_PER_TICK: f64 = 10_000_000.0;
const CLOCK_CAL_EMA_ALPHA: f64 = 0.15;
const CLOCK_CAL_MAX_REL_STEP: f64 = 0.25;
const MAX_COUNTER_FALLBACK_STEP: u16 = 250;
const DEFAULT_NOMINAL_SAMPLE_NS: f64 = 2_000_000.0;

const HIDAPI_SEARCH_DIRS: &[&str] = &[
    "/usr/lib/x86_64-linux-gnu",
    "/usr/lib/aarch64-linux-gnu",
    "/usr/lib64",
    "/usr/lib",
];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum HidByteOrder {
    LittleEndian,
    BigEndian,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HidEndpointDescriptor {
    pub address: u8,
    pub direction: u8,
    pub transfer_type: u8,
    pub max_packet_size: u16,
    pub interval: u8,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HidInterfaceDescriptor {
    pub index: usize,
    pub id: u8,
    pub interface_class: u8,
    pub interface_subclass: u8,
    pub interface_protocol: u8,
    pub endpoints: Vec<HidEndpointDescriptor>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HidImuBinding {
    pub imu_interface_index: usize,
    pub imu_in_endpoint_index: usize,
    pub cmd_interface_index: usize,
    pub cmd_in_endpoint_index: usize,
    pub cmd_out_endpoint_index: usize,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct HidImuSample {
    pub gyro_rad_s: Vec3,
    pub accel_mps2: Vec3,
    pub sample_ns: u64,
    pub raw_timestamp: u32,
}

/// Finds a matching pair of distinct USB HID interfaces (`bInterfaceNumber`) on one device:
/// - IMU data interface: class=3, subclass=0, protocol=0, 64-byte 1–4 ms interrupt IN.
/// - Command interface: distinct interface, 24-byte interrupt IN + 24-byte interrupt OUT.
pub fn match_hid_imu_interfaces(interfaces: &[HidInterfaceDescriptor]) -> Option<HidImuBinding> {
    let mut imu_iface_index: Option<usize> = None;
    let mut imu_iface_id: Option<u8> = None;
    let mut imu_in_index: Option<usize> = None;
    let mut cmd_iface_index: Option<usize> = None;
    let mut cmd_iface_id: Option<u8> = None;
    let mut cmd_in_index: Option<usize> = None;
    let mut cmd_out_index: Option<usize> = None;

    for iface in interfaces {
        if iface.interface_class != USB_CLASS_HID
            || iface.interface_subclass != 0
            || iface.interface_protocol != 0
        {
            continue;
        }
        if imu_iface_index.is_none() && cmd_iface_id != Some(iface.id) {
            let in_ep = iface.endpoints.iter().position(|ep| {
                ep.direction == USB_DIR_IN
                    && ep.transfer_type == USB_ENDPOINT_XFER_INT
                    && usize::from(ep.max_packet_size) == HID_IMU_MAX_PACKET_SIZE
                    && (HID_IMU_MIN_INTERVAL_MS..=HID_IMU_MAX_INTERVAL_MS).contains(&ep.interval)
            });
            if let Some(ep_idx) = in_ep {
                imu_iface_index = Some(iface.index);
                imu_iface_id = Some(iface.id);
                imu_in_index = Some(ep_idx);
                continue;
            }
        }
        if cmd_iface_index.is_none()
            && imu_iface_index != Some(iface.index)
            && imu_iface_id != Some(iface.id)
        {
            let in_ep = iface.endpoints.iter().position(|ep| {
                ep.direction == USB_DIR_IN
                    && ep.transfer_type == USB_ENDPOINT_XFER_INT
                    && usize::from(ep.max_packet_size) == HID_CMD_PACKET_SIZE
            });
            let out_ep = iface.endpoints.iter().position(|ep| {
                ep.direction == USB_DIR_OUT
                    && ep.transfer_type == USB_ENDPOINT_XFER_INT
                    && usize::from(ep.max_packet_size) == HID_CMD_PACKET_SIZE
            });
            if let (Some(in_idx), Some(out_idx)) = (in_ep, out_ep) {
                cmd_iface_index = Some(iface.index);
                cmd_iface_id = Some(iface.id);
                cmd_in_index = Some(in_idx);
                cmd_out_index = Some(out_idx);
            }
        }
    }

    Some(HidImuBinding {
        imu_interface_index: imu_iface_index?,
        imu_in_endpoint_index: imu_in_index?,
        cmd_interface_index: cmd_iface_index?,
        cmd_in_endpoint_index: cmd_in_index?,
        cmd_out_endpoint_index: cmd_out_index?,
    })
}

/// Computes the 8-bit unsigned sum checksum over `bytes`.
pub fn checksum8(bytes: &[u8]) -> u8 {
    bytes.iter().fold(0u8, |acc, &b| acc.wrapping_add(b))
}

/// Builds the 24-byte HID command packet requesting AGM (accel + gyro + mag) IMU output.
pub fn build_enable_agm_command(sequence: u8) -> [u8; HID_CMD_PACKET_SIZE] {
    let mut out = [0u8; HID_CMD_PACKET_SIZE];
    out[0] = 0x05;
    out[1] = 0xAA;
    out[2] = 0x01;
    out[3] = 0x01;
    out[4] = HID_CMD_REPORT_DATA_TYPE;
    out[5] = sequence;
    out[6] = HID_REPORT_TYPE_AGM;
    out[HID_CMD_PACKET_SIZE - 1] = checksum8(&out[..HID_CMD_PACKET_SIZE - 1]);
    out
}

/// Validates the HID command reply confirming AGM mode activation.
pub fn is_enable_agm_ack(packet: &[u8]) -> bool {
    if packet.len() < 7 {
        return false;
    }
    let non_zero_header = packet[0] != 0 || packet[1] != 0;
    non_zero_header && packet[6] == HID_REPORT_TYPE_AGM
}

/// Maps glasses IMU sensor coordinates (ENU: +X right, +Y forward, +Z up) into
/// LumeBox right-handed head coordinates (RUB: +X right, +Y up, +Z back).
#[inline]
pub const fn sensor_enu_to_head_rub(sx: f32, sy: f32, sz: f32) -> Vec3 {
    Vec3::new(sx, sz, -sy)
}

/// Encodes a 50-byte AGM HID input report (`Report ID = 0x02`) for deterministic tests and mocks.
#[allow(clippy::too_many_arguments)]
pub fn encode_agm_packet(
    counter: u16,
    accel_sensor_enu: [f32; 3],
    gyro_sensor_enu_dps: [f32; 3],
    mag_sensor_enu: [f32; 3],
    raw_timestamp: u32,
    byte_order: HidByteOrder,
    include_checksum: bool,
) -> [u8; HID_AGM_PACKET_BYTES] {
    let mut pkt = [0u8; HID_AGM_PACKET_BYTES];
    pkt[0] = HID_AGM_REPORT_ID;
    let write_u16 = |buf: &mut [u8], off: usize, v: u16| {
        let b = match byte_order {
            HidByteOrder::LittleEndian => v.to_le_bytes(),
            HidByteOrder::BigEndian => v.to_be_bytes(),
        };
        buf[off..off + 2].copy_from_slice(&b);
    };
    let write_f32 = |buf: &mut [u8], off: usize, v: f32| {
        let b = match byte_order {
            HidByteOrder::LittleEndian => v.to_le_bytes(),
            HidByteOrder::BigEndian => v.to_be_bytes(),
        };
        buf[off..off + 4].copy_from_slice(&b);
    };
    let write_u32 = |buf: &mut [u8], off: usize, v: u32| {
        let b = match byte_order {
            HidByteOrder::LittleEndian => v.to_le_bytes(),
            HidByteOrder::BigEndian => v.to_be_bytes(),
        };
        buf[off..off + 4].copy_from_slice(&b);
    };
    write_u16(&mut pkt, 3, counter);
    write_f32(&mut pkt, 9, accel_sensor_enu[0]);
    write_f32(&mut pkt, 13, accel_sensor_enu[1]);
    write_f32(&mut pkt, 17, accel_sensor_enu[2]);
    write_f32(&mut pkt, 21, gyro_sensor_enu_dps[0]);
    write_f32(&mut pkt, 25, gyro_sensor_enu_dps[1]);
    write_f32(&mut pkt, 29, gyro_sensor_enu_dps[2]);
    write_f32(&mut pkt, 33, mag_sensor_enu[0]);
    write_f32(&mut pkt, 37, mag_sensor_enu[1]);
    write_f32(&mut pkt, 41, mag_sensor_enu[2]);
    write_u32(&mut pkt, 45, raw_timestamp);
    pkt[HID_AGM_PACKET_BYTES - 1] = if include_checksum {
        checksum8(&pkt[..HID_AGM_PACKET_BYTES - 1])
    } else {
        checksum8(&pkt[..HID_AGM_PACKET_BYTES - 1]).wrapping_add(0x55)
    };
    pkt
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ChecksumPolicy {
    Probing,
    Enforced,
    Disabled,
}

/// Stateful per-connection decoder for 50-byte AGM HID input packets (`Report ID = 0x02`).
///
/// Mirrors `UsbHidAgmDecoder` in `UsbHidImuCodec.kt`: auto-detects endianness, checksum
/// enforcement, accelerometer units (`g` vs `m/s^2`), and calibrates non-1 MHz MCU clocks
/// against monotonic host receive timestamps.
#[derive(Clone, Debug)]
pub struct AgmPacketDecoder {
    byte_order: Option<HidByteOrder>,
    has_pending_ambiguous_ts: bool,
    pending_le_ts: u64,
    pending_be_ts: u64,
    checksum_policy: ChecksumPolicy,
    consecutive_checksum_matches: u32,
    consecutive_checksum_mismatches: u32,
    accel_scale: f32,
    has_prev_raw_ts: bool,
    prev_raw_ts: u64,
    prev_counter: u16,
    has_active_counter: bool,
    ns_per_tick: f64,
    nominal_sample_ns: f64,
    clock_calibrated: bool,
    cal_start_recv_ns: u64,
    cal_prev_recv_ns: u64,
    cal_accum_ticks: u64,
    cal_packets: u64,
    accumulated_ns: u64,
    accumulated_frac_ns: f64,
}

impl Default for AgmPacketDecoder {
    fn default() -> Self {
        Self::new()
    }
}

impl AgmPacketDecoder {
    pub fn new() -> Self {
        Self {
            byte_order: None,
            has_pending_ambiguous_ts: false,
            pending_le_ts: 0,
            pending_be_ts: 0,
            checksum_policy: ChecksumPolicy::Probing,
            consecutive_checksum_matches: 0,
            consecutive_checksum_mismatches: 0,
            accel_scale: 0.0,
            has_prev_raw_ts: false,
            prev_raw_ts: 0,
            prev_counter: 0,
            has_active_counter: false,
            ns_per_tick: 0.0,
            nominal_sample_ns: DEFAULT_NOMINAL_SAMPLE_NS,
            clock_calibrated: false,
            cal_start_recv_ns: 0,
            cal_prev_recv_ns: 0,
            cal_accum_ticks: 0,
            cal_packets: 0,
            accumulated_ns: 0,
            accumulated_frac_ns: 0.0,
        }
    }

    pub fn reset(&mut self) {
        *self = Self::new();
    }

    pub fn detected_byte_order(&self) -> Option<HidByteOrder> {
        self.byte_order
    }

    pub fn is_checksum_enforced(&self) -> bool {
        self.checksum_policy == ChecksumPolicy::Enforced
    }

    pub fn estimated_tick_rate_hz(&self) -> f64 {
        if self.ns_per_tick > 0.0 {
            1_000_000_000.0 / self.ns_per_tick
        } else {
            0.0
        }
    }

    pub fn decode(&mut self, packet: &[u8], recv_ns: u64) -> Option<HidImuSample> {
        if packet.len() < HID_AGM_PACKET_BYTES || packet[0] != HID_AGM_REPORT_ID {
            return None;
        }
        if !self.check_checksum(packet) {
            return None;
        }
        let little_endian = self.resolve_byte_order(packet)?;

        let raw_ax = read_f32(packet, 9, little_endian);
        let raw_ay = read_f32(packet, 13, little_endian);
        let raw_az = read_f32(packet, 17, little_endian);
        let raw_gx_dps = read_f32(packet, 21, little_endian);
        let raw_gy_dps = read_f32(packet, 25, little_endian);
        let raw_gz_dps = read_f32(packet, 29, little_endian);

        if !is_plausible_agm_floats(raw_ax, raw_ay, raw_az, raw_gx_dps, raw_gy_dps, raw_gz_dps) {
            return None;
        }

        let scale = self.resolve_accel_scale(raw_ax, raw_ay, raw_az);
        let accel_rub = sensor_enu_to_head_rub(raw_ax * scale, raw_ay * scale, raw_az * scale);
        let gyro_rub = sensor_enu_to_head_rub(
            raw_gx_dps * DEG_TO_RAD_F,
            raw_gy_dps * DEG_TO_RAD_F,
            raw_gz_dps * DEG_TO_RAD_F,
        );
        if !gyro_rub.is_finite() || !accel_rub.is_finite() || accel_rub.length() < 0.01 {
            return None;
        }

        let raw_counter = read_u16(packet, 3, little_endian);
        let raw_ts = read_u32(packet, 45, little_endian);
        let sample_ns = self.advance_timestamp_ns(u64::from(raw_ts), raw_counter, recv_ns)?;

        Some(HidImuSample {
            gyro_rad_s: gyro_rub,
            accel_mps2: accel_rub,
            sample_ns,
            raw_timestamp: raw_ts,
        })
    }

    fn check_checksum(&mut self, packet: &[u8]) -> bool {
        if self.checksum_policy == ChecksumPolicy::Disabled {
            return true;
        }
        let expected = packet[HID_AGM_PACKET_BYTES - 1];
        let computed = checksum8(&packet[..HID_AGM_PACKET_BYTES - 1]);
        if computed == expected {
            if self.checksum_policy == ChecksumPolicy::Probing {
                self.consecutive_checksum_mismatches = 0;
                self.consecutive_checksum_matches += 1;
                if self.consecutive_checksum_matches >= CHECKSUM_LATCH_STREAK {
                    self.checksum_policy = ChecksumPolicy::Enforced;
                }
            }
            return true;
        }
        if self.checksum_policy == ChecksumPolicy::Enforced {
            return false;
        }
        self.consecutive_checksum_matches = 0;
        if matches_byte_order(packet, true) || matches_byte_order(packet, false) {
            self.consecutive_checksum_mismatches += 1;
            if self.consecutive_checksum_mismatches >= CHECKSUM_LATCH_STREAK {
                self.checksum_policy = ChecksumPolicy::Disabled;
                return true;
            }
        }
        false
    }

    fn resolve_byte_order(&mut self, packet: &[u8]) -> Option<bool> {
        if let Some(latched) = self.byte_order {
            return Some(latched == HidByteOrder::LittleEndian);
        }
        let le_ok = matches_byte_order(packet, true);
        let be_ok = matches_byte_order(packet, false);
        if !le_ok && !be_ok {
            return None;
        }
        if le_ok && !be_ok {
            self.byte_order = Some(HidByteOrder::LittleEndian);
            self.has_pending_ambiguous_ts = false;
            return Some(true);
        }
        if be_ok && !le_ok {
            self.byte_order = Some(HidByteOrder::BigEndian);
            self.has_pending_ambiguous_ts = false;
            return Some(false);
        }
        let le_gravity = is_near_earth_gravity(packet, true);
        let be_gravity = is_near_earth_gravity(packet, false);
        if le_gravity && !be_gravity {
            self.byte_order = Some(HidByteOrder::LittleEndian);
            self.has_pending_ambiguous_ts = false;
            return Some(true);
        }
        if be_gravity && !le_gravity {
            self.byte_order = Some(HidByteOrder::BigEndian);
            self.has_pending_ambiguous_ts = false;
            return Some(false);
        }
        let le_ts = u64::from(read_u32(packet, 45, true));
        let be_ts = u64::from(read_u32(packet, 45, false));
        if !self.has_pending_ambiguous_ts {
            self.has_pending_ambiguous_ts = true;
            self.pending_le_ts = le_ts;
            self.pending_be_ts = be_ts;
            return None;
        }
        let le_delta = le_ts.wrapping_sub(self.pending_le_ts) & 0xFFFF_FFFF;
        let be_delta = be_ts.wrapping_sub(self.pending_be_ts) & 0xFFFF_FFFF;
        self.pending_le_ts = le_ts;
        self.pending_be_ts = be_ts;
        let le_plausible = (MIN_MS_DELTA..=MAX_US_DELTA).contains(&le_delta);
        let be_plausible = (MIN_MS_DELTA..=MAX_US_DELTA).contains(&be_delta);
        if le_plausible && !be_plausible {
            self.byte_order = Some(HidByteOrder::LittleEndian);
            self.has_pending_ambiguous_ts = false;
            Some(true)
        } else if be_plausible && !le_plausible {
            self.byte_order = Some(HidByteOrder::BigEndian);
            self.has_pending_ambiguous_ts = false;
            Some(false)
        } else {
            None
        }
    }

    fn resolve_accel_scale(&mut self, ax: f32, ay: f32, az: f32) -> f32 {
        if self.accel_scale > 0.0 {
            return self.accel_scale;
        }
        let norm = (ax * ax + ay * ay + az * az).sqrt();
        if norm <= ACCEL_G_UPPER_BOUND {
            self.accel_scale = STANDARD_GRAVITY_MPS2;
            self.accel_scale
        } else if norm >= ACCEL_MPS2_LOWER_BOUND {
            self.accel_scale = 1.0;
            self.accel_scale
        } else {
            1.0
        }
    }

    fn advance_timestamp_ns(&mut self, raw_ts: u64, raw_counter: u16, recv_ns: u64) -> Option<u64> {
        if !self.has_prev_raw_ts {
            self.has_prev_raw_ts = true;
            self.prev_raw_ts = raw_ts;
            self.prev_counter = raw_counter;
            self.reset_clock_cal(recv_ns);
            return Some(0);
        }
        let counter_delta = raw_counter.wrapping_sub(self.prev_counter);
        self.prev_counter = raw_counter;
        if (1..=MAX_COUNTER_FALLBACK_STEP).contains(&counter_delta) {
            self.has_active_counter = true;
        }
        let delta = raw_ts.wrapping_sub(self.prev_raw_ts) & 0xFFFF_FFFF;
        self.prev_raw_ts = raw_ts;
        if delta == 0 {
            if !self.has_active_counter || counter_delta == 0 || self.ns_per_tick == 0.0 {
                self.reset_clock_cal(recv_ns);
                return if self.ns_per_tick == 0.0 {
                    Some(0)
                } else {
                    None
                };
            }
            return Some(self.advance_by_step_ns(
                f64::from(counter_delta) * self.nominal_sample_ns,
                recv_ns,
                true,
            ));
        }
        if self.ns_per_tick == 0.0 {
            if (MIN_US_DELTA..=MAX_US_DELTA).contains(&delta) {
                self.ns_per_tick = 1_000.0;
                self.accumulated_ns = delta.saturating_mul(1_000);
                self.accumulated_frac_ns = 0.0;
                self.accumulate_clock_cal(delta, recv_ns);
                return Some(self.accumulated_ns);
            } else if (MIN_MS_DELTA..=MAX_MS_DELTA).contains(&delta) {
                self.ns_per_tick = 1_000_000.0;
                self.accumulated_ns = delta.saturating_mul(1_000_000);
                self.accumulated_frac_ns = 0.0;
                self.accumulate_clock_cal(delta, recv_ns);
                return Some(self.accumulated_ns);
            } else {
                self.reset_clock_cal(recv_ns);
                return Some(0);
            }
        }
        let step_ns_exact = (delta as f64) * self.ns_per_tick;
        if self.has_active_counter
            && (1..=MAX_COUNTER_FALLBACK_STEP).contains(&counter_delta)
            && self.clock_calibrated
        {
            let expected_ns = f64::from(counter_delta) * self.nominal_sample_ns;
            if !step_ns_exact.is_finite()
                || step_ns_exact < expected_ns * 0.5
                || step_ns_exact > expected_ns * 2.0
            {
                return Some(self.advance_by_step_ns(expected_ns, recv_ns, true));
            }
        }
        if !step_ns_exact.is_finite() || step_ns_exact > MAX_STEP_NS as f64 {
            self.reset_clock_cal(recv_ns);
            let jumped = self.accumulated_ns.saturating_add(2_000_000_000);
            self.accumulated_ns = if jumped > MAX_ACCUMULATED_NS { 0 } else { jumped };
            self.accumulated_frac_ns = 0.0;
            return Some(0);
        }
        self.accumulate_clock_cal(delta, recv_ns);
        Some(self.advance_by_step_ns((delta as f64) * self.ns_per_tick, recv_ns, false))
    }

    fn advance_by_step_ns(&mut self, step_ns: f64, recv_ns: u64, reset_cal: bool) -> u64 {
        if reset_cal {
            self.reset_clock_cal(recv_ns);
        }
        if !step_ns.is_finite() || step_ns <= 0.0 || step_ns > MAX_STEP_NS as f64 {
            let jumped = self.accumulated_ns.saturating_add(2_000_000_000);
            self.accumulated_ns = if jumped > MAX_ACCUMULATED_NS { 0 } else { jumped };
            self.accumulated_frac_ns = 0.0;
            return 0;
        }
        let total_step = step_ns + self.accumulated_frac_ns;
        let whole_ns = (total_step.round() as i64).max(1) as u64;
        self.accumulated_frac_ns = (total_step - whole_ns as f64).clamp(-1.0, 1.0);
        let next = self.accumulated_ns.saturating_add(whole_ns);
        if next == 0 || next > MAX_ACCUMULATED_NS {
            self.accumulated_ns = 0;
            self.accumulated_frac_ns = 0.0;
            return 0;
        }
        self.accumulated_ns = next;
        self.accumulated_ns
    }

    fn reset_clock_cal(&mut self, recv_ns: u64) {
        self.cal_start_recv_ns = recv_ns;
        self.cal_prev_recv_ns = recv_ns;
        self.cal_accum_ticks = 0;
        self.cal_packets = 0;
    }

    fn accumulate_clock_cal(&mut self, delta_ticks: u64, recv_ns: u64) {
        if recv_ns == 0 {
            return;
        }
        if self.cal_start_recv_ns == 0
            || recv_ns < self.cal_prev_recv_ns
            || recv_ns.saturating_sub(self.cal_prev_recv_ns) > CLOCK_CAL_MAX_JITTER_NS
        {
            self.reset_clock_cal(recv_ns);
            return;
        }
        self.cal_prev_recv_ns = recv_ns;
        self.cal_accum_ticks = self.cal_accum_ticks.saturating_add(delta_ticks);
        self.cal_packets = self.cal_packets.saturating_add(1);
        let elapsed_recv_ns = recv_ns.saturating_sub(self.cal_start_recv_ns);
        if elapsed_recv_ns >= CLOCK_CAL_WINDOW_NS
            && self.cal_packets >= CLOCK_CAL_MIN_PACKETS
            && self.cal_accum_ticks > 0
        {
            let measured = elapsed_recv_ns as f64 / self.cal_accum_ticks as f64;
            let measured_sample_ns = elapsed_recv_ns as f64 / self.cal_packets as f64;
            if measured.is_finite() && (MIN_NS_PER_TICK..=MAX_NS_PER_TICK).contains(&measured) {
                if !self.clock_calibrated {
                    self.ns_per_tick = measured;
                    if (200_000.0..=50_000_000.0).contains(&measured_sample_ns) {
                        self.nominal_sample_ns = measured_sample_ns;
                    }
                    self.clock_calibrated = true;
                } else {
                    let rel_diff = (measured - self.ns_per_tick).abs() / self.ns_per_tick;
                    if rel_diff <= CLOCK_CAL_MAX_REL_STEP {
                        self.ns_per_tick = self.ns_per_tick * (1.0 - CLOCK_CAL_EMA_ALPHA)
                            + measured * CLOCK_CAL_EMA_ALPHA;
                        if (200_000.0..=50_000_000.0).contains(&measured_sample_ns) {
                            self.nominal_sample_ns = self.nominal_sample_ns
                                * (1.0 - CLOCK_CAL_EMA_ALPHA)
                                + measured_sample_ns * CLOCK_CAL_EMA_ALPHA;
                        }
                    }
                }
            }
            self.reset_clock_cal(recv_ns);
        }
    }
}

fn read_u16(buf: &[u8], off: usize, little_endian: bool) -> u16 {
    let bytes = [buf[off], buf[off + 1]];
    if little_endian {
        u16::from_le_bytes(bytes)
    } else {
        u16::from_be_bytes(bytes)
    }
}

fn read_u32(buf: &[u8], off: usize, little_endian: bool) -> u32 {
    let bytes = [buf[off], buf[off + 1], buf[off + 2], buf[off + 3]];
    if little_endian {
        u32::from_le_bytes(bytes)
    } else {
        u32::from_be_bytes(bytes)
    }
}

fn read_f32(buf: &[u8], off: usize, little_endian: bool) -> f32 {
    f32::from_bits(read_u32(buf, off, little_endian))
}

fn is_plausible_agm_floats(ax: f32, ay: f32, az: f32, gx: f32, gy: f32, gz: f32) -> bool {
    if !ax.is_finite()
        || !ay.is_finite()
        || !az.is_finite()
        || !gx.is_finite()
        || !gy.is_finite()
        || !gz.is_finite()
    {
        return false;
    }
    if ax.abs() > MAX_RAW_ACCEL_ABS
        || ay.abs() > MAX_RAW_ACCEL_ABS
        || az.abs() > MAX_RAW_ACCEL_ABS
    {
        return false;
    }
    if gx.abs() > MAX_RAW_GYRO_DPS || gy.abs() > MAX_RAW_GYRO_DPS || gz.abs() > MAX_RAW_GYRO_DPS {
        return false;
    }
    let norm = (ax * ax + ay * ay + az * az).sqrt();
    norm.is_finite() && norm >= MIN_RAW_ACCEL_NORM
}

fn matches_byte_order(packet: &[u8], little_endian: bool) -> bool {
    is_plausible_agm_floats(
        read_f32(packet, 9, little_endian),
        read_f32(packet, 13, little_endian),
        read_f32(packet, 17, little_endian),
        read_f32(packet, 21, little_endian),
        read_f32(packet, 25, little_endian),
        read_f32(packet, 29, little_endian),
    )
}

fn is_near_earth_gravity(packet: &[u8], little_endian: bool) -> bool {
    let ax = read_f32(packet, 9, little_endian);
    let ay = read_f32(packet, 13, little_endian);
    let az = read_f32(packet, 17, little_endian);
    let norm = (ax * ax + ay * ay + az * az).sqrt();
    if !norm.is_finite() {
        return false;
    }
    let rel_g = (norm - 1.0).abs();
    let rel_mps2 = (norm - STANDARD_GRAVITY_MPS2).abs() / STANDARD_GRAVITY_MPS2;
    rel_g.min(rel_mps2) <= GRAVITY_PROXIMITY_REL_TOL
}

/// Errors emitted by pluggable HID IMU transports.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum HidImuError {
    DeviceNotFound,
    LibraryUnavailable(String),
    CommandAckFailed,
    Disconnected,
    Io(String),
}

impl fmt::Display for HidImuError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::DeviceNotFound => write!(f, "no matching USB HID 3DoF IMU device found"),
            Self::LibraryUnavailable(msg) => write!(f, "HID transport library unavailable: {msg}"),
            Self::CommandAckFailed => write!(f, "HID AGM enable command was not acknowledged"),
            Self::Disconnected => write!(f, "HID IMU device disconnected"),
            Self::Io(msg) => write!(f, "HID IMU I/O error: {msg}"),
        }
    }
}

impl std::error::Error for HidImuError {}

/// Pluggable transport abstraction for USB HID IMU streams (`hidraw`, `hidapi`, or mock).
pub trait HidImuTransport {
    fn open(&mut self) -> Result<HidImuBinding, HidImuError>;
    fn send_command(
        &mut self,
        cmd: &[u8; HID_CMD_PACKET_SIZE],
    ) -> Result<[u8; HID_CMD_PACKET_SIZE], HidImuError>;
    /// Reads one raw HID IMU report into `buf`, returning `Ok(Some((len, recv_ns)))` or `Ok(None)`.
    fn read_imu_report(
        &mut self,
        buf: &mut [u8; HID_IMU_MAX_PACKET_SIZE],
    ) -> Result<Option<(usize, u64)>, HidImuError>;
    fn close(&mut self);
}

/// Discovered `/dev/hidraw*` node paired with sysfs USB HID interface descriptors
/// and its parent USB device grouping key.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HidrawDeviceNode {
    pub dev_path: String,
    pub sysfs_path: String,
    pub usb_device_group: String,
    pub interface: HidInterfaceDescriptor,
}

fn read_sysfs_hex_u8(probe: &dyn SystemFsProbe, dir: &str, file: &str) -> Option<u8> {
    probe
        .read_to_string(&format!("{dir}/{file}"))
        .and_then(|s| u8::from_str_radix(s.trim().trim_start_matches("0x"), 16).ok())
}

fn read_sysfs_hex_u16(probe: &dyn SystemFsProbe, dir: &str, file: &str) -> Option<u16> {
    probe
        .read_to_string(&format!("{dir}/{file}"))
        .and_then(|s| u16::from_str_radix(s.trim().trim_start_matches("0x"), 16).ok())
}

fn resolve_usb_interface_dir(probe: &dyn SystemFsProbe, hid_dev_dir: &str) -> String {
    // On real Linux sysfs, `/sys/class/hidraw/hidrawN/device` is the HID child device and
    // its parent (`device/..`) holds USB `bInterfaceNumber` and `ep_*` descriptors.
    // Fall back to `device` directly for flat mock sysfs trees.
    let parent = format!("{hid_dev_dir}/..");
    if probe.path_exists(&format!("{parent}/bInterfaceNumber"))
        || probe
            .list_dir(&parent)
            .iter()
            .any(|name| name.starts_with("ep_"))
    {
        parent
    } else {
        hid_dev_dir.to_string()
    }
}

/// Enumerates Linux `/dev/hidraw*` + `/sys/class/hidraw/hidrawN` entries using a generic
/// descriptor probe without checking vendor VID/PIDs.
pub fn enumerate_hidraw_nodes(probe: &dyn SystemFsProbe) -> Vec<HidrawDeviceNode> {
    let mut nodes = Vec::new();
    for name in probe.list_dir("/sys/class/hidraw") {
        if !name.starts_with("hidraw") {
            continue;
        }
        let idx = nodes.len();
        let dev_path = format!("/dev/{name}");
        let hid_dev_dir = format!("/sys/class/hidraw/{name}/device");
        let iface_dir = resolve_usb_interface_dir(probe, &hid_dev_dir);

        let iface_num = read_sysfs_hex_u8(probe, &iface_dir, "bInterfaceNumber").unwrap_or(idx as u8);
        let iface_class =
            read_sysfs_hex_u8(probe, &iface_dir, "bInterfaceClass").unwrap_or(USB_CLASS_HID);
        let iface_subclass = read_sysfs_hex_u8(probe, &iface_dir, "bInterfaceSubClass").unwrap_or(0);
        let iface_protocol = read_sysfs_hex_u8(probe, &iface_dir, "bInterfaceProtocol").unwrap_or(0);

        let usb_parent = format!("{iface_dir}/..");
        let usb_device_group = probe
            .read_to_string(&format!("{usb_parent}/devpath"))
            .filter(|path| !path.trim().is_empty())
            .map(|path| {
                let bus = probe.read_to_string(&format!("{usb_parent}/busnum")).unwrap_or_default();
                format!("{}:{}", bus.trim(), path.trim())
            })
            .or_else(|| probe.read_to_string(&format!("{hid_dev_dir}/usb_device_group")))
            .unwrap_or_else(|| iface_dir.clone());

        let mut endpoints = Vec::new();
        for ep_name in probe.list_dir(&iface_dir) {
            if !ep_name.starts_with("ep_") {
                continue;
            }
            let ep_dir = format!("{iface_dir}/{ep_name}");
            let address = read_sysfs_hex_u8(probe, &ep_dir, "bEndpointAddress").unwrap_or(0);
            let attrs =
                read_sysfs_hex_u8(probe, &ep_dir, "bmAttributes").unwrap_or(USB_ENDPOINT_XFER_INT);
            let max_packet_size = read_sysfs_hex_u16(probe, &ep_dir, "wMaxPacketSize").unwrap_or(0);
            let interval = read_sysfs_hex_u8(probe, &ep_dir, "bInterval").unwrap_or(0);
            endpoints.push(HidEndpointDescriptor {
                address,
                direction: address & USB_DIR_IN,
                transfer_type: attrs & 0x03,
                max_packet_size,
                interval,
            });
        }

        nodes.push(HidrawDeviceNode {
            dev_path,
            sysfs_path: iface_dir,
            usb_device_group,
            interface: HidInterfaceDescriptor {
                index: idx,
                id: iface_num,
                interface_class: iface_class,
                interface_subclass: iface_subclass,
                interface_protocol: iface_protocol,
                endpoints,
            },
        });
    }
    nodes
}

/// Linux `/dev/hidraw*` transport matched generically by USB HID endpoint descriptors
/// grouped by physical parent USB device (never pairing interfaces from two different devices).
#[derive(Clone, Debug)]
pub struct LinuxHidrawTransport {
    nodes: Vec<HidrawDeviceNode>,
    binding: Option<HidImuBinding>,
    imu_dev_path: Option<String>,
    cmd_dev_path: Option<String>,
    #[cfg(target_os = "linux")]
    imu: Option<std::sync::Arc<HidrawReader>>,
    read_timeout_ms: u32,
}

#[cfg(target_os = "linux")]
type HidrawReport = ([u8; HID_IMU_MAX_PACKET_SIZE], usize, u64);

#[cfg(target_os = "linux")]
#[derive(Debug)]
struct HidrawReader {
    reports: std::sync::Mutex<std::sync::mpsc::Receiver<HidrawReport>>,
    stop: std::sync::Arc<std::sync::atomic::AtomicBool>,
    worker: Option<std::thread::JoinHandle<()>>,
}

#[cfg(target_os = "linux")]
impl HidrawReader {
    fn start(mut device: std::fs::File) -> std::io::Result<Self> {
        use std::io::{ErrorKind, Read};
        use std::sync::{atomic::{AtomicBool, Ordering}, mpsc, Arc, Mutex};

        let (tx, reports) = mpsc::sync_channel(32);
        let stop = Arc::new(AtomicBool::new(false));
        let quit = Arc::clone(&stop);
        let worker = std::thread::Builder::new().name("lume-imu".into()).spawn(move || {
            while !quit.load(Ordering::Relaxed) {
                let mut bytes = [0; HID_IMU_MAX_PACKET_SIZE];
                match device.read(&mut bytes) {
                    Ok(0) => break,
                    Ok(len) => {
                        if matches!(tx.try_send((bytes, len, crate::session::clock_ns())), Err(mpsc::TrySendError::Disconnected(_))) {
                            break;
                        }
                    }
                    Err(e) if e.kind() == ErrorKind::WouldBlock => std::thread::sleep(std::time::Duration::from_millis(1)),
                    Err(e) if e.kind() == ErrorKind::Interrupted => {}
                    Err(_) => break,
                }
            }
        })?;
        Ok(Self { reports: Mutex::new(reports), stop, worker: Some(worker) })
    }

    fn read(&self, buf: &mut [u8; HID_IMU_MAX_PACKET_SIZE]) -> Result<Option<(usize, u64)>, HidImuError> {
        use std::sync::mpsc::TryRecvError;

        let reports = self.reports.lock().map_err(|_| HidImuError::Disconnected)?;
        match reports.try_recv() {
            Ok((bytes, len, recv_ns)) => {
                buf[..len].copy_from_slice(&bytes[..len]);
                Ok(Some((len, recv_ns)))
            }
            Err(TryRecvError::Empty) => Ok(None),
            Err(TryRecvError::Disconnected) => Err(HidImuError::Disconnected),
        }
    }
}

#[cfg(target_os = "linux")]
impl Drop for HidrawReader {
    fn drop(&mut self) {
        self.stop.store(true, std::sync::atomic::Ordering::Relaxed);
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}

impl LinuxHidrawTransport {
    pub fn discover(probe: &dyn SystemFsProbe) -> Self {
        Self {
            nodes: enumerate_hidraw_nodes(probe),
            binding: None,
            imu_dev_path: None,
            cmd_dev_path: None,
            #[cfg(target_os = "linux")]
            imu: None,
            read_timeout_ms: 50,
        }
    }

    pub fn with_read_timeout_ms(mut self, timeout_ms: u32) -> Self {
        self.read_timeout_ms = timeout_ms.clamp(1, 5_000);
        self
    }

    pub fn read_timeout_ms(&self) -> u32 {
        self.read_timeout_ms
    }

    pub fn imu_dev_path(&self) -> Option<&str> {
        self.imu_dev_path.as_deref()
    }

    pub fn cmd_dev_path(&self) -> Option<&str> {
        self.cmd_dev_path.as_deref()
    }
}

impl HidImuTransport for LinuxHidrawTransport {
    fn open(&mut self) -> Result<HidImuBinding, HidImuError> {
        let mut groups: std::collections::BTreeMap<&str, Vec<&HidrawDeviceNode>> =
            std::collections::BTreeMap::new();
        for node in &self.nodes {
            groups.entry(node.usb_device_group.as_str()).or_default().push(node);
        }
        for group_nodes in groups.values() {
            let descriptors: Vec<HidInterfaceDescriptor> =
                group_nodes.iter().map(|n| n.interface.clone()).collect();
            if let Some(binding) = match_hid_imu_interfaces(&descriptors) {
                self.imu_dev_path = self
                    .nodes
                    .get(binding.imu_interface_index)
                    .map(|n| n.dev_path.clone());
                self.cmd_dev_path = self
                    .nodes
                    .get(binding.cmd_interface_index)
                    .map(|n| n.dev_path.clone());
                self.binding = Some(binding);
                return Ok(binding);
            }
        }
        Err(HidImuError::DeviceNotFound)
    }

    fn send_command(
        &mut self,
        cmd: &[u8; HID_CMD_PACKET_SIZE],
    ) -> Result<[u8; HID_CMD_PACKET_SIZE], HidImuError> {
        let Some(cmd_path) = &self.cmd_dev_path else {
            return Err(HidImuError::Disconnected);
        };
        #[cfg(target_os = "linux")]
        {
            use std::fs::OpenOptions;
            use std::io::{ErrorKind, Read, Write};
            #[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
            use std::os::unix::fs::OpenOptionsExt;

            let imu_path = self.imu_dev_path.as_ref().ok_or(HidImuError::Disconnected)?;
            let mut opts = OpenOptions::new();
            opts.read(true).write(true);
            #[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
            {
                const O_NONBLOCK_LINUX: i32 = 0o4000;
                opts.custom_flags(O_NONBLOCK_LINUX);
            }
            let mut file = opts
                .open(cmd_path)
                .map_err(|e| HidImuError::Io(e.to_string()))?;
            let imu = opts.write(false).open(imu_path).map_err(|e| HidImuError::Io(e.to_string()))?;
            file.write_all(cmd)
                .map_err(|e| HidImuError::Io(e.to_string()))?;
            let deadline = std::time::Instant::now()
                + std::time::Duration::from_millis(u64::from(self.read_timeout_ms));
            let mut reply = [0u8; HID_CMD_PACKET_SIZE];
            loop {
                match file.read(&mut reply) {
                    Ok(n) if n >= 7 && is_enable_agm_ack(&reply[..n]) => {
                        self.imu = Some(std::sync::Arc::new(
                            HidrawReader::start(imu).map_err(|e| HidImuError::Io(e.to_string()))?,
                        ));
                        return Ok(reply);
                    }
                    Ok(_) => return Err(HidImuError::CommandAckFailed),
                    Err(e) if e.kind() == ErrorKind::WouldBlock => {
                        if std::time::Instant::now() >= deadline {
                            return Err(HidImuError::CommandAckFailed);
                        }
                        std::thread::sleep(std::time::Duration::from_millis(2));
                    }
                    Err(e) => return Err(HidImuError::Io(e.to_string())),
                }
            }
        }
        #[cfg(not(target_os = "linux"))]
        {
            let _ = (cmd, cmd_path);
            Err(HidImuError::LibraryUnavailable(
                "hidraw kernel I/O requires Linux".to_string(),
            ))
        }
    }

    fn read_imu_report(
        &mut self,
        buf: &mut [u8; HID_IMU_MAX_PACKET_SIZE],
    ) -> Result<Option<(usize, u64)>, HidImuError> {
        #[cfg(target_os = "linux")]
        {
            self.imu.as_deref().ok_or(HidImuError::Disconnected)?.read(buf)
        }
        #[cfg(not(target_os = "linux"))]
        {
            let _ = buf;
            Err(HidImuError::Disconnected)
        }
    }

    fn close(&mut self) {
        #[cfg(target_os = "linux")]
        {
            self.imu = None;
        }
        self.binding = None;
        self.imu_dev_path = None;
        self.cmd_dev_path = None;
    }
}

/// Runtime probe & dynamic abstraction for `libhidapi` (`libhidapi-hidraw.so.0` / `libhidapi-libusb.so.0`).
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct HidapiProbeResult {
    pub library_path: Option<String>,
    pub available: bool,
}

pub fn probe_hidapi_runtime(probe: &dyn SystemFsProbe) -> HidapiProbeResult {
    let library_path = probe_shared_lib(
        probe,
        HIDAPI_SEARCH_DIRS,
        &["libhidapi-hidraw.so.0", "libhidapi-libusb.so.0"],
    );
    HidapiProbeResult {
        available: library_path.is_some(),
        library_path,
    }
}

/// Dynamic `hidapi` backend abstraction (never statically links libhidapi).
#[derive(Clone, Debug)]
pub struct HidapiDynamicTransport {
    probe: HidapiProbeResult,
}

impl HidapiDynamicTransport {
    pub fn probe(fs: &dyn SystemFsProbe) -> Self {
        Self {
            probe: probe_hidapi_runtime(fs),
        }
    }

    pub fn probe_result(&self) -> &HidapiProbeResult {
        &self.probe
    }
}

impl HidImuTransport for HidapiDynamicTransport {
    fn open(&mut self) -> Result<HidImuBinding, HidImuError> {
        if !self.probe.available {
            return Err(HidImuError::LibraryUnavailable(
                "libhidapi-hidraw.so.0 / libhidapi-libusb.so.0 not installed".to_string(),
            ));
        }
        Err(HidImuError::DeviceNotFound)
    }

    fn send_command(
        &mut self,
        _cmd: &[u8; HID_CMD_PACKET_SIZE],
    ) -> Result<[u8; HID_CMD_PACKET_SIZE], HidImuError> {
        Err(HidImuError::Disconnected)
    }

    fn read_imu_report(
        &mut self,
        _buf: &mut [u8; HID_IMU_MAX_PACKET_SIZE],
    ) -> Result<Option<(usize, u64)>, HidImuError> {
        Err(HidImuError::Disconnected)
    }

    fn close(&mut self) {}
}

/// Deterministic 500 Hz synthetic HID AGM transport for CI unit, drift, recenter, and late-latch tests.
#[derive(Clone, Debug)]
pub struct MockHidImuTransport {
    rate_hz: u32,
    byte_order: HidByteOrder,
    include_checksum: bool,
    accel_in_g: bool,
    tick_rate_hz: f64,
    gyro_enu_dps: [f32; 3],
    accel_enu: [f32; 3],
    noise_amp_dps: f32,
    next_counter: u16,
    step_index: u64,
    start_recv_ns: u64,
    opened: bool,
    command_count: u32,
    queued_packets: VecDeque<([u8; HID_IMU_MAX_PACKET_SIZE], usize, u64)>,
}

impl MockHidImuTransport {
    pub fn new(rate_hz: u32, start_recv_ns: u64) -> Self {
        Self {
            rate_hz,
            byte_order: HidByteOrder::LittleEndian,
            include_checksum: true,
            accel_in_g: false,
            tick_rate_hz: 1_000_000.0,
            gyro_enu_dps: [0.0, 0.0, 0.0],
            accel_enu: [0.0, 0.0, STANDARD_GRAVITY_MPS2],
            noise_amp_dps: 0.0,
            next_counter: 1,
            step_index: 0,
            start_recv_ns,
            opened: false,
            command_count: 0,
            queued_packets: VecDeque::new(),
        }
    }

    pub fn with_byte_order(mut self, order: HidByteOrder) -> Self {
        self.byte_order = order;
        self
    }

    pub fn with_accel_in_g(mut self, in_g: bool) -> Self {
        self.accel_in_g = in_g;
        if in_g {
            self.accel_enu = [0.0, 0.0, 1.0];
        } else {
            self.accel_enu = [0.0, 0.0, STANDARD_GRAVITY_MPS2];
        }
        self
    }

    pub fn with_tick_rate_hz(mut self, hz: f64) -> Self {
        self.tick_rate_hz = hz;
        self
    }

    pub fn set_gyro_enu_dps(&mut self, gyro_dps: [f32; 3], noise_amp_dps: f32) {
        self.gyro_enu_dps = gyro_dps;
        self.noise_amp_dps = noise_amp_dps;
    }

    pub fn set_checksum_enabled(&mut self, enabled: bool) {
        self.include_checksum = enabled;
    }

    /// Enqueues `count` synthetic 50-byte AGM packets at `self.rate_hz`.
    pub fn enqueue_samples(&mut self, count: usize) {
        let step_ns = 1_000_000_000u64 / u64::from(self.rate_hz.max(1));
        for _ in 0..count {
            let idx = self.step_index;
            self.step_index = self.step_index.saturating_add(1);
            let recv_ns = self.start_recv_ns.saturating_add(idx.saturating_mul(step_ns));
            let raw_ts = ((idx as f64 * (step_ns as f64) * 1e-9) * self.tick_rate_hz).round() as u32;
            let sign = if idx.is_multiple_of(2) { 1.0 } else { -1.0 };
            let gyro = [
                self.gyro_enu_dps[0] + sign * self.noise_amp_dps,
                self.gyro_enu_dps[1] - sign * self.noise_amp_dps,
                self.gyro_enu_dps[2] + sign * self.noise_amp_dps,
            ];
            let agm = encode_agm_packet(
                self.next_counter,
                self.accel_enu,
                gyro,
                [0.2, -0.1, 0.4],
                raw_ts,
                self.byte_order,
                self.include_checksum,
            );
            self.next_counter = self.next_counter.wrapping_add(1);
            let mut full = [0u8; HID_IMU_MAX_PACKET_SIZE];
            full[..HID_AGM_PACKET_BYTES].copy_from_slice(&agm);
            self.queued_packets.push_back((full, HID_AGM_PACKET_BYTES, recv_ns));
        }
    }

    /// Injects a raw packet (e.g. for corrupted-checksum or malformed-frame tests).
    pub fn enqueue_raw_packet(&mut self, data: &[u8], recv_ns: u64) {
        let mut full = [0u8; HID_IMU_MAX_PACKET_SIZE];
        let n = data.len().min(HID_IMU_MAX_PACKET_SIZE);
        full[..n].copy_from_slice(&data[..n]);
        self.queued_packets.push_back((full, n, recv_ns));
    }

    pub fn command_count(&self) -> u32 {
        self.command_count
    }

    pub fn queued_len(&self) -> usize {
        self.queued_packets.len()
    }
}

impl HidImuTransport for MockHidImuTransport {
    fn open(&mut self) -> Result<HidImuBinding, HidImuError> {
        let descriptors = vec![
            HidInterfaceDescriptor {
                index: 0,
                id: 1,
                interface_class: USB_CLASS_HID,
                interface_subclass: 0,
                interface_protocol: 0,
                endpoints: vec![HidEndpointDescriptor {
                    address: 0x81,
                    direction: USB_DIR_IN,
                    transfer_type: USB_ENDPOINT_XFER_INT,
                    max_packet_size: HID_IMU_MAX_PACKET_SIZE as u16,
                    interval: 2,
                }],
            },
            HidInterfaceDescriptor {
                index: 1,
                id: 2,
                interface_class: USB_CLASS_HID,
                interface_subclass: 0,
                interface_protocol: 0,
                endpoints: vec![
                    HidEndpointDescriptor {
                        address: 0x82,
                        direction: USB_DIR_IN,
                        transfer_type: USB_ENDPOINT_XFER_INT,
                        max_packet_size: HID_CMD_PACKET_SIZE as u16,
                        interval: 4,
                    },
                    HidEndpointDescriptor {
                        address: 0x02,
                        direction: USB_DIR_OUT,
                        transfer_type: USB_ENDPOINT_XFER_INT,
                        max_packet_size: HID_CMD_PACKET_SIZE as u16,
                        interval: 4,
                    },
                ],
            },
        ];
        let binding = match_hid_imu_interfaces(&descriptors).ok_or(HidImuError::DeviceNotFound)?;
        self.opened = true;
        Ok(binding)
    }

    fn send_command(
        &mut self,
        cmd: &[u8; HID_CMD_PACKET_SIZE],
    ) -> Result<[u8; HID_CMD_PACKET_SIZE], HidImuError> {
        if !self.opened {
            return Err(HidImuError::Disconnected);
        }
        self.command_count = self.command_count.saturating_add(1);
        let mut ack = *cmd;
        ack[0] = 0x05;
        ack[1] = 0x55;
        ack[6] = HID_REPORT_TYPE_AGM;
        ack[HID_CMD_PACKET_SIZE - 1] = checksum8(&ack[..HID_CMD_PACKET_SIZE - 1]);
        Ok(ack)
    }

    fn read_imu_report(
        &mut self,
        buf: &mut [u8; HID_IMU_MAX_PACKET_SIZE],
    ) -> Result<Option<(usize, u64)>, HidImuError> {
        if !self.opened {
            return Err(HidImuError::Disconnected);
        }
        let Some((pkt, len, recv_ns)) = self.queued_packets.pop_front() else {
            return Ok(None);
        };
        buf.copy_from_slice(&pkt);
        Ok(Some((len, recv_ns)))
    }

    fn close(&mut self) {
        self.opened = false;
    }
}

/// Contract 2 [`PoseProvider`] reading USB HID AGM reports into [`HeadTracker`].
///
/// Enforces >= 200 Hz (default 500 Hz), stationary gyro-bias drift suppression,
/// smooth <= 15 ms recentering, and forward scanout prediction for late-latching.
pub struct HidImuPoseProvider<T: HidImuTransport> {
    transport: T,
    decoder: AgmPacketDecoder,
    tracker: HeadTracker,
    rate_hz: u32,
    started: bool,
    binding: Option<HidImuBinding>,
    anchor_host_ns: Option<u64>,
    last_pushed_ts_ns: Option<u64>,
    valid_packets: u64,
    dropped_packets: u64,
}

impl<T: HidImuTransport> HidImuPoseProvider<T> {
    pub fn new(transport: T, rate_hz: u32) -> Result<Self, PoseError> {
        if rate_hz < MIN_SAMPLING_RATE_HZ {
            return Err(PoseError::InvalidConfig);
        }
        let tracker = HeadTracker::new(rate_hz)?;
        Ok(Self {
            transport,
            decoder: AgmPacketDecoder::new(),
            tracker,
            rate_hz,
            started: false,
            binding: None,
            anchor_host_ns: None,
            last_pushed_ts_ns: None,
            valid_packets: 0,
            dropped_packets: 0,
        })
    }

    pub fn with_default_rate(transport: T) -> Result<Self, PoseError> {
        Self::new(transport, DEFAULT_SAMPLING_RATE_HZ)
    }

    /// Opens the HID transport, enables AGM IMU streaming, and validates the ACK reply.
    pub fn start(&mut self) -> Result<HidImuBinding, HidImuError> {
        let binding = self.transport.open()?;
        let cmd = build_enable_agm_command(1);
        let ack = self.transport.send_command(&cmd).inspect_err(|_| self.transport.close())?;
        if !is_enable_agm_ack(&ack) {
            self.transport.close();
            return Err(HidImuError::CommandAckFailed);
        }
        self.decoder.reset();
        self.anchor_host_ns = None;
        self.binding = Some(binding);
        self.started = true;
        Ok(binding)
    }

    pub fn stop(&mut self) {
        self.transport.close();
        self.started = false;
        self.binding = None;
    }

    pub fn transport(&self) -> &T {
        &self.transport
    }

    pub fn transport_mut(&mut self) -> &mut T {
        &mut self.transport
    }

    pub fn decoder(&self) -> &AgmPacketDecoder {
        &self.decoder
    }

    pub fn binding(&self) -> Option<HidImuBinding> {
        self.binding
    }

    pub fn valid_packets(&self) -> u64 {
        self.valid_packets
    }

    pub fn dropped_packets(&self) -> u64 {
        self.dropped_packets
    }

    /// Drains up to `max_packets` queued HID reports into `HeadTracker`.
    pub fn pump(&mut self, max_packets: usize) -> Result<usize, PoseError> {
        if !self.started {
            return Err(PoseError::Disconnected);
        }
        let mut buf = [0u8; HID_IMU_MAX_PACKET_SIZE];
        let mut processed = 0usize;
        for _ in 0..max_packets {
            let report = self
                .transport
                .read_imu_report(&mut buf)
                .map_err(|_| PoseError::Disconnected)?;
            let Some((len, recv_ns)) = report else {
                break;
            };
            if len > buf.len() {
                self.dropped_packets = self.dropped_packets.saturating_add(1);
                continue;
            }
            let Some(sample) = self.decoder.decode(&buf[..len], recv_ns) else {
                self.dropped_packets = self.dropped_packets.saturating_add(1);
                continue;
            };
            let host_ts_ns = self.resolve_monotonic_ts(sample.sample_ns, recv_ns);
            if self
                .tracker
                .push_imu(sample.gyro_rad_s, sample.accel_mps2, host_ts_ns)
                .is_ok()
            {
                self.last_pushed_ts_ns = Some(host_ts_ns);
                self.valid_packets = self.valid_packets.saturating_add(1);
                processed += 1;
            } else {
                self.dropped_packets = self.dropped_packets.saturating_add(1);
            }
        }
        Ok(processed)
    }

    fn resolve_monotonic_ts(&mut self, decoded_sample_ns: u64, recv_ns: u64) -> u64 {
        let candidate = if decoded_sample_ns == 0 {
            let base = if recv_ns > 0 {
                recv_ns
            } else {
                self.last_pushed_ts_ns.map_or(1, |t| t.saturating_add(1))
            };
            self.anchor_host_ns = Some(base);
            base
        } else {
            let anchor = *self.anchor_host_ns.get_or_insert(recv_ns);
            anchor.saturating_add(decoded_sample_ns)
        };
        match self.last_pushed_ts_ns {
            Some(last) if candidate <= last => last.saturating_add(1),
            _ => candidate,
        }
    }
}

impl<T: HidImuTransport> PoseProvider for HidImuPoseProvider<T> {
    fn latest_pose(&mut self) -> Result<LumePoseSample, PoseError> {
        let _ = self.pump(128)?;
        self.tracker.latest_pose()
    }

    fn predicted_pose(&mut self, target_ns: u64) -> Result<LumePoseSample, PoseError> {
        let sample = self.latest_pose()?;
        Ok(predict_pose(&sample, target_ns))
    }

    fn recenter(&mut self) -> Result<(), PoseError> {
        let _ = self.pump(64)?;
        self.tracker.recenter()
    }

    fn nominal_rate_hz(&self) -> u32 {
        self.rate_hz
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::drm_kms::MockSystemProbe;
    use lume_pose::MAX_RECENTER_DURATION_NS;

    #[cfg(target_os = "linux")]
    #[test]
    fn hidraw_reader_delivers_reports_and_detects_disconnect() {
        use std::{fs::File, io::Write, os::fd::OwnedFd, os::unix::net::UnixStream};
        use std::time::{Duration, Instant};

        let (device, mut writer) = UnixStream::pair().unwrap();
        device.set_nonblocking(true).unwrap();
        let reader = HidrawReader::start(File::from(OwnedFd::from(device))).unwrap();
        writer.write_all(&[2; 50]).unwrap();
        drop(writer);
        let mut buf = [0; HID_IMU_MAX_PACKET_SIZE];
        let start = Instant::now();
        loop {
            if let Some((len, timestamp)) = reader.read(&mut buf).unwrap() {
                assert_eq!(&buf[..len], &[2; 50]);
                assert!(timestamp > 0);
                break;
            }
            assert!(start.elapsed() < Duration::from_secs(1));
            std::thread::yield_now();
        }
        while !matches!(reader.read(&mut buf), Err(HidImuError::Disconnected)) {
            assert!(start.elapsed() < Duration::from_secs(1));
            std::thread::yield_now();
        }
    }

    #[test]
    fn generic_hid_matcher_binds_64b_imu_and_24b_cmd_without_vendor_ids() {
        let probe = MockSystemProbe::new("x86_64")
            .with_dir("/sys/class/hidraw", vec!["hidraw0".into(), "hidraw1".into()])
            .with_file("/sys/class/hidraw/hidraw0/device/../devpath", "1.2")
            .with_file("/sys/class/hidraw/hidraw1/device/../devpath", "1.2")
            .with_file("/sys/class/hidraw/hidraw0/device/bInterfaceNumber", "01")
            .with_file("/sys/class/hidraw/hidraw0/device/bInterfaceClass", "03")
            .with_file("/sys/class/hidraw/hidraw0/device/bInterfaceSubClass", "00")
            .with_file("/sys/class/hidraw/hidraw0/device/bInterfaceProtocol", "00")
            .with_dir("/sys/class/hidraw/hidraw0/device", vec!["ep_81".into()])
            .with_file("/sys/class/hidraw/hidraw0/device/ep_81/bEndpointAddress", "81")
            .with_file("/sys/class/hidraw/hidraw0/device/ep_81/bmAttributes", "03")
            .with_file("/sys/class/hidraw/hidraw0/device/ep_81/wMaxPacketSize", "0040")
            .with_file("/sys/class/hidraw/hidraw0/device/ep_81/bInterval", "02")
            .with_file("/sys/class/hidraw/hidraw1/device/bInterfaceNumber", "02")
            .with_file("/sys/class/hidraw/hidraw1/device/bInterfaceClass", "03")
            .with_file("/sys/class/hidraw/hidraw1/device/bInterfaceSubClass", "00")
            .with_file("/sys/class/hidraw/hidraw1/device/bInterfaceProtocol", "00")
            .with_dir(
                "/sys/class/hidraw/hidraw1/device",
                vec!["ep_82".into(), "ep_02".into()],
            )
            .with_file("/sys/class/hidraw/hidraw1/device/ep_82/bEndpointAddress", "82")
            .with_file("/sys/class/hidraw/hidraw1/device/ep_82/bmAttributes", "03")
            .with_file("/sys/class/hidraw/hidraw1/device/ep_82/wMaxPacketSize", "0018")
            .with_file("/sys/class/hidraw/hidraw1/device/ep_82/bInterval", "04")
            .with_file("/sys/class/hidraw/hidraw1/device/ep_02/bEndpointAddress", "02")
            .with_file("/sys/class/hidraw/hidraw1/device/ep_02/bmAttributes", "03")
            .with_file("/sys/class/hidraw/hidraw1/device/ep_02/wMaxPacketSize", "0018")
            .with_file("/sys/class/hidraw/hidraw1/device/ep_02/bInterval", "04");

        let mut transport = LinuxHidrawTransport::discover(&probe);
        let binding = transport.open().expect("should match generic HID descriptors");
        assert_eq!(binding.imu_interface_index, 0);
        assert_eq!(binding.cmd_interface_index, 1);
        assert_eq!(transport.imu_dev_path(), Some("/dev/hidraw0"));
        assert_eq!(transport.cmd_dev_path(), Some("/dev/hidraw1"));

        // Ensure skipped non-hidraw entries do not shift indices and distinct USB devices do not cross-pair.
        let disjoint_probe = MockSystemProbe::new("x86_64")
            .with_dir(
                "/sys/class/hidraw",
                vec!["README".into(), "hidraw0".into(), "hidraw1".into()],
            )
            .with_file("/sys/class/hidraw/hidraw0/device/../bInterfaceNumber", "01")
            .with_file("/sys/class/hidraw/hidraw0/device/../bInterfaceClass", "03")
            .with_file("/sys/class/hidraw/hidraw0/device/../bInterfaceSubClass", "00")
            .with_file("/sys/class/hidraw/hidraw0/device/../bInterfaceProtocol", "00")
            .with_file("/sys/class/hidraw/hidraw0/device/../../devpath", "1.2")
            .with_file("/sys/class/hidraw/hidraw0/device/../../busnum", "1")
            .with_dir("/sys/class/hidraw/hidraw0/device/..", vec!["ep_81".into()])
            .with_file("/sys/class/hidraw/hidraw0/device/../ep_81/bEndpointAddress", "81")
            .with_file("/sys/class/hidraw/hidraw0/device/../ep_81/bmAttributes", "03")
            .with_file("/sys/class/hidraw/hidraw0/device/../ep_81/wMaxPacketSize", "0040")
            .with_file("/sys/class/hidraw/hidraw0/device/../ep_81/bInterval", "02")
            .with_file("/sys/class/hidraw/hidraw1/device/../bInterfaceNumber", "02")
            .with_file("/sys/class/hidraw/hidraw1/device/../bInterfaceClass", "03")
            .with_file("/sys/class/hidraw/hidraw1/device/../bInterfaceSubClass", "00")
            .with_file("/sys/class/hidraw/hidraw1/device/../bInterfaceProtocol", "00")
            .with_file("/sys/class/hidraw/hidraw1/device/../../devpath", "1.2")
            .with_file("/sys/class/hidraw/hidraw1/device/../../busnum", "2")
            .with_dir(
                "/sys/class/hidraw/hidraw1/device/..",
                vec!["ep_82".into(), "ep_02".into()],
            )
            .with_file("/sys/class/hidraw/hidraw1/device/../ep_82/bEndpointAddress", "82")
            .with_file("/sys/class/hidraw/hidraw1/device/../ep_82/bmAttributes", "03")
            .with_file("/sys/class/hidraw/hidraw1/device/../ep_82/wMaxPacketSize", "0018")
            .with_file("/sys/class/hidraw/hidraw1/device/../ep_82/bInterval", "04")
            .with_file("/sys/class/hidraw/hidraw1/device/../ep_02/bEndpointAddress", "02")
            .with_file("/sys/class/hidraw/hidraw1/device/../ep_02/bmAttributes", "03")
            .with_file("/sys/class/hidraw/hidraw1/device/../ep_02/wMaxPacketSize", "0018")
            .with_file("/sys/class/hidraw/hidraw1/device/../ep_02/bInterval", "04");

        let mut disjoint = LinuxHidrawTransport::discover(&disjoint_probe);
        assert_eq!(disjoint.open(), Err(HidImuError::DeviceNotFound));
    }

    #[test]
    fn rejects_rate_below_contract2_minimum() {
        let transport = MockHidImuTransport::new(100, 1_000_000);
        assert_eq!(
            HidImuPoseProvider::new(transport, 199).err(),
            Some(PoseError::InvalidConfig)
        );
    }

    #[test]
    fn checksum_enforcement_drops_corrupt_packets_after_latching() {
        let mut transport = MockHidImuTransport::new(500, 10_000_000);
        transport.enqueue_samples(6);
        let mut bad = encode_agm_packet(
            99,
            [0.0, 0.0, STANDARD_GRAVITY_MPS2],
            [0.0, 0.0, 0.0],
            [0.0, 0.0, 0.0],
            14_000,
            HidByteOrder::LittleEndian,
            true,
        );
        bad[HID_AGM_PACKET_BYTES - 1] ^= 0xFF;
        transport.enqueue_raw_packet(&bad, 24_000_000);

        let mut provider = HidImuPoseProvider::with_default_rate(transport).unwrap();
        provider.start().unwrap();
        assert_eq!(provider.pump(10).unwrap(), 6);
        assert!(provider.decoder().is_checksum_enforced());
        assert_eq!(provider.dropped_packets(), 1);
    }

    #[test]
    fn big_endian_g_scaled_and_non_1mhz_clock_calibrate_accurately() {
        let mut transport = MockHidImuTransport::new(500, 1_000_000)
            .with_byte_order(HidByteOrder::BigEndian)
            .with_accel_in_g(true)
            .with_tick_rate_hz(900_000.0);
        transport.enqueue_samples(600);

        let mut provider = HidImuPoseProvider::with_default_rate(transport).unwrap();
        provider.start().unwrap();
        let count = provider.pump(700).unwrap();
        assert_eq!(count, 600);
        assert_eq!(
            provider.decoder().detected_byte_order(),
            Some(HidByteOrder::BigEndian)
        );
        let rate = provider.decoder().estimated_tick_rate_hz();
        assert!(
            (rate - 900_000.0).abs() < 20_000.0,
            "expected ~900 kHz calibrated tick rate, got {rate}"
        );
    }

    #[test]
    fn stationary_drift_suppression_recenter_within_15ms_and_late_latch_prediction() {
        let mut transport = MockHidImuTransport::new(500, 1_000_000);
        // 1) Stationary with small MEMS gyro bias (0.5 deg/s around Z_enu -> Y_rub yaw).
        transport.set_gyro_enu_dps([0.0, 0.0, 0.5], 0.05);
        transport.enqueue_samples(350); // 700 ms stationary -> drift estimator learns bias

        let mut provider = HidImuPoseProvider::with_default_rate(transport).unwrap();
        provider.start().unwrap();
        provider.pump(400).unwrap();
        let rest_pose = provider.latest_pose().unwrap();
        assert!(rest_pose.is_stationary(), "should detect stationary bias state");

        // 2) Deliberate yaw turn at 90 deg/s for 400 ms (~36 deg).
        provider.transport_mut().set_gyro_enu_dps([0.0, 0.0, 90.0], 0.0);
        provider.transport_mut().enqueue_samples(200);
        provider.pump(250).unwrap();
        let turned = provider.latest_pose().unwrap();
        assert!(!turned.is_stationary());
        assert!(turned.orientation().yaw_rad().abs() > 0.3);

        // Late-latch forward prediction 10 ms ahead advances yaw monotonically.
        let predicted = provider
            .predicted_pose(turned.sensor_ts_ns + 10_000_000)
            .unwrap();
        assert!(predicted.orientation().yaw_rad() > turned.orientation().yaw_rad());

        // 3) Smooth recenter completes within <= 15 ms (<= 1 frame at 60 Hz).
        provider.transport_mut().set_gyro_enu_dps([0.0, 0.0, 0.0], 0.0);
        provider.recenter().unwrap();
        provider.transport_mut().enqueue_samples(10); // 20 ms (> MAX_RECENTER_DURATION_NS)
        provider.pump(10).unwrap();
        let after = provider.latest_pose().unwrap();
        assert!(
            after.sensor_ts_ns - turned.sensor_ts_ns >= MAX_RECENTER_DURATION_NS,
            "advanced past recenter window"
        );
        assert!(
            after.orientation().yaw_rad().abs() < 0.05,
            "yaw should settle near 0 after recenter, got {}",
            after.orientation().yaw_rad()
        );
    }
}

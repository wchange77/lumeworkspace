#![forbid(unsafe_code)]

//! External display geometry and a Contract 2 provider supplied by the host.

use std::collections::BTreeMap;
use std::io::{self, Read};
use std::str::FromStr;

use lume_pose::{PoseError, PoseProvider, MIN_SAMPLING_RATE_HZ};
use serde::Deserialize;

const MAX_PROFILE_BYTES: u64 = 4096;

#[derive(Clone, Copy, Debug, Deserialize, PartialEq, Eq)]
pub enum StereoLayout {
    #[serde(rename = "mono")]
    Mono,
    #[serde(rename = "sbs_half")]
    SideBySideHalf,
    #[serde(rename = "sbs_full")]
    SideBySideFull,
}

#[derive(Clone, Copy, Debug, Deserialize, PartialEq)]
#[serde(deny_unknown_fields)]
pub struct DisplayProfile {
    pub panel_width: u32,
    pub panel_height: u32,
    pub refresh_hz: f64,
    pub horizontal_fov_deg: f32,
    pub vertical_fov_deg: f32,
    pub stereo_layout: StereoLayout,
}

#[derive(Clone, Copy, Debug, Deserialize, PartialEq)]
#[serde(deny_unknown_fields)]
pub struct GlassesProfile {
    pub display: DisplayProfile,
    pub eye_offsets_m: [[f32; 3]; 2],
}

impl GlassesProfile {
    /// Reads a strict JSON profile of at most 4 KiB.
    pub fn read_json(source: impl Read) -> io::Result<Self> {
        let mut bytes = Vec::new();
        source.take(MAX_PROFILE_BYTES + 1).read_to_end(&mut bytes)?;
        if bytes.len() as u64 > MAX_PROFILE_BYTES {
            return Err(invalid_profile("glasses profile exceeds 4 KiB"));
        }
        let profile: Self =
            serde_json::from_slice(&bytes).map_err(|_| invalid_profile("invalid glasses JSON"))?;
        if !profile.display.is_valid()
            || !profile
                .eye_offsets_m
                .iter()
                .flatten()
                .all(|v| v.is_finite())
        {
            return Err(invalid_profile("invalid glasses geometry"));
        }
        Ok(profile)
    }
}

impl DisplayProfile {
    /// Reads a UTF-8 profile of at most 4 KiB from a host-provided source.
    ///
    /// Each field must occur once as a key/value pair separated by an equals sign.
    /// Blank lines and full-line comments beginning with '#' are allowed.
    pub fn read(source: impl Read) -> io::Result<Self> {
        let mut text = String::new();
        source
            .take(MAX_PROFILE_BYTES + 1)
            .read_to_string(&mut text)?;
        if text.len() as u64 > MAX_PROFILE_BYTES {
            return Err(invalid_profile("display profile exceeds 4 KiB"));
        }

        let mut fields = BTreeMap::new();
        for line in text.lines().map(str::trim) {
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            let (key, value) = line
                .split_once('=')
                .ok_or_else(|| invalid_profile("expected a display profile key/value pair"))?;
            if fields.insert(key.trim(), value.trim()).is_some() {
                return Err(invalid_profile("duplicate display profile field"));
            }
        }

        let stereo_layout = match fields.remove("stereo_layout") {
            Some("mono") => StereoLayout::Mono,
            Some("sbs_half") => StereoLayout::SideBySideHalf,
            Some("sbs_full") => StereoLayout::SideBySideFull,
            _ => return Err(invalid_profile("invalid or missing stereo_layout")),
        };
        let profile = Self {
            panel_width: parse_field(&mut fields, "panel_width")?,
            panel_height: parse_field(&mut fields, "panel_height")?,
            refresh_hz: parse_field(&mut fields, "refresh_hz")?,
            horizontal_fov_deg: parse_field(&mut fields, "horizontal_fov_deg")?,
            vertical_fov_deg: parse_field(&mut fields, "vertical_fov_deg")?,
            stereo_layout,
        };
        if !fields.is_empty() {
            return Err(invalid_profile("unknown display profile field"));
        }
        if !profile.is_valid() {
            return Err(invalid_profile(
                "display geometry or refresh is out of range",
            ));
        }
        Ok(profile)
    }

    pub fn is_valid(&self) -> bool {
        self.panel_width > 0
            && self.panel_height > 0
            && (self.stereo_layout == StereoLayout::Mono || self.panel_width.is_multiple_of(2))
            && (1.0..=1_000_000_000.0).contains(&self.refresh_hz)
            && [self.horizontal_fov_deg, self.vertical_fov_deg]
                .into_iter()
                .all(|fov| fov > 0.0 && fov < 180.0)
    }
}

fn parse_field<T: FromStr>(fields: &mut BTreeMap<&str, &str>, name: &str) -> io::Result<T> {
    fields
        .remove(name)
        .and_then(|value| value.parse().ok())
        .ok_or_else(|| invalid_profile(format!("invalid or missing {name}")))
}

fn invalid_profile(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}

/// An external display profile paired with a pose provider on the host clock.
pub struct Glasses<P: PoseProvider> {
    profile: DisplayProfile,
    provider: P,
}

impl<P: PoseProvider> Glasses<P> {
    pub fn attach(profile: DisplayProfile, provider: P) -> Result<Self, PoseError> {
        if !profile.is_valid() || provider.nominal_rate_hz() < MIN_SAMPLING_RATE_HZ {
            return Err(PoseError::InvalidConfig);
        }
        Ok(Self { profile, provider })
    }

    pub fn profile(&self) -> &DisplayProfile {
        &self.profile
    }

    pub fn pose_provider(&mut self) -> &mut P {
        &mut self.provider
    }
}

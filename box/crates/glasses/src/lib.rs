#![forbid(unsafe_code)]

//! External display geometry and a Contract 2 provider supplied by the host.

use std::collections::BTreeMap;
use std::io::{self, Read};
use std::str::FromStr;

use lume_pose::{PoseError, PoseProvider, MIN_SAMPLING_RATE_HZ};

const MAX_PROFILE_BYTES: u64 = 4096;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StereoLayout {
    Mono,
    SideBySideHalf,
    SideBySideFull,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct DisplayProfile {
    pub panel_width: u32,
    pub panel_height: u32,
    pub refresh_hz: f64,
    pub horizontal_fov_deg: f32,
    pub vertical_fov_deg: f32,
    pub stereo_layout: StereoLayout,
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
        if !profile.valid() {
            return Err(invalid_profile(
                "display geometry or refresh is out of range",
            ));
        }
        Ok(profile)
    }

    fn valid(&self) -> bool {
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
pub struct Glasses<'a, P: PoseProvider + ?Sized> {
    profile: DisplayProfile,
    provider: &'a mut P,
}

impl<'a, P: PoseProvider + ?Sized> Glasses<'a, P> {
    pub fn attach(profile: DisplayProfile, provider: &'a mut P) -> Result<Self, PoseError> {
        if !profile.valid() || provider.nominal_rate_hz() < MIN_SAMPLING_RATE_HZ {
            return Err(PoseError::InvalidConfig);
        }
        Ok(Self { profile, provider })
    }

    pub fn profile(&self) -> &DisplayProfile {
        &self.profile
    }

    pub fn pose_provider(&mut self) -> &mut P {
        self.provider
    }
}

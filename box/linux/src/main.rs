// SPDX-License-Identifier: GPL-3.0-only
#![deny(unsafe_op_in_unsafe_fn)]

//! CLI entrypoint for the LumeWorkspace Linux AR box runtime (`lume-box-linux`).

use std::env;
use std::process::ExitCode;

use lume_box_linux::decode_rkmpp::probe_rkmpp_runtime;
use lume_box_linux::decode_vaapi::probe_vaapi_runtime;
use lume_box_linux::drm_kms::{detect_target, LinuxBoxTarget, RealSystemProbe};
use lume_box_linux::evdev_gpio::discover_input_devices;
use lume_box_linux::hid_imu::probe_hidapi_runtime;
use lume_box_linux::runtime::run_self_test;

const USAGE: &str = "\
lume-box-linux - LumeWorkspace Linux AR box runtime (NUC x86_64 VA-API / RK3588 ARM64 RKMPP)

USAGE:
    lume-box-linux [OPTIONS]

OPTIONS:
    -h, --help                 Print this help message and exit
    --target <nuc|rk3588|auto> Override hardware target detection (default: auto)
    --self-test                Run deterministic offline self-test suite and exit
";

fn main() -> ExitCode {
    let args: Vec<String> = env::args().skip(1).collect();
    match run_cli(&args) {
        Ok(output) => {
            if !output.is_empty() {
                println!("{output}");
            }
            ExitCode::SUCCESS
        }
        Err(err) => {
            eprintln!("lume-box-linux: {err}");
            ExitCode::FAILURE
        }
    }
}

fn run_cli(args: &[String]) -> Result<String, String> {
    let mut target_override: Option<LinuxBoxTarget> = None;
    let mut self_test = false;

    let mut idx = 0usize;
    while idx < args.len() {
        match args[idx].as_str() {
            "-h" | "--help" => return Ok(USAGE.trim_end().to_string()),
            "--self-test" => {
                self_test = true;
                idx += 1;
            }
            "--target" => {
                let raw = args
                    .get(idx + 1)
                    .ok_or_else(|| "--target requires a value: nuc | rk3588 | auto".to_string())?;
                target_override = LinuxBoxTarget::parse_cli_flag(raw).ok_or_else(|| {
                    format!("invalid --target {raw:?}; expected nuc, rk3588, or auto")
                })?;
                idx += 2;
            }
            other if other.starts_with("--target=") => {
                let raw = &other["--target=".len()..];
                target_override = LinuxBoxTarget::parse_cli_flag(raw).ok_or_else(|| {
                    format!("invalid --target {raw:?}; expected nuc, rk3588, or auto")
                })?;
                idx += 1;
            }
            unknown => {
                return Err(format!("unknown argument {unknown:?}; pass --help for usage"));
            }
        }
    }

    let probe = RealSystemProbe;
    let detected = detect_target(&probe);
    let target = target_override.unwrap_or(detected.target);

    if self_test {
        let report = run_self_test(target)?;
        let json = serde_json::to_string_pretty(&report)
            .map_err(|e| format!("failed to serialize self-test report: {e}"))?;
        if !report.passed {
            return Err(format!("self-test failed:\n{json}"));
        }
        return Ok(json);
    }

    let summary = serde_json::json!({
        "target": target.as_str(),
        "decode_pipeline": target.decode_pipeline_name(),
        "probe": detected,
        "vaapi": probe_vaapi_runtime(&probe),
        "rkmpp": probe_rkmpp_runtime(&probe, None),
        "hidapi": probe_hidapi_runtime(&probe),
        "input_devices": discover_input_devices(&probe),
    });
    serde_json::to_string_pretty(&summary)
        .map_err(|e| format!("failed to serialize runtime probe summary: {e}"))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cli_help_and_self_test_flags_work_for_both_targets() {
        let help = run_cli(&["--help".to_string()]).unwrap();
        assert!(help.contains("--self-test"));
        assert!(help.contains("--target"));

        for target in ["nuc", "rk3588", "auto"] {
            let out = run_cli(&[
                "--target".to_string(),
                target.to_string(),
                "--self-test".to_string(),
            ])
            .unwrap();
            assert!(out.contains("\"passed\": true"));
        }

        assert!(run_cli(&["--target".to_string(), "invalid".to_string()]).is_err());
    }
}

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
    --run                      Start the Linux box session
    --hub-socket <path>        Local Hub bus socket
    --scene-seed <path>        Private 32-byte enrolled scene identity
    --profile <path>           Glasses JSON profile (required for display output)
    --headless                 Use CPU_SHM frames and synthetic pose for offline bring-up
    --lau1 <tile:codec:port>   Add a loopback UDP receiver (h264 or h265)
    --evdev <path>             Read a Linux input event device
    --web-remote <addr:port>   Bind the Web remote
    --remote-token-file <path> Read the Web remote access token from a private file
    --drm-device <path>        DRM card (default: /dev/dri/card0)
    --render-node <path>       VA-API render node (default: libavutil discovery)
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
    if args.iter().any(|arg| arg == "--run")
        && !args.iter().any(|arg| arg == "--help" || arg == "-h")
    {
        #[cfg(target_os = "linux")]
        return run_session(args);
        #[cfg(not(target_os = "linux"))]
        return Err("--run requires Linux".into());
    }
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
                return Err(format!(
                    "unknown argument {unknown:?}; pass --help for usage"
                ));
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

#[cfg(target_os = "linux")]
fn run_session(args: &[String]) -> Result<String, String> {
    use lume_box_linux::session::{run, RunOptions};

    let mut options = RunOptions::default();
    let mut target = None;
    let mut args = args.iter();
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--run" => continue,
            "--headless" => {
                options.headless = true;
                continue;
            }
            "--target"
            | "--hub-socket"
            | "--scene-seed"
            | "--profile"
            | "--lau1"
            | "--evdev"
            | "--web-remote"
            | "--remote-token-file"
            | "--drm-device"
            | "--render-node" => {}
            other if other.starts_with("--target=") => {
                target = parse_target(&other["--target=".len()..])?;
                continue;
            }
            other => return Err(format!("invalid --run argument {other:?}; see --help")),
        }
        let value = args
            .next()
            .filter(|s| !s.starts_with("--"))
            .ok_or_else(|| format!("{arg} requires a value"))?;
        match arg.as_str() {
            "--target" => target = parse_target(value)?,
            "--hub-socket" => options.hub_socket = value.into(),
            "--scene-seed" => options.scene_seed = value.into(),
            "--profile" => options.profile = Some(value.into()),
            "--lau1" => options.lau1.push(value.parse()?),
            "--evdev" => options.evdev = Some(value.into()),
            "--web-remote" => {
                options.web_remote = Some(
                    value
                        .parse()
                        .map_err(|_| "invalid --web-remote socket address")?,
                )
            }
            "--remote-token-file" => options.remote_token_file = Some(value.into()),
            "--drm-device" => options.drm_device = Some(value.into()),
            "--render-node" => options.render_node = Some(value.into()),
            _ => unreachable!(),
        }
    }
    run(
        options,
        target.unwrap_or_else(|| detect_target(&RealSystemProbe).target),
    )
}

#[cfg(target_os = "linux")]
fn parse_target(raw: &str) -> Result<Option<LinuxBoxTarget>, String> {
    LinuxBoxTarget::parse_cli_flag(raw)
        .ok_or_else(|| format!("invalid --target {raw:?}; expected nuc, rk3588, or auto"))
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

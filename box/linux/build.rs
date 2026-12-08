// SPDX-License-Identifier: GPL-3.0-only

use std::{env, path::PathBuf, process::Command};

fn main() {
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("linux") {
        return;
    }
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let mut files = vec![
        "native/session.c",
        "../../rtc/src/au_receiver.c",
        "../../rtc/src/au_wire.c",
        "../../rtc/src/annexb.c",
        "../../rtc/src/tile_qos.c",
        "../../rtc/src/frame_pool.c",
        "../../rtc/src/gop_shadow.c",
        "../../rtc/src/decode_ingress.c",
        "../../rtc/src/backend_cpu_shm.c",
    ];
    let mut packages = vec!["libcrypto"];
    let kms = env::var_os("CARGO_FEATURE_KMS").is_some();
    if kms {
        files.extend(["native/decoder.c", "native/scanout.c"]);
        packages.extend(["libavcodec", "libavutil", "libdrm", "gbm", "egl", "glesv2"]);
    }
    for var in [
        "CC",
        "AR",
        "CFLAGS",
        "PKG_CONFIG_PATH",
        "PKG_CONFIG_LIBDIR",
        "PKG_CONFIG_SYSROOT_DIR",
    ] {
        println!("cargo:rerun-if-env-changed={var}");
    }
    for dir in ["native", "../../rtc/include"] {
        println!("cargo:rerun-if-changed={dir}");
    }
    let pkg = Command::new("pkg-config")
        .args(["--cflags", "--libs"])
        .args(&packages)
        .output()
        .expect("run pkg-config");
    assert!(
        pkg.status.success(),
        "install the development packages for {}: {}",
        packages.join(", "),
        String::from_utf8_lossy(&pkg.stderr)
    );
    let flags = String::from_utf8(pkg.stdout).expect("pkg-config output");
    let mut objects = Vec::new();
    let extra = env::var("CFLAGS").unwrap_or_default();
    for (i, file) in files.iter().enumerate() {
        println!("cargo:rerun-if-changed={file}");
        let object = out.join(format!("native-{i}.o"));
        let mut cc = Command::new(env::var_os("CC").unwrap_or_else(|| "cc".into()));
        cc.args([
            "-std=gnu11",
            "-fPIC",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-DLUME_HAVE_CPU_SHM",
            "-I../../rtc/include",
            "-I../../rtc/src",
            "-pthread",
        ]);
        if kms {
            cc.arg("-DLUME_LINUX_KMS");
        }
        cc.args(
            flags
                .split_whitespace()
                .filter(|s| !s.starts_with("-l") && !s.starts_with("-L")),
        );
        let status = cc
            .args(extra.split_whitespace())
            .args(["-c", file, "-o"])
            .arg(&object)
            .status()
            .expect("run C compiler");
        assert!(status.success(), "compile {file}");
        objects.push(object);
    }
    let status = Command::new(env::var_os("AR").unwrap_or_else(|| "ar".into()))
        .arg("crs")
        .arg(out.join("liblume_linux_native.a"))
        .args(objects)
        .status()
        .expect("run archiver");
    assert!(status.success(), "archive native Linux runtime");
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=lume_linux_native");
    for flag in flags.split_whitespace() {
        if let Some(path) = flag.strip_prefix("-L") {
            println!("cargo:rustc-link-search=native={path}");
        } else if let Some(lib) = flag.strip_prefix("-l") {
            println!("cargo:rustc-link-lib={lib}");
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only
use std::path::Path;

fn main() {
    println!("cargo:rerun-if-changed=../../android/liblume_box.map");
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("android") {
        let map = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../android/liblume_box.map");
        println!(
            "cargo:rustc-cdylib-link-arg=-Wl,--version-script={}",
            map.display()
        );
        println!("cargo:rustc-cdylib-link-arg=-Wl,-soname,liblume_box.so");
    }
}

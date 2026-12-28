use std::{env, path::PathBuf, process::Command};

fn main() {
    println!("cargo:rerun-if-changed=macos/app.m");
    assert_eq!(
        env::var("CARGO_CFG_TARGET_OS").as_deref(),
        Ok("macos"),
        "Rephrase requires macOS"
    );
    let output = PathBuf::from(env::var_os("OUT_DIR").expect("Cargo output directory"));
    let object = output.join("app.o");
    let architecture = match env::var("CARGO_CFG_TARGET_ARCH").as_deref() {
        Ok("aarch64") => "arm64",
        Ok("x86_64") => "x86_64",
        _ => panic!("Unsupported Mac architecture"),
    };
    let compiled = Command::new("xcrun")
        .args([
            "--sdk",
            "macosx",
            "clang",
            "-arch",
            architecture,
            "-fobjc-arc",
            "-fblocks",
            "-Wall",
            "-Wextra",
            "-c",
            "macos/app.m",
            "-o",
        ])
        .arg(&object)
        .status()
        .expect("Run Clang from the Xcode Command Line Tools");
    assert!(compiled.success(), "Compile the AppKit layer");
    let archived = Command::new("xcrun")
        .args(["libtool", "-static", "-o"])
        .arg(output.join("librephrase_macos.a"))
        .arg(object)
        .status()
        .expect("Run libtool");
    assert!(archived.success(), "Archive the AppKit layer");

    println!("cargo:rustc-link-search=native={}", output.display());
    println!("cargo:rustc-link-lib=static=rephrase_macos");
    for framework in ["AppKit", "Foundation", "Security"] {
        println!("cargo:rustc-link-lib=framework={framework}");
    }
}

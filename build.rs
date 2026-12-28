use std::{env, path::PathBuf, process::Command};

fn main() {
    match env::var("CARGO_CFG_TARGET_OS").as_deref() {
        Ok("macos") => build_macos(),
        Ok("windows") => build_windows(),
        _ => panic!("Rephrase supports macOS and Windows"),
    }
}

fn build_macos() {
    println!("cargo:rerun-if-changed=macos/app.m");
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

fn build_windows() {
    assert_eq!(
        env::var("CARGO_CFG_TARGET_ENV").as_deref(),
        Ok("msvc"),
        "Use the MSVC Rust target on Windows"
    );
    for file in [
        "windows/app.cpp",
        "windows/provider.cpp",
        "windows/provider.h",
    ] {
        println!("cargo:rerun-if-changed={file}");
    }
    let output = PathBuf::from(env::var_os("OUT_DIR").expect("Cargo output directory"));
    let mut archive = Command::new("lib.exe");
    archive
        .arg("/nologo")
        .arg(msvc_output("/OUT:", output.join("rephrase_windows.lib")));
    for source in ["app", "provider"] {
        let object = output.join(format!("{source}.obj"));
        let compiled = Command::new("cl.exe")
            .args([
                "/nologo",
                "/c",
                "/std:c++17",
                "/EHsc",
                "/MD",
                "/O2",
                "/W4",
                "/utf-8",
                "/DNOMINMAX",
                "/DUNICODE",
                "/D_UNICODE",
                "/D_WIN32_WINNT=0x0A00",
            ])
            .arg(msvc_output("/Fo", &object))
            .arg(format!("windows/{source}.cpp"))
            .status()
            .expect("Run Cargo from a Visual Studio Native Tools Command Prompt");
        assert!(compiled.success(), "Compile the Windows layer");
        archive.arg(object);
    }
    assert!(
        archive
            .status()
            .expect("Run the Visual Studio librarian")
            .success(),
        "Archive the Windows layer"
    );
    println!("cargo:rustc-link-search=native={}", output.display());
    println!("cargo:rustc-link-lib=static=rephrase_windows");
    for library in [
        "user32",
        "gdi32",
        "comctl32",
        "advapi32",
        "winhttp",
        "windowsapp",
        "runtimeobject",
        "msvcprt",
    ] {
        println!("cargo:rustc-link-lib={library}");
    }
}

fn msvc_output(prefix: &str, path: impl AsRef<std::path::Path>) -> std::ffi::OsString {
    let mut argument = std::ffi::OsString::from(prefix);
    argument.push(path.as_ref());
    argument
}

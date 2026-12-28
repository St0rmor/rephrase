#![cfg_attr(all(windows, not(debug_assertions)), windows_subsystem = "windows")]

mod rewrite;

use std::ffi::{c_char, c_int, CStr, CString};

extern "C" {
    fn rephrase_run() -> c_int;
    fn rephrase_native_check() -> c_int;
}

// The returned request belongs to Rust until the native layer frees it.
#[no_mangle]
extern "C" fn rephrase_request(
    provider: c_int,
    tone: c_int,
    count: c_int,
    sentence: *const c_char,
) -> *mut c_char {
    let Some(sentence) = (!sentence.is_null()).then(|| {
        // The native layer provides a live, NUL-terminated UTF-8 string.
        unsafe { CStr::from_ptr(sentence) }
    }) else {
        return std::ptr::null_mut();
    };
    sentence
        .to_str()
        .ok()
        .and_then(|sentence| rewrite::request(provider, tone, count, sentence))
        .and_then(|request| CString::new(request).ok())
        .map_or(std::ptr::null_mut(), CString::into_raw)
}

#[no_mangle]
extern "C" fn rephrase_free_request(request: *mut c_char) {
    if !request.is_null() {
        // The native layer returns the original pointer once after copying the bytes.
        drop(unsafe { CString::from_raw(request) });
    }
}

fn main() -> std::process::ExitCode {
    let check = std::env::args().nth(1).as_deref() == Some("--check-native");
    let status = unsafe {
        if check {
            rephrase_native_check()
        } else {
            rephrase_run()
        }
    };
    std::process::ExitCode::from(status as u8)
}

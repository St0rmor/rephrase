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

// The returned message is a static string owned by Rust.
#[no_mangle]
extern "C" fn rephrase_limit_message(
    provider: c_int,
    status: c_int,
    code: *const c_char,
    error_type: *const c_char,
) -> *const c_char {
    let matches = |expected: &[u8]| {
        [code, error_type].into_iter().any(|value| {
            // The native layer supplies null or a live, NUL-terminated string.
            !value.is_null() && unsafe { CStr::from_ptr(value) }.to_bytes() == expected
        })
    };
    let message = match (provider, status) {
        (0, 402) => c"OpenAI requires API billing. Check Billing for the organization that owns your API key.",
        (0, 429) if matches(b"credit_balance_exhausted") => c"OpenAI API credits are exhausted. Check Billing for the organization that owns your API key.",
        (0, 429) if matches(b"insufficient_quota") => c"Your OpenAI API quota is exhausted. Check the API organization's billing and usage limits.",
        (0, 429) if matches(b"api_key_spend_limit_exceeded") || matches(b"project_spend_limit_exceeded") || matches(b"organization_spend_limit_exceeded") => c"OpenAI reached a spending limit. Check the limits for your API key, project, or organization.",
        (0, 429) if matches(b"rate_limit_exceeded") || matches(b"slow_down") => c"OpenAI temporarily rate-limited this request. Wait briefly and try again.",
        (0, 429) => c"OpenAI rejected the request (HTTP 429). Check your API balance and project limits.",
        (1, 402) => c"Claude requires API billing. Check your Claude API account.",
        (1, 429) => c"Claude temporarily rate-limited this request. Wait briefly and try again.",
        _ => return std::ptr::null(),
    };
    message.as_ptr()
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

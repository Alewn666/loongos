/* ============================================================================
 * rust/b64.rs —— base64 编解码（对照基线 rust/baseline/b64.c）
 * 与 b64.h 的 extern "C" 声明一一对应，无状态、无堆、纯切片访问。
 * ==========================================================================*/
#![allow(dead_code)]

use core::ffi::{c_char, c_int};

const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

#[no_mangle]
pub extern "C" fn b64_encode(inp: *const u8, len: c_int, out: *mut c_char) -> c_int {
    if inp.is_null() || out.is_null() { return 0; }
    let src = unsafe { core::slice::from_raw_parts(inp, if len > 0 { len as usize } else { 0 }) };
    let dst = unsafe { core::slice::from_raw_parts_mut(out as *mut u8, src.len() / 3 * 4 + 8) };
    let mut o = 0usize;
    let mut i = 0usize;
    while i < src.len() {
        let mut v = (src[i] as u32) << 16;
        if i + 1 < src.len() { v |= (src[i + 1] as u32) << 8; }
        if i + 2 < src.len() { v |= src[i + 2] as u32; }
        let rem = src.len() - i;
        dst[o] = ALPHABET[((v >> 18) & 63) as usize]; o += 1;
        dst[o] = ALPHABET[((v >> 12) & 63) as usize]; o += 1;
        if rem >= 2 { dst[o] = ALPHABET[((v >> 6) & 63) as usize]; o += 1; }
        if rem >= 3 { dst[o] = ALPHABET[(v & 63) as usize]; o += 1; }
        i += 3;
    }
    let pads = (3 - (len % 3)) % 3;
    for _ in 0..pads { dst[o] = b'='; o += 1; }
    dst[o] = 0;
    o as c_int
}

#[no_mangle]
pub extern "C" fn b64_val(c: c_char) -> c_int {
    let ch = c as u8;
    if ch >= b'A' && ch <= b'Z' { return (ch - b'A') as c_int; }
    if ch >= b'a' && ch <= b'z' { return (ch - b'a' + 26) as c_int; }
    if ch >= b'0' && ch <= b'9' { return (ch - b'0' + 52) as c_int; }
    if ch == b'+' { return 62; }
    if ch == b'/' { return 63; }
    -1
}

#[no_mangle]
pub extern "C" fn b64_decode(inp: *const c_char, out: *mut u8, cap: c_int) -> c_int {
    if inp.is_null() || out.is_null() || cap < 0 { return -1; }
    let mut o = 0usize;
    let mut acc: u32 = 0;
    let mut bits: c_int = 0;
    let mut p = inp;
    unsafe {
        while *p != 0 {
            let ch = *p as u8;
            p = p.add(1);
            if ch == b' ' || ch == b'\t' || ch == b'\r' || ch == b'\n' { continue; }
            if ch == b'=' { continue; }
            let v = b64_val(ch as c_char);
            if v < 0 { return -1; }
            acc = (acc << 6) | (v as u32);
            bits += 6;
            if bits >= 8 {
                bits -= 8;
                if o >= cap as usize { return -1; }
                *out.add(o) = ((acc >> bits) & 0xFF) as u8;
                o += 1;
            }
        }
    }
    o as c_int
}

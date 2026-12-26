/* ============================================================================
 * rust/rtc.rs —— PL031 墙钟历法与格式化（对照基线 rust/baseline/rtc.c）
 * MMIO 读取（RTC_DR）与上电探测留在 C 薄门面 rtc.c；历法换算与格式化全 Rust。
 * ==========================================================================*/
#![allow(dead_code)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int};
use crate::KernelCell;

static TZ_MIN: KernelCell<c_int> = KernelCell(UnsafeCell::new(480));
static VALID: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));

#[no_mangle]
pub extern "C" fn rtc_set_valid(v: c_int) {
    unsafe { *VALID.0.get() = if v != 0 { 1 } else { 0 }; }
}

#[no_mangle]
pub extern "C" fn rtc_valid() -> c_int {
    unsafe { *VALID.0.get() }
}

#[no_mangle]
pub extern "C" fn rtc_set_tz(minutes: c_int) {
    if minutes < -720 || minutes > 840 { return; }
    unsafe { *TZ_MIN.0.get() = minutes; }
}

#[no_mangle]
pub extern "C" fn rtc_tz() -> c_int {
    unsafe { *TZ_MIN.0.get() }
}

#[no_mangle]
pub extern "C" fn rtc_breakdown(ep: u64, y: *mut c_int, m: *mut c_int, d: *mut c_int,
                                hh: *mut c_int, mm: *mut c_int, ss: *mut c_int,
                                wday: *mut c_int) {
    let tz = unsafe { *TZ_MIN.0.get() } as i64;
    let t = ep as i64 + tz * 60;
    let mut days = t.div_euclid(86400);
    let mut rem = t.rem_euclid(86400);
    if rem < 0 { rem += 86400; days -= 1; }

    let z = days + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = (z - era * 146097) as u64;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let mut Y = (yoe as i64) + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let D = doy - (153 * mp + 2) / 5 + 1;
    let M = if mp < 10 { mp + 3 } else { mp - 9 };
    if M <= 2 { Y += 1; }

    unsafe {
        if !y.is_null() { *y = Y as c_int; }
        if !m.is_null() { *m = M as c_int; }
        if !d.is_null() { *d = D as c_int; }
        if !hh.is_null() { *hh = (rem / 3600) as c_int; }
        if !mm.is_null() { *mm = ((rem / 60) % 60) as c_int; }
        if !ss.is_null() { *ss = (rem % 60) as c_int; }
        let mut w = (days + 4) % 7;
        if w < 0 { w += 7; }
        if !wday.is_null() { *wday = w as c_int; }
    }
}

#[no_mangle]
pub extern "C" fn rtc_epoch_of(y: c_int, m: c_int, d: c_int,
                               hh: c_int, mm: c_int, ss: c_int) -> u64 {
    let mut Y = y as i64;
    if m <= 2 { Y -= 1; }
    let era = if Y >= 0 { Y } else { Y - 399 } / 400;
    let yoe = (Y - era * 400) as u64;
    let mp = (m + if m > 2 { -3 } else { 9 }) as u64;
    let doy = (153 * mp + 2) / 5 + (d as u64) - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    let days = era * 146097 + (doe as i64) - 719468;
    let mut t = days * 86400 + (hh as i64) * 3600 + (mm as i64) * 60 + (ss as i64);
    t -= (unsafe { *TZ_MIN.0.get() } as i64) * 60;
    if t < 0 { 0 } else { t as u64 }
}

fn put2(p: &mut [c_char], v: c_int) {
    p[0] = (b'0' + ((v / 10) % 10) as u8) as c_char;
    p[1] = (b'0' + (v % 10) as u8) as c_char;
}
fn put4(p: &mut [c_char], v: c_int) {
    p[0] = (b'0' + ((v / 1000) % 10) as u8) as c_char;
    p[1] = (b'0' + ((v / 100) % 10) as u8) as c_char;
    p[2] = (b'0' + ((v / 10) % 10) as u8) as c_char;
    p[3] = (b'0' + (v % 10) as u8) as c_char;
}

#[no_mangle]
pub extern "C" fn rtc_format(epoch: u64, out: *mut c_char, cap: u32) {
    if out.is_null() || cap < 40 {
        if !out.is_null() && cap > 0 { unsafe { *out = 0; } }
        return;
    }
    let mut y = 1970 as c_int;
    let mut m = 1 as c_int;
    let mut d = 1 as c_int;
    let mut hh = 0 as c_int;
    let mut mi = 0 as c_int;
    let mut ss = 0 as c_int;
    let mut wd = 4 as c_int;
    rtc_breakdown(epoch, &mut y, &mut m, &mut d, &mut hh, &mut mi, &mut ss, &mut wd);
    const WDN: [&[u8]; 7] = [b"Sun", b"Mon", b"Tue", b"Wed", b"Thu", b"Fri", b"Sat"];
    let buf = unsafe { core::slice::from_raw_parts_mut(out as *mut u8, cap as usize) };
    let mut o = 0usize;
    put4(unsafe { core::slice::from_raw_parts_mut(out.add(o), 4) }, y); o += 4;
    buf[o] = b'-'; o += 1;
    put2(unsafe { core::slice::from_raw_parts_mut(out.add(o), 2) }, m); o += 2;
    buf[o] = b'-'; o += 1;
    put2(unsafe { core::slice::from_raw_parts_mut(out.add(o), 2) }, d); o += 2;
    buf[o] = b' '; o += 1;
    put2(unsafe { core::slice::from_raw_parts_mut(out.add(o), 2) }, hh); o += 2;
    buf[o] = b':'; o += 1;
    put2(unsafe { core::slice::from_raw_parts_mut(out.add(o), 2) }, mi); o += 2;
    buf[o] = b':'; o += 1;
    put2(unsafe { core::slice::from_raw_parts_mut(out.add(o), 2) }, ss); o += 2;
    buf[o] = b' '; o += 1;
    let w = if wd >= 0 && wd < 7 { WDN[wd as usize] } else { WDN[0] };
    buf[o] = w[0]; buf[o + 1] = w[1]; buf[o + 2] = w[2]; o += 3;
    buf[o] = b' '; buf[o + 1] = b'U'; buf[o + 2] = b'T'; buf[o + 3] = b'C'; o += 4;
    let mut tz = unsafe { *TZ_MIN.0.get() };
    buf[o] = if tz >= 0 { b'+' } else { b'-' }; o += 1;
    if tz < 0 { tz = -tz; }
    put2(unsafe { core::slice::from_raw_parts_mut(out.add(o), 2) }, tz / 60); o += 2;
    put2(unsafe { core::slice::from_raw_parts_mut(out.add(o), 2) }, tz % 60); o += 2;
    buf[o] = 0;
}

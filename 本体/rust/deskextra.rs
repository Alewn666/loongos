/* ============================================================================
 * rust/deskextra.rs —— 双桌面共享剪贴板与通知中心
 * 对照基线 rust/baseline/deskextra.c；全局变量以 #[no_mangle] 导出，
 * C 侧 deskextra.h 的 extern 声明与 Rust KernelCell 内存布局逐字节一致。
 * 截图 desk_screenshot 仍留在 C 薄壳（耦合 gfx_* / fs_* 门面）。
 * ==========================================================================*/
#![allow(dead_code)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int};
use crate::KernelCell;

pub const CLIP_CAP: usize = 256;
pub const NOTICE_N: usize = 8;
pub const NOTICE_TEXT: usize = 64;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DeskNotice {
    pub text: [c_char; NOTICE_TEXT],
    pub stamp: u32,
    pub tone: u8,
}
impl DeskNotice {
    const ZERO: Self = Self { text: [0; NOTICE_TEXT], stamp: 0, tone: 0 };
}

#[no_mangle]
pub static g_clip_buf: KernelCell<[c_char; CLIP_CAP]> = KernelCell(UnsafeCell::new([0; CLIP_CAP]));
#[no_mangle]
pub static g_clip_len: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
#[no_mangle]
pub static g_notices: KernelCell<[DeskNotice; NOTICE_N]> =
    KernelCell(UnsafeCell::new([DeskNotice::ZERO; NOTICE_N]));
#[no_mangle]
pub static g_notice_head: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
#[no_mangle]
pub static g_notice_count: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
#[no_mangle]
pub static g_notice_panel: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
#[no_mangle]
pub static g_notify_enabled: KernelCell<c_int> = KernelCell(UnsafeCell::new(1));
#[no_mangle]
pub static g_snap_enabled: KernelCell<c_int> = KernelCell(UnsafeCell::new(1));

extern "C" {
    static tick: u32;
}

unsafe fn clip() -> &'static mut [c_char; CLIP_CAP] { &mut *g_clip_buf.0.get() }
unsafe fn notices() -> &'static mut [DeskNotice; NOTICE_N] { &mut *g_notices.0.get() }

#[no_mangle]
pub extern "C" fn clip_copy(s: *const c_char, n: c_int) -> c_int {
    if s.is_null() { return 0; }
    let mut n = n;
    if n < 0 {
        n = 0;
        unsafe { while *s.add(n as usize) != 0 && (n as usize) < CLIP_CAP { n += 1; } }
    }
    if n <= 0 { return 0; }
    if (n as usize) > CLIP_CAP - 1 { n = (CLIP_CAP - 1) as c_int; }
    unsafe {
        let buf = clip();
        for i in 0..n as usize { buf[i] = *s.add(i); }
        buf[n as usize] = 0;
        *g_clip_len.0.get() = n;
    }
    n
}

#[no_mangle]
pub extern "C" fn clip_paste(dst: *mut c_char, cap: c_int) -> c_int {
    let mut len = 0usize;
    unsafe {
        if !dst.is_null() && cap > 0 {
            while len < (cap as usize) - 1 && *dst.add(len) != 0 { len += 1; }
            let clen = *g_clip_len.0.get();
            let buf = clip();
            let mut i = 0usize;
            while i < clen as usize && len < (cap as usize) - 1 {
                *dst.add(len) = buf[i];
                len += 1; i += 1;
            }
            *dst.add(len) = 0;
        }
    }
    len as c_int
}

#[no_mangle]
pub extern "C" fn clip_clear() {
    unsafe { *g_clip_len.0.get() = 0; clip()[0] = 0; }
}

#[no_mangle]
pub extern "C" fn notice_push(text: *const c_char, tone: c_int) {
    unsafe {
        if *g_notify_enabled.0.get() == 0 || text.is_null() { return; }
        let head = *g_notice_head.0.get();
        let mut count = *g_notice_count.0.get();
        let mut i = (head + count) % NOTICE_N as c_int;
        if count == NOTICE_N as c_int {
            i = head;
            *g_notice_head.0.get() = (head + 1) % NOTICE_N as c_int;
        } else {
            count += 1;
            *g_notice_count.0.get() = count;
        }
        let ns = notices();
        let n = &mut ns[i as usize];
        let mut k = 0usize;
        while *text.add(k) != 0 && k < NOTICE_TEXT - 1 {
            n.text[k] = *text.add(k);
            k += 1;
        }
        n.text[k] = 0;
        n.stamp = tick;
        n.tone = tone as u8;
    }
}

#[no_mangle]
pub extern "C" fn notice_clear() {
    unsafe {
        *g_notice_head.0.get() = 0;
        *g_notice_count.0.get() = 0;
        *g_notice_panel.0.get() = 0;
    }
}

#[no_mangle]
pub extern "C" fn desk_notice_recent(now_tick: u32) -> c_int {
    unsafe {
        let count = *g_notice_count.0.get();
        if count <= 0 { return 0; }
        let i = (*g_notice_head.0.get() + count - 1) % NOTICE_N as c_int;
        let stamp = notices()[i as usize].stamp;
        if now_tick.wrapping_sub(stamp) < 40 { 1 } else { 0 }
    }
}

#[no_mangle]
pub extern "C" fn desk_notify_panel_toggle() {
    unsafe { *g_notice_panel.0.get() = if *g_notice_panel.0.get() != 0 { 0 } else { 1 }; }
}

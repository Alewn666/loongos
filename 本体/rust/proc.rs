/* ============================================================================
 * rust/proc.rs —— 进程模型纯逻辑（对照基线 rust/baseline/proc.c）
 * #[repr(C)] 布局与 proc.h 逐字段一致；定长数组访问走切片边界检查。
 * ==========================================================================*/
#![allow(dead_code)]

use core::ffi::{c_int, c_void};

pub const P_FREE: u32 = 0;
pub const P_RUN: u32 = 1;
pub const P_ZOMBIE: u32 = 2;
pub const NPROC: usize = 8;
pub const PROC_FRAME_BYTES: usize = 800;
pub const PROC_NPAGES: usize = 256;

#[repr(C)]
pub struct Proc {
    pub pid: u32,
    pub state: u32,
    pub ppid: u32,
    pub exit_code: c_int,
    pub user_pt: u64,
    pub frame: [u8; PROC_FRAME_BYTES],
    pub user_sp: u64,
    pub l3_raw: u64,
    pub pages: [u64; PROC_NPAGES],
    pub page_raw: [u64; PROC_NPAGES],
    pub npages: c_int,
    pub files: *mut c_void,
    pub uid: u32,
}

pub type ProcMemIo = extern "C" fn(u64, *mut c_void, u32, *mut c_void) -> c_int;

unsafe fn table(t: *mut Proc, n: c_int) -> &'static mut [Proc] {
    core::slice::from_raw_parts_mut(t, if n > 0 { n as usize } else { 0 })
}
unsafe fn table_ro(t: *const Proc, n: c_int) -> &'static [Proc] {
    core::slice::from_raw_parts(t, if n > 0 { n as usize } else { 0 })
}

#[no_mangle]
pub extern "C" fn proc_init(tab: *mut Proc, n: c_int) {
    if tab.is_null() { return; }
    unsafe {
        for p in table(tab, n).iter_mut() {
            p.pid = 0; p.state = P_FREE; p.ppid = 0;
            p.exit_code = 0; p.uid = 0; p.user_pt = 0;
            p.frame.fill(0);
        }
    }
}

#[no_mangle]
pub extern "C" fn proc_alloc(tab: *mut Proc, n: c_int, ppid: u32) -> c_int {
    if tab.is_null() { return -1; }
    unsafe {
        for (i, p) in table(tab, n).iter_mut().enumerate() {
            if p.state == P_FREE {
                let pid = (i + 2) as u32;
                p.pid = pid; p.state = P_RUN; p.ppid = ppid;
                p.exit_code = 0; p.uid = 0; p.user_pt = 0;
                p.user_sp = 0; p.l3_raw = 0; p.npages = 0; p.files = core::ptr::null_mut();
                p.frame.fill(0);
                for k in 0..PROC_NPAGES { p.pages[k] = 0; p.page_raw[k] = 0; }
                return pid as c_int;
            }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn proc_find(tab: *mut Proc, n: c_int, pid: u32) -> *mut Proc {
    if tab.is_null() { return core::ptr::null_mut(); }
    unsafe {
        for p in table(tab, n).iter_mut() {
            if p.state != P_FREE && p.pid == pid { return p as *mut Proc; }
        }
    }
    core::ptr::null_mut()
}

fn proc_free_ptr(p: *mut Proc) -> c_int {
    if p.is_null() { return -1; }
    unsafe {
        let x = &mut *p;
        if x.state == P_FREE { return -1; }
        x.state = P_FREE; x.pid = 0; x.ppid = 0; x.exit_code = 0;
        x.uid = 0; x.user_pt = 0; x.user_sp = 0; x.l3_raw = 0;
        x.npages = 0; x.files = core::ptr::null_mut();
        for k in 0..PROC_NPAGES { x.pages[k] = 0; x.page_raw[k] = 0; }
    }
    0
}

#[no_mangle]
pub extern "C" fn proc_free(p: *mut Proc) -> c_int { proc_free_ptr(p) }

#[no_mangle]
pub extern "C" fn proc_zombie(tab: *mut Proc, n: c_int, pid: u32, code: c_int) -> c_int {
    let p = proc_find(tab, n, pid);
    if p.is_null() { return -1; }
    unsafe {
        let x = &mut *p;
        if x.state != P_RUN { return -1; }
        x.state = P_ZOMBIE; x.exit_code = code;
    }
    0
}

#[no_mangle]
pub extern "C" fn proc_zombie_count(tab: *const Proc, n: c_int, ppid: u32) -> c_int {
    if tab.is_null() { return 0; }
    unsafe {
        table_ro(tab, n).iter()
            .filter(|p| p.state == P_ZOMBIE && p.ppid == ppid)
            .count() as c_int
    }
}

#[no_mangle]
pub extern "C" fn proc_reap(tab: *mut Proc, n: c_int, ppid: u32,
                            code: *mut c_int, child_pid: *mut u32) -> c_int {
    if tab.is_null() { return -1; }
    unsafe {
        let t = table(tab, n);
        for i in 0..t.len() {
            if t[i].state == P_ZOMBIE && t[i].ppid == ppid {
                if !code.is_null() { *code = t[i].exit_code; }
                if !child_pid.is_null() { *child_pid = t[i].pid; }
                proc_free_ptr(t.as_mut_ptr().add(i));
                return 0;
            }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn proc_copy_userspace(base: u64, bytes: u32, mut chunk: u32,
                                      rd: Option<ProcMemIo>, rctx: *mut c_void,
                                      wr: Option<ProcMemIo>, wctx: *mut c_void) -> c_int {
    let (Some(rd), Some(wr)) = (rd, wr) else { return -1; };
    if chunk == 0 { return -1; }
    let mut buf = [0u8; 256];
    if chunk > buf.len() as u32 { chunk = buf.len() as u32; }
    let mut off: u32 = 0;
    while off < bytes {
        let mut n = bytes - off;
        if n > chunk { n = chunk; }
        if base > u64::MAX - (off as u64) { return -1; }
        if rd(base + off as u64, buf.as_mut_ptr() as *mut c_void, n, rctx) < 0 { return -1; }
        if wr(base + off as u64, buf.as_mut_ptr() as *mut c_void, n, wctx) < 0 { return -1; }
        off += n;
    }
    0
}

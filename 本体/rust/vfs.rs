/* ============================================================================
 * rust/vfs.rs —— VFS 抽象层（挂载表 + devfs + procfs）
 * 对照基线 rust/baseline/vfs.c；结构体布局与 vfs.h 逐字段一致。
 * 所有字符串/缓冲写入带 cap 并经切片边界检查，避免外部路径越界。
 * ==========================================================================*/
#![allow(dead_code)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int, c_void};
use crate::KernelCell;

pub const VFS_MMAX: usize = 8;
pub const VFS_MPATH: usize = 32;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Vstat {
    pub type_: u16,
    pub mode: u16,
    pub size: u32,
    pub uid: u32,
}

pub type VfsLookup = extern "C" fn(*const c_char, *mut *mut c_void) -> c_int;
pub type VfsRead = extern "C" fn(*mut c_void, *mut u8, u32) -> c_int;
pub type VfsListdirCb = extern "C" fn(*const c_char, u16, u32, *mut c_void);
pub type VfsListdir = extern "C" fn(*mut c_void, VfsListdirCb, *mut c_void);
pub type VfsStatFn = extern "C" fn(*mut c_void, *mut Vstat) -> c_int;

#[repr(C)]
pub struct VnodeOps {
    pub lookup: Option<VfsLookup>,
    pub read: Option<VfsRead>,
    pub listdir: Option<VfsListdir>,
    pub stat: Option<VfsStatFn>,
    pub name: *const c_char,
}
/* 只读操作表：C 侧以同名符号访问，指针永不写入 */
unsafe impl Sync for VnodeOps {}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Vfsmount {
    pub used: c_int,
    pub path: [c_char; VFS_MPATH],
    pub ops: *const VnodeOps,
    pub priv_: *mut c_void,
}
impl Vfsmount {
    const ZERO: Self = Self {
        used: 0, path: [0; VFS_MPATH],
        ops: core::ptr::null(), priv_: core::ptr::null_mut(),
    };
}

#[repr(C)]
pub struct ProcfsSource {
    pub mem_total_kb: Option<extern "C" fn() -> u32>,
    pub mem_free_kb: Option<extern "C" fn() -> u32>,
    pub uptime_sec: Option<extern "C" fn() -> u32>,
    pub wall_epoch: Option<extern "C" fn() -> u64>,
    pub version: *const c_char,
    pub ncpu: Option<extern "C" fn() -> u32>,
}

static MOUNTS: KernelCell<[Vfsmount; VFS_MMAX]> =
    KernelCell(UnsafeCell::new([Vfsmount::ZERO; VFS_MMAX]));
static PSRC: KernelCell<*const ProcfsSource> =
    KernelCell(UnsafeCell::new(core::ptr::null()));

unsafe fn mounts() -> &'static mut [Vfsmount; VFS_MMAX] { &mut *MOUNTS.0.get() }
unsafe fn psrc() -> *const ProcfsSource { *PSRC.0.get() }
unsafe fn psrc_set(p: *const ProcfsSource) { *PSRC.0.get() = p; }

fn cstr_len(s: *const c_char) -> u32 {
    if s.is_null() { return 0; }
    let mut n = 0u32;
    unsafe { while *s.add(n as usize) != 0 { n += 1; } }
    n
}
fn cstr_eq(a: *const c_char, b: *const c_char) -> bool {
    if a.is_null() || b.is_null() { return false; }
    unsafe {
        let mut i = 0usize;
        while *a.add(i) == *b.add(i) {
            if *a.add(i) == 0 { return true; }
            i += 1;
        }
        false
    }
}
fn cstr_eq_n(a: *const c_char, b: *const c_char, n: u32) -> c_int {
    unsafe {
        for i in 0..n as usize {
            let x = *a.add(i) as u8;
            let y = *b.add(i) as u8;
            if x != y { return (x as c_int) - (y as c_int); }
            if x == 0 { return 0; }
        }
    }
    0
}

fn utoa(v: u64, out: *mut c_char, cap: u32) -> u32 {
    let mut tmp = [0u8; 24];
    let mut n = 0usize;
    if v == 0 {
        if cap > 0 { unsafe { *out = b'0' as c_char; } }
        return 1;
    }
    let mut x = v;
    while x != 0 {
        tmp[n] = b'0' + (x % 10) as u8;
        n += 1;
        x /= 10;
    }
    let mut k = 0u32;
    while n > 0 && k < cap {
        n -= 1;
        unsafe { *out.add(k as usize) = tmp[n] as c_char; }
        k += 1;
    }
    k
}

struct Obuf { p: *mut c_char, cap: u32, len: u32 }
impl Obuf {
    fn putc(&mut self, c: u8) {
        if self.p.is_null() { return; }
        if self.len + 1 < self.cap {
            unsafe { *self.p.add(self.len as usize) = c as c_char; }
            self.len += 1;
        }
    }
    fn str(&mut self, s: *const c_char) {
        if s.is_null() { return; }
        let mut i = 0usize;
        unsafe {
            while *s.add(i) != 0 {
                self.putc(*s.add(i) as u8);
                i += 1;
            }
        }
    }
    fn bytes(&mut self, s: &[u8]) {
        for &c in s { self.putc(c); }
    }
    fn num(&mut self, v: u64) {
        let mut b = [0 as c_char; 24];
        let n = utoa(v, b.as_mut_ptr(), b.len() as u32);
        for i in 0..n { self.putc(b[i as usize] as u8); }
    }
    fn num_r(&mut self, v: u64, width: u32) {
        let mut b = [0 as c_char; 24];
        let n = utoa(v, b.as_mut_ptr(), b.len() as u32);
        let mut i = n;
        while i < width { self.putc(b' '); i += 1; }
        for i in 0..n { self.putc(b[i as usize] as u8); }
    }
    fn finish(&mut self) {
        if self.p.is_null() || self.cap == 0 { return; }
        let k = if self.len < self.cap { self.len } else { self.cap - 1 };
        unsafe { *self.p.add(k as usize) = 0; }
    }
}

#[no_mangle]
pub extern "C" fn procfs_set_source(src: *const ProcfsSource) {
    unsafe { psrc_set(src); }
}

#[no_mangle]
pub extern "C" fn vfs_init() {
    unsafe { for m in mounts().iter_mut() { m.used = 0; } }
}

#[no_mangle]
pub extern "C" fn vfs_mount(path: *const c_char, ops: *const VnodeOps, priv_: *mut c_void) -> c_int {
    if path.is_null() || ops.is_null() { return -1; }
    unsafe {
        if *path != b'/' as c_char { return -1; }
        let len = cstr_len(path);
        if len < 2 || len >= VFS_MPATH as u32 { return -1; }
        let ms = mounts();
        for i in 0..VFS_MMAX {
            if ms[i].used != 0 && cstr_eq(ms[i].path.as_ptr(), path) { return -1; }
        }
        for i in 0..VFS_MMAX {
            if ms[i].used == 0 {
                for k in 0..=len as usize {
                    ms[i].path[k] = *path.add(k);
                }
                ms[i].ops = ops;
                ms[i].priv_ = priv_;
                ms[i].used = 1;
                return 0;
            }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn vfs_umount(path: *const c_char) -> c_int {
    if path.is_null() { return -1; }
    unsafe {
        for m in mounts().iter_mut() {
            if m.used != 0 && cstr_eq(m.path.as_ptr(), path) {
                m.used = 0;
                return 0;
            }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn vfs_mounted(path: *const c_char) -> c_int {
    if path.is_null() { return 0; }
    unsafe {
        for m in mounts().iter() {
            if m.used != 0 && cstr_eq(m.path.as_ptr(), path) { return 1; }
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn vfs_mount_count() -> u32 {
    unsafe { mounts().iter().filter(|m| m.used != 0).count() as u32 }
}

#[no_mangle]
pub extern "C" fn vstrcmp2n(a: *const c_char, b: *const c_char, n: u32) -> c_int {
    cstr_eq_n(a, b, n)
}

#[no_mangle]
pub extern "C" fn vfs_resolve(path: *const c_char, m: *mut *mut Vfsmount,
                              rel: *mut c_char, relcap: u32) -> c_int {
    if path.is_null() || m.is_null() || rel.is_null() || relcap == 0 { return 0; }
    unsafe {
        if *path != b'/' as c_char { return 0; }
        let plen = cstr_len(path);
        let ms = mounts();
        let mut best: usize = VFS_MMAX;
        let mut bestlen = 0u32;
        for i in 0..VFS_MMAX {
            if ms[i].used == 0 { continue; }
            let mp = ms[i].path.as_ptr();
            let ml = cstr_len(mp);
            if plen < ml { continue; }
            if cstr_eq_n(path, mp, ml) != 0 { continue; }
            let ch = *path.add(ml as usize);
            if ch != 0 && ch != b'/' as c_char { continue; }
            if ml > bestlen { best = i; bestlen = ml; }
        }
        if best == VFS_MMAX { return 0; }
        *m = &mut ms[best] as *mut Vfsmount;
        let mut r = path.add(bestlen as usize);
        while *r == b'/' as c_char { r = r.add(1); }
        let mut n = 0u32;
        while *r != 0 && n + 1 < relcap {
            *rel.add(n as usize) = *r;
            n += 1;
            r = r.add(1);
        }
        *rel.add(n as usize) = 0;
    }
    1
}

#[no_mangle]
pub extern "C" fn vfs_read_path(path: *const c_char, buf: *mut u8, cap: u32) -> c_int {
    let mut m: *mut Vfsmount = core::ptr::null_mut();
    let mut rel = [0 as c_char; 128];
    if vfs_resolve(path, &mut m, rel.as_mut_ptr(), rel.len() as u32) == 0 { return -1; }
    unsafe {
        let mut vh: *mut c_void = core::ptr::null_mut();
        let ops = &*(*m).ops;
        let Some(lookup) = ops.lookup else { return -1; };
        let Some(read) = ops.read else { return -1; };
        if lookup(rel.as_ptr(), &mut vh) < 0 { return -1; }
        read(vh, buf, cap)
    }
}

#[no_mangle]
pub extern "C" fn vfs_stat_path(path: *const c_char, st: *mut Vstat) -> c_int {
    let mut m: *mut Vfsmount = core::ptr::null_mut();
    let mut rel = [0 as c_char; 128];
    if vfs_resolve(path, &mut m, rel.as_mut_ptr(), rel.len() as u32) == 0 { return -1; }
    unsafe {
        let mut vh: *mut c_void = core::ptr::null_mut();
        let ops = &*(*m).ops;
        let Some(lookup) = ops.lookup else { return -1; };
        let Some(stat) = ops.stat else { return -1; };
        if lookup(rel.as_ptr(), &mut vh) < 0 { return -1; }
        stat(vh, st)
    }
}

#[no_mangle]
pub extern "C" fn vfs_list_path(path: *const c_char, cb: VfsListdirCb, arg: *mut c_void) -> c_int {
    let mut m: *mut Vfsmount = core::ptr::null_mut();
    let mut rel = [0 as c_char; 128];
    if vfs_resolve(path, &mut m, rel.as_mut_ptr(), rel.len() as u32) == 0 { return -1; }
    unsafe {
        let mut vh: *mut c_void = core::ptr::null_mut();
        let ops = &*(*m).ops;
        let Some(lookup) = ops.lookup else { return -1; };
        let Some(listdir) = ops.listdir else { return -1; };
        if lookup(rel.as_ptr(), &mut vh) < 0 { return -1; }
        listdir(vh, cb, arg);
    }
    0
}

/* ==================== devfs 后端 ==================== */
const DEV_NULL: u64 = 0;
const DEV_ZERO: u64 = 1;
const DEV_CONSOLE: u64 = 2;
const DEV_TTY: u64 = 3;
const DEV_ROOT: u64 = 4;
const DEV_NAMES: [&[u8]; 5] = [b"null\0", b"zero\0", b"console\0", b"tty\0", b"\0"];

extern "C" fn dev_lookup(rel: *const c_char, vh: *mut *mut c_void) -> c_int {
    unsafe {
        if rel.is_null() || *rel == 0 {
            *vh = DEV_ROOT as usize as *mut c_void;
            return 0;
        }
        for i in 0..DEV_ROOT as usize {
            if cstr_eq(rel, DEV_NAMES[i].as_ptr() as *const c_char) {
                *vh = i as usize as *mut c_void;
                return 0;
            }
        }
    }
    -1
}

extern "C" fn dev_read(vh: *mut c_void, buf: *mut u8, cap: u32) -> c_int {
    let id = vh as usize as u64;
    if id == DEV_ZERO {
        unsafe { core::ptr::write_bytes(buf, 0, cap as usize); }
        return cap as c_int;
    }
    0
}

extern "C" fn dev_listdir(vh: *mut c_void, cb: VfsListdirCb, arg: *mut c_void) {
    if vh as usize as u64 != DEV_ROOT { return; }
    cb(b".\0".as_ptr() as *const c_char, 1, 0, arg);
    cb(b"..\0".as_ptr() as *const c_char, 1, 0, arg);
    for i in 0..DEV_ROOT as usize {
        cb(DEV_NAMES[i].as_ptr() as *const c_char, 2, 0, arg);
    }
}

extern "C" fn dev_stat(vh: *mut c_void, st: *mut Vstat) -> c_int {
    let id = vh as usize as u64;
    unsafe {
        (*st).type_ = if id == DEV_ROOT { 1 } else { 2 };
        (*st).mode = 0; (*st).size = 0; (*st).uid = 0;
    }
    0
}

#[no_mangle]
pub static g_devfs_ops: VnodeOps = VnodeOps {
    lookup: Some(dev_lookup), read: Some(dev_read),
    listdir: Some(dev_listdir), stat: Some(dev_stat),
    name: b"devfs\0".as_ptr() as *const c_char,
};

/* ==================== procfs 后端 ==================== */
const P_MEMINFO: u64 = 0;
const P_UPTIME: u64 = 1;
const P_VERSION: u64 = 2;
const P_CPUINFO: u64 = 3;
const P_MOUNTS: u64 = 4;
const P_ROOT: u64 = 5;
const PROC_NAMES: [&[u8]; 6] = [
    b"meminfo\0", b"uptime\0", b"version\0", b"cpuinfo\0", b"mounts\0", b"\0",
];

extern "C" fn proc_lookup(rel: *const c_char, vh: *mut *mut c_void) -> c_int {
    unsafe {
        if rel.is_null() || *rel == 0 {
            *vh = P_ROOT as usize as *mut c_void;
            return 0;
        }
        for i in 0..P_ROOT as usize {
            if cstr_eq(rel, PROC_NAMES[i].as_ptr() as *const c_char) {
                *vh = i as usize as *mut c_void;
                return 0;
            }
        }
    }
    -1
}

extern "C" fn proc_read(vh: *mut c_void, ob: *mut u8, cap: u32) -> c_int {
    let id = vh as usize as u64;
    let mut o = Obuf { p: ob as *mut c_char, cap, len: 0 };
    let src = unsafe { psrc() };
    let call = |f: Option<extern "C" fn() -> u32>, d: u32| -> u32 {
        match f { Some(g) => g(), None => d }
    };
    match id {
        P_MEMINFO => {
            let tot = if !src.is_null() { call(unsafe { (*src).mem_total_kb }, 0) } else { 0 };
            let fre = if !src.is_null() { call(unsafe { (*src).mem_free_kb }, 0) } else { 0 };
            o.bytes(b"MemTotal:        "); o.num_r(tot as u64, 7); o.bytes(b" kB\n");
            o.bytes(b"MemFree:         "); o.num_r(fre as u64, 7); o.bytes(b" kB\n");
            o.bytes(b"MemAvailable:    "); o.num_r(fre as u64, 7); o.bytes(b" kB\n");
            o.bytes(b"KernelStack:     "); o.num_r(0, 7); o.bytes(b" kB\n");
        }
        P_UPTIME => {
            let up = if !src.is_null() { call(unsafe { (*src).uptime_sec }, 0) } else { 0 };
            o.num(up as u64); o.bytes(b".00 0.00\n");
        }
        P_VERSION => {
            let ver = if !src.is_null() && !unsafe { (*src).version }.is_null() {
                unsafe { (*src).version }
            } else {
                b"LoongOS\0".as_ptr() as *const c_char
            };
            o.str(ver); o.putc(b'\n');
        }
        P_CPUINFO => {
            o.bytes(b"Architecture:   aarch64\nProcessor:      LoongOS\n");
            o.bytes(b"CPU(s):         ");
            let ncpu = if !src.is_null() { call(unsafe { (*src).ncpu }, 1) } else { 1 };
            o.num(ncpu as u64); o.putc(b'\n');
        }
        P_MOUNTS => {
            unsafe {
                for m in mounts().iter() {
                    if m.used == 0 { continue; }
                    o.str(m.path.as_ptr()); o.putc(b' ');
                    o.str(m.path.as_ptr()); o.putc(b' ');
                    let mn = if !(*m).ops.is_null() && !(*(*m).ops).name.is_null() {
                        (*(*m).ops).name
                    } else {
                        b"?\0".as_ptr() as *const c_char
                    };
                    o.str(mn); o.bytes(b" rw 0 0\n");
                }
            }
        }
        _ => {}
    }
    o.finish();
    o.len as c_int
}

extern "C" fn proc_listdir(vh: *mut c_void, cb: VfsListdirCb, arg: *mut c_void) {
    if vh as usize as u64 != P_ROOT { return; }
    cb(b".\0".as_ptr() as *const c_char, 1, 0, arg);
    cb(b"..\0".as_ptr() as *const c_char, 1, 0, arg);
    for i in 0..P_ROOT as usize {
        cb(PROC_NAMES[i].as_ptr() as *const c_char, 2, 0, arg);
    }
}

extern "C" fn proc_stat(vh: *mut c_void, st: *mut Vstat) -> c_int {
    let id = vh as usize as u64;
    unsafe {
        (*st).type_ = if id == P_ROOT { 1 } else { 2 };
        (*st).mode = 0; (*st).uid = 0;
        (*st).size = if id == P_ROOT { 0 } else { cstr_len(PROC_NAMES[id as usize].as_ptr() as *const c_char) };
    }
    0
}

#[no_mangle]
pub static g_procfs_ops: VnodeOps = VnodeOps {
    lookup: Some(proc_lookup), read: Some(proc_read),
    listdir: Some(proc_listdir), stat: Some(proc_stat),
    name: b"procfs\0".as_ptr() as *const c_char,
};

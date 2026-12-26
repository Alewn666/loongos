/* ============================================================================
 * rust/usysfd.rs —— 统一 fd / pipe 对象层（对照基线 rust/baseline/usysfd.c）
 * 环形缓冲、dup/dup2/close 引用计数全在 Rust 内；仅 kmalloc/kfree 走 C 门面。
 * ==========================================================================*/
#![allow(dead_code)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int, c_long, c_void};
use crate::KernelCell;

pub const UFD_MAX: usize = 24;
pub const UFD_NEWBASE: usize = 6;
pub const UPIPE_MAX: usize = 8;
pub const UPIPE_RING: usize = 1024;
pub const UFD_FREE: u8 = 0;
pub const UFD_CONSOLE: u8 = 1;
pub const UFD_PIPE_R: u8 = 2;
pub const UFD_PIPE_W: u8 = 3;

pub type UfdConsoleFn = extern "C" fn(*const u8, u32);

extern "C" {
    fn kmalloc(n: u32) -> *mut c_void;
    fn kfree(p: *mut c_void);
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Upipe {
    ring: *mut u8,
    head: u32,
    tail: u32,
    len: u32,
    readers: c_int,
    writers: c_int,
    used: c_int,
}
impl Upipe {
    const ZERO: Self = Self {
        ring: core::ptr::null_mut(), head: 0, tail: 0, len: 0,
        readers: 0, writers: 0, used: 0,
    };
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Ofd {
    kind: u8,
    pipe: u8,
    _rsv: u16,
}
impl Ofd {
    const ZERO: Self = Self { kind: UFD_FREE, pipe: 0, _rsv: 0 };
}

static G_OFD: KernelCell<[Ofd; UFD_MAX]> = KernelCell(UnsafeCell::new([Ofd::ZERO; UFD_MAX]));
static G_PIPE: KernelCell<[Upipe; UPIPE_MAX]> = KernelCell(UnsafeCell::new([Upipe::ZERO; UPIPE_MAX]));
static G_CONSOLE: KernelCell<Option<UfdConsoleFn>> = KernelCell(UnsafeCell::new(None));
static G_ALLOC_FAIL: KernelCell<u32> = KernelCell(UnsafeCell::new(0));

unsafe fn ofds() -> &'static mut [Ofd; UFD_MAX] { &mut *G_OFD.0.get() }
unsafe fn pipes() -> &'static mut [Upipe; UPIPE_MAX] { &mut *G_PIPE.0.get() }

#[no_mangle]
pub extern "C" fn ufd_set_console(fn_: Option<UfdConsoleFn>) {
    unsafe { *G_CONSOLE.0.get() = fn_; }
}

#[no_mangle]
pub extern "C" fn ufd_init() {
    unsafe {
        for o in ofds().iter_mut() { *o = Ofd::ZERO; }
        for p in pipes().iter_mut() { *p = Upipe::ZERO; }
        for i in 0..3 { ofds()[i].kind = UFD_CONSOLE; }
        *G_ALLOC_FAIL.0.get() = 0;
    }
}

#[no_mangle]
pub extern "C" fn ufd_reset() {
    unsafe {
        for p in pipes().iter_mut() {
            if !p.ring.is_null() { kfree(p.ring as *mut c_void); p.ring = core::ptr::null_mut(); }
        }
    }
    ufd_init();
}

#[no_mangle]
pub extern "C" fn ufd_kind(fd: c_int) -> c_int {
    if fd < 0 || fd as usize >= UFD_MAX { return -1; }
    unsafe { ofds()[fd as usize].kind as c_int }
}

fn find_free_fd() -> c_int {
    unsafe {
        for i in UFD_NEWBASE..UFD_MAX {
            if ofds()[i].kind == UFD_FREE { return i as c_int; }
        }
    }
    -1
}
fn find_free_pipe() -> c_int {
    unsafe {
        for i in 0..UPIPE_MAX {
            if pipes()[i].used == 0 { return i as c_int; }
        }
    }
    -1
}
fn valid_obj(fd: c_int) -> bool {
    fd >= 0 && (fd as usize) < UFD_MAX && unsafe { ofds()[fd as usize].kind != UFD_FREE }
}

#[no_mangle]
pub extern "C" fn ufd_pipe(fds: *mut c_int) -> c_int {
    if fds.is_null() { return -1; }
    let p = find_free_pipe();
    let r = find_free_fd();
    if p < 0 || r < 0 { return -1; }
    unsafe {
        ofds()[r as usize].kind = UFD_PIPE_R;
        ofds()[r as usize].pipe = p as u8;
        let w = find_free_fd();
        if w < 0 { ofds()[r as usize].kind = UFD_FREE; return -1; }
        let ring = kmalloc(UPIPE_RING as u32) as *mut u8;
        if ring.is_null() {
            ofds()[r as usize].kind = UFD_FREE;
            *G_ALLOC_FAIL.0.get() += 1;
            return -1;
        }
        core::ptr::write_bytes(ring, 0, UPIPE_RING);
        let q = &mut pipes()[p as usize];
        q.ring = ring; q.head = 0; q.tail = 0; q.len = 0;
        q.readers = 1; q.writers = 1; q.used = 1;
        ofds()[w as usize].kind = UFD_PIPE_W;
        ofds()[w as usize].pipe = p as u8;
        *fds.add(0) = r;
        *fds.add(1) = w;
    }
    0
}

fn dup_obj(oldfd: c_int, newfd: c_int) -> c_int {
    unsafe {
        let o = ofds()[oldfd as usize];
        ofds()[newfd as usize].kind = o.kind;
        ofds()[newfd as usize].pipe = o.pipe;
        let p = o.pipe as usize;
        if o.kind == UFD_PIPE_R { pipes()[p].readers += 1; }
        if o.kind == UFD_PIPE_W { pipes()[p].writers += 1; }
    }
    newfd
}

#[no_mangle]
pub extern "C" fn ufd_dup(oldfd: c_int) -> c_int {
    if !valid_obj(oldfd) { return -1; }
    let n = find_free_fd();
    if n < 0 { return -1; }
    dup_obj(oldfd, n)
}

#[no_mangle]
pub extern "C" fn ufd_dup2(oldfd: c_int, newfd: c_int) -> c_int {
    if !valid_obj(oldfd) || newfd < 0 || newfd as usize >= UFD_MAX { return -1; }
    if oldfd == newfd { return newfd; }
    ufd_close(newfd);
    dup_obj(oldfd, newfd)
}

#[no_mangle]
pub extern "C" fn ufd_close(fd: c_int) -> c_int {
    if !valid_obj(fd) { return -1; }
    unsafe {
        let k = ofds()[fd as usize].kind;
        let p = ofds()[fd as usize].pipe as usize;
        let q = &mut pipes()[p];
        if k == UFD_PIPE_R && q.used != 0 { q.readers -= 1; }
        if k == UFD_PIPE_W && q.used != 0 { q.writers -= 1; }
        if (k == UFD_PIPE_R || k == UFD_PIPE_W) && q.used != 0 &&
           q.readers <= 0 && q.writers <= 0 {
            if !q.ring.is_null() { kfree(q.ring as *mut c_void); q.ring = core::ptr::null_mut(); }
            q.used = 0; q.len = 0; q.head = 0; q.tail = 0;
        }
        ofds()[fd as usize].kind = if fd < 3 { UFD_CONSOLE } else { UFD_FREE };
        ofds()[fd as usize].pipe = 0;
    }
    0
}

#[no_mangle]
pub extern "C" fn ufd_write(fd: c_int, src: *const u8, n: u32) -> c_long {
    if !valid_obj(fd) || (src.is_null() && n > 0) { return -1; }
    unsafe {
        let k = ofds()[fd as usize].kind;
        if k == UFD_CONSOLE {
            let f = *G_CONSOLE.0.get();
            return match f { Some(g) => { g(src, n); n as c_long }, None => -1 };
        }
        if k != UFD_PIPE_W { return -1; }
        let p = ofds()[fd as usize].pipe as usize;
        let q = &mut pipes()[p];
        if q.used == 0 || q.ring.is_null() { return -1; }
        let space = (UPIPE_RING as u32) - q.len;
        let w = if n < space { n } else { space };
        for i in 0..w {
            *q.ring.add(q.tail as usize) = *src.add(i as usize);
            q.tail = (q.tail + 1) % UPIPE_RING as u32;
        }
        q.len += w;
        w as c_long
    }
}

#[no_mangle]
pub extern "C" fn ufd_read(fd: c_int, dst: *mut u8, n: u32) -> c_long {
    if !valid_obj(fd) || (dst.is_null() && n > 0) { return -1; }
    unsafe {
        let k = ofds()[fd as usize].kind;
        if k == UFD_CONSOLE { return 0; }
        if k != UFD_PIPE_R { return -1; }
        let p = ofds()[fd as usize].pipe as usize;
        let q = &mut pipes()[p];
        if q.used == 0 || q.ring.is_null() { return -1; }
        let r = if n < q.len { n } else { q.len };
        for i in 0..r {
            *dst.add(i as usize) = *q.ring.add(q.head as usize);
            q.head = (q.head + 1) % UPIPE_RING as u32;
        }
        q.len -= r;
        r as c_long
    }
}

#[no_mangle]
pub extern "C" fn ufd_live_pipes() -> c_int {
    unsafe { pipes().iter().filter(|p| p.used != 0).count() as c_int }
}

#[no_mangle]
pub extern "C" fn ufd_pipe_bytes(fd: c_int) -> u32 {
    if !valid_obj(fd) { return 0; }
    unsafe {
        let o = ofds()[fd as usize];
        if o.kind != UFD_PIPE_R && o.kind != UFD_PIPE_W { return 0; }
        pipes()[o.pipe as usize].len
    }
}

#[no_mangle]
pub extern "C" fn ufd_alloc_fail() -> u32 {
    unsafe { *G_ALLOC_FAIL.0.get() }
}

const _: Option<*const c_char> = None;

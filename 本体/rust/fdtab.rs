/* ============================================================================
 * rust/fdtab.rs —— 每进程 FD 表 + OFD 引用语义（对照基线 rust/baseline/fdtab.c）
 * 结构体布局与 fdtab.h 逐字段一致；所有池下标访问走切片边界检查。
 * ==========================================================================*/
#![allow(dead_code)]

use core::ffi::{c_int, c_void};

pub const FDT_NFD: usize = 6;
pub const FDT_NOFD: usize = 32;
pub const FDT_KIND_FREE: u8 = 0;
pub const FDT_KIND_CONS: u8 = 1;
pub const FDT_KIND_FILE: u8 = 2;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Ofd {
    pub ino: u32,
    pub off: u32,
    pub len: u32,
    pub ref_: u16,
    pub kind: u8,
    pub used: u8,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct FdTable {
    pub slot: [u8; FDT_NFD],
}

unsafe fn pool_mut(pool: *mut Ofd, n: u32) -> &'static mut [Ofd] {
    core::slice::from_raw_parts_mut(pool, n as usize)
}
unsafe fn pool_ro(pool: *const Ofd, n: u32) -> &'static [Ofd] {
    core::slice::from_raw_parts(pool, n as usize)
}
unsafe fn table(t: *mut FdTable) -> &'static mut FdTable { &mut *t }
unsafe fn table_ro(t: *const FdTable) -> &'static FdTable { &*t }

fn pool_alloc(p: &mut [Ofd]) -> c_int {
    for (i, o) in p.iter().enumerate() {
        if o.used == 0 { return i as c_int; }
    }
    -1
}

#[no_mangle]
pub extern "C" fn fdt_pool_init(pool: *mut Ofd, n: u32) {
    if pool.is_null() { return; }
    unsafe {
        for o in pool_mut(pool, n).iter_mut() {
            o.ino = 0; o.off = 0; o.len = 0;
            o.ref_ = 0; o.kind = FDT_KIND_FREE; o.used = 0;
        }
    }
}

#[no_mangle]
pub extern "C" fn fdt_ofd_new_file(pool: *mut Ofd, n: u32, ino: u32, len: u32) -> c_int {
    if pool.is_null() { return -1; }
    unsafe {
        let p = pool_mut(pool, n);
        let i = pool_alloc(p);
        if i < 0 { return -1; }
        let o = &mut p[i as usize];
        o.ino = ino; o.off = 0; o.len = len;
        o.ref_ = 0; o.kind = FDT_KIND_FILE; o.used = 1;
        i
    }
}

#[no_mangle]
pub extern "C" fn fdt_ofd_new_console(pool: *mut Ofd, n: u32) -> c_int {
    if pool.is_null() { return -1; }
    unsafe {
        let p = pool_mut(pool, n);
        let i = pool_alloc(p);
        if i < 0 { return -1; }
        let o = &mut p[i as usize];
        o.ino = 0; o.off = 0; o.len = 0;
        o.ref_ = 0; o.kind = FDT_KIND_CONS; o.used = 1;
        i
    }
}

#[no_mangle]
pub extern "C" fn fdt_ofd_ref(o: *mut Ofd) -> c_int {
    if o.is_null() { return -1; }
    unsafe {
        let x = &mut *o;
        if x.used == 0 { return -1; }
        if x.ref_ < 0xFFFF { x.ref_ += 1; }
        x.ref_ as c_int
    }
}

#[no_mangle]
pub extern "C" fn fdt_ofd_unref(o: *mut Ofd) -> c_int {
    if o.is_null() { return 0; }
    unsafe {
        let x = &mut *o;
        if x.used == 0 { return 0; }
        if x.ref_ > 0 { x.ref_ -= 1; }
        if x.ref_ == 0 {
            x.used = 0; x.ino = 0; x.off = 0; x.len = 0;
            x.kind = FDT_KIND_FREE;
            return 1;
        }
        0
    }
}

fn fd_free_slot(t: &FdTable) -> c_int {
    for (i, &s) in t.slot.iter().enumerate() {
        if s == 0 { return i as c_int; }
    }
    -1
}

#[no_mangle]
pub extern "C" fn fdt_get(t: *mut FdTable, fd: u32) -> c_int {
    if t.is_null() || fd as usize >= FDT_NFD { return -1; }
    let s = unsafe { table(t).slot[fd as usize] };
    if s == 0 { -1 } else { (s as c_int) - 1 }
}

#[no_mangle]
pub extern "C" fn fdt_init(t: *mut FdTable, pool: *mut Ofd, n: u32) -> c_int {
    if t.is_null() || pool.is_null() { return -1; }
    unsafe {
        let tab = table(t);
        for s in tab.slot.iter_mut() { *s = 0; }
        for fd in 0..3 {
            let idx = fdt_ofd_new_console(pool, n);
            if idx < 0 { return -1; }
            tab.slot[fd] = (idx + 1) as u8;
            let p = pool_mut(pool, n);
            fdt_ofd_ref(&mut p[idx as usize] as *mut Ofd);
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn fdt_destroy(t: *mut FdTable, pool: *mut Ofd, n: u32) {
    if t.is_null() || pool.is_null() { return; }
    unsafe {
        let p = pool_mut(pool, n);
        let tab = table(t);
        for fd in 0..FDT_NFD {
            if tab.slot[fd] != 0 {
                let idx = (tab.slot[fd] as usize) - 1;
                if idx < p.len() { fdt_ofd_unref(&mut p[idx] as *mut Ofd); }
                tab.slot[fd] = 0;
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn fdt_install(t: *mut FdTable, pool: *mut Ofd, n: u32, ofd_idx: u32) -> c_int {
    if t.is_null() || pool.is_null() { return -1; }
    unsafe {
        let p = pool_mut(pool, n);
        if ofd_idx as usize >= p.len() || p[ofd_idx as usize].used == 0 { return -1; }
        let fd = fd_free_slot(table(t));
        if fd < 0 { return -1; }
        table(t).slot[fd as usize] = (ofd_idx + 1) as u8;
        fdt_ofd_ref(&mut p[ofd_idx as usize] as *mut Ofd);
        fd
    }
}

#[no_mangle]
pub extern "C" fn fdt_close(t: *mut FdTable, pool: *mut Ofd, n: u32, fd: u32) -> c_int {
    if t.is_null() || pool.is_null() || fd as usize >= FDT_NFD { return -1; }
    unsafe {
        let tab = table(t);
        if tab.slot[fd as usize] == 0 { return -1; }
        let idx = (tab.slot[fd as usize] as usize) - 1;
        tab.slot[fd as usize] = 0;
        let p = pool_mut(pool, n);
        if idx < p.len() { fdt_ofd_unref(&mut p[idx] as *mut Ofd); }
    }
    0
}

#[no_mangle]
pub extern "C" fn fdt_dup(t: *mut FdTable, pool: *mut Ofd, n: u32, src: u32) -> c_int {
    let idx = fdt_get(t, src);
    if idx < 0 { return -1; }
    fdt_install(t, pool, n, idx as u32)
}

#[no_mangle]
pub extern "C" fn fdt_dup2(t: *mut FdTable, pool: *mut Ofd, n: u32, src: u32, dst: u32) -> c_int {
    let idx = fdt_get(t, src);
    if t.is_null() || pool.is_null() || idx < 0 || dst as usize >= FDT_NFD { return -1; }
    unsafe {
        let p = pool_mut(pool, n);
        if (idx as usize) >= p.len() || p[idx as usize].used == 0 { return -1; }
        if src == dst { return dst as c_int; }
        let tab = table(t);
        if tab.slot[dst as usize] != 0 {
            let old = (tab.slot[dst as usize] as usize) - 1;
            tab.slot[dst as usize] = 0;
            if old < p.len() { fdt_ofd_unref(&mut p[old] as *mut Ofd); }
        }
        tab.slot[dst as usize] = (idx + 1) as u8;
        fdt_ofd_ref(&mut p[idx as usize] as *mut Ofd);
    }
    dst as c_int
}

#[no_mangle]
pub extern "C" fn fdt_fork(parent: *const FdTable, child: *mut FdTable,
                           pool: *mut Ofd, n: u32) -> c_int {
    if parent.is_null() || child.is_null() || pool.is_null() { return -1; }
    unsafe {
        let par = table_ro(parent);
        let ch = table(child);
        for s in ch.slot.iter_mut() { *s = 0; }
        let p = pool_mut(pool, n);
        let mut copied = 0;
        for fd in 0..FDT_NFD {
            if par.slot[fd] != 0 {
                let idx = (par.slot[fd] as usize) - 1;
                if idx >= p.len() || p[idx].used == 0 {
                    for j in 0..FDT_NFD {
                        if ch.slot[j] != 0 {
                            let k = (ch.slot[j] as usize) - 1;
                            if k < p.len() { fdt_ofd_unref(&mut p[k] as *mut Ofd); }
                            ch.slot[j] = 0;
                        }
                    }
                    return -1;
                }
                ch.slot[fd] = par.slot[fd];
                fdt_ofd_ref(&mut p[idx] as *mut Ofd);
                copied += 1;
            } else {
                ch.slot[fd] = 0;
            }
        }
        copied
    }
}

#[no_mangle]
pub extern "C" fn fdt_pool_live(pool: *const Ofd, n: u32) -> c_int {
    if pool.is_null() { return 0; }
    unsafe { pool_ro(pool, n).iter().filter(|o| o.used != 0).count() as c_int }
}

#[no_mangle]
pub extern "C" fn fdt_pool_refsum(pool: *const Ofd, n: u32) -> u32 {
    if pool.is_null() { return 0; }
    unsafe {
        pool_ro(pool, n).iter().filter(|o| o.used != 0)
            .fold(0u32, |s, o| s.wrapping_add(o.ref_ as u32))
    }
}

/* 保留 c_void 引用以便未来门面扩展 */
const _: Option<*mut c_void> = None;

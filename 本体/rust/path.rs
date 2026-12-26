/* ============================================================================
 * rust/path.rs —— 纯函数路径层（对照基线 path.h 的 C inline 实现）
 * 导出 C 侧 path_join / path_parent：out 允许与 parent/path 同址（in-place），
 * 结果放不进 cap 时返回 -1 且一个字节都不写，杜绝越界写穿（安全审计 H1）。
 * ==========================================================================*/
#![allow(dead_code)]

use core::ffi::{c_char, c_int};

#[inline]
unsafe fn p_len(p: *const c_char) -> usize {
    let mut n = 0usize;
    while *p.add(n) != 0 { n += 1; }
    n
}

#[no_mangle]
pub unsafe extern "C" fn path_join(out: *mut c_char, cap: c_int,
                                   parent: *const c_char, child: *const c_char) -> c_int {
    if cap <= 0 || out.is_null() || parent.is_null() || child.is_null() { return -1; }
    let pl = p_len(parent);
    let cl = p_len(child);
    let root = pl == 1 && *parent == b'/' as c_char;
    let need = (if root { 1 + cl } else { pl + 1 + cl }) + 1;
    if need > cap as usize { return -1; }
    let mut k = 0usize;
    if root {
        *out = b'/' as c_char;
        k += 1;
    } else {
        /* out == parent 时是自拷贝：逐字节正向复制安全 */
        while k < pl { *out.add(k) = *parent.add(k); k += 1; }
        *out.add(k) = b'/' as c_char;
        k += 1;
    }
    let mut i = 0usize;
    while i < cl { *out.add(k) = *child.add(i); k += 1; i += 1; }
    *out.add(k) = 0;
    k as c_int
}

#[no_mangle]
pub unsafe extern "C" fn path_parent(out: *mut c_char, cap: c_int, path: *const c_char) -> c_int {
    if cap <= 0 || out.is_null() || path.is_null() { return -1; }
    let n = p_len(path);
    if n == 0 || n + 1 > cap as usize { return -1; }
    if *path != b'/' as c_char { return -1; }
    let mut len = n;
    while len > 1 && *path.add(len - 1) != b'/' as c_char { len -= 1; }
    if len > 1 { len -= 1; } else { len = 1; }
    let mut i = 0usize;
    while i < len { *out.add(i) = *path.add(i); i += 1; }
    *out.add(len) = 0;
    len as c_int
}

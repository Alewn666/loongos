/* ============================================================================
 * rust/loong.rs —— LOONG 包管理器纯逻辑（对照基线 rust/baseline/loong.c）
 * 版本比较、Packages 索引解析、.lpkg 头解析、安装记账、状态机。
 * 所有定长字段访问走切片边界检查，外部输入不会越界。
 * ==========================================================================*/
#![allow(dead_code)]

use core::ffi::{c_char, c_int};

pub const LOONG_MAX_PKGS: usize = 16;
pub const LOONG_NAME_LEN: usize = 32;
pub const LOONG_VER_LEN: usize = 24;
pub const LOONG_FILE_LEN: usize = 72;
pub const LOONG_SHA_LEN: usize = 65;
pub const LOONG_DESC_LEN: usize = 80;
pub const LOONG_MAX_INSTALLED: usize = 16;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct LoongPkg {
    pub name: [c_char; LOONG_NAME_LEN],
    pub ver: [c_char; LOONG_VER_LEN],
    pub file: [c_char; LOONG_FILE_LEN],
    pub sha: [c_char; LOONG_SHA_LEN],
    pub desc: [c_char; LOONG_DESC_LEN],
    pub size: u32,
    pub used: c_int,
}
impl LoongPkg {
    const ZERO: Self = Self {
        name: [0; LOONG_NAME_LEN], ver: [0; LOONG_VER_LEN],
        file: [0; LOONG_FILE_LEN], sha: [0; LOONG_SHA_LEN],
        desc: [0; LOONG_DESC_LEN], size: 0, used: 0,
    };
}

#[repr(C)]
pub struct LoongIndex {
    pub pkg: [LoongPkg; LOONG_MAX_PKGS],
    pub n: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct LoongInst {
    pub name: [c_char; LOONG_NAME_LEN],
    pub ver: [c_char; LOONG_VER_LEN],
    pub path: [c_char; LOONG_FILE_LEN],
    pub used: c_int,
}
impl LoongInst {
    const ZERO: Self = Self {
        name: [0; LOONG_NAME_LEN], ver: [0; LOONG_VER_LEN],
        path: [0; LOONG_FILE_LEN], used: 0,
    };
}

#[repr(C)]
pub struct LoongDb {
    pub ent: [LoongInst; LOONG_MAX_INSTALLED],
    pub n: u32,
}

#[repr(C)]
pub struct LoongStats {
    pub updates: u32,
    pub fetch_bytes: u32,
    pub install_ok: u32,
    pub install_fail: u32,
    pub verify_fail: u32,
    pub state_errors: u32,
}

fn is_space(c: u8) -> bool { c == b' ' || c == b'\t' || c == b'\r' || c == b'\n' }
fn is_digit(c: u8) -> bool { c >= b'0' && c <= b'9' }
fn is_hex(c: u8) -> bool { is_digit(c) || (c >= b'a' && c <= b'f') || (c >= b'A' && c <= b'F') }
fn cstr_len(p: *const c_char) -> usize {
    if p.is_null() { return 0; }
    let mut n = 0usize;
    unsafe { while *p.add(n) != 0 { n += 1; } }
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
fn keyeq(s: &[u8], lit: &[u8]) -> bool {
    s.len() == lit.len() && s == lit
}
fn trim(s: &[u8]) -> (usize, usize) {
    let mut b = 0usize;
    let mut e = s.len();
    while b < e && is_space(s[b]) { b += 1; }
    while e > b && is_space(s[e - 1]) { e -= 1; }
    (b, e)
}
fn lcopy(dst: &mut [c_char], val: &[u8]) -> c_int {
    if dst.is_empty() { return 0; }
    let n = val.len().min(dst.len() - 1);
    for i in 0..n { dst[i] = val[i] as c_char; }
    dst[n] = 0;
    n as c_int
}

#[no_mangle]
pub extern "C" fn loong_vercmp(a: *const c_char, b: *const c_char) -> c_int {
    if a.is_null() || b.is_null() { return 0; }
    let sa = unsafe { core::slice::from_raw_parts(a as *const u8, cstr_len(a)) };
    let sb = unsafe { core::slice::from_raw_parts(b as *const u8, cstr_len(b)) };
    let (mut ia, mut ib) = (0usize, 0usize);
    loop {
        while ia < sa.len() && sa[ia] == b'.' { ia += 1; }
        while ib < sb.len() && sb[ib] == b'.' { ib += 1; }
        if ia == sa.len() && ib == sb.len() { return 0; }
        if ia < sa.len() && ib < sb.len() && is_digit(sa[ia]) && is_digit(sb[ib]) {
            let a0 = ia; let b0 = ib;
            while ia < sa.len() && is_digit(sa[ia]) { ia += 1; }
            while ib < sb.len() && is_digit(sb[ib]) { ib += 1; }
            let a0 = a0 + sa[a0..ia].iter().take_while(|&&c| c == b'0').count();
            let b0 = b0 + sb[b0..ib].iter().take_while(|&&c| c == b'0').count();
            let la = ia - a0; let lb = ib - b0;
            if la != lb { return if la < lb { -1 } else { 1 }; }
            for k in 0..la {
                if sa[a0 + k] != sb[b0 + k] {
                    return if sa[a0 + k] < sb[b0 + k] { -1 } else { 1 };
                }
            }
            continue;
        }
        if ia == sa.len() || ib == sb.len() {
            let (p, pa_end) = if ia < sa.len() { (sa, true) } else { (sb, false) };
            let mut q = if pa_end { ia } else { ib };
            if q < p.len() && is_digit(p[q]) {
                let s0 = q;
                while q < p.len() && is_digit(p[q]) { q += 1; }
                if p[s0..q].iter().all(|&c| c == b'0') {
                    if pa_end { ia = q; } else { ib = q; }
                    continue;
                }
            }
            return if pa_end { 1 } else { -1 };
        }
        if sa[ia] != sb[ib] { return if sa[ia] < sb[ib] { -1 } else { 1 }; }
        ia += 1; ib += 1;
    }
}

#[no_mangle]
pub extern "C" fn loong_parse_index(text: *const c_char, len: u32, out: *mut LoongIndex) -> c_int {
    if text.is_null() || out.is_null() { return -1; }
    let src = unsafe { core::slice::from_raw_parts(text as *const u8, len as usize) };
    let ix = unsafe { &mut *out };
    ix.n = 0;
    let mut cur = LoongPkg::ZERO;
    let mut i = 0usize;
    let mut have = false;
    while i < src.len() {
        let ls = i;
        while i < src.len() && src[i] != b'\n' { i += 1; }
        let le = i;
        if i < src.len() { i += 1; }
        let (b, e) = trim(&src[ls..le]);
        let line = &src[ls + b..ls + e];
        if line.is_empty() {
            if have && cur.name[0] != 0 && (ix.n as usize) < LOONG_MAX_PKGS {
                cur.used = 1;
                ix.pkg[ix.n as usize] = cur;
                ix.n += 1;
            }
            cur = LoongPkg::ZERO; have = false;
            continue;
        }
        let mut c = 0usize;
        while c < line.len() && line[c] != b':' { c += 1; }
        if c == 0 || c + 1 >= line.len() { continue; }
        let (kb, ke) = trim(&line[..c]);
        let key = &line[kb..ke];
        let (vb, ve) = trim(&line[c + 1..]);
        let val = &line[c + 1 + vb..c + 1 + ve];
        if keyeq(key, b"Package") { lcopy(&mut cur.name, val); have = true; }
        else if keyeq(key, b"Version") { lcopy(&mut cur.ver, val); have = true; }
        else if keyeq(key, b"Size") {
            let mut v = 0u32;
            for &ch in val.iter().take_while(|&&c| is_digit(c)) {
                v = v.wrapping_mul(10).wrapping_add((ch - b'0') as u32);
            }
            cur.size = v; have = true;
        }
        else if keyeq(key, b"File") { lcopy(&mut cur.file, val); have = true; }
        else if keyeq(key, b"Sha256") { lcopy(&mut cur.sha, val); have = true; }
        else if keyeq(key, b"Description") || keyeq(key, b"Desc") {
            lcopy(&mut cur.desc, val); have = true;
        }
    }
    if have && cur.name[0] != 0 && (ix.n as usize) < LOONG_MAX_PKGS {
        cur.used = 1;
        ix.pkg[ix.n as usize] = cur;
        ix.n += 1;
    }
    ix.n as c_int
}

#[no_mangle]
pub extern "C" fn loong_idx_find(ix: *const LoongIndex, name: *const c_char) -> c_int {
    if ix.is_null() || name.is_null() { return -1; }
    unsafe {
        let x = &*ix;
        for i in 0..(x.n as usize).min(LOONG_MAX_PKGS) {
            if x.pkg[i].used != 0 && cstr_eq(x.pkg[i].name.as_ptr(), name) { return i as c_int; }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn loong_is_hex64(s: *const c_char) -> c_int {
    if s.is_null() || cstr_len(s) != 64 { return 0; }
    let b = unsafe { core::slice::from_raw_parts(s as *const u8, 64) };
    if b.iter().all(|&c| is_hex(c)) { 1 } else { 0 }
}

#[no_mangle]
pub extern "C" fn loong_parse_pkghead(text: *const c_char, len: u32,
                                      name: *mut c_char, nl: u32,
                                      ver: *mut c_char, vl: u32,
                                      path: *mut c_char, pl: u32,
                                      sha: *mut c_char, sl: u32,
                                      payload_off: *mut u32) -> c_int {
    if text.is_null() || payload_off.is_null() { return -1; }
    let src = unsafe { core::slice::from_raw_parts(text as *const u8, len as usize) };
    if src.len() < 11 || !keyeq(&src[..10], b"LOONGPKG/1") { return -1; }
    let mut i = 0usize;
    let mut seen_blank = false;
    while i < src.len() {
        let ls = i;
        while i < src.len() && src[i] != b'\n' { i += 1; }
        let le = i;
        if i < src.len() { i += 1; }
        let (b, e) = trim(&src[ls..le]);
        let line = &src[ls + b..ls + e];
        if line.is_empty() { seen_blank = true; break; }
        let mut c = 0usize;
        while c < line.len() && line[c] != b':' { c += 1; }
        if c == 0 || c + 1 >= line.len() { continue; }
        let (vb, ve) = trim(&line[c + 1..]);
        let val = &line[c + 1 + vb..c + 1 + ve];
        unsafe {
            if keyeq(&line[..c], b"Name") && !name.is_null() {
                lcopy(core::slice::from_raw_parts_mut(name, nl as usize), val);
            } else if keyeq(&line[..c], b"Version") && !ver.is_null() {
                lcopy(core::slice::from_raw_parts_mut(ver, vl as usize), val);
            } else if keyeq(&line[..c], b"Path") && !path.is_null() {
                lcopy(core::slice::from_raw_parts_mut(path, pl as usize), val);
            } else if keyeq(&line[..c], b"Sha256") && !sha.is_null() {
                lcopy(core::slice::from_raw_parts_mut(sha, sl as usize), val);
            }
        }
    }
    if !seen_blank { return -1; }
    unsafe { *payload_off = i as u32; }
    0
}

#[no_mangle]
pub extern "C" fn loong_db_find(db: *const LoongDb, name: *const c_char) -> c_int {
    if db.is_null() || name.is_null() { return -1; }
    unsafe {
        let x = &*db;
        for i in 0..(x.n as usize).min(LOONG_MAX_INSTALLED) {
            if x.ent[i].used != 0 && cstr_eq(x.ent[i].name.as_ptr(), name) { return i as c_int; }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn loong_db_install(db: *mut LoongDb, name: *const c_char,
                                   ver: *const c_char, path: *const c_char) -> c_int {
    if db.is_null() || name.is_null() || ver.is_null() || path.is_null() { return -1; }
    unsafe {
        let x = &mut *db;
        let mut at = loong_db_find(x as *const LoongDb, name);
        if at < 0 {
            for i in 0..(x.n as usize).min(LOONG_MAX_INSTALLED) {
                if x.ent[i].used == 0 { at = i as c_int; break; }
            }
            if at < 0 {
                if x.n as usize >= LOONG_MAX_INSTALLED { return -1; }
                at = x.n as c_int;
                x.n += 1;
            }
        }
        let e = &mut x.ent[at as usize];
        *e = LoongInst::ZERO;
        lcopy(&mut e.name, core::slice::from_raw_parts(name as *const u8, cstr_len(name)));
        lcopy(&mut e.ver, core::slice::from_raw_parts(ver as *const u8, cstr_len(ver)));
        lcopy(&mut e.path, core::slice::from_raw_parts(path as *const u8, cstr_len(path)));
        e.used = 1;
        at
    }
}

#[no_mangle]
pub extern "C" fn loong_db_remove(db: *mut LoongDb, name: *const c_char) -> c_int {
    if db.is_null() || name.is_null() { return -1; }
    let at = loong_db_find(db as *const LoongDb, name);
    if at < 0 { return -1; }
    unsafe { (*db).ent[at as usize] = LoongInst::ZERO; }
    0
}

#[no_mangle]
pub extern "C" fn loong_state_next(cur: c_int, ev: c_int, st: *mut LoongStats) -> c_int {
    /* enum 值：LST_IDLE=0..LST_ERROR=7；LEV_UPDATE=0..LEV_RESET=10 */
    let (mut nxt, mut upd, mut vfail, mut iok, mut ifail) = (cur, false, false, false, false);
    match cur {
        0 => match ev { 0 => nxt = 1, 3 => nxt = 3, 10 => nxt = 0, _ => {} },
        1 => match ev {
            1 => { nxt = 2; upd = true; }
            2 => nxt = 7,
            10 => nxt = 0,
            _ => {}
        },
        2 => match ev { 3 => nxt = 3, 0 => nxt = 1, 10 => nxt = 0, _ => {} },
        3 => match ev { 4 => nxt = 4, 5 => nxt = 7, 10 => nxt = 0, _ => {} },
        4 => match ev {
            6 => nxt = 5,
            7 => { nxt = 7; vfail = true; }
            10 => nxt = 0,
            _ => {}
        },
        5 => match ev {
            8 => { nxt = 6; iok = true; }
            9 => { nxt = 7; ifail = true; }
            10 => nxt = 0,
            _ => {}
        },
        6 | 7 => match ev { 10 => nxt = 0, 3 => nxt = 3, 0 => nxt = 1, _ => {} },
        _ => {}
    }
    if !st.is_null() {
        unsafe {
            let s = &mut *st;
            if upd { s.updates += 1; }
            if vfail { s.verify_fail += 1; }
            if iok { s.install_ok += 1; }
            if ifail { s.install_fail += 1; }
            if nxt == cur && ev != 10 { s.state_errors += 1; }
        }
    }
    nxt
}

#[no_mangle]
pub extern "C" fn loong_state_name(s: c_int) -> *const c_char {
    let p: &[u8] = match s {
        0 => b"IDLE\0", 1 => b"UPDATING\0", 2 => b"READY\0", 3 => b"FETCHING\0",
        4 => b"VERIFYING\0", 5 => b"INSTALLING\0", 6 => b"DONE\0", 7 => b"ERROR\0",
        _ => b"?\0",
    };
    p.as_ptr() as *const c_char
}

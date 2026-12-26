/* ============================================================================
 * rust/crypto.rs —— SHA-256（FIPS 180-4）+ 迭代哈希 + hex + 常量时间比较
 * 对照基线 rust/baseline/crypto.c。C 侧 crypto.h 契约逐字节不变：
 *   - 纯软件压缩 sha256_block_c 与 ARMv8 Crypto Extensions 路径（SHA256H/H2）
 *     逐位一致；硬件路径先运行期判 ID_AA64ISAR0_EL1.SHA2，再用「abc」与
 *     200 字节确定性模式自检，自检不过永久回退纯软件；
 *   - 原子状态从 ldaxr/stlxr 内联汇编改为 core::sync::atomic::AtomicI32
 *     （aarch64 基线目标下仍编译为 ldaxr/stlxr，不引入 outline atomic）；
 *   - sha256_iter 保留 32+saltlen<=55 的单块快路（登录 KDF 5 万轮）。
 * ==========================================================================*/
#![allow(dead_code)]

use core::ffi::{c_char, c_int, c_void};
use core::sync::atomic::{AtomicI32, Ordering};

const K: [u32; 64] = [
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
];

const IV: [u32; 8] = [
    0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
    0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19,
];

#[inline(always)]
fn ror(x: u32, n: u32) -> u32 { (x >> n) | (x << (32 - n)) }

#[inline(always)]
unsafe fn be32(p: *const u8) -> u32 {
    ((*p as u32) << 24) | ((*p.add(1) as u32) << 16) |
    ((*p.add(2) as u32) << 8) | (*p.add(3) as u32)
}

#[inline(always)]
unsafe fn put_be32(p: *mut u8, v: u32) {
    *p = (v >> 24) as u8; *p.add(1) = (v >> 16) as u8;
    *p.add(2) = (v >> 8) as u8; *p.add(3) = v as u8;
}

#[inline(always)]
unsafe fn put_be64(p: *mut u8, v: u64) {
    put_be32(p, (v >> 32) as u32);
    put_be32(p.add(4), v as u32);
}

fn expand_w(p: *const u8) -> [u32; 64] {
    let mut w = [0u32; 64];
    unsafe {
        let mut i = 0;
        while i < 16 { w[i] = be32(p.add(i * 4)); i += 1; }
    }
    let mut i = 16;
    while i < 64 {
        let s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        let s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
        i += 1;
    }
    w
}

unsafe fn sha256_block_c(h: &mut [u32; 8], p: *const u8) {
    let w = expand_w(p);
    let mut a = h[0]; let mut b = h[1]; let mut c = h[2]; let mut d = h[3];
    let mut e = h[4]; let mut f = h[5]; let mut g = h[6]; let mut hh = h[7];
    let mut i = 0;
    while i < 64 {
        let s1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
        let ch = (e & f) ^ ((!e) & g);
        let t1 = hh.wrapping_add(s1).wrapping_add(ch).wrapping_add(K[i]).wrapping_add(w[i]);
        let s0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
        let maj = (a & b) ^ (a & c) ^ (b & c);
        let t2 = s0.wrapping_add(maj);
        hh = g; g = f; f = e; e = d.wrapping_add(t1);
        d = c; c = b; b = a; a = t1.wrapping_add(t2);
        i += 1;
    }
    h[0] = h[0].wrapping_add(a); h[1] = h[1].wrapping_add(b);
    h[2] = h[2].wrapping_add(c); h[3] = h[3].wrapping_add(d);
    h[4] = h[4].wrapping_add(e); h[5] = h[5].wrapping_add(f);
    h[6] = h[6].wrapping_add(g); h[7] = h[7].wrapping_add(hh);
}

#[cfg(target_arch = "aarch64")]
#[target_feature(enable = "sha2")]
unsafe fn sha256_block_hw_intrinsic(h: *mut u32, p: *const u8) {
    use core::arch::aarch64::*;
    let w = expand_w(p);
    let mut abcd = vld1q_u32(h);
    let mut efgh = vld1q_u32(h.add(4));
    let h0 = abcd;
    let h4 = efgh;
    let mut i = 0usize;
    while i < 64 {
        let wk: [u32; 4] = [
            w[i].wrapping_add(K[i]), w[i + 1].wrapping_add(K[i + 1]),
            w[i + 2].wrapping_add(K[i + 2]), w[i + 3].wrapping_add(K[i + 3]),
        ];
        let vk = vld1q_u32(wk.as_ptr());
        let na = vsha256hq_u32(abcd, efgh, vk);
        let ne = vsha256h2q_u32(efgh, abcd, vk);
        abcd = na; efgh = ne;
        i += 4;
    }
    vst1q_u32(h, vaddq_u32(abcd, h0));
    vst1q_u32(h.add(4), vaddq_u32(efgh, h4));
}

#[cfg(target_arch = "aarch64")]
unsafe fn sha256_block_hw(h: *mut u32, p: *const u8) {
    sha256_block_hw_intrinsic(h, p);
}

#[cfg(not(target_arch = "aarch64"))]
unsafe fn sha256_block_hw(h: *mut u32, p: *const u8) {
    let mut a = [0u32; 8];
    let mut i = 0;
    while i < 8 { a[i] = *h.add(i); i += 1; }
    sha256_block_c(&mut a, p);
    let mut i = 0;
    while i < 8 { *h.add(i) = a[i]; i += 1; }
}

unsafe fn sha256_blocks(h: &mut [u32; 8], data: *const u8, n: u32, hw: bool) {
    let mut p = data;
    let mut k = n;
    while k > 0 {
        if hw { sha256_block_hw(h.as_mut_ptr(), p) } else { sha256_block_c(h, p) }
        p = p.add(64);
        k -= 1;
    }
}

unsafe fn sha256_core(h: &mut [u32; 8], data: *const u8, len: u32, hw: bool) {
    let off = (len / 64) * 64;
    let rem = len - off;
    sha256_blocks(h, data, len / 64, hw);
    let mut tail = [0u8; 128];
    let mut i = 0u32;
    while i < rem { tail[i as usize] = *data.add((off + i) as usize); i += 1; }
    tail[rem as usize] = 0x80;
    let padzero = if rem < 56 { 55 - rem } else { 119 - rem };
    let mut j = 0u32;
    while j < padzero { tail[(rem + 1 + j) as usize] = 0; j += 1; }
    let bits = (len as u64) * 8;
    put_be64(tail.as_mut_ptr().add((rem + 1 + padzero) as usize), bits);
    let taillen = rem + 1 + padzero + 8;
    sha256_blocks(h, tail.as_ptr(), taillen / 64, hw);
}

static SHA2_STATE: AtomicI32 = AtomicI32::new(-1);

#[cfg(target_arch = "aarch64")]
unsafe fn sha256_hw_selftest() -> bool {
    let abc: [u8; 3] = [b'a', b'b', b'c'];
    let mut pat = [0u8; 200];
    let mut i = 0usize;
    while i < pat.len() { pat[i] = (i * 37 + 11) as u8; i += 1; }
    let mut t = 0;
    while t < 2 {
        let (msg, mlen) = if t == 0 { (abc.as_ptr(), 3u32) } else { (pat.as_ptr(), pat.len() as u32) };
        let mut a = IV; let mut b = IV;
        sha256_core(&mut a, msg, mlen, false);
        sha256_core(&mut b, msg, mlen, true);
        let mut j = 0;
        while j < 8 { if a[j] != b[j] { return false; } j += 1; }
        t += 1;
    }
    true
}

fn sha2_usable() -> bool {
    let mut st = SHA2_STATE.load(Ordering::Acquire);
    if st >= 0 { return st != 0; }
    if st == -2 {
        loop {
            st = SHA2_STATE.load(Ordering::Acquire);
            if st != -2 { break; }
            core::hint::spin_loop();
        }
        return st != 0;
    }
    if SHA2_STATE.compare_exchange(-1, -2, Ordering::AcqRel, Ordering::Acquire).is_ok() {
        #[allow(unused_mut)]
        let mut has = false;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            let isar: u64;
            core::arch::asm!("mrs {0}, id_aa64isar0_el1", out(reg) isar);
            has = ((isar >> 4) & 0xF) >= 1;
            if has { has = sha256_hw_selftest(); }
        }
        SHA2_STATE.store(if has { 1 } else { 0 }, Ordering::Release);
        return has;
    }
    loop {
        st = SHA2_STATE.load(Ordering::Acquire);
        if st != -2 { break; }
        core::hint::spin_loop();
    }
    st != 0
}

#[no_mangle]
pub extern "C" fn sha256_hw_enabled() -> c_int {
    if sha2_usable() { 1 } else { 0 }
}

#[no_mangle]
pub unsafe extern "C" fn sha256(data: *const u8, len: u32, out: *mut u8) {
    if out.is_null() { return; }
    if data.is_null() && len > 0 { return; }
    let mut h = IV;
    sha256_core(&mut h, data, len, sha2_usable());
    let mut i = 0usize;
    while i < 32 {
        *out.add(i) = (h[i >> 2] >> (24 - 8 * (i & 3))) as u8;
        i += 1;
    }
}

unsafe fn str_len(s: *const c_char) -> u32 {
    if s.is_null() { return 0; }
    let mut n = 0u32;
    while *s.add(n as usize) != 0 { n += 1; }
    n
}

#[no_mangle]
pub unsafe extern "C" fn sha256_iter(salt: *const u8, saltlen: u32, pw: *const c_char,
                                      iter: u32, out: *mut u8) {
    if out.is_null() { return; }
    let mut buf = [0u8; 160];
    let mut plen = str_len(pw);
    let mut slen = saltlen;
    if slen > 64 { slen = 64; }
    if plen > 64 { plen = 64; }
    let mut i = 0u32;
    if !salt.is_null() { while i < slen { buf[i as usize] = *salt.add(i as usize); i += 1; } }
    i = 0;
    if !pw.is_null() { while i < plen { buf[(slen + i) as usize] = *pw.add(i as usize) as u8; i += 1; } }
    sha256(buf.as_ptr(), slen + plen, out);

    let iter = if iter < 1 { 1 } else { iter };
    let hw = sha2_usable();
    if 32 + slen <= 55 {
        let mut blk = [0u8; 64];
        let mut i = 0u32;
        if !salt.is_null() { while i < slen { blk[(32 + i) as usize] = *salt.add(i as usize); i += 1; } }
        blk[(32 + slen) as usize] = 0x80;
        put_be64(blk.as_mut_ptr().add(56), ((32 + slen) as u64) * 8);
        let mut k = 1u32;
        while k < iter {
            let mut j = 0usize;
            while j < 32 { blk[j] = *out.add(j); j += 1; }
            let mut h = IV;
            if hw { sha256_block_hw(h.as_mut_ptr(), blk.as_ptr()) }
            else { sha256_block_c(&mut h, blk.as_ptr()) }
            let mut j = 0usize;
            while j < 32 { *out.add(j) = (h[j >> 2] >> (24 - 8 * (j & 3))) as u8; j += 1; }
            k += 1;
        }
        return;
    }
    let mut k = 1u32;
    while k < iter {
        let mut j = 0u32;
        while j < 32 { buf[j as usize] = *out.add(j as usize); j += 1; }
        j = 0;
        if !salt.is_null() { while j < slen { buf[(32 + j) as usize] = *salt.add(j as usize); j += 1; } }
        sha256(buf.as_ptr(), 32 + slen, out);
        k += 1;
    }
}

#[no_mangle]
pub unsafe extern "C" fn to_hex(input: *const u8, n: u32, out: *mut c_char) {
    const HD: &[u8; 16] = b"0123456789abcdef";
    if out.is_null() { return; }
    let mut i = 0u32;
    while i < n {
        let b = if input.is_null() { 0 } else { *input.add(i as usize) };
        *out.add((i * 2) as usize) = HD[(b >> 4) as usize] as c_char;
        *out.add((i * 2 + 1) as usize) = HD[(b & 15) as usize] as c_char;
        i += 1;
    }
    *out.add((n * 2) as usize) = 0;
}

#[no_mangle]
pub unsafe extern "C" fn ct_memeq(a: *const c_void, b: *const c_void, n: u32) -> c_int {
    if n == 0 { return 1; }
    if a.is_null() || b.is_null() { return 0; }
    let x = a as *const u8;
    let y = b as *const u8;
    let mut diff: u32 = 0;
    let mut i = 0u32;
    while i < n {
        let xb = core::ptr::read_volatile(x.add(i as usize));
        let yb = core::ptr::read_volatile(y.add(i as usize));
        diff |= (xb ^ yb) as u32;
        i += 1;
    }
    core::hint::black_box(diff);
    if diff == 0 { 1 } else { 0 }
}

/* ============================================================================
 * rust/smb_crypto.rs —— SMB / NTLM 所需密码原语（纯 Rust，无外部依赖）
 *   - MD4 / MD5 / HMAC-MD5（NTLMv2 响应密钥与证明）
 *   - SHA-256 增量 + HMAC-SHA256（SMB 2.x 签名、SP800-108 KDF）
 *   - SHA-512 增量（SMB 3.1.1 预认证完整性哈希）
 *   - AES-128 加密（仅正向）+ AES-CMAC（SMB 3.x 签名）
 *   - NTLMv2：NTOWFv2、NTProofStr、会话基密钥
 * 全部函数不分配内存、不 panic；宿主单测 test_smb_host.c 用标准测试向量校验。
 * ==========================================================================*/
#![allow(dead_code)]

use core::ffi::c_int;

/* ------------------------------ 字节序工具 ------------------------------ */
#[inline(always)]
pub(crate) fn rd32le(p: &[u8]) -> u32 {
    (p[0] as u32) | ((p[1] as u32) << 8) | ((p[2] as u32) << 16) | ((p[3] as u32) << 24)
}
#[inline(always)]
pub(crate) fn put32le(p: &mut [u8], v: u32) {
    p[0] = v as u8; p[1] = (v >> 8) as u8; p[2] = (v >> 16) as u8; p[3] = (v >> 24) as u8;
}
#[inline(always)]
pub(crate) fn rd64le(p: &[u8]) -> u64 {
    let mut v = 0u64;
    let mut i = 0;
    while i < 8 { v |= (p[i] as u64) << (8 * i); i += 1; }
    v
}
#[inline(always)]
pub(crate) fn put64le(p: &mut [u8], v: u64) {
    let mut i = 0;
    while i < 8 { p[i] = (v >> (8 * i)) as u8; i += 1; }
}
#[inline(always)]
fn ror32(x: u32, n: u32) -> u32 { (x >> n) | (x << (32 - n)) }
#[inline(always)]
fn rol32(x: u32, n: u32) -> u32 { (x << n) | (x >> (32 - n)) }
#[inline(always)]
fn ror64(x: u64, n: u32) -> u64 { (x >> n) | (x << (64 - n)) }

/* ================================ MD4 ================================== */
pub(crate) fn md4(data: &[u8]) -> [u8; 16] {
    let mut a: u32 = 0x67452301;
    let mut b: u32 = 0xefcdab89;
    let mut c: u32 = 0x98badcfe;
    let mut d: u32 = 0x10325476;
    let bitlen = (data.len() as u64) * 8;
    let full = data.len() / 64;
    let rem = data.len() - full * 64;
    let tail_blocks = if rem < 56 { 1usize } else { 2usize };
    let total_blocks = full + tail_blocks;
    let mut bi = 0usize;
    while bi < total_blocks {
        let mut blk = [0u8; 64];
        if bi < full {
            let off = bi * 64;
            let mut n = 0;
            while n < 64 { blk[n] = data[off + n]; n += 1; }
        } else if bi == full {
            let mut n = 0;
            while n < rem { blk[n] = data[full * 64 + n]; n += 1; }
            blk[rem] = 0x80;
            if tail_blocks == 1 {
                let mut l = [0u8; 8];
                put64le(&mut l, bitlen);
                let mut k = 0;
                while k < 8 { blk[56 + k] = l[k]; k += 1; }
            }
        } else {
            let mut l = [0u8; 8];
            put64le(&mut l, bitlen);
            let mut k = 0;
            while k < 8 { blk[56 + k] = l[k]; k += 1; }
        }
        let mut x = [0u32; 16];
        let mut i = 0;
        while i < 16 {
            x[i] = rd32le(&blk[i * 4..i * 4 + 4]);
            i += 1;
        }
        let (aa, bb, cc, dd) = (a, b, c, d);
        macro_rules! r1 { ($a:ident,$b:ident,$c:ident,$d:ident,$k:expr,$s:expr) => {
            $a = rol32($a.wrapping_add(($b & $c) | ((!$b) & $d)).wrapping_add(x[$k]), $s);
        } }
        r1!(a,b,c,d,0,3);  r1!(d,a,b,c,1,7);  r1!(c,d,a,b,2,11); r1!(b,c,d,a,3,19);
        r1!(a,b,c,d,4,3);  r1!(d,a,b,c,5,7);  r1!(c,d,a,b,6,11); r1!(b,c,d,a,7,19);
        r1!(a,b,c,d,8,3);  r1!(d,a,b,c,9,7);  r1!(c,d,a,b,10,11); r1!(b,c,d,a,11,19);
        r1!(a,b,c,d,12,3); r1!(d,a,b,c,13,7); r1!(c,d,a,b,14,11); r1!(b,c,d,a,15,19);
        macro_rules! r2 { ($a:ident,$b:ident,$c:ident,$d:ident,$k:expr,$s:expr) => {
            $a = rol32($a.wrapping_add(($b & $c) | ($b & $d) | ($c & $d)).wrapping_add(x[$k]).wrapping_add(0x5a827999u32), $s);
        } }
        r2!(a,b,c,d,0,3);  r2!(d,a,b,c,4,5);  r2!(c,d,a,b,8,9);  r2!(b,c,d,a,12,13);
        r2!(a,b,c,d,1,3);  r2!(d,a,b,c,5,5);  r2!(c,d,a,b,9,9);  r2!(b,c,d,a,13,13);
        r2!(a,b,c,d,2,3);  r2!(d,a,b,c,6,5);  r2!(c,d,a,b,10,9); r2!(b,c,d,a,14,13);
        r2!(a,b,c,d,3,3);  r2!(d,a,b,c,7,5);  r2!(c,d,a,b,11,9); r2!(b,c,d,a,15,13);
        macro_rules! r3 { ($a:ident,$b:ident,$c:ident,$d:ident,$k:expr,$s:expr) => {
            $a = rol32($a.wrapping_add(($b ^ $c ^ $d)).wrapping_add(x[$k]).wrapping_add(0x6ed9eba1u32), $s);
        } }
        r3!(a,b,c,d,0,3);  r3!(d,a,b,c,8,9);  r3!(c,d,a,b,4,11);  r3!(b,c,d,a,12,15);
        r3!(a,b,c,d,2,3);  r3!(d,a,b,c,10,9); r3!(c,d,a,b,6,11);  r3!(b,c,d,a,14,15);
        r3!(a,b,c,d,1,3);  r3!(d,a,b,c,9,9);  r3!(c,d,a,b,5,11);  r3!(b,c,d,a,13,15);
        r3!(a,b,c,d,3,3);  r3!(d,a,b,c,11,9); r3!(c,d,a,b,7,11);  r3!(b,c,d,a,15,15);
        a = a.wrapping_add(aa); b = b.wrapping_add(bb);
        c = c.wrapping_add(cc); d = d.wrapping_add(dd);
        bi += 1;
    }
    let mut out = [0u8; 16];
    put32le(&mut out[0..4], a);
    put32le(&mut out[4..8], b);
    put32le(&mut out[8..12], c);
    put32le(&mut out[12..16], d);
    out
}

/* ================================ MD5 ================================== */
const MD5_K: [u32; 64] = [
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
    0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
    0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
    0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
    0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
    0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
    0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
    0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
    0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
];
const MD5_S: [u32; 64] = [
    7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
    5,9,14,20, 5,9,14,20, 5,9,14,20, 5,9,14,20,
    4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
    6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21,
];

fn md5_block(h: &mut [u32; 4], blk: &[u8]) {
    let mut m = [0u32; 16];
    let mut i = 0;
    while i < 16 { m[i] = rd32le(&blk[i * 4..i * 4 + 4]); i += 1; }
    let mut a = h[0]; let mut b = h[1]; let mut c = h[2]; let mut d = h[3];
    let mut i = 0usize;
    while i < 64 {
        let (f, g) = if i < 16 {
            ((b & c) | ((!b) & d), i)
        } else if i < 32 {
            ((d & b) | ((!d) & c), (5 * i + 1) % 16)
        } else if i < 48 {
            (b ^ c ^ d, (3 * i + 5) % 16)
        } else {
            (c ^ (b | (!d)), (7 * i) % 16)
        };
        let tmp = d;
        d = c; c = b;
        let v = a.wrapping_add(f).wrapping_add(MD5_K[i]).wrapping_add(m[g]);
        b = b.wrapping_add(rol32(v, MD5_S[i]));
        a = tmp;
        i += 1;
    }
    h[0] = h[0].wrapping_add(a); h[1] = h[1].wrapping_add(b);
    h[2] = h[2].wrapping_add(c); h[3] = h[3].wrapping_add(d);
}

pub(crate) fn md5(data: &[u8]) -> [u8; 16] {
    let mut h: [u32; 4] = [0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476];
    let full = data.len() / 64;
    let mut i = 0;
    while i < full {
        md5_block(&mut h, &data[i * 64..i * 64 + 64]);
        i += 1;
    }
    let rem = data.len() - full * 64;
    let mut tail = [0u8; 128];
    let mut k = 0;
    while k < rem { tail[k] = data[full * 64 + k]; k += 1; }
    tail[rem] = 0x80;
    let total = if rem < 56 { 64 } else { 128 };
    let bitlen = (data.len() as u64) * 8;
    put64le(&mut tail[total - 8..total], bitlen);
    md5_block(&mut h, &tail[0..64]);
    if total == 128 { md5_block(&mut h, &tail[64..128]); }
    let mut out = [0u8; 16];
    put32le(&mut out[0..4], h[0]); put32le(&mut out[4..8], h[1]);
    put32le(&mut out[8..12], h[2]); put32le(&mut out[12..16], h[3]);
    out
}

/* ============================ SHA-256 增量 ============================= */
const SHA256_K: [u32; 64] = [
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2,
];
const SHA256_IV: [u32; 8] = [
    0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
    0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19,
];

#[derive(Clone, Copy)]
pub(crate) struct Sha256 {
    h: [u32; 8],
    buf: [u8; 64],
    n: usize,
    total: u64,
}
impl Sha256 {
    pub(crate) fn new() -> Self {
        Sha256 { h: SHA256_IV, buf: [0; 64], n: 0, total: 0 }
    }
    fn block(&mut self, blk: &[u8]) {
        let mut w = [0u32; 64];
        let mut i = 0;
        while i < 16 {
            w[i] = ((blk[i*4] as u32) << 24) | ((blk[i*4+1] as u32) << 16)
                 | ((blk[i*4+2] as u32) << 8) | (blk[i*4+3] as u32);
            i += 1;
        }
        while i < 64 {
            let s0 = ror32(w[i-15], 7) ^ ror32(w[i-15], 18) ^ (w[i-15] >> 3);
            let s1 = ror32(w[i-2], 17) ^ ror32(w[i-2], 19) ^ (w[i-2] >> 10);
            w[i] = w[i-16].wrapping_add(s0).wrapping_add(w[i-7]).wrapping_add(s1);
            i += 1;
        }
        let mut a = self.h[0]; let mut b = self.h[1]; let mut c = self.h[2]; let mut d = self.h[3];
        let mut e = self.h[4]; let mut f = self.h[5]; let mut g = self.h[6]; let mut hh = self.h[7];
        i = 0;
        while i < 64 {
            let s1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh.wrapping_add(s1).wrapping_add(ch).wrapping_add(SHA256_K[i]).wrapping_add(w[i]);
            let s0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g; g = f; f = e; e = d.wrapping_add(t1);
            d = c; c = b; b = a; a = t1.wrapping_add(t2);
            i += 1;
        }
        self.h[0] = self.h[0].wrapping_add(a); self.h[1] = self.h[1].wrapping_add(b);
        self.h[2] = self.h[2].wrapping_add(c); self.h[3] = self.h[3].wrapping_add(d);
        self.h[4] = self.h[4].wrapping_add(e); self.h[5] = self.h[5].wrapping_add(f);
        self.h[6] = self.h[6].wrapping_add(g); self.h[7] = self.h[7].wrapping_add(hh);
    }
    pub(crate) fn update(&mut self, data: &[u8]) {
        let mut off = 0usize;
        self.total = self.total.wrapping_add(data.len() as u64);
        while off < data.len() {
            let take = {
                let space = 64 - self.n;
                let left = data.len() - off;
                if left < space { left } else { space }
            };
            let mut k = 0;
            while k < take { self.buf[self.n + k] = data[off + k]; k += 1; }
            self.n += take;
            off += take;
            if self.n == 64 {
                let blk = self.buf;
                self.block(&blk);
                self.n = 0;
            }
        }
    }
    pub(crate) fn finish(mut self) -> [u8; 32] {
        let bitlen = self.total.wrapping_mul(8);
        self.buf[self.n] = 0x80;
        self.n += 1;
        if self.n > 56 {
            while self.n < 64 { self.buf[self.n] = 0; self.n += 1; }
            let blk = self.buf;
            self.block(&blk);
            self.n = 0;
        }
        while self.n < 56 { self.buf[self.n] = 0; self.n += 1; }
        let mut k = 0;
        while k < 8 {
            self.buf[56 + k] = (bitlen >> (56 - 8 * k)) as u8;
            k += 1;
        }
        let blk = self.buf;
        self.block(&blk);
        let mut out = [0u8; 32];
        let mut i = 0;
        while i < 8 {
            out[i*4] = (self.h[i] >> 24) as u8;
            out[i*4+1] = (self.h[i] >> 16) as u8;
            out[i*4+2] = (self.h[i] >> 8) as u8;
            out[i*4+3] = self.h[i] as u8;
            i += 1;
        }
        out
    }
}

pub(crate) fn hmac_sha256(key: &[u8], data: &[u8]) -> [u8; 32] {
    let mut k = [0u8; 64];
    if key.len() > 64 {
        let h = {
            let mut s = Sha256::new();
            s.update(key);
            s.finish()
        };
        let mut i = 0;
        while i < 32 { k[i] = h[i]; i += 1; }
    } else {
        let mut i = 0;
        while i < key.len() { k[i] = key[i]; i += 1; }
    }
    let mut ipad = [0x36u8; 64];
    let mut opad = [0x5cu8; 64];
    let mut i = 0;
    while i < 64 {
        ipad[i] ^= k[i];
        opad[i] ^= k[i];
        i += 1;
    }
    let mut s = Sha256::new();
    s.update(&ipad);
    s.update(data);
    let inner = s.finish();
    let mut s2 = Sha256::new();
    s2.update(&opad);
    s2.update(&inner);
    s2.finish()
}

pub(crate) fn hmac_md5(key: &[u8], data: &[u8]) -> [u8; 16] {
    let mut k = [0u8; 64];
    if key.len() > 64 {
        let h = md5(key);
        let mut i = 0;
        while i < 16 { k[i] = h[i]; i += 1; }
    } else {
        let mut i = 0;
        while i < key.len() { k[i] = key[i]; i += 1; }
    }
    let mut ipad = [0x36u8; 64];
    let mut opad = [0x5cu8; 64];
    let mut i = 0;
    while i < 64 {
        ipad[i] ^= k[i];
        opad[i] ^= k[i];
        i += 1;
    }
    /* 拼接后一次性 MD5：内层 64+data，外层 64+16（数据量有限，最大 ~1KB） */
    let mut buf = [0u8; 1200];
    if data.len() + 64 <= buf.len() {
        let mut j = 0;
        while j < 64 { buf[j] = ipad[j]; j += 1; }
        let mut k2 = 0;
        while k2 < data.len() { buf[64 + k2] = data[k2]; k2 += 1; }
        let inner = md5(&buf[0..64 + data.len()]);
        let mut j = 0;
        while j < 64 { buf[j] = opad[j]; j += 1; }
        let mut k2 = 0;
        while k2 < 16 { buf[64 + k2] = inner[k2]; k2 += 1; }
        md5(&buf[0..80])
    } else {
        /* 超长输入（本模块内不会出现）：分块不可行时退化为构造 64+len 太占栈，
           由调用方保证长度；这里做上限保护返回零值。 */
        [0u8; 16]
    }
}

/* ============================ SHA-512 增量 ============================= */
const SHA512_IV: [u64; 8] = [
    0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
    0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179,
];
const SHA512_K: [u64; 80] = [
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc,
    0x3956c25bf348b538, 0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118,
    0xd807aa98a3030242, 0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
    0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235, 0xc19bf174cf692694,
    0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
    0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4,
    0xc6e00bf33da88fc2, 0xd5a79147930aa725, 0x06ca6351e003826f, 0x142929670a0e6e70,
    0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
    0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30,
    0xd192e819d6ef5218, 0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
    0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8,
    0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3,
    0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b,
    0xca273eceea26619c, 0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178,
    0x06f067aa72176fba, 0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
    0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc, 0x431d67c49c100d4c,
    0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
];

#[derive(Clone, Copy)]
pub(crate) struct Sha512 {
    h: [u64; 8],
    buf: [u8; 128],
    n: usize,
    total: u64,
}
impl Sha512 {
    pub(crate) const fn new() -> Self {
        Sha512 { h: SHA512_IV, buf: [0; 128], n: 0, total: 0 }
    }
    fn block(&mut self, blk: &[u8]) {
        let mut w = [0u64; 80];
        let mut i = 0;
        while i < 16 {
            let mut v = 0u64;
            let mut k = 0;
            while k < 8 { v = (v << 8) | (blk[i*8 + k] as u64); k += 1; }
            w[i] = v;
            i += 1;
        }
        while i < 80 {
            let s0 = ror64(w[i-15], 1) ^ ror64(w[i-15], 8) ^ (w[i-15] >> 7);
            let s1 = ror64(w[i-2], 19) ^ ror64(w[i-2], 61) ^ (w[i-2] >> 6);
            w[i] = w[i-16].wrapping_add(s0).wrapping_add(w[i-7]).wrapping_add(s1);
            i += 1;
        }
        let mut a = self.h[0]; let mut b = self.h[1]; let mut c = self.h[2]; let mut d = self.h[3];
        let mut e = self.h[4]; let mut f = self.h[5]; let mut g = self.h[6]; let mut hh = self.h[7];
        i = 0;
        while i < 80 {
            let s1 = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh.wrapping_add(s1).wrapping_add(ch).wrapping_add(SHA512_K[i]).wrapping_add(w[i]);
            let s0 = ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g; g = f; f = e; e = d.wrapping_add(t1);
            d = c; c = b; b = a; a = t1.wrapping_add(t2);
            i += 1;
        }
        self.h[0] = self.h[0].wrapping_add(a); self.h[1] = self.h[1].wrapping_add(b);
        self.h[2] = self.h[2].wrapping_add(c); self.h[3] = self.h[3].wrapping_add(d);
        self.h[4] = self.h[4].wrapping_add(e); self.h[5] = self.h[5].wrapping_add(f);
        self.h[6] = self.h[6].wrapping_add(g); self.h[7] = self.h[7].wrapping_add(hh);
    }
    pub(crate) fn update(&mut self, data: &[u8]) {
        let mut off = 0usize;
        self.total = self.total.wrapping_add(data.len() as u64);
        while off < data.len() {
            let take = {
                let space = 128 - self.n;
                let left = data.len() - off;
                if left < space { left } else { space }
            };
            let mut k = 0;
            while k < take { self.buf[self.n + k] = data[off + k]; k += 1; }
            self.n += take;
            off += take;
            if self.n == 128 {
                let blk = self.buf;
                self.block(&blk);
                self.n = 0;
            }
        }
    }
    pub(crate) fn finish(mut self) -> [u8; 64] {
        let bitlen_hi = self.total >> 61;
        let bitlen_lo = self.total << 3;
        self.buf[self.n] = 0x80;
        self.n += 1;
        if self.n > 112 {
            while self.n < 128 { self.buf[self.n] = 0; self.n += 1; }
            let blk = self.buf;
            self.block(&blk);
            self.n = 0;
        }
        while self.n < 112 { self.buf[self.n] = 0; self.n += 1; }
        let mut k = 0;
        while k < 8 {
            self.buf[112 + k] = (bitlen_hi >> (56 - 8 * k)) as u8;
            self.buf[120 + k] = (bitlen_lo >> (56 - 8 * k)) as u8;
            k += 1;
        }
        let blk = self.buf;
        self.block(&blk);
        let mut out = [0u8; 64];
        let mut i = 0;
        while i < 8 {
            let mut j = 0;
            while j < 8 {
                out[i*8 + j] = (self.h[i] >> (56 - 8 * j)) as u8;
                j += 1;
            }
            i += 1;
        }
        out
    }
}

/* ============================ AES-128 / CMAC ============================ */
const AES_SBOX: [u8; 256] = [
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
];
const AES_RCON: [u8; 10] = [0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36];

#[inline(always)]
fn xtime(x: u8) -> u8 { ((x << 1) ^ (if (x & 0x80) != 0 { 0x1b } else { 0 })) as u8 }

pub(crate) struct Aes128 {
    rk: [u8; 176],
}
impl Aes128 {
    pub(crate) fn new(key: &[u8; 16]) -> Self {
        let mut rk = [0u8; 176];
        let mut i = 0;
        while i < 16 { rk[i] = key[i]; i += 1; }
        let mut w = 4u32;
        while w < 44 {
            let mut t = [rk[(w - 1) as usize * 4], rk[(w - 1) as usize * 4 + 1],
                         rk[(w - 1) as usize * 4 + 2], rk[(w - 1) as usize * 4 + 3]];
            if w % 4 == 0 {
                let t0 = t[0];
                t[0] = AES_SBOX[t[1] as usize] ^ AES_RCON[(w / 4 - 1) as usize];
                t[1] = AES_SBOX[t[2] as usize];
                t[2] = AES_SBOX[t[3] as usize];
                t[3] = AES_SBOX[t0 as usize];
            }
            let p = (w - 4) as usize * 4;
            let q = w as usize * 4;
            let mut k = 0;
            while k < 4 {
                rk[q + k] = rk[p + k] ^ t[k];
                k += 1;
            }
            w += 1;
        }
        Aes128 { rk }
    }
    pub(crate) fn encrypt_block(&self, inp: &[u8; 16], out: &mut [u8; 16]) {
        let mut s = *inp;
        let mut i = 0;
        while i < 16 { s[i] ^= self.rk[i]; i += 1; }
        let mut round = 1;
        while round <= 10 {
            /* SubBytes */
            i = 0;
            while i < 16 { s[i] = AES_SBOX[s[i] as usize]; i += 1; }
            /* ShiftRows */
            let t1 = s[1];
            s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t1;
            let t2 = s[2]; let t6 = s[6];
            s[2] = s[10]; s[6] = s[14]; s[10] = t2; s[14] = t6;
            let t3 = s[15];
            s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t3;
            /* MixColumns (除最后一轮) */
            if round < 10 {
                let mut c = 0;
                while c < 4 {
                    let a0 = s[c * 4]; let a1 = s[c * 4 + 1];
                    let a2 = s[c * 4 + 2]; let a3 = s[c * 4 + 3];
                    let x = a0 ^ a1 ^ a2 ^ a3;
                    s[c * 4] = a0 ^ x ^ xtime(a0 ^ a1);
                    s[c * 4 + 1] = a1 ^ x ^ xtime(a1 ^ a2);
                    s[c * 4 + 2] = a2 ^ x ^ xtime(a2 ^ a3);
                    s[c * 4 + 3] = a3 ^ x ^ xtime(a3 ^ a0);
                    c += 1;
                }
            }
            /* AddRoundKey */
            let off = round * 16;
            i = 0;
            while i < 16 { s[i] ^= self.rk[off + i]; i += 1; }
            round += 1;
        }
        *out = s;
    }
}

pub(crate) fn aes_cmac(key: &[u8; 16], data: &[u8]) -> [u8; 16] {
    let aes = Aes128::new(key);
    let zero = [0u8; 16];
    let mut l = [0u8; 16];
    aes.encrypt_block(&zero, &mut l);
    /* K1 */
    let mut k1 = [0u8; 16];
    let msb = (l[0] & 0x80) != 0;
    let mut i = 0;
    while i < 16 {
        let hi = (l[i] << 1) as u8;
        let lo = if i + 1 < 16 { l[i + 1] >> 7 } else { 0 };
        k1[i] = hi | lo;
        i += 1;
    }
    if msb { k1[15] ^= 0x87; }
    /* K2 */
    let mut k2 = [0u8; 16];
    let msb2 = (k1[0] & 0x80) != 0;
    i = 0;
    while i < 16 {
        let hi = (k1[i] << 1) as u8;
        let lo = if i + 1 < 16 { k1[i + 1] >> 7 } else { 0 };
        k2[i] = hi | lo;
        i += 1;
    }
    if msb2 { k2[15] ^= 0x87; }
    let n = if data.len() == 0 { 1 } else { (data.len() + 15) / 16 };
    let complete = data.len() != 0 && data.len() % 16 == 0;
    /* 最后一个块 */
    let mut last = [0u8; 16];
    let last_off = (n - 1) * 16;
    if complete {
        let mut k = 0;
        while k < 16 { last[k] = data[last_off + k]; k += 1; }
        let mut k = 0;
        while k < 16 { last[k] ^= k1[k]; k += 1; }
    } else {
        let rem = data.len() - last_off;
        let mut k = 0;
        while k < rem { last[k] = data[last_off + k]; k += 1; }
        last[rem] = 0x80;
        let mut k = 0;
        while k < 16 { last[k] ^= k2[k]; k += 1; }
    }
    let mut x = [0u8; 16];
    let mut bi = 0usize;
    while bi + 1 < n {
        let mut blk = [0u8; 16];
        let mut k = 0;
        while k < 16 { blk[k] = data[bi * 16 + k] ^ x[k]; k += 1; }
        aes.encrypt_block(&blk, &mut x);
        bi += 1;
    }
    let mut blk = [0u8; 16];
    let mut k = 0;
    while k < 16 { blk[k] = last[k] ^ x[k]; k += 1; }
    let mut tag = [0u8; 16];
    aes.encrypt_block(&blk, &mut tag);
    tag
}

/* ====================== SP800-108 KDF / NTLMv2 ========================== */
pub(crate) fn kdf_sha256(key: &[u8], label: &[u8], context: &[u8], out: &mut [u8]) {
    let l_bits = (out.len() as u32) * 8;
    let mut produced = 0usize;
    let mut counter: u32 = 1;
    while produced < out.len() {
        /* 输入：i(BE32) || label || 0x00 || context || L(BE32)，最大长度受控 */
        let mut inp = [0u8; 512];
        let total = 4 + label.len() + 1 + context.len() + 4;
        if total > inp.len() { return; }
        put32le(&mut inp[0..4], counter.swap_bytes());
        let mut p = 4;
        let mut k = 0;
        while k < label.len() { inp[p] = label[k]; p += 1; k += 1; }
        inp[p] = 0; p += 1;
        let mut k = 0;
        while k < context.len() { inp[p] = context[k]; p += 1; k += 1; }
        let lb = l_bits.swap_bytes();
        inp[p] = (lb >> 0) as u8; inp[p + 1] = (lb >> 8) as u8;
        inp[p + 2] = (lb >> 16) as u8; inp[p + 3] = (lb >> 24) as u8;
        let h = hmac_sha256(key, &inp[0..total]);
        let take = {
            let left = out.len() - produced;
            if left < 32 { left } else { 32 }
        };
        let mut k = 0;
        while k < take { out[produced + k] = h[k]; k += 1; }
        produced += take;
        counter += 1;
    }
}

/* UTF-16LE 大写（仅 ASCII a-z，足够覆盖 NetBIOS 用户名） */
fn u16_upper(dst: &mut [u8], src: &[u8]) -> usize {
    let n = if src.len() < dst.len() { src.len() } else { dst.len() };
    let n = n & !1usize;
    let mut i = 0;
    while i < n {
        let c = src[i];
        dst[i] = if (i & 1) == 0 && c >= b'a' && c <= b'z' { c - 32 } else { c };
        i += 1;
    }
    n
}

pub(crate) fn ntowfv2(user_u16: &[u8], domain_u16: &[u8], pass_u16: &[u8]) -> [u8; 16] {
    let nthash = md4(pass_u16);
    let mut buf = [0u8; 512];
    let ulen = u16_upper(&mut buf, user_u16);
    let mut n = ulen;
    let mut k = 0;
    while k < domain_u16.len() && n < buf.len() { buf[n] = domain_u16[k]; n += 1; k += 1; }
    hmac_md5(&nthash, &buf[0..n])
}

pub(crate) fn ntlmv2_nt_response(ntlmv2_hash: &[u8; 16], server_chal: &[u8; 8],
                                 blob: &[u8]) -> ([u8; 16], [u8; 16]) {
    let mut tmp = [0u8; 1200];
    if blob.len() + 8 > tmp.len() { return ([0u8; 16], [0u8; 16]); }
    let mut i = 0;
    while i < 8 { tmp[i] = server_chal[i]; i += 1; }
    let mut k = 0;
    while k < blob.len() { tmp[8 + k] = blob[k]; k += 1; }
    let proof = hmac_md5(ntlmv2_hash, &tmp[0..8 + blob.len()]);
    let skey = hmac_md5(ntlmv2_hash, &proof);
    (proof, skey)
}

pub(crate) fn ntlmv2_lm_response(ntlmv2_hash: &[u8; 16], server_chal: &[u8; 8],
                                 client_chal: &[u8; 8]) -> [u8; 24] {
    let mut tmp = [0u8; 16];
    let mut i = 0;
    while i < 8 { tmp[i] = server_chal[i]; tmp[8 + i] = client_chal[i]; i += 1; }
    let h = hmac_md5(ntlmv2_hash, &tmp);
    let mut out = [0u8; 24];
    i = 0;
    while i < 16 { out[i] = h[i]; i += 1; }
    i = 0;
    while i < 8 { out[16 + i] = client_chal[i]; i += 1; }
    out
}

/* ============================ C ABI（测试钩子） ========================== */
#[inline]
unsafe fn sl<'a>(p: *const u8, len: u32) -> &'a [u8] {
    if p.is_null() || len == 0 { &[] } else { core::slice::from_raw_parts(p, len as usize) }
}
#[inline]
unsafe fn cp_out(dst: *mut u8, n: usize, src: &[u8]) -> c_int {
    if dst.is_null() { return -1; }
    let mut i = 0;
    while i < n && i < src.len() { *dst.add(i) = src[i]; i += 1; }
    n as c_int
}

#[no_mangle]
pub unsafe extern "C" fn smb_md4(data: *const u8, len: u32, out: *mut u8) -> c_int {
    let r = md4(sl(data, len));
    cp_out(out, 16, &r)
}
#[no_mangle]
pub unsafe extern "C" fn smb_md5(data: *const u8, len: u32, out: *mut u8) -> c_int {
    let r = md5(sl(data, len));
    cp_out(out, 16, &r)
}
#[no_mangle]
pub unsafe extern "C" fn smb_hmac_md5(key: *const u8, klen: u32, data: *const u8, dlen: u32, out: *mut u8) -> c_int {
    let r = hmac_md5(sl(key, klen), sl(data, dlen));
    cp_out(out, 16, &r)
}
#[no_mangle]
pub unsafe extern "C" fn smb_hmac_sha256(key: *const u8, klen: u32, data: *const u8, dlen: u32, out: *mut u8) -> c_int {
    let r = hmac_sha256(sl(key, klen), sl(data, dlen));
    cp_out(out, 32, &r)
}
#[no_mangle]
pub unsafe extern "C" fn smb_sha512(data: *const u8, len: u32, out: *mut u8) -> c_int {
    let mut s = Sha512::new();
    s.update(sl(data, len));
    let r = s.finish();
    cp_out(out, 64, &r)
}
#[no_mangle]
pub unsafe extern "C" fn smb_aes_cmac(key: *const u8, data: *const u8, len: u32, out: *mut u8) -> c_int {
    if key.is_null() { return -1; }
    let mut k = [0u8; 16];
    let mut i = 0;
    while i < 16 { k[i] = *key.add(i); i += 1; }
    let r = aes_cmac(&k, sl(data, len));
    cp_out(out, 16, &r)
}
#[no_mangle]
pub unsafe extern "C" fn smb_kdf(key: *const u8, klen: u32, label: *const u8, llen: u32,
                                 ctx: *const u8, clen: u32, out: *mut u8, outlen: u32) -> c_int {
    if out.is_null() || outlen == 0 || outlen > 64 { return -1; }
    let mut tmp = [0u8; 64];
    kdf_sha256(sl(key, klen), sl(label, llen), sl(ctx, clen), &mut tmp[0..outlen as usize]);
    cp_out(out, outlen as usize, &tmp[0..outlen as usize])
}
/* NTLMv2 测试向量入口：全部输入 UTF-8，输出 NTProofStr(16) + 会话基密钥(16) */
#[no_mangle]
pub unsafe extern "C" fn smb_ntlmv2_proof(
    user: *const u8, ulen: u32, domain: *const u8, dlen: u32, pass: *const u8, plen: u32,
    srv_chal: *const u8, ti: *const u8, tilen: u32, ts8: *const u8, cli_chal: *const u8,
    out_proof: *mut u8, out_skey: *mut u8) -> c_int {
    if srv_chal.is_null() || cli_chal.is_null() || ts8.is_null() || out_proof.is_null() || out_skey.is_null() { return -1; }
    let mut u16buf = [0u8; 64];
    let mut d16buf = [0u8; 128];
    let mut p16buf = [0u8; 160];
    let mut n = 0usize;
    let us = sl(user, ulen);
    let mut i = 0;
    while i < us.len() && n + 2 <= u16buf.len() { u16buf[n] = us[i]; u16buf[n+1] = 0; n += 2; i += 1; }
    let ulen16 = n;
    n = 0;
    let ds = sl(domain, dlen);
    i = 0;
    while i < ds.len() && n + 2 <= d16buf.len() { d16buf[n] = ds[i]; d16buf[n+1] = 0; n += 2; i += 1; }
    let dlen16 = n;
    n = 0;
    let ps = sl(pass, plen);
    i = 0;
    while i < ps.len() && n + 2 <= p16buf.len() { p16buf[n] = ps[i]; p16buf[n+1] = 0; n += 2; i += 1; }
    let plen16 = n;
    let hash = ntowfv2(&u16buf[0..ulen16], &d16buf[0..dlen16], &p16buf[0..plen16]);
    let tis = sl(ti, tilen);
    if tis.len() > 700 { return -2; }
    let mut blob = [0u8; 1024];
    blob[0] = 1; blob[1] = 1;
    let mut k = 0;
    while k < 8 { blob[8 + k] = *ts8.add(k); k += 1; }
    k = 0;
    while k < 8 { blob[16 + k] = *cli_chal.add(k); k += 1; }
    k = 0;
    while k < tis.len() { blob[28 + k] = tis[k]; k += 1; }
    let mut sc = [0u8; 8];
    k = 0;
    while k < 8 { sc[k] = *srv_chal.add(k); k += 1; }
    let (proof, skey) = ntlmv2_nt_response(&hash, &sc, &blob[0..28 + tis.len()]);
    cp_out(out_proof, 16, &proof);
    cp_out(out_skey, 16, &skey);
    0
}

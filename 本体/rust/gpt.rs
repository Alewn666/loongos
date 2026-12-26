/* ============================================================================
 * rust/gpt.rs —— LoongOS 通用 GPT 分区表驱动（Rust no_std 版）
 * ----------------------------------------------------------------------------
 * 与 rust/baseline/gpt.c 逐函数等价的首个内核内 Rust 模块试点。
 * 目标：UEFI Specification 2.x §5.3 GUID Partition Table
 *
 * 接入方式：
 *   - 编译为 #![no_std] staticlib（aarch64-unknown-none），由 build.sh 追加到
 *     kernel.elf 链接行；C 侧 gpt.h 的 16 个函数与 4 个 GUID 常量符号完全不变。
 *   - 只通过 blk_* / fs_mount_disk 五个 C 门面访问块设备与文件系统，不认识具体盘驱动。
 *
 * 相对 C 版的改进（不改变任何正常路径行为）：
 *   - 全部定长数组访问走切片与常量索引，越界可静态收敛，不再依赖裸指针算术；
 *   - 空指针入参（gpt_is_type / gpt_find_type）安全返回失败而非崩溃；
 *   - 零动态分配、零堆、无 panic 路径（panic_handler 停机）。
 *
 * 内存账：1 个 512B 扇区缓冲 + 1 份 80B 头摘要 + 4B 就绪标志，与 C 版同量级。
 * ==========================================================================*/
#![no_std]
#![allow(non_snake_case)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int, c_void};

/* ---------------- 与 gpt.h 严格一致的 ABI 类型 ---------------- */
const SECTOR: usize = 512;
const HEADER_SIZE: u32 = 92;
const ENTRY_SIZE: u32 = 128;
const DEFAULT_ENTRIES: u32 = 128;
const REVISION: u32 = 0x0001_0000;
const PROTECTIVE_TYPE: u8 = 0xEE;
const HDR_SIG: &[u8; 8] = b"EFI PART";

const GPT_OK: c_int = 0;
const GPT_ERR_NO_DISK: c_int = -1;
const GPT_ERR_IO: c_int = -2;
const GPT_ERR_HEADER: c_int = -3;
const GPT_ERR_CRC: c_int = -4;

#[repr(C)]
pub struct GptPart {
    pub type_: [u8; 16],
    pub guid: [u8; 16],
    pub first_lba: u64,
    pub last_lba: u64,
    pub attr: u64,
    pub name: [c_char; 36],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct GptInfo {
    pub revision: u32,
    pub header_size: u32,
    pub num_entries: u32,
    pub entry_size: u32,
    pub current_lba: u64,
    pub alternate_lba: u64,
    pub first_usable_lba: u64,
    pub last_usable_lba: u64,
    pub entry_lba: u64,
    pub disk_cap: u64,
    pub entries_crc: u32,
    pub recovered: c_int,
    pub protective_mbr: c_int,
    pub nparts: c_int,
}

impl GptInfo {
    const fn zero() -> Self {
        Self {
            revision: 0, header_size: 0, num_entries: 0, entry_size: 0,
            current_lba: 0, alternate_lba: 0, first_usable_lba: 0,
            last_usable_lba: 0, entry_lba: 0, disk_cap: 0,
            entries_crc: 0, recovered: 0, protective_mbr: 0, nparts: 0,
        }
    }
}

/* 常见分区类型 GUID（UEFI 原始 16 字节，前三段小端） */
#[no_mangle] pub static GPT_TYPE_ESP: [u8; 16] = [
    0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B
];
#[no_mangle] pub static GPT_TYPE_BASIC: [u8; 16] = [
    0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7
];
#[no_mangle] pub static GPT_TYPE_LINUX: [u8; 16] = [
    0xAF,0x3D,0xC6,0x0F,0x83,0x84,0x72,0x47,0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4
];
#[no_mangle] pub static GPT_TYPE_LOONGOS: [u8; 16] = [
    0x4E,0x4F,0x4F,0x4C,0x4F,0x67,0x4F,0x53,0x4C,0x4F,0x4F,0x53,0x4C,0x4F,0x4F,0x53
];

extern "C" {
    fn blk_present() -> c_int;
    fn blk_capacity_sectors() -> u64;
    fn blk_read(lba: u64, buf: *mut c_void, nsec: u32) -> c_int;
    fn blk_write(lba: u64, buf: *const c_void, nsec: u32) -> c_int;
    fn fs_mount_disk(part_lba: u64, nblocks: u32) -> c_int;
    #[cfg(not(target_os = "none"))]
    fn abort() -> !;
}

#[cfg(target_os = "none")]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop { core::hint::spin_loop(); }
}
#[cfg(not(target_os = "none"))]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    unsafe { abort() }
}
/* 宿主 staticlib 的 core 目标文件带 DW.ref.rust_eh_personality 引用；
 * panic=abort 下不会走到 unwind，这里提供空桩让系统 cc 顺利链接。 */
#[cfg(not(target_os = "none"))]
#[no_mangle]
pub extern "C" fn rust_eh_personality() {}

/* ---------------- 内部状态（.bss 极小，与 C 版同布局） ----------------
 * 内核当前只有主核访问 GPT 门面（从核不调用块设备/分区 API），与 C 版
 * 文件级 static 同一并发假设；用显式 Sync 声明表达这一不变式。 */
struct KernelCell<T>(UnsafeCell<T>);
unsafe impl<T> Sync for KernelCell<T> {}

static SEC: KernelCell<[u8; SECTOR]> = KernelCell(UnsafeCell::new([0; SECTOR]));
static ST: KernelCell<GptInfo> = KernelCell(UnsafeCell::new(GptInfo::zero()));
static READY: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));

#[inline] fn sector_mut() -> &'static mut [u8; SECTOR] { unsafe { &mut *SEC.0.get() } }
#[inline] fn info_mut() -> &'static mut GptInfo { unsafe { &mut *ST.0.get() } }
#[inline] fn ready_get() -> c_int { unsafe { *READY.0.get() } }
#[inline] fn ready_set(v: c_int) { unsafe { *READY.0.get() = v } }

/* ---------------- 小端编解码（-mstrict-align 友好） ---------------- */
#[inline] fn rd16(p: &[u8]) -> u16 { u16::from_le_bytes([p[0], p[1]]) }
#[inline] fn rd32(p: &[u8]) -> u32 { u32::from_le_bytes([p[0], p[1], p[2], p[3]]) }
#[inline] fn rd64(p: &[u8]) -> u64 { rd32(p) as u64 | ((rd32(&p[4..]) as u64) << 32) }
#[inline] fn wr16(p: &mut [u8], v: u16) { p[..2].copy_from_slice(&v.to_le_bytes()); }
#[inline] fn wr32(p: &mut [u8], v: u32) { p[..4].copy_from_slice(&v.to_le_bytes()); }
#[inline] fn wr64(p: &mut [u8], v: u64) {
    wr32(p, v as u32);
    wr32(&mut p[4..], (v >> 32) as u32);
}

/* ---------------- CRC32 (IEEE 802.3, poly 0xEDB88320) ---------------- */
const fn make_crc_tab() -> [u32; 256] {
    let mut tab = [0u32; 256];
    let mut i = 0usize;
    while i < 256 {
        let mut c = i as u32;
        let mut j = 0usize;
        while j < 8 {
            c = if (c & 1) != 0 { 0xEDB8_8320 ^ (c >> 1) } else { c >> 1 };
            j += 1;
        }
        tab[i] = c;
        i += 1;
    }
    tab
}
static CRC_TAB: [u32; 256] = make_crc_tab();

#[inline] fn crc_step(crc: u32, byte: u8) -> u32 {
    CRC_TAB[((crc ^ byte as u32) & 0xFF) as usize] ^ (crc >> 8)
}

#[no_mangle]
pub extern "C" fn gpt_crc32(buf: *const c_void, len: u32) -> u32 {
    if buf.is_null() { return 0; }
    let p = unsafe { core::slice::from_raw_parts(buf as *const u8, len as usize) };
    let mut crc = 0xFFFF_FFFFu32;
    for &b in p { crc = crc_step(crc, b); }
    crc ^ 0xFFFF_FFFFu32
}

fn crc_range_buf(p: &[u8], zero_off: Option<core::ops::Range<usize>>, limit: usize) -> u32 {
    let mut crc = 0xFFFF_FFFFu32;
    let n = limit.min(p.len());
    for i in 0..n {
        let b = match &zero_off {
            Some(r) if r.contains(&i) => 0,
            _ => p[i],
        };
        crc = crc_step(crc, b);
    }
    crc ^ 0xFFFF_FFFFu32
}

/* 逐扇区流式 CRC，避免缓存整个分区数组 */
fn crc_lba_range(lba: u64, nsec: u32, out: &mut u32) -> c_int {
    let mut crc = 0xFFFF_FFFFu32;
    for i in 0..nsec {
        let sec = sector_mut();
        if unsafe { blk_read(lba + i as u64, sec.as_mut_ptr() as *mut c_void, 1) } != 0 {
            return -1;
        }
        for &b in sec.iter() { crc = crc_step(crc, b); }
    }
    *out = crc ^ 0xFFFF_FFFFu32;
    0
}

fn is_zero(p: &[u8]) -> bool { p.iter().all(|&b| b == 0) }
fn tolower(c: u8) -> u8 { if (b'A'..=b'Z').contains(&c) { c + 32 } else { c } }
fn strieq(a: &[u8], b: &[u8]) -> bool {
    let n = a.len().min(b.len());
    for i in 0..n { if tolower(a[i]) != tolower(b[i]) { return false; } }
    a.len() == b.len()
}

/* 从 512B 扇区解析 GPT 头，做全部静态合法性检查 */
fn parse_header(b: &[u8; SECTOR], cap: u64, is_backup: bool, o: &mut GptInfo) -> c_int {
    if cap < 2 { return -1; }
    if &b[..8] != HDR_SIG { return -1; }
    let rev = rd32(&b[8..]);
    let hsz = rd32(&b[12..]);
    if rev != REVISION && (rev >> 16) > 2 { return -1; }
    if hsz < HEADER_SIZE || hsz > SECTOR as u32 { return -1; }
    let want_lba = if is_backup { cap - 1 } else { 1 };
    let alt_lba = if is_backup { 1 } else { cap - 1 };
    if rd64(&b[24..]) != want_lba { return -1; }
    if rd64(&b[32..]) != alt_lba { return -1; }

    let crc_stored = rd32(&b[16..]);
    if crc_range_buf(b, Some(16..20), hsz as usize) != crc_stored { return -2; }

    let first = rd64(&b[40..]);
    let last = rd64(&b[48..]);
    let elba = rd64(&b[72..]);
    let nent = rd32(&b[80..]);
    let esz = rd32(&b[84..]);
    if first < 2 || last < first || last > cap - 1 { return -1; }
    if esz != ENTRY_SIZE || nent == 0 || nent > 4096 { return -1; }
    let array_sec = ((nent as u64) * (esz as u64)) / SECTOR as u64;
    if ((nent as u64) * (esz as u64)) % SECTOR as u64 != 0 { return -1; }
    if elba < 2 || elba + array_sec > cap - 1 { return -1; }
    if !is_backup && elba + array_sec > first { return -1; }
    if is_backup && elba <= last { return -1; }

    *o = GptInfo {
        revision: rev,
        header_size: hsz,
        num_entries: nent,
        entry_size: esz,
        current_lba: want_lba,
        alternate_lba: alt_lba,
        first_usable_lba: first,
        last_usable_lba: last,
        entry_lba: elba,
        disk_cap: cap,
        entries_crc: rd32(&b[88..]),
        recovered: 0,
        protective_mbr: 0,
        nparts: 0,
    };
    0
}

fn count_entries(info: &GptInfo) -> c_int {
    let per_sec = (SECTOR as u32) / info.entry_size;
    let nsec = (info.num_entries + per_sec - 1) / per_sec;
    let mut n: c_int = 0;
    for s in 0..nsec {
        let sec = sector_mut();
        if unsafe { blk_read(info.entry_lba + s as u64, sec.as_mut_ptr() as *mut c_void, 1) } != 0 {
            return -1;
        }
        for k in 0..per_sec {
            let e = &sec[(k * info.entry_size) as usize..];
            let idx = s * per_sec + k;
            if idx >= info.num_entries { break; }
            let first = rd64(&e[32..]);
            let last = rd64(&e[40..]);
            if is_zero(&e[..16]) { continue; }
            if first < info.first_usable_lba || last > info.last_usable_lba || first > last {
                continue;
            }
            n += 1;
        }
    }
    n
}

#[no_mangle]
pub extern "C" fn gpt_probe() -> c_int {
    ready_set(0);
    *info_mut() = GptInfo::zero();
    if unsafe { blk_present() } == 0 { return GPT_ERR_NO_DISK; }
    let cap = unsafe { blk_capacity_sectors() };
    if cap < 34 + 2 { return GPT_ERR_NO_DISK; }

    /* 1) LBA0 保护性 MBR（诊断信息，不强制） */
    {
        let sec = sector_mut();
        if unsafe { blk_read(0, sec.as_mut_ptr() as *mut c_void, 1) } == 0 {
            if sec[510] == 0x55 && sec[511] == 0xAA && sec[446 + 4] == PROTECTIVE_TYPE {
                info_mut().protective_mbr = 1;
            }
        }
    }

    /* 2) 主 GPT 头 LBA1 + 主分区数组 */
    let pmbr = info_mut().protective_mbr;
    let mut hdr_rc = GPT_ERR_HEADER;
    let mut crc_rc = GPT_ERR_CRC;
    let mut sig_seen = 0;
    {
        let sec = sector_mut();
        if unsafe { blk_read(1, sec.as_mut_ptr() as *mut c_void, 1) } == 0 {
            if &sec[..8] == HDR_SIG { sig_seen = 1; }
            let mut h = GptInfo::zero();
            let r = parse_header(sec, cap, false, &mut h);
            if r == 0 {
                let nsec = ((h.num_entries as u64) * (h.entry_size as u64)) / SECTOR as u64;
                let mut crc = 0u32;
                let cr = crc_lba_range(h.entry_lba, nsec as u32, &mut crc);
                if cr == 0 && crc == h.entries_crc {
                    h.recovered = 0;
                    h.protective_mbr = pmbr;
                    unsafe { *ST.0.get() = h; }
                    ready_set(1);
                    info_mut().nparts = count_entries(info_mut());
                    return GPT_OK;
                }
                if cr != 0 { hdr_rc = GPT_ERR_IO; }
                crc_rc = GPT_ERR_CRC;
            } else if r == -2 {
                hdr_rc = GPT_ERR_CRC;
            }
        } else {
            hdr_rc = GPT_ERR_IO;
        }
    }

    /* 3) 主表损坏 → 尝试末扇区备份头 + 备份分区数组 */
    {
        let sec = sector_mut();
        if unsafe { blk_read(cap - 1, sec.as_mut_ptr() as *mut c_void, 1) } == 0 {
            if &sec[..8] == HDR_SIG { sig_seen = 1; }
            let mut h = GptInfo::zero();
            let r = parse_header(sec, cap, true, &mut h);
            if r == 0 {
                let nsec = ((h.num_entries as u64) * (h.entry_size as u64)) / SECTOR as u64;
                let mut crc = 0u32;
                if crc_lba_range(h.entry_lba, nsec as u32, &mut crc) == 0 && crc == h.entries_crc {
                    h.recovered = 1;
                    h.protective_mbr = pmbr;
                    unsafe { *ST.0.get() = h; }
                    ready_set(1);
                    info_mut().nparts = count_entries(info_mut());
                    return GPT_OK;
                }
            }
        }
    }
    if hdr_rc == GPT_ERR_IO { return GPT_ERR_IO; }
    if sig_seen == 0 { return GPT_ERR_NO_DISK; }
    crc_rc
}

#[no_mangle] pub extern "C" fn gpt_valid() -> c_int { ready_get() }
#[no_mangle] pub extern "C" fn gpt_info_get() -> *const GptInfo {
    if ready_get() != 0 { unsafe { &*ST.0.get() } } else { core::ptr::null() }
}
#[no_mangle] pub extern "C" fn gpt_count() -> c_int {
    if ready_get() != 0 { info_mut().nparts } else { 0 }
}

/* UTF-16LE 名称解码为 ASCII（不可打印字符统一 '?'） */
fn decode_name(raw: &[u8], out: &mut [c_char; 36]) {
    let mut n = 0usize;
    for i in 0..36 {
        let c = rd16(&raw[i * 2..]);
        if c == 0 { break; }
        out[n] = if (0x20..=0x7E).contains(&c) { c as c_char } else { b'?' as c_char };
        n += 1;
    }
    while n > 0 && out[n - 1] == b' ' as c_char { n -= 1; }
    out[n] = 0;
}

#[no_mangle]
pub extern "C" fn gpt_part(idx: c_int, out: *mut GptPart) -> c_int {
    if out.is_null() || ready_get() == 0 || idx < 0 || (idx as u32) >= info_mut().num_entries {
        return -1;
    }
    let entry_size = info_mut().entry_size;
    let per_sec = (SECTOR as u32) / entry_size;
    let lba = info_mut().entry_lba + ((idx as u32) / per_sec) as u64;
    let sec = sector_mut();
    if unsafe { blk_read(lba, sec.as_mut_ptr() as *mut c_void, 1) } != 0 { return -2; }
    let e = &sec[(((idx as u32) % per_sec) * entry_size) as usize..];
    let p = unsafe { &mut *out };
    for k in 0..36 { p.name[k] = 0; }
    p.type_.copy_from_slice(&e[..16]);
    p.guid.copy_from_slice(&e[16..32]);
    p.first_lba = rd64(&e[32..]);
    p.last_lba = rd64(&e[40..]);
    p.attr = rd64(&e[48..]);
    decode_name(&e[56..], &mut p.name);
    0
}

unsafe fn is_type(p: *const GptPart, guid: *const u8) -> c_int {
    if p.is_null() || guid.is_null() { return 0; }
    let g = core::slice::from_raw_parts(guid, 16);
    ((*p).type_ == g && !is_zero(g)) as c_int
}

#[no_mangle]
pub extern "C" fn gpt_is_type(p: *const GptPart, guid: *const u8) -> c_int {
    unsafe { is_type(p, guid) }
}
#[no_mangle]
pub extern "C" fn gpt_is_esp(p: *const GptPart) -> c_int {
    unsafe { is_type(p, GPT_TYPE_ESP.as_ptr()) }
}
#[no_mangle]
pub extern "C" fn gpt_part_sectors(p: *const GptPart) -> u64 {
    if p.is_null() { return 0; }
    let part = unsafe { &*p };
    if part.last_lba >= part.first_lba { part.last_lba - part.first_lba + 1 } else { 0 }
}

#[no_mangle]
pub extern "C" fn gpt_find_type(guid: *const u8) -> c_int {
    let g = if guid.is_null() { return -1; } else { unsafe { core::slice::from_raw_parts(guid, 16) } };
    if ready_get() == 0 || is_zero(g) { return -1; }
    let n = info_mut().num_entries;
    for i in 0..n {
        let mut p = GptPart {
            type_: [0; 16], guid: [0; 16], first_lba: 0, last_lba: 0, attr: 0, name: [0; 36],
        };
        if gpt_part(i as c_int, &mut p) != 0 { return -1; }
        if unsafe { is_type(&p, g.as_ptr()) } != 0 { return i as c_int; }
    }
    -1
}

#[no_mangle]
pub extern "C" fn gpt_find_name(name: *const c_char) -> c_int {
    if ready_get() == 0 || name.is_null() { return -1; }
    let target = unsafe { core::ffi::CStr::from_ptr(name) }.to_bytes();
    if target.is_empty() { return -1; }
    let entries = info_mut().num_entries;
    for i in 0..entries {
        let mut p = GptPart {
            type_: [0; 16], guid: [0; 16], first_lba: 0, last_lba: 0, attr: 0, name: [0; 36],
        };
        if gpt_part(i as c_int, &mut p) != 0 { return -1; }
        let mut k = 0usize;
        while k < 36 && p.name[k] != 0 { k += 1; }
        let cur = unsafe { core::slice::from_raw_parts(p.name.as_ptr() as *const u8, k) };
        if strieq(cur, target) { return i as c_int; }
    }
    -1
}

#[no_mangle]
pub extern "C" fn gpt_mount(idx: c_int) -> c_int {
    let mut p = GptPart {
        type_: [0; 16], guid: [0; 16], first_lba: 0, last_lba: 0, attr: 0, name: [0; 36],
    };
    if gpt_part(idx, &mut p) != 0 { return -1; }
    let sec = gpt_part_sectors(&p);
    if sec < 8 { return -2; }
    let mut nblocks = (sec.wrapping_mul(SECTOR as u64)) / 4096;
    if nblocks > 32768 { nblocks = 32768; }
    unsafe { fs_mount_disk(p.first_lba, nblocks as u32) }
}

/* ---------------- GUID 文本转换 ---------------- */
fn hexval(c: u8) -> c_int {
    match c {
        b'0'..=b'9' => (c - b'0') as c_int,
        b'a'..=b'f' => (c - b'a' + 10) as c_int,
        b'A'..=b'F' => (c - b'A' + 10) as c_int,
        _ => -1,
    }
}

#[no_mangle]
pub extern "C" fn gpt_guid_to_str(guid: *const u8, out: *mut c_char) {
    if guid.is_null() || out.is_null() { return; }
    let g = unsafe { core::slice::from_raw_parts(guid, 16) };
    let o = unsafe { core::slice::from_raw_parts_mut(out as *mut u8, 37) };
    let mut k = 0usize;
    fn emit(g: &[u8], o: &mut [u8], k: &mut usize, r: impl Iterator<Item = usize>) {
        const H: &[u8; 16] = b"0123456789ABCDEF";
        for i in r {
            o[*k] = H[(g[i] >> 4) as usize]; *k += 1;
            o[*k] = H[(g[i] & 15) as usize]; *k += 1;
        }
    }
    emit(g, o, &mut k, (0..4).rev());   o[k] = b'-'; k += 1;
    emit(g, o, &mut k, (4..6).rev());   o[k] = b'-'; k += 1;
    emit(g, o, &mut k, (6..8).rev());   o[k] = b'-'; k += 1;
    emit(g, o, &mut k, 8..10);          o[k] = b'-'; k += 1;
    emit(g, o, &mut k, 10..16);
    o[k] = 0;
}

#[no_mangle]
pub extern "C" fn gpt_str_to_guid(s: *const c_char, out: *mut u8) {
    if out.is_null() { return; }
    let o = unsafe { core::slice::from_raw_parts_mut(out, 16) };
    o.fill(0);
    if s.is_null() { return; }
    let mut tmp = [0u8; 32];
    let mut n = 0usize;
    let mut i = 0usize;
    unsafe {
        while *s.add(i) != 0 && n < 32 {
            let c = *s.add(i) as u8;
            i += 1;
            if c == b'-' || c == b'{' || c == b'}' { continue; }
            let h = hexval(c);
            if h < 0 { o.fill(0); return; }
            tmp[n] = h as u8;
            n += 1;
        }
    }
    if n != 32 { o.fill(0); return; }
    let mut b = [0u8; 16];
    for i in 0..16 { b[i] = (tmp[2 * i] << 4) | tmp[2 * i + 1]; }
    /* 文本 → 原始字节：前 3 段反转，后 2 段保持 */
    o[0] = b[3]; o[1] = b[2]; o[2] = b[1]; o[3] = b[0];
    o[4] = b[5]; o[5] = b[4]; o[6] = b[7]; o[7] = b[6];
    o[8..16].copy_from_slice(&b[8..16]);
}

/* ---------------- 创建标准 GPT ---------------- */
fn make_guid(out: &mut [u8], seed: u64) {
    let mut x = seed ^ 0x9E37_79B9_7F4A_7C15;
    for i in 0..2 {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        wr64(&mut out[i * 8..], x);
    }
    out[6] = (out[6] & 0x0F) | 0x40;
    out[8] = (out[8] & 0x3F) | 0x80;
}

fn encode_entry(e: &mut [u8], typ: &[u8; 16], first: u64, last: u64,
                attr: u64, name: &str, guid_seed: u64) {
    e.fill(0);
    e[..16].copy_from_slice(typ);
    make_guid(&mut e[16..32], guid_seed);
    wr64(&mut e[32..], first);
    wr64(&mut e[40..], last);
    wr64(&mut e[48..], attr);
    for (i, ch) in name.bytes().take(36).enumerate() {
        wr16(&mut e[56 + i * 2..], ch as u16);
    }
}

fn fill_header(b: &mut [u8; SECTOR], cap: u64, elba: u64, nent: u32,
               entries_crc: u32, is_backup: bool) {
    b.fill(0);
    b[..8].copy_from_slice(HDR_SIG);
    wr32(&mut b[8..], REVISION);
    wr32(&mut b[12..], HEADER_SIZE);
    wr32(&mut b[16..], 0);
    wr32(&mut b[20..], 0);
    wr64(&mut b[24..], if is_backup { cap - 1 } else { 1 });
    wr64(&mut b[32..], if is_backup { 1 } else { cap - 1 });
    wr64(&mut b[40..], 2048);
    wr64(&mut b[48..], cap - 34);
    make_guid(&mut b[56..72], 0x4C4F_4F4E_4753_4F4F ^ cap);
    wr64(&mut b[72..], elba);
    wr32(&mut b[80..], nent);
    wr32(&mut b[84..], ENTRY_SIZE);
    wr32(&mut b[88..], entries_crc);
    let hcrc = crc_range_buf(b, None, HEADER_SIZE as usize);
    wr32(&mut b[16..], hcrc);
}

#[no_mangle]
pub extern "C" fn gpt_create(esp_lba: u64, esp_sec: u32, data_lba: u64, data_sec: u64) -> c_int {
    ready_set(0);
    if unsafe { blk_present() } == 0 { return GPT_ERR_NO_DISK; }
    let cap = unsafe { blk_capacity_sectors() };
    if cap < 2048 + 34 + 1 { return -1; }
    let first_usable: u64 = 2048;
    let last_usable = cap - 34;
    let nent = DEFAULT_ENTRIES;
    let per_sec = (SECTOR as u32) / ENTRY_SIZE;
    let array_sec = nent / per_sec;
    let pri_lba = 2u64;
    let bak_lba = cap - 1 - array_sec as u64;

    if esp_sec != 0 && (esp_lba < first_usable || esp_lba + esp_sec as u64 - 1 > last_usable) {
        return -2;
    }
    if data_sec != 0 && (data_lba < first_usable || data_lba + data_sec - 1 > last_usable) {
        return -2;
    }
    if esp_sec != 0 && data_sec != 0
        && !(esp_lba + esp_sec as u64 <= data_lba || data_lba + data_sec <= esp_lba) {
        return -2;
    }

    /* 1) LBA0 保护性 MBR */
    {
        let sec = sector_mut();
        sec.fill(0);
        sec[446 + 4] = PROTECTIVE_TYPE;
        let psize = (cap - 1).min(0xFFFF_FFFF);
        wr32(&mut sec[446 + 8..], 1);
        wr32(&mut sec[446 + 12..], psize as u32);
        sec[510] = 0x55;
        sec[511] = 0xAA;
        if unsafe { blk_write(0, sec.as_ptr() as *const c_void, 1) } != 0 {
            return GPT_ERR_IO;
        }
    }

    /* 2) 逐扇区生成 128 项分区数组，同时算 entries_crc，并写主/备份两份 */
    let mut crc = 0xFFFF_FFFFu32;
    for s in 0..array_sec {
        let sec = sector_mut();
        sec.fill(0);
        for k in 0..per_sec {
            let idx = s * per_sec + k;
            let e = &mut sec[(k * ENTRY_SIZE) as usize..((k + 1) * ENTRY_SIZE) as usize];
            if idx == 0 && esp_sec != 0 {
                encode_entry(e, &GPT_TYPE_ESP, esp_lba, esp_lba + esp_sec as u64 - 1,
                             0x1 | 0x4, "EFI System", 0x1000 + idx as u64);
            } else if idx == 1 && data_sec != 0 {
                encode_entry(e, &GPT_TYPE_LOONGOS, data_lba, data_lba + data_sec - 1,
                             0, "LoongOS Data", 0x2000 + idx as u64);
            }
        }
        for &b in sec.iter() { crc = crc_step(crc, b); }
        if unsafe { blk_write(pri_lba + s as u64, sec.as_ptr() as *const c_void, 1) } != 0 {
            return GPT_ERR_IO;
        }
        if unsafe { blk_write(bak_lba + s as u64, sec.as_ptr() as *const c_void, 1) } != 0 {
            return GPT_ERR_IO;
        }
    }
    crc ^= 0xFFFF_FFFF;

    /* 3) 主头 LBA1 + 备份头 LBA(cap-1) */
    {
        let sec = sector_mut();
        fill_header(sec, cap, pri_lba, nent, crc, false);
        if unsafe { blk_write(1, sec.as_ptr() as *const c_void, 1) } != 0 {
            return GPT_ERR_IO;
        }
        fill_header(sec, cap, bak_lba, nent, crc, true);
        if unsafe { blk_write(cap - 1, sec.as_ptr() as *const c_void, 1) } != 0 {
            return GPT_ERR_IO;
        }
    }
    ready_set(0);
    GPT_OK
}

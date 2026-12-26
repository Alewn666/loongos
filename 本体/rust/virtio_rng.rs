/* ============================================================================
 * rust/virtio_rng.rs —— virtio-rng 熵源驱动（对照基线 rust/baseline/virtio_rng.c）
 * 驱动层 Rust 化试点：MMIO 与屏障统一走 rust/arch.rs；4KB 对齐队列页、PCI BFS、
 * virtio 描述符环与 MMIO 地址合法性检查全部在 Rust 中实现，队列下标走切片边界检查。
 * ==========================================================================*/
#![allow(dead_code)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int, c_void};
use crate::{arch, KernelCell};

extern "C" {
    fn pci_enum();
    fn kputs(s: *const c_char);
    fn kputdec(v: u32);
}

const PCI_ECAM_BASE: u64 = 0x40_1000_0000;
const PCI_VENDOR: c_int = 0x00;
const PCI_CMD: c_int = 0x04;
const PCI_BAR0: c_int = 0x10;
const PCI_CAP_PTR: c_int = 0x34;
const PCI_CMD_MSE: u32 = 1 << 1;
const PCI_CMD_BME: u32 = 1 << 2;
const VIRTIO_VENDOR: u32 = 0x1AF4;
const VIRTIO_RNG_TRANS: u32 = 0x1005;
const VIRTIO_RNG_MODERN: u32 = 0x1044;

const VIRTIO_PCI_CAP_COMMON_CFG: u32 = 1;
const VIRTIO_PCI_CAP_NOTIFY_CFG: u32 = 2;
const VIRTIO_PCI_CAP_ISR_CFG: u32 = 3;
const VIRTIO_PCI_CAP_DEVICE_CFG: u32 = 4;

const CC_DEV_FEAT_SEL: u64 = 0x00;
const CC_DRV_FEAT_SEL: u64 = 0x08;
const CC_DRV_FEAT: u64 = 0x0c;
const CC_DEV_STATUS: u64 = 0x14;
const CC_QUEUE_SEL: u64 = 0x16;
const CC_QUEUE_SIZE: u64 = 0x18;
const CC_QUEUE_ENABLE: u64 = 0x1c;
const CC_QUEUE_NOTIFY_OFF: u64 = 0x1e;
const CC_QUEUE_DESC: u64 = 0x20;
const CC_QUEUE_DRIVER: u64 = 0x28;
const CC_QUEUE_DEVICE: u64 = 0x30;

const VST_ACK: u8 = 1;
const VST_DRIVER: u8 = 2;
const VST_DRIVER_OK: u8 = 4;
const VST_FEATURES_OK: u8 = 8;
const VST_FAILED: u8 = 0x80;

const VDESC_WRITE: u16 = 1 << 1;
const RNG_PAGE_SZ: usize = 4096;
const RNG_QDEPTH: u16 = 16;
const OFF_DESC: usize = 0;
const OFF_AVAIL: usize = 512;
const OFF_USED: usize = 1024;
const OFF_DATA: usize = 2048;
const RNG_BUF_CAP: u32 = (RNG_PAGE_SZ - OFF_DATA) as u32;

#[repr(C, align(4096))]
struct Page([u8; RNG_PAGE_SZ]);
static RNG_PAGE: KernelCell<Page> = KernelCell(UnsafeCell::new(Page([0; RNG_PAGE_SZ])));

#[repr(C)]
#[derive(Clone, Copy)]
struct RngDesc {
    addr: u64,
    len: u32,
    flags: u16,
    next: u16,
}

struct RngState {
    ok: c_int,
    common: u64,
    notify: u64,
    isr: u64,
    devcfg: u64,
    notify_mul: u32,
    notify_off: u32,
    pending: c_int,
    wait_used: u16,
}
impl RngState {
    const ZERO: Self = Self {
        ok: 0, common: 0, notify: 0, isr: 0, devcfg: 0,
        notify_mul: 0, notify_off: 0, pending: 0, wait_used: 0,
    };
}
static ST: KernelCell<RngState> = KernelCell(UnsafeCell::new(RngState::ZERO));

unsafe fn page() -> &'static mut Page { &mut *RNG_PAGE.0.get() }
unsafe fn st() -> &'static mut RngState { &mut *ST.0.get() }
unsafe fn u16_at(off: usize) -> *mut u16 { page().0.as_mut_ptr().add(off) as *mut u16 }
unsafe fn u32_at(off: usize) -> *mut u32 { page().0.as_mut_ptr().add(off) as *mut u32 }
unsafe fn u64_at(off: usize) -> *mut u64 { page().0.as_mut_ptr().add(off) as *mut u64 }

unsafe fn ecam(b: c_int, d: c_int, f: c_int, r: c_int) -> u64 {
    PCI_ECAM_BASE + ((b as u64) << 20) + ((d as u64) << 15)
        + ((f as u64) << 12) + ((r as u32 & 0xffc) as u64)
}
unsafe fn cfg_rd(b: c_int, d: c_int, f: c_int, r: c_int) -> u32 {
    arch::rd32(ecam(b, d, f, r))
}
unsafe fn cfg_wr(b: c_int, d: c_int, f: c_int, r: c_int, v: u32) {
    arch::wr32(ecam(b, d, f, r), v);
    arch::sbar();
}

fn rng_find(ob: *mut c_int, od: *mut c_int, of: *mut c_int) -> c_int {
    let mut buses: [c_int; 64] = [0; 64];
    let mut visited = [0u8; 256];
    let mut head = 0usize;
    let mut tail = 0usize;
    buses[tail] = 0; tail += 1;
    visited[0] = 1;
    while head < tail {
        let b = buses[head]; head += 1;
        for d in 0..32 {
            let v = unsafe { cfg_rd(b, d, 0, PCI_VENDOR) };
            if (v & 0xffff) != VIRTIO_VENDOR { continue; }
            let did = (v >> 16) & 0xffff;
            if did == VIRTIO_RNG_TRANS || did == VIRTIO_RNG_MODERN {
                unsafe { *ob = b; *od = d; *of = 0; }
                return 0;
            }
        }
        for d in 0..32 {
            let v = unsafe { cfg_rd(b, d, 0, PCI_VENDOR) };
            if (v & 0xffff) == 0xffff { continue; }
            if (unsafe { cfg_rd(b, d, 0, 0x08) } >> 24) != 0x06 { continue; }
            let sec = ((unsafe { cfg_rd(b, d, 0, 0x18) } >> 8) & 0xff) as usize;
            if sec == 0 || sec >= 0x100 { continue; }
            if visited[sec] == 0 && tail < 64 {
                visited[sec] = 1;
                buses[tail] = sec as c_int;
                tail += 1;
            }
        }
    }
    -1
}

unsafe fn put_str(s: &'static str) { kputs(s.as_ptr() as *const c_char); }

#[no_mangle]
pub extern "C" fn rng_get(buf: *mut c_void, len: u32) -> c_int {
    unsafe {
        let s = st();
        if s.ok == 0 { return -1; }
        let mut len = len;
        if len > RNG_BUF_CAP { len = RNG_BUF_CAP; }
        if len == 0 { return 0; }
        let avail = u16_at(OFF_AVAIL);
        let used = u16_at(OFF_USED);
        if s.pending != 0 {
            arch::sbar();
            if core::ptr::read_volatile(used.add(1)) == s.wait_used { return -3; }
            let _ = arch::rd32(s.isr);
            s.pending = 0;
        }
        let desc = u64_at(OFF_DESC) as *mut RngDesc;
        (*desc).addr = (page().0.as_mut_ptr() as u64) + OFF_DATA as u64;
        (*desc).len = len;
        (*desc).flags = VDESC_WRITE;
        (*desc).next = 0;
        arch::sbar();

        let slot = core::ptr::read_volatile(avail.add(1)) % RNG_QDEPTH;
        let before = core::ptr::read_volatile(used.add(1));
        s.wait_used = before;
        core::ptr::write_volatile(avail.add(2 + slot as usize), 0);
        arch::sbar();
        core::ptr::write_volatile(avail.add(1), core::ptr::read_volatile(avail.add(1)).wrapping_add(1));
        arch::sbar();
        let mul = if s.notify_mul != 0 { s.notify_mul } else { 1 };
        arch::wr16(s.notify + (s.notify_off as u64) * (mul as u64), 0);
        arch::sbar();

        for _ in 0..60_000_000u64 {
            arch::sbar();
            if core::ptr::read_volatile(used.add(1)) != before {
                let _ = arch::rd32(s.isr);
                let up = (before % RNG_QDEPTH) as usize;
                let ue = u32_at(OFF_USED + 4 + 8 * up);
                let e0 = core::ptr::read_volatile(ue);
                let e1 = core::ptr::read_volatile(ue.add(1));
                if e0 != 0 || e1 < len { return -2; }
                let src = &page().0[OFF_DATA..OFF_DATA + len as usize];
                core::ptr::copy_nonoverlapping(src.as_ptr(), buf as *mut u8, len as usize);
                return len as c_int;
            }
        }
        s.pending = 1;
        -2
    }
}

#[no_mangle]
pub extern "C" fn rng_init() -> c_int {
    unsafe { pci_enum(); }
    let s = unsafe { st() };
    s.ok = 0;
    let mut bus: c_int = -1;
    let mut dev: c_int = -1;
    let mut fn_: c_int = -1;
    if rng_find(&mut bus, &mut dev, &mut fn_) != 0 {
        unsafe { put_str("[rng] 未找到 virtio-rng 设备(1af4:1005/1044)\n"); }
        return -1;
    }
    unsafe {
        put_str("[rng] 找到设备 bus=");
        kputdec(bus as u32);
        put_str(" dev=");
        kputdec(dev as u32);
        put_str("\n");
    }

    let lo = unsafe { cfg_rd(bus, dev, fn_, PCI_BAR0) };
    let hi = unsafe { cfg_rd(bus, dev, fn_, PCI_BAR0 + 4) };
    let mut bars = [0u64; 7];
    if (lo & 0x6) == 0x4 { bars[0] = ((hi as u64) << 32) | ((lo & 0xfffffff0) as u64); }
    else { bars[0] = (lo & 0xfffffff0) as u64; }
    for i in 1..6 {
        let l = unsafe { cfg_rd(bus, dev, fn_, PCI_BAR0 + i * 4) };
        if i > 0 && (unsafe { cfg_rd(bus, dev, fn_, PCI_BAR0 + (i - 1) * 4) } & 0x6) == 0x4 {
            bars[i as usize] = 0;
            continue;
        }
        if (l & 0x6) == 0x4 {
            let h = unsafe { cfg_rd(bus, dev, fn_, PCI_BAR0 + (i + 1) * 4) };
            bars[i as usize] = ((h as u64) << 32) | ((l & 0xfffffff0) as u64);
        } else {
            bars[i as usize] = (l & 0xfffffff0) as u64;
        }
    }
    let cmd = unsafe { cfg_rd(bus, dev, fn_, PCI_CMD) };
    unsafe { cfg_wr(bus, dev, fn_, PCI_CMD, cmd | PCI_CMD_MSE | PCI_CMD_BME); }

    if ((unsafe { cfg_rd(bus, dev, fn_, 0x04) } >> 16) & (1 << 4)) == 0 {
        unsafe { put_str("[rng] 无能力链\n"); }
        return -2;
    }
    let mut cap = (unsafe { cfg_rd(bus, dev, fn_, PCI_CAP_PTR) } & 0xff) as i32;
    s.common = 0; s.notify = 0; s.isr = 0; s.devcfg = 0;
    let mut guard = 0;
    while guard < 48 && cap != 0 {
        guard += 1;
        let d0 = unsafe { cfg_rd(bus, dev, fn_, cap & 0xfc) };
        let id = (d0 & 0xff) as u8;
        let nxt = ((d0 >> 8) & 0xff) as i32;
        let cfgtype = (d0 >> 24) & 0xff;
        let d1 = unsafe { cfg_rd(bus, dev, fn_, (cap + 4) & 0xfc) };
        let baridx = d1 & 0xff;
        let off = unsafe { cfg_rd(bus, dev, fn_, (cap + 8) & 0xfc) };
        if id == 0x09 && baridx < 6 {
            let base = bars[baridx as usize];
            if base != 0 {
                let addr = base + off as u64;
                if cfgtype == VIRTIO_PCI_CAP_COMMON_CFG { s.common = addr; }
                else if cfgtype == VIRTIO_PCI_CAP_NOTIFY_CFG {
                    s.notify = addr;
                    s.notify_mul = unsafe { cfg_rd(bus, dev, fn_, (cap + 16) & 0xfc) };
                } else if cfgtype == VIRTIO_PCI_CAP_ISR_CFG { s.isr = addr; }
                else if cfgtype == VIRTIO_PCI_CAP_DEVICE_CFG { s.devcfg = addr; }
            }
        }
        cap = nxt;
    }
    if s.common == 0 || s.notify == 0 || s.devcfg == 0 {
        unsafe { put_str("[rng] 缺配置区\n"); }
        return -3;
    }
    let valid_addr = |a: u64| -> bool {
        (a >= 0x1000_0000 && a < 0x3f00_0000) || a >= 0x80_0000_0000
    };
    if !valid_addr(s.common) || !valid_addr(s.notify) || !valid_addr(s.devcfg) {
        unsafe { put_str("[rng] 拒绝可疑 MMIO\n"); }
        return -10;
    }

    let c = s.common;
    unsafe {
        arch::wr8(c + CC_DEV_STATUS, 0); arch::sbar();
        let mut t = 0;
        while arch::rd8(c + CC_DEV_STATUS) != 0 && t < 1_000_000 { t += 1; }
        arch::wr8(c + CC_DEV_STATUS, VST_ACK);
        arch::wr8(c + CC_DEV_STATUS, VST_ACK | VST_DRIVER);
        arch::wr32(c + CC_DRV_FEAT_SEL, 0); arch::wr32(c + CC_DRV_FEAT, 0);
        arch::wr32(c + CC_DRV_FEAT_SEL, 1); arch::wr32(c + CC_DRV_FEAT, 0);
        arch::wr8(c + CC_DEV_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK);
        if arch::rd8(c + CC_DEV_STATUS) & VST_FEATURES_OK == 0 {
            put_str("[rng] FEATURES_OK 被拒\n");
            return -5;
        }
        arch::wr16(c + CC_QUEUE_SEL, 0);
        let mut qsz = arch::rd16(c + CC_QUEUE_SIZE);
        if qsz == 0 { put_str("[rng] 队列不可用\n"); return -6; }
        if qsz > RNG_QDEPTH { qsz = RNG_QDEPTH; }
        arch::wr16(c + CC_QUEUE_SIZE, qsz);
        arch::wr64(c + CC_QUEUE_DESC, u64_at(OFF_DESC) as u64);
        arch::wr64(c + CC_QUEUE_DRIVER, u16_at(OFF_AVAIL) as u64);
        arch::wr64(c + CC_QUEUE_DEVICE, u16_at(OFF_USED) as u64);
        arch::wr16(c + CC_QUEUE_ENABLE, 1);
        s.notify_off = arch::rd16(c + CC_QUEUE_NOTIFY_OFF) as u32;

        arch::wr8(c + CC_DEV_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK | VST_DRIVER_OK);
        if arch::rd8(c + CC_DEV_STATUS) & VST_FAILED != 0 {
            put_str("[rng] 设备 FAILED\n");
            return -7;
        }
        s.ok = 1;
        put_str("[rng] 就绪\n");
    }
    0
}

#[no_mangle]
pub extern "C" fn rng_present() -> c_int {
    unsafe { st().ok }
}

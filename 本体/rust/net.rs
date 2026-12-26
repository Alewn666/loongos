/* ============================================================================
 * rust/net.rs —— 最小网络栈：以太网 + ARP + IPv4 + ICMP + UDP + DHCP + DNS
 * 对照基线 rust/baseline/net.c，导出同名 C 接口与状态符号；
 * 帧收发仍通过 nic_* 抽象层与 tcp_rx/tcp_tick 回调（外部符号保持原样）。
 * 全部字符串输出与 C 版逐字节一致（行为黄金基线守门）。
 * ==========================================================================*/
#![allow(dead_code)]
#![allow(non_upper_case_globals)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int};
use crate::KernelCell;

const ETH_ARP: u16 = 0x0806;
const ETH_IP: u16 = 0x0800;
const IP_ICMP: u8 = 1;
const IP_UDP: u8 = 17;
const ARP_REQ: u16 = 1;
const ARP_REPLY: u16 = 2;
const ARP_N: usize = 8;

const DHCP_SERVER_PORT: u16 = 67;
const DHCP_CLIENT_PORT: u16 = 68;
const DNS_CLIENT_PORT: u16 = 5353;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ArpEnt { pub ip: u32, pub mac: [u8; 6], pub valid: c_int }
const ARP_ZERO: ArpEnt = ArpEnt { ip: 0, mac: [0; 6], valid: 0 };

#[no_mangle] pub static g_mac: KernelCell<[u8; 6]> = KernelCell(UnsafeCell::new([0; 6]));
#[no_mangle] pub static g_ip: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static g_mask: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static g_gw: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static g_up: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static g_dhcp_server: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static g_offered: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static g_dhcp_xid: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static g_arp: KernelCell<[ArpEnt; ARP_N]> = KernelCell(UnsafeCell::new([ARP_ZERO; ARP_N]));

#[no_mangle] pub static st_rx: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static st_tx: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static st_rx_arp: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static st_rx_ip: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static st_rx_icmp: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static st_rx_udp: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static st_rx_drop: KernelCell<u32> = KernelCell(UnsafeCell::new(0));

static ARP_RR: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
static TXFRAME: KernelCell<[u8; 14 + 1500]> = KernelCell(UnsafeCell::new([0; 14 + 1500]));
static ICMP_OUT: KernelCell<[u8; 1500]> = KernelCell(UnsafeCell::new([0; 1500]));
static PING_ECHO: KernelCell<[u8; 64]> = KernelCell(UnsafeCell::new([0; 64]));
static PING_GOT: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
static PING_ID: KernelCell<u16> = KernelCell(UnsafeCell::new(0));
static PING_SEQ: KernelCell<u16> = KernelCell(UnsafeCell::new(0));
static DNS_ADDR: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
static DNS_DONE: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
static DNS_IP: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
static DNS_TXID: KernelCell<u16> = KernelCell(UnsafeCell::new(0));

extern "C" {
    fn nic_init_all() -> c_int;
    fn nic_select_default();
    fn nic_active_present() -> c_int;
    fn nic_active_link() -> c_int;
    fn nic_active_mac(out: *mut u8);
    fn nic_active_model() -> *const c_char;
    fn nic_active_send(frame: *const u8, len: c_int) -> c_int;
    fn nic_active_poll(cb: unsafe extern "C" fn(*const u8, c_int) -> c_int) -> c_int;
    fn kputs(s: *const c_char);
    fn kputdec(v: u32);
    fn tcp_rx(ip: *const u8, iplen: c_int);
    fn tcp_tick();
    static tick: u64;
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
fn cnt_read() -> u64 {
    let v: u64;
    unsafe { core::arch::asm!("mrs {0}, cntpct_el0", out(reg) v); }
    v
}
#[cfg(target_arch = "aarch64")]
#[inline(always)]
fn cnt_freq() -> u64 {
    let v: u64;
    unsafe { core::arch::asm!("mrs {0}, cntfrq_el0", out(reg) v); }
    v
}
#[cfg(not(target_arch = "aarch64"))]
extern "C" {
    fn cnt_read() -> u64;
    fn cnt_freq() -> u64;
}

#[inline(always)] unsafe fn tick_v() -> u64 { core::ptr::read_volatile(&tick) }
#[inline(always)] unsafe fn g_ip_v() -> u32 { *g_ip.0.get() }
#[inline(always)] unsafe fn g_mask_v() -> u32 { *g_mask.0.get() }
#[inline(always)] unsafe fn g_gw_v() -> u32 { *g_gw.0.get() }
#[inline(always)] unsafe fn g_up_v() -> u32 { core::ptr::read_volatile(g_up.0.get()) }
#[inline(always)] unsafe fn g_up_set(v: u32) { core::ptr::write_volatile(g_up.0.get(), v); }
#[inline(always)] unsafe fn mac_ptr() -> *const u8 { (*g_mac.0.get()).as_ptr() }
#[inline(always)] unsafe fn mac_mut() -> *mut u8 { (*g_mac.0.get()).as_mut_ptr() }

macro_rules! kp { ($s:literal) => { kputs(concat!($s, "\0").as_ptr() as *const c_char) } }

#[inline(always)]
unsafe fn put16(p: *mut u8, v: u16) { *p = (v >> 8) as u8; *p.add(1) = v as u8; }
#[inline(always)]
unsafe fn get16(p: *const u8) -> u16 { ((*p as u16) << 8) | (*p.add(1) as u16) }
#[inline(always)]
unsafe fn put32(p: *mut u8, v: u32) {
    *p = (v >> 24) as u8; *p.add(1) = (v >> 16) as u8;
    *p.add(2) = (v >> 8) as u8; *p.add(3) = v as u8;
}
#[inline(always)]
unsafe fn get32(p: *const u8) -> u32 {
    ((*p as u32) << 24) | ((*p.add(1) as u32) << 16) |
    ((*p.add(2) as u32) << 8) | (*p.add(3) as u32)
}
#[inline(always)]
unsafe fn mem_cpy(d: *mut u8, s: *const u8, n: u32) {
    let mut i = 0u32;
    while i < n { *d.add(i as usize) = *s.add(i as usize); i += 1; }
}
#[inline(always)]
unsafe fn mem_set(d: *mut u8, v: u8, n: u32) {
    let mut i = 0u32;
    while i < n { *d.add(i as usize) = v; i += 1; }
}

#[no_mangle]
pub unsafe extern "C" fn inet_cksum(data: *const u8, len: c_int) -> u16 {
    let mut sum: u32 = 0;
    let mut i: c_int = 0;
    while i + 1 < len { sum = sum.wrapping_add(get16(data.add(i as usize)) as u32); i += 2; }
    if i < len { sum = sum.wrapping_add((*data.add(i as usize) as u32) << 8); }
    while (sum >> 16) != 0 { sum = (sum & 0xffff).wrapping_add(sum >> 16); }
    !(sum as u16)
}

#[no_mangle]
pub unsafe extern "C" fn udp_cksum(src: u32, dst: u32, udp: *const u8, ulen: c_int) -> u16 {
    let mut sum: u32 = 0;
    sum = sum.wrapping_add((src >> 16) & 0xffff); sum = sum.wrapping_add(src & 0xffff);
    sum = sum.wrapping_add((dst >> 16) & 0xffff); sum = sum.wrapping_add(dst & 0xffff);
    sum = sum.wrapping_add(17); sum = sum.wrapping_add(ulen as u32);
    let mut i: c_int = 0;
    while i + 1 < ulen { sum = sum.wrapping_add(get16(udp.add(i as usize)) as u32); i += 2; }
    if i < ulen { sum = sum.wrapping_add((*udp.add(i as usize) as u32) << 8); }
    while (sum >> 16) != 0 { sum = (sum & 0xffff).wrapping_add(sum >> 16); }
    !(sum as u16)
}

#[no_mangle]
pub unsafe extern "C" fn ip_parse(s: *const c_char, out: *mut u32) -> c_int {
    if s.is_null() || out.is_null() { return -1; }
    let mut v = [0u32; 4];
    let mut part: c_int = 0;
    let mut val: c_int = 0;
    let mut digits: c_int = 0;
    let mut p = s;
    loop {
        let c = *p as u8;
        if c >= b'0' && c <= b'9' {
            val = val * 10 + (c - b'0') as c_int;
            digits += 1;
            if val > 255 { return -1; }
        } else if c == b'.' || c == 0 {
            if digits == 0 || part >= 4 { return -1; }
            v[part as usize] = val as u32;
            part += 1; val = 0; digits = 0;
            if c == 0 { break; }
        } else { return -1; }
        p = p.add(1);
    }
    if part != 4 { return -1; }
    *out = (v[0] << 24) | (v[1] << 16) | (v[2] << 8) | v[3];
    0
}

#[no_mangle]
pub unsafe extern "C" fn ip_fmt(ip: u32, buf: *mut c_char) {
    if buf.is_null() { return; }
    let mut n = 0usize;
    let mut s = 24i32;
    while s >= 0 {
        let mut o = (ip >> (s as u32)) & 0xff;
        let mut t = [0u8; 3];
        let mut m = 0usize;
        loop { t[m] = b'0' + (o % 10) as u8; m += 1; o /= 10; if o == 0 { break; } }
        if s != 24 { *buf.add(n) = b'.' as c_char; n += 1; }
        while m > 0 { m -= 1; *buf.add(n) = t[m] as c_char; n += 1; }
        s -= 8;
    }
    *buf.add(n) = 0;
}

unsafe fn arp_lookup(ip: u32, mac: *mut u8) -> c_int {
    let arp = &*g_arp.0.get();
    let mut i = 0usize;
    while i < ARP_N {
        if arp[i].valid != 0 && arp[i].ip == ip {
            if !mac.is_null() {
                let mut j = 0usize;
                while j < 6 { *mac.add(j) = arp[i].mac[j]; j += 1; }
            }
            return 0;
        }
        i += 1;
    }
    -1
}

#[no_mangle]
pub unsafe extern "C" fn arp_record(ip: u32, mac: *const u8) {
    if ip == 0 { return; }
    let arp = &mut *g_arp.0.get();
    let mut i = 0usize;
    while i < ARP_N {
        if arp[i].valid != 0 && arp[i].ip == ip {
            let mut j = 0usize;
            while j < 6 { arp[i].mac[j] = *mac.add(j); j += 1; }
            return;
        }
        i += 1;
    }
    i = 0;
    while i < ARP_N {
        if arp[i].valid == 0 {
            arp[i].valid = 1; arp[i].ip = ip;
            let mut j = 0usize;
            while j < 6 { arp[i].mac[j] = *mac.add(j); j += 1; }
            return;
        }
        i += 1;
    }
    let rr = *ARP_RR.0.get();
    *ARP_RR.0.get() = rr.wrapping_add(1);
    let at = (rr & (ARP_N as c_int - 1)) as usize;
    arp[at].valid = 1; arp[at].ip = ip;
    let mut j = 0usize;
    while j < 6 { arp[at].mac[j] = *mac.add(j); j += 1; }
}

unsafe fn eth_send2(dst: *const u8, ty: u16, payload: *const u8, plen: c_int) -> c_int {
    if plen < 0 || plen > 1500 { return -1; }
    let f = (*TXFRAME.0.get()).as_mut_ptr();
    mem_cpy(f, dst, 6);
    mem_cpy(f.add(6), mac_ptr(), 6);
    put16(f.add(12), ty);
    mem_cpy(f.add(14), payload, plen as u32);
    let mut total = 14 + plen;
    if total < 60 {
        let mut i = total;
        while i < 60 { *f.add(i as usize) = 0; i += 1; }
        total = 60;
    }
    let r = nic_active_send(f, total);
    if r == 0 { *st_tx.0.get() += 1; }
    r
}

unsafe fn arp_request(ip: u32) {
    let mut pkt = [0u8; 28];
    put16(pkt.as_mut_ptr(), 1); put16(pkt.as_mut_ptr().add(2), ETH_IP);
    pkt[4] = 6; pkt[5] = 4;
    put16(pkt.as_mut_ptr().add(6), ARP_REQ);
    mem_cpy(pkt.as_mut_ptr().add(8), mac_ptr(), 6);
    put32(pkt.as_mut_ptr().add(14), if g_up_v() != 0 { g_ip_v() } else { 0 });
    mem_set(pkt.as_mut_ptr().add(18), 0, 6);
    put32(pkt.as_mut_ptr().add(24), ip);
    const BCAST: [u8; 6] = [0xff, 0xff, 0xff, 0xff, 0xff, 0xff];
    eth_send2(BCAST.as_ptr(), ETH_ARP, pkt.as_ptr(), 28);
}

unsafe fn arp_reply(req: *const u8) {
    let mut pkt = [0u8; 28];
    put16(pkt.as_mut_ptr(), 1); put16(pkt.as_mut_ptr().add(2), ETH_IP);
    pkt[4] = 6; pkt[5] = 4;
    put16(pkt.as_mut_ptr().add(6), ARP_REPLY);
    mem_cpy(pkt.as_mut_ptr().add(8), mac_ptr(), 6);
    put32(pkt.as_mut_ptr().add(14), g_ip_v());
    mem_cpy(pkt.as_mut_ptr().add(18), req.add(8), 6);
    put32(pkt.as_mut_ptr().add(24), get32(req.add(14)));
    eth_send2(req.add(8), ETH_ARP, pkt.as_ptr(), 28);
}

unsafe fn arp_rx(f: *const u8, len: c_int) {
    if len < 28 { return; }
    if get16(f) != 1 || get16(f.add(2)) != ETH_IP || *f.add(4) != 6 || *f.add(5) != 4 { return; }
    let spa = get32(f.add(14));
    arp_record(spa, f.add(8));
    *st_rx_arp.0.get() += 1;
    let op = get16(f.add(6));
    let tpa = get32(f.add(24));
    if op == ARP_REQ && g_up_v() != 0 && tpa == g_ip_v() { arp_reply(f); }
}

unsafe fn ip_send(dst_ip: u32, proto: u8, payload: *const u8, plen: c_int, dstmac_in: *const u8) -> c_int {
    if plen < 0 || plen > 1480 { return -1; }
    let mut pkt = [0u8; 20 + 1480];
    let p = pkt.as_mut_ptr();
    *p = 0x45; *p.add(1) = 0;
    put16(p.add(2), (20 + plen) as u16);
    put16(p.add(4), 0); put16(p.add(6), 0);
    *p.add(8) = 64; *p.add(9) = proto;
    *p.add(10) = 0; *p.add(11) = 0;
    put32(p.add(12), g_ip_v());
    put32(p.add(16), dst_ip);
    put16(p.add(10), inet_cksum(p, 20));
    mem_cpy(p.add(20), payload, plen as u32);

    let mut dstmac = [0u8; 6];
    if !dstmac_in.is_null() {
        mem_cpy(dstmac.as_mut_ptr(), dstmac_in, 6);
    } else if arp_lookup(dst_ip, dstmac.as_mut_ptr()) != 0 {
        let who = if (dst_ip & g_mask_v()) == (g_ip_v() & g_mask_v()) { dst_ip }
                  else if g_gw_v() != 0 { g_gw_v() } else { dst_ip };
        if arp_lookup(who, dstmac.as_mut_ptr()) != 0 {
            arp_request(who);
            return -2;
        }
    }
    eth_send2(dstmac.as_ptr(), ETH_IP, p, 20 + plen)
}

unsafe fn udp_send(src_ip: u32, dst_ip: u32, sport: u16, dport: u16, payload: *const u8, plen: c_int) -> c_int {
    if plen < 0 || plen > 1472 { return -1; }
    if payload.is_null() && plen != 0 { return -1; }
    let mut udp = [0u8; 8 + 1472];
    let u = udp.as_mut_ptr();
    put16(u, sport); put16(u.add(2), dport);
    put16(u.add(4), (8 + plen) as u16);
    *u.add(6) = 0; *u.add(7) = 0;
    mem_cpy(u.add(8), payload, plen as u32);
    let ulen = 8 + plen;
    let c = udp_cksum(src_ip, dst_ip, u, ulen);
    put16(u.add(6), if c != 0 { c } else { 0xffff });

    if src_ip == 0 || dst_ip == 0xffffffffu32 {
        let mut pkt = [0u8; 20 + 8 + 1472];
        let p = pkt.as_mut_ptr();
        *p = 0x45; *p.add(1) = 0;
        put16(p.add(2), (20 + ulen) as u16);
        put16(p.add(4), 0); put16(p.add(6), 0);
        *p.add(8) = 64; *p.add(9) = IP_UDP;
        *p.add(10) = 0; *p.add(11) = 0;
        put32(p.add(12), src_ip);
        put32(p.add(16), dst_ip);
        put16(p.add(10), inet_cksum(p, 20));
        mem_cpy(p.add(20), u, ulen as u32);
        const BCAST: [u8; 6] = [0xff, 0xff, 0xff, 0xff, 0xff, 0xff];
        return eth_send2(BCAST.as_ptr(), ETH_IP, p, 20 + ulen);
    }
    ip_send(dst_ip, IP_UDP, u, ulen, core::ptr::null())
}

unsafe fn icmp_rx(ip_pkt: *const u8, iplen: c_int, srcmac: *const u8) {
    let ihl = ((*ip_pkt & 0x0f) as c_int) * 4;
    if ihl < 20 || iplen < ihl + 8 { return; }
    let ic = ip_pkt.add(ihl as usize);
    let iclen = iplen - ihl;
    if inet_cksum(ic, iclen) != 0 { *st_rx_drop.0.get() += 1; return; }
    *st_rx_icmp.0.get() += 1;
    let ty = *ic;
    let olen = iclen;
    if ty == 8 {
        let out = (*ICMP_OUT.0.get()).as_mut_ptr();
        mem_cpy(out, ic, olen as u32);
        *out = 0; *out.add(2) = 0; *out.add(3) = 0;
        put16(out.add(2), inet_cksum(out, olen));
        ip_send(get32(ip_pkt.add(12)), IP_ICMP, out, olen, srcmac);
    } else if ty == 0 {
        if olen >= 8 && get16(ic.add(4)) == *PING_ID.0.get() && get16(ic.add(6)) == *PING_SEQ.0.get() {
            core::ptr::write_volatile(PING_GOT.0.get(), 1);
        }
    }
}

unsafe fn dhcp_send_discover() -> c_int {
    let mut p = [0u8; 548];
    let q = p.as_mut_ptr();
    *q = 1; *q.add(1) = 1; *q.add(2) = 6;
    put32(q.add(4), *g_dhcp_xid.0.get());
    mem_cpy(q.add(28), mac_ptr(), 6);
    put32(q.add(236), 0x63825363);
    let mut o = 240usize;
    *q.add(o) = 53; *q.add(o + 1) = 1; *q.add(o + 2) = 1; o += 3;
    *q.add(o) = 55; *q.add(o + 1) = 4; *q.add(o + 2) = 1; *q.add(o + 3) = 3; *q.add(o + 4) = 6; *q.add(o + 5) = 15; o += 6;
    *q.add(o) = 255; o += 1;
    udp_send(0, 0xffffffffu32, DHCP_CLIENT_PORT, DHCP_SERVER_PORT, q, o as c_int)
}

unsafe fn dhcp_send_request(req_ip: u32, server: u32) -> c_int {
    let mut p = [0u8; 548];
    let q = p.as_mut_ptr();
    *q = 1; *q.add(1) = 1; *q.add(2) = 6;
    put32(q.add(4), *g_dhcp_xid.0.get());
    mem_cpy(q.add(28), mac_ptr(), 6);
    put32(q.add(236), 0x63825363);
    let mut o = 240usize;
    *q.add(o) = 53; *q.add(o + 1) = 1; *q.add(o + 2) = 3; o += 3;
    *q.add(o) = 50; *q.add(o + 1) = 4; put32(q.add(o + 2), req_ip); o += 6;
    *q.add(o) = 54; *q.add(o + 1) = 4; put32(q.add(o + 2), server); o += 6;
    *q.add(o) = 255; o += 1;
    udp_send(0, 0xffffffffu32, DHCP_CLIENT_PORT, DHCP_SERVER_PORT, q, o as c_int)
}

#[no_mangle]
pub unsafe extern "C" fn dhcp_parse(payload: *const u8, len: c_int, msg_type: *mut c_int,
                                    ip: *mut u32, mask: *mut u32, gw: *mut u32, server: *mut u32) -> c_int {
    if len < 240 { return -1; }
    if *payload != 2 { return -1; }
    if get32(payload.add(236)) != 0x63825363 { return -1; }
    if get32(payload.add(4)) != *g_dhcp_xid.0.get() { return -1; }
    if !ip.is_null() { *ip = get32(payload.add(16)); }
    if !mask.is_null() { *mask = 0; }
    if !gw.is_null() { *gw = 0; }
    if !server.is_null() { *server = 0; }
    if !msg_type.is_null() { *msg_type = 0; }
    let mut i: c_int = 240;
    while i < len {
        let code = *payload.add(i as usize);
        if code == 255 { break; }
        if code == 0 { i += 1; continue; }
        if i + 1 >= len { break; }
        let l = *payload.add((i + 1) as usize) as c_int;
        if i + 2 + l > len { break; }
        let v = payload.add((i + 2) as usize);
        if code == 53 && l >= 1 { if !msg_type.is_null() { *msg_type = *v as c_int; } }
        else if code == 1 && l >= 4 { if !mask.is_null() { *mask = get32(v); } }
        else if code == 3 && l >= 4 { if !gw.is_null() { *gw = get32(v); } }
        else if code == 54 && l >= 4 { if !server.is_null() { *server = get32(v); } }
        i += 2 + l;
    }
    0
}

unsafe fn dns_rx(d: *const u8, len: c_int) {
    if len < 12 || get16(d) != *DNS_TXID.0.get() { return; }
    let flags = get16(d.add(2));
    if (flags & 0x8000) == 0 || (flags & 0x000f) != 0 { return; }
    let qd = get16(d.add(4));
    let an = get16(d.add(6));
    if qd == 0 || an == 0 { return; }
    let mut off: c_int = 12;
    let mut hops: c_int = 0;
    while off < len {
        let l = *d.add(off as usize);
        if (l & 0xc0) == 0xc0 { off += 2; break; }
        if l == 0 { off += 1; break; }
        hops += 1;
        if (l & 0xc0) != 0 || off + 1 + l as c_int > len || hops > 32 { return; }
        off += 1 + l as c_int;
    }
    off += 4;
    let mut a: c_int = 0;
    while a < an as c_int && off + 10 <= len {
        hops = 0;
        while off < len {
            let l = *d.add(off as usize);
            if (l & 0xc0) == 0xc0 { off += 2; break; }
            if l == 0 { off += 1; break; }
            hops += 1;
            if (l & 0xc0) != 0 || off + 1 + l as c_int > len || hops > 32 { return; }
            off += 1 + l as c_int;
        }
        if off + 10 > len { return; }
        let ty = get16(d.add(off as usize));
        let cls = get16(d.add((off + 2) as usize));
        let rdlen = get16(d.add((off + 8) as usize)) as c_int;
        off += 10;
        if off + rdlen > len { return; }
        if ty == 1 && cls == 1 && rdlen == 4 {
            *DNS_IP.0.get() = get32(d.add(off as usize));
            core::ptr::write_volatile(DNS_DONE.0.get(), 1);
            return;
        }
        off += rdlen;
        a += 1;
    }
}

unsafe fn dhcp_dns_option(p: *const u8, len: c_int) {
    if *DNS_ADDR.0.get() == 0 && len > 240 {
        let mut i: c_int = 240;
        while i + 2 <= len {
            let code = *p.add(i as usize);
            if code == 255 { break; }
            let l = *p.add((i + 1) as usize) as c_int;
            if code == 6 && l >= 4 && i + 2 + 4 <= len {
                *DNS_ADDR.0.get() = get32(p.add((i + 2) as usize));
                return;
            }
            if i + 2 + l > len { break; }
            i += 2 + l;
        }
    }
}

unsafe fn udp_rx(ip_pkt: *const u8, iplen: c_int) {
    let ihl = ((*ip_pkt & 0x0f) as c_int) * 4;
    if iplen < ihl + 8 { return; }
    let u = ip_pkt.add(ihl as usize);
    let ulen = iplen - ihl;
    let dport = get16(u.add(2));
    *st_rx_udp.0.get() += 1;
    if dport != DHCP_CLIENT_PORT && dport != DNS_CLIENT_PORT { return; }
    if get16(u.add(6)) != 0 {
        let src = get32(ip_pkt.add(12));
        let dst = get32(ip_pkt.add(16));
        if udp_cksum(src, dst, u, ulen) != 0 { *st_rx_drop.0.get() += 1; return; }
    }
    if dport == DNS_CLIENT_PORT { dns_rx(u.add(8), ulen - 8); return; }
    let mut mt: c_int = 0; let mut yip: u32 = 0; let mut mask: u32 = 0;
    let mut gw: u32 = 0; let mut srv: u32 = 0;
    if dhcp_parse(u.add(8), ulen - 8, &mut mt, &mut yip, &mut mask, &mut gw, &mut srv) == 0 {
        if mt == 2 {
            *g_offered.0.get() = yip;
            *g_dhcp_server.0.get() = srv;
        } else if mt == 5 {
            *g_ip.0.get() = yip;
            *g_mask.0.get() = if mask != 0 { mask } else { 0xffffff00u32 };
            *g_gw.0.get() = gw;
            *g_dhcp_server.0.get() = srv;
            g_up_set(1);
            dhcp_dns_option(u.add(8), ulen - 8);
            if *DNS_ADDR.0.get() == 0 && g_gw_v() == 0x0a000202u32 { *DNS_ADDR.0.get() = 0x0a000203u32; }
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn ip_send_tcp(dst_ip: u32, seg: *const u8, len: c_int) -> c_int {
    ip_send(dst_ip, 6, seg, len, core::ptr::null())
}

#[no_mangle]
pub unsafe extern "C" fn net_my_ip() -> u32 { g_ip_v() }

unsafe fn ip_rx(f: *const u8, len: c_int, srcmac: *const u8) {
    if len < 20 { *st_rx_drop.0.get() += 1; return; }
    if (*f >> 4) != 4 { *st_rx_drop.0.get() += 1; return; }
    let ihl = ((*f & 0x0f) as c_int) * 4;
    if ihl < 20 || len < ihl { *st_rx_drop.0.get() += 1; return; }
    let tot = get16(f.add(2)) as c_int;
    if tot > len || tot < ihl { *st_rx_drop.0.get() += 1; return; }
    if (get16(f.add(6)) & 0x3fff) != 0 { *st_rx_drop.0.get() += 1; return; }
    if inet_cksum(f, ihl) != 0 { *st_rx_drop.0.get() += 1; return; }
    let dst = get32(f.add(16));
    if !(dst == g_ip_v() || dst == 0xffffffffu32 || (g_up_v() == 0 && dst == 0)) {
        *st_rx_drop.0.get() += 1; return;
    }
    *st_rx_ip.0.get() += 1;
    let proto = *f.add(9);
    if proto == IP_ICMP { icmp_rx(f, tot, srcmac); }
    else if proto == IP_UDP { udp_rx(f, tot); }
    else if proto == 6 { tcp_rx(f, tot); }
    else { *st_rx_drop.0.get() += 1; }
}

#[no_mangle]
pub unsafe extern "C" fn on_frame(frame: *const u8, len: c_int) -> c_int {
    *st_rx.0.get() += 1;
    if len < 14 { *st_rx_drop.0.get() += 1; return 0; }
    let ty = get16(frame.add(12));
    if ty == ETH_ARP { arp_rx(frame.add(14), len - 14); }
    else if ty == ETH_IP { ip_rx(frame.add(14), len - 14, frame.add(6)); }
    else { *st_rx_drop.0.get() += 1; }
    0
}

#[no_mangle]
pub unsafe extern "C" fn net_poll() {
    if nic_active_present() != 0 { nic_active_poll(on_frame); }
    tcp_tick();
}

unsafe fn kputs_b(buf: &[c_char]) { kputs(buf.as_ptr()); }

unsafe fn hex_byte(b: u8) {
    const H: &[u8; 16] = b"0123456789abcdef";
    let mut hx = [0 as c_char; 3];
    hx[0] = H[(b >> 4) as usize] as c_char;
    hx[1] = H[(b & 15) as usize] as c_char;
    hx[2] = 0;
    kputs_b(&hx);
}

#[no_mangle]
pub unsafe extern "C" fn net_rebind_active() {
    if nic_active_present() == 0 { kp!("[net ] 没有活动网卡（未初始化或未联网）\n"); return; }
    nic_active_mac(mac_mut());
    kp!("[net ] MAC ");
    let mut i = 0usize;
    while i < 6 {
        if i != 0 { kp!(":"); }
        hex_byte((*g_mac.0.get())[i]);
        i += 1;
    }
    if nic_active_link() != 0 { kp!("  链路 up\n"); } else { kp!("  链路 down\n"); }
}

unsafe fn poll_until(flag: *const u32, timeout_ms: c_int) -> c_int {
    let freq = cnt_freq();
    let deadline = cnt_read().wrapping_add(freq.wrapping_mul(timeout_ms as i64 as u64) / 1000);
    while core::ptr::read_volatile(flag) == 0 {
        net_poll();
        if cnt_read() >= deadline { return -1; }
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn net_dns_resolve(host: *const c_char, out: *mut u32) -> c_int {
    if host.is_null() || *host == 0 || out.is_null() { return -1; }
    if ip_parse(host, out) == 0 { return 0; }
    if g_up_v() == 0 { return -2; }
    let dns = if *DNS_ADDR.0.get() != 0 { *DNS_ADDR.0.get() }
              else if g_gw_v() == 0x0a000202u32 { 0x0a000203u32 } else { g_gw_v() };
    if dns == 0 { return -3; }

    let mut q = [0u8; 256];
    let qp = q.as_mut_ptr();
    *DNS_TXID.0.get() = (0x4c4fu32 ^ ((tick_v() & 0xffff) as u32)) as u16;
    let txid0 = *DNS_TXID.0.get();
    put16(qp, txid0); put16(qp.add(2), 0x0100);
    put16(qp.add(4), 1); put16(qp.add(6), 0); put16(qp.add(8), 0); put16(qp.add(10), 0);
    let mut n: c_int = 12;
    let mut p = host;
    while *p != 0 && n < 256 - 8 {
        let mut l: c_int = 0;
        while *p.add(l as usize) != 0 && *p.add(l as usize) != b'.' as c_char && l < 63 { l += 1; }
        if l == 0 { return -1; }
        if n + 1 + l >= 256 - 6 { return -1; }
        *qp.add(n as usize) = l as u8; n += 1;
        let mut i: c_int = 0;
        while i < l {
            let mut c = *p.add(i as usize) as u8;
            if c >= b'A' && c <= b'Z' { c = c + 32; }
            *qp.add(n as usize) = c; n += 1; i += 1;
        }
        p = p.add(l as usize);
        if *p == b'.' as c_char { p = p.add(1); }
    }
    if n + 5 > 256 { return -1; }
    *qp.add(n as usize) = 0; n += 1;
    put16(qp.add(n as usize), 1); n += 2;
    put16(qp.add(n as usize), 1); n += 2;

    let freq = cnt_freq();
    let mut tryn = 0;
    while tryn < 4 {
        core::ptr::write_volatile(DNS_DONE.0.get(), 0);
        *DNS_TXID.0.get() = (*DNS_TXID.0.get()).wrapping_add(0x101);
        put16(qp, *DNS_TXID.0.get());
        let mut sr = udp_send(g_ip_v(), dns, DNS_CLIENT_PORT, 53, qp, n);
        if sr == -2 {
            let adl = cnt_read().wrapping_add(freq.wrapping_mul(300) / 1000);
            while cnt_read() < adl { net_poll(); }
            sr = udp_send(g_ip_v(), dns, DNS_CLIENT_PORT, 53, qp, n);
        }
        if sr == 0 {
            let dl = cnt_read().wrapping_add(freq.wrapping_mul(1500) / 1000);
            while core::ptr::read_volatile(DNS_DONE.0.get()) == 0 && cnt_read() < dl { net_poll(); }
            if core::ptr::read_volatile(DNS_DONE.0.get()) != 0 { *out = *DNS_IP.0.get(); return 0; }
        }
        tryn += 1;
    }
    -4
}

#[no_mangle]
pub unsafe extern "C" fn net_init_driver() -> c_int {
    let n = nic_init_all();
    if n <= 0 {
        kp!("[net ] 没有发现任何网卡（检查 QEMU 是否 -device 网卡 / PCI 拓扑）\n");
        return -1;
    }
    kp!("[net ] 发现 "); kputdec(n as u32); kp!(" 张网卡，自动选活动卡…\n");
    nic_select_default();
    net_rebind_active();
    0
}

#[no_mangle]
pub unsafe extern "C" fn net_dhcp() -> c_int {
    if nic_active_present() == 0 { kp!("[net ] 没有活动网卡，先 net\n"); return -1; }
    *g_offered.0.get() = 0;
    g_up_set(0);
    *g_dhcp_xid.0.get() = 0x4c4f0000u32 | ((tick_v() & 0xffff) as u32);
    kp!("[net ] DHCP: 发 DISCOVER …\n");
    let mut tryn = 0;
    while tryn < 3 && *g_offered.0.get() == 0 {
        dhcp_send_discover();
        poll_until(g_offered.0.get(), 2000);
        tryn += 1;
    }
    if *g_offered.0.get() == 0 {
        kp!("[net ] DHCP: 没收到 OFFER（试试 net static <ip> <掩码> <网关>）\n");
        return -2;
    }
    let mut b = [0 as c_char; 16];
    ip_fmt(*g_offered.0.get(), b.as_mut_ptr());
    kp!("[net ] OFFER: "); kputs_b(&b);
    if *g_dhcp_server.0.get() != 0 {
        ip_fmt(*g_dhcp_server.0.get(), b.as_mut_ptr());
        kp!("  服务器 "); kputs_b(&b);
    }
    kp!("\n[net ] 发 REQUEST …\n");
    tryn = 0;
    while tryn < 3 && g_up_v() == 0 {
        dhcp_send_request(*g_offered.0.get(), *g_dhcp_server.0.get());
        poll_until(g_up.0.get(), 2000);
        tryn += 1;
    }
    if g_up_v() == 0 { kp!("[net ] DHCP: 没收到 ACK\n"); return -3; }
    ip_fmt(g_ip_v(), b.as_mut_ptr()); kp!("[net ] IP   "); kputs_b(&b); kp!("\n");
    ip_fmt(g_mask_v(), b.as_mut_ptr()); kp!("[net ] 掩码 "); kputs_b(&b); kp!("\n");
    if g_gw_v() != 0 {
        ip_fmt(g_gw_v(), b.as_mut_ptr()); kp!("[net ] 网关 "); kputs_b(&b); kp!("\n");
    }
    kp!("[net ] 联网成功 ✅\n");
    0
}

#[no_mangle]
pub unsafe extern "C" fn net_static_config(ip_s: *const c_char, mask_s: *const c_char, gw_s: *const c_char) -> c_int {
    let mut v: u32 = 0;
    if ip_parse(ip_s, &mut v) != 0 { kp!("[net ] IP 格式不对\n"); return -1; }
    *g_ip.0.get() = v;
    if !mask_s.is_null() && *mask_s != 0 {
        if ip_parse(mask_s, &mut v) != 0 { kp!("[net ] 掩码格式不对\n"); return -1; }
        *g_mask.0.get() = v;
    } else { *g_mask.0.get() = 0xffffff00u32; }
    if !gw_s.is_null() && *gw_s != 0 {
        if ip_parse(gw_s, &mut v) != 0 { kp!("[net ] 网关格式不对\n"); return -1; }
        *g_gw.0.get() = v;
    } else { *g_gw.0.get() = 0; }
    g_up_set(1);
    let mut b = [0 as c_char; 16];
    ip_fmt(g_ip_v(), b.as_mut_ptr()); kp!("[net ] 手配 IP "); kputs_b(&b);
    ip_fmt(g_mask_v(), b.as_mut_ptr()); kp!(" / "); kputs_b(&b);
    if g_gw_v() != 0 {
        ip_fmt(g_gw_v(), b.as_mut_ptr()); kp!("  网关 "); kputs_b(&b);
    }
    kp!("  ✅\n");
    0
}

#[no_mangle]
pub unsafe extern "C" fn net_ifconfig_print() {
    let mut b = [0 as c_char; 16];
    if nic_active_present() == 0 { kp!("网卡: 无活动网卡（先 net 初始化驱动）\n"); return; }
    kp!("网卡: "); kputs(nic_active_model()); kp!("  MAC ");
    let mut i = 0usize;
    while i < 6 {
        if i != 0 { kp!(":"); }
        hex_byte((*g_mac.0.get())[i]);
        i += 1;
    }
    if nic_active_link() != 0 { kp!("  link up\n"); } else { kp!("  link down\n"); }
    if g_up_v() == 0 {
        kp!("IP: 未配置（net 走 DHCP，或 net static <ip> <掩码> <网关>）\n");
    } else {
        ip_fmt(g_ip_v(), b.as_mut_ptr()); kp!("IP: "); kputs_b(&b);
        ip_fmt(g_mask_v(), b.as_mut_ptr()); kp!("  掩码 "); kputs_b(&b);
        if g_gw_v() != 0 {
            ip_fmt(g_gw_v(), b.as_mut_ptr()); kp!("  网关 "); kputs_b(&b);
        }
        kp!("\n");
    }
    kp!("统计: 收="); kputdec(*st_rx.0.get()); kp!(" 发="); kputdec(*st_tx.0.get());
    kp!(" arp="); kputdec(*st_rx_arp.0.get()); kp!(" ip="); kputdec(*st_rx_ip.0.get());
    kp!(" icmp="); kputdec(*st_rx_icmp.0.get()); kp!(" udp="); kputdec(*st_rx_udp.0.get());
    kp!(" 丢="); kputdec(*st_rx_drop.0.get()); kp!("\n");
    kp!("ARP 缓存:\n");
    let arp = &*g_arp.0.get();
    let mut k = 0usize;
    while k < ARP_N {
        if arp[k].valid != 0 {
            ip_fmt(arp[k].ip, b.as_mut_ptr()); kp!("  "); kputs_b(&b); kp!(" -> ");
            let mut j = 0usize;
            while j < 6 {
                if j != 0 { kp!(":"); }
                hex_byte(arp[k].mac[j]);
                j += 1;
            }
            kp!("\n");
        }
        k += 1;
    }
}

#[no_mangle]
pub unsafe extern "C" fn net_ping(ip_s: *const c_char, count: c_int) -> c_int {
    if g_up_v() == 0 { kp!("[net ] 先配 IP（net / net static）\n"); return -1; }
    let mut dst: u32 = 0;
    if ip_parse(ip_s, &mut dst) != 0 { kp!("[net ] 目标 IP 格式不对\n"); return -1; }
    let count = if count <= 0 || count > 10 { 4 } else { count };

    let who = if (dst & g_mask_v()) == (g_ip_v() & g_mask_v()) { dst }
              else if g_gw_v() != 0 { g_gw_v() } else { dst };
    let mut mac = [0u8; 6];
    let freq = cnt_freq();
    let mut tryn = 0;
    while tryn < 5 && arp_lookup(who, mac.as_mut_ptr()) != 0 {
        arp_request(who);
        let dl = cnt_read().wrapping_add(freq / 5);
        while cnt_read() < dl { net_poll(); }
        tryn += 1;
    }
    if arp_lookup(who, mac.as_mut_ptr()) != 0 { kp!("[net ] ARP 解析失败（没人应答）\n"); return -2; }

    *PING_ID.0.get() = 0x4c4f;
    let mut okc: c_int = 0;
    let mut b = [0 as c_char; 16];
    ip_fmt(dst, b.as_mut_ptr());
    let mut i = 0;
    while i < count {
        let echo = (*PING_ECHO.0.get()).as_mut_ptr();
        let elen = 48;
        *echo = 8; *echo.add(1) = 0; *echo.add(2) = 0; *echo.add(3) = 0;
        put16(echo.add(4), *PING_ID.0.get());
        *PING_SEQ.0.get() = (i + 1) as u16;
        put16(echo.add(6), *PING_SEQ.0.get());
        let mut j = 8;
        while j < elen { *echo.add(j as usize) = b'a' + (j % 26) as u8; j += 1; }
        put16(echo.add(2), inet_cksum(echo, elen));
        core::ptr::write_volatile(PING_GOT.0.get(), 0);
        let t0 = cnt_read();
        ip_send(dst, IP_ICMP, echo, elen, mac.as_ptr());
        if poll_until(PING_GOT.0.get(), 1000) == 0 {
            let us = ((cnt_read().wrapping_sub(t0).wrapping_mul(1000000)) / freq) as u32;
            kp!("来自 "); kputs_b(&b); kp!(" 的回复: seq=");
            kputdec(*PING_SEQ.0.get() as u32);
            kp!(" 时间="); kputdec(us / 1000); kputdec(us % 1000); kp!(" ms\n");
            okc += 1;
        } else {
            kp!("seq="); kputdec(*PING_SEQ.0.get() as u32); kp!(" 超时\n");
        }
        i += 1;
    }
    kp!("完成："); kputdec(okc as u32); kp!("/"); kputdec(count as u32); kp!(" 成功\n");
    okc
}

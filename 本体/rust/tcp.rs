/* ============================================================================
 * rust/tcp.rs —— 最小 TCP（RFC 793 子集）（对照基线 rust/baseline/tcp.c）
 *   - 状态机/收发缓冲/校验和/超时重传逐行为对齐 C 版；
 *   - 时间源：内核 aarch64 读 cntpct_el0/cntfrq_el0，宿主机走注入的
 *     cnt_read()/cnt_freq()（与 NET_NO_CNT 基线一致，便于确定性差分）；
 *   - 全局状态以 #[no_mangle] 静态符号导出同名符号，宿主测试可直接检查。
 * ==========================================================================*/
#![allow(dead_code)]
#![allow(non_upper_case_globals)]

use core::cell::UnsafeCell;
use core::ffi::{c_int, c_void};
use crate::KernelCell;

const IPPROTO_TCP_: u32 = 6;

const TS_CLOSED: i32 = 0;
const TS_SYN_SENT: i32 = 1;
const TS_SYN_RCVD: i32 = 2;
const TS_ESTAB: i32 = 3;
const TS_FIN_WAIT1: i32 = 4;
const TS_FIN_WAIT2: i32 = 5;
const TS_CLOSE_WAIT: i32 = 6;
const TS_CLOSING: i32 = 7;
const TS_LAST_ACK: i32 = 8;
const TS_TIME_WAIT: i32 = 9;
const TS_LISTEN: i32 = 10;

const TCP_RXBUF: usize = 4096;
const TCP_TXBUF: usize = 1536;
const TCP_MSS: i32 = 1460;
const TCP_RETRIES: i32 = 6;
const TCP_RTO_MS_BASE: u64 = 250;
const TCP_TW_MS: u64 = 2000;

const TCP_F_FIN: u8 = 0x01;
const TCP_F_SYN: u8 = 0x02;
const TCP_F_RST: u8 = 0x04;
const TCP_F_PSH: u8 = 0x08;
const TCP_F_ACK: u8 = 0x10;

#[no_mangle] pub static t_state: KernelCell<i32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_rip: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_myip: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_rport: KernelCell<u16> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_lport: KernelCell<u16> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_iss: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_snd_una: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_snd_nxt: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_rcv_nxt: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
static t_peer_wnd: KernelCell<u16> = KernelCell(UnsafeCell::new(0));
static t_rx: KernelCell<[u8; TCP_RXBUF]> = KernelCell(UnsafeCell::new([0; TCP_RXBUF]));
#[no_mangle] pub static t_rx_head: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
#[no_mangle] pub static t_rx_len: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
static t_txseg: KernelCell<[u8; TCP_TXBUF]> = KernelCell(UnsafeCell::new([0; TCP_TXBUF]));
static t_txlen: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
static t_retries: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
static t_timer_start: KernelCell<u64> = KernelCell(UnsafeCell::new(0));
static t_tw_start: KernelCell<u64> = KernelCell(UnsafeCell::new(0));
static t_seq_synack: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
static t_listen_port: KernelCell<u16> = KernelCell(UnsafeCell::new(0));
static t_fin_queued: KernelCell<c_int> = KernelCell(UnsafeCell::new(0));
static t_fin_seq: KernelCell<u32> = KernelCell(UnsafeCell::new(0));
static SEG: KernelCell<[u8; 20 + 1460]> = KernelCell(UnsafeCell::new([0; 20 + 1460]));

extern "C" {
    fn ip_send_tcp(dst_ip: u32, seg: *const u8, len: c_int) -> c_int;
    fn net_poll();
    fn net_my_ip() -> u32;
    static tick: u64;
}

#[inline(always)] unsafe fn state() -> i32 { *t_state.0.get() }
#[inline(always)] unsafe fn set_state(v: i32) { *t_state.0.get() = v; }
#[inline(always)] unsafe fn rx_head() -> i32 { *t_rx_head.0.get() }
#[inline(always)] unsafe fn set_rx_head(v: i32) { *t_rx_head.0.get() = v; }
#[inline(always)] unsafe fn rx_len() -> i32 { *t_rx_len.0.get() }
#[inline(always)] unsafe fn set_rx_len(v: i32) { *t_rx_len.0.get() = v; }
#[inline(always)] unsafe fn txlen() -> i32 { *t_txlen.0.get() }
#[inline(always)] unsafe fn set_txlen(v: i32) { *t_txlen.0.get() = v; }
#[inline(always)] unsafe fn snd_una() -> u32 { *t_snd_una.0.get() }
#[inline(always)] unsafe fn set_snd_una(v: u32) { *t_snd_una.0.get() = v; }
#[inline(always)] unsafe fn snd_nxt() -> u32 { *t_snd_nxt.0.get() }
#[inline(always)] unsafe fn set_snd_nxt(v: u32) { *t_snd_nxt.0.get() = v; }
#[inline(always)] unsafe fn rcv_nxt() -> u32 { *t_rcv_nxt.0.get() }
#[inline(always)] unsafe fn set_rcv_nxt(v: u32) { *t_rcv_nxt.0.get() = v; }
#[inline(always)] unsafe fn rip() -> u32 { *t_rip.0.get() }
#[inline(always)] unsafe fn myip() -> u32 { *t_myip.0.get() }
#[inline(always)] unsafe fn rport() -> u16 { *t_rport.0.get() }
#[inline(always)] unsafe fn lport() -> u16 { *t_lport.0.get() }
#[inline(always)] unsafe fn iss() -> u32 { *t_iss.0.get() }
#[inline(always)] unsafe fn tick_v() -> u64 { core::ptr::read_volatile(&tick) }

#[cfg(target_arch = "aarch64")]
#[inline(always)]
fn tcp_cnt() -> u64 {
    let v: u64;
    unsafe { core::arch::asm!("mrs {0}, cntpct_el0", out(reg) v); }
    v
}
#[cfg(target_arch = "aarch64")]
#[inline(always)]
fn tcp_freq() -> u64 {
    let v: u64;
    unsafe { core::arch::asm!("mrs {0}, cntfrq_el0", out(reg) v); }
    v
}
#[cfg(not(target_arch = "aarch64"))]
extern "C" {
    fn cnt_read() -> u64;
    fn cnt_freq() -> u64;
}
#[cfg(not(target_arch = "aarch64"))]
#[inline(always)]
fn tcp_cnt() -> u64 { unsafe { cnt_read() } }
#[cfg(not(target_arch = "aarch64"))]
#[inline(always)]
fn tcp_freq() -> u64 { unsafe { cnt_freq() } }

#[inline(always)]
fn get16(p: *const u8) -> u16 { unsafe { ((*p as u16) << 8) | (*p.add(1) as u16) } }
#[inline(always)]
fn put16(p: *mut u8, v: u16) { unsafe { *p = (v >> 8) as u8; *p.add(1) = v as u8; } }
#[inline(always)]
fn get32(p: *const u8) -> u32 {
    unsafe { ((*p as u32) << 24) | ((*p.add(1) as u32) << 16) | ((*p.add(2) as u32) << 8) | (*p.add(3) as u32) }
}
#[inline(always)]
fn put32(p: *mut u8, v: u32) {
    unsafe { *p = (v >> 24) as u8; *p.add(1) = (v >> 16) as u8; *p.add(2) = (v >> 8) as u8; *p.add(3) = v as u8; }
}
#[inline(always)]
unsafe fn mcpy(d: *mut u8, s: *const u8, n: usize) { if n > 0 { core::ptr::copy(s, d, n); } }
#[inline(always)]
fn seq_lt(a: u32, b: u32) -> bool { (a.wrapping_sub(b) as i32) < 0 }
#[inline(always)]
fn seq_le(a: u32, b: u32) -> bool { (a.wrapping_sub(b) as i32) <= 0 }

#[no_mangle]
pub unsafe extern "C" fn tcp_cksum(src: u32, dst: u32, seg: *const u8, len: c_int) -> u16 {
    let mut s: u32 = 0;
    s = s.wrapping_add((src >> 16) & 0xffff); s = s.wrapping_add(src & 0xffff);
    s = s.wrapping_add((dst >> 16) & 0xffff); s = s.wrapping_add(dst & 0xffff);
    s = s.wrapping_add(IPPROTO_TCP_); s = s.wrapping_add(len as u32);
    let mut i: c_int = 0;
    while i + 1 < len {
        let w = ((*seg.add(i as usize) as u32) << 8) | (*seg.add((i + 1) as usize) as u32);
        s = s.wrapping_add(w);
        i += 2;
    }
    if i < len { s = s.wrapping_add((*seg.add(i as usize) as u32) << 8); }
    while (s >> 16) != 0 { s = (s & 0xffff).wrapping_add(s >> 16); }
    !(s as u16)
}

unsafe fn send_seg(seq: u32, ack: u32, flags: u8, data: *const u8, dlen: c_int,
                   dstip: u32, dport: u16, sport: u16, myipv: u32) -> c_int {
    if dlen < 0 || dlen > TCP_MSS { return -1; }
    let seg = (*SEG.0.get()).as_mut_ptr();
    put16(seg, sport);
    put16(seg.add(2), dport);
    put32(seg.add(4), seq);
    put32(seg.add(8), ack);
    *seg.add(12) = 5 << 4;
    *seg.add(13) = flags;
    let adv: u16 = if rx_len() >= TCP_RXBUF as i32 { 0 } else { (TCP_RXBUF as i32 - rx_len()) as u16 };
    put16(seg.add(14), if TCP_RXBUF > 65535 { 65535 } else { adv });
    put16(seg.add(16), 0);
    put16(seg.add(18), 0);
    if dlen != 0 { mcpy(seg.add(20), data, dlen as usize); }
    put16(seg.add(16), tcp_cksum(myipv, dstip, seg, 20 + dlen));
    ip_send_tcp(dstip, seg, 20 + dlen)
}

#[no_mangle]
pub extern "C" fn tcp_available() -> c_int { unsafe { rx_len() } }
#[no_mangle]
pub extern "C" fn tcp_state() -> c_int { unsafe { state() } }
#[no_mangle]
pub extern "C" fn tcp_established() -> c_int { unsafe { if state() == TS_ESTAB { 1 } else { 0 } } }

unsafe fn tcp_reset_state() {
    set_state(TS_CLOSED);
    set_rx_head(0); set_rx_len(0);
    set_txlen(0);
    *t_timer_start.0.get() = 0;
    *t_retries.0.get() = 0;
    *t_fin_queued.0.get() = 0;
}

#[no_mangle]
pub unsafe extern "C" fn tcp_connect(ip: u32, port: u16, timeout_ms: c_int) -> c_int {
    *t_myip.0.get() = net_my_ip();
    if myip() == 0 { return -3; }
    *t_rip.0.get() = ip; *t_rport.0.get() = port;
    *t_lport.0.get() = (40000 + (tcp_cnt() % 20000)) as u16;
    *t_iss.0.get() = (tcp_cnt() ^ (tcp_cnt() >> 17)) as u32;
    let iv = iss();
    set_snd_una(iv); set_snd_nxt(iv);
    set_rcv_nxt(0);
    set_rx_head(0); set_rx_len(0);
    set_txlen(0);
    *t_retries.0.get() = 0;
    *t_fin_queued.0.get() = 0;
    set_state(TS_SYN_SENT);

    let freq = tcp_freq();
    let deadline = tcp_cnt().wrapping_add(freq.wrapping_mul(timeout_ms as i64 as u64) / 1000);
    let mut sent = 0i32;
    let mut last_send: u64 = 0;
    while state() == TS_SYN_SENT {
        if sent == 0 || tcp_cnt().wrapping_sub(last_send) > freq.wrapping_mul(TCP_RTO_MS_BASE * 2) / 1000 {
            send_seg(iss(), 0, TCP_F_SYN, core::ptr::null(), 0, rip(), rport(), lport(), myip());
            last_send = tcp_cnt();
            let r = *t_retries.0.get() + 1;
            *t_retries.0.get() = r;
            if r > TCP_RETRIES { tcp_reset_state(); return -1; }
            sent = 1;
        }
        net_poll();
        if state() != TS_SYN_SENT && state() != TS_ESTAB { tcp_reset_state(); return -2; }
        if tcp_cnt() > deadline { tcp_reset_state(); return -4; }
    }
    if state() == TS_ESTAB { 0 } else { -1 }
}

#[no_mangle]
pub unsafe extern "C" fn tcp_send(buf: *const c_void, len: c_int) -> c_int {
    if state() != TS_ESTAB { return -1; }
    if len <= 0 { return 0; }
    let mut len = len;
    if len > TCP_MSS { len = TCP_MSS; }
    if buf.is_null() { return -1; }
    let tx = (*t_txseg.0.get()).as_mut_ptr();
    mcpy(tx, buf as *const u8, len as usize);
    set_txlen(len);
    let base = snd_nxt();
    set_snd_nxt(base.wrapping_add(txlen() as u32));
    let freq = tcp_freq();
    *t_retries.0.get() = 0;
    loop {
        send_seg(base, rcv_nxt(), TCP_F_ACK | TCP_F_PSH, tx, txlen(), rip(), rport(), lport(), myip());
        let dl = tcp_cnt().wrapping_add(freq.wrapping_mul(TCP_RTO_MS_BASE) / 1000);
        while tcp_cnt() < dl {
            net_poll();
            if snd_una() == base.wrapping_add(txlen() as u32) || rx_len() > 0 { set_txlen(0); return len; }
            if state() != TS_ESTAB { return -1; }
        }
        let r = *t_retries.0.get() + 1;
        *t_retries.0.get() = r;
        if r > TCP_RETRIES { set_txlen(0); tcp_reset_state(); return -2; }
    }
}

#[no_mangle]
pub unsafe extern "C" fn tcp_recv(buf: *mut c_void, max: c_int, timeout_ms: c_int) -> c_int {
    if max < 0 { return -1; }
    let freq = tcp_freq();
    let deadline = tcp_cnt().wrapping_add(freq.wrapping_mul(timeout_ms as i64 as u64) / 1000);
    while rx_len() == 0 {
        if state() == TS_CLOSED { return -1; }
        /* 对端 FIN 已到且接收缓冲空：返回 0 表示 EOF，不再死等超时 */
        if state() == TS_CLOSE_WAIT { return 0; }
        net_poll();
        if rx_len() == 0 && tcp_cnt() > deadline { return 0; }
    }
    let n = if rx_len() < max { rx_len() } else { max };
    let rx = (*t_rx.0.get()).as_mut_ptr();
    if n > 0 && !buf.is_null() { mcpy(buf as *mut u8, rx.add(rx_head() as usize), n as usize); }
    set_rx_head(rx_head() + n);
    set_rx_len(rx_len() - n);
    if rx_len() == 0 { set_rx_head(0); }
    else if rx_head() > 0 {
        let h = rx_head() as usize;
        let l = rx_len() as usize;
        core::ptr::copy(rx.add(h), rx, l);
        set_rx_head(0);
    }
    if n > 0 && state() == TS_ESTAB {
        send_seg(snd_nxt(), rcv_nxt(), TCP_F_ACK, core::ptr::null(), 0, rip(), rport(), lport(), myip());
    }
    n
}

#[no_mangle]
pub unsafe extern "C" fn tcp_close() {
    if state() == TS_ESTAB || state() == TS_CLOSE_WAIT {
        let seq = snd_nxt();
        send_seg(seq, rcv_nxt(), TCP_F_FIN | TCP_F_ACK, core::ptr::null(), 0, rip(), rport(), lport(), myip());
        set_snd_nxt(seq.wrapping_add(1));
        set_state(if state() == TS_CLOSE_WAIT { TS_LAST_ACK } else { TS_FIN_WAIT1 });
        let freq = tcp_freq();
        let dl = tcp_cnt().wrapping_add(freq / 2);
        while tcp_cnt() < dl {
            net_poll();
            if state() == TS_CLOSED || state() == TS_TIME_WAIT { break; }
        }
    }
    tcp_reset_state();
}

unsafe fn tcp_fin_take() {
    *t_fin_queued.0.get() = 0;
    set_rcv_nxt(rcv_nxt().wrapping_add(1));
    send_seg(snd_nxt(), rcv_nxt(), TCP_F_ACK, core::ptr::null(), 0, rip(), rport(), lport(), myip());
    if state() == TS_ESTAB {
        set_state(TS_CLOSE_WAIT);
    } else if state() == TS_FIN_WAIT2 {
        set_state(TS_TIME_WAIT);
        *t_tw_start.0.get() = tick_v();
    } else if state() == TS_FIN_WAIT1 {
        set_state(TS_CLOSING);
    }
}

#[no_mangle]
pub unsafe extern "C" fn tcp_rx(ip: *const u8, iplen: c_int) {
    if iplen < 20 || ip.is_null() { return; }
    let ihl = ((*ip & 0x0f) as c_int) * 4;
    if iplen < ihl + 20 { return; }
    let seg = ip.add(ihl as usize);
    let slen = iplen - ihl;
    let sport = get16(seg);
    let dport = get16(seg.add(2));
    let seq = get32(seg.add(4));
    let ack = get32(seg.add(8));
    let doff = ((*seg.add(12) >> 4) as c_int) * 4;
    let flags = *seg.add(13);
    if doff < 20 || slen < doff { return; }
    if tcp_cksum(get32(ip.add(12)), get32(ip.add(16)), seg, slen) != 0 { return; }
    let dlen = slen - doff;
    let data = seg.add(doff as usize);
    let wnd = get16(seg.add(14));

    if (flags & TCP_F_RST) != 0 {
        if state() != TS_CLOSED && sport == rport() { tcp_reset_state(); }
        return;
    }

    if state() == TS_LISTEN && dport == *t_listen_port.0.get() && (flags & TCP_F_SYN) != 0 {
        *t_rip.0.get() = get32(ip.add(12));
        *t_rport.0.get() = sport;
        *t_myip.0.get() = get32(ip.add(16));
        *t_lport.0.get() = *t_listen_port.0.get();
        *t_iss.0.get() = (tcp_cnt() ^ (tcp_cnt() >> 19)) as u32;
        set_rcv_nxt(seq.wrapping_add(1));
        let iv = iss();
        set_snd_una(iv); set_snd_nxt(iv);
        *t_seq_synack.0.get() = seq;
        set_rx_head(0); set_rx_len(0);
        *t_fin_queued.0.get() = 0;
        send_seg(iss(), rcv_nxt(), TCP_F_SYN | TCP_F_ACK, core::ptr::null(), 0, rip(), rport(), lport(), myip());
        set_snd_nxt(iss().wrapping_add(1));
        set_state(TS_SYN_RCVD);
        return;
    }
    if state() == TS_CLOSED || state() == TS_LISTEN { return; }
    if sport != rport() || dport != lport() { return; }
    *t_peer_wnd.0.get() = wnd;

    if state() == TS_SYN_SENT {
        if (flags & (TCP_F_SYN | TCP_F_ACK)) == (TCP_F_SYN | TCP_F_ACK) && ack == iss().wrapping_add(1) {
            set_rcv_nxt(seq.wrapping_add(1));
            let v = iss().wrapping_add(1);
            set_snd_una(v); set_snd_nxt(v);
            send_seg(snd_nxt(), rcv_nxt(), TCP_F_ACK, core::ptr::null(), 0, rip(), rport(), lport(), myip());
            set_state(TS_ESTAB);
            return;
        }
        if (flags & TCP_F_RST) != 0 { tcp_reset_state(); return; }
        return;
    }
    if state() == TS_SYN_RCVD {
        if (flags & TCP_F_ACK) != 0 && ack == iss().wrapping_add(1) { set_state(TS_ESTAB); }
        else { return; }
    }

    if (flags & TCP_F_ACK) != 0 {
        if seq_le(snd_una(), ack) && seq_le(ack, snd_nxt()) { set_snd_una(ack); }
        if state() == TS_FIN_WAIT1 {
            if ack == snd_nxt() { set_state(TS_FIN_WAIT2); }
        } else if state() == TS_LAST_ACK {
            if ack == snd_nxt() { tcp_reset_state(); return; }
        } else if state() == TS_CLOSING {
            if ack == snd_nxt() { set_state(TS_TIME_WAIT); *t_tw_start.0.get() = tick_v(); }
        }
    }

    let mut in_order = false;
    if dlen > 0 {
        if seq == rcv_nxt() {
            in_order = true;
            if rx_head() > 0 && rx_len() > 0 {
                let rx = (*t_rx.0.get()).as_mut_ptr();
                let h = rx_head() as usize;
                let l = rx_len() as usize;
                core::ptr::copy(rx.add(h), rx, l);
                set_rx_head(0);
            }
            let space = TCP_RXBUF as i32 - rx_len();
            let n = if dlen < space { dlen } else { space };
            if n > 0 {
                let rx = (*t_rx.0.get()).as_mut_ptr();
                mcpy(rx.add(rx_len() as usize), data, n as usize);
                set_rx_len(rx_len() + n);
                set_rcv_nxt(rcv_nxt().wrapping_add(n as u32));
            }
            send_seg(snd_nxt(), rcv_nxt(), TCP_F_ACK, core::ptr::null(), 0, rip(), rport(), lport(), myip());
        } else if seq_lt(seq, rcv_nxt()) {
            send_seg(snd_nxt(), rcv_nxt(), TCP_F_ACK, core::ptr::null(), 0, rip(), rport(), lport(), myip());
        } else {
            send_seg(snd_nxt(), rcv_nxt(), TCP_F_ACK, core::ptr::null(), 0, rip(), rport(), lport(), myip());
        }
    }

    if (flags & TCP_F_FIN) != 0 {
        let fin_seq = seq.wrapping_add(dlen as u32);
        if fin_seq == rcv_nxt() {
            tcp_fin_take();
        } else if in_order && seq_lt(rcv_nxt(), fin_seq) {
            *t_fin_queued.0.get() = 1;
            *t_fin_seq.0.get() = fin_seq;
        }
    }
    if *t_fin_queued.0.get() != 0 && rcv_nxt() == *t_fin_seq.0.get() {
        tcp_fin_take();
    }
}

#[no_mangle]
pub unsafe extern "C" fn tcp_tick() {
    if state() == TS_TIME_WAIT && tick_v().wrapping_sub(*t_tw_start.0.get()).wrapping_mul(100) > TCP_TW_MS {
        tcp_reset_state();
    }
}

#[no_mangle]
pub unsafe extern "C" fn tcp_listen(port: u16) -> c_int {
    *t_myip.0.get() = net_my_ip();
    if myip() == 0 { return -1; }
    *t_listen_port.0.get() = port;
    set_state(TS_LISTEN);
    0
}

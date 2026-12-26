/* ============================================================================
 * rust/keyboard.rs —— 键盘输入核心（USB HID boot 报告 + virtio-input 键码）
 * ----------------------------------------------------------------------------
 * 重写要点（用户反馈「键盘太难用」）：
 *   - 统一 USB HID（xHCI）与 virtio-input 两套各自为政的键位映射；
 *   - 修饰键完整状态（左右 Shift/Ctrl/Alt/GUI）+ CapsLock + NumLock；
 *   - 小键盘、方向键、Home/End/PgUp/PgDn/Insert/Delete、F1~F12；
 *   - 自动重复：按住 500ms 后每 40ms 重复一次（仅可重复键）；
 *   - 输出仍走 kbd_feed() 字节流（与串口 shell/终端/gfxterm 兼容），
 *     特殊键发标准 xterm 序列；带修饰的导航键发 ESC[1;<m>X 形式。
 * 宿主测试：test_keyboard_host.c（rust/build_rust.sh 每次构建强制跑）。
 * ==========================================================================*/
#![allow(dead_code)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int};
use crate::KernelCell;

const MAX_DEV: usize = 4;

const REPEAT_DELAY_US: u64 = 500_000;
const REPEAT_INTERVAL_US: u64 = 40_000;

extern "C" {
    fn kbd_feed(c: c_char);
    fn desktop_hotkey_exit();
    fn desktop_hotkey_shot();
}

#[derive(Clone, Copy)]
struct Mods {
    shift: bool,
    ctrl: bool,
    alt: bool,
    gui: bool,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum K {
    None,
    /* (未按 Shift 的字符, 按住 Shift 的字符) */
    Char(u8, u8),
    Enter,
    Esc,
    Backspace,
    Tab,
    Left,
    Right,
    Up,
    Down,
    Home,
    End,
    PgUp,
    PgDn,
    Delete,
    Insert,
    Caps,
    Num,
    F(u8),
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Pad {
    K0, K1, K2, K3, K4, K5, K6, K7, K8, K9,
    Dot, Slash, Star, Minus, Plus, Enter,
}

struct State {
    hid_keys: [[u8; 6]; MAX_DEV],
    hid_mods: [u8; MAX_DEV],
    vin_held: [u8; 32], /* 256 个 Linux 键码的按下位图 */
    caps: bool,
    num: bool,
    rep_src: u8,  /* 0 无 / 1 HID / 2 virtio */
    rep_dev: u8,
    rep_code: u32,
    rep_next_us: u64,
    now_us: u64,
}

impl State {
    const fn new() -> State {
        State {
            hid_keys: [[0; 6]; MAX_DEV],
            hid_mods: [0; MAX_DEV],
            vin_held: [0; 32],
            caps: false,
            num: true, /* 默认数字小键盘直接出数字 */
            rep_src: 0,
            rep_dev: 0,
            rep_code: 0,
            rep_next_us: 0,
            now_us: 0,
        }
    }
}

static STATE: KernelCell<State> = KernelCell(UnsafeCell::new(State::new()));

#[inline]
fn vin_held(st: &State, code: u32) -> bool {
    if code >= 256 {
        return false;
    }
    (st.vin_held[(code >> 3) as usize] & (1u8 << (code & 7))) != 0
}

fn eff_mods(st: &State) -> Mods {
    let mut b: u8 = 0;
    for i in 0..MAX_DEV {
        b |= st.hid_mods[i];
    }
    Mods {
        ctrl: (b & 0x11) != 0 || vin_held(st, 29) || vin_held(st, 97),
        shift: (b & 0x22) != 0 || vin_held(st, 42) || vin_held(st, 54),
        alt: (b & 0x44) != 0 || vin_held(st, 56) || vin_held(st, 100),
        gui: (b & 0x88) != 0 || vin_held(st, 125) || vin_held(st, 126),
    }
}

/* ---------- 键位表 ---------- */

fn hid_letter(u: u8) -> K {
    let idx = (u - 0x04) as u8;
    K::Char(b'a' + idx, b'A' + idx)
}

fn disp(c: u8) -> K {
    const B: &[u8; 10] = b"1234567890";
    const S: &[u8; 10] = b"!@#$%^&*()";
    let i = (c - 0x1e) as usize;
    K::Char(B[i], S[i])
}

fn vin_digit(code: u32) -> K {
    const B: &[u8; 10] = b"1234567890";
    const S: &[u8; 10] = b"!@#$%^&*()";
    let i = (code - 2) as usize;
    K::Char(B[i], S[i])
}

/* 小键盘：numlock / Shift 决定出数字还是导航；* / - + 始终是运算符 */
fn pad_k(p: Pad, num: bool, shift: bool) -> K {
    let nav = num == shift;
    match p {
        Pad::Enter => K::Enter,
        Pad::Slash => K::Char(b'/', b'/'),
        Pad::Star => K::Char(b'*', b'*'),
        Pad::Minus => K::Char(b'-', b'-'),
        Pad::Plus => K::Char(b'+', b'+'),
        Pad::Dot => {
            if nav {
                K::Delete
            } else {
                K::Char(b'.', b'.')
            }
        }
        Pad::K0 => {
            if nav {
                K::Insert
            } else {
                K::Char(b'0', b'0')
            }
        }
        Pad::K1 => {
            if nav {
                K::End
            } else {
                K::Char(b'1', b'1')
            }
        }
        Pad::K2 => {
            if nav {
                K::Down
            } else {
                K::Char(b'2', b'2')
            }
        }
        Pad::K3 => {
            if nav {
                K::PgDn
            } else {
                K::Char(b'3', b'3')
            }
        }
        Pad::K4 => {
            if nav {
                K::Left
            } else {
                K::Char(b'4', b'4')
            }
        }
        Pad::K5 => {
            if nav {
                K::None
            } else {
                K::Char(b'5', b'5')
            }
        }
        Pad::K6 => {
            if nav {
                K::Right
            } else {
                K::Char(b'6', b'6')
            }
        }
        Pad::K7 => {
            if nav {
                K::Home
            } else {
                K::Char(b'7', b'7')
            }
        }
        Pad::K8 => {
            if nav {
                K::Up
            } else {
                K::Char(b'8', b'8')
            }
        }
        Pad::K9 => {
            if nav {
                K::PgUp
            } else {
                K::Char(b'9', b'9')
            }
        }
    }
}

fn hid_pad(u: u8) -> Option<Pad> {
    Some(match u {
        0x54 => Pad::Slash,
        0x55 => Pad::Star,
        0x56 => Pad::Minus,
        0x57 => Pad::Plus,
        0x58 => Pad::Enter,
        0x59 => Pad::K1,
        0x5a => Pad::K2,
        0x5b => Pad::K3,
        0x5c => Pad::K4,
        0x5d => Pad::K5,
        0x5e => Pad::K6,
        0x5f => Pad::K7,
        0x60 => Pad::K8,
        0x61 => Pad::K9,
        0x62 => Pad::K0,
        0x63 => Pad::Dot,
        _ => return None,
    })
}

fn decode_hid(u: u8, num: bool, shift: bool) -> K {
    if let Some(p) = hid_pad(u) {
        return pad_k(p, num, shift);
    }
    match u {
        0x04..=0x1d => hid_letter(u),
        0x1e..=0x27 => disp(u),
        0x28 => K::Enter,
        0x29 => K::Esc,
        0x2a => K::Backspace,
        0x2b => K::Tab,
        0x2c => K::Char(b' ', b' '),
        0x2d => K::Char(b'-', b'_'),
        0x2e => K::Char(b'=', b'+'),
        0x2f => K::Char(b'[', b'{'),
        0x30 => K::Char(b']', b'}'),
        0x31 => K::Char(b'\\', b'|'),
        0x32 => K::Char(b'#', b'~'),
        0x33 => K::Char(b';', b':'),
        0x34 => K::Char(b'\'', b'"'),
        0x35 => K::Char(b'`', b'~'),
        0x36 => K::Char(b',', b'<'),
        0x37 => K::Char(b'.', b'>'),
        0x38 => K::Char(b'/', b'?'),
        0x39 => K::Caps,
        0x3a..=0x45 => K::F(u - 0x39),
        0x49 => K::Insert,
        0x4a => K::Home,
        0x4b => K::PgUp,
        0x4c => K::Delete,
        0x4d => K::End,
        0x4e => K::PgDn,
        0x4f => K::Right,
        0x50 => K::Left,
        0x51 => K::Down,
        0x52 => K::Up,
        0x53 => K::Num,
        0x64 => K::Char(b'\\', b'|'),
        _ => K::None,
    }
}

fn vin_pad(code: u32) -> Option<Pad> {
    Some(match code {
        71 => Pad::K7,
        72 => Pad::K8,
        73 => Pad::K9,
        74 => Pad::Minus,
        75 => Pad::K4,
        76 => Pad::K5,
        77 => Pad::K6,
        78 => Pad::Plus,
        79 => Pad::K1,
        80 => Pad::K2,
        81 => Pad::K3,
        82 => Pad::K0,
        83 => Pad::Dot,
        96 => Pad::Enter,
        98 => Pad::Slash,
        _ => return None,
    })
}

fn decode_vin(code: u32, num: bool, shift: bool) -> K {
    if let Some(p) = vin_pad(code) {
        return pad_k(p, num, shift);
    }
    match code {
        1 => K::Esc,
        2..=11 => vin_digit(code),
        12 => K::Char(b'-', b'_'),
        13 => K::Char(b'=', b'+'),
        14 => K::Backspace,
        15 => K::Tab,
        16..=25 => {
            let i = (code - 16) as u8;
            K::Char(b'q' + i, b'Q' + i)
        }
        26 => K::Char(b'[', b'{'),
        27 => K::Char(b']', b'}'),
        28 => K::Enter,
        30..=38 => {
            let i = (code - 30) as u8;
            K::Char(b'a' + i, b'A' + i)
        }
        39 => K::Char(b';', b':'),
        40 => K::Char(b'\'', b'"'),
        41 => K::Char(b'`', b'~'),
        43 => K::Char(b'\\', b'|'),
        44..=50 => {
            /* Linux 底行是 z x c v b n m，不是字母顺序 */
            const ROW: &[u8; 7] = b"zxcvbnm";
            let lo = ROW[(code - 44) as usize];
            K::Char(lo, lo - 32)
        }
        51 => K::Char(b',', b'<'),
        52 => K::Char(b'.', b'>'),
        53 => K::Char(b'/', b'?'),
        57 => K::Char(b' ', b' '),
        58 => K::Caps,
        59..=68 => K::F((code - 58) as u8),
        69 => K::Num,
        87 => K::F(11),
        88 => K::F(12),
        102 => K::Home,
        103 => K::Up,
        104 => K::PgUp,
        105 => K::Left,
        106 => K::Right,
        107 => K::End,
        108 => K::Down,
        109 => K::PgDn,
        110 => K::Insert,
        111 => K::Delete,
        _ => K::None,
    }
}

/* ---------- 输出 ---------- */

unsafe fn feed(b: u8) {
    kbd_feed(b as c_char);
}

unsafe fn feed_seq(s: &[u8]) {
    for &b in s {
        feed(b);
    }
}

fn mod_param(m: Mods) -> u8 {
    1 + (m.shift as u8) + ((m.alt as u8) << 1) + ((m.ctrl as u8) << 2)
}

unsafe fn emit_csi_final(fin: u8, m: Mods) {
    let n = mod_param(m);
    feed(27);
    feed(b'[');
    if n != 1 {
        feed(b'1');
        feed(b';');
        feed(b'0' + n);
    }
    feed(fin);
}

unsafe fn emit_csi_tilde(code: u8, m: Mods) {
    let n = mod_param(m);
    feed(27);
    feed(b'[');
    feed(b'0' + code);
    if n != 1 {
        feed(b';');
        feed(b'0' + n);
    }
    feed(b'~');
}

/* 返回该键是否可自动重复 */
fn emit_key(k: K, m: Mods, caps: bool) -> bool {
    match k {
        K::None => false,
        K::Char(base, shifted) => {
            let ch = if base.is_ascii_lowercase() {
                if caps ^ m.shift {
                    base - 32
                } else {
                    base
                }
            } else if m.shift {
                shifted
            } else {
                base
            };
            if m.ctrl {
                let low = ch.to_ascii_lowercase();
                let ctrl: u8 = match low {
                    b'a'..=b'z' => low - b'a' + 1,
                    b'@' => 0,
                    b'[' => 27,
                    b'\\' => 28,
                    b']' => 29,
                    b'^' => 30,
                    b'_' => 31,
                    _ => 0xff,
                };
                if ctrl != 0xff {
                    unsafe { feed(ctrl) };
                    return true;
                }
            }
            unsafe { feed(ch) };
            true
        }
        K::Enter => {
            unsafe { feed(b'\n') };
            true
        }
        K::Esc => {
            unsafe { feed(27) };
            false
        }
        K::Backspace => {
            unsafe { feed(8) };
            true
        }
        K::Tab => {
            if m.shift {
                unsafe { feed_seq(b"\x1b[Z") };
            } else {
                unsafe { feed(b'\t') };
            }
            true
        }
        K::Left | K::Right | K::Up | K::Down => {
            let fin = match k {
                K::Left => b'D',
                K::Right => b'C',
                K::Up => b'A',
                _ => b'B',
            };
            unsafe { emit_csi_final(fin, m) };
            true
        }
        K::Home | K::End => {
            let fin = if k == K::Home { b'H' } else { b'F' };
            unsafe { emit_csi_final(fin, m) };
            true
        }
        K::Delete => {
            unsafe { emit_csi_tilde(3, m) };
            true
        }
        K::Insert => {
            unsafe { emit_csi_tilde(2, m) };
            true
        }
        K::PgUp => {
            unsafe { emit_csi_tilde(5, m) };
            true
        }
        K::PgDn => {
            unsafe { emit_csi_tilde(6, m) };
            true
        }
        K::Caps | K::Num => false,
        K::F(n) => {
            if n == 1 && m.ctrl && m.shift {
                unsafe { desktop_hotkey_exit() };
                return false;
            }
            if n == 12 {
                if !m.ctrl && !m.shift {
                    unsafe { desktop_hotkey_shot() };
                }
                return false;
            }
            match n {
                1 => unsafe { feed_seq(b"\x1bOP") },
                2 => unsafe { feed_seq(b"\x1bOQ") },
                3 => unsafe { feed_seq(b"\x1bOR") },
                4 => unsafe { feed_seq(b"\x1bOS") },
                5 => unsafe { feed_seq(b"\x1b[15~") },
                6 => unsafe { feed_seq(b"\x1b[17~") },
                7 => unsafe { feed_seq(b"\x1b[18~") },
                8 => unsafe { feed_seq(b"\x1b[19~") },
                9 => unsafe { feed_seq(b"\x1b[20~") },
                10 => unsafe { feed_seq(b"\x1b[21~") },
                11 => unsafe { feed_seq(b"\x1b[23~") },
                _ => {}
            }
            false
        }
    }
}

/* ---------- 按下 / 重复 ---------- */

unsafe fn hid_press(dev: usize, usage: u8) {
    let st = &mut *STATE.0.get();
    if usage == 0x39 {
        st.caps = !st.caps;
        return;
    }
    if usage == 0x53 {
        st.num = !st.num;
        return;
    }
    let m = eff_mods(st);
    let k = decode_hid(usage, st.num, m.shift);
    if k == K::None {
        return;
    }
    let rep = emit_key(k, m, st.caps);
    if rep {
        st.rep_src = 1;
        st.rep_dev = dev as u8;
        st.rep_code = usage as u32;
        st.rep_next_us = st.now_us.wrapping_add(REPEAT_DELAY_US);
    }
}

#[no_mangle]
pub unsafe extern "C" fn kbd_core_reset() {
    let st = &mut *STATE.0.get();
    *st = State::new();
}

#[no_mangle]
pub unsafe extern "C" fn kbd_core_hid_report(dev: c_int, rep: *const u8) {
    if rep.is_null() || dev < 0 || dev as usize >= MAX_DEV {
        return;
    }
    let dev = dev as usize;
    let r = core::slice::from_raw_parts(rep, 8);
    let st = &mut *STATE.0.get();

    let mut newk = [0u8; 6];
    for i in 0..6 {
        newk[i] = r[2 + i];
    }
    let old = st.hid_keys[dev];

    /* 松开检测：旧报告里有的键在新报告里没了 */
    for i in 0..6 {
        let ok = old[i];
        if ok == 0 || ok == 1 {
            continue;
        }
        if !newk.contains(&ok)
            && st.rep_src == 1
            && st.rep_dev == dev as u8
            && st.rep_code == ok as u32
        {
            st.rep_src = 0;
        }
    }

    st.hid_mods[dev] = r[0];

    /* 新按下检测（同报告内重复只算一次） */
    let mut accepted = [0u8; 6];
    let mut n_acc = 0usize;
    for i in 0..6 {
        let k = newk[i];
        if k == 0 || k == 1 {
            continue;
        }
        if old.contains(&k) || accepted[..n_acc].contains(&k) {
            continue;
        }
        accepted[n_acc] = k;
        n_acc += 1;
        hid_press(dev, k);
    }
    st.hid_keys[dev] = newk;
}

#[no_mangle]
pub unsafe extern "C" fn kbd_core_vin_key(code: c_int, value: c_int) {
    if code < 0 || code >= 256 {
        return;
    }
    let code = code as u32;
    let st = &mut *STATE.0.get();
    let idx = (code >> 3) as usize;
    let bit = 1u8 << (code & 7);

    if value == 1 {
        if (st.vin_held[idx] & bit) != 0 {
            return;
        }
        st.vin_held[idx] |= bit;
        if code == 58 {
            st.caps = !st.caps;
            return;
        }
        if code == 69 {
            st.num = !st.num;
            return;
        }
        let m = eff_mods(st);
        let k = decode_vin(code, st.num, m.shift);
        if k == K::None {
            return;
        }
        let rep = emit_key(k, m, st.caps);
        if rep {
            st.rep_src = 2;
            st.rep_dev = 0;
            st.rep_code = code;
            st.rep_next_us = st.now_us.wrapping_add(REPEAT_DELAY_US);
        }
    } else if value == 0 {
        if (st.vin_held[idx] & bit) == 0 {
            return;
        }
        st.vin_held[idx] &= !bit;
        if st.rep_src == 2 && st.rep_code == code {
            st.rep_src = 0;
        }
    }
    /* value == 2（设备端自动重复）忽略：统一由软件重复节拍产生 */
}

#[no_mangle]
pub unsafe extern "C" fn kbd_core_tick(now_us: u64) {
    let st = &mut *STATE.0.get();
    st.now_us = now_us;
    if st.rep_src == 0 || now_us < st.rep_next_us {
        return;
    }
    st.rep_next_us = now_us.wrapping_add(REPEAT_INTERVAL_US);
    let m = eff_mods(st);
    let k = match st.rep_src {
        1 => decode_hid(st.rep_code as u8, st.num, m.shift),
        2 => decode_vin(st.rep_code, st.num, m.shift),
        _ => K::None,
    };
    if k != K::None {
        let _ = emit_key(k, m, st.caps);
    }
}

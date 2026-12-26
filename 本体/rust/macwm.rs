/* ============================================================================
 * rust/macwm.rs —— macOS 桌面交互内核（Rust no_std 版）
 * ----------------------------------------------------------------------------
 * 与 rust/baseline/macwm.c 逐函数等价的实现，C 侧 macwm.h 的 27 个函数与
 * mac_defs 符号完全不变，渲染层 macdesktop.c 一行未改。
 *
 * 设计要点（沿用 C 版契约）：
 *   - App 与窗口解耦；全局焦点是 active_app；桌面属于 Finder；
 *   - 全部状态由调用方以 struct mac_state 提供，固定数组、无动态分配；
 *   - 所有定长数组访问走切片，空指针 / 越界索引安全返回而非崩溃；
 *   - 零堆、无 panic 路径，宿主与内核共用同一份代码。
 * ==========================================================================*/
/* 与 macwm.h 枚举一一对应的常量中，部分仅作 ABI 文档保留，不直接参与本模块逻辑 */
#![allow(dead_code)]

use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int};
use core::ptr;

use crate::{KernelCell, RoData};

pub const MA_N: usize = 21;
pub const MAC_NWIN: usize = 12;
pub const MAC_NSPACE: usize = 8;
pub const MA_DEFW: i16 = 560;
pub const MA_DEFH: i16 = 380;
pub const MA_DOCKH: i16 = 62;

pub const MA_FINDER: i32 = 0;
pub const MA_LAUNCHPAD: i32 = 1;
pub const MA_SAFARI: i32 = 2;
pub const MA_NOTES: i32 = 3;
pub const MA_TERMINAL: i32 = 4;
pub const MA_CALC: i32 = 5;
pub const MA_PHOTOS: i32 = 6;
pub const MA_MUSIC: i32 = 7;
pub const MA_SETTINGS: i32 = 8;
pub const MA_MAIL: i32 = 9;
pub const MA_INSTALL: i32 = 10;
pub const MA_CL_OFFICE: i32 = 20;   /* 71.0：星办公（经典桌面 A_OFFICE 托管槽位） */

pub const MW_NORMAL: u8 = 1;
pub const MW_MIN: u8 = 2;
pub const MW_FULL: u8 = 3;
pub const MST_DESKTOP: u8 = 0;
pub const MST_FULL: u8 = 1;
pub const MMS_APPLE: i32 = 1;
pub const MMS_APP: i32 = 2;

pub const ME_LAUNCH: i32 = 1;
pub const ME_QUIT: i32 = 2;
pub const ME_ACTIVATE: i32 = 3;
pub const ME_HIDE: i32 = 4;
pub const ME_NEWWIN: i32 = 5;
pub const ME_FOCUSWIN: i32 = 6;
pub const ME_CLOSEWIN: i32 = 7;
pub const ME_MINWIN: i32 = 8;
pub const ME_RESTOREWIN: i32 = 9;
pub const ME_FULLSCREEN: i32 = 10;
pub const ME_ZOOM: i32 = 11;
pub const ME_DOCKCLICK: i32 = 12;
pub const ME_DOCKRESTORE: i32 = 13;
pub const ME_DOCKADD: i32 = 14;
pub const ME_DOCKREMOVE: i32 = 15;
pub const ME_CMDTAB: i32 = 16;
pub const ME_CLICKDESKTOP: i32 = 17;
pub const ME_MENUOPEN: i32 = 18;
pub const ME_MENUCLICK: i32 = 19;
pub const ME_SPOTLIGHT_TOGGLE: i32 = 20;
pub const ME_LAUNCHPAD: i32 = 21;
pub const ME_SPACE: i32 = 22;
pub const ME_FORCEQUIT: i32 = 23;

pub const MACT_SETTINGS: i32 = 2;
pub const MACT_FORCEQUIT: i32 = 4;
pub const MACT_NEWWINDOW: i32 = 9;
pub const MACT_CLOSEWINDOW: i32 = 10;
pub const MACT_MINIMIZE: i32 = 11;
pub const MACT_FULLSCREEN: i32 = 12;
pub const MACT_HIDE: i32 = 13;
pub const MACT_QUIT: i32 = 14;
pub const MACT_FRONTALL: i32 = 15;
pub const MACT_FOCUSWIN: i32 = 16;
pub const MACT_SPOTLIGHT: i32 = 17;
pub const MACT_LAUNCHPAD: i32 = 18;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct MacBounds {
    pub x: i16, pub y: i16, pub w: i16, pub h: i16,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct MacAppst {
    pub winmask: u16,
    pub pid: u16,
    pub launch_ts: u16,
    pub running: u8,
    pub hidden: u8,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct MacWin {
    pub b: MacBounds,
    pub restore: MacBounds,
    pub used: u8,
    pub app: u8,
    pub state: u8,
    pub space: u8,
    pub hidden_by_app: u8,
    pub z: u8,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct MacSpace {
    pub winmask: u16,
    pub used: u8,
    pub type_: u8,
    pub app: u8,
}

#[repr(C)]
pub struct MacState {
    pub apps: [MacAppst; MA_N],
    pub wins: [MacWin; MAC_NWIN],
    pub spaces: [MacSpace; MAC_NSPACE],
    pub mru: [u8; MA_N],
    pub mru_n: u8,
    pub dock_mask: u32,
    pub active_app: u8,
    pub focused_win: i16,
    pub cur_space: i16,
    pub seq_pid: u16,
    pub seq_win: u16,
    pub seq_space: u16,
    pub ztop: u8,
    pub menu_open: u8,
    pub menu_which: u8,
    pub menu_app: u8,
    pub spotlight_open: u8,
    pub launchpad_open: u8,
    pub forcequit_open: u8,
    pub t: u16,
    pub last_evt: u8,
    pub scr_w: i16,
    pub scr_h: i16,
}

#[repr(C)]
pub struct MacAppdef {
    pub cn: *const c_char,
    pub en: *const c_char,
    pub menus: *const *const c_char,
    pub nmenu: u8,
    pub persistent: u8,
    pub no_window: u8,
    pub dock_zone: u8,
    pub defw: i16,
    pub defh: i16,
}

/* ---- 菜单表与 App 静态定义（rodata，与 C 版逐字一致） ---- */
static M_NONE: RoData<[*const c_char; 1]> = RoData([ptr::null()]);
static M_FINDER: RoData<[*const c_char; 5]> = RoData([b"File\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"Go\0".as_ptr() as *const c_char, b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);
static M_SAFARI: RoData<[*const c_char; 5]> = RoData([b"File\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"History\0".as_ptr() as *const c_char, b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);
static M_NOTES: RoData<[*const c_char; 4]> = RoData([b"File\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);
static M_TERM: RoData<[*const c_char; 4]> = RoData([b"Shell\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);
static M_CALC: RoData<[*const c_char; 4]> = RoData([b"File\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);
static M_PHOTOS: RoData<[*const c_char; 4]> = RoData([b"File\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);
static M_SET: RoData<[*const c_char; 4]> = RoData([b"File\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);
static M_INST: RoData<[*const c_char; 4]> = RoData([b"File\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);
static M_CL_APP: RoData<[*const c_char; 4]> = RoData([b"File\0".as_ptr() as *const c_char, b"View\0".as_ptr() as *const c_char,
    b"Window\0".as_ptr() as *const c_char, b"Help\0".as_ptr() as *const c_char]);

#[no_mangle]
pub static mac_defs: RoData<[MacAppdef; MA_N]> = RoData([
    MacAppdef { cn: "访达\0".as_bytes().as_ptr() as *const c_char, en: b"Finder\0".as_ptr() as *const c_char, menus: M_FINDER.0.as_ptr(), nmenu: 5, persistent: 1, no_window: 0, dock_zone: 1, defw: 560, defh: 380 },
    MacAppdef { cn: "启动台\0".as_bytes().as_ptr() as *const c_char, en: b"Launchpad\0".as_ptr() as *const c_char, menus: M_NONE.0.as_ptr(), nmenu: 0, persistent: 1, no_window: 1, dock_zone: 1, defw: 0, defh: 0 },
    MacAppdef { cn: "Safari 浏览器\0".as_bytes().as_ptr() as *const c_char, en: b"Safari\0".as_ptr() as *const c_char, menus: M_SAFARI.0.as_ptr(), nmenu: 5, persistent: 0, no_window: 0, dock_zone: 2, defw: 620, defh: 400 },
    MacAppdef { cn: "备忘录\0".as_bytes().as_ptr() as *const c_char, en: b"Notes\0".as_ptr() as *const c_char, menus: M_NOTES.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 520, defh: 380 },
    MacAppdef { cn: "终端\0".as_bytes().as_ptr() as *const c_char, en: b"Terminal\0".as_ptr() as *const c_char, menus: M_TERM.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 560, defh: 360 },
    MacAppdef { cn: "计算器\0".as_bytes().as_ptr() as *const c_char, en: b"Calculator\0".as_ptr() as *const c_char, menus: M_CALC.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 280, defh: 300 },
    MacAppdef { cn: "图片\0".as_bytes().as_ptr() as *const c_char, en: b"Image Viewer\0".as_ptr() as *const c_char, menus: M_PHOTOS.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 600, defh: 400 },
    MacAppdef { cn: b"\0".as_ptr() as *const c_char, en: b"\0".as_ptr() as *const c_char, menus: M_NONE.0.as_ptr(), nmenu: 0, persistent: 0, no_window: 1, dock_zone: 0, defw: 0, defh: 0 },
    MacAppdef { cn: "系统设置\0".as_bytes().as_ptr() as *const c_char, en: b"System Settings\0".as_ptr() as *const c_char, menus: M_SET.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 520, defh: 380 },
    MacAppdef { cn: b"\0".as_ptr() as *const c_char, en: b"\0".as_ptr() as *const c_char, menus: M_NONE.0.as_ptr(), nmenu: 0, persistent: 0, no_window: 1, dock_zone: 0, defw: 0, defh: 0 },
    MacAppdef { cn: "安装系统\0".as_bytes().as_ptr() as *const c_char, en: b"Install\0".as_ptr() as *const c_char, menus: M_INST.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 600, defh: 420 },
    MacAppdef { cn: "画板\0".as_bytes().as_ptr() as *const c_char, en: b"Paint\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 500, defh: 400 },
    MacAppdef { cn: "贪吃蛇\0".as_bytes().as_ptr() as *const c_char, en: b"Snake\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 480, defh: 420 },
    MacAppdef { cn: "日历\0".as_bytes().as_ptr() as *const c_char, en: b"Calendar\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 440, defh: 400 },
    MacAppdef { cn: "系统监视器\0".as_bytes().as_ptr() as *const c_char, en: b"Activity Monitor\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 540, defh: 400 },
    MacAppdef { cn: "图形演示\0".as_bytes().as_ptr() as *const c_char, en: b"Demo\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 540, defh: 400 },
    MacAppdef { cn: "操作说明\0".as_bytes().as_ptr() as *const c_char, en: b"Help\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 540, defh: 400 },
    MacAppdef { cn: "系统信息\0".as_bytes().as_ptr() as *const c_char, en: b"System Info\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 480, defh: 400 },
    MacAppdef { cn: "关于\0".as_bytes().as_ptr() as *const c_char, en: b"About\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 400, defh: 340 },
    MacAppdef { cn: "文本编辑器\0".as_bytes().as_ptr() as *const c_char, en: b"TextEdit\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 580, defh: 400 },
    MacAppdef { cn: "星办公\0".as_bytes().as_ptr() as *const c_char, en: b"LoongOffice\0".as_ptr() as *const c_char, menus: M_CL_APP.0.as_ptr(), nmenu: 4, persistent: 0, no_window: 0, dock_zone: 2, defw: 640, defh: 440 },
]);

/* ---- 全屏 / Zoom 还原矩形（与 C 版文件级 static 同布局） ---- */
struct Globals {
    full_save: [MacBounds; MAC_NWIN],
    full_have: [u8; MAC_NWIN],
    zoom_save: [MacBounds; MAC_NWIN],
    zoom_have: [u8; MAC_NWIN],
}
impl Globals {
    const fn new() -> Self {
        Globals {
            full_save: [MacBounds { x: 0, y: 0, w: 0, h: 0 }; MAC_NWIN],
            full_have: [0; MAC_NWIN],
            zoom_save: [MacBounds { x: 0, y: 0, w: 0, h: 0 }; MAC_NWIN],
            zoom_have: [0; MAC_NWIN],
        }
    }
}
static GLOBALS: KernelCell<Globals> = KernelCell(UnsafeCell::new(Globals::new()));
#[inline] fn globals() -> &'static mut Globals { unsafe { &mut *GLOBALS.0.get() } }

/* ---- 内部小工具 ---- */
#[inline] fn apps(st: *mut MacState) -> &'static mut [MacAppst; MA_N] { unsafe { &mut (*st).apps } }
#[inline] fn wins(st: *mut MacState) -> &'static mut [MacWin; MAC_NWIN] { unsafe { &mut (*st).wins } }
#[inline] fn spaces(st: *mut MacState) -> &'static mut [MacSpace; MAC_NSPACE] { unsafe { &mut (*st).spaces } }
#[inline] fn mru(st: *mut MacState) -> &'static mut [u8; MA_N] { unsafe { &mut (*st).mru } }

#[inline]
fn cstr(p: *const c_char) -> &'static [u8] {
    if p.is_null() { return b""; }
    let mut n = 0usize;
    while n < 4096 && unsafe { *p.add(n) } != 0 { n += 1; }
    unsafe { core::slice::from_raw_parts(p as *const u8, n) }
}

#[inline]
fn lower(b: u8) -> u8 { if b >= b'A' && b <= b'Z' { b + 32 } else { b } }

fn ihas(hay: &[u8], needle: &[u8]) -> bool {
    if needle.is_empty() { return true; }
    for i in 0..hay.len() {
        let mut k = 0;
        while k < needle.len() && i + k < hay.len() && lower(hay[i + k]) == lower(needle[k]) { k += 1; }
        if k == needle.len() { return true; }
    }
    false
}

fn touch_mru(st: *mut MacState, app: c_int) {
    if app < 0 || app >= MA_N as c_int { return; }
    let m = mru(st);
    let s = unsafe { &mut *st };
    let mut at = -1i32;
    for i in 0..s.mru_n as usize {
        if m[i] == app as u8 { at = i as i32; break; }
    }
    if at == 0 { return; }
    if at > 0 {
        let a = at as usize;
        for i in a..s.mru_n as usize - 1 { m[i] = m[i + 1]; }
        s.mru_n -= 1;
    }
    if (s.mru_n as usize) < MA_N {
        let mut i = s.mru_n as usize;
        while i > 0 { m[i] = m[i - 1]; i -= 1; }
        m[0] = app as u8;
        s.mru_n += 1;
    }
}

fn find_free_win(st: *mut MacState) -> c_int {
    for (i, w) in wins(st).iter().enumerate() {
        if w.used == 0 { return i as c_int; }
    }
    -1
}

fn find_free_space(st: *mut MacState) -> c_int {
    for (i, sp) in spaces(st).iter().enumerate().skip(1) {
        if sp.used == 0 { return i as c_int; }
    }
    -1
}

fn z_compact(st: *mut MacState) {
    let ws = wins(st);
    let mut oz = [0u8; MAC_NWIN];
    let mut oi = [0u8; MAC_NWIN];
    let mut n = 0usize;
    for i in 0..MAC_NWIN {
        if ws[i].used != 0 {
            oz[n] = ws[i].z; oi[n] = i as u8; n += 1;
        }
    }
    for i in 1..n {
        let kz = oz[i]; let ki = oi[i];
        let mut j = i as isize - 1;
        while j >= 0 && oz[j as usize] > kz {
            oz[(j + 1) as usize] = oz[j as usize];
            oi[(j + 1) as usize] = oi[j as usize];
            j -= 1;
        }
        oz[(j + 1) as usize] = kz;
        oi[(j + 1) as usize] = ki;
    }
    for i in 0..n { ws[oi[i] as usize].z = (i + 1) as u8; }
    unsafe { (*st).ztop = n as u8; }
}

fn next_z(st: *mut MacState) -> c_int {
    let s = unsafe { &mut *st };
    if s.ztop >= 200 { z_compact(st); }
    let s = unsafe { &mut *st };
    s.ztop = s.ztop.wrapping_add(1);
    s.ztop as c_int
}

fn win_visible(st: *mut MacState, wi: c_int) -> bool {
    if wi < 0 || wi >= MAC_NWIN as c_int { return false; }
    let w = wins(st)[wi as usize];
    w.used != 0 && w.state == MW_NORMAL && w.hidden_by_app == 0
}

fn pick_focused(st: *mut MacState, app: c_int) -> c_int {
    if app < 0 || app >= MA_N as c_int { return -1; }
    let s = unsafe { &*st };
    let ws = wins(st);
    let mut best = -1;
    let mut bestz = -1i32;
    let mut best_here = -1;
    let mut best_here_z = -1i32;
    let mask = apps(st)[app as usize].winmask;
    for i in 0..MAC_NWIN {
        if mask & (1u16 << i) == 0 { continue; }
        if !win_visible(st, i as c_int) { continue; }
        let z = ws[i].z as i32;
        if z > bestz { bestz = z; best = i as c_int; }
        if ws[i].space == s.cur_space as u8 && z > best_here_z {
            best_here_z = z; best_here = i as c_int;
        }
    }
    if best_here >= 0 { best_here } else { best }
}

fn visible_count(st: *mut MacState, app: c_int) -> c_int {
    if app < 0 || app >= MA_N as c_int { return 0; }
    let mask = apps(st)[app as usize].winmask;
    let mut n = 0;
    for i in 0..MAC_NWIN {
        if mask & (1u16 << i) != 0 && win_visible(st, i as c_int) { n += 1; }
    }
    n
}

fn win_count(st: *mut MacState, app: c_int) -> c_int {
    if app < 0 || app >= MA_N as c_int { return 0; }
    let mask = apps(st)[app as usize].winmask;
    let mut n = 0;
    for i in 0..MAC_NWIN { if mask & (1u16 << i) != 0 { n += 1; } }
    n
}

fn prev_running_except(st: *mut MacState, except_id: c_int) -> c_int {
    let s = unsafe { &*st };
    let a = apps(st);
    let m = mru(st);
    for i in 0..s.mru_n as usize {
        let x = m[i] as c_int;
        if x >= 0 && x < MA_N as c_int && x != except_id && a[x as usize].running != 0 && a[x as usize].hidden == 0 {
            return x;
        }
    }
    MA_FINDER
}

/* ---- App 生命周期 ---- */
fn do_launch(st: *mut MacState, app: c_int, no_window: c_int) {
    if app < 0 || app >= MA_N as c_int { return; }
    let a = apps(st);
    let s = unsafe { &mut *st };
    if a[app as usize].running == 0 {
        a[app as usize].running = 1;
        a[app as usize].pid = s.seq_pid;
        s.seq_pid = s.seq_pid.wrapping_add(1);
        a[app as usize].hidden = 0;
        a[app as usize].launch_ts = s.t;
        touch_mru(st, app);
    }
    if no_window == 0 && mac_defs.0[app as usize].no_window == 0 && win_count(st, app) == 0 {
        do_new_window(st, app);
    }
    do_activate(st, app);
}

fn do_quit(st: *mut MacState, app: c_int, force: c_int) {
    if app < 0 || app >= MA_N as c_int || apps(st)[app as usize].running == 0 { return; }
    if mac_defs.0[app as usize].persistent != 0 && force == 0 { return; }
    let mask = apps(st)[app as usize].winmask;
    for i in 0..MAC_NWIN {
        if mask & (1u16 << i) != 0 { destroy_win(st, i as c_int); }
    }
    let s = unsafe { &mut *st };
    if s.focused_win >= 0 && (s.focused_win as usize) < MAC_NWIN && wins(st)[s.focused_win as usize].used == 0 {
        s.focused_win = -1;
    }
    apps(st)[app as usize].running = 0;
    apps(st)[app as usize].pid = 0;
    apps(st)[app as usize].hidden = 0;
    let m = mru(st);
    for i in 0..s.mru_n as usize {
        if m[i] == app as u8 {
            for k in i..s.mru_n as usize - 1 { m[k] = m[k + 1]; }
            s.mru_n -= 1;
            break;
        }
    }
    if s.active_app == app as u8 { do_activate(st, MA_FINDER); }
}

fn do_activate(st: *mut MacState, app: c_int) {
    if app < 0 || app >= MA_N as c_int { return; }
    if apps(st)[app as usize].running == 0 { do_launch(st, app, 0); return; }
    apps(st)[app as usize].hidden = 0;
    let mask = apps(st)[app as usize].winmask;
    let cur_space = unsafe { (*st).cur_space };
    for i in 0..MAC_NWIN {
        if mask & (1u16 << i) != 0 {
            let w = wins(st)[i];
            if w.used != 0 && w.state == MW_FULL && w.space as i16 != cur_space {
                do_space_switch(st, w.space as c_int);
                break;
            }
        }
    }
    unsafe { (*st).active_app = app as u8; }
    let fw = pick_focused(st, app);
    unsafe { (*st).focused_win = fw as i16; }
    touch_mru(st, app);
    unsafe { (*st).menu_open = 0; }
}

fn do_hide(st: *mut MacState, app: c_int) {
    if app < 0 || app >= MA_N as c_int || apps(st)[app as usize].running == 0 || mac_defs.0[app as usize].persistent != 0 { return; }
    apps(st)[app as usize].hidden = 1;
    let mask = apps(st)[app as usize].winmask;
    let ws = wins(st);
    for i in 0..MAC_NWIN { if mask & (1u16 << i) != 0 { ws[i].hidden_by_app = 1; } }
    if unsafe { (*st).active_app } == app as u8 {
        let prev = prev_running_except(st, app);
        do_activate(st, prev);
    }
}

/* ---- 窗口生命周期 ---- */
fn ov_area(a: &MacBounds, b: &MacBounds) -> i64 {
    let x1 = if a.x > b.x { a.x as i64 } else { b.x as i64 };
    let y1 = if a.y > b.y { a.y as i64 } else { b.y as i64 };
    let ax2 = a.x as i64 + a.w as i64;
    let bx2 = b.x as i64 + b.w as i64;
    let ay2 = a.y as i64 + a.h as i64;
    let by2 = b.y as i64 + b.h as i64;
    let x2 = if ax2 < bx2 { ax2 } else { bx2 };
    let y2 = if ay2 < by2 { ay2 } else { by2 };
    if x2 <= x1 || y2 <= y1 { return 0; }
    (x2 - x1) * (y2 - y1)
}

fn place_new_window(st: *mut MacState, wi: c_int) {
    let s = unsafe { &*st };
    let sw = if s.scr_w > 0 { s.scr_w as i32 } else { 800 };
    let sh = if s.scr_h > 0 { s.scr_h as i32 } else { 600 };
    let w = &mut wins(st)[wi as usize];
    let mut maxx = sw - w.b.w as i32 - 6; if maxx < 0 { maxx = 0; }
    let mut maxy = sh - MA_DOCKH as i32 - w.b.h as i32 - 6; if maxy < 24 { maxy = 24; }
    let mut bx = -1;
    let mut by = -1;
    let mut bz = -1i32;
    let ws = wins(st);
    for i in 0..MAC_NWIN {
        if i == wi as usize || ws[i].used == 0 || ws[i].hidden_by_app != 0 || ws[i].state == MW_MIN { continue; }
        if ws[i].z as i32 > bz { bz = ws[i].z as i32; bx = ws[i].b.x as i32; by = ws[i].b.y as i32; }
    }
    if bx < 0 {
        let w = &mut wins(st)[wi as usize];
        w.b.x = ((sw - w.b.w as i32) / 2) as i16;
        w.b.y = ((sh - MA_DOCKH as i32 - w.b.h as i32) / 2 - 10) as i16;
        if w.b.x < 0 { w.b.x = 0; }
        if w.b.y < 24 { w.b.y = 24; }
        return;
    }
    const OFF: [(i32, i32); 6] = [(34, 26), (68, 52), (34, -26), (-34, 26), (-68, -52), (0, 0)];
    let mut best: i64 = -1;
    let mut rx = bx;
    let mut ry = by;
    let ww = wins(st)[wi as usize].b.w;
    let wh = wins(st)[wi as usize].b.h;
    let ws = wins(st);
    for k in 0..6 {
        let mut cx = bx + OFF[k].0;
        let mut cy = by + OFF[k].1;
        if cx < 0 { cx = 0; }
        if cx > maxx { cx = maxx; }
        if cy < 24 { cy = 24; }
        if cy > maxy { cy = maxy; }
        let cand = MacBounds { x: cx as i16, y: cy as i16, w: ww, h: wh };
        let mut ov = 0i64;
        for i in 0..MAC_NWIN {
            if i == wi as usize || ws[i].used == 0 || ws[i].hidden_by_app != 0 || ws[i].state == MW_MIN { continue; }
            ov += ov_area(&cand, &ws[i].b);
        }
        if cx == maxx { ov += 9000; }
        if cy == maxy { ov += 9000; }
        if best < 0 || ov < best { best = ov; rx = cx; ry = cy; }
    }
    let w = &mut wins(st)[wi as usize];
    w.b.x = rx as i16;
    w.b.y = ry as i16;
}

fn do_new_window(st: *mut MacState, app: c_int) {
    if app < 0 || app >= MA_N as c_int || apps(st)[app as usize].running == 0 { return; }
    let wi = find_free_win(st);
    if wi < 0 { return; }
    let def = &mac_defs.0[app as usize];
    let s = unsafe { &*st };
    let sw = if s.scr_w > 0 { s.scr_w as i32 } else { 800 };
    let sh = if s.scr_h > 0 { s.scr_h as i32 } else { 600 };
    {
        let w = &mut wins(st)[wi as usize];
        w.used = 1;
        w.app = app as u8;
        w.state = MW_NORMAL;
        w.space = s.cur_space as u8;
        w.hidden_by_app = 0;
        w.b.w = if def.defw != 0 { def.defw } else { MA_DEFW };
        w.b.h = if def.defh != 0 { def.defh } else { MA_DEFH };
        if w.b.w as i32 > sw { w.b.w = sw as i16; }
        if w.b.h as i32 > sh - MA_DOCKH as i32 { w.b.h = (sh - MA_DOCKH as i32) as i16; }
    }
    place_new_window(st, wi);
    let z = next_z(st);
    {
        let w = &mut wins(st)[wi as usize];
        w.restore = MacBounds::default();
        w.z = z as u8;
    }
    apps(st)[app as usize].winmask |= 1u16 << (wi as usize);
    let cur = unsafe { (*st).cur_space };
    if cur >= 0 && (cur as usize) < MAC_NSPACE {
        spaces(st)[cur as usize].winmask |= 1u16 << (wi as usize);
    }
    unsafe { (*st).focused_win = wi as i16; (*st).active_app = app as u8; }
    touch_mru(st, app);
}

fn destroy_win(st: *mut MacState, wi: c_int) {
    if wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 { return; }
    if wins(st)[wi as usize].state == MW_FULL { exit_fullscreen(st, wi); }
    let w = wins(st)[wi as usize];
    let app = w.app as c_int;
    let sp = w.space as c_int;
    if app >= 0 && app < MA_N as c_int { apps(st)[app as usize].winmask &= !(1u16 << (wi as usize)); }
    if sp >= 0 && sp < MAC_NSPACE as c_int { spaces(st)[sp as usize].winmask &= !(1u16 << (wi as usize)); }
    wins(st)[wi as usize].used = 0;
}

fn do_close_win(st: *mut MacState, wi: c_int) {
    if wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 { return; }
    let app = wins(st)[wi as usize].app as c_int;
    destroy_win(st, wi);
    if unsafe { (*st).focused_win } == wi as i16 {
        let fw = pick_focused(st, app);
        unsafe { (*st).focused_win = fw as i16; }
    }
}

fn do_focus_win(st: *mut MacState, wi: c_int) {
    if wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 { return; }
    let app = wins(st)[wi as usize].app as c_int;
    do_activate(st, app);
    let w = wins(st)[wi as usize];
    if w.state == MW_MIN { do_restore(st, wi); }
    let w = wins(st)[wi as usize];
    if w.space as i16 != unsafe { (*st).cur_space } { do_space_switch(st, w.space as c_int); }
    let z = next_z(st);
    wins(st)[wi as usize].z = z as u8;
    unsafe { (*st).focused_win = wi as i16; (*st).menu_open = 0; }
}

fn exit_fullscreen(st: *mut MacState, wi: c_int) {
    let w = &mut wins(st)[wi as usize];
    let sp = w.space as usize;
    if sp > 0 && sp < MAC_NSPACE && spaces(st)[sp].type_ == MST_FULL {
        spaces(st)[sp].used = 0;
        spaces(st)[sp].winmask = 0;
    }
    w.space = 0;
    spaces(st)[0].winmask |= 1u16 << (wi as usize);
    w.state = MW_NORMAL;
    let g = globals();
    if g.full_have[wi as usize] != 0 {
        /* 与 C 基线 rust/baseline/macwm.c 逐字节等价：原版 bcopy(&g_full_save[wi], &w->b)
         * 把当前矩形写回存档（参数方向遗留问题），此处保持同向，不在此次迁移里改变行为。 */
        g.full_save[wi as usize] = w.b;
        g.full_have[wi as usize] = 0;
    }
    w.restore = MacBounds::default();
    if unsafe { (*st).cur_space } == sp as i16 { unsafe { (*st).cur_space = 0; } }
}

fn enter_fullscreen(st: *mut MacState, wi: c_int) {
    let sp = find_free_space(st);
    if sp < 0 { return; }
    let w0 = wins(st)[wi as usize];
    {
        let sps = spaces(st);
        sps[sp as usize].used = 1;
        sps[sp as usize].type_ = MST_FULL;
        sps[sp as usize].app = w0.app;
        sps[sp as usize].winmask = 1u16 << (wi as usize);
        let old = w0.space as c_int;
        if old >= 0 && old < MAC_NSPACE as c_int { sps[old as usize].winmask &= !(1u16 << (wi as usize)); }
    }
    if w0.state != MW_FULL {
        let g = globals();
        g.full_save[wi as usize] = w0.b;
        g.full_have[wi as usize] = 1;
    }
    {
        let w = &mut wins(st)[wi as usize];
        w.state = MW_FULL;
        w.space = sp as u8;
    }
    unsafe {
        (*st).cur_space = sp as i16;
        (*st).active_app = w0.app;
        (*st).focused_win = wi as i16;
    }
}

fn do_minimize(st: *mut MacState, wi: c_int) {
    if wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 || wins(st)[wi as usize].state == MW_MIN { return; }
    let app = wins(st)[wi as usize].app as c_int;
    if wins(st)[wi as usize].state == MW_FULL { exit_fullscreen(st, wi); }
    wins(st)[wi as usize].state = MW_MIN;
    if unsafe { (*st).focused_win } == wi as i16 {
        let fw = pick_focused(st, app);
        unsafe { (*st).focused_win = fw as i16; }
    }
}

fn do_restore(st: *mut MacState, wi: c_int) {
    if wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 { return; }
    if wins(st)[wi as usize].state == MW_FULL { exit_fullscreen(st, wi); }
    {
        let w = &mut wins(st)[wi as usize];
        w.state = MW_NORMAL;
        w.hidden_by_app = 0;
    }
    let app = wins(st)[wi as usize].app as c_int;
    if app >= 0 && app < MA_N as c_int { apps(st)[app as usize].hidden = 0; }
    let sp = wins(st)[wi as usize].space as c_int;
    if sp != unsafe { (*st).cur_space as c_int } { do_space_switch(st, sp); }
    let z = next_z(st);
    wins(st)[wi as usize].z = z as u8;
    do_activate(st, app);
    unsafe { (*st).focused_win = wi as i16; }
}

fn do_fullscreen(st: *mut MacState, wi: c_int, option: c_int) {
    if wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 { return; }
    if wins(st)[wi as usize].state == MW_FULL { exit_fullscreen(st, wi); return; }
    if option != 0 {
        let g = globals();
        let w = &mut wins(st)[wi as usize];
        if g.zoom_have[wi as usize] != 0 {
            /* 同上：与 C 基线 bcopy(&g_zoom_save[wi], &w->b) 保持同向。 */
            g.zoom_save[wi as usize] = w.b;
            g.zoom_have[wi as usize] = 0;
        } else {
            g.zoom_save[wi as usize] = w.b;
            g.zoom_have[wi as usize] = 1;
            let s = unsafe { &*st };
            let sw = if s.scr_w > 0 { s.scr_w as i32 } else { 800 };
            let sh = if s.scr_h > 0 { s.scr_h as i32 } else { 600 };
            w.b.x = 0; w.b.y = 24; w.b.w = sw as i16; w.b.h = (sh - 24) as i16;
        }
        return;
    }
    enter_fullscreen(st, wi);
}

/* ---- Dock ---- */
fn do_dock_click(st: *mut MacState, app: c_int) {
    if app < 0 || app >= MA_N as c_int { return; }
    if apps(st)[app as usize].running == 0 { do_launch(st, app, 0); return; }
    if apps(st)[app as usize].hidden != 0 {
        apps(st)[app as usize].hidden = 0;
        let mask = apps(st)[app as usize].winmask;
        let ws = wins(st);
        for i in 0..MAC_NWIN { if mask & (1u16 << i) != 0 { ws[i].hidden_by_app = 0; } }
    }
    let vc = visible_count(st, app);
    if win_count(st, app) > 0 && vc == 0 {
        let mask = apps(st)[app as usize].winmask;
        for i in 0..MAC_NWIN {
            if mask & (1u16 << i) != 0 && wins(st)[i].state == MW_MIN { do_restore(st, i as c_int); }
        }
    }
    do_activate(st, app);
    let mask = apps(st)[app as usize].winmask;
    let mut nvis = 0;
    for i in 0..MAC_NWIN { if mask & (1u16 << i) != 0 && win_visible(st, i as c_int) { nvis += 1; } }
    let mut last = -1i32;
    for _ in 0..nvis {
        let mut sel = -1;
        let mut sz = 0x7fff_ffffi32;
        for i in 0..MAC_NWIN {
            if mask & (1u16 << i) == 0 || !win_visible(st, i as c_int) { continue; }
            let z = wins(st)[i].z as i32;
            if z > last && z < sz { sz = z; sel = i as c_int; }
        }
        if sel < 0 { break; }
        last = sz;
        let z = next_z(st);
        wins(st)[sel as usize].z = z as u8;
    }
    let fw = pick_focused(st, app);
    unsafe { (*st).focused_win = fw as i16; }
    if win_count(st, app) == 0 && mac_defs.0[app as usize].no_window == 0 { do_new_window(st, app); }
}

fn do_dock_add(st: *mut MacState, app: c_int) {
    if app >= 0 && app < MA_N as c_int {
        let s = unsafe { &mut *st };
        s.dock_mask |= 1u32 << (app as u32);
    }
}

fn do_dock_remove(st: *mut MacState, app: c_int) {
    if app < 0 || app >= MA_N as c_int { return; }
    if mac_defs.0[app as usize].dock_zone == 1 { return; }
    let s = unsafe { &mut *st };
    s.dock_mask &= !(1u32 << (app as u32));
}

fn do_cmdtab(st: *mut MacState, backward: c_int) {
    let s = unsafe { &*st };
    let a = apps(st);
    let m = mru(st);
    let mut order = [0i32; MA_N];
    let mut n = 0usize;
    for i in 0..s.mru_n as usize {
        let x = m[i] as c_int;
        if x >= 0 && x < MA_N as c_int && a[x as usize].running != 0 && a[x as usize].hidden == 0 {
            order[n] = x; n += 1;
        }
    }
    if n == 0 { return; }
    if n == 1 { do_activate(st, order[0]); return; }
    let mut at = 0usize;
    for i in 0..n { if order[i] == s.active_app as c_int { at = i; break; } }
    let next = if backward != 0 { (at + n - 1) % n } else { (at + 1) % n };
    do_activate(st, order[next]);
}

fn do_space_switch(st: *mut MacState, sp: c_int) {
    if sp < 0 || sp >= MAC_NSPACE as c_int || spaces(st)[sp as usize].used == 0 { return; }
    let sps = spaces(st);
    unsafe { (*st).cur_space = sp as i16; }
    let sp_info = sps[sp as usize];
    if sp_info.type_ == MST_FULL && (sp_info.app as usize) < MA_N {
        do_activate(st, sp_info.app as c_int);
    } else if sp_info.winmask != 0 {
        let ws = wins(st);
        for i in (0..MAC_NWIN).rev() {
            if sp_info.winmask & (1u16 << i) != 0 {
                do_activate(st, ws[i].app as c_int);
                break;
            }
        }
    } else {
        do_activate(st, MA_FINDER);
    }
}

fn do_menu_click(st: *mut MacState, action: c_int, win: c_int) {
    unsafe { (*st).menu_open = 0; }
    let active = unsafe { (*st).active_app } as c_int;
    let fw = unsafe { (*st).focused_win } as c_int;
    match action {
        MACT_SETTINGS => do_launch(st, MA_SETTINGS, 0),
        MACT_FORCEQUIT => unsafe { (*st).forcequit_open = 1; },
        MACT_NEWWINDOW => do_new_window(st, active),
        MACT_CLOSEWINDOW => if fw >= 0 { do_close_win(st, fw); },
        MACT_MINIMIZE => if fw >= 0 { do_minimize(st, fw); },
        MACT_FULLSCREEN => if fw >= 0 { do_fullscreen(st, fw, 0); },
        MACT_HIDE => do_hide(st, active),
        MACT_QUIT => do_quit(st, active, 0),
        MACT_FRONTALL => {
            let mask = apps(st)[active.max(0).min(MA_N as c_int - 1) as usize].winmask;
            for i in 0..MAC_NWIN {
                if mask & (1u16 << i) != 0 && win_visible(st, i as c_int) {
                    let z = next_z(st);
                    wins(st)[i].z = z as u8;
                }
            }
            let f = pick_focused(st, active);
            unsafe { (*st).focused_win = f as i16; }
        }
        MACT_FOCUSWIN => if win >= 0 { do_focus_win(st, win); },
        MACT_SPOTLIGHT => unsafe { (*st).spotlight_open = 1; },
        MACT_LAUNCHPAD => unsafe { (*st).launchpad_open = 1; },
        _ => {}
    }
}

#[no_mangle]
pub extern "C" fn mac_set_screen(st: *mut MacState, w: c_int, h: c_int) {
    if st.is_null() { return; }
    if w > 0 && h > 0 {
        let s = unsafe { &mut *st };
        s.scr_w = w as i16;
        s.scr_h = h as i16;
    }
}

#[no_mangle]
pub extern "C" fn mac_init(st: *mut MacState) {
    if st.is_null() { return; }
    unsafe { core::ptr::write_bytes(st, 0, 1); }
    let s = unsafe { &mut *st };
    s.scr_w = 800;
    s.scr_h = 600;
    for i in 0..=MA_INSTALL as usize {
        s.dock_mask |= 1u32 << (i as u32);
    }
    s.dock_mask &= !((1u32 << MA_MUSIC as u32) | (1u32 << MA_MAIL as u32));
    s.dock_mask &= !(1u32 << MA_INSTALL as u32);
    s.dock_mask |= 1u32 << (MA_CL_OFFICE as u32);   /* 71.0：星办公固定进 Dock，方便直接打开 */
    s.apps[MA_FINDER as usize].running = 1;
    s.apps[MA_FINDER as usize].pid = 100;
    s.mru[0] = MA_FINDER as u8;
    s.mru_n = 1;
    s.seq_pid = 101;
    s.seq_win = 1;
    s.seq_space = 1;
    s.spaces[0].used = 1;
    s.spaces[0].type_ = MST_DESKTOP;
    s.cur_space = 0;
    s.active_app = MA_FINDER as u8;
    s.focused_win = -1;
}

#[no_mangle]
pub extern "C" fn mac_dispatch(st: *mut MacState, evt: c_int, a: c_int, b: c_int) {
    if st.is_null() { return; }
    let s = unsafe { &mut *st };
    s.t = s.t.wrapping_add(1);
    s.last_evt = evt as u8;
    let active = s.active_app as c_int;
    match evt {
        ME_LAUNCH => do_launch(st, a, b),
        ME_QUIT => do_quit(st, if a != 0 { a } else { active }, b),
        ME_ACTIVATE => do_activate(st, a),
        ME_HIDE => do_hide(st, if a != 0 { a } else { active }),
        ME_NEWWIN => do_new_window(st, if a != 0 { a } else { active }),
        ME_FOCUSWIN => do_focus_win(st, a),
        ME_CLOSEWIN => do_close_win(st, a),
        ME_MINWIN => do_minimize(st, a),
        ME_RESTOREWIN => do_restore(st, a),
        ME_FULLSCREEN => do_fullscreen(st, a, 0),
        ME_ZOOM => do_fullscreen(st, a, 1),
        ME_DOCKCLICK => do_dock_click(st, a),
        ME_DOCKRESTORE => do_restore(st, a),
        ME_DOCKADD => do_dock_add(st, a),
        ME_DOCKREMOVE => do_dock_remove(st, a),
        ME_CMDTAB => do_cmdtab(st, b),
        ME_CLICKDESKTOP => do_activate(st, MA_FINDER),
        ME_MENUOPEN => {
            let s = unsafe { &mut *st };
            s.menu_open = 1;
            s.menu_which = a as u8;
            s.menu_app = if a == MMS_APP { (if b != 0 { b } else { active }) as u8 } else { 0 };
        }
        ME_MENUCLICK => do_menu_click(st, a, b),
        ME_SPOTLIGHT_TOGGLE => {
            let s = unsafe { &mut *st };
            s.spotlight_open = if b != 0 { 1 } else if a != 0 { 1 } else { (s.spotlight_open == 0) as u8 };
            s.menu_open = 0;
        }
        ME_LAUNCHPAD => {
            let s = unsafe { &mut *st };
            s.launchpad_open = if a != 0 { 1 } else { (s.launchpad_open == 0) as u8 };
        }
        ME_SPACE => do_space_switch(st, a),
        ME_FORCEQUIT => {
            let s = unsafe { &mut *st };
            s.forcequit_open = if a != 0 { 1 } else { (s.forcequit_open == 0) as u8 };
        }
        _ => {}
    }
}

/* ---- 派生查询 ---- */
#[no_mangle] pub extern "C" fn mac_app_cn(app: c_int) -> *const c_char {
    if app >= 0 && app < MA_N as c_int { mac_defs.0[app as usize].cn } else { b"\0".as_ptr() as *const c_char }
}
#[no_mangle] pub extern "C" fn mac_app_en(app: c_int) -> *const c_char {
    if app >= 0 && app < MA_N as c_int { mac_defs.0[app as usize].en } else { b"\0".as_ptr() as *const c_char }
}
#[no_mangle] pub extern "C" fn mac_app_running(st: *mut MacState, app: c_int) -> c_int {
    if st.is_null() || app < 0 || app >= MA_N as c_int { return 0; }
    apps(st)[app as usize].running as c_int
}
#[no_mangle] pub extern "C" fn mac_app_hidden(st: *mut MacState, app: c_int) -> c_int {
    if st.is_null() || app < 0 || app >= MA_N as c_int { return 0; }
    apps(st)[app as usize].hidden as c_int
}
#[no_mangle] pub extern "C" fn mac_app_pid(st: *mut MacState, app: c_int) -> c_int {
    if st.is_null() || app < 0 || app >= MA_N as c_int { return 0; }
    apps(st)[app as usize].pid as c_int
}
#[no_mangle] pub extern "C" fn mac_active(st: *mut MacState) -> c_int {
    if st.is_null() { return 0; }
    unsafe { (*st).active_app as c_int }
}
#[no_mangle] pub extern "C" fn mac_focused(st: *mut MacState) -> c_int {
    if st.is_null() { return -1; }
    unsafe { (*st).focused_win as c_int }
}
#[no_mangle] pub extern "C" fn mac_win_count(st: *mut MacState, app: c_int) -> c_int {
    if st.is_null() { return 0; }
    win_count(st, app)
}
#[no_mangle] pub extern "C" fn mac_win_state(st: *mut MacState, wi: c_int) -> c_int {
    if st.is_null() || wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 { return 0; }
    wins(st)[wi as usize].state as c_int
}
#[no_mangle] pub extern "C" fn mac_win_app(st: *mut MacState, wi: c_int) -> c_int {
    if st.is_null() || wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 { return -1; }
    wins(st)[wi as usize].app as c_int
}
#[no_mangle] pub extern "C" fn mac_win_bounds(st: *mut MacState, wi: c_int) -> MacBounds {
    if st.is_null() || wi < 0 || wi >= MAC_NWIN as c_int || wins(st)[wi as usize].used == 0 {
        return MacBounds::default();
    }
    wins(st)[wi as usize].b
}
#[no_mangle] pub extern "C" fn mac_menu_for_active(st: *mut MacState, out: *mut *const c_char, cap: c_int) -> c_int {
    if st.is_null() || out.is_null() || cap <= 0 { return 0; }
    let app = unsafe { (*st).active_app } as c_int;
    if app < 0 || app >= MA_N as c_int { return 0; }
    let def = &mac_defs.0[app as usize];
    let n = def.nmenu as c_int;
    let k = if n < cap { n } else { cap };
    if def.menus.is_null() { return 0; }
    let dst = unsafe { core::slice::from_raw_parts_mut(out, k as usize) };
    let src = unsafe { core::slice::from_raw_parts(def.menus, k as usize) };
    for i in 0..k as usize { dst[i] = src[i]; }
    k
}
#[no_mangle] pub extern "C" fn mac_window_menu_wins(st: *mut MacState, out: *mut c_int, cap: c_int) -> c_int {
    if st.is_null() || out.is_null() || cap <= 0 { return 0; }
    let app = unsafe { (*st).active_app } as c_int;
    if app < 0 || app >= MA_N as c_int { return 0; }
    let mask = apps(st)[app as usize].winmask;
    let dst = unsafe { core::slice::from_raw_parts_mut(out, cap as usize) };
    let mut n = 0usize;
    for i in 0..MAC_NWIN {
        if n >= cap as usize { break; }
        if mask & (1u16 << i) != 0 && wins(st)[i].used != 0 {
            dst[n] = i as c_int;
            n += 1;
        }
    }
    n as c_int
}
#[no_mangle] pub extern "C" fn mac_dock_has(st: *mut MacState, app: c_int) -> c_int {
    if st.is_null() || app < 0 || app >= MA_N as c_int { return 0; }
    (unsafe { (*st).dock_mask } & (1u32 << (app as u32)) != 0) as c_int
}
#[no_mangle] pub extern "C" fn mac_dock_zone(st: *mut MacState, app: c_int) -> c_int {
    let _ = st;
    if app < 0 || app >= MA_N as c_int { return 0; }
    mac_defs.0[app as usize].dock_zone as c_int
}
#[no_mangle] pub extern "C" fn mac_minimized_wins(st: *mut MacState, out: *mut c_int, cap: c_int) -> c_int {
    if st.is_null() || out.is_null() || cap <= 0 { return 0; }
    let dst = unsafe { core::slice::from_raw_parts_mut(out, cap as usize) };
    let ws = wins(st);
    let mut n = 0usize;
    for i in 0..MAC_NWIN {
        if n >= cap as usize { break; }
        if ws[i].used != 0 && ws[i].state == MW_MIN {
            dst[n] = i as c_int;
            n += 1;
        }
    }
    n as c_int
}

/* ---- Spotlight 四则计算（递归下降，整数；无全局游标） ---- */
struct Cursor<'a> { s: &'a [u8], pos: usize }

impl<'a> Cursor<'a> {
    #[inline] fn peek(&self) -> u8 { if self.pos < self.s.len() { self.s[self.pos] } else { 0 } }
    #[inline] fn bump(&mut self) { if self.pos < self.s.len() { self.pos += 1; } }
    #[inline] fn skip_spaces(&mut self) { while self.peek() == b' ' { self.bump(); } }
}

fn factor(cp: &mut Cursor, ok: &mut i32) -> i32 {
    cp.skip_spaces();
    if cp.peek() == b'(' {
        cp.bump();
        let v = expr(cp, ok);
        cp.skip_spaces();
        if cp.peek() == b')' { cp.bump(); }
        return v;
    }
    if cp.peek() == b'-' {
        cp.bump();
        return factor(cp, ok).wrapping_neg();
    }
    let mut any = false;
    let mut v: i32 = 0;
    if cp.peek() == b'+' { cp.bump(); }
    while cp.peek() >= b'0' && cp.peek() <= b'9' {
        let d = (cp.peek() - b'0') as i32;
        if v > (2147483647 - d) / 10 { *ok = 0; return 0; }
        v = v * 10 + d;
        cp.bump();
        any = true;
    }
    if !any { *ok = 0; return 0; }
    v
}

fn term(cp: &mut Cursor, ok: &mut i32) -> i32 {
    let mut v = factor(cp, ok);
    loop {
        cp.skip_spaces();
        if cp.peek() == b'*' {
            cp.bump();
            let r = factor(cp, ok);
            match v.checked_mul(r) { Some(x) => v = x, None => { *ok = 0; return 0; } }
        } else if cp.peek() == b'/' {
            cp.bump();
            let r = factor(cp, ok);
            if r == 0 || (v == i32::MIN && r == -1) { *ok = 0; return 0; }
            v = v / r;
        } else { break; }
    }
    v
}

fn expr(cp: &mut Cursor, ok: &mut i32) -> i32 {
    let mut v = term(cp, ok);
    loop {
        cp.skip_spaces();
        if cp.peek() == b'+' {
            cp.bump();
            let r = term(cp, ok);
            match v.checked_add(r) { Some(x) => v = x, None => { *ok = 0; return 0; } }
        } else if cp.peek() == b'-' {
            cp.bump();
            let r = term(cp, ok);
            match v.checked_sub(r) { Some(x) => v = x, None => { *ok = 0; return 0; } }
        } else { break; }
    }
    v
}

const SPOT_FILES: [&[u8]; 5] = [
    "项目计划书.pdf".as_bytes(), "会议纪要.md".as_bytes(), "壁纸.jpg".as_bytes(),
    "README.txt".as_bytes(), "预算表.numbers".as_bytes(),
];

#[no_mangle]
pub extern "C" fn mac_spotlight_search(
    q: *const c_char,
    app_hit_mask: *mut c_int,
    file_hit_count: *mut c_int,
    calc_valid: *mut c_int,
    calc_val: *mut c_int,
) -> c_int {
    if !app_hit_mask.is_null() { unsafe { *app_hit_mask = 0; } }
    if !file_hit_count.is_null() { unsafe { *file_hit_count = 0; } }
    if !calc_valid.is_null() { unsafe { *calc_valid = 0; } }
    if !calc_val.is_null() { unsafe { *calc_val = 0; } }
    let bytes = cstr(q);
    if bytes.is_empty() { return 0; }
    let mut mask = 0i32;
    for i in 0..MA_N {
        if ihas(cstr(mac_defs.0[i].cn), bytes) || ihas(cstr(mac_defs.0[i].en), bytes) {
            mask |= 1 << (i as u32);
        }
    }
    let mut files = 0i32;
    for f in SPOT_FILES.iter() { if ihas(f, bytes) { files += 1; } }
    /* 仅当表达式只含数字、空格与四则运算符及括号，且含运算符时才当作计算 */
    let mut has_op = false;
    let mut valid_chars = true;
    for &b in bytes.iter() {
        if b >= b'0' && b <= b'9' { continue; }
        if b == b' ' || b == b'+' || b == b'-' || b == b'*' || b == b'/' || b == b'(' || b == b')' {
            if b == b'+' || b == b'-' || b == b'*' || b == b'/' { has_op = true; }
            continue;
        }
        valid_chars = false;
        break;
    }
    if valid_chars && has_op {
        let mut depth = 0i32;
        if bytes.len() > 64 { valid_chars = false; }
        for &b in bytes.iter() {
            if b == b'(' {
                depth += 1;
                if depth > 16 { valid_chars = false; break; }
            } else if b == b')' && depth > 0 {
                depth -= 1;
            }
        }
        if depth != 0 { valid_chars = false; }
    }
    let mut calc_ok = 0;
    let mut calc_res = 0;
    if valid_chars && has_op {
        let mut cp = Cursor { s: bytes, pos: 0 };
        let mut ok = 1;
        let v = expr(&mut cp, &mut ok);
        cp.skip_spaces();
        if ok != 0 && cp.peek() == 0 {
            calc_ok = 1;
            calc_res = v;
        }
    }
    if !app_hit_mask.is_null() { unsafe { *app_hit_mask = mask; } }
    if !file_hit_count.is_null() { unsafe { *file_hit_count = files; } }
    if !calc_valid.is_null() { unsafe { *calc_valid = calc_ok; } }
    if !calc_val.is_null() { unsafe { *calc_val = calc_res; } }
    (mask != 0 || files > 0 || calc_ok != 0) as c_int
}

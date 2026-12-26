/* ============================================================================
 * rust/deskgeom.rs —— LoongOS 桌面共用几何内核（Rust no_std 版）
 * ----------------------------------------------------------------------------
 * 与 gfx.h 中的 10 个 static inline 纯函数逐函数等价，供 Mac 桌面（macdesktop.c
 * / macwm.c）与经典桌面（desktop.c / gfx.c / gfxterm.c）共同调用。
 *
 * 接入方式：
 *   - 编译为 #![no_std] staticlib，由 build.sh 追加到 kernel.elf 链接行；
 *   - 构建时 CFLAGS 带 -DLOONGOS_DESKGEOM_RUST，gfx.h 由 inline 实现切换为
 *     extern 声明；不定义该宏时仍是原 C 基线，可随时回退；
 *   - 宿主 test_wm_host.c 分别用 C 基线与 Rust 库编译，输出逐字节比对。
 *
 * 相对 C 版的改进（正常输入行为完全一致）：
 *   - 所有窗口表 / 脏矩形表访问走切片，杜绝 cap/n 越界与空指针解引用；
 *   - int64 中间量用 wrapping 保护，极端输入不产生 C 侧有符号溢出 UB；
 *   - 零动态分配、零全局状态、无 panic 路径。
 * ==========================================================================*/
use core::ffi::c_int;

pub const GFX_MAX_DIRTY: usize = 32;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct GfxRect {
    pub x: c_int,
    pub y: c_int,
    pub w: c_int,
    pub h: c_int,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct GfxWin {
    pub r: GfxRect,
    pub z: c_int,
}

#[inline]
const fn empty() -> GfxRect {
    GfxRect { x: 0, y: 0, w: 0, h: 0 }
}

#[inline]
fn norm(r: GfxRect) -> GfxRect {
    GfxRect {
        x: if r.w < 0 { r.x.wrapping_add(r.w) } else { r.x },
        y: if r.h < 0 { r.y.wrapping_add(r.h) } else { r.y },
        w: if r.w < 0 { r.w.wrapping_neg() } else { r.w },
        h: if r.h < 0 { r.h.wrapping_neg() } else { r.h },
    }
}

#[inline]
fn valid(r: GfxRect) -> bool {
    r.w > 0 && r.h > 0
}

#[inline]
fn i64_end(origin: c_int, size: c_int) -> i64 {
    origin as i64 + size as i64
}

#[no_mangle]
pub extern "C" fn gfx_rect_norm(r: GfxRect) -> GfxRect {
    norm(r)
}

#[no_mangle]
pub extern "C" fn gfx_rect_valid(r: GfxRect) -> c_int {
    valid(r) as c_int
}

#[no_mangle]
pub extern "C" fn gfx_hit(r: GfxRect, px: c_int, py: c_int) -> c_int {
    let r = norm(r);
    (px >= r.x && px < r.x.saturating_add(r.w) && py >= r.y && py < r.y.saturating_add(r.h)) as c_int
}

#[no_mangle]
pub extern "C" fn gfx_clip(r: GfxRect, sw: c_int, sh: c_int) -> GfxRect {
    let r = norm(r);
    let x0 = if r.x < 0 { 0i64 } else { r.x as i64 };
    let y0 = if r.y < 0 { 0i64 } else { r.y as i64 };
    let mut x1 = i64_end(r.x, r.w);
    let mut y1 = i64_end(r.y, r.h);
    if x1 > sw as i64 { x1 = sw as i64; }
    if y1 > sh as i64 { y1 = sh as i64; }
    if x1 <= x0 || y1 <= y0 { return empty(); }
    GfxRect { x: x0 as c_int, y: y0 as c_int, w: (x1 - x0) as c_int, h: (y1 - y0) as c_int }
}

#[no_mangle]
pub extern "C" fn gfx_overlap(a: GfxRect, b: GfxRect) -> c_int {
    let a = norm(a);
    let b = norm(b);
    if !valid(a) || !valid(b) { return 0; }
    (a.x < b.x.saturating_add(b.w) && b.x < a.x.saturating_add(a.w) &&
     a.y < b.y.saturating_add(b.h) && b.y < a.y.saturating_add(a.h)) as c_int
}

#[no_mangle]
pub extern "C" fn gfx_intersect(a: GfxRect, b: GfxRect) -> GfxRect {
    let a = norm(a);
    let b = norm(b);
    let x0 = if a.x > b.x { a.x as i64 } else { b.x as i64 };
    let y0 = if a.y > b.y { a.y as i64 } else { b.y as i64 };
    let ax1 = i64_end(a.x, a.w);
    let bx1 = i64_end(b.x, b.w);
    let ay1 = i64_end(a.y, a.h);
    let by1 = i64_end(b.y, b.h);
    let x1 = if ax1 < bx1 { ax1 } else { bx1 };
    let y1 = if ay1 < by1 { ay1 } else { by1 };
    if x1 <= x0 || y1 <= y0 { return empty(); }
    GfxRect { x: x0 as c_int, y: y0 as c_int, w: (x1 - x0) as c_int, h: (y1 - y0) as c_int }
}

#[no_mangle]
pub extern "C" fn gfx_union(a: GfxRect, b: GfxRect) -> GfxRect {
    let a = norm(a);
    let b = norm(b);
    if !valid(a) { return b; }
    if !valid(b) { return a; }
    let x0 = if a.x < b.x { a.x as i64 } else { b.x as i64 };
    let y0 = if a.y < b.y { a.y as i64 } else { b.y as i64 };
    let ax1 = i64_end(a.x, a.w);
    let bx1 = i64_end(b.x, b.w);
    let ay1 = i64_end(a.y, a.h);
    let by1 = i64_end(b.y, b.h);
    let x1 = if ax1 > bx1 { ax1 } else { bx1 };
    let y1 = if ay1 > by1 { ay1 } else { by1 };
    GfxRect { x: x0 as c_int, y: y0 as c_int, w: (x1 - x0) as c_int, h: (y1 - y0) as c_int }
}

#[no_mangle]
pub extern "C" fn gfx_pick_top(wins: *const GfxWin, n: c_int, px: c_int, py: c_int) -> c_int {
    if wins.is_null() || n <= 0 { return -1; }
    let ws = unsafe { core::slice::from_raw_parts(wins, n as usize) };
    let mut best = -1;
    let mut best_z = 0;
    for (i, w) in ws.iter().enumerate() {
        if gfx_hit(w.r, px, py) == 0 { continue; }
        if best < 0 || w.z > best_z {
            best = i as c_int;
            best_z = w.z;
        }
    }
    best
}

#[no_mangle]
pub extern "C" fn gfx_top_z(wins: *const GfxWin, n: c_int) -> c_int {
    if wins.is_null() || n <= 0 { return 1; }
    let ws = unsafe { core::slice::from_raw_parts(wins, n as usize) };
    let mut m = 0;
    for w in ws.iter() {
        if w.z > m { m = w.z; }
    }
    m + 1
}

#[no_mangle]
pub extern "C" fn gfx_dirty_add(
    dirty: *mut GfxRect,
    n: *mut c_int,
    cap: c_int,
    add: GfxRect,
    sw: c_int,
    sh: c_int,
) -> c_int {
    if dirty.is_null() || n.is_null() { return 1; }
    let cap = if cap > GFX_MAX_DIRTY as c_int { GFX_MAX_DIRTY } else if cap < 0 { 0 } else { cap as usize };
    let mut add = gfx_clip(add, sw, sh);
    if !valid(add) { return 0; }

    let slots = unsafe { core::slice::from_raw_parts_mut(dirty, cap) };
    let count = unsafe { &mut *n };
    if *count < 0 { *count = 0; }
    let mut dn = (*count as usize).min(cap);

    /* 反复与相交项合并，直到没有相交或只剩一项 */
    loop {
        let mut changed = false;
        let mut i = 0;
        while i < dn {
            if gfx_overlap(slots[i], add) != 0 {
                add = gfx_union(slots[i], add);
                dn -= 1;
                slots[i] = slots[dn];
                changed = true;
                break;
            }
            i += 1;
        }
        if !changed { break; }
    }
    if dn < cap {
        slots[dn] = add;
        dn += 1;
        *count = dn as c_int;
        return 0;
    }
    /* 表满：整屏兜底 */
    slots[0] = GfxRect { x: 0, y: 0, w: sw, h: sh };
    *count = 1;
    1
}

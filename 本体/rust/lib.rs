/* ============================================================================
 * rust/lib.rs —— LoongOS 内核内 Rust no_std 模块统一 crate 根
 * ----------------------------------------------------------------------------
 * 三个模块编成同一个 staticlib（避免每模块各带一份 core/compiler_builtins）：
 *   - gpt.rs      : 通用 GPT 分区表驱动（rust/baseline/gpt.c 为 C 对照基线）
 *   - deskgeom.rs : Mac 桌面与经典桌面共用几何/脏矩形内核（gfx.h 条件切换）
 *   - macwm.rs    : macOS 桌面窗口交互内核（rust/baseline/macwm.c 为对照基线）
 *
 * 构建约束：纯 rustc，无 Cargo / 无外部 crate / 无网络依赖；panic=abort。
 * ==========================================================================*/
#![no_std]
#![allow(non_snake_case)]

use core::cell::UnsafeCell;

/* 内核当前由主核串行访问这些模块（与 C 版文件级 static 同一并发假设），
 * 用显式 Sync 声明表达这一不变式。 */
#[repr(transparent)]
pub struct KernelCell<T>(pub UnsafeCell<T>);
unsafe impl<T> Sync for KernelCell<T> {}

/* 只读 rodata 表（内部含指向 'static 字符串的裸指针），布局与 C 数组完全一致，
 * C 侧直接以同名符号访问；指针永不写入，故可安全声明 Sync。 */
#[repr(transparent)]
pub(crate) struct RoData<T>(pub T);
unsafe impl<T> Sync for RoData<T> {}

#[cfg(target_os = "none")]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop { core::hint::spin_loop(); }
}

#[cfg(not(target_os = "none"))]
extern "C" { fn abort() -> !; }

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

#[path = "arch.rs"] mod arch;
#[path = "gpt.rs"] mod gpt;
#[path = "virtio_rng.rs"] mod virtio_rng;
#[path = "deskextra.rs"] mod deskextra;
#[path = "deskgeom.rs"] mod deskgeom;
#[path = "macwm.rs"] mod macwm;
#[path = "b64.rs"] mod b64;
#[path = "fdtab.rs"] mod fdtab;
#[path = "proc.rs"] mod proc;
#[path = "sched.rs"] mod sched;
#[path = "vfs.rs"] mod vfs;
#[path = "loong.rs"] mod loong;
#[path = "rtc.rs"] mod rtc;
#[path = "usysfd.rs"] mod usysfd;
#[path = "path.rs"] mod path;
#[path = "crypto.rs"] mod crypto;
#[path = "tcp.rs"] mod tcp;
#[path = "net.rs"] mod net;
#[path = "keyboard.rs"] mod keyboard;
#[path = "smb_crypto.rs"] mod smb_crypto;
#[path = "smb.rs"] mod smb;

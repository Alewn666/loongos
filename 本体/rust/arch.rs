/* ============================================================================
 * rust/arch.rs —— LoongOS 内核 MMIO / 内存屏障的唯一 unsafe 边界
 * ----------------------------------------------------------------------------
 * 原各驱动文件里大量 __asm__ volatile("ldr/str") 只是易失性 MMIO 访问，
 * 用 core::ptr::read_volatile / write_volatile 即可等价替代（AAPCS64 下
 * 生成同样的 ldr/str 指令，且保留 volatile 语义）；dsb sy 走 inline asm。
 * 系统寄存器（mrs/msr/tlbi/dc/stxr）仍在 C 的 boot.S / smp.c / kernel.c 中，
 * 不在此抽象内。
 * ==========================================================================*/
#![allow(dead_code)]

use core::sync::atomic::compiler_fence;
use core::sync::atomic::Ordering::SeqCst;

#[inline(always)]
pub unsafe fn rd8(a: u64) -> u8 { core::ptr::read_volatile(a as *const u8) }
#[inline(always)]
pub unsafe fn rd16(a: u64) -> u16 { core::ptr::read_volatile(a as *const u16) }
#[inline(always)]
pub unsafe fn rd32(a: u64) -> u32 { core::ptr::read_volatile(a as *const u32) }
#[inline(always)]
pub unsafe fn rd64(a: u64) -> u64 { core::ptr::read_volatile(a as *const u64) }
#[inline(always)]
pub unsafe fn wr8(a: u64, v: u8) { core::ptr::write_volatile(a as *mut u8, v) }
#[inline(always)]
pub unsafe fn wr16(a: u64, v: u16) { core::ptr::write_volatile(a as *mut u16, v) }
#[inline(always)]
pub unsafe fn wr32(a: u64, v: u32) { core::ptr::write_volatile(a as *mut u32, v) }
#[inline(always)]
pub unsafe fn wr64(a: u64, v: u64) { core::ptr::write_volatile(a as *mut u64, v) }

#[inline(always)]
pub unsafe fn sbar() {
    compiler_fence(SeqCst);
    #[cfg(target_arch = "aarch64")]
    core::arch::asm!("dsb sy", options(nostack, preserves_flags));
    compiler_fence(SeqCst);
}

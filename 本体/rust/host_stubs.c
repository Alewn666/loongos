/* rust/host_stubs.c —— 宿主差分守卫的块设备弱桩
 *
 * 统一 Rust crate 同时包含 gpt.rs（依赖 blk_* / fs_mount_disk 五个 C 门面）
 * 与桌面模块。宿主单测链接整个 crate 时，只测桌面的 test_wm_host.c /
 * test_macwm_host.c 并不提供块设备实现，故用 weak 符号兜底；
 * test_gpt_host.c 自带强定义，会自动覆盖这些弱桩，不影响 GPT 差分。
 * 本文件不参与内核构建，仅供 rust/build_rust.sh 的宿主差分使用。
 */
#include <stdint.h>

__attribute__((weak)) int blk_present(void) { return 0; }
__attribute__((weak)) uint64_t blk_capacity_sectors(void) { return 0; }
__attribute__((weak)) int blk_read(uint64_t lba, void *buf, uint32_t nsec) {
    (void)lba; (void)buf; (void)nsec; return -1;
}
__attribute__((weak)) int blk_write(uint64_t lba, const void *buf, uint32_t nsec) {
    (void)lba; (void)buf; (void)nsec; return -1;
}
__attribute__((weak)) int fs_mount_disk(uint64_t part_lba, uint32_t nblocks) {
    (void)part_lba; (void)nblocks; return -1;
}

/* usysfd.rs 的 pipe 环依赖 kmalloc/kfree；宿主单测链接 mm.c 时强定义覆盖此弱桩 */
__attribute__((weak)) void *kmalloc(uint32_t n) { (void)n; return 0; }
__attribute__((weak)) void kfree(void *p) { (void)p; }

/* virtio_rng.rs 的串口/PCI 门面弱桩 */
__attribute__((weak)) void pci_enum(void) {}
__attribute__((weak)) void kputs(const char *s) { (void)s; }
__attribute__((weak)) void kputdec(uint32_t v) { (void)v; }

/* deskextra.rs 的全局 tick 弱桩 */
__attribute__((weak)) unsigned int tick = 0;

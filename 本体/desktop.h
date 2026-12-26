#ifndef LOONGOS_DESKTOP_H
#define LOONGOS_DESKTOP_H

/* ============================================================================
 * desktop.h —— 经典桌面（desktop.c）对外入口
 *
 * 说明：原始仓库归档时漏带本文件，导致 kernel.c:23 的
 *       #include "desktop.h" 无法解析、kernel.c 编译失败。本文件按
 *       desktop.c 的实际导出点补齐，只放跨模块入口声明，不含任何实现。
 *
 * 依赖关系（与 loongos.h 分工，避免重复声明）：
 *   loongos.h 已声明：g_desktop_active / desktop_hotkey_exit /
 *                     desktop_exit_requested / desktop_ring_peek_uart /
 *                     desktop_ring_pop_kbd
 *   本文件只补：desktop_run() —— desktop.c:1908 定义的桌面主循环入口。
 *
 * kernel.c 对 macOS 风格桌面的调用（macdesktop_run /
 * macdesktop_goto_classic）由 kernel.c 自己 extern，不在此处声明。
 * ==========================================================================*/

/* 经典桌面主循环：阻塞式，直到 Ctrl+Shift+F1 或退出请求返回，
 * 之后由 kernel.c 的 shell 循环接管。供 kernel.c 的 `desktop` 命令、
 * `macdesktop` 切回经典桌面、以及开机默认进入桌面三处调用。 */
void desktop_run(void);

#endif /* LOONGOS_DESKTOP_H */

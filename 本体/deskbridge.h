/* ============================================================================
 * deskbridge.h —— 69.0-desk：双桌面应用互通桥
 * ----------------------------------------------------------------------------
 * 目标：经典桌面（desktop.c）与 macOS 风格桌面（macdesktop.c）各自保留
 * 独立的桌面外壳（任务栏/开始菜单 vs 菜单栏/Dock/壁纸），但共享全部应用：
 *   - 经典桌面菜单里可以打开 macOS 原生应用（访达/Safari/备忘录/图片），
 *     在经典窗口里渲染与交互，绝不切到 macOS 桌面；
 *   - macOS 桌面（启动台/聚焦搜索）可以打开经典原生应用（画板/贪吃蛇/
 *     日历/系统监视器/图形演示/操作说明/系统信息/关于/文本编辑器），
 *     在 macOS 窗口里渲染与交互，绝不切到经典桌面。
 *
 * 两边都按「App 编号」调用对端实现，窗口装饰与输入焦点归当前桌面所有。
 * 本头只放编号与跨模块原型；实现分别落在 desktop.c（经典 App）与
 * macdesktop.c（macOS App）。
 * ==========================================================================*/
#ifndef LOONGOS_DESKBRIDGE_H
#define LOONGOS_DESKBRIDGE_H

#include "gfx.h"

/* 经典桌面 App 编号（G_apps 下标）。
 * 既有 0..13 编号被行为基线/测试依赖，绝不可改动；跨桌面托管槽位统一追加在末尾。 */
enum {
    A_TERM = 0, A_INFO, A_DEMO, A_HELP,
    A_CALC, A_MON, A_SET, A_ABOUT, A_FILES, A_EDIT,
    A_INSTALL,               /* 10：既有编号，判据/行为基线依赖，绝不改动 */
    /* P4 桌面拓展：新 App 一律追加在末尾，不打乱上面任何编号 */
    A_CALENDAR,              /* 11 日历：PL031 墙钟月历，可翻月 */
    A_PAINT,                 /* 12 画板：网格画布，触屏/鼠标涂鸦 */
    A_SNAKE,                 /* 13 贪吃蛇：WASD / 方向键，自动推进 */
    /* 69.0-desk：经典桌面托管 macOS 应用的槽位 */
    A_MAC_FINDER,            /* 14 访达 */
    A_MAC_SAFARI,            /* 15 Safari 浏览器 */
    A_MAC_NOTES,             /* 16 备忘录 */
    A_MAC_PHOTOS,            /* 17 图片 */
    A_OFFICE,                /* 18 星办公：文字/表格/演示三件套（office.c） */
    NAPP
};

/* ---- 经典桌面导出：供 macOS 桌面宿主调用 ---- .... */
void classic_host_draw(int app, struct gfx_rect c, int focused);
void classic_host_click(int app, struct gfx_rect c, int x, int y);
int  classic_host_key(int app, int ch);
void classic_host_scroll(int app, int dy);
int  classic_host_tick(int app);          /* 贪吃蛇按 tick 推进；返回 1=状态变化 */

/* ---- macOS 桌面导出：供经典桌面宿主调用 ---- */
int  mac_host_open(int app);              /* 确保核心状态就绪并启动该 App */
void mac_host_mouse(int x, int y);        /* 同步宿主鼠标坐标（内容区悬停用） */
void mac_host_draw(int app, struct gfx_rect c, int focused);
void mac_host_click(int app, struct gfx_rect c, int x, int y);
void mac_host_key(int app, int ch);
void mac_host_scroll(int app, int dy);
void mac_host_clip_key(int app, int ch);   /* 70.0-desk2：托管 mac 应用的 Ctrl+C/V */

#endif /* LOONGOS_DESKBRIDGE_H */

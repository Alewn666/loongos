/* ============================================================================
 * office.h —— 71.0：星办公（LoongOffice）三件套骨架
 * ----------------------------------------------------------------------------
 * 一个窗口里的「文字 / 表格 / 演示」三标签套件，作为经典桌面 App A_OFFICE
 * 实现（office.c），macOS 桌面通过 MA_CL_OFFICE 托管入口打开（deskbridge）。
 * 所有状态与文档缓冲在 office.c；窗口 / 菜单 / 焦点由两套桌面各自管理。
 * ==========================================================================*/
#ifndef LOONGOS_OFFICE_H
#define LOONGOS_OFFICE_H

#include <stdint.h>
#include "gfx.h"

void office_init(int win);
void office_draw(struct gfx_rect cr, int focused, int win);
void office_press(struct gfx_rect cr, int lx, int ly, int win);
void office_key(char c, int win);
void office_scroll(int dy, int win);

#endif /* LOONGOS_OFFICE_H */

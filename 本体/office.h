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

/* 71.0-perf2：文件关联 —— .txt/.md/.log 默认用 Writer、.csv 用 Sheet 打开。
   office_is_office_file 返回 1 表示该路径归星办公处理；
   office_open_path 成功载入返回 0 并切到对应标签，失败返回 -1。 */
int office_is_office_file(const char *path);
int office_open_path(const char *path);

#endif /* LOONGOS_OFFICE_H */

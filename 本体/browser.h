/* browser.h —— Safari 浏览器内核接口（HTTP / HTML / 本地文件与目录）
 *
 * 定位：把「取内容 + 解析 HTML + 排版 + 链接命中」从 macdesktop.c 抽出来，
 * 渲染仍走 gfx_draw.h；macdesktop.c 只负责地址栏/历史/标签栏外壳与事件分发。
 */
#ifndef LOONGOS_BROWSER_H
#define LOONGOS_BROWSER_H

#include "gfx_draw.h"

#define BR_URL_MAX     160
#define BR_TITLE_MAX   64
#define BR_BUF_MAX     4096    /* 兼容 macdesktop.c 的 g_safari_buf 符号 */
#define BR_PAGE_MAX    65536   /* 单页上限：kmalloc 动态分配，不占 BSS */
#define BR_LINE_MAX    256
#define BR_LINE_CHARS  100
#define BR_LINK_MAX    64

extern char g_safari_buf[BR_BUF_MAX];   /* 页面正文（兼容旧测试符号） */
extern int  g_safari_len;
extern char g_browser_url[BR_URL_MAX];  /* 当前完整 URL */
extern char g_browser_title[BR_TITLE_MAX];
extern int  g_browser_err;              /* 0=正常 1=不存在 2=读取失败 3=网络 4=URL非法 5=超限 */
extern int  g_browser_mode;             /* 0=本地文件 1=HTTP */
extern int  g_browser_loading;

int  browser_open(const char *input);           /* 解析 URL、取内容、排版；0 成功 */
void browser_close(void);                      /* 释放 kmalloc 页面与排版表 */
void browser_scroll(int d);                    /* 滚动 d 行（正=向下） */
int  browser_line_count(void);
int  browser_link_count(void);
int  browser_content_draw(struct gfx_rect c);   /* 画正文区（含标题/元信息/链接） */
int  browser_content_click(struct gfx_rect c, int x, int y,
                           char *out, int cap);  /* 命中链接返回 1 并写出目标 URL */

#endif

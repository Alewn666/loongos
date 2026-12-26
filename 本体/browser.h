/* browser.h —— Safari 浏览器内核接口（HTTP / HTML / 本地文件与目录 / 下载）
 *
 * 定位：把「取内容 + 解析 HTML + 排版 + 链接命中 + 下载」从 macdesktop.c 抽出来，
 * 渲染仍走 gfx_draw.h；macdesktop.c 只负责地址栏/历史/标签栏/下载面板外壳与事件分发。
 */
#ifndef LOONGOS_BROWSER_H
#define LOONGOS_BROWSER_H

#include "gfx_draw.h"

#define BR_URL_MAX     160
#define BR_TITLE_MAX   64
#define BR_BUF_MAX     4096    /* 兼容 macdesktop.c 的 g_safari_buf 符号 */
#define BR_PAGE_MAX    524288  /* 单页上限 512KB：kmalloc 动态分配，不占 BSS（真实大站 HTML 可达数百 KB） */
#define BR_LINE_MAX    2048
#define BR_LINE_CHARS  100
#define BR_LINK_MAX    512

/* 下载边界：内存盘总容量 1MB，单文件上限 512KB；落盘走 fs_append 流式写 */
#define BR_DL_DIR      "/home/downloads"
#define BR_DL_MAX      (512 * 1024)
#define BR_DL_FILES    16

/* g_browser_err 取值 */
#define BR_E_OK        0
#define BR_E_NOTFOUND  1
#define BR_E_IO        2
#define BR_E_NET       3
#define BR_E_URL       4
#define BR_E_BIG       5
#define BR_E_HTTP      6
#define BR_E_TLS       7

/* browser_download* 负返回值 */
#define BR_DL_EURL   (-10)
#define BR_DL_ENET   (-11)
#define BR_DL_EHTTP  (-12)
#define BR_DL_EIO    (-13)
#define BR_DL_EBIG   (-14)
#define BR_DL_ENOENT (-15)

struct br_dl_item {
    char name[64];
    int  size;
};

extern char g_safari_buf[BR_BUF_MAX];   /* 页面正文（兼容旧测试符号） */
extern int  g_safari_len;
extern char g_browser_url[BR_URL_MAX];  /* 当前完整 URL（重定向后为最终 URL） */
extern char g_browser_title[BR_TITLE_MAX];
extern char g_browser_content_type[48];
extern int  g_browser_http_status;      /* 最近一次 HTTP 状态码；0=未发起 */
extern int  g_browser_err;              /* BR_E_* */
extern int  g_browser_mode;             /* 0=本地文件 1=HTTP */
extern int  g_browser_loading;
extern int  g_browser_binary;           /* 1=当前 HTTP 资源是二进制，显示下载提示页 */

/* 最近一次下载结果（macdesktop/测试读取） */
extern char g_browser_dl_path[160];
extern int  g_browser_dl_size;
extern int  g_browser_dl_status;        /* 0=未下载 1=成功 -1=失败 */
extern int  g_browser_dl_err;           /* 0 或 BR_DL_E* */

int  browser_open(const char *input);           /* 解析 URL、取内容、排版；0 成功 */
void browser_close(void);                      /* 释放 kmalloc 页面与排版表 */
void browser_scroll(int d);                    /* 滚动 d 行（正=向下） */
int  browser_line_count(void);
int  browser_link_count(void);
int  browser_content_draw(struct gfx_rect c);   /* 画正文区（含标题/元信息/链接） */
int  browser_content_click(struct gfx_rect c, int x, int y,
                           char *out, int cap);  /* 命中链接返回 1 并写出目标 URL */
int  browser_hover_link(struct gfx_rect c, int x, int y,
                        char *out, int cap);     /* 悬停命中链接返回 1（不消费点击） */

/* 下载：browser_download 自动命名存到 /home/downloads；
 * browser_download_to 存到指定文件（或目录，自动命名）；返回字节数或 BR_DL_E*。 */
int  browser_download(const char *url);
int  browser_download_to(const char *url, const char *dest);
int  browser_downloads_list(struct br_dl_item *out, int max);
int  browser_link_is_download(const char *url); /* 链接指向二进制/归档资源 */

#endif

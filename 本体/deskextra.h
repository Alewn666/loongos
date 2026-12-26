/* 70.0-desk2：两套桌面共享的「剪贴板 / 通知中心 / 截图」状态与接口。
 *
 * 设计约束：
 *   - 静态 BSS 总量 < 1KB（内核上界余量 311296 B，4KB 对齐页内不得越界）；
 *   - 截图行缓冲放栈上，不占 BSS；
 *   - 全部逻辑与桌面外壳无关，经典桌面与 macOS 桌面共用同一份状态。
 */
#ifndef LOONGOS_DESKEXTRA_H
#define LOONGOS_DESKEXTRA_H

#define CLIP_CAP     256
#define NOTICE_N     8
#define NOTICE_TEXT  64

struct desk_notice {
    char text[NOTICE_TEXT];
    unsigned int stamp;      /* 全局 10Hz tick，用于气泡自动过期 */
    unsigned char tone;      /* 0=信息 1=成功 2=提醒 */
};

extern char g_clip_buf[CLIP_CAP];
extern int  g_clip_len;
extern struct desk_notice g_notices[NOTICE_N];
extern int  g_notice_head, g_notice_count;
extern int  g_notice_panel;      /* 通知面板展开标志（两套桌面共用） */
extern int  g_notify_enabled;    /* 通知开关 */
extern int  g_snap_enabled;      /* 窗口吸附开关 */

int  clip_copy(const char *s, int n);
int  clip_paste(char *dst, int cap);   /* 追加到 dst 末尾，返回新长度 */
void clip_clear(void);
void notice_push(const char *text, int tone);
void notice_clear(void);
int  desk_notice_recent(unsigned int now_tick);  /* 最近 4 秒有通知 */
void desk_notify_panel_toggle(void);
void desk_screenshot(void);             /* F12：截帧缓冲存 /home/shotN.bmp */

#endif

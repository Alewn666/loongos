#include "loongos.h"   /* 统一内核接口：跨模块声明的唯一事实来源 */
#include "fs.h"        /* 文件系统 API：文件管理器 / 文本编辑器 直接读写 */
/* LoongOS 桌面路线 P4 · GUI 应用生态（desktop.c）
 *
 * 用户诉求（2026-11-11）：
 *   1) 之前那个系统的「开始按钮」根本没用 —— 点开是个空壳菜单，背后没有任何应用。
 *   2) 把 GUI 应用生态做出来。
 *
 * 本轮做法：把「窗口」重新定义为「一个 App 的实例」，所有窗口由统一的 App 注册表驱动：
 *   - struct gapp：每个应用含 name / accent / single（单实例）/ init / draw / press / key / scroll；
 *   - 开始按钮 → 动态开始菜单（列出全部 App + 关机/重启），点应用即开窗口；
 *   - 任务栏：每个打开的窗口一个按钮，可聚焦/还原；窗口数超出时自动均分宽度；
 *   - 多窗口：打开/聚焦/关闭、标题栏拖动、关闭按钮、z 序、脏矩形重绘全部复用既有机制。
 *
 * 应用清单（共 NAPP 个，开始菜单全列）：
 *   终端 / 系统信息 / 图形演示 / 操作说明（原硬编码窗口迁移）
 *   计算器 / 系统监视器 / 设置 / 关于（新增轻量 App）
 *   文件管理器 / 文本编辑器（新增，直接吃 fs.h 的读写 API）
 *
 * 预算：静态状态为窗口池 + App 注册表 + 每 App 小状态（编辑器缓冲 ~1.5KB 为主），
 * 不引 kmalloc。App 缓冲尽量小，避免顶穿 4KB BSS 守卫。
 * 绘图复用 gfx.c 的裁剪栈 / 脏矩形；字形走 kernel.c 的 fb_query_glyph()。
 */
#include <stdint.h>
#include "gfx.h"
#include "gfx_draw.h"
#include "desktop.h"
#include "gfxterm.h"
#include "path.h"      /* 纯函数路径层：修 H1，所有拼接带 cap，见 path.h 注释 */
#include "deskbridge.h" /* 69.0-desk：双桌面应用互通桥（编号 + 对端宿主接口） */
#include "macwm.h"      /* MA_*：经典桌面宿主里托管的 macOS 应用编号 */
#include "deskextra.h"  /* 70.0-desk2：共享剪贴板 / 统一通知中心 / 窗口吸附 */
#include "office.h"     /* 71.0：星办公三件套（A_OFFICE） */
/* P4 桌面拓展：日历 App 读 PL031 墙钟。先立守卫，避免 rtc.h 的 typedef 与本文件重复定义。 */
#define LOONGOS_RTC_TYPES
#include "rtc.h"

typedef unsigned long u64;
typedef unsigned int  u32;

/* ---- P3.1 桌面帧时钟 -------------------------------------------------------
 * kernel.c 的全局 tick 是 10Hz：fs 的 mtime、EL0 看门狗、任务心跳、桌面时钟
 * 都写死「1 tick = 100ms」，改频率会破坏一大片语义。但 GUI 需要 60fps 的
 * 呈现节奏 + 零等待的输入收割，两者必须解耦 —— 这里直接读 AArch64 generic
 * timer 的硬件计数器，只给桌面循环用，不动全局 tick。
 */
static inline u64 dsk_cntpct(void)
{
    u64 v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v;
}
static inline u64 dsk_cntfrq(void)
{
    u64 v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v;
}

/* ---- 配色 ---- */
#define C_WALL_A    GFX_RGB(16, 30, 52)
#define C_WALL_B    GFX_RGB(34, 66, 104)
#define C_DECO      GFX_RGB(48, 88, 130)
#define C_TOPBAR    GFX_RGB(10, 19, 33)
#define C_TASKBAR   GFX_RGB(12, 23, 40)
#define C_TB_LINE   GFX_RGB(56, 92, 140)
#define C_WIN_BG    GFX_RGB(244, 247, 252)
#define C_WIN_TEXT  GFX_RGB(28, 40, 58)
#define C_WIN_DIM   GFX_RGB(104, 120, 142)
#define C_BORDER    GFX_RGB(148, 168, 194)
#define C_SHADOW    GFX_RGB(8, 16, 28)
#define C_TITLE_DIM GFX_RGB(116, 138, 170)
#define C_BLUE      GFX_RGB(45, 108, 210)
#define C_TEAL      GFX_RGB(38, 168, 142)
#define C_VIOLET    GFX_RGB(122, 92, 196)
#define C_ORANGE    GFX_RGB(214, 138, 52)
#define C_RED       GFX_RGB(206, 72, 72)
#define C_ACCENT    GFX_RGB(86, 214, 176)
#define C_WHITE     GFX_RGB(255, 255, 255)
#define C_BTN       GFX_RGB(52, 96, 158)
#define C_BTN_HI    GFX_RGB(74, 132, 208)
#define C_MENU_BG   GFX_RGB(18, 30, 50)
/* P4 视觉焕新：层次感配色（不动任何布局坐标，判据依赖的坐标全部保持原值） */
#define C_WIN_HL    GFX_RGB(255, 255, 255)   /* 窗口/控件顶高光 */
#define C_WIN_SH    GFX_RGB(126, 146, 174)   /* 窗口右下暗边 */
#define C_GLOW      GFX_RGB(58, 108, 160)    /* 壁纸光晕斜纹 */
#define C_TITLE_LO  GFX_RGB(150, 168, 192)   /* 非聚焦标题栏下段 */
#define C_TRANSP    0xFFFFFFFFu

#define TOPBAR_H   38
#define TASKBAR_H  42
#define TITLE_H    28
#define STEP       16
#define CURSOR_W   12
#define CURSOR_H   16
#define MENU_W     232
#define MENU_ROW   26

/* ---- 窗口 = 一个 App 实例 ---- */
#define NWIN 12   /* 桌面同时最多开 12 个窗口（单实例 App 下即 12 个不同 App） */

struct dwin {
    struct gfx_rect r;
    int z;
    int app_id;       /* 指向 G_apps[] 的应用定义 */
    int visible;
    int minimized;    /* 最小化：visible 仍=1（任务栏保留），绘制/命中/聚焦均跳过 */
    int data;         /* 每实例小状态（滚动偏移等） */
    int seq;          /* 同 App 多实例序号（单实例下恒 0） */
};

static struct dwin G_win[NWIN];
/* 交互增强：窗口最大化状态与还原矩形。独立数组，绝不扩 struct dwin
   （test_desktop_apps.py 硬编码 G_win 步长=40B，改结构体会全判据错位）。 */
static int  G_maximized[NWIN];
static struct gfx_rect G_max_saved[NWIN];
static int G_focus = -1;
static int G_inited;
static u64 G_last_sec;
static int G_open_seq;

/* ---- 鼠标状态 ---- */
static int G_mx, G_my, G_mprev;
static int g_switch_mac;        /* 顶栏「切换到 macOS 桌面」按下 → 退出后交给 mac 外壳 */
static struct gfx_rect mac_switch_rect(void)
{
    return (struct gfx_rect){gfx_width() - 164, 6, 156, 26};
}
static int G_drag = -1;                 /* 正在拖动的窗口索引 */
static int G_drag_dx, G_drag_dy;
/* P4 窗口缩放：拖右下角手柄改宽高，与标题栏拖动互斥 */
static int G_resize = -1;               /* 正在缩放的窗口索引 */
static int G_rz_w0, G_rz_h0;            /* 按下时的窗口宽高 */
static int G_rz_mx0, G_rz_my0;          /* 按下时的鼠标坐标 */
static int G_menu_on;
/* 70.0-desk2：窗口吸附（拖到左右边缘中部停顿 → 半屏；再拖回中间 → 还原） */
static struct gfx_rect G_snap_prev[NWIN];
static int G_snap_side[NWIN];           /* 0=未吸附 1=左半 -1=右半 */
static int G_snap_edge, G_snap_armed;
static u64 G_snap_edge_t0;
static int G_cal_on;                    /* 鼠标校准覆盖层是否显示 */
static int G_cal_done;                  /* 已算出偏移，等待用户点一下返回 */
static char G_cal_msg[64];              /* 校准结果（ASCII，字库必定有） */

/* ---- 重绘性能统计（gfxstat）：桌面退出时串口打印，供真机自查与优化对比 ----
 * 只统计「真正发生重绘」的帧；redraws_per_present 反映一帧被拆成几次全量重绘。 */
static volatile u64 G_present_cyc;      /* gfx_present() 实际重绘累计 CPU 周期 */
static volatile u32 G_present_calls;    /* 真正发生重绘的帧数 */
static volatile u32 G_redraw_calls;     /* redraw() 累计执行次数 */

/* 分项渲染计时（仅 GFX_PROFILE 诊断版启用；正式构建零开销）。
   用于回答「一帧重绘到底贵在哪一层」，避免凭感觉优化。 */
#ifdef GFX_PROFILE
static volatile u64 Pf_wall, Pf_top, Pf_win, Pf_task, Pf_menu, Pf_cur;
static volatile u64 Pf_frame, Pf_appdraw;   /* 窗口：框架 vs App draw 回调细分 */
static volatile u32 Pf_n;
#endif

/* ---- App 框架 ---- */
struct gapp {
    const char *name;          /* 开始菜单 / 任务栏显示名 */
    u32 accent;
    int  single;               /* 1 = 单实例（已开则聚焦，不新建） */
    void (*init)(int win);     /* 开窗时调用一次（可 NULL） */
    void (*draw)(struct gfx_rect cr, int focused, int win);
    void (*press)(struct gfx_rect cr, int lx, int ly, int win);  /* 内容区局部坐标 */
    void (*key)(char c, int win);
    void (*scroll)(int dy, int win);
};
/* App 编号（同时是 G_apps 下标）统一在 deskbridge.h 的 enum 中（含 69.0-desk
 * 追加的 4 个 macOS 托管槽位），两份桌面共用同一份编号，避免两边错位。 */
static const struct gapp *G_apps[NAPP];
/* 安装系统 App 状态（仅安装盘可见/可用） */
static int G_inst_disk;                 /* 当前选中的目标盘号 */
static int G_install_armed;             /* 二次确认：第一次点只武装，第二次才真装 */
static u64 G_arm_tick;
static char G_launch_path[PATH_CAP]; /* open_app 前由调用方填；统一 160，杜绝与 full/tmp 错配 */

/* ---- 开始菜单项（动态生成） ---- */
#define MAX_MENU 24
struct menuitem { const char *label; int type; int app_id; const char *cmd; };
#define MI_APP  0
#define MI_EXEC 1
static struct menuitem G_menu[MAX_MENU];
static int G_menu_n;

/* ---- 小工具 ---- */
static u32 mix(u32 a, u32 b, int t)
{
    u32 ar = (a >> 16) & 255u, ag = (a >> 8) & 255u, ab = a & 255u;
    u32 br = (b >> 16) & 255u, bg = (b >> 8) & 255u, bb = b & 255u;
    u32 r  = (ar * (255u - (u32)t) + br * (u32)t) / 255u;
    u32 g  = (ag * (255u - (u32)t) + bg * (u32)t) / 255u;
    u32 bl = (ab * (255u - (u32)t) + bb * (u32)t) / 255u;
    return GFX_RGB(r, g, bl);
}
static int my_strlen(const char *s){ int n=0; while(*s) n++; return n; }
static void my_strcpy(char *d, const char *s){ while(*s){*d++=*s++;} *d=0; }
static int my_atoi(const char *s){ int v=0,neg=0; while(*s==' '||*s=='-'){ if(*s=='-')neg=1; s++; } while(*s>='0'&&*s<='9'){ v=v*10+(*s-'0'); s++; } return neg?-v:v; }
static int my_itoa(char *b, long v)
{
    int n=0; char t[16]; int m=0;
    if (v < 0) { b[n++]='-'; v=-v; }
    if (v == 0) t[m++]='0';
    while (v) { t[m++] = (char)('0' + v%10); v/=10; }
    while (m) b[n++] = t[--m];
    b[n]=0; return n;
}
static void fmt2(char *p, int v)
{
    p[0] = (char)('0' + (v / 10) % 10);
    p[1] = (char)('0' + v % 10);
}
static void fmt_time(char *b, u64 sec)
{
    const char *pre = "已运行 ";
    int i = 0;
    while (*pre) b[i++] = *pre++;
    int m = (int)(sec / 60) % 100, s = (int)(sec % 60);
    fmt2(b + i, m); i += 2;
    b[i++] = ':';
    fmt2(b + i, s); i += 2;
    b[i] = 0;
}
/* 带符号十进制（校准偏移可能为负），返回写入长度 */
static int fmt_signed(char *p, int v)
{
    int n = 0;
    if (v < 0) { p[n++] = '-'; v = -v; }
    else p[n++] = '+';
    char t[12]; int m = 0;
    if (!v) t[m++] = '0';
    while (v) { t[m++] = (char)('0' + v % 10); v /= 10; }
    while (m) p[n++] = t[--m];
    return n;
}

/* 前向声明（函数定义顺序在下方） */
static int my_strcmp(const char *a, const char *b);
static int my_strcmp_eq(const char *a, const char *b);
static void raise_focus_shim(void);
static void refocus(void);
static void fm_draw(struct gfx_rect cr, int f, int w);

/* 内容区内画一个按钮（base=内容矩形；x/y/w/h 为内容内局部坐标） */
static void app_button(struct gfx_rect base, int x, int y, int w, int h,
                       const char *label, u32 bg)
{
    struct gfx_rect br = {base.x + x, base.y + y, w, h};
    gfx_fill(br, bg);
    gfx_rect_draw(br, GFX_RGB(90, 120, 160), 1);
    int tw = gfx_text_w(label);
    gfx_text(br.x + (br.w - tw)/2, br.y + (br.h - 16)/2, label, C_WHITE, C_TRANSP);
}
/* 判定内容区局部坐标 (lx,ly) 是否落在 (x,y,w,h) 内 */
static int app_hit(int lx, int ly, int x, int y, int w, int h)
{
    return lx >= x && lx < x + w && ly >= y && ly < y + h;
}

static struct gfx_rect full_screen(void)
{
    return (struct gfx_rect){0, 0, gfx_width(), gfx_height()};
}
static struct gfx_rect clock_rect(void)
{
    return (struct gfx_rect){gfx_width() - 196, gfx_height() - TASKBAR_H,
                             196, TASKBAR_H};
}
static struct gfx_rect start_rect(void)
{
    return (struct gfx_rect){10, gfx_height() - TASKBAR_H + 8, 78, 26};
}
static struct gfx_rect cursor_rect(int x, int y)
{
    return (struct gfx_rect){x, y, CURSOR_W + 2, CURSOR_H + 2};
}
static struct gfx_rect close_rect(struct gfx_rect r)
{
    return (struct gfx_rect){r.x + r.w - 24, r.y + 4, 20, 22};
}
static struct gfx_rect min_rect(struct gfx_rect r)
{
    return (struct gfx_rect){r.x + r.w - 48, r.y + 4, 20, 22};
}
/* 交互增强：最大化按钮，位于最小化左侧，不与关闭/最小化重叠 */
static struct gfx_rect max_rect(struct gfx_rect r)
{
    return (struct gfx_rect){r.x + r.w - 76, r.y + 4, 20, 22};
}
/* P4 缩放手柄：右下角 14x14，画在内容之上但要避开窗口边框线 */
static struct gfx_rect resize_rect(struct gfx_rect r)
{
    return (struct gfx_rect){r.x + r.w - 14, r.y + r.h - 14, 14, 14};
}

/* 一条线的包围盒（用于脏矩形相交快速拒绝，避免无谓的 Bresenham 全长度遍历） */
static struct gfx_rect line_bbox(int x0, int y0, int x1, int y1)
{
    int lx = x0 < x1 ? x0 : x1, ty = y0 < y1 ? y0 : y1;
    return (struct gfx_rect){lx, ty, (x0 > x1 ? x0 : x1) - lx, (y0 > y1 ? y0 : y1) - ty};
}
/* 窗口绘制范围（含向右下偏移 4px 的阴影），用于「只重绘与脏区相交的窗口」 */
static struct gfx_rect win_extent(int k)
{
    struct gfx_rect r = G_win[k].r;
    return (struct gfx_rect){r.x, r.y, r.w + 4, r.h + 4};
}

/* ---- 开始菜单：动态列出全部 App + 关机/重启 ---- */
static void menu_build(void)
{
    G_menu_n = 0;
    for (int i = 0; i < NAPP && G_menu_n < MAX_MENU; i++) {
        if (!G_apps[i] || !G_apps[i]->name) continue;
        G_menu[G_menu_n].label  = G_apps[i]->name;
        G_menu[G_menu_n].type   = MI_APP;
        G_menu[G_menu_n].app_id = i;
        G_menu[G_menu_n].cmd    = 0;
        G_menu_n++;
    }
    if (G_menu_n < MAX_MENU) {
        G_menu[G_menu_n].label = "关机"; G_menu[G_menu_n].type = MI_EXEC;
        G_menu[G_menu_n].cmd = "poweroff"; G_menu_n++;
    }
    if (G_menu_n < MAX_MENU) {
        G_menu[G_menu_n].label = "重启"; G_menu[G_menu_n].type = MI_EXEC;
        G_menu[G_menu_n].cmd = "reboot"; G_menu_n++;
    }
}
static struct gfx_rect menu_rect(void)
{
    menu_build();
    int h = 8 + G_menu_n * MENU_ROW + 8;
    return (struct gfx_rect){10, gfx_height() - TASKBAR_H - h, MENU_W, h};
}

/* ---- 窗口池 ---- */
static void clamp_win(struct gfx_rect *r)
{
    int w = gfx_width(), h = gfx_height();
    int y0 = TOPBAR_H + 4, y1 = h - TASKBAR_H - 4;
    if (w < 160 || y1 - y0 < 100) return;
    if (r->w > w - 16)  r->w = w - 16;
    if (r->h > y1 - y0) r->h = y1 - y0;
    if (r->w < 120) r->w = 120;
    if (r->h < 96)  r->h = 96;
    if (r->x < 4)             r->x = 4;
    if (r->x > w - 4 - r->w)  r->x = w - 4 - r->w;
    if (r->y < y0)            r->y = y0;
    if (r->y > y1 - r->h)     r->y = y1 - r->h;
}

/* 打开一个 App（单实例已开则聚焦）；返回窗口槽位 */
static int open_app(int app_id)
{
    if (app_id < 0 || app_id >= NAPP || !G_apps[app_id]) return -1;
    if (G_apps[app_id]->single) {
        for (int i = 0; i < NWIN; i++)
        if (G_win[i].visible && G_win[i].app_id == app_id) {
            G_win[i].minimized = 0;
            G_focus = i; raise_focus_shim(); return i;
        }
    }
    int slot = -1;
    for (int i = 0; i < NWIN; i++)
        if (!G_win[i].visible) { slot = i; break; }
    if (slot < 0) {            /* 全开满：复用 z 最小的可见窗口 */
        slot = 0;
        for (int i = 1; i < NWIN; i++)
            if (G_win[i].z < G_win[slot].z) slot = i;
    }
    int big = (app_id == A_TERM);
    int hostmac = (app_id >= A_MAC_FINDER && app_id <= A_MAC_PHOTOS);
    struct gfx_rect r;
    if (hostmac) {
        /* 69.0-desk：托管的 macOS 应用按它自己的窗口比例开（560x380 居中），
           内容区布局（Finder 侧栏 / Safari 地址栏 / 备忘录列表）才不挤。 */
        r = (struct gfx_rect){(gfx_width() - 560) / 2, TOPBAR_H + 24, 560, 380};
    } else if (app_id == A_OFFICE) {
        /* 71.0：星办公套件要摆下三标签 + 工具栏 + 网格/画布，给大一档窗口 */
        int w = gfx_width() - 160, h = gfx_height() - 160;
        if (w > 640) w = 640;
        if (h > 440) h = 440;
        if (w < 380) w = 380;
        if (h < 300) h = 300;
        r = (struct gfx_rect){(gfx_width() - w) / 2, TOPBAR_H + 10, w, h};
    } else if (app_id == A_FILES) {
        /* 71.0-perf2：Finder 风格文件管理器给 560x380，图标网格一次能看 3 行 */
        int w = gfx_width() - 160, h = gfx_height() - 170;
        if (w > 560) w = 560;
        if (h > 380) h = 380;
        if (w < 380) w = 380;
        if (h < 300) h = 300;
        r = (struct gfx_rect){(gfx_width() - w) / 2, TOPBAR_H + 24, w, h};
    } else {
        r = (struct gfx_rect){40 + (G_open_seq % 6) * 26,
                              TOPBAR_H + 6 + (G_open_seq % 5) * 24,
                              big ? 460 : 380, big ? 340 : 300};
    }
    clamp_win(&r);
    G_win[slot].r = r;
    G_win[slot].app_id = app_id;
    G_win[slot].visible = 1;
    G_win[slot].minimized = 0;
    G_win[slot].data = 0;
    G_maximized[slot] = 0;          /* 复用槽位不继承旧 App 的最大化/吸附状态 */
    G_snap_side[slot] = 0;
    G_snap_prev[slot] = (struct gfx_rect){0, 0, 0, 0};
    if (G_drag == slot) G_drag = -1;
    if (G_resize == slot) G_resize = -1;
    G_win[slot].seq = G_open_seq++;
    G_focus = slot;
    raise_focus_shim();
    if (G_apps[app_id]->init) G_apps[app_id]->init(slot);
    return slot;
}

/* z 序提升（gfx 纯函数版，避免重复依赖） */
static int top_z(void)
{
    int m = 0;
    for (int i = 0; i < NWIN; i++) if (G_win[i].z > m) m = G_win[i].z;
    return m + 1;
}
static void raise_focus_shim(void)
{
    if (G_focus < 0) return;
    G_win[G_focus].z = top_z();
    gfx_damage(full_screen());
}
static void refocus(void)
{
    for (int i = 0; i < NWIN; i++)
        if (G_win[i].visible && !G_win[i].minimized) { G_focus = i; return; }
    G_focus = -1;
}
static void focus_win(int i)
{
    if (i < 0 || i >= NWIN || !G_win[i].visible) return;
    G_focus = i;
    raise_focus_shim();
}
static void move_focus(int dx, int dy)
{
    if (G_focus < 0) return;
    struct gfx_rect old = win_extent(G_focus);
    G_win[G_focus].r.x += dx;
    G_win[G_focus].r.y += dy;
    clamp_win(&G_win[G_focus].r);
    /* 只重画旧∪新窗口包围盒（含阴影），杜绝残影且不再整屏重绘 */
    gfx_damage(gfx_union(old, win_extent(G_focus)));
}
static int top_win_at(int x, int y)
{
    int best = -1, best_z = 0;
    for (int i = 0; i < NWIN; i++) {
        if (!G_win[i].visible || G_win[i].minimized) continue;
        if (!gfx_hit(G_win[i].r, x, y)) continue;
        if (best < 0 || G_win[i].z > best_z) { best = i; best_z = G_win[i].z; }
    }
    return best;
}

/* =================== App 实现 =================== */

/* —— 终端（复用 gfxterm） —— */
static void term_draw(struct gfx_rect cr, int f, int w){ (void)f;(void)w; gfxterm_draw(cr, f); }
static void term_key(char c, int w)
{
    (void)w;
    /* 70.0-desk2：Ctrl+C 复制输入行、Ctrl+V 粘贴剪贴板（两套桌面共用） */
    if (c == 3) {
        clip_copy(gfxterm_line(), -1);
        notice_push("已复制终端输入行", 0);
        gfx_damage(full_screen());
        return;
    }
    if (c == 22) {
        if (g_clip_len > 0) {
            gfxterm_paste(g_clip_buf);
            notice_push("已粘贴到终端", 0);
            gfx_damage(full_screen());
        }
        return;
    }
    gfxterm_key(c);
}
/* 事件版终端按键：Ctrl+C/V 语义不变，其余（含方向键/Home/End/Delete）交 gfxterm */
static void term_key_ev(const struct kbd_ev *ev)
{
    if (!ev) return;
    if (ev->code == KEV_CHAR) {
        if (ev->ch == 3) {
            clip_copy(gfxterm_line(), -1);
            notice_push("已复制终端输入行", 0);
            gfx_damage(full_screen());
            return;
        }
        if (ev->ch == 22) {
            if (g_clip_len > 0) {
                gfxterm_paste(g_clip_buf);
                notice_push("已粘贴到终端", 0);
                gfx_damage(full_screen());
            }
            return;
        }
    }
    gfxterm_key_ev(ev);
}

static void term_scroll(int dy, int w){ (void)w; gfxterm_scroll(dy > 0 ? 2 : -2); }

/* —— 安装系统（第四十五轮：仅安装盘可见，可选目标硬盘） ——
 * 从 ISO 启动时 UEFI stub 会提供 payload.img（install_media_present()=1），
 * 桌面才注册这个 App；装好的系统从硬盘启动时没有该镜像，开始菜单里
 * 根本不出现，install 命令也会被 no-esp-payload 守卫挡掉。
 * 交互：点磁盘行/「切换磁盘」选目标盘 → 「检查磁盘」→ 二次确认「清空并安装」
 *       → gfxterm_exec("install <盘号> yes")，输出落在终端窗口。 */
#define INST_ROW0 40
#define INST_ROWH 22
#define INST_MAXROW 4

static void inst_cmd(char *out, int cap)
{
    int k = 0;
    const char *p = "install ";
    while (*p && k < cap - 1) out[k++] = *p++;
    if (k < cap - 1) k += my_itoa(out + k, (long)G_inst_disk);
    p = " yes";
    while (*p && k < cap - 1) out[k++] = *p++;
    out[k] = 0;
}

static void install_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    gfx_clip_push(cr);
    gfx_fill((struct gfx_rect){cr.x + 1, cr.y + 1, cr.w - 2, 2}, G_apps[A_INSTALL]->accent);
    gfx_text(cr.x + 14, cr.y + 8,  "安装系统 · 选择目标硬盘", C_WIN_TEXT, C_TRANSP);
    gfx_text(cr.x + 14, cr.y + 24, "会清空选中磁盘的全部数据", C_WIN_DIM, C_TRANSP);

    int nd = blk_disk_count();
    if (nd <= 0) {
        gfx_text(cr.x + 14, cr.y + INST_ROW0 + 6, "没有可用磁盘", C_RED, C_TRANSP);
    } else {
        if (G_inst_disk < 0 || G_inst_disk >= nd) G_inst_disk = 0;
        for (int i = 0; i < nd && i < INST_MAXROW; i++) {
            int y = INST_ROW0 + i * INST_ROWH;
            if (i == G_inst_disk)
                gfx_fill((struct gfx_rect){cr.x + 8, cr.y + y, cr.w - 24, 20}, C_BTN_HI);
            char line[64];
            int m = 0;
            line[m++] = i == G_inst_disk ? '>' : ' ';
            line[m++] = '['; m += my_itoa(line + m, (long)i); line[m++] = ']'; line[m++] = ' ';
            const char *nm = blk_disk_name(i);
            if (!nm) nm = "?";
            while (*nm && m < 44) line[m++] = *nm++;
            line[m++] = ' ';
            m += my_itoa(line + m, (long)(blk_disk_capacity_bytes(i) / (1024 * 1024)));
            { const char *u = " MB"; while (*u) line[m++] = *u++; }
            line[m] = 0;
            gfx_text(cr.x + 14, cr.y + y + 2, line,
                     i == G_inst_disk ? C_WHITE : C_WIN_TEXT, C_TRANSP);
        }
    }
    int by = INST_ROW0 + INST_MAXROW * INST_ROWH + 14;
    app_button(cr, 14,  by,      100, 26, "切换磁盘", C_BTN);
    app_button(cr, 122, by,      100, 26, "检查磁盘", C_BTN);
    app_button(cr, 14,  by + 36, 210, 30,
               G_install_armed ? "再点一次确认清空" : "清空并安装",
               G_install_armed ? C_RED : C_BTN);
    gfx_text(cr.x + 14, cr.y + by + 74,
             G_install_armed ? "30 秒内再点一次才真正安装" : "安装后关机移除光盘即可",
             G_install_armed ? C_RED : C_WIN_DIM, C_TRANSP);
    gfx_clip_pop();
}

static void install_press(struct gfx_rect cr, int lx, int ly, int w)
{
    (void)w;
    int nd = blk_disk_count();
    /* 1. 点磁盘行直接选中 */
    for (int i = 0; i < nd && i < INST_MAXROW; i++) {
        if (app_hit(lx, ly, 8, INST_ROW0 + i * INST_ROWH, cr.w - 24, 20)) {
            G_inst_disk = i; G_install_armed = 0; gfx_damage(full_screen()); return;
        }
    }
    int by = INST_ROW0 + INST_MAXROW * INST_ROWH + 14;
    /* 2. 循环切换 */
    if (app_hit(lx, ly, 14, by, 100, 26)) {
        if (nd > 0) G_inst_disk = (G_inst_disk + 1) % nd;
        G_install_armed = 0; gfx_damage(full_screen()); return;
    }
    /* 3. 检查磁盘：在终端里跑 disks */
    if (app_hit(lx, ly, 122, by, 100, 26)) {
        gfxterm_exec("disks"); focus_win(open_app(A_TERM)); return;
    }
    /* 4. 二次确认后真正安装 */
    if (app_hit(lx, ly, 14, by + 36, 210, 30)) {
        if (!G_install_armed) {
            G_install_armed = 1; G_arm_tick = tick; gfx_damage(full_screen()); return;
        }
        G_install_armed = 0;
        if (nd <= 0) {                       /* 无盘：不执行安装，给明确提示 */
            gfxterm_exec("disks");
            focus_win(open_app(A_TERM));
            gfx_damage(full_screen());
            return;
        }
        char cmd[40];
        inst_cmd(cmd, sizeof cmd);
        /* 安装是同步长命令（写 12MB 镜像 + 格式化整盘，手机 QEMU 下几十秒）：
           先把终端窗口切到前台并画一帧，再开实时刷新，让每一步进度立刻可见。
           旧实现先 exec 再开窗，期间主循环冻结、屏幕毫无反馈，被误判为死机。 */
        focus_win(open_app(A_TERM));
        gfx_damage(full_screen()); gfx_present();
        gfxterm_live(1);
        gfxterm_exec(cmd);
        gfxterm_live(0);
        gfx_damage(full_screen()); gfx_present();
    }
}

/* —— 系统信息 / 图形演示 / 操作说明（静态文本） —— */
static void info_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    const char *lines[] = {
        "内核  LoongOS AArch64（自研 EL1）",
        "",
        "鼠标  点击 / 拖动窗口 / 校准",
        "终端  可执行全部 shell 命令",
        "电源  PSCI 优雅关机 / 重启",
        "App   开始菜单全列，点开即用",
    };
    /* 分辨率行用实际帧缓冲尺寸（高分辨率启动时不再谎报 800x600） */
    char sb[48]; int q = 0;
    const char *pre = "屏幕  32bpp 图形界面 ";
    while (*pre && q < (int)sizeof(sb) - 12) sb[q++] = *pre++;
    unsigned vv[2] = { gfx_width(), gfx_height() };
    for (int k = 0; k < 2; k++) {
        char nb[8]; int dn = 0; unsigned v = vv[k];
        if (!v) v = 1;
        while (v && dn < 7) { nb[dn++] = (char)('0' + v % 10); v /= 10; }
        while (dn > 0 && q < (int)sizeof(sb) - 2) sb[q++] = nb[--dn];
        if (k == 0 && q < (int)sizeof(sb) - 2) sb[q++] = 'x';
    }
    sb[q] = 0;
    lines[1] = sb;
    for (int i = 0; i < 6; i++)
        gfx_text(cr.x + 16, cr.y + 12 + i * 22, lines[i], C_WIN_TEXT, C_TRANSP);
}
static void demo_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    const char *lines[] = {
        "图形栈特性演示：",
        "裁剪 / 命中 / z 序",
        "脏矩形局部重绘",
        "本窗口按 W A S D 移动",
        "本窗口按 1..9 聚焦",
        "Ctrl+Shift+F1 返回终端",
    };
    for (int i = 0; i < 6; i++)
        gfx_text(cr.x + 16, cr.y + 12 + i * 22, lines[i], C_WIN_TEXT, C_TRANSP);
}
static void help_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    const char *lines[] = {
        "鼠标左键  点击 / 拖动窗口",
        "标题栏方框  一键放大 / 还原",
        "开始菜单  日历/画板/贪吃蛇",
        "终端窗口  直接敲命令",
        "信息窗口 WASD 移动 / Tab 切换",
        "Ctrl+Shift+F1 返回终端",
    };
    for (int i = 0; i < 6; i++)
        gfx_text(cr.x + 16, cr.y + 12 + i * 22, lines[i], C_WIN_TEXT, C_TRANSP);
}

/* —— 计算器 —— */
static char  calc_s[24] = "0";
static long  calc_acc;
static int   calc_op;       /* 0 无 / 1 + / 2 - / 3 * / 4 / */
static int   calc_fresh;    /* 1 = 当前显示是新数（下一数字键起新数） */
static int   calc_err;

static long calc_apply(long a, long b, int op)
{
    if (op == 1) return a + b;
    if (op == 2) return a - b;
    if (op == 3) return a * b;
    if (op == 4) { if (b == 0) { calc_err = 1; return 0; } return a / b; }
    return b;
}
static void calc_reset(void)
{
    calc_s[0]='0'; calc_s[1]=0; calc_acc=0; calc_op=0; calc_fresh=1; calc_err=0;
}
static void calc_digit(char k)
{
    if (calc_fresh) { calc_s[0]=k; calc_s[1]=0; calc_fresh=0; }
    else if (my_strlen(calc_s) < 15) { int n=my_strlen(calc_s); calc_s[n]=k; calc_s[n+1]=0; }
}
static void calc_op_do(int op)
{
    long v = my_atoi(calc_s);
    if (calc_op == 0) calc_acc = v;
    else calc_acc = calc_apply(calc_acc, v, calc_op);
    calc_op = op;
    if (calc_err) { calc_reset(); return; }
    my_itoa(calc_s, calc_acc); calc_fresh = 1;
}
static void calc_eq(void)
{
    if (calc_op != 0) {
        long v = my_atoi(calc_s);
        long r = calc_apply(calc_acc, v, calc_op);
        calc_acc = 0; calc_op = 0;
        if (calc_err) { calc_reset(); return; }
        my_itoa(calc_s, r);
    }
    calc_fresh = 1;
}
static void calc_key(char k, int w)
{
    (void)w;
    if (k >= '0' && k <= '9') calc_digit(k);
    else if (k == '+') calc_op_do(1);
    else if (k == '-') calc_op_do(2);
    else if (k == '*') calc_op_do(3);
    else if (k == '/') calc_op_do(4);
    else if (k == '=') calc_eq();
    else if (k == 'C' || k == 'c') calc_reset();
}
static const char calc_keys[4][5] = { "789/", "456*", "123-", "C0=+" };
static struct gfx_rect calc_key_rect(struct gfx_rect cr, int col, int row)
{
    int pad = 8, gap = 6, disp_h = 44;
    int gw = (cr.w - 2*pad - 3*gap) / 4;
    int gh = (cr.h - disp_h - pad*2 - 4*gap) / 4;
    return (struct gfx_rect){cr.x + pad + col*(gw+gap),
                             cr.y + disp_h + pad + row*(gh+gap), gw, gh};
}
static void calc_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    gfx_clip_push(cr);
    gfx_fill((struct gfx_rect){cr.x + 8, cr.y + 8, cr.w - 16, 40},
             GFX_RGB(228, 234, 244));
    gfx_rect_draw((struct gfx_rect){cr.x + 8, cr.y + 8, cr.w - 16, 40},
                  GFX_RGB(150, 170, 200), 1);
    const char *disp = calc_err ? "Err" : calc_s;
    int tw = gfx_text_w(disp);
    gfx_text(cr.x + cr.w - 12 - tw, cr.y + 8 + 12, disp, C_WIN_TEXT, C_TRANSP);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            struct gfx_rect br = calc_key_rect(cr, c, r);
            char k = calc_keys[r][c];
            u32 bg = (k=='+'||k=='-'||k=='*'||k=='/') ? C_TEAL
                   : (k=='='||k=='C') ? C_ORANGE : C_BTN;
            gfx_fill(br, bg);
            gfx_rect_draw(br, GFX_RGB(90,120,160), 1);
            int tw2 = gfx_text_w(&k);
            gfx_text(br.x + (br.w - tw2)/2, br.y + (br.h - 16)/2, &k, C_WHITE, C_TRANSP);
        }
    gfx_clip_pop();
}
static void calc_press(struct gfx_rect cr, int lx, int ly, int w)
{
    (void)w;
    if (ly < 52) return;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            struct gfx_rect br = calc_key_rect(cr, c, r);
            if (gfx_hit(br, lx + cr.x, ly + cr.y)) {
                calc_key(calc_keys[r][c], w);
                gfx_damage(full_screen());
                return;
            }
        }
}
static void calc_init(int w){ (void)w; calc_reset(); }

/* —— 系统监视器 —— */
static void mon_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    u32 used=0, total=0; fs_statfs(&used, &total);
    int ncpu = 0; for (int i = 0; i < 4; i++) if (smp_online[i]) ncpu++;
    char buf[48];
    gfx_text(cr.x + 12, cr.y + 10, "系统监视器（实时）", C_WIN_TEXT, C_TRANSP);
    int row = 0;
    #define MON(label, val) do { \
        int n = 0; const char *p = label; while (*p) buf[n++] = *p++; \
        buf[n++] = ' '; n += my_itoa(buf + n, (long)(val)); \
        gfx_text(cr.x + 12, cr.y + 36 + row*20, buf, C_WIN_TEXT, C_TRANSP); row++; \
    } while (0)
    MON("运行时长(s)", (long)(tick / 10));
    MON("唤醒频率(Hz)", (long)g_wake_hz);
    MON("Timer IRQ",   (long)g_timer_irqs);
    MON("在线核",      (long)ncpu);
    MON("桌面态",      (long)g_desktop_active);
    MON("磁盘块已用",  (long)used);
    MON("磁盘块总计",  (long)total);
    #undef MON
}

/* —— 设置 —— */
/* 运行时分辨率切换：点一次跳到下一个白名单预设（仅 ramfb 路径可热切）。
   失败（virtio-gpu/无 ramfb）保持原样并提示。 */
static void set_res_cycle(void)
{
    int n = fb_res_preset_count();
    if (n <= 0) return;
    int cur = 0;
    for (int i = 0; i < n; i++) {
        u32 pw = 0, ph = 0;
        if (fb_res_preset_get(i, &pw, &ph) == 0 &&
            (int)pw == gfx_width() && (int)ph == gfx_height()) { cur = i; break; }
    }
    int ok = 0, r = -1;
    for (int k = 1; k <= n && !ok; k++) {
        int j = (cur + k) % n;
        u32 pw = 0, ph = 0;
        if (fb_res_preset_get(j, &pw, &ph) != 0) continue;
        r = fb_res_set(pw, ph);
        if (r == 0) ok = 1;
        else if (r == -3) break;          /* 后端不支持，换尺寸也没用 */
    }
    if (!ok) {
        notice_push(r == -3 ? "当前显示后端不支持运行时切换"
                            : "分辨率切换失败", 0);
        gfx_damage(full_screen());
        return;
    }
    for (int i = 0; i < NWIN; i++)
        if (G_win[i].visible) clamp_win(&G_win[i].r);
    G_mx = gfx_width() / 2; G_my = gfx_height() / 2;
    G_drag = -1; G_resize = -1;
    notice_push("分辨率已切换（本次运行有效）", 0);
    gfx_damage(full_screen());
}

static void set_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    gfx_clip_push(cr);
    gfx_text(cr.x + 14, cr.y + 12, "设置", C_WIN_TEXT, C_TRANSP);
    gfx_text(cr.x + 14, cr.y + 36, "鼠标偏移不对？点下面重新校准", C_WIN_DIM, C_TRANSP);
    app_button(cr, 14, 60, 162, 26, "鼠标校准", C_BTN);
    app_button(cr, 14, 94, 162, 26, "关于本机", C_BTN);
    app_button(cr, 14, 128, 162, 26, "系统监视器", C_BTN);
    app_button(cr, 14, 162, 162, 26, "文件管理器", C_BTN);
    /* 70.0-desk2：共享剪贴板 / 通知中心 / 窗口吸附 / 截图开关 */
    app_button(cr, 14, 196, 162, 26, "清空剪贴板", C_BTN);
    app_button(cr, 196, 196, 162, 26, g_notify_enabled ? "通知：开" : "通知：关", C_BTN);
    app_button(cr, 14, 230, 162, 26, g_snap_enabled ? "吸附：开" : "吸附：关", C_BTN);
    app_button(cr, 196, 230, 162, 26, "立即截图", C_BTN);
    /* 分辨率：显示当前实际尺寸，点按循环切换预设（仅 ramfb 可热切） */
    {
        char resl[40]; int rn = 0;
        const char *rl = "分辨率：";
        while (rl[rn]) { resl[rn] = rl[rn]; rn++; }
        char nb[12]; int k;
        my_itoa(nb, gfx_width()); k = 0; while (nb[k]) resl[rn++] = nb[k++];
        resl[rn++] = 'x';
        my_itoa(nb, gfx_height()); k = 0; while (nb[k]) resl[rn++] = nb[k++];
        resl[rn] = 0;
        app_button(cr, 196, 60, 162, 26, resl, C_BTN);
        gfx_text(cr.x + 196, cr.y + 92, "点按切换下个预设", C_WIN_DIM, C_TRANSP);
    }
    char prev[40];
    int n = 0;
    const char *lb = "剪贴板: ";
    while (lb[n]) { prev[n] = lb[n]; n++; }
    for (int i = 0; i < g_clip_len && n < 36; i++) {
        char ch = g_clip_buf[i];
        prev[n++] = (ch >= 32 && ch < 127) ? ch : '?';
    }
    prev[n] = 0;
    gfx_text(cr.x + 14, cr.y + 264, prev, C_WIN_DIM, C_TRANSP);
    gfx_clip_pop();
}
static void set_press(struct gfx_rect cr, int lx, int ly, int w)
{
    (void)w;
    if (app_hit(lx, ly, 14, 60, 162, 26)) {
        G_cal_on = 1; G_cal_done = 0; G_cal_msg[0] = 0; G_menu_on = 0;
        gfx_damage(full_screen());
    } else if (app_hit(lx, ly, 196, 60, 162, 26)) {
        set_res_cycle();
    } else if (app_hit(lx, ly, 14, 94, 162, 26)) {
        open_app(A_ABOUT);
    } else if (app_hit(lx, ly, 14, 128, 162, 26)) {
        open_app(A_MON);
    } else if (app_hit(lx, ly, 14, 162, 162, 26)) {
        open_app(A_FILES);
    } else if (app_hit(lx, ly, 14, 196, 162, 26)) {
        clip_clear(); notice_push("剪贴板已清空", 0);
        gfx_damage(full_screen());
    } else if (app_hit(lx, ly, 196, 196, 162, 26)) {
        g_notify_enabled = !g_notify_enabled;
        notice_push(g_notify_enabled ? "通知中心已开启" : "通知中心已关闭", 0);
        gfx_damage(full_screen());
    } else if (app_hit(lx, ly, 14, 230, 162, 26)) {
        g_snap_enabled = !g_snap_enabled;
        notice_push(g_snap_enabled ? "窗口吸附已开启" : "窗口吸附已关闭", 0);
        gfx_damage(full_screen());
    } else if (app_hit(lx, ly, 196, 230, 162, 26)) {
        desk_screenshot();
        gfx_damage(full_screen());
    }
}

/* —— 关于 —— */
static void about_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    const char *lines[] = {
        "灵珑系统 · LoongOS",
        "自研 64 位 ARM(AArch64) 操作系统",
        "从 boot.S 第一行手写内核：",
        "GIC / 调度 / FS / ELF / 多设备HID",
        "NVMe · virtio · TCP · 图形桌面",
        "GUI 应用生态（开始菜单启动器）",
    };
    for (int i = 0; i < 6; i++)
        gfx_text(cr.x + 16, cr.y + 14 + i * 22,
                 i==0 ? lines[0] : lines[i], i==0 ? C_BLUE : C_WIN_TEXT, C_TRANSP);
}

/* ======================= P4 桌面拓展：三个新 App =======================
 * 日历 / 画板 / 贪吃蛇。全部追加在 A_INSTALL(10) 之后，不打乱既有编号。
 * 只用静态小缓冲，不引 kmalloc；绘制全部走 gfx 裁剪栈 + 脏矩形。
 */

/* —— 日历（读 PL031 真实墙钟） —— */
static int cal_view_y, cal_view_m;      /* 当前显示的年/月 */
static int cal_inited;
static int cal_days_in_month(int y, int m)
{
    static const int dm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (m < 1) { m = 1; }
    if (m > 12) { m = 12; }
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return dm[m - 1];
}
static void cal_init(int w)
{
    (void)w;
    if (cal_inited) return;
    int y, m, d, hh, mm, ss, wd;
    u64 ep = rtc_now();
    if (ep && rtc_valid()) { rtc_breakdown(ep, &y, &m, &d, &hh, &mm, &ss, &wd); }
    else { y = 2026; m = 1; d = 1; }       /* RTC 不可用时的稳定回退 */
    cal_view_y = y; cal_view_m = m;
    cal_inited = 1;
}
static void cal_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    gfx_clip_push(cr);
    /* 月份标题 */
    char head[32]; int n = 0;
    const char *p = "  ";
    while (*p) head[n++] = *p++;
    n += my_itoa(head + n, cal_view_y);
    head[n++] = '-';
    if (cal_view_m < 10) head[n++] = '0';
    n += my_itoa(head + n, cal_view_m);
    head[n] = 0;
    gfx_text(cr.x + 12, cr.y + 8, head + 2, C_BLUE, C_TRANSP);

    /* 今天（用于高亮，仅当显示的正是当月） */
    int ty = 0, tm = 0, td = 0, twd = 0;
    u64 ep = rtc_now();
    if (ep && rtc_valid()) {
        int hh, mm, ss;
        rtc_breakdown(ep, &ty, &tm, &td, &hh, &mm, &ss, &twd);
    }

    /* 表头 日 一 二 三 四 五 六（中文星期用单字，字库含常用汉字） */
    const char *wdcn[7] = {"日", "一", "二", "三", "四", "五", "六"};
    int cw = (cr.w - 24) / 7;
    for (int i = 0; i < 7; i++)
        gfx_text(cr.x + 12 + i * cw + cw / 2 - 8, cr.y + 32, wdcn[i], C_WIN_DIM, C_TRANSP);

    /* 当月 1 号星期几 */
    u64 first = rtc_epoch_of(cal_view_y, cal_view_m, 1, 12, 0, 0);
    int fy, fm2, fd, fhh, fmm, fss, first_wd = 0;
    rtc_breakdown(first, &fy, &fm2, &fd, &fhh, &fmm, &fss, &first_wd);

    int ndays = cal_days_in_month(cal_view_y, cal_view_m);
    int cellh = 22, gy = cr.y + 54;
    for (int d = 1; d <= ndays; d++) {
        int idx = first_wd + d - 1;
        int row = idx / 7, col = idx % 7;
        int cx = cr.x + 12 + col * cw, cy = gy + row * cellh;
        int is_today = (cal_view_y == ty && cal_view_m == tm && d == td);
        char ds[3];
        if (d >= 10) { ds[0] = '0' + d / 10; ds[1] = '0' + d % 10; ds[2] = 0; }
        else         { ds[0] = '0' + d % 10; ds[1] = 0; }
        if (is_today) {
            gfx_fill((struct gfx_rect){cx, cy, cw - 2, cellh - 2}, C_BLUE);
            gfx_text(cx + cw / 2 - (d >= 10 ? 8 : 4), cy + 3, ds, C_WHITE, C_TRANSP);
        } else {
            gfx_text(cx + cw / 2 - (d >= 10 ? 8 : 4), cy + 3, ds, C_WIN_TEXT, C_TRANSP);
        }
    }
    gfx_text(cr.x + 12, cr.y + cr.h - 24, "A 上月  D 下月  T 回今天", C_WIN_DIM, C_TRANSP);
    gfx_clip_pop();
}
static void cal_key(char c, int win)
{
    (void)win;
    if (c == 'a' || c == 'A') {           /* 上一月 */
        if (--cal_view_m < 1) { cal_view_m = 12; cal_view_y--; }
        gfx_damage(full_screen());
    } else if (c == 'd' || c == 'D') {    /* 下一月 */
        if (++cal_view_m > 12) { cal_view_m = 1; cal_view_y++; }
        gfx_damage(full_screen());
    } else if (c == 't' || c == 'T') {    /* 回今天 */
        cal_inited = 0; cal_init(0);
        gfx_damage(full_screen());
    }
}

/* —— 画板：24x14 网格涂鸦 —— */
#define PAINT_W 24
#define PAINT_H 14
static u8  g_paint[PAINT_W * PAINT_H];    /* 0 = 空白，1..5 = 调色板索引 */
static int g_paint_color = 1;
static void paint_clear(void)
{
    for (int i = 0; i < PAINT_W * PAINT_H; i++) g_paint[i] = 0;
}
static void paint_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    gfx_clip_push(cr);
    int pad = 8, pal_h = 30;
    int cw = (cr.w - 2 * pad) / PAINT_W;
    int ch = (cr.h - 2 * pad - pal_h - 8) / PAINT_H;
    if (cw < 2) { cw = 2; }
    if (ch < 2) { ch = 2; }
    static const u32 pal[6] = {C_WIN_BG, C_RED, C_ORANGE, C_TEAL, C_BLUE, C_VIOLET};
    for (int yy = 0; yy < PAINT_H; yy++)
        for (int xx = 0; xx < PAINT_W; xx++) {
            struct gfx_rect cell = {cr.x + pad + xx * cw, cr.y + pad + yy * ch, cw - 1, ch - 1};
            gfx_fill(cell, pal[g_paint[yy * PAINT_W + xx] % 6]);
        }
    /* 调色板 */
    int py = cr.y + cr.h - pal_h - 2;
    for (int i = 0; i < 6; i++) {
        struct gfx_rect sw = {cr.x + pad + i * 24, py, 20, 20};
        gfx_fill(sw, pal[i]);
        gfx_rect_draw(sw, (i == g_paint_color) ? C_WIN_TEXT : C_BORDER,
                      (i == g_paint_color) ? 2 : 1);
    }
    gfx_text(cr.x + pad + 6 * 24 + 6, py + 3, "C 清屏", C_WIN_DIM, C_TRANSP);
    gfx_clip_pop();
}
static void paint_press(struct gfx_rect cr, int lx, int ly, int win)
{
    (void)win;
    gfx_clip_push(cr);
    int pad = 8, pal_h = 30;
    int cw = (cr.w - 2 * pad) / PAINT_W;
    int ch = (cr.h - 2 * pad - pal_h - 8) / PAINT_H;
    if (cw < 2) { cw = 2; }
    if (ch < 2) { ch = 2; }
    int py = cr.y + cr.h - pal_h - 2;
    /* 调色板命中（局部坐标需加 cr 原点） */
    for (int i = 0; i < 6; i++)
        if (app_hit(lx, ly, pad + i * 24, py - cr.y, 20, 20)) {
            g_paint_color = i; gfx_clip_pop(); gfx_damage(full_screen()); return;
        }
    if (app_hit(lx, ly, pad + 6 * 24 + 6, py - cr.y, 64, 20)) {
        paint_clear(); gfx_clip_pop(); gfx_damage(full_screen()); return;
    }
    int xx = (lx - pad) / cw, yy = (ly - pad) / ch;
    if (xx >= 0 && xx < PAINT_W && yy >= 0 && yy < PAINT_H) {
        g_paint[yy * PAINT_W + xx] = (u8)g_paint_color;
        gfx_damage(full_screen());
    }
    gfx_clip_pop();
}
static void paint_key(char c, int win)
{
    (void)win;
    if (c == 'c' || c == 'C') { paint_clear(); gfx_damage(full_screen()); }
}

/* —— 贪吃蛇：16x12 网格，键盘转向，随 tick 自动推进 —— */
#define SNK_W 16
#define SNK_H 12
#define SNK_MAX 40
static u8  snk_x[SNK_MAX], snk_y[SNK_MAX];  /* 蛇身，[0] 为头 */
static int snk_len, snk_dir, snk_foodx, snk_foody, snk_score, snk_over;
static int snk_inited;
static void snake_reset(void)
{
    snk_len = 3; snk_dir = 1;              /* 1 右 2 左 3 上 4 下 */
    snk_x[0] = 4; snk_y[0] = SNK_H / 2;
    snk_x[1] = 3; snk_y[1] = SNK_H / 2;
    snk_x[2] = 2; snk_y[2] = SNK_H / 2;
    snk_foodx = 10; snk_foody = SNK_H / 2;
    snk_score = 0; snk_over = 0; snk_inited = 1;
}
static void snake_init(int w)
{
    (void)w;
    if (!snk_inited) snake_reset();
}
/* 走一步（不依赖某套桌面的窗口池）：经典桌面用 snake_tick 按 G_win 判断，
   macOS 桌面托管时由 classic_host_tick 直接驱动，两边共用同一份棋盘逻辑。 */
static int snake_step(void)
{
    if (snk_over) return 0;
    int nx = snk_x[0], ny = snk_y[0];
    if (snk_dir == 1) nx++; else if (snk_dir == 2) nx--;
    else if (snk_dir == 3) ny--; else ny++;
    /* 撞墙 */
    if (nx < 0 || nx >= SNK_W || ny < 0 || ny >= SNK_H) { snk_over = 1; return 1; }
    /* 撞自己 */
    for (int i = 0; i < snk_len; i++)
        if (snk_x[i] == nx && snk_y[i] == ny) { snk_over = 1; return 1; }
    int ate = (nx == snk_foodx && ny == snk_foody);
    /* 身体后移 */
    for (int i = snk_len; i > 0; i--) { snk_x[i] = snk_x[i - 1]; snk_y[i] = snk_y[i - 1]; }
    snk_x[0] = nx; snk_y[0] = ny;
    if (ate) {
        if (snk_len < SNK_MAX) snk_len++;
        snk_score += 10;
        /* 简单找空位放食物 */
        int placed = 0;
        for (int t = 0; t < SNK_W * SNK_H && !placed; t++) {
            int fx = (snk_foodx * 7 + 3 + t) % SNK_W;
            int fy = (snk_foody * 5 + 1 + t / SNK_W) % SNK_H;
            int hit = 0;
            for (int i = 0; i < snk_len; i++) if (snk_x[i] == fx && snk_y[i] == fy) { hit = 1; break; }
            if (!hit) { snk_foodx = fx; snk_foody = fy; placed = 1; }
        }
    }
    return 1;
}
/* 由经典桌面主循环 tick 驱动：仅当经典窗口池里有可见的贪吃蛇窗口时推进 */
static int snake_tick(void)
{
    int slot = -1;
    for (int i = 0; i < NWIN; i++)
        if (G_win[i].visible && !G_win[i].minimized && G_win[i].app_id == A_SNAKE) { slot = i; break; }
    if (slot < 0) return 0;
    return snake_step();
}
static void snake_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    gfx_clip_push(cr);
    int pad = 8;
    int cw = (cr.w - 2 * pad) / SNK_W;
    int ch = (cr.h - 2 * pad - 26) / SNK_H;
    if (cw < 2) { cw = 2; }
    if (ch < 2) { ch = 2; }
    /* 棋盘底 */
    gfx_fill((struct gfx_rect){cr.x + pad, cr.y + pad, cw * SNK_W, ch * SNK_H},
             GFX_RGB(28, 42, 64));
    /* 食物 */
    gfx_fill((struct gfx_rect){cr.x + pad + snk_foodx * cw, cr.y + pad + snk_foody * ch,
                               cw - 1, ch - 1}, C_RED);
    /* 蛇身 */
    for (int i = 0; i < snk_len; i++)
        gfx_fill((struct gfx_rect){cr.x + pad + snk_x[i] * cw, cr.y + pad + snk_y[i] * ch,
                                   cw - 1, ch - 1},
                 i == 0 ? C_ACCENT : (i & 1 ? C_TEAL : GFX_RGB(46, 150, 120)));
    /* 状态行 */
    char st[40]; int n = 0;
    const char *p = "分数 "; while (*p) st[n++] = *p++;
    n += my_itoa(st + n, snk_score);
    if (snk_over) { p = "  [游戏结束] R 重开"; while (*p) st[n++] = *p++; }
    else          { p = "  WASD 转向"; while (*p) st[n++] = *p++; }
    st[n] = 0;
    gfx_text(cr.x + pad, cr.y + cr.h - 20, st, C_WIN_TEXT, C_TRANSP);
    gfx_clip_pop();
}
static void snake_key(char c, int win)
{
    (void)win;
    if (c == 'r' || c == 'R') { snake_reset(); gfx_damage(full_screen()); return; }
    int nd = snk_dir;
    if      (c == 'w' || c == 'W') nd = 3;
    else if (c == 's' || c == 'S') nd = 4;
    else if (c == 'a' || c == 'A') nd = 2;
    else if (c == 'd' || c == 'D') nd = 1;
    /* 禁止 180 度掉头 */
    if ((nd == 1 && snk_dir != 2) || (nd == 2 && snk_dir != 1) ||
        (nd == 3 && snk_dir != 4) || (nd == 4 && snk_dir != 3))
        snk_dir = nd;
}

/* —— 文件管理器（Finder 风格） ——
 * 71.0-perf2：旧版是深色文本行列表（[目录] + 字节数）与 mac 桌面观感割裂。
 * 现改为与 macOS 访达一致的布局：左侧边栏（8 个真实路径快捷方式）、
 * 顶部工具栏（后退/前进/当前路径 + 新建/目录/删除）、中间图标网格
 * （文件夹/文档图标 + 选中蓝底）、底部状态栏（项目数/操作提示/图标视图）。
 * 与 mac 访达一致的交互：单击选中、双击进入目录或用星办公/编辑器打开文件；
 * 仍保留新建/删除二次确认与路径过长保护。 */
#define FM_SW_WIDE   132
#define FM_SW_NARROW 104
#define FM_TOOL_H    40
#define FM_STAT_H    22
#define FM_ENTS_MAX  32
static char fm_path[PATH_CAP] = "/";
static int  fm_scroll;
static int  fm_overlong;
static int  fm_sel = -1;
static char fm_sel_name[64];
static int  fm_sel_isdir;
static int  fm_del_armed;
static u64  fm_arm_tick;
static int  fm_newseq;
static char fm_notice[96];
static int  fm_notice_ttl;
static char fm_hist[8][PATH_CAP];
static int  fm_hist_n, fm_hist_i;
static int  fm_dbl_idx = -1;
static u64  fm_dbl_t;
struct fm_ent { char name[64]; int ino; int isdir; int size; };
static struct fm_ent fm_ents[FM_ENTS_MAX];
static int  fm_n;

static const char *const FM_SIDE_NAME[8] = {
    "根目录","用户目录","系统配置","程序","临时文件","设备","进程","软件"
};
static const char *const FM_SIDE_PATH[8] = {
    "/","/home","/etc","/bin","/tmp","/dev","/proc","/usr"
};

static void fm_say(const char *s)
{
    int i = 0;
    while (s[i] && i < (int)sizeof(fm_notice) - 1) { fm_notice[i] = s[i]; i++; }
    fm_notice[i] = 0;
    fm_notice_ttl = 20;
}
static int my_strcmp(const char *a, const char *b){ while(*a&&*a==*b){a++;b++;} return (int)(unsigned char)*a-(int)(unsigned char)*b; }
static int my_strcmp_eq(const char *a, const char *b){ return my_strcmp(a,b)==0; }
static int fm_full(char *out, int cap, const char *child)
{
    return path_join(out, cap, fm_path, child);
}
static void fm_copy(char *d, const char *s, int cap)
{
    int i = 0;
    if (cap <= 0) return;
    while (i < cap - 1 && s[i]) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static int fm_u8_step(char c)
{
    unsigned char b = (unsigned char)c;
    if (b < 0x80) return 1;
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    return 4;
}
static const char *fm_fit(const char *src, int maxw, char *buf, int cap)
{
    if (gfx_text_w(src) <= maxw) return src;
    int i = 0, w = 0;
    while (src[i]) {
        int st = fm_u8_step(src[i]);
        int cw = ((unsigned char)src[i] < 0x80) ? 8 : 16;
        if (w + cw + 16 > maxw) break;
        if (i + st >= cap - 3) break;
        for (int k = 0; k < st; k++) buf[i + k] = src[i + k];
        i += st; w += cw;
    }
    buf[i++] = '.'; buf[i++] = '.'; buf[i] = 0;
    return buf;
}

static void fm_hist_push(const char *path)
{
    if (fm_hist_n > 0 && fm_hist_i >= 0 && fm_hist_i < fm_hist_n &&
        my_strcmp_eq(fm_hist[fm_hist_i], path)) return;
    if (fm_hist_i < fm_hist_n - 1) fm_hist_n = fm_hist_i + 1;
    if (fm_hist_n >= 8) {
        for (int i = 1; i < 8; i++)
            for (int k = 0; k < PATH_CAP; k++) fm_hist[i - 1][k] = fm_hist[i][k];
        fm_hist_n = 7;
    }
    fm_copy(fm_hist[fm_hist_n], path, PATH_CAP);
    fm_hist_i = fm_hist_n;
    fm_hist_n++;
}

static int fm_enter(const char *path)
{
    int ino = fs_lookup(path);
    if (ino <= 0 || fs_isdir(ino) <= 0) return -1;
    fm_copy(fm_path, path, PATH_CAP);
    fm_scroll = 0;
    fm_sel = -1; fm_sel_name[0] = 0; fm_sel_isdir = 0;
    fm_del_armed = 0; fm_overlong = 0; fm_dbl_idx = -1;
    fm_hist_push(fm_path);
    return 0;
}

static void fm_ents_cb(const struct dirent *d, int ino, void *arg)
{
    (void)arg;
    if (!d || d->inum == 0 || !d->name[0]) return;
    if (d->name[0] == '.' && (d->name[1] == 0 || (d->name[1] == '.' && d->name[2] == 0))) return;
    if (fm_n >= FM_ENTS_MAX) return;
    struct fm_ent *e = &fm_ents[fm_n++];
    fm_copy(e->name, d->name, 64);
    e->ino = ino;
    e->isdir = fs_isdir(ino) > 0;
    e->size = fs_filesize(ino);
}

static void fm_load(void)
{
    fm_n = 0;
    int ino = fs_lookup(fm_path);
    if (ino > 0 && fs_isdir(ino) > 0) fs_list(ino, fm_ents_cb, 0);
}

static int fm_sw(struct gfx_rect cr) { return cr.w >= 560 ? FM_SW_WIDE : FM_SW_NARROW; }
static struct gfx_rect fm_side_row(struct gfx_rect cr, int i)
{
    int sw = fm_sw(cr);
    return (struct gfx_rect){cr.x + 6, cr.y + 31 + i * 24, sw - 12, 22};
}
static struct gfx_rect fm_nav_rect(struct gfx_rect cr, int back)
{
    int sw = fm_sw(cr);
    return (struct gfx_rect){cr.x + sw + (back ? 9 : 37), cr.y + 9, 22, 22};
}
static struct gfx_rect fm_btn_rect(struct gfx_rect cr, int k)
{
    int bw = 68, gap = 4, total = 3 * bw + 2 * gap;
    int x0 = cr.x + cr.w - 4 - total;
    return (struct gfx_rect){x0 + k * (bw + gap), cr.y + 9, bw, 22};
}
static int fm_perrow(struct gfx_rect cr)
{
    int avail = cr.w - fm_sw(cr) - 16;
    int p = avail / 78;
    if (p < 2) p = 2;
    if (p > 5) p = 5;
    return p;
}
static int fm_grid_top(struct gfx_rect cr) { return cr.y + FM_TOOL_H; }
static int fm_grid_bot(struct gfx_rect cr) { return cr.y + cr.h - FM_STAT_H; }
static struct gfx_rect fm_cell(struct gfx_rect cr, int i)
{
    int p = fm_perrow(cr);
    int avail = cr.w - fm_sw(cr) - 16;
    int cw = avail / p;
    int col = i % p, row = i / p;
    int gx = cr.x + fm_sw(cr) + 8 + col * cw;
    int gy = fm_grid_top(cr) + 12 + (row - fm_scroll) * 88;
    return (struct gfx_rect){gx, gy, cw - 10, 78};
}
static int fm_vis_rows(struct gfx_rect cr)
{
    int h = fm_grid_bot(cr) - fm_grid_top(cr) - 8;
    int r = h / 88;
    return r < 1 ? 1 : r;
}

static void fm_folder_icon(int fx, int fy, u32 fc)
{
    gfx_roundrect((struct gfx_rect){fx, fy, 58, 44}, fc, 5);
    gfx_roundrect((struct gfx_rect){fx, fy - 6, 26, 9}, fc, 3);
    gfx_blend((struct gfx_rect){fx + 3, fy + 3, 52, 14}, 0xFFFFFFu, 22);
    gfx_fill((struct gfx_rect){fx + 3, fy + 38, 52, 1}, 0x000000u);
}
static void fm_doc_icon(int fx, int fy, u32 col)
{
    gfx_roundrect((struct gfx_rect){fx, fy, 40, 48}, 0xFFFFFFu, 4);
    gfx_rect_draw((struct gfx_rect){fx, fy, 40, 48}, 0xD0D0D6u, 1);
    gfx_fill((struct gfx_rect){fx + 28, fy, 12, 12}, col);
    for (int i = 0; i < 4; i++)
        gfx_fill((struct gfx_rect){fx + 6, fy + 18 + i * 7, 26 - ((i & 1) ? 9 : 0), 2}, 0xB0B0B8u);
}

static void fm_draw_status(struct gfx_rect cr, int n)
{
    int y = fm_grid_bot(cr);
    gfx_fill((struct gfx_rect){cr.x, y, cr.w, FM_STAT_H}, 0xF5F5F7u);
    gfx_line(cr.x, y, cr.x + cr.w, y, 0xC8C8CDu);
    char t[24]; int q = 0;
    if (n >= 10) t[q++] = (char)('0' + (n / 10) % 10);
    t[q++] = (char)('0' + n % 10);
    t[q++] = ' ';
    const char *cn = "个项目";
    for (int k = 0; cn[k]; k++) t[q++] = cn[k];
    t[q] = 0;
    gfx_text(cr.x + 12, y + 3, t, 0x8E8E93u, 0xFFFFFFFFu);
    if (fm_notice[0])
        gfx_text(cr.x + 96, y + 3, fm_notice, fm_del_armed ? C_RED : 0x0A84FFu, 0xFFFFFFFFu);
    else if (fm_overlong)
        gfx_text(cr.x + 96, y + 3, "路径过长", C_RED, 0xFFFFFFFFu);
    gfx_text(cr.x + cr.w - 76, y + 3, "图标视图", 0x8E8E93u, 0xFFFFFFFFu);
}

static void fm_draw(struct gfx_rect cr, int f, int w)
{
    (void)f; (void)w;
    fm_load();
    gfx_clip_push(cr);
    gfx_fill(cr, 0xFFFFFFu);
    int sw = fm_sw(cr);

    /* 侧边栏 */
    gfx_fill((struct gfx_rect){cr.x, cr.y, sw, cr.h}, 0xEFEFF3u);
    gfx_text(cr.x + 14, cr.y + 10, "个人收藏", 0x8E8E93u, 0xFFFFFFFFu);
    for (int i = 0; i < 8; i++) {
        struct gfx_rect rr = fm_side_row(cr, i);
        if (my_strcmp_eq(fm_path, FM_SIDE_PATH[i])) gfx_roundrect(rr, 0xD2D2D8u, 5);
        u32 ic = (i == 0) ? 0x007AFFu : (i == 7) ? 0x5AC8FAu : (i & 1) ? 0x4FA3F7u : 0xFF9F0Au;
        gfx_roundrect((struct gfx_rect){rr.x + 8, rr.y + 5, 12, 12}, ic, 3);
        gfx_text(rr.x + 26, rr.y + 3, FM_SIDE_NAME[i], 0x1D1D1Fu, 0xFFFFFFFFu);
    }
    gfx_fill((struct gfx_rect){cr.x + sw, cr.y, 1, cr.h}, 0xC8C8CDu);

    /* 工具栏 */
    gfx_fill((struct gfx_rect){cr.x + sw + 1, cr.y, cr.w - sw - 1, FM_TOOL_H}, 0xF5F5F7u);
    int can_back = (fm_hist_i > 0);
    int can_fwd = (fm_hist_i >= 0 && fm_hist_i < fm_hist_n - 1);
    struct gfx_rect nb = fm_nav_rect(cr, 1), nf = fm_nav_rect(cr, 0);
    gfx_filled_circle(nb.x + 11, nb.y + 11, 11, can_back ? 0xE2E2E6u : 0xEEEEF0u);
    gfx_filled_circle(nf.x + 11, nf.y + 11, 11, can_fwd ? 0xE2E2E6u : 0xEEEEF0u);
    gfx_text(nb.x + 6, nb.y + 3, "<", can_back ? 0x3A3A3Cu : 0xB8B8BCu, 0xFFFFFFFFu);
    gfx_text(nf.x + 7, nf.y + 3, ">", can_fwd ? 0x3A3A3Cu : 0xB8B8BCu, 0xFFFFFFFFu);
    {
        int px = cr.x + sw + 68;
        int pw = fm_btn_rect(cr, 0).x - 8 - px;
        if (pw > 16) {
            char pb[48];
            const char *nm = fm_fit(fm_path, pw, pb, (int)sizeof pb);
            gfx_clip_push((struct gfx_rect){px, cr.y + 9, pw, 22});
            gfx_text(px, cr.y + 12, nm, 0x1D1D1Fu, 0xFFFFFFFFu);
            gfx_clip_pop();
        }
    }
    {
        static const char *const bl[3] = {"新建文件", "新建目录", "删除"};
        for (int k = 0; k < 3; k++) {
            struct gfx_rect br = fm_btn_rect(cr, k);
            u32 bg = (k == 2 && fm_del_armed) ? 0xD93A32u : 0xE4E4E8u;
            u32 fg = (k == 2 && fm_del_armed) ? 0xFFFFFFu : 0x1D1D1Fu;
            gfx_roundrect(br, bg, 4);
            const char *lb = (k == 2 && fm_del_armed) ? "确认删除" : bl[k];
            int tw = gfx_text_w(lb);
            gfx_text(br.x + (br.w - tw) / 2, br.y + 3, lb, fg, 0xFFFFFFFFu);
        }
    }
    gfx_line(cr.x + sw, cr.y + FM_TOOL_H, cr.x + cr.w, cr.y + FM_TOOL_H, 0xC8C8CDu);

    /* 图标网格 */
    {
        int vis = fm_vis_rows(cr);
        int rows = (fm_n + fm_perrow(cr) - 1) / fm_perrow(cr);
        int maxs = rows - vis;
        if (maxs < 0) maxs = 0;
        if (fm_scroll > maxs) fm_scroll = maxs;
        if (fm_scroll < 0) fm_scroll = 0;
        for (int i = 0; i < fm_n; i++) {
            struct gfx_rect cell = fm_cell(cr, i);
            if (cell.y + cell.h <= fm_grid_top(cr) + 2) continue;
            if (cell.y >= fm_grid_bot(cr) - 2) break;
            int sel = (i == fm_sel);
            if (sel)
                gfx_roundrect((struct gfx_rect){cell.x - 5, cell.y - 4, cell.w + 10, cell.h + 4}, 0xCBE3FFu, 7);
            if (fm_ents[i].isdir) {
                u32 fc = (i & 1) ? 0x4FA3F7u : 0x6FC2F0u;
                fm_folder_icon(cell.x + (cell.w - 58) / 2, cell.y + 12, fc);
            } else {
                fm_doc_icon(cell.x + (cell.w - 40) / 2, cell.y + 10,
                            (i & 1) ? 0x8E8E93u : 0x4FA3F7u);
            }
            {
                char nb2[48];
                const char *nm = fm_fit(fm_ents[i].name, cell.w, nb2, (int)sizeof nb2);
                int nw = gfx_text_w(nm);
                gfx_clip_push((struct gfx_rect){cell.x, cell.y + 60, cell.w, 18});
                gfx_text(cell.x + (cell.w - nw) / 2, cell.y + 62, nm, 0x1D1D1Fu, 0xFFFFFFFFu);
                gfx_clip_pop();
            }
        }
    }

    fm_draw_status(cr, fm_n);
    gfx_clip_pop();
}

/* 自动命名：新建文件N.txt / 新建目录N；重名就递增序号重试，不引入文本输入框 */
static int fm_new(const char *prefix, const char *suffix, int dir)
{
    for (int k = 0; k < 32; k++) {
        char nm[48]; int n = 0;
        const char *p = prefix; while (*p) nm[n++] = *p++;
        n += my_itoa(nm + n, (long)(++fm_newseq));
        p = suffix; while (*p) nm[n++] = *p++;
        nm[n] = 0;
        char full[PATH_CAP];
        if (fm_full(full, sizeof full, nm) < 0) { fm_say("路径过长"); return -1; }
        int rc = dir ? fs_mkdir(full) : fs_createfile(full);
        if (rc > 0) { fm_say(dir ? "已建目录" : "已建文件"); fm_del_armed = 0; return 0; }
        if (rc == FS_DENIED) { fm_say("权限不够"); return -1; }
    }
    fm_say("建不了（重名？）");
    return -1;
}

static void fm_del(void)
{
    if (fm_sel < 0 || fm_sel_name[0] == 0) { fm_say("先点选一项"); fm_del_armed = 0; return; }
    if (!fm_del_armed || tick - fm_arm_tick > 100) {
        fm_del_armed = 1; fm_arm_tick = tick; fm_say("再点一次确认删除");
        gfx_damage(full_screen());
        return;
    }
    fm_del_armed = 0;
    char full[PATH_CAP];
    if (fm_full(full, sizeof full, fm_sel_name) < 0) { fm_say("路径过长"); return; }
    if (fs_unlink(full) == 0) {
        fm_say(fm_sel_isdir ? "已删目录" : "已删文件");
        fm_sel = -1; fm_sel_name[0] = 0; fm_sel_isdir = 0;
    } else {
        fm_say("删不了（非空或权限）");
    }
    gfx_damage(full_screen());
}

static void fm_launch(const char *full)
{
    if (office_is_office_file(full) && office_open_path(full) == 0) {
        open_app(A_OFFICE);
    } else {
        fm_copy(G_launch_path, full, PATH_CAP);
        open_app(A_EDIT);
    }
    gfx_damage(full_screen());
}

static void fm_press(struct gfx_rect cr, int lx, int ly, int w)
{
    (void)w;
    fm_load();
    int ax = cr.x + lx, ay = cr.y + ly;
    int sw = fm_sw(cr);

    /* 侧边栏快捷位置 */
    for (int i = 0; i < 8; i++) {
        if (!gfx_hit(fm_side_row(cr, i), ax, ay)) continue;
        if (fm_enter(FM_SIDE_PATH[i]) != 0) fm_say("目录不存在");
        gfx_damage(full_screen());
        return;
    }
    /* 前进 / 后退 */
    if (gfx_hit(fm_nav_rect(cr, 1), ax, ay)) {
        if (fm_hist_i > 0) { fm_hist_i--; (void)fm_enter(fm_hist[fm_hist_i]); }
        gfx_damage(full_screen());
        return;
    }
    if (gfx_hit(fm_nav_rect(cr, 0), ax, ay)) {
        if (fm_hist_i >= 0 && fm_hist_i < fm_hist_n - 1) { fm_hist_i++; (void)fm_enter(fm_hist[fm_hist_i]); }
        gfx_damage(full_screen());
        return;
    }
    /* 工具栏按钮 */
    if (gfx_hit(fm_btn_rect(cr, 0), ax, ay)) {
        fm_new("新建文件", ".txt", 0); gfx_damage(full_screen()); return;
    }
    if (gfx_hit(fm_btn_rect(cr, 1), ax, ay)) {
        fm_new("新建目录", "", 1); gfx_damage(full_screen()); return;
    }
    if (gfx_hit(fm_btn_rect(cr, 2), ax, ay)) {
        fm_del(); gfx_damage(full_screen()); return;
    }
    if (ay < fm_grid_top(cr) || ay >= fm_grid_bot(cr)) return;
    if (ax < cr.x + sw) return;

    /* 图标网格：单击选中，600ms 内再点同一项双击打开 */
    for (int i = 0; i < fm_n; i++) {
        struct gfx_rect cell = fm_cell(cr, i);
        if (!gfx_hit(cell, ax, ay)) continue;
        char full[PATH_CAP];
        if (fm_full(full, sizeof full, fm_ents[i].name) < 0) {
            fm_overlong = 1; gfx_damage(full_screen()); return;
        }
        fm_overlong = 0;
        u64 now = dsk_cntpct();
        u64 frq = dsk_cntfrq(); if (!frq) frq = 62500000ull;
        int dbl = (fm_dbl_idx == i) && ((now - fm_dbl_t) * 1000 / frq < 600);
        fm_sel = i;
        fm_copy(fm_sel_name, fm_ents[i].name, 64);
        fm_sel_isdir = fm_ents[i].isdir;
        fm_del_armed = 0;
        if (dbl) {
            fm_dbl_idx = -1;
            if (fm_ents[i].isdir) (void)fm_enter(full);
            else fm_launch(full);
            gfx_damage(full_screen());
            return;
        }
        fm_dbl_idx = i;
        fm_dbl_t = now;
        gfx_damage(full_screen());
        return;
    }
}

static void fm_scroll_h(int dy, int w)
{
    (void)w;
    fm_scroll += (dy > 0 ? -1 : 1);
    if (fm_scroll < 0) fm_scroll = 0;
    gfx_damage(full_screen());
}

/* —— 文本编辑器 / 查看器 ——
 * 第四十九轮：修两个真实缺陷（承接第四十八轮「b64 通道可传 2MB 中文文件」）
 *  ① 原 ed_buf[1500] 只读文件前 1499B 却不提示，点「保存」会 fs_setfile 把
 *     大文件截断重写 —— 传进来的大文件一打开再保存就被静默毁掉。现在按
 *     fs_filesize 判真实大小，超限进入只读模式，绝不写回。
 *  ② 原 ed_draw 逐字节把 &ed_buf[start+k] 当 ASCII 画，UTF-8 中文必然乱码；
 *     gfx_text 本身早已支持 UTF-8 / CJK 双宽，改为按码点绘制。
 *  中文输入仍不支持（USB HID 键盘只产 ASCII、无输入法），故含非 ASCII 的文件
 *  一律只读查看：能正确显示，但不允许 ASCII 编辑插坏多字节序列。 */
#define ED_CAP 4096
static char ed_path[PATH_CAP] = "/未命名.txt";  /* 与 G_launch_path 同为 PATH_CAP，ed_load 拷贝安全 */
static char ed_buf[ED_CAP];
static int  ed_len;
static int  ed_cur;
static int  ed_scroll;
static int  ed_dirty;
static int  ed_msg;        /* 0 无 / 1 已保存 / 2 只读未保存 / 3 保存失败 */
static int  ed_msg_ttl;    /* 提示剩余 tick 数（10Hz），约 2 秒后自动消失 */
static int  ed_readonly;   /* 1 = 只读，禁止编辑与保存 */
static int  ed_ro_size;    /* 只读原因 ① 的真实字节数 */
static int  ed_ro_reason;  /* 1 文件超过 ED_CAP / 2 含非 ASCII */

/* 统一设置提示并显示约 2 秒。原实现每个 tick（100ms）就清掉「已保存」，
   用户点完按钮根本看不见反馈；这里给一个稳定的可见窗口。 */
static void ed_set_msg(int m)
{
    ed_msg = m;
    ed_msg_ttl = m ? 20 : 0;
}

/* 返回 s 处一个 UTF-8 码点占几字节；非法序列 / 嵌入 NUL 一律按 1 字节处理，
   保证绘制循环永不越界、永不死循环。gfx_text 内部另有独立的 u8_next 解码。 */
static int ed_u8_len(const unsigned char *s, int left)
{
    unsigned char b = s[0];
    if (b < 0x80) return 1;
    int need;
    if      ((b & 0xE0) == 0xC0) need = 1;
    else if ((b & 0xF0) == 0xE0) need = 2;
    else if ((b & 0xF8) == 0xF0) need = 3;
    else return 1;
    if (need + 1 > left) return 1;
    for (int i = 1; i <= need; i++)
        if ((s[i] & 0xC0) != 0x80) return 1;
    return need + 1;
}

static void ed_load(void)
{
    ed_len = 0; ed_buf[0] = 0; ed_cur = 0; ed_dirty = 0; ed_set_msg(0);
    ed_scroll = 0; ed_readonly = 0; ed_ro_reason = 0; ed_ro_size = 0;
    if (G_launch_path[0]) my_strcpy(ed_path, G_launch_path);
    else my_strcpy(ed_path, "/未命名.txt");
    G_launch_path[0] = 0;

    int ino = fs_lookup(ed_path);
    if (ino <= 0 || fs_filetype(ino) != FS_T_FILE) return;   /* 新文件：可编辑 */

    int sz = fs_filesize(ino);
    if (sz < 0) sz = 0;
    if (sz > (int)sizeof(ed_buf) - 1) {
        /* 超限：只读显示前缀，绝不 fs_setfile 截断原文件 */
        ed_readonly = 1; ed_ro_reason = 1; ed_ro_size = sz;
        int n = fs_readat(ino, 0, (u8 *)ed_buf, sizeof(ed_buf) - 1);
        if (n > 0) { ed_len = n; ed_buf[n] = 0; }
        ed_cur = 0;
        return;
    }
    int n = fs_readfile(ino, (u8 *)ed_buf, sizeof(ed_buf) - 1);
    if (n > 0) { ed_len = n; ed_buf[n] = 0; ed_cur = n; }
    /* 含非 ASCII 或嵌入 NUL：只读查看，避免 ASCII 编辑插坏 UTF-8 多字节序列 */
    for (int i = 0; i < ed_len; i++) {
        if ((unsigned char)ed_buf[i] >= 0x80 || ed_buf[i] == 0) {
            ed_readonly = 1; ed_ro_reason = 2; ed_cur = 0;
            break;
        }
    }
}

static void ed_save(void)
{
    if (ed_readonly) { ed_set_msg(2); return; }   /* 绝不写回，保住原文件 */
    int ino = fs_lookup(ed_path);
    if (ino <= 0) fs_createfile(ed_path);
    ino = fs_lookup(ed_path);
    if (ino <= 0) { ed_set_msg(3); return; }
    if (fs_setfile(ino, (u8 *)ed_buf, (u32)ed_len) == 0) {
        ed_dirty = 0; ed_set_msg(1);
    } else {
        ed_set_msg(3);   /* 权限不足 / 盘满：不再谎报「已保存」 */
    }
}
static void ed_draw(struct gfx_rect cr, int f, int w)
{
    (void)f;(void)w;
    gfx_clip_push(cr);
    gfx_text(cr.x + 8, cr.y + 6, ed_path, C_WIN_TEXT, C_TRANSP);
    if (!ed_readonly && ed_dirty)
        gfx_text(cr.x + cr.w - 20, cr.y + 6, "*", C_RED, C_TRANSP);
    app_button(cr, cr.w - 78, 2, 70, 22, ed_readonly ? "只读" : "保存",
               ed_readonly ? C_TITLE_DIM : C_BTN);

    /* 第二行：左侧只读原因，右侧瞬时状态；两者分区，不盖住正文 */
    int y0 = cr.y + 32;
    if (ed_readonly) {
        char hint[96]; int n = 0;
        const char *p = "只读·"; while (*p) hint[n++] = *p++;
        if (ed_ro_reason == 1) {
            p = "文件太大 "; while (*p) hint[n++] = *p++;
            n += my_itoa(hint + n, (long)ed_ro_size);
            hint[n++] = 'B'; hint[n++] = '>';
            n += my_itoa(hint + n, (long)sizeof(ed_buf) - 1);
            hint[n++] = 'B';
        } else {
            p = "含中文，仅查看"; while (*p) hint[n++] = *p++;
        }
        hint[n] = 0;
        gfx_text(cr.x + 8, cr.y + 24, hint, C_ORANGE, C_TRANSP);
        y0 = cr.y + 46;                 /* 提示占一行，正文整体下移 */
    }
    if      (ed_msg == 1) gfx_text(cr.x + cr.w - 96,  cr.y + 24, "已保存",     C_TEAL, C_TRANSP);
    else if (ed_msg == 2) gfx_text(cr.x + cr.w - 120, cr.y + 24, "只读，未保存", C_RED,  C_TRANSP);
    else if (ed_msg == 3) gfx_text(cr.x + cr.w - 96,  cr.y + 24, "保存失败",   C_RED,  C_TRANSP);

    int x0 = cr.x + 8, maxw = cr.w - 16;
    int row = 0, start = 0, curx = -1, cury = -1;
    for (int i = 0; i <= ed_len; i++) {
        if (i != ed_len && ed_buf[i] != '\n') continue;
        if (row >= ed_scroll) {
            int yy = y0 + (row - ed_scroll) * 18;
            if (yy > cr.y + cr.h - 18) break;
            int px = x0, k = start, line_curx = -1;
            int cur_in_line = (ed_cur >= start && ed_cur <= i);
            while (k < i) {
                int bl = ed_u8_len((const unsigned char *)ed_buf + k, i - k);
                char one[5];
                int cw;
                if (ed_buf[k] == 0) { one[0] = '?'; one[1] = 0; cw = 8; }
                else {
                    for (int t = 0; t < bl; t++) one[t] = ed_buf[k + t];
                    one[bl] = 0;
                    cw = (bl == 1) ? 8 : 16;    /* ASCII 8px，其余 16px 双宽 */
                }
                if (px + cw > x0 + maxw) break; /* 行尾按像素截断，不再按字节数 */
                if (cur_in_line && ed_cur >= k && ed_cur < k + bl) line_curx = px;
                px = gfx_text(px, yy, one, C_WIN_TEXT, C_TRANSP);
                k += bl;
            }
            if (cur_in_line && line_curx < 0) line_curx = px;   /* 行尾光标 */
            if (line_curx >= 0) { curx = line_curx; cury = yy; }
        }
        start = i + 1; row++;
    }
    if (curx >= 0 && cury >= 0)
        gfx_fill((struct gfx_rect){curx, cury, 8, 16}, C_BLUE);
    gfx_clip_pop();
}
static void ed_press(struct gfx_rect cr, int lx, int ly, int w)
{
    (void)w;
    if (app_hit(lx, ly, cr.w - 78, 2, 70, 22)) { ed_save(); gfx_damage(full_screen()); }
}
static void ed_key(char c, int w)
{
    (void)w;
    if (ed_readonly) return;   /* 只读：任何键都不碰缓冲，绝不插坏 UTF-8 序列 */
    /* 70.0-desk2：Ctrl+C 复制全文、Ctrl+V 在光标处插入共享剪贴板 */
    if (c == 3) {
        clip_copy(ed_buf, ed_len);
        notice_push("已复制编辑器内容", 0);
        gfx_damage(full_screen());
        return;
    }
    if (c == 22) {
        if (g_clip_len > 0 && ed_len + g_clip_len < (int)sizeof(ed_buf) - 1) {
            int n = g_clip_len;
            for (int i = ed_len; i > ed_cur; i--) ed_buf[i + n - 1] = ed_buf[i - 1];
            for (int i = 0; i < n; i++) ed_buf[ed_cur + i] = g_clip_buf[i];
            ed_cur += n; ed_len += n; ed_buf[ed_len] = 0;
            ed_dirty = 1; ed_set_msg(0);
            notice_push("已粘贴到编辑器", 0);
            gfx_damage(full_screen());
        }
        return;
    }
    if (c == '\b' || c == 0x7f) {                 /* 退格 */
        if (ed_cur > 0) {
            for (int i = ed_cur; i < ed_len; i++) ed_buf[i-1] = ed_buf[i];
            ed_len--; ed_cur--; ed_dirty = 1; ed_set_msg(0);
            ed_buf[ed_len] = 0;                   /* 补终止符：退格后缓冲区尾部不再残旧字符 */
        }
    } else if (c == '\n' || c == '\r') {
        if (ed_len < (int)sizeof(ed_buf) - 1) {
            for (int i = ed_len; i > ed_cur; i--) ed_buf[i] = ed_buf[i-1];
            ed_buf[ed_cur++] = '\n'; ed_len++; ed_dirty = 1; ed_set_msg(0);
        }
    } else if (c >= 0x20 && c < 0x7f) {          /* 可打印 ASCII */
        if (ed_len < (int)sizeof(ed_buf) - 1) {
            for (int i = ed_len; i > ed_cur; i--) ed_buf[i] = ed_buf[i-1];
            ed_buf[ed_cur++] = c; ed_len++; ed_dirty = 1; ed_set_msg(0);
        }
    }
    gfx_damage(full_screen());
}
/* 事件版编辑器按键：方向/Home/End/Delete/Ctrl 行编辑（ed_cur 已有插入点） */
static void ed_key_ev(const struct kbd_ev *ev)
{
    if (!ev || ed_readonly) return;
    switch (ev->code) {
    case KEV_CHAR: {
        int c = ev->ch;
        if (c == 1)  { ed_cur = 0; break; }                                    /* Ctrl+A */
        if (c == 5)  { ed_cur = ed_len; break; }                               /* Ctrl+E */
        if (c == 2)  { if (ed_cur > 0) ed_cur--; break; }                      /* Ctrl+B */
        if (c == 6)  { if (ed_cur < ed_len) ed_cur++; break; }                 /* Ctrl+F */
        if (c == 11) { ed_len = ed_cur; ed_buf[ed_len] = 0; ed_dirty = 1; ed_set_msg(0); break; } /* Ctrl+K */
        if (c == 21) {                                                         /* Ctrl+U 删到行首 */
            int st = ed_cur;
            while (st > 0 && ed_buf[st - 1] != '\n') st--;
            if (st < ed_cur) {
                int cut = ed_cur - st;
                for (int i = ed_cur; i <= ed_len; i++) ed_buf[i - cut] = ed_buf[i];
                ed_len -= cut; ed_cur = st; ed_dirty = 1; ed_set_msg(0);
            }
            break;
        }
        ed_key((char)c, 0);       /* 打印字符与 Ctrl+C/V 沿用原实现 */
        break;
    }
    case KEV_ENTER: ed_key('\n', 0); break;
    case KEV_BACKSPACE: ed_key('\b', 0); break;
    case KEV_LEFT: if (ed_cur > 0) ed_cur--; break;
    case KEV_RIGHT: if (ed_cur < ed_len) ed_cur++; break;
    case KEV_HOME: {
        int st = ed_cur;
        while (st > 0 && ed_buf[st - 1] != '\n') st--;
        ed_cur = st; break;
    }
    case KEV_END: {
        int e = ed_cur;
        while (e < ed_len && ed_buf[e] != '\n') e++;
        ed_cur = e; break;
    }
    case KEV_DELETE:
        if (ed_cur < ed_len) {
            for (int i = ed_cur; i < ed_len; i++) ed_buf[i] = ed_buf[i + 1];
            ed_len--; ed_dirty = 1; ed_set_msg(0);
        }
        break;
    case KEV_UP: case KEV_DOWN: {
        int ls = ed_cur;
        while (ls > 0 && ed_buf[ls - 1] != '\n') ls--;
        int col = ed_cur - ls;
        if (ev->code == KEV_UP) {
            if (ls > 0) {
                int pe = ls - 1, pls = pe;
                while (pls > 0 && ed_buf[pls - 1] != '\n') pls--;
                int plen = pe - pls;
                if (col > plen) col = plen;
                ed_cur = pls + col;
            }
        } else {
            int le = ed_cur;
            while (le < ed_len && ed_buf[le] != '\n') le++;
            if (le < ed_len) {
                int ns = le + 1, ne = ns;
                while (ne < ed_len && ed_buf[ne] != '\n') ne++;
                int nlen = ne - ns;
                if (col > nlen) col = nlen;
                ed_cur = ns + col;
            }
        }
        break;
    }
    default: return;
    }
    gfx_damage(full_screen());
}

static void ed_scroll_h(int dy, int w){ (void)w; ed_scroll += (dy>0?-3:3); if(ed_scroll<0)ed_scroll=0; gfx_damage(full_screen()); }
static void ed_init(int w){ (void)w; ed_load(); }

/* =================== 69.0-desk：经典桌面托管 macOS 应用 ===================
 * 两套桌面不再互相跳转：在经典桌面里点 macOS 原生应用（访达/Safari/备忘录/
 * 图片），就在经典桌面的窗口体系里本地开窗。窗口标题栏、任务栏按钮、拖动、
 * 缩放、最大化全部走经典桌面既有机制；只有内容区委托给 macdesktop.c 的宿主
 * 接口。mac 侧状态（g_ms）与资料（/home、/proc）照常真实读写。 */
static int mapp_of_win(int win)
{
    if (win < 0 || win >= NWIN) return -1;
    switch (G_win[win].app_id) {
        case A_MAC_FINDER: return MA_FINDER;
        case A_MAC_SAFARI: return MA_SAFARI;
        case A_MAC_NOTES:  return MA_NOTES;
        case A_MAC_PHOTOS: return MA_PHOTOS;
        default:           return -1;
    }
}
static void mapp_init(int win)
{
    int ma = mapp_of_win(win);
    if (ma >= 0) (void)mac_host_open(ma);
}
static void mapp_draw(struct gfx_rect cr, int f, int win)
{
    int ma = mapp_of_win(win);
    if (ma < 0) return;
    mac_host_mouse(G_mx, G_my);
    mac_host_draw(ma, cr, f);
}
static void mapp_press(struct gfx_rect cr, int lx, int ly, int win)
{
    int ma = mapp_of_win(win);
    if (ma < 0) return;
    mac_host_mouse(G_mx, G_my);
    mac_host_click(ma, cr, cr.x + lx, cr.y + ly);
    gfx_damage(full_screen());
}
static void mapp_key(char c, int win)
{
    int ma = mapp_of_win(win);
    if (ma < 0) return;
    mac_host_key(ma, (unsigned char)c);
    gfx_damage(full_screen());
}
static void mapp_scroll(int dy, int win)
{
    int ma = mapp_of_win(win);
    if (ma < 0) return;
    mac_host_scroll(ma, dy);
    gfx_damage(full_screen());
}

/* =================== App 注册表 =================== */
static const struct gapp G_app_defs[NAPP] = {
    [A_TERM]    = {"终端",       C_BLUE,   1, 0, term_draw,   0,          term_key, term_scroll},
    [A_INFO]    = {"系统信息",   C_TEAL,   1, 0, info_draw,   0, 0, 0},
    [A_DEMO]    = {"图形演示",   C_VIOLET, 1, 0, demo_draw,   0, 0, 0},
    [A_HELP]    = {"操作说明",   C_TEAL,   1, 0, help_draw,   0, 0, 0},
    [A_CALC]    = {"计算器",     C_BLUE,   1, calc_init, calc_draw, calc_press, calc_key, 0},
    [A_MON]     = {"系统监视器", C_TEAL,   1, 0, mon_draw,    0, 0, 0},
    [A_SET]     = {"设置",       C_VIOLET, 1, 0, set_draw,    set_press, 0, 0},
    [A_ABOUT]   = {"关于",       C_BLUE,   1, 0, about_draw,  0, 0, 0},
    [A_FILES]   = {"文件管理器", C_ORANGE, 1, 0, fm_draw,     fm_press, 0, fm_scroll_h},
    [A_EDIT]    = {"文本编辑器", C_BLUE,   1, ed_init, ed_draw, ed_press, ed_key, ed_scroll_h},
    [A_INSTALL] = {"安装系统",   C_ORANGE, 1, 0, install_draw, install_press, 0, 0},
    /* P4 桌面拓展：追加在末尾，不打乱 0..10 既有编号 */
    [A_CALENDAR]= {"日历",       C_VIOLET, 1, cal_init, cal_draw, 0, cal_key, 0},
    [A_PAINT]   = {"画板",       C_RED,    1, 0, paint_draw, paint_press, paint_key, 0},
    [A_SNAKE]   = {"贪吃蛇",     C_TEAL,   1, snake_init, snake_draw, 0, snake_key, 0},
    /* 69.0-desk：经典桌面里直接打开的 macOS 原生应用（不切桌面） */
    [A_MAC_FINDER] = {"访达",     C_BLUE,   1, mapp_init, mapp_draw, mapp_press, mapp_key, mapp_scroll},
    [A_MAC_SAFARI] = {"Safari",   C_TEAL,   1, mapp_init, mapp_draw, mapp_press, mapp_key, mapp_scroll},
    [A_MAC_NOTES]  = {"备忘录",   C_ORANGE, 1, mapp_init, mapp_draw, mapp_press, mapp_key, mapp_scroll},
    [A_MAC_PHOTOS] = {"图片",     C_VIOLET, 1, mapp_init, mapp_draw, mapp_press, mapp_key, mapp_scroll},
    [A_OFFICE]     = {"星办公",   C_BLUE,   1, office_init, office_draw, office_press, office_key, office_scroll},
};
static void apps_register(void)
{
    for (int i = 0; i < NAPP; i++) G_apps[i] = &G_app_defs[i];
    /* 第四十五轮：装好的系统（从硬盘启动、无 payload.img）不带安装程序。
       置 NULL 后 menu_build() 会跳过它，open_app(A_INSTALL) 也会被拒绝，
       比只隐藏菜单项更彻底。安装盘上则正常出现在「开始」菜单里。 */
    if (!install_media_present()) G_apps[A_INSTALL] = 0;
}

/* ---- 各层绘制 ---- */
/* 脏矩形感知：只在脏区 r 的行范围内画渐变；斜线先与 r 做包围盒相交，不相交整条跳过 */
static void draw_wallpaper(struct gfx_rect r)
{
    int w = gfx_width(), h = gfx_height();
    int y0 = r.y > 0 ? r.y : 0;
    int y1 = r.y + r.h; if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++)
        gfx_fill((struct gfx_rect){0, y, w, 1},
                 mix(C_WALL_A, C_WALL_B, h > 1 ? (y * 255) / (h - 1) : 0));
    /* 斜纹：主色线 + 右邻 1px 高光，形成有层次的双色光带；脏区不相交整组跳过 */
    for (int i = 0; i < 7; i++) {
        int xa = w - 260 + i * 22, ya = h - TASKBAR_H;
        int xb = w - 90  + i * 22, yb = TOPBAR_H + 56;
        if (!gfx_overlap(r, line_bbox(xa, ya, xb + 2, yb))) continue;
        gfx_line(xa, ya, xb, yb, C_DECO);
        gfx_line(xa + 2, ya, xb + 2, yb, C_GLOW);   /* 高光伴线 */
    }
}
/* 脏矩形感知：脏区与顶栏不相交则整层跳过 */
static void draw_topbar(struct gfx_rect r)
{
    struct gfx_rect bar = {0, 0, gfx_width(), TOPBAR_H + 2};
    if (!gfx_overlap(r, bar)) return;
    int w = gfx_width();
    gfx_fill((struct gfx_rect){0, 0, w, TOPBAR_H}, C_TOPBAR);
    gfx_fill((struct gfx_rect){0, TOPBAR_H - 2, w, 2}, C_BLUE);
    gfx_fill((struct gfx_rect){0, TOPBAR_H - 3, w, 1}, C_GLOW);   /* 分隔高光 */
    gfx_text(16, 11, "灵珑系统  LoongOS", C_WHITE, C_TRANSP);
    struct gfx_rect mb = mac_switch_rect();
    const char *hint = "Ctrl+Shift+F1 返回终端";
    int hw = gfx_text_w(hint);
    if (mb.x - hw - 14 > 240)
        gfx_text(mb.x - hw - 14, 11, hint, C_ACCENT, C_TRANSP);
    gfx_roundrect(mb, 0x2563EBu, 5);
    gfx_rect_draw(mb, 0x60A5FAu, 1);
    {
        const char *lb = "切换到 macOS 桌面";
        int tw = gfx_text_w(lb);
        gfx_text(mb.x + (mb.w - tw) / 2, mb.y + 5, lb, C_WHITE, C_TRANSP);
    }
}

static void draw_button_rect(struct gfx_rect r, const char *label, u32 bg, u32 fg)
{
    gfx_fill(r, bg);
    /* 顶 1px 高光 + 底 1px 暗边：按钮立体感（矩形/文字位置不变） */
    gfx_fill((struct gfx_rect){r.x + 1, r.y + 1, r.w - 2, 1}, mix(bg, C_WIN_HL, 55));
    gfx_fill((struct gfx_rect){r.x + 1, r.y + r.h - 2, r.w - 2, 1}, mix(bg, GFX_RGB(0,0,0), 25));
    gfx_rect_draw(r, GFX_RGB(90, 120, 160), 1);
    int tw = gfx_text_w(label);
    gfx_text(r.x + (r.w - tw) / 2, r.y + (r.h - 16) / 2, label, fg, C_TRANSP);
}

static void draw_one_win(int k, int focused)
{
    struct dwin *w = &G_win[k];
    struct gfx_rect r = w->r;
    if (w->minimized) return;          /* 最小化窗口不绘制 */
    /* 阴影只画窗口右/下露出的 4px L 形边：旧实现先填整块 (r.w×r.h) 再用窗口
       背景覆盖内部，等于把窗口面积重复填两遍（380×300 窗口多写 ~11 万像素）。
       只画外露边缘，像素结果逐点一致，省掉一整块无用填充。 */
    gfx_fill((struct gfx_rect){r.x + r.w, r.y + 4, 4, r.h}, C_SHADOW);  /* 右缘 */
    gfx_fill((struct gfx_rect){r.x + 4, r.y + r.h, r.w, 4}, C_SHADOW);  /* 下缘 */
    gfx_fill(r, C_WIN_BG);
    gfx_rect_draw(r, C_BORDER, 1);
    /* 标题栏：上段主色 + 下段略深（双段层次），顶部 1px 高光。仅换配色，矩形不变 */
    u32 tcol = focused ? G_apps[w->app_id]->accent : C_TITLE_DIM;
    u32 tlo  = focused ? mix(tcol, GFX_RGB(0, 0, 0), 42) : C_TITLE_LO;
    gfx_fill((struct gfx_rect){r.x + 1, r.y + 1, r.w - 2, TITLE_H / 2}, tcol);
    gfx_fill((struct gfx_rect){r.x + 1, r.y + 1 + TITLE_H / 2, r.w - 2, TITLE_H / 2 - 1}, tlo);
    gfx_fill((struct gfx_rect){r.x + 1, r.y + 1, r.w - 2, 1},
             focused ? C_WIN_HL : C_BORDER);              /* 顶高光 */
    /* 应用小图标：标题文字左侧一个 accent 方块 + 内嵌亮心 */
    gfx_fill((struct gfx_rect){r.x + 4, r.y + 8, 13, 13}, mix(tcol, GFX_RGB(0,0,0), 25));
    gfx_fill((struct gfx_rect){r.x + 7, r.y + 11, 7, 7}, focused ? C_WIN_HL : C_WIN_BG);
    struct gfx_rect cr = close_rect(r);
    gfx_fill((struct gfx_rect){cr.x + 3, cr.y + 6, 14, 12}, focused ? C_WHITE : C_WIN_BG);
    gfx_text(cr.x + 5, cr.y + 4, "X", focused ? G_apps[w->app_id]->accent : C_TITLE_DIM, C_TRANSP);
    struct gfx_rect mr = min_rect(r);
    gfx_fill((struct gfx_rect){mr.x + 3, mr.y + 14, 14, 4}, focused ? C_WHITE : C_WIN_BG);
    /* 最大化按钮：普通=单方框，已最大化=双框(还原)。位置在最小化左侧 */
    struct gfx_rect xr = max_rect(r);
    u32 bcol = focused ? C_WHITE : C_WIN_BG;
    if (G_maximized[k]) {
        gfx_rect_draw((struct gfx_rect){xr.x + 5, xr.y + 4, 9, 9}, bcol, 1);
        gfx_rect_draw((struct gfx_rect){xr.x + 8, xr.y + 8, 9, 9}, bcol, 1);
    } else {
        gfx_rect_draw((struct gfx_rect){xr.x + 5, xr.y + 6, 11, 10}, bcol, 1);
        gfx_fill((struct gfx_rect){xr.x + 5, xr.y + 6, 11, 1}, bcol);
    }
    gfx_text(r.x + 22, r.y + 6, G_apps[w->app_id]->name, C_WHITE, C_TRANSP);

    struct gfx_rect content = (struct gfx_rect){r.x + 1, r.y + TITLE_H, r.w - 2, r.h - TITLE_H - 1};
    gfx_clip_push(content);
    gfx_fill((struct gfx_rect){r.x + 1, r.y + TITLE_H, r.w - 2, 2}, G_apps[w->app_id]->accent);
#ifdef GFX_PROFILE
    u64 pf_a = dsk_cntpct();
#endif
    if (G_apps[w->app_id]->draw) G_apps[w->app_id]->draw(content, focused, k);
#ifdef GFX_PROFILE
    Pf_appdraw += dsk_cntpct() - pf_a;
#endif
    gfx_clip_pop();
    /* P4：右下角缩放手柄（内容之上），三个沿对角线的白点提示可拖 */
    struct gfx_rect hz = resize_rect(r);
    gfx_fill(hz, focused ? G_apps[w->app_id]->accent : C_TITLE_DIM);
    for (int i = 0; i < 3; i++)
        gfx_fill((struct gfx_rect){hz.x + 3 + i * 3, hz.y + 10 - i * 3, 2, 2}, C_WHITE);
}

/* 脏矩形感知：只绘制与脏区 r 相交（含阴影）的窗口，按 z 序保证遮挡正确 */
static void draw_windows(struct gfx_rect r)
{
    int order[NWIN];
    for (int i = 0; i < NWIN; i++) order[i] = i;
    for (int i = 0; i < NWIN; i++)
        for (int j = i + 1; j < NWIN; j++)
            if (G_win[order[j]].z < G_win[order[i]].z) {
                int t = order[i]; order[i] = order[j]; order[j] = t;
            }
    for (int i = 0; i < NWIN; i++) {
        int k = order[i];
        if (G_win[k].visible && !G_win[k].minimized && gfx_overlap(r, win_extent(k)))
            draw_one_win(k, k == G_focus);
    }
}

static int visible_count(void)
{
    int n = 0; for (int i = 0; i < NWIN; i++) if (G_win[i].visible) n++;
    return n;
}
/* 任务栏按钮：均分宽度，永远不溢出 */
static struct gfx_rect taskbtn_rect_dyn(int vis_idx)
{
    int n = visible_count();
    int W = gfx_width();
    int bw = n > 0 ? (W - 100) / n : 90;
    if (bw > 96) bw = 96;
    if (bw < 56) bw = 56;
    return (struct gfx_rect){96 + vis_idx * bw, gfx_height() - TASKBAR_H + 8, bw - 6, 26};
}
/* 脏矩形感知：脏区与任务栏不相交则整层跳过 */
static void draw_taskbar(struct gfx_rect r)
{
    int w = gfx_width(), h = gfx_height();
    int ty = h - TASKBAR_H;
    struct gfx_rect bar = {0, ty, w, TASKBAR_H};
    if (!gfx_overlap(r, bar)) return;
    gfx_fill((struct gfx_rect){0, ty, w, TASKBAR_H}, C_TASKBAR);
    gfx_fill((struct gfx_rect){0, ty, w, 1}, C_TB_LINE);
    struct gfx_rect sr = start_rect();
    draw_button_rect(sr, "开始", G_menu_on ? C_TEAL : C_BLUE, C_WHITE);
    int vi = 0;
    for (int i = 0; i < NWIN; i++) {
        if (!G_win[i].visible) continue;
        struct gfx_rect br = taskbtn_rect_dyn(vi++);
        u32 bg = (i == G_focus) ? C_BTN_HI
               : (G_win[i].minimized ? GFX_RGB(20, 32, 52) : GFX_RGB(28, 44, 70));
        draw_button_rect(br, G_apps[G_win[i].app_id]->name, bg, C_WHITE);
    }
    char tb[32];
    fmt_time(tb, tick / 10);
    gfx_text(w - gfx_text_w(tb) - 16, ty + 13, tb, C_ACCENT, C_TRANSP);
}

/* 脏矩形感知：菜单未开或脏区与菜单不相交则跳过 */
static void draw_menu(struct gfx_rect r)
{
    if (!G_menu_on) return;
    menu_build();
    struct gfx_rect m = menu_rect();
    if (!gfx_overlap(r, m)) return;
    gfx_fill((struct gfx_rect){m.x + 3, m.y + 3, m.w, m.h}, C_SHADOW);
    gfx_fill(m, C_MENU_BG);
    gfx_rect_draw(m, C_TB_LINE, 1);
    gfx_fill((struct gfx_rect){m.x, m.y, m.w, 2}, C_TEAL);
    gfx_text(m.x + 10, m.y + 8, "开始", C_ACCENT, C_TRANSP);
    for (int i = 0; i < G_menu_n; i++) {
        struct gfx_rect br = {m.x + 8, m.y + 8 + i * MENU_ROW, m.w - 16, 22};
        int hover = gfx_hit(br, G_mx, G_my);
        u32 bg = hover ? C_BTN_HI : C_BTN;
        draw_button_rect(br, G_menu[i].label, bg, C_WHITE);
    }
}

/* 70.0-desk2：统一通知中心（经典桌面外壳视图，与 macOS 桌面共用同一队列） */
static struct gfx_rect notice_bubble_rect(void)
{
    return (struct gfx_rect){gfx_width() - 250, gfx_height() - TASKBAR_H - 44, 240, 38};
}
static struct gfx_rect notice_panel_rect(void)
{
    return (struct gfx_rect){gfx_width() - 310, gfx_height() - TASKBAR_H - 196, 300, 186};
}
static struct gfx_rect notice_clear_rect(void)
{
    struct gfx_rect p = notice_panel_rect();
    return (struct gfx_rect){p.x + p.w - 76, p.y + p.h - 30, 66, 22};
}
static void note_short(char *dst, const char *src, int cap)
{
    int n = 0;
    while (src[n] && n < cap - 1) { dst[n] = src[n]; n++; }
    dst[n] = 0;
}
static void draw_notice(struct gfx_rect r)
{
    if (!g_notice_panel && !desk_notice_recent((unsigned int)tick)) return;
    if (g_notice_panel) {
        struct gfx_rect p = notice_panel_rect();
        if (!gfx_overlap(r, p)) return;
        gfx_fill((struct gfx_rect){p.x + 3, p.y + 3, p.w, p.h}, C_SHADOW);
        gfx_fill(p, C_MENU_BG);
        gfx_rect_draw(p, C_TB_LINE, 1);
        gfx_fill((struct gfx_rect){p.x, p.y, p.w, 2}, C_TEAL);
        gfx_text(p.x + 12, p.y + 8, "通知中心", C_ACCENT, C_TRANSP);
        int shown = 0;
        for (int k = g_notice_count - 1; k >= 0 && shown < 5; k--, shown++) {
            int i = (g_notice_head + k) % NOTICE_N;
            char txt[28];
            note_short(txt, g_notices[i].text, sizeof txt);
            gfx_text(p.x + 12, p.y + 32 + shown * 24, txt,
                     g_notices[i].tone == 1 ? C_ACCENT : C_WIN_TEXT, C_TRANSP);
        }
        if (g_notice_count == 0)
            gfx_text(p.x + 12, p.y + 44, "暂无通知", C_WIN_DIM, C_TRANSP);
        struct gfx_rect cb = notice_clear_rect();
        draw_button_rect(cb, "清空", C_BTN, C_WHITE);
        return;
    }
    struct gfx_rect b = notice_bubble_rect();
    if (!gfx_overlap(r, b)) return;
    gfx_fill((struct gfx_rect){b.x + 2, b.y + 2, b.w, b.h}, C_SHADOW);
    gfx_fill(b, C_MENU_BG);
    gfx_rect_draw(b, C_TB_LINE, 1);
    int i = (g_notice_head + g_notice_count - 1) % NOTICE_N;
    char txt[28];
    note_short(txt, g_notices[i].text, sizeof txt);
    gfx_text(b.x + 10, b.y + 10, txt, C_ACCENT, C_TRANSP);
}

/* 脏矩形感知：脏区与光标包围盒不相交则跳过（光标只在自己那一小块里画） */
static void draw_cursor(struct gfx_rect r)
{
    struct gfx_rect cr = cursor_rect(G_mx, G_my);
    if (!gfx_overlap(r, cr)) return;
    for (int i = 0; i < CURSOR_H; i++) {
        int half = i / 2;
        gfx_fill((struct gfx_rect){G_mx, G_my + i, half + 2, 1}, GFX_RGB(8, 12, 20));
    }
    for (int i = 1; i < CURSOR_H - 2; i++) {
        int half = i / 2;
        gfx_fill((struct gfx_rect){G_mx + 1, G_my + i, half, 1}, C_WHITE);
    }
}

/* 鼠标校准覆盖层：靶心固定在屏幕正中，用户点它，内核用收到坐标减靶心得偏移并保存。 */
static void draw_calibrate(void)
{
    int w = gfx_width(), h = gfx_height();
    int cx = w / 2, cy = h / 2;
    gfx_fill((struct gfx_rect){0, 0, w, h}, C_TOPBAR);
    const char *t1 = "鼠标校准";
    gfx_text((w - gfx_text_w(t1)) / 2, 56, t1, C_WHITE, C_TRANSP);
    const char *t2 = "用鼠标点击正中红色靶心";
    gfx_text((w - gfx_text_w(t2)) / 2, 88, t2, C_ACCENT, C_TRANSP);
    const char *t3 = "光标与真实鼠标差多少 会自动补偿并保存";
    gfx_text((w - gfx_text_w(t3)) / 2, 110, t3, C_WIN_DIM, C_TRANSP);
    const char *t4 = G_cal_done ? "已保存 再点一下返回桌面"
                                : "点任意位置完成 | Ctrl Shift F1 放弃";
    gfx_text((w - gfx_text_w(t4)) / 2, 132, t4,
             G_cal_done ? C_ACCENT : C_WIN_DIM, C_TRANSP);
    gfx_fill((struct gfx_rect){cx - 1, cy - 70, 2, 140}, C_WHITE);
    gfx_fill((struct gfx_rect){cx - 70, cy - 1, 140, 2}, C_WHITE);
    gfx_fill((struct gfx_rect){cx - 16, cy - 16, 32, 32}, C_RED);
    gfx_fill((struct gfx_rect){cx - 10, cy - 10, 20, 20}, C_WHITE);
    gfx_fill((struct gfx_rect){cx - 4,  cy - 4,  8,  8},  C_RED);
    if (G_cal_msg[0])
        gfx_text((w - gfx_text_w(G_cal_msg)) / 2, h - 90, G_cal_msg, C_ACCENT, C_TRANSP);
    draw_cursor(full_screen());
}

/* 全面优化：redraw 现在把脏矩形 r 透传给每一层，各层只在 r 内工作，
 * 不再对 600 行壁纸 / 全部窗口 / 顶栏任务栏做无谓遍历 —— 见 draw_* 的脏区感知。 */
static void redraw(struct gfx_rect r)
{
    G_redraw_calls++;
#ifdef GFX_PROFILE
    u64 t0 = dsk_cntpct();
#endif
    if (G_cal_on) { draw_calibrate(); return; }
    draw_wallpaper(r);
#ifdef GFX_PROFILE
    u64 t1 = dsk_cntpct();
#endif
    draw_topbar(r);
#ifdef GFX_PROFILE
    u64 t2 = dsk_cntpct();
#endif
    draw_windows(r);
#ifdef GFX_PROFILE
    u64 t3 = dsk_cntpct();
#endif
    draw_taskbar(r);
#ifdef GFX_PROFILE
    u64 t4 = dsk_cntpct();
#endif
    draw_menu(r);
#ifdef GFX_PROFILE
    u64 t5 = dsk_cntpct();
#endif
    draw_notice(r);
    draw_cursor(r);
#ifdef GFX_PROFILE
    u64 t6 = dsk_cntpct();
    Pf_wall += t1 - t0; Pf_top += t2 - t1; Pf_win += t3 - t2;
    Pf_task += t4 - t3; Pf_menu += t5 - t4; Pf_cur += t6 - t5; Pf_n++;
#endif
}

/* ---- 鼠标事件 ---- */
static void handle_press(void)
{
    int x = G_mx, y = G_my;

    /* 70.0-desk2：通知面板优先消费点击（气泡点开、面板内清空、点外收起） */
    if (g_notice_panel) {
        if (gfx_hit(notice_clear_rect(), x, y)) {
            notice_clear(); gfx_damage(full_screen()); return;
        }
        if (gfx_hit(notice_panel_rect(), x, y)) { gfx_damage(full_screen()); return; }
        g_notice_panel = 0;
        gfx_damage(full_screen());
        return;
    }
    if (desk_notice_recent((unsigned int)tick) && gfx_hit(notice_bubble_rect(), x, y)) {
        desk_notify_panel_toggle();
        gfx_damage(full_screen());
        return;
    }

    if (G_cal_on) {
        if (G_cal_done) { G_cal_on = 0; G_cal_done = 0; gfx_damage(full_screen()); return; }
        int cx = gfx_width() / 2, cy = gfx_height() / 2;
        int dx = x - cx, dy = y - cy;
        mouse_cal_set(dx, dy);
        char b[64]; int n = 0;
        const char *p = "mousecal: dx=";
        while (*p) b[n++] = *p++;
        n += fmt_signed(b + n, dx);
        p = " dy="; while (*p) b[n++] = *p++;
        n += fmt_signed(b + n, dy);
        p = " (saved)"; while (*p) b[n++] = *p++;
        b[n] = 0;
        for (int i = 0; i <= n && i < (int)sizeof G_cal_msg; i++) G_cal_msg[i] = b[i];
        G_cal_done = 1; G_mx = cx; G_my = cy;
        gfx_damage(full_screen());
        return;
    }

    /* 71.0-perf2：顶栏右侧「切换到 macOS 桌面」按钮 */
    if (gfx_hit(mac_switch_rect(), x, y)) {
        G_menu_on = 0;
        g_switch_mac = 1;
        return;
    }
    /* 1. 任务栏：开始按钮 */
    if (gfx_hit(start_rect(), x, y)) {
        G_menu_on = !G_menu_on;
        gfx_damage(full_screen());
        return;
    }
    /* 2. 任务栏：已打开窗口按钮 */
    {
        int vi = 0;
        for (int i = 0; i < NWIN; i++) {
            if (!G_win[i].visible) continue;
            if (gfx_hit(taskbtn_rect_dyn(vi), x, y)) {
                if (G_win[i].minimized)      { G_win[i].minimized = 0; G_focus = i; raise_focus_shim(); }
                else if (i == G_focus)       { G_win[i].minimized = 1; refocus(); }
                else                          focus_win(i);
                G_menu_on = 0; gfx_damage(full_screen()); return;
            }
            vi++;
        }
    }
    /* 3. 开始菜单（打开时优先吃点击） */
    if (G_menu_on) {
        menu_build();
        struct gfx_rect m = menu_rect();
        for (int i = 0; i < G_menu_n; i++) {
            struct gfx_rect br = {m.x + 8, m.y + 8 + i * MENU_ROW, m.w - 16, 22};
            if (gfx_hit(br, x, y)) {
                G_menu_on = 0;
                if (G_menu[i].type == MI_APP) open_app(G_menu[i].app_id);
                else gfxterm_exec(G_menu[i].cmd);
                gfx_damage(full_screen());
                return;
            }
        }
        if (!gfx_hit(m, x, y)) { G_menu_on = 0; gfx_damage(full_screen()); }
        return;
    }
    /* 4. 最顶层命中的窗口 */
    int wi = top_win_at(x, y);
    if (wi < 0) return;
    struct gfx_rect r = G_win[wi].r;

    if (gfx_hit(min_rect(r), x, y) && y < r.y + TITLE_H) {
        G_win[wi].minimized = !G_win[wi].minimized;
        if (G_win[wi].minimized) { if (G_focus == wi) refocus(); }
        else { G_focus = wi; raise_focus_shim(); }
        gfx_damage(full_screen());
        return;
    }
    if (gfx_hit(close_rect(r), x, y) && y < r.y + TITLE_H) {
        G_win[wi].visible = 0;
        G_maximized[wi] = 0;
        if (G_focus == wi) refocus();
        gfx_damage(full_screen());
        return;
    }
    /* 交互增强：最大化 / 还原按钮 */
    if (gfx_hit(max_rect(r), x, y) && y < r.y + TITLE_H) {
        if (G_maximized[wi]) {
            G_win[wi].r = G_max_saved[wi];
            G_maximized[wi] = 0;
        } else {
            G_max_saved[wi] = r;
            G_win[wi].r = (struct gfx_rect){4, TOPBAR_H + 4,
                                            gfx_width() - 8,
                                            gfx_height() - TOPBAR_H - TASKBAR_H - 8};
            G_maximized[wi] = 1;
        }
        focus_win(wi);
        gfx_damage(full_screen());
        return;
    }
    focus_win(wi);
    /* P4：缩放手柄优先于内容区，避免被 App 的 press 当成普通点击吃掉 */
    if (gfx_hit(resize_rect(r), x, y)) {
        /* 从最大化状态缩放：先还原到原尺寸再按还原后的尺寸缩放 */
        if (G_maximized[wi]) {
            G_win[wi].r = G_max_saved[wi]; G_maximized[wi] = 0; r = G_win[wi].r;
        }
        G_resize = wi;
        G_rz_w0 = r.w; G_rz_h0 = r.h;
        G_rz_mx0 = x; G_rz_my0 = y;
        return;
    }
    if (y < r.y + TITLE_H) {
        /* 拖动最大化窗口：先还原，拖动基准用还原后的矩形 */
        if (G_maximized[wi]) {
            G_win[wi].r = G_max_saved[wi]; G_maximized[wi] = 0; r = G_win[wi].r;
        }
        G_drag = wi; G_drag_dx = x - r.x; G_drag_dy = y - r.y;
        return;
    }
    /* 内容区：交给 App 处理 */
    struct gfx_rect cr = {r.x + 1, r.y + TITLE_H, r.w - 2, r.h - TITLE_H - 1};
    int lx = x - cr.x, ly = y - cr.y;
    if (G_apps[G_win[wi].app_id]->press)
        G_apps[G_win[wi].app_id]->press(cr, lx, ly, wi);
}

static int poll_mouse(void)
{
    int nx, ny, wh;
    int changed = 0;
    if (mouse_get(&nx, &ny, 0, &wh)) {
        struct gfx_rect old = cursor_rect(G_mx, G_my);
        int moved = (nx != G_mx || ny != G_my);
        G_mx = nx; G_my = ny;
        gfx_damage(gfx_union(old, cursor_rect(G_mx, G_my)));
        changed = 1;
        if (wh) {
            int dy = wh > 0 ? -1 : 1;
            if (G_focus >= 0 && G_apps[G_win[G_focus].app_id]->scroll)
                G_apps[G_win[G_focus].app_id]->scroll(dy, G_focus);
            else gfxterm_scroll(wh > 0 ? 2 : -2);
            gfx_damage(G_win[G_focus >= 0 ? G_focus : 0].r);
        }
        if (G_drag >= 0 && moved) {
            struct gfx_rect *r = &G_win[G_drag].r;
            struct gfx_rect old = win_extent(G_drag);
            r->x = G_mx - G_drag_dx; r->y = G_my - G_drag_dy;
            clamp_win(r);
            /* 只重画窗口旧∪新包围盒（含阴影），不再整屏 —— 彻底消除拖动卡顿 */
            gfx_damage(gfx_union(old, win_extent(G_drag)));
        }
        /* 70.0-desk2：边缘停顿计数（中部安全带，约 0.23s 才武装吸附）。
           快速甩到边缘仍按旧版夹回屏内，避免与既有边缘夹取语义冲突。 */
        if (G_drag >= 0) {
            int edge = 0;
            if (g_snap_enabled && G_my >= 80 && G_my <= gfx_height() - 120) {
                if (G_mx <= 6) edge = 1;
                else if (G_mx >= gfx_width() - 6) edge = -1;
            }
            if (edge && edge != G_snap_edge) G_snap_edge_t0 = dsk_cntpct();
            G_snap_edge = edge;
            G_snap_armed = edge && ((dsk_cntpct() - G_snap_edge_t0) * 1000 /
                                    (dsk_cntfrq() ? dsk_cntfrq() : 62500000ull)) >= 230;
        } else {
            G_snap_edge = 0; G_snap_armed = 0;
        }
        if (G_resize >= 0 && moved) {
            struct gfx_rect *r = &G_win[G_resize].r;
            struct gfx_rect old = win_extent(G_resize);
            r->w = G_rz_w0 + (G_mx - G_rz_mx0);
            r->h = G_rz_h0 + (G_my - G_rz_my0);
            clamp_win(r);          /* 最小 120x96、不越出屏幕，与开窗约束一致 */
            gfx_damage(gfx_union(old, win_extent(G_resize)));
        }
    }
    int st;
    while (mouse_pop_btn(&st)) {
        int pressed  = (st & 1) && !(G_mprev & 1);
        int released = !(st & 1) && (G_mprev & 1);
        if (pressed)  handle_press();
        if (released) {
            /* 70.0-desk2：拖到屏幕左/右边缘释放 → 吸附半屏；再拖回中间释放 → 还原 */
            if (G_drag >= 0 && g_snap_enabled) {
                struct gfx_rect *r = &G_win[G_drag].r;
                int half = (gfx_width() - 6) / 2;
                if (G_snap_armed && G_snap_edge) {
                    int side = G_snap_edge;
                    if (!G_snap_side[G_drag]) G_snap_prev[G_drag] = *r;
                    G_snap_side[G_drag] = side;
                    r->w = half;
                    r->h = gfx_height() - TOPBAR_H - TASKBAR_H - 8;
                    r->x = side > 0 ? 2 : gfx_width() - half - 6;
                    r->y = TOPBAR_H + 4;
                    clamp_win(r);
                    gfx_damage(full_screen());
                    notice_push(side > 0 ? "窗口吸附：左半屏" : "窗口吸附：右半屏", 0);
                } else if (G_snap_side[G_drag]) {
                    *r = G_snap_prev[G_drag];
                    G_snap_side[G_drag] = 0;
                    clamp_win(r);
                    gfx_damage(full_screen());
                }
            }
            G_snap_armed = 0; G_snap_edge = 0;
            G_drag = -1; G_resize = -1;
        }
        G_mprev = st;
        changed = 1;
    }
    return changed;
}

/* ---- 键盘 ---- */
static void cycle_focus(void)
{
    int n = G_focus;
    for (int k = 1; k <= NWIN; k++) {
        int i = (n + k) % NWIN;
        if (G_win[i].visible && !G_win[i].minimized) { focus_win(i); return; }
    }
}
static void focus_nth_visible(int nth)
{
    int seen = 0;
    for (int i = 0; i < NWIN; i++)
        if (G_win[i].visible && !G_win[i].minimized) {
            if (++seen == nth) { focus_win(i); return; }
        }
}
static void handle_key_ev(const struct kbd_ev *ev)
{
    if (!ev) return;
    int c = (ev->code == KEV_CHAR) ? ev->ch : 0;
    /* 70.0-desk2：Ctrl+N 切换统一通知面板（两套桌面共用） */
    if (ev->code == KEV_CHAR && c == 14) {
        desk_notify_panel_toggle();
        gfx_damage(full_screen());
        return;
    }
    /* 经典窗口托管 macOS 应用时，Ctrl+C / Ctrl+V 委托 mac 侧文本焦点 */
    if (ev->code == KEV_CHAR && (c == 3 || c == 22) && G_focus >= 0) {
        int ma = mapp_of_win(G_focus);
        if (ma >= 0) {
            mac_host_clip_key(ma, c);
            gfx_damage(full_screen());
            return;
        }
    }
    if (G_focus >= 0) {
        int aid = G_win[G_focus].app_id;
        int ma = mapp_of_win(G_focus);
        if (ma >= 0) {                       /* 经典桌面里托管的 macOS 应用 */
            mac_host_key_ev(ma, ev);
            gfx_damage(full_screen());
            return;
        }
        if (aid == A_TERM)   { term_key_ev(ev); return; }
        if (aid == A_EDIT)   { ed_key_ev(ev); return; }
        if (aid == A_OFFICE) { office_key_ev(ev, G_focus); return; }
        /* 聚焦"有键盘输入"的 App（计算器/画板/贪吃蛇/日历…）时，
           所有按键一律交给它，绝不被桌面热键抢走；导航键对它无意义，
           映射成等价字符后交付，其它语义键直接吞掉（不再注入 ESC 序列字节）。 */
        if (G_apps[aid] && G_apps[aid]->key) {
            int ch = -1;
            if (ev->code == KEV_CHAR) ch = ev->ch;
            else if (ev->code == KEV_ENTER) ch = '\n';
            else if (ev->code == KEV_BACKSPACE) ch = '\b';
            else if (ev->code == KEV_TAB) ch = '\t';
            else if (ev->code == KEV_ESC) ch = 27;
            if (ch >= 0) G_apps[aid]->key((char)ch, G_focus);
            return;
        }
    }
    /* 以下桌面级热键只在聚焦"无键盘输入"的窗口时生效，且只认字符事件 */
    if (ev->code != KEV_CHAR) return;
    if (c == '\t') { cycle_focus(); return; }
    if (c >= '1' && c <= '9') { focus_nth_visible(c - '0'); return; }
    if (c == 'w' || c == 'W') { move_focus(0, -STEP); return; }
    if (c == 's' || c == 'S') { move_focus(0,  STEP); return; }
    if (c == 'a' || c == 'A') { move_focus(-STEP, 0); return; }
    if (c == 'd' || c == 'D') { move_focus( STEP, 0); return; }
}

/* ---- 桌面主循环 ---- */
void desktop_run(void)
{
    if (!gfx_ready()) {
        kputs("[desktop] 无帧缓冲，保持串口 shell\n");
        return;
    }
    gfx_take_screen();
    gfx_set_redraw(redraw);
    G_cal_on = 0; G_cal_done = 0;
    /* 每次进桌面都报告一次（G_inited 可能已为 1，不能只放 apps_register）。
       装好的系统无 payload.img → 不显示安装程序；安装盘则启用。 */
    if (install_media_present())
        kputs("[desktop] 安装盘：开始菜单已启用「安装系统」\n");
    else
        kputs("[desktop] 已装系统：开始菜单不显示安装程序\n");

    if (!G_inited) {
        apps_register();
        G_focus = -1;
        G_open_seq = 0;
        G_mx = gfx_width() / 2; G_my = gfx_height() / 2;
        G_mprev = 0;
        /* 默认打开几个窗口（与旧版布局一致） */
        open_app(A_TERM);
        open_app(A_INFO);
        open_app(A_DEMO);
        open_app(A_HELP);
        G_inited = 1;
    }
    gfxterm_init();
    fb_console_reset();
    gfx_damage(full_screen());
    gfx_present();
    kputs("[desktop] 图形桌面已就绪：点「开始」打开应用，终端可跑所有命令\n");
    kputs("[desktop] 退出请按 Ctrl+Shift+F1（串口输入会自动让位）\n");

    u64 freq = dsk_cntfrq();
    if (!freq) freq = 24000000ull;
    u64 frame_cyc = freq / 60; if (!frame_cyc) frame_cyc = 1;
    u64 ms_cyc = freq / 1000; if (!ms_cyc) ms_cyc = 1;
    u64 next_frame = dsk_cntpct() + frame_cyc;
    u64 last_tick = tick;

    #define WAKE_ACTIVE_HZ 1000
    #define WAKE_IDLE_HZ    250
    #define WAKE_DEEP_HZ    120
    g_desktop_active = 1;
    timer_set_wake_hz(WAKE_ACTIVE_HZ);
    u32 cur_wake = WAKE_ACTIVE_HZ;
    u64 last_input_tick = tick;

    for (;;) {
        usb_kbd_poll();
        if (desktop_ring_peek_uart()) break;
        if (desktop_exit_requested()) break;
        if (g_switch_mac) break;

        int input = 0, real_input = 0;
        struct kbd_ev ev;
        while (kbd_ev_next(&ev)) {
            handle_key_ev(&ev);
            input = 1; real_input = 1;
        }
        if (poll_mouse()) { input = 1; real_input = 1; }

        if (tick != last_tick) {
            last_tick = tick;
            smp_tick_inc();
            net_poll();
            /* 贪吃蛇自动推进：每 3 tick（0.3s）走一步，仅在蛇窗口可见时生效 */
            if (tick % 3 == 0 && snake_tick())
                gfx_damage(full_screen());
            u64 sec = tick / 10;
            if (sec != G_last_sec) { G_last_sec = sec; gfx_damage(clock_rect()); input = 1; }
            if (ed_msg_ttl > 0 && --ed_msg_ttl == 0) {
                ed_msg = 0; gfx_damage(full_screen());
            }
            /* 文件管理器提示 2 秒后消失；删除二次确认 10 秒后自动解除，避免误删 */
            if (fm_notice_ttl > 0 && --fm_notice_ttl == 0) {
                fm_notice[0] = 0; gfx_damage(full_screen());
            }
            if (fm_del_armed && tick - fm_arm_tick > 100) {
                fm_del_armed = 0; gfx_damage(full_screen());
            }
            /* 安装二次确认放宽到 30 秒（300 tick）：手机触屏 + QEMU 软模拟下
               第一次点完到第二次点常常超过 10 秒，旧值会让用户反复超时回退、
               以为"点不动"。30 秒既防误装又照顾触屏。 */
            if (G_install_armed && tick - G_arm_tick > 300) {
                G_install_armed = 0; gfx_damage(full_screen()); input = 1;
            }
        }

        u64 now = dsk_cntpct();
        int frame_due = (now >= next_frame);
        if (frame_due) { next_frame = now + frame_cyc; gfxterm_blink(now / ms_cyc); }

        int d = gfxterm_dirty();
        if (d == 2) { gfx_damage(G_win[G_focus >= 0 ? G_focus : 0].r); input = 1; }
        else if (d == 1) {
            struct gfx_rect ir = gfxterm_input_rect();
            if (gfx_rect_valid(ir)) gfx_damage(ir);
            else gfx_damage(G_win[G_focus >= 0 ? G_focus : 0].r);
            input = 1;
        }
        if (input || frame_due) {
            u32 rc0 = G_redraw_calls;
            u64 pc0 = dsk_cntpct();
            gfx_present();
            u64 dcy = dsk_cntpct() - pc0;
            if (G_redraw_calls != rc0) {      /* 只统计真正重绘的帧 */
                G_present_cyc += dcy;
                G_present_calls++;
            }
        }

        if (real_input) last_input_tick = tick;
        u64 idle_ticks = tick - last_input_tick;
        u32 want = idle_ticks < 2  ? WAKE_ACTIVE_HZ
                 : idle_ticks < 20 ? WAKE_IDLE_HZ
                 :                    WAKE_DEEP_HZ;
        if (want != cur_wake) { timer_set_wake_hz(want); cur_wake = want; }
        if (!input) {
            res_wfi_inc();
            __asm__ volatile("wfi");
        }
    }

    timer_set_wake_hz(10);
    g_desktop_active = 0;
    gfxterm_stop();
    gfx_release_screen();
    fb_console_reset();
    kputs("[desktop] 已返回串口终端（Ctrl+Shift+F1 可再按一次）\n");
    if (G_present_calls) {
        char st[160]; int n = 0;
        const char *p = "[gfxstat] present=";
        while (*p) st[n++] = *p++;
        n += my_itoa(st + n, (long)G_present_calls);
        p = " redraw="; while (*p) st[n++] = *p++;
        n += my_itoa(st + n, (long)G_redraw_calls);
        p = " avg_cycles_per_present="; while (*p) st[n++] = *p++;
        n += my_itoa(st + n, (long)(G_present_cyc / G_present_calls));
        p = " redraws_per_present_x100="; while (*p) st[n++] = *p++;
        n += my_itoa(st + n, (long)((G_redraw_calls * 100ULL) / G_present_calls));
        st[n++] = '\n'; st[n] = 0;
        kputs(st);
#ifdef GFX_PROFILE
        if (Pf_n) {
            char ps[192]; int m = 0;
            const char *q = "[gfxprof] n=";
            while (*q) ps[m++] = *q++;
            m += my_itoa(ps + m, (long)Pf_n);
            const char *lbl[] = {" wall=", " top=", " win=", " task=", " menu=", " cur="};
            u64 val[] = {Pf_wall / Pf_n, Pf_top / Pf_n, Pf_win / Pf_n,
                         Pf_task / Pf_n, Pf_menu / Pf_n, Pf_cur / Pf_n};
            for (int i = 0; i < 6; i++) {
                q = lbl[i]; while (*q) ps[m++] = *q++;
                m += my_itoa(ps + m, (long)val[i]);
            }
            /* 窗口细分：框架 = win - appdraw（框架含所有窗口，appdraw 为各窗口 draw 回调之和） */
            const char *q2 = "[gfxprof2] win_frame=";
            while (*q2) ps[m++] = *q2++;
            u64 frame = Pf_win > Pf_appdraw ? Pf_win - Pf_appdraw : 0;
            m += my_itoa(ps + m, (long)(frame / Pf_n));
            q2 = " appdraw="; while (*q2) ps[m++] = *q2++;
            m += my_itoa(ps + m, (long)(Pf_appdraw / Pf_n));
            ps[m++] = '\n'; ps[m] = 0;
            kputs(ps);
        }
#endif
    }
}

/* 71.0-perf2：供 kernel 层查询：上次经典桌面是否由顶栏「切换到 macOS 桌面」退出。 */
int desktop_goto_mac(void)
{
    int v = g_switch_mac;
    g_switch_mac = 0;
    return v;
}

/* ============================================================================
 * 69.0-desk：经典桌面导出给 macOS 桌面的宿主接口
 * ----------------------------------------------------------------------------
 * macOS 桌面窗口里直接渲染/交互经典 App（画板/贪吃蛇/日历/监视器/演示/说明/
 * 系统信息/关于/文本编辑器），不再切回经典桌面。首次调用补做 apps_register，
 * 保证即使开机直接进 macOS 桌面，经典 App 定义也已就绪。
 * ==========================================================================*/
static int classic_host_ready;
static unsigned int classic_host_inited;

static void classic_host_ensure(void)
{
    if (!classic_host_ready) {
        apps_register();
        classic_host_ready = 1;
    }
}
void classic_host_draw(int app, struct gfx_rect c, int focused)
{
    classic_host_ensure();
    if (app < 0 || app >= NAPP || !G_apps[app]) return;
    if (!(classic_host_inited & (1u << app))) {
        classic_host_inited |= 1u << app;
        if (G_apps[app]->init) G_apps[app]->init(0);
    }
    gfx_clip_push(c);
    if (G_apps[app]->draw) G_apps[app]->draw(c, focused, 0);
    gfx_clip_pop();
}
void classic_host_click(int app, struct gfx_rect c, int x, int y)
{
    classic_host_ensure();
    if (app < 0 || app >= NAPP || !G_apps[app] || !G_apps[app]->press) return;
    G_apps[app]->press(c, x - c.x, y - c.y, 0);
}
int classic_host_key(int app, int ch)
{
    classic_host_ensure();
    if (app < 0 || app >= NAPP || !G_apps[app] || !G_apps[app]->key) return 0;
    G_apps[app]->key((char)ch, 0);
    return 1;
}
/* 事件版入口：mac 桌面里托管的经典 App 共用（终端/编辑器/星办公走语义编辑） */
int classic_host_key_ev(int app, const struct kbd_ev *ev)
{
    classic_host_ensure();
    if (!ev || app < 0 || app >= NAPP || !G_apps[app] || !G_apps[app]->key) return 0;
    if (app == A_TERM)   { term_key_ev(ev); return 1; }
    if (app == A_EDIT)   { ed_key_ev(ev); return 1; }
    if (app == A_OFFICE) { office_key_ev(ev, 0); return 1; }
    int ch = -1;
    if (ev->code == KEV_CHAR) ch = ev->ch;
    else if (ev->code == KEV_ENTER) ch = '\n';
    else if (ev->code == KEV_BACKSPACE) ch = '\b';
    else if (ev->code == KEV_TAB) ch = '\t';
    else if (ev->code == KEV_ESC) ch = 27;
    if (ch < 0) return 1;          /* 导航键：消费掉，避免逃逸成桌面热键 */
    G_apps[app]->key((char)ch, 0);
    return 1;
}
void classic_host_scroll(int app, int dy)
{
    classic_host_ensure();
    if (app < 0 || app >= NAPP || !G_apps[app] || !G_apps[app]->scroll) return;
    G_apps[app]->scroll(dy, 0);
}
int classic_host_tick(int app)
{
    if (app == A_SNAKE) return snake_step();
    return 0;
}

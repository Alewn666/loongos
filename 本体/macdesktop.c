/* ============================================================================
 * macdesktop.c —— LoongOS 上的 macOS 风格桌面外壳（渲染 + 输入适配）
 * ----------------------------------------------------------------------------
 * 逻辑内核见 macwm.c/.h（纯逻辑、宿主单测通过）。本文件只做两件事：
 *   1) 把 mac_state 用 gfx 原语画成高质感 macOS 桌面：
 *      渐变光晕壁纸 / 毛玻璃菜单栏 / 彩色 Dock / 圆角阴影窗口与真实内容；
 *   2) 把键鼠输入翻译成 mac_dispatch 事件，并支持拖动/悬停/置顶等手感。
 * 独立入口 macdesktop_run()，由 `macdesktop` 命令启动，不碰原 desktop.c。
 * ==========================================================================*/
#include "loongos.h"
#include "gfx_draw.h"
#include "macwm.h"
#include "mm.h"
#include "rtc.h"
#include "gfxterm.h"   /* 真终端：命令走 kernel.c 的 shell_dispatch_line，不再造假 */
#include "path.h"      /* path_join：带容量上限的路径拼接 */
#include "fs.h"        /* struct dirent / FS_T_*：Finder 读真实目录 */
#include "vfs.h"       /* 伪文件系统挂载：/dev、/proc 的 listdir */
#include "deskbridge.h" /* 69.0-desk：双桌面应用互通桥（经典 App 宿主 + MA_* 编号） */
#include "deskextra.h"  /* 70.0-desk2：共享剪贴板 / 统一通知中心 / 窗口吸附 */
#include "browser.h"    /* Safari 浏览器内核：HTTP / HTML / 本地文件与目录 */
#include "office.h"     /* 71.0-perf2：.txt/.md/.log/.csv 默认用星办公打开 */

extern void gfxterm_stop(void);   /* 退出桌面时关闭键盘捕获（gfxterm.h） */

/* ---- 配色（0xRRGGBB） ---- */
#define C_WALL_TOP   0x1b3a6b   /* 壁纸顶：深蓝 */
#define C_WALL_BOT   0x0d1b33   /* 壁纸底：藏蓝 */
#define C_GLOW1      0x2e6fd0   /* 光晕蓝 */
#define C_GLOW2      0x7a4fd0   /* 光晕紫 */
#define C_GLOW3      0x1f9e9e   /* 光晕青 */
#define C_MBAR_BG    0xF6F6F7   /* 菜单栏毛玻璃基色 */
#define C_MBAR_FG    0x1d1d1f
#define C_MBAR_DIM   0x6e6e73
#define C_TITLE_A    0xF3F3F5   /* 标题栏渐变顶 */
#define C_TITLE_B    0xDCDCE0   /* 标题栏渐变底 */
#define C_TITLE_INA  0xE3E3E6   /* 非焦点标题 */
#define C_CONTENT    0xFFFFFF
#define C_SIDEBAR    0xE9E9EC
#define C_TEXT       0x1d1d1f
#define C_TEXT2      0x6e6e73
#define C_BORDER     0x86868B
#define C_SHADOW     0x000000
#define C_RED        0xFF5F57
#define C_YELLOW     0xFEBC2E
#define C_GREEN      0x28C840
#define C_ACCENT     0x007AFF
#define C_WHITE      0xFFFFFF
#define C_DOCKBG     0xD8D8DC
#define C_DOT        0x3a3a3c
#define C_PANEL      0xF9F9FA

/* ---- 布局 ---- */
#define MBAR_H     24
#define DOCK_H     62
#define TITLE_H    26
#define DOCK_ICON  40
#define DOCK_GAP   5
#define WINTITLE_R 9           /* 窗口圆角半径 */

static struct mac_state g_ms;
static int g_inited;
static int g_core_inited;      /* 应用状态已初始化（经典桌面托管时也要有，但不进外壳） */
static int g_mx, g_my;
static int g_menu_drawn, g_menu_kind;
static int g_drag_win = -1;    /* 正在拖动的窗口下标，-1=无 */
static int g_drag_dx, g_drag_dy;/* 拖动锚点：鼠标-窗口左上 */
static int g_drag_ox, g_drag_oy;/* 上一帧窗口位置（局部重绘用） */
static int g_press_win = -1;   /* 按下时落在哪个窗口（拖动阈值/按钮松手判定用） */
static int g_press_btn = -1;   /* 交通灯按下态：0关 1最小化 2全屏，-1=无 */
static int g_press_title;      /* 按下点在标题栏空白处（拖动候选） */
static int g_press_dbl;        /* 这次按下是否构成双击（松手且未拖动才执行） */
static int g_press_dx, g_press_dy;  /* 按下点相对窗口左上 */
static int g_anim_win = -1;    /* 正在播「打开」缩放的窗口 */
static int g_anim_t;           /* 0..ANIM_STEPS */
static int g_min_win = -1;     /* 正在播「最小化」飞入 Dock 的窗口 */
static int g_min_t;
static struct mac_bounds g_min_from, g_min_to;
static unsigned char g_prev_used[MAC_NWIN], g_prev_state[MAC_NWIN];
static struct mac_bounds g_prev_b[MAC_NWIN];
/* 70.0-desk2：窗口吸附（拖到左右边缘中部停顿 → 半屏；拖回中间 → 还原） */
static struct mac_bounds g_mac_snap_prev[MAC_NWIN];
static int g_mac_snap_side[MAC_NWIN];
static int g_mac_snap_edge, g_mac_snap_armed;
static u64 g_mac_snap_t0;
static u64 g_anim_ms;          /* 上一动画帧时刻（cntpct），控制动画节奏 */
static int g_hover_dock = -1;  /* 当前鼠标悬停的 Dock App，-1=无 */
static int g_goto_classic = 0; /* 苹果菜单点 Classic Desktop → 1，退出后由调用方进原桌面 */
static int g_clock_min = -2;   /* 菜单栏时钟上次绘制的「时*60+分」，-2=未初始化 */
static u32 g_clock_tick;       /* 时钟分频计数：每 64 帧读一次 RTC */
static int g_menu_seg;         /* 当前展开的菜单栏段下标（下拉菜单 kind==2 用） */
static char g_spot[24];        /* 聚焦搜索输入缓冲（ASCII） */
static int  g_spot_n;          /* 已输入字符数 */
static int  g_spot_cur;        /* 聚焦搜索插入点 */
static int seg_count(void);    /* 前置声明：menu_rect 需按子项数算下拉框高度 */

/* ============================================================================
 * 60.0-V：内容区交互状态
 * ----------------------------------------------------------------------------
 * 此前内容区（Finder 侧边栏/文件网格、Safari 地址栏、备忘录列表、计算器按键、
 * 终端）全部是静态绘制：看得见、点不动，用户会以为界面卡死。
 * 这里把「状态 + 命中 + 重绘」补齐，让每个可见控件都真的能用。
 * 约定：绘制与命中共用同一组坐标函数（finder_cell/finder_side_row/...），
 * 不再各写一套常量，杜绝「看得见的地方点不到」。
 * ==========================================================================*/
static int  g_click_win = -2;      /* 上次点击的窗口下标，-2=无 */
static int  g_click_x, g_click_y;  /* 上次点击坐标 */
static u64  g_click_ct;            /* 上次点击时刻（cntpct_el0，双击判定用真实时间） */
/* 真实时间基准：帧率随脏区大小剧烈变化（空闲时可达数百 fps），
   用帧数做双击窗口会时灵时不灵，必须读通用定时器。 */
static inline u64 md_cnt(void) { u64 v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v; }
static inline u64 md_frq(void) { u64 v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v ? v : 62500000ull; }

/* 61.0-perf：桌面呈现性能计数（诊断符号，只供性能基准/回归读取，不进 help/菜单）。
 * g_mac_present_cyc/n：有脏区的 gfx_present 总周期/帧数（整帧真实开销）；
 * g_mac_redraw_n：redraw 回调次数；wall/win/rest 三段累计周期（壁纸/窗口/其它）。
 * 用 cntpct 物理周期计，换算毫秒除以 md_frq()。 */
volatile u64 g_mac_present_cyc, g_mac_wall_cyc, g_mac_win_cyc, g_mac_rest_cyc;
volatile u32 g_mac_present_n, g_mac_redraw_n;
volatile u32 g_mac_frq;     /* cntfrq 缓存（性能基准换算毫秒；启动时写一次） */

#define FINDER_SW 132
static int  g_finder_file = -1;    /* 文件网格选中项，-1=无 */
static int  g_finder_density = 1;  /* 工具栏右侧四格：每行 3/4/5/6 个（默认 4） */
static int  g_finder_scroll = 0;   /* 文件网格滚动行偏移（滚轮） */
static int  g_note_scroll = 0;     /* 备忘录正文滚动行偏移 */
static char g_fpath[64] = "/";     /* 当前真实路径 */
static char g_fhist[10][64];       /* 目录历史：真实路径 */
static int  g_fhist_n = 1, g_fhist_i = 0;

static int  g_safari_edit;         /* 1=地址栏编辑中 */
static char g_safari_url[BR_URL_MAX] = "/home/readme.txt";   /* 地址栏编辑缓冲 */
static char g_safari_path[BR_URL_MAX] = "/home/readme.txt";  /* 当前打开的路径/URL */
/* g_safari_buf / g_safari_len 定义在 browser.c，保留符号兼容既有判据 */
static int  g_safari_err;                            /* =g_browser_err，兼容旧判据（非零=打不开） */
static char g_safari_hist[8][BR_URL_MAX];
static int  g_safari_hist_i, g_safari_hist_n;
static int  g_safari_caret;        /* 地址栏光标字节下标（0..strlen） */
static int  g_safari_sel;          /* 1=地址栏当前全选（首字符或退格会整体替换） */
static int  g_safari_scroll;       /* 编辑时地址文本水平滚动像素 */
static int  g_safari_dlpanel;      /* 1=下载面板展开 */
static char g_safari_hover[BR_URL_MAX]; /* 悬停链接目标（底部状态栏显示） */

static char g_note_path[96] = "/home/notes.txt";  /* 当前编辑的真实文件 */
static char g_note_buf[2048];
static int  g_note_len;                            /* -1 未载入 */
static int  g_note_trunc;                          /* 1=文件超过编辑缓冲，禁止写回截断 */
static char g_note_files[8][40];                   /* /home 下真实文件 */
static int  g_note_fn;
static int  g_note_sel = -1;
static int  g_note_cur;            /* 备忘录插入点（字节下标，UTF-8 边界） */
static char g_note_msg[40];
static int  g_note_msg_bad;

static long long g_calc_acc;       /* 累加器（定点 ×1000） */
static int  g_calc_op;             /* '+','-','*','/'，0=无 */
static int  g_calc_fresh = 1;      /* 下一次数字键是否替换当前输入 */
static long long g_calc_cur;       /* 当前输入（定点 ×1000） */
static char g_calc_text[18] = "0";

static int  g_text_focus;          /* 1=Safari 地址栏 2=终端 0=无 */
static int  g_settings_sel;        /* 系统设置左侧选中项 */
static int  g_calc_dec;            /* 计算器小数位：0=整数 1..3=已输入小数位 */
static int  g_menu_hover = -1;     /* 下拉菜单悬停行，-1=无 */
static int  g_resize_win = -1;     /* 正在拖拽缩放的窗口，-1=无 */
static int  g_resize_ox, g_resize_oy;  /* 缩放起始窗口宽高 */
static int  g_ctx_drawn;           /* 右键上下文菜单是否展开 */
static int  g_ctx_kind;            /* 0=桌面 1=窗口标题栏 */
static int  g_ctx_win;             /* 右键目标窗口 */
static int  g_ctx_x, g_ctx_y;      /* 菜单左上角 */
static struct gfx_rect desk_icon_rect(void);

/* ---- 鼠标四点校准（2026-11-22）----------------------------------------
 * 真机 VNC 客户端常把画面缩放/加边距，导致「宿主鼠标」与「系统光标」错位。
 * 老桌面只有屏幕中心单点校准，只能修平移；这里改成四角各点一次：
 * 左上 + 右下就能定出 x/y 的端点，右上 + 左下用来校验是否点歪。
 * 结果写 /etc/mousecal，重启仍生效。 */
static int g_cal_step;             /* 0=关；1..4=等待第 N 个角；5=完成提示 */
static int g_cal_sx[4], g_cal_sy[4];
static int g_cal_raw[4][2];
static char g_cal_msg[64];

static int  g_wall_idx;            /* 壁纸配色：0 深蓝 1 海青 2 紫夜 */

/* ---- 图片查看器（第六十二轮）：全部基于真实文件 ----
 * 解码用 stb_image（imgdec.c 适配层）；这里只存解码后的 RGBA 与真实路径，
 * 不预置任何示例图片。壁纸/桌面图标/查看器三处共用同一份解码缓冲。 */
extern int  img_decode_mem(const unsigned char *buf, int len, unsigned char **out,
                           int *w, int *h, int *comp);
extern int  img_info_mem(const unsigned char *buf, int len, int *w, int *h, int *comp);
extern void img_free_mem(void *p);

static unsigned char *g_img_px;    /* RGBA8888，img_decode_mem 给的，img_free_mem 释放 */
static int  g_img_w, g_img_h, g_img_comp;
static char g_img_path[96];
static char g_img_name[40];
static char g_img_fmt[8];
static char g_img_msg[72];
static int  g_img_err;             /* 0=正常 1=文件不存在/读失败 2=格式不支持 3=内存不足 */
static int  g_wall_img;            /* 1=用这张图当壁纸 */
static u64  g_desk_ct, g_desk_x, g_desk_y;   /* 桌面图标双击计时 */
static int  g_about_show;          /* 「关于本机」面板 */
static int  g_last_btn;            /* 上一帧鼠标按键位（左右键边沿判定） */
/* 光标脏区：箭头位图 20x19 + 右下投影 2px。移动时登记旧/新两块，擦旧画新。 */
#define CURSOR_BOX_W 22
#define CURSOR_BOX_H 21

/* 苹果菜单项数（含末尾 Classic Desktop 切换项） */
#define APPLE_MENU_N 3
#define APPLE_ITEM_CLASSIC 2   /* Classic Desktop 在菜单中的下标 */

/* 把矩形外扩 pad 后登记脏区（含阴影，拖动/悬停局部重绘用） */
/* 窗口脏区外扩量：阴影最远在 (+9,+15)、圆角 9px，外扩 12 会漏掉旧阴影的
   右下角——拖动/关闭后残留一条浅色边。24 一次盖住阴影+圆角+边框。 */
#define WIN_PAD 24
static void damage_pad(struct gfx_rect r, int pad) {
    r.x-=pad; r.y-=pad; r.w+=2*pad; r.h+=2*pad;
    gfx_damage(r);
}

/* 当前下拉菜单矩形（与 draw_overlays / 命中测试共用同一坐标）。 */
static int win_menu_height(void) {
    int wins[16];
    int n = mac_window_menu_wins(&g_ms, wins, 16);
    if (n < 0) n = 0;
    return n * 22 + 88;               /* 窗口行 + 分隔线 + 3 个动作项 + 上下留白 */
}
static struct gfx_rect menu_rect(void) {
    int mx = (g_menu_kind==1)?8:(g_menu_kind==3)?320:150;
    int mh;
    if (g_menu_kind==1) mh = APPLE_MENU_N*26+8;
    else if (g_menu_kind==3) mh = win_menu_height();
    else { mh = seg_count()*22+8; if (mh < 30) mh = 30; }
    return (struct gfx_rect){mx,MBAR_H,240,mh};
}

/* 智能脏区：只登记「菜单栏 + Dock + 所有可见窗口」，跳过中间大片纯壁纸。
   点击/焦点变化/开关窗口时调用。gfx_present 会把每块脏区 clip 后整场景重画，
   所以壁纸 blend、窗口、菜单栏在脏区内都正确重绘，却省掉整屏 48 万像素混合。 */
static void damage_ui(void) {
    int W=gfx_width(), H=gfx_height();
    gfx_damage((struct gfx_rect){0,0,W,MBAR_H+2});
    gfx_damage((struct gfx_rect){0,H-DOCK_H-12,W,DOCK_H+12});
    for (int i=0;i<MAC_NWIN;i++) {
        struct mac_win *w=&g_ms.wins[i];
        if(!w->used || w->hidden_by_app) continue;
        if(w->state!=MW_NORMAL && w->state!=MW_FULL) continue; /* 最小化窗在 Dock 里，已覆盖 */
        struct gfx_rect r={w->b.x,w->b.y,w->b.w,w->b.h};
        if(w->state==MW_FULL){r.x=0;r.y=MBAR_H;r.w=W;r.h=H-MBAR_H;}
        damage_pad(r,WIN_PAD);
    }
}

/* 61.0-perf：单个窗口（含阴影/圆角）的脏区；全屏态用全屏矩形 */
static void damage_window(struct mac_win *w) {
    if (!w || !w->used || w->hidden_by_app || w->state == MW_MIN) return;
    struct gfx_rect r = (w->state == MW_FULL)
        ? (struct gfx_rect){0, MBAR_H, gfx_width(), gfx_height() - MBAR_H}
        : (struct gfx_rect){w->b.x, w->b.y, w->b.w, w->b.h};
    damage_pad(r, WIN_PAD);
}

/* 61.0-perf：聚焦窗口脏区（含阴影/圆角）。键盘输入、滚动等「只改当前窗口」
 * 的操作不再整屏重绘（原实现这些高频输入路径都 gfx_damage(full())，全屏
 * 48 万像素陪跑）。全屏态窗口占满菜单栏以下，仍按全屏矩形登记。 */
static void damage_focus_win(void) {
    int fw = g_ms.focused_win;
    if (fw >= 0 && g_ms.wins[fw].used && !g_ms.wins[fw].hidden_by_app &&
        g_ms.wins[fw].state != MW_MIN) {
        damage_window(&g_ms.wins[fw]);
        return;
    }
    damage_ui();
}

/* 61.0-perf：聚焦搜索面板（含投影）的脏区。输入/退格/开关只重绘面板这一块，
 * 不再触发全屏重绘；关面板时同一块脏区会把底下壁纸+窗口重新合成回来。 */
static struct gfx_rect spot_panel_rect(void) {
    return (struct gfx_rect){gfx_width()/2 - 218, 80, 436, 352};
}

/* 61.0-perf：统一通知面板（含气泡与投影）的脏区 */
static struct gfx_rect notice_panel_rect(void) {
    return (struct gfx_rect){gfx_width() - 320, MBAR_H, 320, 200};
}

/* 渲染层字符串等值比较与中文菜单映射。
 * 逻辑层 macwm.c 的菜单表保持英文（宿主单测 57 项依赖原文），
 * 只在帧缓冲渲染与菜单栏命中测试处统一转中文，保证两处宽度计算一致。 */
static int zeq(const char *a, const char *b) {
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}
static const char *zh_menu(const char *s) {
    static const char *const EN[] = {
        "File","Edit","View","Go","Window","Help","History","Bookmarks",
        "Format","Shell","Controls","About This Mac","System Settings...",
        "Recent Items","Force Quit...","Sleep","Restart...","Shut Down...",
        "Lock Screen","Classic Desktop","Minimize","Bring All to Front",
        "Full Screen"
    };
    static const char *const ZH[] = {
        "文件","编辑","显示","前往","窗口","帮助","历史","书签",
        "格式","Shell","控制","关于本机","系统设置",
        "最近使用的项目","强制退出","睡眠","重新启动","关机",
        "锁定屏幕","经典桌面","最小化","全部置于顶层",
        "全屏"
    };
    int n = (int)(sizeof(EN)/sizeof(EN[0]));
    for (int i = 0; i < n; i++) if (zeq(s, EN[i])) return ZH[i];
    return s;
}

/* ---- 菜单段的下拉子项 ----
 * 60.0-U 之前：下拉菜单把「菜单栏段名」本身又列了一遍（文件/编辑/显示…），
 * 点任何一项都没有任何动作——用户点了只会觉得界面坏了。
 * 现在每一段有真实子项，并映射到 mac_dispatch(MACT_*)：能开窗、关窗、最小化、
 * 全屏、关于本机。其余项按 macOS 语义保留（点击关闭菜单即反馈）。 */
struct m_item { const char *name; int act; const char *key; };
/* 只列「点了真有动作」的项。快捷键一律不标：内核没有 Cmd/Ctrl 组合键实现，
   标上去就是假提示。音乐/邮件下线，编辑/格式/书签/控制这些没有后端能力的段整段删除。 */
static const struct m_item MI_FILE[] = {
    {"新建窗口", MACT_NEWWINDOW, 0}, {"关闭窗口", MACT_CLOSEWINDOW, 0},
    {"最小化", MACT_MINIMIZE, 0}, {"全屏", MACT_FULLSCREEN, 0}, {0,0,0}
};
static const struct m_item MI_VIEW[] = {
    {"全屏", MACT_FULLSCREEN, 0}, {0,0,0}
};
static const struct m_item MI_GO[] = {
    {"后退", MACT_BACK, 0}, {"前进", MACT_FORWARD, 0},
    {"上层目录", MACT_PARENT, 0}, {0,0,0}
};
static const struct m_item MI_HISTORY[] = {
    {"后退", MACT_BACK, 0}, {"前进", MACT_FORWARD, 0},
    {"主页", MACT_HOME, 0}, {0,0,0}
};
static const struct m_item MI_WINDOW[] = {
    {"最小化", MACT_MINIMIZE, 0}, {"全部置于顶层", MACT_FRONTALL, 0},
    {"全屏", MACT_FULLSCREEN, 0}, {0,0,0}
};
static const struct m_item MI_HELP[] = {
    {"关于本机", MACT_ABOUT, 0}, {"打开 README", MACT_HELP, 0}, {0,0,0}
};
static const struct m_item MI_SHELL[] = {
    {"新建窗口", MACT_NEWWINDOW, 0}, {"关闭窗口", MACT_CLOSEWINDOW, 0}, {0,0,0}
};
/* 文件菜单是动态表：多一项「退出当前应用」。
   访达是常驻进程（macOS 也不允许退出访达），对它不列这一项，
   免得出现「点了没反应」的假菜单项。 */
static const struct m_item *mi_file(void) {
    static struct m_item buf[6];
    int n = 0;
    for (const struct m_item *p = MI_FILE; p->name; p++) buf[n++] = *p;
    if (!mac_defs[g_ms.active_app].persistent) {
        buf[n].name = "退出当前应用"; buf[n].act = MACT_QUIT; buf[n].key = 0; n++;
    }
    buf[n].name = 0; buf[n].act = 0; buf[n].key = 0;
    return buf;
}
static const struct m_item *seg_items(const char *seg) {
    if (zeq(seg,"File"))    return mi_file();
    if (zeq(seg,"View"))    return MI_VIEW;
    if (zeq(seg,"Go"))      return MI_GO;
    if (zeq(seg,"Window"))  return MI_WINDOW;
    if (zeq(seg,"Help"))    return MI_HELP;
    if (zeq(seg,"History")) return MI_HISTORY;
    if (zeq(seg,"Shell"))   return MI_SHELL;
    return MI_FILE;
}
/* 当前菜单栏中展开的那一段的名字（g_menu_seg 越界时退回第一段） */
static const char *cur_seg(void) {
    const char *menus[16];
    int n = mac_menu_for_active(&g_ms, menus, 16);
    if (n <= 0) return "File";
    int i = (g_menu_seg >= 0 && g_menu_seg < n) ? g_menu_seg : 0;
    return menus[i];
}
static int seg_count(void) {
    const struct m_item *it = seg_items(cur_seg());
    int n = 0;
    while (it[n].name) n++;
    return n;
}

/* App 主题色 / 图标底色 */
static u32 app_tint(int app) {
    switch (app) {
        case MA_FINDER:    return 0x1E9CFF;   /* 蓝白笑脸 */
        case MA_LAUNCHPAD: return 0xB0B0B8;   /* 灰 */
        case MA_SAFARI:    return 0x16A9FF;
        case MA_NOTES:     return 0xFFCC00;
        case MA_TERMINAL:  return 0x232326;
        case MA_CALC:      return 0x4A4A4E;
        case MA_PHOTOS:    return 0xF5F5F7;
        case MA_SETTINGS:  return 0x8E8E93;
        case MA_INSTALL:   return 0x1B6EF3;
        /* 69.0-desk：经典桌面托管的 App 主题色 */
        case MA_CL_PAINT:    return 0xFF9500;
        case MA_CL_SNAKE:    return 0x28CD41;
        case MA_CL_CALENDAR: return 0xFF3B30;
        case MA_CL_MONITOR:  return 0x32ADE6;
        case MA_CL_DEMO:     return 0xAF52DE;
        case MA_CL_HELP:     return 0x5AC8FA;
        case MA_CL_INFO:     return 0x30B0C7;
        case MA_CL_ABOUT:    return 0x007AFF;
        case MA_CL_EDIT:     return 0xF2F2F7;
        case MA_CL_OFFICE:   return 0x0A84FF;   /* 71.0：星办公蓝 */
        default:             return 0x1E9CFF;
    }
}

static struct gfx_rect full(void) { struct gfx_rect r = {0,0,gfx_width(),gfx_height()}; return r; }
static int hit(struct gfx_rect r, int x, int y) {
    return x>=r.x && x<r.x+r.w && y>=r.y && y<r.y+r.h;
}
static int mac_isqrt(int v) { int r=0; while((r+1)*(r+1)<=v) r++; return r; }

/* ---- 60.0-X 窗口交互时序（打开缩放 / 最小化飞入 Dock） ---- */
#define ANIM_STEPS  4      /* 打开：86% → 90% → 95% → 100% */
#define MIN_STEPS   5      /* 最小化：窗口飞进 Dock 缩略图，5 帧 */
#define ANIM_MS     28     /* 每帧 28ms：4 帧共 112ms，肉眼能看清又不拖沓 */

/* 交通灯命中（绘制与点击同源）：圆心 16/36/56，视觉半径 6，热区半径 9。
   返回 0=关 1=最小化 2=全屏，-1=没命中。热区做大是因为 800x600 下 12px
   的圆点用鼠标很难精确点中，macOS 本身的点击热区也明显大于圆点。 */
static int traffic_hit(int rx, int ry, int x, int y) {
    int by = ry + TITLE_H/2;
    for (int i = 0; i < 3; i++) {
        int dx = x - (rx + 16 + i*20), dy = y - by;
        if (dx*dx + dy*dy <= 81) return i;
    }
    return -1;
}

/* =========================================================================
 * 壁纸：深蓝垂直渐变 + 三团柔和光晕（同心半透明圆，无需位图）
 * ========================================================================= */
/* 壁纸配色（右键「更改墙纸」循环切换） */
static const u32 WALL_T[3] = {0x1b3a6b, 0x0e2340, 0x2a1038};
static const u32 WALL_B[3] = {0x0d1b33, 0x06101f, 0x140a1e};
static const u32 GLOW_A[3] = {0x2e6fd0, 0x2e9fd0, 0xb04f9e};
static const u32 GLOW_B[3] = {0x7a4fd0, 0x4f7ad0, 0x6a2fb0};
static const u32 GLOW_C[3] = {0x1f9e9e, 0x1f9e6a, 0xd06a4f};

/* 光晕定义表：缓存整屏绘制与直写回退共用同一组参数，防止两处布局漂移。 */
struct wall_glow_def { int cx, cy, rad; u32 rgb; int max_a; };
static void wall_glow_defs(int W, int H, int k, struct wall_glow_def *g) {
    g[0] = (struct wall_glow_def){W*72/100, H*26/100, H*2/5,  GLOW_B[k], 120};
    g[1] = (struct wall_glow_def){W*72/100, H*26/100, H*3/10, GLOW_A[k], 110};
    g[2] = (struct wall_glow_def){W*14/100, H*74/100, H*2/5,  GLOW_A[k], 100};
    g[3] = (struct wall_glow_def){W*10/100, H*82/100, H*1/4,  GLOW_C[k], 90};
}

/* 光晕必须按「渐变底色 + 固定 alpha」算出不透明色再写入，不能拿 framebuffer 当前
 * 像素做混合——否则局部脏区重绘时，同一块光晕会被二次叠加，屏幕上留下比周围更亮
 * 的方形残影（关窗后尤其明显）。这里自己算底色，保证任意次数重绘结果完全一致。
 *
 * 61.0-perf：循环范围先按当前裁剪区收紧，且直接写帧缓冲。
 * 旧实现固定遍历整圆外接框（800x600 下 4 团合计 505,251 次迭代、43 万次圆内
 * 像素各 4 次整数除法），并且每个像素调一次 1x1 gfx_fill（又做一遍裁剪计算）；
 * 哪怕只脏一个 20x20 的光标，也要白扫 44ms —— 这正是窗口「不丝滑」的主因。 */
static void wall_glow(int cx, int cy, int rad, u32 rgb, int max_a) {
    int W = gfx_width(), H = gfx_height();
    int k = g_wall_idx; if (k<0||k>2) k=0;
    int tr=(int)((WALL_T[k]>>16)&255), tg=(int)((WALL_T[k]>>8)&255), tb=(int)(WALL_T[k]&255);
    int br=(int)((WALL_B[k]>>16)&255), bg=(int)((WALL_B[k]>>8)&255), bb=(int)(WALL_B[k]&255);
    int sr=(int)((rgb>>16)&255), sg=(int)((rgb>>8)&255), sb=(int)(rgb&255);
    int rr = rad*rad;
    int x0 = cx-rad < 0 ? 0 : cx-rad, x1 = cx+rad >= W ? W-1 : cx+rad;
    int y0 = cy-rad < 0 ? 0 : cy-rad, y1 = cy+rad >= H ? H-1 : cy+rad;
    struct gfx_rect c = gfx_clip_current();
    if (x0 < c.x) x0 = c.x;
    if (y0 < c.y) y0 = c.y;
    if (x1 > c.x + c.w - 1) x1 = c.x + c.w - 1;
    if (y1 > c.y + c.h - 1) y1 = c.y + c.h - 1;
    if (x0 > x1 || y0 > y1) return;
    uint32_t *base = gfx_fb_ptr();
    int stride = gfx_fb_stride();
    if (!base) return;
    for (int y=y0; y<=y1; y++) {
        int t = H>1 ? (y*255)/(H-1) : 0;
        int dr = tr + (br-tr)*t/255, dg = tg + (bg-tg)*t/255, db = tb + (bb-tb)*t/255;
        int dy = y - cy;
        uint32_t *row = base + (u64)(u32)y * (u32)stride;
        for (int x=x0; x<=x1; x++) {
            int dx = x - cx, d2 = dx*dx + dy*dy;
            if (d2 >= rr) continue;
            int t2 = (d2*256)/rr;
            int a = max_a - (max_a*t2)/256;
            if (a <= 0) continue;
            row[x] = GFX_RGB((sr*a + dr*(255-a))/255,
                             (sg*a + dg*(255-a))/255,
                             (sb*a + db*(255-a))/255);
        }
    }
    __asm__ volatile("" ::: "memory");
}

/* ---- 61.0-perf：壁纸离屏缓存 ------------------------------------------------
 * 渐变 + 4 团光晕是静态图案（只随配色/分辨率变），旧实现每次重绘都要按脏区重算。
 * 首次需要时整屏算一次存进堆（800x600 约 1.9MB；上限 4MB 防挤占 8MB 内核堆），
 * 之后每次重绘只走 gfx_blit 行拷贝。分辨率/配色变化自动重建；图像壁纸、超大
 * 分辨率或 kzalloc 失败时回退到「裁剪后直写」路径，不依赖缓存也能正确显示。
 * 像素与旧实现逐字节一致（同一套整数公式，缓存只是把整屏结果记下来）。
 * 退出桌面时释放，避免长期占用堆影响浏览器/图片解码。 */
#define WALL_CACHE_MAX_BYTES (4u * 1024u * 1024u)
static u32 *g_wcache;
static int  g_wcache_w, g_wcache_h, g_wcache_k = -1;

static void wall_cache_drop(void) {
    if (g_wcache) { kfree(g_wcache); g_wcache = 0; }
    g_wcache_k = -1;
}

/* 整屏生成壁纸像素：渐变底色 → 4 团光晕依序覆盖（与 wall_glow 公式逐字一致） */
static void wall_paint_buf(u32 *buf, int W, int H, int k) {
    int tr=(int)((WALL_T[k]>>16)&255), tg=(int)((WALL_T[k]>>8)&255), tb=(int)(WALL_T[k]&255);
    int br=(int)((WALL_B[k]>>16)&255), bg=(int)((WALL_B[k]>>8)&255), bb=(int)(WALL_B[k]&255);
    struct wall_glow_def gl[4];
    wall_glow_defs(W, H, k, gl);
    for (int y=0; y<H; y++) {
        int t = H>1 ? (y*255)/(H-1) : 0;
        int gr = tr + (br-tr)*t/255, gg = tg + (bg-tg)*t/255, gb = tb + (bb-tb)*t/255;
        u32 *row = buf + (u64)(u32)y * (u32)W;
        u32 c0 = GFX_RGB(gr, gg, gb);
        for (int x=0; x<W; x++) row[x] = c0;
        for (int i=0; i<4; i++) {
            int dy = y - gl[i].cy, rr = gl[i].rad * gl[i].rad;
            if (dy*dy >= rr) continue;
            int xa = gl[i].cx - gl[i].rad, xb = gl[i].cx + gl[i].rad;
            if (xa < 0) xa = 0;
            if (xb >= W) xb = W - 1;
            int sr=(int)((gl[i].rgb>>16)&255), sg=(int)((gl[i].rgb>>8)&255), sb=(int)(gl[i].rgb&255);
            for (int x=xa; x<=xb; x++) {
                int dx = x - gl[i].cx, d2 = dx*dx + dy*dy;
                if (d2 >= rr) continue;
                int t2 = (d2*256)/rr;
                int a = gl[i].max_a - (gl[i].max_a*t2)/256;
                if (a <= 0) continue;
                row[x] = GFX_RGB((sr*a + gr*(255-a))/255,
                                 (sg*a + gg*(255-a))/255,
                                 (sb*a + gb*(255-a))/255);
            }
        }
    }
}

static void draw_wallpaper(void) {
    int W = gfx_width(), H = gfx_height();
    int k = g_wall_idx; if (k<0||k>2) k=0;
    /* 壁纸如果选了真实图片：等比裁切铺满（没有图片就退回渐变，不留空屏） */
    if (g_wall_img && g_img_px) {
        if (g_wcache) wall_cache_drop();      /* 图片壁纸期间把堆让给图片解码/浏览器 */
        struct gfx_rect full = {0,0,W,H};
        gfx_image_draw((const unsigned int *)g_img_px, g_img_w, g_img_h, full, 2);
        return;
    }
    /* 61.0-perf：渐变壁纸走离屏缓存；尺寸/配色变化或首次进入时重建 */
    if (!g_wcache || g_wcache_w != W || g_wcache_h != H || g_wcache_k != k) {
        wall_cache_drop();
        if ((u64)W * (u64)H * 4u <= WALL_CACHE_MAX_BYTES)
            g_wcache = (u32 *)kzalloc((u32)((u64)W * (u64)H * 4u));
        if (g_wcache) {
            wall_paint_buf(g_wcache, W, H, k);
            g_wcache_w = W; g_wcache_h = H; g_wcache_k = k;
        }
    }
    if (g_wcache) { gfx_blit(g_wcache, W, H, 0, 0); return; }

    /* 回退路径（超大分辨率 / kzalloc 失败）：按当前裁剪直接算，公式同缓存 */
    {
        int tr=(int)((WALL_T[k]>>16)&255), tg=(int)((WALL_T[k]>>8)&255), tb=(int)(WALL_T[k]&255);
        int br=(int)((WALL_B[k]>>16)&255), bg=(int)((WALL_B[k]>>8)&255), bb=(int)(WALL_B[k]&255);
        struct gfx_rect c = gfx_clip_current();
        int ya = c.y < 0 ? 0 : c.y;
        int yb = c.y + c.h - 1; if (yb > H - 1) yb = H - 1;
        for (int y=ya; y<=yb; y++) {
            int t = H>1 ? (y*255)/(H-1) : 0;
            gfx_fill((struct gfx_rect){0,y,W,1},
                     GFX_RGB(tr+(br-tr)*t/255, tg+(bg-tg)*t/255, tb+(bb-tb)*t/255));
        }
    }
    {
        struct wall_glow_def gl[4];
        wall_glow_defs(W, H, k, gl);
        for (int i=0; i<4; i++)
            wall_glow(gl[i].cx, gl[i].cy, gl[i].rad, gl[i].rgb, gl[i].max_a);
    }
}

/* 桌面上的图片图标：缩略图直接从解码缓冲缩放绘制，不是贴图占位 */
static void draw_desktop_icon(void) {
    struct gfx_rect r = desk_icon_rect();
    int sel = 0;
    if (g_img_px) sel = 0;
    gfx_roundrect((struct gfx_rect){r.x-6, r.y-6, 84, 74}, sel ? 0x0B2C55 : 0x0B2C55, 9);
    gfx_blend_roundrect((struct gfx_rect){r.x-6, r.y-6, 84, 74}, 0xFFFFFF, 9, 40);
    if (g_img_px) {
        gfx_image_draw((const unsigned int *)g_img_px, g_img_w, g_img_h,
                       (struct gfx_rect){r.x, r.y, 72, 62}, 1);
    } else {
        gfx_roundrect((struct gfx_rect){r.x, r.y, 72, 62}, 0x3A3A3C, 6);
        gfx_text(r.x+18, r.y+22, "无图", 0xB0B0B5, 0xFF3A3A3C);
    }
    const char *nm = g_img_px ? g_img_name : "dino.png";
    gfx_text(r.x + (72 - gfx_text_w(nm)) / 2, r.y + 70, nm, 0xFFFFFF, 0xFF0B2C55);
}

/* 画苹果符号：用圆+缺口近似（纯几何，不依赖字体） */
static void draw_apple(int x, int y, u32 c) {
    /* 身体：两个交叠圆 + 下半矩形都在一个实心圆里近似 */
    gfx_filled_circle(x+6, y+9, 6, c);
    gfx_filled_circle(x+12, y+9, 6, c);
    gfx_fill((struct gfx_rect){x+1, y+9, 16, 8}, c);
    /* 叶子：右上角小圆 */
    gfx_filled_circle(x+13, y+1, 3, c);
    /* 咬痕：右中用壁纸附近色挖掉——用透明做不到，用深色小圆近似 */
    gfx_filled_circle(x+16, y+10, 2, C_MBAR_BG);
}

/* 顶部状态图标（纯几何）；从右边缘反向布局，互不重叠 */
static void draw_status_icons(int W) {
    int y = 6;
    /* 聚光放大镜（最右，真控件：点它开聚焦搜索） */
    gfx_rect_draw((struct gfx_rect){W-20,y-1,8,8}, C_MBAR_FG, 1);
    gfx_line(W-12, y+7, W-9, y+10, C_MBAR_FG);
    /* Wi-Fi：只画真实状态。没有网卡 / 链路没 up 就不画（以前是无条件画，
       虚拟机里根本没网也显示满格，纯样子货）。 */
    {
        extern int nic_active_present(void);
        extern int nic_active_link(void);
        if (nic_active_present() && nic_active_link()) {
            int wx = W - 44;
            gfx_fill((struct gfx_rect){wx+3,y+2,6,2}, C_MBAR_FG);
            gfx_fill((struct gfx_rect){wx+1,y+4,10,2}, C_MBAR_FG);
            gfx_fill((struct gfx_rect){wx,y+6,12,2}, C_MBAR_FG);
        }
    }
    /* 电池图标已删除：本机是虚拟机，没有电池，画个永远满电的电池就是假反馈。 */
    int bx = W - 76;
    /* 时间：读 PL031 真实墙钟，中文格式「周三 14:07」。
       RTC 不可用时回退「周三 --:--」，布局宽度不变。 */
    char tbuf[16];
    u64 ep = rtc_now();
    int wd = -1, hh = -1, mi = -1;
    if (ep) {
        int yy,mo,dd,ss;
        rtc_breakdown(ep,&yy,&mo,&dd,&hh,&mi,&ss,&wd);
    }
    static const char *const wdname[7]={"周日","周一","周二","周三","周四","周五","周六"};
    const char *wn = (wd>=0&&wd<7)?wdname[wd]:"--";
    /* 时分 */
    if (hh>=0) {
        tbuf[0]='0'+((hh/10)%10); tbuf[1]='0'+(hh%10);
        tbuf[2]=':';
        tbuf[3]='0'+((mi/10)%10); tbuf[4]='0'+(mi%10);
        tbuf[5]=0;
    } else {
        tbuf[0]='-'; tbuf[1]='-'; tbuf[2]=':'; tbuf[3]='-'; tbuf[4]='-'; tbuf[5]=0;
    }
    int tw=gfx_text_w(tbuf), ww=gfx_text_w(wn);
    gfx_text(bx-8-tw, y, tbuf, C_MBAR_FG, 0xFFFFFFFF);
    gfx_text(bx-8-tw-ww-4, y, wn, C_MBAR_FG, 0xFFFFFFFF);
}

/* =========================================================================
 * 菜单栏：半透明毛玻璃 + 左苹果 + 当前 App 菜单 + 右状态
 * ========================================================================= */
static void draw_menubar(void) {
    int W = gfx_width();
    /* 毛玻璃：基色半透明覆盖壁纸 */
    gfx_blend((struct gfx_rect){0,0,W,MBAR_H}, C_MBAR_BG, 225);
    gfx_fill((struct gfx_rect){0,MBAR_H-1,W,1}, 0xC8C8CC); /* 底部分隔线 */

    draw_apple(8, 4, C_MBAR_FG);
    /* App 名（中文，粗感：画两遍错位 1px 模拟加粗） */
    const char *appname = mac_app_cn(g_ms.active_app);
    gfx_text(34, 5, appname, C_MBAR_FG, 0xFFFFFFFF);
    gfx_text(35, 5, appname, C_MBAR_FG, 0xFFFFFFFF);
    /* 当前 App 的菜单项（中文） */
    const char *menus[16];
    int n = mac_menu_for_active(&g_ms, menus, 16);
    int x = 34 + gfx_text_w(appname) + 18;
    for (int i = 0; i < n; i++) {
        const char *mzh = zh_menu(menus[i]);
        gfx_text(x, 5, mzh, (i==0)?C_MBAR_FG:C_MBAR_DIM, 0xFFFFFFFF);
        x += gfx_text_w(mzh) + 13;
    }
    draw_status_icons(W);
}

/* =========================================================================
 * 窗口：圆角阴影 + 立体标题栏 + 三色圆形按钮 + 按 App 的内容
 * ========================================================================= */

/* 画一个 App 图标（圆角底 + 几何内容），size 通常 28~40 */
static void draw_app_icon(int app, int x, int y, int s) {
    u32 tint = app_tint(app);
    gfx_roundrect((struct gfx_rect){x,y,s,s}, tint, s/5);
    gfx_blend((struct gfx_rect){x+s/8,y+s/8,s*3/4,s/4}, C_WHITE, 24); /* 顶部高光 */
    switch (app) {
        case MA_FINDER: {   /* 蓝底白脸：两只竖眼 + 下弯月牙嘴 */
            int cx=x+s/2, ey=y+s*9/20, r=s/9;
            gfx_fill((struct gfx_rect){cx-s/5-1, ey, 3, s/6}, C_WHITE);
            gfx_fill((struct gfx_rect){cx+s/5-2, ey, 3, s/6}, C_WHITE);
            gfx_filled_circle(cx, ey+s/4+r, r, C_WHITE);          /* 嘴（圆） */
            gfx_fill((struct gfx_rect){cx-r, ey+s/4, r*2, r+1}, tint); /* 挖掉上半 → 月牙 */
            break;
        }
        case MA_SAFARI: {   /* 蓝底白盘 + 红白罗盘指针（上东北红、下西南灰） */
            int cx=x+s/2, cy=y+s/2, r=s/2-6;
            gfx_filled_circle(cx, cy, r, 0xFFFFFF);
            gfx_filled_circle(cx, cy, r-2, 0x1E9CFF);
            int dx=r*6/10, dy=r*6/10;
            gfx_line(cx, cy, cx+dx, cy-dy, 0xFF3B30);
            gfx_line(cx, cy+1, cx+dx, cy-dy+1, 0xFF3B30);
            gfx_line(cx, cy, cx-dx, cy+dy, 0xE8E8ED);
            gfx_line(cx, cy-1, cx-dx, cy+dy-1, 0xE8E8ED);
            gfx_filled_circle(cx, cy, 2, 0xC7C7CC);
            break;
        }
        case MA_NOTES: {    /* 白纸 + 黄色页眉 + 横线 */
            gfx_fill((struct gfx_rect){x+3,y+4,s-6,s-8}, 0xFDFCF7);
            gfx_fill((struct gfx_rect){x+3,y+4,s-6,s/5}, 0xFFCC00);
            for (int i=0;i<3;i++)
                gfx_fill((struct gfx_rect){x+7,y+s/2+i*6,s-14,1}, 0xC9C9CE);
            break;
        }
        case MA_CALC: {     /* 深灰底：顶部显示屏 + 3x3 橙色按键 */
            gfx_roundrect((struct gfx_rect){x+s/8,y+s/8,s*3/4,s/5}, 0x1C1C1E, 2);
            gfx_fill((struct gfx_rect){x+s/8+3,y+s/8+3,s*3/4-6,2}, 0xE5E5EA);
            for (int i=0;i<3;i++) for (int j=0;j<3;j++)
                gfx_fill((struct gfx_rect){x+10+i*(s-20)/2, y+s/2+j*7, 5,4}, 0xFF9F0A);
            break;
        }
        case MA_TERMINAL: { /* 黑底 >_ */
            gfx_text(x+6,y+s/2-8,">_",0x34C759,0xFFFFFFFF);
            break;
        }
        case MA_SETTINGS: { /* 灰底齿轮：轮盘 + 8 个齿 + 中心孔 */
            int cx=x+s/2, cy=y+s/2, r=s/4;
            gfx_filled_circle(cx, cy, r, 0x636366);
            int t=s/12; if (t<3) t=3;
            gfx_fill((struct gfx_rect){cx-r-t/2, cy-t/2, r*2+t, t}, 0x636366); /* 横齿 */
            gfx_fill((struct gfx_rect){cx-t/2, cy-r-t/2, t, r*2+t}, 0x636366); /* 竖齿 */
            int d=r*7/10;
            gfx_fill((struct gfx_rect){cx-d-t/2, cy-d-t/2, t, t}, 0x636366);
            gfx_fill((struct gfx_rect){cx+d-t/2, cy-d-t/2, t, t}, 0x636366);
            gfx_fill((struct gfx_rect){cx-d-t/2, cy+d-t/2, t, t}, 0x636366);
            gfx_fill((struct gfx_rect){cx+d-t/2, cy+d-t/2, t, t}, 0x636366);
            gfx_filled_circle(cx, cy, s/9, 0xD8D8DC);
            break;
        }
        case MA_LAUNCHPAD: {/* 银灰底 + 3x3 彩色方块 */
            for (int i=0;i<3;i++) for(int j=0;j<3;j++){
                u32 c = (i*3+j)%3==0 ? 0x007AFF : ((i*3+j)%3==1 ? 0xFF9F0A : 0x34C759);
                gfx_roundrect((struct gfx_rect){x+6+i*(s-12)/3, y+6+j*(s-12)/3, (s-12)/3-2, (s-12)/3-2}, c, 2);
            }
            break;
        }
        case MA_INSTALL: {  /* 蓝底 + 白色向下箭头 + 底座横线（安装器的经典造型） */
            int cx=x+s/2;
            gfx_fill((struct gfx_rect){cx-2, y+s/5, 4, s/3}, C_WHITE);
            gfx_line(cx-6, y+s/2, cx, y+s/2+s/5, C_WHITE);
            gfx_line(cx+6, y+s/2, cx, y+s/2+s/5, C_WHITE);
            gfx_fill((struct gfx_rect){cx-6, y+s/2+s/5, 12, 4}, C_WHITE);
            gfx_fill((struct gfx_rect){cx-s/4, y+s*3/4, s/2, 3}, C_WHITE);
            break;
        }
        case MA_PHOTOS: {  /* 白底彩色风车（照片图库的经典造型） */
            gfx_roundrect((struct gfx_rect){x+3,y+3,s-6,s-6}, 0xFFFFFF, s/6);
            int cx=x+s/2, cy=y+s/2, r=s/5;
            u32 cols[4] = {0xFF3B30, 0xFFCC00, 0x34C759, 0x007AFF};
            for (int i=0;i<4;i++) {
                int dx = (i==0?-1:(i==1?1:(i==2?1:-1))), dy = (i==0?-1:(i==1?-1:(i==2?1:1)));
                gfx_filled_circle(cx+dx*r/2, cy+dy*r/2, r/2+1, cols[i]);
            }
            gfx_filled_circle(cx, cy, r/4, 0xFFFFFF);
            break;
        }
        /* 69.0-desk：经典桌面托管 App 的图标（启动台/窗口动画用） */
        case MA_CL_PAINT: {   /* 白画布 + 彩色圆点 */
            gfx_roundrect((struct gfx_rect){x+4,y+4,s-8,s-8}, 0xFFFFFF, 4);
            u32 pc[4] = {0xFF3B30, 0xFFCC00, 0x34C759, 0x007AFF};
            for (int i=0;i<4;i++) gfx_filled_circle(x+s/4+(i%2)*(s/2-4), y+s/4+(i/2)*(s/2-4), s/10, pc[i]);
            break;
        }
        case MA_CL_SNAKE: {   /* 绿底：蛇身方块 + 红食物 */
            for (int i=0;i<3;i++) gfx_roundrect((struct gfx_rect){x+7+i*9,y+s-16,7,7}, 0x1B7A2C, 2);
            gfx_filled_circle(x+s-14, y+s-12, 3, 0xFF3B30);
            break;
        }
        case MA_CL_CALENDAR: { /* 白纸 + 红页眉 + 日期格 */
            gfx_roundrect((struct gfx_rect){x+5,y+5,s-10,s-10}, 0xFFFFFF, 3);
            gfx_fill((struct gfx_rect){x+5,y+5,s-10,8}, 0xFF3B30);
            for (int r=0;r<2;r++) for (int c=0;c<4;c++)
                gfx_fill((struct gfx_rect){x+8+c*(s-16)/4, y+16+r*8, 4, 4}, 0xC7C7CC);
            break;
        }
        case MA_CL_MONITOR: { /* 深色屏 + 绿色波形 */
            gfx_roundrect((struct gfx_rect){x+4,y+7,s-8,s-18}, 0x1C1C1E, 3);
            int cy=y+s/2-2;
            for (int i=0;i<s-16;i+=4) gfx_fill((struct gfx_rect){x+8+i, cy + ((i/4)%2?3:-3), 3, 2}, 0x32D74B);
            gfx_fill((struct gfx_rect){x+s/2-6,y+s-9,12,3}, 0xC7C7CC);
            break;
        }
        case MA_CL_DEMO: {    /* 紫底三色圆 */
            gfx_filled_circle(x+s/3, y+s/3, s/6, 0xFF9F0A);
            gfx_filled_circle(x+s*2/3, y+s/3, s/6, 0x32D74B);
            gfx_filled_circle(x+s/2, y+s*2/3, s/6, 0xFF375F);
            break;
        }
        case MA_CL_HELP: {    /* 蓝圆白问号 */
            gfx_filled_circle(x+s/2, y+s/2, s/3, 0xFFFFFF);
            gfx_text(x+s/2-5, y+s/2-8, "?", 0x007AFF, 0xFFFFFFFF);
            break;
        }
        case MA_CL_INFO: {    /* 青底 i */
            gfx_filled_circle(x+s/2, y+s/2, s/3, 0xFFFFFF);
            gfx_text(x+s/2-3, y+s/2-8, "i", 0x007AFF, 0xFFFFFFFF);
            break;
        }
        case MA_CL_ABOUT: {   /* 蓝底白 L */
            gfx_text(x+s/2-6, y+s/2-8, "L", 0xFFFFFF, 0xFFFFFFFF);
            break;
        }
        case MA_CL_EDIT: {    /* 白纸横线 + 黄页眉 */
            gfx_fill((struct gfx_rect){x+5,y+5,s-10,s-10}, 0xFFFFFF);
            gfx_fill((struct gfx_rect){x+5,y+5,s-10,6}, 0xFFCC00);
            for (int i=0;i<3;i++) gfx_fill((struct gfx_rect){x+8,y+16+i*6,s-16,1}, 0xB0B0B5);
            break;
        }
        case MA_CL_OFFICE: {  /* 71.0：蓝底白字 W（Writer 首字母） */
            gfx_roundrect((struct gfx_rect){x+4,y+4,s-8,s-8}, 0x0A84FF, 5);
            gfx_text(x+s/2-4, y+s/2-8, "W", 0xFFFFFF, 0xFFFFFFFF);
            break;
        }
        default: gfx_filled_circle(x+s/2,y+s/2,s/4,C_WHITE); break;
    }
}

/* ---- Finder：直接映射真实文件系统 ----
 * 侧边栏 8 项 = 8 个真实路径；目录内容每次进入都重新 fs_list（或走 VFS 伪文件
 * 系统的 listdir）。双击目录进入、双击文件用 cat 在终端里打开。
 * 这里没有任何静态条目表 —— 看到的就是文件系统里真有的。 */
static const char *const FSIDE_NAME[8] = {
    "根目录","用户目录","系统配置","程序","临时文件","设备","进程","软件"
};
static const char *const FSIDE_PATH[8] = {
    "/","/home","/etc","/bin","/tmp","/dev","/proc","/usr"
};

#define FENT_MAX 24
struct fent { char name[48]; int ino; int isdir; int size; };
static struct fent g_fents[FENT_MAX];
static int g_fent_n;


static void f_push(const char *name, int ino, int isdir, int size)
{
    if (g_fent_n >= FENT_MAX) return;
    if (zeq(name, ".") || zeq(name, "..")) return;
    struct fent *e = &g_fents[g_fent_n];
    int q = 0;
    while (name[q] && q < (int)sizeof e->name - 1) { e->name[q] = name[q]; q++; }
    e->name[q] = 0;
    e->ino = ino; e->isdir = isdir; e->size = size;
    g_fent_n++;
}
static void f_fs_cb(const struct dirent *de, int ino, void *arg)
{
    (void)arg;
    if (!de->inum) return;
    f_push(de->name, ino, fs_isdir(ino) > 0, fs_filesize(ino));
}
static void f_vfs_cb(const char *name, u16 type, u32 size, void *arg)
{
    (void)arg;
    f_push(name, -1, type == FS_T_DIR, (int)size);
}

/* 载入目录：先真实 loongfs，失败再试 VFS 挂载点（/dev、/proc）。返回条目数，-1 失败 */
static int finder_load(const char *path)
{
    g_fent_n = 0; g_finder_file = -1; g_finder_scroll = 0;
    { int q = 0; while (path[q] && q < (int)sizeof g_fpath - 1) { g_fpath[q] = path[q]; q++; } g_fpath[q] = 0; }
    int ino = fs_lookup(path);
    if (ino >= 0) {
        if (fs_isdir(ino) <= 0) return -1;
        fs_list(ino, f_fs_cb, 0);
        return g_fent_n;
    }
    {
        struct vfsmount *m; char rel[48];
        if (!vfs_resolve(path, &m, rel, (u32)sizeof rel)) return -1;
        if (!m->ops || !m->ops->lookup) return -1;
        void *vh = 0;
        if (m->ops->lookup(rel, &vh) != 0) return -1;
        if (m->ops->listdir) m->ops->listdir(vh, f_vfs_cb, 0);
    }
    return g_fent_n;
}

/* 进入目录并压入历史（同路径不重复压） */
static int finder_enter(const char *path)
{
    if (finder_load(path) < 0) return -1;
    if (g_fhist_i >= 0 && g_fhist_i < g_fhist_n && zeq(g_fhist[g_fhist_i], g_fpath))
        return 0;
    if (g_fhist_i < g_fhist_n - 1) g_fhist_n = g_fhist_i + 1;
    if (g_fhist_n < 10) {
        int q = 0;
        while (g_fpath[q] && q < 63) { g_fhist[g_fhist_n][q] = g_fpath[q]; q++; }
        g_fhist[g_fhist_n][q] = 0;
        g_fhist_n++; g_fhist_i = g_fhist_n - 1;
    }
    return 0;
}

/* 双击文件：.txt/.md/.log/.csv 默认交给星办公（Writer/Sheet）打开；
   其他文件仍在真终端里 cat 它（命令走 shell_dispatch_line，不是假输出） */
static void finder_open_file(const char *name)
{
    char fp[128];
    if (path_join(fp, (int)sizeof fp, g_fpath, name) < 0) return;
    if (office_is_office_file(fp) && office_open_path(fp) == 0) {
        mac_dispatch(&g_ms, ME_LAUNCH, MA_CL_OFFICE, 0);
        gfx_damage(full());
        return;
    }
    char cmd[160]; int q = 0;
    const char *pre = "cat ";
    for (int k = 0; pre[k] && q < 150; k++) cmd[q++] = pre[k];
    for (int k = 0; fp[k] && q < 158; k++) cmd[q++] = fp[k];
    cmd[q] = 0;
    mac_dispatch(&g_ms, ME_DOCKCLICK, MA_TERMINAL, 0);
    gfxterm_exec(cmd);
}

/* 文档图标：白纸 + 折角 + 文字线 */
static void doc_icon(int x, int y, u32 col)
{
    gfx_roundrect((struct gfx_rect){x, y, 40, 48}, 0xFFFFFF, 4);
    gfx_rect_draw((struct gfx_rect){x, y, 40, 48}, 0xD0D0D6, 1);
    gfx_fill((struct gfx_rect){x + 28, y, 12, 12}, col);
    for (int i = 0; i < 4; i++)
        gfx_fill((struct gfx_rect){x + 6, y + 18 + i * 7, 26 - ((i & 1) ? 9 : 0), 2}, 0xB0B0B8);
}

/* 每行列数：由工具栏四格控制，受窗口宽度约束（每格至少 74px） */
static int finder_maxcol(struct gfx_rect c) {
    int maxp=(c.w-FINDER_SW-30)/74;
    if(maxp<3) maxp=3;
    if(maxp>6) maxp=6;
    return maxp;
}
static int finder_perrow(struct gfx_rect c) {
    int p = 3 + g_finder_density;
    int maxp = finder_maxcol(c);
    if (p > maxp) p = maxp;
    if (p < 3) p = 3;
    return p;
}
static int finder_cw(struct gfx_rect c) {
    int p = finder_perrow(c);
    int cw = (c.w - FINDER_SW - 30) / p;
    if (cw < 70) cw = 70;
    if (cw > 104) cw = 104;
    return cw;
}
/* 文件单元格（图标 58x44 + 下方文字），绘制与命中同源 */
/* UTF-8 按图形层同一套步进量宽（ASCII 8px / 其余 16px） */
static int u8_step(const char *s) {
    unsigned char c = (unsigned char)*s;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    return 4;
}
/* 按像素宽截断：超宽保留前缀 + ".."（点阵字库没有省略号字形）。
   图格只有 66px，「Safari 浏览器」会一路压到右边「备忘录」上，必须截。 */
static const char *fit_text(const char *src, int maxw, char *buf, int cap) {
    if (gfx_text_w(src) <= maxw) return src;
    int w = 0, i = 0;
    while (src[i]) {
        int st = u8_step(src + i);
        int cw = ((unsigned char)src[i] < 0x80) ? 8 : 16;
        if (w + cw + 16 > maxw) break;      /* 留 16px 给 ".." */
        if (i + st >= cap - 3) break;
        for (int k = 0; k < st; k++) buf[i + k] = src[i + k];
        i += st; w += cw;
    }
    buf[i++] = '.'; buf[i++] = '.'; buf[i] = 0;
    return buf;
}

static struct gfx_rect finder_cell(struct gfx_rect c, int i) {
    int perrow=finder_perrow(c);
    int col=i%perrow, row=i/perrow;
    int cw=finder_cw(c);
    return (struct gfx_rect){c.x+FINDER_SW+22+col*cw, c.y+58+row*92, cw-12, 76};
}
static struct gfx_rect finder_side_row(struct gfx_rect c, int i) {
    return (struct gfx_rect){c.x+6, c.y+31+i*24, FINDER_SW-12, 22};
}
/* 工具栏前进/后退圆钮 */
static struct gfx_rect finder_nav_rect(struct gfx_rect c, int back) {
    return (struct gfx_rect){c.x+FINDER_SW+(back?9:37), c.y+9, 22, 22};
}

/* 文件夹图标：圆角矩形 + 顶部标签 + 高光，比纯色块更像真 Finder */
static void folder_icon(int fx, int fy, u32 fc) {
    gfx_roundrect((struct gfx_rect){fx,fy,58,44}, fc, 5);
    gfx_roundrect((struct gfx_rect){fx,fy-6,26,9}, fc, 3);       /* 标签 */
    gfx_blend((struct gfx_rect){fx+3,fy+3,52,14}, C_WHITE, 22);  /* 顶部高光 */
    gfx_fill((struct gfx_rect){fx+3,fy+38,52,1}, 0x000000);      /* 底边阴影 */
}

/* Finder 内容：侧边栏（可选中）+ 工具栏（可前进后退）+ 文件网格（可选中）+ 状态栏 */
static void content_finder(struct gfx_rect c) {
    gfx_fill(c, C_CONTENT);

    /* --- 侧边栏：选中项深灰底、悬停项浅灰底（macOS 观感） --- */
    gfx_fill((struct gfx_rect){c.x,c.y,FINDER_SW,c.h}, C_SIDEBAR);
    gfx_text(c.x+16,c.y+10,"个人收藏",0x8E8E93,0xFFFFFFFF);
    for (int i=0;i<8;i++) {
        struct gfx_rect rr = finder_side_row(c,i);
        int hov = hit(rr, g_mx, g_my);
        if (zeq(g_fpath, FSIDE_PATH[i])) gfx_roundrect(rr,0xD2D2D8,5);
        else if (hov)      gfx_roundrect(rr,0xE2E2E7,5);
        u32 ic = (i==0)?0x007AFF:(i==7)?0x5AC8FA:(i&1)?0x4FA3F7:0xFF9F0A;
        gfx_roundrect((struct gfx_rect){rr.x+8,rr.y+5,12,12}, ic, 3);
        gfx_text(rr.x+26, rr.y+3, FSIDE_NAME[i], C_TEXT, 0xFFFFFFFF);
    }
    gfx_fill((struct gfx_rect){c.x+FINDER_SW,c.y,1,c.h}, 0xC8C8CD);

    /* --- 工具栏：前进/后退按可用状态灰化 + 当前目录名 + 视图切换 --- */
    gfx_fill((struct gfx_rect){c.x+FINDER_SW,c.y,c.w-FINDER_SW,40}, 0xF5F5F7);
    int can_back = (g_fhist_i > 0);
    int can_fwd  = (g_fhist_i < g_fhist_n-1);
    struct gfx_rect nb = finder_nav_rect(c,1), nf = finder_nav_rect(c,0);
    gfx_filled_circle(nb.x+11,nb.y+11,11, can_back?0xE2E2E6:0xEEEEF0);
    gfx_filled_circle(nf.x+11,nf.y+11,11, can_fwd ?0xE2E2E6:0xEEEEF0);
    gfx_text(nb.x+6,nb.y+3,"<", can_back?0x3a3a3c:0xB8B8BC, 0xFFFFFFFF);
    gfx_text(nf.x+7,nf.y+3,">", can_fwd ?0x3a3a3c:0xB8B8BC, 0xFFFFFFFF);
    {
        char pb[40];
        const char *nm = fit_text(g_fpath, 140, pb, (int)sizeof pb);
        gfx_text(c.x+FINDER_SW+72,c.y+12,nm,C_TEXT,0xFFFFFFFF);
    }
    {
        int maxp = finder_maxcol(c);
        for(int v=0;v<4;v++){
            int on = (v == g_finder_density && 3+v <= maxp);
            int en = (3+v <= maxp);
            gfx_roundrect((struct gfx_rect){c.x+c.w-96+v*20,c.y+13,15,14},
                          on?C_ACCENT:(en?0xE4E4E8:0xF0F0F3), 3);
        }
    }
    gfx_line(c.x+FINDER_SW,c.y+40,c.x+c.w,c.y+40,0xC8C8CD);

    /* --- 文件网格：选中蓝底 + 悬停浅底；「应用程序」画 App 图标而非文件夹 --- */
    int n = g_fent_n;
    for (int i=0;i<n;i++) {
        struct gfx_rect cell = finder_cell(c,i);
        cell.y -= g_finder_scroll * 92;
        if (cell.y + cell.h <= c.y + 40) continue;            /* 滚出工具栏上方 */
        if (cell.y + cell.h > c.y + c.h - 24) break;          /* 不画到状态栏外 */
        int sel = (i==g_finder_file);
        int hov = hit(cell, g_mx, g_my);
        if (sel)       gfx_roundrect((struct gfx_rect){cell.x-5,cell.y-4,cell.w+8,cell.h+4},0xCBE3FF,7);
        else if (hov)  gfx_roundrect((struct gfx_rect){cell.x-5,cell.y-4,cell.w+8,cell.h+4},0xF0F0F4,7);
        if (g_fents[i].isdir) {
            u32 fc = (i&1)?0x4FA3F7:0x6FC2F0;
            folder_icon(cell.x+2, cell.y+8, fc);
        } else {
            doc_icon(cell.x+2, cell.y+6, (i&1)?0x8E8E93:0x4FA3F7);
        }
        {
            char nb[40];
            const char *nm = fit_text(g_fents[i].name, cell.w, nb, (int)sizeof nb);
            int nw = gfx_text_w(nm);
            gfx_text(cell.x + (cell.w - nw) / 2, cell.y + 56, nm, C_TEXT2, 0xFFFFFFFF);
        }
    }

    /* --- 底部状态栏：项数随目录变化 --- */
    gfx_fill((struct gfx_rect){c.x,c.y+c.h-22,c.w,22},0xF5F5F7);
    gfx_line(c.x,c.y+c.h-22,c.x+c.w,c.y+c.h-22,0xC8C8CD);
    /* 「N 个项目」：中文直接拼字节，避免依赖 printf */
    {
        char t[24]; int q=0;
        if (n >= 10) t[q++] = (char)('0' + (n/10)%10);
        t[q++] = (char)('0' + n%10);
        t[q++] = ' ';
        const char *cn = "个项目";
        for (int k=0; cn[k]; k++) t[q++] = cn[k];
        t[q] = 0;
        gfx_text(c.x+14,c.y+c.h-18,t,0x8E8E93,0xFFFFFFFF);
    }
    gfx_text(c.x+c.w-78,c.y+c.h-18,"列表视图",0x8E8E93,0xFFFFFFFF);
}

static void scpy(char *d, const char *s, int cap);

/* ---- 地址栏文本编辑：全选、光标移动、插入/退格、水平滚动 ---- */
static int safari_url_len(void)
{
    int n = 0;
    while (n < BR_URL_MAX - 1 && g_safari_url[n]) n++;
    return n;
}

/* 从字节下标 pos 起向前/向后跨过一个 UTF-8 码点（地址栏只按码点移动光标） */
static int safari_prev_cp(int pos)
{
    if (pos <= 0) return 0;
    pos--;
    while (pos > 0 && ((unsigned char)g_safari_url[pos] & 0xC0) == 0x80) pos--;
    return pos;
}
static int safari_next_cp(int pos)
{
    int n = safari_url_len();
    if (pos >= n) return n;
    pos++;
    while (pos < n && ((unsigned char)g_safari_url[pos] & 0xC0) == 0x80) pos++;
    return pos;
}

/* 进入地址栏编辑：保留当前地址并默认全选（直接打字即替换，也可方向键改中间） */
static void safari_edit_begin(void)
{
    scpy(g_safari_url, g_safari_path, (int)sizeof g_safari_url);
    g_safari_edit = 1;
    g_text_focus = 1;
    g_safari_caret = safari_url_len();
    g_safari_sel = 1;
    g_safari_scroll = 0;
}

static void safari_edit_end(void)
{
    g_safari_edit = 0;
    g_text_focus = 0;
    g_safari_sel = 0;
    g_safari_scroll = 0;
}

/* 取消/退出编辑时把编辑缓冲恢复成当前真实地址，避免残留半截输入 */
static void safari_edit_cancel(void)
{
    scpy(g_safari_url, g_safari_path, (int)sizeof g_safari_url);
    safari_edit_end();
}

/* 失去文本焦点：地址栏编辑则取消并恢复真实地址；其他文本框只清焦点。
   点菜单栏/Dock/标题栏/桌面/别的 App 时统一调用，避免按键继续送进隐藏输入框。 */
static void mac_text_blur(void)
{
    if (g_text_focus == 1) {
        safari_edit_cancel();
    } else {
        g_text_focus = 0;
        g_safari_edit = 0;
        g_safari_sel = 0;
        g_safari_scroll = 0;
    }
}

static void safari_sel_drop(void)
{
    if (g_safari_sel) {
        g_safari_url[0] = 0;
        g_safari_caret = 0;
        g_safari_sel = 0;
    }
}

/* 在光标处插入字节串（可多字节 UTF-8），超出缓冲上限的尾部截断 */
static void safari_url_insert(const char *s, int n)
{
    if (!s || n <= 0) return;
    safari_sel_drop();
    int len = safari_url_len();
    int cap = BR_URL_MAX - 1;
    int room = cap - len;
    if (room <= 0) return;
    if (n > room) n = room;
    if (g_safari_caret < 0) g_safari_caret = 0;
    if (g_safari_caret > len) g_safari_caret = len;
    for (int i = len; i >= g_safari_caret; i--) g_safari_url[i + n] = g_safari_url[i];
    for (int i = 0; i < n; i++) g_safari_url[g_safari_caret + i] = s[i];
    g_safari_caret += n;
}

static void safari_url_backspace(void)
{
    if (g_safari_sel) { g_safari_url[0] = 0; g_safari_caret = 0; g_safari_sel = 0; return; }
    int len = safari_url_len();
    if (g_safari_caret <= 0) return;
    if (g_safari_caret > len) g_safari_caret = len;
    int from = safari_prev_cp(g_safari_caret);
    int cut = g_safari_caret - from;
    for (int i = g_safari_caret; i <= len; i++) g_safari_url[i - cut] = g_safari_url[i];
    g_safari_caret = from;
}

/* 前向删除（光标右侧一个字符；全选时整段清空） */
static void safari_url_delete(void)
{
    if (g_safari_sel) { g_safari_url[0] = 0; g_safari_caret = 0; g_safari_sel = 0; return; }
    int len = safari_url_len();
    if (g_safari_caret < 0) g_safari_caret = 0;
    if (g_safari_caret >= len) return;
    int to = safari_next_cp(g_safari_caret);
    int cut = to - g_safari_caret;
    for (int i = to; i <= len; i++) g_safari_url[i - cut] = g_safari_url[i];
}
static int safari_prev_word(int pos)
{
    int i = pos;
    if (i > safari_url_len()) i = safari_url_len();
    while (i > 0 && g_safari_url[i - 1] == ' ') i--;
    while (i > 0 && g_safari_url[i - 1] != ' ') i--;
    return i;
}
static int safari_next_word(int pos)
{
    int n = safari_url_len();
    int i = pos;
    if (i < 0) i = 0;
    while (i < n && g_safari_url[i] != ' ') i++;
    while (i < n && g_safari_url[i] == ' ') i++;
    return i;
}
/* Ctrl+W：删光标前一个词 */
static void safari_delete_word(void)
{
    if (g_safari_sel) { g_safari_url[0] = 0; g_safari_caret = 0; g_safari_sel = 0; return; }
    if (g_safari_caret > safari_url_len()) g_safari_caret = safari_url_len();
    int from = safari_prev_word(g_safari_caret);
    if (from >= g_safari_caret) return;
    int cut = g_safari_caret - from;
    int len = safari_url_len();
    for (int i = g_safari_caret; i <= len; i++) g_safari_url[i - cut] = g_safari_url[i];
    g_safari_caret = from;
}

/* 光标处可插入字符过滤：可打印 ASCII 与 UTF-8 非 ASCII，其余控制字节丢弃 */
static int safari_url_char_ok(unsigned char c)
{
    return (c >= 32 && c < 127) || c >= 0x80;
}

static void safari_history_push(const char *path) {
    if (g_safari_hist_n > 0 && zeq(g_safari_hist[g_safari_hist_i], path)) return;
    if (g_safari_hist_i < g_safari_hist_n - 1) g_safari_hist_n = g_safari_hist_i + 1;
    if (g_safari_hist_n >= 8) {                       /* 满了整体前移一格 */
        for (int i = 1; i < 8; i++)
            for (int k = 0; k < BR_URL_MAX; k++) g_safari_hist[i-1][k] = g_safari_hist[i][k];
        g_safari_hist_n = 7;
    }
    int q = 0; while (path[q] && q < BR_URL_MAX - 1) { g_safari_hist[g_safari_hist_n][q] = path[q]; q++; }
    g_safari_hist[g_safari_hist_n][q] = 0;
    g_safari_hist_i = g_safari_hist_n++;
}

/* Safari = 真实浏览器（HTTP/HTML + 本地文件/目录）。
 * 地址栏接受 /path、file://、http(s)://host[:port]/path 或裸域名；
 * 内核层（browser.c）负责取内容与排版，这里只维护历史与地址栏外壳。 */
static void safari_open(const char *path) {
    g_safari_err = 0;
    g_safari_dlpanel = 0;
    g_safari_hover[0] = 0;
    (void)browser_open(path);
    scpy(g_safari_path, g_browser_url, (int)sizeof g_safari_path);
    g_safari_err = g_browser_err;          /* 非零=打不开（兼容旧测试判据） */
}

/* 下载一个 URL 到 /home/downloads 并推通知（工具栏按钮、Ctrl+S、点击下载链接共用） */
static void safari_download(const char *url) {
    int r = browser_download(url);
    if (r >= 0) {
        char msg[NOTICE_TEXT];
        int n = 0;
        const char *p1 = "已下载 ";
        while (*p1 && n < NOTICE_TEXT - 4) msg[n++] = *p1++;
        const char *bn = g_browser_dl_path;
        for (const char *q = g_browser_dl_path; *q; q++) if (*q == '/') bn = q + 1;
        while (*bn && n < NOTICE_TEXT - 14) msg[n++] = *bn++;
        msg[n++] = ' '; msg[n++] = '(';
        char d[16]; int dn = 0, v = r;
        if (v == 0) d[dn++] = '0';
        while (v > 0 && dn < 15) { d[dn++] = (char)('0' + v % 10); v /= 10; }
        for (int i = dn - 1; i >= 0; i--) msg[n++] = d[i];
        msg[n++] = ' '; msg[n++] = 'B'; msg[n++] = ')'; msg[n] = 0;
        notice_push(msg, 1);
    } else {
        notice_push("下载失败：检查网络或磁盘空间", 0);
    }
    gfx_damage(full());
}

static void safari_dl_put_size(char *out, int cap, int v)
{
    char d[16];
    int dn = 0, n = 0;
    if (v < 0) v = 0;
    if (v == 0) d[dn++] = '0';
    while (v > 0 && dn < 15) { d[dn++] = (char)('0' + v % 10); v /= 10; }
    for (int i = dn - 1; i >= 0 && n < cap - 3; i--) out[n++] = d[i];
    if (n < cap - 1) out[n++] = ' ';
    if (n < cap - 1) out[n++] = 'B';
    out[n] = 0;
}

/* 下载面板：窗口右上角浮层，列出 /home/downloads 真实文件，点条目用 Safari 打开 */
static void safari_dl_draw(struct gfx_rect c)
{
    struct gfx_rect p = {c.x + c.w - 274, c.y + 60, 262, 190};
    gfx_fill((struct gfx_rect){p.x + 2, p.y + 3, p.w, p.h}, 0xD0D0D4);
    gfx_fill(p, 0xFBFBFC);
    gfx_rect_draw(p, 0xC4C4CA, 1);
    gfx_fill((struct gfx_rect){p.x, p.y, p.w, 24}, 0xEFEFF2);
    gfx_text(p.x + 10, p.y + 4, "下载", 0x1d1d1f, 0xFFFFFFFF);
    gfx_text(p.x + 46, p.y + 4, BR_DL_DIR, 0x8E8E93, 0xFFFFFFFF);
    struct br_dl_item items[BR_DL_FILES];
    int n = browser_downloads_list(items, BR_DL_FILES);
    if (n <= 0) {
        gfx_text(p.x + 10, p.y + 38, "暂无下载", 0x8E8E93, 0xFFFFFFFF);
        gfx_text(p.x + 10, p.y + 64, "点工具栏下载当前页", 0x8E8E93, 0xFFFFFFFF);
    } else {
        int max = n < 6 ? n : 6;
        for (int i = 0; i < max; i++) {
            struct gfx_rect row = {p.x + 2, p.y + 26 + i * 24, p.w - 4, 24};
            if (hit(row, g_mx, g_my)) gfx_fill(row, 0xE8F1FF);
            char nb[40];
            const char *nm = fit_text(items[i].name, 152, nb, (int)sizeof nb);
            gfx_text(p.x + 10, p.y + 30 + i * 24, nm, 0x1d1d1f, 0xFFFFFFFF);
            char sb[20];
            safari_dl_put_size(sb, (int)sizeof sb, items[i].size);
            gfx_text(p.x + p.w - 10 - gfx_text_w(sb), p.y + 30 + i * 24, sb, 0x8E8E93, 0xFFFFFFFF);
        }
        if (n > 6)
            gfx_text(p.x + 10, p.y + 34 + 6 * 24, "...", 0x8E8E93, 0xFFFFFFFF);
    }
    gfx_text(p.x + 10, p.y + p.h - 18, "点击打开 · Esc 关闭", 0x8E8E93, 0xFFFFFFFF);
}

/* 打开并把 URL 压进历史（地址栏回车、点链接、点提示卡片都走这里） */
static void safari_go(const char *path) {
    safari_open(path);
    scpy(g_safari_url, g_safari_path, (int)sizeof g_safari_url);
    safari_history_push(g_safari_path);
}

/* 提示卡片：真实路径，点了真去打开 */
static const char *const SP_HINT[5] = {
    "/home/readme.txt", "/etc/hostname", "/etc/passwd", "/proc/version", "/proc/cpuinfo"
};

static void content_safari(struct gfx_rect c) {
    gfx_fill(c, 0xFFFFFF);

    /* --- 标签栏 --- */
    gfx_fill((struct gfx_rect){c.x,c.y,c.w,26}, 0xE8E8EB);
    gfx_roundrect((struct gfx_rect){c.x+8,c.y+3,150,21}, 0xF7F7F8, 5);
    {
        char tb[30];
        const char *nm = fit_text(g_browser_title[0] ? g_browser_title : g_safari_path, 120, tb, (int)sizeof tb);
        gfx_text(c.x+16,c.y+7, nm, C_TEXT, 0xFFFFFFFF);
    }
    gfx_text(c.x+c.w-70,c.y+7,"下载", g_safari_dlpanel ? C_ACCENT : 0x6e6e73,0xFFFFFFFF);
    gfx_text(c.x+c.w-30,c.y+7,"+",0x6e6e73,0xFFFFFFFF);

    /* --- 地址栏：内容就是真实路径 / URL --- */
    gfx_fill((struct gfx_rect){c.x,c.y+26,c.w,32}, 0xF5F5F7);
    gfx_text(c.x+12,c.y+35,"<", g_safari_hist_i > 0 ? 0x3a3a3c : 0xB0B0B5,0xFFFFFFFF);
    gfx_text(c.x+26,c.y+35,">", g_safari_hist_i < g_safari_hist_n-1 ? 0x3a3a3c : 0xB0B0B5,0xFFFFFFFF);
    struct gfx_rect ur = {c.x+48,c.y+31,c.w-130,22};
    gfx_roundrect(ur, 0xFFFFFF, 11);
    if (g_safari_edit) {
        gfx_rect_draw(ur, C_ACCENT, 2);
        struct gfx_rect in = {ur.x+6, ur.y+1, ur.w-12, ur.h-2};
        int len = safari_url_len();
        int caret = g_safari_caret;
        if (caret < 0) caret = 0;
        if (caret > len) caret = len;
        int inner_w = ur.w - 20;
        if (inner_w < 8) inner_w = 8;
        char pre[BR_URL_MAX];
        for (int i = 0; i < caret; i++) pre[i] = g_safari_url[i];
        pre[caret] = 0;
        int caret_px = gfx_text_w(pre);
        int total_w = gfx_text_w(g_safari_url);
        int max_scroll = total_w > inner_w ? total_w - inner_w : 0;
        if (g_safari_sel) {
            g_safari_scroll = 0;              /* 全选：从头显示整段选区 */
        } else {
            if (caret_px - g_safari_scroll > inner_w) g_safari_scroll = caret_px - inner_w;
            if (caret_px - g_safari_scroll < 0)        g_safari_scroll = caret_px;
            if (g_safari_scroll < 0) g_safari_scroll = 0;
            if (g_safari_scroll > max_scroll) g_safari_scroll = max_scroll;
        }
        gfx_clip_push(in);
        int tx = ur.x + 10 - g_safari_scroll;
        if (len == 0) {
            gfx_text(ur.x + 18, ur.y + 3, "输入路径或 http(s)://地址", 0xB0B0B5, 0xFFFFFFFF);
        } else if (g_safari_sel) {
            gfx_fill((struct gfx_rect){tx, ur.y + 3, total_w, 16}, C_ACCENT);
            gfx_text(tx, ur.y + 3, g_safari_url, 0xFFFFFF, 0xFFFFFFFF);
        } else {
            gfx_text(tx, ur.y + 3, g_safari_url, C_TEXT, 0xFFFFFFFF);
        }
        if (!g_safari_sel || len == 0)
            gfx_fill((struct gfx_rect){tx + caret_px, ur.y + 4, 1, 14}, C_ACCENT);
        gfx_clip_pop();
    } else {
        gfx_fill((struct gfx_rect){ur.x+8,ur.y+6,9,10}, 0x8E8E93);      /* 文件图标 */
        char fb[BR_URL_MAX + 4];
        const char *shown = fit_text(g_safari_path, ur.w - 34, fb, (int)sizeof fb);
        gfx_text(ur.x+22, ur.y+3, shown, C_TEXT2, 0xFFFFFFFF);
    }
    /* 下载当前页圆钮（箭头 + 托盘） */
    {
        int dx=c.x+c.w-64, dy=c.y+42;
        gfx_filled_circle(dx,dy,8,0xE2E2E6);
        gfx_fill((struct gfx_rect){dx-1,dy-6,3,6},0x1d1d1f);
        gfx_fill((struct gfx_rect){dx-3,dy-1,7,1},0x1d1d1f);
        gfx_fill((struct gfx_rect){dx-2,dy,5,1},0x1d1d1f);
        gfx_fill((struct gfx_rect){dx-1,dy+1,3,1},0x1d1d1f);
        gfx_fill((struct gfx_rect){dx,dy+2,1,1},0x1d1d1f);
        gfx_fill((struct gfx_rect){dx-5,dy+5,11,1},0x504f55);
        gfx_fill((struct gfx_rect){dx-5,dy+4,1,2},0x504f55);
        gfx_fill((struct gfx_rect){dx+5,dy+4,1,2},0x504f55);
    }
    /* 刷新圆钮：重新读文件 / 重新请求当前页（真实 IO） */
    {
        int rx=c.x+c.w-34, ry=c.y+42;
        gfx_filled_circle(rx,ry,8,0xE2E2E6);
        gfx_filled_circle(rx,ry,5,0x6E6E73);
        gfx_filled_circle(rx,ry,3,0xE2E2E6);
        for (int k=0;k<4;k++) gfx_fill((struct gfx_rect){rx+2+k,ry-10+k,5-k,1},0x6E6E73);
    }
    gfx_line(c.x,c.y+58,c.x+c.w,c.y+58,0xD8D8DC);

    /* --- 正文 --- */
    if (g_safari_err) {
        const char *msg = (g_browser_err==1) ? "文件不存在" :
                          (g_browser_err==2) ? "读取失败（文件系统返回错误）" :
                          (g_browser_err==3) ? "网络连接失败 / 超时（先 net dhcp）" :
                          (g_browser_err==4) ? "不支持的地址（仅 http/https 与本地路径）" :
                          (g_browser_err==5) ? "页面超过 64KB 上限" :
                          (g_browser_err==6) ? "服务器返回 HTTP 错误（非 2xx）" :
                          (g_browser_err==7) ? "HTTPS 证书验证失败 / TLS 握手失败" :
                                               "路径不存在";
        gfx_text(c.x+40,c.y+76,"打不开：",0x1d1d1f,0xFFFFFFFF);
        gfx_text(c.x+40,c.y+100,g_safari_path,C_ACCENT,0xFFFFFFFF);
        gfx_text(c.x+40,c.y+126,msg,0x3a3a3c,0xFFFFFFFF);
        gfx_text(c.x+40,c.y+158,"可用的真实文件：",0x6e6e73,0xFFFFFFFF);
        for (int i=0;i<5;i++) {
            int yy=c.y+182+i*22;
            int hov = hit((struct gfx_rect){c.x+36,yy-2,c.w-80,20}, g_mx, g_my);
            gfx_text(c.x+40,yy,SP_HINT[i], hov?C_ACCENT:0x3a3a3c, 0xFFFFFFFF);
        }
    } else {
        gfx_text(c.x+40,c.y+72,g_browser_title[0] ? g_browser_title : g_safari_path,C_ACCENT,0xFFFFFFFF);
        char meta[48];
        int n=0; const char *m="utf-8  ";
        while (m[n]) { meta[n]=m[n]; n++; }
        {
            char d[16]; int dn=0, v=g_safari_len;
            if (v==0) d[dn++]='0';
            while (v>0 && dn<15) { d[dn++]=(char)('0'+v%10); v/=10; }
            for (int i=dn-1;i>=0;i--) meta[n++]=d[i];
            meta[n++]=' '; meta[n++]='B'; meta[n++]=' '; meta[n++]='(';
            meta[n++]='B'; meta[n++]='y'; meta[n++]='t'; meta[n++]='e'; meta[n++]='s'; meta[n++]=')';
        }
        meta[n]=0;
        gfx_text(c.x+40+c.w-80- gfx_text_w(meta),c.y+72,meta,0x8E8E93,0xFFFFFFFF);
        gfx_fill((struct gfx_rect){c.x+40,c.y+92,c.w-80,1},0xE3E3E7);
        browser_content_draw(c);
    }

    /* --- 悬停链接状态条：显示目标 URL（下载链接加前缀） --- */
    if (!g_safari_dlpanel && g_safari_hover[0]) {
        gfx_fill((struct gfx_rect){c.x,c.y+c.h-20,c.w,20},0xF0F0F3);
        gfx_line(c.x,c.y+c.h-20,c.x+c.w,c.y+c.h-20,0xD8D8DC);
        char hb[220];
        int hn = 0;
        const char *pre = browser_link_is_download(g_safari_hover) ? "下载: " : "链接: ";
        for (const char *q = pre; *q && hn < 200; q++) hb[hn++] = *q;
        for (const char *q = g_safari_hover; *q && hn < 216; q++) hb[hn++] = *q;
        hb[hn] = 0;
        char fb[220];
        const char *shown = fit_text(hb, c.w - 24, fb, (int)sizeof fb);
        gfx_text(c.x+10, c.y+c.h-18, shown, 0x3a3a3c, 0xFFFFFFFF);
    }

    if (g_safari_dlpanel) safari_dl_draw(c);
}

/* 系统设置内容：左侧列表 + 右侧分组 */
/* 设置 = 真实系统信息页：正文全部来自 /proc（VFS 现读现填），
 * 「墙纸」一页是真的切换（g_wall_idx 改变后整屏重绘）。不再有假开关。 */
static char g_info[1024];
static int  g_info_n = -1;

static int info_load(const char *path) {
    int n = vfs_read_path(path, (u8 *)g_info, (u32)sizeof g_info - 1);
    if (n < 0) { g_info[0] = 0; g_info_n = -1; return -1; }
    g_info[n] = 0; g_info_n = n;
    return n;
}

static const char *const SET_ROWS[5] = {"系统信息","挂载表","内存","墙纸","显示器"};
static const char *const SET_PATH[3] = {"/proc/version","/proc/mounts","/proc/meminfo"};

/* 把 "WxH" 写进 buf（不依赖 snprintf） */
static void set_wh_str(char *b, int w, int h)
{
    char t[12]; int m = 0, n = 0;
    if (w <= 0) t[m++] = '0'; else { while (w) { t[m++] = (char)('0' + w % 10); w /= 10; } }
    while (m) b[n++] = t[--m];
    b[n++] = 'x';
    m = 0;
    if (h <= 0) t[m++] = '0'; else { while (h) { t[m++] = (char)('0' + h % 10); h /= 10; } }
    while (m) b[n++] = t[--m];
    b[n] = 0;
}

/* 点选预设分辨率：fb_res_set 重配 ramfb + 更新 gfx 尺寸 + 清屏，随后把窗口夹回
   新屏幕内并整屏重绘。失败时（virtio-gpu / 非 ramfb）只提示，不改任何状态。 */
static void mac_resize_apply(int w, int h)
{
    int r = fb_res_set((u32)w, (u32)h);
    if (r != 0) {
        notice_push(r == -3 ? "当前显示后端不支持运行时切换（需重启加 -fw_cfg）"
                            : "分辨率切换失败", 0);
        gfx_damage(full());
        return;
    }
    mac_set_screen(&g_ms, gfx_width(), gfx_height());
    int sw = gfx_width(), sh = gfx_height();
    for (int i = 0; i < MAC_NWIN; i++) {
        struct mac_win *mn = &g_ms.wins[i];
        if (!mn->used || mn->state == MW_FULL) continue;
        int maxw = sw - 16, maxh = sh - MBAR_H - 8;
        if (maxw < 120) maxw = 120;
        if (maxh < 80) maxh = 80;
        if (mn->b.w > maxw) mn->b.w = (short)maxw;
        if (mn->b.h > maxh) mn->b.h = (short)maxh;
        if (mn->b.x < 0) mn->b.x = 0;
        if (mn->b.x + mn->b.w > sw) mn->b.x = (short)(sw - mn->b.w);
        if (mn->b.y < MBAR_H) mn->b.y = MBAR_H;
        if (mn->b.y + mn->b.h > sh) mn->b.y = (short)(sh - mn->b.h);
    }
    /* 动画基线同步为新几何，避免跨分辨率误触发打开/最小化动画 */
    for (int i = 0; i < MAC_NWIN; i++) {
        g_prev_used[i] = g_ms.wins[i].used;
        g_prev_state[i] = g_ms.wins[i].state;
        g_prev_b[i] = g_ms.wins[i].b;
    }
    g_mx = sw / 2; g_my = sh / 2;
    g_drag_win = -1; g_resize_win = -1; g_press_win = -1;
    g_press_title = 0; g_press_btn = -1;
    notice_push("分辨率已切换（本次运行有效）", 0);
    gfx_damage(full());
    damage_ui();
}

static void content_settings(struct gfx_rect c) {
    gfx_fill(c, 0xFFFFFF);
    int sw = 130;
    gfx_fill((struct gfx_rect){c.x,c.y,sw,c.h},0xF2F2F5);
    int ss = (g_settings_sel>=0 && g_settings_sel<5) ? g_settings_sel : 0;
    for (int i=0;i<5;i++) {
        int yy = c.y+18+i*30;
        if (i==ss) gfx_fill((struct gfx_rect){c.x,yy-5,sw,26},0xFF9F0A);
        gfx_fill((struct gfx_rect){c.x+10,yy,12,12},0x8E8E93);
        gfx_text(c.x+28,yy-2,SET_ROWS[i],(i==ss)?C_WHITE:C_TEXT,0xFFFFFFFF);
    }
    gfx_fill((struct gfx_rect){c.x+sw,c.y,1,c.h},0xE3E3E7);
    gfx_text(c.x+sw+26,c.y+18,SET_ROWS[ss],0x1d1d1f,0xFFFFFFFF);

    if (ss == 4) {
        /* 显示器：列出全部白名单预设，点击即时切换（仅 ramfb 路径可热切） */
        char cur[24]; set_wh_str(cur, gfx_width(), gfx_height());
        gfx_text(c.x+sw+26, c.y+40, "当前分辨率：", 0x3a3a3c, 0xFFFFFFFF);
        gfx_text(c.x+sw+26+gfx_text_w("当前分辨率："), c.y+40, cur, 0x007AFF, 0xFFFFFFFF);
        int n = fb_res_preset_count();
        for (int i = 0; i < n; i++) {
            u32 pw = 0, ph = 0;
            if (fb_res_preset_get(i, &pw, &ph) != 0) continue;
            int col = i % 2, row = i / 2;
            struct gfx_rect br = {c.x+sw+26+col*166, c.y+66+row*32, 154, 26};
            int active = (pw == (u32)gfx_width() && ph == (u32)gfx_height());
            int hov = hit(br, g_mx, g_my);
            gfx_fill(br, active ? 0xFF9F0A : (hov ? 0xE8F1FF : 0xF2F2F7));
            if (hov) gfx_rect_draw(br, 0x007AFF, 1);
            char lb[16]; set_wh_str(lb, (int)pw, (int)ph);
            gfx_text(br.x+12, br.y+5, lb, active ? C_WHITE : C_TEXT,
                     active ? 0xFF9F0A : (hov ? 0xE8F1FF : 0xF2F2F7));
        }
        int ty = c.y + 66 + ((n + 1) / 2) * 32 + 6;
        gfx_text(c.x+sw+26, ty, "点击即时切换（本次运行有效）", 0x8E8E93, 0xFFFFFFFF);
        gfx_text(c.x+sw+26, ty+18, "每次启动默认生效请在 QEMU 启动参数加：", 0x8E8E93, 0xFFFFFFFF);
        gfx_text(c.x+sw+26, ty+36, "-fw_cfg name=opt/loongos.res,string=WxH", 0x8E8E93, 0xFFFFFFFF);
        return;
    }

    if (ss == 3) {
        /* 墙纸：三套真实配色，点了就换 */
        for (int i=0;i<3;i++) {
            struct gfx_rect br = {c.x+sw+26+i*92, c.y+52, 76, 52};
            int hov = hit(br, g_mx, g_my);
            u32 top, bot;
            if (i==0) { top=0x1b3a6b; bot=0x0d1b33; }
            else if (i==1) { top=0x0e2340; bot=0x06101f; }
            else { top=0x2a1038; bot=0x140a1e; }
            gfx_vgrad(br, top, bot);
            if (g_wall_idx==i || hov) gfx_rect_draw(br, 0x007AFF, 2);
            char nb[8]; nb[0]=(char)('1'+i); nb[1]=0;
            gfx_text(br.x+6, br.y+4, nb, 0xFFFFFF, 0xFFFFFFFF);
        }
        gfx_text(c.x+sw+26,c.y+118,"当前：",C_TEXT2,0xFFFFFFFF);
        {
            char nb[4]; nb[0]=(char)('1'+ (g_wall_idx<0?0:(g_wall_idx>2?2:g_wall_idx))); nb[1]=0;
            gfx_text(c.x+sw+26+gfx_text_w("当前："),c.y+118,nb,C_TEXT2,0xFFFFFFFF);
        }
        gfx_text(c.x+sw+26,c.y+142,"切换后整屏按新配色重绘（壁纸绘制是幂等的）",0x8E8E93,0xFFFFFFFF);
        return;
    }

    /* 其它三页：直接显示 proc 文件的真实字节 */
    if (ss < 3) {
        if (info_load(SET_PATH[ss]) < 0) {
            gfx_text(c.x+sw+26,c.y+52,"读不到该 proc 文件",0xFF3B30,0xFFFFFFFF);
            return;
        }
        int maxb = (c.w - sw - 52) / 8; if (maxb < 10) maxb = 10; if (maxb > 80) maxb = 80;
        char ln[84]; int ci=0, row=0;
        int bottom = c.y + c.h - 14;
        for (int i=0;i<=g_info_n;i++) {
            char ch = (i<g_info_n)?g_info[i]:'\n';
            if (ch=='\r') continue;
            if (ch=='\n' || ci>=maxb || i==g_info_n) {
                ln[ci]=0;
                if (c.y+52+row*18 > bottom) break;
                gfx_text(c.x+sw+26, c.y+52+row*18, ln, 0x3a3a3c, 0xFFFFFFFF);
                row++; ci=0;
                if (i==g_info_n) break;
                continue;
            }
            if ((unsigned char)ch < 32) ch='.';
            ln[ci++]=ch;
        }
        /* 底部一行：真实路径与字节数，便于核对 */
        {
            char foot[80]; int n=0;
            const char *pth = SET_PATH[ss];
            while (pth[n] && n<50) { foot[n]=pth[n]; n++; }
            foot[n]=0;
            gfx_text(c.x+sw+26, c.y+c.h-16, foot, 0x8E8E93, 0xFFFFFFFF);
        }
    }
}

/* 备忘录 = 真实文本编辑器：左栏列 /home 下的真实文件，右侧读写文件本体，
 * 保存走 fs_setfile（真落盘）。没有预置便签。 */
/* fs_list 的回调签名在 fs.h 里是 void(*)(const struct dirent*, int, void*)，这里按真实签名实现 */
static void note_list_cb(const struct dirent *de, int inum, void *a) {
    (void)a;
    if (!de->inum || g_note_fn >= 8) return;
    if (fs_isdir(inum) > 0) return;                 /* 只要普通文件 */
    int q = 0;
    while (de->name[q] && q < 39) { g_note_files[g_note_fn][q] = de->name[q]; q++; }
    g_note_files[g_note_fn][q] = 0;
    g_note_fn++;
}

static int note_rescan(void) {
    g_note_fn = 0;
    int ino = fs_lookup("/home");
    if (ino < 0 || fs_isdir(ino) <= 0) return -1;
    fs_list(ino, note_list_cb, 0);
    return g_note_fn;
}

static int note_open(const char *path) {
    g_note_len = -1; g_note_sel = -1; g_note_trunc = 0; g_note_scroll = 0; g_note_cur = 0;
    scpy(g_note_path, path, (int)sizeof g_note_path);
    int ino = fs_lookup(path);
    if (ino < 0) { g_note_len = 0; g_note_buf[0] = 0; return 0; }   /* 新文件：先空着 */
    if (fs_isdir(ino) > 0) { g_note_len = 0; g_note_buf[0] = 0; return -1; }
    int n = fs_readfile(ino, (u8 *)g_note_buf, (u32)sizeof g_note_buf - 1);
    if (n < 0) { g_note_len = 0; g_note_buf[0] = 0; return -1; }
    g_note_buf[n] = 0; g_note_len = n; g_note_cur = n;
    /* 读满缓冲说明文件可能还有后续字节：标记截断，保存时拒绝覆盖原文件 */
    if (n == (int)sizeof g_note_buf - 1) g_note_trunc = 1;
    return 0;
}

static void note_save(void) {
    if (g_note_len < 0) return;
    if (g_note_trunc) {
        scpy(g_note_msg, "保存失败：文件超过 2KB 编辑缓冲", 39); g_note_msg_bad = 1;
        return;
    }
    int created = 0;
    int ino = fs_lookup(g_note_path);
    if (ino < 0) { ino = fs_createfile(g_note_path); if (ino >= 0) created = 1; }
    if (ino == FS_DENIED || ino < 0) { scpy(g_note_msg, "保存失败：无权限或目录不可写", 39); g_note_msg_bad = 1; return; }
    int w = fs_setfile(ino, (const u8 *)g_note_buf, (u32)g_note_len);
    if (w != 0) {
        if (created) (void)fs_unlink(g_note_path);   /* 不留空文件 */
        scpy(g_note_msg, "保存失败：写入被拒绝", 39); g_note_msg_bad = 1; return;
    }
    g_note_msg_bad = 0;
    /* "已保存 N 字节" */
    int n=0; const char *pre="已保存 ";
    while (pre[n] && n<30) { g_note_msg[n]=pre[n]; n++; }
    { char d[10]; int dn=0, v=g_note_len; if(!v) d[dn++]='0';
      while(v>0&&dn<9){ d[dn++]=(char)('0'+v%10); v/=10; }
      for(int i=dn-1;i>=0;i--) g_note_msg[n++]=d[i]; }
    g_note_msg[n++]=' '; g_note_msg[n++]='B'; g_note_msg[n]=0;
}

/* ---- 备忘录编辑：带插入点的多行文本（方向键/Home/End/Delete/Ctrl 行编辑）---- */
static int note_prev_cp(int pos)
{
    if (pos <= 0) return 0;
    pos--;
    while (pos > 0 && ((unsigned char)g_note_buf[pos] & 0xC0) == 0x80) pos--;
    return pos;
}
static int note_next_cp(int pos)
{
    if (pos >= g_note_len) return g_note_len;
    pos++;
    while (pos < g_note_len && ((unsigned char)g_note_buf[pos] & 0xC0) == 0x80) pos++;
    return pos;
}
static void note_insert(const char *s, int n)
{
    if (g_note_len < 0 || n <= 0) return;
    if (g_note_cur < 0) g_note_cur = 0;
    if (g_note_cur > g_note_len) g_note_cur = g_note_len;
    int cap = (int)sizeof(g_note_buf) - 1;
    if (g_note_len + n > cap) n = cap - g_note_len;
    if (n <= 0) return;
    for (int i = g_note_len; i >= g_note_cur; i--) g_note_buf[i + n] = g_note_buf[i];
    for (int i = 0; i < n; i++) g_note_buf[g_note_cur + i] = s[i];
    g_note_len += n; g_note_cur += n;
}
static void note_delete(int from, int to)
{
    if (g_note_len <= 0) return;
    if (from < 0) from = 0;
    if (to > g_note_len) to = g_note_len;
    if (to <= from) return;
    int n = to - from;
    for (int i = to; i <= g_note_len; i++) g_note_buf[i - n] = g_note_buf[i];
    g_note_len -= n;
    if (g_note_cur > to) g_note_cur -= n;
    else if (g_note_cur > from) g_note_cur = from;
}
static int note_line_start(int pos)
{
    if (pos > g_note_len) pos = g_note_len;
    if (pos < 0) pos = 0;
    while (pos > 0 && g_note_buf[pos - 1] != '\n') pos--;
    return pos;
}
static int note_line_end(int pos)
{
    if (pos > g_note_len) pos = g_note_len;
    if (pos < 0) pos = 0;
    while (pos < g_note_len && g_note_buf[pos] != '\n') pos++;
    return pos;
}
static void note_move_vert(int dir)
{
    int ls = note_line_start(g_note_cur);
    int col = g_note_cur - ls;
    if (dir < 0) {
        if (ls == 0) { g_note_cur = 0; return; }
        int pe = ls - 1;
        int pls = note_line_start(pe);
        int plen = pe - pls;
        if (col > plen) col = plen;
        g_note_cur = pls + col;
    } else {
        int le = note_line_end(g_note_cur);
        if (le >= g_note_len) { g_note_cur = g_note_len; return; }
        int nls = le + 1;
        int nle = note_line_end(nls);
        int nlen = nle - nls;
        if (col > nlen) col = nlen;
        g_note_cur = nls + col;
    }
}
/* 兼容单字符入口：按插入点编辑（UTF-8 按码点退格） */
static void note_key(char ch) {
    if (g_note_len < 0) return;
    unsigned char uc = (unsigned char)ch;
    if (ch == 8 || ch == 127) { note_delete(note_prev_cp(g_note_cur), g_note_cur); return; }
    if (ch == 13 || ch == 10) { char nl = '\n'; note_insert(&nl, 1); return; }
    if ((uc >= 32 && uc < 127) || uc >= 0x80) { char c2 = ch; note_insert(&c2, 1); }
}

static void content_notes(struct gfx_rect c) {
    gfx_fill(c,0xFFFFFF);
    gfx_fill((struct gfx_rect){c.x,c.y,132,c.h},0xF7F7F2);
    gfx_text(c.x+12,c.y+8,"文件",0x8E8E93,0xFFFFFFFF);
    if (g_note_fn <= 0) {
        gfx_text(c.x+12,c.y+30,"/home 下没有文件",0xB0B0B5,0xFFFFFFFF);
    }
    for (int i=0;i<g_note_fn;i++) {
        int yy=c.y+28+i*28;
        int hov = hit((struct gfx_rect){c.x+8,yy,116,24}, g_mx, g_my);
        gfx_roundrect((struct gfx_rect){c.x+8,yy,116,24},
                      (i==g_note_sel)?0xFFE08A:(hov?0xF2F2EC:0xEDEDE8),5);
        char b[40];
        const char *nm = fit_text(g_note_files[i], 100, b, (int)sizeof b);
        gfx_text(c.x+14,yy+4,nm,C_TEXT,0xFFFFFFFF);
    }
    gfx_fill((struct gfx_rect){c.x+132,c.y,1,c.h},0xD0D0D4);

    /* 右侧编辑器 */
    char tb[40];
    const char *nm = fit_text(g_note_path, 200, tb, (int)sizeof tb);
    gfx_text(c.x+150,c.y+10,nm,0x1d1d1f,0xFFFFFFFF);
    gfx_text(c.x+150,c.y+30,"纯文本 · 方向键可编辑 · 真写入文件",0x8E8E93,0xFFFFFFFF);
    /* 保存按钮 */
    {
        struct gfx_rect br = {c.x+c.w-84, c.y+8, 64, 22};
        int hov = hit(br, g_mx, g_my);
        gfx_roundrect(br, hov?0x0A84FF:0x007AFF, 6);
        gfx_text(br.x+14, br.y+4, "保存", C_WHITE, 0xFFFFFFFF);
    }
    gfx_fill((struct gfx_rect){c.x+150,c.y+56,c.w-166,1},0xE3E3E7);
    if (g_note_msg[0]) gfx_text(c.x+150,c.y+64,g_note_msg, g_note_msg_bad?0xFF3B30:0x34C759, 0xFFFFFFFF);

    int maxb = (c.w-180)/8; if (maxb<10) maxb=10; if (maxb>86) maxb=86;
    char ln[90]; int ci=0, row=0;
    int bottom=c.y+c.h-16;
    for (int i=0;i<=g_note_len;i++) {
        char ch = (i<g_note_len)?g_note_buf[i]:'\n';
        if (ch=='\r') continue;
        if (ch=='\n' || ci>=maxb || i==g_note_len) {
            ln[ci]=0;
            if (row >= g_note_scroll) {
                int yy = c.y+84+(row-g_note_scroll)*18;
                if (yy > bottom) break;
                gfx_text(c.x+150,yy,ln,0x3a3a3c,0xFFFFFFFF);
            }
            row++; ci=0;
            if (i==g_note_len) break;
            continue;
        }
        if ((unsigned char)ch < 32) ch='.';
        ln[ci++]=ch;
    }
    /* 光标：按插入点所在行/列绘制（与上面的自动折行保持一致） */
    {
        int cur = g_note_cur;
        if (cur < 0) cur = 0;
        if (cur > g_note_len) cur = g_note_len;
        int row2 = 0, ci2 = 0, cro = 0, cco = 0, found = 0;
        for (int i = 0; i <= g_note_len; i++) {
            if (i == cur) { cro = row2; cco = ci2; found = 1; break; }
            char ch = (i < g_note_len) ? g_note_buf[i] : '\n';
            if (ch == '\n') continue;
            if (ch == '\n' || ci2 >= maxb || i == g_note_len) {
                row2++; ci2 = 0;
                continue;
            }
            ci2++;
        }
        if (!found) { cro = row2; cco = ci2; }
        int yy = c.y + 84 + (cro - g_note_scroll) * 18;
        if (yy < c.y + 84) yy = c.y + 84;
        if (yy > bottom) yy = bottom;
        gfx_fill((struct gfx_rect){c.x + 150 + cco * 8, yy + 2, 1, 14}, C_ACCENT);
    }
}

/* 计算器显示：定点 ×1000 → 文本（整数部分 + 最多 3 位小数，去尾零） */
static void calc_fmt(long long v, char *out) {
    int p=0; long long a=v;
    if(a<0){ out[p++]='-'; a=-a; }
    long long ip=a/1000, fp=a%1000;
    char tb[14]; int q=0;
    if(ip==0) tb[q++]='0';
    while(ip>0){ tb[q++]=(char)('0'+ip%10); ip/=10; }
    for(int i=q-1;i>=0;i--) out[p++]=tb[i];
    if(fp){
        char fb[3]={'0'+(char)((fp/100)%10),'0'+(char)((fp/10)%10),'0'+(char)(fp%10)};
        int last=2; while(last>=0 && fb[last]=='0') last--;
        out[p++]='.';
        for(int i=0;i<=last;i++) out[p++]=fb[i];
    }
    out[p]=0;
}

/* 计算器按键：4x4 + 第五行「0(宽两格) . =」。绘制与命中同源。 */
static const char *const CALC_KEYS[19] = {
    "AC","+/-","%","/", "7","8","9","*", "4","5","6","-", "1","2","3","+",
    "0",".","="
};
static struct gfx_rect calc_key_rect(struct gfx_rect c, int i) {
    int kw=44, kh=30, gx=8, gy=8;
    int bx=c.x+(c.w-(kw*4+gx*3))/2, by=c.y+64;
    if (i < 16) { int col=i%4, row=i/4; return (struct gfx_rect){bx+col*(kw+gx),by+row*(kh+gy),kw,kh}; }
    if (i == 16) return (struct gfx_rect){bx, by+4*(kh+gy), kw*2+gx, kh};              /* 0：两格宽 */
    if (i == 17) return (struct gfx_rect){bx+(kw*2+gx)+gx, by+4*(kh+gy), kw, kh};       /* . */
    return (struct gfx_rect){bx+(kw*2+gx)+gx+kw+gx, by+4*(kh+gy), kw, kh};             /* = */
}

/* 计算器内容：显示区 + 按键网格（悬停高亮，真做四则运算） */
static void content_calc(struct gfx_rect c) {
    gfx_fill(c, 0x1C1C1E);
    int tw = gfx_text_w(g_calc_text);
    gfx_text(c.x+c.w-24-tw, c.y+26, g_calc_text, 0xFFFFFF, 0x1C1C1E);
    for (int i=0;i<19;i++) {
        struct gfx_rect br = calc_key_rect(c,i);
        int col = (i<16) ? (i%4) : (i==18?3:0);
        u32 bg = (col==3) ? 0xFF9F0A : 0x5A5A5E;
        if (i==16) bg = 0x5A5A5E;
        if (hit(br,g_mx,g_my)) bg = (col==3) ? 0xFFB340 : 0x76767A;
        gfx_roundrect(br, bg, 8);
        int tw2 = gfx_text_w(CALC_KEYS[i]);
        gfx_text(br.x+(br.w-tw2)/2, br.y+7, CALC_KEYS[i], 0xFFFFFF, 0xFFFFFFFF);
    }
}

/* 终端：直接复用 gfxterm.c 的真终端（命令走 shell_dispatch_line，
   历史 8KB、UTF-8、滚轮翻页、管道重定向全部继承，不再有本地假命令表） */

/* ===== 照片 / 音乐 / 邮件：真内容，不再是纯色块占位（60.0-V 细化） ===== */
static int g_photo_sel;

/* 圆角遮罩：gfx 没有渐变裁剪，先画满再把四角按背景色削掉 */
static void round_mask(struct gfx_rect r, u32 bg, int rad) {
    if (rad < 2) return;
    if (rad*2 > r.w) rad = r.w/2;
    if (rad*2 > r.h) rad = r.h/2;
    for (int yy=0; yy<rad; yy++) {
        int dy = rad-1-yy;
        int cut = rad - mac_isqrt(rad*rad - dy*dy);
        if (cut <= 0) continue;
        gfx_fill((struct gfx_rect){r.x, r.y+yy, cut, 1}, bg);
        gfx_fill((struct gfx_rect){r.x+r.w-cut, r.y+yy, cut, 1}, bg);
        gfx_fill((struct gfx_rect){r.x, r.y+r.h-1-yy, cut, 1}, bg);
        gfx_fill((struct gfx_rect){r.x+r.w-cut, r.y+r.h-1-yy, cut, 1}, bg);
    }
}

/* 照片缩略图：渐变天空 + 太阳 + 两层山，8 种配色 */
static void mini_scene(struct gfx_rect r, int v) {
    static const u32 TOP[8]  = {0x2E6FD0,0xFF9F0A,0x5856D6,0x1F9E9E,0x0A84FF,0xD06A4F,0x34C759,0x3A3A6B};
    static const u32 BOT[8]  = {0xFFE0B0,0xFFD08A,0xFFC0C8,0xBFF0E8,0xCFE9FF,0xFFE7C7,0xE6F7D9,0x4A4A80};
    static const u32 HILL1[8]= {0x2F7D3A,0x8A4B1E,0x3B2F6B,0x0E6B5E,0x1B4F8A,0x7A3B22,0x2E6B34,0x1B1B3A};
    static const u32 HILL2[8]= {0x1F5A28,0x5E3212,0x241B4A,0x07493F,0x123560,0x522514,0x1E4C24,0x0E0E24};
    int k = v & 7;
    gfx_vgrad(r, TOP[k], BOT[k]);
    gfx_filled_circle(r.x + r.w*3/4, r.y + r.h/3, r.h/6, 0xFFF3C4);
    for (int layer=0; layer<2; layer++) {
        u32 col = layer ? HILL2[k] : HILL1[k];
        int mid = r.x + r.w*(layer ? 1 : 2)/3;
        int amp = r.h*(layer ? 1 : 2)/3;
        int half = r.w/2 + 1;
        for (int xx=r.x; xx<r.x+r.w; xx++) {
            int d = xx - mid;
            int t = (d*d*140)/(half*half);      /* 0(山顶) .. 140(山脚) */
            if (t > 140) t = 140;
            int hh = amp - amp*t/140;
            if (hh < 3) hh = 3;
            int top = r.y + r.h - hh;
            if (top < r.y) top = r.y;
            gfx_fill((struct gfx_rect){xx, top, 1, r.y+r.h-top}, col);
        }
    }
    gfx_rect_draw(r, 0xD8D8DC, 1);
    round_mask(r, 0xFFFFFF, 6);
}

static struct gfx_rect photos_thumb(struct gfx_rect c, int i) {
    int cw = (c.w - 40 - 36) / 4;
    if (cw < 48) cw = 48;
    int ch = (c.h - 32 - 26 - 22 - 18) / 2;
    if (ch > 120) ch = 120;
    if (ch < 48) ch = 48;
    int col = i % 4, row = i / 4;
    return (struct gfx_rect){c.x + 20 + col*(cw+12), c.y + 32 + 22 + row*(ch+18), cw, ch};
}

/* 图片查看器按钮（窗口底部） */
static struct gfx_rect img_btn(struct gfx_rect c, int i) {
    return (struct gfx_rect){c.x + 14 + i*106, c.y + c.h - 40, 96, 28};
}

/* 桌面上那张图片图标的位置（右上角，避开菜单栏与窗口） */
static struct gfx_rect desk_icon_rect(void) {
    return (struct gfx_rect){gfx_width() - 118, MBAR_H + 18, 72, 92};
}

/* 打开一个真实文件：读 fs → stb 解码。失败原因分三种，页面上如实显示。 */
static void img_open(const char *path) {
    if (g_img_px) { img_free_mem(g_img_px); g_img_px = 0; }
    g_img_w = g_img_h = g_img_comp = 0; g_img_err = 0; g_img_msg[0] = 0;
    g_img_fmt[0] = 0;
    int n = 0;
    while (path[n] && n < 95) { g_img_path[n] = path[n]; n++; }
    g_img_path[n] = 0;
    int slash = -1;
    for (int i = 0; i < n; i++) if (path[i] == '/') slash = i;
    int q = 0;
    for (int i = slash + 1; path[i] && q < 39; i++) g_img_name[q++] = path[i];
    g_img_name[q] = 0;

    int ino = fs_lookup(path);
    if (ino <= 0) { g_img_err = 1; scpy(g_img_msg, "文件不存在，先去 /home 放一张图", (int)sizeof g_img_msg); return; }
    int fsz = (int)fs_filesize(ino);
    if (fsz <= 0) { g_img_err = 1; scpy(g_img_msg, "读文件失败（空文件）", (int)sizeof g_img_msg); return; }
    if (fsz > 8 * 1024 * 1024) { g_img_err = 2; scpy(g_img_msg, "图片过大（上限 8MB）", (int)sizeof g_img_msg); return; }
    unsigned char *raw = (unsigned char *)kmalloc((u32)fsz);
    if (!raw) { g_img_err = 3; scpy(g_img_msg, "内存不足（临时缓冲）", (int)sizeof g_img_msg); return; }
    int len = fs_readfile(ino, raw, (u32)fsz);
    if (len <= 0) { kfree(raw); g_img_err = 1; scpy(g_img_msg, "读文件失败", (int)sizeof g_img_msg); return; }
    if (len >= 8 && raw[0]==0x89 && raw[1]=='P' && raw[2]=='N' && raw[3]=='G') scpy(g_img_fmt,"PNG",8);
    else if (len >= 2 && raw[0]==0xFF && raw[1]==0xD8)                        scpy(g_img_fmt,"JPEG",8);
    else if (len >= 2 && raw[0]=='B'  && raw[1]=='M')                         scpy(g_img_fmt,"BMP",8);
    int w = 0, h = 0, comp = 0; unsigned char *px = 0;
    if (!img_decode_mem(raw, len, &px, &w, &h, &comp)) {
        kfree(raw);
        g_img_err = 2;
        scpy(g_img_msg, "这个文件不是内核支持的图片格式", (int)sizeof g_img_msg);
        return;
    }
    kfree(raw);                        /* 原始文件字节用完就还，只留解码后的像素 */
    g_img_px = px; g_img_w = w; g_img_h = h; g_img_comp = comp;
}

static void content_photos(struct gfx_rect c) {
    gfx_fill(c, 0xFFFFFF);
    gfx_fill((struct gfx_rect){c.x,c.y,c.w,32}, 0xF5F5F7);
    gfx_text(c.x+14, c.y+9, "图片查看器", C_TEXT, 0xFFFFFFFF);
    gfx_text(c.x+c.w-150, c.y+9, g_img_px ? g_img_name : "未打开文件", 0x8E8E93, 0xFFFFFFFF);

    /* 图像区（保持等比，不拉伸变形） */
    struct gfx_rect a = {c.x+12, c.y+38, c.w-24, c.h-38-46-20};
    gfx_fill(a, 0xE9E9ED);
    if (g_img_px) {
        int aw = a.w - 16, ah = a.h - 16;
        int dw = g_img_w, dh = g_img_h;
        if (dw > aw) { dh = dh * aw / dw; dw = aw; }
        if (dh > ah) { dw = dw * ah / dh; dh = ah; }
        struct gfx_rect dst = {a.x + (a.w-dw)/2, a.y + (a.h-dh)/2, dw, dh};
        gfx_image_draw((const unsigned int *)g_img_px, g_img_w, g_img_h, dst, 1);
    } else {
        int cy = a.y + a.h/2 - 24;
        gfx_text(a.x+16, cy, g_img_err == 2 ? "格式不支持（支持 PNG / JPEG / BMP）" :
                     (g_img_err == 0 ? "还没打开图片：点下方「重新载入」" : g_img_msg), 0x8E8E93, 0xFFE9E9ED);
        gfx_text(a.x+16, cy+22, "真实路径：/home/dino.png   也可放任意图片到 /home 后重新载入", 0x8E8E93, 0xFFE9E9ED);
    }

    /* 状态行（独立一条，避免被窗口圆角裁掉） */
    {
        char t[96]; int k = 0;
        if (g_img_px) {
            const char *p1 = g_img_path; while (*p1 && k < 40) t[k++] = *p1++;
            t[k++]=' '; t[k++]='|'; t[k++]=' ';
            int v = g_img_w; char nb[12]; int dn = 0;
            if (v == 0) nb[dn++] = '0';
            while (v > 0 && dn < 11) { nb[dn++] = (char)('0' + v % 10); v /= 10; }
            for (int i2 = dn-1; i2 >= 0; i2--) t[k++] = nb[i2];
            t[k++]='x'; v = g_img_h; dn = 0;
            while (v > 0 && dn < 11) { nb[dn++] = (char)('0' + v % 10); v /= 10; }
            for (int i2 = dn-1; i2 >= 0; i2--) t[k++] = nb[i2];
            t[k++]=' '; t[k++]='|'; t[k++]=' ';
            const char *p2 = g_img_fmt; while (*p2 && k < 90) t[k++] = *p2++;
            p2 = "  RGBA"; while (*p2 && k < 94) t[k++] = *p2++;
        } else {
            const char *p1 = "错误码 "; while (*p1) t[k++] = *p1++;
            t[k++] = (char)('0' + (g_img_err > 9 ? 9 : g_img_err));
            t[k++]=' '; t[k++]='|'; t[k++]=' ';
            const char *p2 = g_img_msg; while (*p2 && k < 92) t[k++] = *p2++;
        }
        t[k] = 0;
        gfx_text(c.x+14, c.y+c.h-62, t, 0x8E8E93, 0xFFFFFFFF);
    }
    /* 底部操作条：三个按钮都产生真实副作用 */
    gfx_fill((struct gfx_rect){c.x,c.y+c.h-48,c.w,48}, 0xF7F7F9);
    gfx_line(c.x,c.y+c.h-48,c.x+c.w,c.y+c.h-48,0xD8D8DC);
    for (int i = 0; i < 3; i++) {
        struct gfx_rect r = img_btn(c,i);
        int on = (i == 1 && g_wall_img) || (i == 2 && !g_wall_img);
        gfx_roundrect(r, on ? 0xE5F0FF : 0xFFFFFF, 6);
        gfx_rect_draw(r, on ? C_ACCENT : 0xD0D0D6, 1);
        const char *t = i==0 ? "重新载入" : (i==1 ? "设为壁纸" : "恢复墙纸");
        gfx_text(r.x+(r.w-gfx_text_w(t))/2, r.y+6, t, on ? C_ACCENT : C_TEXT, 0xFFFFFFFF);
    }
}

/* ---- 安装系统（安装盘专用）：磁盘列表、载荷大小、二次确认、真写入 ---- */
static int  g_inst_sel = -1;
static int  g_inst_armed;
static int  g_inst_pct;
static char g_inst_msg[80];

static struct gfx_rect inst_row(struct gfx_rect c, int i) {
    return (struct gfx_rect){c.x+18, c.y+92+i*26, 244, 24};
}
static void content_install(struct gfx_rect c) {
    extern int blk_disk_count(void);
    extern const char *blk_disk_name(int n);
    extern u64 blk_disk_capacity_bytes(int n);
    extern u64 install_payload_bytes(void);
    gfx_fill(c, 0xFFFFFF);
    gfx_text(c.x+20, c.y+14, "安装 LoongOS 到硬盘", 0x1d1d1f, 0xFFFFFFFF);
    {
        char t[96]; int q=0;
        const char *pre="安装来源：ISO 安装盘 · 载荷 ";
        for (int i=0; pre[i]; i++) t[q++]=pre[i];
        u64 kb = install_payload_bytes() / 1024;
        char nb[24]; int k=0; if (kb==0) nb[k++]='0'; else { char r[24]; int m=0; while(kb){r[m++]=(char)('0'+kb%10); kb/=10;} while(m) nb[k++]=r[--m]; }
        for (int i=0;i<k;i++) t[q++]=nb[i];
        const char *post=" KB"; for (int i=0; post[i]; i++) t[q++]=post[i];
        t[q]=0;
        gfx_text(c.x+20, c.y+38, t, 0x8E8E93, 0xFFFFFFFF);
    }
    gfx_text(c.x+18, c.y+70, "目标磁盘（点击选择）", 0x3a3a3c, 0xFFFFFFFF);
    int nd = blk_disk_count();
    if (nd == 0) {
        gfx_text(c.x+18, c.y+96, "没有可用磁盘（virtio-blk / scsi / nvme 都未识别）", 0xFF3B30, 0xFFFFFFFF);
    }
    for (int i=0;i<nd;i++) {
        struct gfx_rect r = inst_row(c,i);
        int on = (i==g_inst_sel);
        int hov = hit(r, g_mx, g_my);
        gfx_roundrect(r, on?0xCBE3FF:(hov?0xF0F0F4:0xF7F7FA), 5);
        if (on) gfx_rect_draw(r, 0x007AFF, 1);
        char b[96]; int q=0;
        const char *pre="磁盘 "; for (int k2=0;pre[k2];k2++) b[q++]=pre[k2];
        b[q++]=(char)('0'+i%10);
        const char *mid=" · "; for (int k2=0;mid[k2];k2++) b[q++]=mid[k2];
        const char *nm = blk_disk_name(i);
        if (nm) { int k2=0; while (nm[k2] && q<34) b[q++]=nm[k2++]; }
        const char *mid2=" · "; for (int k2=0;mid2[k2];k2++) b[q++]=mid2[k2];
        u64 mb = blk_disk_capacity_bytes(i) / (1024*1024);
        char cb[24]; int m=0; if (mb==0) cb[m++]='0'; else { char rr[24]; int mm=0; while(mb){rr[mm++]=(char)('0'+mb%10); mb/=10;} while(mm) cb[m++]=rr[--mm]; }
        for (int k2=0;k2<m;k2++) b[q++]=cb[k2];
        const char *suf=" MB"; for (int k2=0;suf[k2];k2++) b[q++]=suf[k2];
        b[q]=0;
        gfx_text(r.x+10, r.y+4, b, on?0x0A4FD8:0x3a3a3c, on?0xCBE3FF:0xFFFFFFFF);
    }
    /* 右侧：目标与警告 */
    int rx = c.x+282;
    {
        char b[96]; int q=0;
        const char *pre="当前目标：磁盘 ";
        for (int i=0;pre[i];i++) b[q++]=pre[i];
        if (g_inst_sel >= 0 && g_inst_sel < nd) {
            const char *nm = blk_disk_name(g_inst_sel);
            b[q++]=(char)('0'+g_inst_sel%10);
            b[q++]=' ';
            int k2=0; while (nm && nm[k2] && q<40) b[q++]=nm[k2++];
        } else { const char *none="未选择"; for (int i=0;none[i];i++) b[q++]=none[i]; }
        b[q]=0;
        gfx_text(rx, c.y+70, b, 0x1d1d1f, 0xFFFFFFFF);
    }
    gfx_text(rx, c.y+154, "安装会清空整块磁盘：", 0xFF3B30, 0xFFFFFFFF);
    gfx_text(rx, c.y+176, "写入 MBR + ESP 载荷 + 格式化数据分区。", 0x8E8E93, 0xFFFFFFFF);
    gfx_text(rx, c.y+198, "装完关机、移除 ISO，从硬盘启动。", 0x8E8E93, 0xFFFFFFFF);
    /* 按钮 */
    {
        struct gfx_rect rb = {c.x+c.w-206, c.y+c.h-92, 92, 26};
        struct gfx_rect ib = {c.x+c.w-104, c.y+c.h-92, 92, 26};
        int h1 = hit(rb,g_mx,g_my), h2 = hit(ib,g_mx,g_my);
        gfx_roundrect(rb, h1?0xE8E8ED:0xF2F2F5, 6);
        gfx_text(rb.x+16, rb.y+5, "重新扫描", 0x3a3a3c, 0xFFFFFFFF);
        gfx_roundrect(ib, g_inst_armed?0xFF9F0A:(h2?0x0A84FF:0x007AFF), 6);
        gfx_text(ib.x+16, ib.y+5, g_inst_armed?"确认安装":"开始安装", C_WHITE, 0xFFFFFFFF);
    }
    /* 进度 + 结果 */
    {
        struct gfx_rect pb = {rx, c.y+c.h-56, c.w-330, 8};
        gfx_roundrect(pb, 0xE8E8ED, 4);
        if (g_inst_pct > 0) {
            int w = (pb.w * g_inst_pct) / 100;
            gfx_roundrect((struct gfx_rect){pb.x, pb.y, w, pb.h}, 0x34C759, 4);
        }
    }
    if (g_inst_msg[0]) gfx_text(c.x+18, c.y+c.h-34, g_inst_msg, g_inst_pct==100?0x34C759:0x3a3a3c, 0xFFFFFFFF);
}

/* 69.0-desk：macOS 桌面里的经典托管 App → 经典桌面 App 编号（deskbridge.h） */
static int mac2classic(int app)
{
    switch (app) {
        case MA_CL_PAINT:    return A_PAINT;
        case MA_CL_SNAKE:    return A_SNAKE;
        case MA_CL_CALENDAR: return A_CALENDAR;
        case MA_CL_MONITOR:  return A_MON;
        case MA_CL_DEMO:     return A_DEMO;
        case MA_CL_HELP:     return A_HELP;
        case MA_CL_INFO:     return A_INFO;
        case MA_CL_ABOUT:    return A_ABOUT;
        case MA_CL_EDIT:     return A_EDIT;
        case MA_CL_OFFICE:   return A_OFFICE;
        default:             return -1;
    }
}

static void draw_window_content(int app, struct gfx_rect c, int focused) {
    gfx_clip_push(c);
    int ca = mac2classic(app);
    if (ca >= 0) { classic_host_draw(ca, c, focused); gfx_clip_pop(); return; }
    switch(app) {
        case MA_FINDER:    content_finder(c); break;
        case MA_SAFARI:    content_safari(c); break;
        case MA_TERMINAL:  gfxterm_draw(c, focused); break;   /* 真终端（gfxterm.c） */
        case MA_CALC:      content_calc(c); break;
        case MA_SETTINGS:  content_settings(c); break;
        case MA_NOTES:     content_notes(c); break;
        case MA_PHOTOS:    content_photos(c); break;
        case MA_INSTALL:   content_install(c); break;
        default:           gfx_fill(c, 0xFFFFFF);
                           gfx_text(c.x+16, c.y+16, mac_app_cn(app), C_TEXT, 0xFFFFFFFF); break;
    }
    gfx_clip_pop();
}

/* 61.0-perf：遮挡剔除辅助 —— 判断严格高于 pick（按 (z<<4)|i 键）的窗口
 * 是否完整盖住当前裁剪区。用「星体收缩圆角半径」后的内矩形作为不透明区：
 * 该矩形内不会再露出任何圆角/阴影下的背景像素，跳过下层窗口不改一像素。 */
static int win_covered_by_higher(int pick, long key, struct gfx_rect clip) {
    for (int i = 0; i < MAC_NWIN; i++) {
        if (i == pick) continue;
        struct mac_win *h = &g_ms.wins[i];
        if (!h->used || h->hidden_by_app) continue;
        if (h->state != MW_NORMAL && h->state != MW_FULL) continue;
        long hk = ((long)h->z << 4) | (long)i;
        if (hk <= key) continue;
        struct gfx_rect b = (h->state == MW_FULL)
            ? (struct gfx_rect){0, MBAR_H, gfx_width(), gfx_height() - MBAR_H}
            : (struct gfx_rect){h->b.x, h->b.y, h->b.w, h->b.h};
        if (i == g_anim_win && g_anim_t < ANIM_STEPS) {
            static const unsigned char OSC2[ANIM_STEPS+1] = {0, 88, 96, 99, 100};
            int pct = OSC2[g_anim_t > ANIM_STEPS ? ANIM_STEPS : g_anim_t];
            int dw2 = b.w * pct / 100, dh2 = b.h * pct / 100;
            b.x += (b.w - dw2) / 2; b.y += (b.h - dh2) / 2;
            b.w = dw2; b.h = dh2;
        }
        int cx0 = b.x + WINTITLE_R, cy0 = b.y + WINTITLE_R;
        int cw = b.w - 2 * WINTITLE_R, ch = b.h - 2 * WINTITLE_R;
        if (cw <= 0 || ch <= 0) continue;
        if (clip.x >= cx0 && clip.y >= cy0 &&
            clip.x + clip.w <= cx0 + cw && clip.y + clip.h <= cy0 + ch)
            return 1;
    }
    return 0;
}

/* 61.0-perf：窗口阴影只画在主体（不透明白色圆角矩形）之外。
   旧版对整块 dr.w×dr.h 逐像素混合再被主体全部盖掉；拖动时两层 500×360 阴影
   多算约 30 万像素混合，是拖动帧剩余的最大热点。这里把阴影裁剪到主体外接框
   之外的右/下两条带 + 4 个圆角缺口（即主体不覆盖的像素），其余像素最终本就会
   被主体/外描边整块覆盖，逐像素结果与旧版完全一致。 */
static void shadow_outside_body(struct gfx_rect body, struct gfx_rect r, u32 rgb, int rad, int alpha) {
    struct gfx_rect rr[7];
    int n = 0;
    int bx2 = body.x + body.w, by2 = body.y + body.h;
    int sx2 = r.x + r.w, sy2 = r.y + r.h;
    if (sx2 > bx2) rr[n++] = (struct gfx_rect){bx2, r.y, sx2 - bx2, r.h};
    if (sy2 > by2) rr[n++] = (struct gfx_rect){r.x, by2, r.w, sy2 - by2};
    int cr = rad < 0 ? 0 : rad;
    if (cr > body.w / 2) cr = body.w / 2;
    if (cr > body.h / 2) cr = body.h / 2;
    if (cr > 0) {
        struct gfx_rect cs[4] = {
            {body.x, body.y, cr, cr},
            {body.x + body.w - cr, body.y, cr, cr},
            {body.x, body.y + body.h - cr, cr, cr},
            {body.x + body.w - cr, body.y + body.h - cr, cr, cr},
        };
        for (int i = 0; i < 4; i++) {
            int ix0 = cs[i].x > r.x ? cs[i].x : r.x;
            int iy0 = cs[i].y > r.y ? cs[i].y : r.y;
            int ix1 = cs[i].x + cs[i].w < sx2 ? cs[i].x + cs[i].w : sx2;
            int iy1 = cs[i].y + cs[i].h < sy2 ? cs[i].y + cs[i].h : sy2;
            if (ix1 > ix0 && iy1 > iy0)
                rr[n++] = (struct gfx_rect){ix0, iy0, ix1 - ix0, iy1 - iy0};
        }
    }
    for (int i = 0; i < n; i++) {
        gfx_clip_push(rr[i]);
        gfx_blend_roundrect(r, rgb, rad, alpha);
        gfx_clip_pop();
    }
}

static void draw_windows(void) {
    int H = gfx_height();
    struct gfx_rect clip = gfx_clip_current();
    /* 按 z 从低到高逐层绘制。不假设 z 落在 1..MAC_NWIN：
       逻辑层 z 是单调计数，若按 z==pass+1 取窗口，z 越界后该窗口会整块不画
       ——这正是「拖动时窗口突然消失」的根因（60.0-U）。用 (z<<4)|下标 作唯一
       排序键，同 z 的两个窗口也不会互相吞掉。 */
    long last = -1;
    for (int pass = 0; pass < MAC_NWIN; pass++) {
        int pick = -1; long best = 0;
        for (int i = 0; i < MAC_NWIN; i++) {
            struct mac_win *c = &g_ms.wins[i];
            if (!c->used) continue;
            if (c->state != MW_NORMAL && c->state != MW_FULL) continue;
            if (c->hidden_by_app) continue;
            long key = ((long)c->z << 4) | (long)i;
            if (key <= last) continue;
            if (pick < 0 || key < best) { best = key; pick = i; }
        }
        if (pick < 0) break;
        last = best;
        /* 61.0-perf：这块脏区被更高层窗口完全盖住 → 下层窗口看不见，跳过整窗。
           焦点窗口内打字/滚动时不再把下面叠着的所有窗口重画一遍再被盖掉。 */
        if (win_covered_by_higher(pick, best, clip)) continue;
        struct mac_win *w = &g_ms.wins[pick];
        struct gfx_rect r = {w->b.x, w->b.y, w->b.w, w->b.h};
        if (w->state == MW_FULL) { r.x=0; r.y=MBAR_H; r.w=gfx_width(); r.h=H-MBAR_H; }
        int focused = (pick == g_ms.focused_win);
        /* 打开动画：新窗口从 86% 弹到 100%（3 帧）。缩放以最终矩形中心为基准，
           内容区在动画期间只画底色 + 图标 —— 缩放着画整页内容会糊成一团。 */
        int animating = (pick == g_anim_win && g_anim_t < ANIM_STEPS);
        struct gfx_rect dr = r;
        if (animating) {
            static const unsigned char OSC[ANIM_STEPS+1] = {0, 88, 96, 99, 100};
            int pct = OSC[g_anim_t > ANIM_STEPS ? ANIM_STEPS : g_anim_t];
            dr.w = r.w * pct / 100;
            dr.h = r.h * pct / 100;
            dr.x = r.x + (r.w - dr.w) / 2;
            dr.y = r.y + (r.h - dr.h) / 2;
        }
        int dragging = (pick == g_drag_win);
        /* 阴影：拖动中窗口「离开桌面」——投影更大更淡，底下再垫一层近影，
           静态时是贴身的一层深影。 */
        if (dragging) {
            shadow_outside_body(dr, (struct gfx_rect){dr.x+3,dr.y+4,dr.w,dr.h}, C_SHADOW, WINTITLE_R, 28);
            shadow_outside_body(dr, (struct gfx_rect){dr.x+9,dr.y+15,dr.w,dr.h}, C_SHADOW, WINTITLE_R, 34);
        } else {
            shadow_outside_body(dr, (struct gfx_rect){dr.x+4,dr.y+6,dr.w,dr.h}, C_SHADOW, WINTITLE_R, 55);
        }
        /* 外描边：1px 深色边把白窗口从壁纸上「切」出来（macOS 窗口都有这圈细边） */
        gfx_roundrect((struct gfx_rect){dr.x-1,dr.y-1,dr.w+2,dr.h+2},
                      focused?0x9C9CA2:0xB8B8BE, WINTITLE_R+1);
        /* 窗口主体：白底圆角 */
        gfx_roundrect(dr, C_CONTENT, WINTITLE_R);
        /* 标题栏渐变：顶部两行按圆角缩进，避免盖住白色圆角窗口的方角 */
        u32 ta = focused?C_TITLE_A:C_TITLE_INA;
        gfx_vgrad((struct gfx_rect){dr.x+1,dr.y+WINTITLE_R,dr.w-2,TITLE_H-1-WINTITLE_R}, ta, C_TITLE_B);
        for (int yy=0; yy<WINTITLE_R; yy++) {
            int off = WINTITLE_R - mac_isqrt(WINTITLE_R*WINTITLE_R - (WINTITLE_R-1-yy)*(WINTITLE_R-1-yy));
            u32 c = (yy < WINTITLE_R/2) ? ta : C_TITLE_B;
            gfx_fill((struct gfx_rect){dr.x+1+off, dr.y+yy, dr.w-2-2*off, 1}, c);
        }
        gfx_fill((struct gfx_rect){dr.x+1,dr.y+TITLE_H-1,dr.w-2,1}, 0xC6C6CA);
        /* 三色按钮：圆心 16/36/56，半径 6。焦点窗口才彩色；鼠标悬停时在圆点
           里显示 × − ⤢。60.0-X 去掉了圆点外面那圈 12x12 描边框 —— 放大看像
           给每个按钮套了个「占位方框」，是整条标题栏最不像 macOS 的地方。 */
        int by = dr.y + TITLE_H/2;
        int hb = (focused || g_press_win==pick) ? traffic_hit(dr.x, dr.y, g_mx, g_my) : -1;
        int pb = (g_press_win==pick) ? g_press_btn : -1;
        u32 c_red = focused?C_RED:0xC9C9CE;
        u32 c_yel = focused?C_YELLOW:0xC9C9CE;
        u32 c_grn = focused?C_GREEN:0xC9C9CE;
        if (focused && pb==0) c_red = 0xD93A32;      /* 按下变暗 */
        if (focused && pb==1) c_yel = 0xE0A21E;
        if (focused && pb==2) c_grn = 0x1FA836;
        gfx_filled_circle(dr.x+16, by, 6, c_red);
        gfx_filled_circle(dr.x+36, by, 6, c_yel);
        gfx_filled_circle(dr.x+56, by, 6, c_grn);
        if (focused && (hb==0 || pb==0)) {
            gfx_line(dr.x+13,by-3,dr.x+19,by+3, 0x8B1A10);
            gfx_line(dr.x+13,by+3,dr.x+19,by-3, 0x8B1A10);
        }
        if (focused && (hb==1 || pb==1)) {
            gfx_fill((struct gfx_rect){dr.x+32,by-1,9,2}, 0x9A6A00);
        }
        if (focused && (hb==2 || pb==2)) {
            gfx_line(dr.x+53,by+3,dr.x+59,by-3, 0x0B6B22);
            gfx_line(dr.x+53,by+3,dr.x+56,by+2, 0x0B6B22);
            gfx_line(dr.x+59,by-3,dr.x+56,by-2, 0x0B6B22);
        }
        /* 标题文字（居中）：非焦点窗口标题压暗，和 macOS 的活动/非活动区分一致 */
        const char *nm = mac_app_cn(w->app);
        int tw = gfx_text_w(nm);
        gfx_text(dr.x+(dr.w-tw)/2, dr.y+6, nm, focused?C_TEXT:0x8A8A8E, 0xFFFFFFFF);
        /* 内容区 */
        struct gfx_rect cr = {dr.x+1,dr.y+TITLE_H,dr.w-2,dr.h-TITLE_H-1};
        if (animating) {
            gfx_fill(cr, C_CONTENT);
            int isz = 28;
            draw_app_icon(w->app, cr.x+(cr.w-isz)/2, cr.y+(cr.h-isz)/2-4, isz);
        } else {
            draw_window_content(w->app, cr, focused);
        }        /* 右下角缩放抓手：三条斜线（提示此处可拖拽改尺寸） */
        if (w->state == MW_NORMAL) {
            struct gfx_rect gz = {dr.x+dr.w-18, dr.y+dr.h-18, 18, 18};
            u32 gc = hit(gz, g_mx, g_my) ? 0x6E6E76 : 0xBFBFC6;
            for (int g=1; g<=3; g++)
                gfx_line(dr.x+dr.w-3-g*4, dr.y+dr.h-3, dr.x+dr.w-3, dr.y+dr.h-3-g*4, gc);
        }
    }
}

/* 是否有全屏窗口：全屏 Space 里隐藏 Dock（macOS 同款），
   否则 800x600 上 Dock 会盖住全屏窗口底部 38px，全屏等于白全。 */
static int any_fullscreen(void) {
    for (int i = 0; i < MAC_NWIN; i++)
        if (g_ms.wins[i].used && g_ms.wins[i].state == MW_FULL && !g_ms.wins[i].hidden_by_app)
            return 1;
    return 0;
}

/* =========================================================================
 * Dock：底部居中圆角毛玻璃 + 彩色图标 + 运行圆点 + 悬停放大
 * ========================================================================= */
static int dock_x0(void) {
    int W=gfx_width(), n=0, total=0;
    for(int a=0;a<MA_N;a++) if(mac_dock_has(&g_ms,a)) n++;
    int mins[16], mnc=mac_minimized_wins(&g_ms,mins,16);
    total = (n+mnc)*(DOCK_ICON+DOCK_GAP) - DOCK_GAP;   /* 废纸篓已移除：没有真实删除语义就不摆图标 */
    int x = (W-total)/2; if(x<4)x=4;
    return x;
}
/* 把每个可见终端窗口的范围登记为脏区（隐藏/最小化窗口不刷）。 */
static void term_damage_all(void) {
    for (int i = 0; i < MAC_NWIN; i++) {
        struct mac_win *w = &g_ms.wins[i];
        if (!w->used || w->hidden_by_app || w->app != MA_TERMINAL || w->state == MW_MIN) continue;
        if (w->state == MW_FULL)
            gfx_damage((struct gfx_rect){0, MBAR_H, gfx_width(), gfx_height() - MBAR_H});
        else
            gfx_damage((struct gfx_rect){w->b.x, w->b.y, w->b.w, w->b.h});
    }
}

static int dock_y0(void) { return gfx_height() - DOCK_H + 10; }

/* 遍历 Dock 得到每项 (x, app, win)，win>=0 表示最小化窗口缩略图 */
static int dock_items(int *xs, int *apps, int *wins, int cap) {
    int n=0, x=dock_x0(), y=dock_y0();
    (void)y;
    for(int a=0;a<MA_N;a++){
        if(n>=cap)break;
        if(mac_dock_has(&g_ms,a)){ xs[n]=x; apps[n]=a; wins[n]=-1; n++; x+=DOCK_ICON+DOCK_GAP; }
    }
    int mins[16], mnc=mac_minimized_wins(&g_ms,mins,16);
    for(int i=0;i<mnc && n<cap;i++){
        xs[n]=x; apps[n]=mac_win_app(&g_ms,mins[i]); wins[n]=mins[i]; n++; x+=DOCK_ICON+DOCK_GAP;
    }
    return n;
}

static void draw_dock(void) {
    if (any_fullscreen()) return;      /* 全屏 Space 隐藏 Dock */
    int H=gfx_height();
    int xs[32], apps[32], wins[32];
    int n = dock_items(xs,apps,wins,32);
    if (n <= 0) return;                /* 无 Dock 项：避免 xs[0]/xs[-1] 越界 */
    int x0 = xs[0]-10, x1 = xs[n-1]+DOCK_ICON+10;
    int dw = x1-x0, dy = H-DOCK_H+6;
    /* 毛玻璃底板 */
    gfx_blend_roundrect((struct gfx_rect){x0,dy,dw,DOCK_H-8}, C_DOCKBG, 14, 215);
    /* 顶部高光：macOS 是一层很淡的 1px 亮边，且必须落在圆角以内。
       以前画的是横贯整个 Dock 宽度、2px 纯白实心条，两端还伸出圆角外，
       看着就是 Dock 上方浮着一条白色小横条 —— 不是特效，是画错了。 */
    gfx_blend((struct gfx_rect){x0+14, dy, dw-28, 1}, 0xFFFFFF, 60);
    for (int i=0;i<n;i++){
        /* App 区与废纸篓之间的分隔竖线（macOS 风格） */
        int x=xs[i], y=dock_y0(), s=DOCK_ICON;
        /* 悬停放大：仅 App 图标（排除废纸篓 wins=-2、最小化缩略 wins>=0），上移 + 变大 */
        int hover = (apps[i]>=0 && wins[i]==-1 && apps[i]==g_hover_dock);
        if(hover){ y-=8; s+=8; x-=4; }
        if(wins[i]>=0){ /* 最小化窗口缩略：白色小窗口 + App 色标题带 + 内容线 */
            gfx_roundrect((struct gfx_rect){x,y,s,s},0xFFFFFF,5);
            gfx_fill((struct gfx_rect){x+1,y+1,s-2,1},0xFFFFFF);
            gfx_fill((struct gfx_rect){x+1,y+2,s-2,6},app_tint(apps[i]));
            for (int k=0;k<3;k++)
                gfx_fill((struct gfx_rect){x+5,y+13+k*7,s-10-(k==2?9:0),2},0xD5D5DB);
            gfx_rect_draw((struct gfx_rect){x,y,s,s},0xAEAEB4,1);        } else {
            draw_app_icon(apps[i], x, y, s);
            if(mac_app_running(&g_ms,apps[i])){
                gfx_filled_circle(x+s/2, y+s+5, 2, C_DOT); /* 运行圆点 */
            }
        }
    }
    /* 悬停 App 名气泡：macOS Dock 的提示条，鼠标悬停时浮在图标上方 */
    if (g_hover_dock >= 0) {
        const char *nm = mac_app_cn(g_hover_dock);
        int tw = gfx_text_w(nm);
        int bx = g_mx - tw/2 - 8, by = dock_y0() - 32;
        if (bx < 4) bx = 4;
        if (bx+tw+16 > gfx_width()-4) bx = gfx_width()-4-tw-16;
        gfx_blend_roundrect((struct gfx_rect){bx,by,tw+16,20}, 0x2C2C2E, 6, 235);
        gfx_text(bx+8, by+4, nm, 0xFFFFFF, 0xFFFFFFFF);
    }
}

/* 最小化目标：Dock 里该窗口缩略图的矩形（找不到就落到 Dock 中央） */
static struct gfx_rect min_target(int wi) {
    int xs[32], apps[32], wins[32];
    int n = dock_items(xs, apps, wins, 32);
    for (int i=0;i<n;i++) if (wins[i]==wi)
        return (struct gfx_rect){xs[i], dock_y0(), DOCK_ICON, DOCK_ICON};
    return (struct gfx_rect){gfx_width()/2-20, gfx_height()-DOCK_H, DOCK_ICON, DOCK_ICON};
}

/* 「最小化」飞入 Dock：窗口从原位插值缩小到 Dock 缩略图，5 帧。
   窗口本体已置 MW_MIN 不再绘制，这里画的是飞行中的壳（白底 + 标题带），
   既不会与真实内容打架，又能让「窗口去哪了」一目了然。 */
static void draw_min_anim(void) {
    if (g_min_win < 0 || g_min_t > MIN_STEPS) return;
    int t = g_min_t;
    int x = g_min_from.x + (g_min_to.x - g_min_from.x) * t / MIN_STEPS;
    int y = g_min_from.y + (g_min_to.y - g_min_from.y) * t / MIN_STEPS;
    int w = g_min_from.w + (g_min_to.w - g_min_from.w) * t / MIN_STEPS;
    int h = g_min_from.h + (g_min_to.h - g_min_from.h) * t / MIN_STEPS;
    if (w < 10) w = 10;
    if (h < 10) h = 10;
    struct gfx_rect rr = {x,y,w,h};
    int rad = (w > 60) ? WINTITLE_R : 4;
    int th  = (h > 70) ? TITLE_H : (h/5 > 3 ? h/5 : 3);
    gfx_blend_roundrect((struct gfx_rect){x+3,y+5,w,h}, C_SHADOW, rad, 38);
    gfx_roundrect(rr, C_CONTENT, rad);
    gfx_fill((struct gfx_rect){x+1,y+1,w-2,th}, C_TITLE_INA);
}

/* ---- 动画时序驱动 ----
 * 每帧扫描窗口状态：新出现的窗口播「打开缩放」，刚变 MW_MIN 的播「飞入 Dock」，
 * 消失的窗口顺手清掉拖动/缩放/按下态 —— 60.0-U 那类「窗口没了但 g_drag_win
 * 还指着它」的悬空状态在这里统一兜底。
 * 动画按真实时间推进（22ms/帧），不跟主循环空转速度绑定，慢机器上也不会一闪而过。 */
static void anim_tick(void) {
    u64 now = md_cnt();
    u64 step = md_frq() * ANIM_MS / 1000;
    int due = (g_anim_ms == 0) || (now - g_anim_ms >= step);
    if (due) g_anim_ms = now;
    for (int i = 0; i < MAC_NWIN; i++) {
        struct mac_win *w = &g_ms.wins[i];
        if (w->used && !g_prev_used[i]) {                    /* 新窗口 */
            g_anim_win = i; g_anim_t = 0;
        } else if (!w->used && g_prev_used[i]) {              /* 窗口消失 */
            if (g_anim_win == i) g_anim_win = -1;
            if (g_drag_win == i) g_drag_win = -1;
            if (g_resize_win == i) g_resize_win = -1;
            if (g_press_win == i) { g_press_win = -1; g_press_btn = -1; }
        } else if (w->used && g_prev_used[i] && g_prev_state[i] != MW_MIN && w->state == MW_MIN) {
            struct gfx_rect tt = min_target(i);
            g_min_win = i; g_min_t = 0; g_min_from = g_prev_b[i];
            g_min_to.x=(short)tt.x; g_min_to.y=(short)tt.y;
            g_min_to.w=(short)tt.w; g_min_to.h=(short)tt.h;
        }
        g_prev_used[i] = w->used;
        g_prev_state[i] = w->state;
        g_prev_b[i] = w->b;
    }
    if (!due) return;
    if (g_anim_win >= 0) {
        if (!g_ms.wins[g_anim_win].used) g_anim_win = -1;
        else {
            struct mac_win *aw = &g_ms.wins[g_anim_win];
            damage_pad((struct gfx_rect){aw->b.x,aw->b.y,aw->b.w,aw->b.h}, WIN_PAD);
            if (g_anim_t < ANIM_STEPS) g_anim_t++;
            if (g_anim_t >= ANIM_STEPS) g_anim_win = -1;   /* 下一帧画完整内容 */
        }
    }
    if (g_min_win >= 0) {
        struct gfx_rect u;
        int x2a = g_min_from.x+g_min_from.w, x2b = g_min_to.x+g_min_to.w;
        int y2a = g_min_from.y+g_min_from.h, y2b = g_min_to.y+g_min_to.h;
        u.x = g_min_from.x < g_min_to.x ? g_min_from.x : g_min_to.x;
        u.y = g_min_from.y < g_min_to.y ? g_min_from.y : g_min_to.y;
        u.w = (x2a > x2b ? x2a : x2b) - u.x;
        u.h = (y2a > y2b ? y2a : y2b) - u.y;
        damage_pad(u, WIN_PAD);
        g_min_t++;
        if (g_min_t > MIN_STEPS) g_min_win = -1;
    }
}

/* =========================================================================
 * 下拉菜单 / Spotlight 覆盖层
 * ========================================================================= */
/* 浮层投影：三层低透明度黑，叠出柔和边缘（没有模糊，用层次近似） */
static void panel_shadow(struct gfx_rect r, int rad) {
    for (int i=3;i>=1;i--) {
        struct gfx_rect s = {r.x-i, r.y-i+2, r.w+2*i, r.h+2*i};
        gfx_blend_roundrect(s, 0x000000, rad+i, 6+i*4);
    }
}

/* 聚焦搜索：除 App 与算式，还真的去文件系统里找名字含关键字的普通文件。
 * 只扫 /home 与 /etc，最多 4 个；点结果或回车用 Safari 打开真实路径。 */
static char g_spot_q[24];
static char g_spot_files[4][72];
static int  g_spot_fcnt;

static int spot_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int spot_has(const char *name, const char *q) {
    if (!q[0]) return 0;
    for (int i = 0; name[i]; i++) {
        int k = 0;
        while (q[k] && name[i+k] && spot_lower(name[i+k]) == spot_lower(q[k])) k++;
        if (!q[k]) return 1;
    }
    return 0;
}
static void spot_file_cb(const struct dirent *de, int inum, void *a) {
    const char *pre = (const char *)a;
    if (!de->inum || g_spot_fcnt >= 4) return;
    if (fs_isdir(inum) > 0) return;                 /* 只要普通文件 */
    if (!spot_has(de->name, g_spot_q)) return;
    int q = 0;
    while (pre[q] && q < 70) { g_spot_files[g_spot_fcnt][q] = pre[q]; q++; }
    const char *nm = de->name;
    int k = 0;
    while (nm[k] && q < 71) { g_spot_files[g_spot_fcnt][q++] = nm[k++]; }
    g_spot_files[g_spot_fcnt][q] = 0;
    g_spot_fcnt++;
}
static int spot_sameq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static int g_spot_scanned;
static void spot_scan(void) {
    /* 每帧重绘时查询串未变就复用上次结果，避免每帧重扫 /home、/etc */
    if (g_spot_scanned && spot_sameq(g_spot_q, g_spot)) return;
    g_spot_fcnt = 0;
    if (g_spot_n <= 0) { scpy(g_spot_q, g_spot, (int)sizeof g_spot_q); g_spot_scanned = 1; return; }
    scpy(g_spot_q, g_spot, (int)sizeof g_spot_q);
    int ino = fs_lookup("/home");
    if (ino >= 0) fs_list(ino, spot_file_cb, (void *)"/home/");
    ino = fs_lookup("/etc");
    if (ino >= 0) fs_list(ino, spot_file_cb, (void *)"/etc/");
    g_spot_scanned = 1;
}
static void spot_open_file(int i) {
    if (i < 0 || i >= g_spot_fcnt) return;
    /* 71.0-perf2：.txt/.md/.log/.csv 默认用星办公打开，其余照旧进 Safari */
    if (office_is_office_file(g_spot_files[i]) && office_open_path(g_spot_files[i]) == 0) {
        mac_dispatch(&g_ms, ME_LAUNCH, MA_CL_OFFICE, 0);
        gfx_damage(full());
        return;
    }
    mac_dispatch(&g_ms, ME_DOCKCLICK, MA_SAFARI, 0);
    safari_go(g_spot_files[i]);          /* 面板关闭由调用方负责，避免开关两次 */
}

/* ---- 鼠标四点校准：绘制与点击 ---------------------------------------- */

static void cal_layout(void) {
    int w = gfx_width(), h = gfx_height(), m = 64;
    g_cal_sx[0] = m;     g_cal_sy[0] = m;
    g_cal_sx[1] = w-1-m; g_cal_sy[1] = m;
    g_cal_sx[2] = m;     g_cal_sy[2] = h-1-m;
    g_cal_sx[3] = w-1-m; g_cal_sy[3] = h-1-m;
}

static void cal_setmsg(const char *p) {
    int n = 0;
    while (p[n] && n < (int)sizeof(g_cal_msg) - 1) { g_cal_msg[n] = p[n]; n++; }
    g_cal_msg[n] = 0;
}

static void cal_begin(void) {
    cal_layout();
    g_cal_step = 1;
    g_cal_msg[0] = 0;
    g_ctx_drawn = 0;
    gfx_damage(full());
}

/* 返回 1 表示这次按下被校准流程消费掉，不再往下走 */
static int cal_press(int x, int y) {
    if (!g_cal_step) return 0;
    int W = gfx_width();
    if (g_cal_step == 5) { g_cal_step = 0; gfx_damage(full()); return 1; }
    /* 右上角取消 */
    if (x >= W-52 && y <= 40) { g_cal_step = 0; gfx_damage(full()); return 1; }
    int i = g_cal_step - 1;
    /* 注意：绝不能拿「收到的坐标」去校验「离靶心多远」——校准前光标本来就是
       偏的，用户看着靶心点下去，guest 收到的位置可能离家很远。采信即可。 */
    int ax, ay; mouse_raw(&ax, &ay);
    g_cal_raw[i][0] = ax; g_cal_raw[i][1] = ay;
    g_cal_step++;
    if (g_cal_step == 5) {
        /* 左上(0) 与右下(3) 定线性关系；靶心在 64/735 而非屏幕边缘，
           必须先把这条直线外推到 (0,0) 与 (W-1,H-1)，否则整幅画面会被压扁。 */
        int W = gfx_width(), H = gfx_height();
        int rx0 = g_cal_raw[0][0], ry0 = g_cal_raw[0][1];
        int rx1 = g_cal_raw[3][0], ry1 = g_cal_raw[3][1];
        int sx0 = g_cal_sx[0], sy0 = g_cal_sy[0];
        int sx1 = g_cal_sx[3], sy1 = g_cal_sy[3];
        if (rx1 - rx0 < 2000 || ry1 - ry0 < 2000) {
            cal_setmsg("端点异常 重来");
            g_cal_step = 1;
            cal_layout();
        } else {
            int mx0 = rx0 + (int)((long)(rx1 - rx0) * (0     - sx0) / (sx1 - sx0));
            int mx1 = rx0 + (int)((long)(rx1 - rx0) * (W - 1 - sx0) / (sx1 - sx0));
            int my0 = ry0 + (int)((long)(ry1 - ry0) * (0     - sy0) / (sy1 - sy0));
            int my1 = ry0 + (int)((long)(ry1 - ry0) * (H - 1 - sy0) / (sy1 - sy0));
            mouse_cal_set_map(mx0, mx1, my0, my1);
            cal_setmsg("已对齐 点一下返回");
        }
    }
    gfx_damage(full());
    return 1;
}

static void draw_calibrate(void) {
    if (!g_cal_step) return;
    int W = gfx_width(), H = gfx_height();
    gfx_fill((struct gfx_rect){0,0,W,H}, 0x14181E);

    if (g_cal_step >= 1 && g_cal_step <= 4) {
        int i = g_cal_step - 1;
        int cx = g_cal_sx[i], cy = g_cal_sy[i];
        gfx_fill((struct gfx_rect){cx-34,cy-1,68,3}, 0xFFFFFF);
        gfx_fill((struct gfx_rect){cx-1,cy-34,3,68}, 0xFFFFFF);
        gfx_filled_circle(cx, cy, 22, 0xFF3B30);
        gfx_filled_circle(cx, cy, 15, 0xFFFFFF);
        gfx_filled_circle(cx, cy, 8,  0xFF3B30);
    }

    char line[32];
    const char *t1 = "对齐鼠标";
    int n = 0; while (t1[n]) { line[n] = t1[n]; n++; }
    if (g_cal_step <= 4) {
        line[n++] = ' '; line[n++] = (char)('0' + g_cal_step);
        line[n++] = '/'; line[n++] = '4';
    }
    line[n] = 0;
    gfx_text((W - gfx_text_w(line)) / 2, 6, line, 0xFFFFFF, 0xFFFFFFFF);

    const char *hint = (g_cal_step <= 4) ? "把鼠标移到红点并点击" : "已对齐 点一下返回";
    if (g_cal_step <= 4)
        gfx_text((W - gfx_text_w(hint)) / 2, H/2 - 60, hint, 0xE8E8EC, 0xFFFFFFFF);
    else
        gfx_text((W - gfx_text_w(hint)) / 2, H/2 + 150, hint, 0xE8E8EC, 0xFFFFFFFF);

    if (g_cal_msg[0])
        gfx_text((W - gfx_text_w(g_cal_msg)) / 2, H/2 + 110, g_cal_msg, 0x7ED0A0, 0xFFFFFFFF);

    /* 取消按钮 */
    gfx_text(W-44, 8, "取消", 0xFF8A80, 0xFFFFFFFF);
}

static void draw_overlays(void) {
    if (g_cal_step) { draw_calibrate(); return; }   /* 校准层盖住一切 */
    /* 右键上下文菜单：桌面 4 项 / 窗口标题栏 3 项 */
    if (g_ctx_drawn) {
        static const char *const desk_items[4] = {"更改墙纸","打开访达","关于本机","对齐鼠标"};
        static const char *const win_items[3]  = {"关闭窗口","最小化","全屏"};
        const char *const *items = g_ctx_kind ? win_items : desk_items;
        int cnt = g_ctx_kind ? 3 : 4;
        struct gfx_rect m = {g_ctx_x,g_ctx_y,176,cnt*24+8};
        panel_shadow(m, 8);
        gfx_blend_roundrect(m, C_PANEL, 8, 252);
        gfx_rect_draw(m, C_BORDER, 1);
        for (int i=0;i<cnt;i++) {
            int hi = hit((struct gfx_rect){m.x+4,m.y+4+i*24,168,22}, g_mx, g_my);
            if (hi) gfx_roundrect((struct gfx_rect){m.x+4,m.y+4+i*24,168,22}, C_ACCENT, 4);
            gfx_text(m.x+14, m.y+8+i*24, items[i], hi?0xFFFFFF:C_TEXT, 0xFFFFFFFF);
        }
    }
    /* 关于本机面板 */
    if (g_about_show) {
        int W = gfx_width(), H = gfx_height();
        struct gfx_rect m = {W/2-180, H/2-112, 360, 224};
        panel_shadow(m, 12);
        gfx_blend_roundrect(m, C_PANEL, 12, 253);
        gfx_rect_draw(m, C_BORDER, 1);
        draw_apple(m.x+24, m.y+20, C_TEXT);
        gfx_text(m.x+56, m.y+20, "LoongOS", 0x1d1d1f, 0xFFFFFFFF);
        gfx_fill((struct gfx_rect){m.x+24,m.y+52,m.w-48,1}, 0xE0E0E4);
        /* 关于本机：全部现场读 /proc 与帧缓冲实际尺寸，不写死任何数字 */
        if (info_load("/proc/version") >= 0) {
            char ln[72]; int n=0;
            while (g_info[n] && g_info[n] != '\n' && n < 71) { ln[n] = g_info[n]; n++; }
            ln[n]=0;
            gfx_text(m.x+24,m.y+68, ln, C_TEXT, 0xFFFFFFFF);
        } else {
            gfx_text(m.x+24,m.y+68, "/proc/version 不可读", 0xFF3B30, 0xFFFFFFFF);
        }        gfx_text(m.x+24,m.y+92, "裸机内核 · 自研图形桌面", C_TEXT2, 0xFFFFFFFF);
        {
            char sc[32]; int n=0;
            int w=gfx_width(), h=gfx_height();
            char d[8]; int dn=0, v=w;
            while (v>0 && dn<6) { d[dn++]=(char)('0'+v%10); v/=10; }
            for (int i=dn-1;i>=0;i--) sc[n++]=d[i];
            sc[n++]='x';
            dn=0; v=h;
            while (v>0 && dn<6) { d[dn++]=(char)('0'+v%10); v/=10; }
            for (int i=dn-1;i>=0;i--) sc[n++]=d[i];
            sc[n]=0;
            gfx_text(m.x+24,m.y+112, sc, C_TEXT2, 0xFFFFFFFF);
        }
        {
            /* 内存：直接把 /proc/meminfo 里 MemFree 那一行原样搬上来，
               不做数字抽取（少一层解析就少一处出错的可能）。 */
            char mtxt[64]; int n=0;
            const char *pre="内存余量 ";
            while (pre[n] && n < 30) { mtxt[n]=pre[n]; n++; }
            mtxt[n]=0;
            if (info_load("/proc/meminfo") >= 0) {
                int i=0, found=0;
                while (g_info[i]) {
                    if (g_info[i]=='M' && g_info[i+1]=='e' && g_info[i+2]=='m' &&
                        g_info[i+3]=='F' && g_info[i+4]=='r' && g_info[i+5]=='e') {
                        int j=i+6;
                        while (g_info[j] && g_info[j]!='\n' && !(g_info[j]>='0' && g_info[j]<='9')) j++;
                        int q=n;
                        while (g_info[j] && g_info[j]!='\n' && q<60) mtxt[q++]=g_info[j++];
                        mtxt[q]=0; found=1; break;
                    }
                    i++;
                }
                if (!found) { mtxt[n]='-'; mtxt[n+1]=0; }
            } else { mtxt[n]='-'; mtxt[n+1]=0; }
            gfx_text(m.x+24,m.y+132, mtxt, C_TEXT2, 0xFFFFFFFF);
        }        gfx_text(m.x+24,m.y+152,"字体 思源黑体（16px 灰度）", C_TEXT2, 0xFFFFFFFF);
        gfx_text(m.x+24,m.y+196,"点按任意处关闭", 0x8E8E93, 0xFFFFFFFF);
    }
    if (g_ms.spotlight_open) {
        int W=gfx_width();
        /* 先算命中：App 位图 + 计算器结果，决定面板高度 */
        int mask=0, fc=0, cv=0, cval=0;
        mac_spotlight_search(g_spot, &mask, &fc, &cv, &cval);
        int nh=0;
        for (int i=0;i<MA_N;i++) if (mask & (1<<i)) nh++;
        if (nh>4) nh=4;
        spot_scan();                              /* 真去扫文件系统 */
        int nf = g_spot_fcnt;
        int pw = 420, px = W/2 - pw/2, py = 88;
        /* 高度：标题 8+ 输入框 30 + 结果每行 24 + 空态提示 24 + 底部留白 */
        int ph = 78 + nh*24 + nf*24 + (cv?24:0) + (g_spot_n==0 ? 34 : 12);
        /* 252/255：只保留极淡的层次感。之前 246 会把下层窗口文字透出来，
           看起来像面板上叠了幽灵字（没有毛玻璃模糊，纯 alpha 混合兜不住）。 */
        panel_shadow((struct gfx_rect){px,py,pw,ph}, 12);
        gfx_blend_roundrect((struct gfx_rect){px,py,pw,ph}, C_PANEL, 12, 252);
        gfx_rect_draw((struct gfx_rect){px,py,pw,ph}, 0xC8C8CC, 1);
        gfx_text(px+16, py+9, "聚焦搜索", 0x8E8E93, 0xFFFFFFFF);
        /* 输入框：白底圆角 + 放大镜 + 光标（空态显示灰色提示语） */
        struct gfx_rect fr = {px+16, py+28, pw-32, 30};
        gfx_roundrect(fr, 0xFFFFFF, 8);
        gfx_rect_draw(fr, g_spot_n?C_ACCENT:0xD8D8DC, g_spot_n?2:1);
        gfx_filled_circle(fr.x+16, fr.y+13, 5, 0x8E8E93);
        gfx_filled_circle(fr.x+16, fr.y+13, 3, 0xFFFFFF);
        gfx_line(fr.x+20, fr.y+17, fr.x+24, fr.y+21, 0x8E8E93);
        if (g_spot_n > 0) {
            gfx_text(fr.x+38, fr.y+7, g_spot, C_TEXT, 0xFFFFFFFF);
            char sp_pre[24];
            int sc = g_spot_cur;
            if (sc < 0) sc = 0;
            if (sc > g_spot_n) sc = g_spot_n;
            for (int i = 0; i < sc; i++) sp_pre[i] = g_spot[i];
            sp_pre[sc] = 0;
            int tw = gfx_text_w(sp_pre);
            gfx_fill((struct gfx_rect){fr.x+39+tw, fr.y+8, 1, 14}, C_ACCENT);
        } else {
            gfx_text(fr.x+38, fr.y+7, "键入以搜索应用、文件或算式", 0xB0B0B5, 0xFFFFFFFF);
            gfx_fill((struct gfx_rect){fr.x+38, fr.y+8, 1, 14}, C_ACCENT);
        }
        /* 命中列表：图标 + App 中文名 */
        int yy = py+66, shown=0;
        for (int i=0;i<MA_N && shown<nh;i++) if (mask & (1<<i)) {
            struct gfx_rect row = {px+8, yy-4, pw-16, 22};
            if (shown==0) gfx_roundrect(row, 0xEAF3FF, 6);
            draw_app_icon(i, px+18, yy, 16);
            gfx_text(px+44, yy, mac_app_cn(i), C_TEXT, 0xFFFFFFFF);
            if (shown==0) gfx_text(px+pw-76, yy, "回车打开", 0x8E8E93, 0xFFFFFFFF);
            yy += 24; shown++;
        }
        /* 文件结果：路径来自真实 fs */
        for (int i=0;i<nf;i++) {
            struct gfx_rect row = {px+8, yy-4, pw-16, 22};
            int hov = hit(row, g_mx, g_my);
            if (hov) gfx_roundrect(row, 0xF2F2F5, 6);
            gfx_text(px+18, yy, "文件", 0x8E8E93, 0xFFFFFFFF);
            gfx_text(px+48, yy, g_spot_files[i], C_TEXT, 0xFFFFFFFF);
            yy += 24;
        }
        /* 计算器：只含数字与四则符时直接给结果 */
        if (cv) {
            char nb[20]; int k=0, v=cval, neg=0;
            char tmp[12]; int tn=0;
            if (v<0){ neg=1; v=-v; }
            do { tmp[tn++]=(char)('0'+v%10); v/=10; } while (v>0 && tn<11);
            nb[k++]='='; nb[k++]=' ';
            if (neg) nb[k++]='-';
            while (tn>0) nb[k++] = tmp[--tn];
            nb[k]=0;
            gfx_text(px+18, yy, nb, C_ACCENT, 0xFFFFFFFF);
        }
        if (g_spot_n==0) {
            gfx_fill((struct gfx_rect){px+16, py+ph-26, pw-32, 1}, 0xE3E3E7);
            gfx_text(px+16, py+ph-19, "回车打开首个结果 · Esc 关闭", 0xA0A0A6, 0xFFFFFFFF);
        }
    }
    if (!g_menu_drawn) return;
    struct gfx_rect m = menu_rect();
    panel_shadow(m, 8);
    gfx_blend_roundrect(m, C_PANEL, 8, 252);   /* 同 Spotlight：避免透出下层文字 */
    gfx_rect_draw(m, C_BORDER, 1);
    if (g_menu_kind == 1) {
        /* 只保留真能执行的三项：睡眠/重启/关机/锁定需要 ACPI/电源管理，本内核没有，
           强制退出/最近使用也没有实现 —— 宁可不列，不摆点了没反应的假菜单项。 */
        static const char *const items[APPLE_MENU_N] = {"关于本机","系统设置","经典桌面"};
        for (int i=0;i<APPLE_MENU_N;i++) {
            if (i==g_menu_hover) gfx_roundrect((struct gfx_rect){m.x+4,m.y+7+i*26,m.w-8,24}, C_ACCENT, 5);
            if(i==APPLE_ITEM_CLASSIC) gfx_fill((struct gfx_rect){m.x+4,m.y+8+i*26,m.w-8,1},0xD0D0D4);
            u32 fg = (i==g_menu_hover) ? 0xFFFFFF : ((i==APPLE_ITEM_CLASSIC)?C_ACCENT:C_TEXT);
            gfx_text(m.x+14, m.y+10+i*26, items[i], fg, 0xFFFFFFFF);

        }
    } else if (g_menu_kind == 3) {
        int wins[16], n = mac_window_menu_wins(&g_ms, wins, 16);
        for (int i=0;i<n;i++) {
            if (i==g_menu_hover) gfx_roundrect((struct gfx_rect){m.x+4,m.y+6+i*22,m.w-8,20}, C_ACCENT, 4);
            u32 fg = (i==g_menu_hover)?0xFFFFFF:C_TEXT;
            gfx_text(m.x+14, m.y+8+i*22, mac_app_cn(mac_win_app(&g_ms,wins[i])), fg, 0xFFFFFFFF);
        }
        int y = m.y+8+n*22+6;
        gfx_fill((struct gfx_rect){m.x+4,y-4,m.w-8,1},0xD0D0D4);
        static const char *const acts[]={"最小化","全部置于顶层","全屏"};
        for(int i=0;i<3;i++) {
            int hi = (g_menu_hover == n+i);
            if (hi) gfx_roundrect((struct gfx_rect){m.x+4,y-2+i*22,m.w-8,20}, C_ACCENT, 4);
            gfx_text(m.x+14,y+i*22,acts[i], hi?0xFFFFFF:C_TEXT,0xFFFFFFFF);
        }
    } else {
        /* App 菜单：当前段的真实子项 + 右侧快捷键 + 悬停高亮（macOS 手感） */
        const struct m_item *it = seg_items(cur_seg());
        for (int i=0; it[i].name; i++) {
            if (i==g_menu_hover) gfx_roundrect((struct gfx_rect){m.x+4,m.y+6+i*22,m.w-8,20}, C_ACCENT, 4);
            u32 fg = (i==g_menu_hover) ? 0xFFFFFF : C_TEXT;
            gfx_text(m.x+14, m.y+8+i*22, it[i].name, fg, 0xFFFFFFFF);
            if (it[i].key) {
                int kw2 = gfx_text_w(it[i].key);
                gfx_text(m.x+m.w-12-kw2, m.y+8+i*22, it[i].key,
                         (i==g_menu_hover)?0xFFFFFF:0x8E8E93, 0xFFFFFFFF);
            }
        }
    }
}

/* 鼠标是否在可输入文本区（决定光标画箭头还是 I-beam） */
static int top_win_at(int x, int y);   /* 前置声明：mac_redraw 早于命中测试定义 */
static int mouse_over_text(void) {
    if (g_ms.spotlight_open) return 1;
    int wi = top_win_at(g_mx,g_my);
    if (wi < 0) return 0;
    struct mac_win *w = &g_ms.wins[wi];
    struct gfx_rect r = {w->b.x,w->b.y,w->b.w,w->b.h};
    if (w->state==MW_FULL) { r.x=0; r.y=MBAR_H; r.w=gfx_width(); r.h=gfx_height()-MBAR_H; }
    struct gfx_rect c = {r.x+1, r.y+TITLE_H, r.w-2, r.h-TITLE_H-1};
    if (w->app==MA_TERMINAL) return hit(c,g_mx,g_my);
    if (w->app==MA_SAFARI) {
        struct gfx_rect ur = {c.x+48,c.y+31,c.w-130,22};
        return hit(ur,g_mx,g_my);
    }
    return 0;
}

/* 启动台：全屏 App 网格（Dock 图标点开不再是「只换菜单栏、屏幕没反应」）。
   69.0-desk：启动台列出全部可用 App —— 包括经典桌面托管的画板/贪吃蛇/日历/
   监视器/演示/说明/系统信息/关于/文本编辑器（它们不占 Dock 位，从这里进入）。 */
static int launchpad_apps(int *apps) {
    int n=0;
    for (int i=0;i<MA_N;i++) {
        if (i==MA_LAUNCHPAD) continue;                 /* 启动台本身不在自己里面 */
        if (!mac_defs[i].cn[0]) continue;              /* 已下线的占位项（音乐/邮件） */
        if (i==MA_INSTALL && !mac_dock_has(&g_ms,i)) continue; /* 仅安装盘出现 */
        apps[n++]=i;
    }
    return n;
}
static struct gfx_rect launchpad_cell(int k) {
    /* 宽屏自适应列数：800x600 仍为 5 列（老测试坐标不变），1280/1920 铺得更开 */
    int W=gfx_width(), cols=W/160, cw=140, ch=112;
    if (cols<5) cols=5;
    if (cols>8) cols=8;
    int apps[MA_N];
    int n=launchpad_apps(apps);
    int rows=(n + cols - 1)/cols; if (rows<1) rows=1;
    int gx=(W-cols*cw)/2;
    int avail=gfx_height()-MBAR_H-DOCK_H;
    int gy=MBAR_H + (avail-rows*ch)/2;
    if (gy < MBAR_H + 2) gy = MBAR_H + 2;
    return (struct gfx_rect){gx+(k%cols)*cw + 14, gy+(k/cols)*ch, cw-28, 100};
}
static void draw_launchpad(void) {
    if (!g_ms.launchpad_open) return;
    int W=gfx_width(), H=gfx_height();
    gfx_vgrad((struct gfx_rect){0,0,W,H}, 0x1A1A2E, 0x0A0A14);
    gfx_soft_circle(W/2, H/3, H/2, 0x2E4A8A, 80);
    gfx_soft_circle(W*3/4, H*3/4, H/3, 0x4A2E6A, 60);
    int apps[MA_N];
    int n=launchpad_apps(apps);
    for (int k=0;k<n;k++) {
        struct gfx_rect cell = launchpad_cell(k);
        int hov = hit(cell, g_mx, g_my);
        int cx = cell.x + cell.w/2;
        if (hov) gfx_blend_roundrect((struct gfx_rect){cell.x,cell.y-6,cell.w,cell.h+4}, 0xFFFFFF, 14, 30);
        draw_app_icon(apps[k], cx-30, cell.y+4, 60);
        {
            char nb[40];
            const char *nm = fit_text(mac_app_cn(apps[k]), cell.w, nb, (int)sizeof nb);
            gfx_text(cx - gfx_text_w(nm)/2, cell.y+68, nm, hov?0xFFFFFF:0xD8D8E4, 0xFFFFFFFF);
        }
        if (mac_app_running(&g_ms, apps[k]))
            gfx_filled_circle(cx, cell.y+93, 2, 0xFFFFFF);
    }
}

/* 70.0-desk2：统一通知中心（macOS 桌面外壳视图，与经典桌面共用队列） */
static struct gfx_rect mac_notice_bubble(void)
{
    return (struct gfx_rect){gfx_width() - 250, MBAR_H + 8, 240, 38};
}
static struct gfx_rect mac_notice_panel(void)
{
    return (struct gfx_rect){gfx_width() - 310, MBAR_H + 8, 300, 186};
}
static struct gfx_rect mac_notice_clear(void)
{
    struct gfx_rect p = mac_notice_panel();
    return (struct gfx_rect){p.x + p.w - 76, p.y + p.h - 30, 66, 22};
}
static void mac_note_short(char *dst, const char *src, int cap)
{
    int n = 0;
    while (src[n] && n < cap - 1) { dst[n] = src[n]; n++; }
    dst[n] = 0;
}
static void mac_draw_notice(void)
{
    if (!g_notice_panel && !desk_notice_recent((unsigned int)tick)) return;
    if (g_notice_panel) {
        struct gfx_rect p = mac_notice_panel();
        gfx_roundrect((struct gfx_rect){p.x + 3, p.y + 4, p.w, p.h}, 0x9AA0AA, 10);
        gfx_roundrect(p, 0xF6F6F8, 10);
        gfx_rect_draw(p, 0xC8C8CC, 1);
        gfx_text(p.x + 12, p.y + 8, "通知中心", 0x1D1D1F, 0xFFFFFFFF);
        int shown = 0;
        for (int k = g_notice_count - 1; k >= 0 && shown < 5; k--, shown++) {
            int i = (g_notice_head + k) % NOTICE_N;
            char txt[28];
            mac_note_short(txt, g_notices[i].text, sizeof txt);
            gfx_text(p.x + 12, p.y + 32 + shown * 24, txt,
                     g_notices[i].tone == 1 ? 0x1B7A5A : 0x3A3A3C, 0xFFFFFFFF);
        }
        if (g_notice_count == 0)
            gfx_text(p.x + 12, p.y + 44, "暂无通知", 0x8E8E93, 0xFFFFFFFF);
        struct gfx_rect cb = mac_notice_clear();
        gfx_roundrect(cb, 0x2E7BD6, 6);
        gfx_text(cb.x + 18, cb.y + 4, "清空", 0xFFFFFF, 0xFFFFFFFF);
        return;
    }
    struct gfx_rect b = mac_notice_bubble();
    gfx_roundrect((struct gfx_rect){b.x + 2, b.y + 3, b.w, b.h}, 0x9AA0AA, 8);
    gfx_roundrect(b, 0xF6F6F8, 8);
    gfx_rect_draw(b, 0xC8C8CC, 1);
    int i = (g_notice_head + g_notice_count - 1) % NOTICE_N;
    char txt[28];
    mac_note_short(txt, g_notices[i].text, sizeof txt);
    gfx_text(b.x + 10, b.y + 10, txt, 0x1B7A5A, 0xFFFFFFFF);
}
static int mac_notice_click(int x, int y)
{
    if (g_notice_panel) {
        if (hit(mac_notice_clear(), x, y)) { notice_clear(); gfx_damage(notice_panel_rect()); return 1; }
        if (hit(mac_notice_panel(), x, y)) return 1;
        g_notice_panel = 0;
        gfx_damage(notice_panel_rect());
        return 1;
    }
    if (desk_notice_recent((unsigned int)tick) && hit(mac_notice_bubble(), x, y)) {
        desk_notify_panel_toggle();
        gfx_damage(notice_panel_rect());
        return 1;
    }
    return 0;
}

static int md_rect_ov(struct gfx_rect a, struct gfx_rect b) {
    return a.x < b.x + b.w && b.x < a.x + a.w &&
           a.y < b.y + b.h && b.y < a.y + a.h;
}
static void mac_redraw(struct gfx_rect r) {
    u64 pf0 = md_cnt();
    int win_hit = 0;
    for (int i = 0; i < MAC_NWIN; i++) {
        struct mac_win *w = &g_ms.wins[i];
        if (!w->used || w->hidden_by_app || w->state == MW_MIN) continue;
        struct gfx_rect b;
        if (w->state == MW_FULL) b = (struct gfx_rect){0, MBAR_H, gfx_width(), gfx_height() - MBAR_H};
        else b = (struct gfx_rect){w->b.x - 32, w->b.y - 32, w->b.w + 64, w->b.h + 64};
        if (md_rect_ov(r, b)) { win_hit = 1; break; }
    }
    draw_wallpaper();
    u64 pf1 = md_cnt();
    if (md_rect_ov(r, desk_icon_rect())) draw_desktop_icon();
    if (win_hit) draw_windows();
    u64 pf2 = md_cnt();
    if (g_ms.launchpad_open) draw_launchpad(); /* 盖住窗口，但菜单栏与 Dock 仍在其上（与 macOS 一致） */
    if (r.y < MBAR_H + 8) draw_menubar();
    if (!any_fullscreen() && r.y + r.h >= gfx_height() - DOCK_H - 48) draw_dock();
    draw_min_anim();      /* 最小化飞入 Dock：必须画在 Dock 之上，否则会被底板盖住 */
    draw_overlays();
    mac_draw_notice();    /* 70.0-desk2：统一通知中心 */
    /* 光标永远画在最上层；每次脏区重绘都会重画，配合主循环的旧/新脏区登记，
       实现「移动到哪擦到哪、画到哪」，不留拖尾。

       ⚠️ 但 virtio-gpu 下必须**不画**：QEMU 收到 guest 的 UPDATE/MOVE_CURSOR 后，
       会把这个光标当成宿主 overlay 交给 VNC 客户端（dpy_cursor_define +
       dpy_mouse_set），同时把它从 framebuffer 里抠掉。此时 guest 若仍自绘，
       屏幕上就有两个箭头 —— 一个烧在画面里、一个由客户端叠加，客户端一缩放
       或留黑边就错开，正是用户看到的「两个光标不重合」。
       ramfb 没有这条通道（只会让 guest 往内存里画），所以必须继续自绘。 */
    if (!vgpu_ok()) {
        if (mouse_over_text()) gfx_cursor_ibeam(g_mx, g_my);
        else                   gfx_cursor(g_mx, g_my);
    }
    u64 pf3 = md_cnt();
    g_mac_redraw_n++;
    g_mac_wall_cyc += pf1 - pf0;
    g_mac_win_cyc  += pf2 - pf1;
    g_mac_rest_cyc += pf3 - pf2;
}

/* =========================================================================
 * 命中测试
 * ========================================================================= */
static int dock_app_at(int x, int y) {
    int xs[32], apps[32], wins[32];
    int n=dock_items(xs,apps,wins,32);
    for (int i=0;i<n;i++){
        int s=DOCK_ICON, yy=dock_y0();
        if(apps[i]>=0 && wins[i]==-1 && apps[i]==g_hover_dock){ s+=8; yy-=8; }
        if(hit((struct gfx_rect){xs[i]-(s-DOCK_ICON)/2,yy,s,s}, x, y)) return apps[i];
    }
    return -1;
}
static int dock_win_at(int x, int y) {
    int xs[32], apps[32], wins[32];
    int n=dock_items(xs,apps,wins,32);
    for (int i=0;i<n;i++) if(wins[i]>=0)
        if(hit((struct gfx_rect){xs[i],dock_y0(),DOCK_ICON,DOCK_ICON},x,y)) return wins[i];
    return -1;
}
static int top_win_at(int x, int y) {
    int best=-1,bz=-1;
    for(int i=0;i<MAC_NWIN;i++){
        if(!g_ms.wins[i].used||g_ms.wins[i].hidden_by_app)continue;
        if(g_ms.wins[i].state!=MW_NORMAL&&g_ms.wins[i].state!=MW_FULL)continue;
        struct gfx_rect r={g_ms.wins[i].b.x,g_ms.wins[i].b.y,g_ms.wins[i].b.w,g_ms.wins[i].b.h};
        if(g_ms.wins[i].state==MW_FULL){r.x=0;r.y=MBAR_H;r.w=gfx_width();r.h=gfx_height()-MBAR_H;}
        if(!hit(r,x,y))continue;
        if(g_ms.wins[i].z>bz){bz=g_ms.wins[i].z;best=i;}
    }
    return best;
}
/* 标题栏可拖动区（排除三色按钮）。仅普通态可拖；
   全屏态的双击还原另走 is_title_strip()，避免全屏下拖动改乱 b.x/b.y。 */
static int on_titlebar(int wi, int x, int y) {
    struct mac_win *w=&g_ms.wins[wi];
    if(w->state!=MW_NORMAL)return 0;
    return (y>=w->b.y && y<w->b.y+TITLE_H && x>w->b.x+70);
}
/* 标题条区域（普通态与全屏态都算）：双击最大化/还原的命中用 */
static int is_title_strip(int wi, int x, int y) {
    struct mac_win *w=&g_ms.wins[wi];
    if(w->state==MW_FULL) return (y>=MBAR_H && y<MBAR_H+TITLE_H && x>70);
    return on_titlebar(wi,x,y);
}

/* ============================================================================
 * 内容区点击分派（60.0-V）
 * ----------------------------------------------------------------------------
 * 每个可见控件都要能点：Finder 侧边栏/文件、Safari 地址栏/卡片、备忘录列表、
 * 计算器按键、终端输入。命中矩形与绘制共用同一组函数，保证「看到哪就点到哪」。
 * ==========================================================================*/
static void scpy(char *d, const char *s, int cap) {
    int i = 0;
    while (s[i] && i < cap-1) { d[i] = s[i]; i++; }
    d[i] = 0;
}
static int sprefix(const char *s, const char *p) {
    while (*p) { if (*s != *p) return 0; s++; p++; }
    return 1;
}
/* 双击判定：同窗口、同位置（±4px）、500ms 内（真实时间，不依赖帧率） */
static int is_double_click(int wi, int x, int y) {
    u64 dt = md_cnt() - g_click_ct;
    u64 win = md_frq() / 2;
    if (wi != g_click_win || dt > win) return 0;
    if (x-g_click_x < -4 || x-g_click_x > 4) return 0;
    if (y-g_click_y < -4 || y-g_click_y > 4) return 0;
    return 1;
}

/* ---- 计算器：定点 ×1000，避免裸机浮点（FPU 未在早期初始化） ---- */
static long long calc_apply(long long a, long long b, int op) {
    switch (op) {
        case '+': return a + b;
        case '-': return a - b;
        case '*': return (a/1000) * b;
        case '/': return b ? (a*1000)/b : 0;
    }
    return b;
}
static void calc_key(const char *k) {
    if (zeq(k,"AC")) { g_calc_acc=0; g_calc_cur=0; g_calc_op=0; g_calc_fresh=1; g_calc_dec=0; calc_fmt(0,g_calc_text); return; }
    if (zeq(k,"+/-")) { g_calc_cur=-g_calc_cur; calc_fmt(g_calc_cur,g_calc_text); return; }
    if (zeq(k,"%"))   { g_calc_cur/=100; calc_fmt(g_calc_cur,g_calc_text); return; }
    if (zeq(k,".")) {
        if (g_calc_fresh) { g_calc_cur=0; g_calc_fresh=0; g_calc_dec=0; }
        if (!g_calc_dec) g_calc_dec=1;
        calc_fmt(g_calc_cur,g_calc_text); return;
    }
    if (zeq(k,"=")) {
        if (g_calc_op) g_calc_cur = calc_apply(g_calc_acc,g_calc_cur,g_calc_op);
        g_calc_op=0; g_calc_acc=g_calc_cur; g_calc_fresh=1; g_calc_dec=0;
        calc_fmt(g_calc_cur,g_calc_text); return;
    }
    if (k[0]>='0' && k[0]<='9' && !k[1]) {
        int d = k[0]-'0';
        if (g_calc_fresh) { g_calc_cur=(long long)d*1000; g_calc_fresh=0; g_calc_dec=0; }
        else if (g_calc_dec) {
            long long mul = (g_calc_dec==1)?100:(g_calc_dec==2)?10:1;
            g_calc_cur += (long long)d*mul;
            if (g_calc_dec<3) g_calc_dec++;
        } else {
            long long ip = g_calc_cur/1000;
            if (ip < 100000000) g_calc_cur = (ip*10+d)*1000;
        }
        calc_fmt(g_calc_cur,g_calc_text); return;
    }
    if (k[0]=='+'||k[0]=='-'||k[0]=='*'||k[0]=='/') {
        if (g_calc_op) g_calc_cur = calc_apply(g_calc_acc,g_calc_cur,g_calc_op);
        g_calc_acc=g_calc_cur; g_calc_op=k[0]; g_calc_fresh=1; g_calc_dec=0;
        calc_fmt(g_calc_cur,g_calc_text);
    }
}

static void content_click(int wi, struct gfx_rect c, int x, int y) {
    int app = g_ms.wins[wi].app;
    int dbl = is_double_click(wi,x,y);
    g_click_win=wi; g_click_x=x; g_click_y=y; g_click_ct=md_cnt();
    /* 每次点击先清文本焦点，再由实际命中的输入区重新设置，
       避免从 Safari/Notes/Terminal 点到别的 App 时旧焦点残留、按键送错地方 */
    int was_safari_edit = (app == MA_SAFARI && g_safari_edit && g_text_focus == 1);
    int old_safari_scroll = g_safari_scroll;
    g_text_focus=0; g_safari_edit=0;
    g_safari_sel = 0; g_safari_scroll = 0;
    if (app != MA_SAFARI) g_safari_dlpanel = 0;   /* 切走 App 时收起 Safari 下载面板 */
    /* 69.0-desk：经典桌面托管的 App 把内容区点击交给对端（坐标用屏幕绝对坐标，
       与经典 press 的局部坐标口径在 classic_host_click 里换算）。 */
    { int ca = mac2classic(app);
      if (ca >= 0) { classic_host_click(ca, c, x, y); return; } }

    if (app==MA_INSTALL) {
        extern int blk_disk_count(void);
        extern int install_run(int disk);
        int nd = blk_disk_count();
        for (int i=0;i<nd;i++) {
            if (!hit(inst_row(c,i),x,y)) continue;
            g_inst_sel = i; g_inst_armed = 0; g_inst_pct = 0;
            const char *m = "已选择磁盘，点「开始安装」";
            int q=0; while (m[q] && q<79) { g_inst_msg[q]=m[q]; q++; } g_inst_msg[q]=0;
            gfx_damage(full());
            return;
        }
        if (hit((struct gfx_rect){c.x+c.w-206, c.y+c.h-92, 92, 26}, x, y)) {
            (void)blk_disk_count();
            g_inst_armed = 0;
            if (g_inst_sel >= blk_disk_count()) g_inst_sel = -1;
            const char *m = "已重新扫描磁盘"; int q=0;
            while (m[q] && q<79) { g_inst_msg[q]=m[q]; q++; } g_inst_msg[q]=0;
            gfx_damage(full());
            return;
        }
        if (hit((struct gfx_rect){c.x+c.w-104, c.y+c.h-92, 92, 26}, x, y)) {
            if (g_inst_sel < 0) {
                const char *m = "先在左侧选择一个磁盘"; int q=0;
                while (m[q] && q<79) { g_inst_msg[q]=m[q]; q++; } g_inst_msg[q]=0;
            } else if (!g_inst_armed) {
                g_inst_armed = 1;
                const char *m = "再点一次「确认安装」：会清空该磁盘"; int q=0;
                while (m[q] && q<79) { g_inst_msg[q]=m[q]; q++; } g_inst_msg[q]=0;
            } else {
                g_inst_armed = 0;
                int r = install_run(g_inst_sel);
                const char *m;
                if (r == 0) { g_inst_pct = 100; m = "安装完成：MBR / ESP / 数据分区已写入"; }
                else { g_inst_pct = 0;
                    switch (r) {
                        case -10: m="没有可用磁盘"; break;
                        case -11: m="没有安装盘载荷（不是从 ISO 安装盘启动）"; break;
                        case -12: m="磁盘扫描结果为空"; break;
                        case -13: m="磁盘号超出范围，重新扫描后再选"; break;
                        case -1:  m="选盘失败（驱动未响应）"; break;
                        case -2:  m="磁盘太小：ESP 之后至少要 4MB 数据区"; break;
                        case -3:  m="写 MBR 失败"; break;
                        case -4:  m="写 ESP 载荷失败"; break;
                        case -5:  m="格式化数据分区失败"; break;
                        default:  m="安装失败"; break;
                    }
                }
                int q=0; while (m[q] && q<79) { g_inst_msg[q]=m[q]; q++; } g_inst_msg[q]=0;
            }
            gfx_damage(full());
            return;
        }
        return;   /* 安装器别把点击漏给别的 App */
    }

    if (app==MA_FINDER) {
        /* 侧边栏：跳到真实路径（不可达的路径点了不响应，不假装成功） */
        for (int i=0;i<8;i++) {
            if (!hit(finder_side_row(c,i),x,y)) continue;
            (void)finder_enter(FSIDE_PATH[i]);
            return;
        }
        /* 前进/后退：走真实路径历史 */
        if (hit(finder_nav_rect(c,1),x,y)) {
            if (g_fhist_i>0) { g_fhist_i--; (void)finder_load(g_fhist[g_fhist_i]); }
            return;
        }
        if (hit(finder_nav_rect(c,0),x,y)) {
            if (g_fhist_i<g_fhist_n-1) { g_fhist_i++; (void)finder_load(g_fhist[g_fhist_i]); }
            return;
        }
        /* 工具栏右侧四格：切换每行列数（3/4/5/6），原来只是四个不响应的圆角块 */
        {
            int maxp = finder_maxcol(c);
            for (int v=0;v<4;v++) {
                if (!hit((struct gfx_rect){c.x+c.w-96+v*20, c.y+13, 15, 14}, x, y)) continue;
                if (3+v <= maxp) { g_finder_density = v; g_finder_file = -1; g_finder_scroll = 0; }
                return;
            }
        }
        /* 条目：单击选中，双击进入目录 / 用真终端 cat 文件 */
        for (int i=0;i<g_fent_n;i++) {
            struct gfx_rect cell = finder_cell(c,i);
            cell.y -= g_finder_scroll * 92;
            if (cell.y + cell.h <= c.y + 40 || cell.y + cell.h > c.y + c.h - 24) continue;
            if (!hit(cell,x,y)) continue;
            g_finder_file=i;
            if (!dbl) return;
            if (g_fents[i].isdir) {
                char full[128];
                if (path_join(full, (int)sizeof full, g_fpath, g_fents[i].name) >= 0)
                    (void)finder_enter(full);
            } else {
                finder_open_file(g_fents[i].name);
            }
            return;
        }
        return;
    }

    if (app==MA_SAFARI) {
        struct gfx_rect ur = {c.x+48,c.y+31,c.w-130,22};
        /* 标签栏「下载」：展开/收起下载面板 */
        if (hit((struct gfx_rect){c.x+c.w-76, c.y+2, 38, 22}, x, y)) {
            g_safari_dlpanel = !g_safari_dlpanel;
            gfx_damage(full());
            return;
        }
        if (g_safari_dlpanel) {
            struct gfx_rect p = {c.x+c.w-274, c.y+60, 262, 190};
            if (hit(p, x, y)) {
                int row = (y - (p.y + 26)) / 24;
                if (y >= p.y + 26 && row >= 0 && row < 6) {
                    struct br_dl_item items[BR_DL_FILES];
                    int dn = browser_downloads_list(items, BR_DL_FILES);
                    if (row < dn) {
                        char full[180];
                        int n = 0;
                        const char *dp = BR_DL_DIR "/";
                        while (dp[n] && n < 176) { full[n] = dp[n]; n++; }
                        int k = 0;
                        while (items[row].name[k] && n < 178) full[n++] = items[row].name[k++];
                        full[n] = 0;
                        g_safari_dlpanel = 0;
                        safari_go(full);
                    }
                }
                return;
            }
            g_safari_dlpanel = 0;                       /* 点面板外：先关面板，继续正常点击 */
            gfx_damage(full());
        }
        if (hit(ur,x,y)) {
            if (was_safari_edit) {
                /* 已在编辑中：保留当前输入，按点击位置放光标 */
                g_safari_edit=1; g_text_focus=1;
                int len = safari_url_len();
                int target = x - (ur.x + 10) + old_safari_scroll;
                int pos = 0, bx = 0;
                while (pos < len) {
                    int st = u8_step(g_safari_url + pos);
                    char ch[8]; int k = 0;
                    for (int t = 0; t < st && k < 7; t++) ch[k++] = g_safari_url[pos + t];
                    ch[k] = 0;
                    int cw = gfx_text_w(ch);
                    if (target < bx + cw / 2) break;
                    bx += cw; pos += (st > 0 ? st : 1);
                }
                g_safari_caret = pos;
                g_safari_sel = 0;
                g_safari_scroll = old_safari_scroll;
            } else {
                safari_edit_begin();
            }
            return;
        }
        if (x>=c.x+c.w-76 && x<c.x+c.w-52 && y>=c.y+30 && y<c.y+56) {   /* 下载当前页 */
            safari_download(g_safari_path);
            return;
        }
        if (x>=c.x+c.w-46 && x<c.x+c.w-22 && y>=c.y+30 && y<c.y+56) {   /* 刷新：重读/重请求 */
            (void)safari_open(g_safari_path);
            return;
        }
        if (hit((struct gfx_rect){c.x+c.w-36, c.y+2, 24, 22}, x, y)) {
            mac_dispatch(&g_ms, ME_NEWWIN, MA_SAFARI, 0);
            return;
        }
        if (hit((struct gfx_rect){c.x+8, c.y+29, 16, 26}, x, y)) {         /* < 历史后退 */
            if (g_safari_hist_i > 0) {
                g_safari_hist_i--;
                (void)safari_open(g_safari_hist[g_safari_hist_i]);
                scpy(g_safari_url, g_safari_path, (int)sizeof g_safari_url);
            }
            return;
        }
        if (hit((struct gfx_rect){c.x+24, c.y+29, 20, 26}, x, y)) {      /* > 历史前进 */
            if (g_safari_hist_i < g_safari_hist_n-1) {
                g_safari_hist_i++;
                (void)safari_open(g_safari_hist[g_safari_hist_i]);
                scpy(g_safari_url, g_safari_path, (int)sizeof g_safari_url);
            }
            return;
        }
        if (g_safari_err) {                                    /* 错误页的提示路径 */
            for (int i=0;i<5;i++) {
                int yy=c.y+182+i*22;
                if (hit((struct gfx_rect){c.x+36,yy-2,c.w-80,20},x,y)) { safari_go(SP_HINT[i]); return; }
            }
            return;
        }
        {   /* 正文超链接 / 目录项：二进制资源点击直接下载，其余导航 */
            char link[BR_URL_MAX];
            if (browser_content_click(c, x, y, link, (int)sizeof link)) {
                if (browser_link_is_download(link)) safari_download(link);
                else safari_go(link);
                return;
            }
        }
        return;
    }

    if (app==MA_NOTES) {
        for (int i=0;i<g_note_fn;i++) {
            if (!hit((struct gfx_rect){c.x+8,c.y+28+i*28,116,24},x,y)) continue;
            char full[128];
            if (path_join(full,(int)sizeof full,"/home",g_note_files[i]) >= 0) {
                /* 先 note_open（它内部会把 g_note_sel 复位成 -1），再落选中下标，
                   否则列表永远不显示选中态——点得开但看不出点了哪条。 */
                (void)note_open(full);
                g_note_sel = i;
                g_note_msg[0]=0;
            }
            return;
        }
        if (hit((struct gfx_rect){c.x+c.w-84,c.y+8,64,22},x,y)) {
            note_save();
            return;
        }
        if (y >= c.y+56) { g_text_focus=3; g_note_cur = g_note_len < 0 ? 0 : g_note_len; return; }  /* 点正文进入编辑 */
        return;
    }

    if (app==MA_CALC) {
        for (int i=0;i<19;i++)
            if (hit(calc_key_rect(c,i),x,y)) { calc_key(CALC_KEYS[i]); return; }
        return;
    }

    if (app==MA_TERMINAL) { g_text_focus=2; g_safari_edit=0; return; }

    if (app==MA_SETTINGS) {
        for (int i=0;i<5;i++)
            if (hit((struct gfx_rect){c.x,c.y+13+i*30,130,26},x,y)) { g_settings_sel=i; return; }
        if (g_settings_sel==4) {
            int n = fb_res_preset_count();
            for (int i=0;i<n;i++) {
                u32 pw = 0, ph = 0;
                if (fb_res_preset_get(i, &pw, &ph) != 0) continue;
                struct gfx_rect br = {c.x+130+26+(i%2)*166, c.y+66+(i/2)*32, 154, 26};
                if (!hit(br, x, y)) continue;
                if (pw != (u32)gfx_width() || ph != (u32)gfx_height())
                    mac_resize_apply((int)pw, (int)ph);
                else { notice_push("已是当前分辨率", 0); gfx_damage(full()); }
                return;
            }
            return;
        }
        if (g_settings_sel==3) {
            for (int i=0;i<3;i++)
                if (hit((struct gfx_rect){c.x+130+26+i*92,c.y+52,76,52},x,y)) {
                    if (g_wall_idx != i) { g_wall_idx = i; gfx_damage(full()); }
                    return;
                }
        }
        return;
    }

    if (app==MA_PHOTOS) {
        for (int i=0;i<3;i++) {
            if (!hit(img_btn(c,i),x,y)) continue;
            if (i==0) img_open(g_img_path[0] ? g_img_path : "/home/dino.png");
            else if (i==1) { if (g_img_px) g_wall_img = 1; }
            else g_wall_img = 0;
            gfx_damage(full());
            return;
        }
        return;
    }

}

/* 命中测试：菜单栏菜单项，返回菜单类型 */
static int menubar_hit(int x) {
    /* 苹果区 */
    if(x<28) return 1;
    const char *menus[16];
    int n=mac_menu_for_active(&g_ms,menus,16);
    int x0=34+gfx_text_w(mac_app_cn(g_ms.active_app))+18;
    int x1=x0;
    for(int i=0;i<n;i++) x1+=gfx_text_w(zh_menu(menus[i]))+13;
    if(x>=x0 && x<x1) return 2;
    if(x>=320 && x<560) return 3;
    return 0;
}
/* 菜单栏中 x 落在第几段（0 起）；-1 = 不在任何段上 */
static int menubar_seg_at(int x) {
    const char *menus[16];
    int n=mac_menu_for_active(&g_ms,menus,16);
    int x0=34+gfx_text_w(mac_app_cn(g_ms.active_app))+18;
    for(int i=0;i<n;i++){
        int w=gfx_text_w(zh_menu(menus[i]))+13;
        if(x>=x0 && x<x0+w) return i;
        x0+=w;
    }
    return -1;
}

/* 下拉菜单里 y 落在第几行；-1 = 不在菜单内。行高：苹果菜单 26，其余 22 */
static int menu_row_at(int x, int y) {
    if (!g_menu_drawn) return -1;
    struct gfx_rect m = menu_rect();
    if (!hit(m,x,y)) return -1;
    int rel = y - (m.y+8);
    if (rel < 0) return -1;
    return (g_menu_kind==1) ? (rel/26) : (rel/22);
}

/* 右键：桌面 → 更改墙纸/打开访达/关于本机；窗口标题栏 → 关闭/最小化/全屏 */
static void on_right_press(int x, int y) {
    if (g_about_show) { g_about_show=0; gfx_damage(full()); return; }
    if (g_ctx_drawn)  { g_ctx_drawn=0;  gfx_damage(full()); return; }
    if (g_ms.spotlight_open) { mac_dispatch(&g_ms,ME_SPOTLIGHT_TOGGLE,0,0); gfx_damage(spot_panel_rect()); return; }
    if (g_menu_drawn) { g_menu_drawn=0; damage_ui(); gfx_damage(full()); }
    int wi = top_win_at(x,y);
    if (wi >= 0) {
        struct mac_win *w=&g_ms.wins[wi];
        struct gfx_rect r={w->b.x,w->b.y,w->b.w,w->b.h};
        if (w->state==MW_FULL){r.x=0;r.y=MBAR_H;r.w=gfx_width();r.h=gfx_height()-MBAR_H;}
        if (y < r.y || y >= r.y+TITLE_H) return;   /* 内容区右键暂不弹 */
        g_ctx_kind=1; g_ctx_win=wi;
        mac_dispatch(&g_ms,ME_FOCUSWIN,wi,0);
    } else {
        g_ctx_kind=0; g_ctx_win=-1;
    }
    g_ctx_x=x; g_ctx_y=y;
    if (g_ctx_x+176 > gfx_width()-4)  g_ctx_x = gfx_width()-180;
    {
        int mh = (g_ctx_kind ? 3 : 4) * 24 + 8;   /* 桌面多一项「对齐鼠标」 */
        if (g_ctx_y+mh > gfx_height()-4) g_ctx_y = gfx_height()-mh-4;
    }
    if (g_ctx_x < 4) g_ctx_x = 4;
    if (g_ctx_y < MBAR_H) g_ctx_y = MBAR_H;
    g_ctx_drawn=1;
    damage_ui(); gfx_damage(full());
}

/* ---- 菜单里的真实导航动作（不是空点击） ---- */
static void finder_nav(int dir) {
    if (dir < 0) { if (g_fhist_i > 0) { g_fhist_i--; (void)finder_load(g_fhist[g_fhist_i]); } }
    else         { if (g_fhist_i < g_fhist_n-1) { g_fhist_i++; (void)finder_load(g_fhist[g_fhist_i]); } }
}
static void finder_up(void) {
    if (!g_fpath[0] || zeq(g_fpath, "/")) return;
    char up[64]; int last = 0, q = 0;
    for (int i = 0; g_fpath[i] && i < 63; i++) if (g_fpath[i] == '/') last = i;
    if (last <= 0) { up[0] = '/'; up[1] = 0; }
    else { for (; q < last && q < 63; q++) up[q] = g_fpath[q]; up[q] = 0; }
    (void)finder_enter(up);
}
static void safari_nav(int dir) {
    if (dir < 0) {
        if (g_safari_hist_i > 0) { g_safari_hist_i--; (void)safari_open(g_safari_hist[g_safari_hist_i]); }
    } else {
        if (g_safari_hist_i < g_safari_hist_n-1) { g_safari_hist_i++; (void)safari_open(g_safari_hist[g_safari_hist_i]); }
    }
    scpy(g_safari_url, g_safari_path, (int)sizeof g_safari_url);
}
/* 菜单项动作：能真做的在渲染层执行，其余交给逻辑层 */
static void menu_act(int act) {
    switch (act) {
        case MACT_ABOUT: g_about_show = 1; return;
        case MACT_HELP:  (void)safari_open("/home/readme.txt");
                         mac_dispatch(&g_ms, ME_LAUNCH, MA_SAFARI, 0); return;
        case MACT_BACK:    if (g_ms.active_app == MA_SAFARI) safari_nav(-1); else finder_nav(-1); return;
        case MACT_FORWARD: if (g_ms.active_app == MA_SAFARI) safari_nav(1);  else finder_nav(1);  return;
        case MACT_PARENT:  finder_up(); return;
        case MACT_HOME:    safari_go("/home/readme.txt"); return;
        case MACT_QUIT:    /* 退出会一次性销毁该 App 的所有窗口，逻辑层不回传矩形，
                              只靠 damage_ui() 擦不干净（实测窗口底边留一条白块）。
                              退出是低频操作，直接整屏脏区，保证零残影。 */
                           mac_dispatch(&g_ms, ME_MENUCLICK, MACT_QUIT, 0);
                           gfx_damage(full()); return;
        default: mac_dispatch(&g_ms, ME_MENUCLICK, act, 0); return;
    }
}

static void on_press(int x, int y) {
    /* 校准是模态的，先吃掉所有点击 */
    if (cal_press(x, y)) return;
    /* 新的一次按下：先清掉上一次的按钮按下态/拖动候选，避免松手事件丢失后残留 */
    g_press_btn = -1; g_press_title = 0; g_press_dbl = 0;
    g_anim_win = -1;      /* 动画中的窗口按完整矩形命中，先收掉动画免得错位 */
    /* 关于本机面板：点任意处关闭 */
    if (g_about_show) { mac_text_blur(); g_about_show=0; gfx_damage(full()); return; }
    /* 右键上下文菜单优先 */
    if (g_ctx_drawn) {
        mac_text_blur();
        int cnt = g_ctx_kind ? 3 : 4;
        struct gfx_rect m = {g_ctx_x,g_ctx_y,176,cnt*24+8};
        int inside = hit(m,x,y);
        if (inside) {
            int idx = (y-(m.y+4))/24;
            if (g_ctx_kind==0) {
                if (idx==0)      g_wall_idx = (g_wall_idx+1)%3;
                else if (idx==1) mac_dispatch(&g_ms,ME_LAUNCH,MA_FINDER,0);
                else if (idx==2) g_about_show=1;
                else if (idx==3) { cal_begin(); return; }
            } else {
                if (idx==0)      mac_dispatch(&g_ms,ME_CLOSEWIN,g_ctx_win,0);
                else if (idx==1) mac_dispatch(&g_ms,ME_MINWIN,g_ctx_win,0);
                else if (idx==2) mac_dispatch(&g_ms,ME_FULLSCREEN,g_ctx_win,0);
            }
        }
        g_ctx_drawn=0;
        gfx_damage(full());
        if (inside) return;
    }
    /* Spotlight 打开时：点结果行直接打开该 App，点别处关掉面板 */
    if (g_ms.spotlight_open) {
        mac_text_blur();
        int W=gfx_width(), pw=420, px=W/2-pw/2, py=88;
        int mask=0,fc=0,cv=0,cval=0;
        mac_spotlight_search(g_spot,&mask,&fc,&cv,&cval);
        int yy=py+66, shown=0;
        for (int i=0;i<MA_N && shown<4;i++) if (mask & (1<<i)) {
            if (x>=px+8 && x<px+pw-8 && y>=yy-4 && y<yy+18) {
                /* 用 DOCKCLICK 语义：已在运行的 App 要把窗口抬到最前，
                   否则只换菜单栏、屏幕毫无变化（用户会以为没打开） */
                mac_dispatch(&g_ms, ME_DOCKCLICK, i, 0);
                mac_dispatch(&g_ms, ME_SPOTLIGHT_TOGGLE, 0, 0);
                damage_ui(); gfx_damage(full());
                return;
            }
            yy+=24; shown++;
        }
        {
            int fy = py+66 + shown*24;
            for (int i=0;i<g_spot_fcnt;i++) {
                if (x>=px+8 && x<px+pw-8 && y>=fy-4 && y<fy+18) {
                    spot_open_file(i);
                    mac_dispatch(&g_ms, ME_SPOTLIGHT_TOGGLE, 0, 0);
                    gfx_damage(full());
                    return;
                }
                fy += 24;
            }
        }
        mac_dispatch(&g_ms, ME_SPOTLIGHT_TOGGLE, 0, 0);
        gfx_damage(spot_panel_rect());
        return;
    }
    /* 下拉菜单优先吃点击 */
    if (g_menu_drawn) {
        mac_text_blur();
        struct gfx_rect oldmenu = menu_rect();  /* 关闭前先记录，供擦除 */
        /* 点菜单栏上的另一项 → 直接切换菜单，不必先关再点（macOS 手感） */
        if (y < MBAR_H) {
            int m2 = menubar_hit(x);
            if (m2 > 0) {
                if (m2 == g_menu_kind) g_menu_drawn = 0;
                else { g_menu_kind = m2; if(m2==2) g_menu_seg = menubar_seg_at(x); mac_dispatch(&g_ms, ME_MENUOPEN, m2==1?MMS_APPLE:MMS_APP, 0); }
                damage_ui();
                gfx_damage(oldmenu);
                if (g_menu_drawn) gfx_damage(menu_rect());
                return;
            }
        }
        if (g_menu_kind == 1) {
            /* 苹果菜单：按 y 命中各项；最后一项 Classic Desktop → 切到原桌面 */
            struct gfx_rect m={8,MBAR_H,240,APPLE_MENU_N*26+8};
            if(hit(m,x,y)){
                int idx=(y-(m.y+8))/26;
                if (idx==0) { g_about_show=1; }
                else if (idx==1) { mac_dispatch(&g_ms, ME_MENUCLICK, MACT_SETTINGS, 0); }
                else if (idx==APPLE_ITEM_CLASSIC) { g_goto_classic=1; }
            }
        } else if (g_menu_kind == 3) {
            struct gfx_rect m = menu_rect();
            if(hit(m,x,y)){
                int wins[16],n=mac_window_menu_wins(&g_ms,wins,16);
                int yy=y-(m.y+8);
                if(yy>=0&&yy<n*22) mac_dispatch(&g_ms,ME_MENUCLICK,MACT_FOCUSWIN,wins[yy/22]);
                else{
                    int by=yy-(n*22+6);
                    if(by>=0&&by<22)mac_dispatch(&g_ms,ME_MENUCLICK,MACT_MINIMIZE,0);
                    else if(by>=22&&by<44)mac_dispatch(&g_ms,ME_MENUCLICK,MACT_FRONTALL,0);
                    else if(by>=44&&by<66)mac_dispatch(&g_ms,ME_MENUCLICK,MACT_FULLSCREEN,0);
                }
            }
        } else if (g_menu_kind == 2) {
            /* App 菜单：按行号取子项，映射到 mac_dispatch 的菜单动作 */
            struct gfx_rect m = menu_rect();
            if (hit(m,x,y)) {
                int idx = (y-(m.y+8))/22;
                const struct m_item *it = seg_items(cur_seg());
                int n = 0; while (it[n].name) n++;
                if (idx>=0 && idx<n && it[idx].act>0)
                    menu_act(it[idx].act);
            }
        }
        g_menu_drawn=0; damage_ui(); gfx_damage(oldmenu);  /* 擦掉旧下拉框 */
        /* 点在菜单框内的空白/分隔线上 → 吃掉这次点击，不穿透到底下窗口；
           点在菜单外 → 只关菜单，这次点击继续按普通点击处理（否则点 Dock 或
           窗口的第一下永远「没反应」，用户会以为界面卡了）。 */
        if (x>=oldmenu.x && x<oldmenu.x+oldmenu.w && y>=oldmenu.y && y<oldmenu.y+oldmenu.h) return;
    }
    /* 菜单栏 */
    if (y < MBAR_H) {
        mac_text_blur();
        int m=menubar_hit(x);
        if(m){ g_menu_drawn=1; g_menu_kind=m; if(m==2) g_menu_seg=menubar_seg_at(x); mac_dispatch(&g_ms,ME_MENUOPEN,m==1?MMS_APPLE:MMS_APP,0); }
        else if(x>=gfx_width()-150) mac_dispatch(&g_ms,ME_SPOTLIGHT_TOGGLE,0,1);
        damage_ui(); if(m) gfx_damage(menu_rect()); return;  /* 绘制新下拉框 */
    }
    /* Dock（全屏时不画也不吃点击，底部整条让给全屏窗口） */
    if (!any_fullscreen() && y >= gfx_height()-DOCK_H) {
        mac_text_blur();
        int wi=dock_win_at(x,y);
        if(wi>=0){ mac_dispatch(&g_ms,ME_DOCKRESTORE,wi,0); damage_ui(); return; }
        int a=dock_app_at(x,y);
        if(a==MA_LAUNCHPAD){
            mac_dispatch(&g_ms,ME_LAUNCHPAD,0,0);           /* 开/关启动台 */
            damage_ui(); gfx_damage(full()); return;
        }
        if(a>=0){
            mac_dispatch(&g_ms,ME_DOCKCLICK,a,0);
            if (g_ms.launchpad_open) mac_dispatch(&g_ms,ME_LAUNCHPAD,0,0);
            damage_ui(); gfx_damage(full()); return;
        }
        damage_ui(); return;
    }
    /* 桌面图标：双击图片图标 → 解码该文件并打开图片查看器 */
    if (!g_ms.launchpad_open && top_win_at(x,y) < 0 && hit(desk_icon_rect(), x, y)) {
        mac_text_blur();
        u64 dt = md_cnt() - g_desk_ct, win = md_frq() * 9 / 10;
        int dbl = (dt <= win) &&
                  (x - (int)g_desk_x >= -6) && (x - (int)g_desk_x <= 6) &&
                  (y - (int)g_desk_y >= -6) && (y - (int)g_desk_y <= 6);
        g_desk_ct = md_cnt(); g_desk_x = (u64)x; g_desk_y = (u64)y;
        if (dbl) {
            img_open("/home/dino.png");
            mac_dispatch(&g_ms, ME_DOCKCLICK, MA_PHOTOS, 0);
            damage_ui(); gfx_damage(full());
        }
        return;
    }
    /* 启动台：点图标启动并收起，点空白收起 */
    if (g_ms.launchpad_open) {
        mac_text_blur();
        int apps[MA_N];
        int n=launchpad_apps(apps);
        for (int k=0;k<n;k++) {
            if (!hit(launchpad_cell(k), x, y)) continue;
            mac_dispatch(&g_ms, ME_DOCKCLICK, apps[k], 0);
            mac_dispatch(&g_ms, ME_LAUNCHPAD, 0, 0);
            damage_ui(); gfx_damage(full()); return;
        }
        mac_dispatch(&g_ms, ME_LAUNCHPAD, 0, 0);
        gfx_damage(full()); return;
    }
    /* 窗口 */
    int wi=top_win_at(x,y);
    if (wi<0){
        mac_text_blur();
        mac_dispatch(&g_ms,ME_CLICKDESKTOP,0,0); damage_ui(); return;
    }
    struct gfx_rect r={g_ms.wins[wi].b.x,g_ms.wins[wi].b.y,g_ms.wins[wi].b.w,g_ms.wins[wi].b.h};
    if(g_ms.wins[wi].state==MW_FULL){r.x=0;r.y=MBAR_H;r.w=gfx_width();r.h=gfx_height()-MBAR_H;}
    /* 记录旧矩形（含阴影）——关闭/最小化/全屏后该窗口可能消失或变形，
       damage_ui() 只登记当前仍可见的窗口，旧区域必须显式登记才能擦掉残影。 */
    struct gfx_rect oldwin = r;
    /* 右下角缩放热区（18x18）：优先于标题栏/内容判断 */
    if (g_ms.wins[wi].state==MW_NORMAL && x>=r.x+r.w-18 && x<r.x+r.w && y>=r.y+r.h-18 && y<r.y+r.h) {
        mac_text_blur();
        g_resize_win=wi; g_resize_ox=r.w; g_resize_oy=r.h;
        mac_dispatch(&g_ms,ME_FOCUSWIN,wi,0);
        damage_pad(oldwin,WIN_PAD); damage_ui();
        return;
    }
    if (y < r.y+TITLE_H) {
        mac_text_blur();
        int tb = traffic_hit(r.x, r.y, x, y);
        if (tb >= 0) {
            /* 交通灯：按下只记状态 + 变暗，松手时才执行（按下去再拖走可以反悔）。
               点非活动窗口的按钮先把该 App 激活 —— 否则关掉窗口后菜单栏还挂着
               别的 App，看起来像「关错了」。 */
            if (wi != g_ms.focused_win) mac_dispatch(&g_ms,ME_FOCUSWIN,wi,0);
            g_press_win = wi; g_press_btn = tb;
            g_drag_win = -1;
            damage_pad(oldwin,WIN_PAD); damage_ui();
            return;
        }
        int dbl = is_double_click(wi,x,y);
        g_click_win=wi; g_click_x=x; g_click_y=y; g_click_ct=md_cnt();
        mac_dispatch(&g_ms,ME_FOCUSWIN,wi,0);
        if (is_title_strip(wi,x,y)) {
            /* 只记「拖动候选」：移动超过 3px 才真正开始拖。
               以前按下即拖动，点一下标题栏手抖 1px 窗口就跑了，还顺手把
               双击判定作废（g_click_win=-2）—— 双击时灵时不灵的元凶。
               双击也推迟到松手且没拖动时才执行：想拖窗但按得快时，
               不会在按下的瞬间被判定成「双击最大化」。 */
            g_press_win = wi; g_press_title = 1; g_press_btn = -1;
            g_press_dbl = dbl;
            g_press_dx = x - g_ms.wins[wi].b.x;
            g_press_dy = y - g_ms.wins[wi].b.y;
        }
    } else {
        mac_dispatch(&g_ms,ME_FOCUSWIN,wi,0);
        /* 内容区：交给对应 App 的命中分派（侧边栏/地址栏/按键/终端…） */
        struct gfx_rect cr = {r.x+1, r.y+TITLE_H, r.w-2, r.h-TITLE_H-1};
        content_click(wi, cr, x, y);
    }
    damage_pad(oldwin,WIN_PAD);   /* ★ 擦掉旧窗口/按钮区域，杜绝关闭残影 */
    damage_ui();
}

/* =========================================================================
 * 主循环
 * ========================================================================= */
/* 69.0-desk：应用状态初始化独立于「进入 mac 桌面外壳」。
   经典桌面托管访达/Safari/备忘录/图片时同样需要这套状态，但绝不能调
   macdesktop_run()：那会换掉整套外壳（壁纸/菜单栏/Dock/窗口管理）。 */
static void mac_core_init(void)
{
    if (g_core_inited) return;
    g_core_inited = 1;
    mac_init(&g_ms);
    mac_set_screen(&g_ms, gfx_width(), gfx_height());   /* 逻辑层据屏幕尺寸夹窗口 */
    { extern int install_media_present(void);
      if (install_media_present()) mac_dispatch(&g_ms, ME_DOCKADD, MA_INSTALL, 0); }
    img_open("/home/dino.png");                         /* 桌面图标/壁纸/图片查看器共用 */
    (void)finder_load("/");                             /* Finder 首屏 = 真实根目录 */
    g_fhist_i = 0; g_fhist_n = 1;
    { int q=0; while(g_fpath[q] && q<63){ g_fhist[0][q]=g_fpath[q]; q++; } g_fhist[0][q]=0; }
    safari_open("/home/readme.txt");                    /* Safari 首屏 = 真实文件内容 */
    g_safari_url[0] = 0;
    safari_go("/home/readme.txt");
    (void)note_rescan();
    (void)note_open("/home/notes.txt");
}

/* 文本输入焦点（Safari 地址栏 / 备忘录正文 / 终端）统一处理：
   mac 桌面主循环与经典桌面托管共用，避免两份逻辑漂移。返回 1=已消费。 */
/* 70.0-desk2：共享剪贴板（Ctrl+C=3 / Ctrl+V=22）在 mac 文本焦点中的统一处理 */
static int mac_clip_key(int c)
{
    if (c != 3 && c != 22) return 0;
    if (g_text_focus == 1) {
        if (c == 3) { clip_copy(g_safari_url, -1); notice_push("已复制地址栏", 0); }
        else if (c == 22) {
            if (g_clip_len > 0) {
                char ins[BR_URL_MAX];
                int n = 0;
                for (int i = 0; i < g_clip_len && n < BR_URL_MAX - 1; i++) {
                    unsigned char ch = (unsigned char)g_clip_buf[i];
                    if (safari_url_char_ok(ch)) ins[n++] = (char)ch;
                }
                if (n > 0) safari_url_insert(ins, n);   /* 替换全选/插入光标处 */
                notice_push("已粘贴到地址栏", 0);
            }
        }
        return 1;
    }
    if (g_text_focus == 3) {
        if (c == 3) { clip_copy(g_note_buf, g_note_len); notice_push("已复制备忘录", 0); }
        else if (g_clip_len > 0) {
            note_insert(g_clip_buf, g_clip_len);
            notice_push("已粘贴到备忘录", 0);
        }
        return 1;
    }
    if (g_text_focus == 2) {
        if (c == 3) { clip_copy(gfxterm_line(), -1); notice_push("已复制终端输入行", 0); }
        else if (g_clip_len > 0) { gfxterm_paste(g_clip_buf); notice_push("已粘贴到终端", 0); }
        return 1;
    }
    return 0;
}

static int mac_text_key(const struct kbd_ev *ev)
{
    if (!ev) return 0;
    if (ev->code == KEV_CHAR && mac_clip_key(ev->ch)) return 1;
    if (g_text_focus == 1) {
        /* Safari 地址栏 */
        if (ev->code == KEV_ESC) { safari_edit_cancel(); return 1; }
        if (ev->code == KEV_ENTER) {
            char path[BR_URL_MAX];
            int n = 0;
            while (g_safari_url[n] && n < BR_URL_MAX - 1) { path[n] = g_safari_url[n]; n++; }
            path[n] = 0;
            int a = 0, b = n;
            while (a < b && (path[a] == ' ' || path[a] == '\t')) a++;
            while (b > a && (path[b-1] == ' ' || path[b-1] == '\t')) b--;
            if (b > a) {
                char clean[BR_URL_MAX];
                int k = 0;
                for (int i = a; i < b; i++) clean[k++] = path[i];
                clean[k] = 0;
                safari_go(clean);                 /* 地址栏是真实路径/URL */
                safari_edit_end();
            } else {
                safari_edit_cancel();             /* 空回车：不导航，恢复原地址 */
            }
            return 1;
        }
        if (ev->code == KEV_BACKSPACE) { safari_url_backspace(); return 1; }
        if (ev->code == KEV_DELETE)    { safari_url_delete(); return 1; }
        if (ev->code == KEV_LEFT) {
            if (g_safari_sel) { g_safari_sel = 0; g_safari_caret = 0; }
            else if (ev->mods & KEV_MOD_ALT) g_safari_caret = safari_prev_word(g_safari_caret);
            else g_safari_caret = safari_prev_cp(g_safari_caret);
            return 1;
        }
        if (ev->code == KEV_RIGHT) {
            if (g_safari_sel) { g_safari_sel = 0; g_safari_caret = safari_url_len(); }
            else if (ev->mods & KEV_MOD_ALT) g_safari_caret = safari_next_word(g_safari_caret);
            else g_safari_caret = safari_next_cp(g_safari_caret);
            return 1;
        }
        if (ev->code == KEV_HOME) { g_safari_sel = 0; g_safari_caret = 0; return 1; }
        if (ev->code == KEV_END)  { g_safari_sel = 0; g_safari_caret = safari_url_len(); return 1; }
        if (ev->code == KEV_UP || ev->code == KEV_DOWN) return 1;  /* 地址栏暂不做历史回溯 */
        if (ev->code == KEV_CHAR) {
            int c = ev->ch;
            if (c == 1) { g_safari_sel = 1; g_safari_caret = safari_url_len(); return 1; }  /* Ctrl+A */
            if (c == 5) { g_safari_sel = 0; g_safari_caret = safari_url_len(); return 1; }  /* Ctrl+E */
            if (c == 2) {                                                                  /* Ctrl+B */
                if (g_safari_sel) { g_safari_sel = 0; g_safari_caret = 0; }
                else g_safari_caret = safari_prev_cp(g_safari_caret);
                return 1;
            }
            if (c == 6) {                                                                  /* Ctrl+F */
                if (g_safari_sel) { g_safari_sel = 0; g_safari_caret = safari_url_len(); }
                else g_safari_caret = safari_next_cp(g_safari_caret);
                return 1;
            }
            if (c == 11) {                                                                 /* Ctrl+K 删到行尾 */
                if (g_safari_sel) { g_safari_url[0] = 0; g_safari_caret = 0; g_safari_sel = 0; }
                else g_safari_url[g_safari_caret] = 0;
                return 1;
            }
            if (c == 21) { g_safari_url[0] = 0; g_safari_caret = 0; g_safari_sel = 0; return 1; } /* Ctrl+U */
            if (c == 23) { safari_delete_word(); return 1; }                                /* Ctrl+W */
            if (safari_url_char_ok((unsigned char)c)) {
                char ch = (char)c;
                safari_url_insert(&ch, 1);
                return 1;
            }
            return 1;
        }
        return 1;
    }
    if (g_text_focus == 3) {
        /* 备忘录：多行带插入点编辑 */
        if (ev->code == KEV_ESC) { g_text_focus = 0; return 1; }
        switch (ev->code) {
        case KEV_CHAR: {
            int c = ev->ch;
            if (c == 1)  { g_note_cur = 0; return 1; }                                 /* Ctrl+A 行首 */
            if (c == 5)  { g_note_cur = g_note_len; return 1; }                        /* Ctrl+E 文末 */
            if (c == 2)  { g_note_cur = note_prev_cp(g_note_cur); return 1; }          /* Ctrl+B */
            if (c == 6)  { g_note_cur = note_next_cp(g_note_cur); return 1; }          /* Ctrl+F */
            if (c == 21) { note_delete(note_line_start(g_note_cur), g_note_cur); return 1; } /* Ctrl+U */
            if (c == 11) { note_delete(g_note_cur, note_line_end(g_note_cur)); return 1; }   /* Ctrl+K */
            if (c == 23) {                                                              /* Ctrl+W 删前词 */
                int e = g_note_cur, b2 = e;
                while (b2 > 0 && g_note_buf[b2-1] == ' ') b2--;
                while (b2 > 0 && g_note_buf[b2-1] != ' ' && g_note_buf[b2-1] != '\n') b2--;
                if (b2 < e) note_delete(b2, e);
                return 1;
            }
            note_key((char)c);
            return 1;
        }
        case KEV_ENTER: { char nl = '\n'; note_insert(&nl, 1); return 1; }
        case KEV_BACKSPACE:
            if (g_note_cur > 0) note_delete(note_prev_cp(g_note_cur), g_note_cur);
            return 1;
        case KEV_DELETE:
            if (g_note_cur < g_note_len) note_delete(g_note_cur, note_next_cp(g_note_cur));
            return 1;
        case KEV_LEFT: g_note_cur = note_prev_cp(g_note_cur); return 1;
        case KEV_RIGHT: g_note_cur = note_next_cp(g_note_cur); return 1;
        case KEV_UP: note_move_vert(-1); return 1;
        case KEV_DOWN: note_move_vert(1); return 1;
        case KEV_HOME: g_note_cur = note_line_start(g_note_cur); return 1;
        case KEV_END: g_note_cur = note_line_end(g_note_cur); return 1;
        case KEV_PGUP: g_note_scroll -= 5; if (g_note_scroll < 0) g_note_scroll = 0; return 1;
        case KEV_PGDN: g_note_scroll += 5; return 1;
        case KEV_TAB: { char sp = ' '; note_insert(&sp, 1); return 1; }
        default: return 1;
        }
    }
    if (g_text_focus == 2) {
        /* 真终端：Esc 退回桌面焦点，其余按键/编辑交给 gfxterm 的行编辑器 */
        if (ev->code == KEV_ESC) { g_text_focus = 0; return 1; }
        gfxterm_key_ev(ev);
        return 1;
    }
    return 0;
}

/* 聚焦搜索（Spotlight）的按键处理：可插入点编辑，不再只能末尾追加 */
static void mac_spotlight_key(const struct kbd_ev *ev)
{
    if (g_spot_cur < 0) g_spot_cur = 0;
    if (g_spot_cur > g_spot_n) g_spot_cur = g_spot_n;
    if (ev->code == KEV_ESC) {
        mac_dispatch(&g_ms, ME_SPOTLIGHT_TOGGLE, 0, 0);
        gfx_damage(spot_panel_rect());
        return;
    }
    if (ev->code == KEV_ENTER) {
        int mask = 0, fc = 0, cv = 0, cval = 0;
        int launched = 0;
        mac_spotlight_search(g_spot, &mask, &fc, &cv, &cval);
        if (mask) {
            int app = 0;
            while (app < MA_N && !(mask & (1 << app))) app++;
            if (app < MA_N) { mac_dispatch(&g_ms, ME_LAUNCH, app, 0); launched = 1; }
        } else if (g_spot_fcnt > 0) {
            spot_open_file(0); launched = 1;
        }
        mac_dispatch(&g_ms, ME_SPOTLIGHT_TOGGLE, 0, 0);
        g_spot_n = 0; g_spot[0] = 0; g_spot_cur = 0;
        if (launched) { damage_ui(); gfx_damage(full()); }
        else gfx_damage(spot_panel_rect());
        return;
    }
    int changed = 1;
    if (ev->code == KEV_CHAR) {
        int c = ev->ch;
        if (c == 1) g_spot_cur = 0;
        else if (c == 5) g_spot_cur = g_spot_n;
        else if (c == 2) { if (g_spot_cur > 0) g_spot_cur--; }
        else if (c == 6) { if (g_spot_cur < g_spot_n) g_spot_cur++; }
        else if (c == 21) { g_spot_n = 0; g_spot[0] = 0; g_spot_cur = 0; }
        else if (c == 11) { g_spot[g_spot_cur] = 0; g_spot_n = g_spot_cur; }
        else if (c >= 32 && c < 127) {
            if (g_spot_n < 23) {
                for (int i = g_spot_n; i >= g_spot_cur; i--) g_spot[i + 1] = g_spot[i];
                g_spot[g_spot_cur++] = (char)c;
                g_spot_n++;
            }
        }
    } else if (ev->code == KEV_BACKSPACE) {
        if (g_spot_cur > 0) {
            for (int i = g_spot_cur; i <= g_spot_n; i++) g_spot[i - 1] = g_spot[i];
            g_spot_cur--; g_spot_n--;
        }
    } else if (ev->code == KEV_DELETE) {
        if (g_spot_cur < g_spot_n) {
            for (int i = g_spot_cur + 1; i <= g_spot_n; i++) g_spot[i - 1] = g_spot[i];
            g_spot_n--;
        }
    } else if (ev->code == KEV_LEFT) { if (g_spot_cur > 0) g_spot_cur--; }
    else if (ev->code == KEV_RIGHT) { if (g_spot_cur < g_spot_n) g_spot_cur++; }
    else if (ev->code == KEV_HOME) g_spot_cur = 0;
    else if (ev->code == KEV_END) g_spot_cur = g_spot_n;
    else changed = 0;
    if (changed) gfx_damage(spot_panel_rect());
}

void macdesktop_run(void) {
    /* 无帧缓冲时打印与原 desktop 完全相同的日志：golden 基线逐字一致（零扰动）。
       golden 环境刻意不挂 ramfb，桌面优雅降级为串口 shell，此处必须原样输出。 */
    if (!gfx_ready()) { kputs("[desktop] 无帧缓冲，保持串口 shell\n"); return; }
    kputs("[desk] 帧缓冲就绪，进入 macOS 桌面\n");
    gfx_take_screen();
    gfx_set_redraw(mac_redraw);
    mac_core_init();
    gfxterm_init();              /* 真终端：历史缓冲 + uart 输出捕获（每次进入都要重建） */
    if (!g_inited) {
        /* 60.0-T：默认只开一个完整 Finder 窗口，居中摆放。
           之前三窗等距阶梯叠放，每个都被盖住大半，像折叠卡片/示意图。
           真机 macOS 开机是干净桌面；其余 App 靠 Dock 点击打开。 */
        mac_dispatch(&g_ms, ME_LAUNCH, MA_FINDER, 0);
        for(int i=0;i<MAC_NWIN;i++){
            if(!g_ms.wins[i].used || g_ms.wins[i].app != MA_FINDER) continue;
            g_ms.wins[i].b.w=560; g_ms.wins[i].b.h=380;
            g_ms.wins[i].b.x=(gfx_width()-g_ms.wins[i].b.w)/2;
            g_ms.wins[i].b.y=(gfx_height()-g_ms.wins[i].b.h)/2 - 10;
        }
        g_mx=gfx_width()/2; g_my=gfx_height()/2;
        /* 同步动画基线：开机的 Finder 直接呈现，不播「弹出」缩放
           （既有判据在串口就绪后立即截图，66ms 的缩放会让窗口尺寸采样对不上） */
        for (int i=0;i<MAC_NWIN;i++) {
            g_prev_used[i]=g_ms.wins[i].used;
            g_prev_state[i]=g_ms.wins[i].state;
            g_prev_b[i]=g_ms.wins[i].b;
        }        g_inited=1;
    }
    g_mac_frq = (u32)md_frq();
    gfx_damage(full());
    gfx_present();
    kputs("[macdesktop] macOS 风格桌面已就绪\n");
    kputs("[macdesktop] 点菜单栏/Dock/窗口；拖标题栏移动；红黄绿=关/最小化/全屏（按下变暗、松手才生效）\n");
    kputs("[macdesktop] Ctrl+Tab 切 App，空格聚焦搜索，q 退出\n");

    /* 64.0-pw：接入与经典桌面一致的事件驱动休眠状态机（g_desktop_active /
       timer_set_wake_hz / wfi）。此前本循环每轮都空转轮询键鼠并 gfx_present，
       TCG 下静置实测烧掉 50% 单核；现在无输入/无脏区时进入 wfi，并按空闲时长
       在 1000Hz(活跃) → 250Hz(过渡) → 120Hz(深度) 三档自适应降唤醒频率。
       tick 由物理 cntpct 结算，10Hz 软件节拍不随唤醒档位漂移。 */
    #define MD_WAKE_ACTIVE_HZ 1000
    #define MD_WAKE_IDLE_HZ    250
    #define MD_WAKE_DEEP_HZ    120
    g_desktop_active = 1;
    timer_set_wake_hz(MD_WAKE_ACTIVE_HZ);
    u32 md_cur_wake = MD_WAKE_ACTIVE_HZ;
    u64 md_last_input_tick = tick;
    u64 md_last_tick = tick;

    for (;;) {
        int md_activity = 0, md_real_input = 0;
        usb_kbd_poll();
        if (desktop_ring_peek_uart()) break;
        if (desktop_exit_requested()) break;
        if (tick != md_last_tick) {
            md_last_tick = tick;
            smp_tick_inc();
            net_poll();
            /* 69.0-desk：macOS 窗口里托管的贪吃蛇同样每 3 tick 走一步
               （只在该 App 有未最小化窗口时推进），让它在当前桌面里完整可玩。 */
            if (tick % 3 == 0) {
                for (int i = 0; i < MAC_NWIN; i++) {
                    struct mac_win *w = &g_ms.wins[i];
                    if (!w->used || w->hidden_by_app || w->app != MA_CL_SNAKE) continue;
                    if (w->state != MW_MIN && classic_host_tick(A_SNAKE)) {
                        damage_window(w);
                        md_activity = 1;
                    }
                    break;
                }
            }
        }
        /* 真终端：光标相位按真实毫秒推进；历史缓冲有新输出时才登记终端窗口脏区
           （gfxterm_dirty() 读即清），长命令滚动不会整屏重绘。 */
        if ((g_clock_tick & 7) == 0) {
            u64 tf = md_frq(); u64 tms = tf / 1000; if (!tms) tms = 1;
            gfxterm_blink(md_cnt() / tms);
        }
        if (gfxterm_dirty()) {
            term_damage_all();
            md_activity = 1;
        }
        /* 菜单栏时钟：每 64 帧读一次 RTC，分钟变化才登记菜单栏右侧脏区。
           不进这里的话时间会停在进桌面那一刻，看着就像一张假图。 */
        if ((++g_clock_tick & 63) == 0) {
            int mo = -1;
            u64 ep = rtc_now();
            if (ep) { int yy,mm,dd,hh,mi,ss,wd; rtc_breakdown(ep,&yy,&mm,&dd,&hh,&mi,&ss,&wd); mo = hh*60+mi; }
            if (mo != g_clock_min) {
                g_clock_min = mo;
                gfx_damage((struct gfx_rect){gfx_width()-150,0,150,MBAR_H});
                md_activity = 1;
            }
        }
        struct kbd_ev ev;
        while (kbd_ev_next(&ev)) {
            md_activity = 1; md_real_input = 1;
            /* 70.0-desk2：Ctrl+N 切换统一通知面板（与经典桌面共用） */
            if (ev.code == KEV_CHAR && ev.ch == 14) {
                desk_notify_panel_toggle();
                gfx_damage(notice_panel_rect());
                continue;
            }
            if (g_ms.launchpad_open) {
                if (ev.code == KEV_ESC) { mac_dispatch(&g_ms, ME_LAUNCHPAD, 0, 0); gfx_damage(full()); }
                continue;
            }
            /* 聚焦搜索打开时键盘先喂给它：可编辑、退格、方向键、回车执行、Esc 关闭 */
            if (g_ms.spotlight_open) {
                mac_spotlight_key(&ev);
                continue;
            }
            /* 文本输入焦点：Safari 地址栏 / 备忘录 / 终端（统一走 mac_text_key） */
            if (mac_text_key(&ev)) { damage_focus_win(); continue; }
            /* Safari 快捷键：Ctrl+S / Ctrl+D 下载当前页；Esc 关闭下载面板 */
            if (g_ms.focused_win >= 0 && g_ms.wins[g_ms.focused_win].used &&
                g_ms.wins[g_ms.focused_win].app == MA_SAFARI && g_text_focus == 0) {
                if (ev.code == KEV_CHAR && (ev.ch == 19 || ev.ch == 4) && !g_safari_edit) {
                    safari_download(g_safari_path);
                    continue;
                }
                if (ev.code == KEV_ESC && g_safari_dlpanel) {
                    g_safari_dlpanel = 0;
                    damage_focus_win();
                    continue;
                }
            }
            /* Safari 键盘滚动：方向键/PgUp/PgDn 翻页（滚轮之外另一条可靠输入路径） */
            if (g_ms.focused_win >= 0 && g_ms.wins[g_ms.focused_win].used &&
                g_ms.wins[g_ms.focused_win].app == MA_SAFARI) {
                if (ev.code == KEV_UP || ev.code == KEV_PGUP) {
                    browser_scroll(ev.code == KEV_PGUP ? -24 : -6);
                    damage_focus_win();
                    continue;
                }
                if (ev.code == KEV_DOWN || ev.code == KEV_PGDN) {
                    browser_scroll(ev.code == KEV_PGDN ? 24 : 6);
                    damage_focus_win();
                    continue;
                }
            }
            /* 69.0-desk：mac 窗口里托管的经典 App（画板/贪吃蛇/日历/文本编辑器…）
               有键盘回调时，聚焦期间所有键先交给它，桌面热键不抢（与经典桌面一致）。 */
            if (g_ms.focused_win >= 0 && g_ms.wins[g_ms.focused_win].used &&
                g_ms.wins[g_ms.focused_win].app >= MA_CLASSIC_FIRST) {
                int ca = mac2classic(g_ms.wins[g_ms.focused_win].app);
                if (ca >= 0 && classic_host_key_ev(ca, &ev)) {
                    damage_focus_win();
                    continue;
                }
            }
            /* 桌面热键只对普通字符生效 */
            if (ev.code != KEV_CHAR) continue;
            int c = ev.ch;
            if (c=='q'||c=='Q'||c==3) goto done;
            if (c=='\t') { mac_dispatch(&g_ms,ME_CMDTAB,0,0); damage_ui(); }
            else if (c==' ') { mac_dispatch(&g_ms,ME_SPOTLIGHT_TOGGLE,0,1); gfx_damage(spot_panel_rect()); }
            else if (c=='w'||c=='W') {
                if (g_ms.focused_win>=0) {
                    int fw=g_ms.focused_win;
                    struct gfx_rect ow={g_ms.wins[fw].b.x,g_ms.wins[fw].b.y,g_ms.wins[fw].b.w,g_ms.wins[fw].b.h};
                    mac_dispatch(&g_ms,ME_CLOSEWIN,fw,0);
                    damage_pad(ow,WIN_PAD);
                }
                damage_ui();
            }
            else if (c=='m'||c=='M') {
                if (g_ms.focused_win>=0) {
                    int fw=g_ms.focused_win;
                    struct gfx_rect ow={g_ms.wins[fw].b.x,g_ms.wins[fw].b.y,g_ms.wins[fw].b.w,g_ms.wins[fw].b.h};
                    mac_dispatch(&g_ms,ME_MINWIN,fw,0);
                    damage_pad(ow,WIN_PAD);
                }
                damage_ui();
            }
        }
        /* 坐标刷新：mouse_get 返回是否有新坐标；坐标变化即 moved 驱动拖动。
           按键电平不可靠（边沿被 mouse_pop_btn 消费），所以拖动不看 btn。 */
        int nx, ny, wheel=0, moved=0;
        if (mouse_get(&nx,&ny,0,&wheel)) {
            md_activity = 1; md_real_input = 1;
            moved = (nx!=g_mx || ny!=g_my);
            if (moved) {
                /* 擦旧画新：旧光标矩形登记脏区让底层内容重绘覆盖旧箭头；
                   新光标矩形登记脏区让 mac_redraw 在新位置画出箭头。 */
                gfx_damage((struct gfx_rect){g_mx-4,g_my,CURSOR_BOX_W+6,CURSOR_BOX_H});
                g_mx=nx; g_my=ny;
                gfx_damage((struct gfx_rect){g_mx-4,g_my,CURSOR_BOX_W+6,CURSOR_BOX_H});
                /* Safari 链接悬停：目标变化才重绘窗口底部状态条 */
                {
                    int hw = top_win_at(g_mx, g_my);
                    if (hw >= 0 && g_ms.wins[hw].used && g_ms.wins[hw].app == MA_SAFARI) {
                        struct mac_win *w = &g_ms.wins[hw];
                        struct gfx_rect hr = (w->state == MW_FULL)
                            ? (struct gfx_rect){0,MBAR_H,gfx_width(),gfx_height()-MBAR_H}
                            : (struct gfx_rect){w->b.x,w->b.y,w->b.w,w->b.h};
                        struct gfx_rect hc = {hr.x+1, hr.y+TITLE_H, hr.w-2, hr.h-TITLE_H-1};
                        char hv[BR_URL_MAX];
                        hv[0] = 0;
                        (void)browser_hover_link(hc, g_mx, g_my, hv, (int)sizeof hv);
                        if (!zeq(hv, g_safari_hover)) {
                            scpy(g_safari_hover, hv, (int)sizeof g_safari_hover);
                            gfx_damage((struct gfx_rect){hc.x, hc.y+hc.h-22, hc.w, 22});
                        }
                    } else if (g_safari_hover[0]) {
                        g_safari_hover[0] = 0;
                        /* 61.0-perf：离开链接只擦 Safari 窗口底部状态条，不整屏 */
                        for (int si2 = 0; si2 < MAC_NWIN; si2++) {
                            struct mac_win *sw2 = &g_ms.wins[si2];
                            if (!sw2->used || sw2->hidden_by_app || sw2->state == MW_MIN ||
                                sw2->app != MA_SAFARI) continue;
                            struct gfx_rect sr2 = (sw2->state == MW_FULL)
                                ? (struct gfx_rect){0,MBAR_H,gfx_width(),gfx_height()-MBAR_H}
                                : (struct gfx_rect){sw2->b.x,sw2->b.y,sw2->b.w,sw2->b.h};
                            gfx_damage((struct gfx_rect){sr2.x+1, sr2.y+sr2.h-23, sr2.w-2, 22});
                        }
                    }
                }
            } else { g_mx=nx; g_my=ny; }
            if (wheel && g_drag_win < 0 && g_resize_win < 0) {
                int tw = top_win_at(g_mx, g_my);
                if (tw >= 0) {
                    mac_host_scroll(g_ms.wins[tw].app, wheel > 0 ? -1 : 1);
                    if (g_ms.wins[tw].state == MW_FULL) gfx_damage(full());
                    else damage_pad((struct gfx_rect){g_ms.wins[tw].b.x, g_ms.wins[tw].b.y,
                                                      g_ms.wins[tw].b.w, g_ms.wins[tw].b.h}, WIN_PAD);
                }
            }
        }
        /* 悬停检测：Dock 区域。拖动/缩放中不更新 —— 窗口贴着 Dock 拖时鼠标会
           反复进出 Dock 条，hover 一变就是整条 Dock 重绘，画面会抖。 */
        int nh=-1;
        if(g_drag_win<0 && g_resize_win<0 && !any_fullscreen() && g_my>=gfx_height()-DOCK_H){
            int xs[32],apps[32],wins[32];
            int n=dock_items(xs,apps,wins,32);
            for(int i=0;i<n;i++) if(apps[i]>=0&&wins[i]<0&&hit((struct gfx_rect){xs[i]-4,dock_y0()-8,DOCK_ICON+8,DOCK_ICON+8},g_mx,g_my)){nh=apps[i];break;}
        }
        if(nh!=g_hover_dock){
            g_hover_dock=nh;
            /* 扩展到 38px 高：Dock 上方还要画 App 名气泡 */
            gfx_damage((struct gfx_rect){0,gfx_height()-DOCK_H-38,gfx_width(),DOCK_H+38});
        }
        /* 按下标题栏后移动超过 3px 才升级为拖动：点一下不会挪窗，双击也不被打断 */
        if (g_drag_win < 0 && g_press_win >= 0 && g_press_title && moved &&
            g_ms.wins[g_press_win].used && g_ms.wins[g_press_win].state == MW_NORMAL) {
            int ddx = g_mx - (g_ms.wins[g_press_win].b.x + g_press_dx);
            int ddy = g_my - (g_ms.wins[g_press_win].b.y + g_press_dy);
            if (ddx*ddx + ddy*ddy >= 9) {
                g_drag_win = g_press_win;
                g_drag_dx = g_press_dx; g_drag_dy = g_press_dy;
                g_drag_ox = g_ms.wins[g_press_win].b.x;
                g_drag_oy = g_ms.wins[g_press_win].b.y;
                g_press_win = -1; g_press_title = 0;
            }
        }
        /* 拖动窗口：坐标变化时更新位置，只登记旧/新两块脏区（含阴影），不整屏重绘 */
        if(g_drag_win>=0 && moved){
            struct mac_bounds *b=&g_ms.wins[g_drag_win].b;
            g_click_win=-2;   /* 拖过了：下一次按下不算双击（macOS 同款手感，避免拖完变全屏） */
            struct gfx_rect oldr={g_drag_ox,g_drag_oy,b->w,b->h};
            b->x=(short)(g_mx-g_drag_dx);
            b->y=(short)(g_my-g_drag_dy);
            /* 边界约束：整窗夹在可用区内（上不钻菜单栏、下不进 Dock），
               800x600 上窗口本来就占大半屏，允许出屏后的「半截窗」看着像丢了。
               窗口比可用区还大时贴左上角，至少标题栏和左侧内容可见可抓。 */
            int maxx = gfx_width() - b->w - 6;      if (maxx < 0) maxx = 0;
            int maxy = gfx_height() - DOCK_H - b->h - 6;
            if (maxy < MBAR_H) maxy = MBAR_H;
            if (b->x < 0) b->x = 0;
            if (b->x > maxx) b->x = (short)maxx;
            if (b->y < MBAR_H) b->y = MBAR_H;
            if (b->y > maxy) b->y = (short)maxy;
            struct gfx_rect newr={b->x,b->y,b->w,b->h};
            /* 新旧位置合并成一个包围盒，整块只重绘一次。
               若分别登记两块脏区，gfx_present 会分两次 clip 重绘：
               快速甩动时中间状态会留在 framebuffer 上（表现为窗口只画了一半，
               看起来像"拖动时窗口被削掉一块"）。合并后一次画完。 */
            struct gfx_rect u;
            int ox2=oldr.x+oldr.w, nx2=newr.x+newr.w;
            int oy2=oldr.y+oldr.h, ny2=newr.y+newr.h;
            u.x = (oldr.x<newr.x)?oldr.x:newr.x;
            u.y = (oldr.y<newr.y)?oldr.y:newr.y;
            u.w = ((ox2>nx2)?ox2:nx2) - u.x;
            u.h = ((oy2>ny2)?oy2:ny2) - u.y;
            damage_pad(u,WIN_PAD);
            g_drag_ox=b->x; g_drag_oy=b->y;
        }
        /* 70.0-desk2：边缘停顿计数（中部安全带，约 0.23s 才武装吸附）。
           快速甩到边缘仍按旧版夹回可用区，保持 60.0-U 边缘夹取语义。 */
        if (g_drag_win >= 0) {
            int edge = 0;
            if (g_snap_enabled && g_my >= MBAR_H + 40 && g_my <= gfx_height() - DOCK_H - 60) {
                if (g_mx <= 6) edge = 1;
                else if (g_mx >= gfx_width() - 6) edge = -1;
            }
            if (edge && edge != g_mac_snap_edge) g_mac_snap_t0 = md_cnt();
            g_mac_snap_edge = edge;
            g_mac_snap_armed = edge && ((md_cnt() - g_mac_snap_t0) * 1000 / md_frq()) >= 230;
        } else {
            g_mac_snap_edge = 0; g_mac_snap_armed = 0;
        }
        /* 右下角缩放：改宽高，同样用合并包围盒一次重绘（避免撕裂） */
        if (g_resize_win>=0 && moved) {
            struct mac_win *rw=&g_ms.wins[g_resize_win];
            struct gfx_rect oldr={rw->b.x,rw->b.y,rw->b.w,rw->b.h};
            int nw = g_mx - rw->b.x + 2;
            int nh = g_my - rw->b.y + 2;
            if (nw < 360) nw = 360;
            if (nh < 240) nh = 240;
            if (rw->b.x+nw > gfx_width()) nw = gfx_width()-rw->b.x;
            if (rw->b.y+nh > gfx_height()-DOCK_H) nh = gfx_height()-DOCK_H-rw->b.y;
            rw->b.w=(short)nw; rw->b.h=(short)nh;
            struct gfx_rect newr={rw->b.x,rw->b.y,rw->b.w,rw->b.h};
            struct gfx_rect u;
            int ox2=oldr.x+oldr.w, nx2=newr.x+newr.w;
            int oy2=oldr.y+oldr.h, ny2=newr.y+newr.h;
            u.x = (oldr.x<newr.x)?oldr.x:newr.x;
            u.y = (oldr.y<newr.y)?oldr.y:newr.y;
            u.w = ((ox2>nx2)?ox2:nx2) - u.x;
            u.h = ((oy2>ny2)?oy2:ny2) - u.y;
            damage_pad(u,WIN_PAD);
        }
        /* 下拉菜单悬停高亮：换行才重绘菜单面板 */
        if (g_menu_drawn) {
            int mh = menu_row_at(g_mx,g_my);
            if (mh != g_menu_hover) { g_menu_hover = mh; gfx_damage(menu_rect()); }
        } else {
            g_menu_hover = -1;
        }
        /* 按键边沿：左键按下→on_press；右键按下→上下文菜单；左键松开→清拖动态。
           用上一次按键位做边沿判定：只看 st&1 会把「松开右键」误当「松开左键」，
           拖动中一按右键窗口就掉下来。 */
        int st=0;
        while (mouse_pop_btn(&st)) {
            md_activity = 1; md_real_input = 1;
            int ldn = (st&1) && !(g_last_btn&1);
            int lup = !(st&1) && (g_last_btn&1);
            int rdn = (st&2) && !(g_last_btn&2);
            g_last_btn = st;
            if (rdn) { on_right_press(g_mx,g_my); continue; }
            if (ldn && mac_notice_click(g_mx, g_my)) { /* 通知面板已消费点击 */ }
            else if (ldn) on_press(g_mx,g_my);
            if (lup) {
                /* 交通灯：松手时仍停在同一个按钮热区才执行 —— 按下去拖开可以反悔。
                   执行后立即重绘整窗（含阴影），关闭/最小化都不留残影。 */
                if (g_press_win >= 0 && g_press_btn >= 0) {
                    int pw = g_press_win;
                    if (g_ms.wins[pw].used) {
                        struct mac_win *tw = &g_ms.wins[pw];
                        /* 全屏态的绘制矩形是 (0,MBAR_H,W,H-MBAR_H)，命中必须同源，
                           否则全屏下点绿按钮永远退不出去（b 还停在进全屏前的位置） */
                        struct gfx_rect wr = (tw->state == MW_FULL)
                            ? (struct gfx_rect){0,MBAR_H,gfx_width(),gfx_height()-MBAR_H}
                            : (struct gfx_rect){tw->b.x,tw->b.y,tw->b.w,tw->b.h};
                        int tb = traffic_hit(wr.x, wr.y, g_mx, g_my);
                        if (tb == g_press_btn) {
                            if      (tb == 0) mac_dispatch(&g_ms, ME_CLOSEWIN,   pw, 0);
                            else if (tb == 1) mac_dispatch(&g_ms, ME_MINWIN,     pw, 0);
                            else              mac_dispatch(&g_ms, ME_FULLSCREEN, pw, 0);
                        }
                        damage_pad(wr, WIN_PAD);
                    }
                    g_press_btn = -1; g_press_win = -1;
                    damage_ui();
                }
                /* 双击标题栏 = 最大化 / 还原：只在「没拖动过」时执行 */
                if (g_press_win >= 0 && g_press_title && g_press_dbl && g_drag_win < 0 &&
                    g_ms.wins[g_press_win].used && g_ms.wins[g_press_win].state != MW_MIN) {
                    struct mac_win *dw0 = &g_ms.wins[g_press_win];
                    struct gfx_rect wr0 = (dw0->state == MW_FULL)
                        ? (struct gfx_rect){0,MBAR_H,gfx_width(),gfx_height()-MBAR_H}
                        : (struct gfx_rect){dw0->b.x,dw0->b.y,dw0->b.w,dw0->b.h};
                    mac_dispatch(&g_ms, ME_FULLSCREEN, g_press_win, 0);
                    damage_pad(wr0, WIN_PAD);
                    g_click_win = -2;          /* 三连击不再算双击 */
                    damage_ui();
                }
                g_press_win = -1; g_press_title = 0; g_press_dbl = 0;
                /* 落地重绘整窗：拖动最后一帧可能只覆盖了部分脏区（快速甩动时
                   新旧位置被裁/合并），松手后若不再重绘，残缺画面会一直留在屏幕上。
                   这里显式登记一次整窗（含阴影），保证松手即得到干净完整的窗口。 */
                if (g_drag_win >= 0 && g_ms.wins[g_drag_win].used) {
                    int di = g_drag_win;
                    struct mac_win *dw = &g_ms.wins[di];
                    struct gfx_rect prepad = {dw->b.x,dw->b.y,dw->b.w,dw->b.h};
                    damage_pad(prepad, WIN_PAD);
                    if (g_snap_enabled && g_mac_snap_armed && g_mac_snap_edge) {
                        int side = g_mac_snap_edge;
                        if (!g_mac_snap_side[di]) g_mac_snap_prev[di] = dw->b;
                        g_mac_snap_side[di] = side;
                        int half = (gfx_width() - 6) / 2;
                        dw->b.w = (short)half;
                        dw->b.h = (short)(gfx_height() - MBAR_H - DOCK_H - 8);
                        dw->b.x = (short)(side > 0 ? 2 : gfx_width() - half - 6);
                        dw->b.y = (short)(MBAR_H + 4);
                        damage_pad((struct gfx_rect){dw->b.x,dw->b.y,dw->b.w,dw->b.h}, WIN_PAD);
                        notice_push(side > 0 ? "窗口吸附：左半屏" : "窗口吸附：右半屏", 0);
                    } else if (g_snap_enabled && g_mac_snap_side[di]) {
                        dw->b = g_mac_snap_prev[di];
                        g_mac_snap_side[di] = 0;
                        damage_pad((struct gfx_rect){dw->b.x,dw->b.y,dw->b.w,dw->b.h}, WIN_PAD);
                    }
                }
                if (g_resize_win >= 0 && g_ms.wins[g_resize_win].used) {
                    struct mac_win *rw = &g_ms.wins[g_resize_win];
                    damage_pad((struct gfx_rect){rw->b.x,rw->b.y,rw->b.w,rw->b.h}, WIN_PAD);
                }
                g_mac_snap_armed = 0; g_mac_snap_edge = 0;
                g_drag_win=-1;
                g_resize_win=-1;
            }
        }
        anim_tick();               /* 打开缩放 / 最小化飞入：按真实时间推进 */
        if (gfx_dirty_pending()) md_activity = 1;
        if (g_goto_classic) break;   /* 苹果菜单点 Classic Desktop → 退出，交调用方进原桌面 */
        {
            /* 61.0-perf：只统计「真有脏区、确实重绘」的帧，避免把空闲空转算进去 */
            int pf_pd = gfx_dirty_pending();
            u64 pf_pt0 = md_cnt();
            gfx_present();
            u64 pf_pt1 = md_cnt();
            if (pf_pd) { g_mac_present_cyc += pf_pt1 - pf_pt0; g_mac_present_n++; }
        }
        if (md_real_input) md_last_input_tick = tick;
        u64 md_idle_ticks = tick - md_last_input_tick;
        u32 md_want = md_idle_ticks < 2  ? MD_WAKE_ACTIVE_HZ
                    : md_idle_ticks < 20 ? MD_WAKE_IDLE_HZ
                    :                      MD_WAKE_DEEP_HZ;
        if (md_want != md_cur_wake) { timer_set_wake_hz(md_want); md_cur_wake = md_want; }
        if (!md_activity) {
            res_wfi_inc();
            __asm__ volatile("wfi");
        }
    }
done:
    timer_set_wake_hz(10);
    wall_cache_drop();           /* 61.0-perf：退出桌面释放壁纸离屏缓存（约 1.9MB 堆） */
    g_desktop_active = 0;
    gfxterm_stop();
    gfx_release_screen();        /* 交还屏幕所有权，串口/fb 控制台恢复接管 */
    g_inited=1;
    fb_console_reset();
}

/* 供 kernel 层查询：上次 mac 桌面是否由「Classic Desktop」菜单项退出。
   返回后清零，避免影响下次进入。 */
int macdesktop_goto_classic(void)
{
    int v = g_goto_classic;
    g_goto_classic = 0;
    return v;
}

/* ============================================================================
 * 69.0-desk：macOS 桌面导出给经典桌面的宿主接口
 * ----------------------------------------------------------------------------
 * 经典桌面在自己窗口里打开访达/Safari/备忘录/图片时调用：只初始化应用状态
 * （mac_core_init），不进入 macdesktop_run 的外壳循环，也不换桌面。
 * 绘制用内容区矩形 c（经典窗口客户区），点击坐标 x/y 为屏幕绝对坐标 ——
 * content_click 内部所有命中都用 c 推导，天然支持任意位置/尺寸的宿主窗口。
 * ==========================================================================*/
int mac_host_open(int app)
{
    if (app < 0 || app >= MA_N) return -1;
    if (!g_core_inited) mac_core_init();
    mac_dispatch(&g_ms, ME_LAUNCH, app, 0);
    return 0;
}
void mac_host_mouse(int x, int y) { g_mx = x; g_my = y; }   /* 悬停状态栏在经典宿主下次重绘时刷新 */
void mac_host_draw(int app, struct gfx_rect c, int focused)
{
    if (app < 0 || app >= MA_N) return;
    if (!g_core_inited) mac_core_init();
    draw_window_content(app, c, focused);
}
static int mac_host_win_for(int app)
{
    for (int i = 0; i < MAC_NWIN; i++)
        if (g_ms.wins[i].used && g_ms.wins[i].app == app) return i;
    return -1;
}
void mac_host_click(int app, struct gfx_rect c, int x, int y)
{
    if (app < 0 || app >= MA_N) return;
    if (!g_core_inited) mac_core_init();
    int wi = mac_host_win_for(app);
    if (wi < 0) {
        mac_dispatch(&g_ms, ME_LAUNCH, app, 0);
        wi = mac_host_win_for(app);
    }
    if (wi < 0) return;
    content_click(wi, c, x, y);
}
void mac_host_key_ev(int app, const struct kbd_ev *ev)
{
    if (app < 0 || app >= MA_N || !ev) return;
    if (!g_core_inited) mac_core_init();
    if (app == MA_SAFARI && g_text_focus == 1) { (void)mac_text_key(ev); return; }
    if (app == MA_SAFARI && g_text_focus == 0) {
        if (ev->code == KEV_ESC && g_safari_dlpanel) { g_safari_dlpanel = 0; return; }
        if (ev->code == KEV_CHAR && (ev->ch == 19 || ev->ch == 4)) { safari_download(g_safari_path); return; }
    }
    if (app == MA_NOTES  && g_text_focus == 3) { (void)mac_text_key(ev); return; }
    if (app == MA_TERMINAL && g_text_focus == 2) { (void)mac_text_key(ev); return; }
    if (app == MA_CALC && ev->code == KEV_CHAR) {
        char k = (char)ev->ch, ks[2];
        if ((k >= '0' && k <= '9') || k == '+' || k == '-' || k == '*' ||
            k == '/' || k == '=') {
            ks[0] = k; ks[1] = 0;
            calc_key(ks);
        }
    }
}
/* 兼容单字节入口（经典桌面旧桥）：按单字符构造事件后走同一逻辑 */
void mac_host_key(int app, int ch)
{
    struct kbd_ev ev;
    unsigned char uc = (unsigned char)ch;
    ev.mods = 0; ev.ch = 0;
    if (uc == 27) ev.code = KEV_ESC;
    else if (uc == '\n' || uc == '\r') ev.code = KEV_ENTER;
    else if (uc == 8 || uc == 127) ev.code = KEV_BACKSPACE;
    else if (uc == '\t') ev.code = KEV_TAB;
    else { ev.code = KEV_CHAR; ev.ch = uc; }
    mac_host_key_ev(app, &ev);
}
void mac_host_scroll(int app, int dy)
{
    if (!g_core_inited) mac_core_init();
    if (dy == 0) return;
    int d = (dy > 0 ? 1 : -1) * 3;
    if (app == MA_FINDER) {
        g_finder_scroll += d;
        if (g_finder_scroll < 0) g_finder_scroll = 0;
        int max = (g_fent_n + 2) / 3;
        if (g_finder_scroll > max) g_finder_scroll = max;
    } else if (app == MA_SAFARI) {
        browser_scroll(d);
    } else if (app == MA_NOTES) {
        g_note_scroll += d;
        if (g_note_scroll < 0) g_note_scroll = 0;
        int max = g_note_len > 0 ? g_note_len : 0;
        if (g_note_scroll > max) g_note_scroll = max;
    } else if (app == MA_TERMINAL) {
        gfxterm_scroll(dy > 0 ? 2 : -2);
    }
}
void mac_host_clip_key(int app, int ch)
{
    if (!g_core_inited) mac_core_init();
    /* 只作用于当前真的处于文本焦点的 mac 应用，避免抢别家内容 */
    if ((app == MA_SAFARI && g_text_focus == 1) ||
        (app == MA_NOTES  && g_text_focus == 3) ||
        (app == MA_TERMINAL && g_text_focus == 2))
        (void)mac_clip_key(ch);
}

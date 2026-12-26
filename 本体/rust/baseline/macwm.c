/* ============================================================================
 * macwm.c —— macOS 桌面交互内核实现（纯逻辑 / 宿主与内核共用）
 * 与 MacDesktop复刻/js/wm_core.js 语义一一对应，交互规则严格对齐 macOS。
 * ==========================================================================*/
#include "macwm.h"

/* ---- 无标准库依赖的小工具（宿主/内核通用） ---- */
static int mac_len(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int mac_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
/* 不区分大小写的子串查找：命中返回 1 */
static int mac_ihas(const char *hay, const char *needle) {
    int nl = mac_len(needle);
    if (nl == 0) return 1;
    for (const char *p = hay; *p; p++) {
        int k = 0;
        while (k < nl && p[k] && mac_lower((unsigned char)p[k]) == mac_lower((unsigned char)needle[k])) k++;
        if (k == nl) return 1;
    }
    return 0;
}

/* ---- 菜单表（rodata） ---- */
static const char *const M_NONE[]   = {0};
static const char *const M_FINDER[]  = {"File","View","Go","Window","Help"};
static const char *const M_SAFARI[]  = {"File","View","History","Window","Help"};
static const char *const M_NOTES[]   = {"File","View","Window","Help"};
static const char *const M_TERM[]    = {"Shell","View","Window","Help"};
static const char *const M_CALC[]    = {"File","View","Window","Help"};
static const char *const M_PHOTOS[]  = {"File","View","Window","Help"};
static const char *const M_MUSIC[]   = {0};
static const char *const M_SET[]     = {"File","View","Window","Help"};
static const char *const M_INST[]    = {"File","View","Window","Help"};
/* 69.0-desk：经典桌面托管 App（画板/贪吃蛇/日历/监视器/演示/说明/系统信息/
   关于/文本编辑器）共用的菜单栏段，渲染层统一走 MI_FILE/MI_VIEW 等真动作。 */
static const char *const M_CL_APP[]  = {"File","View","Window","Help"};

/* 每个 App 的默认窗口尺寸 */
const struct mac_appdef mac_defs[MA_N] = {
    {"访达",       "Finder",          M_FINDER, 5, 1, 0, 1, 560, 380},
    {"启动台",     "Launchpad",       M_NONE,   0, 1, 1, 1, 0,   0},
    {"Safari 浏览器","Safari",        M_SAFARI, 5, 0, 0, 2, 620, 400},
    {"备忘录",     "Notes",           M_NOTES,  4, 0, 0, 2, 520, 380},
    {"终端",       "Terminal",        M_TERM,   4, 0, 0, 2, 560, 360},
    {"计算器",     "Calculator",      M_CALC,   4, 0, 0, 2, 280, 300},
    {"图片",       "Image Viewer",    M_PHOTOS, 4, 0, 0, 2, 600, 400},
    {"",           "",                M_NONE,   0, 0, 1, 0, 0,   0},
    {"系统设置",   "System Settings", M_SET,    4, 0, 0, 2, 520, 380},
    {"",           "",                M_NONE,   0, 0, 1, 0, 0,   0},
    {"安装系统",   "Install",         M_INST,   4, 0, 0, 2, 600, 420},
    /* 69.0-desk：经典桌面 App 在 macOS 桌面里的宿主槽位（不常驻 Dock，启动台/聚焦搜索可开） */
    {"画板",       "Paint",           M_CL_APP, 4, 0, 0, 2, 500, 400},
    {"贪吃蛇",     "Snake",           M_CL_APP, 4, 0, 0, 2, 480, 420},
    {"日历",       "Calendar",        M_CL_APP, 4, 0, 0, 2, 440, 400},
    {"系统监视器", "Activity Monitor",M_CL_APP, 4, 0, 0, 2, 540, 400},
    {"图形演示",   "Demo",            M_CL_APP, 4, 0, 0, 2, 540, 400},
    {"操作说明",   "Help",            M_CL_APP, 4, 0, 0, 2, 540, 400},
    {"系统信息",   "System Info",     M_CL_APP, 4, 0, 0, 2, 480, 400},
    {"关于",       "About",           M_CL_APP, 4, 0, 0, 2, 400, 340},
    {"文本编辑器", "TextEdit",        M_CL_APP, 4, 0, 0, 2, 580, 400},
    {"星办公",     "LoongOffice",     M_CL_APP, 4, 0, 0, 2, 640, 440}
};

const char *mac_app_cn(int app) { return (app >= 0 && app < MA_N) ? mac_defs[app].cn : ""; }
const char *mac_app_en(int app) { return (app >= 0 && app < MA_N) ? mac_defs[app].en : ""; }

/* ---- 内部工具 ---- */
static void touch_mru(struct mac_state *st, int app) {
    int i, at = -1;
    for (i = 0; i < st->mru_n; i++) if (st->mru[i] == app) { at = i; break; }
    if (at == 0) return;
    if (at > 0) { for (i = at; i < st->mru_n - 1; i++) st->mru[i] = st->mru[i+1]; st->mru_n--; }
    if (st->mru_n < MA_N) { for (i = st->mru_n; i > 0; i--) st->mru[i] = st->mru[i-1]; st->mru[0] = app; st->mru_n++; }
}
static void bcopy(struct mac_bounds *d, const struct mac_bounds *s) {
    d->x=s->x; d->y=s->y; d->w=s->w; d->h=s->h;
}
static int find_free_win(struct mac_state *st) {
    for (int i = 0; i < MAC_NWIN; i++) if (!st->wins[i].used) return i;
    return -1;
}
static int find_free_space(struct mac_state *st) {
    for (int i = 1; i < MAC_NSPACE; i++) if (!st->spaces[i].used) return i;
    return -1;
}
/* z 序维护：z 只表示「谁在上面」，取一个单调自增的计数。
 * 计数逼近上限时把在用窗口按 z 升序压紧为 1..n，再继续自增：
 *   - 避免 unsigned char 回绕（255→0）后老窗口突然跳到最顶层；
 *   - 保持相对层级不变，宿主单测的 z 比较语义不受影响。
 * 60.0-U 根因记录：此前 z 永不归一化，而渲染层按 z==pass+1 取窗口（只认 1..12），
 * 用户点/拖窗口十余次后 z 越过 MAC_NWIN，正在拖的窗口会整体消失。 */
static void z_compact(struct mac_state *st) {
    unsigned char oz[MAC_NWIN], oi[MAC_NWIN];
    int n = 0;
    for (int i = 0; i < MAC_NWIN; i++)
        if (st->wins[i].used) { oz[n]=st->wins[i].z; oi[n]=(unsigned char)i; n++; }
    for (int i = 1; i < n; i++) {           /* 插入排序，n<=12 */
        unsigned char kz=oz[i], ki=oi[i]; int j=i-1;
        while (j>=0 && oz[j]>kz) { oz[j+1]=oz[j]; oi[j+1]=oi[j]; j--; }
        oz[j+1]=kz; oi[j+1]=ki;
    }
    for (int i = 0; i < n; i++) st->wins[oi[i]].z = (unsigned char)(i+1);
    st->ztop = (unsigned char)n;
}
static int next_z(struct mac_state *st) {
    if (st->ztop >= 200) z_compact(st);
    return ++st->ztop;
}
static int win_visible(const struct mac_state *st, int wi) {
    return wi >= 0 && wi < MAC_NWIN && st->wins[wi].used &&
           st->wins[wi].state == MW_NORMAL && !st->wins[wi].hidden_by_app;
}
/* App 内最合适的焦点窗口：优先当前 space 的普通窗口，取 z 最高 */
static int pick_focused(struct mac_state *st, int app) {
    int best = -1, bestz = -1, best_here = -1, best_here_z = -1;
    if (app < 0 || app >= MA_N) return -1;
    for (int i = 0; i < MAC_NWIN; i++) {
        if (!(st->apps[app].winmask & (1u << i))) continue;
        if (!win_visible(st, i)) continue;
        if (st->wins[i].z > bestz) { bestz = st->wins[i].z; best = i; }
        if (st->wins[i].space == st->cur_space && st->wins[i].z > best_here_z) {
            best_here_z = st->wins[i].z; best_here = i;
        }
    }
    return best_here >= 0 ? best_here : best;
}
static int visible_count(const struct mac_state *st, int app) {
    int n = 0;
    if (app < 0 || app >= MA_N) return 0;
    for (int i = 0; i < MAC_NWIN; i++)
        if ((st->apps[app].winmask & (1u << i)) && win_visible(st, i)) n++;
    return n;
}
static int win_count(const struct mac_state *st, int app) {
    if (app < 0 || app >= MA_N) return 0;
    int n = 0;
    for (int i = 0; i < MAC_NWIN; i++) if (st->apps[app].winmask & (1u << i)) n++;
    return n;
}
static int prev_running_except(struct mac_state *st, int except_id) {
    for (int i = 0; i < st->mru_n; i++) {
        int x = st->mru[i];
        if (x != except_id && st->apps[x].running && !st->apps[x].hidden) return x;
    }
    return MA_FINDER;
}

/* ---- 前置声明 ---- */
static void do_activate(struct mac_state *st, int app);
static void do_new_window(struct mac_state *st, int app);
static void do_restore(struct mac_state *st, int wi);
static void do_space_switch(struct mac_state *st, int sp);

void mac_set_screen(struct mac_state *st, int w, int h) {
    if (w > 0 && h > 0) { st->scr_w = (short)w; st->scr_h = (short)h; }
}

void mac_init(struct mac_state *st) {
    int i;
    for (i = 0; i < sizeof(struct mac_state); i++) ((unsigned char *)st)[i] = 0;
    st->scr_w = 800; st->scr_h = 600;   /* 默认值：宿主单测与开机 Finder 均为 800x600 */
    /* 69.0-desk：默认 Dock 只放原生 macOS 应用（0..MA_INSTALL）；经典托管 App
       不常驻 Dock（20 个图标会挤出 800px 屏），从启动台/聚焦搜索打开。 */
    for (i = 0; i <= MA_INSTALL && i < MA_N; i++) {
        st->dock_mask |= (1u << i);   /* 默认固定在 Dock */
    }
    /* 照片/音乐/邮件：内核没有图像解码、音频编解码与 SMTP，暂不具备真实能力，
       不上 Dock、也不进启动台 —— 宁可少三个图标，也不摆假 App。 */
    /* 第六十二轮：图片查看器接入 stb_image 后恢复 Dock 图标；音乐/邮件仍无实现，继续摘除 */
    st->dock_mask &= ~((1u << MA_MUSIC) | (1u << MA_MAIL));   /* 音乐/邮件已整体下线 */
    st->dock_mask &= ~(1u << MA_INSTALL);   /* 安装系统只在安装盘出现，由渲染层按真实载荷判断后加入 */
    st->dock_mask |= (1u << MA_CL_OFFICE);  /* 71.0：星办公固定进 Dock，方便直接打开 */
    /* Finder 常驻：开机即运行（桌面是它的画布） */
    st->apps[MA_FINDER].running = 1;
    st->apps[MA_FINDER].pid = 100;
    st->mru[0] = MA_FINDER; st->mru_n = 1;
    st->seq_pid = 101; st->seq_win = 1; st->seq_space = 1;
    st->spaces[0].used = 1; st->spaces[0].type = MST_DESKTOP;
    st->cur_space = 0;
    st->active_app = MA_FINDER;
    st->focused_win = -1;
}

/* ---- App 生命周期 ---- */
static void do_launch(struct mac_state *st, int app, int no_window) {
    if (app < 0 || app >= MA_N) return;
    if (!st->apps[app].running) {
        st->apps[app].running = 1;
        st->apps[app].pid = st->seq_pid++;
        st->apps[app].hidden = 0;
        st->apps[app].launch_ts = st->t;
        touch_mru(st, app);
    }
    if (!no_window && !mac_defs[app].no_window && win_count(st, app) == 0)
        do_new_window(st, app);
    do_activate(st, app);
}
static void exit_fullscreen(struct mac_state *st, int wi);
static void destroy_win(struct mac_state *st, int wi);
static void do_quit(struct mac_state *st, int app, int force) {
    if (app < 0 || app >= MA_N || !st->apps[app].running) return;
    if (mac_defs[app].persistent && !force) return;
    for (int i = 0; i < MAC_NWIN; i++) {
        if (st->apps[app].winmask & (1u << i)) destroy_win(st, i);
    }
    if (st->focused_win >= 0 && st->focused_win < MAC_NWIN && !st->wins[st->focused_win].used)
        st->focused_win = -1;
    st->apps[app].running = 0;
    st->apps[app].pid = 0;
    st->apps[app].hidden = 0;
    for (int i = 0; i < st->mru_n; i++) if (st->mru[i] == app) {
        for (int k = i; k < st->mru_n - 1; k++) st->mru[k] = st->mru[k+1];
        st->mru_n--; break;
    }
    if (st->active_app == app) do_activate(st, MA_FINDER);
}
static void do_activate(struct mac_state *st, int app) {
    if (app < 0 || app >= MA_N) return;
    if (!st->apps[app].running) { do_launch(st, app, 0); return; }
    st->apps[app].hidden = 0;
    /* 若该 App 有全屏窗口且不在当前 space，切到那个 space */
    for (int i = 0; i < MAC_NWIN; i++) {
        if ((st->apps[app].winmask & (1u << i)) && st->wins[i].used &&
            st->wins[i].state == MW_FULL && st->wins[i].space != st->cur_space) {
            do_space_switch(st, st->wins[i].space); break;
        }
    }
    st->active_app = app;              /* ★ 菜单栏中间段绑定此值 */
    st->focused_win = pick_focused(st, app);
    touch_mru(st, app);
    st->menu_open = 0;
}
static void do_hide(struct mac_state *st, int app) {
    if (app < 0 || app >= MA_N || !st->apps[app].running || mac_defs[app].persistent) return;
    st->apps[app].hidden = 1;
    for (int i = 0; i < MAC_NWIN; i++)
        if (st->apps[app].winmask & (1u << i)) st->wins[i].hidden_by_app = 1;
    if (st->active_app == app) do_activate(st, prev_running_except(st, app));
}

/* ---- 窗口生命周期（与 App 解耦） ---- */
/* 两个矩形的重叠面积：新窗口摆位时用来挑「最能露出来」的落点 */
static long ov_area(const struct mac_bounds *a, const struct mac_bounds *b) {
    int x1 = a->x > b->x ? a->x : b->x;
    int y1 = a->y > b->y ? a->y : b->y;
    int x2 = (a->x + a->w) < (b->x + b->w) ? (a->x + a->w) : (b->x + b->w);
    int y2 = (a->y + a->h) < (b->y + b->h) ? (a->y + a->h) : (b->y + b->h);
    if (x2 <= x1 || y2 <= y1) return 0;
    return (long)(x2 - x1) * (long)(y2 - y1);
}
/* 给新窗口挑位置（60.0-X 重做）
 * ---------------------------------------------------------------
 * 旧实现 = (90 + n%6*34, 60 + n%6*26)：错开量只有 34x26，而开机 Finder 是被
 * 渲染层强制居中的 (120,100)，两者不同源 —— 点 Dock 开 Safari 落在 (124,86)，
 * 与 Finder 只差 (4,-14)，新窗 96% 盖住旧窗。用户看到的是「Finder 变成了
 * Safari」，根本感知不到「打开了一个新窗口」。
 * 现在：以 z 最高的窗口为基准，试 6 个偏移方向，逐个夹回屏内、算与所有现有
 * 窗口的重叠面积，取重叠最小者。空间够时新窗一定露出明显的一角。 */
static void place_new_window(struct mac_state *st, struct mac_win *w, int wi) {
    int sw = st->scr_w > 0 ? st->scr_w : 800;
    int sh = st->scr_h > 0 ? st->scr_h : 600;
    /* 右下各留 6px：窗口贴死屏幕边缘时圆角会被裁成直角，看起来像「插进屏幕里」 */
    int maxx = sw - w->b.w - 6;  if (maxx < 0) maxx = 0;
    int maxy = sh - MA_DOCKH - w->b.h - 6; if (maxy < 24) maxy = 24;
    int bx = -1, by = -1, bz = -1;
    for (int i = 0; i < MAC_NWIN; i++) {
        struct mac_win *o = &st->wins[i];
        if (i == wi || !o->used || o->hidden_by_app || o->state == MW_MIN) continue;
        if (o->z > bz) { bz = o->z; bx = o->b.x; by = o->b.y; }
    }
    if (bx < 0) {   /* 桌上没有别的窗口：居中偏上（macOS 新窗习惯位置） */
        w->b.x = (short)((sw - w->b.w) / 2);
        w->b.y = (short)((sh - MA_DOCKH - w->b.h) / 2 - 10);
        if (w->b.x < 0) w->b.x = 0;
        if (w->b.y < 24) w->b.y = 24;
        return;
    }
    static const short OFF[6][2] = {
        {34, 26}, {68, 52}, {34, -26}, {-34, 26}, {-68, -52}, {0, 0}
    };
    long best = -1; int rx = bx, ry = by;
    for (int k = 0; k < 6; k++) {
        int cx = bx + OFF[k][0], cy = by + OFF[k][1];
        if (cx < 0) cx = 0;
        if (cx > maxx) cx = maxx;
        if (cy < 24) cy = 24;
        if (cy > maxy) cy = maxy;
        struct mac_bounds cand;
        cand.x = (short)cx; cand.y = (short)cy; cand.w = w->b.w; cand.h = w->b.h;
        long ov = 0;
        for (int i = 0; i < MAC_NWIN; i++) {
            struct mac_win *o = &st->wins[i];
            if (i == wi || !o->used || o->hidden_by_app || o->state == MW_MIN) continue;
            ov += ov_area(&cand, &o->b);
        }
        /* 贴边惩罚：纯按重叠面积挑，大窗口永远被顶到右下角「贴死」屏幕边缘，
           圆角被裁、看着像插进屏里。宁可多盖一点也要留出呼吸边。 */
        if (cx == maxx) ov += 9000;
        if (cy == maxy) ov += 9000;
        if (best < 0 || ov < best) { best = ov; rx = cx; ry = cy; }
    }
    w->b.x = (short)rx; w->b.y = (short)ry;
}
static void do_new_window(struct mac_state *st, int app) {
    if (app < 0 || app >= MA_N || !st->apps[app].running) return;
    int wi = find_free_win(st);
    if (wi < 0) return;
    struct mac_win *w = &st->wins[wi];
    w->used = 1; w->app = (unsigned char)app; w->state = MW_NORMAL;
    w->space = (unsigned char)st->cur_space; w->hidden_by_app = 0;
    w->b.w = mac_defs[app].defw ? mac_defs[app].defw : MA_DEFW;
    w->b.h = mac_defs[app].defh ? mac_defs[app].defh : MA_DEFH;
    /* 窗口比可用区还大时缩到可用区（否则标题栏被 Dock 吃掉、内容整块不可见） */
    {
        int sw = st->scr_w > 0 ? st->scr_w : 800;
        int sh = st->scr_h > 0 ? st->scr_h : 600;
        if (w->b.w > sw) w->b.w = (short)sw;
        if (w->b.h > sh - MA_DOCKH) w->b.h = (short)(sh - MA_DOCKH);
    }
    place_new_window(st, w, wi);
    w->restore.x = w->restore.y = w->restore.w = w->restore.h = 0;
    w->z = next_z(st);
    st->apps[app].winmask |= (1u << wi);
    if (st->cur_space >= 0 && st->cur_space < MAC_NSPACE)
        st->spaces[st->cur_space].winmask |= (1u << wi);
    st->focused_win = wi;
    st->active_app = app;
    touch_mru(st, app);
}
static void destroy_win(struct mac_state *st, int wi) {
    if (wi < 0 || wi >= MAC_NWIN || !st->wins[wi].used) return;
    /* 全屏窗口销毁前必须释放独占 Space，否则 MST_FULL 永久占用、多次开关耗尽 Space */
    if (st->wins[wi].state == MW_FULL) exit_fullscreen(st, wi);
    int app = st->wins[wi].app, sp = st->wins[wi].space;
    if (app >= 0 && app < MA_N) st->apps[app].winmask &= ~(1u << wi);
    if (sp >= 0 && sp < MAC_NSPACE) st->spaces[sp].winmask &= ~(1u << wi);
    st->wins[wi].used = 0;
}
static void do_close_win(struct mac_state *st, int wi) {
    if (wi < 0 || wi >= MAC_NWIN || !st->wins[wi].used) return;
    int app = st->wins[wi].app;
    destroy_win(st, wi);
    if (st->focused_win == wi) st->focused_win = pick_focused(st, app);
    /* ★ active_app 不变：关掉最后一个窗口，App 仍在后台、菜单栏仍是它 */
}
static void do_focus_win(struct mac_state *st, int wi) {
    if (wi < 0 || wi >= MAC_NWIN || !st->wins[wi].used) return;
    do_activate(st, st->wins[wi].app);       /* 点窗口 → 激活其 App → 菜单栏刷新 */
    if (st->wins[wi].state == MW_MIN) do_restore(st, wi);
    if (st->wins[wi].space != st->cur_space) do_space_switch(st, st->wins[wi].space);
    st->wins[wi].z = next_z(st);
    st->focused_win = (short)wi;
    st->menu_open = 0;
}
static struct mac_bounds g_full_save[MAC_NWIN];
static unsigned char  g_full_have[MAC_NWIN];
static struct mac_bounds g_zoom_save[MAC_NWIN];
static unsigned char  g_zoom_have[MAC_NWIN];

static void exit_fullscreen(struct mac_state *st, int wi) {
    struct mac_win *w = &st->wins[wi];
    int sp = w->space;
    if (sp > 0 && sp < MAC_NSPACE && st->spaces[sp].type == MST_FULL) {
        st->spaces[sp].used = 0; st->spaces[sp].winmask = 0;
    }
    w->space = 0;
    st->spaces[0].winmask |= (1u << wi);
    w->state = MW_NORMAL;
    if (g_full_have[wi]) { bcopy(&g_full_save[wi],&w->b); g_full_have[wi] = 0; }
    w->restore.x = w->restore.y = w->restore.w = w->restore.h = 0;
    if (st->cur_space == sp) st->cur_space = 0;
}
static void enter_fullscreen(struct mac_state *st, int wi) {
    struct mac_win *w = &st->wins[wi];
    int sp = find_free_space(st);
    if (sp < 0) return;
    st->spaces[sp].used = 1; st->spaces[sp].type = MST_FULL;
    st->spaces[sp].app = w->app; st->spaces[sp].winmask = (1u << wi);
    int old = w->space;
    if (old >= 0 && old < MAC_NSPACE) st->spaces[old].winmask &= ~(1u << wi);
    if (w->state != MW_FULL) { g_full_save[wi] = w->b; g_full_have[wi] = 1; }
    /* b 保持普通态矩形：渲染层按 state==MW_FULL 自己算全屏矩形，
       退出时才能原样还原，不会被「全屏矩形」覆盖掉 restore。 */
    w->state = MW_FULL;
    w->space = (unsigned char)sp;
    st->cur_space = (short)sp;                /* 全屏 App 独占并切入该 Space */
    st->active_app = w->app;
    st->focused_win = (short)wi;
}
static void do_minimize(struct mac_state *st, int wi) {
    if (wi < 0 || wi >= MAC_NWIN || !st->wins[wi].used || st->wins[wi].state == MW_MIN) return;
    int app = st->wins[wi].app;
    if (st->wins[wi].state == MW_FULL) exit_fullscreen(st, wi);
    st->wins[wi].state = MW_MIN;
    if (st->focused_win == wi) st->focused_win = pick_focused(st, app);
}
static void do_restore(struct mac_state *st, int wi) {
    if (wi < 0 || wi >= MAC_NWIN || !st->wins[wi].used) return;
    if (st->wins[wi].state == MW_FULL) exit_fullscreen(st, wi);
    st->wins[wi].state = MW_NORMAL;
    st->wins[wi].hidden_by_app = 0;
    if (st->wins[wi].app < MA_N) st->apps[st->wins[wi].app].hidden = 0;
    if (st->wins[wi].space != st->cur_space) do_space_switch(st, st->wins[wi].space);
    st->wins[wi].z = next_z(st);
    do_activate(st, st->wins[wi].app);
    st->focused_win = (short)wi;
}
static void do_fullscreen(struct mac_state *st, int wi, int option) {
    if (wi < 0 || wi >= MAC_NWIN || !st->wins[wi].used) return;
    struct mac_win *w = &st->wins[wi];
    if (w->state == MW_FULL) { exit_fullscreen(st, wi); return; }
    if (option) {   /* Option + 绿：普通 zoom，不建 Space */
        if (g_zoom_have[wi]) {
            bcopy(&g_zoom_save[wi],&w->b); g_zoom_have[wi] = 0;
        } else {
            g_zoom_save[wi] = w->b; g_zoom_have[wi] = 1;
            w->b.x=0; w->b.y=24;
            w->b.w=st->scr_w > 0 ? st->scr_w : 800;
            w->b.h=(st->scr_h > 0 ? st->scr_h : 600) - 24;
        }
        return;
    }
    enter_fullscreen(st, wi);
}

/* ---- Dock ---- */
static void do_dock_click(struct mac_state *st, int app) {
    if (app < 0 || app >= MA_N) return;
    if (!st->apps[app].running) { do_launch(st, app, 0); return; }
    if (st->apps[app].hidden) {
        st->apps[app].hidden = 0;
        for (int i = 0; i < MAC_NWIN; i++)
            if (st->apps[app].winmask & (1u << i)) st->wins[i].hidden_by_app = 0;
    }
    int vc = visible_count(st, app);
    if (win_count(st, app) > 0 && vc == 0) {   /* 全部最小化 → 恢复 */
        for (int i = 0; i < MAC_NWIN; i++)
            if ((st->apps[app].winmask & (1u << i)) && st->wins[i].state == MW_MIN)
                do_restore(st, i);
    }
    do_activate(st, app);
    /* 把该 App 的可见窗口整体抬到最上层，但保持它们之间的相对 z 顺序不变 */
    {
        int nvis = 0;
        for (int i = 0; i < MAC_NWIN; i++)
            if ((st->apps[app].winmask & (1u << i)) && win_visible(st, i)) nvis++;
        int last = -1;
        for (int k = 0; k < nvis; k++) {
            int sel = -1, sz = 0x7fffffff;
            for (int i = 0; i < MAC_NWIN; i++) {
                if (!(st->apps[app].winmask & (1u << i)) || !win_visible(st, i)) continue;
                int z = st->wins[i].z;
                if (z > last && z < sz) { sz = z; sel = i; }
            }
            if (sel < 0) break;
            last = sz;
            st->wins[sel].z = next_z(st);
        }
    }
    st->focused_win = pick_focused(st, app);
    /* App 在跑但一个窗口都没有（用户关了最后一个窗）→ 新开一个。
       否则点 Dock 图标只动菜单栏、屏幕上毫无反应，像坏了一样。
       Launchpad 这类无窗口 App（no_window=1）不适用。 */
    if (win_count(st, app) == 0 && !mac_defs[app].no_window) do_new_window(st, app);
}
static void do_dock_add(struct mac_state *st, int app) {
    if (app >= 0 && app < MA_N) st->dock_mask |= (1u << app);
}
static void do_dock_remove(struct mac_state *st, int app) {
    if (app < 0 || app >= MA_N) return;
    if (mac_defs[app].dock_zone == 1) return;  /* 左侧常驻项不可移除 */
    st->dock_mask &= ~(1u << app);
}

/* ---- 焦点切换 / Space ---- */
static void do_cmdtab(struct mac_state *st, int backward) {
    int order[MA_N], n = 0;
    for (int i = 0; i < st->mru_n; i++) {
        int x = st->mru[i];
        if (st->apps[x].running && !st->apps[x].hidden) order[n++] = x;
    }
    if (n == 0) return;
    if (n == 1) { do_activate(st, order[0]); return; }
    int at = 0;
    for (int i = 0; i < n; i++) if (order[i] == st->active_app) { at = i; break; }
    int next = backward ? (at - 1 + n) % n : (at + 1) % n;
    do_activate(st, order[next]);
}
static void do_space_switch(struct mac_state *st, int sp) {
    if (sp < 0 || sp >= MAC_NSPACE || !st->spaces[sp].used) return;
    st->cur_space = (short)sp;
    if (st->spaces[sp].type == MST_FULL && st->spaces[sp].app < MA_N)
        do_activate(st, st->spaces[sp].app);
    else if (st->spaces[sp].winmask) {
        for (int i = MAC_NWIN - 1; i >= 0; i--)
            if (st->spaces[sp].winmask & (1u << i)) { do_activate(st, st->wins[i].app); break; }
    } else do_activate(st, MA_FINDER);
}

/* ---- 菜单点击 ---- */
static void do_menu_click(struct mac_state *st, int action, int win) {
    st->menu_open = 0;
    switch (action) {
        case MACT_SETTINGS: do_launch(st, MA_SETTINGS, 0); break;
        case MACT_FORCEQUIT: st->forcequit_open = 1; break;
        case MACT_NEWWINDOW: do_new_window(st, st->active_app); break;
        case MACT_CLOSEWINDOW: if (st->focused_win >= 0) do_close_win(st, st->focused_win); break;
        case MACT_MINIMIZE:    if (st->focused_win >= 0) do_minimize(st, st->focused_win); break;
        case MACT_FULLSCREEN:  if (st->focused_win >= 0) do_fullscreen(st, st->focused_win, 0); break;
        case MACT_HIDE: do_hide(st, st->active_app); break;
        case MACT_QUIT: do_quit(st, st->active_app, 0); break;
        case MACT_FRONTALL: {
            for (int i = 0; i < MAC_NWIN; i++)
                if ((st->apps[st->active_app].winmask & (1u << i)) && win_visible(st, i)) st->wins[i].z = next_z(st);
            st->focused_win = pick_focused(st, st->active_app);
            break;
        }
        case MACT_FOCUSWIN: if (win >= 0) do_focus_win(st, win); break;
        case MACT_SPOTLIGHT: st->spotlight_open = 1; break;
        case MACT_LAUNCHPAD: st->launchpad_open = 1; break;
        default: break;  /* about/recent/sleep/restart/shutdown/lock/generic → UI 呈现 */
    }
}

/* ---- 事件分发 ---- */
void mac_dispatch(struct mac_state *st, int evt, int a, int b) {
    st->t++;
    st->last_evt = (unsigned char)evt;
    switch (evt) {
        case ME_LAUNCH:        do_launch(st, a, b); break;
        case ME_QUIT:          do_quit(st, a ? a : st->active_app, b); break;
        case ME_ACTIVATE:      do_activate(st, a); break;
        case ME_HIDE:          do_hide(st, a ? a : st->active_app); break;
        case ME_NEWWIN:        do_new_window(st, a ? a : st->active_app); break;
        case ME_FOCUSWIN:      do_focus_win(st, a); break;
        case ME_CLOSEWIN:      do_close_win(st, a); break;
        case ME_MINWIN:        do_minimize(st, a); break;
        case ME_RESTOREWIN:    do_restore(st, a); break;
        case ME_FULLSCREEN:    do_fullscreen(st, a, 0); break;
        case ME_ZOOM:          do_fullscreen(st, a, 1); break;
        case ME_DOCKCLICK:     do_dock_click(st, a); break;
        case ME_DOCKRESTORE:   do_restore(st, a); break;
        case ME_DOCKADD:       do_dock_add(st, a); break;
        case ME_DOCKREMOVE:    do_dock_remove(st, a); break;
        case ME_CMDTAB:        do_cmdtab(st, b); break;
        case ME_CLICKDESKTOP:  do_activate(st, MA_FINDER); break;
        case ME_MENUOPEN:      st->menu_open = 1; st->menu_which = (unsigned char)a; st->menu_app = (unsigned char)(a == MMS_APP ? (b ? b : st->active_app) : 0); break;
        case ME_MENUCLICK:     do_menu_click(st, a, b); break;
        case ME_SPOTLIGHT_TOGGLE:
            st->spotlight_open = (unsigned char)(b ? 1 : (a ? 1 : !st->spotlight_open));
            if (!st->spotlight_open) { /* query 由渲染层管理，内核不存长串 */ }
            st->menu_open = 0; break;
        case ME_LAUNCHPAD:     st->launchpad_open = (unsigned char)(a ? 1 : !st->launchpad_open); break;
        case ME_SPACE:         do_space_switch(st, a); break;
        case ME_FORCEQUIT:     st->forcequit_open = (unsigned char)(a ? 1 : !st->forcequit_open); break;
        default: break;
    }
}

/* ---- 派生查询 ---- */
int mac_app_running(struct mac_state *st, int app) { return app >= 0 && app < MA_N && st->apps[app].running; }
int mac_app_hidden(struct mac_state *st, int app) { return app >= 0 && app < MA_N && st->apps[app].hidden; }
int mac_app_pid(struct mac_state *st, int app) { return app >= 0 && app < MA_N ? st->apps[app].pid : 0; }
int mac_active(struct mac_state *st) { return st->active_app; }
int mac_focused(struct mac_state *st) { return st->focused_win; }
int mac_win_count(struct mac_state *st, int app) { return win_count(st, app); }
int mac_win_state(struct mac_state *st, int wi) { return wi >= 0 && wi < MAC_NWIN && st->wins[wi].used ? st->wins[wi].state : 0; }
int mac_win_app(struct mac_state *st, int wi) { return wi >= 0 && wi < MAC_NWIN && st->wins[wi].used ? st->wins[wi].app : -1; }
struct mac_bounds mac_win_bounds(struct mac_state *st, int wi) {
    struct mac_bounds r;
    if (!st || wi < 0 || wi >= MAC_NWIN || !st->wins[wi].used) {
        r.x = r.y = r.w = r.h = 0;
        return r;
    }
    r = st->wins[wi].b;
    return r;
}
int mac_menu_for_active(struct mac_state *st, const char **out, int cap) {
    int app = st->active_app;
    if (app < 0 || app >= MA_N) return 0;
    int n = mac_defs[app].nmenu, k = n < cap ? n : cap;
    for (int i = 0; i < k; i++) out[i] = mac_defs[app].menus[i];
    return k;
}
int mac_window_menu_wins(struct mac_state *st, int *out, int cap) {
    int app = st->active_app, n = 0;
    if (app < 0 || app >= MA_N) return 0;
    for (int i = 0; i < MAC_NWIN && n < cap; i++)
        if ((st->apps[app].winmask & (1u << i)) && st->wins[i].used) out[n++] = i;
    return n;
}
int mac_dock_has(struct mac_state *st, int app) { return app >= 0 && app < MA_N && (st->dock_mask & (1u << app)); }
int mac_dock_zone(struct mac_state *st, int app) {
    (void)st;
    return app >= 0 && app < MA_N ? mac_defs[app].dock_zone : 0;
}
int mac_minimized_wins(struct mac_state *st, int *out, int cap) {
    int n = 0;
    for (int i = 0; i < MAC_NWIN && n < cap; i++)
        if (st->wins[i].used && st->wins[i].state == MW_MIN) out[n++] = i;
    return n;
}

/* ---- Spotlight 四则计算（递归下降，整数） ---- */
static const char *cp;
static int expr(int *ok);
static int factor(int *ok) {
    while (*cp == ' ') cp++;
    if (*cp == '(') { cp++; int v = expr(ok); while (*cp == ' ') cp++; if (*cp == ')') cp++; return v; }
    if (*cp == '-') { cp++; return -factor(ok); }
    int neg = 0, any = 0, v = 0;
    if (*cp == '+') cp++;
    while (*cp >= '0' && *cp <= '9') {
        int d = *cp - '0';
        if (v > (2147483647 - d) / 10) { *ok = 0; return 0; }  /* 字面量溢出 */
        v = v * 10 + d; cp++; any = 1;
    }
    if (!any) { *ok = 0; return 0; }
    (void)neg;
    return v;
}
static int term(int *ok) {
    int v = factor(ok);
    for (;;) {
        while (*cp == ' ') cp++;
        if (*cp == '*') { cp++; int r = factor(ok); if (__builtin_mul_overflow(v, r, &v)) { *ok = 0; return 0; } }
        else if (*cp == '/') { cp++; int r = factor(ok); if (r == 0 || (v == (-2147483647-1) && r == -1)) { *ok = 0; return 0; } v = v / r; }
        else break;
    }
    return v;
}
static int expr(int *ok) {
    int v = term(ok);
    for (;;) {
        while (*cp == ' ') cp++;
        if (*cp == '+') { cp++; int r = term(ok); if (__builtin_add_overflow(v, r, &v)) { *ok = 0; return 0; } }
        else if (*cp == '-') { cp++; int r = term(ok); if (__builtin_sub_overflow(v, r, &v)) { *ok = 0; return 0; } }
        else break;
    }
    return v;
}
/* 文件命中计数（虚拟文件集，UTF-8 子串匹配即可） */
static const char *const SPOT_FILES[] = {
    "项目计划书.pdf", "会议纪要.md", "壁纸.jpg", "README.txt", "预算表.numbers"
};
int mac_spotlight_search(const char *q, int *app_hit_mask, int *file_hit_count,
                         int *calc_valid, int *calc_val) {
    *app_hit_mask = 0; *file_hit_count = 0; *calc_valid = 0; *calc_val = 0;
    if (!q || !*q) return 0;
    for (int i = 0; i < MA_N; i++) {
        if (mac_ihas(mac_defs[i].cn, q) || mac_ihas(mac_defs[i].en, q))
            *app_hit_mask |= (1 << i);
    }
    for (int i = 0; i < 5; i++) if (mac_ihas(SPOT_FILES[i], q)) (*file_hit_count)++;
    /* 仅当表达式只含数字、空格与四则运算符及括号，且含运算符时才当作计算 */
    int has_op = 0, valid_chars = 1;
    for (const char *p = q; *p; p++) {
        char c = *p;
        if (c >= '0' && c <= '9') continue;
        if (c == ' ' || c == '+' || c == '-' || c == '*' || c == '/' || c == '(' || c == ')') {
            if (c=='+'||c=='-'||c=='*'||c=='/') has_op = 1;
            continue;
        }
        valid_chars = 0; break;
    }
    if (valid_chars && has_op) {
        int qlen = 0, depth = 0, maxdepth = 0, ok_len = 1;
        for (const char *p = q; *p; p++) {
            if (++qlen > 64) { ok_len = 0; break; }
            if (*p == '(') { if (++depth > 16) { ok_len = 0; break; } if (depth > maxdepth) maxdepth = depth; }
            else if (*p == ')') { if (depth > 0) depth--; }
        }
        if (!ok_len || depth != 0) valid_chars = 0;
    }
    if (valid_chars && has_op) {
        cp = q; int ok = 1;
        int v = expr(&ok);
        while (*cp == ' ') cp++;
        if (ok && *cp == 0) { *calc_valid = 1; *calc_val = v; }
    }
    return (*app_hit_mask != 0) || (*file_hit_count > 0) || *calc_valid;
}

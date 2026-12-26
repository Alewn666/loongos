/* ============================================================================
 * office.c —— 71.0：星办公（LoongOffice）三件套骨架
 * ----------------------------------------------------------------------------
 * 用户诉求（2026-12-26）：做一个类似 Office / WPS 的软件，先把套件外壳和
 * 「星文 Writer / 星表 Sheet / 星演 Slides」三个入口立起来。
 *
 * 本轮最小可用范围（骨架）：
 *   外壳   —— 顶部深色栏 + 三个标签（文字 / 表格 / 演示）+ 右上状态提示；
 *   文字   —— 多行文本编辑（ASCII 输入 / 回车 / 退格 / 复制粘贴）、自动折行、
 *             滚轮上翻、「新建 / 打开 / 保存」到 /home/office_writer.txt；
 *   表格   —— 6 列 × 8 行网格、点选单元格、输入数字/文本/公式（=SUM(A1:A3)、
 *             =A1+B1*2 等四则与区间引用）、回车提交、行列头、选中高亮、
 *             新建 / 打开 / 保存 CSV 到 /home/office_sheet.csv；
 *   演示   —— 3 页幻灯片缩略图列表 + 画布预览 + 上一页/下一页/放映，
 *             放映时整块深色背景放大显示，点按或空格翻页、Esc 退出。
 *
 * 诚实边界（下一阶段再补，写在交付报告里）：
 *   - 键盘仍是 USB HID ASCII，没有中文输入法；中文用于显示（演示/默认文案）；
 *   - 字库仍是 1009 个界面用字，编辑器不保证任意汉字可见（后续换 3755 字库）；
 *   - 文档/表格缓冲走 kmalloc（文字 8KB、表格 8×6×64B、CSV 4KB），不占 BSS；
 *   - 不做 .doc/.docx 兼容，文本/CSV 是自有轻量交换格式。
 * ==========================================================================*/
#include "loongos.h"
#include "fs.h"
#include "path.h"
#include <stdint.h>
#include "gfx.h"
#include "gfx_draw.h"
#include "deskextra.h"
#include "office.h"
#include "mm.h"

/* ---- 配色（浅色办公主题，和两套桌面的窗口壳统一） ---- */
#define OC_BAR      0x1F2937u   /* 顶栏深灰蓝 */
#define OC_TAB_OFF  0x374151u
#define OC_TAB_ON   0x0A84FFu
#define OC_TEXT     0x111827u
#define OC_DIM      0x6B7280u
#define OC_PANEL    0xF3F4F6u
#define OC_PANEL2   0xE5E7EBu
#define OC_LINE     0xD1D5DBu
#define OC_BLUE     0x0A84FFu
#define OC_SEL      0xDBEAFEu
#define OC_SELEDIT  0xEFF6FFu
#define OC_OK       0x6EE7B7u
#define OC_ERR      0xFCA5A5u
#define OC_WHITE    0xFFFFFFFFu
#define OC_TRANS    0xFFFFFFFFu

/* ---- 容量 ---- */
#define OFF_WCAP    8192        /* Writer 文档缓冲 */
#define OFF_CSV     4096        /* Sheet CSV 缓冲 */
#define OFF_SCELL   64          /* 单单元格字符缓冲 */
#define OFF_SROWS   8
#define OFF_SCOLS   6
#define OFF_NTAB    3
#define OFF_NSLIDE  3

#define OFF_TAB_Y0  4
#define OFF_TAB_H   22
#define OFF_TAB_W   52
#define OFF_TAB_GAP 4
#define OFF_TAB_X0  70
#define OFF_TOP_H   30
#define OFF_TOOL_Y  38
#define OFF_TOOL_H  22
#define OFF_TOOL_W  52
#define OFF_TOOL_S  58

#define OFF_DEF_WPATH "/home/office_writer.txt"
#define OFF_DEF_SPATH "/home/office_sheet.csv"
#define OFF_SAV_MAXDIR 12

struct off_cell { char txt[OFF_SCELL]; };

static struct {
    int inited;
    int oom;
    int tab;                    /* 0=文字 1=表格 2=演示 */
    char msg[40];
    int  msg_kind;              /* 1=成功 2=失败 */
    /* ---- Writer ---- */
    char *wbuf;
    int   wlen;
    int   wscroll;              /* 从末尾向上滚的行数 */
    char  wpath[PATH_CAP];      /* 当前保存/打开路径（可通过「另存为」更换） */
    /* ---- Sheet ---- */
    struct off_cell *cells;
    char *csv;
    int   sr, sc;               /* 选中单元格 */
    int   sedit;                /* 正在编辑选中格 */
    char  sedit_buf[OFF_SCELL];
    int   sedit_len;
    char  spath[PATH_CAP];
    /* ---- 另存为：保存位置选择对话框 ---- */
    int   sav_open;
    int   sav_tab;              /* 0=文字 1=表格 */
    char  sav_dir[PATH_CAP];
    char  sav_name[64];
    int   sav_name_len;
    int   sav_scroll;
    char  sav_msg[40];
    int   sav_msg_kind;
    /* ---- Slides ---- */
    int   slide;
    int   playing;
} g_off;

/* ---- 端到端诊断符号（HMP 读内存用；不进任何菜单/帮助） ---- */
volatile int g_office_tab;
volatile int g_office_wlen;
volatile int g_office_sr, g_office_sc;
volatile int g_office_sedit;
volatile int g_office_slide, g_office_playing;
volatile unsigned int g_office_wbuf_addr;
volatile int g_office_values[OFF_SROWS * OFF_SCOLS];   /* 表格每格求值结果 */
/* 保存位置 / 文件关联诊断（测试读内存；不进 help/菜单） */
volatile int g_office_sav_open;
volatile int g_office_sav_tab;
volatile char g_office_wpath[PATH_CAP];
volatile char g_office_spath[PATH_CAP];
volatile char g_office_sav_dir[PATH_CAP];
volatile char g_office_sav_name[64];
volatile int g_office_last_open_mode;  /* 1=星办公按 .txt/.md/.log 打开，2=按 .csv 打开 */

static void off_sync(void)
{
    g_office_tab = g_off.tab;
    g_office_wlen = g_off.wlen;
    g_office_sr = g_off.sr;
    g_office_sc = g_off.sc;
    g_office_sedit = g_off.sedit;
    g_office_slide = g_off.slide;
    g_office_playing = g_off.playing;
    g_office_wbuf_addr = (unsigned int)(unsigned long)g_off.wbuf;
    g_office_sav_open = g_off.sav_open;
    g_office_sav_tab = g_off.sav_tab;
    for (int i = 0; i < PATH_CAP; i++) {
        g_office_wpath[i] = (volatile char)g_off.wpath[i];
        g_office_spath[i] = (volatile char)g_off.spath[i];
        g_office_sav_dir[i] = (volatile char)g_off.sav_dir[i];
    }
    for (int i = 0; i < 64; i++) g_office_sav_name[i] = (volatile char)g_off.sav_name[i];
}

/* ---- 小工具（不引 libc；与 desktop.c 的 my_* 同风格） ---- */
static int off_strlen(const char *s) { int n = 0; while (s[n]) n++; return n; }

static void off_copy_n(char *d, const char *s, int cap)
{
    int i = 0;
    if (cap <= 0) return;
    for (; i < cap - 1 && s[i]; i++) d[i] = s[i];
    d[i] = 0;
}

static int off_itoa(char *b, long v)
{
    char t[24];
    int n = 0, k = 0;
    unsigned long u;
    if (v < 0) { b[k++] = '-'; u = (unsigned long)(-(v + 1)) + 1UL; }
    else u = (unsigned long)v;
    do { t[n++] = (char)('0' + (int)(u % 10UL)); u /= 10UL; } while (u);
    while (n > 0) b[k++] = t[--n];
    b[k] = 0;
    return k;
}

static void off_msg(const char *s, int kind)
{
    off_copy_n(g_off.msg, s, (int)sizeof(g_off.msg));
    g_off.msg_kind = kind;
}

static void off_damage(void)
{
    gfx_damage((struct gfx_rect){0, 0, gfx_width(), gfx_height()});
}

/* UTF-8 码点占几字节；非法序列 / 截断按 1 字节处理，保证循环前进 */
static int off_u8_len(const unsigned char *s, int left)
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

/* 解出一个码点并推进指针（常量字符串，均合法 UTF-8） */
static int off_u8_decode(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    int cp, n;
    if (s[0] < 0x80) { cp = s[0]; n = 1; }
    else if ((s[0] & 0xE0) == 0xC0) {
        cp = ((int)(s[0] & 0x1F) << 6) | (s[1] & 0x3F); n = 2;
    } else if ((s[0] & 0xF0) == 0xE0) {
        cp = ((int)(s[0] & 0x0F) << 12) | ((int)(s[1] & 0x3F) << 6) | (s[2] & 0x3F); n = 3;
    } else if ((s[0] & 0xF8) == 0xF0) {
        cp = ((int)(s[0] & 0x07) << 18) | ((int)(s[1] & 0x3F) << 12) |
             ((int)(s[2] & 0x3F) << 6) | (s[3] & 0x3F); n = 4;
    } else { cp = '?'; n = 1; }
    *ps = (const char *)(s + n);
    return cp;
}

/* ---- 大号点阵文字：按整数倍放大 fb_query_glyph 的字形（演示页标题/要点用） ---- */
static int off_big_text_w(const char *s, int sc)
{
    int w = 0;
    while (*s) {
        int cp = off_u8_decode(&s);
        w += (cp < 128 ? 8 : 16) * sc;
    }
    return w;
}

static void off_big_text(int x, int y, const char *s, u32 fg, int sc)
{
    while (*s) {
        int cp = off_u8_decode(&s);
        const u8 *bmp = 0;
        int w = 0, h = 0, rb = 0, bpp = 0;
        if (fb_query_glyph((u32)cp, &bmp, &w, &h, &rb, &bpp) != 0 || !bmp) { continue; }
        for (int r = 0; r < h; r++) {
            for (int cx = 0; cx < w; cx++) {
                int on = 0;
                if (bpp == 1) on = (bmp[r * rb + (cx >> 3)] >> (7 - (cx & 7))) & 1;
                else if (bpp == 4) {
                    u8 b = bmp[r * rb + (cx >> 1)];
                    on = ((cx & 1) ? (b & 15) : (b >> 4)) >= 8;
                } else on = 1;
                if (on) gfx_fill((struct gfx_rect){x + cx * sc, y + r * sc, sc, sc}, fg);
            }
        }
        x += w * sc;
    }
}

/* ---- 文件小工具（统一走 loongfs 根文件系统） ---- */
static int off_fs_write(const char *path, const char *data, int len)
{
    int ino = fs_lookup(path);
    if (ino <= 0) {
        fs_createfile(path);
        ino = fs_lookup(path);
    }
    if (ino <= 0) return -1;
    return fs_setfile(ino, (const u8 *)data, (u32)len) == 0 ? 0 : -1;
}

static int off_fs_read(const char *path, char *buf, int cap)
{
    int ino = fs_lookup(path);
    if (ino <= 0 || cap <= 1) return -1;
    if (fs_filetype(ino) != FS_T_FILE) return -1;
    int n = fs_readfile(ino, (u8 *)buf, (u32)(cap - 1));
    if (n < 0) return -1;
    if (n > cap - 1) n = cap - 1;
    buf[n] = 0;
    return n;
}

/* ============================================================================
 * 数据初始化
 * ==========================================================================*/
static const char OFF_DOC0[] =
    "星办公 · 文字\n"
    "\n"
    "这是一个可以输入、换行和保存的中文文档。\n"
    "改完以后按「保存」或 Ctrl+S，存到 /home/office_writer.txt。\n"
    "\n"
    "现在支持英文键盘输入；拼音输入法和更大的字库会在下一阶段加入。\n"
    "点上方「表格」「演示」可以切换到另外两个入口。\n";

static void off_reset_doc(void)
{
    int n = 0;
    if (!g_off.wbuf) return;
    while (OFF_DOC0[n] && n < OFF_WCAP - 1) { g_off.wbuf[n] = OFF_DOC0[n]; n++; }
    g_off.wbuf[n] = 0;
    g_off.wlen = n;
    g_off.wscroll = 0;
}

static void off_sheet_clear(void)
{
    if (!g_off.cells) return;
    for (int i = 0; i < OFF_SROWS * OFF_SCOLS; i++) g_off.cells[i].txt[0] = 0;
    g_off.sr = 0; g_off.sc = 0;
    g_off.sedit = 0; g_off.sedit_len = 0; g_off.sedit_buf[0] = 0;
}

static void off_sheet_demo(void)
{
    if (!g_off.cells) return;
    off_sheet_clear();
    off_copy_n(g_off.cells[0 * OFF_SCOLS + 0].txt, "12", OFF_SCELL);
    off_copy_n(g_off.cells[1 * OFF_SCOLS + 0].txt, "8", OFF_SCELL);
    off_copy_n(g_off.cells[2 * OFF_SCOLS + 0].txt, "4", OFF_SCELL);
    off_copy_n(g_off.cells[3 * OFF_SCOLS + 0].txt, "=SUM(A1:A3)", OFF_SCELL);
    off_copy_n(g_off.cells[0 * OFF_SCOLS + 1].txt, "2", OFF_SCELL);
    off_copy_n(g_off.cells[1 * OFF_SCOLS + 1].txt, "3", OFF_SCELL);
    off_copy_n(g_off.cells[2 * OFF_SCOLS + 1].txt, "4", OFF_SCELL);
    off_copy_n(g_off.cells[3 * OFF_SCOLS + 1].txt, "=SUM(B1:B3)", OFF_SCELL);
    off_copy_n(g_off.cells[0 * OFF_SCOLS + 2].txt, "=A4+B4", OFF_SCELL);
}

static void off_ensure(void)
{
    if (g_off.inited) return;
    g_off.inited = 1;
    g_off.wbuf = (char *)kzalloc(OFF_WCAP);
    g_off.cells = (struct off_cell *)kzalloc(sizeof(struct off_cell) * OFF_SROWS * OFF_SCOLS);
    g_off.csv = (char *)kzalloc(OFF_CSV);
    if (!g_off.wbuf || !g_off.cells || !g_off.csv) { g_off.oom = 1; return; }
    g_off.tab = 0;
    g_off.slide = 0;
    g_off.playing = 0;
    g_off.msg[0] = 0;
    off_copy_n(g_off.wpath, OFF_DEF_WPATH, PATH_CAP);
    off_copy_n(g_off.spath, OFF_DEF_SPATH, PATH_CAP);
    g_off.sav_open = 0;
    off_reset_doc();
    off_sheet_demo();
}

/* ============================================================================
 * 通用绘制：顶栏 + 标签 + 提示
 * ==========================================================================*/
static struct gfx_rect off_tab_rect(struct gfx_rect c, int i)
{
    return (struct gfx_rect){c.x + OFF_TAB_X0 + i * (OFF_TAB_W + OFF_TAB_GAP),
                             c.y + OFF_TAB_Y0, OFF_TAB_W, OFF_TAB_H};
}

static struct gfx_rect off_tool_rect(struct gfx_rect c, int k)
{
    return (struct gfx_rect){c.x + 8 + k * OFF_TOOL_S, c.y + OFF_TOOL_Y,
                             OFF_TOOL_W, OFF_TOOL_H};
}

static void off_draw_btn_rect(struct gfx_rect r, const char *label, int primary)
{
    u32 bg = primary ? OC_BLUE : OC_PANEL2;
    u32 fg = primary ? OC_WHITE : OC_TEXT;
    gfx_roundrect(r, bg, 4);
    int tw = gfx_text_w(label);
    gfx_text(r.x + (r.w - tw) / 2, r.y + (r.h - 16) / 2, label, fg, OC_TRANS);
}

static void off_draw_top(struct gfx_rect c)
{
    static const char *const tabs[OFF_NTAB] = {"文字", "表格", "演示"};
    gfx_fill((struct gfx_rect){c.x, c.y, c.w, OFF_TOP_H}, OC_BAR);
    gfx_text(c.x + 10, c.y + 7, "星办公", OC_WHITE, OC_TRANS);
    for (int i = 0; i < OFF_NTAB; i++) {
        struct gfx_rect r = off_tab_rect(c, i);
        int on = (g_off.tab == i);
        gfx_roundrect(r, on ? OC_TAB_ON : OC_TAB_OFF, 4);
        int tw = gfx_text_w(tabs[i]);
        gfx_text(r.x + (r.w - tw) / 2, r.y + 3, tabs[i], on ? OC_WHITE : OC_LINE, OC_TRANS);
    }
    if (g_off.msg[0]) {
        int tw = gfx_text_w(g_off.msg);
        int mx = c.x + c.w - 8 - tw;
        if (mx > c.x + OFF_TAB_X0 + OFF_NTAB * (OFF_TAB_W + OFF_TAB_GAP) + 4)
            gfx_text(mx, c.y + 7, g_off.msg, g_off.msg_kind == 2 ? OC_ERR : OC_OK, OC_TRANS);
    }
}

/* ============================================================================
 * 文字 Writer
 * ==========================================================================*/
static void off_w_save(void)
{
    if (!g_off.wbuf) return;
    if (off_fs_write(g_off.wpath, g_off.wbuf, g_off.wlen) == 0)
        off_msg("已保存", 1);
    else
        off_msg("保存失败", 2);
}

static void off_w_open(void)
{
    if (!g_off.wbuf) return;
    int n = off_fs_read(g_off.wpath, g_off.wbuf, OFF_WCAP);
    if (n < 0) { off_msg("没有已保存文档", 2); return; }
    g_off.wlen = n;
    g_off.wscroll = 0;
    off_msg("已打开", 1);
}

static void off_w_new(void)
{
    if (!g_off.wbuf) return;
    g_off.wbuf[0] = 0;
    g_off.wlen = 0;
    g_off.wscroll = 0;
    off_copy_n(g_off.wpath, OFF_DEF_WPATH, PATH_CAP);
    off_msg("已新建", 1);
}

/* 取一条可视折行：从 pos 起，按 maxw 折行；返回该行显示宽度，*next 为下一行起点
   （行尾的 '\n' 被跳过）。pos == len 时返回空行（文件末尾/末尾换行后的光标行）。 */
static int off_wrap_line(const char *buf, int len, int pos, int maxw, int *next)
{
    int x = 0, k = pos;
    if (k >= len) { *next = k; return 0; }
    while (k < len) {
        unsigned char b = (unsigned char)buf[k];
        if (b == '\n') { k++; break; }
        int bl = off_u8_len((const unsigned char *)buf + k, len - k);
        int cw = (bl == 1) ? 8 : 16;
        if (x + cw > maxw && k > pos) break;
        x += cw;
        k += bl;
    }
    *next = k;
    return x;
}

static void off_draw_writer(struct gfx_rect c)
{
    struct gfx_rect b0 = off_tool_rect(c, 0);
    char *buf = g_off.wbuf;
    int len = g_off.wlen;

    off_draw_btn_rect(off_tool_rect(c, 0), "新建", 0);
    off_draw_btn_rect(off_tool_rect(c, 1), "打开", 0);
    off_draw_btn_rect(off_tool_rect(c, 2), "保存", 1);
    off_draw_btn_rect(off_tool_rect(c, 3), "另存为", 0);
    {
        struct gfx_rect pt = {b0.x + 4 * OFF_TOOL_S + 4, c.y + OFF_TOOL_Y + 3,
                              c.x + c.w - 8 - (b0.x + 4 * OFF_TOOL_S + 4), 16};
        if (pt.w > 16) {
            gfx_clip_push(pt);
            gfx_text(pt.x, pt.y, g_off.wpath, OC_DIM, OC_TRANS);
            gfx_clip_pop();
        }
    }

    struct gfx_rect box = {c.x + 8, c.y + 66, c.w - 16, c.h - 88};
    if (box.h < 40) box.h = 40;
    gfx_fill(box, OC_WHITE);
    gfx_rect_draw(box, OC_LINE, 1);

    struct gfx_rect inner = {box.x + 6, box.y + 5, box.w - 12, box.h - 10};
    int maxw = inner.w;
    if (maxw < 16) maxw = 16;
    int vis = inner.h / 20;
    if (vis < 1) vis = 1;

    /* 第一遍：统计可视行数 */
    int total = 0, pos = 0;
    for (;;) {
        int nx = 0;
        (void)off_wrap_line(buf, len, pos, maxw, &nx);
        total++;
        if (nx <= pos) break;              /* 已到末尾（pos==len 且无前行） */
        pos = nx;
        if (pos >= len) {
            if (len > 0 && buf[len - 1] == '\n') total++;   /* 末尾空光标行 */
            break;
        }
    }
    if (total < 1) total = 1;

    int start = total - vis - g_off.wscroll;
    if (start < 0) start = 0;
    if (g_off.wscroll > total - 1) g_off.wscroll = total - 1;
    if (g_off.wscroll > 0) start = total - vis - g_off.wscroll;
    if (start < 0) start = 0;

    gfx_clip_push(inner);
    pos = 0;
    for (int li = 0; li < total; li++) {
        int nx = 0;
        int lw = off_wrap_line(buf, len, pos, maxw, &nx);
        int lend = nx;
        if (lend > pos && buf[lend - 1] == '\n') lend--;
        if (li >= start && li < start + vis) {
            int yy = inner.y + (li - start) * 20;
            if (lend > pos) {
                char lb[256];
                int n = lend - pos;
                if (n > (int)sizeof(lb) - 1) n = (int)sizeof(lb) - 1;
                for (int i = 0; i < n; i++) lb[i] = buf[pos + i];
                lb[n] = 0;
                gfx_text(inner.x, yy, lb, OC_TEXT, OC_TRANS);
            }
            if (li == total - 1) {         /* 光标始终在文末 */
                int cx = inner.x + lw;
                if (cx > inner.x + inner.w - 2) cx = inner.x + inner.w - 2;
                gfx_fill((struct gfx_rect){cx, yy, 2, 16}, OC_BLUE);
            }
        }
        pos = nx;
    }
    gfx_clip_pop();

    /* 底部提示 */
    if (box.y + box.h + 2 < c.y + c.h)
        gfx_text(c.x + 10, box.y + box.h + 2, "Ctrl+S 保存 · Ctrl+O 打开 · 另存为可选保存位置 · 滚轮上翻", OC_DIM, OC_TRANS);
}

static void off_w_key(unsigned char c)
{
    if (c == 19) { off_w_save(); return; }                 /* Ctrl+S */
    if (c == 15) { off_w_open(); return; }                 /* Ctrl+O */
    if (c == 3) {                                          /* Ctrl+C */
        if (g_off.wlen > 0) clip_copy(g_off.wbuf, g_off.wlen);
        off_msg("已复制", 1);
        return;
    }
    if (c == 22) {                                         /* Ctrl+V */
        int n = g_clip_len;
        if (n <= 0) return;
        if (g_off.wlen + n > OFF_WCAP - 1) n = OFF_WCAP - 1 - g_off.wlen;
        if (n <= 0) return;
        for (int i = 0; i < n; i++) g_off.wbuf[g_off.wlen + i] = g_clip_buf[i];
        g_off.wlen += n;
        g_off.wbuf[g_off.wlen] = 0;
        g_off.wscroll = 0;
        off_msg("已粘贴", 1);
        return;
    }
    if (c == '\b' || c == 0x7f) {
        if (g_off.wlen > 0) {
            int k = g_off.wlen - 1;
            while (k > 0 && ((unsigned char)g_off.wbuf[k] & 0xC0) == 0x80) k--;
            g_off.wlen = k;
            g_off.wbuf[k] = 0;
        }
        return;
    }
    if (c == '\n' || c == '\r') {
        if (g_off.wlen < OFF_WCAP - 1) {
            g_off.wbuf[g_off.wlen++] = '\n';
            g_off.wbuf[g_off.wlen] = 0;
        }
        return;
    }
    if (c >= 0x20 && c < 0x7f) {
        if (g_off.wlen < OFF_WCAP - 1) {
            g_off.wbuf[g_off.wlen++] = (char)c;
            g_off.wbuf[g_off.wlen] = 0;
        }
    }
}

/* ============================================================================
 * 表格 Sheet：单元格文本 + 轻量公式求值（+ - * / 括号、单元格引用、SUM(区间)）
 * ==========================================================================*/
static int off_is_digit(char c) { return c >= '0' && c <= '9'; }
static int off_upper(int c) { return (c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c; }

struct off_ev { const char *p; int depth; int bad; };

static long off_cell_num(int r, int c, int depth);

static void off_ev_skip(struct off_ev *e) { while (*e->p == ' ') e->p++; }

static long off_ev_expr(struct off_ev *e);

static long off_ev_prim(struct off_ev *e)
{
    off_ev_skip(e);
    if (e->bad) return 0;
    char ch = *e->p;
    if (ch == '(') {
        e->p++;
        long v = off_ev_expr(e);
        off_ev_skip(e);
        if (*e->p == ')') e->p++; else e->bad = 1;
        return v;
    }
    if (ch == '-') { e->p++; return -off_ev_prim(e); }
    if (ch == '+') { e->p++; return off_ev_prim(e); }
    if (off_is_digit(ch)) {
        long v = 0;
        while (off_is_digit(*e->p)) { v = v * 10 + (*e->p - '0'); e->p++; }
        return v;
    }
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
        if (off_upper(e->p[0]) == 'S' && off_upper(e->p[1]) == 'U' &&
            off_upper(e->p[2]) == 'M' && e->p[3] == '(') {
            e->p += 4;
            long sum = 0;
            for (;;) {
                off_ev_skip(e);
                int c1 = off_upper(*e->p) - 'A';
                if (c1 < 0 || c1 >= OFF_SCOLS) { e->bad = 1; break; }
                e->p++;
                if (!off_is_digit(*e->p)) { e->bad = 1; break; }
                int r1 = 0;
                while (off_is_digit(*e->p)) { r1 = r1 * 10 + (*e->p - '0'); e->p++; }
                r1--;
                int c2 = c1, r2 = r1;
                off_ev_skip(e);
                if (*e->p == ':') {
                    e->p++;
                    c2 = off_upper(*e->p) - 'A';
                    if (c2 < 0 || c2 >= OFF_SCOLS) { e->bad = 1; break; }
                    e->p++;
                    if (!off_is_digit(*e->p)) { e->bad = 1; break; }
                    r2 = 0;
                    while (off_is_digit(*e->p)) { r2 = r2 * 10 + (*e->p - '0'); e->p++; }
                    r2--;
                }
                if (c1 > c2) { int t = c1; c1 = c2; c2 = t; }
                if (r1 > r2) { int t = r1; r1 = r2; r2 = t; }
                for (int rr = r1; rr <= r2; rr++)
                    for (int cc = c1; cc <= c2; cc++)
                        sum += off_cell_num(rr, cc, e->depth + 1);
                off_ev_skip(e);
                if (*e->p == ',') { e->p++; continue; }
                if (*e->p == ')') { e->p++; break; }
                e->bad = 1;
                break;
            }
            return sum;
        }
        int col = off_upper(ch) - 'A';
        if (col >= 0 && col < OFF_SCOLS) {
            const char *q = e->p + 1;
            int row = 0, nd = 0;
            while (off_is_digit(*q)) { row = row * 10 + (*q - '0'); q++; nd++; }
            if (nd > 0) {
                e->p = q;
                return off_cell_num(row - 1, col, e->depth + 1);
            }
        }
        e->bad = 1;
        return 0;
    }
    e->bad = 1;
    return 0;
}

static long off_ev_term(struct off_ev *e)
{
    long v = off_ev_prim(e);
    for (;;) {
        off_ev_skip(e);
        char ch = *e->p;
        if (ch == '*') { e->p++; v = v * off_ev_prim(e); }
        else if (ch == '/') {
            e->p++;
            long d = off_ev_prim(e);
            if (d == 0) { e->bad = 1; return 0; }
            v = v / d;
        } else break;
    }
    return v;
}

static long off_ev_expr(struct off_ev *e)
{
    long v = off_ev_term(e);
    for (;;) {
        off_ev_skip(e);
        char ch = *e->p;
        if (ch == '+') { e->p++; v += off_ev_term(e); }
        else if (ch == '-') { e->p++; v -= off_ev_term(e); }
        else break;
    }
    return v;
}

static long off_cell_num(int r, int c, int depth)
{
    if (r < 0 || r >= OFF_SROWS || c < 0 || c >= OFF_SCOLS || depth > 6) return 0;
    const char *t = g_off.cells[r * OFF_SCOLS + c].txt;
    if (!t || !t[0]) return 0;
    if (t[0] == '=') {
        struct off_ev e;
        e.p = t + 1;
        e.depth = depth;
        e.bad = 0;
        long v = off_ev_expr(&e);
        return e.bad ? 0 : v;
    }
    int i = 0, neg = 0;
    long v = 0;
    while (t[i] == ' ') i++;
    if (t[i] == '-') { neg = 1; i++; }
    if (!off_is_digit(t[i])) return 0;
    while (off_is_digit(t[i])) { v = v * 10 + (t[i] - '0'); i++; }
    return neg ? -v : v;
}

/* 显示文本：普通格原样显示；公式格显示求值结果，出错显示「错误」 */
static void off_cell_show(int r, int c, char *out, int cap)
{
    const char *t = g_off.cells[r * OFF_SCOLS + c].txt;
    if (t[0] != '=') { off_copy_n(out, t, cap); return; }
    struct off_ev e;
    e.p = t + 1;
    e.depth = 0;
    e.bad = 0;
    long v = off_ev_expr(&e);
    if (e.bad) off_copy_n(out, "错误", cap);
    else off_itoa(out, v);
}

struct off_geom {
    int x, y;          /* 网格左上角 */
    int cw, rh;        /* 单元格宽 / 高 */
    int hdr;           /* 列头高 */
    int hhdr;          /* 行头宽 */
    int w, h;          /* 网格整体宽 / 高 */
};

static struct off_geom off_sheet_geom(struct gfx_rect c)
{
    struct off_geom g;
    g.x = c.x + 8;
    g.y = c.y + 68;
    g.cw = (c.w - 16 - 30) / OFF_SCOLS;
    if (g.cw < 36) g.cw = 36;
    g.rh = 24;
    g.hdr = 20;
    g.hhdr = 30;
    g.w = g.hhdr + OFF_SCOLS * g.cw;
    g.h = g.hdr + OFF_SROWS * g.rh;
    return g;
}

static struct gfx_rect off_fbar_rect(struct gfx_rect c)
{
    int x = c.x + 8 + 4 * OFF_TOOL_S + 4;
    int w = c.x + c.w - 8 - x;
    if (w < 40) w = 40;
    return (struct gfx_rect){x, c.y + OFF_TOOL_Y, w, OFF_TOOL_H};
}

static void off_sheet_commit(void)
{
    if (!g_off.sedit) return;
    off_copy_n(g_off.cells[g_off.sr * OFF_SCOLS + g_off.sc].txt, g_off.sedit_buf, OFF_SCELL);
    g_off.sedit = 0;
    g_off.sedit_len = 0;
    g_off.sedit_buf[0] = 0;
    if (g_off.sr < OFF_SROWS - 1) g_off.sr++;
}

static int off_sheet_build_csv(char *b)
{
    if (!b || !g_off.cells) return 0;
    int n = 0;
    for (int r = 0; r < OFF_SROWS; r++) {
        for (int c = 0; c < OFF_SCOLS; c++) {
            const char *t = g_off.cells[r * OFF_SCOLS + c].txt;
            for (int i = 0; t[i] && n < OFF_CSV - 2; i++) b[n++] = t[i];
            if (n < OFF_CSV - 2) b[n++] = (c == OFF_SCOLS - 1) ? '\n' : ',';
        }
    }
    b[n] = 0;
    return n;
}

static void off_sheet_parse_csv(int n)
{
    if (!g_off.cells || !g_off.csv) return;
    int r = 0, c = 0;
    for (int i = 0; i <= n; i++) {
        char ch = (i < n) ? g_off.csv[i] : '\n';
        if (ch == '\r') continue;
        if (ch == ',' || ch == '\n') {
            if (ch == '\n') { r++; c = 0; }
            else c++;
            continue;
        }
        if (r < OFF_SROWS && c < OFF_SCOLS) {
            struct off_cell *cl = &g_off.cells[r * OFF_SCOLS + c];
            int l = off_strlen(cl->txt);
            if (l < OFF_SCELL - 1) {
                cl->txt[l] = ch;
                cl->txt[l + 1] = 0;
            }
        }
    }
}

static void off_sheet_save(void)
{
    char *b = g_off.csv;
    if (!b) return;
    int n = off_sheet_build_csv(b);
    if (off_fs_write(g_off.spath, b, n) == 0) off_msg("已保存", 1);
    else off_msg("保存失败", 2);
}

static void off_sheet_open(void)
{
    int n = off_fs_read(g_off.spath, g_off.csv, OFF_CSV);
    if (n < 0) { off_msg("没有已保存表格", 2); return; }
    off_sheet_clear();
    off_sheet_parse_csv(n);
    off_msg("已打开", 1);
}

/* ============================================================================
 * 另存为：保存位置选择对话框
 * 目录浏览器（点击进入子目录 / 上级 / 快捷位置）+ 可编辑 ASCII 文件名；
 * 确认后写入目标路径并把它记为当前文档的保存/打开路径。
 * ==========================================================================*/
struct off_sav_ls { char names[OFF_SAV_MAXDIR][64]; int n; };

static void off_sav_ls_cb(const struct dirent *d, int ino, void *arg)
{
    struct off_sav_ls *l = arg;
    if (!d || d->inum == 0 || !d->name[0]) return;
    if (d->name[0] == '.' && (d->name[1] == 0 || (d->name[1] == '.' && d->name[2] == 0))) return;
    if (!fs_isdir(ino)) return;
    if (l->n >= OFF_SAV_MAXDIR) return;
    off_copy_n(l->names[l->n], d->name, 64);
    l->n++;
}

static void off_sav_list(const char *dir, struct off_sav_ls *l)
{
    l->n = 0;
    int ino = fs_lookup(dir);
    if (ino > 0 && fs_isdir(ino)) fs_list(ino, off_sav_ls_cb, l);
}

static struct gfx_rect off_sav_panel(struct gfx_rect cr)
{
    int w = 380, h = 300;
    if (w > cr.w - 20) w = cr.w - 20;
    if (h > cr.h - 28) h = cr.h - 28;
    if (w < 220) w = 220;
    if (h < 200) h = 200;
    return (struct gfx_rect){cr.x + (cr.w - w) / 2, cr.y + (cr.h - h) / 2, w, h};
}
static struct gfx_rect off_sav_up_rect(struct gfx_rect p)
{ return (struct gfx_rect){p.x + p.w - 12 - 46, p.y + 28, 46, 22}; }
static struct gfx_rect off_sav_path_rect(struct gfx_rect p)
{ return (struct gfx_rect){p.x + 12, p.y + 28, p.w - 24 - 52, 22}; }
static struct gfx_rect off_sav_quick_rect(struct gfx_rect p, int i)
{
    int w = (p.w - 24 - 3 * 4) / 4;
    return (struct gfx_rect){p.x + 12 + i * (w + 4), p.y + 54, w, 22};
}
static struct gfx_rect off_sav_list_rect(struct gfx_rect p)
{ return (struct gfx_rect){p.x + 12, p.y + 82, p.w - 24, p.h - 82 - 100}; }
static struct gfx_rect off_sav_file_rect(struct gfx_rect p)
{ return (struct gfx_rect){p.x + 68, p.y + p.h - 80, p.w - 80, 24}; }
static struct gfx_rect off_sav_cancel_rect(struct gfx_rect p)
{ return (struct gfx_rect){p.x + p.w - 12 - 56 - 8 - 92, p.y + p.h - 34, 56, 24}; }
static struct gfx_rect off_sav_ok_rect(struct gfx_rect p)
{ return (struct gfx_rect){p.x + p.w - 12 - 92, p.y + p.h - 34, 92, 24}; }

static void off_sav_say(const char *m)
{
    off_copy_n(g_off.sav_msg, m, (int)sizeof g_off.sav_msg);
    g_off.sav_msg_kind = 2;
}

static void off_open_save_dialog(void)
{
    if (g_off.tab > 1) return;
    g_off.sav_tab = g_off.tab;
    const char *path = (g_off.tab == 1) ? g_off.spath : g_off.wpath;
    int last = -1;
    for (int i = 0; path[i]; i++) if (path[i] == '/') last = i;
    if (last <= 0) {
        off_copy_n(g_off.sav_dir, "/", PATH_CAP);
    } else {
        int k = 0;
        while (k < last && k < PATH_CAP - 1) { g_off.sav_dir[k] = path[k]; k++; }
        g_off.sav_dir[k] = 0;
    }
    const char *nm = (last >= 0) ? path + last + 1 : path;
    off_copy_n(g_off.sav_name, nm, (int)sizeof g_off.sav_name);
    g_off.sav_name_len = off_strlen(g_off.sav_name);
    g_off.sav_scroll = 0;
    g_off.sav_msg[0] = 0;
    g_off.sav_msg_kind = 0;
    g_off.sav_open = 1;
}

static void off_sav_commit(void)
{
    if (g_off.sav_name_len <= 0) { off_sav_say("请输入文件名"); return; }
    char nm[80];
    off_copy_n(nm, g_off.sav_name, (int)sizeof nm);
    int hasdot = 0;
    for (int i = 0; nm[i]; i++) if (nm[i] == '.') hasdot = 1;
    if (!hasdot) {
        const char *ext = (g_off.sav_tab == 1) ? ".csv" : ".txt";
        int l = off_strlen(nm);
        for (int i = 0; ext[i] && l < (int)sizeof(nm) - 1; i++) nm[l++] = ext[i];
        nm[l] = 0;
    }
    char full[PATH_CAP];
    if (path_join(full, PATH_CAP, g_off.sav_dir, nm) < 0) { off_sav_say("路径过长"); return; }
    int di = fs_lookup(g_off.sav_dir);
    if (di <= 0 || !fs_isdir(di)) { off_sav_say("目录不存在"); return; }
    char *data;
    int n;
    if (g_off.sav_tab == 1) { data = g_off.csv; n = off_sheet_build_csv(data); }
    else { data = g_off.wbuf; n = g_off.wlen; }
    if (!data || off_fs_write(full, data, n) != 0) { off_sav_say("保存失败"); return; }
    if (g_off.sav_tab == 1) off_copy_n(g_off.spath, full, PATH_CAP);
    else off_copy_n(g_off.wpath, full, PATH_CAP);
    g_off.sav_open = 0;
    off_msg("已保存", 1);
}

static void off_draw_save_dialog(struct gfx_rect cr)
{
    gfx_blend(cr, 0x000000, 90);
    struct gfx_rect p = off_sav_panel(cr);
    gfx_roundrect(p, 0xB8BCC4u, 8);
    gfx_roundrect((struct gfx_rect){p.x + 1, p.y + 1, p.w - 2, p.h - 2}, OC_WHITE, 7);

    gfx_text(p.x + 12, p.y + 7, "选择保存位置", OC_TEXT, OC_TRANS);
    {
        const char *tp = (g_off.sav_tab == 1) ? "表格" : "文字";
        int tw = gfx_text_w(tp);
        gfx_text(p.x + p.w - 12 - tw, p.y + 7, tp, OC_BLUE, OC_TRANS);
    }
    /* 当前目录路径 + 上级按钮 */
    struct gfx_rect pr = off_sav_path_rect(p);
    gfx_fill(pr, OC_PANEL);
    gfx_rect_draw(pr, OC_LINE, 1);
    gfx_clip_push(pr);
    gfx_text(pr.x + 4, pr.y + 3, g_off.sav_dir, OC_TEXT, OC_TRANS);
    gfx_clip_pop();
    struct gfx_rect ur = off_sav_up_rect(p);
    gfx_roundrect(ur, OC_PANEL2, 4);
    gfx_text(ur.x + 8, ur.y + 3, "上级", OC_TEXT, OC_TRANS);

    /* 快捷位置 */
    static const char *const ql[4] = {"根目录", "用户目录", "下载", "临时文件"};
    for (int i = 0; i < 4; i++) {
        struct gfx_rect qr = off_sav_quick_rect(p, i);
        gfx_roundrect(qr, OC_PANEL, 4);
        int tw = gfx_text_w(ql[i]);
        int tx = qr.x + (qr.w - tw) / 2;
        if (tx < qr.x + 2) tx = qr.x + 2;
        gfx_clip_push(qr);
        gfx_text(tx, qr.y + 3, ql[i], OC_TEXT, OC_TRANS);
        gfx_clip_pop();
    }

    /* 子目录列表 */
    struct gfx_rect lb = off_sav_list_rect(p);
    gfx_fill(lb, 0xF8FAFCu);
    gfx_rect_draw(lb, OC_LINE, 1);
    struct off_sav_ls ls;
    off_sav_list(g_off.sav_dir, &ls);
    int vis = lb.h / 22;
    if (vis < 1) vis = 1;
    if (g_off.sav_scroll > ls.n - vis) g_off.sav_scroll = ls.n - vis;
    if (g_off.sav_scroll < 0) g_off.sav_scroll = 0;
    if (ls.n == 0) {
        gfx_text(lb.x + 10, lb.y + 8, "无子目录", OC_DIM, OC_TRANS);
    } else {
        gfx_clip_push(lb);
        for (int i = 0; i < vis && g_off.sav_scroll + i < ls.n; i++) {
            int row = g_off.sav_scroll + i;
            int yy = lb.y + i * 22;
            gfx_roundrect((struct gfx_rect){lb.x + 5, yy + 5, 12, 10}, 0x4FA3F7u, 2);
            gfx_text(lb.x + 24, yy + 3, ls.names[row], OC_TEXT, OC_TRANS);
        }
        gfx_clip_pop();
    }

    /* 文件名 */
    struct gfx_rect fr = off_sav_file_rect(p);
    gfx_text(p.x + 12, fr.y + 4, "文件名", OC_TEXT, OC_TRANS);
    gfx_fill(fr, OC_WHITE);
    gfx_rect_draw(fr, OC_BLUE, 1);
    gfx_clip_push(fr);
    gfx_text(fr.x + 4, fr.y + 4, g_off.sav_name, OC_TEXT, OC_TRANS);
    int cw = gfx_text_w(g_off.sav_name);
    gfx_fill((struct gfx_rect){fr.x + 4 + cw, fr.y + 4, 2, 16}, OC_BLUE);
    gfx_clip_pop();

    /* 提示 / 错误 */
    if (g_off.sav_msg[0])
        gfx_text(p.x + 12, p.y + p.h - 50, g_off.sav_msg, 0xDC2626u, OC_TRANS);
    else
        gfx_text(p.x + 12, p.y + p.h - 50, "输入文件名 · Enter 保存 · Esc 取消", OC_DIM, OC_TRANS);

    off_draw_btn_rect(off_sav_cancel_rect(p), "取消", 0);
    off_draw_btn_rect(off_sav_ok_rect(p), "保存到这里", 1);
}

static void off_sav_press(struct gfx_rect cr, int ax, int ay)
{
    struct gfx_rect p = off_sav_panel(cr);
    if (!gfx_hit(p, ax, ay)) { g_off.sav_open = 0; return; }
    if (gfx_hit(off_sav_cancel_rect(p), ax, ay)) { g_off.sav_open = 0; return; }
    if (gfx_hit(off_sav_ok_rect(p), ax, ay)) { off_sav_commit(); return; }
    if (gfx_hit(off_sav_up_rect(p), ax, ay)) {
        char up[PATH_CAP];
        if (path_parent(up, (int)sizeof up, g_off.sav_dir) > 0) {
            off_copy_n(g_off.sav_dir, up, PATH_CAP);
            g_off.sav_scroll = 0; g_off.sav_msg[0] = 0;
        }
        return;
    }
    static const char *const qp[4] = {"/", "/home", "/home/downloads", "/tmp"};
    for (int i = 0; i < 4; i++) {
        if (!gfx_hit(off_sav_quick_rect(p, i), ax, ay)) continue;
        int ino = fs_lookup(qp[i]);
        if (ino > 0 && fs_isdir(ino)) {
            off_copy_n(g_off.sav_dir, qp[i], PATH_CAP);
            g_off.sav_scroll = 0; g_off.sav_msg[0] = 0;
        } else off_sav_say("目录不存在");
        return;
    }
    struct gfx_rect lb = off_sav_list_rect(p);
    if (gfx_hit(lb, ax, ay)) {
        int row = g_off.sav_scroll + (ay - lb.y) / 22;
        struct off_sav_ls ls;
        off_sav_list(g_off.sav_dir, &ls);
        if (row >= 0 && row < ls.n) {
            char nxt[PATH_CAP];
            if (path_join(nxt, PATH_CAP, g_off.sav_dir, ls.names[row]) > 0) {
                off_copy_n(g_off.sav_dir, nxt, PATH_CAP);
                g_off.sav_scroll = 0; g_off.sav_msg[0] = 0;
            }
        }
    }
}

static void off_sav_key(unsigned char c)
{
    if (c == 27) { g_off.sav_open = 0; return; }
    if (c == '\n' || c == '\r') { off_sav_commit(); return; }
    if (c == '\b' || c == 0x7f) {
        if (g_off.sav_name_len > 0) {
            g_off.sav_name_len--;
            g_off.sav_name[g_off.sav_name_len] = 0;
        }
        g_off.sav_msg[0] = 0;
        return;
    }
    if (c >= 0x20 && c < 0x7f && c != '/' && c != '\\') {
        if (g_off.sav_name_len < (int)sizeof(g_off.sav_name) - 1) {
            g_off.sav_name[g_off.sav_name_len++] = (char)c;
            g_off.sav_name[g_off.sav_name_len] = 0;
            g_off.sav_msg[0] = 0;
        }
    }
}

static void off_draw_sheet(struct gfx_rect c)
{
    off_draw_btn_rect(off_tool_rect(c, 0), "新建", 0);
    off_draw_btn_rect(off_tool_rect(c, 1), "打开", 0);
    off_draw_btn_rect(off_tool_rect(c, 2), "保存", 1);
    off_draw_btn_rect(off_tool_rect(c, 3), "另存为", 0);

    struct gfx_rect fb = off_fbar_rect(c);
    gfx_fill(fb, OC_WHITE);
    gfx_rect_draw(fb, OC_LINE, 1);
    char coord[4];
    coord[0] = (char)('A' + g_off.sc);
    coord[1] = (char)('1' + g_off.sr);
    coord[2] = 0;
    gfx_clip_push(fb);
    gfx_text(fb.x + 4, fb.y + 3, coord, OC_BLUE, OC_TRANS);
    gfx_text(fb.x + 4 + 24, fb.y + 3, "|", OC_LINE, OC_TRANS);
    if (g_off.sedit) gfx_text(fb.x + 4 + 40, fb.y + 3, g_off.sedit_buf, OC_TEXT, OC_TRANS);
    else gfx_text(fb.x + 4 + 40, fb.y + 3, g_off.cells[g_off.sr * OFF_SCOLS + g_off.sc].txt, OC_TEXT, OC_TRANS);
    if (g_off.sedit)
        gfx_fill((struct gfx_rect){fb.x + 4 + 40 + gfx_text_w(g_off.sedit_buf), fb.y + 3, 2, 16}, OC_BLUE);
    gfx_clip_pop();

    struct off_geom g = off_sheet_geom(c);
    gfx_fill((struct gfx_rect){g.x, g.y, g.w, g.hdr}, OC_PANEL2);
    gfx_fill((struct gfx_rect){g.x, g.y, g.hhdr, g.h}, OC_PANEL2);

    /* 列头 A..F */
    for (int col = 0; col < OFF_SCOLS; col++) {
        int x = g.x + g.hhdr + col * g.cw;
        char lb[2]; lb[0] = (char)('A' + col); lb[1] = 0;
        gfx_text(x + (g.cw - 8) / 2, g.y + 2, lb, OC_TEXT, OC_TRANS);
    }
    /* 行头 1..8 */
    for (int row = 0; row < OFF_SROWS; row++) {
        int y = g.y + g.hdr + row * g.rh;
        char nb[4];
        off_itoa(nb, row + 1);
        int tw = off_strlen(nb) * 8;
        gfx_text(g.x + (g.hhdr - tw) / 2, y + 4, nb, OC_TEXT, OC_TRANS);
    }
    /* 单元格 */
    for (int row = 0; row < OFF_SROWS; row++) {
        for (int col = 0; col < OFF_SCOLS; col++) {
            struct gfx_rect cr = {g.x + g.hhdr + col * g.cw, g.y + g.hdr + row * g.rh,
                                  g.cw, g.rh};
            int sel = (row == g_off.sr && col == g_off.sc);
            gfx_fill(cr, sel ? (g_off.sedit ? OC_SELEDIT : OC_SEL) : OC_WHITE);
            char sv[OFF_SCELL];
            if (sel && g_off.sedit) off_copy_n(sv, g_off.sedit_buf, OFF_SCELL);
            else off_cell_show(row, col, sv, OFF_SCELL);
            g_office_values[row * OFF_SCOLS + col] = (int)off_cell_num(row, col, 0);
            struct gfx_rect inner = {cr.x + 3, cr.y + 4, cr.w - 6, 16};
            if (inner.w > 0) {
                gfx_clip_push(inner);
                gfx_text(inner.x, inner.y, sv, OC_TEXT, OC_TRANS);
                gfx_clip_pop();
            }
            gfx_rect_draw(cr, sel ? OC_BLUE : OC_LINE, sel ? 2 : 1);
        }
    }
    if (g.y + g.h + 8 < c.y + c.h)
        gfx_text(g.x + 2, g.y + g.h + 8, "点选单元格 · 再点进入编辑 · 回车提交 · 公式如 =SUM(A1:A3)",
                 OC_DIM, OC_TRANS);
}

static void off_s_key(unsigned char c)
{
    if (c == 27) {                    /* Esc 取消编辑 */
        if (g_off.sedit) {
            g_off.sedit = 0;
            g_off.sedit_len = 0;
            g_off.sedit_buf[0] = 0;
        }
        return;
    }
    if (c == '\n' || c == '\r') {
        if (g_off.sedit) off_sheet_commit();
        else if (g_off.sr < OFF_SROWS - 1) g_off.sr++;
        return;
    }
    if (c == '\b' || c == 0x7f) {
        if (g_off.sedit && g_off.sedit_len > 0) {
            g_off.sedit_len--;
            g_off.sedit_buf[g_off.sedit_len] = 0;
        }
        return;
    }
    if (c >= 0x20 && c < 0x7f) {
        if (!g_off.sedit) {
            g_off.sedit = 1;
            g_off.sedit_len = 0;
            g_off.sedit_buf[0] = 0;
        }
        if (g_off.sedit_len < OFF_SCELL - 1) {
            g_off.sedit_buf[g_off.sedit_len++] = (char)c;
            g_off.sedit_buf[g_off.sedit_len] = 0;
        }
    }
}

/* ============================================================================
 * 演示 Slides
 * ==========================================================================*/
static const struct {
    const char *title;
    const char *l1, *l2, *l3;
} OFF_SLIDES[OFF_NSLIDE] = {
    {"星办公", "LoongOffice 三件套骨架", "文字 · 表格 · 演示", ""},
    {"三件套", "文字：编辑并保存文档", "表格：网格、公式与 CSV", "演示：缩略图与放映"},
    {"下一步", "补拼音输入法与 3755 常用字", "扩展文件格式与导出", ""}
};

static struct gfx_rect off_thumb_rect(struct gfx_rect c, int i)
{
    return (struct gfx_rect){c.x + 10, c.y + 42 + i * 62, 80, 54};
}

static struct gfx_rect off_play_btn(struct gfx_rect c, int k) /* 0 上页 1 下页 2 放映 */
{
    return (struct gfx_rect){c.x + 100 + k * 64, c.y + c.h - 30, 58, 24};
}

static void off_slide_draw_box(struct gfx_rect box, int idx, int big)
{
    int ts = big ? 3 : 2;
    int bs = big ? 2 : 1;
    int tx = box.x + (big ? 48 : 24);
    int ty = box.y + (big ? 36 : 16);
    const char *t = OFF_SLIDES[idx].title;
    int tw = off_big_text_w(t, ts);
    off_big_text(tx, ty, t, OC_TEXT, ts);
    gfx_roundrect((struct gfx_rect){tx, ty + 16 * ts + 8, tw < 96 ? tw : 96, 4}, OC_BLUE, 2);
    int ly = ty + 16 * ts + 22;
    off_big_text(tx, ly, OFF_SLIDES[idx].l1, 0x374151, bs);
    ly += 16 * bs + 10;
    off_big_text(tx, ly, OFF_SLIDES[idx].l2, 0x374151, bs);
    ly += 16 * bs + 10;
    if (OFF_SLIDES[idx].l3[0]) off_big_text(tx, ly, OFF_SLIDES[idx].l3, 0x374151, bs);
}

static void off_draw_slides(struct gfx_rect c)
{
    if (g_off.playing) {
        gfx_fill(c, 0x0F172A);
        struct gfx_rect box = {c.x + 12, c.y + 10, c.w - 24, c.h - 44};
        /* 居中卡片（浅色幻灯片） */
        struct gfx_rect card = {box.x + 16, box.y + 10, box.w - 32, box.h - 28};
        if (card.w < 120) card.w = 120;
        if (card.h < 120) card.h = 120;
        gfx_roundrect(card, OC_WHITE, 6);
        off_slide_draw_box(card, g_off.slide, 1);
        char pg[24];
        int n = off_itoa(pg, g_off.slide + 1);
        pg[n++] = ' '; pg[n++] = '/'; pg[n++] = ' ';
        n += off_itoa(pg + n, OFF_NSLIDE);
        pg[n] = 0;
        gfx_text(card.x + 12, card.y + card.h - 22, pg, OC_DIM, OC_TRANS);
        gfx_text(card.x + 80, card.y + card.h - 22, "点击或空格下一页 · 右上角退出",
                 OC_DIM, OC_TRANS);
        /* 退出按钮（macOS 桌面会拦截 Esc 做方向键前缀，点击退出两套桌面都可靠） */
        struct gfx_rect qb = {c.x + c.w - 70, c.y + 8, 58, 24};
        gfx_roundrect(qb, 0x374151u, 4);
        gfx_text(qb.x + 13, qb.y + 4, "退出", OC_WHITE, OC_TRANS);
        return;
    }

    /* 左栏缩略图 */
    gfx_fill((struct gfx_rect){c.x + 6, c.y + 36, 88, c.h - 44}, OC_PANEL);
    for (int i = 0; i < OFF_NSLIDE; i++) {
        struct gfx_rect th = off_thumb_rect(c, i);
        int on = (g_off.slide == i);
        gfx_fill(th, OC_WHITE);
        gfx_fill((struct gfx_rect){th.x, th.y, th.w, 6}, on ? OC_BLUE : OC_LINE);
        {
            struct gfx_rect ti = {th.x + 4, th.y + 12, th.w - 8, 18};
            gfx_clip_push(ti);
            gfx_text(ti.x, ti.y, OFF_SLIDES[i].title, OC_TEXT, OC_TRANS);
            gfx_clip_pop();
        }
        gfx_fill((struct gfx_rect){th.x + 5, th.y + 32, th.w - 10, 3}, OC_PANEL2);
        gfx_fill((struct gfx_rect){th.x + 5, th.y + 39, th.w - 24, 3}, OC_PANEL2);
        gfx_rect_draw(th, on ? OC_BLUE : OC_LINE, on ? 2 : 1);
    }

    /* 画布 */
    int avail_h = c.h - 36 - 38;
    int cw = c.w - 108 - 8;
    if (cw < 80) cw = 80;
    int chh = cw * 9 / 16;
    if (chh > avail_h) { chh = avail_h; cw = chh * 16 / 9; }
    if (chh < 60) chh = 60;
    struct gfx_rect canvas = {c.x + 104 + (c.w - 104 - 8 - cw) / 2,
                              c.y + 36 + (avail_h - chh) / 2, cw, chh};
    gfx_roundrect((struct gfx_rect){canvas.x + 3, canvas.y + 3, canvas.w, canvas.h}, 0xD1D5DB, 4);
    gfx_fill(canvas, OC_WHITE);
    gfx_rect_draw(canvas, OC_LINE, 1);
    off_slide_draw_box(canvas, g_off.slide, 0);

    /* 底部控制 */
    off_draw_btn_rect(off_play_btn(c, 0), "上一页", 0);
    off_draw_btn_rect(off_play_btn(c, 1), "下一页", 0);
    off_draw_btn_rect(off_play_btn(c, 2), "放映", 1);
    {
        struct gfx_rect pb = off_play_btn(c, 2);
        char pg[16];
        int n = off_itoa(pg, g_off.slide + 1);
        pg[n++] = ' '; pg[n++] = '/'; pg[n++] = ' ';
        n += off_itoa(pg + n, OFF_NSLIDE);
        pg[n] = 0;
        gfx_text(pb.x + pb.w + 12, pb.y + 4, pg, OC_DIM, OC_TRANS);
    }
}

static void off_slides_key(unsigned char c)
{
    if (g_off.playing) {
        if (c == 27) { g_off.playing = 0; return; }
        if (c == ' ' || c == 'n' || c == 'N' || c == '\n' || c == '\r') {
            g_off.slide = (g_off.slide + 1) % OFF_NSLIDE;
        }
        return;
    }
    if (c == ' ') g_off.slide = (g_off.slide + 1) % OFF_NSLIDE;
    else if (c == 'p' || c == 'P') { g_off.playing = 1; }
}

/* ============================================================================
 * 文件关联：默认用星办公打开 .txt/.md/.log（Writer）与 .csv（Sheet）
 * ==========================================================================*/
static int off_ext_eq(const char *path, const char *ext)
{
    if (!path || !ext) return 0;
    int pl = off_strlen(path), el = off_strlen(ext);
    if (pl < el) return 0;
    const char *p = path + pl - el;
    for (int i = 0; i < el; i++) {
        char a = p[i], b = ext[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

int office_is_office_file(const char *path)
{
    return off_ext_eq(path, ".txt") || off_ext_eq(path, ".md") ||
           off_ext_eq(path, ".log") || off_ext_eq(path, ".csv");
}

int office_open_path(const char *path)
{
    if (!office_is_office_file(path)) return -1;
    off_ensure();
    if (g_off.oom || !g_off.wbuf || !g_off.cells || !g_off.csv) return -1;
    int csv = off_ext_eq(path, ".csv");
    int n = csv ? off_fs_read(path, g_off.csv, OFF_CSV)
                : off_fs_read(path, g_off.wbuf, OFF_WCAP);
    if (n < 0) return -1;
    g_off.sav_open = 0;
    g_off.sav_msg[0] = 0;
    g_off.sedit = 0; g_off.sedit_len = 0; g_off.sedit_buf[0] = 0;
    g_off.playing = 0;
    g_off.msg[0] = 0;
    if (csv) {
        off_sheet_clear();
        off_sheet_parse_csv(n);
        off_copy_n(g_off.spath, path, PATH_CAP);
        g_off.tab = 1;
        g_office_last_open_mode = 2;
    } else {
        g_off.wlen = n;
        g_off.wscroll = 0;
        g_off.wbuf[n] = 0;
        off_copy_n(g_off.wpath, path, PATH_CAP);
        g_off.tab = 0;
        g_office_last_open_mode = 1;
    }
    off_msg("已打开", 1);
    off_sync();
    off_damage();
    return 0;
}

/* ============================================================================
 * 对外入口（经典桌面 App 回调 + macOS 托管）
 * ==========================================================================*/
static void off_do_init(int win) { (void)win; off_ensure(); }

static void off_do_draw(struct gfx_rect cr, int focused, int win)
{
    (void)focused;
    (void)win;
    off_ensure();
    gfx_clip_push(cr);
    gfx_fill(cr, OC_WHITE);
    off_draw_top(cr);
    if (g_off.oom || !g_off.wbuf || !g_off.cells) {
        gfx_text(cr.x + 14, cr.y + 48, "内存不足，星办公无法启动", 0xDC2626u, OC_TRANS);
        gfx_clip_pop();
        return;
    }
    if (g_off.tab == 0) off_draw_writer(cr);
    else if (g_off.tab == 1) off_draw_sheet(cr);
    else off_draw_slides(cr);
    if (g_off.sav_open) off_draw_save_dialog(cr);
    gfx_clip_pop();
}

static void off_do_press(struct gfx_rect cr, int lx, int ly, int win)
{
    (void)win;
    off_ensure();
    if (g_off.oom || !g_off.wbuf || !g_off.cells) return;
    int ax = cr.x + lx, ay = cr.y + ly;

    if (g_off.sav_open) { off_sav_press(cr, ax, ay); return; }

    for (int i = 0; i < OFF_NTAB; i++) {
        struct gfx_rect tr = off_tab_rect(cr, i);
        if (gfx_hit(tr, ax, ay)) {
            if (g_off.tab != i) {
                g_off.tab = i;
                g_off.msg[0] = 0;
                g_off.wscroll = 0;
                g_off.sedit = 0;
                g_off.sedit_len = 0;
                g_off.sedit_buf[0] = 0;
                g_off.playing = 0;
            }
            off_damage();
            return;
        }
    }

    if (!gfx_hit(cr, ax, ay)) return;

    if (g_off.tab == 0) {
        if (gfx_hit(off_tool_rect(cr, 0), ax, ay)) { off_w_new(); off_damage(); return; }
        if (gfx_hit(off_tool_rect(cr, 1), ax, ay)) { off_w_open(); off_damage(); return; }
        if (gfx_hit(off_tool_rect(cr, 2), ax, ay)) { off_w_save(); off_damage(); return; }
        if (gfx_hit(off_tool_rect(cr, 3), ax, ay)) { off_open_save_dialog(); off_damage(); return; }
        return;
    }

    if (g_off.tab == 1) {
        if (gfx_hit(off_tool_rect(cr, 0), ax, ay)) {
            off_sheet_clear(); off_copy_n(g_off.spath, OFF_DEF_SPATH, PATH_CAP);
            off_msg("已新建", 1); off_damage(); return;
        }
        if (gfx_hit(off_tool_rect(cr, 1), ax, ay)) { off_sheet_open(); off_damage(); return; }
        if (gfx_hit(off_tool_rect(cr, 2), ax, ay)) { off_sheet_save(); off_damage(); return; }
        if (gfx_hit(off_tool_rect(cr, 3), ax, ay)) { off_open_save_dialog(); off_damage(); return; }
        struct gfx_rect fb = off_fbar_rect(cr);
        if (gfx_hit(fb, ax, ay)) {
            if (!g_off.sedit) {
                off_copy_n(g_off.sedit_buf, g_off.cells[g_off.sr * OFF_SCOLS + g_off.sc].txt, OFF_SCELL);
                g_off.sedit_len = off_strlen(g_off.sedit_buf);
                g_off.sedit = 1;
            }
            off_damage();
            return;
        }
        struct off_geom g = off_sheet_geom(cr);
        int relx = ax - g.x - g.hhdr, rely = ay - g.y - g.hdr;
        if (relx >= 0 && rely >= 0) {
            int col = relx / g.cw, row = rely / g.rh;
            if (col < OFF_SCOLS && row < OFF_SROWS) {
                if (g_off.sr == row && g_off.sc == col && !g_off.sedit) {
                    off_copy_n(g_off.sedit_buf, g_off.cells[row * OFF_SCOLS + col].txt, OFF_SCELL);
                    g_off.sedit_len = off_strlen(g_off.sedit_buf);
                    g_off.sedit = 1;
                } else {
                    g_off.sr = row;
                    g_off.sc = col;
                    g_off.sedit = 0;
                    g_off.sedit_len = 0;
                    g_off.sedit_buf[0] = 0;
                }
                off_damage();
            }
        }
        return;
    }

    /* Slides */
    if (g_off.playing) {
        struct gfx_rect qb = {cr.x + cr.w - 70, cr.y + 8, 58, 24};
        if (gfx_hit(qb, ax, ay)) g_off.playing = 0;
        else g_off.slide = (g_off.slide + 1) % OFF_NSLIDE;
        off_damage();
        return;
    }
    for (int i = 0; i < OFF_NSLIDE; i++) {
        if (gfx_hit(off_thumb_rect(cr, i), ax, ay)) {
            g_off.slide = i;
            off_damage();
            return;
        }
    }
    if (gfx_hit(off_play_btn(cr, 0), ax, ay)) {
        if (g_off.slide > 0) g_off.slide--;
        off_damage();
        return;
    }
    if (gfx_hit(off_play_btn(cr, 1), ax, ay)) {
        if (g_off.slide < OFF_NSLIDE - 1) g_off.slide++;
        off_damage();
        return;
    }
    if (gfx_hit(off_play_btn(cr, 2), ax, ay)) {
        g_off.playing = 1;
        off_damage();
        return;
    }
}

static void off_do_key(char c, int win)
{
    (void)win;
    off_ensure();
    if (g_off.oom || !g_off.wbuf || !g_off.cells) return;
    unsigned char uc = (unsigned char)c;
    if (g_off.sav_open) { off_sav_key(uc); off_damage(); return; }
    if (g_off.tab == 0) off_w_key(uc);
    else if (g_off.tab == 1) off_s_key(uc);
    else off_slides_key(uc);
    off_damage();
}

static void off_do_scroll(int dy, int win)
{
    (void)win;
    off_ensure();
    if (g_off.oom || !g_off.wbuf || !g_off.cells || dy == 0) return;
    if (g_off.sav_open) {
        struct off_sav_ls ls;
        off_sav_list(g_off.sav_dir, &ls);
        int vis = (off_sav_list_rect(off_sav_panel((struct gfx_rect){0,0,gfx_width(),gfx_height()})).h) / 22;
        if (vis < 1) vis = 1;
        int mx = ls.n - vis;
        if (mx < 0) mx = 0;
        g_off.sav_scroll += (dy > 0) ? -1 : 1;
        if (g_off.sav_scroll < 0) g_off.sav_scroll = 0;
        if (g_off.sav_scroll > mx) g_off.sav_scroll = mx;
        off_damage();
        return;
    }
    if (g_off.tab == 0) {
        if (!g_off.sedit && g_off.wscroll < 0) g_off.wscroll = 0;
        g_off.wscroll += (dy > 0) ? -2 : 2;
        if (g_off.wscroll < 0) g_off.wscroll = 0;
        if (g_off.wscroll > 400) g_off.wscroll = 400;
    } else if (g_off.tab == 1) {
        if (dy > 0) { if (g_off.sr < OFF_SROWS - 1) g_off.sr++; }
        else if (g_off.sr > 0) g_off.sr--;
        g_off.sedit = 0;
    } else {
        if (dy > 0) { if (g_off.slide < OFF_NSLIDE - 1) g_off.slide++; }
        else if (g_off.slide > 0) g_off.slide--;
    }
    off_damage();
}

/* ---- 对外入口：状态变更后同步诊断镜像，再返回给桌面壳 ---- */
void office_init(int win) { off_do_init(win); off_sync(); }
void office_draw(struct gfx_rect cr, int focused, int win) { off_do_draw(cr, focused, win); off_sync(); }
void office_press(struct gfx_rect cr, int lx, int ly, int win) { off_do_press(cr, lx, ly, win); off_sync(); }
void office_key(char c, int win) { off_do_key(c, win); off_sync(); }

/* 事件版键盘入口：语义按键 -> 原字符入口；方向/Home/End/Delete 不再把 ESC
   序列字节当成文本插进 Writer/Sheet/Save 对话框。 */
void office_key_ev(const struct kbd_ev *ev, int win)
{
    if (!ev) return;
    int ch = -1;
    if (ev->code == KEV_CHAR) ch = ev->ch;
    else if (ev->code == KEV_ENTER) ch = '\n';
    else if (ev->code == KEV_BACKSPACE) ch = '\b';
    else if (ev->code == KEV_TAB) ch = '\t';
    else if (ev->code == KEV_ESC) ch = 27;
    if (ch < 0) return;
    office_key((char)ch, win);
}
void office_scroll(int dy, int win) { off_do_scroll(dy, win); off_sync(); }

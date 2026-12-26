#include "loongos.h"   /* 统一内核接口：跨模块声明的唯一事实来源 */
/* LoongOS 桌面路线 P1 · 绘图实现层（gfx.c）
 *
 * 职责：把 gfx.h 的纯函数（裁剪/相交/脏矩形合并）接到真实帧缓冲上。
 *
 * 刻意不做的事（都是项目既有约束）：
 *   - 不引 kmalloc：裁剪栈/脏矩形表全是固定容量静态数组，BSS 增量 < 1KB；
 *   - 不复制字库：font8x16.h / font_cjk.h 只在 kernel.c 里有一份（CJK 885 字形
 *     ≈ 32KB），本文件通过 fb_query_glyph() 查询位图指针，自己逐像素画；
 *   - 不做全屏双缓冲：TCG 下 800x600x4 的整屏拷贝太慢，只按脏矩形重绘。
 *
 * 帧缓冲像素格式：0x00RRGGBB（低 24 位 RGB，与 fb_putc 一致），每行 stride
 * 个 u32（stride 是**像素数**不是字节数，见 bootinfo）。
 */
#include <stdint.h>
#include "gfx.h"
#include "gfx_draw.h"

typedef uint32_t u32;
typedef uint8_t  u8;

/* kernel.c 导出：查询字形位图（不拷贝）。返回 0 = 找到。
   row_bytes：ASCII 为 1（8 像素/行），CJK 为 2（16 像素/行，高低字节各 8 像素） */

static volatile u32 *G_fb;
static int G_w, G_h, G_stride;
static int G_owned;                       /* 屏幕是否被桌面接管 */

/* 裁剪栈：stack[0] 恒为全屏，push 时与栈顶求交 */
static struct gfx_rect G_clip[GFX_CLIP_DEPTH];
static int G_clip_n;

/* 脏矩形表（gfx.h 的 gfx_dirty_add 负责合并与表满退化） */
static struct gfx_rect G_dirty[GFX_MAX_DIRTY];
static int G_dirty_n;
static void (*G_redraw)(struct gfx_rect r);

void gfx_init(void *fb, int w, int h, int stride)
{
    if (!fb || w <= 0 || h <= 0) return;
    if (stride < w) stride = w;          /* 行跨度不能短于宽度，否则每行越界 */
    G_fb = (volatile u32 *)fb;
    G_w = w; G_h = h; G_stride = stride ? stride : w;
    G_clip_n = 1;
    G_clip[0] = (struct gfx_rect){0, 0, w, h};
    G_dirty_n = 0;
    G_owned = 0;
}

/* 运行时改分辨率：帧缓冲基址不变（ramfb 固定 FB_PHYS），只更新逻辑尺寸与裁剪基准。
   保留 G_owned / G_redraw，桌面随后 gfx_damage(full()) 整屏重绘即可。 */
int gfx_resize_screen(int w, int h, int stride)
{
    if (!G_fb || w <= 0 || h <= 0) return -1;
    if (stride < w) stride = w;
    G_w = w; G_h = h; G_stride = stride;
    G_clip_n = 1;
    G_clip[0] = (struct gfx_rect){0, 0, w, h};
    G_dirty_n = 0;
    return 0;
}

int gfx_ready(void)      { return G_fb != 0 && G_w > 0 && G_h > 0; }
int gfx_width(void)      { return G_w; }
int gfx_height(void)     { return G_h; }
int gfx_screen_owned(void) { return G_owned; }
uint32_t gfx_pixel_at(int x, int y)
{
    if (!G_fb || x < 0 || y < 0 || x >= G_w || y >= G_h) return 0;
    return (uint32_t)(G_fb[y * G_stride + x] & 0x00ffffffu);
}

void gfx_take_screen(void)
{
    if (!gfx_ready()) return;
    G_owned = 1;
    G_clip_n = 1;
    G_clip[0] = (struct gfx_rect){0, 0, G_w, G_h};
    G_dirty_n = 0;
}

void gfx_release_screen(void)
{
    G_owned = 0;
    G_clip_n = 1;
    G_dirty_n = 0;
}

/* ---- 裁剪栈 ---- */
void gfx_clip_push(struct gfx_rect r)
{
    if (G_clip_n >= GFX_CLIP_DEPTH) {
        /* 栈满：不再加新层，改为把新裁剪与栈顶取交 —— 保持「裁剪单调收紧」，
         * 且 push/pop 始终一一对应（消除旧实现「满栈 push 不计数却仍 pop」的不对称）。 */
        G_clip[G_clip_n - 1] = gfx_intersect(G_clip[G_clip_n - 1], r);
        return;
    }
    struct gfx_rect cur = G_clip[G_clip_n - 1];
    G_clip[G_clip_n++] = gfx_intersect(cur, r);
}
void gfx_clip_pop(void)
{
    if (G_clip_n > 1) G_clip_n--;
}

struct gfx_rect gfx_clip_current(void) { return G_clip[G_clip_n - 1]; }

/* 把矩形裁剪到「当前裁剪 ∩ 屏幕」；返回空矩形表示无需绘制 */
static struct gfx_rect drawable(struct gfx_rect r)
{
    r = gfx_intersect(G_clip[G_clip_n - 1], r);
    r = gfx_clip(r, G_w, G_h);
    return r;
}

static inline void px(int x, int y, u32 c)
{
    G_fb[(uint32_t)y * (uint32_t)G_stride + (uint32_t)x] = c;
}

/* 第四十七轮：批量填充走非 volatile 视图 + 64 位成对写。
 * 原实现逐像素写 volatile u32，每次都是一条独立 store，且编译器不能合并；
 * 800x600 全屏要 48 万次 4 字节写（实测 1072us/屏，比 fb_clear_all 慢 4.8 倍）。
 * 帧缓冲在 MMU 里是 Normal-WB（见 kernel.c PROT_FB_BLK），CPU 视角就是普通内存，
 * 用 u64 写不会丢像素；桌面 present 由 gfx_present 统一提交，这里只需编译器屏障
 * 防止把填充挪到后面的绘制之后（单核顺序足够，无 DMA 读帧缓冲）。 */
void gfx_fill(struct gfx_rect r, u32 rgb)
{
    if (!G_fb) return;
    r = drawable(r);
    if (!gfx_rect_valid(r)) return;
    uint32_t *base = (uint32_t *)(uintptr_t)G_fb;
    u64 pat = ((u64)rgb << 32) | (u64)rgb;
    for (int y = r.y; y < r.y + r.h; y++) {
        uint32_t *p = base + (u64)(u32)y * (u32)G_stride + (u32)r.x;
        int n = r.w;
        if ((uintptr_t)p & 4) { *p++ = rgb; n--; }      /* 头部 4B 对齐 */
        u64 *q = (u64 *)p;
        while (n >= 16) {                               /* 主体：128B/轮，成对 16B 写 */
            q[0] = pat; q[1] = pat; q[2] = pat; q[3] = pat;
            q[4] = pat; q[5] = pat; q[6] = pat; q[7] = pat;
            q += 8; n -= 16;
        }
        while (n >= 2) { *q++ = pat; n -= 2; }
        if (n) *(uint32_t *)q = rgb;                    /* 尾巴 1 像素 */
    }
    __asm__ volatile("" ::: "memory");
}

void gfx_rect_draw(struct gfx_rect r, u32 rgb, int thickness)
{
    if (thickness < 1) thickness = 1;
    r = gfx_rect_norm(r);
    gfx_fill((struct gfx_rect){r.x, r.y, r.w, thickness}, rgb);                    /* 上 */
    gfx_fill((struct gfx_rect){r.x, r.y + r.h - thickness, r.w, thickness}, rgb);  /* 下 */
    gfx_fill((struct gfx_rect){r.x, r.y, thickness, r.h}, rgb);                    /* 左 */
    gfx_fill((struct gfx_rect){r.x + r.w - thickness, r.y, thickness, r.h}, rgb);  /* 右 */
}

void gfx_line(int x0, int y0, int x1, int y1, u32 rgb)
{
    if (!G_fb) return;
    /* Bresenham；裁剪矩形只算一次，逐点用 gfx_hit 判定。
       原实现每个点都构造矩形再走 gfx_clip，壁纸 7 条斜线要算上千次裁剪。 */
    struct gfx_rect c = gfx_clip(G_clip[G_clip_n - 1], G_w, G_h);
    int dx = x1 - x0, dy = y1 - y0;
    int sx = dx >= 0 ? 1 : -1, sy = dy >= 0 ? 1 : -1;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    int err = dx - dy;
    for (;;) {
        if (gfx_hit(c, x0, y0)) px(x0, y0, rgb);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 <  dx) { err += dx; y0 += sy; }
    }
}

/* =========================================================================
 * 桌面质感图元：圆角 / 实心圆 / 垂直渐变 / 半透明混合
 * 全部复用 drawable() 裁剪，不占静态大数组；渐变与圆角按行 gfx_fill 批量写。
 * 半透明混合是逐像素读改写，只用于菜单栏/Dock/窗口等局部，不做全屏。
 * ========================================================================= */

static inline u32 getpx(int x, int y)
{
    return G_fb[(uint32_t)y * (uint32_t)G_stride + (uint32_t)x];
}

/* 小整数开方（半径一般 <= 32，线性探测足够，避免 libm） */
static int isqrt_small(int v)
{
    int r = 0;
    while ((r + 1) * (r + 1) <= v) r++;
    return r;
}

/* 圆角实心矩形：每行按圆方程算左右缩进，中部整宽行批量填充 */
void gfx_roundrect(struct gfx_rect r, u32 rgb, int rad)
{
    if (!G_fb) return;
    /* 几何一律按「未裁剪」的原始矩形算，裁剪只交给 gfx_fill 逐行做。
       60.0-X 修正：以前先 drawable() 再算圆角，局部重绘时 r.w/r.h 变成脏区的
       宽高，圆角半径和缩进全被按小块重算 —— 脏区只盖窗口一角时就会出现直角
       缺口或错位的圆弧。 */
    struct gfx_rect o = gfx_rect_norm(r);
    if (!gfx_rect_valid(o)) return;
    if (rad < 0) rad = 0;
    if (rad > o.w / 2) rad = o.w / 2;
    if (rad > o.h / 2) rad = o.h / 2;
    if (rad == 0) { gfx_fill(o, rgb); return; }
    if (o.h > 2 * rad)
        gfx_fill((struct gfx_rect){o.x, o.y + rad, o.w, o.h - 2 * rad}, rgb);
    int rr = rad * rad;
    for (int y = 0; y < rad; y++) {
        int yy = rad - 1 - y;
        int off = rad - isqrt_small(rr - yy * yy);
        int w = o.w - 2 * off;
        if (w <= 0) continue;
        gfx_fill((struct gfx_rect){o.x + off, o.y + y, w, 1}, rgb);
        gfx_fill((struct gfx_rect){o.x + off, o.y + o.h - 1 - y, w, 1}, rgb);
    }
}

/* 实心圆（中点整数法，按水平跨度批量填充，用于红黄绿按钮/运行圆点/图标） */
void gfx_filled_circle(int cx, int cy, int rad, u32 rgb)
{
    if (!G_fb || rad < 0) return;
    int x = rad, y = 0, err = 1 - rad;
    while (x >= y) {
        gfx_fill((struct gfx_rect){cx - x, cy + y, 2 * x + 1, 1}, rgb);
        gfx_fill((struct gfx_rect){cx - x, cy - y, 2 * x + 1, 1}, rgb);
        gfx_fill((struct gfx_rect){cx - y, cy + x, 2 * y + 1, 1}, rgb);
        gfx_fill((struct gfx_rect){cx - y, cy - x, 2 * y + 1, 1}, rgb);
        y++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x) + 1; }
    }
}

/* 柔和径向光晕：alpha 从中心 max_a 平滑（二次衰减）到边缘 0。
   仅遍历裁剪区与圆的交集，逐像素读改写；用于壁纸光晕，避免实心圆硬边。 */
void gfx_soft_circle(int cx, int cy, int rad, u32 rgb, int max_a)
{
    if (!G_fb || rad <= 0 || max_a <= 0) return;
    struct gfx_rect clip = gfx_clip(G_clip[G_clip_n - 1], G_w, G_h);
    int x0 = cx - rad, x1 = cx + rad, y0 = cy - rad, y1 = cy + rad;
    if (x0 < clip.x) x0 = clip.x;
    if (y0 < clip.y) y0 = clip.y;
    if (x1 >= clip.x + clip.w) x1 = clip.x + clip.w - 1;
    if (y1 >= clip.y + clip.h) y1 = clip.y + clip.h - 1;
    if (x0 > x1 || y0 > y1) return;
    int sr=(int)((rgb>>16)&255), sg=(int)((rgb>>8)&255), sb=(int)(rgb&255);
    int rr = rad*rad;
    uint32_t *base = (uint32_t *)(uintptr_t)G_fb;
    for (int y=y0; y<=y1; y++) {
        int dy = y - cy;
        uint32_t *row = base + (u64)(u32)y * (u32)G_stride;
        for (int x=x0; x<=x1; x++) {
            int dx = x - cx;
            int d2 = dx*dx + dy*dy;
            if (d2 >= rr) continue;
            /* t=0 中心..1 边缘；alpha=max_a*(1-t^2)，边缘平滑归零 */
            int t2 = (d2 * 256) / rr;             /* 0..255 */
            int a = max_a - (max_a * t2) / 256;   /* max_a..0 */
            if (a <= 0) continue;
            u32 d = row[x];
            int dr=(int)((d>>16)&255), dg=(int)((d>>8)&255), db=(int)(d&255);
            row[x] = GFX_RGB((sr*a + dr*(255-a))/255,
                             (sg*a + dg*(255-a))/255,
                             (sb*a + db*(255-a))/255);
        }
    }
}

/* =========================================================================
 * 鼠标箭头光标：经典 macOS/Windows 白色箭头 + 黑色描边 + 右下投影。
 * 用 12x19 位图驱动：'X'=黑边, 'o'=白填充, ' '=透明。逐像素读改写（局部小面积）。
 * 热点在左上角(0,0)，即箭头尖端。深色描边保证浅色窗口上可见，
 * 白色填充保证深色壁纸/终端上可见，投影增加层次。
 * ========================================================================= */
static const char *const CURSOR_BMP[19] = {
    "X                   ",
    "XX                  ",
    "XoX                 ",
    "XooX                ",
    "XoooX               ",
    "XooooX              ",
    "XoooooX             ",
    "XooooooX            ",
    "XoooooooX           ",
    "XooooooooX          ",
    "XoooooooooX         ",
    "XooooooooooX        ",
    "XoooooXXXXX         ",
    "XoooXoX             ",
    "XooXoX              ",
    "XoXXoX              ",
    "XX XoX              ",
    "X  XoX              ",
    "    XX              ",
};
#define CURSOR_W 20
#define CURSOR_H 19

void gfx_cursor(int x, int y)
{
    if (!G_fb) return;
    struct gfx_rect clip = gfx_clip(G_clip[G_clip_n - 1], G_w, G_h);
    /* 第一遍：投影。箭头整体右移2下移2，用半透明黑（alpha≈90）读改写。 */
    for (int pass = 0; pass < 2; pass++) {
        int off = pass ? 0 : 2;          /* pass0=投影(+2,+2)，pass1=主体(0,0) */
        for (int row = 0; row < CURSOR_H; row++) {
            const char *s = CURSOR_BMP[row];
            for (int col = 0; col < CURSOR_W; col++) {
                char c = s[col];
                if (c != 'X' && c != 'o') continue;
                int xx = x + col + off, yy = y + row + off;
                if (xx < clip.x || xx >= clip.x + clip.w ||
                    yy < clip.y || yy >= clip.y + clip.h) continue;
                if (!pass) {
                    u32 d = getpx(xx, yy);
                    int dr=(int)((d>>16)&255), dg=(int)((d>>8)&255), db=(int)(d&255);
                    px(xx, yy, GFX_RGB(dr*165/255, dg*165/255, db*165/255));
                } else {
                    px(xx, yy, (c == 'X') ? 0x14141Cu : 0xFFFFFFu);
                }
            }
        }
    }
}

/* 文本插入光标（I-beam）：热点在「I」的竖笔中心，用于地址栏/终端等可输入区 */
void gfx_cursor_ibeam(int x, int y)
{
    if (!G_fb) return;
    gfx_fill((struct gfx_rect){x-3, y,     7, 2}, 0x14141C);   /* 上横（描边） */
    gfx_fill((struct gfx_rect){x-2, y+1,   5, 1}, 0xFFFFFF);
    gfx_fill((struct gfx_rect){x-1, y+2,   3, 12}, 0x14141C);  /* 竖笔 */
    gfx_fill((struct gfx_rect){x,   y+3,   1, 10}, 0xFFFFFF);
    gfx_fill((struct gfx_rect){x-3, y+14,  7, 2}, 0x14141C);   /* 下横（描边） */
    gfx_fill((struct gfx_rect){x-2, y+14,  5, 1}, 0xFFFFFF);
}

/* 垂直线性渐变：逐行插值后整行批量填充（壁纸/标题栏/按钮立体感） */
void gfx_vgrad(struct gfx_rect r, u32 top, u32 bottom)
{
    if (!G_fb) return;
    /* 渐变的 t 必须按原始高度算。以前先裁剪再取 h —— 脏区只有窗口一条时，
       整条渐变被压缩进那条脏区，局部重绘会在壁纸/标题栏上留下色块。 */
    struct gfx_rect o = gfx_rect_norm(r);
    if (!gfx_rect_valid(o)) return;
    struct gfx_rect c = drawable(o);
    if (!gfx_rect_valid(c)) return;
    int H0 = o.h;
    int r0=(int)((top>>16)&255), g0=(int)((top>>8)&255), b0=(int)(top&255);
    int r1=(int)((bottom>>16)&255), g1=(int)((bottom>>8)&255), b1=(int)(bottom&255);
    for (int y = c.y; y < c.y + c.h; y++) {
        int i = y - o.y;
        int t = H0 > 1 ? (i * 255) / (H0 - 1) : 0;
        u32 col = GFX_RGB(r0 + (r1 - r0) * t / 255,
                          g0 + (g1 - g0) * t / 255,
                          b0 + (b1 - b0) * t / 255);
        gfx_fill((struct gfx_rect){c.x, y, c.w, 1}, col);
    }
}

/* 61.0-perf：无符号 v/255 的位移等价式（v ∈ [0,65025] 时与整数除法逐值相等，
   已全范围穷举校验）。gfx_blend/光晕/阴影每像素要算 3 次 /255，AArch64 无硬件
   整数除法、编译器展开成乘法移位；写成 +1+(v>>8) 再右移 8 少两条指令。 */
static inline u32 div255(u32 v) { return (v + 1 + (v >> 8)) >> 8; }

/* 半透明矩形混合：out = src*a + dst*(1-a)，alpha 0..255。局部使用。 */
void gfx_blend(struct gfx_rect r, u32 rgb, int alpha)
{
    if (!G_fb || alpha <= 0) return;
    if (alpha >= 255) { gfx_fill(r, rgb); return; }
    r = drawable(r);
    if (!gfx_rect_valid(r)) return;
    uint32_t *base = (uint32_t *)(uintptr_t)G_fb;
    u32 sr=(u32)((rgb>>16)&255), sg=(u32)((rgb>>8)&255), sb=(u32)(rgb&255);
    u32 ia = (u32)(255 - alpha);
    /* 61.0-perf：源色×alpha 与 alpha 的补值按行外提，逐像素只做一次乘加 */
    u32 srA = sr * (u32)alpha, sgA = sg * (u32)alpha, sbA = sb * (u32)alpha;
    for (int y = r.y; y < r.y + r.h; y++) {
        uint32_t *p = base + (u64)(u32)y * (u32)G_stride + (u32)r.x;
        for (int i = 0; i < r.w; i++, p++) {
            u32 d = *p;
            u32 dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
            *p = GFX_RGB(div255(srA + dr * ia),
                         div255(sgA + dg * ia),
                         div255(sbA + db * ia));
        }
    }
    __asm__ volatile("" ::: "memory");
}

/* 圆角半透明矩形（毛玻璃菜单栏/Dock 底板）：逐行算缩进后 blend 单行 */
void gfx_blend_roundrect(struct gfx_rect r, u32 rgb, int rad, int alpha)
{
    if (!G_fb || alpha <= 0) return;
    /* 同 gfx_roundrect：圆角几何按原始矩形算，gfx_blend 自己会裁剪。
       阴影/毛玻璃底板都是局部重绘的常客，按脏区重算半径会让投影缺角。 */
    struct gfx_rect o = gfx_rect_norm(r);
    if (!gfx_rect_valid(o)) return;
    if (rad < 0) rad = 0;
    if (rad > o.w / 2) rad = o.w / 2;
    if (rad > o.h / 2) rad = o.h / 2;
    if (rad == 0) { gfx_blend(o, rgb, alpha); return; }
    if (o.h > 2 * rad)
        gfx_blend((struct gfx_rect){o.x, o.y + rad, o.w, o.h - 2 * rad}, rgb, alpha);
    int rr = rad * rad;
    for (int y = 0; y < rad; y++) {
        int yy = rad - 1 - y;
        int off = rad - isqrt_small(rr - yy * yy);
        int w = o.w - 2 * off;
        if (w <= 0) continue;
        gfx_blend((struct gfx_rect){o.x + off, o.y + y, w, 1}, rgb, alpha);
        gfx_blend((struct gfx_rect){o.x + off, o.y + o.h - 1 - y, w, 1}, rgb, alpha);
    }
}

/* ---- UTF-8 解码（只用于量宽度与逐码点绘制，不攒状态） ---- */
/* 返回码点、把 *s 推进到下一个字符；非法序列返回 '?' 且只推进 1 字节 */
static u32 u8_next(const char **s)
{
    const u8 *p = (const u8 *)*s;
    u8 b = *p;
    if (b < 0x80) { *s += 1; return b; }
    int need;
    u32 cp;
    if ((b & 0xE0) == 0xC0)      { need = 1; cp = b & 0x1Fu; }
    else if ((b & 0xF0) == 0xE0) { need = 2; cp = b & 0x0Fu; }
    else if ((b & 0xF8) == 0xF0) { need = 3; cp = b & 0x07u; }
    else { *s += 1; return '?'; }
    *s += 1;
    for (int i = 0; i < need; i++) {
        u8 c = (u8)**s;
        if ((c & 0xC0) != 0x80) return '?';   /* 坏序列：丢掉，不越界读 */
        cp = (cp << 6) | (c & 0x3Fu);
        *s += 1;
    }
    return cp;
}

int gfx_text_w(const char *s)
{
    int w = 0;
    while (*s) {
        u32 cp = u8_next(&s);
        w += (cp < 128) ? 8 : 16;
    }
    return w;
}

/* 画一个码点（含裁剪与背景填充）。返回绘制后的 x。
 * 位深由 fb_query_glyph 的 bpp 出参决定：ASCII 仍 1bpp（VGA 点阵，8px 下最锐），
 * CJK 60.0-W 起是 4bpp（思源黑体 16 级灰度），边缘做 alpha 混合。 */
/* 61.0-perf：CJK 字形位图 64 槽直接映射缓存。
 * 每次画中文都要 fb_query_glyph → 1247 项二分（约 11 次比较 + 访存）；
 * 一屏中文几百字就是几千次二分。字形表是只读常量，缓存只存码点→位图指针，
 * 命中后连宽度/位深都不必再问（CJK 恒 16×16/4bpp/行宽 8）。 */
static u32 G_gcache_cp[64];
static const u8 *G_gcache_bmp[64];

static int glyph(int x, int y, u32 cp, u32 fg, u32 bg)
{
    const u8 *bmp; int w = 0, h = 0, rb = 0, bpp = 1;
    if (cp < 128) {
        if (fb_query_glyph(cp, &bmp, &w, &h, &rb, &bpp) != 0) { w = 8; h = 16; bmp = 0; bpp = 1; }
    } else {
        int ci = (int)((cp ^ (cp >> 5)) & 63u);
        if (G_gcache_cp[ci] == cp) {
            bmp = G_gcache_bmp[ci];
            w = 16; h = 16; rb = 8; bpp = 4;
        } else {
            if (fb_query_glyph(cp, &bmp, &w, &h, &rb, &bpp) != 0) { w = 8; h = 16; bmp = 0; bpp = 1; }
            if (w == 16 && h == 16 && rb == 8 && bpp == 4) {
                G_gcache_cp[ci] = cp;
                G_gcache_bmp[ci] = bmp;
            }
        }
    }
    /* 第四十七轮：整个字形只算一次可视范围，不再逐像素 gfx_clip。
       原实现每个亮点都要构造 1x1 矩形 → gfx_clip → gfx_hit，一个 8x16 字形
       最多 128 次裁剪；桌面满屏文字实测 9.5us/字，是渲染最大头。 */
    struct gfx_rect vis = gfx_clip(G_clip[G_clip_n - 1], G_w, G_h);
    struct gfx_rect gr = {x, y, w, h};
    if (!gfx_overlap(vis, gr)) return x + w;      /* 整字在裁剪区外：零像素开销 */
    if (bg != 0xFFFFFFFFu)
        gfx_fill(gr, bg);
    if (bmp && G_fb) {
        int cx0 = x > vis.x ? x : vis.x;
        int cy0 = y > vis.y ? y : vis.y;
        int cx1 = (x + w) < (vis.x + vis.w) ? (x + w) : (vis.x + vis.w);
        int cy1 = (y + h) < (vis.y + vis.h) ? (y + h) : (vis.y + vis.h);
        uint32_t *base = (uint32_t *)(uintptr_t)G_fb;
        /* 61.0-perf：前景色分量提到循环外（原来 4bpp 混合每像素重算 3 次移位掩码） */
        u32 fr = (fg >> 16) & 0xFF, fgc = (fg >> 8) & 0xFF, fb = fg & 0xFF;
        for (int yy = cy0; yy < cy1; yy++) {
            const u8 *rowb = bmp + (yy - y) * rb;
            uint32_t *dst = base + (u64)(u32)yy * (u32)G_stride;
            if (bpp == 4) {
                /* 4bpp：每字节两个像素（高 4 位在左）。实心/全透明像素走快路径，
                   只有笔画边缘的 1..14 级要做三通道混合 —— 小字号大多数字形
                   80% 以上像素是 0 或 15，实测混合开销只占一小部分。 */
                for (int xx = cx0; xx < cx1; xx++) {
                    int c = xx - x;
                    u8 byte = rowb[c >> 1];
                    int a = (c & 1) ? (byte & 0x0F) : (byte >> 4);
                    if (!a) continue;
                    if (a == 15) { dst[xx] = fg; continue; }
                    u32 d = dst[xx];
                    u32 A = (u32)a * 17, IA = 255 - A;
                    u32 r = ((fr * A + ((d >> 16) & 0xFF) * IA) >> 8) & 0xFF;
                    u32 g = ((fgc * A + ((d >>  8) & 0xFF) * IA) >> 8) & 0xFF;
                    u32 b = ((fb * A + ( d        & 0xFF) * IA) >> 8) & 0xFF;
                    dst[xx] = (r << 16) | (g << 8) | b;
                }
            } else {
                for (int xx = cx0; xx < cx1; xx++) {
                    int c = xx - x;
                    if ((rowb[c >> 3] >> (7 - (c & 7))) & 1) dst[xx] = fg;
                }
            }
        }
        __asm__ volatile("" ::: "memory");
    }
    return x + w;
}

int gfx_text(int x, int y, const char *s, u32 fg, u32 bg)
{
    /* 第四十七轮：先按字符宽度做一次矩形相交，完全在裁剪区外的 ASCII 直接跳过。
       桌面输入行刷新时脏区只有 22px 高，终端却会把 64 行历史都走一遍；
       原实现每个字符都要 fb_query_glyph（CJK 是 885 字形二分）再算裁剪，
       一屏文字白算上千次。ASCII 宽度固定 8，可以安全跳过而不影响排版。 */
    struct gfx_rect vis = gfx_clip(G_clip[G_clip_n - 1], G_w, G_h);
    while (*s) {
        u32 cp = u8_next(&s);
        if (cp < 128) {
            if (x + 8 <= vis.x || x >= vis.x + vis.w ||
                y + 16 <= vis.y || y >= vis.y + vis.h) {
                x += 8;
                continue;
            }
        } else {
            /* 61.0-perf：CJK 双宽同样先做裁剪外跳过 —— 之前中文即使整行在
               裁剪区外也要走 fb_query_glyph + glyph 边框判断，长中文文档
               局部重绘时白查上千个字形。 */
            if (x + 16 <= vis.x || x >= vis.x + vis.w ||
                y + 16 <= vis.y || y >= vis.y + vis.h) {
                x += 16;
                continue;
            }
        }
        x = glyph(x, y, cp, fg, bg);
    }
    return x;
}

/* ---- 脏矩形 ---- */

/* 第六十二轮：位图缩放绘制（最近邻）。src 为 0x00RRGGBB 的像素数组，
 * 从顶行开始、每行 sw 像素；dst 为目标矩形。直接写帧缓冲，不走逐像素 gfx_fill。
 * stretch=1 拉伸填满 dst；stretch=2 等比裁切铺满（壁纸用）。 */
void gfx_image_draw(const u32 *src, int sw, int sh, struct gfx_rect dst, int stretch)
{
    if (!G_fb || !src || sw <= 0 || sh <= 0 || !gfx_rect_valid(dst)) return;
    struct gfx_rect r = drawable(dst);
    if (!gfx_rect_valid(r)) return;
    uint32_t *base = (uint32_t *)(uintptr_t)G_fb;
    long sxa = (long)sw * 1000L / dst.w;     /* 每像素的源步长（千分之一） */
    long sya = (long)sh * 1000L / dst.h;
    int ox = 0, oy = 0;
    if (stretch == 2) {                       /* 等比裁切：居中取最大内接区域 */
        long sw2 = (long)dst.w * sh / dst.h;  /* 目标宽度对应的源宽 */
        if (sw2 > sw) {                       /* 源太宽 → 裁左右 */
            ox = (int)((sw - (long)sh * dst.w / dst.h) / 2);
            if (ox < 0) ox = 0;
            sxa = (long)sh * 1000L / dst.h;
        } else {                              /* 源太高 → 裁上下 */
            int sh2 = (int)((long)dst.h * sw / dst.w);
            oy = (sh2 < sh) ? (sh - sh2) / 2 : 0;
            sya = (long)sh2 * 1000L / dst.h;  /* 只把裁出的纵向区域铺满目标 */
        }
        (void)sw2;
    }
    for (int y = r.y; y < r.y + r.h; y++) {
        int sy = oy + (int)((long)(y - dst.y) * sya / 1000);
        if (sy >= sh) sy = sh - 1;
        if (sy < 0) sy = 0;
        const u32 *srow = src + (long)sy * sw;
        uint32_t *p = base + (u64)(u32)y * (u32)G_stride + (u32)r.x;
        for (int x = r.x; x < r.x + r.w; x++) {
            int sx = ox + (int)((long)(x - dst.x) * sxa / 1000);
            if (sx >= sw) sx = sw - 1;
            if (sx < 0) sx = 0;
            *p++ = srow[sx];
        }
    }
    __asm__ volatile("" ::: "memory");
}

/* 61.0-perf：离屏位图 1:1 贴屏（无缩放、无混合）。
 * src 为 sw×sh 的 0x00RRGGBB 像素数组，按 (dx,dy) 贴到屏幕，自动按屏幕与
 * 当前裁剪栈裁剪。壁纸离屏缓存的「整屏算一次、每帧只拷行」走这里：
 * 行内成对 u64 拷贝（源/目标同相时），比逐像素 gfx_fill 快一个数量级。 */
void gfx_blit(const u32 *src, int sw, int sh, int dx, int dy)
{
    if (!G_fb || !src || sw <= 0 || sh <= 0) return;
    struct gfx_rect vis = drawable((struct gfx_rect){dx, dy, sw, sh});
    if (!gfx_rect_valid(vis)) return;
    uint32_t *base = (uint32_t *)(uintptr_t)G_fb;
    for (int y = vis.y; y < vis.y + vis.h; y++) {
        const u32 *s = src + (u64)(u32)(y - dy) * (u32)sw + (u32)(vis.x - dx);
        u32 *d = base + (u64)(u32)y * (u32)G_stride + (u32)vis.x;
        int n = vis.w;
        if ((((uintptr_t)s ^ (uintptr_t)d) & 7) == 0) {
            while (n > 0 && ((uintptr_t)d & 7)) { *d++ = *s++; n--; }
            while (n >= 2) {
                *(u64 *)d = *(const u64 *)s;
                d += 2; s += 2; n -= 2;
            }
        }
        while (n > 0) { *d++ = *s++; n--; }
    }
    __asm__ volatile("" ::: "memory");
}

/* 61.0-perf：帧缓冲基址/行跨度只读访问（壁纸离屏直写、光晕直写用）。
 * 调用方必须自己保证不越过当前裁剪区与屏幕范围。 */
u32 *gfx_fb_ptr(void)   { return (u32 *)(uintptr_t)G_fb; }
int  gfx_fb_stride(void) { return G_stride; }

void gfx_set_redraw(void (*fn)(struct gfx_rect r)) { G_redraw = fn; }

/* 光标位图对外只读访问：virtio-gpu 驱动要用同一份图去定义宿主光标，
   两处各写一份迟早会不一致（形状变了宿主那边还是旧的）。 */
const char *const *gfx_cursor_rows(int *w, int *h)
{
    if (w) *w = CURSOR_W;
    if (h) *h = CURSOR_H;
    return CURSOR_BMP;
}

/* 提交钩子：ramfb 下"写内存即显示"，什么都不用做；
   virtio-gpu 下必须显式把脏区 TRANSFER + FLUSH 给宿主。 */
static void (*G_submit)(struct gfx_rect r);
void gfx_set_submit(void (*fn)(struct gfx_rect r)) { G_submit = fn; }

void gfx_damage(struct gfx_rect r)
{
    gfx_dirty_add(G_dirty, &G_dirty_n, GFX_MAX_DIRTY, r, G_w, G_h);
}

/* 64.0-pw：查询当前是否有待提交脏区。桌面主循环据此判断
   「本轮是否真的需要重绘 + 不能休眠」，避免空转轮询烧 CPU。 */
int gfx_dirty_pending(void) { return G_dirty_n; }

void gfx_present(void)
{
    if (!G_redraw || !G_dirty_n) return;
    /* 快照计数：redraw 回调里可能再调 gfx_damage（例如时钟刷新），
       先取当前批次，避免边遍历边改表导致重入。 */
    struct gfx_rect batch[GFX_MAX_DIRTY];
    int n = G_dirty_n;
    if (n > GFX_MAX_DIRTY) n = GFX_MAX_DIRTY;
    for (int i = 0; i < n; i++) batch[i] = G_dirty[i];
    G_dirty_n = 0;
    for (int i = 0; i < n; i++) {
        gfx_clip_push(batch[i]);
        G_redraw(batch[i]);
        gfx_clip_pop();
    }
    /* 重绘完再提交：整批脏区并成一个包围盒，一次 TRANSFER+FLUSH 推给宿主，
       比逐个小矩形往返省得多（每个矩形都是两次 virtqueue 往返）。 */
    if (G_submit) {
        struct gfx_rect bb = gfx_rect_norm(batch[0]);
        for (int i = 1; i < n; i++) {
            struct gfx_rect r = gfx_rect_norm(batch[i]);
            int x0 = bb.x < r.x ? bb.x : r.x;
            int y0 = bb.y < r.y ? bb.y : r.y;
            int x1 = (bb.x + bb.w) > (r.x + r.w) ? (bb.x + bb.w) : (r.x + r.w);
            int y1 = (bb.y + bb.h) > (r.y + r.h) ? (bb.y + bb.h) : (r.y + r.h);
            bb.x = x0; bb.y = y0; bb.w = x1 - x0; bb.h = y1 - y0;
        }
        if (gfx_rect_valid(bb)) G_submit(bb);
    }
}

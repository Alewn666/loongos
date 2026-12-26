/* 70.0-desk2：共享剪贴板、统一通知中心、截图工具实现。
 *
 * 与 69.0-desk 的 deskbridge.h 配合：外壳各管各的，状态只有一份。
 * 不引 kmalloc、不做动态分配；BMP 写盘走 fs_append 流式追加，避免大静态缓冲。
 */
#include "loongos.h"
#include "fs.h"
#include "gfx_draw.h"
#include "deskextra.h"

char g_clip_buf[CLIP_CAP];
int  g_clip_len;

struct desk_notice g_notices[NOTICE_N];
int  g_notice_head, g_notice_count;
int  g_notice_panel, g_notify_enabled = 1, g_snap_enabled = 1;

/* ---- 共享剪贴板 ---- */
int clip_copy(const char *s, int n)
{
    if (!s) return 0;
    if (n < 0) { n = 0; while (s[n] && n < CLIP_CAP) n++; }
    if (n <= 0) return 0;
    if (n > CLIP_CAP - 1) n = CLIP_CAP - 1;
    for (int i = 0; i < n; i++) g_clip_buf[i] = s[i];
    g_clip_buf[n] = 0;
    g_clip_len = n;
    return n;
}

int clip_paste(char *dst, int cap)
{
    int len = 0;
    if (dst && cap > 0) {
        while (len < cap - 1 && dst[len]) len++;
        for (int i = 0; i < g_clip_len && len < cap - 1; i++)
            dst[len++] = g_clip_buf[i];
        dst[len] = 0;
    }
    return len;
}

void clip_clear(void) { g_clip_len = 0; g_clip_buf[0] = 0; }

/* ---- 统一通知中心 ---- */
void notice_push(const char *text, int tone)
{
    if (!g_notify_enabled || !text) return;
    int i = (g_notice_head + g_notice_count) % NOTICE_N;
    if (g_notice_count == NOTICE_N) {
        i = g_notice_head;                 /* 队列满：覆盖最旧一条 */
        g_notice_head = (g_notice_head + 1) % NOTICE_N;
    } else {
        g_notice_count++;
    }
    struct desk_notice *n = &g_notices[i];
    int k = 0;
    while (text[k] && k < NOTICE_TEXT - 1) { n->text[k] = text[k]; k++; }
    n->text[k] = 0;
    n->stamp = (unsigned int)tick;
    n->tone = (unsigned char)tone;
}

void notice_clear(void) { g_notice_head = 0; g_notice_count = 0; g_notice_panel = 0; }

int desk_notice_recent(unsigned int now_tick)
{
    if (g_notice_count <= 0) return 0;
    int i = (g_notice_head + g_notice_count - 1) % NOTICE_N;
    return (now_tick - g_notices[i].stamp) < 40;   /* 40 个 10Hz tick = 4 秒 */
}

void desk_notify_panel_toggle(void) { g_notice_panel = !g_notice_panel; }

/* ---- 截图：24-bit 顶向下 BMP，半尺寸避免超过内存盘单文件上限 ----
 * 1024x768 -> 512x384 = 590KB，行缓冲 1536B 放栈上。
 * 标准 BMP 头 54B，biHeight 取负值表示 top-down，因此逐行顺序写出即可。 */
static void bmp_u32(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

void desk_screenshot(void)
{
    if (!gfx_ready()) return;
    int w = gfx_width(), h = gfx_height();
    int scale = (w > 640 || h > 480) ? 2 : 1;
    int sw = w / scale, sh = h / scale;
    if (sw <= 0 || sh <= 0 || sw > 640) return;

    /* 依次找 /home/shot1.bmp .. shot9.bmp，全占则覆盖 shot9 */
    char path[40];
    int ino = -1, slot = 1;
    for (int k = 1; k <= 9; k++) {
        path[0] = 0;
        const char *pre = "/home/shot";
        int n = 0;
        while (pre[n]) { path[n] = pre[n]; n++; }
        path[n++] = (char)('0' + k);
        path[n++] = '.'; path[n++] = 'b'; path[n++] = 'm'; path[n++] = 'p'; path[n] = 0;
        ino = fs_lookup(path);
        if (ino < 0) {
            if (fs_createfile(path) < 0) { notice_push("截图失败：无法创建文件", 2); return; }
            ino = fs_lookup(path);
            slot = k;
            break;
        }
        if (k == 9) { fs_unlink(path); fs_createfile(path); ino = fs_lookup(path); slot = k; }
    }
    if (ino < 0) { notice_push("截图失败：无法创建文件", 2); return; }

    int row_bytes = (sw * 3 + 3) & ~3;
    unsigned int img_size = (unsigned int)(row_bytes * sh);
    unsigned char hdr[54];
    hdr[0] = 'B'; hdr[1] = 'M';
    bmp_u32(hdr + 2,  54 + img_size);
    bmp_u32(hdr + 6,  0);
    bmp_u32(hdr + 10, 54);
    bmp_u32(hdr + 14, 40);
    hdr[18] = (unsigned char)(sw & 0xff); hdr[19] = (unsigned char)((sw >> 8) & 0xff);
    hdr[20] = 0; hdr[21] = 0;
    hdr[22] = (unsigned char)((-sh) & 0xff); hdr[23] = (unsigned char)(((-sh) >> 8) & 0xff);
    hdr[24] = 0; hdr[25] = 0;
    hdr[26] = 1; hdr[27] = 0;                  /* planes = 1 */
    hdr[28] = 24; hdr[29] = 0;                 /* 24 bpp */
    bmp_u32(hdr + 30, 0);                      /* BI_RGB */
    bmp_u32(hdr + 34, img_size);
    bmp_u32(hdr + 38, 0); bmp_u32(hdr + 42, 0);
    bmp_u32(hdr + 46, 0); bmp_u32(hdr + 50, 0);
    if (fs_append(ino, hdr, 54) != 0) {
        fs_unlink(path);
        notice_push("截图失败：写头出错", 2);
        return;
    }

    unsigned char row[640 * 3];
    for (int i = sw * 3; i < row_bytes; i++) row[i] = 0;   /* BMP 行尾填充清零，避免写栈脏数据 */
    for (int y = 0; y < sh; y++) {
        int sy = y * scale;
        for (int x = 0; x < sw; x++) {
            unsigned int px = gfx_pixel_at(x * scale, sy);
            int o = x * 3;
            row[o]     = (unsigned char)(px & 0xff);          /* B */
            row[o + 1] = (unsigned char)((px >> 8) & 0xff);   /* G */
            row[o + 2] = (unsigned char)((px >> 16) & 0xff);  /* R */
        }
        if (fs_append(ino, row, (u32)row_bytes) != 0) {
            fs_unlink(path);               /* 不留半成品截图 */
            notice_push("截图失败：写像素出错", 2);
            return;
        }
    }
    char msg[NOTICE_TEXT];
    int n = 0;
    const char *pre = "截图已保存 ";
    while (pre[n] && n < NOTICE_TEXT - 20) { msg[n] = pre[n]; n++; }
    for (int k = 0; path[k] && n < NOTICE_TEXT - 1; k++) msg[n++] = path[k];
    msg[n] = 0;
    notice_push(msg, 1);
}

void desktop_hotkey_shot(void) { desk_screenshot(); }

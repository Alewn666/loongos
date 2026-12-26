/* 70.0-desk2：截图工具 C 薄壳（耦合 gfx_* / fs_* 门面）。
 * 共享剪贴板与通知中心已迁至 rust/deskextra.rs（对照基线 rust/baseline/deskextra.c）。
 */
#include "loongos.h"
#include "fs.h"
#include "gfx_draw.h"
#include "deskextra.h"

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

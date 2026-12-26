/* imgdec.c —— 图片解码适配层（第六十二轮）
 *
 * 用 nothings/stb 的 stb_image（单头文件，约 27k star，PNG/JPEG/BMP/GIF 解码器）
 * 接进内核：把它的 malloc/realloc 接到 mm.c 的堆，把 libc 依赖在本文件里补齐。
 * 内核里没有任何预置缩略图 —— 这里只负责把**真实文件字节**解成 RGBA。
 */
#include "loongos.h"
#include "mm.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <assert.h>

/* libc 里内核缺的几个（memcpy/memset/memmove 已在 smp_job.c） */
int strlen(const char *s) { int n=0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a==*b) { a++; b++; } return (int)(unsigned char)*a - (int)(unsigned char)*b; }
int abs(int v) { return v < 0 ? -v : v; }
float fabsf(float v) { return v < 0 ? -v : v; }
float sqrtf(float v) {
    if (v <= 0) return 0;
    float x = v;                       /* 牛顿迭代，误差 <1%，只给 HDR/线性路径用 */
    for (int i=0;i<8;i++) x = (x + v/x) / 2;
    return x;
}
float powf(float a, float b) {
    (void)a; (void)b;
    union { unsigned int u; float f; } q;
    q.u = 0x7FC00000u;                 /* 明确返回 NaN，误入此路径可暴露而非静默算错 */
    return q.f;
}

static void *img_realloc(void *p, unsigned long newsz, unsigned long oldsz)
{
    if (!newsz) { kfree(p); return 0; }
    if (newsz > 0x7FFFFFFFul) return 0;    /* 超出 kmalloc(u32) 可表示范围 */
    void *q = kmalloc((u32)newsz);
    if (!q) return 0;
    if (p) {
        unsigned long n = oldsz < newsz ? oldsz : newsz;
        memcpy(q, p, n);
        kfree(p);
    }
    return q;
}

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_GIF
#define STBI_NO_PSD
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_NO_THREAD_LOCALS
#define STBI_NO_FAILURE_STRINGS
#define STBI_MALLOC(sz)        kmalloc((u32)(sz))
#define STBI_FREE(p)           kfree(p)
#define STBI_REALLOC_SIZED(p, oldsz, newsz) img_realloc(p, (unsigned long)(newsz), (unsigned long)(oldsz))
#include "third_party/stb_image.h"

/* 返回 1 PNG / 2 JPEG / 3 BMP / 4 GIF，0 = 不认识 */
int img_format_mem(const unsigned char *buf, int len)
{
    if (!buf || len < 2) return 0;
    if (len >= 8 && buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G' &&
        buf[4] == 0x0D && buf[5] == 0x0A && buf[6] == 0x1A && buf[7] == 0x0A) return 1;
    if (buf[0] == 0xFF && buf[1] == 0xD8) return 2;
    if (buf[0] == 'B' && buf[1] == 'M') return 3;
    if (len >= 4 && buf[0] == 'G' && buf[1] == 'I' && buf[2] == 'F' && buf[3] == '8') return 4;
    return 0;
}

/* 解码成 RGBA8888（4 字节/像素）。成功返回 1；失败 0。 */
int img_decode_mem(const unsigned char *buf, int len, unsigned char **out,
                   int *w, int *h, int *comp)
{
    int c = 0;
    unsigned char *px = stbi_load_from_memory(buf, len, w, h, &c, 4);
    if (!px) return 0;
    /* stb 输出的是 R,G,B,A 字节序；帧缓冲像素是 0x00RRGGBB，
       必须逐像素重排，否则红蓝互换（脸会发蓝）。 */
    {
        unsigned int n = (unsigned int)(*w) * (unsigned int)(*h), i;
        unsigned char *p = px;
        for (i = 0; i < n; i++, p += 4) {
            unsigned char r = p[0], g = p[1], b = p[2];
            p[0] = b; p[1] = g; p[2] = r; p[3] = 0;
        }
    }
    *out = px; *comp = c;
    return 1;
}

/* 只读尺寸，不分配 */
int img_info_mem(const unsigned char *buf, int len, int *w, int *h, int *comp)
{
    return stbi_info_from_memory(buf, len, w, h, comp) ? 1 : 0;
}

void img_free_mem(void *p) { stbi_image_free(p); }

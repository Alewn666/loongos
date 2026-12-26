/* 68.0-elf：LoongOS 用户态 C 运行库（liblos）
 * 纯 -nostdlib 实现，不链接 gcc/libc：格式化输出、静态堆分配、字符串/内存工具。
 * 通过 user.h 的 SVC 封装与内核交互；由 tools/los-gcc 自动链接进每个 C 应用。
 */
#include "loslib.h"

/* ---- 格式化输出：128B 缓冲批量写串口，减少 SVC 次数 ---- */
static u8  g_out[128];
static u32 g_outn;

static void oputc(char c)
{
    if (g_outn == sizeof(g_out)) { u_write(1, g_out, g_outn); g_outn = 0; }
    g_out[g_outn++] = (u8)c;
}
static void oflush(void)
{
    if (g_outn) { u_write(1, g_out, g_outn); g_outn = 0; }
}

/* 支持 %s %d %u %x %p %c %%；未知转义原样输出。返回输出字节数。 */
long los_printf(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    long n = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { oputc(*p); n++; continue; }
        p++;
        if (!*p) break;
        if (*p == '%') { oputc('%'); n++; continue; }
        if (*p == 's') {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s) { oputc(*s); n++; s++; }
            continue;
        }
        if (*p == 'c') {
            oputc((char)__builtin_va_arg(ap, int)); n++; continue;
        }
        unsigned long v = 0;
        int neg = 0, base = 10;
        if (*p == 'd') {
            int x = __builtin_va_arg(ap, int);
            if (x < 0) { neg = 1; v = (unsigned long)(-x); }
            else v = (unsigned long)x;
        } else if (*p == 'u') {
            v = (unsigned long)__builtin_va_arg(ap, unsigned int);
        } else if (*p == 'x') {
            v = (unsigned long)__builtin_va_arg(ap, unsigned int); base = 16;
        } else if (*p == 'p') {
            v = (unsigned long)__builtin_va_arg(ap, void *); base = 16;
        } else {
            oputc('%'); oputc(*p); n += 2; continue;
        }
        if (neg) { oputc('-'); n++; }
        char buf[24]; int k = 0;
        if (!v) buf[k++] = '0';
        while (v) {
            unsigned long d = v % (unsigned long)base;
            buf[k++] = d < 10 ? (char)('0' + d) : (char)('a' + d - 10);
            v /= (unsigned long)base;
        }
        while (k) { oputc(buf[--k]); n++; }
    }
    oflush();
    __builtin_va_end(ap);
    return n;
}

/* ---- 字符串与内存工具 ---- */
void los_memset(void *d, int v, unsigned long n)
{
    u8 *p = (u8 *)d;
    for (unsigned long i = 0; i < n; i++) p[i] = (u8)v;
}
void los_memcpy(void *d, const void *s, unsigned long n)
{
    u8 *p = (u8 *)d; const u8 *q = (const u8 *)s;
    for (unsigned long i = 0; i < n; i++) p[i] = q[i];
}
int los_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
char *los_strcpy(char *d, const char *s)
{
    char *r = d;
    while ((*d++ = *s++)) {}
    return r;
}
long los_atoi(const char *s)
{
    long v = 0, neg = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return neg ? -v : v;
}

/* ---- 静态堆：64KB BSS，16B 对齐块头，首次适应 + 相邻空闲合并 ---- */
#define LOS_HEAP_BYTES 65536u
typedef struct los_blk { u64 size; u64 used; } los_blk_t;
static u8 g_heap[LOS_HEAP_BYTES] __attribute__((aligned(16)));
static int g_heap_init = 0;        /* BSS 开机清零；首次 malloc 建整块空闲头 */

static unsigned long align16(unsigned long n) { return (n + 15u) & ~15u; }

void *los_malloc(unsigned long n)
{
    if (!n) return 0;
    unsigned long need = align16(n) + 16u;   /* 块头 16B */
    if (need > LOS_HEAP_BYTES) return 0;
    if (!g_heap_init) {
        los_blk_t *head = (los_blk_t *)g_heap;
        head->size = LOS_HEAP_BYTES;
        head->used = 0;
        g_heap_init = 1;
    }
    los_blk_t *b = (los_blk_t *)g_heap;
    while ((u8 *)b < g_heap + LOS_HEAP_BYTES) {
        if (!b->used && b->size >= need) {
            if (b->size >= need + 32u) {     /* 够大就拆分，余块至少 32B */
                los_blk_t *nx = (los_blk_t *)((u8 *)b + need);
                nx->size = b->size - need;
                nx->used = 0;
                b->size = need;
            }
            b->used = 1;
            return (void *)((u8 *)b + 16);
        }
        if (b->size < 16) break;
        b = (los_blk_t *)((u8 *)b + b->size);
    }
    return 0;
}

void los_free(void *p)
{
    if (!p) return;
    los_blk_t *b = (los_blk_t *)((u8 *)p - 16);
    if ((u8 *)b < g_heap || (u8 *)b >= g_heap + LOS_HEAP_BYTES) return;
    b->used = 0;
    /* 向后合并相邻空闲块 */
    while ((u8 *)b + b->size < g_heap + LOS_HEAP_BYTES) {
        los_blk_t *nx = (los_blk_t *)((u8 *)b + b->size);
        if (nx->used || nx->size < 16) break;
        b->size += nx->size;
    }
}

void *los_calloc(unsigned long n, unsigned long sz)
{
    unsigned long total = n * sz;
    void *p = los_malloc(total);
    if (p) los_memset(p, 0, total);
    return p;
}

void *los_realloc(void *p, unsigned long sz)
{
    if (!p) return los_malloc(sz);
    if (!sz) { los_free(p); return 0; }
    los_blk_t *b = (los_blk_t *)((u8 *)p - 16);
    unsigned long old = b->size - 16;
    void *q = los_malloc(sz);
    if (!q) return 0;
    los_memcpy(q, p, old < sz ? old : sz);
    los_free(p);
    return q;
}

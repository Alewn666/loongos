/* ============================================================================
 * libc_min.c —— 内核最小 libc 底座
 *
 * 为什么需要：
 *   第六十二轮接入 stb_image（PNG/BMP 解码）后，编译器会为结构体赋值与
 *   「按字节清零」生成 memcpy/memset 这类 libcall；freestanding 内核没有
 *   系统 libc，链接就会报 undefined reference。
 *   原先 NAS 快照用 smp_job.c 顺带补了这两个函数（那是为了填补缺失的 SMP
 *   实现）；本仓库保留了完整 SMP，不应为了 libcall 再引入一个降级桩，
 *   所以把底座单独拆到这里，职责单一。
 *
 * 约束：
 *   - 构建脚本全局 -fno-builtin，循环不会被识别回 memcpy，避免自我递归；
 *   - 只做逐字节拷贝/填充，不做 SIMD 优化：内核里这些调用量很小，
 *     正确性优先，且不会引入未对齐访问（-mstrict-align 下更安全）。
 * ==========================================================================*/
typedef unsigned long usize;

void *memcpy(void *dst, const void *src, usize n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int v, usize n)
{
    unsigned char *d = (unsigned char *)dst;
    while (n--) *d++ = (unsigned char)v;
    return dst;
}

void *memmove(void *dst, const void *src, usize n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d == s || n == 0) return dst;
    if ((usize)d < (usize)s) {
        while (n--) *d++ = *s++;
    } else {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

int memcmp(const void *a, const void *b, usize n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    while (n--) {
        if (*x != *y) return (int)*x - (int)*y;
        x++; y++;
    }
    return 0;
}

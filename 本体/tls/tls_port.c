/* ============================================================================
 * tls_port.c —— mbedTLS 与 LoongOS 裸机内核的桥接层
 *
 * 1) 分配：mbedTLS 的 calloc/free 宏直连 mm.c 的 8MB 堆（不占内核 .bss 预算）；
 * 2) 熵源：优先从 virtio-rng-pci 读硬件随机数（QEMU 加 -device virtio-rng-pci），
 *    没有该设备时回退到 cntpct_el0 / cntfrq_el0 / 内核地址 / 累计调用次数的
 *    混合种子（诚实说明：回退模式的熵强度有限，仅适合教学与测试环境）。
 * ==========================================================================*/
#include <string.h>
#include "loongos.h"
#include "mm.h"
#include "tls_port.h"

typedef unsigned long  u64;
typedef unsigned int   u32;
typedef unsigned short u16;
typedef unsigned char  u8;

/* ---- 分配器 ---- */
void *loongos_tls_calloc(size_t n, size_t size)
{
    size_t total = n * size;
    if (!total || total > (1u << 20)) return 0;
    return kzalloc((u32)total);
}

void loongos_tls_free(void *p)
{
    if (p) kfree(p);
}

/* ---- 裸机 MMIO ---- */
static inline u8  rd8(u64 a)   { u8 v;  __asm__ volatile("ldrb %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline u16 rd16(u64 a) { u16 v; __asm__ volatile("ldrh %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline u32 rd32(u64 a) { u32 v; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline u64 rd64(u64 a) { u64 v; __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline void wr8(u64 a, u8 v)   { __asm__ volatile("strb %w1, [%0]" :: "r"(a), "r"((u32)v) : "memory"); }
static inline void wr16(u64 a, u16 v) { __asm__ volatile("strh %w1, [%0]" :: "r"(a), "r"((u32)v) : "memory"); }
static inline void wr32(u64 a, u32 v) { __asm__ volatile("str %w1, [%0]" :: "r"(a), "r"(v) : "memory"); }
static inline void wr64(u64 a, u64 v) { __asm__ volatile("str %1, [%0]" :: "r"(a), "r"(v) : "memory"); }
static inline void bar(void) { __asm__ volatile("dsb sy" ::: "memory"); }

#define ECAM_BASE       0x4010000000ULL
#define PCICFG(b,d,f,r) (ECAM_BASE + ((u64)(b) << 20) + ((u64)(d) << 15) + ((u64)(f) << 12) + (r))
static inline u32 cfg_rd(int b, int d, int f, int r) { return rd32(PCICFG(b, d, f, r)); }

#define VIRTIO_VENDOR       0x1AF4
#define VIRTIO_RNG_TRAD     0x1005
#define VIRTIO_RNG_MODERN   0x1041
#define CAP_COMMON_CFG      1
#define CAP_NOTIFY_CFG      2
#define CC_DEV_FEAT_SEL     0x00
#define CC_DEV_FEAT         0x04
#define CC_DRV_FEAT_SEL     0x08
#define CC_DRV_FEAT         0x0c
#define CC_NUM_QUEUES       0x12
#define CC_DEV_STATUS       0x14
#define CC_QUEUE_SEL        0x16
#define CC_QUEUE_SIZE       0x18
#define CC_QUEUE_ENABLE     0x1c
#define CC_QUEUE_NOTIFY_OFF 0x1e
#define CC_QUEUE_DESC       0x20
#define CC_QUEUE_DRIVER     0x28
#define CC_QUEUE_DEVICE     0x30
#define VST_ACK             1
#define VST_DRIVER          2
#define VST_DRIVER_OK       4
#define VST_FEATURES_OK     8

struct vrng_desc { u64 addr; u32 len; u16 flags; u16 next; };
struct vrng_state {
    u64 common, notify;
    u32 notify_mul;
    struct vrng_desc *desc;
    struct { u16 flags, idx; u16 ring[4]; } *avail;
    struct { u16 flags, idx; struct { u32 id, len; } ring[4]; } *used;
    u8  *buf;
    u16  seen;
};
static struct vrng_state *g_vrng;   /* 唯一静态占用：8 字节指针 */
static int g_vrng_tried;

/* 探测 modern virtio-rng-pci；成功返回 1，否则 0。静默，不打乱启动日志。 */
static int vrng_probe(void)
{
    if (g_vrng_tried) return g_vrng != 0;
    g_vrng_tried = 1;
    for (int d = 0; d < 32; d++) {
        u32 id = cfg_rd(0, d, 0, 0);
        u32 dev = id >> 16;
        if ((id & 0xffffu) != VIRTIO_VENDOR ||
            (dev != VIRTIO_RNG_MODERN && dev != VIRTIO_RNG_TRAD)) continue;
        u32 st = cfg_rd(0, d, 0, 0x04) >> 16;
        if (!((st >> 4) & 1)) continue;                 /* 无 capability 链 */
        u64 bars[6];
        for (int i = 0; i < 6; i++) {
            u32 lo = cfg_rd(0, d, 0, 0x10 + i * 4);
            bars[i] = (lo & 0xfffffff0u) && !(lo & 1) ? (u64)(unsigned long)(lo & 0xfffffff0u) : 0;
            if (((lo & 6u) >> 1) == 2) i++;             /* 64 位 BAR 占两格 */
        }
        struct vrng_state *s = (struct vrng_state *)kzalloc(sizeof *s);
        if (!s) return 0;
        u32 cap = cfg_rd(0, d, 0, 0x34) & 0xff;
        for (int guard = 0; guard < 48 && cap; guard++) {
            u32 d0 = cfg_rd(0, d, 0, cap & 0xfc);
            u8  cid = (u8)(d0 & 0xff);
            u32 nxt = (d0 >> 8) & 0xff;
            u32 ctype = (d0 >> 24) & 0xff;
            u32 d1 = cfg_rd(0, d, 0, (cap + 4) & 0xfc);
            u32 bi = d1 & 0xff;
            u32 off = cfg_rd(0, d, 0, (cap + 8) & 0xfc);
            if (cid == 0x09 && bi < 6 && bars[bi]) {
                if (ctype == CAP_COMMON_CFG)      s->common = bars[bi] + off;
                else if (ctype == CAP_NOTIFY_CFG) {
                    s->notify = bars[bi] + off;
                    s->notify_mul = cfg_rd(0, d, 0, (cap + 16) & 0xfc);
                }
            }
            cap = nxt;
        }
        if (!s->common || !s->notify) { kfree(s); continue; }

        wr8(s->common + CC_DEV_STATUS, 0); bar();
        wr8(s->common + CC_DEV_STATUS, VST_ACK);
        wr8(s->common + CC_DEV_STATUS, VST_ACK | VST_DRIVER);
        wr32(s->common + CC_DEV_FEAT_SEL, 0);
        u32 fl = rd32(s->common + CC_DEV_FEAT);
        wr32(s->common + CC_DEV_FEAT_SEL, 1);
        u32 fh = rd32(s->common + CC_DEV_FEAT);
        u64 devf = ((u64)fh << 32) | fl;
        u64 want = 1ull << 32;               /* VIRTIO_F_VERSION_1 */
        if (!(devf & want)) { kfree(s); continue; }
        wr32(s->common + CC_DRV_FEAT_SEL, 0); wr32(s->common + CC_DRV_FEAT, (u32)want);
        wr32(s->common + CC_DRV_FEAT_SEL, 1); wr32(s->common + CC_DRV_FEAT, (u32)(want >> 32));
        wr8(s->common + CC_DEV_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK);
        if (!(rd8(s->common + CC_DEV_STATUS) & VST_FEATURES_OK)) { kfree(s); continue; }

        wr16(s->common + CC_QUEUE_SEL, 0);
        u16 qsz = rd16(s->common + CC_QUEUE_SIZE);
        if (qsz < 1 || qsz > 4) qsz = qsz < 1 ? 1 : 4;
        wr16(s->common + CC_QUEUE_SIZE, qsz);
        s->notify_mul = s->notify_mul ? s->notify_mul : 1;

        /* 环与 64B 数据缓冲全部从 kmalloc 分配，不占 BSS */
        s->desc  = (struct vrng_desc *)kzalloc(sizeof(struct vrng_desc) * 4);
        s->avail = (void *)kzalloc(64);
        s->used  = (void *)kzalloc(64);
        s->buf   = (u8 *)kzalloc(64);
        if (!s->desc || !s->avail || !s->used || !s->buf) { kfree(s); return 0; }
        wr64(s->common + CC_QUEUE_DESC,   (u64)s->desc);
        wr64(s->common + CC_QUEUE_DRIVER, (u64)s->avail);
        wr64(s->common + CC_QUEUE_DEVICE, (u64)s->used);
        wr16(s->common + CC_QUEUE_ENABLE, 1);
        s->desc[0].addr = (u64)s->buf;
        s->desc[0].len  = 64;
        s->desc[0].flags = 2;                /* VDESC_WRITE */
        s->avail->ring[0] = 0;
        s->avail->idx = 1; bar();
        wr16(s->notify + (u64)rd16(s->common + CC_QUEUE_NOTIFY_OFF) * s->notify_mul, 0);
        wr8(s->common + CC_DEV_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK | VST_DRIVER_OK);
        if (rd8(s->common + CC_DEV_STATUS) & 0x80) { kfree(s); return 0; }
        g_vrng = s;
        return 1;
    }
    return 0;
}

int loongos_tls_has_hw_rng(void) { return vrng_probe(); }

static inline u64 cnt_now(void)
{
    u64 v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v;
}
static inline u64 cnt_freq(void)
{
    u64 v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v;
}

/* mbedtls_entropy_add_source 回调：返回 len 字节熵 */
int loongos_tls_entropy(void *data, unsigned char *out, size_t len, size_t *olen)
{
    (void)data;
    static u64 mix = 0;
    size_t done = 0;
    if (vrng_probe()) {
        struct vrng_state *s = g_vrng;
        while (done < len) {
            /* 每次 kick 前重新投递描述符并等待设备写完 */
            s->desc[0].addr = (u64)s->buf;
            s->desc[0].len  = 64;
            s->desc[0].flags = 2;
            s->avail->ring[s->avail->idx & 3] = 0;
            bar();
            s->avail->idx++; bar();
            wr16(s->notify + (u64)rd16(s->common + CC_QUEUE_NOTIFY_OFF) * s->notify_mul, 0);
            u64 dl = cnt_now() + cnt_freq() / 50;     /* 20ms 超时 */
            while (s->seen == s->used->idx && cnt_now() < dl) bar();
            if (s->seen == s->used->idx) break;
            s->seen = s->used->idx;
            u32 got = s->used->ring[(s->seen - 1) & 3].len;
            if (got > 64) got = 64;
            for (u32 i = 0; i < got && done < len; i++) out[done++] = s->buf[i];
        }
        if (done == len) { *olen = len; return 0; }
    }
    /* 回退：硬件计时器 + 地址 + 调用序列混合（非密码学安全，仅教学环境） */
    u64 f = cnt_freq();
    while (done < len) {
        mix = mix * 6364136223846793005ull + 1442695040888963407ull;
        u64 v = cnt_now() ^ mix ^ (u64)(unsigned long)out ^ (u64)f;
        for (int i = 0; i < 8 && done < len; i++) {
            out[done++] = (unsigned char)(v >> (i * 8));
            v ^= v >> 13;
        }
    }
    *olen = len;
    return 0;
}

/* ---- 裸机 libc 补齐：mbedTLS X.509/PEM/fortify 需要的少数函数 ---- */
char *strchr(const char *s, int c)
{
    for (; *s; s++) if (*s == (char)c) return (char *)s;
    return c == 0 ? (char *)s : 0;
}

char *strstr(const char *hay, const char *needle)
{
    if (!*needle) return (char *)hay;
    for (; *hay; hay++) {
        const char *a = hay, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return (char *)hay;
    }
    return 0;
}

/* 仅 IPv4 点分十进制（X.509 IP SAN 校验用）；AF_INET=2 */
int inet_pton(int af, const char *src, void *dst)
{
    if (af != 2 || !src || !dst) return -1;
    u32 v = 0;
    int parts = 0;
    const char *p = src;
    while (*p) {
        if (*p < '0' || *p > '9') return 0;
        int n = 0;
        while (*p >= '0' && *p <= '9') {
            n = n * 10 + (*p - '0');
            if (n > 255) return 0;
            p++;
        }
        v = (v << 8) | (u32)n;
        if (++parts > 4) return 0;
        if (*p == '.') { p++; if (parts >= 4) return 0; }
        else if (*p) return 0;
    }
    if (parts != 4) return 0;
    u8 *o = (u8 *)dst;
    o[0] = (u8)(v >> 24); o[1] = (u8)(v >> 16); o[2] = (u8)(v >> 8); o[3] = (u8)v;
    return 1;
}

void *__memcpy_chk(void *dst, const void *src, size_t n, size_t buflen)
{
    (void)buflen;
    return memcpy(dst, src, n);
}
void *__memset_chk(void *dst, int c, size_t n, size_t buflen)
{
    (void)buflen;
    return memset(dst, c, n);
}
void *__memmove_chk(void *dst, const void *src, size_t n, size_t buflen)
{
    (void)buflen;
    return memmove(dst, src, n);
}
void __explicit_bzero_chk(void *dst, size_t n, size_t buflen)
{
    (void)buflen;
    volatile u8 *p = (volatile u8 *)dst;
    while (n--) *p++ = 0;
}

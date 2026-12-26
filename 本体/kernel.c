#include "loongos.h"   /* 统一内核接口：跨模块声明的唯一事实来源 */
#include "arm_io.h"    /* 第四十六轮：ARM64 弱内存序统一屏障层（sys_dsb/mmio_wmb/…） */


#include "blkdev.h"    /* 块设备统一抽象层：blk_probe_all / 驱动表 */
#include "gpt.h"       /* 71.0-gpt 通用 GPT 分区表驱动 */
#include "gfx.h"       /* 第四十七轮：渲染基准要用 gfx_rect / gfx_fill / gfx_text */
#include "gfx_draw.h"
/* LoongOS 阶段5④ - 重定向（cmd > 输出到文件、write < 输入喂文件）
 * 阶段5① 起能力全保留：1MB 内存盘 fs（Unix 单根 /）、行输入 shell、root/demo + 口令 + DAC。
 * 本阶段新增：
 *   - 输出重定向：uart_putc 是唯一总闸，redir_on 期间命令的打印先进 2KB 缓冲不上串口，
 *     命令跑完 redir_finish() 一次性落盘（覆盖写）并回报字节数；worker 心跳打印在重定向期间
 *     闭嘴（防抢占时把心跳写进文件）；未知命令的抱怨收闸后才发串口 = 相当于 stderr 不进文件
 *   - 输入重定向：write 目标 < 源 —— 源文件整份读进 stdin_buf（≤2047 字节），目前只有 write
 *     消费（= 文件复制）；其他命令吃 < 会明确报"不支持"
 *   - 语法：redir_parse 拆词，> 和 < 必须独立成词、各只一次、后面紧跟路径，否则报语法错
 * 口令只存哈希：auth_cred.h 里是预计算的 5 万轮迭代 SHA-256（内核镜像里没有明文口令）。
 * 默认口令（教学演示，只写在注释和 docs 里、不进镜像）：root=loong2026 demo=demo2026。 */

#include "fs.h"     /* fs.c 的接口（typedef 与本文件重复但同型，C11 允许） */
#include "b64.h"    /* 批次2 文件进出通道：base64 纯函数层（无状态、带 cap） */
#include "crypto.h" /* SHA-256 + 迭代哈希（口令校验） */
#include "auth_cred.h" /* 默认账号凭据：盐/迭代数/预计算哈希（内核镜像零明文口令） */
#include "usb_kbd.h"/* 阶段6①：xHCI + USB HID 键盘 */
#include "desktop.h"/* 桌面 P1：开机默认进图形桌面 */
#include "mm.h"     /* 第五十四轮：物理页分配器 + kmalloc（演进路线 2.1） */
#include "rtc.h"    /* 第五十四轮：PL031 真实墙钟（演进路线 2.2） */
#include "usys.h"   /* 第五十五轮：syscall 6~19 ABI + struct ustat */
#include "usysfd.h" /* 第五十五轮：统一 fd / pipe 对象层（pipe 用 kmalloc） */
#include "vfs.h"    /* 第五十六轮：VFS 挂载层（/proc /dev，老路径不受影响） */
#include "proc.h"   /* 第五十七轮：进程模型地基（每进程地址空间 + fork/wait，演进路线 3.2） */
#include "fdtab.h"  /* 第五十八轮 58.0-A：每进程 FD 表 + 打开文件描述共享语义 */
#include "sched.h"  /* 第五十八轮 58.0-B：抢占式调度地基（五态机/时间片/统计） */
#include "loong.h"  /* LOONG 包管理器：纯逻辑层（版本比较/索引解析/记账/状态机） */
#include "browser.h" /* 浏览器内核：wget 命令复用其流式下载实现 */

typedef unsigned long u64;
typedef unsigned int  u32;
typedef unsigned char u8;

/* gfx.c 绘图层：kernel.c 只用到这两个（完整接口见 gfx_draw.h，供 desktop.c） */
/* 桌面 P2：图形终端把 uart_putc 的每一字节收进自己的历史缓冲（未启用时立即返回） */

/* ---------------- PL011 串口（QEMU virt @ 0x09000000, IRQ 33） ---------------- */
#define UART0_BASE 0x09000000UL
#define UART_DR    (*(volatile u32 *)(UART0_BASE + 0x00))
#define UART_FR    (*(volatile u32 *)(UART0_BASE + 0x18))
#define UART_IMSC  (*(volatile u32 *)(UART0_BASE + 0x38))
#define UART_IBRD  (*(volatile u32 *)(UART0_BASE + 0x24))
#define UART_FBRD  (*(volatile u32 *)(UART0_BASE + 0x28))
#define UART_LCRH  (*(volatile u32 *)(UART0_BASE + 0x2C))
#define UART_CR    (*(volatile u32 *)(UART0_BASE + 0x30))

/* 2026-11-07 真机根因修复：PL011 是 MMIO 设备，GCC 会把
   while(UART_FR & TXFF){} UART_DR = c; 循环强度削减成带写回寻址的
   str wN, [xM], #24 —— KVM stage-2 下 ISV=0（无法解码指令），
   直接给 guest 注入 data abort；TCG 不走这套所以一直测不出来。
   所有 PL011 访问必须走内联汇编的固定 [x] 寻址，从根上禁止写回。
   与 usb_kbd.c 的 rd32/wr32 是同一套方案。 */
static __inline__ u32 io_rd32(u64 a)
{
    u32 v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
    return v;
}
static __inline__ void io_wr32(u64 a, u32 v)
{
    __asm__ volatile("str %w1, [%0]" :: "r"(a), "r"(v) : "memory");
}

/* ---- 阶段6③：virtio-blk（virtio_blk.c） ---- */
/* ---- virtio-scsi（virtio_scsi.c）：虚拟机把硬盘挂成 scsi 总线时的驱动 ---- */
/* 阶段9③：NVMe 原生磁盘驱动（参考 U-Boot drivers/nvme.c / Linux drivers/nvme/host/pci.c） */
/* 阶段9③：virtio-rng 真熵源（参考 Linux drivers/char/hw_random/virtio-rng.c / U-Boot） */
/* 阶段7：联网（virtio_net.c 驱动 + net.c 协议栈） */
/* 阶段9：SMP */

/* 阶段8：TCP */
#define FR_TXFF    (1u << 5)
#define FR_RXFE    (1u << 4)
/* ⚠️ QEMU pl011：INT_RX=bit4、INT_TX=bit5（开错位=发一个字就中断风暴）；
   ⚠️ 绝不写 ICR：会抹掉早期字符的 RX 挂起位 → 接收死锁（阶段1 踩过） */
#define IMSC_RXIM  (1u << 4)
#define UART0_IRQ  33

/* ---------------- GICv2（QEMU virt, gic-version=2） ---------------- */
#define GICD_BASE  0x08000000UL
#define GICC_BASE  0x08010000UL
#define GICD_CTLR   (*(volatile u32 *)(GICD_BASE + 0x000))
#define GICD_ISENABLER(n) (*(volatile u32 *)(GICD_BASE + 0x100 + 4 * ((n) / 32)))
#define GICD_IPRIORITYR(n) (*(volatile u8 *)(GICD_BASE + 0x400 + (n)))
#define GICC_CTLR   (*(volatile u32 *)(GICC_BASE + 0x000))
#define GICC_PMR    (*(volatile u32 *)(GICC_BASE + 0x004))
#define GICC_IAR    (*(volatile u32 *)(GICC_BASE + 0x00C))
#define GICC_EOIR   (*(volatile u32 *)(GICC_BASE + 0x010))

/* ---- GICv3（KVM 常见）：CPU 接口改成系统寄存器，GICv2 的 0x08010000 区域不存在 ----
 * 踩坑：写死 GICv2 时，在 GICv3 的虚拟机上第一次访问 GICC_PMR 就吃数据中止
 *   FAR_EL1=0x08010004  ESR EC=0x25（DABT from current EL）→ 内核当场死。
 * 判版本：GICD_PIDR2(0xFE8) 的 [7:4] = 架构版本（0x2=GICv2, 0x3=GICv3） */
/* ⚠️ ID 寄存器位置随版本不同：
 *   GICv2 → 0xFE8（4KB 帧内）
 *   GICv3 → 0xFFE8（64KB 帧的最后一页；0xFE8 处读出来是 0）
 * 只看 0xFE8 会把 GICv3 误判成 GICv2，然后写 0x08010000 吃数据中止（踩过）。 */
#define GICD_PIDR2_V2   (*(volatile u32 *)(GICD_BASE + 0xFE8))
#define GICD_PIDR2_V3   (*(volatile u32 *)(GICD_BASE + 0xFFE8))
#define GICD_IGROUPR(n) (*(volatile u32 *)(GICD_BASE + 0x080 + 4 * ((n) / 32)))
#define GICR_BASE      0x080A0000UL          /* QEMU virt 的 redistributor 基址 */
#define GICR_STRIDE    0x20000UL
/* 当前 CPU 的 redistributor 基址：GICR 不是永远等于 CPU0 的基址。
   启动时按 MPIDR.aff0 计算；smp.c 的从核路径用同一 stride。 */
static u64 gicr_self_base = GICR_BASE;
static int gicr_ready = 0;
#define GICR_SGI_BASE  (gicr_self_base + 0x10000UL)
#define GICR_CTLR      (*(volatile u32 *)(gicr_self_base + 0x000))
#define GICR_IGROUPR0  (*(volatile u32 *)(GICR_SGI_BASE + 0x080))
#define GICR_ISENABLER0 (*(volatile u32 *)(GICR_SGI_BASE + 0x100))
#define GICR_IPRIORITYR(n) (*(volatile u8 *)(GICR_SGI_BASE + 0x400 + (n)))

static u32 gic_ver = 2;      /* 2 或 3，gic_init 里探测 */

static inline u64 icc_iar1_read(void)  { u64 v; __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(v)); return v; }
static inline void icc_eoir1_write(u64 v) { __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(v)); }

/* ---------------- 异常帧（与 boot.S 的 SAVE_CTX 布局一致） ----------------
 * 第四十七轮：异常帧从 288B 扩到 800B，末尾保存 q0..q31。
 * ARM64 只有 v8..v15 的低 64 位是 callee-saved，其余 SIMD 寄存器都是
 * caller-saved（v8..v15 高半也不保证），异常处理/任务切换另一侧可以合法
 * 改写。全存 q0..q31 才能保证被中断的 NEON/SHA256H 计算（例如口令 KDF）
 * 不被中断路径破坏。偏移 0..279 与旧布局完全一致，handle_* 对
 * elr/spsr/esr/far 的访问不变。 */
#define EXC_FRAME_SIZE 800
struct regs {
    u64 x[31];      /* x0..x30 */
    u64 elr, spsr, esr, far;
    u64 _frame_pad; /* 280..287：保持 q 从 288 开始，与 SAVE_CTX 偏移一致 */
    u64 q[64];      /* q0..q31（288..799） */
};

/* ---------------- 阶段5④：重定向状态（uart_putc 是唯一总闸，shell 命令的打印都从这过） ---------------- */
static int  redir_on   = 0;          /* 输出重定向进行中：uart 输出进缓冲不上串口 */
static int  redir_len  = -1;         /* 缓冲内字节数；-1=本次没有输出重定向 */
static int  redir_of   = 0;          /* 超 2KB 被截断过 */
static char redir_path[128];         /* 输出目标（已规范化绝对路径） */
static char redir_buf[2048];
static char stdin_buf[2048];         /* 输入重定向 / 管道：上游内容整份读进来 */
static int  redir_in_len = -1;       /* 输入字节数；-1=没有输入（< 只有 write 能吃） */
static int  pipe_capture = 0;        /* 管道左段：输出只进缓冲，不落盘 */
static int  pipe_stage   = 0;        /* 当前 dispatch 是管道右段（stdin 来自管道） */

/* ================= 帧缓冲（GOP）文字输出 =================
 * 为什么需要：用户真机实测——虚拟机窗口显示的是 UEFI 图形控制台(GOP)，
 * 而内核写的是串口，两边不通，屏幕上什么都看不到（内核其实活着）。
 * stub 通过 bootinfo 把 GOP 帧缓冲参数传进来，这里直接往帧缓冲画 8x16 点阵。 */
#include "font8x16.h"
#include "font_cjk.h"

/* 第六十二轮：把内核里嵌入的真实图片文件写进 /home，桌面/查看器读的是它 */
void fs_install_assets(void)
{
    extern const unsigned char _binary_dino_png_start[];
    extern const unsigned char _binary_dino_png_end[];
    const unsigned char *p = _binary_dino_png_start;
    u32 len = (u32)(_binary_dino_png_end - p);
    int ino = fs_lookup("/home/dino.png");
    if (ino <= 0) ino = fs_createfile("/home/dino.png");
    if (ino > 0) (void)fs_setfile(ino, p, len);
}

struct bootinfo {
    u32 magic, width, height, stride, pixfmt, bpp;
    u64 base, size;
    /* 阶段6③：stub 从 ISO 里读出来的 ESP 镜像（4MB FAT，含 BOOTAA64.EFI + kernel.elf），
       安装器把它按扇区原样写进硬盘的 ESP 分区 —— 这样内核里完全不需要 FAT 写入代码。 */
    u64 img_addr, img_size;
};
#define BOOTINFO_MAGIC 0x4C4F4F53u

static struct bootinfo *g_bi;
static volatile u32 *fb_mem;
static u32 fb_w, fb_h, fb_stride;

/* gfx 的提交钩子是「结构体入参」，驱动的 flush 是「四个 int」——
   这层适配放在这里，两边都不必为对方改签名。 */
static void vgpu_flush_rect(struct gfx_rect r) { vgpu_flush(r.x, r.y, r.w, r.h); }
static u32 fb_x, fb_y;
/* 屏幕文字边距：文字不要贴边，否则被网页控制台的边框盖住。
   2026-10-25 第二轮：16px 仍被飞牛网页控制台（等比缩放+裁剪）切掉左侧约 14px，
   实测网页端把 800x600 放大到 852 宽显示，左右各裁掉十几像素 → 第一列字被切。
   改为 48/24（≈6 字符宽），留足裁剪余量。 */
#define FB_MX 48
#define FB_MY 24

/* 帧缓冲能否用 8 字节批量写：基址 8 字节对齐 + 行跨度是偶数（每像素 4 字节） */
static int fb_u64_ok;


/* 16 字节粒度拷贝（ldp/stp）：帧缓冲现在是 Normal-WB，走缓存，
   8 字节一对的内存操作在这里是瓶颈。n8 = 8 字节单元个数。 */
static void fb_copy16(u64 *d, const u64 *s, u32 n8)
{
    u32 i = 0;
    for (; i + 2 <= n8; i += 2) {
        u64 a, b;
        __asm__ volatile("ldp %0, %1, [%2]" : "=r"(a), "=r"(b) : "r"(s + i));
        __asm__ volatile("stp %0, %1, [%2]" :: "r"(a), "r"(b), "r"(d + i) : "memory");
    }
    for (; i < n8; i++) d[i] = s[i];
}

/* 16 字节粒度清零 */
static void fb_zero16(u64 *d, u32 n8)
{
    u32 i = 0;
    for (; i + 2 <= n8; i += 2)
        __asm__ volatile("stp xzr, xzr, [%0]" :: "r"(d + i) : "memory");
    for (; i < n8; i++) d[i] = 0;
}

static void fb_clear_all(void)
{
    if (!fb_mem) return;
    if (fb_u64_ok) {
        for (u32 y = 0; y < fb_h; y++) {
            u64 *d = (u64 *)(fb_mem + (u64)y * fb_stride);
            fb_zero16(d, fb_w / 2);
            if (fb_w & 1) fb_mem[(u64)y * fb_stride + fb_w - 1] = 0;
        }
    } else {
        for (u32 y = 0; y < fb_h; y++)
            for (u32 x = 0; x < fb_w; x++)
                fb_mem[(u64)y * fb_stride + x] = 0;
    }
}

static void fb_scroll(void)
{
    if (fb_h <= FONT_H) return;          /* 屏高不足一行：无符号减法会下溢成巨值 */
    u32 rows = fb_h - FONT_H;
    if (fb_u64_ok) {
        for (u32 y = FB_MY; y < rows; y++) {             /* 文字区上移一行（顶部边距不动） */
            u64 *d = (u64 *)(fb_mem + (u64)y * fb_stride);
            const u64 *s = (const u64 *)(fb_mem + (u64)(y + FONT_H) * fb_stride);
            fb_copy16(d, s, fb_w / 2);
            if (fb_w & 1) fb_mem[(u64)y * fb_stride + fb_w - 1] =
                              fb_mem[(u64)(y + FONT_H) * fb_stride + fb_w - 1];
        }
        for (u32 y = rows; y < fb_h; y++) {               /* 底部一行清黑 */
            u64 *d = (u64 *)(fb_mem + (u64)y * fb_stride);
            fb_zero16(d, fb_w / 2);
            if (fb_w & 1) fb_mem[(u64)y * fb_stride + fb_w - 1] = 0;
        }
    } else {
        for (u32 y = FB_MY; y + FONT_H < fb_h; y++)
            for (u32 x = 0; x < fb_w; x++)
                fb_mem[(u64)y * fb_stride + x] = fb_mem[(u64)(y + FONT_H) * fb_stride + x];
        for (u32 y = rows; y < fb_h; y++)
            for (u32 x = 0; x < fb_w; x++)
                fb_mem[(u64)y * fb_stride + x] = 0;
    }
}

/* 汉字查找（font_cjk 已按码点排序，二分） */
static const cjk_glyph *cjk_find(u32 cp)
{
    int lo = 0, hi = CJK_COUNT - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (font_cjk[mid].cp == cp) return &font_cjk[mid];
        if (font_cjk[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

/* 换行。⚠️ 必须当场把 fb_y 收回有效区：
   2026-10-29 真机抓到「屏幕满后每条命令输出第一个字被吞」——根因就是这里原来
   只 `fb_y += FONT_H` 不检查，fb_y 被推到屏幕底外(=fb_h)后，下一个字符的绘制循环
   `if (y >= fb_h) break;` 会整字丢弃，而滚动检查在字符画完之后才跑（晚了）。
   串口终端看不出来（它是另一条路），用户 VM 没串口 → 每条输出肉眼少第一个字
   （cat 出 "ello…"、"已经是" 变 "经是"、pwd 的 "/" 整个不见）。
   改成换行即滚：屏幕满时 '\n' 当场上滚一行，后续字符永远落在有效行上。 */
static void fb_newline(void)
{
    fb_x = FB_MX;
    fb_y += FONT_H;
    while (fb_y + FONT_H > fb_h) {
        if (fb_y < FONT_H) { fb_y = FB_MY; break; }   /* 荒谬小屏兜底，防下溢死循环 */
        fb_scroll();
        fb_y -= FONT_H;
    }
}

/* 把一个码点画到屏幕 */
static void fb_draw_cp(u32 cp)
{
    if (!fb_mem) return;
    if (cp == '\n') { fb_newline(); return; }
    if (cp == '\r') { fb_x = FB_MX; return; }
    if (cp == '\t') { fb_x = FB_MX + ((fb_x - FB_MX) / (FONT_W * 4) + 1) * FONT_W * 4; return; }
    /* 退格（0x08）：光标左移一格并把该格抹黑。
       ⚠️ 必须在这里处理，否则会掉进下面的「画字符」分支被画成 '?' ——
       shell 的退格是 `uart_puts("\b \b")`，串口终端本来就能吃，屏幕上却看不出删除
       （2026-10-24 用户反馈「删除键没做」的真因）。
       行首退格忽略（shell 不会跨行退，行内左侧就是提示符）。 */
    if (cp == '\b') {
        if (fb_x >= FB_MX + FONT_W) {
            fb_x -= FONT_W;
            for (u32 r = 0; r < FONT_H && fb_y + r < fb_h; r++) {
                if (fb_u64_ok) {
                    u64 *d = (u64 *)(fb_mem + (u64)(fb_y + r) * fb_stride + fb_x);
                    fb_zero16(d, FONT_W / 2);
                } else {
                    for (u32 cx = 0; cx < FONT_W; cx++)
                        fb_mem[(u64)(fb_y + r) * fb_stride + fb_x + cx] = 0;
                }
            }
        }
        return;
    }

    if (cp < 128) {
        unsigned char ch = (unsigned char)cp;
        if (ch < FONT_FIRST || ch >= FONT_FIRST + FONT_COUNT) ch = '?';
        const unsigned char *g = font8x16[ch - FONT_FIRST];
        if (fb_x + FONT_W > fb_w - FB_MX) fb_newline();
        for (u32 r = 0; r < FONT_H; r++) {
            u32 y = fb_y + r;
            if (y >= fb_h) break;
            unsigned char bits = g[r];
            /* ⚠️ 不要改成 u64 批量写：实测字形会失真（屏幕上出现重影）。
               字形是 8 像素/行，u64 = 2 像素，跨行边界时对齐假设不成立。
               帧缓冲已经是 Normal-NC，逐像素写本身就够快（NC 前 3679us → NC 后 1410us）。 */
            for (u32 cx = 0; cx < FONT_W; cx++)
                fb_mem[(u64)y * fb_stride + fb_x + cx] =
                    ((bits >> (7 - cx)) & 1) ? 0x00FFFFFFu : 0x00000000u;
        }
        fb_x += FONT_W;
    } else {
        const cjk_glyph *g = cjk_find(cp);
        if (fb_x + CJK_W > fb_w - FB_MX) fb_newline();
        for (u32 r = 0; r < CJK_H; r++) {
            u32 y = fb_y + r;
            if (y >= fb_h) break;
            const u8 *row = g ? g->bmp + r * (CJK_W / 2) : 0;
            /* 60.0-W：字库改成 4bpp 灰度后，控制台黑底上直接按 alpha 上白
               （v = a*17），汉字边缘不再一刀切。缺字画空心框。 */
            for (u32 cx = 0; cx < CJK_W; cx++) {
                int a;
                if (!g) a = (r == 0 || r == CJK_H - 1 || cx == 0 || cx == CJK_W - 1) ? 15 : 0;
                else {
                    u8 byte = row[cx >> 1];
                    a = (cx & 1) ? (byte & 0x0F) : (byte >> 4);
                }
                u32 v = (u32)a * 17;
                fb_mem[(u64)y * fb_stride + fb_x + cx] = (v << 16) | (v << 8) | v;
            }
        }
        fb_x += CJK_W;
    }
    while (fb_y + FONT_H > fb_h) {
        if (fb_y < FONT_H) { fb_y = FB_MY; break; }   /* 荒谬小屏兜底，防下溢死循环 */
        fb_scroll();
        fb_y -= FONT_H;
    }
}

/* UTF-8 解码：串口一个字节一个字节地喂进来，这里攒成码点 */
static u32 fb_u8cp; static int fb_u8need;
static void fb_putc(char c)
{
    unsigned char b = (unsigned char)c;
    if (!fb_mem) return;
    if (fb_u8need) {
        if ((b & 0xC0) == 0x80) {
            fb_u8cp = (fb_u8cp << 6) | (b & 0x3F);
            if (--fb_u8need == 0) fb_draw_cp(fb_u8cp);
            return;
        }
        fb_u8need = 0;                      /* 坏序列：丢弃，重新判断 */
    }
    if (b < 0x80) { fb_draw_cp(b); return; }
    if ((b & 0xE0) == 0xC0) { fb_u8cp = b & 0x1F; fb_u8need = 1; }
    else if ((b & 0xF0) == 0xE0) { fb_u8cp = b & 0x0F; fb_u8need = 2; }
    else if ((b & 0xF8) == 0xF0) { fb_u8cp = b & 0x07; fb_u8need = 3; }
    else fb_draw_cp('?');
}


/* ---------------- B4：fw_cfg / ramfb 自建显示底座（裸 ELF 启动） ----------------
 * 旧路径：UEFI stub 把 GOP framebuffer 通过 x0 传 bootinfo；`-kernel` 裸 ELF
 *         启动时 x0=0，fb_init() 直接返回 → fb=0 w=0 h=0，屏幕全黑。
 * 新路径（QEMU 8.2 实测）：fw_cfg 寄存器在 ARM virt 上是
 *         0x09020000 fwcfg.data(8B) / 0x09020008 fwcfg.ctl(2B, 大端 selector)
 *         / 0x09020010 fwcfg.dma；目录条目固定 64B：size(4)/select(2)/reserved(2)/name(56)。
 *         "etc/ramfb" 是 guest-write-only 文件：guest 写入 28B 的 RAMFBCfg（全大端）
 *         后，QEMU 回调把指定 RAM 挂成显示 surface。
 * 全程只读目录 + 只写这一个 fw_cfg 文件；已有合法 UEFI bootinfo 时不覆盖。 */
#define FWC_DATA 0x09020000UL
#define FWC_CTL  0x09020008UL
#define FWC_DMA  0x09020010UL
#define FB_PHYS  0x41000000UL     /* 128MB RAM 内的空闲段：内核止于 0x4020xxxx，USER 区止于 0x40400000 */
#define FB_W     800
#define FB_H     600
#define FB_STRIDE (FB_W * 4)     /* 字节 */

static void fwc_sel(u16 v)
{
    /* ctl region 是 DEVICE_BIG_ENDIAN：CPU 写字节交换后的值，QEMU 按 BE 解释回原 selector */
    *(volatile u16 *)FWC_CTL = (u16)((v >> 8) | (v << 8));
}
static u8  fwc_byte(void) { return *(volatile u8 *)FWC_DATA; }
static u32 be32_(const u8 *p) { return ((u32)p[0]<<24)|((u32)p[1]<<16)|((u32)p[2]<<8)|p[3]; }
static u16 be16_(const u8 *p) { return (u16)(((u16)p[0]<<8)|p[1]); }
static void put_be32(u8 *p, u32 v)
{
    p[0]=(u8)(v>>24); p[1]=(u8)(v>>16); p[2]=(u8)(v>>8); p[3]=(u8)v;
}
static void put_be64(u8 *p, u64 v)
{
    for (int i=0;i<8;i++) p[i] = (u8)(v >> (56 - 8*i));
}
static u32 bswap32_(u32 v)
{
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) |
           ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
}

/* ---------------- 多分辨率显示（2026-12-26）：启动可配预设 ----------------
 * 默认仍是 800x600（保行为黄金基线与老回归像素判据零扰动）。
 * 启动时读 fw_cfg 文件 opt/loongos.res（QEMU: -fw_cfg name=opt/loongos.res,string=1280x720），
 * 只接受白名单预设：既防随意超大分辨率把 16MB ramfb 窗口写穿，也保证桌面
 * 各层（菜单栏 / Dock / Finder / 启动台 / 终端）都能按实际宽高自适应。
 * ramfb 缓冲固定在 0x41000000 起、堆候选 CAND0 在 0x42000000 → 可用 16MB；
 * 最大 2560x1440x4 = 14.74MB，仍在窗口内。UEFI GOP / virtio-gpu 路径由
 * bootinfo / vgpu_init 传入的尺寸驱动，桌面层同样自适应。 */
#define FB_MAX_BYTES (16UL * 1024 * 1024)
struct fb_preset { u16 w, h; };
static const struct fb_preset fb_presets[] = {
    { 800,  600}, {1024,  768}, {1280,  720}, {1280,  800},
    {1366,  768}, {1440,  900}, {1600,  900}, {1600, 1200},
    {1920, 1080}, {1920, 1200}, {2560, 1440},
};
#define FB_PRESET_N ((int)(sizeof(fb_presets) / sizeof(fb_presets[0])))
static u32 g_res_w = 800, g_res_h = 600;     /* 本次启动选定分辨率（缺省 800x600） */
static int g_res_cfg;                        /* 1 = 用户通过 fw_cfg 显式指定了分辨率 */

static int fb_res_parse(const char *s, u32 *ow, u32 *oh)
{
    u32 a = 0, b = 0;
    int n = 0, m = 0;
    while (s[n] >= '0' && s[n] <= '9') {
        a = a * 10u + (u32)(s[n] - '0');
        if (a > 16384u) return -1;
        n++;
    }
    if (n == 0 || (s[n] != 'x' && s[n] != 'X')) return -1;
    n++;
    while (s[n] >= '0' && s[n] <= '9') {
        b = b * 10u + (u32)(s[n] - '0');
        if (b > 16384u) return -1;
        n++; m++;
    }
    if (m == 0 || s[n] != 0) return -1;
    for (int i = 0; i < FB_PRESET_N; i++) {
        if (fb_presets[i].w == a && fb_presets[i].h == b) {
            if ((u64)a * 4u * b > FB_MAX_BYTES) return -1;
            *ow = a; *oh = b;
            return 0;
        }
    }
    return -1;
}

/* 在 fw_cfg 文件目录里找一个文件项：返回 selector（0=没找到），szp 回填大小 */
static u16 fwc_find_file(const char *want, u32 *szp)
{
    u8 name[64], hdr[8];
    fwc_sel(0x0019);                       /* FW_CFG_FILE_DIR */
    u8 c[4];
    for (int i = 0; i < 4; i++) c[i] = fwc_byte();
    u32 n = be32_(c);
    if (n == 0 || n > 256) return 0;
    for (u32 e = 0; e < n; e++) {
        for (int k = 0; k < 8; k++) hdr[k] = fwc_byte();
        for (int k = 0; k < 56; k++) {
            u8 ch = fwc_byte();
            if (k < 63) name[k] = (char)ch;
        }
        name[56] = 0;
        if (fs_strcmp((char *)name, want) == 0) {
            if (szp) *szp = be32_(hdr);
            return be16_(hdr + 4);
        }
    }
    return 0;
}

static int fwc_read_str(const char *key, char *out, int cap)
{
    u32 sz = 0;
    u16 sel = fwc_find_file(key, &sz);
    if (!sel || sz == 0) return -1;
    fwc_sel(sel);
    int n = 0;
    for (u32 i = 0; i < sz && n < cap - 1; i++) {
        u8 b = fwc_byte();
        if (b == 0 || b == '\n' || b == '\r') break;
        out[n++] = (char)b;
    }
    out[n] = 0;
    return 0;
}

static void fb_res_load(void)
{
    char s[24];
    if (fwc_read_str("opt/loongos.res", s, (int)sizeof s) != 0) return;
    u32 w, h;
    if (fb_res_parse(s, &w, &h) == 0) { g_res_w = w; g_res_h = h; g_res_cfg = 1; }
}

/* QEMU v2.4+ 起 fw_cfg 的 PIO/MMIO 单字节写被移除（fw_cfg_write() 是空函数），
   写 "etc/ramfb" 必须走 DMA：在 guest RAM 里放一份 FWCfgDmaAccess（control/length/
   address，全大端），再把描述符物理地址写进 fwcfg.dma 触发传输，QEMU 才会调用
   ramfb 的 write_cb 建立 display surface。 */
/* ⚠️ 启动期 fw_cfg DMA 缓冲：必须落在【内核镜像加载区内的真实 RAM】，即 .data。
 *
 * 二次勘误（2026-11-11，R 轮收尾，改用「真实画面」作判据重做 A/B）：
 *   上一版把缓冲钉到固定物理地址 0x4007E000（内核加载地址 0x40080000 之前的
 *   低 RAM，QEMU 用于 loader/DTB 暂存），结果 QEMU 的 fw_cfg DMA 没有真正建立
 *   ramfb display surface —— screendump 恒为 640x480 纯黑，全套图形回归
 *   （P2 桌面 / P2.1 校准 / P2.2 跟随 / P3 手感）画面差异全 0.000 而全红。
 *   串口那句「fwcfg ramfb 已配置 800x600」是 fwc_ramfb_setup() 返回后无条件打印
 *   的假象 —— 之前 7 组实验用「进桌面/不挂死」当成功判据，把「静默黑屏」误判
 *   成成功，才得出「固定地址可行」的错误结论并越走越远。
 *   A/B 铁证：v1.2.0 用 .data(0x400ae480)、P3 前用 .bss(0x400b8778) 都能
 *   screendump 出 800x600 彩色画面；0x4007E000 恒定 640x480 黑屏。
 *   结论：缓冲地址必须 >= 0x40080000（内核镜像内、QEMU 已映射的普通 RAM）。
 *
 * 用显式初始化 ={1} 落 .data：与 .bss 中段插入变量的地址漂移解耦（P3.2 事故），
 * 且不新增任何段/宏，未来「加代码导致 .data 平移是否仍出画面」由
 * test_framebuffer.py 的真实 screendump 判据在每次回归里守住 —— 用行为测试
 * 兜底，比脆弱的固定地址约定稳健得多。fwc_dma_write() 写满 28B/16B 全覆盖。
 * build.sh 守卫校验两符号在 .data 且地址 >= 0x40080000。 */
static u8 fwc_cfg_buf[28] __attribute__((aligned(8))) = {1};
static u8 fwc_dma_desc[16] __attribute__((aligned(8))) = {1};

static void fwc_dma_write(u16 sel, const u8 *cfg, u32 len)
{
    for (u32 i=0;i<len;i++) fwc_cfg_buf[i] = cfg[i];
    u32 control = ((u32)sel << 16) | 0x08u /* SELECT */ | 0x10u /* WRITE */;
    put_be32(fwc_dma_desc + 0, control);
    put_be32(fwc_dma_desc + 4, len);
    put_be64(fwc_dma_desc + 8, (u64)(unsigned long)fwc_cfg_buf);

    u64 desc = (u64)(unsigned long)fwc_dma_desc;
    u32 hi = (u32)(desc >> 32), lo = (u32)desc;
    /* dma region 是 DEVICE_BIG_ENDIAN：写两次 32 位，高半在 +0、低半在 +4（+4 触发传输）。
       设备按 BE 解释 guest 写入，因此 guest 必须写 bswap32(hi)/bswap32(lo)，
       设备收到的才是 hi/lo —— 这才是唯一正确的一次触发。
       第三十六轮修：原实现随后又用 hi/lo 直接写了第二遍，设备会把它解释成
       bswap32(hi)/bswap32(lo)，即拿 bswap32(真实地址) 当描述符地址再触发一次
       「垃圾 DMA」。历史上 fwc_dma_desc=0x400b08e0 时该地址 0xe0080b40 落在
       4GB 之上被 QEMU 判无效，侥幸无害；本轮 .data 平移使地址变为 0x400b1930，
       垃圾地址变成 0x30190b40，落进 32 位 PCI MMIO 窗口，QEMU 真的执行了这次
       随机 control/length/address 的 DMA，破坏内核 → 带 ramfb 的启动全部卡死在
       kernel_main 开头。改为只发正确的一次，不再赌「失败的会被标记 DMA error」。
       test_framebuffer.py 的真实 screendump 判据守住这条链路。 */
    *(volatile u32 *)(FWC_DMA + 0) = bswap32_(hi);
    *(volatile u32 *)(FWC_DMA + 4) = bswap32_(lo);
}

static struct bootinfo ramfb_bi;

/* 把指定分辨率写进 fw_cfg etc/ramfb（DMA 写满 28B 触发 QEMU ramfb write_cb）。
   启动期 fwc_ramfb_setup() 与运行时 fb_res_set() 共用。返回 0 成功，-1 无 ramfb/非法。 */
static int fwc_ramfb_program(u32 fw, u32 fh)
{
    u32 fstride = fw * 4u;
    if (!fw || !fh || (u64)fstride * fh > FB_MAX_BYTES) return -1;
    u8 name[64], hdr[8];
    fwc_sel(0x0019);                       /* FW_CFG_FILE_DIR */
    u8 c[4]; for (int i=0;i<4;i++) c[i]=fwc_byte();
    u32 n = be32_(c);
    if (n == 0 || n > 256) return -1;
    u16 sel = 0; u32 sz = 0;
    for (u32 e=0; e<n; e++) {
        for (int k=0;k<8;k++) hdr[k]=fwc_byte();
        for (int k=0;k<56;k++) { u8 ch = fwc_byte(); if (k < 63) name[k] = (char)ch; }
        name[56] = 0;
        if (fs_strcmp((char *)name, "etc/ramfb") == 0) { sel = be16_(hdr+4); sz = be32_(hdr); }
    }
    if (!sel || sz < 28) return -1;

    /* 构造 RAMFBCfg（全大端）：addr / fourcc('XR24'=DRM_FORMAT_XRGB8888) /
       flags(0) / width / height / stride(字节)。写满 28B 触发 QEMU write_cb。 */
    u8 cfg[28];
    u64 a = FB_PHYS;
    for (int i=0;i<8;i++) cfg[i] = (u8)(a >> (56 - 8*i));
    put_be32(cfg + 8,  0x34325258u);      /* 'XR24' */
    put_be32(cfg + 12, 0);                /* flags */
    put_be32(cfg + 16, fw);
    put_be32(cfg + 20, fh);
    put_be32(cfg + 24, fstride);
    fwc_dma_write(sel, cfg, 28);       /* DMA 触发 QEMU 的 ramfb write_cb */
    return 0;
}

/* 返回 0 = 已配置好 ramfb 并合成 bootinfo；-1 = 本机没有 ramfb，保持原状 */
static int fwc_ramfb_setup(void)
{
    u32 fw = g_res_w, fh = g_res_h, fstride = fw * 4u;
    if ((u64)fstride * fh > FB_MAX_BYTES) { fw = FB_W; fh = FB_H; fstride = FB_STRIDE; }
    if (fwc_ramfb_program(fw, fh) != 0) return -1;

    ramfb_bi.magic = BOOTINFO_MAGIC;
    ramfb_bi.width = fw; ramfb_bi.height = fh;
    ramfb_bi.stride = fstride / 4;        /* 内核 fb_stride 用像素数 */
    ramfb_bi.bpp = 32; ramfb_bi.pixfmt = 0;
    ramfb_bi.base = FB_PHYS; ramfb_bi.size = (u64)fstride * fh;
    ramfb_bi.img_addr = 0; ramfb_bi.img_size = 0;
    return 0;
}

/* 开机默认桌面选择：读 fw_cfg 项 opt/loongos.boot。
   值为 "classic" → 进原自研桌面(P系列)，其余/缺省 → 进 macOS 桌面。
   用途：用户正常启动默认进 macOS；回归判据靠 QEMU 传 classic 仍测原桌面，
   两者互不干扰，golden 零扰动。 */
static int fwc_boot_classic(void)
{
    u8 name[64], hdr[8];
    fwc_sel(0x0019);                       /* FW_CFG_FILE_DIR */
    u8 c[4]; for (int i=0;i<4;i++) c[i]=fwc_byte();
    u32 n = be32_(c);
    if (n == 0 || n > 256) return 0;
    u16 sel = 0; u32 sz = 0;
    for (u32 e=0; e<n; e++) {
        for (int k=0;k<8;k++) hdr[k]=fwc_byte();
        for (int k=0;k<56;k++) { u8 ch = fwc_byte(); if (k < 63) name[k] = (char)ch; }
        name[56] = 0;
        if (fs_strcmp((char *)name, "opt/loongos.boot") == 0) { sel = be16_(hdr+4); sz = be32_(hdr); }
    }
    if (!sel || sz == 0) return 0;         /* 缺省 → macOS */
    fwc_sel(sel);
    char v[16]; int i=0;
    for (; i<15 && i<(int)sz; i++) { u8 b=fwc_byte(); if(b==0||b=='\n'||b=='\r')break; v[i]=(char)b; }
    v[i]=0;
    return fs_strcmp(v, "classic") == 0;
}

/* 从 fw_cfg 读安装盘载荷（opt/loongos.payload = ISO 里的 esp.img）。
   只有 QEMU 传了该文件才有；正常硬盘启动没有它，install_media_present() 保持 false。
   读进 kmalloc 缓冲后把 bootinfo 的 img_addr/img_size 指向它，后续 install_core 原样写入磁盘。 */
#define INST_PAYLOAD_PHYS 0x47000000UL   /* 128MB RAM 机型也要放得下：0x47000000+16MB=0x48000000 */

static void uart_puts(const char *s);
static void uart_putdec(u32 v);

static void fwc_dma_read(u16 sel, void *dst, u32 len)
{
    u32 control = ((u32)sel << 16) | 0x08u /* SELECT */ | 0x02u /* READ */;
    put_be32(fwc_dma_desc + 0, control);
    put_be32(fwc_dma_desc + 4, len);
    put_be64(fwc_dma_desc + 8, (u64)(unsigned long)dst);
    u64 desc = (u64)(unsigned long)fwc_dma_desc;
    u32 hi = (u32)(desc >> 32), lo = (u32)desc;
    *(volatile u32 *)(FWC_DMA + 0) = bswap32_(hi);
    *(volatile u32 *)(FWC_DMA + 4) = bswap32_(lo);
}

static int fwc_payload_setup(void)
{
    if (!g_bi || g_bi->magic != BOOTINFO_MAGIC) return -1;
    if (g_bi->img_addr && g_bi->img_size) return 0;      /* UEFI stub 已经给了 */
    u8 name[64], hdr[8];
    fwc_sel(0x0019);
    u8 c[4]; for (int i=0;i<4;i++) c[i]=fwc_byte();
    u32 n = be32_(c);
    if (n == 0 || n > 256) return -1;
    u16 sel = 0; u32 sz = 0;
    for (u32 e=0; e<n; e++) {
        for (int k2=0;k2<8;k2++) hdr[k2]=fwc_byte();
        for (int k2=0;k2<56;k2++) { u8 ch = fwc_byte(); if (k2 < 63) name[k2] = (char)ch; }
        name[56] = 0;
        if (fs_strcmp((char *)name, "opt/loongos.payload") == 0) { sel = be16_(hdr+4); sz = be32_(hdr); }
    }
    if (!sel || sz < 512 || sz > 16u*1024*1024) return -1;
    /* 专用物理窗口：堆只有 8MB，放不下 8~12MB 的 ESP 载荷；这里用 0x47000000
       起 16MB（到 0x48000000 为止，正好是 128MB RAM 的上界；mmu 已把
       0x40400000 之后 1GB 映射成 Normal-WB，恒等映射）。
       ⚠️ 该窗口与堆候选 CAND2(0x46000000 + 8MB) 重叠后半段，所以
       kernel.c 启动路径里的堆选址必须按本地址预避让（见 mm_init 前的循环）。 */
    void *p = (void *)INST_PAYLOAD_PHYS;
    fwc_dma_read(sel, p, sz);
    /* 校验 FAT 引导扇区签名 0x55AA，防止把垃圾当安装载荷写进磁盘 */
    u8 *b = (u8 *)p;
    if (b[510] != 0x55 || b[511] != 0xAA) { uart_puts("[inst] payload 校验失败（无 55AA）\n"); return -3; }
    g_bi->img_addr = (u64)(unsigned long)p;
    g_bi->img_size = sz;
    uart_puts("[inst] 安装盘载荷就绪 "); uart_putdec(sz / 1024); uart_puts(" KB（fw_cfg opt/loongos.payload）\n");
    return 0;
}

static void fb_init(void)
{
    if (!g_bi || g_bi->magic != BOOTINFO_MAGIC) return;
    if (g_bi->bpp != 32 || !g_bi->base || !g_bi->width || !g_bi->height) return;
    u32 w = g_bi->width, h = g_bi->height;
    u32 stride = g_bi->stride ? g_bi->stride : w;
    /* 防御异常 bootinfo：跨度必须覆盖整行、宽高有上限，否则后面会按错误跨度越界写 */
    if (w > 16384u || h > 16384u || stride < w) return;
    fb_mem = (volatile u32 *)(u64)g_bi->base;
    fb_w = w;
    fb_h = h;
    fb_stride = stride;
    fb_x = FB_MX; fb_y = FB_MY;
    /* 批量写的前提：基址 8 字节对齐、行跨度偶数（每像素 4 字节 → 行首始终 8 字节对齐） */
    fb_u64_ok = (((u64)fb_mem & 7) == 0) && ((fb_stride & 1) == 0);
    /* 清屏：把 UEFI 留下的旧文字抹掉 */
    fb_clear_all();
}

/* 缺字空心框：16x16 4bpp（每字节两像素，高 4 位在左），与控制台 fb_draw_cp 的缺字画法一致。
   这样 gfx.c 查询缺字也得到 16px 宽字形，不会误当成 8px ASCII 空字形导致排版错位。 */
static const u8 cjk_missing_bmp[CJK_H * (CJK_W / 2)] = {
    0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xF0,0,0,0,0,0,0,0x0F,
    0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
};

/* ---- 桌面 P1：字库 / 控制台桥（供 gfx.c、desktop.c 调用） ----------------
 * gfx.c 要画中英混排，但 font_cjk.h 只能在内核里有**一份**。
 * 这里只返回位图指针、不拷贝。
 *   row_bytes：ASCII = 1（8 像素/行），CJK = 8（16 像素/行，每字节两像素）。
 *   bpp：ASCII = 1（VGA 点阵），CJK = 4（思源黑体 16 级灰度）。
 * gfx.c 的 glyph() 按 bpp 分支绘制。 */
int fb_query_glyph(u32 cp, const u8 **bmp, int *w, int *h, int *row_bytes, int *bpp)
{
    if (cp < 128) {
        unsigned char ch = (unsigned char)cp;
        if (ch < FONT_FIRST || ch >= FONT_FIRST + FONT_COUNT) ch = '?';
        *bmp = font8x16[ch - FONT_FIRST];
        *w = FONT_W; *h = FONT_H; *row_bytes = 1; *bpp = 1;
        return 0;
    }
    const cjk_glyph *g = cjk_find(cp);
    *bmp = g ? g->bmp : cjk_missing_bmp;     /* 缺字也返回 16x16 空框，保持双宽排版 */
    *w = CJK_W; *h = CJK_H; *row_bytes = CJK_W / 2; *bpp = CJK_BPP;
    return 0;
}

/* 桌面进/出时把帧缓冲恢复成文字控制台：清屏 + 光标归位 + 丢掉半个 UTF-8 状态 */
void fb_console_reset(void)
{
    if (!fb_mem) return;
    fb_x = FB_MX; fb_y = FB_MY;
    fb_u8need = 0; fb_u8cp = 0;
    fb_clear_all();
}

/* ---- 桌面 P2：鼠标指针状态 / 退出桌面组合键 --------------------------------
 * usb_kbd.c 解析出 HID 报告后调用下面两个 feed；desktop.c 每轮用 mouse_get()
 * 取一次快照（坐标 + 按键 + 滚轮增量），取完自动清 dirty。
 * 绝对平板的坐标是 0..32767（QEMU_INPUT_ABS_MAX），这里线性映射到屏幕。
 *
 * ⚠️ 坐标可以「谁最后报谁生效」，但**按钮不行**（2026-11-08 P2 实测踩到）：
 * 真机 VM 同时挂 usb-tablet（绝对）与 usb-mouse（相对）。QEMU 的
 * qemu_input_event_send_impl() 每个事件只发给一个 handler：ABS 只能给 tablet，
 * BTN 则给链表里第一个含 BTN mask 的（相对鼠标）。于是「按下」由相对鼠标报
 * btn=1，紧接着移动由 tablet 报 btn=0 —— 旧的 `G_mbtn = btn` 会把按下位冲掉，
 * 表现为点击有反应但拖拽永远不生效（drag 恒 -1）。
 * 修法：两个来源各存一份按钮位，合并取按位或；任一设备按住即视为按住，
 * 只有两者都松开才清零。down/up 由 QEMU 成对发给同一设备，不会卡住。 */
static volatile int G_mx, G_my, G_mwheel, G_mdirty;
static volatile int G_btn_abs, G_btn_rel;   /* 绝对/相对设备各自的按钮位 */
static volatile int G_mbtn;                  /* 合并结果 = abs | rel */
static volatile int G_exit_req;

/* ---- P3.2 按钮边沿事件队列（为「点击就是点击」）-----------------------------
 * 旧做法：desktop.c 每轮取一个合并状态快照，与上次比较得出 pressed/released。
 * 主循环过去被 wfi 卡在 10Hz，一批 HID 报告里若「按下→松开」都发生了，
 * 快照只会看到最终态，中间边沿被吞掉 —— 快速点击 / 短拖拽偶发失灵。
 * 现在把「合并按钮状态的每一次变化」压成离散事件，桌面逐个消费，
 * 状态快照只用于兜底。这就是 Windows / Linux 输入子系统的事件模型。
 * 坐标不进队列（滑动永远读最新值），只有「离散动作」才需要保序。
 */
#define MBTN_Q_SZ 32
static volatile int G_mbtn_q[MBTN_Q_SZ];
static volatile u32 G_mbtn_q_head, G_mbtn_q_tail;

static void mbtn_push(int state)
{
    u32 next = (G_mbtn_q_head + 1) % MBTN_Q_SZ;
    if (next == G_mbtn_q_tail) return;      /* 满：丢弃新事件，避免覆盖未消费的按下 */
    G_mbtn_q[G_mbtn_q_head] = state & 7;
    G_mbtn_q_head = next;
}

/* desktop.c 消费：返回 1 表示取到一次按钮状态变化 */
int mouse_pop_btn(int *state)
{
    if (G_mbtn_q_tail == G_mbtn_q_head) return 0;
    if (state) *state = G_mbtn_q[G_mbtn_q_tail];
    G_mbtn_q_tail = (G_mbtn_q_tail + 1) % MBTN_Q_SZ;
    return 1;
}

/* ---- 鼠标校准（2026-11-08 真机反馈：VNC 客户端送坐标带固定偏移）----------------
 * 现象：真机网页 VNC 里，桌面画出来的光标与用户看到的物理鼠标始终差固定一段像素。
 * 原因在客户端（画布留白 / 边框 / 缩放没扣），内核改不了 VNC，但可以补偿：
 *   G_moff_x/y 是从「内核收到的坐标」里减掉的常量偏移，由桌面校准向导或
 *   `mousecal <dx> <dy>` 设置，写进 /etc/mousecal，装盘后重启仍生效。
 * G_raw_ax/ay 保留最近一次平板原始坐标（0..32767），供排障时确认映射链。
 * G_abs_cnt / G_rel_cnt 统计两类指针报告次数，敲 mousecal 可看真机 VNC 到底
 * 走绝对平板还是相对鼠标（P2.2 排障用）。
 *
 * ⚠️ 2026-11-09 P2.2：这里曾有个「近期有绝对报告就忽略相对增量」的 2 秒窗口，
 * 导致真机走相对模式时鼠标根本滑不动、只有点击触发整屏重画才现形。实际 QEMU
 * 行为是绝对模式下相对鼠标只收 BTN（dx/dy 恒 0），不会覆盖平板坐标，因此
 * 不需要按时间猜来源，见 mouse_feed_rel()。 */

static volatile int G_moff_x, G_moff_y;
/* 仿射映射端点：把平板原始坐标 [x0,x1] 拉满到屏幕 [0,w-1]。
   默认 0/32767 即恒等；四点校准后填入实测端点，能同时吃掉
   「平移」和「缩放」两种客户端偏差（单点偏移只能修平移）。 */
static volatile int G_map_x0 = 0, G_map_x1 = 32767;
static volatile int G_map_y0 = 0, G_map_y1 = 32767;
static volatile int G_raw_ax, G_raw_ay;
static volatile u32 G_abs_cnt, G_rel_cnt;

static void mouse_clamp(int *x, int *y)
{
    int w = fb_w ? (int)fb_w : 800, h = fb_h ? (int)fb_h : 600;
    if (*x < 0) *x = 0;
    if (*y < 0) *y = 0;
    if (*x > w - 1) *x = w - 1;
    if (*y > h - 1) *y = h - 1;
}

void mouse_feed_rel(int dx, int dy, int btn, int wheel)
{
    /* P2.2：相对增量一律累加，不再用「近期有没有绝对报告」的时间窗口去猜。
       真机网页 VNC 走相对模式时，平板开机只报过一次，那个 2 秒窗口会把之后
       所有位移长期吞掉 —— 表现为「鼠标根本滑动不了，点一下才知道位置」。
       QEMU 绝对模式里相对鼠标只收到 BTN 事件、dx/dy 恒为 0，所以「纯按钮/
       滚轮报告」不动坐标即可，真正的位移一律累加，两者互不干扰。 */
    G_rel_cnt++;
    if (dx || dy) {
        int x = G_mx + dx, y = G_my + dy;
        mouse_clamp(&x, &y);
        G_mx = x; G_my = y;
        vgpu_cursor(x, y);      /* 位置一变就通报宿主，本地光标才跟得上 */
    }
    G_btn_rel = btn & 7;
    {   /* P3.2：按钮状态变化入队，桌面逐事件消费（不再靠快照猜边沿） */
        int merged = G_btn_abs | G_btn_rel;
        if (merged != G_mbtn) mbtn_push(merged);
        G_mbtn = merged;
    }
    G_mwheel += wheel;
    G_mdirty = 1;
}

void mouse_feed_abs(int ax, int ay, int btn, int wheel)
{
    int w = fb_w ? (int)fb_w : 800, h = fb_h ? (int)fb_h : 600;
    G_raw_ax = ax; G_raw_ay = ay;
    int mx0 = G_map_x0, mx1 = G_map_x1, my0 = G_map_y0, my1 = G_map_y1;
    if (mx1 - mx0 < 1000) { mx0 = 0; mx1 = 32767; }   /* 端点表坏掉就退回恒等 */
    if (my1 - my0 < 1000) { my0 = 0; my1 = 32767; }
    int x = (int)(((long)(ax - mx0) * (w - 1)) / (mx1 - mx0)) - G_moff_x;
    int y = (int)(((long)(ay - my0) * (h - 1)) / (my1 - my0)) - G_moff_y;
    mouse_clamp(&x, &y);
    G_mx = x; G_my = y;
    vgpu_cursor(x, y);          /* 把「guest 光标在这」通报给宿主（有 virtio-gpu 时） */
    G_abs_cnt++;
    G_btn_abs = btn & 7;
    {   /* P3.2：按钮状态变化入队，桌面逐事件消费（不再靠快照猜边沿） */
        int merged = G_btn_abs | G_btn_rel;
        if (merged != G_mbtn) mbtn_push(merged);
        G_mbtn = merged;
    }
    G_mwheel += wheel;
    G_mdirty = 1;
}

/* desktop.c 调用：返回 1 表示这一轮指针状态有变化 */
int mouse_get(int *x, int *y, int *btn, int *wheel)
{
    if (!G_mdirty) return 0;
    if (x) *x = G_mx;
    if (y) *y = G_my;
    if (btn) *btn = G_mbtn;
    if (wheel) *wheel = G_mwheel;
    G_mwheel = 0;
    G_mdirty = 0;
    return 1;
}

/* 桌面启动时把指针放到屏幕中央（无鼠标事件也有个可见光标）。
   注意：不清校准偏移 G_moff_*，那是要跨桌面会话保留的用户设置。 */
void mouse_reset(int x, int y)
{
    G_mx = x; G_my = y;
    G_btn_abs = 0; G_btn_rel = 0; G_mbtn = 0;
    G_mwheel = 0; G_mdirty = 0;
    G_mbtn_q_head = G_mbtn_q_tail = 0;    /* 进桌面时清掉残留边沿事件 */
}

/* ---- 鼠标校准：持久化到 /etc/mousecal（纯文本 "dx dy\n"） ------------------- */
#define MOUSECAL_PATH "/etc/mousecal"

static int parse_signed(const char **pp, int *out)
{
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') p++;
    if (*p < '0' || *p > '9') return -1;
    int v = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
    *out = neg ? -v : v;
    *pp = p;
    return 0;
}

static int app_signed(char *b, int pos, int v)
{
    if (v < 0) { b[pos++] = '-'; v = -v; }
    char t[12]; int n = 0;
    if (!v) t[n++] = '0';
    while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) b[pos++] = t[--n];
    return pos;
}

/* fs 就绪后调用一次。两种格式都认：
   "x0 x1 y0 y1"  -> 仿射端点（四点校准写的，能修缩放）
   "dx dy"        -> 老的平移补偿（单点校准/手动 mousecal 写的）
   文件不存在或内容非法就保持恒等映射。 */
void mouse_cal_load(void)
{
    int ino = fs_lookup(MOUSECAL_PATH);
    if (ino < 0) return;
    u8 b[64];
    int n = fs_readfile(ino, b, 63);
    if (n <= 0) return;
    b[n] = 0;
    const char *p = (const char *)b;
    int v[4], k = 0;
    while (k < 4 && parse_signed(&p, &v[k]) == 0) k++;
    if (k >= 4 && v[1] - v[0] > 1000 && v[3] - v[2] > 1000) {
        G_map_x0 = v[0]; G_map_x1 = v[1];
        G_map_y0 = v[2]; G_map_y1 = v[3];
        G_moff_x = 0; G_moff_y = 0;      /* 端点映射已含平移，不再叠加 */
    } else if (k >= 2) {
        G_moff_x = v[0]; G_moff_y = v[1];
    }
}

/* 平移补偿（老桌面单点校准 / mousecal dx dy 用），清掉端点映射避免叠加 */
void mouse_cal_set(int dx, int dy)
{
    G_moff_x = dx; G_moff_y = dy;
    G_map_x0 = 0; G_map_x1 = 32767;
    G_map_y0 = 0; G_map_y1 = 32767;
    char b[32];
    int n = app_signed(b, 0, dx);
    b[n++] = ' ';
    n = app_signed(b, n, dy);
    b[n++] = '\n';
    int ino = fs_lookup(MOUSECAL_PATH);
    if (ino < 0) ino = fs_createfile(MOUSECAL_PATH);
    if (ino >= 0) fs_setfile(ino, (const u8 *)b, (u32)n);
}

void mouse_cal_get(int *dx, int *dy)
{
    if (dx) *dx = G_moff_x;
    if (dy) *dy = G_moff_y;
}

/* 四点校准：把平板原始端点映射到屏幕端点，同时吃掉平移与缩放 */
void mouse_cal_set_map(int x0, int x1, int y0, int y1)
{
    int w = fb_w ? (int)fb_w : 800, h = fb_h ? (int)fb_h : 600;
    if (x1 - x0 < 1000) { x0 = 0; x1 = 32767; }
    if (y1 - y0 < 1000) { y0 = 0; y1 = 32767; }
    /* 端点顺序要单调，否则映射反向；再夹到平板量程内 */
    if (x0 > x1) { int t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { int t = y0; y0 = y1; y1 = t; }
    if (x0 < 0) x0 = 0;
    if (x0 > 32767) x0 = 32767;
    if (x1 < 0) x1 = 0;
    if (x1 > 32767) x1 = 32767;
    if (y0 < 0) y0 = 0;
    if (y0 > 32767) y0 = 32767;
    if (y1 < 0) y1 = 0;
    if (y1 > 32767) y1 = 32767;
    if (x1 - x0 < 1000) { x0 = 0; x1 = 32767; }
    if (y1 - y0 < 1000) { y0 = 0; y1 = 32767; }
    (void)w; (void)h;
    G_map_x0 = x0; G_map_x1 = x1;
    G_map_y0 = y0; G_map_y1 = y1;
    G_moff_x = 0; G_moff_y = 0;
    char b[64];
    int n = app_signed(b, 0, x0); b[n++] = ' ';
    n = app_signed(b, n, x1);    b[n++] = ' ';
    n = app_signed(b, n, y0);    b[n++] = ' ';
    n = app_signed(b, n, y1);    b[n++] = '\n';
    int ino = fs_lookup(MOUSECAL_PATH);
    if (ino < 0) ino = fs_createfile(MOUSECAL_PATH);
    if (ino >= 0) fs_setfile(ino, (const u8 *)b, (u32)n);
}

void mouse_cal_get_map(int *x0, int *x1, int *y0, int *y1)
{
    if (x0) *x0 = G_map_x0;
    if (x1) *x1 = G_map_x1;
    if (y0) *y0 = G_map_y0;
    if (y1) *y1 = G_map_y1;
}

/* 把一次「屏幕点 -> 平板原始坐标」样本喂进来。收到足够样本后由调用方
   决定何时落盘。返回样本数。 */
int mouse_cal_is_default(void)
{
    return G_map_x0 == 0 && G_map_x1 == 32767
        && G_map_y0 == 0 && G_map_y1 == 32767
        && G_moff_x == 0 && G_moff_y == 0;
}

void mouse_cal_reset(void)
{
    G_moff_x = G_moff_y = 0;
    G_map_x0 = 0; G_map_x1 = 32767;
    G_map_y0 = 0; G_map_y1 = 32767;
    int ino = fs_lookup(MOUSECAL_PATH);
    if (ino >= 0) mouse_cal_set(0, 0);
}

void mouse_raw(int *ax, int *ay)
{
    if (ax) *ax = G_raw_ax;
    if (ay) *ay = G_raw_ay;
}

/* Ctrl+Shift+F1：usb_kbd.c 在报告层识别后只置标志，不塞字符 ring */
void desktop_hotkey_exit(void) { G_exit_req = 1; }
int  desktop_exit_requested(void)
{
    int r = G_exit_req;
    G_exit_req = 0;
    return r;
}

/* ---------------- 串口输出（忙等轮询发，中断里也能安全用） ---------------- */
/* 【实验记录 2026-10-25】曾试着把 PL011 分频改成 921600（IBRD=1,FBRD=40）想加速文本输出，
   实测**无效**：QEMU 的 PL011 不按分频节流（首行 396→396、shell 469 vs 339ms 反而更慢，
   属于噪声）。39us/字节是 emulation 的固有速率 → 已撤回，避免真机终端波特率不匹配。
   若以后要提速，方向是「TX 环形缓冲 + TX 中断」，让屏幕出字不被串口等待阻塞。 */

/* 异常转储期间只走串口：fb_putc 滚屏会对 GOP 帧缓冲做大块 memcpy，
   在 KVM / 非 QEMU-virt 的显存布局下容易触发嵌套 data abort，
   表现为异常打印到 "ESR_EL1 =" 就重入、后面全空白并无限刷屏（2026-11-07 飞牛实测）。 */
static volatile int exc_uart_only = 0;

/* 2026-11-07 飞牛真机（aarch64 + KVM）诊断输出层：
   完全不依赖栈数组、.rodata 查表、GOP 帧缓冲、控制台锁与输出重定向，
   只做 PL011 轮询字节输出。异常现场与启动探针都走这里，
   保证即使 C 常规输出路径本身踩到坏地址，也能把 ESR/FAR/ELR 吐出来。 */
static volatile int exc_depth = 0;

static void raw_putc(char c)
{
    while (io_rd32(UART0_BASE + 0x18) & FR_TXFF) { }
    io_wr32(UART0_BASE + 0x00, (u32)c);
}
static void raw_str(const char *s)
{
    while (*s) {
        if (*s == '\n') raw_putc('\r');
        raw_putc(*s++);
    }
}
static void raw_hex(u64 v)
{
    raw_putc('0'); raw_putc('x');
    for (int i = 0; i < 16; i++) {
        int n = (int)((v >> (60 - 4 * i)) & 0xF);
        raw_putc((char)(n < 10 ? '0' + n : 'a' + n - 10));
    }
}

static void uart_putc(char c)
{
    /* 桌面 P2：图形终端历史。放在 redir_on 判断**之前**，这样重定向到文件的
       命令输出也能在图形终端里看到（相当于终端回显），不影响串口与落盘。 */
    gfxterm_putc(c);
    if (redir_on) {                  /* 阶段5④：重定向期间收进缓冲，不发串口 */
        if (redir_len < (int)sizeof(redir_buf) - 1)
            redir_buf[redir_len++] = c;
        else if (!redir_of)          /* 超限只标一次（文件里会有"已截断"提示） */
            redir_of = 1;
        return;
    }
    /* 阶段9：多核下所有输出走一把锁（Linux console_lock 简化版），
       只护住「写硬件」这一小段，别把重定向判断也圈进来 */
    extern volatile int console_lock;
    extern volatile int smp_locks_on;
    extern void spin_lock(volatile int *);
    extern void spin_unlock(volatile int *);
    if (smp_locks_on) spin_lock(&console_lock);   /* MMU 前是 Device 内存，不能用 ldaxr/stxr */
    while (io_rd32(UART0_BASE + 0x18) & FR_TXFF) { }
    io_wr32(UART0_BASE + 0x00, (u32)c);
    /* 异常转储期间、以及桌面接管屏幕期间，都不把串口日志镜像到帧缓冲：
       前者避免嵌套 data abort，后者避免文字滚屏把桌面画面冲掉。串口照常输出。 */
    if (!exc_uart_only && !gfx_screen_owned()) fb_putc(c);
    if (smp_locks_on) spin_unlock(&console_lock);
}
static void uart_puts(const char *s)
{
    while (*s) {
        if (*s == '\n')
            uart_putc('\r');
        uart_putc(*s++);
    }
}
/* 2026-11-07 真机修复：原实现在栈上构造 char buf[19] 再 uart_puts(buf)，
   飞牛 KVM 下这一步触发 data abort（[boot] bi= 之后立刻崩），
   异常处理器再调 uart_puthex 又崩 → 无限重入刷屏。
   改为纯逐字符输出：不用栈缓冲、不用 .rodata 查表、不用运行时除法。 */
static void uart_puthex(u64 v)
{
    uart_putc('0'); uart_putc('x');
    for (int i = 0; i < 16; i++) {
        int nib = (int)((v >> (60 - 4 * i)) & 0xF);
        uart_putc((char)(nib < 10 ? '0' + nib : 'a' + nib - 10));
    }
}
static void uart_puthex2(u8 v)
{
    int h = (int)(v >> 4), l = (int)(v & 15);
    uart_putc((char)(h < 10 ? '0' + h : 'a' + h - 10));
    uart_putc((char)(l < 10 ? '0' + l : 'a' + l - 10));
}
static void uart_putdec(u32 v)
{
    if (v == 0) { uart_putc('0'); return; }
    u32 p = 1000000000u;
    int started = 0;
    while (p) {
        int d = 0;
        while (v >= p) { v -= p; d++; }
        if (d || started) { uart_putc((char)('0' + d)); started = 1; }
        p /= 10;                 /* 常数除法：编译器用乘法逆元，不依赖 libgcc */
    }
}

/* 后台心跳专用输出：只写串口、不画 GOP 帧缓冲。
   真机（ramfb 图形控制台）上屏幕就是唯一可见通道，心跳画上去会一直刷屏、
   把 shell 挤出可视区；串口侧保留（自动化测试/调试靠它判断调度活着）。 */
static void hb_putc(char c)
{
    while (io_rd32(UART0_BASE + 0x18) & FR_TXFF) { }
    io_wr32(UART0_BASE + 0x00, (u32)c);
}
static void hb_puts(const char *s)
{
    while (*s) {
        if (*s == '\n')
            hb_putc('\r');
        hb_putc(*s++);
    }
}
static void hb_puthex(u64 v)
{
    char buf[19];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        int nib = (int)((v >> (60 - 4 * i)) & 0xF);
        buf[2 + i] = (char)(nib < 10 ? '0' + nib : 'a' + nib - 10);
    }
    buf[18] = 0;
    hb_puts(buf);
}

/* ---------------- 接收环形缓冲（中断塞字节，主循环取） ---------------- */
/* 第三十七轮：64 → 256。原容量连一行标准 76 字符的 base64 折行都装不下，
   终端一次性粘贴时 ring_push 会「满则丢弃」，把行中间的字符甚至行结束符 '\r'
   一起丢掉 —— 表现为多行被拼成一行、内容静默损坏。256 可容 3 行折行 + 余量。
   仍有溢出可能，故配套 ring_dropped：b64in 检测到丢字符就拒绝写文件。 */
/* 第四十八轮：1KB → 8KB。b64in 改成流式写盘后，每攒满 4KB 会做一次块写
   （磁盘模式下是 virtio 往返），这段时间不取环；1KB 环在一次性粘贴大 base64
   时几乎必然被 ISR 灌满并丢字符，触发「明确放弃」。8KB 给写盘留出足够窗口，
   ring_dropped 这道安全网仍然保留（真溢出依旧拒绝写半截文件）。
   代价：ring + ring_src 两个数组共 +14KB BSS，余量 44KB → 30KB，仍充裕。 */
#define RING_SZ 8192
static volatile u32  ring_dropped;      /* 输入溢出丢弃累计（b64in 每次进入清零） */
static volatile char ring[RING_SZ];
/* 来源标记（桌面 P1）：0 = UART 串口控制台，1 = USB 键盘。
   UART 中断和 usb_kbd_poll() 都往同一个 ring 塞字节（见 kbd_feed 注释），
   桌面循环据此只消费键盘字符；一旦队首是串口字符就退出桌面且**不消费**它，
   把字符完整留给 shell_loop()。这样「开机默认进桌面」不会吞掉自动化回归
   脚本从串口喂进来的任何一条命令，全套测试脚本无需改动。 */
static volatile u8  ring_src[RING_SZ];
static volatile u32 ring_head = 0, ring_tail = 0;

static void ring_push(char c, u8 src)
{
    u32 next = (ring_head + 1) % RING_SZ;
    if (next == ring_tail) {
        ring_dropped++;               /* 记下来，让交互命令能拒绝「半截输入」 */
        return;
    }
    ring[ring_head] = c;
    ring_src[ring_head] = src;
    ring_head = next;
}
static int ring_pop(char *out)
{
    if (ring_tail == ring_head)
        return 0;
    *out = ring[ring_tail];
    ring_tail = (ring_tail + 1) % RING_SZ;
    return 1;
}

/* ---- 桌面 P1：输入分流桥（供 desktop.c 调用） ----
   peek 只看不取：队首是串口字符时桌面立即让位，字符原样留给 shell。 */
int desktop_ring_peek_uart(void)
{
    return (ring_tail != ring_head) && (ring_src[ring_tail] == 0);
}
int desktop_ring_pop_kbd(char *out)
{
    if (ring_tail == ring_head || ring_src[ring_tail] != 1) return 0;
    *out = ring[ring_tail];
    ring_tail = (ring_tail + 1) % RING_SZ;
    return 1;
}

/* 只读前瞻第 idx 个尚未消费的键盘字节（0 = 队首）。地址栏用它区分
   「单独 Esc」和「Esc [ A/B/C/D 方向键」：方向键三字节由同一次 USB
   报告一次灌入，所以在弹出 Esc 时后两字节已经在队列里。 */
int desktop_kbd_peek(int idx, char *out)
{
    u32 pos = ring_tail;
    while (pos != ring_head) {
        if (ring_src[pos] == 1) {
            if (idx == 0) {
                if (out) *out = ring[pos];
                return 1;
            }
            idx--;
        }
        pos = (pos + 1) % RING_SZ;
    }
    return 0;
}

/* ---- 统一键盘事件解析（两套桌面/终端/办公共用的语义层） ----
 * ring 里仍是与串口 shell 兼容的字节流；这里把 ESC [ ... 序列解析成
 * 左/右/Home/End/Delete 等事件，未知序列整段吞掉，避免把 "[D" 当字符。
 * 控制字符（1..26）仍作为 KEV_CHAR 原样交给上层（Ctrl+C/A/E…）。 */
int kbd_ev_next(struct kbd_ev *ev)
{
    if (!ev) return 0;
    for (;;) {
        char c;
        if (!desktop_ring_pop_kbd(&c)) return 0;
        unsigned char uc = (unsigned char)c;
        if (uc == 27) {
            char p0 = 0;
            if (!desktop_kbd_peek(0, &p0)) {       /* 单独 Esc */
                ev->code = KEV_ESC; ev->mods = 0; ev->ch = 0;
                return 1;
            }
            if (p0 == '[') {
                char drop;
                desktop_ring_pop_kbd(&drop);       /* '[' */
                char params[16]; int pn = 0;
                int done = 0;
                while (!done) {
                    char p;
                    if (!desktop_kbd_peek(0, &p)) break;   /* 序列不完整：丢弃 */
                    unsigned char up = (unsigned char)p;
                    if (up >= 0x40 && up <= 0x7e) {
                        desktop_ring_pop_kbd(&drop);
                        int p1 = 0, p2 = 0, seg = 0, bad = 0;
                        for (int i = 0; i < pn; i++) {
                            char x = params[i];
                            if (x >= '0' && x <= '9') {
                                if (seg == 0) p1 = p1 * 10 + (x - '0');
                                else if (seg == 1) p2 = p2 * 10 + (x - '0');
                            } else if (x == ';') seg++;
                            else { bad = 1; break; }
                        }
                        if (bad) break;            /* 私有序列：整段吞掉 */
                        int mods = 0;
                        int mp = (seg >= 1) ? p2 : 0;
                        if (mp >= 2) {
                            int mb = mp - 1;
                            if (mb & 1) mods |= KEV_MOD_SHIFT;
                            if (mb & 2) mods |= KEV_MOD_ALT;
                            if (mb & 4) mods |= KEV_MOD_CTRL;
                        }
                        ev->code = 0; ev->mods = mods; ev->ch = 0;
                        switch (up) {
                        case 'A': ev->code = KEV_UP; break;
                        case 'B': ev->code = KEV_DOWN; break;
                        case 'C': ev->code = KEV_RIGHT; break;
                        case 'D': ev->code = KEV_LEFT; break;
                        case 'H': ev->code = KEV_HOME; break;
                        case 'F': ev->code = KEV_END; break;
                        case 'Z': ev->code = KEV_TAB; ev->mods |= KEV_MOD_SHIFT; break;
                        case '~':
                            switch (p1) {
                            case 1: case 7: ev->code = KEV_HOME; break;
                            case 2: ev->code = KEV_INSERT; break;
                            case 3: ev->code = KEV_DELETE; break;
                            case 4: case 8: ev->code = KEV_END; break;
                            case 5: ev->code = KEV_PGUP; break;
                            case 6: ev->code = KEV_PGDN; break;
                            default: break;
                            }
                            break;
                        default: break;
                        }
                        if (ev->code) return 1;
                        done = 1;              /* 未知 CSI：吞掉后取下一个事件 */
                        break;
                    }
                    if (up >= 0x20 && up <= 0x3f) {
                        if (pn < (int)sizeof(params) - 1) params[pn++] = p;
                        desktop_ring_pop_kbd(&drop);
                        continue;
                    }
                    desktop_ring_pop_kbd(&drop);  /* 非法字节：吞掉 */
                    done = 1;
                    break;
                }
                continue;
            }
            if (p0 == 'O') {                   /* SS3：F1..F4 等，暂吞掉 */
                char drop, f;
                desktop_ring_pop_kbd(&drop);
                if (desktop_kbd_peek(0, &f)) desktop_ring_pop_kbd(&drop);
                continue;
            }
            ev->code = KEV_ESC; ev->mods = 0; ev->ch = 0;
            return 1;
        }
        ev->mods = 0;
        if (uc == '\n' || uc == '\r') { ev->code = KEV_ENTER; ev->ch = 0; return 1; }
        if (uc == 8 || uc == 127) { ev->code = KEV_BACKSPACE; ev->ch = 0; return 1; }
        if (uc == '\t') { ev->code = KEV_TAB; ev->ch = 0; return 1; }
        ev->code = KEV_CHAR; ev->ch = uc;
        return 1;
    }
}

/* ---- 阶段6①：给 usb_kbd.c 的几个导出 ----
   kbd_feed 是「两个生产者」版本：UART 中断和键盘轮询都会往同一个 ring 塞字节，
   所以塞之前必须关 IRQ（UART 中断可能在轮询线程塞到一半时插进来，把 head/tail 冲掉）。 */
void kbd_feed(char c)
{
    u64 daif;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    __asm__ volatile("msr daifset, #2");      /* 关 IRQ */
    ring_push(c, 1);                          /* 1 = USB 键盘 */
    __asm__ volatile("msr daif, %0" :: "r"(daif));
}
void kputs(const char *s)  { uart_puts(s); }
void kputhex(u64 v)        { uart_puthex(v); }
void kputdec(u32 v)        { uart_putdec(v); }
void kputc(char c)         { uart_putc(c); }

/* ---------------- GIC + 串口中断 初始化 ---------------- */
/* 唤醒当前 CPU 的 GICv3 redistributor。GICR_WAKER.ProcessorSleep 必须清零，
   并在 ChildrenAsleep 清零后才允许写 GICR_CTLR/SGI 帧；原实现直接写
   GICR_IGROUPR0，未唤醒时可能吃 data abort（FAR=0x080b0080）。 */
static int gicr_wake_self(void)
{
    if (gic_ver != 3) return 0;
    volatile u32 *ctlr  = (volatile u32 *)(gicr_self_base + 0x000);
    volatile u32 *waker = (volatile u32 *)(gicr_self_base + 0x014);
    u32 w;
    /* RWP（bit31）必须清零；超时则不要继续写 SGI 帧 */
    for (int i = 0; i < 1000000 && (*ctlr & (1u << 31)); i++) { }
    if (*ctlr & (1u << 31)) return -1;
    w = *waker;
    w &= ~(1u << 1);                 /* ProcessorSleep=0 */
    *waker = w;
    for (int i = 0; i < 1000000 && (*waker & (1u << 2)); i++) { }
    if (*waker & (1u << 2)) return -1;
    gicr_ready = 1;
    return 0;
}

static void gic_init(void)
{
    /* 当前 CPU 的 redistributor 基址（MPIDR aff0；QEMU virt 连续 stride 0x20000） */
    { u64 m; __asm__ volatile("mrs %0, mpidr_el1" : "=r"(m));
      gicr_self_base = GICR_BASE + (u64)(m & 0xff) * GICR_STRIDE; }
    /* 先读 GICv2 偏移（0xFE8）：GICv2 上直接给出 0x2；GICv3 上该偏移读出 0。
       只有 v2 偏移没命中才去读 GICv3 专属的 0xFFE8 —— GICv2 上那个地址
       并没有实现，会触发数据中止（旧版靠自愈兜住，每次开机刷一屏异常转储）。*/
    u32 arch_lo = (GICD_PIDR2_V2 >> 4) & 0xF;        /* 0x2=GICv2 */
    u32 arch_hi = 0;
    if (arch_lo != 2)
        arch_hi = (GICD_PIDR2_V3 >> 4) & 0xF;        /* 0x3=GICv3 */
    gic_ver = (arch_hi == 3 || arch_lo == 3) ? 3 : 2;
    smp_set_gic_ver((int)gic_ver);      /* 告诉 smp.c：从核也按这个版本初始化 */

    if (gic_ver == 3) {
        /* 先唤醒当前 CPU 的 redistributor；失败则只保留串口轮询，不再碰 SGI 帧 */
        if (gicr_wake_self() != 0) {
            gicr_ready = 0;
            uart_puts("[gic ] GICv3 redistributor 未就绪，timer PPI 跳过\n");
        }
        /* 等本 CPU 的 redistributor 就绪（GICR_CTLR.RWP=bit31） */
        for (volatile int i = 0; i < 1000000 && (GICR_CTLR & (1u << 31)); i++) { }

        GICD_CTLR = 0;                               /* 先关分发 */
        GICD_CTLR = (1u << 4) | (1u << 1);           /* ARE_NS + EnableGrp1NS */

        /* SPI 33（串口）→ Group1 + 优先级 + 使能 */
        GICD_IGROUPR(UART0_IRQ) |= (1u << (UART0_IRQ % 32));
        GICD_IPRIORITYR(UART0_IRQ) = 0x80;
        GICD_ISENABLER(UART0_IRQ) = (1u << (UART0_IRQ % 32));

        /* ⚠️ 多核关键：把串口 SPI(33) 的路由固定到 CPU0（Aff0=0, IRM=0）。
           否则 GICv3 1-of-N 会把串口中断分发给任一在线核；从核没接主核的
           handle_irq 读取 FIFO 的逻辑，主核 shell 就收不到输入（whoami/ls
           全哑）。阶段9 多核实测踩过。 */
        { volatile u64 *irouter =
              (volatile u64 *)(GICD_BASE + 0x6000UL + 8UL * (u64)UART0_IRQ);
          *irouter = 0; }

        /* CPU 接口走系统寄存器 */
        { u64 sre = 1; __asm__ volatile("msr ICC_SRE_EL1, %0" :: "r"(sre)); }
        __asm__ volatile("isb");
        { u64 pmr = 0xF0; __asm__ volatile("msr ICC_PMR_EL1, %0" :: "r"(pmr)); }
        { u64 g1 = 1;   __asm__ volatile("msr ICC_IGRPEN1_EL1, %0" :: "r"(g1)); }
        __asm__ volatile("isb");
    } else {
        GICD_CTLR = 0;                               /* 先关中断分发 */
        GICD_IPRIORITYR(UART0_IRQ) = 0x80;           /* 串口中断优先级 */
        GICD_ISENABLER(UART0_IRQ) = (1u << (UART0_IRQ % 32));  /* 使能这一路 */

        /* ⚠️ 多核关键：GICv2 用 ITARGETSR 把串口 SPI(33) 钉到 CPU0。
           字节寄存器，每 INTID 一个字节，值 = 目标 CPU 位图（0x01=CPU0）。 */
        { volatile u8 *itarget =
              (volatile u8 *)(GICD_BASE + 0x800UL + (u64)UART0_IRQ);
          *itarget = 0x01; }

        GICD_CTLR = 1;                               /* 开中断分发 */
        GICC_PMR = 0xFF;                             /* 接受所有优先级 */
        GICC_CTLR = 1;                               /* 开 CPU 接口 */
    }

    io_wr32(UART0_BASE + 0x38, IMSC_RXIM);          /* 只开 RX 掩码（赋值，勿 |=） */
    __asm__ volatile("msr daifclr, #2");             /* 开 CPU 中断（IRQ） */
    arm_isb();                                       /* DAIF 变更需上下文同步 */
}

/* ================= 阶段2：MMU ================= */

/* 页表描述符位 */
#define PTE_VALID      (1UL << 0)
#define PTE_TABLE      (1UL << 1)   /* 11=表/页描述符，01=块描述符（L1/L2） */
#define PTE_SH_INNER   (3UL << 8)
#define PTE_AF         (1UL << 10)  /* Access Flag：忘了置 1 必吃 fault！ */
/* AP[2:1]=bits[7:6]：00=EL1RW/EL0无权  01=EL1RW/EL0RW  10=EL1RO/EL0无权  11=EL1RO/EL0RO */
#define PTE_AP_KRW     (0UL << 6)
#define PTE_AP_KRW_URW (1UL << 6)
#define PTE_AP_KRO     (2UL << 6)
#define PTE_AP_KRO_URO (3UL << 6)
#define PTE_PXN        (1UL << 53)  /* EL1 不可执行 */
#define PTE_UXN        (1UL << 54)  /* EL0 不可执行 */
#define PTE_ATTR_NORM  (0UL << 2)   /* MAIR Attr0：Normal WB RA WA */
#define PTE_ATTR_DEV   (1UL << 2)   /* MAIR Attr1：Device-nGnRE */
#define PTE_ATTR_NC    (2UL << 2)   /* MAIR Attr2：Normal Non-Cacheable（帧缓冲用） */
#define PTE_ADDR_MASK  (~0xFFFUL)   /* 页表项物理地址掩码（低 12 位是 flags） */

#define SZ_4K   0x1000UL
#define SZ_2M   0x200000UL

/* 公共属性位（⚠️ 每种 prot 都必须含 VALID|TABLE|AF|SH，缺一位就是 L3 translation fault） */
#define PROT_DEV    (PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER | PTE_AP_KRW | PTE_PXN | PTE_UXN | PTE_ATTR_DEV)
#define PROT_RAM    (PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER | PTE_AP_KRW | PTE_PXN | PTE_UXN | PTE_ATTR_NORM)
#define PROT_TEXT   (PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER | PTE_AP_KRO | PTE_UXN | PTE_ATTR_NORM)
#define PROT_EL0TX  (PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER | PTE_AP_KRO_URO | PTE_PXN | PTE_ATTR_NORM)
#define PROT_RODATA (PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER | PTE_AP_KRO | PTE_PXN | PTE_UXN | PTE_ATTR_NORM)
/* 帧缓冲：Normal-**Cacheable**(WB) + EL1 读写。
   ⚠️ 三种属性实测对比（800x600，bench 命令，KVM + ramfb）：
     Device-nGnRE : 清屏 115ms / 滚一行 200ms（每个像素都强序）
     Normal-NC    : 清屏 447us / 滚一行 **70ms** ← 写快读慢，NC 读也是逐个怼 DRAM
     Normal-WB    : 这才是对的（见下方实测）
   为什么 WB 不需要 cache 维护：QEMU/KVM 里 guest 的 cacheable 内存就是宿主的 cacheable 内存，
   ramfb 显示端读的是同一份物理内存、同一个 cache 域 → 天然一致。
   （真机上若有真实扫描输出设备，才需要 dc civac；本项目只有 QEMU 虚拟显示。）
   另外 nc 属性宏 PTE_ATTR_NC / MAIR Attr2 保留，给以后真机可能需要的显存映射用。 */
#define PROT_FB_BLK (PTE_VALID | PTE_AF | PTE_SH_INNER | PTE_AP_KRW | PTE_PXN | PTE_UXN | PTE_ATTR_NORM)
/* ⚠️ L1/L2 的块（block）描述符绝不能带 PTE_TABLE（bit1=1 会被当成"指向下一级表的表描述符"！）
   块 = VALID(bit0=1, bit1=0) + 属性 */
#define PROT_DEV_BLK  (PROT_DEV  & ~PTE_TABLE)
#define PROT_RAM_BLK  (PROT_RAM  & ~PTE_TABLE)

/* —— 阶段5②：用户程序区（0x40218000-0x403FFFFF，恒等映射） ——
   历史：起点几次上移都是因为 .bss 变胖（字库/网络栈），见 docs/检查与修复记录.md。
   2026-11-08：NVMe 驱动需要 6 个 4KB 页对齐的队列/DMA 页（共 24KB 连续对齐区），
   而 0x40200000 处只剩 4080B 余量，放不下 → USER_BASE 上移 64KB 到 0x40210000，
   给内核 .bss 让出 0x40200000-0x4020FFFF；用户区仍有约 1.94MB，ELF 与 fork 都够用。
   ⚠️ 副作用：内核 .bss 会跨过 0x40200000 这个 2MB 块边界，因此 fill_pt 改为
   「按地址属于哪个 2MB 块」选 l3_kern / l3_user，不再按 USER_BASE 判断（见下）。
   2026-11-11：desktop.c 新增 GUI 应用生态（App 注册表 + 11 个 App + 多窗口状态），
   .bss 又涨约 4KB，把内核上界 __nvmedma_end 顶到 0x40211000、越过旧 USER_BASE，
   构建期 BSS 预算守卫越界 FAIL → USER_BASE 再上移 0x40210000→0x40218000（留 28KB 余量）。
   2026-11-14：阶段10 多网卡抽象层引入 48KB 共享 DMA 池（nic.c 的 g_nic_pool，仅活动网卡占用，
   但池本身常驻 .bss），加上 G_nics[] 等状态，把内核上界顶过 0x40218000 →
   USER_BASE 再上移 0x40218000→0x40230000（留约 40KB 余量；池 + 元数据约 49KB）。
   代码段=EL0 可执行可读（PXN，EL1 不执行用户代码）；data/栈=EL0 可读写（UXN） */
/* 第五十四轮（扩容指引「方案 2」轻量版）：新增 mm/rtc/date/sysctl 等约 16KB
   .text/.rodata 把 __nvmedma_end 顶到旧 USER_BASE=0x40230000，余量归零、守卫拦截。
   上移 32KB 到 0x40238000，恢复 32KB「充裕」档余量。连锁面已逐项核对：
     - -Ttext=0x40240000 仍落在 [USER_BASE, USER_END) 内（间隙 64KB→32KB），
       用户程序 ELF 链接地址 / USER_END / UARGS_ADDR / EL0 栈 / 内嵌 ELF blob 全不动；
     - fill_pt(USER_BASE, USER_END, ...) 与 cmd_run 的 vaddr 校验都用宏自动跟随；
     - l3_user 管 0x40200000-0x403FFFFF，USER_BASE 仍在其中，页索引不回绕；
     - golden_behavior.txt 的 mmu/tasks 地址输出全部被规范化成 0xADDR，逐字不受影响。 */
/* 第五十八轮 C（LOONG 包管理器）：cmd_loong/HTTP 客户端约 12KB .text/.rodata +
   2KB 接收缓冲把 __nvmedma_end 顶到 0x4023a000，越过旧 USER_BASE=0x40238000。
   上移 16KB 到 0x4023c000，恢复 8KB「充裕」档余量。连锁面同样逐项核对：
     - -Ttext=0x40240000 仍落在 [0x4023c000, 0x40400000) 内（间隙 32KB→16KB）；
     - USER_END/UARGS_ADDR/EL0 栈/内嵌 ELF blob 全不动；
     - fill_pt 与 cmd_run vaddr 校验用宏自动跟随；golden 地址规范化逐字不变。 */
/* 第六十轮 V：照片/音乐/邮件内容 + 交互状态把 __nvmedma_end 顶到 0x40243000，
   余量只剩 4KB；60.0-W 换思源黑体 4bpp 字库（+97KB .rodata）必须再让位。
   上移 128KB 到 0x40264000，-Ttext 同步 0x40248000→0x40268000。
   连锁面（每次上移都核对，这次同样）：
     - 用户程序 ELF 链接地址、USER_END/UARGS_ADDR/EL0 栈 / 内嵌 ELF blob 全不动；
     - fill_pt(USER_BASE, USER_END, ...) 与 cmd_run 的 vaddr 校验都用宏自动跟随；
     - l3_user 管 0x40200000-0x403FFFFF，USER_BASE 0x40300000 仍在其中，页索引不回绕；
     - golden_behavior.txt 的 mmu/tasks 地址输出全部规范化成 0xADDR，逐字不受影响。 */
#define USER_BASE 0x40300000UL       /* 用户区 0x40300000-0x403FFFFF，独立 L3（l3_user）。
                                        内核 .bss 可延伸到 0x40200000 起的那几页（PROT_RAM，EL1 专用），
                                        用户区权限只从 USER_BASE 起覆盖，互不干扰。 */
#define USER_END  0x40400000UL
#define EL0_STACK_RESERVE 4096UL  /* 用户段不得进入的顶部保留区：EL0 栈从 USER_END 向下用这么多 */
/* 参数区：栈保留区下面一块，内核装载时写好 argc/argv/字符串，用户程序按固定 VA 读 */
#define UARGS_ADDR (USER_END - EL0_STACK_RESERVE - 512UL)
#define UARGS_MAX  8
#define PROT_USEREX (PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER | PTE_AP_KRO_URO | PTE_PXN | PTE_ATTR_NORM)
#define PROT_USERRW (PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER | PTE_AP_KRW_URW | PTE_PXN | PTE_UXN | PTE_ATTR_NORM)

/* 链接脚本给的节区边界（linker.ld） */

/* 页表（4KB 对齐，放在 .bss 里，随内核一起被映射为 RW） */
__attribute__((aligned(4096), section(".bss.align4k"))) static u64 l0_table[512];  /* 阶段6①：48 位 VA 的 L0（只有 [0] 有用） */
__attribute__((aligned(4096), section(".bss.align4k"))) static u64 l1_table[512];  /* 管 512×1GB */
__attribute__((aligned(4096), section(".bss.align4k"))) static u64 l2_dev[512];    /* 第0个GB：设备 */
__attribute__((aligned(4096), section(".bss.align4k"))) static u64 l2_ram[512];    /* 第1个GB：RAM 0x40000000+ */
__attribute__((aligned(4096), section(".bss.align4k"))) static u64 l3_kern[512];   /* 内核所在 2MB：细分成 4KB 页 */
__attribute__((aligned(4096), section(".bss.align4k"))) static u64 l3_user[512];   /* 第二个 2MB 块(0x40200000-0x403FFFFF)的 L3：低 16 页给内核 .bss/栈(PROT_RAM)，
                                                            其余给用户区(0x40218000 起，PROT_USERRW)。整表复制即换地址空间 */
__attribute__((aligned(4096), section(".bss.align4k"))) static u64 l2_pcie_hi[512];/* 第257个GB：PCIe ECAM(0x4010000000) */
__attribute__((aligned(4096), section(".bss.align4k"))) static u64 l1_hi[512];     /* 阶段6②：64 位 MMIO 窗口（L0[1] → 0x8000000000 起 256GB） */

/* EL0 演示页：独占一页（数组 4KB 对齐 + 4KB 大小），页表单独标 EL0 可读写 */
__attribute__((aligned(4096), section(".bss.align4k"))) static volatile u8 el0_page[4096];
/* EL0 演示专用栈（2026-10-28 修：原来拿 el0_page 顶部当栈——数据页和栈挤在同一页，
   演示代码多写几个变量就会互踩；现在各占一页，映射见 mmu_init） */
__attribute__((aligned(4096), section(".bss.align4k"))) static u8 el0_stack[4096];

/* 把 [start,end) 的 4KB 页填进 L3（VA=PA 恒等）
   ⚠️ 起止必须各自对齐到页：__data_start 之类是 0x...4c0 这种值，
   直接 `a | prot` 会把 PA 低 12 位拼进描述符 → AP 位被污染成只读 → MMU 一开全线写故障 */
/* 按「物理落在哪个 2MB 块」选 L3 表（与 USER_BASE 无关！）：
     l2_ram[0] -> l3_kern  管 0x40000000-0x401FFFFF
     l2_ram[1] -> l3_user  管 0x40200000-0x403FFFFF
   ⚠️ 2026-11-08：为给 NVMe 队列腾 4KB 对齐空间，内核 .bss 已跨过 0x40200000 延伸进
   第二个 2MB 块（低 16 页）。那段是内核镜像，由 fill_pt(__data_start,__bss_end,PROT_RAM)
   映射成 EL1 专用；用户区权限另由 fill_pt(USER_BASE,USER_END,PROT_USERRW) 只覆盖
   0x40218000 起，两者页索引不重叠。若仍按 USER_BASE 分界，0x40200000 那段会被错写进
   l3_kern（索引回绕覆盖 0x40000xxx 的映射）→ 开机即 data abort。 */
static void fill_pt(u64 start, u64 end, u64 prot)
{
    start &= ~(SZ_4K - 1);
    end = (end + SZ_4K - 1) & ~(SZ_4K - 1);
    for (u64 a = start; a < end; a += SZ_4K) {
        if (a >= 0x40200000UL && a < 0x40400000UL)
            l3_user[(a & (SZ_2M - 1)) >> 12] = a | prot;
        else
            l3_kern[(a & (SZ_2M - 1)) >> 12] = a | prot;
    }
}

static void mmu_init(void)
{
    /* --- L0：48 位 VA 的入口（T0SZ=16）；所有映射都落在 L0[0] 下 --- */
    l0_table[0] = (u64)l1_table | PTE_VALID | PTE_TABLE;

    /* --- L1：第0个GB → 设备表；第1个GB → RAM 表 --- */
    l1_table[0] = (u64)l2_dev | PTE_VALID | PTE_TABLE;
    l1_table[1] = (u64)l2_ram | PTE_VALID | PTE_TABLE;

    /* --- L2 设备：GIC(0x08000000) 一块、UART(0x09000000) 一块；空隙不映射 --- */
    l2_dev[64] = 0x08000000UL | PROT_DEV_BLK;   /* 64×2MB = 0x08000000：GICD+GICC */
    l2_dev[72] = 0x09000000UL | PROT_DEV_BLK;   /* 72×2MB = 0x09000000：PL011 */
    l2_dev[80] = 0x0A000000UL | PROT_DEV_BLK;   /* 80×2MB = 0x0A000000：virtio-mmio（手机端输入设备） */

    /* --- 阶段6①：PCIe 窗口（QEMU virt）
           0x10000000-0x3effffff = 32 位 MMIO 窗口（xHCI 寄存器 BAR 在这里）
           0x4010000000-0x401fffffff = ECAM（256MB，256 条 bus）
           全部按 Device 属性映射；这一段 l2_dev 原本是空的，不会跟 GIC/UART 打架 --- */
    for (u64 a = 0x10000000UL; a < 0x3F000000UL; a += SZ_2M)
        l2_dev[(a >> 21) & 0x1FF] = a | PROT_DEV_BLK;

    /* --- 阶段6②：64 位 MMIO 窗口（UEFI 会把 64 位 BAR 放到 0x8000000000 以上） --- */
    l0_table[1] = (u64)l1_hi | PTE_VALID | PTE_TABLE;
    for (u32 i = 0; i < 512; i++)
        l1_hi[i] = (0x8000000000UL + (u64)i * 0x40000000UL) | PROT_DEV_BLK;

    /* --- 阶段6③：把 4GB~256GB 的巨型窗口也按 Device 映射 ---
       UEFI 固件会把 64 位 BAR（virtio 的 modern 配置区常见）放到 4GB 以上；
       只映射 0~1GB 时，驱动读到的特征是垃圾值（表现为"设备不支持 VIRTIO 1.0"）。
       L1 索引 2..255 = 0x80000000..0x3FFFFFFF 区间的 1GB 块；索引 0 是设备、1 是 RAM、
       256 是 ECAM，都不动。 */
    for (int i = 2; i < 256; i++)
        l1_table[i] = ((u64)i * 0x40000000ULL) | PROT_DEV_BLK;

    /* ECAM 在 0x4010000000：L1 索引 256 管的是 0x4000000000 起的 1GB，
       ECAM 是其中第 (0x4010000000-0x4000000000)/2MB = 128 个 2MB 块 —— 别从 0 开始填！ */
    l1_table[256] = (u64)l2_pcie_hi | PTE_VALID | PTE_TABLE;
    /* ⚠️ 2026-10-25：只映射 ECAM 的 128..255 块不够 —— PCIe 根端口后面的 virtio 设备，
       EDK2 会把 BAR 分配到 0x4010xxxxxx 附近甚至更高，落在窗口外一访问就数据中止死循环
       （FAR_EL1=0x4010300010 实测）。这里把 L1[256] 管的整 1GB（0x4000000000~0x403FFFFFFF）
       全部按设备内存映射，覆盖 ECAM + 高位 BAR。 */
    for (int i = 0; i < 512; i++)
        l2_pcie_hi[i] = (0x4000000000UL + (u64)i * SZ_2M) | PROT_DEV_BLK;

    /* --- L2 RAM：块0(0x40000000-0x401FFFFF) 下钻 L3 细分内核权限；
           其余 63 块 2MB 大页 RW（RAM 到 0x48000000 共 128MB） --- */
    l2_ram[0] = (u64)l3_kern | PTE_VALID | PTE_TABLE;
    for (int i = 0; i < 512; i++) l3_user[i] = 0;
    /* ⚠️ 整段 1GB 都按 Normal-WB 映射（原来只到 128MB）：
       UEFI 分配的 GOP 帧缓冲可能落在 0x48000000 以上（实测 0x4c430000），
       没映射就会吃 translation fault/自愈，屏幕画不出来。 */
    for (int i = 1; i < 512; i++)
        l2_ram[i] = (0x40000000UL + (u64)i * SZ_2M) | PROT_RAM_BLK;
    /* ⚠️ 必须放在上面这个「批量填 2MB 大页」之后，否则会被它覆盖回大页
       （大页带 UXN，用户代码一取指就是 2 级权限故障，FAR=入口地址） */
    l2_ram[1] = (u64)l3_user | PTE_VALID | PTE_TABLE;

    /* --- L3（内核 2MB 区）按节区上权限：
           0x40000000-0x4007FFFF 保留区保持未映射（误访问=真 fault）
           text：EL1 只读可执行、EL0 不可执行
           el0text：EL0 可执行可读、EL1 不执行（PXN）
           rodata：EL1 只读、双方不可执行
           data/bss/栈/页表：EL1 可读写、双方不可执行
           el0_page：EL0 也给读写 --- */
    fill_pt((u64)__text_start,     (u64)__text_end,     PROT_TEXT);
    fill_pt((u64)__el0text_start,  (u64)__el0text_end,  PROT_EL0TX);
    fill_pt((u64)__rodata_start,   (u64)__rodata_end,   PROT_RODATA);
    fill_pt((u64)__data_start,     (u64)__bss_end,      PROT_RAM);
    /* NVMe DMA 区（linker.ld 的 .nvmedma 段，在 .bss/内核栈之后）
     * ⚠️ 这段不在 [__data_start,__bss_end) 里，必须单独映射，否则 DMA 缓冲
     *    访问时 page fault。段内全是内核私有数据 → PROT_RAM（EL1 可读写）。 */
    fill_pt((u64)__nvmedma_start,   (u64)__nvmedma_end,  PROT_RAM);
    /* --- 帧缓冲：按 2MB 块补映射（Device 属性；内核所在的首块跳过） --- */
    if (g_bi && g_bi->magic == BOOTINFO_MAGIC && g_bi->base && g_bi->size) {
        u64 s0 = g_bi->base & ~(SZ_2M - 1);
        u64 s1 = (g_bi->base + g_bi->size + SZ_2M - 1) & ~(SZ_2M - 1);
        for (u64 a = s0; a < s1; a += SZ_2M) {
            u32 idx = (u32)((a >> 21) & 0x1FF);
            if (a < 0x40000000UL)
                l2_dev[idx] = a | PROT_DEV_BLK;
            else if (idx != 0)
                l2_ram[idx] = a | PROT_DEV_BLK;
        }
    }

    fill_pt((u64)&el0_page[0],     (u64)&el0_page[0] + SZ_4K,
            PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER |
            PTE_AP_KRW_URW | PTE_PXN | PTE_UXN | PTE_ATTR_NORM);
    fill_pt((u64)&el0_stack[0],    (u64)&el0_stack[0] + SZ_4K,
            PTE_VALID | PTE_TABLE | PTE_AF | PTE_SH_INNER |
            PTE_AP_KRW_URW | PTE_PXN | PTE_UXN | PTE_ATTR_NORM);

    /* 阶段5②：用户程序区整段先给 EL0 可读写（loader 再把代码段改成可执行）。
       顺手断言内核镜像没长进用户区——静态数组一多最容易撞上。
       ⚠️ 2026-11-08：判据从 __bss_end 改成 __nvmedma_end —— NVMe 的 DMA 区
          (.nvmedma 段) 排在 .bss 和内核栈**之后**，是内核占用的真实上界，
          只看 __bss_end 会漏掉它。 */
    if ((u64)__nvmedma_end > USER_BASE) {
        uart_puts("[!!!] 内核镜像撞进用户区 USER_BASE="); uart_puthex(USER_BASE); uart_puts("，停机\n");
        for (;;)
            __asm__ volatile("wfe");
    }
    fill_pt(USER_BASE, USER_END, PROT_USERRW);

    /* --- 帧缓冲：按 bootinfo 把对应 2MB 块改成 Normal-NC ---
       fb_init() 在 mmu_init() 之前跑，g_bi 已经有值。
       落点可能在：0x40000000-0x7FFFFFFF（RAM 窗口）或 0x10000000-0x3EFFFFFF（32 位 MMIO 窗口）。 */
    if (g_bi && g_bi->magic == BOOTINFO_MAGIC && g_bi->base) {
        u64 sz = g_bi->size ? (u64)g_bi->size
                            : (u64)(g_bi->stride ? g_bi->stride : g_bi->width) * g_bi->height * 4;
        u64 s0 = (u64)g_bi->base & ~(SZ_2M - 1);
        u64 e0 = ((u64)g_bi->base + sz + SZ_2M - 1) & ~(SZ_2M - 1);
        for (u64 a = s0; a < e0; a += SZ_2M) {
            if (a >= 0x40000000UL && a < 0x80000000UL)
                l2_ram[(a >> 21) & 0x1FF] = a | PROT_FB_BLK;
            else if (a >= 0x10000000UL && a < 0x3F000000UL)
                l2_dev[(a >> 21) & 0x1FF] = a | PROT_FB_BLK;
        }
    }

    /* --- 系统寄存器：MAIR / TCR / TTBR0 --- */
    /* MAIR: Attr0=0xFF Normal WB RA WA；Attr1=0x04 Device-nGnRE */
    u64 mair = (0xFFUL << 0) | (0x04UL << 8) | (0x44UL << 16);   /* Attr2 = Normal-NC */
    /* TCR: IPS=3(40bit PA) | EPD1=1(禁TTBR1) | SH0=inner | ORGN0/IRGN0=WBWA | T0SZ=16(48bit VA，从 L0 开始) | TG0=4KB
       ⚠️ T0SZ 决定起始查表级：16=48bit 从 L0 开始（要 L0 表）；25=39bit 从 L1 开始
       ⚠️ 阶段6①踩过：39 位 VA 只有 0-256GB，PCIe ECAM 在 0x4010000000（=256GB+16MB）
          正好越界 → 访问必吃 translation fault。改 48 位后 L0[0]→l1_table→l2_pcie_hi 即可。 */
    u64 tcr  = (3UL << 32) | (1UL << 23) | (3UL << 12) | (1UL << 10) | (1UL << 8) | 16UL;
    __asm__ volatile("msr mair_el1,  %0" :: "r"(mair));
    __asm__ volatile("msr tcr_el1,   %0" :: "r"(tcr));
    __asm__ volatile("msr ttbr0_el1, %0" :: "r"((u64)l0_table));

    /* --- 翻译缓存：冲 TLB 再开 MMU --- */
    __asm__ volatile("dsb sy");
    __asm__ volatile("tlbi vmalle1");
    __asm__ volatile("dsb sy");
    __asm__ volatile("isb");

    /* --- 开 MMU：SCTLR_EL1 的 M(0) + 数据 cache C(2) + 指令 cache I(12) --- */
    u64 sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1UL << 0) | (1UL << 2) | (1UL << 12);
    __asm__ volatile("msr sctlr_el1, %0" :: "r"(sctlr));
    __asm__ volatile("isb");   /* 恒等映射：下一条指令同址继续执行，安全切换 */
}

static void mmu_status(void)
{
    u64 sctlr, tcr, ttbr, mair;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    __asm__ volatile("mrs %0, tcr_el1"   : "=r"(tcr));
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr));
    __asm__ volatile("mrs %0, mair_el1"  : "=r"(mair));
    uart_puts("\n[mmu] SCTLR="); uart_puthex(sctlr);
    uart_puts(" (M="); uart_puthex(sctlr & 1); uart_puts(" C="); uart_puthex((sctlr >> 2) & 1);
    uart_puts(" I="); uart_puthex((sctlr >> 12) & 1); uart_puts(")\n");
    uart_puts("[mmu] TCR  ="); uart_puthex(tcr);
    uart_puts("  TTBR0="); uart_puthex(ttbr);
    uart_puts("  MAIR="); uart_puthex(mair); uart_puts("\n");
    uart_puts("[sect] text "); uart_puthex((u64)__text_start); uart_puts(".."); uart_puthex((u64)__text_end);
    uart_puts("\n[sect] el0  "); uart_puthex((u64)__el0text_start); uart_puts(".."); uart_puthex((u64)__el0text_end);
    uart_puts("\n[sect] roda "); uart_puthex((u64)__rodata_start); uart_puts(".."); uart_puthex((u64)__rodata_end);
    uart_puts("\n[sect] data "); uart_puthex((u64)__data_start); uart_puts(".."); uart_puthex((u64)__bss_end);
    uart_puts("\n[el0]  page "); uart_puthex((u64)&el0_page[0]); uart_puts("\n");
}

/* ---------------- ARM Generic Timer（物理定时器 PPI=INTID 30，阶段3） ---------------- */
#define TIMER_IRQ 30
volatile u64 tick = 0;      /* 软件节拍：恒 10Hz。非 static：fs.c 用 extern 读它算 mtime */

/* ---- R1 资源调配：硬件唤醒频率 与 软件 tick 分频解耦 --------------------------------
 * 背景：全局 tick 被写死成 10Hz（fs mtime=tick/10、EL0 看门狗 300ticks=30s、
 *   task1 心跳、抢占轮转、桌面时钟/10 秒超时都依赖它），不能直接提频。
 *   但 GUI 需要 1ms 级的唤醒来及时收割 xHCI（纯轮询、无 IRQ），且空闲要能 wfi
 *   真正睡眠省电 —— 两者矛盾，用「分频」解耦：
 *     硬件 timer 以 wake_hz 触发 IRQ；每 div=wake_hz/10 次 IRQ 才 tick++ 一次，
 *     于是 tick 恒为 10Hz，所有消费者语义零变化。
 *   默认 wake_hz=10 / div=1 → 与原版逐字节等价（串口 shell 永远走这条路）。
 *   桌面期间把 wake_hz 提到 250~1000Hz：wfi 被高频 IRQ 及时唤醒去 poll 输入，
 *   输入延迟从 100ms 降到 1~4ms；CPU 在两次 IRQ 间真正睡眠 → 空闲占用大幅下降。
 *
 * ⚠️ 这些变量显式初始化落 .data（不进 .bss，避免上轮 P3「.bss 中段插入变量
 *    推移 4KB 对齐锚点」的连锁）。.data 平移是否仍让 fw_cfg DMA 缓冲出画面，
 *    由 test_framebuffer.py 的真实 screendump 判据在回归中守住。 */
static u64 timer_freq = 0;          /* cntfrq 缓存 */
static u64 timer_interval = 0;      /* 当前硬件唤醒周期 = timer_freq / wake_hz */
volatile u32 g_wake_hz = 10;        /* 当前硬件唤醒频率（res 命令可见） */
volatile u32 g_desktop_active = 0;  /* 桌面态：抑制抢占轮转，GUI 独占 CPU0 */
volatile u64 g_timer_irqs = 0;      /* 诊断：TIMER IRQ 累计（硬件唤醒次数） */
volatile u64 g_wfi_hits = 0;        /* 诊断：桌面 wfi 命中次数 */

/* 第四十六轮：异常 / 中断健康计数（显式初值 → 落 .data，不挤 .bss 的 4KB 对齐链）。
   res 命令可见；长稳验收据此判断「有没有悄悄停机 / 有没有时钟跳变被截断」。
   ⚠️ 这些是诊断量，绝不能参与任何控制流决策。 */
volatile u32 g_exc_sync = 0;        /* 同步异常累计 */
volatile u32 g_exc_recovered = 0;   /* 自愈 / 回 shell 累计 */
volatile u32 g_exc_nisv = 0;        /* NISV 数据中止（真机 ARM 高发） */
volatile u32 g_exc_fatal = 0;       /* FIQ / SError */
volatile u32 g_exc_trip = 0;        /* 熔断 / 嵌套异常 */
volatile u32 g_tick_jumps = 0;      /* cntpct 回退 / 长暂停补拍截断次数 */
volatile u32 g_irq_uart_ovf = 0;    /* 一次 UART IRQ 收满上限（FIFO 异常迹象） */

/* 第五十三轮：高频中断专项压测（诊断量，显式初值 → .data，不挤 .bss 的 4KB 对齐链）。
   g_irqstress 置位时做两件事：① handle_irq 抑制 task_switch（否则压测帧会被换到
   task1 的栈上，q 寄存器从别的帧恢复，实验失真）；② 每次 TIMER IRQ 末尾调用
   irqstress_poison() 把 q0..q31 全部投毒，由 boot.S 的 RESTORE_CTX 负责恢复。
   这两条只在显式敲 `irqstress` 时生效，正常路径零影响。 */
volatile u32 g_irqstress = 0;
volatile u32 g_irqstress_poison = 0;
extern void irqstress_poison(void);
extern void irqstress_probe(u64 want, volatile u64 *irqs, const u64 *expect, u32 *out);
/* 32 个 q 各不相同的期望值（低/高 64bit lane 一对）。故意都不等于
   投毒值 0x5A5A5A5A5A5A5A5A，且彼此不同 → 不仅能测「漏存」，也能测「存错位」。 */
#define IRQ_PAT(n) (0xA5A5000000000000ULL + (u64)(n)), \
                   (0x5A5A000000000000ULL + (u64)(n) * 0x01010101ULL)
static const u64 irq_expect[64] = {
    IRQ_PAT(1),  IRQ_PAT(2),  IRQ_PAT(3),  IRQ_PAT(4),
    IRQ_PAT(5),  IRQ_PAT(6),  IRQ_PAT(7),  IRQ_PAT(8),
    IRQ_PAT(9),  IRQ_PAT(10), IRQ_PAT(11), IRQ_PAT(12),
    IRQ_PAT(13), IRQ_PAT(14), IRQ_PAT(15), IRQ_PAT(16),
    IRQ_PAT(17), IRQ_PAT(18), IRQ_PAT(19), IRQ_PAT(20),
    IRQ_PAT(21), IRQ_PAT(22), IRQ_PAT(23), IRQ_PAT(24),
    IRQ_PAT(25), IRQ_PAT(26), IRQ_PAT(27), IRQ_PAT(28),
    IRQ_PAT(29), IRQ_PAT(30), IRQ_PAT(31), IRQ_PAT(32)
};
static u32 irq_out[6] = { 0xDEADBEEF, 0, 0, 0, 0, 0 };  /* 非零初值 → 落 .data */

/* ⚠️ tick 由【硬件计数器真实经过的 cycle】驱动，不数 IRQ 个数。
 * 原因：QEMU TCG 下 cntp_tval_el0 按 freq/hz 设定后，实际 IRQ 触发率并不精确等于
 *   hz（实测设 1000Hz 只触发 ~558Hz），且 cntpct_el0 虚拟时间也不等于墙钟。
 *   若用「每 div 次 IRQ 才 tick++」分频，tick 会随唤醒档位漂移（fs mtime、
 *   EL0 看门狗、桌面时钟全被带偏）。改为：每次 IRQ 读 cntpct_el0，按累计
 *   cycle 差推进整数个 10Hz 节拍，唤醒频率再怎么变 tick 都恒 10Hz。
 *   last_tick_cyc 记录「上次推进到某个 tick 时的计数器」，tick_cyc_acc 累计余数。 */
static u64 g_tick_last_cyc = 0;     /* 上次结算 tick 时的 cntpct */
static u64 g_tick_cyc_acc = 0;      /* 未满一个 10Hz 周期的余量 cycle */
static u64 g_tick_period = 0;       /* = timer_freq/10，一个软件 tick 的 cycle 数 */

/* 动态设置硬件唤醒频率。tick 用物理 cycle 结算，与 hz 无关，故无需分频相位。
   可在桌面主循环里随时调用；只在频率真变化时重写，避免每次循环都碰 MSR。 */
void timer_set_wake_hz(u32 hz)
{
    if (hz < 10) hz = 10;
    if (hz > 1000) hz = 1000;
    hz = (hz / 10) * 10;
    if (hz == g_wake_hz) return;
    g_wake_hz   = hz;
    timer_interval = timer_freq / hz;
    if (!timer_interval) timer_interval = 1;
    __asm__ volatile("msr cntp_tval_el0, %0" :: "r"(timer_interval));
    arm_isb();              /* 改定时器周期后上下文同步 */
}
void res_wfi_inc(void) { g_wfi_hits++; }   /* 桌面每次 wfi 前调，供 res 统计 */

static void timer_init(u32 hz)
{
    u64 freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0)
        freq = 62500000UL;                        /* QEMU virt 兜底 62.5MHz */
    timer_freq = freq;
    timer_interval = freq / hz;
    g_tick_period = freq / 10;             /* 一个软件 tick(10Hz) 的 cycle 数 */
    if (!g_tick_period) g_tick_period = 1;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(g_tick_last_cyc));
    g_tick_cyc_acc = 0;
    if (gic_ver == 3) {
        if (gicr_wake_self() != 0) return;   /* 未唤醒：宁可不使能 PPI，也不越界写 GICR */
        /* PPI30 挂在 redistributor 上（GICD 的 ISENABLER0 管不到 PPI） */
        for (volatile int i = 0; i < 1000000 && (GICR_CTLR & (1u << 31)); i++) { }
        if (GICR_CTLR & (1u << 31)) return;
        GICR_IGROUPR0  |= (1u << TIMER_IRQ);          /* Group1 */
        GICR_IPRIORITYR(TIMER_IRQ) = 0x80;
        GICR_ISENABLER0 = (1u << TIMER_IRQ);          /* 使能 PPI30 */
    } else {
        GICD_IPRIORITYR(TIMER_IRQ) = 0x80;            /* PPI30 优先级 */
        GICD_ISENABLER(TIMER_IRQ)  = (1u << TIMER_IRQ);  /* ISENABLER 第1组 bit30 */
    }
    __asm__ volatile("msr cntp_tval_el0, %0" :: "r"(timer_interval));
    __asm__ volatile("msr cntp_ctl_el0, %0"  :: "r"(1UL));  /* enable + 不屏蔽 */
    arm_isb();              /* 定时器使能后需上下文同步，保证 IRQ 能被正确投递 */
}

static void timer_rearm(void)
{
    __asm__ volatile("msr cntp_tval_el0, %0" :: "r"(timer_interval));
}

/* ---------------- 任务：内核线程，各占一条栈，靠异常帧指针互换实现抢占 ---------------- */
struct task {
    u64 frame;              /* 被抢占时保存的异常帧地址（在它自己的栈上） */
    u64 stack_top;
    const char *name;
    u64 switches;           /* 被调度到的次数 */
};
#define NTASK 2
static struct task tasks[NTASK];
static int cur_task = 0;

/* task1 的栈（.bss，8KB） */
__attribute__((aligned(16))) static u8 t1_stack[8192];

/* 造一个"初始异常帧"，RESTORE_CTX 一恢复就等于从异常返回进 fn */
static void task_create(int i, void (*fn)(void), const char *name)
{
    u64 fp = tasks[i].stack_top - EXC_FRAME_SIZE;  /* 帧大小与 SAVE_CTX 口径一致 */
    u64 *p = (u64 *)fp;
    for (int k = 0; k < EXC_FRAME_SIZE / 8; k++)
        p[k] = 0;                                 /* 整帧清零（含 q0..q7 占位） */
    p[31] = (u64)fn;                              /* ELR @248 → 一恢复就跳进 fn */
    p[32] = 0x345;                                /* SPSR @256 → EL1h、D/A/F 屏蔽、IRQ 开 */
    tasks[i].frame = fp;
    tasks[i].name = name;
}

/* 把帧换成"下一个任务"的；调用者（irq_entry）会从换后的帧 RESTORE */
static struct regs *task_switch(struct regs *f)
{
    int next = (cur_task + 1) % NTASK;
    tasks[cur_task].frame = (u64)f;               /* 当前任务的现场记在它自己的栈上 */
    cur_task = next;
    tasks[cur_task].switches++;
    return (struct regs *)tasks[cur_task].frame;
}

/* EL0 看门狗用到的三个符号（都定义在后面的加载器一节；文件作用域声明，C 合法） */
static int  user_running;      /* 用户程序跑在 EL0 期间 = 1（定义处带初始化） */
static u64  el0_enter_tick;    /* 进 EL0 时的 tick 快照（看门狗计时起点） */
static void el1_landing(void);
static void boot_recover_from_landing(void); /* 启动期异常：补 timer/usb/gfx 后进桌面 */
/* 58.0-B：调度视图与其激活标志定义在后面的进程子系统（本文件后部），此处前向声明供
   handle_irq 的 tick 账使用；tentative definition 与后部定义合并，C 合法。 */
static int g_proc_active;
static struct scheduler g_sched;
/* 63.0-pm：用户态抢占开关（默认 0=合作式，零扰动）。只有用户程序显式
   preempt(1) 才激活；激活后 IRQ 在 EL0 边界按时间片做真帧切换。
   前向声明：proc_preempt_switch 定义在后面的进程子系统（本文件后部）。 */
static int g_preempt_on;
static int proc_preempt_switch(struct regs *f, int by_yield);
static int proc_load_frame(struct regs *f, u32 pid);
static void proc_save_frame(struct regs *f);
/* 启动阶段 + 异常诊断：手机端在 [user] 之后掉回 shell，就是桌面初始化前
   发生异常、着陆点又只判 gfx_ready()。这里记录阶段与最后一次异常现场。 */
static volatile int g_boot_stage;      /* 0 启动 1 userprogs 2 tasks 3 timer 4 usb 5 net 6 gfx 7 桌面 */
static volatile int g_boot_complete;
static volatile int g_boot_recovering;
static u64 g_diag_esr, g_diag_far, g_diag_elr;
static int g_diag_kind;                /* 1=sync故障 2=用户故障 3=致命 4=退出 5=看门狗 */
#define EL0_TIMEOUT_TICKS 300u /* tick = 10Hz → EL0 最长 30 秒不进系统调用 */

/* ---------------- IRQ 处理：GIC 认路 → 串口收字节 / 定时器推进时钟 + 调度 ---------------- */
struct regs *handle_irq(struct regs *f)
{
    u32 iar = (gic_ver == 3) ? (u32)icc_iar1_read() : GICC_IAR;
    u32 id  = iar & 0x3FF;
    if (id == 1023)                    /* 伪中断 */
        return f;
    if (id == UART0_IRQ) {
        /* ⚠️ 第四十六轮稳定性修复：原来是 while(!(FR & RXFE)) 无界循环。
           中断上下文里 IRQ 已被硬件屏蔽，一旦 PL011 状态寄存器异常（真机 UART /
           GIC 路由抖动 / RXFE 迟迟不置位）就永远出不来 → 整机硬挂死，且没有任何
           转储。改为有界：PL011 FIFO 硬件深度 16 字节，一次 IRQ 最多收 64 字节，
           剩下的留给下次 IRQ（10Hz 定时器也会把它唤醒）。 */
        for (u32 n = 0; n < 64; n++) {
            if (io_rd32(UART0_BASE + 0x18) & FR_RXFE) break;
            ring_push((char)(io_rd32(UART0_BASE + 0x00) & 0xFF), 0);  /* 0 = 串口控制台 */
            if (n == 63) g_irq_uart_ovf++;
        }
    } else if (id == TIMER_IRQ) {
        timer_rearm();                 /* 重装计数 = 清挂起 */
        g_timer_irqs++;                /* 诊断：硬件唤醒 IRQ 累计 */
        /* R1：用硬件计数器真实经过的 cycle 结算 tick，恒 10Hz、与唤醒频率无关。
           每次 IRQ 把「距上次结算」的 cycle 差累加，够 g_tick_period(=freq/10)
           就推进一个 tick；一次 IRQ 间隔若跨过多个周期（低频/调度延迟）会补多个
           tick，绝不丢拍。串口 shell 下 timer 本就 10Hz，每 IRQ 恰好一个周期，
           与原版「每次 IRQ tick++」逐字节等价。 */
        u64 cyc;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cyc));
        /* ⚠️ 第四十六轮稳定性修复（ARM / VM 长稳核心）：
           ① cntpct_el0 回退（VM 迁移、快照恢复、计数器复位）会让 `cyc - last`
              在 u64 下溢成 ~1.8e19，下面的 while 要跑 3e12 次 —— 在 IRQ 上下文
              里等价于永久死机；
           ② VM 长时间 stop 后 cont，一次 IRQ 按真实 cycle 补齐几万个 tick 同样
              会把中断卡住。两者都必须截断。 */
        u64 delta;
        if (cyc >= g_tick_last_cyc) {
            delta = cyc - g_tick_last_cyc;
        } else {
            delta = 0;
            g_tick_cyc_acc = 0;        /* 计数器回退：基准重来，绝不带着余数下溢 */
            g_tick_jumps++;
        }
        g_tick_last_cyc = cyc;
        /* 一次 IRQ 最多补 100 个 tick（≈10 秒的暂停），超出的物理时间直接丢弃。
           tick 只服务于 fs mtime / EL0 看门狗 / 心跳，补太多既无意义又会卡死中断。 */
        const u64 TICK_CATCHUP_MAX = 100;
        if (delta > g_tick_period * TICK_CATCHUP_MAX) {
            delta = g_tick_period * TICK_CATCHUP_MAX;
            g_tick_cyc_acc = 0;
            g_tick_jumps++;
        }
        g_tick_cyc_acc += delta;
        int advanced = 0;
        while (g_tick_cyc_acc >= g_tick_period && advanced < (int)TICK_CATCHUP_MAX) {
            g_tick_cyc_acc -= g_tick_period;
            tick++;
            advanced++;
        }
        if (advanced) {
            /* EL0 看门狗（2026-10-28 修）：原来 enter_el0_at 把 DAIF 全屏蔽，EL0 里死循环
               连中断都进不来 → 整机挂死只能重启。现在 EL0 开着 IRQ，这里才有机会插手：
               用户程序 30 秒没进任何系统调用就强杀回着陆点，shell 立刻回来。 */
            if (user_running && (f->spsr & 0xF) == 0 &&
                (u32)(tick - el0_enter_tick) > EL0_TIMEOUT_TICKS) {
                g_diag_kind = 5; g_diag_esr = f->esr; g_diag_far = f->far; g_diag_elr = f->elr;
                uart_puts("\n[run] EL0 看门狗：程序 30 秒没有任何系统调用，强杀回 shell\n");
                user_running = 0;
                f->spsr = 0x345;
                f->elr  = (u64)el1_landing;
            }
            /* 桌面态抑制抢占：GUI 主循环跑在 task0，若此时 task_switch 到 task1(worker)，
               桌面要等下个 10Hz 边界才切回 → wfi 优化会被 100ms 抢占卡死（P3 当初
               去掉 wfi 的深层原因之一）。桌面期间让 GUI 独占 CPU0，退出后自动恢复轮转。
               注：advanced 可能 >1（低频唤醒一次补多拍），但只在推进 tick 时轮转一次，
               保持「一个抢占点/节拍」的语义。 */
            /* 58.0-B：每个软件 tick 推进一次调度器的时间片账（纯静态记账，不切帧、
               不产输出）。仅当有用户进程激活且 current 指向 RUNNING 实体时有效，
               其余场景 sched_tick 内部安全返回 -1，对 golden/桌面/压测零扰动。 */
            int expired = 0;
            if (g_proc_active)
                expired = sched_tick(&g_sched);
            /* 63.0-pm：用户态真抢占。仅当显式开启 + 活跃用户进程 + 当前帧来自 EL0
               + 时间片到期 + 非桌面/压测 时，切到下一个就绪用户进程的帧。
               被抢占者此刻在 EL0（不在内核 fs 临界区），单块 fs scratch 无锁也安全；
               抢占成功后跳过 task 级轮转，避免两套切换争抢同一个异常帧。 */
            int did_preempt = 0;
            if (g_preempt_on && g_proc_active && user_running &&
                (f->spsr & 0xF) == 0 && expired == 1 &&
                !g_desktop_active && !g_irqstress) {
                did_preempt = proc_preempt_switch(f, 0);   /* 定时器抢占：不计 yields */
            }
            /* 63.0-pm：抢占模式下用户进程接管 CPU，禁止 task 级轮转——
               否则 task_switch 会把帧切到 EL1 的 worker，导致下次 tick 落在内核态
               (spsr=5)，进程级抢占条件永远不成立。非抢占模式保持原 task 轮转。 */
            if (!did_preempt && !(g_preempt_on && g_proc_active) &&
                !g_desktop_active && !g_irqstress)
                f = task_switch(f);    /* 抢占：换到下一个任务的帧
                                          （压测期抑制：否则 RESTORE_CTX 会从 task1 帧恢复 q） */
        }
    }
    if (id >= 16) {                    /* PPI(30) 和 SPI(33) 都要 EOI；SGI 0~15 我们不用 */
        /* ⚠️ ARM 弱内存序：写 EOI 前必须保证本 IRQ 里对设备寄存器的写已真正到达
           设备，否则中断可能在设备状态尚未更新时立刻重入 / 形成 IRQ 风暴。
           x86 强序不需要这一步，真机 ARM 上缺了偶发「越用越卡直到假死」。 */
        sys_dsb();
        if (gic_ver == 3) icc_eoir1_write(iar);
        else              GICC_EOIR = iar;
    }
    /* 第五十三轮：压测激活时，每次 TIMER IRQ 在返回前把 q0..q31 全部投毒。
       紧接着 boot.S 的 irq_entry 会走 RESTORE_CTX —— 800B 异常帧若漏存/错位
       任何一个 q，脏值就会漏回压测命令，逐寄存器比对立刻报 mismatch。 */
    if (g_irqstress && id == TIMER_IRQ) {
        g_irqstress_poison++;
        irqstress_poison();
    }
    return f;
}

/* task1：干活的家伙——每 10 片（约 1 秒）打一次心跳，其余时间 wfi 睡觉
   ⚠️ 计数要用"自己跑了几片"，别用 tick%10：严格轮转下 task1 永远只看到奇数 tick，
   tick% 100 == 0 永远不成立（第一版心跳一次都不打就是栽在这） */
static void __attribute__((noreturn)) task1_main(void)
{
    u64 seen = 0, slices = 0;
    for (;;) {
        __asm__ volatile("wfi");
        u64 t = tick;
        if (t != seen) {
            seen = t;
            slices++;
            if (slices % 100 == 0 && !redir_on) {   /* 重定向期间闭嘴，别把心跳写进文件 */
                /* 用 hb_*（只走串口）：真机屏幕不刷，shell 才看得清 */
                hb_puts("[task1] 我在干活（每 10 秒一行）  tick=");
                hb_puthex(t);
                hb_puts("  我已跑 ");
                hb_puthex(slices);
                hb_puts(" 片\n");
            }
        }
    }
}

static void show_tasks(void)
{
    uart_puts("\n[tick] 现在 tick="); uart_puthex(tick);
    uart_puts("  当前任务=task"); uart_puthex((u64)cur_task); uart_puts("\n");
    uart_puts("任务表（共 "); uart_putdec(NTASK); uart_puts(" 个）:\n");
    for (int i = 0; i < NTASK; i++) {
        uart_puts("[task] task"); uart_puthex((u64)i);
        uart_puts(" "); uart_puts(tasks[i].name);
        uart_puts("  被调度 "); uart_puthex(tasks[i].switches);
        uart_puts(" 次  帧="); uart_puthex(tasks[i].frame);
        if (i == (int)cur_task) {
            /* 运行中任务的旧帧指针指向已被自身后续栈使用覆盖的区域（帧恢复时就消费掉了），
               读它的 ELR 只会看到垃圾——显示"运行中"更诚实 */
            uart_puts("（运行中，上次帧已消费）");
        } else if (tasks[i].frame) {
            struct regs *fr = (struct regs *)tasks[i].frame;
            uart_puts("  上次抢占点 ELR="); uart_puthex(fr->elr);
        }
        uart_puts("\n");
    }
}

/* ---------------- ESR 异常类解码（EC 字段 = ESR[31:26]） ---------------- */
static const char *ec_name(u64 ec)
{
    switch (ec) {
    case 0x00: return "未知指令(UDF/未定义)";
    case 0x15: return "SVC 系统调用";
    case 0x20: case 0x21: return "取指中止(取不到指令)";
    case 0x22: case 0x23: return "PC 未对齐";
    case 0x24: case 0x25: return "数据中止(读写坏地址/权限违规)";
    case 0x3C: return "BRK 断点指令";
    default:   return "其他类型";
    }
}

/* 阶段5③：cwd 路径解析（定义在下面 shell 段；run 也要用所以先声明） */
static int path_resolve(const char *in, char *out, int cap);

/* ---------------- 阶段5②：ELF 加载器 + 用户程序系统调用 ---------------- */
/* 用户程序由 build.sh 编成独立 ELF（-Ttext=0x40219000，见 build.sh UCFLAGS），再用 objcopy -I binary
   把 ELF 文件本身嵌进内核镜像（符号 _binary_<名>_start/_end），开机写进 /bin */

static char g_ucwd[128] = "/";   /* 第五十五轮：syscall 独立 cwd，run_userprog 每次复位 */
static u8 elf_buf[32768];           /* 装载缓冲：32KB（实测最大用户 ELF 11,296B，留 2.8 倍余量）
                                      * 60.0-V 桌面新增照片/音乐/邮件内容后 .rodata 涨了一页，
                                      * 从这里回收 12KB，让上界余量回到安全区。 */
static int user_running = 0;        /* 用户程序跑在 EL0 期间=1（SVC/fault 走用户路径） */

/* ELF64 头/程序头（按 AArch64 ELF ABI 手写，不依赖工具链头文件；尺寸 64/56 字节） */
struct elf64_ehdr {
    u8  magic[16];
    u16 type, machine;
    u32 version;
    u64 entry, phoff, shoff;
    u32 flags;
    u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf64_phdr {
    u32 type, flags;
    u64 offset, vaddr, paddr, filesz, memsz, align;
};
#define PT_LOAD 1
#define PF_X    1
#define ET_EXEC     2
#define EM_AARCH64  183
#define EV_CURRENT  1
#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define ELF_MAX_PHNUM 16u

/* ---- 68.0-elf：统一 ELF64 加载前校验（run_userprog / load_elf_current 共用）----
 * 原先两处各自校验且只查 phoff/phnum 越界与段范围，不查 e_type/e_machine、
 * 页同余、段重叠、入口是否落在可执行段内。畸形 ELF 可能被装进用户区后
 * 在 EL0 触发不可预期行为；这里做一次只读全校验，任何一项失败都不写用户区。
 * 现有 20 个用户态 ELF 全部符合下列规范（已逐一核对）。
 * verbose=1 给 shell 打印拒跑原因，verbose=0 供 execve 静默回滚。 */
static int elf_validate(const u8 *buf, int n, int verbose)
{
    if (n < 64) { if (verbose) uart_puts("太小了，不像 ELF\n"); return -1; }
    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)buf;
    if (eh->magic[0] != 0x7F || eh->magic[1] != 'E' ||
        eh->magic[2] != 'L' || eh->magic[3] != 'F') {
        if (verbose) uart_puts("不是 ELF 文件\n"); return -1;
    }
    if (eh->magic[4] != ELFCLASS64 || eh->magic[5] != ELFDATA2LSB ||
        eh->magic[6] != EV_CURRENT || eh->type != ET_EXEC ||
        eh->machine != EM_AARCH64 || eh->version != EV_CURRENT ||
        eh->ehsize < 64 || eh->phentsize < (u16)sizeof(struct elf64_phdr)) {
        if (verbose) uart_puts("ELF 头不合法（需 64 位小端 aarch64 ET_EXEC）\n"); return -1;
    }
    if (eh->phnum == 0 || eh->phnum > ELF_MAX_PHNUM ||
        eh->phoff > (u64)n ||
        (u64)eh->phnum > ((u64)n - eh->phoff) / eh->phentsize) {
        if (verbose) uart_puts("ELF 程序头越界\n"); return -1;
    }
    if (eh->entry < USER_BASE || eh->entry >= USER_END) {
        if (verbose) uart_puts("入口不在用户区，拒跑\n"); return -1;
    }
    int entry_ok = 0;
    for (int i = 0; i < eh->phnum; i++) {
        const struct elf64_phdr *ph =
            (const struct elf64_phdr *)(buf + eh->phoff + (u64)i * eh->phentsize);
        if (ph->type != PT_LOAD) continue;
        if (ph->filesz > ph->memsz) {
            if (verbose) uart_puts("filesz>memsz，拒跑\n"); return -1;
        }
        if (ph->offset > (u64)n || ph->filesz > (u64)n - ph->offset) {
            if (verbose) uart_puts("段文件越界\n"); return -1;
        }
        if (ph->vaddr < USER_BASE || ph->vaddr >= USER_END ||
            ph->vaddr > USER_END - EL0_STACK_RESERVE ||
            ph->memsz > (USER_END - EL0_STACK_RESERVE) - ph->vaddr) {
            if (verbose) uart_puts("段地址越界，拒跑\n"); return -1;
        }
        if (ph->align > 1 && (ph->align < SZ_4K ||
            (ph->align & (ph->align - 1)) != 0)) {
            if (verbose) uart_puts("段对齐不合法，拒跑\n"); return -1;
        }
        if ((ph->vaddr & (SZ_4K - 1)) != (ph->offset & (SZ_4K - 1))) {
            if (verbose) uart_puts("段 vaddr/offset 页不同余，拒跑\n"); return -1;
        }
        if ((ph->flags & PF_X) && eh->entry >= ph->vaddr &&
            eh->entry < ph->vaddr + ph->memsz) entry_ok = 1;
        for (int j = 0; j < i; j++) {
            const struct elf64_phdr *q =
                (const struct elf64_phdr *)(buf + eh->phoff + (u64)j * eh->phentsize);
            if (q->type != PT_LOAD) continue;
            if (ph->vaddr < q->vaddr + q->memsz &&
                q->vaddr < ph->vaddr + ph->memsz) {
                if (verbose) uart_puts("PT_LOAD 段重叠，拒跑\n"); return -1;
            }
        }
    }
    if (!entry_ok) {
        if (verbose) uart_puts("入口不在可执行段，拒跑\n"); return -1;
    }
    return 0;
}

/* 把编译期嵌进内核的文件播种进 /bin：fs_createfile 对已存在的名字返回 -1
   → 已存在就不覆盖（磁盘上被改过的文件重启后原样保留，不是每次开机重置） */
static void seed_one(const char *path, const u8 *s, const u8 *e)
{
    int ino = fs_createfile(path);
    if (ino > 0)
        fs_setfile(ino, s, (u32)(e - s));
}
static void seed_userprogs(void)
{
    seed_one("/bin/hello", _binary_hello_elf_start, _binary_hello_elf_end);
    seed_one("/bin/cat",   _binary_cat_elf_start,   _binary_cat_elf_end);
    seed_one("/bin/args",  _binary_args_elf_start,  _binary_args_elf_end);
    seed_one("/bin/bad",   _binary_bad_elf_start,  _binary_bad_elf_end);
    seed_one("/bin/hang",  _binary_hang_elf_start, _binary_hang_elf_end);
}

/* 写完代码冲 I-cache：DC CVAU（按行清数据缓存）→ DSB → IC IVAU → DSB → ISB。
   QEMU TCG 不模拟 I-cache 看不出差别，真机会执行到陈旧指令——这步不能省 */
static void icache_flush(u64 start, u64 end)
{
    for (u64 a = start & ~63UL; a < end; a += 64)
        __asm__ volatile("dc cvau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish");
    for (u64 a = start & ~63UL; a < end; a += 64)
        __asm__ volatile("ic ivau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish; isb");
}

/* eret 进 EL0 的通用入口（ELR=入口、SP_EL0=用户栈顶、SPSR=EL0t 全屏蔽） */
static void __attribute__((noreturn)) enter_el0_at(u64 elr, u64 sp0);
static void __attribute__((noinline)) el1_landing(void);   /* 着陆点：exit/fault 时 eret 回内核重新接管 shell */
static void proc_reset_all(void);   /* 第五十七轮：回收所有子进程页 + 进程表复位（定义见进程子系统） */

/* 用户参数区固定 512B：8 个指针 + 字符串池。先在写入前算总长度，
   避免 6~8 个参数时 pool 写穿 UARGS_ADDR+512 进入用户栈保留页。 */
static int uargs_fit(const char *path, const char *argline)
{
    if (!path) return 0;
    u32 used = 0, argc = 1, n = 0;
    while (path[n] && n < 63) n++;
    if (path[n]) return 0;
    used = n + 1;

    const char *q = argline;
    while (q && *q) {
        while (*q == ' ') q++;
        if (!*q) break;
        u32 k = 0;
        while (*q && *q != ' ' && k < 63) { q++; k++; }
        if (k == 63 && *q && *q != ' ') return 0;
        used += k + 1;
        argc++;
        if (argc > UARGS_MAX) return 0;
    }
    return used + 8u * (argc + 1) <= 512u;
}

static void run_userprog(const char *path, const char *argline)
{
    char rp[128];
    if (!path || !*path) { uart_puts("用法: run <路径>（如 run /bin/hello）\n"); return; }
    if (path_resolve(path, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    path = rp;                                /* 阶段5③：之后全用规范绝对路径 */
    int ino = fs_lookup(path);
    if (ino < 0)  { uart_puts("没有这个文件: "); uart_puts(path); uart_puts("\n"); return; }
    int n = fs_readfile(ino, elf_buf, sizeof(elf_buf));
    if (n < 0)    { uart_puts("读文件失败（权限不够？）\n"); return; }
    if (n < 64)   { uart_puts("太小了，不像 ELF\n"); return; }

    struct elf64_ehdr *eh = (struct elf64_ehdr *)elf_buf;
    /* 68.0-elf：统一 ELF64 全校验（ET_EXEC/aarch64/页同余/段重叠/入口在可执行段） */
    if (elf_validate(elf_buf, n, 1) < 0) return;
    if (!uargs_fit(path, argline)) { uart_puts("参数区溢出，拒跑\n"); return; }

    /* 第五十七轮：回收上一轮 fork 出的所有子进程页，复位进程表并把用户 L3
       切回全局表。必须在下面 fill_pt 装载之前——否则 fill_pt 写全局 l3_user，
       而 CPU 经 l2_ram[1] 仍看上一次残留的子 L3，装载内容不可见。 */
    proc_reset_all();
    /* ⚠️ 先把整个用户区恢复 EL1 可写：上一个程序的代码段是 PROT_USEREX（EL1 只读！），
       不恢复的话这次装载的 fs_memcpy 会从 EL1 写权限故障（实测：FAR 逐 +8 的异常风暴） */
    fill_pt(USER_BASE, USER_END, PROT_USERRW);
    __asm__ volatile("tlbi vmalle1; dsb ish; isb");

    for (int i = 0; i < eh->phnum; i++) {
        struct elf64_phdr *ph = (struct elf64_phdr *)(elf_buf + eh->phoff + (u64)i * eh->phentsize);
        if (ph->type != PT_LOAD) continue;
        /* 除越界/回绕外，段顶还要给用户栈让出 EL0_STACK_RESERVE：sp 初始在 USER_END 向下长，
           段一直顶到 USER_END 的话第一条 push 就踩自己的 .bss（2026-10-28 修） */
        if (ph->vaddr < USER_BASE || ph->vaddr + ph->memsz > USER_END - EL0_STACK_RESERVE ||
            ph->vaddr + ph->memsz < ph->vaddr) { uart_puts("段地址越界，拒跑\n"); return; }
        if (ph->filesz > ph->memsz)           { uart_puts("filesz>memsz，拒跑\n"); return; }
        if (ph->offset > (u64)n || ph->filesz > (u64)n - ph->offset)
            { uart_puts("段文件越界\n"); return; }
        u8 *dst = (u8 *)ph->vaddr;
        fs_memcpy(dst, elf_buf + ph->offset, (u32)ph->filesz);
        for (u64 k = ph->filesz; k < ph->memsz; k++)
            dst[k] = 0;                                              /* bss 清零 */
        fill_pt(ph->vaddr, ph->vaddr + ph->memsz,
                (ph->flags & PF_X) ? PROT_USEREX : PROT_USERRW);     /* 只有代码段给执行 */
        icache_flush(ph->vaddr, ph->vaddr + ph->memsz);
    }
    __asm__ volatile("tlbi vmalle1; dsb ish; isb");                  /* 页权限变了，冲 TLB */

    /* 参数区：argc / argv[] / 字符串池（用户程序按固定 VA 读，见 user.h 的 u_argc/u_argv） */
    {
        u64 *u = (u64 *)UARGS_ADDR;
        char *pool = (char *)(UARGS_ADDR + 8 * (UARGS_MAX + 1));
        int argc = 0;
        {   int k = 0;
            while (path[k] && k < 63) { pool[k] = path[k]; k++; }
            pool[k] = 0;
            u[1] = (u64)pool; argc = 1; pool += k + 1;
        }
        const char *q = argline;
        while (q && *q && argc < UARGS_MAX) {
            while (*q == ' ') q++;
            if (!*q) break;
            int k = 0;
            while (*q && *q != ' ' && k < 63) pool[k++] = *q++;
            pool[k] = 0;
            u[1 + argc] = (u64)pool;
            argc++;
            pool += k + 1;
        }
        u[0] = (u64)argc;
    }

    uart_puts("[run] 装载 "); uart_puts(path);
    uart_puts(" entry="); uart_puthex(eh->entry);
    uart_puts(" → 进 EL0（syscall: x8=0 write/2 open/3 read/4 close/5 lseek · x8=1 exit）\n");
    /* 第五十五轮：每次装载用户程序前复位 fd/pipe 对象层（释放上一次残留的
       ring，保证跨 run 零泄漏，可由 mmstat 量化）与 syscall 独立 cwd。静默。 */
    ufd_reset();
    g_ucwd[0] = '/'; g_ucwd[1] = 0;
    user_running = 1;
    enter_el0_at(eh->entry, USER_END);                               /* 一去不复返，exit/fault 回着陆点 */
}

/* ---- 58.0-A：完整 execve —— 在当前进程用户区装载一个新 ELF 并替换镜像 ----
 * 与 run_userprog 的区别：execve 从 EL0 的 SVC 现场进入，成功后**不返回原程序**
 * （靠改写陷阱帧 f 的 ELR/SP 实现），保留 pid / 地址空间 / fd 表 / cwd（Unix 语义）。
 *
 * 失败回滚：第一阶段只读 elf_buf 做**全部校验**，任何一项失败都返回 0 且**不碰用户区**，
 * 原程序现场完好；全部通过后才进入第二阶段写用户区（写阶段只依赖已校验数据，不会失败）。
 * 返回新 entry（必在 USER_BASE..USER_END，非 0）；失败返回 0。 */
/* 前向声明（定义在进程子系统）：当前生效的用户 L3 表物理址。
   execve 必须把新镜像的权限写进"当前生效"的表——子进程有自己的 L3，写全局
   l3_user 会导致子取指 fault（与第57轮 fork 踩过的 UXN 坑同源）。 */
static u64 proc_active_l3(void);

/* 和 fill_pt 同语义，但把用户区 PTE 写进当前生效的 L3 表（pid=1=全局，子进程=独立表）。
   内核半仍写全局 l3_kern（所有进程共享）。 */
static void fill_pt_active(u64 start, u64 end, u64 prot)
{
    start &= ~(SZ_4K - 1);
    end = (end + SZ_4K - 1) & ~(SZ_4K - 1);
    u64 *tbl = (u64 *)proc_active_l3();
    for (u64 a = start; a < end; a += SZ_4K) {
        if (a >= 0x40200000UL && a < 0x40400000UL)
            tbl[(a & (SZ_2M - 1)) >> 12] = a | prot;
        else
            l3_kern[(a & (SZ_2M - 1)) >> 12] = a | prot;
    }
}

static u64 load_elf_current(const char *path, const char *argline)
{
    char rp[128];
    if (!path || !*path) return 0;
    if (path_resolve(path, rp, sizeof rp) < 0) return 0;
    int ino = fs_lookup(rp);
    if (ino < 0) return 0;
    int n = fs_readfile(ino, elf_buf, sizeof elf_buf);
    if (n < 64) return 0;

    struct elf64_ehdr *eh = (struct elf64_ehdr *)elf_buf;
    /* 68.0-elf：与 run_userprog 共用同一套 ELF64 校验（失败静默回滚） */
    if (elf_validate(elf_buf, n, 0) < 0) return 0;
    if (!uargs_fit(rp, argline)) return 0;

    /* ---- 阶段一：校验所有 PT_LOAD 段（只读，不写用户区）---- */
    for (int i = 0; i < eh->phnum; i++) {
        struct elf64_phdr *ph = (struct elf64_phdr *)(elf_buf + eh->phoff + (u64)i * eh->phentsize);
        if (ph->type != PT_LOAD) continue;
        if (ph->vaddr < USER_BASE ||
            ph->vaddr + ph->memsz > USER_END - EL0_STACK_RESERVE ||
            ph->vaddr + ph->memsz < ph->vaddr) return 0;
        if (ph->filesz > ph->memsz) return 0;
        if (ph->offset > (u64)n || ph->filesz > (u64)n - ph->offset) return 0;
    }

    /* ---- 阶段二：全部校验通过，开始覆盖当前用户区 ---- */
    /* pid1 用全局 l3_user，恒等映射即可；子进程有自己的 l3，不能再用
       “VA=PA”覆盖，否则会把子进程私有页替换成父/全局物理页。 */
    int is_child = (proc_active_l3() != (u64)(unsigned long)l3_user);
    u64 *utbl = (u64 *)proc_active_l3();
    if (is_child) {
        /* 先确认每个 PT_LOAD 页都已在子 L3 中映射；缺页则拒绝 exec，
           不允许回退到恒等映射。 */
        for (int i = 0; i < eh->phnum; i++) {
            struct elf64_phdr *ph = (struct elf64_phdr *)(elf_buf + eh->phoff + (u64)i * eh->phentsize);
            if (ph->type != PT_LOAD) continue;
            for (u64 va = ph->vaddr & ~(SZ_4K - 1);
                 va < ((ph->vaddr + ph->memsz + SZ_4K - 1) & ~(SZ_4K - 1)); va += SZ_4K) {
                u64 idx = (va & (SZ_2M - 1)) >> 12;
                if (!(utbl[idx] & PTE_VALID)) return 0;
            }
        }
        /* 临时把已映射页改成 EL1 可写，保留物理地址；装载完再按段权限收紧。 */
        for (u64 va = USER_BASE; va < USER_END; va += SZ_4K) {
            u64 idx = (va & (SZ_2M - 1)) >> 12;
            if (utbl[idx] & PTE_VALID)
                utbl[idx] = (utbl[idx] & PTE_ADDR_MASK) | PROT_USERRW;
        }
    } else {
        fill_pt_active(USER_BASE, USER_END, PROT_USERRW);
    }
    __asm__ volatile("tlbi vmalle1; dsb ish; isb");
    for (int i = 0; i < eh->phnum; i++) {
        struct elf64_phdr *ph = (struct elf64_phdr *)(elf_buf + eh->phoff + (u64)i * eh->phentsize);
        if (ph->type != PT_LOAD) continue;
        u8 *dst = (u8 *)ph->vaddr;
        fs_memcpy(dst, elf_buf + ph->offset, (u32)ph->filesz);
        for (u64 k = ph->filesz; k < ph->memsz; k++) dst[k] = 0;   /* bss 清零 */
        u64 prot = (ph->flags & PF_X) ? PROT_USEREX : PROT_USERRW;
        if (is_child) {
            for (u64 va = ph->vaddr & ~(SZ_4K - 1);
                 va < ((ph->vaddr + ph->memsz + SZ_4K - 1) & ~(SZ_4K - 1)); va += SZ_4K) {
                u64 idx = (va & (SZ_2M - 1)) >> 12;
                utbl[idx] = (utbl[idx] & PTE_ADDR_MASK) | prot;
            }
        } else {
            fill_pt_active(ph->vaddr, ph->vaddr + ph->memsz, prot);
        }
        icache_flush(ph->vaddr, ph->vaddr + ph->memsz);
    }
    __asm__ volatile("tlbi vmalle1; dsb ish; isb");

    /* 参数区：argc / argv[] / 字符串池（与 run_userprog 完全一致的布局） */
    {
        u64 *u = (u64 *)UARGS_ADDR;
        char *pool = (char *)(UARGS_ADDR + 8 * (UARGS_MAX + 1));
        int argc = 0;
        {   int k = 0;
            while (path[k] && k < 63) { pool[k] = path[k]; k++; }
            pool[k] = 0;
            u[1] = (u64)pool; argc = 1; pool += k + 1;
        }
        const char *q = argline;
        while (q && *q && argc < UARGS_MAX) {
            while (*q == ' ') q++;
            if (!*q) break;
            int k = 0;
            while (*q && *q != ' ' && k < 63) pool[k++] = *q++;
            pool[k] = 0;
            u[1 + argc] = (u64)pool;
            argc++;
            pool += k + 1;
        }
        u[0] = (u64)argc;
    }
    return eh->entry;
}

/* SVC 系统调用分发（用户程序 EL0 → EL1）：x8=号，x0/x1=参数，返回值写回 x0 */
/* ---- 阶段8：POSIX 文件接口（fd 表；open 时把整份文件读进内核缓冲，上限 512 字节）---- */
#define NFDS   6
#define NFDBUF 512
static struct { int ino; int used; u32 off; u32 len; } g_fd[NFDS];
static u8 g_fdbuf[NFDS][NFDBUF];

/* ---------------- 第五十五轮：syscall 扩容的用户态对象隔离 ----------------
 * 三条硬约束（都是为让 29 条 golden_behavior.txt 与 test_stage5b_elf.py
 * 33 项判据逐字不变）：
 *  ① cwd：syscall 用**独立的 g_ucwd**，与 shell 的 cwd 彻底隔离；u_resolve
 *     复刻 path_resolve 的规范化但以 g_ucwd 为基准，绝不改 path_resolve 本身。
 *  ② fd：usysfd.c 的新对象从 fd 6 起，历史 g_fd 占 3..5，0/1/2 是 console。
 *     is_ufd_obj 只在「fd 确实指向 pipe 对象」时为真；未 dup2 时 0/1/2 恒
 *     CONSOLE、3..5 恒 FREE，钩子一律不触发，0/3/4 号走原有代码路径。
 *  ③ getdents：fs_list 回调先累积到内核静态 g_dents，再统一拷进用户缓冲，
 *     回调里不直接碰用户指针，避免逐项越界。 */
static char g_dents[2048];   /* g_ucwd 定义前置到 run_userprog 之前（见 elf_buf 区） */

static int u_range_ok(u64 p, u64 n)
{
    return p >= USER_BASE && p <= USER_END && n <= (USER_END - p) && n <= 65536;
}
static int is_ufd_obj(u64 fd)
{
    if (fd >= UFD_MAX) return 0;
    int k = ufd_kind((int)fd);
    return (k == UFD_PIPE_R || k == UFD_PIPE_W);
}

/* ---- 58.0-A：每进程 FD 表 + 全局打开文件描述(OFD)池 ----
 * pid=1 初始进程仍用 kernel.c 的全局 g_fd（老 syscall 逐字不变）；
 * fork 出的子进程 pid>=2 用 g_procfiles[] 里自己的表，共享 g_ofds 池里的 OFD。
 * 定义在进程子系统使用点之前，供 pf_read / svc_dispatch 引用。 */
static struct ofd       g_ofds[FDT_NOFD];
static struct fd_table  g_procfiles[NPROC];

/* ---- 58.0-A：子进程每进程 FD 表的读写辅助 ----
 * OFD 不存文件内容缓冲（省 BSS 且 fork 共享 off 即可）。read 时按 ino 从 fs
 * 重新读进局部缓冲，再按共享 off 切片；OFD.off 由 fdtab 管理、父子共享。 */
static u8 g_pfdbuf[NFDBUF];   /* 子进程 read 的临时文件缓冲 */
static long pf_read(struct fd_table *t, u32 fd, u8 *dst, u32 n)
{
    int oi = fdt_get(t, fd);
    if (oi < 0 || g_ofds[oi].kind != FDT_KIND_FILE) return -1;
    struct ofd *o = &g_ofds[oi];
    int sz = fs_readfile((int)o->ino, g_pfdbuf, NFDBUF);
    if (sz < 0) return -1;
    u32 len = (u32)sz;
    if (o->off > len) o->off = len;
    u32 avail = len - o->off;
    u32 k = n < avail ? n : avail;
    for (u32 i = 0; i < k; i++) dst[i] = g_pfdbuf[o->off + i];
    o->off += k;                       /* 共享偏移推进：fork 后父子看到的下一个读位置一致 */
    return (long)k;
}

/* 以 g_ucwd 为基准规范化路径（复刻 path_resolve，基准换成 g_ucwd） */
static int u_resolve(const char *in, char *out, int cap)
{
    char tmp[288];
    int n;
    if (in && *in == '/') {
        n = (int)fs_strlen(in);
        if (n >= (int)sizeof tmp) return -1;
        fs_memcpy(tmp, in, (u32)n + 1);
    } else {
        int cl = (int)fs_strlen(g_ucwd);
        int il = in ? (int)fs_strlen(in) : 0;
        if (cl + 1 + il >= (int)sizeof tmp) return -1;
        fs_memcpy(tmp, g_ucwd, (u32)cl);
        tmp[cl] = '/';
        fs_memcpy(tmp + cl + 1, in ? in : "", (u32)il + 1);
    }
    int o = 0;
    out[o++] = '/';
    for (int i = 0; tmp[i]; ) {
        int s = i;
        while (tmp[i] && tmp[i] != '/') i++;
        int len = i - s;
        while (tmp[i] == '/') i++;
        if (len == 0 || (len == 1 && tmp[s] == '.')) continue;
        if (len == 2 && tmp[s] == '.' && tmp[s + 1] == '.') {
            if (o > 1) {
                int e = o - 1;
                while (e > 0 && out[e] != '/') e--;
                o = (e == 0) ? 1 : e;
            }
            continue;
        }
        if (o > 1) { if (o + 1 >= cap) return -1; out[o++] = '/'; }
        if (o + len >= cap) return -1;
        fs_memcpy(out + o, tmp + s, (u32)len);
        o += len;
    }
    out[o] = 0;
    return 0;
}

static void fill_ustat(int ino, void *up)
{
    struct ustat st;
    int sz = fs_filesize(ino);   st.size  = (u32)(sz < 0 ? 0 : sz);
    st.ino   = (u32)ino;
    int ty = fs_filetype(ino);   st.type  = (u16)(ty < 0 ? 0 : ty);
    int mo = fs_inode_mode(ino); st.mode  = (u16)(mo < 0 ? 0 : mo);
    int ui = fs_inode_uid(ino);  st.uid   = (u16)(ui < 0 ? 0 : ui);
    st.nlink = 1;
    int mt = fs_inode_mtime(ino);st.mtime = (u32)(mt < 0 ? 0 : mt);
    st._pad  = 0;
    st.wall  = fs_inode_wall(ino);
    fs_memcpy(up, &st, sizeof st);
}

struct dents_ctx { u32 len; u32 cap; int overflow; };
static void dents_cb(const struct dirent *de, int ino, void *arg)
{
    (void)ino;
    struct dents_ctx *c = (struct dents_ctx *)arg;
    u32 nl = fs_strlen(de->name);
    if (c->len + nl + 1 >= c->cap) { c->overflow = 1; return; }
    fs_memcpy(g_dents + c->len, de->name, nl);
    c->len += nl;
    g_dents[c->len++] = '\n';
    g_dents[c->len] = 0;
}

/* 把用户态字符串拷进内核缓冲：先卡指针范围，再找 NUL，最多 max-1 字节。
   第三十六轮修 H3：原实现只校验 uptr 起点，循环读到 uptr+i 会越过 USER_END
   读进内核区。这里额外把读取上限钳在「起点到用户区上界」的剩余字节内。 */
static int u_strcpy(char *dst, u64 uptr, int max)
{
    if (max <= 0) return -1;
    if (uptr < USER_BASE || uptr >= USER_END) return -1;
    u64 room = USER_END - uptr;              /* 用户区内从起点到上界还剩多少字节 */
    int lim = max - 1;
    if ((u64)lim > room) lim = (int)room;
    for (int i = 0; i < lim; i++) {
        char c = ((const char *)uptr)[i];
        dst[i] = c;
        if (!c) return i;
    }
    dst[lim] = 0;
    return lim;
}

/* ============================================================================
 * 第五十七轮：进程模型 —— 合作式多进程 + 每进程独立用户地址空间（演进路线 3.2）
 * ----------------------------------------------------------------------------
 * 设计取舍（全部为保 golden / 老 syscall 逐字不变 / BSS 余量）：
 *  ① 一整套页表里，用户区 0x40200000-0x403FFFFF 由独立 L3 表 l3_user 管，
 *     mmu_init 注释原文："整表复制即换地址空间"。本轮据此给每个 fork 出的
 *     子进程复制一张 L3 表 + 独立物理页池；切换进程 = 把 l2_ram[1] 的表基址
 *     指向对应 L3 + tlbi vmalle1（等价于每进程 TTBR0 的用户半，内核半共用，
 *     KPTI 暂不做——文档 §3.2 步骤①明确允许）。
 *  ② 合作式（非抢占）：子 fork 出来后不自动跑，父显式 wait() 才让出；子 exit()
 *     回父。全程单内核栈，上下文切换 = 800B 异常帧整体拷贝（见 proc.c 单测
 *     第 10 项）—— boot.S 的 SAVE/RESTORE_CTX 一行不改，golden 零扰动。
 *  ③ pid 1 = 初始进程（shell / 首个用户程序），常驻且用全局 l3_user；
 *     fork 出的子进程从 2 起，最多 NPROC-1 个活跃。
 *  ④ 子进程用户物理页从 kmalloc 堆窗口（0x42000000，8MB）分配，页对齐；
 *     每次 run_userprog 装载前无条件回收所有子进程页 → 跨 run 零泄漏，
 *     mmstat 量化。BSS 只多一张 4×~1.2KB 的 proc 表，余量仍充裕。
 * ==========================================================================*/
static struct proc g_procs[NPROC];
/* 58.0-B：调度器平行视图。与 g_procs 按 pid 对齐，只做「谁该跑」的记账/统计，
   不参与异常帧切换（真抢占待独立内核栈后接，见诚实边界）。proc_reset_all 会重置它。 */
static struct scheduler g_sched;
/* 71.0-smp：每 CPU 独立运行队列（纯逻辑见 sched.c/sched.h）。
   默认关闭（g_smp_sched_on=0），仅由 smpsched on 显式启用，老路径零扰动。 */
static struct sched_mq g_mq;
static int    g_smp_sched_on = 0;
static u32    g_cpid = 1;          /* 当前进程 pid（EL0 里正在跑的那个） */
static u64    g_cur_l3 = 0;        /* 当前生效的用户 L3 表物理；0 = 全局 l3_user */
static int    g_proc_active = 0;   /* 是否有用户程序在使用进程模型（wait 让出需要） */

/* ---- LOONG 包管理器内核态状态（纯逻辑见 loong.c）----
   index/db 从 kmalloc 堆分配（各 ~4KB/2KB），不占 .bss —— BSS 余量仅 8KB 是硬约束。
   只在 loong update/install 时用，不参与任何既有路径；开机静默、不进 golden。 */
static struct loong_index *g_loong_idx;      /* 最近一次 update 的包索引（堆） */
static struct loong_db    *g_loong_db;       /* 已安装包记账（堆） */
static struct loong_stats  g_loong_stats;    /* 统计 */
static int                 g_loong_ready;    /* 是否成功 update 过 */
static char                g_loong_host[64] = "127.0.0.1";  /* 源 IP */
static u16                 g_loong_port = 8080;             /* 源端口 */
static enum loong_state    g_loong_state = LST_IDLE;

/* 当前进程的文件表：pid=1 返回 0（调用方走老 g_fd 路径），否则返回该 proc 的表。
   返回 0 是刻意的哨兵——svc_dispatch 用它决定走老路径还是每进程路径。 */
static struct fd_table *proc_cur_files(void)
{
    if (g_cpid == 1) return 0;
    for (int i = 0; i < NPROC; i++)
        if (g_procs[i].state != P_FREE && g_procs[i].pid == g_cpid)
            return g_procs[i].files;
    return 0;
}

/* ---- 67.0-sec：每进程身份（阶段5 DAC 下沉到 EL0 syscall）----
 * shell_uid 是 shell 当前身份，run_userprog 启动用户程序时成为 pid=1 的 uid；
 * fork 出的子进程继承父 uid 存进 proc.uid。svc_dispatch 每次进入按当前进程
 * uid 调 fs_setuid，退出恢复 shell_uid —— 老 syscall 在 root 下逐字不变，
 * 而非 root 进程的全部 fs 操作自动接受 can_mutate()/FM_PRIVATE 鉴权。 */
static int shell_uid = 0;      /* shell 当前身份（0=root）；su 后同步 fs_setuid */
static u32 g_init_uid = 0;     /* pid=1 用户态进程的 uid */

static int proc_cur_uid(void)
{
    if (g_cpid == 1) return (int)g_init_uid;
    struct proc *p = proc_find(g_procs, NPROC, g_cpid);
    return p ? (int)p->uid : 0;
}

/* 页表项物理地址掩码（低 12 位 + 高位是 flags；恒等映射 VA=PA） */

/* 当前生效的用户区 L3 表基址（物理=虚拟，恒等映射） */
static u64 proc_active_l3(void)
{
    return g_cur_l3 ? g_cur_l3 : (u64)(unsigned long)l3_user;
}

/* 把用户区 L3 切到指定表（0 = 全局 l3_user），随后冲 TLB。
 * l2_ram[1] 管 0x40200000-0x403FFFFF 这一整个 2MB 用户块。 */
static void proc_switch_l3(u64 l3phys)
{
    g_cur_l3 = l3phys;
    l2_ram[1] = (l3phys ? l3phys : (u64)(unsigned long)l3_user) | PTE_VALID | PTE_TABLE;
    __asm__ volatile("tlbi vmalle1; dsb ish; isb");
}

/* 66.0-mp：从 mm 直接取 1 张 4KB 对齐页（无 16B 头、无对齐浪费）。
   原实现 kmalloc(2*4KB) 再取对齐页，每页浪费约 4KB，8MB 堆只够 3 个
   1MB 用户窗口的子进程；改后每子进程 1MB，8MB 堆可容纳全部 7 个子进程。 */
static u64 proc_alloc_page(u64 *raw_out)
{
    void *raw = mm_alloc_page();
    if (!raw) return 0;
    *raw_out = (u64)(unsigned long)raw;
    return *raw_out;
}

/* 释放一个子进程占用的所有页（L3 表 + 用户物理页）+ 58.0-A 的每进程 FD 表。 */
static void proc_release_pages(struct proc *p)
{
    if (!p) return;
    if (p->l3_raw) { mm_free_page((void *)p->l3_raw); p->l3_raw = 0; }
    for (int i = 0; i < p->npages; i++)
        if (p->page_raw[i]) { mm_free_page((void *)p->page_raw[i]); p->page_raw[i] = 0; }
    p->npages = 0;
    p->user_pt = 0;
    if (p->files) {                       /* 58.0-A：释放本进程对 OFD 的所有引用 */
        fdt_destroy(p->files, g_ofds, FDT_NOFD);
        p->files = 0;
    }
}

/* 回收全部子进程页 + 复位进程表（run_userprog 装载前调用，保证跨 run 零泄漏）。
 * 无条件把用户区 L3 切回全局表，避免上一轮的子页表残留生效。 */
static void proc_reset_all(void)
{
    for (int i = 0; i < NPROC; i++) {
        if (g_procs[i].state != P_FREE) proc_release_pages(&g_procs[i]);
    }
    proc_init(g_procs, NPROC);
    sched_init(&g_sched);              /* 58.0-B：跨 run 重置调度视图，零残留 */
    sched_mq_init(&g_mq, SCHED_MAX_CPU); /* 71.0-smp：每核运行队列清零 */
    g_smp_sched_on = 0;
    g_cpid = 1;
    g_init_uid = (u32)shell_uid;       /* 67.0-sec：新用户程序继承 shell 身份 */
    proc_switch_l3(0);
    g_proc_active = 0;
    /* 58.0-A：复位 OFD 池 + 所有每进程 fd 表，保证跨 run 零 FD 泄漏。 */
    fdt_pool_init(g_ofds, FDT_NOFD);
    for (int i = 0; i < NPROC; i++)
        for (u32 fd = 0; fd < FDT_NFD; fd++) g_procfiles[i].slot[fd] = 0;
}

/* 读/写 sp_el0（用户栈指针；异常帧里没有它，需单独保存恢复）。 */
static inline u64 proc_sp_el0(void) { u64 v; __asm__ volatile("mrs %0, sp_el0" : "=r"(v)); return v; }
static inline void proc_set_sp_el0(u64 v) { __asm__ volatile("msr sp_el0, %0" :: "r"(v)); }

/* fork：为当前进程造一个子进程。
 *  - 复制当前用户 L3 表（含父已装载的代码/数据 PTE）到新页；
 *  - 分配独立物理页并逐页拷贝父用户区内容（写时隔离的"全拷贝"简化版）；
 *  - 子进程帧 = 当前 SVC 帧的快照，但 x0=0（子进程 fork 返回 0）。
 *  返回子 pid（父）/ 0（子由 wait 恢复时）/ -1（失败）。
 *  注意：这里只"造"子进程，不切换；真正的切换在父 wait() 里发生。 */
static int do_fork(struct regs *f)
{
    int cpid = proc_alloc(g_procs, NPROC, g_cpid);
    if (cpid < 0) return -1;
    struct proc *c = proc_find(g_procs, NPROC, (u32)cpid);
    c->uid = (u32)proc_cur_uid();      /* 67.0-sec：子进程继承父进程身份 */

    u64 l3raw, l3phys = proc_alloc_page(&l3raw);
    if (!l3phys) { proc_free(c); return -1; }
    u64 parent_l3 = proc_active_l3();
    fs_memcpy((void *)l3phys, (void *)parent_l3, SZ_4K);
    c->l3_raw = l3raw;
    c->user_pt = l3phys;

    /* 复制所有真实映射的用户页（不是只复制前 128KB）。
       父 L3 中未映射的项保持 0；已映射项分配独立物理页并替换物理地址，
       权限位从父 PTE 原样保留（代码段 UXN/PXN 不能丢）。USER 窗口 1MB，
       PROC_NPAGES 正好 256 页；若映射页超过上限则整体失败，不能部分复制后
       让剩余 L3 项继续别名父页。 */
    int copy_failed = 0;
    for (u64 va = USER_BASE; va < USER_END; va += SZ_4K) {
        u64 idx = (va & (SZ_2M - 1)) >> 12;
        u64 parent_pte = ((u64 *)parent_l3)[idx];
        if (!(parent_pte & PTE_VALID)) continue;
        if (c->npages >= (int)PROC_NPAGES) { copy_failed = 1; break; }

        u64 raw, ph = proc_alloc_page(&raw);
        if (!ph) { copy_failed = 1; break; }
        fs_memcpy((void *)ph, (void *)va, SZ_4K);      /* 父用户页 → 子物理页 */
        ((u64 *)l3phys)[idx] = (ph & PTE_ADDR_MASK) | (parent_pte & 0xFFF);
        c->pages[c->npages] = ph;
        c->page_raw[c->npages] = raw;
        c->npages++;
    }
    if (copy_failed) {
       proc_release_pages(c);
        proc_free(c);
        return -1;
    }

    /* 子帧 = 当前 SVC 帧快照。当前帧 ELR 指向 fork 之后的下一条指令，
       所以子从同一位置继续，但 x0=0 → 用户代码里 fork() 返回 0。 */
    fs_memcpy(c->frame, f, EXC_FRAME_SIZE);
    c->frame[0] = 0;                 /* x0 = 0：子进程视角 */
    c->user_sp  = proc_sp_el0();     /* 子继承父的用户栈指针值（内容已隔离） */

    /* 58.0-A：初始化子进程 FD 表。为保零扰动，OFD 池在 run_userprog 装载时
       复位一次（见 proc_reset_all），这里把父的 fd 状态复制进子表。
       - 父是 pid=1（全局 g_fd）：把 g_fd 中 used 的文件 fd 逐个建成 ofd 并
         装进子表；fd0/1/2 建 console。子拿到的是与父"等价打开文件描述"的快照，
         之后父子各自 open/close 互不影响（Unix 语义）。
       - 父是子进程（有自己的 fd_table）：直接 fdt_fork 复制槽位并共享 OFD ref。 */
    {
        int slot = (int)(c - g_procs);
        struct fd_table *ct = &g_procfiles[slot];
        c->files = ct;
        for (u32 i = 0; i < FDT_NFD; i++) ct->slot[i] = 0;
        struct fd_table *parent_files = proc_cur_files();   /* 注意：此刻 g_cpid 仍是父 */
        if (parent_files) {
            fdt_fork(parent_files, ct, g_ofds, FDT_NOFD);   /* 子共享父 OFD（ref++） */
        } else {
            /* 父 = pid=1：用 g_fd 构造子的初始 fd 表 */
            fdt_init(ct, g_ofds, FDT_NOFD);                  /* fd0/1/2 console */
            for (u32 fd = 3; fd < NFDS; fd++) {
                if (g_fd[fd].used) {
                    int oi = fdt_ofd_new_file(g_ofds, FDT_NOFD,
                                              (u32)g_fd[fd].ino, g_fd[fd].len);
                    if (oi >= 0) {
                        g_ofds[oi].off = g_fd[fd].off;       /* 继承当前偏移 */
                        fdt_install(ct, g_ofds, FDT_NOFD, (u32)oi);
                    }
                }
            }
        }
    }

    g_proc_active = 1;
    /* 63.0-pm：抢占模式下，fork 出的子立刻登记进调度视图（RUNNABLE），
       定时器在 EL0 边界按时间片轮转；初始进程 pid=1 在 SYS_preempt 里登记。
       合作模式（默认）保持原状：子不进视图，只有父 wait() 主动让出才切入。 */
    if (g_preempt_on) {
        sched_add(&g_sched, (u32)cpid);
        /* 父进程（当前）须已在视图中且为 RUNNING，抢占才有轮转对象。 */
        if (g_cpid == 1 && !sched_find(&g_sched, 1)) {
            sched_add(&g_sched, 1);
            sched_set_state(&g_sched, 1, S_RUNNING);
            g_sched.current = 1;
        }
    }
    /* 71.0-smp：多核调度开启时，子进程按最少负载原则落到某核 runqueue。 */
    if (g_smp_sched_on) {
        u32 ncpu = (u32)smp_online_count();
        g_mq.ncpu = ncpu ? ncpu : 1;
        sched_mq_place(&g_mq, (u32)cpid);
    }
    return cpid;                     /* 父视角：返回子 pid */
}

/* wait：合作式让出 / 回收僵尸。
 *  - 若已有僵尸子进程：回收其页、写 status、返回子 pid（父继续跑）。
 *  - 若只有 RUN 子进程：当前（父）帧整体存到自己的 proc.frame，
 *    切到子进程 L3 + 子帧 + 子 sp_el0，返回后 boot.S RESTORE 的是子现场，
 *    eret 直接落回子进程 fork 之后（子这次从 wait 恢复时 x0=0，见下）。
 *  - 无子进程：返回 -1。
 *  status_ptr 在让出期间压入等待栈，子 exit 时按栈顶写回退出码。
 *  66.0-mp：原单一全局 g_wait_ptr/g_waiting 在多层 fork（子再 wait 孙）时
 *  会被内层覆盖，导致外层退出码丢失、退出回不到父；改为每级 wait 一条记录的
 *  LIFO 栈（合作式 wait 严格嵌套），支持任意深度的父子等待链。 */
#define WAIT_STACK_N NPROC
static struct { u32 pid; u64 ptr; } g_wait_stk[WAIT_STACK_N];
static int g_wait_sp = 0;
/* 初始进程 pid=1 不占 g_procs 槽（proc_alloc 从 pid=2 起用槽0），其现场单独存。
   本轮支持一层 fork：父恒为 pid=1，子 2..NPROC+1。 */
static u8  g_init_frame[EXC_FRAME_SIZE];
static u64 g_init_sp = 0;

static int do_wait(struct regs *f, u64 status_ptr)
{
    /* 1) 兜底：若已有僵尸子（子异常未走 procexit），在此回收。 */
    int code = 0; u32 dead = 0;
    /* 先找到僵尸并释放它占用的页，再清槽位。proc_reap 会立刻把 pid 清零，
       原来“reap 后再 proc_find(dead)”永远找不到，异常退出子进程的页会泄漏。 */
    struct proc *dp = 0;
    for (int i = 0; i < NPROC; i++)
        if (g_procs[i].state == P_ZOMBIE && g_procs[i].ppid == g_cpid) {
            dp = &g_procs[i]; dead = dp->pid; code = dp->exit_code; break;
        }
    if (dp) {
        proc_release_pages(dp);
        proc_free(dp);
        sched_remove(&g_sched, dead);
        if (g_smp_sched_on) sched_mq_remove(&g_mq, dead);
        if (status_ptr && u_range_ok(status_ptr, 4)) *(u32 *)status_ptr = (u32)code;
        return (int)dead;
    }

    /* 2) 找第一个 RUN 子进程。没有则 -1（等价于 ECHILD）。 */
    struct proc *child = 0;
    for (int i = 0; i < NPROC; i++)
        if (g_procs[i].state == P_RUN && g_procs[i].ppid == g_cpid) { child = &g_procs[i]; break; }
    if (!child) return -1;

    /* 3) 存父现场。pid=1 存独立缓冲；其它 pid 存自己的 proc 槽。 */
    if (g_cpid == 1) {
        fs_memcpy(g_init_frame, f, EXC_FRAME_SIZE);
        g_init_sp = proc_sp_el0();
    } else {
        struct proc *parent = proc_find(g_procs, NPROC, g_cpid);
        if (parent) {
            fs_memcpy(parent->frame, f, EXC_FRAME_SIZE);
            parent->user_sp = proc_sp_el0();
        }
    }
    if (g_wait_sp < WAIT_STACK_N) {
        g_wait_stk[g_wait_sp].pid = g_cpid;
        g_wait_stk[g_wait_sp].ptr = status_ptr;
        g_wait_sp++;
    }

    /* 4) 切到子：L3 表 + 帧 + 用户栈；子恢复后 fork() 视角 x0=0。 */
    /* 58.0-B：子由 RUNNABLE→RUNNING，current 指向子；只有这里才登记调度视图。 */
    sched_add(&g_sched, child->pid);
    sched_set_state(&g_sched, child->pid, S_RUNNING);
    g_sched.current = child->pid;
    g_cpid = child->pid;
    proc_switch_l3(child->user_pt);
    fs_memcpy(f, child->frame, EXC_FRAME_SIZE);
    f->x[0] = 0;
    proc_set_sp_el0(child->user_sp);
    return -2;                       /* 已切到子，调用方勿再写 f->x[0] */
}

/* procexit：子进程体面退出 → 立刻回收自己（reap + 释放页，进程表无残留）
 *  + 切回父进程现场。父此前在 wait() 让出，帧存在 g_init_frame / parent.frame；
 *  恢复它，把 x0 设成子 pid（wait 返回值），退出码写进父 wait 的 status 指针。 */
static void do_procexit(struct regs *f, int code)
{
    u32 me = g_cpid;
    if (me == 1) {                   /* 初始进程不能 procexit，当普通 exit 处理 */
        f->spsr = 0x345; f->elr = (u64)el1_landing; user_running = 0; return;
    }
    struct proc *self = proc_find(g_procs, NPROC, me);
    u32 ppid = self ? self->ppid : 1;

    /* 先写父的 status，再回收自己（回收会清空槽位，之后不能再用 self）。 */
    /* 66.0-mp：栈顶记录「谁在 wait 我」；多层 fork 时子也 wait 孙，
       必须按 pid 精确匹配，不能用单一全局布尔量。 */
    int parent_was_waiting = (g_wait_sp > 0 && g_wait_stk[g_wait_sp - 1].pid == ppid);
    u64 wait_ptr = parent_was_waiting ? g_wait_stk[g_wait_sp - 1].ptr : 0;
    if (parent_was_waiting) g_wait_sp--;
    if (parent_was_waiting && wait_ptr && u_range_ok(wait_ptr, 4)) {
        /* 63.0-pm / 66.0-mp：子 procexit 时当前 L3 是子进程的，&status 是父用户栈
           地址——必须切回真正父进程（ppid）的地址空间再写。多层 fork 下 ppid 可能
           是子进程而非 pid=1，写死 proc_switch_l3(0) 会写进错误的页。 */
        struct proc *wp = (ppid == 1) ? 0 : proc_find(g_procs, NPROC, ppid);
        proc_switch_l3(wp ? wp->user_pt : 0);
        *(u32 *)wait_ptr = (u32)code;
    }
    if (parent_was_waiting) {
        /* 父已让出并等待：释放页后直接清槽，避免 zombie 槽永久占用。 */
        if (self) proc_release_pages(self);
        proc_free(self);
        sched_remove(&g_sched, me);
        if (g_smp_sched_on) sched_mq_remove(&g_mq, me);
    } else {
        /* 父未 wait：保留 P_ZOMBIE 和退出码，等父以后 wait 再回收；
           页可以先释放（子已不再运行）。 */
        if (self) proc_release_pages(self);
        proc_zombie(g_procs, NPROC, me, code);
        sched_remove(&g_sched, me);
        if (g_smp_sched_on) sched_mq_remove(&g_mq, me);
    }

    /* 父没有等待：不能拿 g_init_frame 里上一次的父现场切回去（那可能是
       上一轮 wait 的陈旧帧）。保留 zombie 后回到内核着陆点，后续父进程再
       wait 时可回收；不会把错误现场恢复成“假父进程”。 */
    if (!parent_was_waiting) {
        /* 63.0-pm：抢占模式下子退出不依赖父是否在 wait —— 切到 runqueue
           里下一个就绪进程（通常是父），保留 zombie 供父后续 wait 回收。
           此时子已释放页、sched_remove 自己；父现场在此前被抢占时已存好。 */
        if (g_preempt_on && g_proc_active) {
            struct sched_ent *ne = sched_pick_next(&g_sched);
            if (ne) {
                u32 nx = ne->pid;
                sched_set_state(&g_sched, nx, S_RUNNING);
                g_sched.current = nx;
                g_sched.ctx_switches++;
                if (proc_load_frame(f, nx) == 0) return;   /* eret 落到下一个用户进程 */
            }
        }
        f->spsr = 0x345;
        f->elr = (u64)el1_landing;
        user_running = 0;
        return;
    }

    /* 切回父：L3 + 帧 + 用户栈；父 wait() 返回子 pid。 */
    /* 58.0-B：current 还原为父 pid（pid=1 表外，记为 1）。 */
    g_sched.current = ppid;
    g_cpid = ppid;
    if (ppid == 1) {
        proc_switch_l3(0);
        fs_memcpy(f, g_init_frame, EXC_FRAME_SIZE);
        proc_set_sp_el0(g_init_sp);
    } else {
        struct proc *parent = proc_find(g_procs, NPROC, ppid);
        proc_switch_l3(parent ? parent->user_pt : 0);
        if (parent) {
            fs_memcpy(f, parent->frame, EXC_FRAME_SIZE);
            proc_set_sp_el0(parent->user_sp);
        }
    }
    f->x[0] = (u64)me;
}

/* ============================================================================
 * 第六十三轮 63.0-pm：用户态抢占切换（在 IRQ 的 EL0 边界调用）
 * ----------------------------------------------------------------------------
 * 与 do_wait 合作式切换共用同一套「帧整体拷贝 + L3 换表 + sp_el0」机制，
 * 只是触发点从 SVC(wait) 挪到定时器 IRQ。三点安全保证：
 *   ① 只在 (f->spsr & 0xF)==0（被中断者在 EL0）时调用 → 进程不在内核 fs 临界区，
 *      单块静态 fs scratch 无人占用，无需加锁；
 *   ② 不碰 boot.S 的 SAVE/RESTORE_CTX，异常帧仍是同一条内核栈上的 800B；
 *   ③ 默认关闭（g_preempt_on=0），golden / 桌面 / 压测 / 老用户程序零扰动。
 *
 * 初始进程 pid=1 的现场存 g_init_frame；fork 出的子 2..NPROC+1 存各自 proc.frame。
 * 调度视图 g_sched 在 fork 时就登记（见 do_fork 的 63.0-pm 分支），故轮转可见。
 * ==========================================================================*/
/* 保存「当前异常帧 f」到 g_cpid 对应的现场缓冲。 */
static void proc_save_frame(struct regs *f)
{
    if (g_cpid == 1) {
        fs_memcpy(g_init_frame, f, EXC_FRAME_SIZE);
        g_init_sp = proc_sp_el0();
    } else {
        struct proc *p = proc_find(g_procs, NPROC, g_cpid);
        if (p) {
            fs_memcpy(p->frame, f, EXC_FRAME_SIZE);
            p->user_sp = proc_sp_el0();
        }
    }
}

/* 把 pid 的现场加载到异常帧 f，并切用户 L3 表 + sp_el0。返回 0 表示 pid 不存在。 */
static int proc_load_frame(struct regs *f, u32 pid)
{
    g_cpid = pid;
    if (pid == 1) {
        proc_switch_l3(0);
        fs_memcpy(f, g_init_frame, EXC_FRAME_SIZE);
        proc_set_sp_el0(g_init_sp);
        return 0;
    }
    struct proc *p = proc_find(g_procs, NPROC, pid);
    if (!p) return -1;
    proc_switch_l3(p->user_pt);
    fs_memcpy(f, p->frame, EXC_FRAME_SIZE);
    proc_set_sp_el0(p->user_sp);
    return 0;
}

/* 时间片到期：保存当前 → 轮转选下一个 RUNNING → 切帧。返回 1=真切换 0=无他可选。 */
static int proc_preempt_switch(struct regs *f, int by_yield)
{
    u32 me = g_cpid;
    /* 当前 RUNNING 让出（回 RUNNABLE）；没有实体则放弃。
       yields 只统计主动让出（SYS_yield），定时器抢占走 ctx_switches，二者可区分。 */
    if (sched_set_state(&g_sched, me, S_RUNNABLE) < 0) return 0;
    if (by_yield) g_sched.yields++;

    /* 从「当前槽的下一个」开始轮转，避免 pick_next 又选中刚让出的自己。 */
    struct sched_ent *cur = sched_find(&g_sched, me);
    if (cur) g_sched.next_slot = (u32)((cur - g_sched.ent) + 1) % SCHED_NPROC;
    struct sched_ent *ne = sched_pick_next(&g_sched);
    if (!ne) {                              /* 只剩自己一个就绪者：原样继续 */
        sched_set_state(&g_sched, me, S_RUNNING);
        return 0;
    }
    u32 nx = ne->pid;

    proc_save_frame(f);                     /* ① 存当前现场（含 sp_el0） */
    sched_set_state(&g_sched, nx, S_RUNNING);
    g_sched.current = nx;
    g_sched.ctx_switches++;
    ne->switches++;

    if (proc_load_frame(f, nx) < 0) {       /* ② 目标不存在：回滚到当前 */
        sched_set_state(&g_sched, nx, S_FREE);
        sched_set_state(&g_sched, me, S_RUNNING);
        g_sched.current = me;
        proc_load_frame(f, me);
        return 0;
    }
    return 1;                               /* ③ eret 后落到 nx 的用户态继续点 */
}

static void svc_dispatch_inner(struct regs *f);

/* 67.0-sec：每次 SVC 进入按当前进程身份切换 fs_uid，退出恢复 shell 身份。
 * 这样阶段 5 的 can_mutate / FM_PRIVATE 鉴权对 EL0 用户程序与 fork 子进程
 * 全部生效；root 进程的行为与 66.0-mp 逐字一致。 */
static void svc_dispatch(struct regs *f)
{
    fs_setuid(proc_cur_uid());
    svc_dispatch_inner(f);
    fs_setuid(shell_uid);
}

static void svc_dispatch_inner(struct regs *f)
{
    if (f->x[8] == 0) {                       /* write：两种用法 */
        /* 老接口 write(ptr,len)：x0 落在用户区就当指针（/bin/hello 等老程序靠这个） */
        if (f->x[0] >= USER_BASE) {
            u64 p = f->x[0], len = f->x[1];
            if (p + len < p || p + len > USER_END || len > 65536) {
                uart_puts("\n[run] 用户指针越界，拒绝: p="); uart_puthex(p);
                uart_puts(" len="); uart_puthex(len); uart_puts("\n");
                f->x[0] = (u64)-1;
                return;
            }
            for (u64 i = 0; i < len; i++)
                uart_putc((char)((const u8 *)p)[i]);
            f->x[0] = len;
            return;
        }
        /* POSIX 风格 write(fd,buf,len)：只支持 fd=1/2（串口） */
        {
            u64 fd = f->x[0], p = f->x[1], len = f->x[2];
            /* 第五十五轮：fd 指向 pipe 对象（含 dup2 重定向后的 0/1/2）时走
               usysfd 环形缓冲；未 dup2 时 is_ufd_obj 恒 false，下面原逻辑逐字不变。 */
            if (is_ufd_obj(fd)) {
                if (!u_range_ok(p, len)) { f->x[0] = (u64)-1; return; }
                f->x[0] = (u64)ufd_write((int)fd, (const u8 *)p, (u32)len);
                return;
            }
            if (fd != 1 && fd != 2) {
                /* USER_BASE 上调后，老接口 write(内核地址,len) 会被当成本分支的
                   非法 fd；补回越界指针诊断日志，否则坏程序只静默拿到 -1。*/
                uart_puts("\n[run] 用户指针越界，拒绝: p="); uart_puthex(fd);
                uart_puts("\n");
                f->x[0] = (u64)-1; return;
            }
            if (p < USER_BASE || p + len < p || p + len > USER_END || len > 65536) {
                f->x[0] = (u64)-1; return;
            }
            for (u64 i = 0; i < len; i++)
                uart_putc((char)((const u8 *)p)[i]);
            f->x[0] = len;
            return;
        }
    }
    if (f->x[8] == 2) {                       /* open(path, flags) → fd */
        char pbuf[128], rp[128];
        if (u_strcpy(pbuf, f->x[0], sizeof pbuf) < 0) { f->x[0] = (u64)-1; return; }
        if (path_resolve(pbuf, rp, sizeof rp) < 0)   { f->x[0] = (u64)-1; return; }
        int ino = fs_lookup(rp);
        if (ino < 0) { f->x[0] = (u64)-1; return; }
        struct fd_table *pft = proc_cur_files();      /* 58.0-A：子进程走自己的表 */
        if (pft) {
            /* 67.0-sec：open 即按调用者身份鉴权（私密文件仅属主/root 可读） */
            if ((fs_inode_mode(ino) & FM_PRIVATE) &&
                fs_getuid() != 0 && fs_inode_uid(ino) != fs_getuid()) {
                f->x[0] = (u64)-1; return;
            }
            int sz = fs_filesize(ino);
            if (sz < 0) { f->x[0] = (u64)-1; return; }
            int oi = fdt_ofd_new_file(g_ofds, FDT_NOFD, (u32)ino, (u32)sz);
            if (oi < 0) { f->x[0] = (u64)-1; return; }
            int fd = fdt_install(pft, g_ofds, FDT_NOFD, (u32)oi);
            if (fd < 0) { fdt_ofd_unref(&g_ofds[oi]); f->x[0] = (u64)-1; return; }
            f->x[0] = (u64)fd;
            return;
        }
        int fd = -1;
        for (int i = 3; i < NFDS; i++) if (!g_fd[i].used) { fd = i; break; }
        if (fd < 0) { f->x[0] = (u64)-1; return; }
        int n = fs_readfile(ino, g_fdbuf[fd], NFDBUF);
        if (n < 0) { f->x[0] = (u64)-1; return; }
        g_fd[fd].ino = ino; g_fd[fd].used = 1; g_fd[fd].off = 0; g_fd[fd].len = (u32)n;
        f->x[0] = (u64)fd;
        return;
    }
    if (f->x[8] == 3) {                       /* read(fd, buf, len) */
        u64 fd = f->x[0], p = f->x[1], len = f->x[2];
        /* 第五十五轮：pipe 读端（含 dup2 后的 fd0）走 usysfd；其余逐字不变。 */
        if (is_ufd_obj(fd)) {
            if (!u_range_ok(p, len)) { f->x[0] = (u64)-1; return; }
            f->x[0] = (u64)ufd_read((int)fd, (u8 *)p, (u32)len);
            return;
        }
        {
            struct fd_table *pft = proc_cur_files();   /* 58.0-A：子进程自己的表 */
            if (pft) {
                if (!u_range_ok(p, len)) { f->x[0] = (u64)-1; return; }
                f->x[0] = (u64)pf_read(pft, (u32)fd, (u8 *)p, (u32)len);
                return;
            }
        }
        if (fd < 3 || fd >= NFDS || !g_fd[fd].used) { f->x[0] = (u64)-1; return; }
        if (p < USER_BASE || p + len < p || p + len > USER_END) { f->x[0] = (u64)-1; return; }
        u32 avail = g_fd[fd].len - g_fd[fd].off;
        u32 n = (u32)len < avail ? (u32)len : avail;
        for (u32 i = 0; i < n; i++) ((u8 *)p)[i] = g_fdbuf[fd][g_fd[fd].off + i];
        g_fd[fd].off += n;
        f->x[0] = n;
        return;
    }
    if (f->x[8] == 4) {                       /* close(fd) */
        u64 fd = f->x[0];
        /* 第五十五轮：pipe/被 dup2 的标准流走 usysfd（close(1) 恢复 console）。 */
        if (is_ufd_obj(fd)) {
            f->x[0] = (u64)ufd_close((int)fd);
            return;
        }
        {
            struct fd_table *pft = proc_cur_files();   /* 58.0-A */
            if (pft) { f->x[0] = (u64)fdt_close(pft, g_ofds, FDT_NOFD, (u32)fd); return; }
        }
        if (fd < 3 || fd >= NFDS || !g_fd[fd].used) { f->x[0] = (u64)-1; return; }
        g_fd[fd].used = 0; g_fd[fd].ino = 0; g_fd[fd].off = g_fd[fd].len = 0;
        f->x[0] = 0;
        return;
    }
    if (f->x[8] == 5) {                       /* lseek(fd, off, whence) */
        u64 fd = f->x[0]; long off = (long)f->x[1]; u64 whence = f->x[2];
        {
            struct fd_table *pft = proc_cur_files();   /* 58.0-A */
            if (pft) {
                int oi = fdt_get(pft, (u32)fd);
                if (oi < 0 || g_ofds[oi].kind != FDT_KIND_FILE) { f->x[0] = (u64)-1; return; }
                struct ofd *o = &g_ofds[oi];
                long base = whence == 0 ? 0 : (whence == 1 ? (long)o->off : (long)o->len);
                long npos = base + off;
                if (npos < 0) npos = 0;
                if ((u32)npos > o->len) npos = (long)o->len;
                o->off = (u32)npos;
                f->x[0] = (u64)npos;
                return;
            }
        }
        if (fd < 3 || fd >= NFDS || !g_fd[fd].used) { f->x[0] = (u64)-1; return; }
        long base = whence == 0 ? 0 : (whence == 1 ? (long)g_fd[fd].off : (long)g_fd[fd].len);
        long npos = base + off;
        if (npos < 0) npos = 0;
        if ((u32)npos > g_fd[fd].len) npos = (long)g_fd[fd].len;
        g_fd[fd].off = (u32)npos;
        f->x[0] = (u64)npos;
        return;
    }
    /* ---------------- 第五十五轮：新增 syscall 6~19 ----------------
     * 全部走真实 fs_* 后端 / usysfd 对象层；fs_* 成功返回 ino(>0) 的一律
     * 规整为用户态约定的 0，失败(<0) 规整为 -1；用户指针一律先 u_range_ok。 */
    if (f->x[8] == SYS_getcwd) {
        u64 p = f->x[0], len = f->x[1];
        u32 cl = fs_strlen(g_ucwd);
        if (!u_range_ok(p, len) || (u64)cl + 1 > len) { f->x[0] = (u64)-1; return; }
        fs_memcpy((void *)p, g_ucwd, cl + 1);
        f->x[0] = (u64)cl;
        return;
    }
    if (f->x[8] == SYS_chdir) {
        char pb[128], rp[128];
        if (u_strcpy(pb, f->x[0], sizeof pb) < 0) { f->x[0] = (u64)-1; return; }
        if (u_resolve(pb, rp, sizeof rp) < 0)      { f->x[0] = (u64)-1; return; }
        int ino = fs_lookup(rp);
        if (ino < 0 || !fs_isdir(ino))            { f->x[0] = (u64)-1; return; }
        fs_memcpy(g_ucwd, rp, fs_strlen(rp) + 1);
        f->x[0] = 0;
        return;
    }
    /* 第五十七轮：getpid 返回当前进程 pid。初始进程恒为 1（老程序语义逐字不变，
       只有单进程时 g_cpid 始终=1，test_stage5b 的 pid 判据不受影响）。 */
    if (f->x[8] == SYS_getpid) { f->x[0] = (u64)g_cpid; return; }
    if (f->x[8] == SYS_stat) {
        u64 sp = f->x[1];
        if (!u_range_ok(sp, sizeof(struct ustat))) { f->x[0] = (u64)-1; return; }
        char pb[128], rp[128];
        if (u_strcpy(pb, f->x[0], sizeof pb) < 0) { f->x[0] = (u64)-1; return; }
        if (u_resolve(pb, rp, sizeof rp) < 0)      { f->x[0] = (u64)-1; return; }
        int ino = fs_lookup(rp);
        if (ino < 0)                               { f->x[0] = (u64)-1; return; }
        /* 67.0-sec：私密文件对非属主不可见（与 read 一致） */
        if ((fs_inode_mode(ino) & FM_PRIVATE) &&
            fs_getuid() != 0 && fs_inode_uid(ino) != fs_getuid()) {
            f->x[0] = (u64)-1; return;
        }
        fill_ustat(ino, (void *)sp);
        f->x[0] = 0;
        return;
    }
    if (f->x[8] == SYS_fstat) {
        u64 fd = f->x[0], sp = f->x[1];
        if (!u_range_ok(sp, sizeof(struct ustat))) { f->x[0] = (u64)-1; return; }
        {
            struct fd_table *pft = proc_cur_files();   /* 58.0-A */
            if (pft) {
                int oi = fdt_get(pft, (u32)fd);
                if (oi < 0 || g_ofds[oi].kind != FDT_KIND_FILE) { f->x[0] = (u64)-1; return; }
                fill_ustat((int)g_ofds[oi].ino, (void *)sp);
                f->x[0] = 0;
                return;
            }
        }
        if (fd < 3 || fd >= NFDS || !g_fd[fd].used) { f->x[0] = (u64)-1; return; }
        fill_ustat(g_fd[fd].ino, (void *)sp);
        f->x[0] = 0;
        return;
    }
    if (f->x[8] == SYS_dup) {
        u64 fd = f->x[0];
        {
            struct fd_table *pft = proc_cur_files();   /* 58.0-A */
            if (pft) { f->x[0] = (u64)fdt_dup(pft, g_ofds, FDT_NOFD, (u32)fd); return; }
        }
        if (fd >= UFD_MAX || !is_ufd_obj(fd)) { f->x[0] = (u64)-1; return; }
        f->x[0] = (u64)ufd_dup((int)fd);
        return;
    }
    if (f->x[8] == SYS_dup2) {
        u64 oldfd = f->x[0], newfd = f->x[1];
        {
            struct fd_table *pft = proc_cur_files();   /* 58.0-A */
            if (pft) { f->x[0] = (u64)fdt_dup2(pft, g_ofds, FDT_NOFD, (u32)oldfd, (u32)newfd); return; }
        }
        if (oldfd >= UFD_MAX || newfd >= UFD_MAX || !is_ufd_obj(oldfd)) {
            f->x[0] = (u64)-1; return;
        }
        f->x[0] = (u64)ufd_dup2((int)oldfd, (int)newfd);
        return;
    }
    if (f->x[8] == SYS_pipe) {
        u64 p = f->x[0];
        if (!u_range_ok(p, 8)) { f->x[0] = (u64)-1; return; }
        int fds[2] = { -1, -1 };
        int rr = ufd_pipe(fds);
        if (rr == 0) fs_memcpy((void *)p, fds, 8);
        f->x[0] = (u64)rr;
        return;
    }
    if (f->x[8] == SYS_mkdir || f->x[8] == SYS_unlink ||
        f->x[8] == SYS_creat) {
        char pb[128], rp[128];
        if (u_strcpy(pb, f->x[0], sizeof pb) < 0) { f->x[0] = (u64)-1; return; }
        if (u_resolve(pb, rp, sizeof rp) < 0)      { f->x[0] = (u64)-1; return; }
        int rr;
        if (f->x[8] == SYS_mkdir)       rr = fs_mkdir(rp);
        else if (f->x[8] == SYS_unlink) rr = fs_unlink(rp);
        else                            rr = fs_createfile(rp);
        f->x[0] = (rr < 0) ? (u64)-1 : 0;
        return;
    }
    if (f->x[8] == SYS_rename) {
        char po[128], ro[128], pn[128], rn[128];
        if (u_strcpy(po, f->x[0], sizeof po) < 0) { f->x[0] = (u64)-1; return; }
        if (u_strcpy(pn, f->x[1], sizeof pn) < 0) { f->x[0] = (u64)-1; return; }
        if (u_resolve(po, ro, sizeof ro) < 0)      { f->x[0] = (u64)-1; return; }
        if (u_resolve(pn, rn, sizeof rn) < 0)      { f->x[0] = (u64)-1; return; }
        int rr = fs_rename(ro, rn);
        f->x[0] = (rr < 0) ? (u64)-1 : 0;
        return;
    }
    if (f->x[8] == SYS_kill) {
        u64 pid = f->x[0], sig = f->x[1];
        /* 67.0-sec：按目标进程 uid 做信号鉴权（root 通吃，非 root 仅同 uid）。
           pid=1 保留历史语义：TERM 只回 0 不真杀；pid>=2 查 proc 表存在性与
           uid，鉴权通过同样只回 0（教学版不真杀，避免破坏 wait 退出码链）。 */
        if (sig != USIG_TERM) { f->x[0] = (u64)-1; return; }
        {
            int uid = fs_getuid();
            if (pid == 1) {
                if (uid != 0 && uid != (int)g_init_uid) { f->x[0] = (u64)-1; return; }
            } else {
                struct proc *t = (pid <= (u64)NPROC)
                                 ? proc_find(g_procs, NPROC, (u32)pid) : 0;
                if (!t || t->state != P_RUN) { f->x[0] = (u64)-1; return; }
                if (uid != 0 && (int)t->uid != uid) { f->x[0] = (u64)-1; return; }
            }
        }
        f->x[0] = 0;
        return;
    }
    if (f->x[8] == SYS_getdents) {
        u64 p = f->x[1], len = f->x[2];
        if (!u_range_ok(p, len)) { f->x[0] = (u64)-1; return; }
        char pb[128], rp[128];
        if (u_strcpy(pb, f->x[0], sizeof pb) < 0) { f->x[0] = (u64)-1; return; }
        if (u_resolve(pb, rp, sizeof rp) < 0)      { f->x[0] = (u64)-1; return; }
        int ino = fs_lookup(rp);
        if (ino < 0 || !fs_isdir(ino))            { f->x[0] = (u64)-1; return; }
        g_dents[0] = 0;
        struct dents_ctx c = { 0, (u32)sizeof g_dents, 0 };
        fs_list(ino, dents_cb, &c);
        u32 n = c.len;
        if (n > (u32)len) n = (u32)len;
        fs_memcpy((void *)p, g_dents, n);
        if (n < (u32)len) ((u8 *)p)[n] = 0;   /* 顺手补 NUL（有余量时） */
        f->x[0] = (u64)n;
        return;
    }
    /* 第五十六轮：VFS 专用 syscall 20/21。不动 0~19 号任何分支。 */
    if (f->x[8] == SYS_vfsread) {
        u64 p = f->x[1], len = f->x[2];
        if (!u_range_ok(p, len)) { f->x[0] = (u64)-1; return; }
        char pb[128], rp[128];
        if (u_strcpy(pb, f->x[0], sizeof pb) < 0) { f->x[0] = (u64)-1; return; }
        if (path_resolve(pb, rp, sizeof rp) < 0)   { f->x[0] = (u64)-1; return; }
        int n = vfs_read_path(rp, (u8 *)p, (u32)len);
        f->x[0] = (n < 0) ? (u64)-1 : (u64)n;
        return;
    }
    if (f->x[8] == SYS_vfsinfo) { f->x[0] = (u64)vfs_mount_count(); return; }
    /* ---- 第五十七轮：进程模型 syscall 22~25（不动 0~21 任何分支）---- */
    if (f->x[8] == SYS_fork) {
        int cpid = do_fork(f);
        f->x[0] = (cpid < 0) ? (u64)-1 : (u64)cpid;         /* 父:子pid / -1；子由 wait 恢复时 x0=0 */
        return;
    }
    if (f->x[8] == SYS_wait) {
        u64 sp = f->x[0];                                   /* wait(int *status) */
        if (sp && !u_range_ok(sp, 4)) { f->x[0] = (u64)-1; return; }
        int rr = do_wait(f, sp);
        if (rr == -2) return;                               /* 已切到子进程，帧已被替换，勿写回 */
        f->x[0] = (rr < 0) ? (u64)-1 : (u64)rr;
        return;
    }
    if (f->x[8] == SYS_procexit) {
        do_procexit(f, (int)f->x[0]);                       /* 切回父；父 wait 帧 x0 已被设为子 pid */
        return;
    }
    if (f->x[8] == SYS_execve) {
        /* 58.0-A 完整 execve：path(x0)、打包的参数行(x1，可为 0)。
           校验+加载成功 → 改写陷阱帧 ELR/SP，eret 后直接进入新程序（不返回原程序）；
           失败 → 返回 -1，用户区未动（load_elf_current 阶段一全校验保证回滚）。
           pid / 地址空间 / fd 表 / cwd 全部保留（Unix execve 语义）。 */
        u64 pp = f->x[0], ap = f->x[1];
        char path[128], args[256];
        if (u_strcpy(path, pp, sizeof path) < 0) { f->x[0] = (u64)-1; return; }
        args[0] = 0;
        if (ap && u_strcpy(args, ap, sizeof args) < 0) { f->x[0] = (u64)-1; return; }
        u64 entry = load_elf_current(path, args);
        if (!entry) { f->x[0] = (u64)-1; return; }          /* 失败回滚：原程序继续 */
        /* 成功：改写当前 SVC 陷阱帧，eret 回 EL0 后落在新入口。
           ELR=entry，SP=USER_END（新用户栈顶），SPSR 保持 EL0t（未改），
           x0=argc 无需预设（新程序从 UARGS_ADDR 读参数）。 */
        f->elr = entry;
        f->x[0] = (u64)0;                                   /* 新进程 argc 由参数区提供，x0 归零 */
        proc_set_sp_el0(USER_END);
        return;                                             /* 不写回“成功值”：新程序直接开跑 */
    }
    /* ---- 第五十八轮 58.0-B：调度器 syscall 26/27（不动 0~25 任何分支）---- */
    if (f->x[8] == SYS_yield) {
        /* 63.0-pm：抢占模式下 yield 触发真帧切换（主动让出到下一个就绪进程），
           等价于一次同步抢占；合作模式（默认）保持原记账语义、零扰动。 */
        if (g_preempt_on && g_proc_active) {
            int switched = proc_preempt_switch(f, 1);   /* 主动让出：计 yields */
            /* 切换后 f 已是新进程的现场，绝不能改它的 x0；未切换时 f 仍是自己。 */
            if (!switched) f->x[0] = (u64)g_sched.current;
            return;
        }
        f->x[0] = sched_yield(&g_sched);                   /* 返回新 pid / 0 */
        return;
    }
    if (f->x[8] == SYS_schedstat) {
        u64 p = f->x[0];
        if (!u_range_ok(p, sizeof(struct uschedstat))) { f->x[0] = (u64)-1; return; }
        /* 逐字段写用户缓冲（纯定长结构，20*SCHED_NPROC+16 B）；sched_* 是静态视图，
           不触碰真实帧。66.0-mp：统计字段偏移按 SCHED_NPROC*5 动态计算，不再写死 20。 */
        u32 *out = (u32 *)(unsigned long)p;
        for (u32 i = 0; i < SCHED_NPROC; i++) {
            u32 b = i * 5;
            out[b + 0] = g_sched.ent[i].pid;
            out[b + 1] = g_sched.ent[i].state;
            out[b + 2] = g_sched.ent[i].slice;
            out[b + 3] = g_sched.ent[i].ticks_run;
            out[b + 4] = g_sched.ent[i].switches;
        }
        u32 tail = SCHED_NPROC * 5;
        out[tail + 0] = g_sched.current;
        out[tail + 1] = g_sched.ctx_switches;
        out[tail + 2] = g_sched.slice_expires;
        out[tail + 3] = g_sched.yields;
        f->x[0] = 0;
        return;
    }

    /* ===== 第五十九轮 59.0-A：开发者 API（syscall 28~35，纯转发已有能力）=====
       全部追加在 0~27 之后，golden_behavior.txt 与老 ELF 零扰动。
       用户缓冲一律经 u_range_ok 校验，逐字段写避免 padding 差异。 */
    if (f->x[8] == SYS_clock_gettime) {
        u64 p = f->x[0];                /* struct utime*（16B：sec@0 nsec@8） */
        if (!u_range_ok(p, 16)) { f->x[0] = (u64)-1; return; }
        u64 *out = (u64 *)(unsigned long)p;
        if (f->x[1] == 0) {             /* 墙钟：PL031 真实 Unix 秒 */
            out[0] = rtc_now(); out[1] = 0;
        } else {                        /* 单调：cntpct / freq */
            u64 cyc, fr;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cyc));
            __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(fr));
            if (!fr) { f->x[0] = (u64)-1; return; }
            out[0] = cyc / fr; out[1] = (cyc % fr) * 1000000000ull / fr;
        }
        f->x[0] = 0; return;
    }
    if (f->x[8] == SYS_getrandom) {
        u64 p = f->x[0], n = f->x[1];
        if (!rng_present() || !u_range_ok(p, n) || n == 0) { f->x[0] = (u64)-1; return; }
        f->x[0] = (u64)rng_get((void *)(unsigned long)p, (u32)n); return;
    }
    if (f->x[8] == SYS_uname) {
        u64 p = f->x[0];                /* struct utsname*（64B，4×16） */
        if (!u_range_ok(p, 64)) { f->x[0] = (u64)-1; return; }
        static const char u_sys[16] = "LoongOS";
        static const char u_rel[16] = "59.0-A";
        static const char u_ver[16] = "loong-dev-api";
        static const char u_mach[16] = "aarch64";
        char *o = (char *)(unsigned long)p;
        for (int i = 0; i < 16; i++) { o[i]=u_sys[i]; o[16+i]=u_rel[i]; o[32+i]=u_ver[i]; o[48+i]=u_mach[i]; }
        f->x[0] = 0; return;
    }
    if (f->x[8] == SYS_getppid) {
        u32 me = (u32)g_cpid;
        if (me == 1) { f->x[0] = 0; return; }           /* 根进程的父记为 0 */
        struct proc *cur = proc_find(g_procs, NPROC, me);
        f->x[0] = cur ? (u64)cur->ppid : (u64)-1; return;
    }
    if (f->x[8] == SYS_nanosleep) {
        u64 p = f->x[0];                /* const struct utime* */
        if (!u_range_ok(p, 16)) { f->x[0] = (u64)-1; return; }
        u64 *in = (u64 *)(unsigned long)p;
        u64 sec = in[0], nsec = in[1];
        u64 cyc, fr;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(fr));
        if (!fr) { f->x[0] = (u64)-1; return; }
        if (nsec >= 1000000000ull) { f->x[0] = (u64)-1; return; }
        /* 教学忙等：秒 + 纳秒换算成 cycle；上限 2 秒防恶意长睡卡死 shell */
        if (sec > 2) sec = 2;
        u64 wait = sec * fr + (nsec * fr) / 1000000000ull;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cyc));
        u64 until = cyc + wait;
        for (;;) { __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cyc)); if (cyc >= until) break; __asm__ volatile("nop"); }
        f->x[0] = 0; return;
    }
    if (f->x[8] == SYS_fsstat) {
        u64 p = f->x[0];                /* struct ufsstat*（16B，4×u32） */
        if (!u_range_ok(p, 16)) { f->x[0] = (u64)-1; return; }
        u32 used = 0, total = 0; fs_statfs(&used, &total);
        u32 *o = (u32 *)(unsigned long)p;
        o[0] = used; o[1] = total; o[2] = fs_blocks(); o[3] = 0;
        f->x[0] = 0; return;
    }
    if (f->x[8] == SYS_meminfo) {
        u64 p = f->x[0];                /* struct umeminfo*（16B，4×u32） */
        if (!u_range_ok(p, 16)) { f->x[0] = (u64)-1; return; }
        u32 tp=0, fp=0, ub=0, pb=0, lo=0, ac=0, fc=0, ff=0, bf=0;
        mm_stat(&tp, &fp, &ub, &pb, &lo, &ac, &fc, &ff, &bf);
        u32 *o = (u32 *)(unsigned long)p;
        o[0] = ub; o[1] = pb; o[2] = lo; o[3] = ff;
        f->x[0] = 0; return;
    }
    if (f->x[8] == SYS_uptime) {
        u64 p = f->x[0];                /* struct utime*（16B） */
        if (!u_range_ok(p, 16)) { f->x[0] = (u64)-1; return; }
        u64 cyc, fr;
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cyc));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(fr));
        u64 *out = (u64 *)(unsigned long)p;
        if (!fr) { f->x[0] = (u64)-1; return; }
        out[0] = cyc / fr; out[1] = (cyc % fr) * 1000000000ull / fr;
        f->x[0] = 0; return;
    }
    /* ---- 第六十三轮 63.0-pm：用户态抢占开关（不动 0~35 任何分支）---- */
    if (f->x[8] == SYS_preempt) {
        int on = (int)f->x[0];
        if (on) {
            /* 开启：把当前（pid=1）的 EL0 现场存好并登记为 RUNNING，
               之后 fork 的子会入 RUNNABLE，定时器即可在 EL0 边界轮转。 */
            fs_memcpy(g_init_frame, f, EXC_FRAME_SIZE);
            g_init_sp = proc_sp_el0();
            if (!sched_find(&g_sched, 1)) {
                sched_add(&g_sched, 1);
                sched_set_state(&g_sched, 1, S_RUNNING);
            }
            g_sched.current = 1;
            g_preempt_on = 1;
            f->x[0] = 0;
        } else {
            /* 关闭：从调度视图移除 pid=1，恢复「pid=1 表外」语义（跨 run 零残留）。 */
            sched_remove(&g_sched, 1);
            if (g_smp_sched_on) sched_mq_remove(&g_mq, 1);
            g_preempt_on = 0;
            f->x[0] = 0;
        }
        return;
    }
    /* ===== 第六十七轮 67.0-sec：用户态身份与鉴权（38~42，不动 0~36）===== */
    if (f->x[8] == SYS_getuid || f->x[8] == SYS_geteuid) {
        f->x[0] = (u64)(u32)proc_cur_uid(); return;
    }
    if (f->x[8] == SYS_setuid) {
        u64 want = f->x[0];
        int cur = proc_cur_uid();
        /* 教学版规则：root 可降到任意 uid；非 root 只能设为自己（不可提权）。
           上限 65535 与 fs inode.uid(u16) 对齐。 */
        if (want > 65535u || (cur != 0 && (int)want != cur)) {
            f->x[0] = (u64)-1; return;
        }
        if (g_cpid == 1) g_init_uid = (u32)want;
        else {
            struct proc *p = proc_find(g_procs, NPROC, g_cpid);
            if (!p) { f->x[0] = (u64)-1; return; }
            p->uid = (u32)want;
        }
        fs_setuid((int)want);
        f->x[0] = 0; return;
    }
    if (f->x[8] == SYS_chmod) {
        /* 仅允许改 FM_PRIVATE 位；fs_chmod 内部按 fs_uid 校验属主/root。 */
        u64 want = f->x[1];
        if ((want & ~0x01u) != 0) { f->x[0] = (u64)-1; return; }
        char pb[128], rp[128];
        if (u_strcpy(pb, f->x[0], sizeof pb) < 0) { f->x[0] = (u64)-1; return; }
        if (u_resolve(pb, rp, sizeof rp) < 0)      { f->x[0] = (u64)-1; return; }
        int ino = fs_lookup(rp);
        if (ino < 0 || fs_chmod(ino, (int)want) < 0) { f->x[0] = (u64)-1; return; }
        f->x[0] = 0; return;
    }
    if (f->x[8] == SYS_chown) {
        u64 want = f->x[1];
        if (want > 65535u || fs_getuid() != 0) { f->x[0] = (u64)-1; return; }
        char pb[128], rp[128];
        if (u_strcpy(pb, f->x[0], sizeof pb) < 0) { f->x[0] = (u64)-1; return; }
        if (u_resolve(pb, rp, sizeof rp) < 0)      { f->x[0] = (u64)-1; return; }
        int ino = fs_lookup(rp);
        if (ino < 0 || fs_chown(ino, (int)want) < 0) { f->x[0] = (u64)-1; return; }
        f->x[0] = 0; return;
    }
    if (f->x[8] == 1) {                                    /* exit：体面结束用户程序 */
        g_diag_kind = 4; g_diag_esr = f->esr; g_diag_far = f->far; g_diag_elr = f->elr;
        uart_puts("\n[run] 程序退出 code="); uart_putdec((u32)f->x[0]); uart_puts("\n");
        user_running = 0;
        f->spsr = 0x345;                                   /* 回 EL1h */
        f->elr  = (u64)el1_landing;                        /* 着陆函数重新接管 shell */
        return;
    }
    uart_puts("\n[run] 未知系统调用 x8="); uart_puthex(f->x[8]); uart_puts("（返回-1）\n");
    f->x[0] = (u64)-1;
}

static char *next_word(char **pp);          /* 定义在联网命令那一片，这里先用 */

static void cmd_run(char *a)
{
    char *p = a;
    char *path = next_word(&p);
    run_userprog(path ? path : "", p ? p : "");
}

/* ---------------- EL0 演示（.el0text 独占页） ---------------- */
/* 前向声明：SVC 落地函数（eret 目标，不返回任何人） */
static void __attribute__((noinline)) el1_landing(void);

__attribute__((section(".el0text"), noinline, aligned(4096)))
static void el0_demo(void)
{
    el0_page[0] = 0xAB;                              /* 合法：写自己的页 */
    volatile u64 *kern = (volatile u64 *)0x40080000UL;
    u64 v = *kern;                                   /* 非法：读内核 text(AP=EL1独占) → 权限故障 →
                                                        EL1 转储现场 → ELR+4 自愈 → 回 EL0 继续 */
    (void)v;
    el0_page[1] = (u8)(el0_page[0] + 1);             /* 合法：自愈后确认还活着 → 0xAC */
    __asm__ volatile("svc #0");                      /* 系统调用：体面地退出 EL0 */
    for (;;) { }
}

static void __attribute__((noreturn)) enter_el0_at(u64 elr, u64 sp0)
{
    __asm__ volatile("msr elr_el1, %0"  :: "r"(elr));
    /* ⚠️ 不写 spsr 的话 eret 会带着旧 SPSR 留在 EL1；
       0x340 = EL0t + 开 IRQ + 屏蔽 D/A/F（旧值 0x3c0 连 IRQ 也屏蔽了 → EL0 里死循环
       = 整机挂死；开 IRQ 后 handle_irq 的看门狗才有机会强杀回来）。 */
    __asm__ volatile("msr spsr_el1, %0" :: "r"(0x340UL));
    __asm__ volatile("msr sp_el0, %0"   :: "r"(sp0));
    el0_enter_tick = tick;                           /* 看门狗计时起点 */
    __asm__ volatile("eret");                              /* 一去不复返（SVC/exit/超时 回着陆点） */
    for (;;) { }                                           /* 给编译器兜底：eret 后确实回不来 */
}

static void enter_el0(void)
{
    enter_el0_at((u64)el0_demo, (u64)&el0_stack[4096]);   /* 栈顶 = 专用栈页顶（2026-10-28 起与数据页分离） */
}

/* ---------------- 同步异常处理：转储现场，能自愈就自愈，绝不整机停机 ----------------
 * 第四十六轮稳定性根治（ARM 主用）：
 *   旧实现里 NISV/stage-2 数据中止、熔断、嵌套异常、以及 FIQ/SError 全部走
 *   `for(;;) wfe` 永久停机。真机 ARM 上 NISV 数据中止（MMIO 异常、stage-2 fault、
 *   总线/外设错误）远比 QEMU TCG 频繁 —— 一次就整机死，串口只留一行「停机」，
 *   正是「系统用着用着就死机」的确定性根因（本轮已用 crash abort 稳定复现：
 *   ESR=0x96000010 EC=0x25 ISV=0 FAR=0xdead0000 → 永久 wfe）。
 *   现在统一改为：转储现场 + 计数 + 长跳回 el1_landing 重新接管 shell。
 *   刻意 **不** 对内核态 NISV 做 ELR+4 盲跳（解不出肇事指令，盲跳可能踩得更深），
 *   放弃当前调用栈是更安全的选择：命令丢了可以重敲，系统活着才有意义。 */
static void exc_recover_to_shell(struct regs *f, const char *why)
{
    g_exc_recovered++;
    /* 异常若发生在桌面主循环里，desktop_run() 末尾的正常清理
       （timer_set_wake_hz(10) / g_desktop_active=0）会被整段跳过 →
       硬件唤醒频率残留 1000Hz、抢占被永久抑制（task1 心跳停）。这里统一复位。 */
    timer_set_wake_hz(10);
    g_desktop_active = 0;
    exc_depth = 0;              /* 允许后续异常正常转储 */
    user_running = 0;           /* 异常发生在 EL0 用户程序里时一并放弃 */
    g_diag_kind = 1; g_diag_esr = f->esr; g_diag_far = f->far; g_diag_elr = f->elr;
    exc_uart_only = 1;          /* 恢复提示只走串口，避免图形输出路径嵌套异常 */
    uart_puts("[自愈] "); uart_puts(why);
    uart_puts("：放弃当前栈，回 shell 继续运行\n> ");
    exc_uart_only = 0;
    f->spsr = 0x345;            /* EL1h、D/A/F 屏蔽、IRQ 开（与既有 SVC/EL0 返回一致） */
    f->elr  = (u64)el1_landing;
}

void handle_sync(struct regs *f)
{
    u64 ec = (f->esr >> 26) & 0x3F;

    if (ec == 0x15) {                       /* SVC */
        if ((f->spsr & 0xF) == 0) {         /* 来自 EL0 */
            if (user_running) {             /* 阶段5②：用户程序的系统调用（write/exit） */
                svc_dispatch(f);
                /* 66.0-mp：抢占模式下初始进程 pid=1 的现场存 g_init_frame，必须在它
                   每次 SVC 返回 EL0 前刷新；否则切回 pid=1 时会回到开启抢占那一刻的
                   旧 ELR，重跑此前的 fork 循环 → 重复进程/进程表提前耗尽。子进程
                   的现场已在 proc_save_frame 按真实切换点刷新。 */
                if (g_preempt_on && g_cpid == 1 && user_running) {
                    fs_memcpy(g_init_frame, f, EXC_FRAME_SIZE);
                    g_init_sp = proc_sp_el0();
                }
                /* 系统调用往返 → 看门狗重新计时（2026-10-28 二查补）：计时起点原本只在
                   enter_el0_at 设一次 → "30 秒无系统调用" 实为 "30 秒总时长"，边算边
                   打印的慢程序会被误杀。exit 分支已 user_running=0，重置对它无影响。 */
                el0_enter_tick = tick;
                return;
            }
            /* 阶段2 的 EL0 演示：SVC = 体面退出用户态 */
            uart_puts("\n[el0] 收到 SVC！EL0 已完成任务\n");
            uart_puts("[el0] EL0 页自测: page[0]="); uart_puthex(el0_page[0]);
            uart_puts(" page[1]="); uart_puthex(el0_page[1]);
            uart_puts(" (期望 0xab / 0xac)\n");
            f->spsr = 0x345;                /* 切回 EL1h（保留 D/A/F 屏蔽，开 IRQ） */
            f->elr  = (u64)el1_landing;     /* eret 直达内核着陆函数 */
        } else {                            /* EL1 自己的 SVC：跳过 */
            f->elr += 4;
        }
        return;
    }

    g_exc_sync++;               /* 真正的异常（SVC 是正常系统调用，不计入） */

    g_diag_esr = f->esr; g_diag_far = f->far; g_diag_elr = f->elr; g_diag_kind = 2;
    /* 阶段5②：用户程序跑飞（读内核/写非法地址/取指炸）→ 杀掉回 shell。
       不学 ELR+4 纵容它——那是给内核自愈演示用的，用户代码必须隔离处置 */
    if ((f->spsr & 0xF) == 0 && user_running) {
        uart_puts("\n[run] 用户程序出错(EC=0x"); uart_puthex(ec);
        uart_puts(" FAR="); uart_puthex(f->far); uart_puts(")，杀掉回 shell\n");
        user_running = 0;
        /* 立即回收本轮的进程页/L3/OFD/槽位；抢占/SMP 模式由调度器自行收尾 */
        if (!g_preempt_on && !g_smp_sched_on) proc_reset_all();
        f->spsr = 0x345;
        f->elr  = (u64)el1_landing;
        return;
    }

    /* 连续同址异常熔断：防止「自愈 → 再踩 → 再打印」把屏幕刷爆 */
    static u64 last_far = 0, last_elr = 0;
    static u32 repeat = 0;
    if (f->far == last_far && f->elr == last_elr) repeat++;
    else { last_far = f->far; last_elr = f->elr; repeat = 0; }
    if (repeat >= 6) {
        g_exc_trip++;
        exc_recover_to_shell(f, "同一地址连续 6 次异常（熔断）");
        repeat = 0;            /* 回 shell 后重新计数，避免下一次异常立刻又被熔断 */
        return;
    }

    /* 防重入：异常处理期间再次异常（例如转储本身踩到坏地址）时，
       用最小输出层打印现场并停机，杜绝「自愈→再踩→再打印」无限刷屏。 */
    if (exc_depth) {
        raw_str("\n[嵌套异常] 异常处理器重入，放弃当前栈回 shell\n  ESR=");
        raw_hex(f->esr); raw_str(" FAR="); raw_hex(f->far);
        raw_str(" ELR="); raw_hex(f->elr);
        raw_str(" EC=");  raw_hex(ec); raw_str("\n");
        g_exc_trip++;
        exc_recover_to_shell(f, "异常处理器重入（嵌套异常）");
        return;
    }
    exc_depth = 1;

    /* 先用最小输出层把原始现场打出来：后续转储若再踩坏地址也不丢信息 */
    raw_str("[fault] ESR="); raw_hex(f->esr);
    raw_str(" FAR=");        raw_hex(f->far);
    raw_str(" ELR=");        raw_hex(f->elr);
    raw_str(" EC=");         raw_hex(ec);
    raw_str(" ISV=");        raw_putc((char)('0' + (int)((f->esr >> 24) & 1)));
    raw_str("\n");

    /* 转储只走串口，避开 GOP 帧缓冲滚屏引发的嵌套中止 */
    exc_uart_only = 1;

    uart_puts("\n\n*** 内核异常: ");
    uart_puts(ec_name(ec));
    if (ec == 0x20 || ec == 0x24)          /* 0x20/0x24 = 低 EL 来的取指/数据中止 */
        uart_puts(" [来自 EL0]");
    uart_puts(" ***\n");
    uart_puts("ESR_EL1 = "); uart_puthex(f->esr);
    uart_puts("  (EC=0x");  uart_puthex2((u8)ec); uart_puts(")\n");
    uart_puts("  ISV="); uart_putc((char)('0' + (int)((f->esr >> 24) & 1)));
    if ((f->esr >> 24) & 1) uart_puts(" (指令信息可用)\n");
    else                     uart_puts(" (NISV: 无指令信息, KVM stage-2 常见)\n");
    uart_puts("FAR_EL1 = "); uart_puthex(f->far);
    uart_puts("   ELR_EL1 = "); uart_puthex(f->elr);
    uart_puts("   SPSR = "); uart_puthex(f->spsr); uart_puts("\n");

    uart_puts("现场寄存器:\n");
    for (int i = 0; i < 30; i += 2) {
        uart_puts("  x"); uart_putdec((u32)i);   uart_puts("="); uart_puthex(f->x[i]);
        uart_puts("  x"); uart_putdec((u32)(i+1)); uart_puts("="); uart_puthex(f->x[i+1]);
        uart_puts("\n");
    }
    uart_puts("  x30="); uart_puthex(f->x[30]); uart_puts("\n");

    exc_uart_only = 0;   /* 转储结束，恢复图形输出 */
    exc_depth = 0;       /* 允许下一次异常正常转储 */

    /* ISV=0 的 NISV 中止：ESR 解不出肇事指令，ELR+4 是盲跳。
       第四十六轮起 **不再停机**，改为转储后回 shell（见 exc_recover_to_shell）：
       真机 ARM 上 NISV(MMIO / stage-2 / 总线错误) 远比 TCG 频繁，旧版一次就整机死。
       ⚠️ 保留 2026-11-08 的窄豁免：.el0text 里的 EL0 演示有一条**故意**的
       `ldr x2, [x2]`（读 0x40080000 内核 text）用来演示「异常→自愈→继续」。
       在 TCG 下它同样报 ISV=0 / EC=0x24，但肇事指令是段内固定的 4 字节指令，
       ELR+4 是精确跳过、不是盲跳，必须允许自愈；否则一敲 `el0` 就回 shell、
       演示效果丢失。判据仍极窄：**只有 ELR 落在 .el0text 段内才豁免**。
         - 真机 ARM 的 NISV 来自 EL1 内核 .text → 回 shell，系统继续活着；
         - 用户程序跑飞在更前面的 user_running 分支已被「杀掉回 shell」，走不到这。 */
    int in_el0_text = (f->elr >= (u64)__el0text_start && f->elr < (u64)__el0text_end);
    if (!in_el0_text && ((f->esr >> 24) & 1) == 0 && (ec == 0x24 || ec == 0x25)) {
        g_exc_nisv++;
        exc_recover_to_shell(f, "NISV/stage-2 数据中止（不盲跳 ELR+4）");
    } else if (ec == 0x00 || ec == 0x24 || ec == 0x25 || ec == 0x3C) {
        f->elr += 4;                      /* 肇事指令都是 4 字节，跳过它 */
        g_exc_recovered++;
        uart_puts("[自愈] ELR+4 跳过肇事指令，继续活着\n> ");
    } else {
        exc_recover_to_shell(f, "未知异常类型（不盲跳）");
    }
}

/* FIQ / SError：第四十六轮起不再「报死后停机」。
   boot.S 的 fiq_entry/err_entry 已改为 RESTORE_CTX + eret，这里把异常帧重定向到
   el1_landing 重新接管 shell —— 真机 ARM 上一次 SError（总线/外设错误）不再让整机
   永久睡死。前 3 次给完整现场，之后静默但仍恢复，避免持续性 SError 刷屏。 */
void handle_fatal(struct regs *f)
{
    g_exc_fatal++;
    g_diag_kind = 3; g_diag_esr = f->esr; g_diag_far = f->far; g_diag_elr = f->elr;
    if (g_exc_fatal <= 3) {
        exc_uart_only = 1;              /* 只走串口，避开图形输出路径的嵌套中止 */
        uart_puts("\n*** FATAL: FIQ/SError，已转储并回 shell ***\n");
        uart_puts("ESR="); uart_puthex(f->esr);
        uart_puts(" FAR="); uart_puthex(f->far);
        uart_puts(" ELR="); uart_puthex(f->elr); uart_puts("\n");
        exc_uart_only = 0;
    }
    exc_depth = 0;
    user_running = 0;
    f->spsr = 0x345;
    f->elr  = (u64)el1_landing;
}

/* ---------------- 演示命令 ---------------- */
static void crash_udf(void)   { __asm__ volatile("udf #0"); }
static void crash_brk(void)   { __asm__ volatile("brk #7"); }
static void crash_abort(void) { (void)*(volatile u32 *)0xdead0000UL; }
static void write_text_page(void)
{
    *(volatile u32 *)0x40080000UL = 0xDEADBEEFU;  /* text 是只读页 → 权限违规 → 转储 + 自愈 */
}

/* ================= 阶段5：用户、口令与权限 ================= */

/* 口令参数（盐/迭代数/预计算哈希）统一在 auth_cred.h —— 内核镜像里没有明文口令。
   换口令：改 gen_authhash.c 里的明文 → 跑它 → 把输出哈希粘回 auth_cred.h（见文件头三步）。 */

/* 无 libc 的小串工具：追加字符串/十进制数到缓冲 */
static u32 str_app(char *dst, u32 pos, u32 cap, const char *s)
{
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    dst[pos] = 0;
    return pos;
}
static u32 str_app_dec(char *dst, u32 pos, u32 cap, u32 v)
{
    char t[12];
    int n = 0;
    if (v == 0) t[n++] = '0';
    while (v) { t[n++] = (char)('0' + v % 10); v /= 10; }
    while (n > 0 && pos + 1 < cap) dst[pos++] = t[--n];   /* t 里是低位在前，倒着写回 */
    dst[pos] = 0;
    return pos;
}

/* 读整个文件进 buf（越界返回 -1），口令/身份解析共用 */
static int read_all(const char *path, u8 *buf, u32 cap)
{
    int ino = fs_lookup(path);
    if (ino < 0) return -1;
    return fs_readfile(ino, buf, cap);
}

/* (ptr,len) 与 C 串全等 */
static int eqn(const char *a, u32 alen, const char *b)
{
    for (u32 i = 0; i < alen; i++)
        if (!b[i] || a[i] != b[i]) return 0;
    return b[alen] == 0;
}
static int hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 开机建身份三件套（只在 boot 调一次）：
   /etc/passwd 可读 name:uid；/etc/shadow 私密 name:salthex:hashhex:iter（只存哈希绝不存明文）；
   /home/demo 属主改成 demo（1000）——demo 进去才有权建文件 */
static void auth_init(void)
{
    const char *names[2]   = { "root", "demo" };
    const char *uidstr[2]  = { "0",   "1000" };
    const char *hashes[2]  = { PW_ROOT_HASH, PW_DEMO_HASH };
    char buf[256];
    u32 pos;

    /* /etc/passwd */
    int f = fs_createfile("/etc/passwd");
    if (f >= 0) {
        pos = 0;
        for (int i = 0; i < 2; i++) {
            pos = str_app(buf, pos, sizeof(buf), names[i]);
            pos = str_app(buf, pos, sizeof(buf), ":");
            pos = str_app(buf, pos, sizeof(buf), uidstr[i]);
            pos = str_app(buf, pos, sizeof(buf), "\n");
        }
        fs_setfile(f, (const u8 *)buf, pos);
    }

    /* /etc/shadow：每行 name:盐hex:哈希hex:迭代数 */
    f = fs_createfile("/etc/shadow");
    if (f >= 0) {
        pos = 0;
        char shex[17];
        to_hex(AUTH_SALT, 8, shex);            /* 盐是公开参数，随 shadow 一起存 */
        for (int i = 0; i < 2; i++) {
            /* 哈希 = 预计算常量（auth_cred.h，5 万轮迭代 SHA-256）：内核不保存明文、
               开机也不现算；登录时 shadow_verify 拿用户敲的口令现场算再比对 */
            const char *hhex = hashes[i];
            pos = str_app(buf, pos, sizeof(buf), names[i]);
            pos = str_app(buf, pos, sizeof(buf), ":");
            pos = str_app(buf, pos, sizeof(buf), shex);
            pos = str_app(buf, pos, sizeof(buf), ":");
            pos = str_app(buf, pos, sizeof(buf), hhex);
            pos = str_app(buf, pos, sizeof(buf), ":");
            pos = str_app_dec(buf, pos, sizeof(buf), AUTH_ITER);
            pos = str_app(buf, pos, sizeof(buf), "\n");
        }
        fs_setfile(f, (const u8 *)buf, pos);
        fs_chmod(f, FM_PRIVATE);        /* 私密：非 root/demo 读不到（root 属主，root 恒可读） */
    }

    /* /home/demo 属主 demo */
    int h = fs_mkdir("/home/demo");
    if (h >= 0) fs_chown(h, 1000);
}

/* /etc/passwd：按名字查 uid */
static int passwd_lookup(const char *name, int *uid_out)
{
    u8 buf[256];
    int n = read_all("/etc/passwd", buf, sizeof(buf) - 1);
    if (n < 0) return -1;
    buf[n] = 0;
    u32 p = 0;
    while (p < (u32)n) {
        u32 s = p;
        while (p < (u32)n && buf[p] != '\n') p++;
        u32 c1 = s, lend = p;
        for (u32 j = s; j < lend; j++) if (buf[j] == ':') { c1 = j; break; }
        if (c1 > s && eqn((char *)buf + s, c1 - s, name)) {
            int uid = 0;
            for (u32 j = c1 + 1; j < lend; j++) {
                if (buf[j] < '0' || buf[j] > '9') return -1;
                uid = uid * 10 + (buf[j] - '0');
            }
            if (uid_out) *uid_out = uid;
            return 0;
        }
        if (p < (u32)n) p++;
    }
    return -1;
}

/* /etc/passwd：按 uid 反查名字 */
static int passwd_name_of(int uid, char *out, int cap)
{
    u8 buf[256];
    int n = read_all("/etc/passwd", buf, sizeof(buf) - 1);
    if (n < 0) return -1;
    buf[n] = 0;
    u32 p = 0;
    while (p < (u32)n) {
        u32 s = p;
        while (p < (u32)n && buf[p] != '\n') p++;
        u32 c1 = s, lend = p;
        for (u32 j = s; j < lend; j++) if (buf[j] == ':') { c1 = j; break; }
        if (c1 > s) {
            int v = 0;
            for (u32 j = c1 + 1; j < lend; j++) {
                if (buf[j] < '0' || buf[j] > '9') { v = -1; break; }
                v = v * 10 + (buf[j] - '0');
            }
            if (v == uid) {
                u32 len = c1 - s;
                if (len > (u32)cap - 1) len = (u32)cap - 1;
                for (u32 j = 0; j < len; j++) out[j] = buf[s + j];
                out[len] = 0;
                return 0;
            }
        }
        if (p < (u32)n) p++;
    }
    return -1;
}

/* /etc/shadow：校验 name 的口令 pw。su 里临时以 root 读私密文件（同 Unix setuid su） */
static int shadow_verify(const char *name, const char *pw)
{
    u8 buf[320];
    int save = fs_getuid();
    fs_setuid(0);                       /* 特权读 */
    int n = read_all("/etc/shadow", buf, sizeof(buf) - 1);
    fs_setuid(save);
    if (n < 0) return -1;
    buf[n] = 0;
    u32 p = 0;
    while (p < (u32)n) {
        u32 s = p;
        while (p < (u32)n && buf[p] != '\n') p++;
        u32 lend = p;
        /* 切四段：name:salthex:hashhex:iter（找三个冒号） */
        u32 c2 = 0, c3 = 0, c4 = 0;
        int ncol = 0;
        for (u32 j = s; j < lend; j++) {
            if (buf[j] == ':') {
                ncol++;
                if (ncol == 1) c2 = j;
                else if (ncol == 2) c3 = j;
                else if (ncol == 3) { c4 = j; break; }
            }
        }
        if (ncol == 3 && eqn((char *)buf + s, c2 - s, name)) {
            u32 sl = c3 - c2 - 1, hl = c4 - c3 - 1, il = lend - c4 - 1;
            if (sl != 16 || hl != 64 || il == 0 || il > 6) return -1;
            u32 iter = 0;
            for (u32 j = 0; j < il; j++) {
                int d = hexv(buf[c4 + 1 + j]);
                if (d < 0) return -1;
                iter = iter * 10 + (u32)d;
            }
            u8 salt[8];
            for (u32 j = 0; j < 8; j++) {
                int hi = hexv(buf[c2 + 1 + j * 2]), lo = hexv(buf[c2 + 2 + j * 2]);
                if (hi < 0 || lo < 0) return -1;
                salt[j] = (u8)(hi * 16 + lo);
            }
            u8 h[32];
            char got[65];
            sha256_iter(salt, 8, pw, iter, h);
            to_hex(h, 32, got);
            /* 第五十四轮：常量时间比较，去掉「前几字节猜对就慢一点」的
               时序侧信道（演进路线 3.3）。64 个 hex 字符恒长比对。 */
            return ct_memeq(got, buf + c3 + 1, 64) ? 0 : -1;
        }
        if (p < (u32)n) p++;
    }
    return -1;
}

/* 阻塞读一行（su 的口令提示用）。hidden=1 不回显（防"肩窥"）。
   等待期间 wfi 睡觉——抢占调度照常，worker 心跳不受影响。 */
static void blocking_getline(char *buf, u32 cap, int hidden)
{
    u32 n = 0;
    buf[0] = 0;
    for (;;) {
        char c;
        usb_kbd_poll();                  /* 阶段6①：USB 键盘也往同一个 ring 塞 */
        if (!ring_pop(&c)) { __asm__ volatile("wfi"); continue; }
        if (c == '\r' || c == '\n') {
            buf[n] = 0;
            uart_puts("\n");
            return;
        }
        if (c == '\b' || c == 127) {
            if (n > 0) { n--; if (!hidden) uart_puts("\b \b"); }
            continue;
        }
        if (c >= 32 && c < 127 && n + 1 < cap) {
            buf[n++] = c;
            if (!hidden) uart_putc(c);       /* hidden 时什么都不打 */
        }
    }
}

/* ---------------- 行模式 shell（阶段4：带参数的命令 + 退格） ---------------- */
static char line[160];
static int  linelen;

/* 62.0-ux：命令历史（串口 shell 与图形终端共用，16 条）。
   命令表在文件后面定义，这里先给补全逻辑一个前向声明。 */
struct cmdent { const char *name; void (*fn)(char *); };
static const struct cmdent CMDS[];
static char cwd[128] = "/";         /* 当前目录（62.0-ux：定义提前到补全逻辑） */
/* hist_i=-1 表示正在编辑新行；上/下键在历史与保存的当前行之间切换。 */
#define SHIST_N 16
#define SHIST_LEN 160
static char shist[SHIST_N][SHIST_LEN];
static int  shist_n;
static char shist_cur[SHIST_LEN];

static void shist_copy(char *dst, int cap, const char *src)
{
    int i = 0;
    if (cap <= 0) return;
    while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

void shell_hist_push(const char *s)
{
    if (!s || !*s) return;
    if (shist_n > 0 && fs_strcmp(shist[shist_n - 1], s) == 0) return;
    if (shist_n >= SHIST_N) {
        for (int i = 1; i < SHIST_N; i++)
            shist_copy(shist[i - 1], SHIST_LEN, shist[i]);
        shist_n = SHIST_N - 1;
    }
    shist_copy(shist[shist_n++], SHIST_LEN, s);
}

int shell_hist_prev(const char *cur, char *out, int cap, int *idx)
{
    if (shist_n <= 0) return 0;
    if (*idx < 0) {
        shist_copy(shist_cur, SHIST_LEN, cur);
        *idx = shist_n - 1;
    } else if (*idx > 0) {
        (*idx)--;
    } else {
        return 0;                    /* 已到最早一条 */
    }
    shist_copy(out, cap, shist[*idx]);
    return 1;
}

int shell_hist_next(const char *cur, char *out, int cap, int *idx)
{
    (void)cur;
    if (*idx < 0) return 0;
    (*idx)++;
    if (*idx >= shist_n) {
        *idx = -1;
        shist_copy(out, cap, shist_cur);
    } else {
        shist_copy(out, cap, shist[*idx]);
    }
    return 1;
}

void shell_hist_dump(void)
{
    if (shist_n <= 0) { uart_puts("（暂无历史）\n"); return; }
    for (int i = 0; i < shist_n; i++) {
        uart_puts("  "); uart_putdec((u32)(i + 1));
        uart_puts("  "); uart_puts(shist[i]); uart_puts("\n");
    }
}

/* 62.0-ux：Tab 补全。命令名 + 当前目录文件名；多个候选时打印清单。 */
struct comp_st {
    char prefix[64];
    char names[64][64];
    int  count;
};
static void comp_cb(const struct dirent *de, int ino, void *arg)
{
    struct comp_st *st = (struct comp_st *)arg;
    (void)ino;
    if (st->count >= 64) return;
    int i = 0;
    while (st->prefix[i] && de->name[i] && st->prefix[i] == de->name[i]) i++;
    if (st->prefix[i]) return;       /* 前缀不匹配 */
    int n = 0;
    while (de->name[n] && n < 63) { st->names[st->count][n] = de->name[n]; n++; }
    st->names[st->count][n] = 0;
    st->count++;
}

int shell_complete(const char *lin, char *out, int cap)
{
    int len = 0;
    while (lin[len] && len < SHIST_LEN - 1) len++;
    int ws = len;
    while (ws > 0 && lin[ws] != ' ') ws--;
    if (lin[ws] == ' ') ws++;        /* 落在分隔空格上，前进到词首 */
    const char *word = lin + ws;
    struct comp_st st;
    fs_memset(&st, 0, sizeof st);
    int keep_dir = 0;                /* 绝对路径补全时保留的目录部分长度 */
    int pl = 0;
    while (word[pl] && pl < 63) { st.prefix[pl] = word[pl]; pl++; }

    if (ws == 0) {
        for (const struct cmdent *k = CMDS; k->name; k++) {
            int i = 0;
            while (st.prefix[i] && k->name[i] && st.prefix[i] == k->name[i]) i++;
            if (!st.prefix[i] && st.count < 64) {
                int n = 0;
                while (k->name[n] && n < 63) { st.names[st.count][n] = k->name[n]; n++; }
                st.names[st.count][n] = 0;
                st.count++;
            }
        }
    } else {
        /* 路径补全：/etc/ho → /etc/hostname；不然补当前目录的文件名 */
        int slash = -1;
        for (int i = 0; i < pl; i++) if (st.prefix[i] == '/') slash = i;
        char dirp[128];
        int ino = -1;
        if (slash >= 0) {
            int n = 0;
            if (slash == 0) dirp[n++] = '/';
            else while (n < slash && n < 126) { dirp[n] = word[n]; n++; }
            dirp[n] = 0;
            keep_dir = slash + 1;
            ino = fs_lookup(dirp);
            int base = slash + 1;
            int q = 0;
            while (word[base + q] && q < 63) { st.prefix[q] = word[base + q]; q++; }
            st.prefix[q] = 0;
        } else {
            ino = fs_lookup(cwd);
        }
        if (ino >= 0 && fs_isdir(ino)) fs_list(ino, comp_cb, &st);
    }
    if (st.count <= 0) return 0;
    if (st.count == 1) {
        int n = 0;
        while (n < ws && n < cap - 1) { out[n] = lin[n]; n++; }
        /* 绝对路径补全要保留完整目录部分（/etc/，不只是第一个 /） */
        for (int i = 0; i < keep_dir && n < cap - 1; i++) out[n++] = word[i];
        int j = 0;
        while (st.names[0][j] && n < cap - 1) { out[n++] = st.names[0][j++]; }
        out[n] = 0;
        return 1;
    }
    uart_puts("\n");
    for (int i = 0; i < st.count; i++) {
        uart_puts("  "); uart_puts(st.names[i]); uart_puts("\n");
    }
    uart_puts("> "); uart_puts(lin);
    return st.count;
}

static void cmd_ls(char *a);
static void cmd_cd(char *a);
static void cmd_pwd(char *a);
static void cmd_cat(char *a);
static void cmd_write(char *a);
static void cmd_mkdir(char *a);
static void cmd_rm(char *a);
static void cmd_df(char *a);
static void cmd_whoami(char *a);
static void cmd_su(char *a);
static void cmd_crash(char *a);
static void cmd_mmu(char *a);
static void cmd_tasks(char *a);
static void cmd_el0(char *a);
/* 第五十四轮新命令（定义体在 CMDS 表之前） */
static void cmd_date(char *a);
static void cmd_mmstat(char *a);
static void cmd_mmtest(char *a);
static void cmd_sysctl(char *a);
static void cmd_uptime(char *a);
static void cmd_free(char *a);
static void cmd_version(char *a);
static void ls_cb_long(const struct dirent *de, int ino, void *arg);
static void cmd_help(char *a);
static void cmd_history(char *a);
static void cmd_clear(char *a);
static void cmd_echo(char *a);
static void cmd_touch(char *a);
static void cmd_mv(char *a);
static void cmd_stat(char *a);
static void cmd_wc(char *a);
static void cmd_grep(char *a);
static void cmd_head(char *a);
static void cmd_desktop(char *a);
static void cmd_macdesktop(char *a);
static void cmd_b64out(char *a);
static void cmd_b64in(char *a);

/* ================= kernel bench：内核态微基准 =================
 * 用途：底层优化前后用同一把尺子量（us 越小、MB/s 越大越好）。
 * 只测「纯内核路径」：内存拷贝、帧缓冲清屏/滚动/画字；不测串口（UART 是 115200 的瓶颈）。 */
/* ⚠️ 512B×2：内核 .bss 离 USER_BASE 只剩十几 KB（virtio-blk 队列要 8KB），别把镜像顶穿用户区 */
static u8 bench_a[512] __attribute__((aligned(64)));
static u8 bench_b[512] __attribute__((aligned(64)));

static inline u64 bench_cnt(void) { u64 v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v; }
static inline u64 bench_hz(void)  { u64 v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v; }

static void bench_line(const char *name, u64 bytes, u64 cyc, u64 hz)
{
    uart_puts("  "); uart_puts(name); uart_puts(": ");
    u32 us = (u32)(cyc / (hz / 1000000));            /* 24MHz → 每 us 24 ticks */
    uart_putdec(us); uart_puts(" us");
    if (bytes) {
        u64 mbps = cyc ? (bytes * hz / cyc / (1024u * 1024u)) : 0;
        uart_puts(", "); uart_putdec((u32)mbps); uart_puts(" MB/s");
    }
    uart_puts("\n");
}

static void cmd_bench(char *args)
{
    (void)args;
    u64 hz = bench_hz();
    uart_puts("⚠️ 本命令会清屏并滚动屏幕（测的就是这两个操作），屏幕会花，属正常\n");
    uart_puts("内核微基准 (cntfrq="); uart_putdec((u32)hz); uart_puts("Hz)\n");
    uart_puts("  fb="); uart_puthex((u64)fb_mem);
    uart_puts(" w="); uart_putdec(fb_w); uart_puts(" h="); uart_putdec(fb_h);
    uart_puts(" stride="); uart_putdec(fb_stride);
    uart_puts(" u64ok="); uart_putdec((u32)fb_u64_ok); uart_puts("\n");
    {
        u64 isar = 0;
        __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar));
        uart_puts("  SHA2 扩展="); uart_putdec((u32)((isar >> 4) & 0xF));
        uart_puts("  硬件哈希="); uart_putdec((u32)sha256_hw_enabled());
        uart_puts(" (1=硬件 0=纯C)\n");
    }
    u64 t0, t1;

    /* 0) fs_memset 1MB（格式化/清零路径） */
    t0 = bench_cnt();
    for (int i = 0; i < 2048; i++) fs_memset(bench_a, 0xA5, sizeof bench_a);
    t1 = bench_cnt();
    bench_line("memset 1MB", 1024 * 1024, t1 - t0, hz);

    /* 1) fs_memcpy 1MB（64KB × 16） */
    t0 = bench_cnt();
    for (int i = 0; i < 2048; i++) fs_memcpy(bench_a, bench_b, sizeof bench_a);   /* 2048×512B = 1MB */
    t1 = bench_cnt();
    bench_line("memcpy 1MB", 1024 * 1024, t1 - t0, hz);

    /* 2) 帧缓冲清屏一屏 */
    if (fb_mem) {
        u64 bytes = (u64)fb_w * fb_h * 4;
        t0 = bench_cnt(); fb_clear_all(); t1 = bench_cnt();
        bench_line("fb 清屏 1 屏", bytes, t1 - t0, hz);
    }
    /* 3) 帧缓冲滚动一行 ×8（就是每滚一行要搬多少像素） */
    if (fb_mem) {
        u64 bytes = (u64)fb_w * (fb_h - FONT_H) * 4 * 8;
        t0 = bench_cnt(); for (int i = 0; i < 8; i++) fb_scroll(); t1 = bench_cnt();
        bench_line("fb 滚动 x8", bytes, t1 - t0, hz);
    }
    /* 4) 画 1000 个 ASCII 字形（每轮把光标归零，避免不同位置影响） */
    if (fb_mem) {
        u32 sx = fb_x, sy = fb_y;
        t0 = bench_cnt();
        for (int i = 0; i < 1000; i++) { fb_x = 0; fb_y = 0; fb_draw_cp('A'); }
        t1 = bench_cnt();
        fb_x = sx; fb_y = sy;
        bench_line("fb 画 1000 字符", 1000ull * FONT_W * FONT_H * 4, t1 - t0, hz);
    }
    /* 5) gfx 全屏填充 ×10（桌面壁纸/窗口底色走的同一条路） */
    if (fb_mem) {
        u64 bytes = (u64)fb_w * fb_h * 4 * 10;
        gfx_init((void *)(u64)fb_mem, (int)fb_w, (int)fb_h, (int)fb_stride);
        t0 = bench_cnt();
        for (int i = 0; i < 10; i++)
            gfx_fill((struct gfx_rect){0, 0, (int)fb_w, (int)fb_h},
                     (u32)(0x00102030u + (u32)i));
        t1 = bench_cnt();
        bench_line("gfx 全屏填充 x10", bytes, t1 - t0, hz);

        /* 6) gfx 画 ~1000 个 ASCII 字形（含裁剪与底色） */
        const char *sample = "LoongOS ARM render bench 0123456789 abcdefghijklmnopqrstuvwxyz";
        int slen = (int)fs_strlen(sample);
        int rows = (1000 / (slen > 0 ? slen : 1)) + 1;   /* 17 行 × 60 字 ≈ 1020 */
        u64 gbytes = (u64)rows * (u64)slen * FONT_W * FONT_H * 4;
        t0 = bench_cnt();
        for (int row = 0; row < rows; row++)
            gfx_text(0, row * FONT_H, sample, 0x00FFFFFFu, 0x00000000u);
        t1 = bench_cnt();
        bench_line("gfx 画 ~1000 字符", gbytes, t1 - t0, hz);

        /* 6b) 局部重绘：同样 17 行文字，但裁剪区只有 300x40（模拟终端输入行刷新） */
        t0 = bench_cnt();
        gfx_clip_push((struct gfx_rect){0, 0, 300, 40});
        for (int row = 0; row < rows; row++)
            gfx_text(0, row * FONT_H, sample, 0x00FFFFFFu, 0x00000000u);
        gfx_clip_pop();
        t1 = bench_cnt();
        bench_line("gfx 局部重绘 ~1000 字符", gbytes, t1 - t0, hz);
    }
    /* 7) 口令哈希：一次 5 万轮迭代（等价一次 su 登录的 KDF 成本）
       先空跑一次预热（TCG 首次执行要翻译代码，直接计时会把 JIT 成本算进去）。 */
    {
        static const u8 salt[8] = { 'L','o','o','n','g','S','l','t' };
        u8 hh[32];
        sha256_iter(salt, 8, "loong2026", AUTH_ITER, hh);
        t0 = bench_cnt();
        sha256_iter(salt, 8, "loong2026", AUTH_ITER, hh);
        t1 = bench_cnt();
        u64 us = (t1 - t0) / (hz / 1000000);
        uart_puts("  KDF 5万轮: "); uart_putdec((u32)us); uart_puts(" us (");
        uart_putdec((u32)((50000ull * 1000ull) / (us ? us : 1))); uart_puts(" 轮/ms)\n");
    }
    uart_puts("提示: us 越小越好, MB/s 越大越好\n");
}

/* 第四十五轮：安装盘判定。只有从 ISO 启动时 UEFI stub 才会把 payload.img
 * 读进内存并填 img_addr/img_size；从装好的硬盘启动时这两项为 0。
 * 桌面「安装系统」入口据此只在安装盘出现，装好的系统保持不带安装程序。 */
u64 install_payload_bytes(void)
{
    return install_media_present() ? g_bi->img_size : 0;
}

int install_media_present(void)
{
    return (g_bi && g_bi->magic == BOOTINFO_MAGIC &&
            g_bi->img_addr && g_bi->img_size) ? 1 : 0;
}

static void cmd_disks(char *a)
{
    (void)a;
    /* ⚠️ 无盘这句必须逐字保持：golden_behavior.txt 行为基线按字比对。 */
    if (!vb_present()) { uart_puts("没有可用磁盘（virtio-blk / virtio-scsi / nvme 都未识别）\n"); return; }

    /* 有盘时列出全部可用盘（安装盘可据此选目标硬盘）。blk_disk_count()
       内部会触发 blk_scan_all()，把 virtio-blk / virtio-scsi / nvme 都探一遍。 */
    int nd = blk_disk_count();
    for (int i = 0; i < nd; i++) {
        const char *nm = blk_disk_name(i);
        u64 by = blk_disk_capacity_bytes(i);
        uart_puts("磁盘 "); uart_putdec((u32)i);
        uart_puts(" ("); uart_puts(nm ? nm : "?"); uart_puts("): ");
        uart_putdec((u32)(by / (1024 * 1024))); uart_puts(" MB, ");
        uart_putdec((u32)by); uart_puts(" 字节");
        if (i == 0) uart_puts("  [默认]");
        uart_puts("\n");
    }

    /* 扇区0 诊断仍针对默认盘，输出格式与历史一致（行为基线友好）。 */
    u8 sec[512];
    if (vb_read(0, sec, 1) == 0) {
        uart_puts("  扇区0 前 16 字节: ");
        for (int i = 0; i < 16; i++) { uart_puthex(sec[i]); uart_puts(" "); }
        uart_puts("\n  ");
        int has_sig = 0;
        for (int i = 0; i < 512; i++) if (sec[i]) { has_sig = 1; break; }
        uart_puts(has_sig ? "（非空：可能已有分区/系统）[not-empty]\n" : "（空盘）[empty]\n");
        if (sec[510] == 0x55 && sec[511] == 0xAA) uart_puts("  ✓ 有 MBR 签名\n");
    } else {
        uart_puts("  读扇区 0 失败\n");
    }
}

/* ⚠️ 破坏性测试：写盘最后 8 个扇区再读回比对（不碰前面，安全）*/
static void cmd_disktest(char *a)
{
    (void)a;
    if (!vb_present()) { uart_puts("没有磁盘\n"); return; }
    u64 total = vb_capacity_bytes() / 512;
    u8 w[512], r[512];
    for (int i = 0; i < 512; i++) w[i] = (u8)(i * 7 + 0x5A);
    u64 lba = total - 8;
    if (vb_write(lba, w, 1) != 0) { uart_puts("写失败\n"); return; }
    for (int i = 0; i < 512; i++) r[i] = 0;
    if (vb_read(lba, r, 1) != 0) { uart_puts("读失败\n"); return; }
    int bad = 0;
    for (int i = 0; i < 512; i++) if (r[i] != w[i]) bad++;
    uart_puts("[disktest] LBA "); uart_putdec((u32)lba);
    if (bad == 0) uart_puts(" 写读一致 [ok]\n");
    else {
        uart_puts(" 不一致 [bad] 差异字节 "); uart_putdec((u32)bad); uart_puts("\n");
    }
}

/* ---- 阶段6③：把系统装到硬盘 ----
   做法：写 MBR（p1=ESP FAT / p2=LoongOS 数据区）→ 把 stub 读进内存的 esp.img 原样写进 p1
        → 在我们的分区上用本内核自己的文件系统格式化（不需要 Linux、不需要 FAT 写入代码）。 */
/* 拆出 args 的第一个词；返回指向第二个词的指针（没有则指向空串）。 */
static void inst_split(const char *args, char *w1, int c1, const char **rest)
{
    int i = 0;
    while (*args == ' ') args++;
    while (*args && *args != ' ' && i < c1 - 1) w1[i++] = *args++;
    w1[i] = 0;
    while (*args == ' ') args++;
    *rest = args;
}

static int install_core(int disk);
static void cmd_install(char *args)
{
    if (!vb_present()) {
        uart_puts("[install] FAIL no-disk\n");
        uart_puts("[install] 敲 scsi 看 PCI 设备清单；若显示旧版「扫描总线数=2」，说明在跑旧 ISO，请换最新 loongos.iso\n");
        return;
    }
    if (!install_media_present()) {
        uart_puts("[install] FAIL no-esp-payload\n");
        return;
    }

    /* 参数：install | install yes | install <n> | install <n> yes
       yes = 确认清空；<n> = 目标盘号（省略=0，兼容旧脚本 install yes）。 */
    char w1[16]; const char *rest;
    inst_split(args ? args : "", w1, sizeof w1, &rest);
    int disk = 0, confirm = 0;
    if (w1[0] >= '0' && w1[0] <= '9' && w1[1] == 0) {
        disk = w1[0] - '0';
        if (fs_strcmp(rest, "yes") == 0) confirm = 1;
    } else if (fs_strcmp(w1, "yes") == 0) {
        disk = 0; confirm = 1;
    }

    int nd = blk_disk_count();
    uart_puts("[install] 可用磁盘 "); uart_putdec((u32)nd); uart_puts(" 块：\n");
    for (int i = 0; i < nd; i++) {
        const char *nm = blk_disk_name(i);
        uart_puts("  ["); uart_putdec((u32)i); uart_puts("] ");
        uart_puts(nm ? nm : "?");
        uart_puts("  "); uart_putdec((u32)(blk_disk_capacity_bytes(i) / (1024 * 1024)));
        uart_puts(" MB\n");
    }
    if (nd == 0) { uart_puts("[install] FAIL no-disk\n"); return; }
    if (disk < 0 || disk >= nd) {
        uart_puts("[install] FAIL bad-disk：盘号超出范围，敲 disks 看清单\n");
        return;
    }
    if (!confirm) {
        uart_puts("⚠️ 安装会清空目标磁盘！确认请敲: install ");
        uart_putdec((u32)disk); uart_puts(" yes\n");
        return;
    }
    uart_puts("START-MARK\n");
    (void)install_core(disk);
}

/* 安装核心：MBR + ESP 原样写入 + 数据分区格式化。
   返回值：0 成功，-1 选盘失败，-2 磁盘太小，-3 MBR 写失败，-4 ESP 写失败，-5 格式化失败 */
static int install_core(int disk)
{
    if (blk_select(disk) != 0) { uart_puts("[install] FAIL select-disk\n"); return -1; }
    uart_puts("[install] START 目标磁盘 "); uart_putdec((u32)disk);
    uart_puts(" ("); uart_puts(blk_disk_name(disk)); uart_puts(")\n");

    /* ⚠️ 选盘后 vb_* 门面与 fs_format_disk() 已整体指向目标盘，
       下面所有读写（MBR/ESP/数据分区格式化）都落在选中盘，无需改 fs.c。 */
    u64 total = vb_capacity_sectors();
    u64 img_sec = (g_bi->img_size + 511) / 512;
    u64 esp_lba = 2048;
    u64 p2_lba = esp_lba + ((img_sec + 2047) / 2048) * 2048;   /* 1MB 对齐 */
    if (p2_lba + 8192 > total) {              /* 8192 扇区 = 数据区下限 4MB，文案和判据对齐 */
        uart_puts("磁盘太小：ESP（1MB 偏移 + 镜像按 1MB 对齐）之后还要 ≥4MB 数据区，当前全盘 ");
        uart_putdec((u32)(total / 2048)); uart_puts(" MB\n");
        return -2;
    }
    u64 p2_sec = total - p2_lba;

    /* 1. MBR */
    static u8 mbr[512];
    fs_memset(mbr, 0, sizeof(mbr));
    mbr[446 + 0] = 0x80;                 /* 可启动标志 */
    mbr[446 + 4] = 0xEF;                 /* ESP 分区类型（UEFI 规范值；旧 0x0C=FAT32-LBA 在 QEMU 也认，但不规范） */
    mbr[446 + 8]  = (u8)esp_lba;  mbr[446 + 9]  = (u8)(esp_lba >> 8);
    mbr[446 + 10] = (u8)(esp_lba >> 16); mbr[446 + 11] = (u8)(esp_lba >> 24);
    mbr[446 + 12] = (u8)img_sec; mbr[446 + 13] = (u8)(img_sec >> 8);
    mbr[446 + 14] = (u8)(img_sec >> 16); mbr[446 + 15] = (u8)(img_sec >> 24);
    mbr[462 + 0] = 0x00;
    mbr[462 + 4] = 0x99;                 /* LoongOS 数据分区 */
    mbr[462 + 8]  = (u8)p2_lba;  mbr[462 + 9]  = (u8)(p2_lba >> 8);
    mbr[462 + 10] = (u8)(p2_lba >> 16); mbr[462 + 11] = (u8)(p2_lba >> 24);
    mbr[462 + 12] = (u8)p2_sec; mbr[462 + 13] = (u8)(p2_sec >> 8);
    mbr[462 + 14] = (u8)(p2_sec >> 16); mbr[462 + 15] = (u8)(p2_sec >> 24);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (vb_write(0, mbr, 1) != 0) { uart_puts("[install] FAIL mbr\n"); return -3; }
    uart_puts("[install] MBR-OK\n");

    /* 2. ESP：esp.img 原样拷进去（分 4KB 段，尾部补齐） */
    uart_puts("[install] 写 ESP ");
    uart_putdec((u32)(g_bi->img_size / 1024)); uart_puts(" KB ...\n");
    for (u64 off = 0; off < g_bi->img_size; off += 4096) {
        u64 n = g_bi->img_size - off;
        if (n > 4096) n = 4096;
        u64 sec = (n + 511) / 512;
        if (vb_write(esp_lba + off / 512, (u8 *)g_bi->img_addr + off, (u32)sec) != 0) {
            uart_puts("\n[install] FAIL esp write off="); uart_putdec((u32)off); uart_puts("\n");
            return -4;
        }
    }

    /* 3. 数据分区：用本内核的文件系统格式化 */
    u32 nblk = (u32)(p2_sec / 8);
    uart_puts("[install] 格式化数据分区 块数="); uart_putdec(nblk); uart_puts(" ...\n");
    uart_puts("[install] ESP-OK\n");
    if (fs_format_disk(p2_lba, nblk) != 0) { uart_puts("[install] FAIL format\n"); return -5; }
    uart_puts("[install] FMT-OK\n");

    uart_puts("✅ 安装完成！关机后移除 ISO（光盘），从硬盘启动即可。\n");
    uart_puts("[install] DONE\n");   /* 纯 ASCII 完成标记（测试/脚本认这行） */
    return 0;
}

/* 桌面「安装系统」调用：与 shell 的 install 同一段核心流程，不做第二套实现。 */
int install_run(int disk)
{
    if (!vb_present()) return -10;
    if (!install_media_present()) return -11;
    int nd = blk_disk_count();
    if (nd == 0) return -12;
    if (disk < 0 || disk >= nd) return -13;
    return install_core(disk);
}

static void cmd_scsi(char *a)
{
    (void)a;
    {
        extern int vs_dbg_bdf; extern u32 vs_dbg_id; extern u32 vs_dbg_raw[6];
        uart_puts("[scsi] dbg bdf="); uart_putdec((u32)(vs_dbg_bdf < 0 ? 0 : vs_dbg_bdf));
        uart_puts(" id="); uart_puthex(vs_dbg_id);
        uart_puts(" rawBAR:");
        for (int i = 0; i < 6; i++) { uart_puts(" "); uart_puthex(vs_dbg_raw[i]); }
        uart_puts("\n");
    }
    int r = vs_init();
    uart_puts("[scsi] reinit rc="); uart_putdec((u32)(r < 0 ? -r : r));
    uart_puts(" present="); uart_putdec((u32)vs_present());
    if (vs_present()) { uart_puts(" MB="); uart_putdec((u32)(vs_capacity_bytes() / (1024 * 1024))); }
    uart_puts("\n");
}

/* ---- 阶段9③：virtio-rng 真熵源演示（取 N 字节随机并打印 hex） ---- */
static void cmd_rng(char *a)
{
    u32 n = 32;
    if (a) {
        char *w = next_word(&a);
        if (w) n = 0;
        while (w && *w >= '0' && *w <= '9') { n = n * 10 + (u32)(*w - '0'); w++; }
    }
    if (n < 1) n = 1;
    if (n > 256) n = 256;
    if (!rng_present()) { uart_puts("[rng] 未就绪（内核没有 virtio-rng 设备）\n"); return; }
    u8 buf[256];
    int got = rng_get(buf, n);
    if (got < 0) { uart_puts("[rng] 取熵失败("); uart_putdec((u32)(-got)); uart_puts(")\n"); return; }
    uart_puts("[rng] 取熵 "); uart_putdec((u32)got); uart_puts(" 字节: ");
    for (int i = 0; i < got; i++) uart_puthex2(buf[i]);
    uart_puts("\n");
}

/* ---- 阶段7：联网命令 ---- */
/* 把 p 里的下一个词摘出来（原地截断，返回词尾下一个位置；没有词了返回 0） */
static char *next_word(char **pp)
{
    char *p = *pp;
    while (*p == ' ') p++;
    if (!*p) { *pp = p; return 0; }
    char *w = p;
    while (*p && *p != ' ') p++;
    if (*p) { *p = 0; p++; }
    *pp = p;
    return w;
}

/* net                 初始化网卡驱动（不配 IP）
   net dhcp            走 DHCP 拿 IP
   net static <ip> [掩码] [网关]   手配
   net list            列出全部网卡（型号 / PCI / MAC / 链路 / 活动）
   net select <序号>   切换到指定网卡为活动卡
   net auto            重新自动选「链路 up」的卡为活动卡 */
static void cmd_net(char *args)
{
    char *a = args;
    char *sub = next_word(&a);
    if (!sub) { net_init_driver(); return; }
    if (fs_strcmp(sub, "list") == 0) { nic_list_print(); return; }
    if (fs_strcmp(sub, "auto") == 0) {
        nic_select_default();
        net_rebind_active();
        return;
    }
    if (fs_strcmp(sub, "select") == 0) {
        char *idxs = next_word(&a);
        if (!idxs) { uart_puts("用法: net select <序号>（序号见 net list）\n"); return; }
        int idx = 0, ok = 1;
        for (char *p = idxs; *p; p++) {
            if (*p < '0' || *p > '9') { ok = 0; break; }
            idx = idx * 10 + (*p - '0');
        }
        if (!ok) { uart_puts("序号必须是数字（见 net list）\n"); return; }
        if (nic_select(idx) != 0) { uart_puts("选择失败：序号无效或该卡未初始化\n"); return; }
        net_rebind_active();
        return;
    }
    /* dhcp/static/未知子命令：仅在「还没有活动网卡」时才做一次驱动初始化。
       ⚠️ 绝不能无条件调 net_init_driver()：它内部的 nic_select_default() 会把
       用户刚用 `net select <idx>` 选中的活动卡重置回默认卡，使切卡静默失效
       （阶段10 验收点 4 曾因此「假通过」：DHCP/ping 其实仍跑在 0 号 virtio 上）。 */
    if (!nic_active_present()) net_init_driver();
    if (fs_strcmp(sub, "dhcp") == 0) { net_dhcp(); return; }
    if (fs_strcmp(sub, "static") == 0) {
        char *ip  = next_word(&a);
        char *mks = next_word(&a);
        char *gw  = next_word(&a);
        if (!ip) { uart_puts("用法: net static <ip> [掩码] [网关]\n"); return; }
        net_static_config(ip, mks, gw);
        return;
    }
    uart_puts("用法: net | net dhcp | net static <ip> [掩码] [网关] | net list | net select <序号> | net auto\n");
}

static void cmd_ifconfig(char *args) { (void)args; net_ifconfig_print(); }

/* cpu —— 看多核状态：在线标记 + IPI 命中 + 完成任务数 + 上次任务耗时。
   从核已不开周期定时器（避免空转烧核），故不再看 tick，改看这些真实指标。 */
static void cmd_cpu(char *args)
{
    (void)args;
    uart_puts("本核 MPIDR.aff0="); uart_putdec((u32)smp_cpu_id());
    uart_puts("  在线核数="); uart_putdec((u32)smp_online_count());
    uart_puts("  PSCI="); uart_puts(smp_no_conduit ? "无conduit" : "ok"); uart_puts("\n");
    for (int i = 0; i < 4; i++) {
        uart_puts("  cpu"); uart_putdec((u32)i);
        uart_puts(smp_online[i] ? "  在线  " : "  未启动");
        uart_puts("  IPI="); uart_putdec((u32)smp_ipi_hits[i]);
        uart_puts("  任务="); uart_putdec((u32)smp_jobs_done[i]);
        uart_puts("  上次周期="); uart_putdec((u32)smp_work_cycles[i]); uart_puts("\n");
    }
}

/* smpsched —— 71.0-smp 每 CPU 独立运行队列观测 / 均衡 / 迁移控制。
   用法：smpsched [on|off|balance|migrate <pid> <cpu>]
   刻意不写进 help 文本 / 不进行为基线命令集（与 smpwork 一致）。 */
static void cmd_smpsched(char *args)
{
    char *p = args;
    while (p && *p == ' ') p++;
    if (p && *p) {
        char word[16];
        int n = 0;
        while (*p && *p != ' ' && n < 15) word[n++] = *p++;
        word[n] = 0;
        while (*p == ' ') p++;
        u32 a = 0, b = 0;
        while (*p >= '0' && *p <= '9') { a = a * 10 + (u32)(*p - '0'); p++; }
        while (*p == ' ') p++;
        while (*p >= '0' && *p <= '9') { b = b * 10 + (u32)(*p - '0'); p++; }

        if (word[0] == 'o' && word[1] == 'n' && word[2] == 0) {
            u32 nc = (u32)smp_online_count();
            sched_mq_init(&g_mq, nc ? nc : 1);
            g_smp_sched_on = 1;
            uart_puts("[smps] 多核调度已开启，运行队列="); uart_putdec(g_mq.ncpu);
            uart_puts(" 核\n");
        } else if (word[0] == 'o' && word[1] == 'f' && word[2] == 'f' && word[3] == 0) {
            g_smp_sched_on = 0;
            uart_puts("[smps] 多核调度已关闭（回到 70.0 单核路径）\n");
        } else if (word[0] == 'b') {
            int moved = sched_mq_balance(&g_mq);
            uart_puts("[smps] balance: ");
            uart_puts(moved ? "已迁移 1 个 RUNNABLE 到最闲核" : "无需迁移");
            uart_puts("\n");
        } else if (word[0] == 'm') {
            int rc = sched_mq_migrate(&g_mq, a, b);
            uart_puts("[smps] migrate "); uart_putdec(a);
            uart_puts(" -> cpu"); uart_putdec(b);
            uart_puts(rc == 0 ? " OK\n" : " 拒绝（不存在/RUNNING/目标满）\n");
        } else {
            uart_puts("用法: smpsched [on|off|balance|migrate <pid> <cpu>]\n");
        }
        return;
    }
    uart_puts("[smps] 多核调度="); uart_puts(g_smp_sched_on ? "开" : "关");
    uart_puts("  队列核数="); uart_putdec(g_mq.ncpu);
    uart_puts("  迁移="); uart_putdec(g_mq.migrations);
    uart_puts("  均衡="); uart_putdec(g_mq.balances); uart_puts("\n");
    for (u32 c = 0; c < g_mq.ncpu && c < SCHED_MAX_CPU; c++) {
        struct scheduler *rq = &g_mq.rq[c];
        uart_puts("  cpu"); uart_putdec(c);
        uart_puts("  load="); uart_putdec(sched_mq_load(&g_mq, c));
        uart_puts("  cur="); uart_putdec(rq->current);
        uart_puts("  sw="); uart_putdec(rq->ctx_switches);
        uart_puts("  yield="); uart_putdec(rq->yields);
        uart_puts("  exp="); uart_putdec(rq->slice_expires);
        uart_puts("  pid=");
        int any = 0;
        for (u32 i = 0; i < SCHED_NPROC; i++) {
            if (rq->ent[i].state == S_FREE) continue;
            any = 1;
            uart_putdec(rq->ent[i].pid);
            uart_puts(rq->ent[i].state == S_RUNNING ? "(R)" :
                      rq->ent[i].state == S_RUNNABLE ? "(r)" : "(-)");
            uart_putc(' ');
        }
        if (!any) uart_puts("-");
        uart_puts("\n");
    }
}

/* gpt —— 通用 GPT 分区表驱动命令（71.0-gpt）
 * 用法：gpt [show|probe|mount <n>|mkfs <n> yes|create [yes]]
 *   show / 无参：列出 GPT 头摘要与全部有效分区
 *   probe       ：只输出 CRC / 头字段 / 是否从备份恢复
 *   mount <n>   ：把槽位 n 的分区挂到 LoongOS 文件系统
 *   mkfs <n> yes：在槽位 n 分区上格式化 LoongOS 文件系统
 *   create [yes]：在当前盘生成标准 GPT（LBA2048 起 4MB ESP + 数据分区）
 * 刻意不写进 help / golden_behavior.txt，保持行为基线逐字一致。 */
static const char *gpt_type_label(const struct gpt_part *p)
{
    if (gpt_is_esp(p)) return "ESP";
    if (gpt_is_type(p, GPT_TYPE_LOONGOS)) return "LOONGOS";
    if (gpt_is_type(p, GPT_TYPE_LINUX)) return "LINUX";
    if (gpt_is_type(p, GPT_TYPE_BASIC)) return "BASIC";
    return "OTHER";
}

static void cmd_gpt(char *args)
{
    char *p = args;
    while (p && *p == ' ') p++;
    char word[16];
    int n = 0;
    while (p && *p && *p != ' ' && n < 15) word[n++] = *p++;
    word[n] = 0;
    while (p && *p == ' ') p++;
    u32 idx = 0;
    while (p && *p >= '0' && *p <= '9') { idx = idx * 10 + (u32)(*p - '0'); p++; }
    while (p && *p == ' ') p++;

    /* create 走独立路径，不要求盘上已有 GPT */
    if (word[0] == 'c' && word[1] == 'r') {
        if (!p || fs_strcmp(p, "yes") != 0) {
            uart_puts("[gpt] create 将重写 LBA0/1、主备分区数组与备份头（不抹数据区）\n");
            uart_puts("      确认请输入: gpt create yes\n");
            return;
        }
        if (!blk_present()) { uart_puts("[gpt] 无可用磁盘\n"); return; }
        u64 cap = blk_capacity_sectors();
        if (cap < 2048 + 34 + 4096) { uart_puts("[gpt] 磁盘太小\n"); return; }
        u64 esp_lba = 2048;
        u32 esp_sec = 8192;                     /* 4MB ESP，与 install 的 esp.img 同尺寸 */
        u64 data_lba = esp_lba + esp_sec;
        u64 data_sec = (cap - 34) - data_lba;
        int rc = gpt_create(esp_lba, esp_sec, data_lba, data_sec);
        uart_puts("[gpt] create: ");
        if (rc == 0) {
            uart_puts("OK  disk="); uart_puts(blk_name());
            uart_puts("  ESP="); uart_putdec((u32)esp_lba);
            uart_puts(".."); uart_putdec((u32)(esp_lba + esp_sec - 1));
            uart_puts("  DATA="); uart_putdec((u32)data_lba);
            uart_puts(".."); uart_putdec((u32)(data_lba + data_sec - 1));
            uart_puts("\n");
        } else {
            uart_puts("FAIL rc="); uart_putdec((u32)(-rc)); uart_puts("\n");
        }
        return;
    }

    int pr = gpt_probe();
    if (pr != GPT_OK) {
        uart_puts("[gpt] 无有效 GPT: ");
        uart_puts(pr == GPT_ERR_NO_disk ? "no-signature" :
                  pr == GPT_ERR_IO      ? "io-error" :
                  pr == GPT_ERR_HEADER  ? "bad-header" : "crc-error");
        uart_puts("\n");
        return;
    }
    const struct gpt_info *inf = gpt_info_get();

    if (word[0] == 'p') {                       /* probe */
        uart_puts("[gpt] EFI PART rev="); uart_puthex(inf->revision);
        uart_puts(" hdr="); uart_putdec(inf->header_size);
        uart_puts(" entries="); uart_putdec(inf->num_entries);
        uart_puts("x"); uart_putdec(inf->entry_size);
        uart_puts(" crc="); uart_puthex(inf->entries_crc);
        uart_puts(" pmbr="); uart_putdec((u32)inf->protective_mbr);
        uart_puts(" recovered="); uart_putdec((u32)inf->recovered);
        uart_puts(" valid="); uart_putdec((u32)inf->nparts);
        uart_puts("\n");
        return;
    }

    if (word[0] == 'm') {                       /* mount / mkfs */
        struct gpt_part pt;
        int prt = gpt_part((int)idx, &pt);
        if (prt != 0 || gpt_part_sectors(&pt) == 0) {
            uart_puts("[gpt] "); uart_puts(word);
            uart_puts(": 无效分区号 "); uart_putdec(idx); uart_puts("\n");
            return;
        }
        u64 sec = gpt_part_sectors(&pt);
        u64 nb = (sec * GPT_SECTOR) / 4096u;
        if (nb > 32768u) nb = 32768u;           /* fs 位图上限 */

        if (word[1] == 'k') {                   /* mkfs <n> yes */
            if (!p || fs_strcmp(p, "yes") != 0) {
                uart_puts("[gpt] mkfs 会格式化分区 #"); uart_putdec(idx);
                uart_puts("，确认请输入: gpt mkfs "); uart_putdec(idx); uart_puts(" yes\n");
                return;
            }
            int fr = fs_format_disk(pt.first_lba, (u32)nb);
            uart_puts("[gpt] mkfs #"); uart_putdec(idx);
            uart_puts(" LBA="); uart_putdec((u32)pt.first_lba);
            uart_puts(" blocks="); uart_putdec((u32)nb);
            uart_puts(fr == 0 ? " OK\n" : " FAIL\n");
            return;
        }
        int mr = gpt_mount((int)idx);
        uart_puts("[gpt] mount #"); uart_putdec(idx);
        uart_puts(" LBA="); uart_putdec((u32)pt.first_lba);
        uart_puts(" -> ");
        if (mr == 0) {
            uart_puts("OK  blocks="); uart_putdec((u32)nb); uart_puts("\n");
        } else {
            uart_puts("FAIL rc="); uart_putdec((u32)(-mr));
            uart_puts("（分区未格式化或尺寸不匹配）\n");
        }
        return;
    }

    /* show（默认） */
    uart_puts("[gpt] disk="); uart_puts(blk_name());
    uart_puts(" cap="); uart_putdec((u32)inf->disk_cap); uart_puts(" sectors");
    uart_puts("  pmbr="); uart_putdec((u32)inf->protective_mbr);
    uart_puts("  recovered="); uart_putdec((u32)inf->recovered);
    uart_puts("  valid="); uart_putdec((u32)inf->nparts);
    uart_puts("\n");
    for (u32 i = 0; i < inf->num_entries; i++) {
        struct gpt_part pt;
        if (gpt_part((int)i, &pt) != 0) break;
        if (pt.first_lba == 0 && pt.last_lba == 0) continue;   /* 跳过未使用槽位 */
        uart_puts("  #"); uart_putdec(i);
        uart_puts(" "); uart_puts(gpt_type_label(&pt));
        uart_puts("  LBA "); uart_putdec((u32)pt.first_lba);
        uart_puts("..");    uart_putdec((u32)pt.last_lba);
        uart_puts(" (");    uart_putdec((u32)(gpt_part_sectors(&pt) / 2048u));
        uart_puts(" MB) attr="); uart_puthex(pt.attr);
        uart_puts(" ["); uart_puts(pt.name); uart_puts("]\n");
    }
}

/* 71.0-smp B2：从核 EL0 用户态执行验证。
 * 用法：smpel0 [路径]（默认 /home/u71mp.elf）
 * 装载 ELF 到共享用户 L3（与主核 run 相同的校验/装载规则），分派所有在线从核
 * 通过 eret 进入 EL0 执行该用户程序，各核按 MPIDR 使用独立数据槽与栈。
 * 主核不进 EL0，shell 逐字零扰动；不写进 help / 行为基线命令集。 */
static u32 mpworker_ref(u64 cpu)
{
    u32 h = 2166136261u;
    for (int r = 0; r < 16; r++)
        for (int i = 0; i < 24; i++) {
            h ^= (u32)(cpu * 1000u + (u64)i + (u64)r);
            h *= 16777619u;
        }
    return h;
}

static void cmd_smpel0(char *args)
{
    char rp[128];
    const char *path = (args && *args) ? args : "/home/u71mp.elf";
    if (path_resolve(path, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    int ino = fs_lookup(rp);
    if (ino < 0) { uart_puts("没有这个文件: "); uart_puts(rp); uart_puts("\n"); return; }
    int n = fs_readfile(ino, elf_buf, sizeof(elf_buf));
    if (n < 64) { uart_puts("读文件失败或太小\n"); return; }
    struct elf64_ehdr *eh = (struct elf64_ehdr *)elf_buf;
    if (elf_validate(elf_buf, n, 1) < 0) return;

    /* 与 run_userprog 一致：复位进程表并切回全局 l3_user，再装载 ELF 段，
       保证从核通过共享 TTBR0 看到同一份用户代码与权限。 */
    proc_reset_all();
    fill_pt(USER_BASE, USER_END, PROT_USERRW);
    for (int i = 0; i < eh->phnum; i++) {
        struct elf64_phdr *ph = (struct elf64_phdr *)(elf_buf + eh->phoff + (u64)i * eh->phentsize);
        if (ph->type != PT_LOAD) continue;
        if (ph->vaddr < USER_BASE || ph->vaddr + ph->memsz > USER_END - EL0_STACK_RESERVE ||
            ph->vaddr + ph->memsz < ph->vaddr || ph->filesz > ph->memsz ||
            ph->offset > (u64)n || ph->filesz > (u64)n - ph->offset) {
            uart_puts("段地址越界，拒跑\n"); return;
        }
        u8 *dst = (u8 *)ph->vaddr;
        fs_memcpy(dst, elf_buf + ph->offset, (u32)ph->filesz);
        for (u64 k = ph->filesz; k < ph->memsz; k++) dst[k] = 0;
        fill_pt(ph->vaddr, ph->vaddr + ph->memsz,
                (ph->flags & PF_X) ? PROT_USEREX : PROT_USERRW);
        icache_flush(ph->vaddr, ph->vaddr + ph->memsz);
    }
    /* 广播 TLB 失效（IS=inner shareable）：从核通过共享 TTBR0 取指，
       只清主核 TLB 会让从核读到旧的用户页表项（GICv3 拓扑下实测 EL0 取指中止）。 */
    __asm__ volatile("tlbi vmalle1is; dsb ish; isb");

    int online = smp_online_count();
    int done = smp_el0_run((u64)eh->entry, online, 5000);
    uart_puts("[R71] entry="); uart_puthex((u64)eh->entry);
    uart_puts(" online="); uart_putdec((u32)online);
    uart_puts(" done="); uart_putdec((u32)done);
    uart_puts("\n");
    int ok = 1;
    for (int i = 1; i < online; i++) {
        u32 got = (u32)smp_el0_result(i), exp = mpworker_ref((u64)i);
        int good = (got == exp && G_el0.svc[i] > 0 && G_el0.fault[i] == 0);
        if (!good) ok = 0;
        uart_puts("[R71] cpu"); uart_putdec((u32)i);
        uart_puts("="); uart_puthex(got);
        uart_puts(" exp="); uart_puthex(exp);
        uart_puts(" svc="); uart_putdec((u32)G_el0.svc[i]);
        uart_puts(" fault="); uart_puthex(G_el0.fault[i]);
        uart_puts(" ok="); uart_putdec((u32)good);
        uart_puts("\n");
    }
    uart_puts("[R71] "); uart_puts(ok ? "ALL PASS" : "FAIL"); uart_puts("\n");
}

/* smpwork —— 把真实工作分派到多核，量化收益并自校结果。
   单核模式（ncores=1）与多核模式（ncores=全部在线）各跑一遍 FNV 校验和，
   对比耗时；两种模式按固定分区序折叠，结果必须一致（自校）。
   刻意不写进 help 文本 / 不进行为基线命令集。 */
static void cmd_smpwork(char *args)
{
    (void)args;
    extern int  smp_job_run(int type, u32 iters, int ncores_limit);
    extern void smp_job_compute_seq(int type, u32 iters, int ncores_limit);
    extern u32  smp_combine(const u32 *part, int n);
    u32 iters = 4000;                      /* 放大计算量，让加速比可测（工作远大于从核唤醒延迟） */

    int online = smp_online_count();
    uart_puts("[smpw] 在线核数="); uart_putdec((u32)online);
    uart_puts("  工作缓冲="); uart_putdec((u32)SMP_WORK_SZ); uart_puts("B  iters=");
    uart_putdec(iters); uart_puts("\n");

    /* 单核等价参考：主核顺序算所有分区（与多核完全相同的 per-partition 算法），
       折叠后必须与多核一致 —— 这是正确性自校，而非「整段单核全量」另一种算法。 */
    u64 t0, t1;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    smp_job_compute_seq(SMP_JOB_CHK, iters, online);
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t1));
    u32 single = smp_combine((const u32 *)G_job.part, online);
    u64 single_cyc = t1 - t0;
    uart_puts("[smpw] 单核顺序: 结果="); uart_puthex(single);
    uart_puts("  周期="); uart_putdec((u32)single_cyc); uart_puts("\n");

    /* 多核：ncores=online，分区并行（主核算 partition 0，从核算其余） */
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
    smp_job_run(SMP_JOB_CHK, iters, online);
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t1));
    u32 multi = smp_combine((const u32 *)G_job.part, online);
    u64 multi_cyc = t1 - t0;
    uart_puts("[smpw] 多核并行: 结果="); uart_puthex(multi);
    uart_puts("  周期="); uart_putdec((u32)multi_cyc); uart_puts("\n");
    for (int i = 0; i < online; i++) {
        uart_puts("        cpu"); uart_putdec((u32)i);
        uart_puts(" part="); uart_puthex(G_job.part[i]);
        uart_puts(" 周期="); uart_putdec((u32)G_job.cycles[i]); uart_puts("\n");
    }

    /* 自校：单核顺序 == 多核折叠？ */
    if (single == multi) {
        uart_puts("[smpw] 自校 PASS：多核分区结果与单核顺序一致\n");
    } else {
        uart_puts("[smpw] 自校 FAIL：多核="); uart_puthex(multi);
        uart_puts(" 单核="); uart_puthex(single); uart_puts("\n");
    }

    if (G_job.fallback)
        uart_puts("[smpw] 注意：部分从核未响应 SGI，已回退由主核补算（降级为单核）\n");

    if (multi_cyc > 0 && online > 1) {
        uart_puts("[smpw] 加速比 ≈ ");
        u32 ratio_x100 = (u32)((single_cyc * 100ull) / multi_cyc);
        uart_putdec(ratio_x100 / 100); uart_putc('.');
        uart_putdec(ratio_x100 % 100); uart_puts("x\n");
    } else {
        uart_puts("[smpw] 当前仅 1 核在线，无可并行加速（请用 -smp 2/4 启动）\n");
    }
}

/* res —— R 轮资源调配账：把 CPU 唤醒/休眠、tick 频率、内存余量、SMP 在线核数
   一次性打到串口，便于真机核对「桌面空闲是否真省电、tick 是否恒 10Hz」。
   刻意不写进 help 文本 / 不进行为基线命令集：那两处逐字比对会因此失败。 */
static void cmd_res(char *args)
{
    (void)args;
    extern u64 smp_pcpu_tick(int cpu);
    uart_puts("[res ] ==== 系统资源账 ====\n");
    uart_puts("[res ] 软件 tick(10Hz)="); uart_putdec((u32)tick);
    uart_puts("  硬件唤醒="); uart_putdec(g_wake_hz); uart_puts("Hz");
    uart_puts("  分频="); uart_putdec(g_wake_hz / 10);
    uart_puts("  桌面态="); uart_putdec(g_desktop_active); uart_puts("\n");
    uart_puts("[res ] TIMER IRQ 累计="); uart_putdec((u32)g_timer_irqs);
    uart_puts("  桌面 wfi 命中="); uart_putdec((u32)g_wfi_hits);
    uart_puts("  (wfi/IRQ 越高=空闲越省 CPU)\n");
    uart_puts("[res ] 内核上界余量="); uart_putdec((u32)(USER_BASE - (u64)__nvmedma_end));
    uart_puts(" B  .nvmedma_end="); uart_puthex((u64)__nvmedma_end);
    uart_puts("  USER_BASE="); uart_puthex(USER_BASE); uart_puts("\n");
    uart_puts("[res ] SMP 在线:");
    for (int i = 0; i < 4; i++) {
        uart_puts(" cpu"); uart_putdec((u32)i);
        uart_puts(smp_online[i] ? "=Y" : "=N");
    }
    uart_puts("  本核 tick="); uart_putdec((u32)smp_pcpu_tick(0)); uart_puts("\n");
    /* 第四十六轮健康账：异常不再停机，全部落到「回 shell」并在这里可见。
       长稳验收脚本据此区分「系统一直在跑」与「悄悄死过又自愈」。res 刻意不在
       行为基线命令集里，新增输出不影响 golden_behavior.txt 的逐字比对。 */
    uart_puts("[res ] 健康: 同步异常="); uart_putdec(g_exc_sync);
    uart_puts("  自愈/回shell="); uart_putdec(g_exc_recovered);
    uart_puts("  NISV="); uart_putdec(g_exc_nisv);
    uart_puts("  FIQ/SErr="); uart_putdec(g_exc_fatal);
    uart_puts("  熔断="); uart_putdec(g_exc_trip); uart_puts("\n");
    uart_puts("[res ] 时钟跳变截断="); uart_putdec(g_tick_jumps);
    uart_puts("  UART FIFO 收满="); uart_putdec(g_irq_uart_ovf); uart_puts("\n");
    /* 第四十七轮：块读缓存与口令哈希路径（性能回归时一眼看出口径） */
    u32 ch = 0, cm = 0;
    fs_cache_stats(&ch, &cm);
    uart_puts("[res ] 磁盘块缓存: 命中="); uart_putdec(ch);
    uart_puts(" 未命中="); uart_putdec(cm);
    uart_puts("  模式="); uart_puts(fs_is_disk() ? "磁盘" : "内存盘");
    uart_puts("  SHA256="); uart_puts(sha256_hw_enabled() ? "硬件" : "纯C");
    uart_puts("\n");
}

/* tcp get <ip> <端口> —— 连上去读最多 3 秒（80 端口自动发一个 GET，其余当纯读，比如 22 端口读 SSH 横幅） */
static void cmd_tcp(char *args)
{
    char *a = args;
    char *sub = next_word(&a);
    if (!sub || fs_strcmp(sub, "get") != 0) {
        uart_puts("用法: tcp get <ip> <端口>\n");
        return;
    }
    char *ips = next_word(&a);
    char *ps  = next_word(&a);
    if (!ips || !ps) { uart_puts("用法: tcp get <ip> <端口>\n"); return; }
    u32 ip = 0;
    {   /* 复用 net.c 的解析：这里简单自己算 */
        int part = 0, val = 0, dig = 0; u32 v[4] = {0,0,0,0};
        for (const char *p = ips;; p++) {
            if (*p >= '0' && *p <= '9') {
                if (dig >= 3) { uart_puts("IP 格式不对\n"); return; }
                val = val * 10 + (*p - '0'); dig++;
            }
            else if (*p == '.' || *p == 0) {
                if (!dig || part >= 4 || val > 255) { uart_puts("IP 格式不对\n"); return; }
                v[part++] = (u32)val; val = 0; dig = 0;
                if (!*p) break;
            } else { uart_puts("IP 格式不对\n"); return; }
        }
        if (part != 4) { uart_puts("IP 格式不对\n"); return; }
        ip = (v[0] << 24) | (v[1] << 16) | (v[2] << 8) | v[3];
    }
    int port = 0, pdig = 0;
    for (const char *p = ps; *p; p++) {
        if (*p < '0' || *p > '9' || pdig >= 5) { uart_puts("端口不对\n"); return; }
        port = port * 10 + (*p - '0'); pdig++;
    }
    if (port <= 0 || port > 65535) { uart_puts("端口不对\n"); return; }

    uart_puts("[tcp] 连接 "); uart_puts(ips); uart_puts(":"); uart_putdec((u32)port); uart_puts(" …\n");
    int r = tcp_connect(ip, (unsigned short)port, 5000);
    if (r != 0) { uart_puts("[tcp] 连不上 r="); uart_putdec((u32)(-r)); uart_puts("\n"); return; }
    uart_puts("[tcp] 已建立 ✅\n");
    if (port == 80) {
        const char *req = "GET / HTTP/1.0\r\nHost: loongos\r\n\r\n";
        int n = 0; while (req[n]) n++;
        tcp_send(req, n);
    }
    static char rb[512];
    int total = 0;
    for (int i = 0; i < 6; i++) {          /* 最多 3 秒，每次 500ms */
        int n = tcp_recv(rb, sizeof rb - 1, 500);
        if (n < 0) break;
        if (n == 0) continue;
        rb[n] = 0;
        total += n;
        for (int k = 0; k < n; k++) { if (rb[k] == '\r') continue; uart_putc(rb[k]); }
    }
    uart_puts("\n[tcp] 共收到 "); uart_putdec((u32)total); uart_puts(" 字节\n");
    tcp_close();
}

/* dns <域名> —— DNS A 记录解析诊断（刻意不写进 help / golden） */
static void cmd_dns(char *args)
{
    char *host = next_word(&args);
    if (!host) { uart_puts("用法: dns <域名或IP>\n"); return; }
    u32 ip = 0;
    int r = net_dns_resolve(host, &ip);
    if (r != 0) { uart_puts("dns 解析失败 r="); uart_putdec((u32)(-r)); uart_puts("\n"); return; }
    uart_puts("dns "); uart_puts(host); uart_puts(" -> ");
    uart_putdec((ip >> 24) & 0xff); uart_putc('.');
    uart_putdec((ip >> 16) & 0xff); uart_putc('.');
    uart_putdec((ip >> 8) & 0xff); uart_putc('.');
    uart_putdec(ip & 0xff); uart_puts("\n");
}

/* LOONG 开机初始化：从堆分配索引/记账结构，避免占用紧张的 .bss。
   静默，不打印任何行（golden 逐字不变）。幂等。 */
static void loong_init(void)
{
    if (!g_loong_idx) g_loong_idx = kzalloc(sizeof(struct loong_index));
    if (!g_loong_db)  g_loong_db  = kzalloc(sizeof(struct loong_db));
}

/* 局部缓冲清零：volatile 逐字节，避免 -O2 把 {0} 初始化折叠成 memset 调用（内核无 libc） */
static void loong_zero(void *p, int n) { volatile u8 *b = (volatile u8 *)p; while (n--) *b++ = 0; }

/* 子串查找（大小写敏感）；找到返回非0 */
static int loong_strstr(const char *s, const char *sub)
{
    if (!s || !sub || !*sub) return 1;
    for (const char *p = s; *p; p++) {
        const char *q = sub; const char *r = p;
        while (*q && *r && *q == *r) { q++; r++; }
        if (!*q) return 1;
    }
    return 0;
}

/* ==========================================================================
 * LOONG 包管理器（内核接线）—— 纯逻辑在 loong.c，这里只做网络/落盘/命令
 * 源：NAS 上 Docker 托管的静态 HTTP 服务（见 loong-repo/）。
 * 命令不进 help / golden：刻意保持 29 条行为基线逐字不变。
 * ==========================================================================*/

/* 点分十进制 IP → u32（cmd_tcp 同款，本地静态避免动 net.c） */
static int loong_parse_ip(const char *s, u32 *out)
{
    int part = 0, val = 0, dig = 0; u32 v[4] = {0,0,0,0};
    if (!s) return -1;
    for (const char *p = s;; p++) {
        if (*p >= '0' && *p <= '9') {
            if (dig >= 3) return -1;             /* 整型溢出 / 非规范前导零超长 */
            val = val * 10 + (*p - '0');
            dig++;
        }
        else if (*p == '.' || *p == 0) {
            if (!dig || part >= 4 || val > 255) return -1;
            v[part++] = (u32)val; val = 0; dig = 0;
            if (!*p) break;
        } else return -1;
    }
    if (part != 4) return -1;
    *out = (v[0] << 24) | (v[1] << 16) | (v[2] << 8) | v[3];
    return 0;
}

/* HTTP GET：连到源，GET path，读完整响应到 kmalloc 缓冲。
   返回 body 字节数（已去掉 HTTP 头）；失败 -1/-2。out_len 回写长度。
   用 kmalloc 分配，避免涨 BSS；调用方负责 kfree。 */
static void loong_udelay(volatile u32 n) { while (n--) { __asm__ volatile("nop"); } }

static int loong_http_get(const char *path, char **out, int *out_len)
{
    u32 ip;
    if (loong_parse_ip(g_loong_host, &ip) != 0) {
        uart_puts("[loong] 源 IP 非法: "); uart_puts(g_loong_host); uart_puts("\n");
        return -1;
    }
    /* 教学 TCP 是单连接状态机，对 SLIRP 下连续 GET 偶发不稳（send 超时被 reset）。
       最多重试 3 次，每次清空状态 + 短延时，实测可稳定完成 update + install。 */
    for (int attempt = 0; attempt < 3; attempt++) {
        tcp_close();
        if (attempt) loong_udelay(200000);   /* 让对端 TIME_WAIT 松开 */
        int r = tcp_connect(ip, g_loong_port, 5000);
        if (r != 0) continue;

        char req[256];
        int n = 0;
        const char pre[] = "GET ";
        for (const char *p = pre; *p; p++) {
            if (n >= (int)sizeof(req) - 1) { tcp_close(); return -1; }
            req[n++] = *p;
        }
        for (const char *p = path; *p; p++) {
            if (n >= (int)sizeof(req) - 1) { tcp_close(); return -1; }
            req[n++] = *p;
        }
        /* HTTP/1.0 不强制 Host 头；极简请求把 TCP 段压到 64B 内——
           QEMU SLIRP 对更长的首段偶发丢 ACK（实测 77B 必失败 / 60B 正常）。 */
        const char mid[] = " HTTP/1.0\r\n\r\n";
        for (const char *p = mid; *p; p++) {
            if (n >= (int)sizeof(req) - 1) { tcp_close(); return -1; }
            req[n++] = *p;
        }
        req[n] = 0;
        /* 教学 TCP 栈在 send 等 ACK 时若收到服务端 FIN（HTTP/1.0 + close 常见），
           状态转 CLOSE_WAIT 使 tcp_send 返回 -1，但请求已发出——忽略返回值继续收。 */
        (void)tcp_send(req, n);

        int cap = 4096;
        char *buf = (char *)kmalloc((u32)cap);
        if (!buf) { tcp_close(); continue; }
        int total = 0;
        static char chunk[1024];
        for (int tries = 0; tries < 200; tries++) {
            int got = tcp_recv(chunk, sizeof chunk, 1500);
            if (got <= 0) break;               /* 0=超时无数据, <0=连接已关 */
            if (total + got > cap) {            /* 扩容：kmalloc 新块 + 拷贝 */
                int ncap = cap * 2;
                if (ncap > 65536) {              /* 超大响应：放弃本次，重试而非静默截断 */
                    kfree(buf); buf = 0; total = 0; break;
                }
                char *nb = (char *)kmalloc((u32)ncap);
                if (!nb) { kfree(buf); buf = 0; total = 0; break; }
                for (int i = 0; i < total; i++) nb[i] = buf[i];
                kfree(buf); buf = nb; cap = ncap;
            }
            for (int i = 0; i < got; i++) buf[total + i] = chunk[i];
            total += got;
        }
        tcp_close();
        if (total <= 0) { kfree(buf); continue; }   /* 本次无响应，重试 */

        /* 找 \r\n\r\n 分离头体 */
        int body = -1;
        for (int i = 0; i + 3 < total; i++) {
            if (buf[i]=='\r' && buf[i+1]=='\n' && buf[i+2]=='\r' && buf[i+3]=='\n') { body = i + 4; break; }
        }
        if (body < 0) { kfree(buf); continue; }
        /* 状态行含 " 200 " */
        int ok = 0;
        for (int i = 0; i + 6 < body; i++) {
            if (buf[i]==' ' && buf[i+1]=='2' && buf[i+2]=='0' && buf[i+3]=='0' && buf[i+4]==' ') { ok = 1; break; }
        }
        if (!ok) { kfree(buf); continue; }
        int blen = total - body;
        for (int i = 0; i < blen; i++) buf[i] = buf[body + i];   /* body 前移 */
        buf[blen] = 0;   /* NUL 终止：b64_decode 靠 NUL 判结束，防止读到 kmalloc 残留 */
        *out = buf; *out_len = blen;
        return blen;
    }
    uart_puts("[loong] 源无响应（已重试 3 次）\n");
    return -1;
}

/* 安装包内 Path 防御：仅接受规范绝对路径（无空组件/./..、无控制字符/反斜杠） */
static int loong_path_ok(const char *path)
{
    if (!path || path[0] != '/' || !path[1]) return 0;
    if (path[1] == '/') return 0;
    for (const char *p = path; *p; ) {
        if (*p == '/') {
            p++;
            if (*p == '/' || *p == 0) return 0;
            if (p[0] == '.' && (p[1] == '/' || p[1] == 0)) return 0;
            if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == 0)) return 0;
        } else {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20 || c == '\\' || c == ':' || c == '*' || c == '?' ||
                c == '"' || c == '<' || c == '>' || c == '|') return 0;
            p++;
        }
    }
    return 1;
}

/* 确保绝对路径的各级父目录存在（如 /home/xxx → /home） */
static void loong_ensure_parent(const char *path)
{
    char d[128]; int n = 0;
    /* 从根开始，遇到 '/'（非首位）就尝试建这一级 */
    for (const char *p = path; *p && n < (int)sizeof(d) - 1; p++) {
        d[n++] = *p;
        if (*p == '/' && n > 1) {
            d[n] = 0;
            if (fs_lookup(d) < 0) fs_mkdir(d);
        }
    }
}

/* 从 hex 串计算 SHA256 并比对（payload 二进制）。返回 1=通过 */
static int loong_verify_sha(const u8 *data, u32 len, const char *hex)
{
    if (!hex) return 0;
    /* 防御：hex 必须是完整 64 字符，否则下面 h[i]/hex[i] 会越界读。 */
    for (int i = 0; i < 64; i++) if (!hex[i]) return 0;
    u8 digest[32]; char h[65];
    sha256(data, len, digest);
    to_hex(digest, 32, h);
    for (int i = 0; i < 64; i++) {
        char a = h[i], b = hex[i];
        if (a >= 'A' && a <= 'F') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'F') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

/* 在索引里按名字找最高版本的条目下标；无 -1 */
static int loong_best_pkg(const struct loong_index *ix, const char *name)
{
    int best = -1;
    for (u32 i = 0; i < ix->n; i++) {
        if (!ix->pkg[i].used || fs_strcmp(ix->pkg[i].name, name) != 0) continue;
        if (best < 0 || loong_vercmp(ix->pkg[i].ver, ix->pkg[best].ver) > 0) best = (int)i;
    }
    return best;
}

static void cmd_loong(char *args)
{
    if (!g_loong_idx || !g_loong_db) { uart_puts("[loong] 未初始化\n"); return; }
    char *a = args;
    char *sub = next_word(&a);
    if (!sub) {
        uart_puts("LOONG 包管理器. 用法:\n");
        uart_puts("  loong sources <ip> <端口>  设置软件源\n");
        uart_puts("  loong update               拉取包索引\n");
        uart_puts("  loong list                 列出可用包\n");
        uart_puts("  loong search <关键词>      搜索包\n");
        uart_puts("  loong show <包名>          查看包详情\n");
        uart_puts("  loong install <包名>       安装(校验后落盘)\n");
        uart_puts("  loong status               源/索引/记账/统计\n");
        return;
    }

    /* ---- sources <ip> <端口> ---- */
    if (fs_strcmp(sub, "sources") == 0) {
        char *ip = next_word(&a), *pt = next_word(&a);
        if (!ip) {
            uart_puts("当前源: "); uart_puts(g_loong_host); uart_puts(":");
            uart_putdec(g_loong_port); uart_puts("\n"); return;
        }
        u32 v;
        if (loong_parse_ip(ip, &v) != 0) { uart_puts("IP 非法\n"); return; }
        int port = 0, pdig = 0, pbad = 0;
        if (pt) {
            for (const char *p = pt; *p; p++) {
                if (*p < '0' || *p > '9' || pdig >= 5) { pbad = 1; break; }
                port = port * 10 + (*p - '0');
                pdig++;
            }
        }
        if (pbad || port <= 0 || port > 65535) port = 8080;
        int k = 0; for (const char *p = ip; *p && k < 63; p++) g_loong_host[k++] = *p;
        g_loong_host[k] = 0; g_loong_port = (u16)port;
        uart_puts("[loong] 源已设为 "); uart_puts(g_loong_host); uart_puts(":");
        uart_putdec(g_loong_port); uart_puts("\n");
        return;
    }

    /* ---- update：拉 /Packages 索引 ---- */
    if (fs_strcmp(sub, "update") == 0) {
        g_loong_state = loong_state_next(g_loong_state, LEV_UPDATE, &g_loong_stats);
        uart_puts("[loong] 更新索引 from "); uart_puts(g_loong_host); uart_puts("...\n");
        char *body = 0; int blen = 0;
        if (loong_http_get("/Packages", &body, &blen) < 0) {
            g_loong_state = loong_state_next(g_loong_state, LEV_PARSE_FAIL, &g_loong_stats);
            uart_puts("[loong] 索引拉取失败\n"); return;
        }
        int n = loong_parse_index(body, (u32)blen, g_loong_idx);
        kfree(body);
        if (n <= 0) {
            g_loong_state = loong_state_next(g_loong_state, LEV_PARSE_FAIL, &g_loong_stats);
            uart_puts("[loong] 索引解析失败\n"); return;
        }
        g_loong_state = loong_state_next(g_loong_state, LEV_PARSE_OK, &g_loong_stats);
        g_loong_ready = 1;
        uart_puts("[loong] OK 已读 "); uart_putdec((u32)n); uart_puts(" 个包版本\n");
        return;
    }

    /* ---- list / search / show ---- */
    if (fs_strcmp(sub, "list") == 0 || fs_strcmp(sub, "search") == 0 || fs_strcmp(sub, "show") == 0) {
        if (!g_loong_ready) { uart_puts("[loong] 请先 loong update\n"); return; }
        char *kw = next_word(&a);
        if (fs_strcmp(sub, "show") == 0) {
            if (!kw) { uart_puts("用法: loong show <包名>\n"); return; }
            int at = loong_best_pkg(g_loong_idx, kw);
            if (at < 0) { uart_puts("[loong] 无此包: "); uart_puts(kw); uart_puts("\n"); return; }
            struct loong_pkg *p = &g_loong_idx->pkg[at];
            uart_puts("Package: "); uart_puts(p->name); uart_puts("\n");
            uart_puts("Version: "); uart_puts(p->ver); uart_puts("\n");
            uart_puts("File: "); uart_puts(p->file); uart_puts("\n");
            uart_puts("Sha256: "); uart_puts(p->sha); uart_puts("\n");
            uart_puts("Desc: "); uart_puts(p->desc); uart_puts("\n");
            int ins = loong_db_find(g_loong_db, kw);
            uart_puts("Installed: ");
            if (ins >= 0) { uart_puts(g_loong_db->ent[ins].ver); }
            else uart_puts("no");
            uart_puts("\n");
            return;
        }
        /* list / search：每个包只显示最高版本 */
        int shown = 0;
        for (u32 i = 0; i < g_loong_idx->n; i++) {
            struct loong_pkg *p = &g_loong_idx->pkg[i];
            if (loong_best_pkg(g_loong_idx, p->name) != (int)i) continue;  /* 只列最高版本 */
            if (fs_strcmp(sub, "search") == 0 && kw && !loong_strstr(p->name, kw)) continue;
            int ins = loong_db_find(g_loong_db, p->name);
            uart_puts(ins >= 0 ? "[i] " : "    ");
            uart_puts(p->name); uart_puts("  "); uart_puts(p->ver);
            uart_puts("  "); uart_puts(p->desc); uart_puts("\n");
            shown++;
        }
        uart_puts("[loong] "); uart_putdec((u32)shown); uart_puts(" 个包\n");
        return;
    }

    /* ---- install <包名> ---- */
    if (fs_strcmp(sub, "install") == 0) {
        char *name = next_word(&a);
        if (!name) { uart_puts("用法: loong install <包名>\n"); return; }
        if (!g_loong_ready) { uart_puts("[loong] 请先 loong update\n"); return; }
        if (g_loong_state == LST_IDLE) g_loong_state = LST_READY;
        g_loong_state = loong_state_next(g_loong_state, LEV_INSTALL, &g_loong_stats);
        int at = loong_best_pkg(g_loong_idx, name);
        if (at < 0) {
            g_loong_state = loong_state_next(g_loong_state, LEV_FETCH_FAIL, &g_loong_stats);
            uart_puts("[loong] 源中无此包: "); uart_puts(name); uart_puts("\n"); return;
        }
        struct loong_pkg *p = &g_loong_idx->pkg[at];
        uart_puts("[loong] 下载 "); uart_puts(p->file); uart_puts(" ...\n");
        char *body = 0; int blen = 0;
        char url[160]; int u = 0;
        const char u0[] = "/";
        for (const char *q = u0; *q; q++) url[u++] = *q;
        for (const char *q = p->file; *q && u < 158; q++) url[u++] = *q;
        url[u] = 0;
        if (loong_http_get(url, &body, &blen) < 0) {
            g_loong_state = loong_state_next(g_loong_state, LEV_FETCH_FAIL, &g_loong_stats);
            uart_puts("[loong] 下载失败\n"); return;
        }
        g_loong_stats.fetch_bytes += (u32)blen;
        g_loong_state = loong_state_next(g_loong_state, LEV_FETCH_OK, &g_loong_stats);

        /* 解析 .lpkg 头 */
        char nm[32], vr[24], path[72], sha[65];
        loong_zero(nm, sizeof nm); loong_zero(vr, sizeof vr);
        loong_zero(path, sizeof path); loong_zero(sha, sizeof sha);
        u32 poff = 0;
        if (loong_parse_pkghead(body, (u32)blen, nm, sizeof nm, vr, sizeof vr,
                                path, sizeof path, sha, sizeof sha, &poff) != 0) {
            kfree(body);
            g_loong_state = loong_state_next(g_loong_state, LEV_VERIFY_FAIL, &g_loong_stats);
            uart_puts("[loong] 包格式错误\n"); return;
        }
        if (!loong_path_ok(path)) {
            kfree(body);
            g_loong_state = loong_state_next(g_loong_state, LEV_VERIFY_FAIL, &g_loong_stats);
            uart_puts("[loong] 包内路径非法，拒绝安装\n"); return;
        }
        /* base64 解码 payload 到临时堆缓冲 */
        int paylen = blen - (int)poff;
        u8 *dec = (u8 *)kmalloc((u32)(paylen + 16));
        if (!dec) { kfree(body); uart_puts("[loong] 内存不足\n"); return; }
        int dlen = b64_decode(body + poff, dec, paylen + 16);
        kfree(body);
        if (dlen < 0 || (u32)dlen != p->size) {
            kfree(dec);
            g_loong_state = loong_state_next(g_loong_state, LEV_VERIFY_FAIL, &g_loong_stats);
            uart_puts(" poff="); uart_putdec(poff); uart_puts("\n"); return;
        }
        /* SHA256 校验：用索引里的 Sha256（与包内 sha 一致才可信） */
        if (!loong_verify_sha(dec, (u32)dlen, p->sha) || fs_strcmp(sha, p->sha) != 0) {
            kfree(dec);
            g_loong_state = loong_state_next(g_loong_state, LEV_VERIFY_FAIL, &g_loong_stats);
            uart_puts("[loong] SHA256 校验失败，拒绝安装\n"); return;
        }
        g_loong_state = loong_state_next(g_loong_state, LEV_VERIFY_OK, &g_loong_stats);

        /* 落盘 */
        loong_ensure_parent(path);
        int created = 0;
        int ino = fs_lookup(path);
        if (ino < 0) { ino = fs_createfile(path); if (ino >= 0) created = 1; }
        if (ino < 0 || fs_setfile(ino, dec, (u32)dlen) != 0) {
            if (created) (void)fs_unlink(path);   /* 不留空文件/半成品 */
            kfree(dec);
            g_loong_state = loong_state_next(g_loong_state, LEV_INSTALL_FAIL, &g_loong_stats);
            uart_puts("[loong] 落盘失败\n"); return;
        }
        kfree(dec);
        if (loong_db_install(g_loong_db, nm, vr, path) < 0) {
            uart_puts("[loong] 记账表满\n");
        }
        g_loong_state = loong_state_next(g_loong_state, LEV_INSTALL_OK, &g_loong_stats);
        uart_puts("[loong] 已安装 "); uart_puts(nm); uart_puts(" "); uart_puts(vr);
        uart_puts(" -> "); uart_puts(path); uart_puts(" ("); uart_putdec((u32)dlen); uart_puts(" B)\n");
        g_loong_state = loong_state_next(g_loong_state, LEV_RESET, &g_loong_stats);
        return;
    }

    /* ---- status ---- */
    if (fs_strcmp(sub, "status") == 0) {
        uart_puts("== LOONG status ==\n");
        uart_puts("源: "); uart_puts(g_loong_host); uart_puts(":"); uart_putdec(g_loong_port); uart_puts("\n");
        uart_puts("索引: "); uart_puts(g_loong_ready ? "已加载" : "未加载");
        uart_puts("  条目="); uart_putdec(g_loong_idx->n); uart_puts("\n");
        uart_puts("状态机: "); uart_puts((const char *)loong_state_name(g_loong_state)); uart_puts("\n");
        uart_puts("统计: update="); uart_putdec(g_loong_stats.updates);
        uart_puts(" ok="); uart_putdec(g_loong_stats.install_ok);
        uart_puts(" fail="); uart_putdec(g_loong_stats.install_fail);
        uart_puts(" verify_fail="); uart_putdec(g_loong_stats.verify_fail);
        uart_puts(" bytes="); uart_putdec(g_loong_stats.fetch_bytes);
        uart_puts(" state_err="); uart_putdec(g_loong_stats.state_errors); uart_puts("\n");
        uart_puts("已装 "); uart_putdec(g_loong_db->n); uart_puts(" 个:\n");
        for (u32 i = 0; i < g_loong_db->n; i++) {
            if (!g_loong_db->ent[i].used) continue;
            uart_puts("  "); uart_puts(g_loong_db->ent[i].name); uart_puts(" ");
            uart_puts(g_loong_db->ent[i].ver); uart_puts("\n");
        }
        return;
    }

    uart_puts("[loong] 未知子命令: "); uart_puts(sub); uart_puts("\n");
}

/* ping <ip> [次数] */
static void cmd_ping(char *args)
{
    char *a = args;
    char *ip = next_word(&a);
    char *cs = next_word(&a);
    if (!ip) { uart_puts("用法: ping <ip> [1-10]\n"); return; }
    int cnt = 0;
    if (cs) { cnt = 0; for (const char *p = cs; *p; p++) { if (*p < '0' || *p > '9') { cnt = 0; goto cnt_done; } cnt = cnt * 10 + (*p - '0'); } }
cnt_done:
    net_ping(ip, cnt);
}

/* 71.0-perf2：双桌面可互相切换 —— mac 苹果菜单 → Classic Desktop，
   经典桌面顶栏「切换到 macOS 桌面」按钮 → 回到 mac 外壳；循环直到退出。 */
extern void desktop_run(void);
extern int  desktop_goto_mac(void);
extern void macdesktop_run(void);
extern int  macdesktop_goto_classic(void);
static void run_desktop_switch(int start_mac)
{
    int mac = start_mac ? 1 : 0;
    for (;;) {
        if (mac) {
            macdesktop_run();
            if (!macdesktop_goto_classic()) break;
            mac = 0;
        } else {
            desktop_run();
            if (!desktop_goto_mac()) break;
            mac = 1;
        }
    }
}

/* 桌面 P1/P2：开机默认进桌面；从终端敲 desktop 可再次进入（Ctrl+Shift+F1 返回终端）。 */
static void cmd_desktop(char *a) { (void)a; run_desktop_switch(0); }

/* macOS 风格桌面：独立桌面外壳（macwm.c 逻辑内核 + macdesktop.c 渲染）。
   刻意不写进 help / golden：它是一条新增的可选命令，不改任何既有基线。
   苹果菜单 → Classic Desktop 退出时，自动接着进原自研桌面(P系列)。 */
static void run_mac_desktop(void) { run_desktop_switch(1); }
static void cmd_macdesktop(char *a) { (void)a; run_mac_desktop(); }

/* 鼠标校准：查询当前偏移 / 手动设置 / 清零。图形界面里还有点靶心自动校准。 */
static void put_sdec(int v)
{
    if (v < 0) { uart_puts("-"); uart_putdec((u32)(-v)); }
    else uart_putdec((u32)v);
}

static void cmd_mousecal(char *a)
{
    if (a && fs_strcmp(a, "reset") == 0) {
        mouse_cal_set(0, 0);
        uart_puts("[mousecal] 偏移已清零\n");
        return;
    }
    if (a && *a) {
        const char *p = a;
        int dx, dy;
        if (parse_signed(&p, &dx) == 0 && parse_signed(&p, &dy) == 0) {
            mouse_cal_set(dx, dy);
            uart_puts("[mousecal] 已设置并保存到 /etc/mousecal\n");
            return;
        }
        uart_puts("[mousecal] 参数看不懂，用法见下\n");
    }
    int dx, dy, ax, ay;
    mouse_cal_get(&dx, &dy);
    mouse_raw(&ax, &ay);
    uart_puts("[mousecal] 当前偏移 dx="); put_sdec(dx);
    uart_puts(" dy="); put_sdec(dy); uart_puts("\n");
    uart_puts("[mousecal] 最近平板原始坐标 ax="); uart_putdec((u32)ax);
    uart_puts(" ay="); uart_putdec((u32)ay); uart_puts(" (0..32767)\n");
    uart_puts("[mousecal] 指针报告数 绝对="); uart_putdec(G_abs_cnt);
    uart_puts(" 相对="); uart_putdec(G_rel_cnt); uart_puts("\n");
    uart_puts("[mousecal] 用法: mousecal / mousecal <dx> <dy> / mousecal reset\n");
    uart_puts("           或桌面「开始菜单 → 鼠标校准」点靶心自动校准\n");
}

/* ---- 系统电源：PSCI SYSTEM_OFF / SYSTEM_RESET ----
 * 虚拟机管理器的「关机/重启」按钮通常发 ACPI 电源键事件；本内核是自己写的 EL1 内核、
 * 用 -kernel 直启、没有 ACPI / guest-agent，收不到这类信号，所以只能从系统内主动触发。
 * QEMU -machine virt 在「EL1 且 EL3/EL2 都不可用」时 smc 是 UNDEFINED，因此先读
 * ID_AA64PFR0_EL1 确认有可用 conduit，再尝试 HVC（虚拟/真实 EL2 经 HVC 提供 PSCI，
 * 真实 KVM 虚拟机走这条）或 SMC（裸机 EL3 固件；QEMU 加 virtualization=on 也走 SMC）。
 * 两条都试，命中即返回；无 conduit 时优雅返回 -1，绝不执行会 UNDEF 的指令导致崩。 */
#define PSCI_FID_SYSTEM_OFF   0x84000008UL
#define PSCI_FID_SYSTEM_RESET 0x84000009UL

static long psci_call(u64 fn)
{
    u64 pfr0;
    __asm__ volatile("mrs %0, ID_AA64PFR0_EL1" : "=r"(pfr0));
    int has_el2 = (int)((pfr0 >> 8)  & 0xF);   /* EL2 是否存在（虚拟或真实） */
    int has_el3 = (int)((pfr0 >> 12) & 0xF);   /* EL3 是否存在 */
    if (!has_el2 && !has_el3)
        return -1;                              /* 无 PSCI conduit，避免 UNDEF */

    register long x0 __asm__("x0") = (long)fn;
    if (has_el2) {                              /* 先试 HVC（KVM / QEMU EL2） */
        __asm__ volatile("hvc #0" : "+r"(x0) : : "memory");
        if (x0 == 0) return 0;
    }
    if (has_el2 || has_el3) {                   /* EL2 下 SMC 也陷入 EL2；裸机走 EL3 SMC */
        x0 = (long)fn;
        __asm__ volatile("smc #0" : "+r"(x0) : : "memory");
        if (x0 == 0) return 0;
    }
    return (long)x0;                            /* 返回 PSCI 错误码（非 0） */
}

static void do_poweroff(void)
{
    uart_puts("\n[power] 正在关机…\n");
    psci_call(PSCI_FID_SYSTEM_OFF);
    for (;;) __asm__ volatile("wfi");           /* PSCI 未实现时自旋，绝不崩 */
}

static void do_reboot(void)
{
    uart_puts("\n[power] 正在重启…\n");
    psci_call(PSCI_FID_SYSTEM_RESET);
    for (;;) __asm__ volatile("wfi");
}

static void cmd_poweroff(char *a) { (void)a; do_poweroff(); }
static void cmd_reboot(char *a)   { (void)a; do_reboot(); }
static void cmd_shutdown(char *a) { (void)a; do_poweroff(); }
static void cmd_halt(char *a)     { (void)a; do_poweroff(); }

/* 第五十三轮：高频中断专项压测。刻意不写进 help / 行为基线（同 res / smpwork）。
   用法：irqstress [N=200]  —— 把硬件 timer 提到 1000Hz，等 N 次真实 TIMER IRQ，
   每次 IRQ 期间由 handle_irq 投毒 q0..q31，boot.S 的 RESTORE_CTX 恢复，
   irqstress_probe() 逐寄存器回读比对低/高 64bit lane 并累计失配。 */
static void cmd_irqstress(char *args)
{
    u32 want = 200;
    if (args) {
        while (*args == ' ') args++;
        u32 v = 0;
        while (*args >= '0' && *args <= '9') {
            v = v * 10 + (u32)(*args - '0');
            args++;
        }
        if (v >= 10 && v <= 2000) want = v;
    }
    u32 saved_hz = g_wake_hz;
    g_irqstress_poison = 0;
    g_irqstress = 1;                 /* 抑制抢占 + 开启投毒 */
    timer_set_wake_hz(1000);         /* 真实 1000Hz 硬件唤醒 IRQ */
    u64 t0 = bench_cnt();
    irqstress_probe(want, &g_timer_irqs, irq_expect, irq_out);
    u64 t1 = bench_cnt();
    g_irqstress = 0;
    timer_set_wake_hz(saved_hz);

    u32 us = (u32)((t1 - t0) / (bench_hz() / 1000000));
    u32 rounds = irq_out[0], mismatch = irq_out[1];
    u32 irq0 = irq_out[2], irq1 = irq_out[3];
    u32 calib = irq_out[4], timeout = irq_out[5];
    uart_puts("[irqstress] want="); uart_putdec(want);
    uart_puts(" hz=1000 elapsed="); uart_putdec(us); uart_puts(" us\n");
    uart_puts("[irqstress] rounds="); uart_putdec(rounds);
    uart_puts(" irq="); uart_putdec(irq0); uart_puts("->"); uart_putdec(irq1);
    uart_puts(" poison="); uart_putdec(g_irqstress_poison);
    uart_puts(" timeout="); uart_putdec(timeout); uart_puts("\n");
    uart_puts("[irqstress] q_mismatch="); uart_putdec(mismatch);
    uart_puts(" calib="); uart_putdec(calib); uart_puts("\n");
    /* calib == 64 证明「irqstress_poison 真的把 32 个 q 的低/高 lane 全弄脏了」
       （且比对逻辑能逐个检出）；poison >= want 证明每次 IRQ 都投了毒。
       两者齐备，q_mismatch == 0 才能证明 RESTORE_CTX 完整恢复，而非压根没污染。 */
    int ok = (mismatch == 0 && calib == 64 && timeout == 0 &&
              rounds >= want && g_irqstress_poison >= want &&
              (irq1 - irq0) >= want);
    uart_puts(ok ? "[irqstress] RESULT PASS\n" : "[irqstress] RESULT FAIL\n");
}

/* ==================== 第五十四轮：地基能力命令集 ====================
 * 文档《LoongOS 演进路线：对齐 Linux/BSD》优先级 0（2.1/2.2）与优先级 2
 * 里「落地即可」的小项（sysctl / uptime / free / version / ls -l）。
 *
 * ⚠️ 全部刻意不写进 cmd_help / golden_behavior.txt —— 与前几轮的 res /
 *    smpwork / irqstress 同一策略：新增能力不扰动 29 条逐字基线。
 * 环境变量式的静态数据（版本号 / 开机墙钟）用文件内 static 变量，避免
 * 往 loongos.h 塞一堆新 extern。
 */
#define LOS_VERSION  "LoongOS 70.0-desk2 (aarch64 / armvirt)"

static u64 g_boot_wall = 0;        /* 内核启动瞬间的墙钟 Unix 秒（rtc_init 后记录） */

/* 简易十进制解析（无 libc）：只处理可选负号 + 数字，返回 0/1 */
static int parse_i32(const char *s, int *out)
{
    if (!s || !*s) return 0;
    int neg = 0, v = 0;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    if (!*s) return 0;
    while (*s) {
        if (*s < '0' || *s > '9') return 0;
        v = v * 10 + (*s - '0');
        s++;
    }
    *out = neg ? -v : v;
    return 1;
}

/* date —— 真实墙钟（演进路线 2.2 主验收）
 *   date            显示本地时间 + UTC epoch + 时区 + RTC 状态
 *   date tz <分钟>   设时区（如 date tz 480 / date tz -300）
 *   date -u          强制按 UTC+0 显示一次（不改当前 TZ 设置） */
static void cmd_date(char *a)
{
    char *w = next_word(&a);
    if (w && fs_strcmp(w, "tz") == 0) {
        char *v = next_word(&a);
        int m;
        if (!v || !parse_i32(v, &m)) { uart_puts("用法: date tz <分钟>  (如 480 / -300)\n"); return; }
        rtc_set_tz(m);
        uart_puts("[date] 时区设为 UTC");
        if (m >= 0) { uart_puts("+"); uart_putdec((u32)(m / 60)); }
        else { uart_puts("-"); uart_putdec((u32)(-m / 60)); }
        uart_puts(" (offset="); if (m < 0) uart_puts("-");
        uart_putdec((u32)(m < 0 ? -m : m)); uart_puts(" min)\n");
        return;
    }
    int saved = rtc_tz(), force_utc = 0;
    if (w && fs_strcmp(w, "-u") == 0) { rtc_set_tz(0); force_utc = 1; }

    u64 ep = rtc_now();
    char buf[64];
    if (ep) rtc_format(ep, buf, sizeof buf);
    else { buf[0] = 0; }
    uart_puts("[date] local  = ");
    uart_puts(ep ? buf : "(RTC 不可用)");
    uart_puts("\n");
    uart_puts("[date] epoch  = "); uart_putdec((u32)ep); uart_puts(" s (UTC)\n");
    if (ep && !force_utc) {
        rtc_set_tz(0);
        rtc_format(ep, buf, sizeof buf);
        uart_puts("[date] utc    = "); uart_puts(buf); uart_puts("\n");
    }
    uart_puts("[date] tz     = UTC");
    if (saved >= 0) uart_puts("+"); else uart_puts("-");
    uart_putdec((u32)((saved < 0 ? -saved : saved) / 60));
    uart_puts(":");
    uart_putdec((u32)((saved < 0 ? -saved : saved) % 60));
    uart_puts("  source=PL031(0x09010000)  valid=");
    uart_putdec((u32)rtc_valid()); uart_puts("\n");
    rtc_set_tz(saved);
}

/* mmstat —— 堆水位（演进路线 2.1 验收：build.sh 打印布局，运行期查水位） */
static void cmd_mmstat(char *a)
{
    (void)a;
    u32 tp, fp, ub, pb, lv, ac, fc, ec, bfc;
    mm_stat(&tp, &fp, &ub, &pb, &lv, &ac, &fc, &ec, &bfc);
    uart_puts("[mm ] heap   = "); uart_puthex(mm_heap_base());
    uart_puts(" bytes="); uart_putdec(mm_heap_bytes());
    uart_puts(" page="); uart_putdec((u32)4096); uart_puts("B\n");
    uart_puts("[mm ] pages  = "); uart_putdec(tp);
    uart_puts(" free="); uart_putdec(fp);
    uart_puts(" used="); uart_putdec(tp - fp); uart_puts("\n");
    uart_puts("[mm ] objs   = live="); uart_putdec(lv);
    uart_puts(" used_bytes="); uart_putdec(ub);
    uart_puts(" peak_bytes="); uart_putdec(pb); uart_puts("\n");
    uart_puts("[mm ] counts = alloc="); uart_putdec(ac);
    uart_puts(" free="); uart_putdec(fc);
    uart_puts(" fail="); uart_putdec(ec);
    uart_puts(" badfree="); uart_putdec(bfc); uart_puts("\n");
    uart_puts("[mm ] audit  = "); uart_putdec((u32)kmalloc_audit());
    uart_puts("  (0=健康)\n");
    uart_puts("[mm ] BSS 余量="); uart_putdec((u32)(USER_BASE - (u64)__nvmedma_end));
    uart_puts(" B（堆不占 BSS，余量不受影响）\n");
}

/* mmtest —— 1000 次分配/释放零泄漏自检（可复现判据，非「串口说成功」） */
static void cmd_mmtest(char *a)
{
    (void)a;
    int r = kmalloc_test();
    u32 tp, fp, ub, pb, lv, ac, fc, ec, bfc;
    mm_stat(&tp, &fp, &ub, &pb, &lv, &ac, &fc, &ec, &bfc);
    uart_puts("[mmtest] rounds=1000x2  result=");
    uart_puts(r == 0 ? "PASS" : "FAIL");
    uart_puts("  bad="); uart_putdec((u32)r); uart_puts("\n");
    uart_puts("[mmtest] after: live="); uart_putdec(lv);
    uart_puts(" used_bytes="); uart_putdec(ub);
    uart_puts(" peak_bytes="); uart_putdec(pb);
    uart_puts(" free_pages="); uart_putdec(fp); uart_puts("\n");
    uart_puts("[mmtest] audit="); uart_putdec((u32)kmalloc_audit());
    uart_puts("  alloc="); uart_putdec(ac);
    uart_puts(" free="); uart_putdec(fc);
    uart_puts(" badfree="); uart_putdec(bfc); uart_puts("\n");
}

/* uptime —— 开机时长（tick/10 秒） + 开机墙钟 */
static void cmd_uptime(char *a)
{
    (void)a;
    u32 sec = (u32)(tick / 10);
    uart_puts("[uptime] up "); uart_putdec(sec); uart_puts(" s (");
    uart_putdec(sec / 3600); uart_puts("h ");
    uart_putdec((sec / 60) % 60); uart_puts("m ");
    uart_putdec(sec % 60); uart_puts("s)");
    uart_puts("  boot_wall="); uart_putdec((u32)g_boot_wall);
    uart_puts("  now_wall="); uart_putdec((u32)rtc_now()); uart_puts("\n");
}

/* free —— 堆 + 静态区余量（对应 /proc/meminfo 思路，但本轮不入 VFS） */
static void cmd_free(char *a)
{
    (void)a;
    u32 tp, fp, ub, pb, lv, ac, fc, ec, bfc;
    mm_stat(&tp, &fp, &ub, &pb, &lv, &ac, &fc, &ec, &bfc);
    u32 heap_total = tp * 4096u, heap_free = fp * 4096u;
    if (heap_total > 1024u) { heap_total /= 1024u; heap_free /= 1024u; }
    uart_puts("[free] 动态堆(独立 RAM 窗口, 不占 BSS): total=");
    uart_putdec(heap_total); uart_puts(" KB  free=");
    uart_putdec(heap_free); uart_puts(" KB  used_bytes=");
    uart_putdec(ub); uart_puts(" B\n");
    uart_puts("[free] 静态区: .bss 余量=");
    uart_putdec((u32)(USER_BASE - (u64)__nvmedma_end));
    uart_puts(" B  mm.audit="); uart_putdec((u32)kmalloc_audit()); uart_puts("\n");
}

/* version —— 内核/OS 版本（sysctl kern.version 的数据源） */
static void cmd_version(char *a)
{
    (void)a;
    uart_puts(LOS_VERSION); uart_puts("\n");
    uart_puts("  arch=aarch64  mm=on  rtc=PL031  sha2=");
    uart_puts(sha256_hw_enabled() ? "hw" : "c"); uart_puts("\n");
}

/* sysctl —— BSD 风格键值查询（演进路线四「sysctl 落地即可」）
 *   sysctl -a           列出全部
 *   sysctl <key>        查单个
 * 支持：kern.version / kern.ostype / kern.uptime / kern.heap_free /
 *       kern.heap_peak / kern.tz / kern.rtc / hw.ncpu / hw.pagesize /
 *       hw.sha2 / kern.clocksource */
static void cmd_sysctl(char *a)
{
    char *key = next_word(&a);
    int list_all = (key && fs_strcmp(key, "-a") == 0);
    if (!key) { uart_puts("用法: sysctl -a | sysctl <key>  (如 kern.version / hw.ncpu)\n"); return; }

    u32 tp, fp, ub, pb, lv, ac, fc, ec, bfc;
    mm_stat(&tp, &fp, &ub, &pb, &lv, &ac, &fc, &ec, &bfc);
    u32 ncpu = 0;
    for (int i = 0; i < 4; i++) if (smp_online[i]) ncpu++;

    /* 单键快速路径：命中即打印并返回 */
    struct kv { const char *k; const char *sv; u32 nv; int is_str; };
    struct kv tab[] = {
        { "kern.version",     LOS_VERSION, 0, 1 },
        { "kern.ostype",      "LoongOS", 0, 1 },
        { "kern.uptime",      0, (u32)(tick / 10), 0 },
        { "kern.heap_free",   0, fp, 0 },
        { "kern.heap_peak",   0, pb, 0 },
        { "kern.heap_used",   0, ub, 0 },
        { "kern.heap_audit",  0, (u32)kmalloc_audit(), 0 },
        { "kern.tz",          0, (u32)rtc_tz(), 0 },
        { "kern.rtc",         0, (u32)rtc_valid(), 0 },
        { "kern.clocksource", "armv8-generic-timer + pl031", 0, 1 },
        { "hw.ncpu",          0, ncpu, 0 },
        { "hw.pagesize",      0, 4096u, 0 },
        { "hw.sha2",          0, (u32)sha256_hw_enabled(), 0 },
        { "hw.machine",       "aarch64", 0, 1 },
        { 0, 0, 0, 0 }
    };
    if (!list_all) {
        for (int i = 0; tab[i].k; i++) {
            if (fs_strcmp(key, tab[i].k) == 0) {
                uart_puts(tab[i].k); uart_puts(" = ");
                if (tab[i].is_str) uart_puts(tab[i].sv);
                else uart_putdec(tab[i].nv);
                uart_puts("\n");
                return;
            }
        }
        uart_puts("sysctl: unknown oid '"); uart_puts(key);
        uart_puts("'（sysctl -a 列全部）\n");
        return;
    }
    for (int i = 0; tab[i].k; i++) {
        uart_puts(tab[i].k); uart_puts(" = ");
        if (tab[i].is_str) uart_puts(tab[i].sv);
        else uart_putdec(tab[i].nv);
        uart_puts("\n");
    }
}

/* ls -l —— 长格式（演进路线 2.2 的第一眼破绽：mtime 不再是「开机第几秒」）
 * ⚠️ 只在参数以 "-l" 开头时走这里；无参数 / `ls /etc` 等既有形式逐字不变，
 *    golden_behavior.txt 的 4 条 ls 命令完全不受影响。 */
static void ls_cb_long(const struct dirent *de, int ino, void *arg)
{
    (void)arg;
    int t = fs_filetype(ino);
    int mode = fs_inode_mode(ino);
    int uid  = fs_inode_uid(ino);
    /* 展示层 9 位 rwx：教学版目前只有 FM_PRIVATE，其余沿用 Unix 惯用默认值
       （目录 755 / 普通文件 644），私密文件收敛成 600。真实 9 位 ACL/gid/setuid
       属于演进路线 3.3，需配合 VFS 一起做，本轮不冒充已实现。 */
    const char *perm;
    if (t == FS_T_DIR) perm = (mode > 0 && (mode & FM_PRIVATE)) ? "drwx------" : "drwxr-xr-x";
    else               perm = (mode > 0 && (mode & FM_PRIVATE)) ? "-rw-------" : "-rw-r--r--";
    uart_puts(perm);
    uart_puts(" "); uart_putdec((u32)(uid < 0 ? 0 : uid));
    uart_puts(" root ");
    if (t == FS_T_FILE) uart_putdec((u32)fs_filesize(ino));
    else uart_puts("0");
    uart_puts("  ");
    u64 w = fs_inode_wall(ino);
    if (w) { char b[64]; rtc_format(w, b, sizeof b); uart_puts(b); }
    else   uart_puts("(无墙钟)");
    uart_puts("  "); uart_puts(de->name); uart_puts("\n");
}


/* ---------------- 运行时分辨率切换 / 预设枚举（桌面「显示器」页用） ----------------
   只允许白名单预设；只有 ramfb 显示后端可热切换（重写 etc/ramfb 让 QEMU 重建
   surface）。virtio-gpu / 无 ramfb 的 UEFI GOP 返回 -3，由桌面提示「需重启参数」。
   成功时同步 fb_w/fb_h/fb_stride 与 gfx 层尺寸并清屏，后续整屏重绘即新分辨率。 */
int fb_res_preset_count(void) { return FB_PRESET_N; }

int fb_res_preset_get(int idx, u32 *w, u32 *h)
{
    if (idx < 0 || idx >= FB_PRESET_N) return -1;
    if (w) *w = fb_presets[idx].w;
    if (h) *h = fb_presets[idx].h;
    return 0;
}

int fb_res_set(u32 w, u32 h)
{
    int ok = 0;
    for (int i = 0; i < FB_PRESET_N; i++)
        if (fb_presets[i].w == w && fb_presets[i].h == h) { ok = 1; break; }
    if (!ok || (u64)w * 4u * h > FB_MAX_BYTES) return -1;
    if (!fb_mem || !fb_w || !fb_h) return -2;
    /* 只有 ramfb 路径可运行时重配；virtio-gpu / GOP 不走 fw_cfg surface */
    if (g_bi != &ramfb_bi || fb_mem != (volatile u32 *)(u64)FB_PHYS) return -3;
    if (w == fb_w && h == fb_h) return 0;
    if (fwc_ramfb_program(w, h) != 0) return -4;
    g_res_w = w; g_res_h = h; g_res_cfg = 1;
    fb_w = w; fb_h = h; fb_stride = w;    /* ramfb stride = 宽度像素 */
    fb_u64_ok = (((u64)fb_mem & 7) == 0) && ((fb_stride & 1) == 0);
    fb_clear_all();
    gfx_resize_screen((int)w, (int)h, (int)w);
    uart_puts("[display] 已切换分辨率 ");
    uart_putdec(w); uart_puts("x"); uart_putdec(h); uart_puts("\n");
    return 0;
}


static void cmd_resolution(char *args)
{
    while (*args == ' ' || *args == '\t') args++;
    /* resolution set WxH：运行时切换（等同桌面「显示器」页点击），不进 help/基线 */
    if (args[0] == 's' && args[1] == 'e' && args[2] == 't' &&
        (args[3] == ' ' || args[3] == '\t')) {
        const char *v = args + 4;
        while (*v == ' ' || *v == '\t') v++;
        char buf[24];
        int n = 0;
        while (*v && *v != ' ' && *v != '\t' && n < (int)sizeof buf - 1) buf[n++] = *v++;
        buf[n] = 0;
        u32 w = 0, h = 0;
        if (fb_res_parse(buf, &w, &h) != 0) {
            uart_puts("[display] 无效分辨率（不在预设白名单内）\n");
            return;
        }
        int r = fb_res_set(w, h);
        if (r != 0) {
            uart_puts("[display] 切换失败 code="); uart_putdec((u32)(-r));
            uart_puts("（-3=当前显示后端不支持运行时切换）\n");
        }
        return;
    }
    if (fb_w && fb_h) {
        uart_puts("[display] 当前帧缓冲 ");
        uart_putdec(fb_w); uart_puts("x"); uart_putdec(fb_h);
        uart_puts(" stride="); uart_putdec(fb_stride);
        uart_puts(" bpp=32\n");
    } else {
        uart_puts("[display] 当前无帧缓冲（串口模式）\n");
    }
    uart_puts("[display] 启动预设: ");
    for (int i = 0; i < FB_PRESET_N; i++) {
        if (i) uart_puts(" ");
        uart_putdec(fb_presets[i].w); uart_puts("x"); uart_putdec(fb_presets[i].h);
    }
    uart_puts("\n[display] 配置: -fw_cfg name=opt/loongos.res,string=1280x720（缺省 800x600；UEFI GOP/virtio-gpu 自适应）\n");
}

/* wget <url> [目标路径/目录] —— 复用浏览器内核的流式下载（刻意不写进 help / 行为基线）。
 * 不带目标路径时保存到 /home/downloads/ 自动命名；返回保存路径与字节数。 */
static void cmd_wget(char *args)
{
    while (*args == ' ' || *args == '\t') args++;
    if (!*args) {
        uart_puts("用法: wget <http://地址 | 本地路径> [目标文件/目录]\n");
        return;
    }
    char url[192];
    int n = 0;
    while (*args && *args != ' ' && *args != '\t' && n < 190) url[n++] = *args++;
    url[n] = 0;
    while (*args == ' ' || *args == '\t') args++;
    char dest[192];
    int d = 0;
    while (*args && *args != ' ' && *args != '\t' && d < 190) dest[d++] = *args++;
    dest[d] = 0;
    int r = dest[0] ? browser_download_to(url, dest) : browser_download(url);
    if (r >= 0) {
        uart_puts("[wget] 已保存 ");
        uart_puts(g_browser_dl_path);
        uart_puts("（");
        uart_putdec((u32)r);
        uart_puts(" 字节）\n");
    } else {
        uart_puts("[wget] 下载失败 code=-");
        uart_putdec((u32)(-r));
        uart_puts("（10=地址 11=网络 12=HTTP 13=磁盘 14=超限 15=文件不存在）\n");
    }
}

static const struct cmdent CMDS[] = {
    { "ls",    cmd_ls    }, { "cat",   cmd_cat   }, { "write", cmd_write },
    { "mkdir", cmd_mkdir }, { "rm",    cmd_rm    }, { "df",    cmd_df    },
    { "whoami",cmd_whoami}, { "su",    cmd_su    }, { "run",   cmd_run   },
    { "cd",    cmd_cd    }, { "pwd",  cmd_pwd   },
    { "crash", cmd_crash }, { "mmu",   cmd_mmu   }, { "tasks", cmd_tasks },
    { "el0",   cmd_el0   }, { "help",  cmd_help  }, { "bench", cmd_bench },
    { "disks", cmd_disks }, { "disktest", cmd_disktest }, { "install", cmd_install }, { "scsi", cmd_scsi }, { "rng", cmd_rng },
    { "net", cmd_net }, { "ifconfig", cmd_ifconfig }, { "ping", cmd_ping }, { "tcp", cmd_tcp }, { "cpu", cmd_cpu },
    { "dns", cmd_dns },
    { "touch", cmd_touch }, { "mv", cmd_mv }, { "stat", cmd_stat },
    { "history", cmd_history }, { "clear", cmd_clear }, { "echo", cmd_echo },
    { "wc", cmd_wc }, { "grep", cmd_grep }, { "head", cmd_head },
    { "desktop", cmd_desktop }, { "macdesktop", cmd_macdesktop }, { "mousecal", cmd_mousecal },
    { "b64out", cmd_b64out }, { "b64in", cmd_b64in },   /* 批次2：文件进出通道 */
    { "loong", cmd_loong },    /* LOONG 包管理器：update/list/install（刻意不写进 help / golden） */
    { "res", cmd_res },        /* R 轮资源账诊断（刻意不写进 help，保行为基线逐字一致） */
    { "smpwork", cmd_smpwork },/* 阶段9 多核工作分派演示（刻意不写进 help / 行为基线） */
    { "smpsched", cmd_smpsched }, /* 71.0-smp 每核运行队列观测/均衡（刻意不写进 help / 行为基线） */
    { "smpel0", cmd_smpel0 },     /* 71.0-smp B2 从核 EL0 用户态执行（刻意不写进 help / 行为基线） */
    { "gpt", cmd_gpt },        /* 71.0-gpt 通用分区表驱动（刻意不写进 help / 行为基线） */
    { "irqstress", cmd_irqstress }, /* 第五十三轮 高频中断压测（刻意不写进 help / 行为基线） */
    { "resolution", cmd_resolution }, /* 显示分辨率查询（刻意不写进 help / 行为基线） */
    { "wget", cmd_wget },             /* 流式下载（刻意不写进 help / 行为基线） */
    { "smb", cmd_smb },               /* SMB2/SMB3 客户端：mount/ls/cat/get/put/...（刻意不写进 help / 行为基线） */
    /* 第五十四轮：地基能力命令集（刻意不写进 help / 行为基线） */
    { "date", cmd_date }, { "mmstat", cmd_mmstat }, { "mmtest", cmd_mmtest },
    { "sysctl", cmd_sysctl }, { "uptime", cmd_uptime }, { "free", cmd_free },
    { "version", cmd_version },
    { "poweroff", cmd_poweroff }, { "shutdown", cmd_shutdown },
    { "halt", cmd_halt },         { "reboot", cmd_reboot },
    { 0, 0 }
};

/* 管道右段允许消费 stdin 的命令。< 输入重定向仍维持「只有 write 能吃」的老规则
   （测试依赖报错文案），管道则放开这几个纯文本过滤器。 */
static int is_stdin_consumer(const char *w)
{
    return fs_strcmp(w, "write") == 0 || fs_strcmp(w, "cat")  == 0 ||
           fs_strcmp(w, "wc")    == 0 || fs_strcmp(w, "grep") == 0 ||
           fs_strcmp(w, "head")  == 0;
}

/* 阶段5④：把 "cmd args > 出文件 < 入文件" 拆开。
   规则：> 和 < 必须是独立的词、各只能出现一次、后面必须紧跟路径；
   拆出的命令部分在 cmdout（词间单空格），未出现的方向对应缓冲为 ""。 */
static int redir_parse(const char *line, char *cmdout, int ccap,
                       char *outp, int ocap, char *inp, int icap)
{
    int o = 0, saw_out = 0, saw_in = 0;
    cmdout[0] = outp[0] = inp[0] = 0;
    const char *p = line;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != ' ') p++;
        int len = (int)(p - s);
        if (len == 1 && (*s == '>' || *s == '<')) {      /* 重定向符号：吃掉后面的目标词 */
            char dir = *s;                               /* ⚠️ 先记住方向，s 马上要改指目标词 */
            if (dir == '>') { if (saw_out) return -1; saw_out = 1; }
            else            { if (saw_in)  return -1; saw_in  = 1; }
            while (*p == ' ') p++;
            if (!*p) return -1;                          /* "> 后面没东西 */
            s = p;
            while (*p && *p != ' ') p++;
            len = (int)(p - s);
            char  *dst = (dir == '>') ? outp : inp;
            int    cap = (dir == '>') ? ocap : icap;
            if (len >= cap) return -1;
            fs_memcpy(dst, s, (u32)len);
            dst[len] = 0;
            continue;
        }
        if (o + len + 2 >= ccap) return -1;              /* 命令部分 */
        if (o) cmdout[o++] = ' ';
        fs_memcpy(cmdout + o, s, (u32)len);
        o += len;
        cmdout[o] = 0;
    }
    return 0;
}

/* 输出重定向收尾：命令跑完把缓冲落盘（覆盖写），并到串口报告结果 */
static void redir_finish(void)
{
    redir_on = 0;
    if (pipe_capture) return;         /* 管道左段：缓冲留给 dispatch_line 搬运，不落盘 */
    if (redir_len < 0) return;
    int n = redir_len;
    redir_len = -1;
    int ino = fs_lookup(redir_path);
    if (ino < 0) ino = fs_createfile(redir_path);
    if (ino == FS_DENIED) {
        uart_puts("权限不够：写不了 "); uart_puts(redir_path); uart_puts("\n");
    } else if (ino < 0) {
        uart_puts("建不了文件（父目录缺？）: "); uart_puts(redir_path); uart_puts("\n");
    } else if (fs_setfile(ino, (const u8 *)redir_buf, (u32)n) < 0) {
        uart_puts("写文件失败（盘满？）: "); uart_puts(redir_path); uart_puts("\n");
    } else {
        uart_puts("已重定向 "); uart_putdec((u32)n);
        uart_puts(" 字节 -> "); uart_puts(redir_path); uart_puts("\n");
        if (redir_of) uart_puts("（输出超 2048 字节，已截断）\n");
    }
    redir_of = 0;
}

static void dispatch(char *s)
{
    char cmd[160], outp[128], inp[128];
    while (*s == ' ') s++;
    if (!*s) return;
    if (redir_parse(s, cmd, sizeof cmd, outp, sizeof outp, inp, sizeof inp) < 0) {
        uart_puts("重定向语法错：> / < 后面要紧跟路径，且各只能出现一次\n");
        return;
    }
    if (!*cmd) return;

    /* 输入重定向：先把 < 文件整份读进 stdin_buf（目前只有 write 消费它）。
       管道右段的 stdin 由 dispatch_line 预先填好，这里不能清掉。 */
    if (!pipe_stage) redir_in_len = -1;
    if (inp[0]) {
        char rp[128];
        if (path_resolve(inp, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
        int ino = fs_lookup(rp);
        if (ino < 0)  { uart_puts("没有这个文件: "); uart_puts(rp); uart_puts("\n"); return; }
        int n = 0;
        /* 分块填满 stdin_buf（含 NUL 位），超过 2047 字节就明确报错，不静默截断 */
        while (n < (int)sizeof stdin_buf - 1) {
            int k = fs_readat(ino, (u32)n, (u8 *)stdin_buf + n,
                              (u32)(sizeof stdin_buf - 1 - (u32)n));
            if (k < 0) { n = k; break; }
            if (k == 0) break;
            n += k;
        }
        if (n == FS_DENIED) { uart_puts("权限不够：私密文件，只有属主和 root 能读\n"); return; }
        if (n < 0)   { uart_puts("读不了（是目录？私密？）: "); uart_puts(rp); uart_puts("\n"); return; }
        if (n == (int)sizeof stdin_buf - 1) {
            int more = fs_readat(ino, (u32)n, (u8 *)stdin_buf, 1);
            if (more > 0) { uart_puts("输入文件太大（上限 2047 字节）\n"); return; }
        }
        redir_in_len = n;
    }

    /* 拆命令词和参数（重定向词已被剥掉） */
    char *cmdw = cmd;
    char *args = 0;
    char *p = cmd;
    while (*p && *p != ' ') p++;
    if (*p) {
        *p++ = 0;
        while (*p == ' ') p++;
        if (*p) args = p;
    }

    /* ⚠️ 输入支持检查必须在拆词之后、拿 cmdw（首词）比 —— 拿整行比 "write" 永远不等 */
    if (redir_in_len >= 0 && !pipe_stage && fs_strcmp(cmdw, "write") != 0) {
        uart_puts("『"); uart_puts(cmdw);
        uart_puts("』不支持输入重定向（< 目前只有 write 能吃：write 目标 < 源）\n");
        redir_in_len = -1;
        return;
    }
    if (redir_in_len >= 0 && pipe_stage && !is_stdin_consumer(cmdw)) {
        uart_puts("『"); uart_puts(cmdw);
        uart_puts("』不是管道消费者（cat / wc / grep / head / write）\n");
        redir_in_len = -1;
        return;
    }

    /* 输出重定向：布置好总闸再跑命令，跑完落盘 */
    if (outp[0]) {
        if (path_resolve(outp, redir_path, sizeof redir_path) < 0) { uart_puts("路径太长\n"); return; }
        redir_len = 0;
        redir_of  = 0;
        redir_on  = 1;
    }
    for (const struct cmdent *k = CMDS; k->name; k++) {
        if (fs_strcmp(cmdw, k->name) == 0) {
            k->fn(args ? args : "");   /* 无参数命令给空串，别让命令里解引用 NULL */
            redir_finish();
            return;
        }
    }
    redir_finish();                       /* 先收闸：未知命令的抱怨走串口，不进文件（相当于 stderr） */
    uart_puts("未知命令: "); uart_puts(cmdw); uart_puts("（help 看清单）\n");
}

/* ---------------- 阶段6④：单级管道  a | b ----------------
   做法复用现成的「uart_putc 唯一总闸 + redir_buf」：
     左段：开闸把输出收进 redir_buf，redir_finish 因 pipe_capture 只收闸不落盘；
     搬运：丢掉 uart_puts 为每个 \n 追加的 \r，把干净文本放进 stdin_buf；
     右段：cat / wc / grep / head / write 从 stdin_buf 消费，可再接 > 写文件。
   明确边界（写进 help，不偷偷做半套）：只支持单级；左段不能带 > / <；
   左段若是 run/crash 这类不返回的命令，管道不成立。 */
/* 桌面 P2：改成非 static 导出，图形终端（gfxterm.c）也走同一个分发入口，
   于是 help / ls / net / install yes / 管道 / 重定向等全部命令都能在图形界面里跑。 */
void shell_dispatch_line(char *s)
{
    char *bar = 0;
    for (char *p = s; *p; p++) if (*p == '|') { bar = p; break; }
    if (!bar) { dispatch(s); return; }
    for (char *p = bar + 1; *p; p++) if (*p == '|') {
        uart_puts("管道语法错：目前只支持单级 a | b\n"); return;
    }
    *bar = 0;
    char *right = bar + 1;
    while (*right == ' ') right++;
    char *left = s;
    while (*left == ' ') left++;
    { int l = (int)fs_strlen(left); while (l > 0 && left[l - 1] == ' ') left[--l] = 0; }
    if (!*left || !*right) { uart_puts("管道语法错：| 两边都要有命令\n"); return; }
    for (char *p = left; *p; p++) if (*p == '>' || *p == '<') {
        uart_puts("管道语法错：| 左段不能再带 > / <\n"); return;
    }

    /* 左段：捕获输出 */
    redir_path[0] = 0;
    redir_len = 0; redir_of = 0; redir_on = 1; pipe_capture = 1;
    dispatch(left);
    pipe_capture = 0; redir_on = 0;
    int n = redir_len < 0 ? 0 : redir_len;
    redir_len = -1;

    /* 搬运：去掉 \r，保留 \n */
    int m = 0;
    for (int i = 0; i < n && m < (int)sizeof(stdin_buf) - 1; i++) {
        if (redir_buf[i] == '\r') continue;
        stdin_buf[m++] = redir_buf[i];
    }
    stdin_buf[m] = 0;
    redir_in_len = m;

    /* 右段：消费 */
    pipe_stage = 1;
    dispatch(right);
    pipe_stage = 0;
    redir_in_len = -1;
    if (redir_of) uart_puts("（管道输出超 2048 字节，已截断）\n");
}

/* 62.0-ux：整行替换（历史 / Tab 补全后重画），清掉旧行再回显新行 */
static void shell_line_replace(const char *s)
{
    int old = linelen;
    uart_putc('\r');
    uart_puts("> ");
    for (int i = 0; i < old + 2; i++) uart_puts(" ");
    uart_putc('\r');
    uart_puts("> ");
    int n = 0;
    while (s[n] && n < (int)sizeof(line) - 1) { line[n] = s[n]; n++; }
    line[n] = 0;
    linelen = n;
    uart_puts(line);
}

static void on_char(char c)
{
    unsigned char uc = (unsigned char)c;
    static int esc_state = 0;      /* 0=普通 1=收到 ESC 2=收到 ESC [ */
    static int hist_i = -1;        /* -1=新行；>=0=正在浏览历史 */

    /* 方向键序列：ESC [ A/B/C/D（QEMU 串口与 USB HID 都转成这一串） */
    if (esc_state == 2) {
        esc_state = 0;
        if (c == 'A' || c == 'B') {
            char tmp[SHIST_LEN];
            int changed = (c == 'A')
                ? shell_hist_prev(line, tmp, sizeof tmp, &hist_i)
                : shell_hist_next(line, tmp, sizeof tmp, &hist_i);
            if (changed) shell_line_replace(tmp);
        }
        return;                    /* C/D（左右游标）暂不处理，别把控制字节回显 */
    }
    if (esc_state == 1) {
        esc_state = 0;
        if (c == '[') { esc_state = 2; return; }
    }
    if (c == 27) { esc_state = 1; return; }

    if (c == '\r' || c == '\n') {
        uart_puts("\n");
        line[linelen] = 0;
        shell_hist_push(line);
        hist_i = -1;
        linelen = 0;
        shell_dispatch_line(line);
        uart_puts("> ");
        return;
    }
    if (c == '\t') {
        char out[SHIST_LEN];
        int n = shell_complete(line, out, sizeof out);
        if (n == 1) shell_line_replace(out);
        return;
    }
    if (c == '\b' || c == 127) {
        if (linelen > 0) {
            /* UTF-8 退格要按「字符」删：末尾若是续字节(10xxxxxx)，一路回退到起始字节，
               否则会在行缓冲里留下半个汉字，之后拼出的序列全是坏的。
               上限 4 字节，坏序列最多删 4 个，不会一路吃到行首。 */
            int n = 1;
            while (n < 4 && n < linelen &&
                   ((unsigned char)line[linelen - n] & 0xC0) == 0x80) n++;
            linelen -= n;
            /* 终端/帧缓冲按显示列回退：3/4 字节 UTF-8（CJK/emoji）占双宽，需要擦两列 */
            int cols = (n >= 3) ? 2 : 1;
            for (int i = 0; i < cols; i++) uart_puts("\b \b");
        }
        return;
    }
    /* 可打印 ASCII 与所有 UTF-8 字节（>=0x80）都收。
       之前只放 c<127，中文的 3 个字节全被丢掉 → 输入中文只剩 ASCII 尾巴。
       fb_putc 自带 UTF-8 组码逻辑，回显到帧缓冲也能正确成字。 */
    if ((uc >= 32 && uc < 127) || uc >= 0x80) {
        if (linelen < (int)sizeof(line) - 1) {
            line[linelen++] = (char)uc;
            uart_putc((char)uc);
        }
    }
}

/* —— fs 类命令 —— */
static void ls_cb(const struct dirent *de, int ino, void *arg)
{
    (void)arg;
    int t = fs_filetype(ino);
    uart_puts(t == FS_T_DIR ? "d  " : "f  ");
    uart_puts(de->name);
    if (t == FS_T_FILE) {
        uart_puts("  ");
        uart_putdec((u32)fs_filesize(ino));
        uart_puts("B");
    }
    uart_puts("\n");
}
/* ---------------- 阶段5③：cwd + 相对路径（全在 shell 侧，fs.c 零改动） ---------------- */
/* 62.0-ux：cwd 定义已提前；这里保持原有段落说明不变。 */

/* 把输入路径解析成规范绝对路径：绝对路径直接用，相对路径接在 cwd 后；
   逐段处理 "."（本层）".."（上跳，到根为止）"//"（忽略）；太长返回 -1 */
static int path_resolve(const char *in, char *out, int cap)
{
    char tmp[288];
    int n;
    if (in && *in == '/') {
        n = (int)fs_strlen(in);
        if (n >= (int)sizeof tmp) return -1;
        fs_memcpy(tmp, in, (u32)n + 1);
    } else {
        int cl = (int)fs_strlen(cwd);
        int il = in ? (int)fs_strlen(in) : 0;
        if (cl + 1 + il >= (int)sizeof tmp) return -1;
        fs_memcpy(tmp, cwd, (u32)cl);
        tmp[cl] = '/';
        fs_memcpy(tmp + cl + 1, in ? in : "", (u32)il + 1);
    }
    int o = 0;
    out[o++] = '/';
    for (int i = 0; tmp[i]; ) {
        int s = i;
        while (tmp[i] && tmp[i] != '/') i++;
        int len = i - s;
        while (tmp[i] == '/') i++;
        if (len == 0 || (len == 1 && tmp[s] == '.'))
            continue;                                  /* 空段 / "."：跳过 */
        if (len == 2 && tmp[s] == '.' && tmp[s + 1] == '.') {
            if (o > 1) {                               /* 根上再 ".." 也留在根 */
                int e = o - 1;
                while (e > 0 && out[e] != '/') e--;
                o = (e == 0) ? 1 : e;                  /* 弹掉最后一段 */
            }
            continue;
        }
        if (o > 1) {                                   /* 根的 '/' 已在，其余段补 '/' */
            if (o + 1 >= cap) return -1;
            out[o++] = '/';
        }
        if (o + len >= cap) return -1;
        fs_memcpy(out + o, tmp + s, (u32)len);
        o += len;
    }
    out[o] = 0;
    return 0;
}

static void cmd_cd(char *a)
{
    char rp[128];
    if (path_resolve((a && *a) ? a : "/", rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    int ino = fs_lookup(rp);
    if (ino < 0)  { uart_puts("没有这个目录: "); uart_puts(rp); uart_puts("\n"); return; }
    if (!fs_isdir(ino)) { uart_puts("不是目录: "); uart_puts(rp); uart_puts("\n"); return; }
    fs_memcpy(cwd, rp, (u32)fs_strlen(rp) + 1);
}
static void cmd_pwd(char *a) { (void)a; uart_puts(cwd); uart_puts("\n"); }

/* ---------------- 第五十六轮：VFS /proc /dev 数据源 ----------------
 * 只在这里把内核真实数据接给 procfs；vfs.c 不依赖 kernel.c 全局。
 * 所有回调宿主单测用假数据替代，内核路径用真实 tick/mm/smp 数据。 */
static u32 pf_mem_total_kb(void)
{
    u32 tp, fp, ub, pb, lv, ac, fc, ec, bfc;
    mm_stat(&tp, &fp, &ub, &pb, &lv, &ac, &fc, &ec, &bfc);
    return tp * 4u;                       /* 页数 × 4KB = KB */
}
static u32 pf_mem_free_kb(void)
{
    u32 tp, fp, ub, pb, lv, ac, fc, ec, bfc;
    mm_stat(&tp, &fp, &ub, &pb, &lv, &ac, &fc, &ec, &bfc);
    return fp * 4u;
}
static u32 pf_uptime_sec(void) { return (u32)(tick / 10); }
static u32 pf_ncpu(void)
{
    u32 n = 0;
    for (int i = 0; i < 4; i++) if (smp_online[i]) n++;
    return n ? n : 1;
}
static struct procfs_source g_pfsrc = {
    pf_mem_total_kb, pf_mem_free_kb, pf_uptime_sec, rtc_now, LOS_VERSION, pf_ncpu
};

/* VFS 目录列表回调 → 内核串口格式（与 ls_cb 同风格，但不碰 dirent） */
static void vfs_ls_cb(const char *name, u16 type, u32 size, void *arg)
{
    (void)arg;
    uart_puts(type == 1 ? "d  " : "f  ");
    uart_puts(name);
    if (type != 1) { uart_puts("  "); uart_putdec(size); uart_puts("B"); }
    uart_puts("\n");
}

static void cmd_ls(char *a)
{
    char rp[128];
    const char *path;
    /* 第五十四轮：ls -l 长格式（真实墙钟 mtime）。只在这个新参数形式下走
       新回调；无参数 / `ls /etc` 等既有形式逐字不变，golden 基线不受影响。 */
    int long_fmt = 0;
    if (a && a[0] == '-' && a[1] == 'l' && (a[2] == 0 || a[2] == ' ')) {
        long_fmt = 1;
        a += 2;
        while (*a == ' ') a++;
        if (!*a) a = 0;
    }
    if (a && *a) {
        if (path_resolve(a, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
        path = rp;
    } else {
        path = cwd;                       /* 无参数 = 当前目录 */
    }
    int ino = fs_lookup(path);
    if (ino < 0) {
        /* 第五十六轮：VFS 挂载点目录列表；老路径不进入这里 */
        if (vfs_list_path(path, vfs_ls_cb, 0) == 0) return;
        uart_puts("没有这个路径: "); uart_puts(path); uart_puts("\n"); return;
    }
    if (!fs_isdir(ino)) { uart_puts("f  "); uart_puts(path); uart_puts("  "); uart_putdec((u32)fs_filesize(ino)); uart_puts("B\n"); return; }
    fs_list(ino, long_fmt ? ls_cb_long : ls_cb, 0);
}
static void cmd_cat(char *a)
{
    char rp[128];
    if (redir_in_len >= 0 && pipe_stage && (!a || !*a)) {
        /* 管道末端：cat 把 stdin 原样回显 */
        for (int i = 0; i < redir_in_len; i++) uart_putc(stdin_buf[i]);
        if (redir_in_len == 0 || stdin_buf[redir_in_len - 1] != '\n') uart_puts("\n");
        return;
    }
    if (!a || !*a) { uart_puts("用法: cat <路径>\n"); return; }
    if (path_resolve(a, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    int ino = fs_lookup(rp);
    if (ino < 0) {
        /* 第五十六轮：老路径优先；fs_lookup 失败且命中挂载点才走 VFS。
           /etc/hostname、/nope 等既有路径不会进入这里，golden 逐字不变。 */
        u8 vbuf[512];
        int vn = vfs_read_path(rp, vbuf, sizeof vbuf);
        if (vn >= 0) {
            for (int i = 0; i < vn; i++) uart_putc((char)vbuf[i]);
            if (vn == 0 || vbuf[vn - 1] != '\n') uart_puts("\n");
            return;
        }
        uart_puts("没有这个路径: "); uart_puts(rp); uart_puts("\n"); return;
    }
    if (fs_isdir(ino)) { uart_puts(a); uart_puts(" 是目录，不能 cat\n"); return; }
    /* 分块读：旧版一次性读 1023 字节，任何 >1KB 的文件都读不全（help 重定向到
       文件后就把后半段说明吞了）。fs_readat 按偏移取，循环到文件末尾。 */
    u8 buf[512];
    u32 off = 0;
    int last = 0, total = 0;
    for (;;) {
        int n = fs_readat(ino, off, buf, sizeof(buf));
        if (n == FS_DENIED) { uart_puts("权限不够：私密文件，只有属主和 root 能看\n"); return; }
        if (n < 0)  { uart_puts("读失败\n"); return; }
        if (n == 0) break;
        for (int i = 0; i < n; i++) uart_putc((char)buf[i]);
        last = buf[n - 1];
        off += (u32)n;
        total += n;
    }
    if (total == 0 || last != '\n') uart_puts("\n");
}
static void cmd_write(char *a)
{
    /* 阶段5④：write 目标 < 源 —— 整份吃 stdin_buf（按字节，可含换行），兼当文件复制 */
    if (redir_in_len >= 0) {
        if (!a || !*a) { uart_puts("用法: write 文件 < 源文件\n"); return; }
        char rp2[128];
        if (path_resolve(a, rp2, sizeof rp2) < 0) { uart_puts("路径太长\n"); return; }
        int ino = fs_lookup(rp2);
        if (ino < 0) ino = fs_createfile(rp2);
        if (ino == FS_DENIED) { uart_puts("权限不够：父目录不是你的: "); uart_puts(rp2); uart_puts("\n"); return; }
        if (ino < 0) { uart_puts("建不了文件（父目录缺？）: "); uart_puts(rp2); uart_puts("\n"); return; }
        int w = fs_setfile(ino, (const u8 *)stdin_buf, (u32)redir_in_len);
        if (w == FS_DENIED) { uart_puts("权限不够：这个文件不是你的，root 才能改\n"); return; }
        if (w < 0) { uart_puts("写失败（盘满？）\n"); return; }
        uart_puts("已写入 "); uart_putdec((u32)redir_in_len);
        uart_puts(" 字节 -> "); uart_puts(rp2); uart_puts("（来自 < 文件）\n");
        return;
    }
    if (!a) { uart_puts("用法: write <路径> <内容>\n"); return; }
    char *path = a;
    while (*a && *a != ' ') a++;
    char *text = 0;
    if (*a) {
        *a++ = 0;
        while (*a == ' ') a++;
        text = a;                     /* 内容 = 剩下整段（可为空串） */
    }
    if (!text) text = (char *)"";
    char rp[128];                              /* 阶段5③：路径走 cwd 解析 */
    if (path_resolve(path, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    path = rp;
    int ino = fs_lookup(path);
    if (ino < 0) ino = fs_createfile(path);
    if (ino == FS_DENIED) { uart_puts("权限不够：父目录不是你的（root 才能在这里建文件）: "); uart_puts(path); uart_puts("\n"); return; }
    if (ino < 0) { uart_puts("建不了文件（父目录不存在？盘满？）: "); uart_puts(path); uart_puts("\n"); return; }
    int w = fs_setfile(ino, (const u8 *)text, fs_strlen(text));
    if (w == FS_DENIED) { uart_puts("权限不够：这个文件不是你的，root 才能改\n"); return; }
    if (w < 0) { uart_puts("写失败（盘满？）\n"); return; }
    uart_puts("已写入 "); uart_putdec(fs_strlen(text)); uart_puts(" 字节 -> "); uart_puts(path); uart_puts("\n");
}
static void cmd_mkdir(char *a)
{
    char rp[128];
    if (!a || !*a) { uart_puts("用法: mkdir <路径>\n"); return; }
    if (path_resolve(a, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    int r = fs_mkdir(rp);
    if (r == FS_DENIED) { uart_puts("权限不够：父目录不是你的（root 才能在这里建目录）: "); uart_puts(rp); uart_puts("\n"); return; }
    if (r < 0) { uart_puts("建不了目录（已存在？父目录缺？）: "); uart_puts(rp); uart_puts("\n"); return; }
    uart_puts("已建目录 "); uart_puts(rp); uart_puts("\n");
}
static void cmd_rm(char *a)
{
    char rp[128];
    if (!a || !*a) { uart_puts("用法: rm <路径>\n"); return; }
    if (path_resolve(a, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    int r = fs_unlink(rp);
    if (r == FS_DENIED) { uart_puts("权限不够：这个文件不是你的，root 才能删: "); uart_puts(rp); uart_puts("\n"); return; }
    if (r < 0) { uart_puts("删不了（不存在？目录非空？）: "); uart_puts(rp); uart_puts("\n"); return; }
    uart_puts("已删除 "); uart_puts(rp); uart_puts("\n");
}
static void cmd_df(char *a)
{
    (void)a;
    u32 used = 0, total = 0;
    fs_statfs(&used, &total);
    uart_puts(fs_is_disk() ? "磁盘: 已用 " : "RAM 盘: 已用 ");   /* 按介质说实话（原来恒写 RAM 盘，磁盘模式下是错的） */
    uart_putdec(used); uart_puts(" / ");
    uart_putdec(total); uart_puts(" 块（");
    uart_putdec(used * 4); uart_puts(" KB / ");
    uart_putdec(total * 4); uart_puts(" KB）\n");
}

/* —— 阶段5：身份命令 —— */
static void cmd_whoami(char *a)
{
    (void)a;
    char nm[24];
    if (passwd_name_of(shell_uid, nm, sizeof(nm)) < 0) {
        uart_puts("uid="); uart_putdec((u32)shell_uid); uart_puts("（不在 /etc/passwd 里）\n");
        return;
    }
    uart_puts(nm); uart_puts(" (uid="); uart_putdec((u32)shell_uid); uart_puts(")\n");
}

static void cmd_su(char *a)
{
    const char *target = (a && *a) ? a : "root";
    int tuid = -1;
    if (passwd_lookup(target, &tuid) < 0) {
        uart_puts("没有这个用户: "); uart_puts(target); uart_puts("\n");
        return;
    }
    if (tuid == shell_uid) {
        uart_puts("已经是 "); uart_puts(target); uart_puts(" 了\n");
        return;
    }
    if (shell_uid != 0) {
        /* 非 root 切换要口令；root 切谁都免（教学简化） */
        uart_puts("口令:");
        char pw[64];
        blocking_getline(pw, sizeof(pw), 1);   /* 不回显 */
        if (shadow_verify(target, pw) != 0) {
            uart_puts("口令不对\n");
            return;
        }
    }
    shell_uid = tuid;
    fs_setuid(tuid);                           /* 文件系统侧同步换身份 */
    uart_puts("现在是 "); uart_puts(target);
    uart_puts("（uid="); uart_putdec((u32)tuid); uart_puts("），文件按这个身份管\n");
}

/* —— 老功能收编成命令 —— */
static void cmd_crash(char *a)
{
    if (a && fs_strcmp(a, "udf") == 0)       { crash_udf();     return; }
    if (a && fs_strcmp(a, "brk") == 0)       { crash_brk();     return; }
    if (a && fs_strcmp(a, "abort") == 0)     { crash_abort();   return; }
    if (a && fs_strcmp(a, "wronly") == 0)    { write_text_page(); return; }
    uart_puts("用法: crash udf|brk|abort|wronly（wronly=写只读页演示）\n");
}
static void cmd_mmu(char *a)    { (void)a; mmu_status(); }
static void cmd_tasks(char *a)  { (void)a; show_tasks(); }
static void cmd_el0(char *a)    { (void)a; enter_el0(); }
/* ---------------- 阶段6④：shell 小工具 ---------------- */
static void cmd_touch(char *a)
{
    if (!a || !*a) { uart_puts("用法: touch <路径>\n"); return; }
    char rp[128];
    if (path_resolve(a, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    int r = fs_touch(rp);
    if (r == FS_DENIED) { uart_puts("权限不够：不是你的文件，root 才能刷新时间\n"); return; }
    if (r < 0) { uart_puts("建不了（父目录缺？盘满？）: "); uart_puts(rp); uart_puts("\n"); return; }
    uart_puts("已 touch "); uart_puts(rp); uart_puts("\n");
}

static void cmd_mv(char *a)
{
    char *p = a;
    char *s1 = next_word(&p), *s2 = next_word(&p);
    if (!s1 || !s2) { uart_puts("用法: mv <源> <目标>\n"); return; }
    char r1[128], r2[128];
    if (path_resolve(s1, r1, sizeof r1) < 0 || path_resolve(s2, r2, sizeof r2) < 0) {
        uart_puts("路径太长\n"); return;
    }
    int r = fs_rename(r1, r2);
    if (r == -3)      { uart_puts("暂不支持移动目录（只改目录项，不维护 .. 与 nlink）\n"); return; }
    if (r == FS_DENIED) { uart_puts("权限不够：源文件属主 / 两个父目录都要能改\n"); return; }
    if (r < 0)        { uart_puts("移动失败（源不存在？目标已存在？盘满？）\n"); return; }
    uart_puts("已移动 "); uart_puts(r1); uart_puts(" -> "); uart_puts(r2); uart_puts("\n");
}

static void cmd_stat(char *a)
{
    if (!a || !*a) { uart_puts("用法: stat <路径>\n"); return; }
    char rp[128];
    if (path_resolve(a, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    int ino = fs_lookup(rp);
    if (ino < 0) { uart_puts("没有这个路径: "); uart_puts(rp); uart_puts("\n"); return; }
    int ty = fs_filetype(ino), sz = fs_filesize(ino);
    int uid = fs_inode_uid(ino), mt = fs_inode_mtime(ino), md = fs_inode_mode(ino);
    uart_puts("路径: "); uart_puts(rp); uart_puts("\n");
    uart_puts("inode: "); uart_putdec((u32)ino);
    uart_puts("  类型: ");
    uart_puts(ty == FS_T_DIR ? "目录" : (ty == FS_T_FILE ? "普通文件" : "未知"));
    uart_puts("  大小: "); uart_putdec((u32)(sz < 0 ? 0 : sz)); uart_puts(" 字节\n");
    uart_puts("属主 uid: "); uart_putdec((u32)(uid < 0 ? 0 : uid));
    uart_puts("  私密: "); uart_puts((md > 0 && (md & FM_PRIVATE)) ? "是" : "否");
    uart_puts("  mtime: "); uart_putdec((u32)(mt < 0 ? 0 : mt)); uart_puts(" 秒\n");
}

/* ---- 管道右段：stdin 消费者（只读 stdin_buf，不碰 fs）---- */
static void cmd_wc(char *a)
{
    (void)a;
    if (redir_in_len < 0) { uart_puts("用法: <命令> | wc\n"); return; }
    int lines = 0;
    for (int i = 0; i < redir_in_len; i++) if (stdin_buf[i] == '\n') lines++;
    if (redir_in_len > 0 && stdin_buf[redir_in_len - 1] != '\n') lines++;
    uart_putdec((u32)lines); uart_puts(" 行  ");
    uart_putdec((u32)redir_in_len); uart_puts(" 字节\n");
}

static void cmd_grep(char *a)
{
    if (!a || !*a) { uart_puts("用法: <命令> | grep <词>\n"); return; }
    if (redir_in_len < 0) { uart_puts("grep 需要管道输入\n"); return; }
    int kl = (int)fs_strlen(a), i = 0;
    while (i < redir_in_len) {
        int s = i;
        while (i < redir_in_len && stdin_buf[i] != '\n') i++;
        int len = i - s, found = 0;
        for (int j = 0; j + kl <= len; j++) {
            int k = 0;
            while (k < kl && stdin_buf[s + j + k] == a[k]) k++;
            if (k == kl) { found = 1; break; }
        }
        if (found) {
            for (int j = 0; j < len; j++) uart_putc(stdin_buf[s + j]);
            uart_puts("\n");
        }
        if (i < redir_in_len) i++;
    }
}

static void cmd_head(char *a)
{
    int n = 10;
    if (a && *a) {
        n = 0;
        for (char *p = a; *p >= '0' && *p <= '9'; p++) n = n * 10 + (*p - '0');
        if (n <= 0) n = 10;
    }
    if (redir_in_len < 0) { uart_puts("用法: <命令> | head [行数]\n"); return; }
    int lines = 0, i = 0;
    while (i < redir_in_len && lines < n) {
        while (i < redir_in_len && stdin_buf[i] != '\n') { uart_putc(stdin_buf[i]); i++; }
        if (i < redir_in_len) { uart_puts("\n"); i++; }
        lines++;
    }
}

/* ---------------- 批次 2：base64 文件进出通道 ----------------
   b64out：把文件编成 76 字符折行的纯文本，串口/图形终端复制即可带出系统。
   b64in ：粘贴同样的文本还原成文件。
   没有 U 盘驱动（USB 只做 HID）、没有应用层传输协议，这是最通用的通道。

   第四十八轮：去掉 4KB 上限。b64in 不再把整个文件攒进静态缓冲，而是逐行解码、
   攒满 FS_BLOCK 就 fs_append 落一次盘；先写同目录 .b64tmp 临时文件，全部成功
   （含帧头/帧尾的总字节数校验）后才 unlink 目标 + rename 替换，因此粘贴失败时
   目标文件原封不动，也不会留下半截文件。b64out 同步去掉截断并加帧标记。
   BSS 预算：复用原来的 4KB b64_scratch 作块缓冲，fs 侧不新增缓冲；
   只把输入 ring 从 1KB 提到 8KB（见 RING_SZ）。 */
#define B64_LIMIT 4096
static unsigned char b64_scratch[B64_LIMIT];

/* 同目录临时文件：/a/b/file → /a/b/.b64tmp。刻意放同目录，避免依赖 /tmp
   是否存在，也让「建文件要看父目录权限」与原实现完全一致。 */
static int b64_tmp_path(const char *rp, char *out, int cap)
{
    int last = -1;
    for (int i = 0; rp[i]; i++) if (rp[i] == '/') last = i;
    static const char suf[] = ".b64tmp";
    int dlen = last + 1;                       /* 目录部分长度，含末尾 '/' */
    if (dlen + (int)sizeof(suf) > cap) return -1;
    for (int i = 0; i < dlen; i++) out[i] = rp[i];
    for (int i = 0; i < (int)sizeof(suf); i++) out[dlen + i] = suf[i];
    return 0;
}

/* 识别 "-- LOONGOS-B64 BEGIN <n> --" / "-- LOONGOS-B64 END <n> --"。
   is_end: 0=BEGIN 1=END；size 回填声明的字节数；返回 0 表示不是帧行。
   这两行含空格与连字符，不满足 b64_lines() 的纯 base64 正则，天然被旧脚本过滤；
   不带帧的手工粘贴 / 老脚本仍完全兼容（那时不做总数校验）。 */
static int b64_frame(const char *ln, int *is_end, u32 *size)
{
    static const char pre[] = "-- LOONGOS-B64 ";
    int i = 0;
    while (pre[i]) { if (ln[i] != pre[i]) return 0; i++; }
    if (ln[i] == 'B' && ln[i+1] == 'E' && ln[i+2] == 'G' && ln[i+3] == 'I' && ln[i+4] == 'N') {
        *is_end = 0; i += 5;
    } else if (ln[i] == 'E' && ln[i+1] == 'N' && ln[i+2] == 'D') {
        *is_end = 1; i += 3;
    } else return 0;
    if (ln[i] != ' ') return 0;
    i++;
    u32 v = 0; int any = 0;
    while (ln[i] >= '0' && ln[i] <= '9') {
        v = v * 10 + (u32)(ln[i] - '0'); any = 1; i++;
    }
    if (!any) return 0;
    *size = v;
    return 1;
}

/* 攒满一块就落盘；错误文案集中在这里，避免主循环里重复 */
static int b64_flush(int ino, const u8 *buf, u32 n)
{
    if (!n) return 0;
    int r = fs_append(ino, buf, n);
    if (r == FS_DENIED) { uart_puts("权限不够：临时文件不是你的\n"); return -1; }
    if (r < 0) { uart_puts("写失败（盘满？）\n"); return -1; }
    return 0;
}

static void cmd_b64out(char *a)
{
    if (!a || !*a) { uart_puts("用法: b64out <路径>\n"); return; }
    char rp[128];
    if (path_resolve(a, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    int ino = fs_lookup(rp);
    if (ino < 0) { uart_puts("没有这个文件: "); uart_puts(rp); uart_puts("\n"); return; }
    if (fs_isdir(ino)) { uart_puts(a); uart_puts(" 是目录\n"); return; }
    int fsz = fs_filesize(ino);
    if (fsz < 0) { uart_puts("读失败\n"); return; }
    uart_puts("-- LOONGOS-B64 BEGIN "); uart_putdec((u32)fsz); uart_puts(" --\n");
    /* 流式：每 57 字节(=3*19) 编成 76 字符一行，只有末块带 '=' 填充。
       输出走 uart_putc 唯一总闸，因此也支持 `b64out x > out.txt`（受 2KB 重定向缓冲限制）。
       第四十八轮去掉 off >= B64_LIMIT 的截断，一直读到文件末尾。 */
    u8 raw[57];
    char enc[80];
    u32 off = 0, total = 0;
    for (;;) {
        int n = fs_readat(ino, off, raw, (u32)sizeof raw);
        if (n == FS_DENIED) { uart_puts("权限不够：私密文件，只有属主和 root 能看\n"); return; }
        if (n < 0)  { uart_puts("读失败\n"); return; }
        if (n == 0) break;
        int e = b64_encode(raw, n, enc);
        for (int i = 0; i < e; i++) uart_putc(enc[i]);
        uart_puts("\n");
        off += (u32)n; total += (u32)n;
    }
    uart_puts("-- LOONGOS-B64 END "); uart_putdec(total); uart_puts(" --\n");
    uart_puts("-- "); uart_putdec(total);
    uart_puts(" 字节文件的 base64；复制后 b64in 还原 --\n");
}

static void cmd_b64in(char *a)
{
    if (!a || !*a) { uart_puts("用法: b64in <路径>  （随后逐行粘贴 base64，空行或 . 结束）\n"); return; }
    char rp[128], tp[128];
    if (path_resolve(a, rp, sizeof rp) < 0) { uart_puts("路径太长\n"); return; }
    if (b64_tmp_path(rp, tp, sizeof tp) < 0) { uart_puts("路径太长\n"); return; }

    /* 先清掉上次失败可能残留的临时文件，再建干净空文件。之所以不能像旧版那样
       「输入全部合法之后才动文件系统」，是因为现在要边收边写盘；作为补偿，
       所有失败路径都 unlink 掉临时文件，真正的目标文件自始至终没被碰过。 */
    if (fs_lookup(tp) >= 0) fs_unlink(tp);
    int tino = fs_createfile(tp);
    if (tino == FS_DENIED) { uart_puts("权限不够：父目录不是你的\n"); return; }
    if (tino < 0) { uart_puts("建不了临时文件（父目录缺 / 目录满？）\n"); return; }

    uart_puts("粘贴 base64（每行字符数为 4 的倍数；单独一行 . 或空行结束）：\n");
    ring_dropped = 0;                /* 只统计本次粘贴，开机以来的旧溢出不算 */
    unsigned char *dec = b64_scratch;
    unsigned char line_dec[160];     /* 一行最多 158 字符 → 最多 118 字节，够 */
    int got = 0, bad = 0;            /* got = 当前 4KB 块内已攒字节 */
    u32 total = 0, want = 0, end_size = 0;
    int saw_begin = 0, saw_end = 0;
    char ln[160];
    for (;;) {
        /* hidden=1：粘贴期间**不回显**。回显要占用串口 TX，而 TX 是轮询等待
           FR_TXFF 的——一旦 pty 输出缓冲被回显灌满，uart_putc 会自旋等 TX，
           卡住 blocking_getline 取环，输入环被 ISR 持续灌入而溢出丢字符。 */
        blocking_getline(ln, sizeof ln, 1);
        if (ln[0] == 0 || (ln[0] == '.' && ln[1] == 0)) break;

        /* 帧头/帧尾不参与解码，也不做 4 倍数校验 */
        int is_end = 0; u32 fsz = 0;
        if (b64_frame(ln, &is_end, &fsz)) {
            if (is_end) { saw_end = 1; end_size = fsz; }
            else        { saw_begin = 1; want = fsz; }
            continue;
        }
        /* 传输中已有字符被输入环丢弃：宁可放弃也不写半截/坏文件 */
        if (ring_dropped) {
            uart_puts("输入在传输中丢失（请放慢 / 逐行粘贴），已放弃\n");
            bad = 1; break;
        }
        /* 逐行解码要求行内有效字符数是 4 的倍数，否则跨行的 bit 会被静默丢掉、
           还原出的文件是坏的。标准折行（64/76）都满足；不满足就明确拒绝。 */
        int q = 0;
        for (char *p = ln; *p; p++)
            if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') q++;
        if ((q & 3) != 0) { uart_puts("本行字符数不是 4 的倍数，请按 76 字符折行粘贴\n"); bad = 1; break; }
        int r = b64_decode(ln, line_dec, (int)sizeof line_dec);
        if (r < 0) { uart_puts("含非法 base64 字符或单行过长，已放弃\n"); bad = 1; break; }
        /* 一行 57 字节可能跨 4KB 块边界，所以逐字节喂，攒满就落盘 */
        for (int i = 0; i < r; i++) {
            dec[got++] = line_dec[i];
            total++;
            if (got == B64_LIMIT) {
                if (b64_flush(tino, dec, (u32)got) < 0) { bad = 1; break; }
                got = 0;
            }
        }
        if (bad) break;
    }
    if (!bad && got && b64_flush(tino, dec, (u32)got) < 0) bad = 1;
    if (!bad && ring_dropped) {
        uart_puts("输入缓冲溢出，有字符丢失，已放弃（请分次少量粘贴）\n");
        bad = 1;
    }
    /* 帧完整性：只要出现了帧标记，就必须 BEGIN/END 成对且声明字节数与实收一致。
       没出现帧标记 = 旧格式（手工粘贴 / 老脚本），保持兼容，不做总数校验。 */
    if (!bad && (saw_begin || saw_end) &&
        (!saw_begin || !saw_end || want != end_size || want != total)) {
        uart_puts("帧头/帧尾不完整或字节数不符，已放弃\n");
        bad = 1;
    }
    if (bad) { fs_unlink(tp); return; }

    /* 全部成功才动目标：数据已完整落在临时 inode 里，这里只是改目录项。
       若删除/改名失败，保留临时文件并明确告知路径，不静默丢数据。 */
    if (fs_lookup(rp) >= 0 && fs_unlink(rp) < 0) {
        uart_puts("无法覆盖目标（权限 / 是目录？）；完整数据仍在 ");
        uart_puts(tp); uart_puts("\n");
        return;
    }
    if (fs_rename(tp, rp) < 0) {
        uart_puts("替换失败；完整数据仍在 "); uart_puts(tp); uart_puts("\n");
        return;
    }
    uart_puts("已写入 "); uart_putdec(total); uart_puts(" 字节 -> "); uart_puts(rp); uart_puts("\n");
}

/* 62.0-ux：效率命令（刻意不进 help / golden，保持 29 条基线逐字不变） */
static void cmd_history(char *a)
{
    (void)a;
    shell_hist_dump();
}

static void cmd_clear(char *a)
{
    (void)a;
    extern void gfxterm_clear(void);
    gfxterm_clear();
}

static void cmd_echo(char *a)
{
    if (a && *a) { uart_puts(a); uart_puts("\n"); }
    else uart_puts("\n");
}

static void cmd_help(char *a)
{
    (void)a;
    uart_puts(
        "命令清单:\n"
        "  ls [路径]            列目录（无路径=当前目录）\n"
        "  cd [路径]            切换当前目录（默认 /；支持 . .. 和相对路径）\n"
        "  pwd                  看当前目录\n"
        "  cat <路径>           看文件\n"
        "  write <路径> <内容>  建/覆写文件\n"
        "  mkdir <路径>         建目录\n"
        "  rm <路径>            删文件或空目录\n"
        "  df                   内存盘用量\n"
        "  touch <路径>         建空文件；已存在则刷新修改时间\n"
        "  mv <源> <目标>       改名 / 移动文件（不支持目录）\n"
        "  stat <路径>          看 inode / 类型 / 大小 / 属主 / 时间\n"
        "  b64out <路径>        文件编成 base64 文本带出系统（任意大小，76字符折行+帧标记）\n"
        "  b64in  <路径>        粘贴 base64 还原文件（任意大小，. 或空行结束）\n"
        "  管道: a | b          单级；右段可用 cat / wc / grep <词> / head [n] / write\n"
        "        ls /etc | wc | cat    （左段不能带 > <，右段可再接 > 写文件）\n"
        "  whoami               当前身份\n"
        "  su [用户]            切换用户（要口令；root 免）——默认 root/demo\n"
        "  run <路径> [参数…]   跑用户程序（如 run /bin/cat、run /bin/args hello world）\n"
        "  重定向: cmd > 文件   把命令输出写进文件（如 ls /etc > t.txt）\n"
        "           write 目标 < 源  把源文件整份写给目标（= 文件复制）\n"
        "  mmu | tasks | el0    MMU 状态 / 任务表 / 进 EL0 演示\n"
        "  crash udf|brk|abort|wronly   崩溃演示（都会转储+自愈）\n"
        "  bench                内核微基准（内存/帧缓冲性能）\n"
        "  disks | disktest     看 virtio 磁盘 / 读写自测（写盘尾 8 扇区）\n"
        "  scsi | rng [N]       看 virtio-scsi / 取 N 字节真随机熵（默认 32）\n"
        "  install yes          把系统装到硬盘（会清空整块盘！需从 ISO 启动）\n"
        "  net | net dhcp       初始化网卡 / 走 DHCP 拿 IP\n"
        "  net static <ip> [掩码] [网关]   手配 IP\n"
        "  net list             列出全部网卡（多网卡 / 多型号）\n"
        "  net select <序号>    切换到指定网卡（序号见 net list）\n"
        "  net auto             自动选链路 up 的卡\n"
        "  ifconfig             看网卡状态 / IP / 统计 / ARP 缓存\n"
        "  ping <ip> [1-10]     ICMP ping（带 RTT）\n"
        "  tcp get <ip> <端口>  建 TCP 连接并读最多 3 秒（80 自动发 GET）\n"
        "  cpu                  看多核：哪几颗在线 / 计数是否在涨\n"
        "  desktop             进图形桌面（开机默认；Ctrl+Shift+F1 返回终端）\n"
        "  mousecal            看/设鼠标偏移（桌面开始菜单可点靶心自动校准）\n"
        "  poweroff|reboot      关机 / 重启（等价虚拟机管理器的关机/重启按钮）\n"
        "  help                 本清单\n");
}

static void shell_loop(void)
{
    for (;;) {
        { extern void smp_tick_inc(void); smp_tick_inc(); }   /* 阶段9：CPU0 自己的 per-CPU tick */
        usb_kbd_poll();              /* 阶段6②：先收 USB 键盘事件，再睡 */
        net_poll();                  /* 阶段7：顺手收网络包（ping 应答/DHCP 都在这处理） */
        /* 第四十六轮 ARM 加固：wfi 之前三件事
           ① sys_dsb() —— 弱内存序下保证本轮对设备/DMA 的 store 全部落地再睡；
           ② daifclr #2 —— 兜底确保 IRQ 未被屏蔽：任何异常恢复路径若留下 I=1，
              wfi 可能永远不醒（整机假死）。这是「用着用着死机」的最后一道防线；
           ③ isb —— 上下文同步，确保后续指令在新的 DAIF 状态下执行。 */
        sys_dsb();
        __asm__ volatile("msr daifclr, #2" ::: "memory");
        arm_isb();
        arm_wfi();                   /* 睡到下一个中断来 */
        char c;
        while (ring_pop(&c))
            on_char(c);
    }
}

/* 启动期异常恢复：把还没做的初始化补齐，然后进桌面。
   只在 el1_landing 且 g_boot_complete=0 时调用一次；再异常由 g_boot_recovering 拦住，
   避免在同一个坑里递归。 */
static void boot_recover_from_landing(void)
{
    if (g_boot_stage < 2) {
        tasks[0].stack_top = (u64)_stack_top;
        tasks[1].stack_top = (u64)&t1_stack[sizeof(t1_stack)];
        task_create(1, task1_main, "worker");
        g_boot_stage = 2;
        uart_puts("[boot] 补 tasks\n");
    }
    if (g_boot_stage < 3) {
        u64 freq;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        if (freq) timer_init(10);
        g_boot_stage = 3;
        uart_puts("[boot] 补 timer\n");
    }
    if (g_boot_stage < 4) {
        virtio_input_init();
        if (!virtio_input_present()) usb_kbd_init();
        g_boot_stage = 4;
        uart_puts("[boot] 补 usb\n");
    }
    if (g_boot_stage < 5) {
        g_boot_stage = 5;   /* 网络是可选项：桌面先起来，net 可在终端里手动再配 */
        uart_puts("[boot] 跳过 net，直接进桌面\n");
    }
    if (g_boot_stage < 6) {
        (void)fwc_payload_setup();
        uart_puts("[fb  ] base="); uart_puthex((u64)fb_mem);
        uart_puts(" w="); uart_putdec((u32)fb_w);
        uart_puts(" h="); uart_putdec((u32)fb_h);
        uart_puts(" stride="); uart_putdec((u32)fb_stride); uart_puts("\n");
        if (fb_mem && fb_w > 0 && fb_h > 0)
            gfx_init((void *)fb_mem, (int)fb_w, (int)fb_h, (int)fb_stride);
        g_boot_stage = 6;
    }
    if (gfx_ready()) {
        g_boot_complete = 1;
        g_boot_stage = 7;
        uart_puts("[boot] 从异常点补进桌面\n");
        if (fwc_boot_classic()) {
            run_desktop_switch(0);
        } else {
            run_mac_desktop();
        }
    } else {
        uart_puts("[boot] 帧缓冲不可用，无法进桌面（检查 bootinfo w/h/bpp）\n");
    }
}

/* eret 回内核的着陆点：EL0 的 SVC 把我们送到这，重新接管 shell */
static void __attribute__((noinline)) el1_landing(void)
{
    /* 阶段5④：run 是"一去不复返"的命令（exit 后 eret 直达这里、抛弃 dispatch 栈帧），
       输出重定向的收闸必须在着陆点补做——否则闸门一直开着，把后续提示符和下一条命令的
       输出全吸进文件，直到某次 dispatch 末尾才被顺手冲刷（实测 df 的输出就这么丢的）。
       redir_finish 幂等：没开闸（redir_len<0）时直接返回。fault 路径也走这里，一并覆盖。 */
    redir_finish();
    /* 第五十七轮：exit/fault/看门狗任一路径撤回内核时，回收该轮 fork 出的所有
       子进程页并把用户 L3 切回全局表——保证跨 run 零泄漏（mmstat 可量化）。 */
    proc_reset_all();
    uart_puts("[el1] 已从 EL0 撤回内核，stage="); uart_putdec((u32)g_boot_stage);
    uart_puts(" kind="); uart_putdec((u32)g_diag_kind);
    if (g_diag_kind) {
        uart_puts(" ESR="); uart_puthex(g_diag_esr);
        uart_puts(" FAR="); uart_puthex(g_diag_far);
        uart_puts(" ELR="); uart_puthex(g_diag_elr);
    }
    uart_puts("\n");
    /* 启动没走完就发生异常：先补完初始化，别再直接掉串口。手机端
       （ARM 虚拟机 App）在 [user] 之后出异常时 gfx_ready() 还是假，
       原来那条分支进不去桌面，只剩一个 ">"。 */
    if (!g_boot_complete) {
        if (g_boot_recovering) {
            if (g_boot_stage < 7) g_boot_stage++;
            uart_puts("[boot] 恢复中再次异常，跳过失败阶段 stage=");
            uart_putdec((u32)g_boot_stage); uart_puts("\n");
        } else {
            g_boot_recovering = 1;
            uart_puts("[boot] 桌面未完成，从着陆点继续初始化\n");
        }
        boot_recover_from_landing();
        if (gfx_ready()) g_boot_recovering = 0;
    }
    /* 桌面 P2：图形终端里跑 run / el0 / crash 这类「不按原路返回」的命令后，
       不能掉回纯串口 shell —— 否则桌面凭空消失。桌面仍接管屏幕时重新进入，
       desktop_run() 内部状态（G_inited）保留，退出后自然回到下面的 shell_loop。 */
    if (gfx_screen_owned()) {
        g_boot_complete = 1;
        run_desktop_switch(0);
    } else if (gfx_ready()) {
        g_boot_complete = 1;
        run_desktop_switch(1);
    }
    uart_puts("> ");
    shell_loop();
}

void kernel_main(unsigned long bootinfo)
{
    g_bi = (struct bootinfo *)bootinfo;   /* stub 通过 x0 传进来 */
    fb_res_load();                        /* 读 opt/loongos.res 预设（缺省 800x600） */
    raw_str("[probe] A pl011 ok\n");
    /* B4：裸 ELF 启动 x0=0 时，通过 QEMU fw_cfg 自建 ramfb 显示底座 */
    if (!g_bi || g_bi->magic != BOOTINFO_MAGIC) {
        if (fwc_ramfb_setup() == 0) {
            g_bi = &ramfb_bi;
            uart_puts("[fb  ] fwcfg ramfb 已配置 ");
            uart_putdec(g_res_w); uart_puts("x"); uart_putdec(g_res_h); uart_puts("\n");
        }
    } else if (g_res_cfg &&
               (g_bi->width != g_res_w || g_bi->height != g_res_h)) {
        /* UEFI GOP 实际模式与请求不同（典型：AAVMF + ramfb 固件只给 800x600）。
           若本机有 etc/ramfb（QEMU -device ramfb），ExitBootServices 之后直接
           重建 ramfb surface 到请求分辨率；保留 stub 读进来的安装载荷地址，
           否则 install 会丢 ESP 载荷。没有 ramfb 就安心用固件 GOP 模式。 */
        if (fwc_ramfb_setup() == 0) {
            ramfb_bi.img_addr = g_bi->img_addr;
            ramfb_bi.img_size = g_bi->img_size;
            g_bi = &ramfb_bi;
            uart_puts("[fb  ] fwcfg ramfb 重新协商 ");
            uart_putdec(g_res_w); uart_puts("x"); uart_putdec(g_res_h); uart_puts("\n");
        }
    }
    fb_init();                            /* 有 GOP/ramfb 就把字也画到屏幕上 */
    raw_str("[probe] B fb_init ok\n");
    raw_str("[probe] C raw_hex="); raw_hex((u64)bootinfo); raw_str("\n");
    uart_puts("[boot] bi="); uart_puthex((u64)bootinfo);
    raw_str("\n[probe] D uart_puthex ok\n");
    if (g_bi) {
        uart_puts(" magic="); uart_puthex(g_bi->magic);
        uart_puts(" base="); uart_puthex(g_bi->base);
        uart_puts(" img="); uart_puthex(g_bi->img_addr);
        uart_puts(" isz="); uart_puthex(g_bi->img_size);
    }
    uart_puts("\n");
    uart_puts("\n========================================\n");
    uart_puts("  灵珑系统 | LoongOS stage5 - 用户与权限\n");
    uart_puts("========================================\n");

    gic_init();
    uart_puts("[gic ] GICv"); uart_putdec(gic_ver); uart_puts(" + PL011 RX 中断已开\n");

    mmu_init();
    uart_puts("[mmu ] MMU 已开启：内核 text 只读、data 可写、设备 Device 映射\n");

/* ---- 第五十四轮地基初始化：全部静默，golden_behavior.txt 启动日志逐字不变 ----
     * 顺序有讲究：必须排在 mmu_init 之后（堆窗口/PL031 都要走页表映射），
     * 且排在 fs_init 之前（这样格式化演示文件时 inode.wall 就能盖真实墙钟）。
     * ① RTC：读 PL031，判定读数可信度；② mm：从候选 RAM 窗口里挑一个不和
     *    GOP 帧缓冲 / ramfb / ESP 镜像重叠的 8MB 段；③ fs 注入墙钟回调。
     * 三者都不 uart_puts，也不改任何既有打印。 */
    rtc_init();
    {
        const u64 cand[3] = { MM_WIN_CAND0, MM_WIN_CAND1, MM_WIN_CAND2 };
        u64 win = MM_WIN_CAND0;
        for (int ci = 0; ci < 3; ci++) {
            u64 s = cand[ci], e = s + MM_WIN_SIZE;
            int clash = 0;
            /* GOP 帧缓冲（UEFI bootinfo） */
            if (g_bi && g_bi->magic == BOOTINFO_MAGIC && g_bi->base && g_bi->size) {
                u64 fs_ = g_bi->base, fe = g_bi->base + g_bi->size;
                if (s < fe && fs_ < e) clash = 1;
            }
            /* ramfb 显示缓冲 FB_PHYS（裸 ELF 启动路径；按本次选定分辨率算大小） */
            {
                u64 fs_ = 0x41000000UL, fe = fs_ + (u64)g_res_w * 4u * g_res_h;
                if (s < fe && fs_ < e) clash = 1;
            }
            /* ESP 镜像缓冲（安装器要用，绝不能被堆踩） */
            if (g_bi && g_bi->img_addr && g_bi->img_size) {
                u64 fs_ = g_bi->img_addr, fe = g_bi->img_addr + g_bi->img_size;
                if (s < fe && fs_ < e) clash = 1;
            }
            /* 安装盘载荷专用窗口：fw_cfg 路径要等到后面 fwc_payload_setup() 才填
               g_bi->img_addr，此刻还是 0，上面那条避让形同虚设。必须按固定地址
               预避让 —— 否则 CAND2(0x46000000) 会与载荷(0x47000000 起 16MB)
               重叠 8MB，堆被载荷直接覆盖，之后 kmalloc 拿到的全是脏数据。 */
            {
                u64 fs_ = INST_PAYLOAD_PHYS, fe = fs_ + 16UL * 1024 * 1024;
                if (s < fe && fs_ < e) clash = 1;
            }
            if (!clash) { win = s; break; }
        }
        mm_init((void *)win, (u32)MM_WIN_SIZE);
    }
    fs_set_wallclock(rtc_now);
    g_boot_wall = rtc_now();          /* uptime 的开机墙钟基准 */
    ufd_init();                        /* 第五十五轮：fd/pipe 对象层开机态（静默） */
    sched_init(&g_sched);              /* 58.0-B：调度器开机态（静默，不进 golden） */
    loong_init();                      /* LOONG 包管理器：堆分配索引/记账（静默） */

    /* 阶段9：拉起从核（默认启用——用户要求「把核心都用起来」）。
       从核平时 wfi 真睡（宿主 CPU ≈0%），只在收到 SGI 时被唤醒认领工作；
       不开周期定时器，避免空转烧核。多核下串口 SPI(33) 已在 gic_init 钉到 CPU0，
       主核 shell 输入不受影响。 */
    { extern void smp_pcpu_setup(unsigned long); smp_pcpu_setup(0); }
    smp_set_gic_ver((int)gic_ver);
    smp_online[0] = 1;
    {
        unsigned long mask = 0;
        extern volatile int smp_no_conduit;
        int n = smp_start(&mask);
        uart_puts("[smp ] PSCI 拉起从核 "); uart_putdec((u32)n); uart_puts(" 个");
        if (n > 0) {
            uart_puts("（");
            int first = 1;
            for (int i = 1; i < 4; i++) if (mask & (1ul << i)) {
                if (!first) uart_puts(",");
                uart_puts("cpu"); uart_putdec((u32)i); first = 0;
            }
            uart_puts("）");
            int ok = 0;
            /* 200000 次 yield 在 TCG 下只有几十毫秒，第 3 个从核常常还没跑到
               置位那一步就超时 → 日志误报「拉起 3 个，在线 2 个」。加到 200 万次
               （TCG 约 1 秒）留足余量；真起不来的核最多多等这一秒。 */
            for (int i = 1; i < 4; i++) if (mask & (1ul << i)) ok += smp_wait_online((unsigned long)i, 2000000);
            uart_puts("，在线 "); uart_putdec((u32)ok); uart_puts(" 个");
        } else if (smp_no_conduit) {
            uart_puts("（本机无 PSCI conduit，跳过从核）");
        }
        uart_puts("\n");
    }

    /* 中文自检：把 .rodata 里两个汉字按字节打到串口（纯 ASCII hex）。
       若下游把 ≥0x80 的字节降级成 '?'，这行的 hex 仍能证明内核侧数据是否正确：
       "灵珑" = e7 81 b5 e7 8f 91；这里出现别的值 = 内核内存/字符串真的坏了。 */
    {
        const char *chk = "灵珑";
        uart_puts("[strchk] zh-bytes=");
        for (int i = 0; chk[i]; i++) {
            if (i) uart_putc(' ');
            uart_puthex2((u8)chk[i]);
        }
        uart_puts("\n");
    }

    /* ---- 阶段6③：先看有没有装好的磁盘系统，有就挂它，没有就用内存盘 ----
     * 2026-11-09 优化：探测链改由 blkdev 的驱动表驱动（blk_probe_all 依次
     * init，遇第一个成功即停，顺序 = 历史 vb→vs→nv）。后续新增磁盘驱动
     * 只需在 blkdev.c 的 blk_drivers[] 注册，不必再改这段启动逻辑。
     * ⚠️ disk_kind 取 blk_active 索引对应的名字，不能用 blk_name()：后者按
     *    运行时 present 查询，legacy 初始化成功时 vb_ok 仍为 0，会返回 "none"，
     *    与历史打印不符。打印字节流保持逐字一致（拆成 3 次 puts 结果相同）。 */
    int fs_ready = 0;
    int disk_ok = (blk_probe_all() == 0);
    const char *disk_kind = disk_ok ? blk_drivers[blk_active]->name : "none";
    if (disk_ok) {
        uart_puts("[disk] "); uart_puts(disk_kind); uart_puts(" 就绪，容量 ");
    } else {
        uart_puts("[disk] 磁盘初始化失败（scsi r=");
        uart_putdec((u32)(-blk_init_rc[1]));
        uart_puts(" nvme r="); uart_putdec((u32)(-blk_init_rc[2]));
        uart_puts("）→ 内存盘\n");
    }
    if (disk_ok) {
        uart_putdec((u32)(vb_capacity_bytes() / (1024 * 1024)));
        uart_puts(" MB ("); uart_puts(disk_kind); uart_puts(")\n");
        static u8 mbr[512];
        if (vb_read(0, mbr, 1) == 0 && mbr[510] == 0x55 && mbr[511] == 0xAA) {
            for (int i = 0; i < 4; i++) {
                u8 *e = mbr + 446 + i * 16;
                u32 lba = (u32)e[8] | ((u32)e[9] << 8) | ((u32)e[10] << 16) | ((u32)e[11] << 24);
                u32 cnt = (u32)e[12] | ((u32)e[13] << 8) | ((u32)e[14] << 16) | ((u32)e[15] << 24);
                if (e[4] != 0x99 || !lba || !cnt) continue;      /* 0x99 = LoongOS 数据分区 */
                u32 nblk = cnt / 8;
                int r = fs_mount_disk(lba, nblk);
                if (r == 0) {
                    uart_puts("[fs  ] 已挂载磁盘分区（持久存储） 起始LBA=");
                    uart_putdec(lba); uart_puts(" 块数="); uart_putdec(fs_blocks());
                    uart_puts("\n");
                    /* 纯 ASCII 标记：自动化测试只认这行（中文在部分宿主环境下会被降级成 '?'） */
                    uart_puts("[fs  ] MOUNTED-DISK lba=");
                    uart_putdec(lba); uart_puts(" blocks="); uart_putdec(fs_blocks());
                    uart_puts("\n");
                    fs_ready = 1;
                } else {
                    /* 空白数据分区（新盘/未格式化）→ 首次使用自动格式化。
                       只对「全零分区头」这么做；非零却挂不上（文件系统损坏）绝不自动格，
                       避免误删数据 —— 回落内存盘并提示。 */
                    static u8 zsec[512];
                    int blank = (vb_read(lba, zsec, 1) == 0);
                    for (int k = 0; k < 512 && blank; k++) if (zsec[k]) blank = 0;
                    if (blank) {
                        uart_puts("[fs  ] 数据分区是空白（首次使用），自动格式化 ...\n");
                        int f = fs_format_disk(lba, nblk);
                        if (f == 0) f = fs_mount_disk(lba, nblk);
                        if (f == 0) {
                            uart_puts("[fs  ] MOUNTED-DISK lba=");
                            uart_putdec(lba); uart_puts(" blocks="); uart_putdec(fs_blocks());
                            uart_puts(" (formatted)\n");
                            fs_ready = 1;
                        }
                    }
                    if (!fs_ready) {
                        uart_puts("[fs  ] 磁盘分区存在但无法挂载(r=");
                        uart_putdec((u32)(-r)); uart_puts(")，改用内存盘\n");
                    }
                }
                break;
            }
        }
        /* 71.0-gpt：GPT 分区盘的数据分区自动挂载。
         * 仅在 MBR 未给出 0x99 分区时生效；无 GPT 签名的盘全程静默，
         * 既有 MBR 盘与无盘启动日志逐字不变。类型优先 LoongOS，兼容 Linux 8300。 */
        if (!fs_ready && gpt_probe() == GPT_OK) {
            int gi = gpt_find_type(GPT_TYPE_LOONGOS);
            if (gi < 0) gi = gpt_find_type(GPT_TYPE_LINUX);
            if (gi >= 0) {
                struct gpt_part gp;
                if (gpt_part(gi, &gp) == 0) {
                    u32 lba = (u32)gp.first_lba;
                    u32 nblk = (u32)((gpt_part_sectors(&gp) * GPT_SECTOR) / 4096u);
                    if (nblk > 32768u) nblk = 32768u;
                    if (nblk > 0) {
                        int r = fs_mount_disk(lba, nblk);
                        if (r == 0) {
                            uart_puts("[fs  ] 已挂载 GPT 数据分区（持久存储） 起始LBA=");
                            uart_putdec(lba); uart_puts(" 块数="); uart_putdec(fs_blocks());
                            uart_puts("\n[fs  ] MOUNTED-DISK lba=");
                            uart_putdec(lba); uart_puts(" blocks="); uart_putdec(fs_blocks());
                            uart_puts("\n");
                            fs_ready = 1;
                        } else {
                            static u8 zsec[512];
                            int blank = (vb_read(lba, zsec, 1) == 0);
                            for (int k = 0; k < 512 && blank; k++) if (zsec[k]) blank = 0;
                            if (blank) {
                                uart_puts("[fs  ] GPT 数据分区是空白（首次使用），自动格式化 ...\n");
                                int f = fs_format_disk(lba, nblk);
                                if (f == 0) f = fs_mount_disk(lba, nblk);
                                if (f == 0) {
                                    uart_puts("[fs  ] MOUNTED-DISK lba=");
                                    uart_putdec(lba); uart_puts(" blocks=");
                                    uart_putdec(fs_blocks()); uart_puts(" (formatted)\n");
                                    fs_ready = 1;
                                }
                            }
                            if (!fs_ready) {
                                uart_puts("[fs  ] GPT 数据分区无法挂载(r=");
                                uart_putdec((u32)(-r)); uart_puts(")，改用内存盘\n");
                            }
                        }
                    }
                }
            }
        }
    }
    if (!fs_ready) {
        fs_init();
        fs_install_assets();
        uart_puts("[fs  ] 内存盘 1MB 格式化完成，/ /etc /bin /home + 演示文件已建\n");
    }
    /* fs 自检：root inode 与关键路径（宿主机同款断言，隔离内核 vs fs 逻辑） */
    uart_puts("[fs  ] root type="); uart_putdec((u32)fs_filetype(FS_ROOT));
    uart_puts(" size="); uart_putdec((u32)fs_filesize(FS_ROOT));
    uart_puts("  lookup(/home)="); uart_puthex((u64)(u32)fs_lookup("/home"));
    uart_puts(" lookup(/etc/hostname)="); uart_puthex((u64)(u32)fs_lookup("/etc/hostname"));
    uart_puts("\n");

    /* 第五十六轮：VFS 挂载 /proc /dev，静默（不进启动日志基线） */
    vfs_init();
    procfs_set_source(&g_pfsrc);
    vfs_mount("/proc", &g_procfs_ops, 0);
    vfs_mount("/dev",  &g_devfs_ops,  0);

    /* 阶段9③：virtio-rng 真熵源（失败只是没熵，不影响启动，打印一行即可） */
    rng_init();

    /* 阶段5：身份三件套（passwd/shadow/demo 家目录），开机即 root */
    fs_setuid(0);
    auth_init();
    uart_puts("[auth] /etc/passwd + /etc/shadow（SHA-256 迭代哈希 x50000）+ /home/demo 已建\n");
    uart_puts("[auth] 用户: root(0) / demo(1000)；默认口令见文档（教学演示），whoami 看身份，su 切换\n");

    /* 阶段5②：把内嵌的用户程序 ELF 写进内存盘 /bin（开机即有，run 直接跑） */
    seed_userprogs();
    uart_puts("[user] /bin/hello /bin/bad /bin/hang /bin/cat /bin/args 已装进内存盘（内嵌 ELF，run <路径> 可跑）\n");
    g_boot_stage = 1;

    /* 任务表：task0=本内核（shell 所在，帧在第一次抢占时自然生成）；task1=造帧进入 worker */
    tasks[0].stack_top = (u64)_stack_top;
    tasks[0].name = "kernel/shell";
    tasks[1].stack_top = (u64)&t1_stack[sizeof(t1_stack)];   /* ⚠️ 不赋值 task_create 会拿 0-800 当帧地址 */
    task_create(1, task1_main, "worker");
    g_boot_stage = 2;

    /* 阶段6①：先探测 virtio-mmio 输入（NAS/KVM 的 GICv3 + PCI MMIO 会触发 NISV，
       把 USB 初始化整段跳过；virtio-mmio 是 SysBus，走另一条路径）。 */
    virtio_input_init();
    if (!virtio_input_present()) usb_kbd_init();   /* 没有 virtio 输入才碰 xHCI */

    u64 freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    timer_init(10);                        /* 10Hz = 100ms 一拍 */
    uart_puts("[time] Generic Timer freq="); uart_puthex(freq);
    uart_puts("Hz，10Hz 抢占式轮转\n");
    g_boot_stage = 3;
    g_boot_stage = 4;

    uart_puts("[shell] help=命令清单；试试 ls /  cat /home/readme.txt  whoami  su demo\n> ");
#ifdef BENCH_AT_BOOT
    cmd_bench(0);                 /* 测量构建：开机自动跑一遍基准，不依赖键盘输入 */
#endif
    /* 恢复上次保存的鼠标校准偏移（/etc/mousecal，装盘后重启仍生效） */
    mouse_cal_load();

    /* 阶段10：开机自动联网（多网卡 + 多型号 + 自动选链路 up 的卡走 DHCP）。
       在进桌面之前跑：桌面起来后 net_poll 已在桌面主循环里持续收包，DHCP 应答/ARP
       都能被及时处理；这里先把「选卡 + 配 IP」做完，桌面一启动就是已联网状态。
       只有链路 up 的卡才尝试 DHCP，避免无 DHCP 服务器时白等满超时。 */
    g_boot_stage = 5;
    uart_puts("[net ] 开机自动联网：扫描多网卡…\n");
    net_init_driver();
    nic_list_print();
    if (nic_active_present() && nic_active_link()) {
        uart_puts("[net ] 链路 up，走 DHCP…\n");
        net_dhcp();
    } else if (nic_active_present()) {
        uart_puts("[net ] 活动网卡链路 down，未走 DHCP（net dhcp 可手动重试）\n");
    }

    /* 开机默认桌面：默认进 macOS 风格桌面；fw_cfg opt/loongos.boot=classic
       时进原自研桌面(P系列，供回归判据使用)。先把帧缓冲参数交给绘图层；
       串口 shell 仍是调试/回归通道 —— 桌面期间串口有输入就自动让位，
       键盘退出 Ctrl+Shift+F1。 */
    (void)fwc_payload_setup();   /* 安装盘：把 esp.img 载荷读进内存，桌面「安装系统」据此出现 */

    /* ---- 显示后端：virtio-gpu 优先，ramfb 兜底 ----------------------------------
       为什么优先 virtio-gpu：ramfb 只会「让 guest 往一段内存里画」，宿主完全不知道
       guest 把光标画在哪；VNC 客户端于是自己再画一个本地光标 —— 屏幕上两个箭头，
       客户端一缩放/留黑边就错开。virtio-gpu 的 cursor queue 正是成熟系统
       （Linux/Windows on QEMU、VMware、VirtualBox、SPICE）共用的那条反馈通道：
       guest 把光标位置+形状交给宿主，宿主据此让本地光标与 guest 重合。
       没有 virtio-gpu 时静默回退 ramfb，行为与旧版完全一致。 */
    if (vgpu_init((int)g_res_w, (int)g_res_h) == 0) {
        fb_mem    = (volatile u32 *)(unsigned long)vgpu_fb();
        fb_w      = (u32)vgpu_width();
        fb_h      = (u32)vgpu_height();
        fb_stride = (u32)vgpu_stride();
        gfx_set_submit(vgpu_flush_rect);   /* 每次重绘后 TRANSFER + FLUSH 给宿主 */
        uart_puts("[gpu ] virtio-gpu ");
        uart_putdec(g_res_w); uart_puts("x"); uart_putdec(g_res_h);
        uart_puts("：显示 + 光标通报通道就绪\n");
    }
    /* 只在真有帧缓冲时打印：-nographic 回归环境没有 ramfb，打一行 w=0 h=0 的
       空值是纯噪声，会让 golden_behavior 基线每轮多一条无意义差异。 */
    if (fb_mem && fb_w > 0 && fb_h > 0) {
        uart_puts("[fb  ] base="); uart_puthex((u64)fb_mem);
        uart_puts(" w="); uart_putdec((u32)fb_w);
        uart_puts(" h="); uart_putdec((u32)fb_h);
        uart_puts(" stride="); uart_putdec((u32)fb_stride); uart_puts("\n");
        gfx_init((void *)fb_mem, (int)fb_w, (int)fb_h, (int)fb_stride);
    }
    g_boot_stage = 6;
    g_boot_complete = 1;
    g_boot_stage = 7;
    if (fwc_boot_classic()) {
        run_desktop_switch(0);
    } else {
        run_mac_desktop();
    }
    uart_puts("> ");
    shell_loop();
}

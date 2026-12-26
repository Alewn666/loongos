#include "loongos.h"
/* LoongOS —— virtio-input（virtio-mmio，VIRTIO 1.0）指针/键盘驱动
 *
 * 为什么加它（2026-11-22 真机反馈）：
 *   之前桌面只走 xHCI + USB HID。QEMU 回归里挂了 usb-tablet，所以鼠标测试永远绿；
 *   但手机端 ARM 虚拟机把触摸/鼠标注入成 virtio-tablet / virtio-mouse（virtio-mmio），
 *   没有 xHCI 指针设备 —— 表现为「桌面能进，鼠标完全不动」。这不是测试能发现的，
 *   是测试设备组合本身没覆盖真机输入路径。
 *
 * 协议：queue0 是 eventq，驱动先投递 qsz 个 8 字节设备可写缓冲，设备把
 *   {type,code,value} 事件写进去；桌面每帧轮询 used 环，处理后再把缓冲还回 avail。
 *   EV_SYN/SYN_REPORT 作为一帧结束，统一喂给 kernel.c 的 mouse_feed_abs/rel。
 *
 * 只支持 virtio-mmio version 2。QEMU virt 的输入设备就在 0x0a000000 起的 32 个槽，
 *   每个槽 0x200；内核页表在 kernel.c mmu_init 里把该 2MB 块按 Device 映射。
 */

#define VIO_MMIO_BASE   0x0A000000UL
#define VIO_MMIO_STRIDE 0x200UL
#define VIO_MMIO_SLOTS  32
#define VIO_MAGIC       0x74726976u   /* "virt" */
#define VIO_VERSION     2
#define VIO_ID_INPUT    18

/* virtio-mmio 寄存器 */
#define VM_MAGIC        0x000
#define VM_VERSION      0x004
#define VM_DEVICE_ID    0x008
#define VM_DEV_FEAT     0x010
#define VM_DEV_FEAT_SEL 0x014
#define VM_DRV_FEAT     0x020
#define VM_DRV_FEAT_SEL 0x024
#define VM_QUEUE_SEL    0x030
#define VM_QUEUE_NUM_MAX 0x034
#define VM_QUEUE_NUM    0x038
#define VM_QUEUE_READY  0x044
#define VM_QUEUE_NOTIFY 0x050
#define VM_STATUS       0x070
/* legacy（version 1）独有 */
#define VM_GUEST_PAGE_SIZE 0x028
#define VM_QUEUE_ALIGN     0x03c
#define VM_QUEUE_PFN       0x040
#define VM_QDESC_LO     0x080
#define VM_QDESC_HI     0x084
#define VM_QDRIVER_LO   0x090
#define VM_QDRIVER_HI   0x094
#define VM_QDEVICE_LO   0x0A0
#define VM_QDEVICE_HI   0x0A4
#define VM_CONFIG       0x100

#define VST_ACK         1
#define VST_DRIVER      2
#define VST_DRIVER_OK   4
#define VST_FEATURES_OK 8

#define VDESC_WRITE     (1u << 1)

/* ---- virtio-pci modern（NAS/libvirt 常把 tablet 挂在 PCI 上） ---- */
#define PCI_ECAM_BASE   0x4010000000ULL
#define PCI_VENDOR      0x00
#define PCI_CMD         0x04
#define PCI_BAR0        0x10
#define PCI_CAP_PTR     0x34
#define PCI_CMD_MSE     (1u << 1)
#define PCI_CMD_BME     (1u << 2)
#define VIRTIO_VENDOR        0x1AF4
#define VIRTIO_INPUT_TRANS   0x1012
#define VIRTIO_INPUT_MODERN  0x1052
#define CC_DEV_FEAT_SEL     0x00
#define CC_DEV_FEAT         0x04
#define CC_DRV_FEAT_SEL     0x08
#define CC_DRV_FEAT         0x0c
#define CC_DEV_STATUS       0x14
#define CC_QUEUE_SEL        0x16
#define CC_QUEUE_SIZE       0x18
#define CC_QUEUE_ENABLE     0x1c
#define CC_QUEUE_NOTIFY_OFF 0x1e
#define CC_QUEUE_DESC       0x20
#define CC_QUEUE_DRIVER     0x28
#define CC_QUEUE_DEVICE     0x30
#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG    3
#define VIRTIO_PCI_CAP_DEVICE_CFG 4

#define VIN_QSIZE 64

/* 一页内的队列布局；事件缓冲 64*8=512B */
#define OFF_DESC   0
#define OFF_AVAIL  1024
#define OFF_USED   1280
#define OFF_EV     2048

struct vdesc { u64 addr; u32 len; u16 flags; u16 next; };
struct vused_elem { u32 id; u32 len; };
struct vavail { u16 flags, idx; u16 ring[VIN_QSIZE]; u16 used_event; };
struct vused  { u16 flags, idx; struct vused_elem ring[VIN_QSIZE]; u16 avail_event; };
struct vin_event { u16 type, code; u32 value; };

struct vin_dev {
    int ready;
    int is_abs;
    int is_rel;
    int is_kbd;
    int legacy;
    int pci;
    u64 base;
    u64 common, notify, devcfg;
    u32 notify_mul, notify_off;
    u16 qsz;
    u16 last_used;
    u16 btn;
    int shift;
    int ax, ay;
    int dx, dy, wheel;
    u32 abs_x_min, abs_x_max;
    u32 abs_y_min, abs_y_max;
    u8 *page;
    struct vdesc *desc;
    struct vavail *avail;
    struct vused *used;
    struct vin_event *ev;
};

/* 3 个设备足够覆盖 tablet + mouse + keyboard；每个 4KB 队列页 */
#define VIN_MAX 3
static struct vin_dev g_vin[VIN_MAX];
static u8 g_vin_page[VIN_MAX][8192] __attribute__((aligned(4096)));
static int g_vin_n;
static int g_vin_inited;

static inline u8  rd8(u64 a)  { u8 v;  __asm__ volatile("ldrb %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline u16 rd16(u64 a) { u16 v; __asm__ volatile("ldrh %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline u32 rd32(u64 a) { u32 v; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline u64 rd64(u64 a) { u64 v; __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline void wr8(u64 a, u8 v)   { __asm__ volatile("strb %w1, [%0]" :: "r"(a), "r"((u32)v) : "memory"); }
static inline void wr16(u64 a, u16 v) { __asm__ volatile("strh %w1, [%0]" :: "r"(a), "r"((u32)v) : "memory"); }
static inline void wr32(u64 a, u32 v) { __asm__ volatile("str %w1, [%0]" :: "r"(a), "r"(v) : "memory"); }
static inline void wr64(u64 a, u64 v) { __asm__ volatile("str %1, [%0]" :: "r"(a), "r"(v) : "memory"); }
static inline void dma_bar(void) { __asm__ volatile("dsb sy" ::: "memory"); }

/* 读 config 空间：select/subsell/size/data，返回实际读到的字节数 */
static u32 vin_cfg_read_at(u64 cfg, u8 sel, u8 sub, u8 *buf, u32 cap)
{
    wr8(cfg + 0, sel);
    wr8(cfg + 1, sub);
    dma_bar();
    u32 sz = rd8(cfg + 2);
    if (sz > cap) sz = cap;
    for (u32 i = 0; i < sz; i++)
        buf[i] = rd8(cfg + 8 + i);
    return sz;
}

static u32 vin_cfg_read(u64 base, u8 sel, u8 sub, u8 *buf, u32 cap)
{
    return vin_cfg_read_at(base + VM_CONFIG, sel, sub, buf, cap);
}

static void vin_notify(struct vin_dev *d)
{
    if (d->pci)
        wr16(d->notify + (u64)d->notify_off * (d->notify_mul ? d->notify_mul : 1), 0);
    else
        wr32(d->base + VM_QUEUE_NOTIFY, 0);
}

/* Linux keycode → ASCII（仅常用键；方向键留给桌面快捷键，暂不注入） */
static char vin_key_ascii(int code, int shift)
{
    switch (code) {
    case 1: return 27;
    case 2: return shift ? '!' : '1';
    case 3: return shift ? '@' : '2';
    case 4: return shift ? '#' : '3';
    case 5: return shift ? '$' : '4';
    case 6: return shift ? '%' : '5';
    case 7: return shift ? '^' : '6';
    case 8: return shift ? '&' : '7';
    case 9: return shift ? '*' : '8';
    case 10: return shift ? '(' : '9';
    case 11: return shift ? ')' : '0';
    case 12: return shift ? '_' : '-';
    case 13: return shift ? '+' : '=';
    case 14: return 127;
    case 15: return '\t';
    case 16: return shift ? 'Q' : 'q';
    case 17: return shift ? 'W' : 'w';
    case 18: return shift ? 'E' : 'e';
    case 19: return shift ? 'R' : 'r';
    case 20: return shift ? 'T' : 't';
    case 21: return shift ? 'Y' : 'y';
    case 22: return shift ? 'U' : 'u';
    case 23: return shift ? 'I' : 'i';
    case 24: return shift ? 'O' : 'o';
    case 25: return shift ? 'P' : 'p';
    case 26: return shift ? '{' : '[';
    case 27: return shift ? '}' : ']';
    case 28: return '\n';
    case 30: return shift ? 'A' : 'a';
    case 31: return shift ? 'S' : 's';
    case 32: return shift ? 'D' : 'd';
    case 33: return shift ? 'F' : 'f';
    case 34: return shift ? 'G' : 'g';
    case 35: return shift ? 'H' : 'h';
    case 36: return shift ? 'J' : 'j';
    case 37: return shift ? 'K' : 'k';
    case 38: return shift ? 'L' : 'l';
    case 39: return shift ? ':' : ';';
    case 40: return shift ? '"' : '\'';
    case 41: return shift ? '~' : '`';
    case 43: return shift ? '|' : '\\';
    case 44: return shift ? 'Z' : 'z';
    case 45: return shift ? 'X' : 'x';
    case 46: return shift ? 'C' : 'c';
    case 47: return shift ? 'V' : 'v';
    case 48: return shift ? 'B' : 'b';
    case 49: return shift ? 'N' : 'n';
    case 50: return shift ? 'M' : 'm';
    case 51: return shift ? '<' : ',';
    case 52: return shift ? '>' : '.';
    case 53: return shift ? '?' : '/';
    case 57: return ' ';
    default: return 0;
    }
}

static int vin_scale(u32 v, u32 lo, u32 hi)
{
    if (hi <= lo) return 0;
    if (v <= lo) return 0;
    if (v >= hi) return 32767;
    long r = (long)((long)v - (long)lo) * 32767L / (long)(hi - lo);
    return (int)r;
}

static void vin_feed_syn(struct vin_dev *d)
{
    if (d->is_abs) {
        mouse_feed_abs(d->ax, d->ay, d->btn, d->wheel);
    } else if (d->is_rel) {
        mouse_feed_rel(d->dx, d->dy, d->btn, d->wheel);
    }
    d->dx = d->dy = 0;
    d->wheel = 0;
}

static void vin_event(struct vin_dev *d, const struct vin_event *e)
{
    if (e->type == 0) {                  /* EV_SYN / SYN_REPORT */
        if (e->code == 0) vin_feed_syn(d);
        return;
    }
    if (e->type == 1) {                  /* EV_KEY */
        int bit = 0;
        if (e->code == 0x110 || e->code == 0x14a) bit = 1;  /* BTN_LEFT / BTN_TOUCH */
        else if (e->code == 0x111) bit = 2;                 /* BTN_RIGHT */
        else if (e->code == 0x112) bit = 4;                 /* BTN_MIDDLE */
        if (bit) {
            if (e->value) d->btn |= (u16)bit;
            else          d->btn &= (u16)~bit;
        } else if (d->is_kbd) {
            if (e->code == 42 || e->code == 54) {           /* LEFTSHIFT / RIGHTSHIFT */
                d->shift = e->value ? 1 : 0;
            } else if (e->value == 1 || e->value == 2) {
                char c = vin_key_ascii((int)e->code, d->shift);
                if (c) kbd_feed(c);
            }
        }
        return;
    }
    if (e->type == 2) {                  /* EV_REL */
        if (e->code == 0) d->dx += (int)e->value;
        else if (e->code == 1) d->dy += (int)e->value;
        else if (e->code == 8) d->wheel += (int)e->value;
        return;
    }
    if (e->type == 3) {                  /* EV_ABS */
        if (e->code == 0) d->ax = vin_scale(e->value, d->abs_x_min, d->abs_x_max);
        else if (e->code == 1) d->ay = vin_scale(e->value, d->abs_y_min, d->abs_y_max);
    }
}

static void vin_poll_dev(struct vin_dev *d)
{
    if (!d->used) return;
    int again = 0;
    while (d->last_used != d->used->idx) {
        u16 slot = d->last_used % d->qsz;
        u16 id = d->used->ring[slot].id;
        if (id < d->qsz) {
            vin_event(d, &d->ev[id]);
            d->avail->ring[d->avail->idx % d->qsz] = id;
            dma_bar();
            d->avail->idx++;
            again = 1;
        }
        d->last_used++;
    }
    if (again)
        vin_notify(d);
}

void virtio_input_poll(void)
{
    for (int i = 0; i < g_vin_n; i++)
        if (g_vin[i].ready) vin_poll_dev(&g_vin[i]);
}

static int vin_init_one(u64 base)
{
    u32 magic = rd32(base + VM_MAGIC);
    u32 ver   = rd32(base + VM_VERSION);
    u32 id    = rd32(base + VM_DEVICE_ID);
    if (magic != VIO_MAGIC) return -1;
    if (ver != 1 && ver != VIO_VERSION) return -1;
    if (id != VIO_ID_INPUT) return -1;
    if (g_vin_n >= VIN_MAX) return -1;

    struct vin_dev *d = &g_vin[g_vin_n];
    for (int i = 0; i < (int)sizeof(*d); i++) ((u8 *)d)[i] = 0;
    d->base = base;
    d->page = g_vin_page[g_vin_n];
    d->qsz = VIN_QSIZE;
    d->last_used = 0;
    d->abs_x_min = 0; d->abs_x_max = 32767;
    d->abs_y_min = 0; d->abs_y_max = 32767;
    d->desc  = (struct vdesc *)(d->page + OFF_DESC);
    d->avail = (struct vavail *)(d->page + OFF_AVAIL);
    d->used  = (struct vused *)(d->page + ((ver == 1) ? 4096 : OFF_USED));
    d->ev    = (struct vin_event *)(d->page + OFF_EV);

    /* 设备名 + 能力位图（EV_ABS / EV_REL / EV_KEY） */
    u8 name[128]; u32 nsz = vin_cfg_read(base, 1, 0, name, sizeof(name));
    if (nsz == sizeof(name)) nsz = sizeof(name) - 1;
    name[nsz] = 0;
    u8 bits[128];
    u32 abs_sz = vin_cfg_read(base, 0x11, 3, bits, sizeof(bits));
    if (abs_sz >= 1 && (bits[0] & 0x03) == 0x03) d->is_abs = 1;
    u32 rel_sz = vin_cfg_read(base, 0x11, 2, bits, sizeof(bits));
    if (!d->is_abs && rel_sz >= 1 && (bits[0] & 0x03) == 0x03) d->is_rel = 1;
    u32 key_sz = vin_cfg_read(base, 0x11, 1, bits, sizeof(bits));
    if (key_sz >= 4 && (bits[3] & 0x40)) d->is_kbd = 1;    /* KEY_A = 30 */

    if (d->is_abs) {
        struct { u32 min, max, fuzz, flat, res; } ai;
        u32 sz = vin_cfg_read(base, 0x12, 0, (u8 *)&ai, sizeof(ai));
        if (sz >= 8 && ai.max > ai.min) { d->abs_x_min = ai.min; d->abs_x_max = ai.max; }
        sz = vin_cfg_read(base, 0x12, 1, (u8 *)&ai, sizeof(ai));
        if (sz >= 8 && ai.max > ai.min) { d->abs_y_min = ai.min; d->abs_y_max = ai.max; }
    }

    /* 状态机：version 1（legacy）没有 FEATURES_OK；version 2 走 modern 协商 */
    d->legacy = (ver == 1);
    wr32(base + VM_STATUS, 0);
    for (int spin = 0; spin < 1000000 && (rd32(base + VM_STATUS) & 0xff) != 0; spin++) { }
    wr32(base + VM_STATUS, VST_ACK);
    wr32(base + VM_STATUS, VST_ACK | VST_DRIVER);

    wr32(base + VM_QUEUE_SEL, 0);
    u32 qmax = rd32(base + VM_QUEUE_NUM_MAX);
    if (!qmax) { kputs("[vin ] 队列不可用\n"); return -3; }
    u16 qsz = VIN_QSIZE;
    if (qmax < VIN_QSIZE) qsz = (u16)qmax;
    d->qsz = qsz;
    wr32(base + VM_QUEUE_NUM, qsz);

    if (d->legacy) {
        wr32(base + VM_GUEST_PAGE_SIZE, 4096);
        wr32(base + VM_QUEUE_ALIGN, 4096);
    }
    for (u16 i = 0; i < qsz; i++) {
        d->desc[i].addr = (u64)&d->ev[i];
        d->desc[i].len = 8;
        d->desc[i].flags = VDESC_WRITE;
        d->desc[i].next = 0;
        d->avail->ring[i] = i;
    }
    dma_bar();
    d->avail->flags = 0;
    d->avail->idx = qsz;
    d->used->flags = 0;
    d->used->idx = 0;

    if (d->legacy) {
        /* 单页三环：desc 0，avail 1024，used 1160（qsz=64），PFN 指向该页 */
        wr32(base + VM_QUEUE_PFN, (u32)(((u64)d->page) >> 12));
        wr32(base + VM_QUEUE_NOTIFY, 0);
        wr32(base + VM_STATUS, VST_ACK | VST_DRIVER | VST_DRIVER_OK);
    } else {
        u32 hi = 0;
        wr32(base + VM_DEV_FEAT_SEL, 1); hi = rd32(base + VM_DEV_FEAT);
        wr32(base + VM_DRV_FEAT_SEL, 0); wr32(base + VM_DRV_FEAT, 0);
        wr32(base + VM_DRV_FEAT_SEL, 1); wr32(base + VM_DRV_FEAT, hi & 1u);
        wr32(base + VM_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK);
        if (!((rd32(base + VM_STATUS) & 0xff) & VST_FEATURES_OK)) {
            kputs("[vin ] FEATURES_OK 被拒\n");
            return -2;
        }
        wr64(base + VM_QDESC_LO,   (u64)d->desc);
        wr64(base + VM_QDESC_HI,   0);
        wr64(base + VM_QDRIVER_LO, (u64)d->avail);
        wr64(base + VM_QDRIVER_HI, 0);
        wr64(base + VM_QDEVICE_LO, (u64)d->used);
        wr64(base + VM_QDEVICE_HI, 0);
        dma_bar();
        wr32(base + VM_QUEUE_READY, 1);
        wr32(base + VM_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK | VST_DRIVER_OK);
        /* 现代队列必须首次 kick，否则设备不会处理已放入 avail 的 buffer。
           vin_poll_dev() 只在收到 used 后才 notify，无法替代这一次。 */
        vin_notify(d);
    }
    if ((rd32(base + VM_STATUS) & 0xff) & 0x80) { kputs("[vin ] 设备 FAILED\n"); return -4; }

    d->ready = 1;
    g_vin_n++;
    kputs("[vin ] 设备 "); kputs(name[0] ? (const char *)name : "(unnamed)");
    if (d->legacy) kputs(" legacy");
    kputs(d->is_abs ? " 平板/触摸" : (d->is_rel ? " 相对鼠标" : " 键盘"));
    if (d->is_kbd && (d->is_abs || d->is_rel)) kputs(" +键盘");
    kputs(" qsz="); kputdec(qsz);
    if (d->is_abs) {
        kputs(" abs="); kputdec(d->abs_x_max); kputs("x"); kputdec(d->abs_y_max);
    }
    kputs("\n");
    return 0;
}


/* ===================== PCI modern（0x1052 / 0x1012） ===================== */
static volatile u32 *vin_ecam(int bus, int dev, int fn, int reg)
{
    return (volatile u32 *)(PCI_ECAM_BASE + ((u64)bus << 20) + ((u64)dev << 15)
                            + ((u64)fn << 12) + (reg & 0xffc));
}
static u32 vin_pci_rd(int b, int d, int f, int r) { return *vin_ecam(b, d, f, r); }
static void vin_pci_wr(int b, int d, int f, int r, u32 v) { *vin_ecam(b, d, f, r) = v; dma_bar(); }

static u64 vin_pci_bar(int b, int d, int f, int idx)
{
    if (idx < 0 || idx > 5) return 0;
    u32 lo = vin_pci_rd(b, d, f, PCI_BAR0 + idx * 4);
    if ((lo & 0x6u) == 0x4u && idx < 5) {
        u32 hi = vin_pci_rd(b, d, f, PCI_BAR0 + (idx + 1) * 4);
        return ((u64)hi << 32) | (u64)(lo & 0xfffffff0u);
    }
    return (u64)(lo & 0xfffffff0u);
}

/* DFS 扫 PCI 总线，找第 nth 个 1af4:1052 / 1af4:1012（virtio-input）。
   支持多设备：nth=0/1/2...，NAS 上 tablet/mouse/keyboard 全在同一个 xHCI
   后面，只初始化第一台会漏掉鼠标/键盘。 */
static int vin_pci_find_nth(int nth, int *ob, int *od, int *of)
{
    int buses[64], visited[256];
    for (int i = 0; i < 256; i++) visited[i] = 0;
    int head = 0, tail = 1, seen = 0;
    buses[0] = 0; visited[0] = 1;
    while (head < tail) {
        int b = buses[head++];
        for (int d = 0; d < 32; d++) {
            for (int f = 0; f < 8; f++) {
                u32 v = vin_pci_rd(b, d, f, PCI_VENDOR);
                if ((v & 0xffff) != VIRTIO_VENDOR) continue;
                u32 did = (v >> 16) & 0xffff;
                if (did == VIRTIO_INPUT_MODERN || did == VIRTIO_INPUT_TRANS) {
                    if (seen++ == nth) { *ob = b; *od = d; *of = f; return 0; }
                }
            }
        }
        for (int d = 0; d < 32; d++) {
            for (int f = 0; f < 8; f++) {
                u32 v = vin_pci_rd(b, d, f, PCI_VENDOR);
                if ((v & 0xffff) == 0xffff) continue;
                if ((vin_pci_rd(b, d, f, 0x08) >> 24) != 0x06) continue;
                u32 sec = (vin_pci_rd(b, d, f, 0x18) >> 8) & 0xff;
                if (!sec || sec >= 0x100) continue;
                if (!visited[sec] && tail < 64) { visited[sec] = 1; buses[tail++] = (int)sec; }
            }
        }
    }
    return -1;
}

static int vin_init_pci(int bus, int dev, int fn)
{
    if (g_vin_n >= VIN_MAX) return -1;
    struct vin_dev *d = &g_vin[g_vin_n];
    for (int i = 0; i < (int)sizeof(*d); i++) ((u8 *)d)[i] = 0;
    d->pci = 1;
    d->page = g_vin_page[g_vin_n];
    d->desc  = (struct vdesc *)(d->page + OFF_DESC);
    d->avail = (struct vavail *)(d->page + OFF_AVAIL);
    d->used  = (struct vused *)(d->page + OFF_USED);
    d->ev    = (struct vin_event *)(d->page + OFF_EV);
    d->qsz   = VIN_QSIZE;
    d->abs_x_min = d->abs_y_min = 0;
    d->abs_x_max = d->abs_y_max = 32767;

    /* 打开 Memory + BusMaster；BAR 由 pci_enum 负责分配 */
    u32 cmd = vin_pci_rd(bus, dev, fn, PCI_CMD);
    vin_pci_wr(bus, dev, fn, PCI_CMD, cmd | PCI_CMD_MSE | PCI_CMD_BME);
    if (!((vin_pci_rd(bus, dev, fn, 0x04) >> 16) & (1u << 4))) {
        kputs("[vin ] PCI 设备没有能力链\n"); return -2;
    }
    u64 bars[7] = {0,0,0,0,0,0,0};
    for (int i = 0; i < 6; i++) {
        bars[i] = vin_pci_bar(bus, dev, fn, i);
        if ((vin_pci_rd(bus, dev, fn, PCI_BAR0 + i * 4) & 0x6u) == 0x4u) {
            /* 64 位 BAR：高 32 位在上一个槽里。必须拆成两步写：
               原写法 bars[++i] = ... i * 4 在同一表达式里既改 i 又读 i，
               属未定义行为（换优化档/编译器可能读到错误的 BAR）。 */
            if (i < 5) { i++; bars[i] = vin_pci_rd(bus, dev, fn, PCI_BAR0 + i * 4); }
            else break;                       /* BAR5 没有高半槽，不能写 bars[6] */
        }
    }
    u64 common = 0, notify = 0, isr = 0, devcfg = 0;
    u32 notify_mul = 0;
    u32 cap = vin_pci_rd(bus, dev, fn, PCI_CAP_PTR) & 0xff;
    for (int guard = 0; guard < 48 && cap; guard++) {
        u32 d0 = vin_pci_rd(bus, dev, fn, (int)(cap & 0xfc));
        u8 id = (u8)(d0 & 0xff);
        u32 nxt = (d0 >> 8) & 0xff;
        u32 ctype = (d0 >> 24) & 0xff;
        u32 d1 = vin_pci_rd(bus, dev, fn, (int)((cap + 4) & 0xfc));
        u32 baridx = d1 & 0xff;
        u64 off = vin_pci_rd(bus, dev, fn, (int)((cap + 8) & 0xfc));
        if (id == 0x09 && baridx < 6 && bars[baridx]) {
            u64 addr = bars[baridx] + off;
            if (ctype == VIRTIO_PCI_CAP_COMMON_CFG) common = addr;
            else if (ctype == VIRTIO_PCI_CAP_NOTIFY_CFG) {
                notify = addr;
                notify_mul = vin_pci_rd(bus, dev, fn, (int)((cap + 16) & 0xfc));
            } else if (ctype == VIRTIO_PCI_CAP_ISR_CFG) isr = addr;
            else if (ctype == VIRTIO_PCI_CAP_DEVICE_CFG) devcfg = addr;
        }
        cap = nxt;
    }
    if (!common || !notify || !devcfg) { kputs("[vin ] PCI 缺配置区\n"); return -3; }
    d->common = common; d->notify = notify; d->devcfg = devcfg;
    d->notify_mul = notify_mul;
    (void)isr;

    u8 name[128]; u32 nsz = vin_cfg_read_at(devcfg, 1, 0, name, sizeof(name));
    if (nsz == sizeof(name)) nsz = sizeof(name) - 1;
    name[nsz] = 0;
    u8 bits[128];
    u32 abs_sz = vin_cfg_read_at(devcfg, 0x11, 3, bits, sizeof(bits));
    if (abs_sz >= 1 && (bits[0] & 0x03) == 0x03) d->is_abs = 1;
    u32 rel_sz = vin_cfg_read_at(devcfg, 0x11, 2, bits, sizeof(bits));
    if (!d->is_abs && rel_sz >= 1 && (bits[0] & 0x03) == 0x03) d->is_rel = 1;
    u32 key_sz = vin_cfg_read_at(devcfg, 0x11, 1, bits, sizeof(bits));
    if (key_sz >= 4 && (bits[3] & 0x40)) d->is_kbd = 1;
    if (d->is_abs) {
        struct { u32 min, max, fuzz, flat, res; } ai;
        u32 sz = vin_cfg_read_at(devcfg, 0x12, 0, (u8 *)&ai, sizeof(ai));
        if (sz >= 8 && ai.max > ai.min) { d->abs_x_min = ai.min; d->abs_x_max = ai.max; }
        sz = vin_cfg_read_at(devcfg, 0x12, 1, (u8 *)&ai, sizeof(ai));
        if (sz >= 8 && ai.max > ai.min) { d->abs_y_min = ai.min; d->abs_y_max = ai.max; }
    }

    wr8(common + CC_DEV_STATUS, 0);
    for (int spin = 0; spin < 1000000 && rd8(common + CC_DEV_STATUS) != 0; spin++) { }
    wr8(common + CC_DEV_STATUS, VST_ACK);
    wr8(common + CC_DEV_STATUS, VST_ACK | VST_DRIVER);
    wr32(common + CC_DRV_FEAT_SEL, 0); wr32(common + CC_DRV_FEAT, 0);
    wr32(common + CC_DRV_FEAT_SEL, 1); wr32(common + CC_DRV_FEAT, 1);   /* VERSION_1 */
    wr8(common + CC_DEV_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK);
    if (!(rd8(common + CC_DEV_STATUS) & VST_FEATURES_OK)) { kputs("[vin ] PCI FEATURES_OK 被拒\n"); return -4; }

    wr16(common + CC_QUEUE_SEL, 0);
    u16 qmax = rd16(common + CC_QUEUE_SIZE);
    if (!qmax) { kputs("[vin ] PCI 队列不可用\n"); return -5; }
    u16 qsz = VIN_QSIZE; if (qmax < qsz) qsz = qmax;
    d->qsz = qsz;
    wr16(common + CC_QUEUE_SIZE, qsz);
    for (u16 i = 0; i < qsz; i++) {
        d->desc[i].addr = (u64)&d->ev[i];
        d->desc[i].len = 8;
        d->desc[i].flags = VDESC_WRITE;
        d->desc[i].next = 0;
        d->avail->ring[i] = i;
    }
    dma_bar();
    d->avail->idx = qsz;
    d->avail->flags = 0;
    d->used->idx = 0;
    d->used->flags = 0;
    wr64(common + CC_QUEUE_DESC, (u64)d->desc);
    wr64(common + CC_QUEUE_DRIVER, (u64)d->avail);
    wr64(common + CC_QUEUE_DEVICE, (u64)d->used);
    wr16(common + CC_QUEUE_ENABLE, 1);
    d->notify_off = rd16(common + CC_QUEUE_NOTIFY_OFF);
    wr8(common + CC_DEV_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK | VST_DRIVER_OK);
    if (rd8(common + CC_DEV_STATUS) & 0x80) { kputs("[vin ] PCI 设备 FAILED\n"); return -6; }
    /* 现代队列首次 kick，和 MMIO modern 同理。 */
    vin_notify(d);

    d->ready = 1;
    g_vin_n++;
    kputs("[vin ] PCI 设备 "); kputs(name[0] ? (const char *)name : "(unnamed)");
    kputs(d->is_abs ? " 平板/触摸" : (d->is_rel ? " 相对鼠标" : " 键盘"));
    if (d->is_kbd && (d->is_abs || d->is_rel)) kputs(" +键盘");
    kputs(" qsz="); kputdec(qsz);
    if (d->is_abs) { kputs(" abs="); kputdec(d->abs_x_max); kputs("x"); kputdec(d->abs_y_max); }
    kputs("\n");
    return 0;
}

int virtio_input_present(void) { return g_vin_n > 0; }

int virtio_input_init(void)
{
    if (g_vin_inited) return g_vin_n ? 0 : -1;
    g_vin_inited = 1;
    g_vin_n = 0;
    pci_enum();
    /* PCI 输入设备（NAS/libvirt 常见）：逐个初始化，不能只取第一台 */
    for (int nth = 0; nth < VIN_MAX; nth++) {
        int b = -1, d = -1, f = -1;
        if (vin_pci_find_nth(nth, &b, &d, &f) != 0) break;
        if (vin_init_pci(b, d, f) != 0) break;
    }
    for (int i = 0; i < VIO_MMIO_SLOTS; i++) {
        u64 base = VIO_MMIO_BASE + (u64)i * VIO_MMIO_STRIDE;
        if (rd32(base + VM_MAGIC) != VIO_MAGIC) continue;
        u32 id = rd32(base + VM_DEVICE_ID);
        if (id != VIO_ID_INPUT) continue;
        if (vin_init_one(base) == 0) { }
    }
    kputs("[vin ] virtio-mmio 输入设备="); kputdec((u32)g_vin_n); kputs("\n");
    return g_vin_n ? 0 : -1;
}

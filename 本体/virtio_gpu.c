#include "loongos.h"
#include "gfx_draw.h"   /* gfx_cursor_rows：宿主光标与桌面用同一份位图 */
#include "mm.h"        /* kzalloc：framebuffer 走堆，不占内核 BSS 预算 */

/* LoongOS · virtio-gpu（2D scanout + 硬件光标通道）
 *
 * ============================================================================
 * 为什么必须有这个驱动（2026-11-22）
 * ============================================================================
 * 现象：VNC 客户端里出现两个箭头 —— 一个在访达窗口里（guest 画的），
 *       一个在鼠标实际位置（客户端自己画的）；客户端一缩放/留黑边就错开几百像素。
 *
 * 根因不在坐标换算，在**缺一条反馈通道**：
 *   ramfb 只是"让 guest 往一段内存里画"，宿主完全不知道 guest 把光标画在哪。
 *   VNC 是瘦客户端，画面来自 framebuffer，但**本地光标位置只能靠客户端的
 *   PointerEvent 推**；服务端不告诉它"guest 光标在哪"，它就只能自己画一个。
 *   两个光标各自为政，必然分离。
 *
 * 成熟系统都走同一条路 —— guest 通过专用通道把【光标位置 + 形状】交给宿主，
 * 宿主显示层据此让本地光标与 guest 一致，或干脆让本地光标隐形：
 *
 *   Linux / Windows on QEMU  → virtio-gpu 的 cursor queue  ← 本文件实现的正是它
 *   VMware                   → Guest Additions 经 backdoor 发 MKSCTL 光标消息
 *   VirtualBox               → VBoxGuest 经 VMMDev 发 MousePointerUpdate
 *   SPICE                    → spice-vdagent 经 virtio-serial 发 VD_AGENT_MOUSE_STATE
 *
 *   没有任何一个成熟系统让用户去点靶心做校准。校准是 1990 年代电阻屏
 *   （没有反馈通道、只能靠四点拟合反推）的权宜之计，不该出现在这里。
 *
 * QEMU 侧接收路径（hw/display/virtio-gpu.c: update_cursor）：
 *   cursorq 收到 UPDATE_CURSOR → dpy_cursor_define(形状) + dpy_mouse_set(x,y,1)
 *   cursorq 收到 MOVE_CURSOR   → dpy_mouse_set(x,y, resource_id?1:0)
 *   dpy_mouse_set() 再落到 VNC 后端的 vnc_dpy_mouse_set()，它会发
 *   QEMU_POINTER_UPDATE 扩展消息（255/1）给客户端；客户端据此把本地光标
 *   钉到 (x,y)，或按 dpy_cursor_define 给的位图替换形状。
 *
 * ⚠️ MOVE_CURSOR 也必须带 resource_id：QEMU 用它算 visible
 *    （`dpy_mouse_set(..., cursor->resource_id ? 1 : 0)`），
 *    resource_id=0 等于"隐藏光标"，画面上的箭头会消失。
 *
 * ============================================================================
 * 实现范围
 * ============================================================================
 * 只做 2D：RESOURCE_CREATE_2D + ATTACH_BACKING + SET_SCANOUT。
 * 像素仍由 gfx.c 直接写进这块内存，一次重绘后 TRANSFER_TO_HOST_2D + RESOURCE_FLUSH。
 * 不做 3D/virgl —— 桌面不需要。
 *
 * 后端选择：kernel.c 先试 vgpu_init()，成功就用它的 framebuffer；
 * 失败（没挂 -device virtio-gpu-pci）静默回退 ramfb，行为与旧版完全一致。
 */

typedef unsigned long  u64;
typedef unsigned int   u32;
typedef unsigned short u16;
typedef unsigned char  u8;

/* ---------------- PCI ---------------- */
#define PCI_ECAM_BASE   0x4010000000ULL
#define PCI_MMIO_WINDOW 0x10000000UL
#define PCI_VENDOR      0x00
#define PCI_BAR0        0x10
#define PCI_CAP_PTR     0x34
#define PCI_CMD         0x04
#define PCI_CMD_MSE     (1u << 1)
#define PCI_CMD_BME     (1u << 2)

#define VIRTIO_VENDOR      0x1AF4
#define VIRTIO_GPU_TRANS   0x1010      /* transitional / legacy */
#define VIRTIO_GPU_MODERN  0x1050      /* modern only（QEMU virtio-gpu-pci 默认） */

/* virtio_pci_cap.cfg_type */
#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG    3
#define VIRTIO_PCI_CAP_DEVICE_CFG 4

/* common cfg（VIRTIO 1.0 §4.1.4.3） */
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

#define VST_ACK         1
#define VST_DRIVER      2
#define VST_DRIVER_OK   4
#define VST_FEATURES_OK 8
#define VST_FAILED      0x80
/* VIRTIO 1.0 的版本位是 **bit 32**（16 位特性页的第 0 位，位于高 32 位字里）。
   这里定义成「掩码」而不是「位序号」—— 曾写成 32ull 当掩码用，等价于查 bit5，
   而 virtio-gpu 的 bit5 是保留位恒为 0，于是特性协商永远「失败」并静默退出。 */
#define VIRTIO_F_VERSION_1 (1ull << 32)

/* ---------------- virtio-gpu 命令（linux/virtio_gpu.h） ---------------- */
#define VG_CMD_GET_DISPLAY_INFO       0x0100
#define VG_CMD_RESOURCE_CREATE_2D     0x0101
#define VG_CMD_SET_SCANOUT            0x0103
#define VG_CMD_RESOURCE_FLUSH         0x0104
#define VG_CMD_TRANSFER_TO_HOST_2D    0x0105
#define VG_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VG_CMD_UPDATE_CURSOR          0x0300
#define VG_CMD_MOVE_CURSOR            0x0301
#define VG_RESP_OK_NODATA             0x1100
#define VG_RESP_OK_DISPLAY_INFO       0x1101

#define VG_FORMAT_B8G8R8A8_UNORM 1
#define VG_FORMAT_B8G8R8X8_UNORM 2     /* 桌面像素高字节是 0，必须用忽略 alpha 的格式 */

#define VG_RES_SCANOUT 1
#define VG_RES_CURSOR  2

struct vg_hdr {                        /* 24 B */
    u32 type;
    u32 flags;
    u64 fence_id;
    u32 ctx_id;
    u8  ring_idx;
    u8  pad[3];
};
struct vg_rect { u32 x, y, w, h; };
struct vg_create2d {                   /* 40 B */
    struct vg_hdr h;
    u32 resource_id;
    u32 format;
    u32 width;
    u32 height;
};
struct vg_mem_entry {                  /* 16 B */
    u64 addr;
    u32 length;
    u32 padding;
};
struct vg_attach {                     /* 32 B */
    struct vg_hdr h;
    u32 resource_id;
    u32 nr_entries;
};
struct vg_set_scanout {                /* 48 B */
    struct vg_hdr h;
    struct vg_rect r;
    u32 scanout_id;
    u32 resource_id;
};
struct vg_transfer {                   /* 56 B */
    struct vg_hdr h;
    struct vg_rect r;
    u64 offset;
    u32 resource_id;
    u32 padding;
};
struct vg_flush {                      /* 48 B */
    struct vg_hdr h;
    struct vg_rect r;
    u32 resource_id;
    u32 padding;
};
struct vg_cursor_pos { u32 scanout_id, x, y, padding; };
struct vg_update_cursor {              /* 56 B：update 与 move 共用同一布局 */
    struct vg_hdr h;
    struct vg_cursor_pos pos;
    u32 resource_id;
    u32 hot_x;
    u32 hot_y;
    u32 padding;
};

/* virtqueue 元素 */
#define VDESC_NEXT  (1u << 0)
#define VDESC_WRITE (1u << 1)
struct vdesc { u64 addr; u32 len; u16 flags; u16 next; };
struct vused_elem { u32 id; u32 len; };

/* ---------------- MMIO ---------------- */
static inline u8 rd8(u64 a)   { u8 v;  __asm__ volatile("ldrb %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline u16 rd16(u64 a) { u16 v; __asm__ volatile("ldrh %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline u32 rd32(u64 a) { u32 v; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline void wr8(u64 a, u8 v)   { __asm__ volatile("strb %w1, [%0]" :: "r"(a), "r"((u32)v) : "memory"); }
static inline void wr16(u64 a, u16 v) { __asm__ volatile("strh %w1, [%0]" :: "r"(a), "r"((u32)v) : "memory"); }
static inline void wr32(u64 a, u32 v) { __asm__ volatile("str %w1, [%0]" :: "r"(a), "r"(v) : "memory"); }
static inline void wr64(u64 a, u64 v) { __asm__ volatile("str %1, [%0]" :: "r"(a), "r"(v) : "memory"); }
static inline void bar(void)          { __asm__ volatile("dsb sy" ::: "memory"); }

/* ---------------- 状态 ---------------- */
static int  vg_ok;
static u64  vg_common, vg_notify, vg_isr, vg_devcfg;
static u32  vg_notify_mul;
static u16  vg_nctrl, vg_ncur;          /* 两队列的项数 */
static u16  vg_noff_ctrl, vg_noff_cur;  /* notify 偏移（乘 notify_mul） */

/* controlq（命令 + 响应） */
static struct vdesc vg_desc[64] __attribute__((aligned(4096), section(".bss.align4k")));
static struct {
    u16 flags, idx;
    u16 ring[64];
    u16 used_event;
} vg_avail __attribute__((aligned(4096), section(".bss.align4k")));
static struct {
    u16 flags, idx;
    struct vused_elem ring[64];
    u16 avail_event;
} vg_used __attribute__((aligned(4096), section(".bss.align4k")));

/* cursorq（只有命令，无响应） */
static struct vdesc vg_cdesc[16] __attribute__((aligned(4096), section(".bss.align4k")));
static struct {
    u16 flags, idx;
    u16 ring[16];
    u16 used_event;
} vg_cavail __attribute__((aligned(4096), section(".bss.align4k")));
static struct {
    u16 flags, idx;
    struct vused_elem ring[16];
    u16 avail_event;
} vg_cused __attribute__((aligned(4096), section(".bss.align4k")));

static u8 vg_resp[256] __attribute__((aligned(16)));

/* 光标位图：64×64 ARGB，热点 (0,0)。QEMU 的 virtio_gpu_update_cursor_data()
   要求资源恰好 64×64，否则整条 UPDATE 被丢弃。 */
static u32 vg_cursor_px[64 * 64] __attribute__((aligned(4096), section(".bss.align4k")));

static u32 *vg_fb;
static int  vg_w, vg_h;
static int  vg_cur_x = -1, vg_cur_y = -1;
static int  vg_cur_defined;

/* ---------------- PCI 小工具 ---------------- */
static volatile u32 *ecam(int bus, int dev, int fn, int reg)
{
    return (volatile u32 *)(PCI_ECAM_BASE + ((u64)bus << 20) + ((u64)dev << 15)
                            + ((u64)fn << 12) + (reg & 0xffc));
}
static u32 cfg_rd(int b, int d, int f, int r) { return *ecam(b, d, f, r); }
static void cfg_wr(int b, int d, int f, int r, u32 v) { *ecam(b, d, f, r) = v; bar(); }

static u32 bar_size(int b, int d, int f, int idx)
{
    int reg = PCI_BAR0 + idx * 4;
    u32 orig = cfg_rd(b, d, f, reg);
    cfg_wr(b, d, f, reg, 0xffffffffu);
    u32 mask = cfg_rd(b, d, f, reg);
    cfg_wr(b, d, f, reg, orig);
    if (!mask) return 0;
    mask &= ~0xfu;
    return (~mask) + 1;
}

static u64 bar_assign(int b, int d, int f, int idx, u32 want)
{
    int reg = PCI_BAR0 + idx * 4;
    u32 orig = cfg_rd(b, d, f, reg);
    u32 addr = orig & ~0xfu;
    u32 typ = (orig & 0x6u) >> 1;
    if (typ == 2) {                       /* 64 位 BAR：高半必须一起处理 */
        if (addr != 0 && addr < 0xfffff000u)
            return ((u64)cfg_rd(b, d, f, reg + 4) << 32) | (u64)addr;
        cfg_wr(b, d, f, reg, want | (orig & 0xfu));
        cfg_wr(b, d, f, reg + 4, 0);
        return ((u64)cfg_rd(b, d, f, reg + 4) << 32) | (u64)(cfg_rd(b, d, f, reg) & ~0xfu);
    }
    if (addr != 0 && addr < 0xfffff000u) return addr;
    cfg_wr(b, d, f, reg, want | (orig & 0xfu));
    return cfg_rd(b, d, f, reg) & ~0xfu;
}

/* ---------------- 光标位图 ----------------
   与 gfx.c 的 CURSOR_BMP 同源（通过 gfx_cursor_rows 取），画成 ARGB，
   主体深色 + 白色填充的箭头，左上角为热点。 */
static void vg_build_cursor(void)
{
    int bw = 0, bh = 0;
    const char *const *rows = gfx_cursor_rows(&bw, &bh);
    for (int i = 0; i < 64 * 64; i++) vg_cursor_px[i] = 0;   /* 透明 */
    if (!rows) return;
    for (int r = 0; r < bh && r < 64; r++) {
        const char *s = rows[r];
        for (int c = 0; c < bw && c < 64; c++) {
            char ch = s[c];
            if (ch == 'X')      vg_cursor_px[r * 64 + c] = 0xFF14141Cu;  /* 描边 */
            else if (ch == 'o') vg_cursor_px[r * 64 + c] = 0xFFFFFFFFu;  /* 填充 */
        }
    }
}

/* ---------------- 队列初始化 ---------------- */
static int vg_queue(u16 sel, struct vdesc *d, void *av, void *us, u16 want,
                    u16 *out_n, u16 *out_noff)
{
    wr16(vg_common + CC_QUEUE_SEL, sel);
    u16 qsz = rd16(vg_common + CC_QUEUE_SIZE);
    if (!qsz) return -1;
    if (qsz > want) qsz = want;
    wr16(vg_common + CC_QUEUE_SIZE, qsz);
    for (u32 i = 0; i < (u32)qsz * 16u; i++) ((u8 *)d)[i] = 0;
    /* avail/used 按实际 qsz 清：只清到各自结构末尾，避免越出结构体 */
    for (u32 i = 0; i < 4u + (u32)qsz * 2u + 2u; i++) ((u8 *)av)[i] = 0;
    for (u32 i = 0; i < 4u + (u32)qsz * 8u + 2u; i++) ((u8 *)us)[i] = 0;
    wr64(vg_common + CC_QUEUE_DESC,   (u64)d);
    wr64(vg_common + CC_QUEUE_DRIVER, (u64)av);
    wr64(vg_common + CC_QUEUE_DEVICE, (u64)us);
    wr16(vg_common + CC_QUEUE_ENABLE, 1);
    *out_n    = qsz;
    *out_noff = rd16(vg_common + CC_QUEUE_NOTIFY_OFF);
    return 0;
}

static void vg_kick(u16 noff, u16 qidx)
{
    u64 a = vg_notify + (u64)noff * (u64)(vg_notify_mul ? vg_notify_mul : 1);
    wr16(a, qidx);
    bar();
}

/* 发一条控制命令并等响应；返回 0 表示 RESP_OK_* */
static int vg_ctrl(void *req, u32 rlen)
{
    vg_desc[0].addr  = (u64)req;
    vg_desc[0].len   = rlen;
    vg_desc[0].flags = VDESC_NEXT;
    vg_desc[0].next  = 1;
    vg_desc[1].addr  = (u64)vg_resp;
    vg_desc[1].len   = sizeof(vg_resp);
    vg_desc[1].flags = VDESC_WRITE;
    vg_desc[1].next  = 0;

    u16 before = vg_used.idx;
    u16 slot = vg_avail.idx % vg_nctrl;
    vg_avail.ring[slot] = 0;
    bar();
    vg_avail.idx++;
    bar();
    vg_kick(vg_noff_ctrl, 0);

    for (u64 spin = 0; spin < 40000000ull; spin++) {
        bar();
        if (vg_used.idx != before) {
            (void)rd8(vg_isr);
            u32 t = ((struct vg_hdr *)vg_resp)->type;
            if (t >= 0x1100 && t < 0x1200) return 0;
            /* 错误响应从 0x1200 起：直接 -(t&0x7f) 会在 0x1200 得 0（误判成功） */
            return -((int)(t & 0x7f) + 1);
        }
    }
    return -99;
}

/* 发一条光标命令（无响应数据，但设备仍会 push，需要收 used） */
static int vg_cursor_cmd(void *cmd, u32 len)
{
    vg_cdesc[0].addr  = (u64)cmd;
    vg_cdesc[0].len   = len;
    vg_cdesc[0].flags = 0;
    vg_cdesc[0].next  = 0;

    u16 before = vg_cused.idx;
    u16 slot = vg_cavail.idx % vg_ncur;
    vg_cavail.ring[slot] = 0;
    bar();
    vg_cavail.idx++;
    bar();
    vg_kick(vg_noff_cur, 1);

    for (u64 spin = 0; spin < 8000000ull; spin++) {
        bar();
        if (vg_cused.idx != before) { (void)rd8(vg_isr); return 0; }
    }
    return -99;
}

/* ---------------- 对外 ---------------- */

/* 设备存在吗？（只读 vendor/device，不动 BAR，可在任何阶段调） */
int vgpu_present(void)
{
    int bus = -1, dev = -1, fn = -1;
    for (int b = 0; b < 64 && bus < 0; b++)
        for (int d = 0; d < 32 && bus < 0; d++)
            for (int f = 0; f < 8; f++) {
                u32 id = cfg_rd(b, d, f, PCI_VENDOR);
                if ((id & 0xffff) != VIRTIO_VENDOR) continue;
                u32 did = (id >> 16) & 0xffff;
                if (did != VIRTIO_GPU_MODERN && did != VIRTIO_GPU_TRANS) continue;
                bus = b; dev = d; fn = f;
                break;
            }
    (void)dev; (void)fn;
    return bus >= 0;
}

int vgpu_init(int w, int h)
{
    vg_ok = 0;
    vg_fb = 0;
    pci_enum();

    /* 1. 找设备 */
    int bus = -1, dev = -1, fn = -1;
    for (int b = 0; b < 64 && bus < 0; b++)
        for (int d = 0; d < 32 && bus < 0; d++)
            for (int f = 0; f < 8; f++) {
                u32 id = cfg_rd(b, d, f, PCI_VENDOR);
                if ((id & 0xffff) != VIRTIO_VENDOR) continue;
                u32 did = (id >> 16) & 0xffff;
                if (did != VIRTIO_GPU_MODERN && did != VIRTIO_GPU_TRANS) continue;
                bus = b; dev = d; fn = f;
                break;
            }
    if (bus < 0) return -1;          /* 静默回退 ramfb：无 gpu 是正常场景，不进基线 */
    kputs("[gpu ] 找到设备 bus="); kputdec((u32)bus);
    kputs(" dev="); kputdec((u32)dev);
    kputs(" did="); kputhex((cfg_rd(bus, dev, fn, PCI_VENDOR) >> 16) & 0xffff);
    kputs("\n");

    /* 2. BAR（未分配则自举；偏移与 virtio_blk/net 错开，互不覆盖） */
    u64 bars[6];
    for (int i = 0; i < 6; i++) {
        u32 sz = bar_size(bus, dev, fn, i);
        if (!sz) { bars[i] = 0; continue; }
        u64 a = bar_assign(bus, dev, fn, i,
                           PCI_MMIO_WINDOW + 0x300000u + (u32)dev * 0x10000u + (u32)i * 0x4000u);
        bars[i] = a;
        if (((cfg_rd(bus, dev, fn, PCI_BAR0 + i * 4) & 0x6u) >> 1) == 2) i++;
    }

    u32 cmd = cfg_rd(bus, dev, fn, PCI_CMD);
    cfg_wr(bus, dev, fn, PCI_CMD, cmd | PCI_CMD_MSE | PCI_CMD_BME);

    /* 3. 能力链 */
    u32 st = cfg_rd(bus, dev, fn, 0x04) >> 16;
    if (!((st >> 4) & 1)) {
        kputs("[gpu ] 状态寄存器无能力链位 st="); kputhex(st);
        kputs(" bars="); kputhex(bars[0]);
        kputs("/"); kputhex(bars[4]); kputs("\n");
        return -2;                                /* 没有能力链 = 不是 modern */
    }
    u32 cap = cfg_rd(bus, dev, fn, PCI_CAP_PTR) & 0xff;
    vg_common = vg_notify = vg_isr = vg_devcfg = 0;
    vg_notify_mul = 0;
    for (int guard = 0; guard < 48 && cap; guard++) {
        u32 d0 = cfg_rd(bus, dev, fn, (int)(cap & 0xfc));
        u8 id      = (u8)(d0 & 0xff);
        u32 nxt    = (d0 >> 8) & 0xff;
        u32 cfgtype = (d0 >> 24) & 0xff;
        u32 d1 = cfg_rd(bus, dev, fn, (int)((cap + 4) & 0xfc));
        u32 baridx = d1 & 0xff;
        u32 off = cfg_rd(bus, dev, fn, (int)((cap + 8) & 0xfc));
        if (id == 0x09 && baridx < 6 && bars[baridx]) {
            u64 base = bars[baridx];
            if (cfgtype == VIRTIO_PCI_CAP_COMMON_CFG)      vg_common = base + off;
            else if (cfgtype == VIRTIO_PCI_CAP_NOTIFY_CFG) {
                vg_notify = base + off;
                vg_notify_mul = cfg_rd(bus, dev, fn, (int)((cap + 16) & 0xfc));
            }
            else if (cfgtype == VIRTIO_PCI_CAP_ISR_CFG)    vg_isr = base + off;
            else if (cfgtype == VIRTIO_PCI_CAP_DEVICE_CFG) vg_devcfg = base + off;
        }
        cap = nxt;
    }
    if (!vg_common || !vg_notify) {
        kputs("[gpu ] 能力链不全 common="); kputhex(vg_common);
        kputs(" notify="); kputhex(vg_notify); kputs("\n");
        return -3;
    }

    /* 4. 复位 + 特征（只要 VIRTIO 1.0，不要 virgl/edid） */
    wr8(vg_common + CC_DEV_STATUS, 0);
    bar();
    wr8(vg_common + CC_DEV_STATUS, VST_ACK);
    wr8(vg_common + CC_DEV_STATUS, VST_ACK | VST_DRIVER);
    wr32(vg_common + CC_DEV_FEAT_SEL, 0);
    u32 feat_lo = rd32(vg_common + CC_DEV_FEAT);
    wr32(vg_common + CC_DEV_FEAT_SEL, 1);
    u32 feat_hi = rd32(vg_common + CC_DEV_FEAT);
    u64 devf = ((u64)feat_hi << 32) | feat_lo;
    if (!(devf & VIRTIO_F_VERSION_1)) { wr8(vg_common + CC_DEV_STATUS, VST_FAILED); return -4; }
    wr32(vg_common + CC_DRV_FEAT_SEL, 0);
    wr32(vg_common + CC_DRV_FEAT, (u32)(VIRTIO_F_VERSION_1 & 0xffffffffu));  /* 低半 = 0 */
    wr32(vg_common + CC_DRV_FEAT_SEL, 1);
    wr32(vg_common + CC_DRV_FEAT, (u32)(VIRTIO_F_VERSION_1 >> 32));          /* 高半 bit0 = 1 */
    wr8(vg_common + CC_DEV_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK);
    if (!(rd8(vg_common + CC_DEV_STATUS) & VST_FEATURES_OK)) return -5;

    /* 5. 两个队列：0=controlq，1=cursorq */
    if (rd16(vg_common + CC_NUM_QUEUES) < 2) return -6;
    if (vg_queue(0, vg_desc,  &vg_avail,  &vg_used,  64, &vg_nctrl, &vg_noff_ctrl)) {
        kputs("[gpu ] controlq 不可用\n"); return -7;
    }
    if (vg_queue(1, vg_cdesc, &vg_cavail, &vg_cused, 16, &vg_ncur,  &vg_noff_cur)) {
        kputs("[gpu ] cursorq 不可用\n"); return -8;
    }

    wr8(vg_common + CC_DEV_STATUS, VST_ACK | VST_DRIVER | VST_FEATURES_OK | VST_DRIVER_OK);
    if (rd8(vg_common + CC_DEV_STATUS) & VST_FAILED) return -9;

    /* 6. framebuffer：堆上分配（恒等映射，虚拟地址即物理地址） */
    u32 bytes = (u32)w * (u32)h * 4u;
    vg_fb = (u32 *)kzalloc(bytes);
    if (!vg_fb) { kputs("[gpu ] framebuffer 分配失败\n"); return -10; }
    vg_w = w; vg_h = h;

    /* 7. 建 scanout 资源 */
    struct vg_create2d c2;
    for (u32 i = 0; i < sizeof(c2); i++) ((u8 *)&c2)[i] = 0;
    c2.h.type = VG_CMD_RESOURCE_CREATE_2D;
    c2.resource_id = VG_RES_SCANOUT;
    c2.format = VG_FORMAT_B8G8R8X8_UNORM;   /* 与 gfx.c 的 0x00RRGGBB 一致 */
    c2.width = (u32)w;
    c2.height = (u32)h;
    { int r = vg_ctrl(&c2, sizeof(c2)); if (r) { kputs("[gpu ] CREATE_2D 失败 r="); kputdec((u32)(-r)); kputs("\n"); kfree(vg_fb); vg_fb = 0; return -11; } }

    struct {
        struct vg_attach a;
        struct vg_mem_entry e;
    } at;
    for (u32 i = 0; i < sizeof(at); i++) ((u8 *)&at)[i] = 0;
    at.a.h.type = VG_CMD_RESOURCE_ATTACH_BACKING;
    at.a.resource_id = VG_RES_SCANOUT;
    at.a.nr_entries = 1;
    at.e.addr = (u64)(unsigned long)vg_fb;
    at.e.length = bytes;
    { int r = vg_ctrl(&at, sizeof(at)); if (r) { kputs("[gpu ] ATTACH_BACKING 失败 r="); kputdec((u32)(-r)); kputs("\n"); kfree(vg_fb); vg_fb = 0; return -12; } }

    struct vg_set_scanout ss;
    for (u32 i = 0; i < sizeof(ss); i++) ((u8 *)&ss)[i] = 0;
    ss.h.type = VG_CMD_SET_SCANOUT;
    ss.r.x = 0; ss.r.y = 0; ss.r.w = (u32)w; ss.r.h = (u32)h;
    ss.scanout_id = 0;
    ss.resource_id = VG_RES_SCANOUT;
    { int r = vg_ctrl(&ss, sizeof(ss)); if (r) { kputs("[gpu ] SET_SCANOUT 失败 r="); kputdec((u32)(-r)); kputs("\n"); kfree(vg_fb); vg_fb = 0; return -13; } }

    /* 8. 光标资源：必须 64×64 */
    vg_build_cursor();
    struct vg_create2d cc;
    for (u32 i = 0; i < sizeof(cc); i++) ((u8 *)&cc)[i] = 0;
    cc.h.type = VG_CMD_RESOURCE_CREATE_2D;
    cc.resource_id = VG_RES_CURSOR;
    cc.format = VG_FORMAT_B8G8R8A8_UNORM;   /* 光标要 alpha */
    cc.width = 64;
    cc.height = 64;
    { int r = vg_ctrl(&cc, sizeof(cc)); if (r) { kputs("[gpu ] 光标 CREATE_2D 失败 r="); kputdec((u32)(-r)); kputs("\n"); kfree(vg_fb); vg_fb = 0; return -14; } }

    struct {
        struct vg_attach a;
        struct vg_mem_entry e;
    } cat;
    for (u32 i = 0; i < sizeof(cat); i++) ((u8 *)&cat)[i] = 0;
    cat.a.h.type = VG_CMD_RESOURCE_ATTACH_BACKING;
    cat.a.resource_id = VG_RES_CURSOR;
    cat.a.nr_entries = 1;
    cat.e.addr = (u64)(unsigned long)vg_cursor_px;
    cat.e.length = sizeof(vg_cursor_px);
    { int r = vg_ctrl(&cat, sizeof(cat)); if (r) { kputs("[gpu ] 光标 ATTACH 失败 r="); kputdec((u32)(-r)); kputs("\n"); kfree(vg_fb); vg_fb = 0; return -15; } }

    /* 光标的像素必须显式搬一次：ATTACH_BACKING 只建立 iov 映射，不拷贝数据；
       QEMU 的 update_cursor_data() 读的是 host 端 pixman image，没 TRANSFER
       就是一片全零（光标透明），宿主只会看到一个空形状。
       这一步等价于 Linux virtio_gpu 的 virtio_gpu_cmd_transfer_to_host_2d()。 */
    struct vg_transfer ct;
    for (u32 i = 0; i < sizeof(ct); i++) ((u8 *)&ct)[i] = 0;
    ct.h.type = VG_CMD_TRANSFER_TO_HOST_2D;
    ct.r.x = 0; ct.r.y = 0; ct.r.w = 64; ct.r.h = 64;
    ct.offset = 0;
    ct.resource_id = VG_RES_CURSOR;
    { int r = vg_ctrl(&ct, sizeof(ct)); if (r) { kputs("[gpu ] 光标 TRANSFER 失败 r="); kputdec((u32)(-r)); kputs("\n"); kfree(vg_fb); vg_fb = 0; return -16; } }

    vg_cur_defined = 0;
    vg_cur_x = vg_cur_y = -1;
    vg_ok = 1;
    return 0;
}

int      vgpu_ok(void)     { return vg_ok; }
u32     *vgpu_fb(void)     { return vg_fb; }
int      vgpu_width(void)  { return vg_w; }
int      vgpu_height(void) { return vg_h; }
int      vgpu_stride(void) { return vg_w; }   /* 像素为单位，与 gfx_init/fb_stride 一致 */

/* 把一块脏区推给宿主。rect 会裁剪到屏幕内。 */
void vgpu_flush(int x, int y, int w, int h)
{
    if (!vg_ok) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > vg_w) w = vg_w - x;
    if (y + h > vg_h) h = vg_h - y;
    if (w <= 0 || h <= 0) return;

    struct vg_transfer t;
    for (u32 i = 0; i < sizeof(t); i++) ((u8 *)&t)[i] = 0;
    t.h.type = VG_CMD_TRANSFER_TO_HOST_2D;
    t.r.x = (u32)x; t.r.y = (u32)y; t.r.w = (u32)w; t.r.h = (u32)h;
    t.offset = ((u64)y * (u64)vg_w + (u64)x) * 4u;  /* 65.0: 脏区在 backing 中的真实字节偏移 */
    t.resource_id = VG_RES_SCANOUT;
    if (vg_ctrl(&t, sizeof(t))) return;

    struct vg_flush f;
    for (u32 i = 0; i < sizeof(f); i++) ((u8 *)&f)[i] = 0;
    f.h.type = VG_CMD_RESOURCE_FLUSH;
    f.r.x = (u32)x; f.r.y = (u32)y; f.r.w = (u32)w; f.r.h = (u32)h;
    f.resource_id = VG_RES_SCANOUT;
    (void)vg_ctrl(&f, sizeof(f));
}

/* 把 guest 光标位置/形状交给宿主。这是让 VNC/GTK 本地光标与 guest 重合的关键。 */
void vgpu_cursor(int x, int y)
{
    if (!vg_ok) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= vg_w) x = vg_w - 1;
    if (y >= vg_h) y = vg_h - 1;
    if (vg_cur_defined && x == vg_cur_x && y == vg_cur_y) return;

    struct vg_update_cursor uc;
    for (u32 i = 0; i < sizeof(uc); i++) ((u8 *)&uc)[i] = 0;
    uc.pos.scanout_id = 0;
    uc.pos.x = (u32)x;
    uc.pos.y = (u32)y;
    uc.resource_id = VG_RES_CURSOR;    /* ⚠️ 必须非 0：QEMU 用它算 visible */
    uc.hot_x = 0;
    uc.hot_y = 0;

    if (!vg_cur_defined) {
        /* 首次：UPDATE 同时下发位图 + 位置 */
        uc.h.type = VG_CMD_UPDATE_CURSOR;
        if (vg_cursor_cmd(&uc, sizeof(uc)) == 0) vg_cur_defined = 1;
    } else {
        /* 之后只需移动。仍带 resource_id，否则 QEMU 会把光标判成不可见。 */
        uc.h.type = VG_CMD_MOVE_CURSOR;
        (void)vg_cursor_cmd(&uc, sizeof(uc));
    }
    vg_cur_x = x;
    vg_cur_y = y;
}

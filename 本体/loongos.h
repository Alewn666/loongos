/* LoongOS 统一内核接口（kernel API v1）
 * ------------------------------------------------------------------------
 * 2026-11-09 内核优化第一轮：把原先散落在 14 个 .c 文件里的 100+ 处手写
 * `extern` 收敛到这一个头文件，作为跨模块接口的**唯一事实来源**。
 *
 * 为什么要做（为后续新功能铺路）：
 *   1) 之前同一个函数有多份声明、且不一致 —— 例如 vs_capacity_bytes()
 *      在 kernel.c 写 `unsigned long long`，在别处写 `u64`；kputs() 有三份
 *      带不同注释的声明。编译器不会跨 .c 校验，签名漂移只在链接期/运行期
 *      才暴露，加新驱动时极易踩雷。
 *   2) 新增一个驱动/命令要在多个文件里补 extern，漏一处就是隐式声明或
 *      类型不符。现在统一在这里声明，各模块只 include。
 *   3) `kputhex2` 这类只有声明、没有定义的幽灵 extern 一并清理。
 *
 * 约束：**本头文件只放声明，不放任何定义、变量、static 数据或内联函数体**，
 * 因此包含它不改变任何编译单元的生成代码（可用 kernel.elf md5 逐字节验证）。
 *
 * 基础类型：本头文件自带 typedef 并用 LOONGOS_TYPES 守卫。各 .c 里原有的
 * `typedef unsigned long u64;` 等与这里**完全同型**，C11 允许重复 typedef
 * （kernel.c 顶部注释早就说明过），因此 include 位置不受约束、不会冲突。
 *
 * 时间源陷阱（见 rust/net.rs / rust/tcp.rs）：内核构建下 Rust 模块直接内联读
 * cntpct_el0/cntfrq_el0；只有宿主差分/单测才由 weak 桩或测试用例注入。
 * 本头文件不为它们提供无条件声明，避免把静态定义「提升」成外部符号。
 */

#ifndef LOONGOS_H
#define LOONGOS_H

#ifndef LOONGOS_TYPES
#define LOONGOS_TYPES
typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned int   u32;
typedef unsigned long  u64;
#endif

/* ===================== 控制台 / 串口输出（kernel.c 提供） ===================== */
extern void kputs(const char *s);        /* 串口 + 屏幕 */
extern void kputhex(u64 v);
extern void kputdec(u32 v);
/* kputhex2 在 nvme.c / virtio_scsi.c 曾有 extern 但全内核无定义、也无调用，
   属于历史遗留幽灵声明，不再导出。需要逐字节 hex 时用 kputhex。 */

extern int  fb_query_glyph(u32 cp, const u8 **bmp, int *w, int *h, int *row_bytes, int *bpp);
extern void fb_console_reset(void);
extern void gfxterm_putc(char c);       /* 桌面期间捕获 uart 输出到图形终端历史 */
extern void gfx_init(void *fb, int w, int h, int stride);
extern int  gfx_resize_screen(int w, int h, int stride);  /* 运行时改分辨率：保留屏幕所有权 */
extern int  gfx_screen_owned(void);

/* ===================== 显示分辨率运行时切换（2026-12-26） ===================== */
/* 预设白名单与 fb_res_set 在 kernel.c；仅 ramfb 路径支持运行时热切换。
   返回 0 成功；-1 非法/超限、-2 无帧缓冲、-3 后端不支持、-4 ramfb 配置失败 */
extern int  fb_res_preset_count(void);
extern int  fb_res_preset_get(int idx, u32 *w, u32 *h);
extern int  fb_res_set(u32 w, u32 h);

/* ===================== virtio-gpu（显示 + 光标通报通道） ===================== */
/* 有 virtio-gpu 就优先用它：它是唯一能把「guest 光标在哪」告诉宿主的通道，
   宿主据此让 VNC/GTK 的本地光标与 guest 重合。失败则回退 ramfb。 */
extern int  vgpu_present(void);
extern int  vgpu_init(int w, int h);
extern int  vgpu_ok(void);
extern u32 *vgpu_fb(void);
extern int  vgpu_width(void);
extern int  vgpu_height(void);
extern int  vgpu_stride(void);
extern void vgpu_flush(int x, int y, int w, int h);
extern void vgpu_cursor(int x, int y);

/* ===================== 输入（kernel.c / usb_kbd.c / desktop.c） ===================== */
extern void kbd_feed(char c);                       /* 带临界区塞进输入 ring */
/* Rust 键盘输入核心（rust/keyboard.rs）：HID 报告 / virtio 键码 / 重复节拍 */
extern void kbd_core_reset(void);
extern void kbd_core_hid_report(int dev, const unsigned char *rep);
extern void kbd_core_vin_key(int code, int value);
extern void kbd_core_tick(unsigned long long now_us);

/* 统一键盘事件：从 ring 字节流里解析出语义按键（CSI 序列整段吞掉） */
enum {
    KEV_CHAR = 1, KEV_ESC, KEV_ENTER, KEV_BACKSPACE, KEV_TAB,
    KEV_LEFT, KEV_RIGHT, KEV_UP, KEV_DOWN,
    KEV_HOME, KEV_END, KEV_DELETE, KEV_INSERT, KEV_PGUP, KEV_PGDN
};
#define KEV_MOD_SHIFT 1
#define KEV_MOD_ALT   2
#define KEV_MOD_CTRL  4
struct kbd_ev { int code; int mods; int ch; };
extern int kbd_ev_next(struct kbd_ev *ev);
extern int classic_host_key_ev(int app, const struct kbd_ev *ev);
extern void mac_host_key_ev(int app, const struct kbd_ev *ev);
extern void mouse_feed_abs(int ax, int ay, int btn, int wheel);
extern void mouse_feed_rel(int dx, int dy, int btn, int wheel);
extern void mouse_reset(int x, int y);
extern int  virtio_input_init(void);
extern int  virtio_input_present(void);             /* virtio-mmio 输入设备探测 */
extern void virtio_input_poll(void);             /* 每帧收 virtio-input 事件 */
extern int  mouse_get(int *x, int *y, int *btn, int *wheel);
extern int  mouse_pop_btn(int *state);  /* P3.2 按钮边沿事件：一次状态变化 */
extern void mouse_cal_get(int *dx, int *dy);
extern void mouse_cal_set(int dx, int dy);
extern void mouse_cal_set_map(int x0, int x1, int y0, int y1);   /* 四点校准 */
extern void mouse_cal_get_map(int *x0, int *x1, int *y0, int *y1);
extern int  mouse_cal_is_default(void);
extern void mouse_cal_reset(void);
extern void mouse_raw(int *ax, int *ay);   /* 最近一次平板原始坐标（0..32767） */
extern void desktop_hotkey_exit(void);             /* Ctrl+Shift+F1 */
extern void desktop_hotkey_shot(void);             /* F12：截图并推送通知 */
extern int  desktop_exit_requested(void);
extern int  desktop_ring_peek_uart(void);          /* 串口让位检测 */
extern int  desktop_ring_pop_kbd(char *c);
extern int  desktop_kbd_peek(int idx, char *out);  /* 只读前瞻第 idx 个键盘字节 */
extern void shell_dispatch_line(char *s);          /* 图形终端复用 shell 分发 */
/* 62.0-ux：串口 shell 与图形终端共用的行编辑能力 */
extern void shell_hist_push(const char *line);
extern int  shell_hist_prev(const char *cur, char *out, int cap, int *idx);
extern int  shell_hist_next(const char *cur, char *out, int cap, int *idx);
extern int  shell_complete(const char *line, char *out, int cap);
extern void shell_hist_dump(void);
extern void usb_kbd_poll(void);
extern void gfxterm_key_ev(const struct kbd_ev *ev);
extern void office_key_ev(const struct kbd_ev *ev, int win);

/* ===================== 块设备（详见 blkdev.h） =====================
 * 注：vb_* 是历史遗留的「统一块 I/O 门面」，内部会转发到 virtio-scsi / nvme。
 * 新代码应优先使用 blkdev.h 的 blk_* 接口；下列声明仅为兼容既有调用点。 */
extern int  vb_init(void);
extern int  vb_present(void);
extern int  vb_modern_only(void);
extern u64  vb_capacity_bytes(void);
extern u64  vb_capacity_sectors(void);
extern int  vb_read(u64 lba, void *buf, u32 nsec);
extern int  vb_write(u64 lba, const void *buf, u32 nsec);
extern int  vb_read_block(u64 blk_no, u64 part_lba, void *buf);
extern int  vb_write_block(u64 blk_no, u64 part_lba, const void *buf);

extern int  vbl_init(void);
extern u64  vbl_capacity_bytes(void);
extern int  vbl_request(u32 type, u64 lba, void *buf, u32 nsec, int dev_writes);

extern int  vs_init(void);
extern int  vs_present(void);
extern u64  vs_capacity_bytes(void);     /* 统一为 u64；旧 kernel.c 曾写 unsigned long long */
extern int  vs_read(u64 lba, void *buf, u32 nsec);
extern int  vs_write(u64 lba, const void *buf, u32 nsec);

extern int  nv_init(void);
extern int  nv_present(void);
extern u64  nv_capacity_bytes(void);
extern int  nv_read(u64 lba, void *buf, u32 nsec);
extern int  nv_write(u64 lba, const void *buf, u32 nsec);

/* ===================== PCI 枚举（pci.c） ===================== */
extern void pci_enum(void);

/* ===================== 文件系统（fs.c，部分接口已在 fs.h） ===================== */
extern int  fs_format_disk(u64 part_lba, u32 nblocks);
extern int  fs_mount_disk(u64 part_lba, u32 nblocks);
extern int  fs_is_disk(void);
extern u32  fs_blocks(void);

/* ===================== 安装盘 / 多盘选择（kernel.c + blkdev.c） =====================
 * 第四十五轮：安装盘开始菜单「安装系统」+ 可选目标硬盘。
 * install_media_present() 依据 bootinfo 里是否有 payload.img（只有 ISO 启动
 * 时 UEFI stub 才会填 img_size），装好的系统从硬盘启动时为 0 → 桌面不显示
 * 安装入口、install 命令也会被 no-esp-payload 守卫挡掉。 */
extern int  install_media_present(void);
extern int  blk_disk_count(void);
extern const char *blk_disk_name(int n);
extern u64  blk_disk_capacity_bytes(int n);
extern u64  blk_disk_capacity_sectors(int n);
extern int  blk_select(int n);
extern int  blk_selected(void);

/* ===================== 网络（rust/net.rs / rust/tcp.rs / virtio_net.c） ===================== */
extern int  net_init_driver(void);
extern int  net_dhcp(void);
extern int  net_static_config(const char *ip, const char *mask, const char *gw);
extern void net_ifconfig_print(void);
extern int  net_ping(const char *ip, int count);
extern void net_poll(void);
extern void net_rebind_active(void);     /* 切卡 / 初始化后刷新活动 MAC 到网络栈 */
extern int  net_dns_resolve(const char *host, u32 *out); /* DNS A 记录 / 点分十进制解析 */
extern int  ip_send_tcp(u32 dst_ip, const u8 *seg, int len);

extern int  tcp_connect(unsigned int ip, unsigned short port, int timeout_ms);
extern int  tcp_send(const void *buf, int len);
extern int  tcp_recv(void *buf, int max, int timeout_ms);
extern void tcp_close(void);
extern int  tcp_established(void);
extern int  tcp_state(void);

/* ===================== 多网卡抽象层（nic.c，阶段10） =====================
 * net.c 不再直接认领具体网卡型号，只通过下面这套「活动网卡」接口收发；
 * 具体型号（virtio/e1000/e1000e/rtl8139）由 nic.c 的驱动注册表派发。 */
extern int  nic_init_all(void);            /* 扫描 PCI + attach 全部网卡 */
extern void nic_scan(void);               /* 仅枚举（由 nic_init_all 调） */
extern void nic_select_default(void);     /* 选链路 up 的卡（否则 0 号）并 activate */
extern int  nic_select(int idx);          /* 切到 idx 号卡并 activate */
extern int  nic_active_present(void);     /* 是否有活动网卡 */
extern int  nic_active_link(void);        /* 活动网卡链路状态 */
extern void nic_active_mac(u8 out[6]);    /* 活动网卡 MAC */
extern const char *nic_active_model(void);/* 活动网卡型号字串（"virtio"/"e1000"…） */
extern int  nic_active_send(const u8 *frame, int len);
extern int  nic_active_poll(int (*cb)(const u8 *, int));
extern void nic_list_print(void);         /* net list 用的全卡清单 */

/* ===================== 熵源（virtio_rng.c） ===================== */
extern int  rng_init(void);
extern int  rng_present(void);
extern int  rng_get(void *buf, u32 len);

/* ===================== SMP / 时钟（smp.c / kernel.c） ===================== */
extern int  smp_start(unsigned long *cpu_mask);
extern void smp_set_gic_ver(int v);
extern int  smp_wait_online(unsigned long cpu, int spins);
extern unsigned long smp_cpu_id(void);
extern void smp_tick_inc(void);
extern void smp_secondary_entry(void);
extern volatile unsigned long smp_online[4];
extern volatile unsigned long smp_counter[4];

/* 多核工作分派（阶段9 正式版：把真实工作分派到从核，而非空转计数） */
#define SMP_JOB_CHK  1
#define SMP_JOB_FILL 2
struct smp_job {
    volatile int  active;     /* 主核写 1 表示有活；从核看到才认领 */
    volatile int  type;       /* SMP_JOB_CHK / SMP_JOB_FILL */
    volatile const u8 *buf;
    volatile u64  len;
    volatile int  ncores;     /* 参与核数（含主核 CPU0） */
    volatile u32  iters;      /* 单分区叠算遍数（放大计算量） */
    volatile u32  part[4];    /* 各核部分结果 */
    volatile u64  cycles[4];  /* 各核耗时（cntpct 周期） */
    volatile int  done;       /* 完成核计数（原子递增） */
    volatile u8   done_by[4]; /* 每核完成标志（各自写自己的字节，无跨核 RMW 竞争） */
    volatile int  fallback;   /* 1 = 有核未唤醒，主核已补算（降级单核） */
    volatile u64  seq;        /* 任务序号，从核凭它判断是否已经做过本轮 */
};
extern struct smp_job G_job;

/* 71.0-smp B2：从核 EL0 用户态执行（共享用户地址空间 + 按核划分数据区/栈） */
#define SMP_EL0_AREA  0x40380000UL   /* 用户区内的按核数据槽基址（USER_BASE..USER_END 内） */
#define SMP_EL0_SLOT  256            /* 每核槽字节数：+0 cpu, +8 result, +16.. 输入 */
#define SMP_EL0_STACK 0x403F0000UL   /* 每核用户栈顶基址（向下 4KB/核，避开 UARGS_ADDR） */
struct smp_el0_job {
    volatile int  active;       /* 1 = 本轮有 EL0 任务 */
    volatile int  ncores;       /* 参与核数（含主核 CPU0） */
    volatile u64  entry;        /* 用户 ELF 入口（已在共享用户 L3 中装载） */
    volatile u64  seq;          /* 任务序号，从核凭它认领 */
    volatile u64  done_by[4];   /* 每核写成 seq，无跨核 RMW 竞争 */
    volatile u64  svc[4];       /* 各核 EL0 SVC 次数 */
    volatile u32  fault[4];     /* 各核 EL0 异常码（0=正常） */
};
extern struct smp_el0_job G_el0;
extern int smp_el0_run(u64 entry, int ncores_limit, u64 timeout_ms);
extern u64 smp_el0_result(int cpu);

extern void smp_do_partition(int cpu);
extern int  smp_job_run(int type, u32 iters, int ncores_limit);
extern void smp_job_compute_seq(int type, u32 iters, int ncores_limit);
extern int  smp_online_count(void);
extern volatile unsigned long smp_jobs_done[4];
extern volatile unsigned long smp_work_cycles[4];
extern volatile unsigned long smp_ipi_hits[4];
extern volatile int smp_no_conduit;
extern u32  smp_combine(const u32 *part, int n);
#define SMP_WORK_SZ  2048       /* 多核工作缓冲大小（与 smp.c 保持一致） */

extern volatile u64 tick;                /* kernel.c 的 10Hz 全局节拍（软件，恒 10Hz） */

/* ===================== 资源调配 / 时钟（R 轮） =====================
 * timer_set_wake_hz：桌面动态调整硬件唤醒频率（tick 仍恒 10Hz）。
 * g_desktop_active：桌面态标志，抑制抢占轮转让 GUI 独占 CPU0。
 * res 命令用的诊断计数：g_wake_hz / g_timer_irqs / g_wfi_hits。 */
extern void timer_set_wake_hz(u32 hz);
extern void res_wfi_inc(void);
extern volatile u32 g_wake_hz;
extern volatile u32 g_desktop_active;
extern volatile u64 g_timer_irqs;
extern volatile u64 g_wfi_hits;

/* ===================== 链接器符号（linker.ld） =====================
 * 以数组形式声明，取地址即得段边界；不要改成标量，调用处按数组用。 */
extern u64 __text_start[],     __text_end[];
extern u64 __rodata_start[],   __rodata_end[];
extern u64 __data_start[],     __bss_end[];
extern u64 __el0text_start[],  __el0text_end[];
extern u64 __nvmedma_start[],  __nvmedma_end[];
extern u64 _stack_top[];

/* ===================== SMB2/SMB3 客户端（rust/smb.rs + rust/smb_crypto.rs） =====================
 * Rust 侧实现方言协商 / NTLMv2 认证 / SMB2-3 签名（HMAC-SHA256、AES-CMAC、3.1.1 预认证哈希）/
 * 树连接 / 文件读写 / 目录 / 空间查询；传输层由 smb_glue.c 注入（走内核 TCP）。
 * 结构体布局与 Rust #[repr(C)] 逐字段一致，勿随意调整字段顺序。 */
struct SmbTransport {
    int  (*connect)(const char *server, int port, int timeout_ms);
    int  (*send)(const unsigned char *buf, int len);
    int  (*recv)(unsigned char *buf, int max, int timeout_ms);
    void (*close)(void);
    unsigned long long (*now_unix)(void);
};
struct SmbInfo {
    unsigned short dialect;
    unsigned int   signing_active;
    unsigned int   signing_required;
    unsigned int   guest;
    unsigned int   encrypt_required;
    unsigned long long session_id;
    unsigned int   tree_id;
    unsigned int   max_read;
    unsigned int   max_write;
    unsigned char  server[128];
    unsigned char  share[64];
};
struct SmbStat {
    int is_dir;
    unsigned long long size;
    unsigned long long alloc;
    unsigned int attrs;
    unsigned long long mtime;
    unsigned long long ctime;
};
typedef void (*SmbDirCb)(const char *name, int is_dir,
                         unsigned long long size, unsigned long long mtime, void *arg);

extern void smb_transport_set(const struct SmbTransport *tp);
extern int  smb_session_abort(void);
extern int  smb_session_open(const char *server, const char *user, const char *pass,
                             const char *domain, int port, int timeout_ms);
extern int  smb_tree_connect(const char *share);
extern int  smb_tree_disconnect(void);
extern int  smb_session_logoff(void);
extern int  smb_echo(void);
extern int  smb_file_open(const char *path, int flags); /* flags: 2=WRITE 4=CREATE 8=TRUNC */
extern int  smb_file_read(int h, unsigned long long offset, unsigned char *buf, int cap);
extern int  smb_file_write(int h, unsigned long long offset, const unsigned char *buf, int len);
extern int  smb_file_flush(int h);
extern int  smb_file_close(int h);
extern int  smb_stat_path(const char *path, struct SmbStat *st);
extern int  smb_file_delete(const char *path);
extern int  smb_dir_mkdir(const char *path);
extern int  smb_dir_rmdir(const char *path);
extern int  smb_file_rename(const char *oldp, const char *newp);
extern int  smb_fs_space(const char *path, unsigned long long *total, unsigned long long *avail);
extern int  smb_list_dir(const char *path, SmbDirCb cb, void *arg);
extern int  smb_info(struct SmbInfo *out);
extern const char *smb_strerror(int code);

/* smb_glue.c：内核 TCP 传输适配 + /smb VFS 挂载后端 + smb shell 命令 */
extern void smb_kernel_init(void);
extern void cmd_smb(char *args);
extern void kputc(char c);

/* ===================== 内嵌用户程序 ELF blob（objcopy 生成） ===================== */
extern const u8 _binary_hello_elf_start[], _binary_hello_elf_end[];
extern const u8 _binary_bad_elf_start[],   _binary_bad_elf_end[];
extern const u8 _binary_hang_elf_start[],  _binary_hang_elf_end[];
extern const u8 _binary_cat_elf_start[],   _binary_cat_elf_end[];
extern const u8 _binary_args_elf_start[],  _binary_args_elf_end[];

#endif /* LOONGOS_H */

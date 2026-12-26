# LoongOS 71.0-smp · Rust 全仓扩展阶段报告

## 一、目标与结论

按「尽可能用 Rust 优化与重写」的要求，在已落地的 GPT、双桌面几何内核、Mac 窗口内核基础上，又分 4 批把 **12 个模块**迁成 `#![no_std]` Rust。当前统一 crate `rust/lib.rs` 包含 **15 个 Rust 模块、4,654 行 Rust 源码**，C 对照基线全部保留在 `rust/baseline/`，C 侧头文件与调用方契约不变。

内核上界余量 **192.0 KB（196,608 B，充裕 OK）**，比本轮开始前（212 KB）仅少 20 KB。

## 二、本轮迁移清单

| 批次 | 模块 | C 基线行数 | Rust 实现 | 验收方式 |
|---|---|---:|---|---|
| 1 | base64 编解码 | 80 (`b64.h`) | `rust/b64.rs` | `test_b64_host.c` 差分 |
| 1 | 每进程 FD 表 / OFD 引用 | 195 | `rust/fdtab.rs` | `test_fdtab_host.c` 差分 |
| 1 | 五态调度器 + 每核运行队列 | 251 | `rust/sched.rs` | `test_sched_host.c` + `test_sched_mq_host.c` 差分 |
| 1 | 进程模型与用户空间全拷贝 | 122 | `rust/proc.rs` | `test_proc_host.c` 差分 |
| 1 | VFS 挂载表 + devfs + procfs | 316 | `rust/vfs.rs` | `test_vfs_host.c` 差分 |
| 2 | LOONG 包管理器纯逻辑 | 305 | `rust/loong.rs` | `test_loong_host.c` 差分 |
| 2 | PL031 历法换算与格式化 | 112 | `rust/rtc.rs` | `test_mm_rtc_host.c` 差分；`rtc.c` 收缩为 MMIO 薄门面 |
| 2 | 统一 fd / pipe 环形缓冲 | 212 | `rust/usysfd.rs` | `test_usysfd_host.c` 差分；`kmalloc/kfree` 走 C 门面 |
| 3 | MMIO / 屏障抽象 | — | `rust/arch.rs` | `read_volatile` + `dsb sy` 唯一 unsafe 边界 |
| 3 | virtio-rng 熵源驱动 | 278 | `rust/virtio_rng.rs` | 行为黄金基线 + ISO 冒烟；驱动层 Rust 化试点 |
| 4 | 双桌面共享剪贴板 / 通知中心 | 165 | `rust/deskextra.rs` | 桌面端到端测试；`deskextra.c` 收缩为截图 C 薄壳 |

连同前序的 `gpt.rs`、`deskgeom.rs`、`macwm.rs`，已迁 C 逻辑累计约 **3,388 行**（占原 27,929 行内核 C 的 12.1%）。

## 三、构建链与守卫

- `build.sh` 的 `KERN_SRCS` 仍是唯一事实来源，链接行追加 `rust/libloongrust_aarch64.a`；`--gc-sections` 回收未用代码，链接器 `/DISCARD/` 丢弃 `.debug*` 与 `.llvmbc*`。
- `rust/build_rust.sh` 每次构建强制编译两份静态库（内核 + 宿主）并跑 **12 组宿主单测 + 12 组 C vs Rust 逐字节差分**，任一不同即 fail fast。
- 统一 crate 集中 `panic_handler`、`KernelCell`、`RoData`；宿主差分用 `rust/host_stubs.c` 弱桩兜底块设备、串口、堆、PCI 门面。

## 四、验收结果

| 检查项 | 结果 |
|---|---|
| `sh check.sh -l 0`（构建 + 三道守卫） | PASS，余量 196,608 B |
| `test_behavior.py --compare golden_behavior.txt` | 启动日志 + 29 条命令逐字一致 |
| `test_gpt.py` | ALL PASS |
| `test_browser.py` | 29/29 |
| `test_macdesktop.py` / `test_desktop_u.py` / `test_desktop_apps.py` / `test_desktop_bridge.py` / `test_desk_extra.py` | 10/10、25/25、22/22、26/26、25/25 |
| `test_drag_render.py` / `test_minimize.py` | ALL PASS |
| `test_resolution.py` / `test_iso_boot.py` | 9/9、12/12 |

唯一发布 ISO：`/workspace/项目/loongos/iso/LoongOS-71.0-smp.iso`（27,910,144 B），MD5 `3dc8c34724b6015fa04161d98ed3bca0`。

## 五、关键问题与修复

驱动层 Rust 化首次接入时触发 EL1 数据中止，ISO 冒烟 9/12。通过原始串口日志的 `FAR_EL1 = 0x0000401000000000` 直接定位到 `rust/virtio_rng.rs` 的 `PCI_ECAM_BASE` 十六进制分组笔误（误写 `0x4010_0000_0000`，应为 `0x40_1000_0000`），同时修正 MMIO 地址上界 `0x8000_0000_0000` → `0x80_0000_0000`。修正后逐项比对 C/Rust 全部十六进制常量，行为基线逐字恢复、ISO 冒烟 12/12。

## 六、剩余 C 代码与边界

当前 `KERN_SRCS` 尚有 29 个 C 文件 26,088 行，按「不破坏逐字基线与 4KB 对齐布局」原则暂留：

| 类别 | 规模 | 暂留原因 |
|---|---:|---|
| `kernel.c` | 7,483 | 命令表、启动日志逐字基线、84 处系统寄存器/异常帧汇编 |
| `macdesktop.c` / `desktop.c` / `gfx.c` | 6,918 | 强耦合 framebuffer、18,181 行 CJK 字库、鼠标与 C 回调；仅适合抽纯计算热点 |
| 其余驱动（virtio-scsi/gpu/input/blk/net、nvme、e1000、rtl8139、usb_kbd、pci、nic、blkdev） | 约 6,600 | 可沿用 `rust/arch.rs` 逐驱动迁移，但每块需单独做 QEMU 设备回归与 `.bss`/`.data` 4KB 对齐核验 |
| `smp.c` / `boot.S` / `uefi_stub.c` | 1,833 | EL0 异常帧寄存器约定、启动汇编、UEFI ABI |
| `crypto.c` / `browser.c` / `net.c` / `tcp.c` / `fs.c` / `gfxterm.c` / `imgdec.c` | 约 4,400 | SHA-NI 硬件内联汇编、HTTP/HTML 解析与 `fs`/`net`/`stb_image` 深度耦合，建议分批抽离 |

同时保留既有红线：不做 `.img` ROM；NAS `loongos/iso/` 仅一份 ISO；`golden_behavior.txt` 逐字一致；Rust 不提速，收益集中在内存安全与可维护性。

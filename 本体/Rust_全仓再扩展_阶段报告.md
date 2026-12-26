# LoongOS 71.0-smp · Rust 全仓再审查与再扩展阶段报告

## 一、目标与结论

按「全面审查全部代码，能用 Rust 优化的全部用 Rust 优化」的要求，对当前 `KERN_SRCS` 的 27 个 C 文件、头文件内联逻辑、宿主测试与第三方目录逐块做了可迁移性审查。结论：

- **本轮新增迁入 4 个模块**：路径纯函数 `path.h` → `rust/path.rs`、SHA-256/迭代哈希/常量时间比较 `crypto.c` → `rust/crypto.rs`、最小 TCP 状态机 `tcp.c` → `rust/tcp.rs`、最小网络栈 `net.c` → `rust/net.rs`。
- 统一 crate `rust/lib.rs` 现含 **18 个 Rust 模块 + crate 根（19 个 `.rs`，6,320 行 Rust）**，C 对照基线全部保留在 `rust/baseline/`（共 15 份、4,673 行）。
- 本轮移除内核 C 编译单元 3 个（`crypto.c` 328 行、`tcp.c` 419 行、`net.c` 716 行），并把 `path.h` 的 `path_join/path_parent` 改为 Rust 导出（`-DLOONGOS_PATH_RUST`，头文件保留 C inline 作为差分基线）。
- 头文件/ABI 契约、日志文案、磁盘/网络字节序、行为黄金基线均逐字保持不变；内核上界余量 **974,848 B（952.0 KB，充裕 OK）**。
- 其余 C 代码按「风险 / 第三方 / 强耦合 / 需专项设备回归」在第六节逐项说明边界，不以牺牲逐字基线与稳定性换取 Rust 占比数字。

## 二、本轮迁移清单

| 模块 | 迁移前（C 基线） | 迁移后（Rust） | 关键等价性/安全点 | 验收方式 |
|---|---:|---:|---|---|
| 路径拼接 / 取父目录 | `path.h` 内联 72 行 | `rust/path.rs` 55 行 | `cap<=0`/空指针、超 cap 不写任何字节、`out==parent` 自拷贝安全、根路径 `/` 特例 | `test_path_host.c` 差分（C inline vs Rust） |
| SHA-256 / 迭代哈希 / hex / 常量时间比较 | `crypto.c` 328 行 | `rust/crypto.rs` 313 行 | ARMv8 SHA2 指令经 `ID_AA64ISAR0_EL1.SHA2` 运行时探测 + 软硬自检；软路径全 `wrapping_add` 复刻 C 溢出；`ct_memeq` 用 volatile + black_box 防短路 | `test_crypto.c` 16/16 KAT、`test_crypto_diff.c` 773 行差分 |
| 最小 TCP 状态机 | `tcp.c` 419 行 | `rust/tcp.rs` 442 行 | 校验和、序列号回绕比较、306 常量/超时计算、重传 6 次、被动打开、乱序/重复段回 ACK、接收窗口归一化逐分支对齐 | `test_tcpbuf_host.c` 6/6、`test_tcp_flow.c` 主动/被动/超时重传全轨迹差分 |
| 最小网络栈（ARP/IPv4/ICMP/UDP/DHCP/DNS） | `net.c` 716 行 | `rust/net.rs` 848 行 | 校验和、分片丢弃、ARP 轮转缓存、DHCP option 解析越界检查、DNS xid/超时重试；全局状态符号按 C 布局导出供测试读取；中文提示逐字节一致 | `test_net_host.c` 52/52 差分（T1~T9） |

本轮合计迁入 **约 1,535 行 C 逻辑**（另含 `path.h` 内联路径函数），Rust 新增 1,658 行；累计 C 对照基线约 4,700 行。相比上一轮（15 个 `.rs`、4,654 行、12 组差分守卫），Rust 行数增至 6,320 行（+36%），差分守卫增至 **17 组**。

## 三、构建链与守卫

- `build.sh`：`KERN_SRCS` 移除 `crypto.c/tcp.c/net.c`，删除已无对象的 `crypto.c` 特殊编译分支；`CFLAGS` 新增 `-DLOONGOS_PATH_RUST`；Rust 静态库仍由 `rust/build_rust.sh` 产出并在链接行追加。
- `rust/lib.rs`：`KernelCell<T>` 加 `#[repr(transparent)]` 保证 C 侧 extern 变量布局与符号可见；新增 `path/crypto/tcp/net` 四个模块。
- `rust/host_stubs.c`：补充 `cnt_read/cnt_freq/net_my_ip/ip_send_tcp/net_poll`（TCP 宿主依赖）与 `nic_* / tcp_rx / tcp_tick`（网络栈宿主依赖）弱桩。
- 测试分支：`test_tcpbuf_host.c` / `test_tcp_flow.c` 支持 `-DTCP_HOST_RUST`；`test_net_host.c` 新增 `-DNET_HOST_RUST`（本地补齐类型/协议常量与仅测试用 `arp_lookup` 读取导出的 `g_arp`）；`test_path_host.c` 走 `-DLOONGOS_PATH_RUST`。
- `rust/build_rust.sh`：新增 5 条差分/单测守卫（path、crypto_diff、tcpbuf、tcpflow、net），每轮构建强制运行 **17 组宿主单测 + 17 组 C vs Rust 逐字节差分**，任一输出不同即 fail fast。
- 认证工具 `gen_authhash.c` 的编译说明同步改指向 `rust/baseline/crypto.c`，`./gen_authhash -c` 复验一致。

## 四、验收结果

| 检查项 | 结果 |
|---|---|
| `sh build.sh`（含 Rust 构建 + 17 组守卫） | PASS；内核上界余量 **974,848 B**，相对基线 -16,384 B，余量等级充裕 |
| `test_behavior.py --compare golden_behavior.txt` | 启动日志 + 29 条命令输出逐字一致 |
| `test_nic.py` | 全部通过（8 张网卡 / 4 型号逐卡 DHCP + ping，切卡与重 DHCP 正常） |
| `test_browser.py` | **53/53**（HTTP/HTTPS/下载/重定向/错误页全部通过） |
| `test_office.py` | **48/48** |
| `test_stage4_fs.py` | **28/28** |
| `test_boot_desktop.py` | **4/4** |
| `test_iso_boot.py` | **12/12**，ISO 冒烟全部通过 |
| `gen_authhash -c` | authhash OK |

最新发布 ISO：`/workspace/项目/loongos/iso/LoongOS-71.0-smp.iso`（27,176,960 字节，MD5 `d66f5911f3630e86984db0090f11a0b4`）。

## 五、审查方法与安全边界

1. **先审后迁**：按「外部输入暴露 × 内存安全收益 × 回归成本」排序。`crypto`（登录口令 KDF、安全关键）、`net/tcp`（不可信网络字节与历史接收缓冲覆盖 bug）、`path`（安全审计 H1 拼接越界来源）优先。
2. **逐字节等价**：每个模块先在 `rust/baseline/` 保留原 C，再写确定性宿主差分用例；Rust 复刻 C 的无符号回绕、序列号比较、超时算术与错误分支，输出日志/状态表完全一致。
3. **硬件路径不降级**：`crypto.rs` 保留 ARMv8 Crypto Extensions 加速路径，运行时探测 + 自检失败回退软实现；QEMU TCG 下行为基线与 KAT 均通过。
4. **不碰红线**：不做 `.img` 镜像 ROM；不改 `golden_behavior.txt`；新增诊断符号不进入 `help`/菜单；不破坏 4KB 对齐与 `bss_budget` 守卫。

## 六、剩余 C 代码与不迁/缓迁边界

当前 `KERN_SRCS` 仍有 27 个 C 文件、27,364 行。逐项审查结论：

| 文件/类别 | 行数 | 本轮结论与原因 |
|---|---:|---|
| `kernel.c` | 7,578 | 命令表、启动日志逐字基线、异常帧/系统寄存器内联汇编与 shell 分发；局部抽纯函数收益低且牵动黄金基线，维持 C |
| `macdesktop.c` / `desktop.c` / `gfx.c` | 7,892 | 与 framebuffer、1247 字形库、鼠标回调、窗口绘制热路径强耦合；双桌面几何/窗口状态内核已在 Rust，本轮桌面回归全过，图形热路径后续需逐帧像素比对再评估 |
| `gfxterm.c` | 350 | 终端历史/输入状态机本身不复杂，但绘制、shell 补全/分发均回调 C 全局；独立迁移需新增整套图形桩与交互回归，列为下一批候选 |
| `browser.c` | 1,370 | URL/HTML/HTTP、TLS 会话、下载落盘与 UI 混在一个编译单元；`test_browser.py` 53 项覆盖，提取解析器需新建宿主差分框架，列为下一批候选 |
| `office.c` | 1,532 | Writer/Sheet/Slides 状态、绘制与求值器/CSV 解析交织；求值器仅 150 行且依赖静态单元格表，整体迁移成本高于收益，列为下一批候选 |
| `fs.c` | 1,000 | 磁盘/内存盘布局、superblock/位图/inode 指针强转与块缓存；已有 `test_fs_host.c`，但迁移必须冻结磁盘格式并重跑安装/持久化全链路，单独立项更稳 |
| 驱动层（`virtio_scsi/nvme/usb_kbd/virtio_input/virtio_gpu/virtio_blk*/virtio_net/e1000/rtl8139/nic/blkdev/pci`） | 约 6,300 | MMIO/DMA/PCI 强硬件时序，需逐设备 QEMU 回归与 4KB 对齐核验；已有 `virtio_rng.rs` 试点与 `arch.rs` MMIO 边界，适合按驱动逐个迁移 |
| `mm.c` / `smp.c` / `uefi_stub.c` | 1,759 | 页表/物理页分配、AP 启动与自旋、UEFI PE stub ABI；错误代价为静默全废或不开机，保持 C |
| `imgdec.c` + `tls/`（mbedTLS、stb_image） | 100 + 第三方 | 第三方解码/TLS 库保持上游 C；薄包装迁移无安全或性能收益 |
| `libc_min.c` / `rtc.c` / `deskextra.c` | 172 | `rtc`/`deskextra` 核心已分别在 `rust/rtc.rs`、`rust/deskextra.rs`，剩余仅 MMIO/截图 C 薄门面；`libc_min` 为 freestanding 底座，保持最小编译单元更安全 |

后续建议优先级：`gfxterm.c` → `browser.c` 纯解析层 → `office.c` 求值/CSV → 驱动逐个迁移 → `fs.c`。

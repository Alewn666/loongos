# 🐉 灵珑系统 · LoongOS（纯自研内核版）

![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)
![C](https://img.shields.io/badge/C-AArch64%20%E8%A3%B8%E6%9C%BA-00599C?logo=c&logoColor=white)
![Release](https://img.shields.io/github/v/release/Alewn666/loongos?label=release)
![QEMU](https://img.shields.io/badge/%E8%BF%90%E8%A1%8C-QEMU%20virt%20%7C%20%E6%89%8B%E6%9C%BA-6DA9C7)

> 一个从 `boot.S` 第一行开始手写的 64 位 ARM 操作系统：没有借用现成内核，自己实现 GIC 中断（v2/v3 运行时探测）、调度、文件系统、ELF 加载、xHCI 多设备 HID、NVMe / virtio 磁盘与网卡、TCP，最后能在 QEMU 里开机、**默认进图形桌面**、用鼠标操作、在窗口里敲命令装系统——甚至装进安卓手机跑。

这不是 Linux 发行版，也不是教学用的玩具 demo。它是一套完整可启动的裸机内核：UEFI 从 `BOOTAA64.EFI` 接手，汇编入口建好页表跳进 `kernel.c`，之后 GICv2/v3 自适应中断、10Hz 时钟节拍、抢占调度、帧缓冲中英文点阵、渐变壁纸与多窗口桌面、USB 键盘/鼠标/平板、自带文件系统、原生 NVMe 驱动、用户态 ELF 程序，全部由仓库里的 C 和汇编代码提供。

`loongos` 与 [linglum-linux](https://github.com/Alewn666/linglum-linux) 是同一个「灵珑系统」的两条技术路线：那条用 Linux 内核 + BusyBox，这条连内核一起自己写，互不替代。

## 已经跑起来的能力

| 子系统 | 实现位置 | 状态 |
| --- | --- | --- |
| 启动与页表 | `boot.S` / `uefi_stub.c` / `linker.ld` / `BOOTAA64.EFI` | UEFI 引导 + 自研 PE stub；ISO El Torito 卷内 `\payload.img` 承载内核 |
| 中断与调度 | `kernel.c` / `smp.c` | GICv2/v3 运行时探测（读 PIDR2）、10Hz tick、抢占式多任务；SMP 代码已具备但**默认关闭**（见「诚实的边界」） |
| 显示 | `kernel.c` / `font8x16.h` / `font_cjk.h` / `gfx.c` | 8×16 英文 + 16×16 中文点阵；UEFI GOP **或** QEMU ramfb（裸 ELF 启动经 fw_cfg DMA 自建 800×600 显示底座）；**启动可配多分辨率**（`-fw_cfg name=opt/loongos.res,string=1280x720`，白名单预设最高 2560×1440，桌面/经典桌面自适应；默认仍 800×600）；渐变壁纸、顶栏、任务栏时钟、脏矩形重画 |
| 输入 | `rust/keyboard.rs` / `usb_kbd.c` / `virtio_input.c` / `kernel.c` | xHCI **多设备** HID：boot 键盘(8B) + 相对鼠标(4B) + 绝对平板(6B) 可同挂一个控制器；**键盘核心已 Rust 化**（统一 HID/virtio 键码、修饰/CapsLock/NumLock、小键盘、导航/功能键、自动重复 500ms/40ms、Ctrl+Shift+F1 退出 / F12 截图）；`kbd_ev_next` 语义按键事件层解析 ESC/CSI/SS3（串口 shell 仍走原字节流） |
| Safari 浏览器 | `browser.c` / `browser.h` / `macdesktop.c` / `rust/net.rs` | macOS 桌面的 Safari 已是**可用水准的轻量 Web 浏览器**：HTTP/1.0 GET + DNS + 302 重定向 + Content-Type 判定、轻量 HTML 渲染、超链接点击/悬停状态栏、历史后退/前进、方向键滚动、本地文件与目录列表；**下载**：工具栏按钮 / Ctrl+S 下载当前页，二进制链接点击自动下载，`/home/downloads` 面板可查看/打开下载文件，命令行 `wget <url> [路径]`，流式写盘单文件上限 512KB；不支持 HTTPS/JS/CSS/表单/Cookie，单页上限 64KB |
| 图形桌面 | `gfx.c` / `gfx.h` / `gfx_draw_h` / `desktop.c` | 裁剪 / 命中 / z 序 / 脏矩形纯函数层 + **注册表驱动 App 框架**（多窗口 / 单实例 / 级联开窗 / 拖标题栏 / 点 × 关闭 / **窗口最小化（标题栏按钮收起，任务栏点击恢复或切换）** / **窗口缩放（拖右下角手柄，第四十九轮）** / 任务栏均分切换）；**开始按钮 = 真正 App 启动器**（点开列出 11 个 App + 关机/重启，点应用即开窗）；内置 **终端 / 安装系统 / 系统信息 / 图形演示 / 操作说明 / 计算器 / 系统监视器 / 设置 / 关于 / 文件管理器 / 文本编辑器**，安装系统向导（二次确认，10 秒超时自动撤销） |
| 桌面手感 P3 | `desktop.c` / `kernel.c` / `gfxterm.c` / `gfx_draw.h` | 去掉主循环 `wfi`（改连续轮询 + 硬件计数器 60fps 帧节流），键鼠输入不再排队等 100ms 拍子；按钮**边沿事件队列**保证极短快速点击 / 短拖拽不丢；**白色闪烁插入光标**（打字后常亮 500ms，之后 500ms 亮/灭） |
| 星办公（LoongOffice） | `office.c` / `office.h` / `desktop.c` / `macdesktop.c` / `fs.c` / `font_cjk.h` | 类 Office/WPS 的**三件套骨架**：一个窗口内「文字 / 表格 / 演示」三标签。Writer 多行 UTF-8 文本编辑与文件存取（`/home/office_writer.txt`）；Sheet 6×8 网格 + 公式栏（整数四则/括号/单元格引用/`SUM` 区间、循环与除零保护）+ CSV 存取（`/home/office_sheet.csv`）；Slides 3 页演示 + 缩略图 + 16:9 画布 + 全屏放映。macOS Dock 常驻、经典桌面开始菜单双入口 |
| 鼠标校准 | `kernel.c` / `desktop.c` | VNC 客户端送坐标带固定偏移时，`开始菜单 → 鼠标校准` 点靶心自动补偿；`mousecal` 命令查询/手设/清零，偏移存 `/etc/mousecal`，装盘重启仍生效 |
| 图形终端 | `gfxterm.c` | 窗口内可跑**全部** shell 命令（含 `install yes`）；`uart_putc` 输出捕获进 12KB 历史缓冲，中英混排、UTF-8 输入、退格、滚轮翻页、白色闪烁光标 |
| 文件进出通道 | `b64.h` / `kernel.c` / `test_b64_io.py` | `b64out <路径>` 把文件编成 76 字符折行的 base64 纯文本（复制即可带出系统），`b64in <路径>` 逐行粘贴还原成文件；任意字节 / UTF-8 中文均可往返。**第四十八轮起不再有 4KB 上限**——流式写盘，容量由文件系统决定（≈2MB）；带 `BEGIN/END` 帧标记校验总字节数，失败时目标文件原封不动；输入溢出检测、非法输入拒绝 |
| 文件系统 | `fs.c` | 自带 fs，内存盘 / 磁盘持久化 |
| 用户程序 | `kernel.c` / `user/*.c` | ELF 加载与 `run`；`write` / `open` / `read` / `close` / `lseek` / `exit` 等系统调用（`svc #0`）；`hello` `cat` `args` `bad` `hang` 五个样例 |
| 存储 | `virtio_blk.c` / `virtio_blk_legacy.c` / `virtio_scsi.c` / `nvme.c` / `pci.c` | virtio-blk modern/legacy 双路径；**原生 NVMe**（Admin/IO SQ-CQ、PRP、CC/CSTS、Identify），`install yes` 装盘后重启文件仍在；virtio-scsi transitional 因 64 位 BAR 风险主动放弃 |
| 随机数 | `virtio_rng.c` | virtio-rng 设备识别与就绪（UEFI 5 拓扑回归覆盖） |
| 网络 | `virtio_net.c` / `rust/net.rs` / `rust/tcp.rs` / `rust/smb.rs` / `smb_glue.c` | virtio-net + TCP 协议栈（最小网络栈/TCP 状态机已 Rust 化）；**SMB2/SMB3 客户端**（NTLMv2 认证、HMAC-SHA256/AES-CMAC 签名、SMB 2.0.2~3.1.1，`smb` 命令 + `/smb` 只读 VFS 挂载） |
| 加密 | `rust/crypto.rs` / `test_crypto.c` / `test_crypto_diff.c` | 登录口令校验与哈希（SHA-256 含 ARMv8 SHA2 加速与软硬自检） |
| 安装 | `build_iso.sh` / `build_image.sh` | 生成可写入硬盘的 ISO 与磁盘镜像；五方 md5 校验保证 ISO 内嵌内核与源码构建一致 |
| 内核接口 | `loongos.h` | 跨模块声明的唯一事实来源；收敛散落在各 `.c` 的 127 处重复 `extern`，修掉类型漂移与幽灵声明 |
| 块设备抽象 | `blkdev.h` / `blkdev.c` | `struct blkdev_ops` + `blk_drivers[]` 统一优先级表；新增驱动只改 3 处，不再动 `kernel.c` |
| 资源调配 R | `kernel.c` / `desktop.c` / `test_resource_live.py` | 硬件唤醒频率与 `tick`(恒10Hz) 按 cycle 解耦；桌面空闲 `wfi` + 自适应调频（1000/250/120Hz），宿主 CPU **50%→0.6%**；`res` 命令看资源账 |
| 电源管理 | `kernel.c` / `desktop.c` / `test_power.py` | 自研 EL1 内核无 ACPI/guest-agent，收不到虚拟机管理器的电源键；改用 **PSCI** `SYSTEM_OFF(0x84000008)` / `SYSTEM_RESET(0x84000009)` 主动触发，先于 `ID_AA64PFR0_EL1` 探测 conduit（HVC 优先、SMC 兜底、无则优雅返回）；`poweroff`/`shutdown`/`halt`/`reboot` 命令 + 桌面「关机/重启」按钮，等价管理器电源操作 |
| 构建与空间守卫 | `build.sh` / `bss_budget.txt` | `KERN_SRCS` 单一编译单元来源 + 未登记源文件守卫 + 分段预算/上界余量 + fw_cfg DMA 缓冲**段归属 + 地址≥镜像起点**守卫 |
| 真实画面判据 | `test_framebuffer.py` | 直接对 QEMU screendump 做像素级判定（尺寸 800×600 / 颜色数 / 非背景占比），杜绝「串口一切正常但屏幕全黑」的静默假绿 |

## 内核结构优化（2026-11-10）：为后续功能铺路，功能零变化

这一轮**不改任何功能**，只把内核「地基」整理成能继续往上长东西的样子。方法是先固化两份基线，再分四阶段重构，每阶段都用基线证明行为没变：

| 阶段 | 改动 | 「功能不变」的证据 |
| --- | --- | --- |
| 基线 | `golden_behavior.txt`（启动日志 + 29 条命令逐字）+ `kernel.elf` md5 `072bbda9…` | 连续两次采集一致 |
| 一 · 结构解耦 | 新建 `loongos.h` 作跨模块声明唯一来源，删 127 处重复 `extern`；`build.sh` 收敛为 `KERN_SRCS` 单一来源 + 未登记源文件守卫 | 重构后 `kernel.elf` md5 仍为 `072bbda9…`，**逐字节不变** |
| 二 · 块设备抽象 | 新建 `blkdev.h/.c`，virtio-blk / virtio-scsi / NVMe 各导出 `xxx_ops`，`blk_drivers[]` 统一优先级，`vb_*` 保留兼容门面 | 行为基线逐字一致；NVMe 装盘 / UEFI 5 拓扑 / 桌面 / EL0 全通过 |
| 三 · 空间预算 | 定位 BSS 余量 8→4 KB 的根因（`.bss` 内 4 KB 对齐缓冲被一个 4 B 标志顶后一页，是链接对齐碎片、非泄漏）；`build.sh` 增分段预算表 + 三级阈值 + 团队基线 delta | 注入 20 KB 静态缓冲，守卫 fail fast 拦下越界；`kernel.elf` md5 不变 |
| 四 · 交付 | 全套回归 9/9、ISO 重建（内嵌内核五方 md5 一致）、文档与仓库同步 | — |

新增一个块设备驱动（AHCI / USB 存储 / virtio 新类型）现在只需三步：**导出 `xxx_ops` → `blk_drivers[]` 加一项 → `build.sh` 登记 `.c`**，`kernel.c` 和各既有驱动一行都不用改；以前要同时改 5 个门面函数 + 启动探测链 + 类型判断共 7 处，漏一处就「认得到盘但读不了」。

关于上界余量为什么是 4 KB、它会不会悄悄越界、后续真要更多空间怎么扩，见 [内核空间预算与扩容指引](本体/docs/内核空间预算与扩容指引.md)。

## 桌面手感优化 P3（2026-11-10）：像 Windows / 带 GUI 的 Linux

针对真机反馈「鼠标滑动不跟手、点击像点不准、键盘输入有延迟、想要一个闪烁光标」，把桌面从 **10Hz 节拍驱动**改成**输入即时驱动**。三项改动共用同一个根因修复：

| 改动 | 旧行为 | 新行为 |
| --- | --- | --- |
| **主循环去 `wfi`** | 整机只使能 UART(33)/TIMER(30) 两个 IRQ，xHCI 无中断；`wfi` 只能被 10Hz timer 唤醒 → 键鼠事件排队 **0~100ms**，画面 10fps | 连续 `usb_kbd_poll()` 收割，有输入立即 `gfx_present()`；空闲用 `cntpct_el0` 硬件计数器做 **60fps 帧节流**驱动闪烁与时钟；原 10Hz 任务按 `tick` 变化执行，语义不变 |
| **按钮边沿事件队列** | 每轮取「合并按钮状态快照」与上次比较得 pressed/released，一拍内「按下+松开」被吞 → 快速点击、短拖拽偶发失灵 | `mouse_feed_*` 把每次按钮状态变化压入 32 槽环形队列，`mouse_pop_btn()` 逐事件分派，坐标仍读最新值（滑动连续） |
| **白色闪烁插入光标** | 8×16 青绿实心方块、常亮、非白 | 共用绘图层 `gfx_draw_caret()` 画白色方块；打字重置亮相位（500ms 常亮），之后 500ms 亮/灭；相位切换只脏输入行 22px，不重绘 64 行历史 |

**「输入即时化」的量化证据**（`test_desktop_p3.py`，同一套用例跑 P3 前/后内核）：极短快速点击的菜单区域差异从 **0.006（边沿被吞）→ 0.936（菜单打开）**，白色光标闪烁从 **0.000（恒亮）→ 0.267（在闪）**；纯移动跟随与键盘回显两版都 PASS（功能不回归）。键鼠走同一 `usb_kbd_poll()` 收割路径与同一主循环，边沿不丢的结论对键盘同样成立。

> 关于「测延迟」的诚实说明：QMP `input-send-event` / `sendkey` 是异步注入（自带 60ms~数百 ms 抖动），`screendump` 又会在 60fps 局部重绘下抓到半帧，**测试通道测不了内核微秒级延迟**。所以「输入即时化」用确定性的边沿事件判据（T2）证明，不靠「发完立刻截屏」这类不可复现的数字；架构层根因与修复见 `desktop.c` 主循环注释。

闪烁光标是**共用绘图层能力**，同时同步到 X86 分支：`x86/desktop_x86.c` 用 PIT `g_ticks`(100Hz) 驱动同一 `gfx_draw_caret()`，`x86/test_x86_blink.py` 实测相邻帧差异 0.205（在闪），X86 端到端 6/6 全通过。

## 系统资源调配优化 R（2026-11-11）：从「忙等烧一核」到「事件驱动休眠」

P3 把输入延迟修好了，但代价是桌面主循环 `yield` 忙等、**占满一整核**（实测宿主 CPU 50%）。本轮在**不改任何用户可见功能**的前提下，把 CPU、时钟、内存三类资源的调配系统化整理。

### 1. CPU：50.0% → 0.6%（宿主侧 `/proc` jiffies 实测，约 83 倍）

| | 旧（P3 忙等） | 新（R 轮事件驱动） |
| --- | --- | --- |
| 空闲 | 全速轮询 `yield`，占满 CPU0 | 空闲 `wfi` 真正睡眠，被唤醒 IRQ 叫醒即 `poll` |
| 有输入 | 全速 | **仍全速不睡**，P3 跟手感原样保留 |
| 唤醒节奏 | 只有 10Hz timer | 按负载自适应：活跃 1000Hz / 短闲 250Hz / 久静 120Hz |
| 宿主 CPU | **50.0%** | **0.6%**（DEEP 档） |

关键设计：**硬件唤醒频率与软件 `tick` 分频解耦**。`tick` 被 fs mtime、EL0 看门狗、task1 心跳、抢占轮转、桌面时钟/超时写死成 10Hz，不能提频；现在它由 `cntpct_el0` 的真实 cycle 结算（恒 10Hz、自动补拍），硬件 timer 可以独立跑 120~1000Hz 只负责把 CPU 从 `wfi` 叫醒。桌面期间 `g_desktop_active=1` 抑制抢占轮转（否则 `wfi` 醒来会被切到 worker 卡 100ms，正是 P3 当初去掉 `wfi` 的深层原因）。

> 三个实测踩坑（都写进代码注释）：① 用「每 N 次 IRQ 才 tick++」分频在 QEMU TCG 下会让 tick 漂移（设定 1000Hz 实际只触发 ~558Hz）→ 改用 cycle 结算；② `cntpct_el0` 虚拟时间 ≠ 墙钟，空闲计时改用 `tick`；③ 空闲起点只认**真实键鼠事件** `real_input`，若复用被闪烁/时钟污染的 `input` 会永远降不到 DEEP 档。

### 2. 内存：DMA 缓冲段归属守卫 + 「真实画面」判据（含一次重要勘误）

上一轮（P3）把图形启动挂死归因为「fw_cfg DMA 缓冲必须留在 `.data`」，加了段归属守卫。本轮一开始想把地址**钉到固定物理页 `0x4007E000`** 以彻底解耦浮动段链，7 组实验用「串口出现『图形桌面已就绪』/『fwcfg ramfb 已配置』」当成功判据，一度以为成功。

**但这是一次「串口假绿」**：那两句日志是内核无条件打印的，QEMU 的 fw_cfg DMA 其实没建立 ramfb surface（固定地址落在内核加载起点 `0x40080000` 之前的低 RAM / loader-DTB 暂存区），`screendump` 恒为 **640×480 纯黑**。全套图形回归里 P2/P2.1/P2.2 因「画面差异全 0.000」而红，却没有任何一个测试直接说「屏幕是黑的」。用**真实画面**重做 A/B 才看清：静态数组 `.data`（`0x400ae480`）→ 800×600 彩色桌面；固定低地址 → 黑屏。

最终方案（比固定地址约定稳健）：**保持静态数组 `.data`（显式 `={1}` 落 PROGBITS，让 QEMU 加载器实际把该 RAM 页纳入镜像）**，不引入新段/宏；`build.sh` 守卫校验两符号段类型 `d/D` 且绝对地址 ≥ `0x40080000`（镜像内已映射 RAM，禁止退回 `.bss` 或改绝对地址宏）；并新增 `test_framebuffer.py`，**每次回归直接用 screendump 做像素级判定**（尺寸必须 800×600、颜色数 >16、非背景占比 >1%），用行为测试兜底「新增代码后 `.data` 平移是否仍出画面」，而不是靠脆弱的地址约定。`diag_res.py` 可在图形链路异常时读 guest 计数判定「wfi 是真省电还是睡死」。

### 3. 可观测性：`res` 命令 + 在线验证

串口敲 `res` 打印系统资源账（软件 tick / 当前唤醒档位 / 分频 / 桌面态 / TIMER IRQ 累计 / wfi 命中 / 内核上界余量 / SMP 在线核）。刻意**不写进 `help` 文本、不进基线命令集**，保行为基线逐字一致。

`test_resource_live.py` 用 QMP 直接读 guest 内存，在线验证：桌面态=1、TIMER IRQ 与 wfi 命中持续增长（证明**省电不是靠冻住画面**）、自适应降到 DEEP 120Hz、tick 恒 10Hz（3.2s 精确 +32）——全部 ALL PASS。`test_idle_cpu.py` 用宿主 `/proc/<qemu-pid>/task/*/stat` 的 jiffies 测 CPU 时间，guest 无法伪造。

> 诚实边界：CPU 数字来自 QEMU TCG 沙箱，真机 KVM 下 `wfi`/timer 语义更接近硬件，降幅方向一致但绝对值不同；xHCI 仍是纯轮询（未加 MSI 中断），高频唤醒是为此付出的固定小成本；本轮未做内存池 / 动态分配 / SMP 主逻辑分工，静态预算模型不变。

## 从源码到开机

构建脚本做的事很直接：先把用户程序编成独立 ELF，用 `objcopy` 嵌成 blob，再和内核各编译单元一起链成 `kernel.elf`。

```bash
cd 本体
sh build.sh                # 需要 aarch64-linux-gnu- 工具链；内含内核空间预算守卫
                           # （每次构建打印各段大小与上界余量，见 docs/内核空间预算与扩容指引.md）
sh run.sh                  # 最简：纯串口，QEMU virt (gic-version=2, cortex-a57, 128MB)
                           # 退出：Ctrl+A 松开，再按 X

sh make_disk.sh disk.img 8 # 生成带 LoongOS 数据分区(0x99)的 8MB 磁盘镜像
sh run_full.sh             # 满配：virtio-blk 磁盘 + ramfb 图形 + virtio-net 网卡
                           # VNC 客户端连 127.0.0.1:5901 看 800x600 屏幕
```

**有帧缓冲时开机默认直接进图形桌面**（UEFI GOP、QEMU ramfb 或真机显卡）：鼠标点击 / 拖标题栏 / 点开始菜单，终端窗口里可以直接敲命令，包括 `install yes` 装系统。**按 `Ctrl+Shift+F1` 返回串口终端**，在终端敲 `desktop` 可再次进入桌面。

串口一旦有输入，桌面会自动让位且**不消费**该字符，原样交给 shell——纯串口启动（`run.sh`，无 GOP）因此优雅降级成命令行，出现 `> ` 提示符。`help` 列出全部内置命令：`ls /`、`cat`、`write`、`touch` / `mv` / `stat`、管道 `|`（可接 `wc` / `grep` / `head`）、重定向 `>` 与 `<`、`su demo` 切换用户（口令见 `docs`）都可以试。中文可以直接从串口输入并写入文件。文件进出用 `b64out <路径>` 导出成可复制的 base64 文本、`b64in <路径>` 粘贴还原（第四十八轮起无 4KB 上限，容量由文件系统决定；建议在串口终端操作，详见「诚实的边界」）。

满配启动时，空白数据分区会首次自动格式化并挂载（日志里有 `MOUNTED-DISK`），之后写进 `/home` 的文件关机再开仍在；`ping 10.0.2.2 3` 前先敲 `net` 让 DHCP 拿地址。联网常用命令：`net`、`net dhcp`、`ifconfig`、`ping <ip>`、`tcp get <ip> <端口>`，静态兜底 `net static <ip> [mask] [gw]`。

## 下载可安装 ISO

仓库按 `.gitignore` 不存 `*.iso`，最新可安装镜像在 [Releases](https://github.com/Alewn666/loongos/releases) 分发（附 `loongos.iso.md5`）。ISO 内含 UEFI 引导卷、`payload.img` 与 `kernel.elf`，用 `-cdrom loongos.iso` 从 AAVMF 启动后敲 `install yes` 即可装盘。

> 在 NAS 虚拟机里安装时，目标盘请挂 **VirtIO Block / VirtIO SCSI / NVMe** 之一；如果 `install` 报 `FAIL no-disk` 且 `scsi` 输出 `rc=1 present=0`，说明 VM 没挂内核认得的硬盘，或挂的是 SATA/AHCI。
>
> ⚠️ **旧 ISO 会导致装不上**：早期版本只扫 bus0 上的一级桥，日志特征是 `扫描总线数=2 / 没找到 virtio-scsi 设备`；新版已改为多级桥 BFS（真机同构拓扑实测 `扫描总线数=5`、识别桥后 bus4 的控制器）。如果 VM 的 CD-ROM 还指向旧的 `loongos-kvmfix.iso`，请改成本页的 `loongos.iso`——QEMU 已打开的文件句柄即使文件被删仍有效，会让人误以为「已经在跑新系统」。

## 在安卓手机上跑（附运行说明）

手机有引导锁、也没有裸机驱动，所以走的是 Termux + QEMU aarch64 虚拟机这条路：在 Termux 里装 `qemu-system-aarch64-headless`，把打包好的系统目录放进去，用 `start.sh` 启动，就能看到它真的开机、真的敲命令、真的存文件。

```bash
pkg install -y qemu-system-aarch64-headless tar
```

> ⚠️ `手机版/` 里只有 [说明.md](手机版/说明.md) 和一份修复记录——**运行所需的 `loongos-phone` 包（含 `start.sh`、`kernel.elf` 等）是构建产物，未纳入公开仓库**。请先按 `本体/build.sh` 构建内核，再照说明文档组装手机包；文档里记有演示登录账号。记得给 Termux 关掉电池优化。

## 桌面系统：从路线图到已落地

[桌面系统_架构与路线.md](本体/docs/桌面系统_架构与路线.md) 是早期对着代码写的五层架构与分期清单。P1（图形地基）与 P2（鼠标 + 图形化操作全部功能）现已落地，实际实现路径与早期设想略有不同——**没有引入 `kmalloc` 和独立进程**，全部是静态 BSS：

```
apps    开始菜单 / 安装向导 / 图形终端 / 系统信息 / 操作说明   ← 窗口内容（desktop.c 内）
wm      窗口池 / 焦点 / 拖拽 / z 序 / 命中分派                 ← desktop.c
gfx     裁剪栈 / fill / rect / line / text / damage            ← gfx.h + gfx.c（36 项宿主单测）
input   键盘 / 相对鼠标 / 绝对平板 / Ctrl+Shift+F1             ← usb_kbd.c 多设备 HID + kernel.c 输入桥
                                                                （P3：按钮边沿事件队列 + 连续轮询）
HAL     framebuffer(GOP/ramfb) │ USB xHCI │ 10Hz timer │ cntpct_el0 60fps 帧节流
```

- **P1 ✅**：渐变壁纸 + 顶栏 + 任务栏时钟、中英混排、脏矩形、开机默认进桌面、无 GOP 优雅降级。
- **P2 ✅**：三设备同挂枚举、鼠标指针、点击 / 拖拽 / 关闭 / z 序、开始菜单 11 项、安装向导、图形终端跑全部命令、退出键改为**仅 Ctrl+Shift+F1**。
- **P2.1 ✅**：鼠标固定偏移校准（点靶心自动补偿 + `mousecal` 命令 + 持久化）、virtio-scsi 放宽 ID 与失败自诊断。~~绝对/相对坐标源互斥~~（该做法已在 P2.2 撤销）。
- **P2.2 ✅**：修复 P2.1 引入的「相对鼠标不跟随」回归——去掉基于 `tick` 的 2 秒时间窗口，相对增量一律累加、纯按钮报告不动坐标；新增 `test_mousemove.py` 覆盖「只移动不点击」盲区；`mousecal` 增加绝对/相对输入源统计。
- **P3 ✅**：桌面手感全面优化（详见上方专章）——主循环去 `wfi` 改连续轮询 + 60fps 帧节流、按钮边沿事件队列、白色闪烁插入光标；新增 `test_desktop_p3.py` 做 P3 前/后量化对照，共用绘图层能力同步到 X86（`x86/test_x86_blink.py`）。
- **P3+ ✅（第三十四轮）**：开始按钮改造为真正的 **App 启动器**（`menu_build()` 动态生成 App 列表，点应用 `open_app()` 开窗）；落地完整 **GUI 应用生态**——注册表驱动 App 框架 + 11 个 App（终端 / 安装系统 / 系统信息 / 图形演示 / 操作说明 / 计算器 / 系统监视器 / 设置 / 关于 / 文件管理器 / 文本编辑器），文件管理器直连 `fs.h` 浏览目录、文本编辑器可编辑保存；新增 `test_launcher.py` 用 QMP 注入真实点击验证「点开始→菜单展开→点应用→窗口绘制」全链路。窗口缩放（第四十九轮右下角拖动手柄）与最小化（第三十五轮）已落地；待做：右键菜单、更换字库（见「诚实的边界」）。

实测截图见 [docs/screenshots/](本体/docs/screenshots/)，其中 [真机KVM_图形交互总览](本体/docs/screenshots/真机KVM_图形交互总览.png) 是第五十二轮在 aarch64 真机 `-enable-kvm -cpu host` 下由 `本体/test_kvm_graphic.py` 用 QMP 真实像素 + 注入交互跑出的六宫格证据（TCG 15/15 + KVM 15/15），数据见 `本体/docs/真机KVM_图形复验报告.json`；逐轮设计与排障记录见 `LOONGOS_DESKTOP_TODO.md` 与 `docs/检查与修复记录.md`。

## 测试是怎么推进的

这个内核按阶段加能力，测试也按阶段留了下来，改任何一处都能回归：

```bash
cd 本体
# 「功能不变」的两道基线（内核结构性优化后必跑）
python3 test_behavior.py --compare golden_behavior.txt   # 启动日志 + 29 条命令逐字比对
                                                        # build.sh 末尾自动打印内核空间预算表
python3 test_stage4_fs.py          # 文件系统            28/28
python3 test_stage5_qemu.py        # QEMU 启动            35/35
python3 test_stage5b_elf.py        # ELF 用户程序         33/33
python3 test_stage5c_cwd.py        # 工作目录             20/20
python3 test_stage5d_redirect.py   # 重定向               31/31
cc -Wall -Wextra -Werror test_wm_host.c -o /tmp/t && /tmp/t   # 图形纯函数 36/36
cc -Wall -Wextra test_net_host.c -o /tmp/n && /tmp/n           # 网络协议栈 52/52
python3 test_kbd.py                # USB 键盘
python3 test_scsi_install.py       # SCSI / 安装
python3 test_iso_boot.py           # ISO 引导
bash test_uefi.sh                  # UEFI 5 拓扑：scsi 桥 / NVMe / virtio-rng / 综合
python3 test_nvme_install.py       # NVMe 装盘 → MOUNTED-DISK → 重启文件仍在  ALL PASS
python3 test_desktop_p2.py         # 桌面 P2 端到端 8/8：QMP 注入鼠标点击/拖拽、
                                   # Ctrl+Shift+F1，screendump 抓图比对
python3 test_mousecal.py           # 鼠标校准：串口命令/持久化 + 图形点靶心对齐
python3 test_mousemove.py          # 只移动不点击：绝对/相对坐标下光标实时跟随（P2.2）
python3 test_desktop_p3.py         # P3 手感验收：快速点击边沿 / 白色闪烁光标 /
                                   # 纯移动跟随 / 键盘回显（可指定 KERNEL= 跑 P3 前后对照）
bash test_drivers.sh               # 直启 TCG 抓设备识别
cd ../x86 && python3 test_x86.py           # X86 端到端 6/6（Linux 风格输入 + 桌面）
cd ../x86 && python3 test_x86_blink.py     # X86 白色闪烁光标专项（共用绘图层）
python3 test_idle_cpu.py           # R 轮：宿主侧 /proc jiffies 测桌面空闲 CPU（50%->0.6%）
python3 test_resource_live.py      # R 轮：QMP 读 guest 内存验证 wfi/tick/自适应调频 ALL PASS
```

另外还有 `bench_boot.py` 启动耗时基准，以及 `diag_serial.py`、`probe_mmio.py`、`probe_pte.py`、`probe_drag.py` 等一批排障脚本——写内核时踩过的坑基本都留了可复现的工具。测试脚本均用 `cd "$(dirname "$0")"`，clone 到任意目录都能跑。

## 目录结构

```
loongos/
├── 本体/                 # 内核源码、构建与测试（主体）
│   ├── boot.S kernel.c smp.c fs.c crypto.c net.c tcp.c
│   ├── loongos.h         # 跨模块声明唯一事实来源（2026-11-10 内核优化）
│   ├── blkdev.h blkdev.c # 块设备统一抽象层：驱动表 + 统一门面
│   ├── usb_kbd.c virtio_*.c nvme.c pci.c virtio_rng.c uefi_stub.c
│   ├── gfx.h gfx.c gfx_draw.h desktop.c desktop.h gfxterm.c gfxterm.h
│   ├── mm.c mm.h rtc.c rtc.h      # 第五十四轮：物理页分配器 + kmalloc / PL031 墙钟
│   ├── test_round54.py test_mm_rtc_host.c  # 第五十四轮：双路判据 / 宿主单测
│   ├── usys.h usysfd.h usysfd.c   # 第五十五轮：syscall ABI + 统一 fd/pipe 对象层
│   ├── test_usysfd_host.c test_round55.py  # 第五十五轮：fd/pipe 宿主单测 / 判据
│   ├── vfs.h vfs.c test_vfs_host.c  # 第五十六轮：VFS 挂载层 + /dev /proc + 宿主单测
│   ├── test_round56.py           # 第五十六轮：VFS 双路判据
│   ├── proc.h proc.c test_proc_host.c  # 第五十七轮：进程表状态机 + 全拷贝 / 宿主单测 30/30
│   ├── test_round57.py user/u57_proc.c  # 第五十七轮：进程模型双路判据 / EL0 用户程序
│   ├── fdtab.h fdtab.c test_fdtab_host.c  # 第五十八轮 58.0-A：每进程FD表+OFD共享 / 宿主单测 47/47
│   ├── test_round58.py           # 第五十八轮：FD表+execve 双路判据
│   ├── sched.h sched.c test_sched_host.c  # 第五十八轮 58.0-B：调度地基(五态机/时间片/轮转/yield) / 宿主单测 72/72
│   ├── loong.h loong.c test_loong_host.c # LOONG 包管理器纯逻辑(版本比较/索引解析/记账/状态机) / 宿主 89/89
│   ├── test_loong.py             # LOONG 端到端判据(Docker 源→QEMU TCG→update/install/校验/落盘/运行)
│   ├── test_round59.py           # 第五十八轮 58.0-B：抢占式调度地基双路判据
│   ├── font8x16.h font_cjk.h linker.ld auth_cred.h
│   ├── user/             # 用户态 ELF 样例（u55 管道、u56_vfs、u57_proc fork/wait、u58 FD/execve、u59 调度）
│   ├── build.sh build_iso.sh build_image.sh build_pe.py
│   ├── bss_budget.txt    # 内核空间预算基线（build.sh 自动维护，纳入版本库）
│   ├── golden_behavior.txt  # 行为黄金基线：启动日志 + 29 条命令
│   ├── run.sh run_full.sh make_disk.sh   # 最简 / 满配启动 / 磁盘镜像
│   ├── test_stage*.py test_desktop_p2.py test_nvme_install.py
│   ├── test_behavior.py  # 行为基线采集/逐字比对
│   ├── test_idle_cpu.py test_resource_live.py  # R 轮资源调配量化/在线验证
│   ├── test_uefi.sh test_drivers.sh test_wm_host.c test_net_host.c
│   ├── LOONGOS_*_TODO.md  # 各阶段任务清单（内核演进档案）
│   └── docs/             # 桌面架构、检查与修复记录、内核空间预算与扩容指引、实测截图
├── loong-repo/           # LOONG 软件源：Docker 静态 HTTP 源 + 打包/索引工具 + NAS 部署说明
└── 手机版/               # Termux + QEMU 运行说明与修复记录
```

## 诚实的边界

- 用户态系统调用：历史 0~5 号 `write` / `open` / `read` / `close` / `lseek` / `exit` 逐字不变；**第五十五轮扩到 20 个**，新增 `getcwd/chdir/getpid/stat/fstat/dup/dup2/pipe/mkdir/unlink/rename/kill/getdents/creat`（6~19 号），统一 fd 对象层 `usysfd.c`（文件/pipe/console），**pipe 环形缓冲用第五十四轮的 `kmalloc` 动态分配**、close 时 `kfree`（实测跨 run 零泄漏）。`user/u55_sh.c` 用真 pipe + dup2 装配 `ls|grep|wc` 全链路（数据真的流过内核 pipe 对象）。**关键边界：仍是「一次 `run` 一个 ELF、exit 回内核」的单进程模型**——没有 `fork`/`execve`/`wait`，管道是单进程内分阶段装配（非三进程并发），`u55_sh` 是管道演示程序、不是交互 shell；用户态仍无 `malloc`/`mmap`。桌面与窗口依旧是内核态静态结构、应用不是独立进程。EL0 有 30 秒看门狗。第五十四轮起内核有动态内存地基（`mm.c` 8MB 窗口 + 8 档 size-class，不占 BSS）。用户态 ELF 不随 ISO 分发，由判据脚本经 `b64in` 临时注入 `/home`。**第五十六轮起内核有 VFS 挂载层** `vfs.c/h`（挂载表 + `vnode_ops`）：开机挂 `/proc`（`meminfo`/`uptime`/`version`/`cpuinfo`/`mounts`，数据来自真实 `mm_stat`/`tick`）与 `/dev`（`null`/`zero`/`console`/`tty`），`cat`/`ls` 与用户态 `SYS_vfsread` 可读；老路径优先保证 29 条基线逐字不变。VFS 是渐进式接管两个挂载点，**未**把 `fs_*` 全量改成 `vfs_*`、未挂载真实 FAT32/EXT2，跨挂载点 `cp` 也未做。**第五十七轮起内核有进程模型地基** `proc.c/h`：每进程独立用户地址空间（复制 L3 表 + 独立物理页，切 `l2_ram[1]` 基址），合作式 `fork`/`wait`/`procexit`/`getpid`（syscall 22~25），800B 异常帧整体拷贝做上下文切换（boot.S 零改）；实测「子进程改自己全局变量=0x2222，父仍=0x1111」地址隔离、僵尸回收无残留、跨 run 零泄漏。**边界**：合作式非抢占、fork 全拷贝非 COW、仅一层 fork、`mmap` 未做。**第五十八轮 58.0-A 补齐两项 P0**：① `fdtab.c/h` 每进程 FD 表 + 打开文件描述(OFD)共享语义（fork 复制槽位并对共享 ofd `ref++`，父子同 fd 号指向同一 ofd，close/exit `ref--` 归零释放），子进程 `pid>=2` 的 open/read/close/lseek/fstat/dup/dup2 走自己的表，pid=1 老 g_fd 路径逐字不变；② 完整 `execve`（`load_elf_current()` ELF 校验/PT_LOAD/bss/参数区/陷阱帧改写，失败回滚、成功不返回、pid/fd/cwd 保留）。宿主 `test_fdtab_host.c` 47/47、`test_round58.py` TCG 22/22（含坏路径 execve 返回 -1 + rollback_ok 回滚验证）。**58.0-A 边界**：pid=1 仍走全局 g_fd、pipe 层仍全局、execve 第二参是打包参数行非 argv[]；抢占式调度（58.0-B）、COW/用户 shell（58.0-C）按用户新排期后置。
- **「对齐 Linux/BSD」目前只做实了地基 + syscall 扩容 + VFS 伪文件系统 + 进程模型地基 + 每进程 FD 表/execve，不是全部完成**：第五十四轮落地优先级 0 的 `mm.c`（动态内存）、`rtc.c`（真实墙钟）、常量时间口令比较与低风险小项；第五十五轮把 **11 个点名 syscall 全部做实**（另补 3 个）+ `ls|grep|wc` 真管道；第五十六轮落地 **VFS 抽象 + `/dev` `/proc`**（procfs 真实数据、`cat /proc/meminfo` 对账一致）；第五十七轮落地 **进程模型地基**（`proc.c/h` + 每进程独立地址空间 + 合作式 `fork/wait/procexit` + 地址隔离实测）；第五十八轮 58.0-A 落地用户点名的两项 P0 —— **每进程 FD 表（`fdtab.c/h`，OFD 共享语义）+ 完整 execve（失败回滚/成功不返回）**，五轮均严守零新增 `cmd_*`。**抢占式调度、COW、用户态交互 shell、TTY/信号、socket、ZFS-lite、Jail-lite 等架构级能力未实现**；VFS 也未全量替换上层、跨挂载点 `cp` 未做。用户已明确新排期：重心从功能数量转向补内核六大核心能力，按 58.0-A（✅）→ 58.0-B（独立内核栈+抢占式调度，先单核）→ 58.0-C（COW+用户 shell）→ 59.0 TTY/信号 → 60.0 VM/mmap → 61.0 VFS/FAT32 → 62.0+ Socket/TCP/IPv6 → 64.0 安全体系 → 65.0+ SMP/生态 推进。逐项状态见 [演进路线逐项状态](本体/docs/演进路线_逐项状态.md) 与 [LOONGOS_ROUTE_TODO](本体/LOONGOS_ROUTE_TODO.md)；`test_round54.py` 22/22、`test_round55.py` 25/25、`test_round56.py` 19/19、`test_round57.py` 21/21、`test_round58.py` 22/22（均本地 TCG），全套回归 15/15，数据见 [第五十四轮报告](本体/docs/第五十四轮_地基能力判据报告.json)、[第五十七轮报告](本体/docs/第五十七轮_进程模型判据报告.json)、[第五十八轮报告](本体/docs/第五十八轮_FD与execve判据报告.json)。**真机 KVM 双路五轮均未复验**（本地 x86_64 无 KVM；NAS SSH 通道 2026-11-16 已恢复但本轮未在 NAS 启动判据），报告 KVM 列「—」= 未执行。
- **多核 SMP 默认关闭，不是「已支持多核」**：QEMU 加 `-machine virt,virtualization=on` 时 PSCI 能拉起 `cpu1` 并在线，但从核定时期中断进不了处理程序，`wfi` 会满速空转烧核（实测 2.5 秒涨 5000 万+ 次）。本轮已修好从核向量表的 128B 槽距（原 IRQ 槽错落在 `+0x14` 而非 `0x280`）与 PSCI conduit 探测（无 EL3/EL2 时优雅跳过，不再刷异常转储）；剩下的是 GIC CPU interface 打通。`-DSMP_ENABLE` 仅供调试。
- **磁盘别用 `virtio-scsi-pci` 测**：驱动对 transitional 设备主动放弃（真机 PCIe 上改写 64 位 BAR 会 external abort，代码里有 2026-10-25 实测记录）。QEMU 用 `-device virtio-blk-pci` 即走 virtio-blk 路径，8MB 盘能读写、能格式化、能持久挂载；NVMe 盘走 `nvme.c` 原生驱动，装盘与持久化已通过端到端验证。
- **AAVMF 没有 NVMe 引导驱动**：NVMe 盘只能由内核起来后识别，不能作为 UEFI 启动盘；安装仍从 ISO/光盘引导。
- **字库有已知缺陷**：`font_cjk.h` 里 `·`(U+00B7) 字形本身是两条竖线，部分框形字（口/回/窗）缺底横——是 885 个字形的历史数据问题，尚未整体更换；桌面文案已避开这些字。
- **图形桌面与键鼠已在真机 KVM 双路复验，但走的是 QMP 自动注入、不是人工 VNC 体感**：第五十一轮用 `test_kvm_dual.py` 在飞牛 NAS aarch64 真机上以 root 跑通 `-enable-kvm -cpu host -gicv3` 的 **TCG 14/14 + KVM 14/14**（`-nographic` 纯串口）；第五十二轮用 `本体/test_kvm_graphic.py` 在同一台真机起**独立临时 QEMU**（AAVMF + ISO + ramfb 800×600 + qemu-xhci 三 HID），以 QMP `screendump` 真实像素 + `input-send-event` 注入点击/拖拽 + HMP `sendkey` 跑完 **TCG 15/15 + KVM 15/15**——开机进桌面、开始菜单、应用窗口、标题栏拖动、Ctrl+Shift+F1 返回终端、退出后键盘、`install`（**未发 `yes`**，停在「确认请敲」）、`net`、`bench` 图形态渲染、`res` 健康计数全 0 全部通过；截图见 [真机KVM_图形交互总览](本体/docs/screenshots/真机KVM_图形交互总览.png)，数据见 `本体/docs/真机KVM_图形复验报告.json`。这是第一次在**有帧缓冲**的真机 KVM 上跑到 `bench` 的 gfx 分支：全屏填充 x10 由 TCG `121514us` 降到 KVM `2426us`（约 50×），`SHA2=2` / 硬件哈希=1、NISV/同步异常=0。**已补上**：第五十三轮用故障注入做了高频中断专项压测——把硬件 timer 提到 1000Hz，每次 TIMER IRQ 在 `handle_irq` 末尾把**全部 32 个 q 寄存器投毒**，`本体/test_irqstress.py` 逐次回读比对低/高 64bit lane，真机 KVM 双路数百次真实 IRQ 下 `q_mismatch=0`、`calib=64`，证明 800B 异常帧完整保存/恢复 q0..q31（留痕见 `docs/检查与修复记录.md` 第五十三轮，数据见 `本体/docs/真机高频中断压测报告.json`）。**仍未做**：用户在 Web VNC 里手工拖拽的体感验收（QMP 注入模拟 HID ≠ 人工操作）、触屏/多点手势与窗口缩放在真机的专项复验；「装好系统后从硬盘启动进桌面」的真机覆盖、`SHA2=0` 回退纯 C 的真机实测也仍单列保留。
- 输入是**事件驱动 + 连续轮询的混合**（R 轮）：xHCI 无 IRQ，键鼠仍靠 `usb_kbd_poll()` 轮询收割，但 R 轮起桌面空闲会 `wfi` 睡眠、由 120~1000Hz 自适应唤醒 IRQ 叫醒（有输入时全速不睡），宿主 CPU 从 50% 降到 0.6%；没有触摸 / 多点触控 / 手势；**最小化（第三十五轮）与窗口缩放（第四十九轮）已完成**，右键菜单仍在后续清单里。xHCI 未接 MSI 中断，高频唤醒是为「纯轮询设备要低延迟」付出的固定小成本；CPU 数字来自 QEMU TCG 沙箱，真机 KVM 下绝对值会不同。
- **安全性按「教学/实验单机内核」评估，不是可联网日常系统**：`docs/安全审计报告.md` 记录了完整分级发现。第三十六轮已修 H1/H2/H3（文件管理器越界写、ELF `phoff` 回绕、`u_strcpy` 越过用户区上界，见 `path.h` 纯函数层 + `test_path_host.c` 24/24）；**仍存在**：开机即 root 无登录门禁、网络栈无认证、EL0 用户程序继承 root 文件权限。第五十四轮已把 `shadow_verify()` 的口令哈希比较改为 `ct_memeq()` 常量时间（`volatile` + 全循环、`test_crypto.c` 16/16 含 64 个差异位置逐一检出），**但**只做了软件层保证，未做硬件功耗/时序侧信道实测；9 位 rwx / gid / setuid / login 门禁仍缺。另有 NAS SSH 明文口令曾进入 public 仓库历史（源码已止血，仍需轮换口令 + 清洗历史）。接公网前应视为裸奔。 第三十八轮已完成 S1 的 Git 历史清洗，但 GitHub 旧对象仍可访问，NAS 口令必须立即轮换（详见 `docs/安全审计报告.md` 第十节）。
- **桌面文本编辑器容量 4KB，且「只读优先」**：`ed_buf[4096]`。超过 4095B **或含非 ASCII 字节**的文件一律进入**只读模式**——按 UTF-8 码点绘制（中文不再乱码、CJK 双宽正确步进），但禁用编辑与保存，避免 `fs_setfile` 把大文件截断重写、或 ASCII 编辑插坏多字节序列。中文**输入**不支持（USB HID 键盘只产 ASCII、无输入法），所以含中文的文件只能查看不能改。第四十九轮之前这里是 1500B 缓冲且**不提示**，点一下「保存」就会静默把大文件截断成 1499B；现由 `test_desktop_apps.py` 的 22 项判据（含串口 `stat` 复核点过保存后大小不变）锁住。文件管理器同时补齐大小显示、新建文件/目录与删除二次确认。
- **文件进出通道**：`b64out`/`b64in` 经串口终端逐行粘贴 base64（每行字符数为 4 的倍数，单独一行 `.` 或空行结束）。第四十八轮起**不再有 4KB 上限**——`b64in` 攒满一块就流式写盘，容量由文件系统决定（10 直接块 + 512 间接块 ≈ 2MB）。没有 U 盘驱动（USB 只做键鼠）、没有应用层文件传输协议（TCP 只有协议栈），这仍是唯一的通用进出方式；交互提示走串口，图形终端里不建议用。`b64out` 输出带 `-- LOONGOS-B64 BEGIN <n> --` / `END <n> --` 帧标记，粘贴时校验总字节数，漏帧或字节不符即放弃；不带帧的旧格式仍兼容。所有失败路径都写同目录 `.b64tmp` 临时文件，**目标文件原封不动**、也不会留下半截文件；一次性粘贴过快导致输入 ring（8KB）溢出时同样明确放弃（`ring_dropped` 安全网保留）。超过 ~2MB 的文件仍需分块，或等更完整的通道。
- **网页 VNC 的鼠标固定偏移**来自客户端画布留白 / 缩放没扣（VNC 走相对模式时，内核光标从屏幕中心累加位移，与客户端物理光标起点本就不同），内核改不了 VNC：`开始菜单 → 鼠标校准` 点一次靶心即可补偿，`mousecal` 命令可查询 / 手设 / 清零，并打印绝对/相对报告数判断 VNC 走哪种模式。偏移存 `/etc/mousecal`，未装盘（内存盘）时重启会丢。P2.2 已修复「相对位移被吞、鼠标不跟随」的回归。
- 目标平台是 QEMU `virt` 与标准 UEFI aarch64，未适配具体实体 ARM 板卡的板级驱动。
- 仓库里的 `BOOTAA64.EFI`、`kernel.elf` 与若干 `.o` 是构建产物，便于直接体验；源码以 `build.sh` 为准，新增编译产物不再纳入版本控制（见 `.gitignore`）。

## 文档索引

- [手机版/说明.md](手机版/说明.md) — 在安卓手机上从安装到敲命令
- [本体/LOONGOS_DESKTOP_TODO.md](本体/LOONGOS_DESKTOP_TODO.md) — 桌面 P1/P2 验收清单与 P3+ 待办
- [本体/docs/桌面系统_架构与路线.md](本体/docs/桌面系统_架构与路线.md) — 早期图形化架构与分期清单（其中「只有 write/exit 两个系统调用」的现状描述已过时）
- [本体/docs/内核空间预算与扩容指引.md](本体/docs/内核空间预算与扩容指引.md) — 内核链接布局、BSS 余量 ±4 KB 对齐碎片根因、预算守卫与扩容路径
- [本体/docs/系统资源调配.md](本体/docs/系统资源调配.md) — R 轮：CPU/时钟/内存三类资源的调配设计、7 组 DMA 地址对照实验、`res` 资源账与量化验收
- [本体/docs/检查与修复记录.md](本体/docs/检查与修复记录.md) — 逐轮设计取舍与排障实录（第三十一轮 = R 轮，第五十四轮 = 动态内存/RTC，第五十五轮 = syscall/管道，第五十六轮 = VFS/伪文件系统，第五十七轮 = 进程模型，第五十八轮 = 每进程 FD 表/execve，第五十八轮 B = 抢占式调度地基）
- [本体/docs/演进路线_逐项状态.md](本体/docs/演进路线_逐项状态.md) — 第五十四+五十五+五十六+五十七+五十八+58.0-B 轮对《对齐 Linux/BSD 演进路线》逐项核对的诚实状态副本
- [本体/LOONGOS_ROUTE_TODO.md](本体/LOONGOS_ROUTE_TODO.md) — 第 55–61+ 轮架构级任务清单与技术债登记
- [本体/docs/第五十四轮_地基能力判据报告.json](本体/docs/第五十四轮_地基能力判据报告.json) — 第五十四轮 22 项双路判据、宿主单测、全套回归与真机 KVM 未执行留痕
- [本体/docs/第五十五轮_syscall判据报告.json](本体/docs/第五十五轮_syscall判据报告.json) — 第五十五轮 25 项双路判据、14 个新 syscall、`ls|grep|wc` 真管道零泄漏证据与真机 KVM 未执行留痕
- [本体/docs/第五十六轮_VFS判据报告.json](本体/docs/第五十六轮_VFS判据报告.json) — 第五十六轮 19 项双路判据、VFS 挂载、`/proc` 真实数据对账、devfs 读写与老路径零扰动证据
- [本体/docs/第五十七轮_进程模型判据报告.json](本体/docs/第五十七轮_进程模型判据报告.json) — 第五十七轮 21 项双路判据、fork/wait/procexit、父子地址隔离、僵尸回收零残留与真机 KVM 未执行留痕
- [本体/docs/第五十八轮_FD与execve判据报告.json](本体/docs/第五十八轮_FD与execve判据报告.json) — 第五十八轮 22 项双路判据、每进程 FD 表（fork 共享 OFD / close 后 -1 / 子 close 不污染父）、完整 execve（pid 保留/参数区/成功不返回/失败回滚）与真机 KVM 未执行留痕
- [本体/docs/第五十八轮B_抢占式调度地基判据报告.json](本体/docs/第五十八轮B_抢占式调度地基判据报告.json) — 58.0-B 26 项双路判据、五态调度状态机/时间片/轮转/yield/统计、宿主 72/72、状态迁移与 yield 记账、真抢占(IRQ 切帧)后置与真机 KVM 未执行留痕
- [本体/docs/LOONG包管理器判据报告.json](本体/docs/LOONG包管理器判据报告.json) — LOONG 包管理器（58.0-C）16 项端到端判据：Docker 源→QEMU TCG→update/install/校验/落盘/真实 ELF 运行；宿主 89/89；实测抓修 7 个真 bug；明文 HTTP/真机 KVM 未执行留痕
- [loong-repo/README.md](loong-repo/README.md) — LOONG 软件源 Docker 部署说明（NAS 一键部署、包格式、发布新包、安全边界）
- `LOONGOS_*_TODO.md` 与 `docs/检查与修复记录*.md` — 各阶段任务清单

## 许可证

MIT — 见 [LICENSE](LICENSE)。本项目由 NAS 归档包整理后公开发布。

## 62.0-ux：命令行效率套件（2026-12-21）

在不改 help / 不扰动 29 条黄金行为基线的前提下，给串口 shell 和图形终端同时补上现代命令行手感：

| 能力 | 用法 | 说明 |
|---|---|---|
| 命令历史 | `↑` / `↓` | 最近 16 条，串口与图形终端共用同一份历史；图形终端里 Mac 桌面直接可用 |
| Tab 补全 | `Tab` | 命令名（如 `ech`→`echo`）；当前目录文件名；绝对路径（如 `/etc/hos`→`/etc/hostname`） |
| `history` | `history` | 列出历史，带序号 |
| `clear` | `clear` | 图形终端清屏（串口下无副作用） |
| `echo` | `echo 文本` | 输出文本，便于脚本/管道验证 |
| USB 方向键 | 键盘 `↑↓←→` | 62.0-ux 时为 `ESC [ A/B/C/D` 原始字节；**71.0-smp 键盘重写后**各输入框均为带插入点的真行编辑（方向/Home/End/Delete/Ctrl 行编辑生效，不再出现 `[D` 乱码），见「键盘输入子系统重写」 |

判据：`test_shell_ux.py` 10/10；`test_behavior.py --compare golden_behavior.txt` 启动日志 + 29 条命令逐字一致；`test_framebuffer.py`、`test_boot_desktop.py`、`test_kbd_desktop_w.py` 全过。

版本字符串：`LoongOS 62.0-ux (aarch64 / armvirt)`。

## 63.0-pm：用户态抢占式调度（2026-12-21）

在 58.0-B「调度地基（记账）」之上，落地**真正的用户态抢占**——定时器在 EL0 边界按时间片切换用户进程帧，不再是 yield 记账或父 wait 才让出。

| 能力 | 说明 |
|---|---|
| 抢占开关 | `preempt(1)` 开启（SYS_preempt=36），`preempt(0)` 关闭；默认关闭，老程序/golden 零扰动 |
| 真帧切换 | fork 的子立即入 runqueue；定时器在时间片到期（10 tick≈1s）且被中断者在 EL0 时，保存当前帧 → 轮转 → 恢复目标帧（L3 + sp_el0 + 800B 异常帧） |
| fs scratch 安全 | 只在 EL0 被中断时抢占，此刻进程不在内核 fs 临界区，单块静态 scratch 无锁也安全；不碰 boot.S 汇编 |
| task 级协调 | 抢占模式下禁用 task 轮转，避免 task_switch 把帧切到 EL1 worker 导致抢占条件失效 |
| 主动让出 | 抢占模式下 `yield()` 触发真切换（计 yields）；定时器抢占计 ctx_switches，二者可区分 |

判据：`test_round63.py` 19/19（含「u64 全程无 yield 却父子交错 + yields==0」证明定时器真抢占）；`test_round59.py` ALL PASS（合作式零回归）；宿主 sched 72/72、proc 30/30、fdtab 47/47；golden 29 条 / shell_ux 10/10 / framebuffer / boot_desktop / kbd_desktop 全过；BSS 余量 +0 B。

版本字符串：`LoongOS 63.0-pm (aarch64 / armvirt)`。

已知边界：抢占竞态下，若子恰好在父 wait 时退出，子退出码可能丢失（u64 的 status=-1）——抢占判据聚焦 ctx/expires/交错本身，不依赖该字段。多进程并发受 NPROC=4 与一层 fork 限制。

## 64.0-pw：功耗自适应与测试基线收敛（2026-12-23）

承接 63.0-pm 全功能与性能实测，本版聚焦「把实测暴露的功耗短板与基线错位一次性收敛」，不新增命令、不改 ABI、不动黄金行为基线。

| 项目 | 变更 | 效果 |
|---|---|---|
| macOS 桌面功耗 | `macdesktop.c` 接入与经典桌面一致的事件驱动休眠状态机：`g_desktop_active=1` + `timer_set_wake_hz()` 三档自适应（1000/250/120Hz）+ `wfi`；新增 `gfx_dirty_pending()` 供脏区判定；退出/异常路径统一复位 | 静置宿主 CPU **50.0% → 0.50% 单核**（100× 改善），点击/拖动/Dock/终端/时钟响应零回归 |
| 内存自检基线 | `mm.c` 的 `mm_pressure()` / `kmalloc_test()` 由「硬编码空堆 0/0」改为「回到进入测试时的常驻基线」；对应 `test_mm_rtc_host.c` 大块路径断言同步 | 修复 `mmtest` 在 `loong_init()` 常驻 2 对象（6664 B）后误报 `FAIL bad=3`；宿主单测 37/37 |
| 软件源 ABI 兼容 | 按当前 `USER_BASE=0x40300000` / `-Ttext=0x40308000` 重打包 `hello_1.0.0` / `hello_2.0.0` / `sched_1.0.0` 并重建 `Packages` 索引 | `test_loong.py` 16/16，`loong install hello` 安装的 EL0 程序真实可运行 |
| 触屏测试基线 | `test_touch.py` 菜单坐标按 P4 后的 `NAPP` 动态推导，追加 T4 终端标题栏位移判据 | 修正旧 12 项菜单坐标导致的 T4 假阳性 / T5 误判；T0–T5 5/5 真通过 |
| 历史判据收敛 | `test_round54/55/56`、`test_idle_cpu.py` 更新版本动态读取、常驻基线断言与双桌面就绪文案 | 消除 4 套「测试资产过时」假失败 |

判据：`test_round54.py` 22/22、`test_round55/56` 全过、`test_round63.py` 19/19、`test_shell_ux.py` 10/10、`test_touch.py` 5/5、`test_loong.py` 16/16、`test_macdesktop.py` 10/10、`test_desktop_u.py` 25/25；宿主单测 15/15（mm/rtc 37/37 条）；`build.sh` 三道守卫通过，内核上界余量 339,968 B（+0 B）。

版本字符串：`LoongOS 64.0-pw (aarch64 / armvirt)`。

ISO：`/workspace/LoongOS-64.0-pw.iso`。完整测试与性能对照见 `/workspace/LoongOS_64.0-pw_更新交付报告.md`。

## 65.0-wg：virtio-gpu 脏区提交修复（2026-12-23）

承接 64.0-pw 实机体验中「virtio-gpu 顶栏右侧出现重复菜单栏」的画面缺陷，定位到驱动层一处真实错误并修复。

| 项目 | 变更 | 效果 |
|---|---|---|
| virtio-gpu 局部脏区 | `virtio_gpu.c` 的 `vgpu_flush()` 中 `VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D` 的 `offset` 由恒 `0` 改为脏区左上角在 backing 中的字节偏移 `(y*vg_w + x)*4` | 修复把帧缓冲左上角内容错贴到任意局部脏区的问题：顶栏右侧重复菜单栏/时钟消失，与 ramfb 画面逐像素一致；拖窗、Dock、终端打字等所有局部重绘同步受益 |
| 画面复核 | 默认 macOS 桌面 `dino.png` 缩略图正常解码显示；窗口管理 `do_dock_click()` 已有 `win_count()==0` 守卫，不会重复开窗 | 此前记录的「无图 / 重复顶栏 / 第二个访达窗口」画面瑕疵收敛 |

根因说明：virtio-gpu 的 `TRANSFER_TO_HOST_2D` 把 `offset` 当作 attached backing 的起始字节偏移，按 `r.w × r.h` 连续读取；传 `0` 时无论脏区在屏幕何处，都会把左上角同尺寸画面贴过去。全屏首帧 `(0,0,800,600)` 恰好正确，因此只有后续局部脏区暴露该问题，其中顶栏时钟脏区 `(650,0,150,24)` 把左上角「🍎 访达 文件 显示」贴到右上角最显眼。

版本字符串：`LoongOS 65.0-wg (aarch64 / armvirt)`。ISO：`/workspace/LoongOS-65.0-wg.iso`。

判据：`test_framebuffer.py`、`test_boot_desktop.py` 3/3、`test_desktop_u.py` 25/25、`test_macdesktop.py` 10/10、`test_touch.py` 5/5、`test_drag_close_open.py` 37/37 全通过；`build.sh` 三道守卫通过，内核上界余量 339,968 B（+0 B）。

## 66.0-mp：8 进程上限、多层 fork 与页对齐堆（2026-12-25）

承接 65.0-wg 实机体验与测试报告里反复出现的「NPROC=4、一层 fork、单核」边界，本版把进程并发能力实质抬升，并修复多层 fork 暴露的两处内核缺陷。

| 项目 | 变更 | 效果 |
|---|---|---|
| 进程/调度/OFD 上限 | `proc.h` `NPROC 4→8`、`sched.h` `SCHED_NPROC 4→8`、`fdtab.h` `FDT_NOFD 12→32`；`kernel.c` `SYS_schedstat` 尾部偏移按 `SCHED_NPROC*5` 动态计算 | 最多 7 个并发子进程（pid 2..8），8 个调度实体同屏轮转；每进程 FD 表与 OFD 引用池同步扩容 |
| 多层 fork 等待栈（真缺陷修复） | `kernel.c` 原单一全局 `g_wait_ptr/g_waiting` 改为每级 wait 一条记录的 LIFO 等待栈；`do_procexit` 按栈顶 pid 匹配父，并切到**真正父进程 ppid 的 L3** 写回 status（原写死 `proc_switch_l3(0)` 只在父为 pid=1 时正确） | 父→子→孙三级链退出码逐级精确回写，孙/子依次回切，调度视图零残留；`u66mp` 3 轮 10/11/12 与 20/21/22 全对 |
| 页对齐单页分配（真缺陷修复） | `mm.c`/`mm.h` 新增 `mm_alloc_page()` / `mm_free_page()`（4KB 页对齐、无 16B 块头、无对齐浪费）；`proc_alloc_page()` 由 `kmalloc(8KB)` 取中间页改为直接分配 1 页，`proc_release_pages()` 配套释放 | fork 每页堆成本减半；8MB 堆从只够 3 个子进程变为容纳全部 7 个 1MB 用户窗口子进程（峰值 7.38MB，audit=0 / fail=0 / badfree=0） |
| 抢占态 pid=1 现场刷新 | `handle_sync` 在 pid=1 每次 SVC 返回 EL0 前刷新 `g_init_frame` | 避免抢占切回初始进程时回到旧 ELR 重跑此前的 fork 循环 |
| 宿主单测基线同步 | `test_proc_host.c`、`test_sched_host.c` 表满断言改为按 `NPROC`/`SCHED_NPROC` 动态填满，并新增孙进程 `ppid=2` 断言 | proc 35/35、sched 88/88、fdtab 47/47、usysfd 57/57 全过 |

新增用户态程序：`user/u66_mp.c`（`build/u66mp.elf`，合作式三级 fork 链）、`user/u66_preempt8.c`（`build/u66preempt8.elf`，8 实体纯定时器抢占轮转）；判据 `test_round66.py` **18/18 通过**（含 4 套老程序零扰动）。

内核上界余量：**319,488 B（312 KB，充裕 OK；相对 bss_budget.txt +0 B）**。版本字符串：`LoongOS 66.0-mp (aarch64 / armvirt)`。ISO：`/workspace/LoongOS-66.0-mp.iso`。

## 显示分辨率升级：启动可配多分辨率 + 桌面自适应（2026-12-26）

默认启动分辨率保持 **800×600 零扰动**；需要更大画面时用 QEMU fw_cfg 传入 `opt/loongos.res`（`WxH` 字符串），内核在启动时解析并协商帧缓冲，macOS 桌面与经典桌面按 `gfx_width()/gfx_height()` 自动适配布局。

| 能力 | 说明 |
|---|---|
| 预设白名单 | 800×600、1024×768、1280×720、1280×800、1366×768、1440×900、1600×900、1600×1200、1920×1080、1920×1200、2560×1440；非法值/超 16MB ramfb 窗口（`w*4*h`）一律回退 800×600 |
| 裸 ELF（ramfb） | `fwc_ramfb_setup()` 按 `g_res_w/g_res_h` 写 `etc/ramfb`，串口打印 `[fb  ] fwcfg ramfb 已配置 WxH`；堆窗口起址跟随实际帧缓冲尺寸避让 |
| UEFI ISO | stub 读 `opt/loongos.res` 并尝试 GOP `SetMode`；固件 GOP 无目标模式时，内核在 `ExitBootServices` 后通过 `fw_cfg` 重新协商 ramfb 到请求分辨率，并保留 stub 读入的 `payload` 指针 |
| virtio-gpu | `vgpu_init()` 按请求分辨率建立显示与光标通道 |
| 桌面适配 | macOS 启动台列数随宽度自适应（5–8 列）；系统信息页动态显示当前 `WxH`；经典桌面与 mac 桌面窗口/顶栏/Dock 均按 `gfx_width()/gfx_height()` 布局 |
| 诊断命令 | 串口/终端敲 `resolution` 查看当前尺寸、stride、bpp 与可用预设（刻意不写入 `help` 与黄金行为基线） |

用法示例：

```sh
qemu-system-aarch64 ... -device ramfb \
  -fw_cfg name=opt/loongos.res,string=1280x720 \
  -kernel kernel.elf
```

判据：`test_resolution.py` **9/9 通过**（默认 800×600、1024×768、1280×720、1600×1200、1920×1080、2560×1440、非法回退 800×600、经典桌面 1280×720、UEFI ISO 1280×720；每个用例以 QMP `screendump` 验证真实尺寸/颜色数/非背景占比，不只信串口）。回归：`test_behavior.py --compare golden_behavior.txt` 启动日志 + 29 条命令逐字一致，`test_framebuffer.py` 通过，`test_iso_boot.py` 12/12 通过；内核上界余量 **270,336 B（264.0 KB）**。

## Safari 浏览器可用性升级（2026-12-26）

把 macOS 桌面的「Safari 浏览器」从纯文件查看器升级为**可用水准的轻量 Web 浏览器**（同时保留并增强本地文件/目录浏览）：

| 能力 | 说明 |
|---|---|
| DNS | `net.c` 新增 UDP DNS A 记录解析（DHCP option 6 取 DNS，QEMU SLIRP 默认 10.0.2.3；ARP 未命中时等待应答后同 txid 重发）；`dns <域名>` 诊断命令 |
| HTTP | `browser.c` 实现 HTTP/1.0 GET（`GET path` 与 `Host:` 分两段发送，避开 SLIRP 首段 >64B 丢 ACK），支持 200 响应、重试 2 次、动态 kmalloc 缓冲至 64KB |
| HTML 渲染 | 解析 `<title>`、`<h1..h6>`、`<p>`/`<div>`/`<li>`/`<br>`/`<hr>`、`<a href>`、`<img alt>`、常见实体与 UTF-8 中文；跳过 `script`/`style`/注释；链接蓝色下划线显示 |
| 导航 | 地址栏支持 `http://host[:port]/path`、`file://`、`/绝对本地路径` 与裸域名；HTTP 页内相对链接按当前 base 解析，显式 `/path` 一律当本地路径；后退/前进历史、刷新、方向键滚动 |
| 本地浏览 | 目录不再报「这是一个目录」，改为列出真实条目（可点进入子目录/文件，顶部显示目录路径与条目数） |
| 边界 | 不支持 HTTPS / JS / CSS / 表单 / Cookie / 图片下载；单页 64KB；网络需先 `net dhcp` |

用法：先 `net`（可选）→ `net dhcp`，再 `macdesktop` 进桌面，点 Dock Safari，地址栏输入 `http://10.0.2.2:8000/` 或 `/home`。

判据：`test_browser.py` **11/11 通过**（起真实本地 HTTP 服务，QMP 注入鼠标键盘 + `screendump` 真实像素 + 内核状态读取）；`test_net_host.c` 52/52；`test_behavior.py --compare golden_behavior.txt` 逐字一致；`test_framebuffer.py`、`test_boot_desktop.py` 3/3、`test_desktop_u.py` 25/25、`test_resolution.py` 9/9、`test_iso_boot.py` 12/12 全过；内核上界余量 **252.0 KB（258,048 B）充裕**。


## Safari 浏览器下载与补全（2026-12-26）

在上一轮「浏览器可用性」基础上补齐下载链路与浏览器常见短板（保留默认行为，`help` 与黄金行为基线零改动）：

| 能力 | 说明 |
|---|---|
| 下载入口 | 工具栏「↓」按钮 / `Ctrl+S`（或 `Ctrl+D`）下载当前页面；标签栏「下载」打开 `/home/downloads` 面板（列出文件名+字节数，点条目用 Safari 打开本地文件，`Esc`/点外部关闭）；通知气泡反馈结果 |
| 链接下载 | 链接指向已知二进制/归档扩展名（`.bin .img .iso .zip .gz .png .jpg .pdf .mp3 .mp4 .doc .xls .apk ...`）时点击直接下载、不导航；普通链接仍导航 |
| 下载命名 | 自动建 `/home/downloads`；文件名取 URL 最后一段并做字符清洗；无扩展名按 `Content-Type` 补 `.html/.txt/.png/.jpg/.json/.bin...`；重名自动 `name-1.ext`、`name-2.ext` |
| 流式落盘 | `fs_append` 逐块写入，不把整个文件放内存；`Content-Length` 精确收尾；单文件上限 512KB（内存盘共 1MB）；下载失败自动删除半截文件 |
| 命令行 | `wget <http://地址|本地路径> [目标文件/目录]`（刻意不写进 `help` 与行为基线）：输出 `[wget] 已保存 路径（N 字节）` 或失败码（10 地址 / 11 网络 / 12 HTTP / 13 磁盘 / 14 超限 / 15 不存在）；保存路径/大小/状态写全局符号供测试与桌面读取 |
| HTTP 补全 | 301/302/303/307/308 重定向（最多 4 跳，`Location` 支持相对地址，最终 URL 回填地址栏）；`Content-Type: text/plain` 走纯文本排版；二进制资源直接显示「下载提示页」而不是乱码；HTTP 非 2xx 报独立错误 `BR_E_HTTP=6` |
| 交互补全 | 链接悬停时窗口底部状态栏显示目标 URL（下载链接加 `下载:` 前缀），移开清空；后退/前进按钮按历史可用性变灰；错误页按原因细分（不存在/读取失败/网络/地址不支持/超限/HTTP） |
| 边界 | 不支持 HTTPS / JS / CSS / 表单 / Cookie / 图片内联渲染 / 多标签；下载期间阻塞桌面事件循环；单页 64KB、单文件下载 512KB |

用法：

```sh
# 桌面：net dhcp -> macdesktop -> Dock Safari
#   地址栏输入 http://10.0.2.2:8000/ 或 /home
#   工具栏 ↓ 下载当前页；点「下载」查看 /home/downloads；点 .bin 链接自动下载
# 串口/终端：
wget http://10.0.2.2:8000/readme.txt
wget http://10.0.2.2:8000/data.bin /home/my.bin
```

判据：`test_browser.py` **29/29 通过**（真实本地 HTTP 服务，QEMU 串口 + QMP 鼠标键盘 + 内核符号/真实像素；覆盖 wget 指定路径与 base64 逐字节校验、302 重定向、text/plain、二进制提示页、工具栏下载、二进制链接自动下载与去重、文本页下载、下载面板打开本地文件、Esc 关闭、悬停状态栏、历史前进/后退、404 状态等）；回归：`sh check.sh -l 0`、`test_behavior.py --compare golden_behavior.txt` 逐字一致、`test_framebuffer.py`、`test_boot_desktop.py` 3/3、`test_desktop_u.py` 25/25、`test_resolution.py` 9/9、`test_iso_boot.py` 12/12；内核上界余量 **240.0 KB（245,760 B）充裕**。

## Safari 地址栏输入框修复（2026-12-26）

上一轮浏览器可用性之后，地址栏输入仍有多处明显问题；本轮重构地址栏编辑模型并修复相关缺陷（默认行为、`help` 与行为黄金基线保持不变）：

| 问题 | 修复 |
|---|---|
| 点地址栏直接清空、占位文字与光标重叠 | 点击保留当前地址并全选（蓝色高亮），空输入态占位文字与光标错开；跟随输入水平滚动 |
| 只能末尾追加、42 字符突然截断 | 160 字节缓冲与 `g_safari_path`/历史一致；支持任意位置光标插入/退格；超长地址按 `gfx_clip_push` 裁剪并自动滚动，不再压住右侧下载/刷新按钮 |
| 方向键一点就退出编辑 | 编辑态用内核输入环只读前瞻 `desktop_kbd_peek()` 识别 `ESC [ A/B/C/D/H/F`：←/→ 移动光标（UTF-8 码点步进）、Home/End 到首尾，↑/↓ 吞掉不退出编辑；单独 Esc 才取消 |
| 剪贴板粘贴只能追加且 41 字符上限 | `Ctrl+C` 复制地址，`Ctrl+A` 全选，`Ctrl+E` 行尾，`Ctrl+U` 清空，`Ctrl+V` 按光标/选区替换插入并受缓冲上限约束 |
| 点击菜单栏/Dock/标题栏/桌面或其他 App 后焦点残留，按键仍送进隐藏地址栏 | 统一失焦入口 `mac_text_blur()`：地址栏编辑态取消并恢复真实地址，其余文本框清焦点 |
| 非法地址错误页显示旧地址 | `browser_open()` 解析失败时把用户输入写回 `g_browser_url`，错误页与地址栏都显示实际尝试的地址 |
| 编辑中鼠标移到任何位置都变 I-beam | 光标形状改为只按实际文本区几何判定，不再跟随编辑状态全局生效 |
| `<` 与 `>` 点击热区重叠 4px | 收紧为互不重叠的 `[8,24)` 与 `[24,44)` |

涉及文件：`macdesktop.c`（编辑状态/绘制/事件/剪贴板/失焦）、`browser.c`（非法 URL 回填）、`kernel.c` + `loongos.h`（`desktop_kbd_peek` 只读前瞻）、`test_browser.py`（新增 9 项地址栏输入判据）。

判据：`test_browser.py` **38/38 通过**；`sh check.sh -l 0` PASS；`test_behavior.py --compare golden_behavior.txt` 逐字一致；`test_iso_boot.py` 12/12；内核上界余量 **188.0 KB（192,512 B）充裕 OK**。

## 运行时分辨率切换入口（2026-12-26）

在「显示分辨率升级」的启动预设之上，补齐**桌面内直接修改分辨率**的入口（无需改启动参数、无需重启）：

| 入口 | 位置 | 行为 |
|---|---|---|
| macOS 桌面 | 系统设置（Dock 齿轮 / 苹果菜单）→ 左侧第 5 项「显示器」 | 列出全部 11 个白名单预设按钮，当前项高亮；点击即时切换，失败提示后端不支持 |
| 经典桌面 | 开始菜单 → 设置 → 右侧「分辨率：WxH」按钮 | 点按循环切换到下一个预设，按钮实时显示当前尺寸 |
| 诊断命令 | 串口/终端 `resolution set WxH` | 与桌面点击同一实现，成功打印 `[display] 已切换分辨率 WxH` |

实现要点：`kernel.c` 把 ramfb 配置写入抽成 `fwc_ramfb_program(w,h)`，新增 `fb_res_preset_count/get` 与 `fb_res_set(w,h)`——校验白名单与 16MB 窗口后重写 fw_cfg `etc/ramfb` 让 QEMU 重建 surface，同步 `fb_w/fb_h/fb_stride`、清屏并调用 `gfx_resize_screen()`；`gfx.c` 新增保留屏幕所有权与重绘回调的尺寸更新接口；两个桌面在切换后把窗口夹回新屏幕、同步动画基线并整屏重绘。

边界：仅 **ramfb** 显示后端支持运行时热切换（裸 ELF 与 UEFI+ramfb 路径）；virtio-gpu / 无 ramfb 固件返回 `-3` 并提示需重启参数，不改任何状态。运行时生效仅限本次运行；每次启动默认生效仍用启动参数 `-fw_cfg name=opt/loongos.res,string=WxH`（或改 `kernel.c` 的 `g_res_w/g_res_h` 默认值）。

判据：`test_resolution.py` **11/11 通过**（原 9 项启动预设 + 新增 2 项运行时切换：macOS 设置页真实点击 800×600→1024×768→1920×1080→800×600 并回读 `fb_w/fb_h` + 真实 `screendump` 尺寸/颜色/非背景；经典桌面设置按钮循环到 1024×768）；`test_behavior.py --compare golden_behavior.txt` 逐字一致；`test_browser.py` 38/38、`test_boot_desktop.py` 3/3、`test_desktop_u.py` 25/25、`test_mousecal.py`、`test_framebuffer.py`、`test_desktop_apps.py` 22/22、`test_iso_boot.py` 12/12 全过；内核上界余量 **184.0 KB（188,416 B）充裕 OK**。

## 浏览器全量代码检查（2026-12-26）

通读 `browser.c` / `browser.h` 与 `macdesktop.c` 的 Safari 外壳、经典桌面托管路径、`kernel.c` 键盘队列前瞻与 `wget` 复用入口后，修复 7 类实际缺陷并清理 2 处死代码/无用变量：

| 问题 | 修复 |
|---|---|
| 相对地址/相对 `Location` 重定向把新路径接在页面文件名后（`/dir/a.html` + `b.html` → `/dir/a.html/b.html`） | 取 `base.path` 最后一个 `/` 之前的目录作相对基准（HTTP 与本地文件同一规则） |
| 页内锚点 `#xxx` 被当成相对文件名，路径中的 `#fragment` 会发给服务器/拼进本地文件名 | 以 `#` 开头直接沿用当前页；解析完成后统一截断 `#fragment` |
| HTTP `Host` 头不带非默认端口（如 `:8123`） | 统一 `b_host_header()`，`port != 80` 输出 `host:port`（GET 与下载共用） |
| HTTP 响应超 64KB 被误报为网络失败（`BR_E_NET=3`）且重试一次 | `b_http_get_ex` 返回 `-3`，`browser_open` 报 `BR_E_BIG=5`；超限不重试 |
| 本地文件超过 4095B 静默截断，且「页面超过 64KB 上限」对本地/HTTP 都不可达 | `b_load_local` 按文件真实大小 kmalloc 读取（上限 64KB），超过报 `BR_E_BIG=5`；目录路径不变 |
| 滚动上限写死 8 行，小窗口（最小高度 240）末尾行永远滚不到 | `browser_content_draw` 按正文区实际高度算可见行数，`browser_scroll` 按它夹取 |
| 长行按字节折行会劈开 UTF-8 多字节字符 | 新增 `b_cp_need()`，按码点边界预留字节后再折行（HTML 与纯文本渲染共用） |
| 死代码：`g_safari_load` 刷新进度动画块从未被置非零；`browser_content_draw` 未使用的 `maxb` | 删除死代码与无用变量 |

回归：`test_browser.py` 由 38 项扩到 **46/46 通过**（新增相对地址、相对重定向、锚点、Host 端口、HTTP/本地超 64KB 报错、本地 12KB 完整读取等 8 项）；`sh check.sh -l 0` PASS；`test_behavior.py --compare golden_behavior.txt` 逐字一致；`test_boot_desktop.py` 3/3、`test_desktop_u.py` 25/25、`test_resolution.py` 11/11、`test_iso_boot.py` 12/12 全过；内核上界余量 **184.0 KB（188,416 B）充裕 OK**。

仍未改动的既有边界：HTTP 请求/接收仍是 UI 线程同步阻塞（慢站点会卡桌面，单次接收超时 800ms 可能截断慢响应）；HTML 折行按固定 99 字节而非窗口像素宽度重排（窄窗口长 ASCII 行右侧被裁剪）；目录列表 64 项、下载面板前 6 项上限；不支持 JS/CSS/gzip/chunked/IME（HTTPS 已由下一节补齐）；本地下载不走 VFS 伪文件（`/proc` 等）。

## HTTPS / TLS 1.2 支持（2026-12-26）

Safari 浏览器与 `wget` 下载全面支持 `https://host[:port]/path`（默认端口 443），与 HTTP 共用 URL 解析、相对链接、重定向、Host 头与下载路径，仅在传输层叠加 TLS：

| 组件 | 实现 |
|---|---|
| `tls/` | 交叉编译进内核的 mbedTLS 3.6.4 精简库（`-Os`，仅 TLS 1.2 客户端 + ECDHE_RSA/ECDHE_ECDSA + P-256 + AES-GCM/CCM/ChaCha20-Poly1305 + SHA1/256/384/512 + X.509/PEM），全部大对象分配在 8MB 堆，`.bss` 只占指针与计数 |
| `tls/tls_port.c` | `calloc/free` 直连 `kzalloc/kfree`；熵源优先 virtio-rng 硬件随机数，缺失时回退单调计数器混合；裸机 libc 补齐 `strchr/strstr/inet_pton` 与 fortify 桩 |
| `tls/tls_api.c` | `mbedtls_ssl` 封装：强制 `MBEDTLS_SSL_VERIFY_REQUIRED` 证书链与主机名验证；BIO 直连 `tcp_send/tcp_recv`（按 MSS 分片、总超时约束）；`g_tls_handshakes/verified_ok/verify_failures/last_err/ca_count` 诊断符号 |
| `tls/certs/root_ca.h` | 内嵌 13 个主流 RSA 根 CA（Let's Encrypt/ISRG X1、DigiCert、GTS Root R1、GlobalSign、Amazon、COMODO、USERTrust、Sectigo、CFCA、TrustAsia 等），启动时解析进信任链 |
| `browser.c` | `struct br_url` 新增 `https`；统一 `b_net_connect/send/recv/close`；证书验证失败报 `BR_E_TLS=7`（错误页有独立文案），不重试；下载同样走 TLS |

额外信任根：把自签 CA 的 PEM 写入 `/home/ca.pem`，TLS 初始化时自动追加到信任链（便于内网/测试环境，无需重编内核）。文本焦点与地址栏行为不变。

判据：`test_browser.py` **53/53 通过**（原 46 项 + 7 项 HTTPS：自签 CA 加密首页握手与证书验证、相对链接点击沿用 TLS、302 重定向、Host 头带端口、二进制下载、未信任 CA 严格拒绝报 `err=7`、注入测试根证书）；`sh check.sh -l 0` PASS；`test_behavior.py --compare golden_behavior.txt` 逐字一致；`test_boot_desktop.py` 3/3、`test_desktop_u.py` 25/25、`test_resolution.py` 11/11、`test_desktop_apps.py` 22/22、`test_mousecal.py`、`test_framebuffer.py`、`test_iso_boot.py` 12/12 全过；内核上界余量 **20.0 KB（20,480 B）充裕 OK**。

边界：仅 **TLS 1.2**（不含 TLS 1.3 / 0-RTT）；不检查证书有效期与撤销列表（内核未启用 `MBEDTLS_HAVE_TIME`）；网络收发仍在 UI 线程同步阻塞；未加 virtio-rng 时熵源强度有限，仅适合教学/测试；最新发布 ISO：`iso/LoongOS-71.0-smp.iso`（28,125,184 字节，MD5 `0a0f9247740da00e6184ca5c93a2366a`）。

## 内核空间预算整理：`fs_disk` 迁堆，上界余量 20 KB → 1000 KB（2026-12-26）

内核已有 8 MB 堆（`mm.c` 的 `kmalloc/kzalloc/kfree`），但文件系统的 1 MB 内存盘仍以
`static u8 fs_disk[1MB]` 常驻 `.bss`，把上界余量压到偏紧的 20.0 KB。本轮只改分配位置、
不改任何文件系统语义：

| 项 | 改动前 | 改动后 |
| --- | --- | --- |
| `fs_disk` | 内核构建也放 `.bss` 静态数组 | 内核构建 `#if defined(__aarch64__)` 改 `kzalloc(FS_DISK_BYTES)`，`fs_init()` 首次申请（失败直接返回）；宿主单测仍用静态数组 |
| `.bss`（含 32 KB 内核栈） | 约 1.50 MB | **501,664 B** |
| `kernel_upper` | `0x402fb000` | `0x40206000` |
| 上界余量 | **20.0 KB（20,480 B）偏紧** | **1000.0 KB（1,024,000 B）充裕 OK** |

`fs_init()` 先 `fs_cache_reset()`，堆指针为空才申请，成功后清零再 `fs_format_now()`；
`fs_disk` 的所有访问都走同一指针，内核与宿主单测共用同一份读写/格式化/持久化代码。

判据：`sh check.sh -l 0` PASS（预算守卫越界/段归属/未登记源文件全过）；`test_stage4_fs.py`
**28/28**；`test_behavior.py --compare golden_behavior.txt` 启动日志 + 29 条命令输出**逐字一致**。

## 星办公（LoongOffice）三件套骨架（2026-12-26）

在 macOS 桌面 Dock 常驻「星办公」、经典桌面开始菜单也可打开（`A_OFFICE`，窗口 640×440 专属几何）。
实现为单窗口三标签：顶栏 30px（`文字 / 表格 / 演示`）+ 工具栏（`新建 / 打开 / 保存`）+ 内容区。

| 模块 | 实现与能力 |
|---|---|
| Writer（文字） | 8 KB 文档缓冲（`kzalloc`，默认载入的中文示例文档）；按像素宽度 UTF-8 安全折行绘制、末端光标块、滚轮上翻；退格按码点边界删除、回车换行、ASCII 可打印字符追加；`Ctrl+S` 保存 / `Ctrl+O` 打开 `/home/office_writer.txt`，`Ctrl+C`/`Ctrl+V` 走系统剪贴板；`新建` 清空当前文档 |
| Sheet（表格） | 6 列 × 8 行网格（A–F / 1–8）+ 单元格编辑角标 + 公式栏；点击选中、再点或点公式栏进入编辑，回车提交并下移一行、Esc 取消；递归下降求值支持整数 `+ - * /`、括号、单元格引用（如 `A1`）、`SUM(区间)`（如 `=SUM(A1:A3)`）；`depth>6` 防循环引用、除零/非法公式显示「错误」；预置演示数据 `A1=12,A2=8,A3=4,A4==SUM(A1:A3)`、`B1=2,B2=3,B3=4,B4==SUM(B1:B3)`、`C1==A4+B4` 联动；`保存/打开` 读写 `/home/office_sheet.csv` |
| Slides（演示） | 3 页固定中文幻灯片（「星办公」「三件套」「下一步」）+ 左侧缩略图列 + 16:9 等比画布；`上一页 / 下一页 / 放映` 按钮，滚轮与空格翻页；放映模式深色底（`0x0F172A`）+ 白卡片 + 大号点阵字（按整数倍放大 `fb_query_glyph` 字形）+ 页码，右上角「退出」按钮或点击画面翻页 |

工程接入：`office.c/office.h` 登记进 `KERN_SRCS`；`deskbridge.h` 枚举末尾追加 `A_OFFICE`
（`NAPP` 随之增加，开始菜单 20 项）；`macwm.h` / `rust/macwm.rs` / `rust/baseline/macwm.c`
追加 `MA_CL_OFFICE`（`MA_N=21`，`mac_defs` 末尾登记 640×440 并加入默认 `dock_mask` bit20）；
`macdesktop.c` 图标/配色与 `mac2classic` 映射；`desktop.c` 修正 `hostmac` 判定范围并给
`A_OFFICE` 独立 640×440 开窗几何。字库经 `tools/gen_font.py` 重生成至 **1247 字形**（新增
「将星英衡辨迁颗骨」8 字，`U+2922` 字体无字形未使用）。诊断符号 `g_office_tab/wlen/sr/sc/sedit/slide/playing`
等仅供测试读取，不进 `help`/菜单。

判据：`test_office.py` **38/38 通过**（macOS 侧按 Dock 掩码动态定位图标打开 → 三标签切换 → Writer
输入/新建/打开/保存 → Sheet 演示值/编辑联动/CSV 往返 → Slides 翻页/放映/退出，并校验真实像素与内核状态；
经典桌面侧开始菜单打开、640×440 专属尺寸、切表格、输入与顶栏像素；全程双桌面外壳互不误判）。
新增 `test_office.py` 进 `check.sh` L2 清单；相关回归 `test_drag_close_open.py` **37/37**
（同步修正测试内 16 位 dock 掩码与旧 Dock 布局公式、焦点/激活偏移改 `offsetof` 现算）、
`test_desktop_bridge.py` 26/26、`test_desktop_u.py` 25/25、`test_macdesktop.py` 10/10、
`test_desktop_apps.py` 22/22、`test_desktop_newapps.py` 20/20、`test_desk_extra.py` 25/25、
`test_desktop_interact.py` 10/10、`test_font_w.py` 13/13、`test_boot_desktop.py` 3/3、
`test_resolution.py` 11/11、`test_browser.py` 53/53、`test_iso_boot.py` 12/12 全过；
`sh check.sh -l 0` PASS；行为基线逐字一致；`test_framebuffer.py`、`test_kbd_desktop_w.py`、
`test_mousecal.py` 通过。已知历史遗留：`test_desktop_v.py` 依赖已下线的 `g_music_sel` 等符号，
早于本轮即无法运行（与本次改动无关）。

边界：仍无拼音/中文输入法，键盘输入只支持 ASCII（中文只见于预置示例/界面文案）；字库仅收录当前
界面与文案用到的 1247 个字形，新增中文文案必须重跑 `tools/gen_font.py`；不兼容/不读写
`.doc/.docx/.xls/.xlsx/.ppt/.pptx`；Writer 上限 8 KB，Sheet 仅 6×8 格且单元格文本 64 B、
CSV 缓冲 4 KB（简单逗号换行拼接，不处理引号/逗号转义），Slides 固定 3 页且无导出；公式仅整数
四则与 `SUM` 区间（无小数/百分比/格式/更多函数）；无撤销重做、富文本、插图与多文档管理；macOS
桌面下放映模式按 Esc 会被 Safari 转义序列状态机先行消费，需点右上角「退出」按钮（经典桌面 Esc 可退）。
最新发布 ISO：`iso/LoongOS-71.0-smp.iso`（27,123,712 字节，MD5 `3fd4d0df5ce8b2ba368c32df5086969a`）。

## 桌面丝滑优化：壁纸缓存 + 局部脏区 + 遮挡剔除 + 阴影裁剪（2026-12-26）

目标：让桌面操作更快、「窗口拖动/输入更丝滑」。先用临时探针在 QEMU TCG（800×600）逐帧实测
`gfx_present()` 热点：鼠标微动 **43.9 ms/帧**（其中壁纸 43.77 ms）、聚焦搜索输入 **51.5 ms/帧**
（壁纸 48.18 ms）、拖动 Finder **47.0 ms/帧**（壁纸 44.64 ms）。根因是 `wall_glow()` 不看裁剪区
对 800×600 全屏固定扫 4 团光晕、逐像素还调 1×1 `gfx_fill()`，加上键盘/Spotlight/通知/滚动等
大量 `gfx_damage(full())` 整屏脏区、`draw_windows()` 无遮挡剔除、CJK 字形每次重做二分与
`gfx_blend` 逐像素 `/255`。

| 场景（800×600，周期换算毫秒） | 优化前 | 优化后 | 拆分：壁纸 / 窗口 / 其余 |
| --- | --- | --- | --- |
| 鼠标微动 ×20 | 43.9 ms/帧 | **0.134 ms/帧** | 0.010 / 0.109 / 0.012 |
| 聚焦搜索 +5~6 键 | 51.5 ms/帧 | **2.623 ms/帧** | 0.348 / 0.439 / 1.830 |
| 拖动 Finder ×6 | 46~47 ms/帧 | **1.156 ms/帧** | 0.408 / 0.633 / 0.112 |
| 空闲 1.2s | presents 0 | **presents 0 / redraws 0** | — |

改动要点：

| 层面 | 改动 |
|---|---|
| 壁纸 | `wall_glow()` 范围先夹到 `gfx_clip_current()`，经 `gfx_fb_ptr()` / `gfx_fb_stride()` 直接写 framebuffer，不再逐像素调 `gfx_fill`；新增离屏壁纸缓存 `g_wcache`（`W*H*4 ≤ 4 MB` 时 `kzalloc`，尺寸/配色变化重建，退出 `wall_cache_drop()` 释放，申请失败回退按脏区直画；图片壁纸仍走 `gfx_image_draw`；渐变+光晕公式未变，像素逐字节一致） |
| 局部脏区 | 新增 `damage_window / damage_focus_win / spot_panel_rect / notice_panel_rect`；键盘文本输入、Spotlight 开关与输入、通知点击、Safari 链接悬停与下载面板、Safari 方向键滚动、托管经典 App 按键、贪吃蛇 tick 等改只脏对应窗口/面板，不再 `gfx_damage(full())` |
| 遮挡剔除 | `draw_windows()` 新增 `win_covered_by_higher()`：脏区完全落在更高层窗口不透明内矩形（圆角半径收缩后的内容区）时跳过整窗绘制；打开动画按 `OSC2` 缩放同步计算 |
| 字形快路径 | `glyph()` 增加 64 槽 CJK 直接映射缓存（命中跳过 `fb_query_glyph` 二分与 4bpp 展开）；`gfx_text()` 对 CJK 也做裁剪外跳过；4bpp 前景 RGB 分量外提 |
| 混合除法 | `div255(v)=(v+1+(v>>8))>>8`（`v∈[0,65025]` 与 `v/255` 逐值相等）替代逐像素 `/255`；`gfx_blend` 行外预乘 `src*alpha` 与 `ia=255-alpha` |
| 阴影裁剪 | `shadow_outside_body()`：拖动双层投影与静态单层投影只混合到窗口主体外（右/下两条带 + 4 个 9×9 圆角缺口），主体必盖住的内部像素不再混合；拖动逐帧 11 张截图与改前逐像素完全一致（滤镜/圆角缺口处也一样） |
| 性能计数 | 只读诊断符号 `g_mac_present_cyc/wall_cyc/win_cyc/rest_cyc`、`g_mac_present_n/redraw_n`、`g_mac_frq`（不写入 `help` / 菜单） |
| 测试 | 新增 `test_perf_desktop.py`（4 场景 + Spotlight 开/关面板像素恢复判据 + 阈值断言 + `/tmp/loongos_perf_desktop.json`），登记进 `check.sh` L2「桌面性能基准」 |

判据：`test_perf_desktop.py` **ALL PASS**（鼠标 0.134ms <1.2、聚焦输入 2.623ms <8.0、
拖动 1.156ms <6.0、空闲 presents/redraws=0，Spotlight 关闭后面板区残留差异 0 px）；
`test_office.py` 38/38、`test_macdesktop.py` 10/10、`test_drag_render.py` ALL PASS（固定 UI 差异 0.0000）、
`test_drag_close_open.py` 37/37、`test_desktop_u.py` 25/25、`test_kbd_desktop_w.py` ALL PASS、
`test_desktop_bridge.py` 26/26、`test_desktop_apps.py` 22/22、`test_desktop_interact.py` 10/10、
`test_desktop_newapps.py` 20/20、`test_desk_extra.py` 25/25、`test_minimize.py` ALL PASS、
`test_font_w.py` 13/13、`test_framebuffer.py` PASS、`test_boot_desktop.py` 3/3、
`test_resolution.py` 11/11、`test_mousecal.py` PASS、`test_mousemove.py` ALL PASS、
`test_stage4_fs.py` 28/28、`test_browser.py` 53/53、`test_behavior.py --compare golden_behavior.txt`
逐字一致、`sh check.sh -l 0` PASS（余量 1,015,808 B）、新 ISO `test_iso_boot.py` 12/12。
最新发布 ISO：`iso/LoongOS-71.0-smp.iso`（27,133,952 字节，MD5 `863dffa5ce5a18bbf9f38f5cd70c7ec3`）。

边界：窗口内容仍逐帧重画，未做窗口离屏缓存 / save-under（拖动为旧+新两块矩形并集）；脏区表 32 槽，
超过会整体退回整屏；无 GPU 合成与垂直同步；性能阈值按 800×600、无外接图片壁纸标定；窗口内
Finder 文件格等悬停高亮在鼠标快速移出后要等该窗口下次重绘才清除（历史行为，本轮未改以免增加
鼠标移动重绘量）。

## 经典桌面访达化 + 双桌面切换 + 星办公另存为与文件关联（2026-12-26）

本轮解决三件事：**经典桌面怎么回 macOS 桌面**、**经典桌面文件管理器太不像访达**、
**星办公保存位置固定 + 文本/CSV 默认用星办公打开**。

### 1. 双桌面切换

- **macOS → 经典**：苹果菜单 → `Classic Desktop`（原有）。
- **经典 → macOS**：经典桌面顶栏右侧新增按钮 **「切换到 macOS 桌面」**（800×600 时中心约 714,19）；
  点击后退出经典外壳并由 kernel 层循环拉起 mac 外壳（`run_desktop_switch`，mac→经典→mac 往返都不回串口）。
- 串口兜底：`Ctrl+Shift+F1` 返回终端后，`macdesktop` 进 mac 桌面、`desktop` 进经典桌面。

### 2. 经典桌面「文件管理器」改为访达风格

`desktop.c` 的 `A_FILES` 从深色文本行列表改为与 mac 访达同布局的图标网格界面，默认窗口 560×380：

| 区域 | 内容 |
|---|---|
| 左侧边栏 | 「个人收藏」+ 8 个真实路径：根目录 `/`、用户目录 `/home`、系统配置 `/etc`、程序 `/bin`、临时文件 `/tmp`、设备 `/dev`、进程 `/proc`、软件 `/usr`（不存在的路径点击提示） |
| 顶部工具栏 | 后退/前进历史、当前路径（超宽截断）、`新建文件` / `新建目录` / `删除` 按钮（删除仍二次确认，提示变「确认删除」） |
| 图标网格 | 蓝色文件夹图标 / 白色文档图标、选中蓝底、名称超宽自动 `..`；单击选中、600ms 内再点双击打开（目录进入，文件按关联打开）；滚轮按行滚动 |
| 底部状态栏 | `N 个项目`、操作/错误提示（已建文件/已删/路径过长）、`图标视图` |

保留原有 `fm_path / fm_sel / fm_sel_name / fm_notice / fm_del_armed` 诊断符号与路径过长保护；
过滤 `.` / `..` 点目录。

### 3. 星办公：可选保存位置 + 默认打开文件

- **另存为**：Writer / Sheet 工具栏新增第 4 个按钮「另存为」，打开「选择保存位置」对话框
  （`office.c`）：当前目录路径 + `上级`、快捷位置（根目录/用户目录/下载/临时文件）、
  子目录列表（点击进入，滚轮滚动）、可编辑 ASCII 文件名输入框、`取消` / `保存到这里`；
  键盘 Enter 确认、Esc 取消、退格删字符；文件名无扩展名自动补 `.txt` / `.csv`。
  保存成功后路径写入 `g_off.wpath` / `g_off.spath`，后续「保存 / 打开 / Ctrl+S / Ctrl+O」
  都按当前路径工作；「新建」回到默认路径。
- **文件关联**：`.txt / .md / .log` 默认用星办公 **Writer** 打开，`.csv` 默认用 **Sheet** 打开：
  - mac 访达双击文件（原终端 `cat` 仅保留给其他扩展名）；
  - mac 聚焦搜索文件结果回车（原进 Safari 仅保留给其他文件）；
  - 经典文件管理器双击文件（其他扩展名仍进文本编辑器）。
  新增 `office_is_office_file()` / `office_open_path()`（`office.h`），载入后自动切到对应标签并同步
  `g_office_wpath/spath`、`g_office_last_open_mode` 等只读诊断符号（不进 `help`/菜单）。

### 4. 判据与回归

| 项 | 结果 |
| --- | --- |
| `test_office.py` | **48/48**（新增 Writer/Sheet 另存为选根目录保存、新建/打开复核、经典桌面另存为 Esc 取消、聚焦搜索 readme → 星办公 Writer 打开） |
| `test_desktop_apps.py` | **29/29**（重写为 Finder 风格交互：侧栏进 `/home`、网格单击选中/双击打开；`.dat` 仍测编辑器只读；`.txt`/`.csv` 验证默认进星办公 Writer/Sheet；新建/删除/缩放/不截断复核） |
| `test_boot_desktop.py` | **4/4**（新增经典顶栏按钮切回 macOS 桌面） |
| `test_touch.py` | **5/5**（同步开始菜单 20 项高度） |
| 其余回归 | `test_desktop_u` 25/25、`test_drag_render` ALL PASS、`test_drag_close_open` 37/37、`test_desktop_bridge` 26/26、`test_desktop_interact` 10/10、`test_desktop_newapps` 20/20、`test_desk_extra` 25/25、`test_minimize` ALL PASS、`test_kbd_desktop_w` ALL PASS、`test_font_w` 13/13、`test_framebuffer` PASS、`test_resolution` 11/11、`test_mousecal`/`test_mousemove` PASS、`test_stage4_fs` 28/28、`test_browser` 53/53、`test_perf_desktop` ALL PASS、`test_behavior.py --compare golden_behavior.txt` 逐字一致 |
| 构建守卫 | `sh check.sh -l 0` PASS；内核上界余量 **1,003,520 B（980.0 KB）** |
| ISO 冒烟 | `test_iso_boot.py` 12/12 通过 |

最新发布 ISO：`iso/LoongOS-71.0-smp.iso`（27,146,240 字节，MD5 `3ae0446952538682880a333087b57d52`）。

边界：经典文件管理器一次最多显示 32 项，无多选/拖拽/重命名/复制粘贴/右键菜单与滚动条（滚轮可滚动）；
另存为对话框只支持 ASCII 文件名、不提供新建文件夹，界面为点击选目录而非路径文本输入；「打开」仍读
当前路径，未加打开文件选择框；文件关联仅覆盖 `.txt/.md/.log/.csv`，不解析 `.doc/.docx/.xls/.xlsx/.ppt/.pptx`；
mac 访达打开非关联文件仍用终端 `cat`。


## Rust 全仓再审查：路径 / 加密 / TCP / 网络栈再迁入（2026-12-26）

在既有 14 个 Rust 模块基础上，对当前 `KERN_SRCS` 的 27 个 C 文件与头文件内联逻辑逐块审查，按「外部输入暴露 × 内存安全收益 × 回归成本」再迁入 4 个模块；统一 crate `rust/lib.rs` 现含 **18 个 Rust 模块 + crate 根（6,320 行）**，C 对照基线保留在 `rust/baseline/`：

| 模块 | C 基线 | Rust 实现 | 要点 |
|---|---|---:|---|
| 路径纯函数 | `path.h` 72 行内联 | `rust/path.rs` 55 行 | `path_join`/`path_parent` 改 Rust 导出（`-DLOONGOS_PATH_RUST`），超 cap 不写字节、`out==parent` 自拷贝安全；头文件保留 C inline 作差分基线 |
| SHA-256 / 迭代哈希 / hex / 常量时间比较 | `crypto.c` 328 行 | `rust/crypto.rs` 313 行 | ARMv8 SHA2 指令运行时探测 + 软硬自检，失败回退纯 Rust 软路径；全部溢出用 `wrapping_add`；`ct_memeq` 用 volatile+black_box 防短路 |
| 最小 TCP 状态机 | `tcp.c` 419 行 | `rust/tcp.rs` 442 行 | 校验和、序列号回绕比较、重传 6 次、被动打开、乱序/重复段 ACK、接收缓冲归一化逐分支对齐 |
| 网络栈（ARP/IPv4/ICMP/UDP/DHCP/DNS） | `net.c` 716 行 | `rust/net.rs` 848 行 | 校验和、分片丢弃、ARP 轮转缓存、DHCP option 越界检查、DNS 重试；导出 C 同名状态符号与函数，中文提示逐字节一致 |

构建链与守卫：`build.sh` 的 `KERN_SRCS` 移除 `crypto.c/tcp.c/net.c` 并新增 `-DLOONGOS_PATH_RUST`，删除旧 crypto 特例分支；`rust/build_rust.sh` 每次构建跑 **17 组宿主单测 + 17 组 C vs Rust 逐字节差分**（新增 `test_crypto_diff.c`、`test_tcp_flow.c`，`test_tcpbuf_host.c`/`test_net_host.c` 支持 Rust 分支，`test_path_host.c` 双跑）；`rust/host_stubs.c` 补充 TCP/网络栈宿主弱桩。

判据：`sh build.sh` 与 17 组守卫全过；`test_behavior.py --compare golden_behavior.txt` 启动日志 + 29 条命令逐字一致；`test_nic.py` 全部通过（8 卡 / 4 型号逐卡 DHCP+ping）；`test_browser.py` 53/53；`test_office.py` 48/48；`test_stage4_fs.py` 28/28；`test_boot_desktop.py` 4/4；`test_iso_boot.py` 12/12；内核上界余量 **974,848 B（952.0 KB）充裕 OK**。最新发布 ISO：`iso/LoongOS-71.0-smp.iso`（27,176,960 字节，MD5 `d66f5911f3630e86984db0090f11a0b4`）。

剩余 C 代码按边界保留并逐项说明：`kernel.c`（命令表/启动日志逐字基线/异常汇编）、桌面与 `gfx.c`（framebuffer/字形/回调强耦合）、`browser.c`/`office.c`/`gfxterm.c`（UI 与解析交织，列为下一批候选）、`fs.c`（磁盘格式与指针布局需专项迁移）、驱动层（需逐设备 QEMU 回归）、`mm.c`/`smp.c`/`uefi_stub.c`（页表/启动/UEFI ABI）、第三方 mbedTLS/stb_image 与 `libc_min.c`/`rtc.c`/`deskextra.c` 薄门面。详见 `Rust_全仓再扩展_阶段报告.md`。


## 图形加速与流畅度：GPU 能用吗（2026-12-26 实测）

用户反馈「还是卡的，能不能用上 GPU？」，先测清瓶颈再评估：

- **客户机渲染已很快**：800×600 下鼠标帧 **0.154 ms**、拖动 **1.144 ms**、聚焦搜索输入 **2.454 ms**；60 Hz 连续移动 1.6 秒客户机出 **95 帧**（0.134 ms/帧）。
- **瓶颈在显示通道**：同一段操作，VNC 客户端只收到 **19 次**（virtio-gpu）或 **40 次**（ramfb）FramebufferUpdate，最小间隔 ~30 ms（QEMU VNC 的 30 ms 刷新周期），平均 40–54 ms、最长 266–291 ms。客户机画得再快，画面也只能按这个节奏送到眼前。
- **当前用不上 GPU，且它不是瓶颈**：宿主为 x86_64（无 KVM、无 `/dev/dri`），QEMU 8.2.2 的 `virtio-gpu-pci` 无可用 virgl（`virtio-gpu-gl-pci` 模块加载失败、`egl-headless` 报无 render node）；virtio-gpu 2D 协议没有合成/混合命令，宿主侧就是 pixman 软件搬运；LoongOS 只有 GOP/ramfb/virtio-gpu 2D 线性 framebuffer 后端，没有 DRM/GPU 驱动与 GL 栈。真要走 virgl 需从零实现 virgl 客户端并重写 `gfx.c` 为 GPU 管线，而它只能省下本来就只有 0.13–2.5 ms 的合成时间，改不了 VNC 刷新与 TCG 模拟。
- **能真正改善观感的做法**（已验证可正常进桌面）：本机有图形界面时用 `-display gtk`（不走 VNC 的 30 ms 轮询）；远程用 SPICE（`-display none -spice port=5930,disable-ticketing=on` + remote-viewer）；宿主是 aarch64 且支持虚拟化时加 `-enable-kvm -cpu host`（历史实测全屏填充 x10 比 TCG 快约 50×）；x86 宿主跑 aarch64 只能 TCG，手机 Termux 同样无 KVM，属硬边界。

完整实测数据、GPU 各路径可行性边界与后续路线图见 [GPU加速可行性评估_报告.md](GPU加速可行性评估_报告.md)。


## 键盘输入子系统重写：语义按键事件层 + 各输入框真行编辑（2026-12-26）

用户反馈「把关于键盘的重写吧，太难用了」。旧实现的根因：`usb_kbd.c` 与 `virtio_input.c` 各自把键码直接映射成字节塞进输入 FIFO，方向键 = `ESC [ A/B/C/D` 原始字节；所有输入框只会在末尾追加/退格，于是终端、备忘录、Safari 地址栏、聚焦搜索里按方向键会出现 `[D` 乱码，插入点无法移动，Home/End/Delete/Ctrl+A/E/U/K/W 全部无效；CapsLock、NumLock、小键盘、长按重复、F1–F12 也不完整。本轮整体重写为「Rust 键盘核心 → 语义按键事件 → 各输入框行编辑」三层：

| 层 | 文件 | 内容 |
|---|---|---|
| Rust 键盘核心 | `rust/keyboard.rs`（675 行，新增） | 统一 USB HID boot 报告与 virtio-input 键盘事件：每设备按键表/修饰、CapsLock、NumLock（默认开）、小键盘（NumLock/Shift 切换数字/导航，`* - + /` 恒为运算符）、F1–F4（SS3）/F5–F12（CSI `~`）、方向/Home/End/Delete/Insert/PgUp/PgDn、带修饰方向键 `ESC[1;<m>X`、Ctrl+字母 → 控制字符；自动重复 **500ms 延迟 / 40ms 间隔**；热键 Ctrl+Shift+F1 退出桌面、F12 截图；同报告多键去重、双设备状态隔离；导出 `kbd_core_reset / kbd_core_hid_report / kbd_core_vin_key / kbd_core_tick` |
| 语义按键事件层 | `kernel.c` `kbd_ev_next()` + `loongos.h` `enum KEV_*` / `struct kbd_ev` | 从原字节流解析 Esc / CSI / SS3 / `~` 序列为 `KEV_CHAR / ENTER / BACKSPACE / TAB / ESC / LEFT / RIGHT / UP / DOWN / HOME / END / DELETE / INSERT / PGUP / PGDN`（含 Shift/Alt/Ctrl 修饰位）；未知或私有 CSI 整段吞掉，不再漏字节；串口 shell 仍消费同一份原始字节流（行为基线逐字一致） |
| 输入控件行编辑 | `gfxterm.c`、`macdesktop.c`、`desktop.c`、`office.c` | 终端：`G_cur` 插入点 + 前后段拆分绘制，←/→ 按 UTF-8 码点移动、Home/End/Delete、Ctrl+A/E/B/F/U/K/W、↑/↓/PgUp/PgDn 历史、Tab 补全、Esc 放弃行；备忘录：多行 UTF-8 插入点编辑（↑/↓ 上下行保列、Home/End、Delete、Ctrl+A/E/B/F/U/K/W、PgUp/PgDn 滚动、Tab 插空格、Enter 换行），光标按插入点折行绘制；Safari 地址栏：全选替换、←/→（Alt 按词）、Home/End、Delete、Ctrl+A/B/E/F/K/U/W、Esc 取消恢复原地址；聚焦搜索 Spotlight：插入点编辑 + 回车执行/Esc 关闭；经典文本编辑器：`ed_cur` 行编辑（←/→/Home/End/Delete、↑/↓ 跨行保列、Ctrl+A/E/B/F/K/U），并修复退格未补 `\0` 的缓冲区残留；星办公：`office_key_ev` 映射字符/Enter/Backspace/Tab/Esc，方向/Home/End/Delete/PgUp/PgDn 被吞掉不插转义字节；其它有 `key` 回调的经典 App 导航键同样吞掉；桌面热键仅对无输入焦点时的字符事件生效 |

兼容与边界：旧单字节入口 `gfxterm_key / mac_host_key / classic_host_key / office_key` 保留为单字符事件包装；串口 shell 与启动日志零变化；**仍无中文输入法**（HID 只产 ASCII）；Insert 未绑定功能；编辑器/备忘录不支持选区，Alt+←/→ 按词移动仅 Safari 地址栏支持。

守卫与判据：`test_keyboard_host.c` **52/52**（第 18 组宿主守卫，进 `rust/build_rust.sh` fail fast）；新 QEMU 双桌面脚本 `test_keyboard_ux.py` **114/114**（mac：Spotlight/备忘录/Safari 地址栏/托管终端/CapsLock/长按自动重复 whoami；经典：终端/文本编辑器/星办公/ Ctrl+Shift+F1 退出）；回归全过：`test_behavior.py --compare golden_behavior.txt` 逐字一致、`test_browser.py` 53/53、`test_office.py` 48/48、`test_macdesktop.py` 10/10、`test_desktop_apps.py` 29/29、`test_desktop_interact.py` 10/10、`test_desktop_newapps.py` 20/20、`test_desktop_bridge.py` 26/26、`test_desk_extra.py` 25/25、`test_desktop_u.py` 25/25、`test_kbd.py`、`test_kbd_desktop_w.py`、`test_touch.py` 5/5、`test_mousecal.py`、`test_perf_desktop.py`、`test_boot_desktop.py` 4/4、`test_iso_boot.py` 12/12。内核上界余量 **962,560 B（940.0 KB）充裕 OK**（较上轮少 12 KB，用于键盘状态与行编辑静态缓冲）。完整缺陷清单、迁移内容与文件改动见 [键盘输入重写_阶段报告.md](键盘输入重写_阶段报告.md)。


## SMB2/SMB3 客户端全面支持（2026-12-26）

在既有 Rust 网络栈（`rust/net.rs` / `rust/tcp.rs`）之上，从零实现 SMB2/SMB3 客户端，不依赖 libsmbclient / Samba 库，全部由 no_std Rust + C 胶水组成；统一 crate `rust/lib.rs` 现含 **21 个 Rust 模块**（新增 `smb_crypto.rs`、`smb.rs`）：

| 层 | 文件 | 内容 |
|---|---|---|
| 密码学原语 | `rust/smb_crypto.rs`（840 行，新增） | MD4 / MD5 / SHA-256 / SHA-512 / HMAC-MD5 / HMAC-SHA256 / AES-128 加密 / AES-CMAC / SP800-108 KDF / NTLMv2 `NTOWFv2` 与 NT/LM 挑战响应；纯 Rust 无外部依赖，导出 C ABI `smb_md4 / smb_md5 / smb_hmac_md5 / smb_hmac_sha256 / smb_sha512 / smb_aes_cmac / smb_kdf / smb_ntlmv2_proof` |
| SMB2/SMB3 协议核心 | `rust/smb.rs`（1,770 行，新增） | NEGOTIATE（方言 0x0202 / 0x0210 / 0x0300 / 0x0302 / 0x0311，SMB 3.1.1 预认证完整性上下文 + 链式 SHA-512 预认证哈希）、SESSION_SETUP（SPNEGO/NTLMSSP Type1/2/3，MIC 计算，SMB 3.1.1 `SMBSigningKey` KDF；SMB 3.0/3.0.2 `SMB2AESCMAC` KDF）、TREE_CONNECT/DISCONNECT、ECHO、CREATE/READ/WRITE/FLUSH/CLOSE、QUERY_INFO（stat 与 `FileFsFullSizeInformation` 空间）、QUERY_DIRECTORY、SET_INFO（删除/重命名）、IOCTL 级目录创建/删除、LOGOFF；请求签名 SMB 2.x HMAC-SHA256（截 16B）/ SMB 3.x AES-CMAC，响应验签；错误码映射中文文本 |
| 内核胶水与命令 | `smb_glue.c`（595 行，新增） | 传输回调接 `tcp_connect/tcp_send/tcp_recv/tcp_close`（1400B 分片 ≤ MSS）、`net_dns_resolve`、`rtc_now`；`smb` 命令：`mount/login`（主机/共享/用户/口令/域/端口，`-` 占位空凭据）、`umount/logout/disconnect`、`ls`、`cat`、`get`（远端→本地流式落盘）、`put`（本地→远端）、`stat`、`df`、`rm`、`mkdir`、`rmdir`、`mv/rename`、`echo`、`info`、`help`；挂载成功后经 VFS 在 `/smb` 暴露只读文件系统（`ls /smb`、`cat /smb/文件` 与访达/浏览器可浏览） |
| 接入改动 | `loongos.h`、`kernel.c`、`build.sh`、`rust/lib.rs`、`rust/build_rust.sh` | 新增 SMB 声明与 `cmd_smb`/`kputc`；`CMDS[]` 登记 `smb`（刻意不写进 `help` 与行为基线）；`KERN_SRCS` 追加 `smb_glue.c`；crate 模块与宿主守卫接入 |

**支持矩阵与边界**：方言 SMB 2.0.2 / 2.1 / 3.0 / 3.0.2 / 3.1.1（Samba 4.19 实测全通过）；认证仅 NTLMv2（含访客空凭据走完整 NTLMSSP 流程），不支持 Kerberos / NTLMv1 / SMB1(CIFS)；不支持 SMB3 共享加密（EncryptData）、多通道、集群（ resiliency）、NetBIOS 名称解析（`smb mount` 主机可用 IPv4 或 DNS 名，需先 `net dhcp`）；文件读写为单次 ≤64KB 分块同步阻塞；`/smb` 为只读挂载（`smb get/put/mkdir/mv/rm/rmdir` 提供完整写操作），不支持随机定位写出与文件属性/ACL 修改；`smb` 会话为单会话全局状态；不支持 SMB 目录变更通知与符号链接/流。

判据：`test_smb_host.c` **17/17**（第 19 组宿主守卫，进 `rust/build_rust.sh` fail fast，含 MD4/MD5/HMAC/SHA-512/AES-CMAC/KDF/NTLMv2 标准向量）；`test_smb.py` **37/37**（宿主临时 Samba + QEMU 真内核；覆盖 SMB 3.1.1 全功能：mount/ls/cat/stat/get/put/mkdir/mv/df/echo/info/rm/rmdir/umount、VFS `/smb` 浏览读文件、访客登录、错误口令 -4 不残留会话、SMB 2.0.2 与 SMB 3.0 方言冒烟）；`sh rust/build_rust.sh` **19 组宿主单测 + 17 组逐字节差分 ALL PASS**；`test_behavior.py --compare golden_behavior.txt` 逐字一致；内核上界余量 **828.0 KB（847,872 B）充裕 OK**。完整实现说明、调试要点与测试覆盖见 [SMB全面支持_阶段报告.md](SMB全面支持_阶段报告.md)。

## 浏览器真实站点兼容：TLS 完整化 + HTTP/1.1 / chunked / gzip + 512KB 页面（2026-12-27）

用户要求「把浏览器完全搞定吧先」。逐一排查真实 HTTPS 站点打不开的根因并全部修复，本轮不新增任何命令，`help` 与黄金行为基线保持不变：

| 方向 | 文件 | 改动 |
|---|---|---|
| 根证书 | `tls/certs/root_ca.h` | 内嵌根 CA 由 13 个扩到系统 CA 全量 122 个（约 195KB `.rodata`，解析成功 121 个），补齐 Cloudflare/Google/ISRG/DigiCert 等证书链 |
| 密码套件/曲线 | `tls/tls_config.h` | 启用 ChaCha20-Poly1305（`CHACHA20/POLY1305/CHACHAPOLY_C`）与 P-384（`ECP_MAX_BITS 384` + `SECP384R1`）；`IN_CONTENT_LEN` 8192 → 16384，接收大 TLS record 不再报 `BAD_INPUT_DATA` |
| TLS EOF 语义 | `tls/tls_api.c`、`tls/tls_api.h`、`rust/tcp.rs`、`rust/baseline/tcp.c`、`loongos.h` | 对端 FIN 后 `tcp_recv` 在 `CLOSE_WAIT` 不再空等到超时；`bio_recv` 报 `CONN_EOF`，`tls_api` 新增 `g_tls_eof` 区分「对端关闭」与「读取超时」 |
| HTTP/1.1 与编码 | `browser.c`、`browser.h`、`inflate.h`、`inflate.c` | 请求改 HTTP/1.1（Host 带端口、`User-Agent: LoongOS-Safari/71.0`、`Accept-Encoding: gzip, deflate`、`Connection: close`）；新增原地 chunked 解块、纯逻辑无分配 DEFLATE/gzip/zlib 解压（`inflate.c`：stored/fixed/dynamic、gzip 多 member + CRC32/ISIZE）；按 Content-Length / chunked 终止符 / EOF 及时收尾 |
| 容量 | `browser.h`、`browser.c` | 单页上限 64KB → 512KB（`BR_PAGE_MAX`），行宽 256 → 2048，链接 64 → 512；`Content-Length` 明确超限且未压缩时快速报 `BR_E_BIG`；二进制下载走同一套解码链路（整包上限 512KB） |
| 测试 | `test_inflate.py`、`test_inflate_host.c`、`test_browser.py`、`check.sh` | 新增 81 项解压宿主测试（多级别/多策略/损坏流/截断/多 member）并登记 L2；端到端新增 gzip / chunked / gzip+chunked / 90KB 大页 / 超 512KB 报错断言 |

**实测踩坑（均为 QEMU 真实流量定位）**：

1. 真实站点握手失败 `g_tls_last_err=-14848`：证书链含 secp384r1，配置只开 P-256 → `UNKNOWN_NAMED_CURVE`；同时部分站点优先 ChaCha20-Poly1305。
2. `github.com` / `www.sina.com.cn` 刚收到 2.8~11KB 就断：`MBEDTLS_SSL_IN_CONTENT_LEN=8192` 小于对端 16KB 记录，`fetch_input` 直接返回 `BAD_INPUT_DATA(-28928)`；用 QEMU `filter-dump` 抓包与 TCP 状态逐项核对后确认。
3. 302/404 等无 `Content-Length` 响应要等 6×4 秒超时：对端发 FIN 后 TCP 状态 `CLOSE_WAIT` 仍空等；修好 EOF 后本地测试 302/404 全部即时返回。

**真实站点冒烟（QEMU user-net + 真内核）**：`https://github.com` 保存 524288 字节（按 512KB 上限截断）、`https://www.sina.com.cn` 401377 字节（完整解压）、`https://www.bing.com` 217149 字节、`https://www.qq.com` 138864 字节、`https://www.baidu.com` 17143 字节、`https://example.com` 577 字节、`http://example.com` 577 字节均成功；`zh.wikipedia.org` 在测试环境宿主机本身 TLS 握手超时（网络不可达，非浏览器问题）。

判据：`test_inflate.py` **81/81**；`test_browser.py` **57/57**；`sh check.sh -l 0` PASS（构建+三道守卫）；`test_behavior.py --compare golden_behavior.txt` 逐字一致；内核上界余量 **660.0 KB（675,840 B）充裕 OK**；最新发布 ISO：`iso/LoongOS-71.0-smp.iso`（27,490,304 字节，MD5 `45f53fee130c08920adf70f4e5d564f9`）。

边界：仍不支持 JS / CSS / Cookie / POST / 表单 / 多标签；仅 TLS 1.2（无 TLS 1.3）；证书不校验有效期/吊销（未接入 RTC）；HTTP 与页面解析仍在 UI 线程同步阻塞；页面与下载整包进内存（单页 512KB、下载 512KB 上限），不支持流式大文件；gzip 仅解压不压缩上传；不支持代理与 HTTP/2、HTTP/3。

# LoongOS 开发者指南（59.0-A）

> 面向第三方开发者：如何为灵珑系统 / LoongOS 编写用户态程序、调用系统 API、参与内核开发。
> 本文对应内核版本 `LoongOS 59.0-A-devapi`。所有示例均已在 QEMU TCG 端到端验证。

---

## 1. 这是什么

LoongOS 是一套从 `boot.S` 开始手写的 64 位 ARM（aarch64）裸机内核，不基于 Linux 或 BSD。开发者视角下它提供：

- 一个 **SVC 系统调用 ABI**（用户态 ELF ↔ 内核，共 36 个号，0~35）
- 一套 **无 libc 的用户态开发方式**：`-nostdlib` 静态 ELF，链表加载地址
- 一个纯 C 头文件 SDK **`loslib.h`**，把所有 syscall 封装成 `los_*` 函数
- 一个可运行的 **API 演示程序** `user/u60_api.c`

用户态程序跑在 **EL0**，内核在 **EL1**；用户程序只能经 `svc #0` 与内核通信，触碰内核地址会被拒绝或杀进程（见 `user/bad.c`）。

---

## 2. 开发环境

| 项 | 要求 |
| --- | --- |
| 交叉编译器 | `aarch64-linux-gnu-gcc`（本项目用 13.3） |
| 模拟器 | `qemu-system-aarch64`（`-machine virt,gic-version=2 -cpu cortex-a57`） |
| 宿主构建 | Linux，Python 3（判据脚本） |
| 可选 | Docker（LOONG 软件源端到端判据） |

无需 libc、无需第三方库——SDK 全部是内联函数，只发 SVC。

---

## 3. 编译与运行你的第一个程序

### 3.1 最小程序

```c
/* myapp.c */
#include "loslib.h"

int main(void) {
    struct utsname u;
    los_uname(&u);
    los_puts("Hello from ");
    los_puts(u.sysname);
    los_puts("\n");
    los_exit(0);
    return 0;
}
```

### 3.2 编译命令

```sh
aarch64-linux-gnu-gcc \
  -nostdlib -ffreestanding -static -fno-stack-protector -fno-pie -O2 -Wall \
  -Ttext=0x40240000 -Wl,--build-id=none -Wl,-z,max-page-size=0x1000 \
  -I本体/user -o myapp.elf myapp.c
```

> `-Ttext=0x40240000` 必须落在 `[USER_BASE, USER_END)` 内（当前 `USER_BASE=0x4023c000`，`USER_END=0x40400000`）。写错链接地址会被内核 ELF 加载器拒绝。头文件路径指向 `本体/user`，`loslib.h` 会自动包含 `user.h`、`usys.h`、`proc.h`、`sched.h`。

### 3.3 放进系统并运行

用系统的 base64 文件通道注入（任意二进制安全）：

```sh
# 在 LoongOS shell 里：
b64in /home/myapp
# 逐行粘贴 base64（76 字符/行），输入 . 结束
run /home/myapp
```

或参与内核构建：把源文件加进 `build.sh`（参照 `u60_api.c`），编进镜像后直接 `run`。

---

## 4. 调用约定（ABI）

- `x8` = syscall 号，`x0/x1/x2` = 参数，返回值在 `x0`
- 返回约定：**0 = 成功，-1 = 失败**（`getrandom` 返回实得字节数）
- 用户传入的指针必须落在用户区 `[USER_BASE, USER_END)`，内核逐一用 `u_range_ok()` 校验；非法指针返回 -1
- 结构体全部**定长、无指针、显式对齐**，用户态与内核用同一头文件（`usys.h`）保证逐字节一致

不要直接内联汇编发 SVC——用 SDK 的 `los_*` 封装即可；确实需要时用 `user.h` 的 `sys_call`/`sys_call3`。

---

## 5. API 参考

### 5.1 基础 I/O 与进程（历史 ABI，0~27，逐字稳定）

| SDK 函数 | syscall | 说明 |
| --- | --- | --- |
| `los_puts(s)` / `los_putc(c)` / `los_putdec(v)` / `los_puthex(v)` | 0 | 串口输出（老 `write(ptr,len)` 用法） |
| `los_open(path)` / `los_read(fd,b,n)` / `los_close(fd)` | 2/3/4 | POSIX 风格文件（fd 1/2 是串口） |
| `los_getcwd(b,n)` / `los_chdir(p)` | 6/7 | 当前目录 |
| `los_getpid()` | 8 | 当前 pid |
| `los_stat/fstat/dup/dup2/pipe` | 9~13 | 元数据 / 复制 fd / 管道 |
| `los_mkdir/unlink/rename/creat/getdents` | 14~19 | 目录与文件操作 |
| `los_vfsread/vfsinfo` | 20/21 | 读 `/proc` `/dev` 伪文件 |
| `los_fork/wait/procexit/execve` | 22~25 | 进程模型（合作式） |
| `los_yield()` / `schedstat` | 26/27 | 让出 CPU / 调度统计 |

### 5.2 开发者 API（59.0-A 新增，28~35）

这些是**纯转发型** syscall：复用内核已有能力，无新增算法。

#### `long los_clock_gettime(int clk, struct utime *t)`
- `clk=0` 墙钟：PL031 RTC 的真实 Unix 秒（`t->nsec=0`）
- `clk=1` 单调钟：`cntpct_el0 / cntfrq_el0`
- `struct utime { u64 sec; u64 nsec; }`（16B）
- 返回 0 / -1

#### `long los_getrandom(void *buf, unsigned long len)`
- virtio-rng 真随机数
- 返回**实得字节数**（可能小于 len）；无 virtio-rng 设备返回 -1
- 应用需检查返回值，不能假定填满

#### `long los_uname(struct utsname *u)`
- 填充系统信息（4×16B 定长字符串）：
  - `sysname="LoongOS"` `release="59.0-A"` `version="loong-dev-api"` `machine="aarch64"`
- 返回 0 / -1

#### `long los_getppid(void)`
- 返回父进程 pid；根进程（pid=1）的父返回 0

#### `long los_nanosleep(const struct utime *t)`
- 教学实现为**忙等**（非真正阻塞调度），上限 2 秒防卡死 shell
- 返回 0 / -1

#### `long los_fsstat(struct ufsstat *s)`
- 内存盘块位图统计；`struct ufsstat { u32 used_bytes, total_bytes, blocks, reserved; }`

#### `long los_meminfo(struct umeminfo *m)`
- kmalloc 堆统计；`struct umeminfo { u32 used_bytes, peak_bytes, live_objs, fail_cnt; }`

#### `long los_uptime(struct utime *t)`
- 单调运行时间（同 clock_gettime 的单调钟）

---

## 6. SDK（`loslib.h`）设计

`user/loslib.h` 是开发者的单一入口，层级：

```
u60_api.c
  └── loslib.h        ← 你 include 这个
        ├── user.h     ← sys_call/sys_call3 + 老 u_* 封装
        │     ├── usys.h   ← syscall 号 + struct ustat/utime/utsname/...（ABI 契约）
        │     ├── proc.h   ← fork/execve/wait/procexit 号
        │     └── sched.h  ← yield/schedstat 号
        └── los_* 友好封装
```

提供：
- 输出工具：`los_puts/putc/putdec/puthex/print_time`
- 全部 syscall 的 `los_*` 封装
- 统一返回约定与注释

新增 API 的标准流程：①`usys.h` 加号与结构 → ②`kernel.c` 的 `svc_dispatch` **末尾**追加分支 → ③`loslib.h` 加封装 → ④写 `user/uXX_*.c` 示例 → ⑤`build.sh` 登记 → ⑥宿主单测 + `test_roundXX.py` 判据 → ⑦golden 29 零扰动。**绝不修改 0~27 的分支**。

---

## 7. 完整示例

见 `user/u60_api.c`（可运行范例），演示了 uname、墙钟/单调钟、uptime、随机数、fsstat、meminfo、pid/ppid、nanosleep 的全部调用与打印。判据 `test_round60.py` 会逐项核对其输出数值。

---

## 8. 约定与边界（诚实声明）

1. **无 libc**：没有 malloc/printf/标准库，字符串与输出用 SDK 自带工具。动态内存需自行经 syscall 暴露（当前未开放用户态 brk）。
2. **教学 TCP 单连接**：网络栈是 RFC 子集，无乱序重组/拥塞控制，一次只维护一条连接；LOONG 下载已针对常见场景修复并端到端验证，但未覆盖所有网络拓扑。
3. **明文 HTTP**：LOONG 软件源走明文 HTTP，仅限可信内网，勿暴露公网。
4. **nanosleep 是忙等**：不触发调度让出；需要让出用 `los_yield()`。
5. **真机 KVM 未执行**：判据环境为 QEMU TCG；宿主无 aarch64 KVM，未做真机 KVM 双路验证，不冒充。
6. **golden 零扰动**：所有新 API 追加在 ABI 末尾，29 条 golden 行为基线与老 ELF 程序逐字不变。

---

## 9. 判据与质量保障

| 测试 | 覆盖 | 结果 |
| --- | --- | --- |
| `test_tcpbuf_host.c` | TCP 接收缓冲读写游标一致性（修复前 FAIL，修复后 PASS） | 6/6 |
| `test_round60.py` | 开发者 API 端到端 + golden 零扰动 | 16/16 |
| `test_loong.py` | LOONG 包管理器端到端（含大包下载） | 16/16 |
| 全套宿主单测 | loong 89 / sched 72 / net 52 / fs 30 / proc 30 / fdtab 47 / vfs 35 / usysfd 57 / mmrtc 37 / crypto 16 | 全过 |
| `run_regression_r.sh` | 15 项资源/长稳/网络/安装回归 | 见判据报告 |

> 原则：不接受"串口自报通过"。落盘字节数用 `ls` 独立读、SHA256 独立重算、程序输出必须是真实 ELF 在 EL0 跑出来的。

---

## 10. macOS 风格桌面（60.0-M：内核原生）

LoongOS 在 `desktop.c`（类 Windows 桌面）之外，新增第二套**内核原生**的 macOS 风格桌面，逻辑与 UI 分离，交互规则严格对齐 macOS 原生行为。

### 10.1 进入与启动模式（60.0-P 更新）

- **开机默认进 macOS 桌面**（60.0-P 起）。`kernel.c` 读 fw_cfg 项 `opt/loongos.boot`：值为 `classic` 才进原自研桌面(P系列)，缺省一律进 macOS。回归判据靠 QEMU 传 `-fw_cfg name=opt/loongos.boot,string=classic` 继续测原桌面，**断言逻辑一行不改，golden 逐字零扰动**（golden 环境无帧缓冲，mac 桌面降级日志与原 desktop 完全相同）。
- **桌面互换**：在 macOS 桌面点左上角苹果菜单 → `Classic Desktop` 进入原自研桌面；串口 shell 敲 `macdesktop` 进 macOS、`desktop` 进原桌面。`q` 或 Ctrl+Shift+F1 退出桌面回串口。
- `macdesktop` 是**新增可选命令**，不进 help、不改 golden。

### 10.2 模块划分

| 文件 | 职责 |
| --- | --- |
| `macwm.h` / `macwm.c` | **交互内核**：纯逻辑、无硬件依赖、宿主可单测。`struct mac_state`（430B）承载 App/窗口/焦点/Dock 全部状态；`mac_dispatch(evt,a,b)` 是唯一状态变更入口 |
| `macdesktop.c` | **渲染 + 输入适配**：把 `mac_state` 画成三段菜单栏/Dock/窗口（复用 `gfx.c` 原语），把键鼠翻译成 `mac_dispatch` 事件 |
| `test_macwm_host.c` | 宿主逻辑单测（57 条） |
| `test_macdesktop.py` | QEMU 端到端（10 项，QMP 读 `g_ms.active_app` 验证焦点联动 + screendump + 拖动） |
| `test_boot_desktop.py` | 开机默认进 macOS + 苹果菜单 Classic Desktop 切回原桌面（3 项） |
| `test_desktop_u.py` | 桌面交互细修：z 序越界仍渲染、拖动边界、Dock 重开窗、菜单切换（25 项） |
| `test_desktop_v.py` | 桌面细致化：内容区控件、窗口缩放、右键菜单、照片/音乐/邮件、启动台、聚焦搜索（43 项） |
| `test_font_w.py` | 思源黑体 4bpp 字库：格式、源码缺字、ELF 大小、屏幕灰阶（13 项） |

### 10.3 核心交互语义（与 Web 版 wm_core.js 逐条一致）

- **App / 窗口完全解耦**：一 App 拥有 0..N 窗口；红按钮只销毁该窗口，App 仍后台运行、Dock 圆点保留；只有 `quit` 才结束进程。
- **全局焦点是 `active_app`**（不是活动窗口）：桌面永远属于 Finder，不存在"无焦点"态；三段菜单栏中间段只绑定 `active_app`。
- **焦点联动三路径**：点窗口→激活其 App；点桌面空白→激活 Finder；Cmd+Tab（本内核以 Ctrl+Tab 代）→按 MRU 切换——三者都同步刷新菜单栏。
- **红黄绿按钮**：红=关窗不退出；黄=最小化进 Dock 右侧（点击缩略图恢复）；绿=全屏独占一个 Space；zoom 为普通放大不建 Space。
- **Dock**：图标=App 实例，圆点=运行中；左侧 Finder/启动台常驻不可移除；点未运行→启动，点已运行→不新建进程只切前台；常驻项拖出无效。

### 10.4 扩展一个 App

在 `macwm.h` 的 `enum mac_app` **末尾**追加编号、`macwm.c` 的 `mac_defs[]` 与菜单表加对应项，即可出现在 Dock 与开始菜单；渲染主题色在 `macdesktop.c:app_tint()` 加分支。逻辑事件仍走 `mac_dispatch`，无需改输入层。

### 10.5 内存与地址

新增模块使内核 `.text` 增长约 12KB，经链接脚本 4KB 对齐链传导顶到用户区；按项目历史惯例把 `USER_BASE` 由 `0x4023c000` 上移到 `0x40244000`、用户程序 `-Ttext` 同步到 `0x40248000`（落在新用户区内）。`USER_END=0x40400000` 不变，128MB RAM 空间充裕。`run_regression_r.sh` 15/15、`test_round60.py` 16/16 验证用户程序与 golden 零扰动。

### 10.6 流畅度与视觉优化（60.0-P）

- **局部脏区重绘**：`damage_ui()` 只登记「菜单栏 + Dock + 可见窗口」，点击/焦点变化不再整屏重绘，省掉大片纯壁纸区的逐像素混合；拖动沿用旧/新窗口两块脏区。
- **柔和径向光晕**：`gfx.c:gfx_soft_circle()` 让壁纸光晕 alpha 从中心二次衰减到边缘，去掉实心圆硬边色块。
- **真实墙钟**：菜单栏时间读 PL031 RTC（`rtc_now`/`rtc_breakdown`），显示 `Fri 22:13` 这样的本地时分，不再写死。
- **苹果菜单 Classic Desktop**：下拉菜单最后一项切回原桌面，菜单矩形与命中测试共用 `menu_rect()`，开合时单独登记脏区保证局部重绘正确。

### 10.7 交互修复与中文适配（60.0-Q）

本轮基于真机实际上手（QEMU screendump + QMP 坐标注入）复现并修复三类高频问题：

- **鼠标光标可见**：此前桌面只跟踪坐标却不绘制指针，用户「看不到鼠标」。新增 `gfx.c:gfx_cursor()`——经典白色箭头 + 深色描边 + 右下投影，任意深浅背景均清晰。渲染层 `mac_redraw()` 每帧把光标画在最上层；主循环在坐标变化时登记「旧光标框 + 新光标框」两块脏区，实现擦旧画新、无拖尾。光标框宏 `CURSOR_BOX_W/H` 覆盖箭头与投影。
- **窗口关闭残影**：点红按钮/最小化/全屏后，旧窗口 `used=0` 或变形，而 `damage_ui()` 只登记当前仍可见的窗口，旧区域无人重绘 → 残留旧像素。修复：在 `on_press()` 处理三色按钮与键盘 `w/m` 关窗前，先记录窗口旧矩形，`dispatch` 后显式 `damage_pad(oldwin,12)` 擦除；同时把按钮命中坐标由 `b.x` 统一为渲染矩形 `r.x`（全屏窗口也正确）。
- **中文与字符适配**：`macwm.c` 逻辑层菜单表保持英文（宿主 57 项单测依赖），渲染层 `macdesktop.c` 新增 `zh_menu()` 映射，菜单栏/下拉菜单/窗口标题/各 App 内容/Spotlight 全部显示中文，且命中测试的宽度计算与渲染共用同一映射，避免错位。状态栏时间改为中文「周五 22:51」。用 `tools/gen_font.py` 增量补 32 个显示字（927 字形，仅 +1.1KB rodata），原字形字节不变；`--check` 确认显示字符串零缺字，无豆腐块。
- **验证**：逻辑单测 57/57、macOS 端到端 10/10、启动/切换 3/3、用户 ELF 16/16、全套回归 15/15（含 golden 逐字零扰动）、ISO 冒烟 12/12；guard 四项通过，上界余量 4KB（关注档，仍安全）。
- **字库维护约定**：新增中文显示文本后，先跑 `python3 tools/gen_font.py --check`，把缺字加进脚本 `EXTRA` 再 `python3 tools/gen_font.py`，最后重编译。勿全量重生成（会顶穿 rodata 预算）。

### 10.8 Dock 布局与悬停修复（60.0-R）

真机上手发现 Dock 两处视觉 bug：

- **底板横跨全屏 / 图标只挤左侧**：`dock_x0()` 把废纸篓按「紧跟图标组、+16 分隔」计入居中 total，但 `dock_items()` 却把废纸篓坐标硬编码为 `gfx_width()-DOCK_ICON-8`（屏幕最右），两者不一致导致底板被拉到全屏宽、App 图标挤在左半段、中间留出约 160px 空白毛玻璃。修复：废纸篓坐标改为循环结束后的 `x+16`，与 `dock_x0()` 的 total 计算严格对齐，Dock 紧凑居中；App 区与废纸篓之间画一条竖向分隔线（macOS 风格）。
- **废纸篓被误放大**：悬停放大条件 `apps[i]==g_hover_dock && wins[i]<0` 在「无悬停(g_hover_dock=-1) + 废纸篓(apps=-1, wins=-2)」时误成立，使废纸篓常态处于放大上移态。修复：条件收紧为 `apps[i]>=0 && wins[i]==-1 && apps[i]==g_hover_dock`，仅真正的 App 图标参与悬停放大，`draw_dock()` 与命中测试 `dock_app_at()` 同步修改。
- **验证**：悬停只有对应图标放大、废纸篓恢复常大小；点击 App 正确激活并置顶窗口、无残影；逻辑 57/57、端到端 10/10、启动切换 3/3、全套回归 15/15（含 golden 零扰动）全通过；guard 四项 OK，余量 4KB。

> **布局约定**：Dock 所有项（App 图标 / 最小化缩略图 / 废纸篓）统一由 `dock_items()` 按序累加 x 生成，`dock_x0()` 的 total 必须与之一致；任何新增 Dock 项都要同步这两处，否则居中错位。

### 10.9 真机调试载板（60.0-S，硬件方向）

用户有一张免费 PCB 打样券，希望做一块 LoongOS 能用上的板子。目标硬件为网心云 OEC/OEC-turbo（RK3566）。

- **定位诚实说明**：LoongOS 当前仍是 QEMU virt 裸机内核——串口 PL011 硬编码 `0x09000000`、UEFI 启动、ramfb 显示、virtio/NVMe 存储，与 RK3566 真机（16550 UART2@`0xFE660000`、BootROM→U-Boot、VOP/HDMI、eMMC/SATA）全不匹配，内核镜像无法直接烧进 OEC 运行。这是软件移植鸿沟，非 PCB 能填平。
- **板子价值**：物理层 UART TX/RX/GND、复位、MASKROM 短接、SPI 屏信号跨芯片通用。做了「LoongOS × OEC 真机调试载板」——CH340C USB-TTL（1500000/8N1，接 UART2）、一键 MASKROM 刷机（短接 1V8/GND 替代捏电容）、一键复位、SPI 屏排针、电源/收发 LED。2 层 100×100mm，KiCad 7 设计，freerouting 自动布线（386 段走线+16 过孔+GND 覆铜），Gerber 可直接打样。
- **飞线方案**：OEC 主板精确点位图有防盗链，故板子按「信号名」飞线（J2 六脚按名焊到主板对应点），不赌猜测坐标；焊接前用万用表确认点位。
- **交付**：`/workspace/LoongOS-OEC-调试载板/`（README 设计说明、原理图、BOM、布线预览、可复现构建脚本 gen_pcb.py/import_route.py/build_all.sh、Gerber.zip）。
- **LoongOS 真机移植路径**：① 串口 PL011→RK3566 16550（基址 0xFE660000、1.5Mbps）打通串口 shell（最小里程碑）；② UEFI stub→U-Boot 加载、链接地址改 SDRAM、处理 MMU；③ virtio/NVMe→eMMC/SDMMC；④ ramfb→VOP/HDMI 或 SPI 屏；⑤ GIC/SMP 适配。完整移植是数周至数月的系统工程，本板解决第①步的调试通道。

### 10.10 中文字符适配收尾与桌面去占位（60.0-T）

延续"亲手用一遍再修"的方式，用 QEMU + screendump 复现并修复三处影响观感的问题：

- **开机默认单窗**：原三窗按 (70,54)/(150,96)/(230,138) 等距阶梯叠放，互相遮挡呈"折叠卡片/示意图"观感。`macdesktop_run()` 改为开机只开一个 Finder 窗口（560×380 居中），其余 App 靠 Dock 点击打开——更贴近真机 macOS 的干净桌面。
- **内容区去占位感**：`content_finder()` 加"个人收藏"小标题与选中高亮、圆形前进/后退钮、视图切换格、带标签和高光的文件夹、底部状态栏，列数按窗宽自适应；`content_safari()` 改起始页风格（标签栏 + 圆角地址栏 + 常用站点卡片 + 不等长正文条）；`content_notes()` 加日期与正文段落。
- **备忘录行距**：标题/副标题原差 14px < 字高 16px 重叠 2px，改差 18px 清晰分离。
- **字库占位字形**：`font_cjk.h` 里 22 个符号/标点（← → ≈ ≤ ≥ ①②③④⑤ ⚠ ✅ ✓ ❌ § · × — … 」 ！ ：）是早期 Droid 字体缺字落下的 `0x04,0x20` 两竖线占位符。用 Noto Sans CJK SC 正确重渲染**替换**（非新增，字形总数与 rodata 不涨）。新显示文本补入 愉/祝/钮/年/拽/藏/南 共 7 字（`tools/gen_font.py` 的 EXTRA 追加），全量显示字符串缺字归零。

> **约定**：改中文显示字符串后，先把新字加进 `tools/gen_font.py` 的 `EXTRA`，跑 `python3 tools/gen_font.py --check` 确认缺字，再 `python3 tools/gen_font.py` 增量补字并**重编译**。只补显示字符串里真正要画到帧缓冲的字，勿全量重生成（源码含 1200+ 码点，会顶穿 rodata 上界守卫）。校验符号用"非空行样式数 > 2"判定是否已脱离两竖线占位。

- **判据适配**：开机布局变化使 `test_macdesktop.py` 的拖动判据读错窗口（原读 wins[0]=Safari，现 wins[0]=Finder，被拖的是 wins[1]=Safari）。改为 `wins[1].b.x` 偏移 = `WIN0X_OFF + sizeof(mac_win)` 动态计算，标题栏点击坐标同步更新。10/10 通过，拖窗 90→170 生效。
- **验证**：端到端 10/10、启动切换 3/3、round60 16/16、P3 手感跟随 5/5/闪烁 0、字体 check 934 字缺字 0、guard 四项通过余量 4KB。逻辑层 `macwm.c` 未改，宿主 57 项单测不受影响。

### 10.11 桌面交互细修：z 序、边界、菜单与聚焦搜索（60.0-U）

用户实测"拖动时窗口会消失"。用 QMP 连续点击标题栏复现，根因是**层级号与渲染遍历范围不一致**：

- **z 序越界（核心）**：逻辑层 `w->z = ++st->ztop` 永不归一化，渲染层 `draw_windows()` 按 `z == pass+1` 取窗口（只认 1..`MAC_NWIN`）。第 12 次点击把 z 抬到 13 后，该窗口永远匹配不到 pass，**整块跳过绘制**——窗口还在、还能点、还在 focused，就是不画。
  - 逻辑层：`macwm.c` 新增 `z_compact()`/`next_z()`。z 逼近 200 时把在用窗口按原 z 升序压紧成 1..n（保持相对层级），避免 `unsigned char ztop` 到 255 回绕后老窗口跳到最顶层。5 处自增统一走 `next_z()`。
  - 渲染层：`draw_windows()` 改为按 `(z<<4)|下标` 唯一键升序逐层绘制，**不再假设 z 落在 [1,MAC_NWIN]**，同 z 的两个窗也不会互相吞。
- **拖动边界**：y 上限从 `H-TITLE_H` 收到 `H-DOCK_H-TITLE_H`（标题栏不再沉进 Dock 区——`on_press` 里 Dock 判定优先于窗口，沉下去就再也抓不出来）；x 上限从 `W-60` 收到 `W-140`（至少留三色按钮 + 标题可抓）。
- **拖动重绘**：新旧位置先并成包围盒**一次**重绘（原来分两块 clip，快速甩动时中间态留在 framebuffer，看起来像窗口被削掉一角）；松手时再登记一次整窗落地重绘，杜绝残留。
- **新窗口错开**：`do_new_window()` 的错开步长改用**全局在用窗口数**。原按本 App 窗口数算，导致每个 App 的首窗都在 (90,60) 完全重叠，点 Dock 开新 App 看不出开了什么。
- **Dock 重开窗**：`do_dock_click()` 在 App 仍 running 但 `win_count==0` 时调 `do_new_window()`（`no_window` 的 Launchpad 除外），修掉"关光窗口后点 Dock 没反应"。
- **菜单**：`kind==2`（App 菜单）之前**完全没有命中分支**，下拉内容还是菜单栏段名的复制品。新增 `struct m_item` 子项表（文件/编辑/显示/前往/窗口/帮助/格式/历史/书签/终端/控制），`menu_rect()` 高度按 `seg_count()` 动态算，点击映射到 `MACT_*` 真正执行；菜单打开时点另一段直接切换；点菜单外只关菜单、这次点击继续处理（不再被吞）。
- **聚焦搜索**：之前只是写着"键入以搜索应用…"的装饰面板。现在键盘输入先进 `g_spot[]`，`mac_spotlight_search()` 实时命中 App 与四则运算，回车打开首个命中、Esc 关闭、退格删除；面板 alpha 252 避免透出下层文字。
- **时钟**：主循环每 64 帧读一次 RTC，分钟变化只登记菜单栏右侧 150px 脏区，时间不再停在进桌面那一刻。
- **BSS 回收**：新增交互状态让 `.bss` 跨页，上界余量 4096→0 被 guard 禁止构建。`gfxterm.c` 的 `GT_HIST` 12288→8192（终端历史约 340→227 行）回收整 4KB；未动文件系统缓存/网卡池/ELF 装载缓冲等有契约含义的缓冲。
- **判据**：新增 `test_desktop_u.py` 25 项（z 越界后仍渲染、右下极限夹取、Dock 重开窗、菜单切换/执行、聚焦搜索回车、最小化恢复、全屏进出）。`test_macdesktop.py` 的 Safari 标题栏坐标随全局错开更新为 (300,98)，10/10。合计 25/25 + 10/10 + 3/3 + 16/16 + 宿主 36/36 + P3 手感全过，余量 4KB。
- **已知限制**：内容区控件（Finder 侧边栏、Safari 地址栏）仍不可点，属下一阶段"App 内容可交互"；聚焦搜索仅 ASCII，中文需 IME；废纸篓未实现窗口。

### 10.12 桌面细致化：每个可见控件都能点（60.0-V）

60.0-U 修的是"窗口会消失"，这一轮修的是"看着像界面、点下去没反应"。核心是把**绘制与命中共用同一组坐标函数**，再逐块补行为：

- **内容区分派**：新增 `content_click(wi, c, x, y)`，窗口内容区按下后按 App 分派。坐标函数 `finder_cell()`/`finder_side_row()`/`finder_nav_rect()`/`calc_key_rect()` 同时供绘制与命中使用——此前各写一套常量，必然出现"看得见点不到"。
- **五个 App 真可操作**：Finder（侧边栏 + 历史栈前进后退 + 单击选中/双击启动 + 四格切列数）、Safari（地址栏可输入回车导航 + `< >` 翻页 + `+` 新窗 + 刷新进度条）、备忘录（列表切正文）、计算器（真四则，`long long` 定点 ×1000，裸机未开 FPU）、终端（help/uname/ls/pwd/whoami/clear/date/echo/exit，4 行历史）。
- **窗口手感**：双击标题栏最大化/还原（全屏态双击标题条也认，`is_title_strip()`）；右下 18×18 缩放热区 + 斜线抓手（悬停加深）；三色按钮非活动灰化、悬停显示 × − ⤢；拖动过的窗口作废本次双击（`g_click_win=-2`）。
- **双击用真实时间**：`cntpct_el0`/`cntfrq_el0` 做 500ms 窗口 + ±4px 位移阈值。按帧计数会因空闲帧率极高而时灵时不灵。
- **菜单/Dock/右键**：下拉项标快捷键、悬停蓝色高亮；Dock 悬停放大 + 名称气泡（脏区 `DOCK_H+38`）；桌面右键＝改墙纸/打开访达/关于本机，标题栏右键＝关闭/最小化/全屏；三套壁纸循环。
- **照片/音乐/邮件去占位**：`content_photos()` 用渐变天空 + 太阳 + 两层抛物线山丘画缩略图；`content_music()` 封面 + 进度条 + 上一首/播放暂停/下一首 + 播放列表；`content_mail()` 三栏（邮箱/列表/正文）。
- **启动台**：`mac_state.launchpad_open` 早就有，渲染层一行没画——点 Dock 只换菜单栏。新增 `draw_launchpad()` 全屏网格（5×2、真实图标、运行点、悬停高亮），点图标启动并收起、点空白或 Esc 收起；绘制顺序在窗口之后、菜单栏/Dock 之前。
- **聚焦搜索重做**：420px 宽、高度随命中数变化；白底圆角输入框 + 放大镜 + 蓝焦点框；结果行带图标、首条高亮标"回车打开"；结果可用鼠标点开，走 `ME_DOCKCLICK` 语义（已运行 App 会抬窗，避免"只换菜单栏"）。
- **窗口摆放夹屏**：`mac_state` 增加 `scr_w/scr_h`，开机 `mac_set_screen()` 注入。`do_new_window()` 把整窗夹回屏内（右/下 6px、底部让出 Dock+标题栏）。此前错开到第 5 个右边整条出屏，计算器显示数字被切。
- **每 App 默认尺寸**：`struct mac_appdef` 增加 `defw/defh`（计算器 280×300、终端 560×360、Safari 640×430…），不再一律 640×430。
- **文本截断**：`fit_text()` 按像素宽截断并补 ".."（点阵字库无省略号字形）。Finder 图标名居中，"Safari 浏览器"不再压到右边"备忘录"。
- **BSS 回收**：新增内容让 `.rodata` 涨一页，余量一度 -8KB。`elf_buf` 48KB→32KB（实测最大用户 ELF 11,296B），余量回 4KB。
- **判据**：新增 `test_desktop_v.py` 43 项，覆盖上面每一条；既有 14 套回归全绿。测试坐标改为**状态驱动**（读 `wins[i].b` 再算内容区/按键），窗口尺寸变了也不会白跑。

### 10.13 中文字体：思源黑体 4bpp 灰度（60.0-W）

60.0-V 之前字库是 DroidSansFallback 的 16×16 **1bpp** 点阵：笔画只有黑与白，落在半像素的横竖就整片粘连（「操」「藏」最典型）。这一轮换成思源黑体，并把位深提到 4bpp。

- **字体**：Source Han Sans SC Regular（思源黑体，SIL OFL 1.1）。字形与 Noto Sans CJK SC 同源，兜底用后者。许可与来源记录在 `FONT_LICENSE.md`。
- **格式**：每字 16 行 × 8 字节 = 128B，每字节两像素（高 4 位在左），alpha 0..15。966→969 字形，位图 124KB。
- **生成**：`tools/gen_font.py` 用 freetype-py 渲染，ppem=16、`FT_LOAD_TARGET_LIGHT`；baseline 在第 15 行，底部优先（`oy + rows > 16` 时上移，宁可裁上沿）。
- **绘制**：`fb_query_glyph()` 新增 `bpp` 出参。`gfx.c` 的 `glyph()` 里 4bpp 走三通道混合，`a==0` 跳过、`a==15` 直写，只有笔画边缘付混合成本；ASCII 仍 1bpp 快路径。控制台 `fb_draw_cp()` 同步按 alpha 上白。
- **内存**：`.rodata` 77.2→168.2KB，`USER_BASE` 0x40244000→0x40264000、`-Ttext` 0x40248000→0x40268000，余量 4KB→40KB。
- **生成器两个保护**：增量模式必须 `parse_old()` 保留旧位图（只拿码点会把旧字形填成全零，屏幕上中文集体消失）；写入前若空字形超过一半直接拒绝。
- **判据**：`test_font_w.py` 13 项。静态查格式/源码缺字/ELF 大小，动态截菜单栏与备忘录正文统计灰阶（1bpp 只有 2 色，4bpp 有 10+ 色）；另拿终端 ASCII 行做反向对照，确保西文没被误改。
- **已知限制**：ASCII 保持 8×16 点阵（8px 放矢量西文会糊）；只有一套字号，无粗体/斜体；字库只覆盖界面用到的 969 个码点，加中文必须重跑生成器。

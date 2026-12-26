# LoongOS 71.0-smp Rust 试点阶段报告：GPT 分区驱动迁移到 no_std Rust

## 一、目标与结论

验证 Rust 能否安全接入 LoongOS 现有 AArch64 freestanding 构建链，并以**通用 GPT 分区表驱动**作为内核内首个 Rust 模块试点，做到与 C 版逐字节等价、不扰动任何既有行为基线。

**结论：已完成并验收通过。** `gpt.h` 的 16 个函数与 4 个 GUID 常量符号完全不变，C 侧调用方（`kernel.c` 的 `gpt` 命令、`blkdev`/`fs` 门面）一字未改；宿主差分测试 1067 行输出逐字节一致，`sgdisk -v` 交叉校验无误，行为黄金基线逐字一致。

## 二、可行性实测（迁移前）

| 项目 | 结果 |
|---|---|
| 工具链 | 本机 `rustc 1.99.1`，原只有 `x86_64-unknown-linux-gnu`；`rustup target add aarch64-unknown-none` 后就绪 |
| ABI | AAPCS64 与 `aarch64-linux-gnu-gcc` 兼容；`#[repr(C)]` 结构体字段与 `gpt.h` 逐字段一致 |
| 链接 | Rust `#![no_std] staticlib` 用现有 `linker.ld` 与 C 目标文件一次链接通过，PoC `.text` 仅 188 B，无额外段 |

据此确定策略：**C 内核底座不动，Rust 以 `extern "C"` 模块渐进接入**，不做全内核 C→Rust 重写。

## 三、代码改动清单

| 文件 | 改动 |
|---|---|
| `rust/gpt.rs`（新增，约 560 行） | `#![no_std]` GPT 驱动：CRC32 编译期生成表、主/备头解析与恢复、UTF-16LE 名称解码、GUID 文本转换、标准 GPT 创建、分区查找与挂载；导出全部 `gpt.h` 符号 |
| `rust/build_rust.sh`（新增） | 纯 `rustc` 构建（无 Cargo/无外部 crate/无网络依赖），产出 `libgpt_aarch64.a` 与 `libgpt_host.a`，并在末尾跑 `test_gpt_host.c` 作构建期守卫 |
| `rust/baseline/gpt.c`（由 `gpt.c` 移入） | 保留 C 版对照基线，供差分回归；本体目录不再有 `gpt.c` |
| `build.sh` | `KERN_SRCS` 移除 `gpt.c`；链接前调用 `sh rust/build_rust.sh`；链接行追加 `rust/libgpt_aarch64.a`；链接器启用 `--gc-sections` |
| `linker.ld` | `/DISCARD/` 追加 `*(.debug*) *(.llvmbc*) *(.llvmcmd*)`，丢弃 Rust 静态库的调试信息与 bitcode |
| `test_gpt_host.c` | 更新头部编译说明为 Rust 宿主库 |

## 四、相对 C 版的改进

- 全部定长数组访问走切片与常量索引，`rd16/rd32/rd64` 使用 `from_le_bytes`，避免裸指针算术与未对齐访问（与 `-mstrict-align` 一致）。
- `gpt_is_type` / `gpt_find_type` / `gpt_part` / `gpt_guid_to_str` / `gpt_str_to_guid` 对空指针入参安全返回失败，不再解引用空指针。
- `panic_handler` 在裸机下停机（`spin_loop`）、宿主下调用 `abort()`，确保任何越界都能被立刻发现而非静默破坏内存。
- 全局状态以 `KernelCell<T>(UnsafeCell<T>)` + 显式 `Sync` 声明表达「仅主核访问 GPT 门面」这一内核既有不变式，零堆、零动态分配。

## 五、踩坑与修复（均为实测定位）

1. **`UnsafeCell` 不满足 `Sync`**：`static` 全局变量要求 `Sync`。用 `KernelCell<T>` 包装并 `unsafe impl<T> Sync`，在注释中标明与 C 版文件级 `static` 相同的单核访问假设。
2. **宿主链接报 `undefined reference to rust_eh_personality`**：`core` 预编目标文件带 `DW.ref.rust_eh_personality`。`panic=abort` 下不会真正 unwind，在 `#[cfg(not(target_os = "none"))]` 提供空桩，不污染内核镜像。
3. **内核余量骤降 176 KB**：Rust 静态库的 `core` CGU 单文件 196 KB，未开段回收时整块进镜像。启用 `ld --gc-sections` 后（Rust 目标文件本身是「每函数一段」），未用的格式化/除法代码被精准回收，余量回到 228 KB。
4. **kernel.elf 增大约 900 KB**：来自 Rust 静态库携带的 `.debug_*` 与 `.llvmbc` 段（非 ALLOC，不占运行内存但撑大 ISO）。在 `linker.ld` 的 `/DISCARD/` 显式丢弃后，kernel.elf 仅比原版大 18 KB。

## 六、验证结果

| 项目 | 结果 |
|---|---|
| 构建期宿主守卫 | `test_gpt_host.c` + `rust/libgpt_host.a` **ALL PASS (0 failures)** |
| C vs Rust 差分 | 1067 行输出逐字节一致（含每步 16MB 整盘 FNV-1a 指纹、128 个分区项、全部错误码与边界） |
| `test_gpt.py` | **ALL PASS (0 failures)**，含 `sgdisk -v` 与 `sgdisk -p` 交叉校验 |
| `test_behavior.py --compare golden_behavior.txt` | 启动日志 + 29 条命令输出逐字一致 |
| 内核空间预算 | 上界余量 228.0 KB（233,472 B），「充裕 OK」，四项硬守卫通过 |
| L0–L4 全量分层回归 | 30 项：PASS=26 / FAIL=4；4 项失败经 C 基线 A/B 对照确认与本次 Rust 迁移无关（见下） |

### 全量回归的 4 项失败与 A/B 定位

| 失败项 | C 基线对照 | 结论 |
|---|---|---|
| `test_desktop_v.py` | 符号缺失 `g_music_sel` | 历史已知问题（早于本阶段） |
| `test_drag_close_open.py` | 同样 FAIL（点 Dock 打开 Safari n=0） | 与 Rust 迁移无关 |
| `test_font_w.py` | 同样 FAIL（ASCII 终端 34 色） | 与 Rust 迁移无关 |
| `test_install_disk.py` | 同样失败/断连 | 与 Rust 迁移无关；`[task1]` 从核日志刷屏影响旧测试的静默窗口判据 |

A/B 方法：在隔离副本 `ab_base/` 恢复 `gpt.c` 与原 `linker.ld`、去掉 `--gc-sections` 与 Rust 静态库，构建后上界余量精确回到 240.0 KB（245,760 B），再串行复跑上述测试，失败现象一致。故这 4 项属于 71.0-smp B2 之后的既有回归，建议后续单独处理，不混入本次 Rust 试点。

## 七、诚实边界与下一步

- 本阶段只迁移了 GPT 驱动；`boot.S`、MMU 页表、SMP EL0 异常帧、硬件驱动与桌面仍为 C/汇编，不做全量重写。
- `KernelCell` 的 `Sync` 声明基于「GPT 门面仅主核调用」的既有不变式；若未来从核也要访问分区表，需补内核级锁。
- 后续按同一模式可迁：`crypto.c` / `b64.h`（纯计算、易做逐字节对照），再逐步迁 `browser.c` 的 HTTP/HTML 解析（安全收益最大，但耦合 `fs`/`net`，回归范围更大）。

# LoongOS 71.0-smp Rust 双桌面优化阶段报告：Mac 桌面 + 经典桌面

## 一、目标与结论

在 GPT 分区驱动 Rust 试点（`Rust_GPT_试点_阶段报告.md`）之后，把 **Mac 桌面与经典桌面**一起纳入 Rust 优化，做到：C 侧头文件与 ABI 完全不变、两套桌面渲染代码零改动、行为逐字节等价、既有行为基线零扰动。

**结论：已完成并验收通过。** 抓到了共用几何内核与 Mac 窗口内核两个适配度最高的层次，迁为 `#![no_std]` Rust 模块；400 步事件 + 全状态指纹的 C/Rust 深度差分 **19,260 行逐字节一致**，桌面端到端与行为黄金基线全部通过。

## 二、为什么选这两层

桌面并非一个整体，按「接口干净度 × 外部输入暴露 × 回归成本」分层后，最优着力点是：

| 层次 | 文件 | 规模 | 覆盖范围 | 决策 |
|---|---|---|---|---|
| **共用几何内核** | `gfx.h` 的 10 个纯函数 | 169 行 | `kernel.c` / `gfx.c` / `gfxterm.c` / `desktop.c`（经典桌面）/ `macdesktop.c`（Mac 桌面）共用 | **迁 Rust**，一次覆盖两套桌面 |
| **Mac 窗口内核** | `macwm.c` | 679 行 / 32.8 KB | Mac 桌面全部窗口/App/Space/焦点/MRU/Spotlight 语义 | **迁 Rust**，渲染层零改动 |
| 图片解码适配层 | `imgdec.c` + `stb_image.h` | 100 行 + 第三方单头文件 | 吃不可信文件字节 | 本阶段不动（无外部 crate 约束下重写解码器成本过高，留作后续加输入守卫） |
| 渲染与主循环 | `macdesktop.c` / `desktop.c` | 3901 + 2409 行 / 284 KB | framebuffer、CJK 字库、鼠标动画、C 回调 | 不动，整体迁移风险远大于收益 |

## 三、代码改动清单

| 文件 | 改动 |
|---|---|
| `rust/deskgeom.rs`（新增） | `gfx.h` 10 个纯函数的 Rust 等价实现：规范化、命中、裁剪、相交/交集/并集、z 序拾取、脏矩形合并；全部表访问走切片，`i64` 中间量防溢出，空指针安全返回 |
| `rust/macwm.rs`（新增） | `macwm.c` 679 行的 Rust 等价实现：App/窗口解耦、z 序压紧、窗口摆放、全屏/Space、Dock、Cmd+Tab、菜单动作、Spotlight 四则计算；导出 `macwm.h` 全部 27 个函数与 `mac_defs` 符号 |
| `rust/lib.rs`（新增） | 统一 `#![no_std]` crate 根，集中定义 `panic_handler`、`KernelCell`（可变静态）、`RoData`（只读 rodata 表，`#[repr(transparent)]` 保证 C 符号布局一致），包含 `gpt` / `deskgeom` / `macwm` 三个模块 |
| `rust/gpt.rs` | 去掉 crate 级属性与 panic_handler，并入统一 crate |
| `rust/host_stubs.c`（新增） | 宿主差分专用弱桩（`blk_*` / `fs_mount_disk`），仅用于解析统一 crate 的块设备门面符号；不参与内核构建 |
| `rust/build_rust.sh` | 产出统一 `rust/libloongrust_aarch64.a` 与 `rust/libloongrust_host.a`；构建期强制跑 3 组宿主单测 + 3 组 C vs Rust 逐字节差分守卫 |
| `rust/baseline/macwm.c`（由 `macwm.c` 移入） | 保留 C 版对照基线；本体目录不再有 `macwm.c` |
| `gfx.h` | 增加 `LOONGOS_DESKGEOM_RUST` 开关：定义时 10 个函数改为 `extern` 声明走 Rust；不定义时保留原 `static inline` C 实现，可随时回退 |
| `build.sh` | `CFLAGS` 加 `-DLOONGOS_DESKGEOM_RUST`；`KERN_SRCS` 移除 `macwm.c`；链接行改为 `rust/libloongrust_aarch64.a` |

## 四、等价性验证：深度差分抓到的 C 基线遗留问题

常规宿主单测（57 条 macwm、36 条几何）只打印组级 PASS/FAIL，无法暴露内部状态分歧。因此另做了**全状态深度差分**：同一套 400 步确定性伪随机事件序列分别喂给 C 基线与 Rust 版，每步 dump `sizeof(struct mac_state)=528` 字节的 FNV-1a 指纹、全部 App/窗口/Space/MRU 字段、27 个查询函数返回值，以及全屏/zoom 存档数组 `g_full_save/g_full_have/g_zoom_save/g_zoom_have`，另加 13 组 Spotlight 边界输入。

差分定位到两处真实分歧：

1. **`MACT_*` 菜单动作常量错位 1**：C 版 `enum mac_action` 从 `MACT_ABOUT=1` 起（含 `MACT_RECENT`），Rust 版按 `MACT_SETTINGS=2` 推导时漏了一项，导致 `ME_MENUCLICK` 动作错配。已按 `macwm.h` 逐一校正。
2. **C 基线 `bcopy` 参数方向遗留问题**：`macwm.c` 的 `exit_fullscreen()` 与 `do_fullscreen()` 写成 `bcopy(&g_full_save[wi], &w->b)` / `bcopy(&g_zoom_save[wi], &w->b)`，而 `bcopy(d, s)` 是「把 s 拷到 d」，实际效果是**把当前窗口矩形写回存档，而非还原窗口矩形**。Rust 版最初按正确语义写成还原，反而与此前 400 步行为不等价。为守住「迁移不改变行为」的红线，Rust 版复刻了 C 基线的同向写入，并在代码注释中标注该遗留问题，供后续单独修复与回归。

修正后：**19,260 行输出逐字节一致**（含每步整结构指纹与全局存档数组）。

## 五、构建期踩坑与处理

| 问题 | 处理 |
|---|---|
| Rust `b"..."` 字节串不允许非 ASCII（中文 App 名） | 改用 `"访达\0".as_bytes()` 等 UTF-8 字符串字面量 |
| `static` 含 `*const c_char` 不满足 `Sync` | 用 `#[repr(transparent)]` 的 `RoData<T>` 包装只读 rodata 表并显式声明 `Sync`，C 侧 `extern const struct mac_appdef mac_defs[MA_N]` 布局与符号完全不变 |
| 分包两个 Rust 库时 `__rustc::rust_begin_unwind` 重复定义 | 合并为单一 crate `rust/lib.rs` 只导出一份 `panic_handler`；`-C metadata` 不足以区分该内部符号 |
| 统一 crate 后桌面宿主单测报 `blk_*` 未定义 | 新增 `rust/host_stubs.c` 弱桩，GPT 宿主测试自带强定义自动覆盖 |
| `gfx.h` 改为 `extern` 会影响宿主差分 | 用 `LOONGOS_DESKGEOM_RUST` 宏切换，C 基线原样保留 |

## 六、验收结果

| 项目 | 结果 |
|---|---|
| 构建期 Rust 守卫 | 3 组宿主单测 + 3 组 C vs Rust 差分 **ALL PASS** |
| 全状态深度差分 | **19,260 行逐字节一致**（400 步 × 528B 状态指纹 + 全局存档 + 13 组 Spotlight） |
| `sh build.sh` / `sh check.sh -l 0` | 构建通过，四项硬守卫 OK，Rust 侧零 warning |
| `test_behavior.py --compare golden_behavior.txt` | 启动日志 + 29 条命令输出逐字一致 |
| Mac 桌面 | `test_macdesktop.py` 10/10、`test_boot_desktop.py` 3/3、`test_desktop_u.py` 25/25、`test_drag_render.py` ALL PASS、`test_minimize.py` ALL PASS |
| 经典/双桌面互通 | `test_desktop_apps.py` 22/22、`test_desktop_interact.py` 10/10、`test_desktop_bridge.py` 26/26、`test_desk_extra.py` 25/25、`test_kbd_desktop_w.py` ALL PASS |
| 图形与分辨率 | `test_framebuffer.py` PASS（800×600 真实画面）、`test_resolution.py` 9/9 |
| 其他回归 | `test_gpt.py` ALL PASS、`test_browser.py` 29/29 |
| 内核空间预算 | 上界余量 **212.0 KB（217,088 B）**「充裕 OK」（上阶段 228.0 KB，本次增量约 16 KB） |

## 七、诚实边界

- 本阶段实现的是**行为等价的 Rust 迁移**，收益在数组越界/空指针/溢出防护与可维护性，不提升渲染帧率，也不减小镜像（内核体积略增约 16 KB）。
- 两套桌面的渲染层（`macdesktop.c` / `desktop.c`）、`imgdec.c` + `stb_image.h` 仍为 C；`boot.S`、MMU、SMP、硬件驱动不动。
- `gfx.h` 的 `LOONGOS_DESKGEOM_RUST` 宏是回退开关：去掉构建宏与链接库即可回到原 C inline 实现。
- C 基线遗留的 `bcopy` 参数方向问题已在 Rust 版注释中标注，未在本次迁移中改变行为；建议后续单独修复并重跑桌面全量回归。
- 桌面既有的 3 项历史失败（`test_desktop_v.py` 缺 `g_music_sel`、`test_drag_close_open.py`、`test_font_w.py`）与本次 Rust 迁移无关，已在上阶段做过 C 基线 A/B 对照。

# LoongOS · 「能不能用上 GPU」可行性评估报告（2026-12-26）

> 触发：用户反馈「还是卡的，能不能用上 GPU？」
> 方法：先在当前内核上测清「慢在哪」，再评估 GPU 路径是否成立；不写无法验证的代码。

## 一、结论

1. **客户机里的绘制已经很快**：800×600、QEMU TCG 下，一帧完整桌面重绘平均
   - 鼠标微动 **0.154 ms**，拖动窗口 **1.144 ms**，聚焦搜索输入 **2.454 ms**（`test_perf_desktop.py` 本轮实测）；
   - 60 Hz 连续移动 1.6 秒：客户机产出 **95 帧**（约 60 帧/秒），平均 **0.134 ms/帧**。
2. **卡在宿主显示通道，不在 LoongOS 渲染**：同一段 1.6 秒操作里，VNC 客户端只收到
   **19 次** FramebufferUpdate（virtio-gpu）或 **40 次**（ramfb），最小帧间隔 ~30 ms，
   平均 40–54 ms，最长 266–291 ms（QEMU VNC 的 30 ms 刷新周期 + 网络/编码节流）。
   客户机画得再快，画面也只按这个节奏送到眼前。
3. **当前环境下用不上 GPU，而且它不是瓶颈**：
   - 宿主是 x86_64 虚拟机（无 `/dev/kvm`、无 `/dev/dri`），QEMU 8.2.2 只能 TCG 模拟 aarch64；
   - QEMU 的 `virtio-gpu-pci` 没有可用的 virgl 3D：`virgl` 属性不存在，`virtio-gpu-gl-pci`
     模块加载失败（`undefined symbol: qemu_egl_display`），`-display egl-headless` 报
     `no drm render node available`；
   - virtio-gpu **2D** 协议没有任何合成/混合命令（只有 TRANSFER + FLUSH），宿主侧是
     QEMU 的 pixman 软件搬运，**2D 模式下不存在「GPU 加速合成」这个接口**；
   - LoongOS 本身只有线性 framebuffer 后端（UEFI GOP / ramfb / virtio-gpu 2D），
     没有 DRM/KMS 驱动，也没有 OpenGL/Vulkan/EGL 栈。
4. 即便未来做 virgl 3D，也只能加速「像素合成」这一小段（当前 0.13–2.5 ms），
   而 QEMU VNC 30 ms 刷新、TCG 指令模拟、真机 GPU 驱动缺失这三件事它都解决不了，
   投入产出不成立。

## 二、本轮实测数据

环境：`qemu-system-aarch64 8.2.2`，`-machine virt,gic-version=3 -cpu cortex-a57 -smp 1 -m 256`，
`-device virtio-gpu-pci` + `-vnc 127.0.0.1:9`（或 `-device ramfb` 对照），`usb-tablet` 经 QMP
以 60 Hz 注入 1.6 秒连续移动；同时用 QMP 读内核 `g_mac_present_n / g_mac_redraw_n /
g_wfi_hits / g_timer_irqs` 与宿主 `/proc/<pid>/stat`。

| 指标（移动 1.6 秒） | virtio-gpu + VNC | ramfb + VNC |
|---|---:|---:|
| 客户机实际重绘/提交 | present+95 / redraw+96 | present+95 / redraw+96 |
| 客户机平均每帧 | 0.134 ms | 0.140 ms |
| VNC 客户端收到的 FramebufferUpdate | **19 次（9.2 次/秒）** | **40 次（19.3 次/秒）** |
| 单次更新平均像素 | 435 px | 810 px |
| 更新间隔 平均 / 最小 / 最大 | 53.7 / 29.7 / 291.0 ms | 39.9 / 29.9 / 266.0 ms |
| 宿主 QEMU 进程 CPU（1.6 秒内） | +7 jiffies（约 7% 单核） | +9 jiffies |

对照：空闲 2 秒，两者均为 `present+0 / redraw+0`（不空转），timer 唤醒约 140 Hz
（1000 → 250 → 120 Hz 自适应档），宿主 CPU 约 1–2%。

`test_perf_desktop.py`（本轮重跑，未改阈值）：鼠标 0.154 ms、聚焦搜索 2.454 ms、
拖动 1.144 ms、空闲 presents=0，ALL PASS。

结论：**客户机每 16.7 ms 出 1 帧，VNC 通道每 30–290 ms 才送 1 次**，观感上限由后者决定。

## 三、GPU 各条路径为什么不成立（诚实边界）

| 路径 | 现状 / 阻塞点 |
|---|---|
| virtio-gpu 2D "GPU 合成" | 协议没有 blit/alpha/blend 到 scanout 的命令，只有从 guest 内存 TRANSFER + FLUSH；宿主用 pixman 软件搬运，不存在可加速的 GPU 指令 |
| virtio-gpu virgl 3D（QEMU 下唯一 GPU 可能） | ① 本机 QEMU 未编译/加载不了 GL 设备模块；② 即便宿主支持，guest 侧要从零实现 virgl 客户端（virgl 协议 + TGSI 着色器 + 资源/上下文管理）并把 `gfx.c` 的手写 2D 合成器改写成 GPU 管线；③ 加法只能省下 0.13–2.5 ms 的客户机绘制，改不了 VNC 30 ms 刷新与 TCG 模拟 |
| 真机 GPU | LoongOS 无 DRM/KMS、无 GPU 驱动、无 GL/Vulkan 用户态；常见跑法（NAS 上的 aarch64 KVM、手机 Termux QEMU）不直通 GPU |
| ramfb / UEFI GOP | 线性 framebuffer，硬件层无 2D 引擎可用，也没有脏区/翻页硬件接口 |

## 四、真正能改善「卡」的做法（已验证可行）

| 做法 | 说明 | 验证 |
|---|---|---|
| 换 **本机 GTK/SDL 窗口**，不要 `-vnc` | VNC 服务端按 30 ms 周期轮询脏区（`VNC_REFRESH_INTERVAL_BASE=30`），且带编码/网络往返；本机窗口不经过 VNC 轮询，直接 60 Hz 呈现 | 在 Xvfb 下 `-display gtk` + `virtio-gpu-pci` 正常进入桌面（串口 `macOS 风格桌面已就绪`） |
| 远程场景改用 **SPICE** | QEMU 已带 spice 模块，SPICE 的显示通道在 dirty 时即推，不走 VNC 的固定刷新周期；客户端用 remote-viewer | `-display none -spice port=5930,disable-ticketing=on -device virtio-gpu-pci` 正常进入桌面 |
| 宿主是 aarch64 且有 KVM 时用 **`-enable-kvm -cpu host`** | TCG 是逐条翻译指令；KVM 原生执行。上一轮真机实测全屏填充 x10：TCG 121,514 µs → KVM 2,426 µs（约 50×） | 历史真机 KVM 15/15 复验通过 |
| 远程看画面时避免对 VNC 画面做客户端缩放/网页转码 | 缩放与转码在客户端叠加延迟 | — |

> 注：x86_64 宿主跑 aarch64 LoongOS 只能用 TCG（没有 KVM 交叉加速），这是整机慢的根因之一；
> 手机 Termux 里的 QEMU 同样无 KVM，属于硬边界。

## 五、不做什么

- 不写无法在本机和常见宿主上验证的 virgl/GL 渲染器代码；
- 不为「看起来用上 GPU」而引入不可维护的内核态图形栈；
- 不改动已验证的局部脏区/壁纸缓存/硬件光标路径，现有渲染耗时已足够低。

## 六、如果未来真要上 GPU（路线图，非本轮）

1. 宿主侧：QEMU 8.2+ 带 `virtio-gpu-gl-pci` 与可用的 EGL/GL（`-display egl-headless` 或 `-display gtk,gl=on`），宿主有真实 GPU 或 llvmpipe。
2. 客户机侧（大工程）：实现 virtio-gpu 3D 命令子集（CTX_CREATE / RESOURCE_CREATE_3D / SUBMIT_3D / TRANSFER_TO_HOST_3D）与 virgl 命令编码，编写用于实色矩形、圆角、径向渐变、alpha 混合、点阵字形/图像贴图的 TGSI shader，逐项替换 `gfx.c` 绘制原语，并用现有像素级回归做 A/B。
3. 评估硬门槛：只有当桌面像素合成成为瓶颈（例如 1440p 以上、全屏动画）时才值得做；当前 800×600 下合成不是瓶颈。

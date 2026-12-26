#!/bin/sh
# LoongOS 满配启动（2026-11-07 云电脑 QEMU 8.2 实证通过）
#
#   图形：QEMU virtio-gpu-pci + VNC（800x600）。
#         为什么不再是 ramfb：ramfb 只会「让 guest 往一段内存里画」，宿主完全
#         不知道 guest 把光标放在哪，VNC 客户端只能自己再画一个 —— 屏幕上于是
#         有两个箭头，客户端一缩放/留黑边就错开（用户反馈的「两个光标不在
#         同一个点」）。virtio-gpu 的 cursor 队列是 Linux/Windows on QEMU、
#         VMware、VirtualBox、SPICE 共用的那条标准通道：guest 把光标位置和
#         形状交给宿主，QEMU 调 dpy_cursor_define/dpy_mouse_set，客户端只画
#         一个光标，且位置就是你的真实鼠标位置。
#         连 127.0.0.1:5901 看画面。
#         若内核没有 virtio-gpu 驱动，会自动回退 ramfb（下面注释那行替换即可）。
#   输入：xhci + usb-tablet(绝对) / usb-mouse(相对) / usb-kbd。
#         ⚠️ 不能省：只挂显示设备而没有任何 USB 指针设备时，VNC 客户端移动鼠标
#         在 guest 里没有设备接收 → 光标不跟随，表现为「鼠标不跟手、点一下才现形」。
#   磁盘：virtio-blk-pci + 带 0x99 分区的镜像；首次启动自动格式化并挂载，
#         之后写进 /home 的文件关机再开仍在。
#   网络：virtio-net-pci（QEMU user 模式），`ping 10.0.2.2 3` 可通。
#
# 退出：串口终端里 Ctrl+A 然后 X
# 相关：make_disk.sh 生成镜像；run.sh 是最简纯串口启动。
set -e
cd "$(dirname "$0")"

IMG=${IMG:-disk.img}
[ -f "$IMG" ] || sh ./make_disk.sh "$IMG" 8

# 源码比内核新就先构建（build.sh 内含 BSS 余量守卫）
if [ ! -f kernel.elf ] || [ kernel.c -nt kernel.elf ] || [ smp.c -nt kernel.elf ]; then
    echo "[run_full] 源码有更新，先构建 ..."
    sh ./build.sh >/dev/null
fi

# -serial mon:stdio 让串口留在终端（Ctrl+A X 退出）；
# 不用 -nographic：它等价于 -display none，会把 VNC 一起关掉。
exec qemu-system-aarch64 \
    -machine virt,gic-version=3 -cpu cortex-a57 -m 128M -smp 4 \
    -serial mon:stdio -display none -kernel kernel.elf \
    -drive file="$IMG",if=none,format=raw,id=d0 \
    -device virtio-blk-pci,drive=d0 \
    -device virtio-gpu-pci,id=gpu0 -vnc 127.0.0.1:1 \
    -device qemu-xhci,id=xhci \
    -device usb-tablet,bus=xhci.0,port=1 \
    -device usb-mouse,bus=xhci.0,port=2 \
    -device usb-kbd,bus=xhci.0,port=3 \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0

# 回退 ramfb（若想验证旧路径）：
#   把上面 `-device virtio-gpu-pci,id=gpu0 -vnc 127.0.0.1:1` 换成
#   `-device ramfb -vnc 127.0.0.1:1` 即可，其它参数不变。

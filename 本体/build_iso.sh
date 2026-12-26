#!/bin/sh
# LoongOS UEFI 可启动 ISO（pycdlib 版，本机无 xorriso）
# 两层 ESP：外层 = El Torito 启动盘（含 payload.img），内层 = 安装载荷。
# 实测链路：edk2-aarch64 → 外层 ESP → stub 读 payload.img → 桌面安装器 → 写盘 → 硬盘启动。
# 用法：sh build.sh && sh build_iso.sh
set -e
cd "$(dirname "$0")"

[ -f BOOTAA64.EFI ] || { echo "缺 BOOTAA64.EFI，先编 stub"; exit 1; }
[ -f kernel.elf ]   || { echo "缺 kernel.elf，先 sh build.sh"; exit 1; }

sh prepare_iso_media.sh
python3 make_iso_pycdlib.py

echo "✅ iso/loongos.iso $(stat -c%s iso/loongos.iso) 字节"

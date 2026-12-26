#!/bin/sh
# 两层 ESP：内层 = 安装目标载荷（stub+kernel），外层 = 启动盘（stub+kernel+payload.img）
# 用户原盘也是这个结构：stub 从启动盘根读 \payload.img，安装时把它原样写进硬盘 ESP。
set -e
cd "$(dirname "$0")"
export PATH="$HOME/.mt/root/usr/bin:$PATH"

INNER=build/payload.img
OUTER=build/esp.img

rm -f "$INNER" "$OUTER"
dd if=/dev/zero of="$INNER" bs=1M count=8 status=none
mformat -i "$INNER" ::
mmd -i "$INNER" ::/EFI ::/EFI/BOOT
mcopy -i "$INNER" BOOTAA64.EFI ::/EFI/BOOT/BOOTAA64.EFI
mcopy -i "$INNER" kernel.elf    ::/kernel.elf

dd if=/dev/zero of="$OUTER" bs=1M count=16 status=none
mformat -i "$OUTER" ::
mmd -i "$OUTER" ::/EFI ::/EFI/BOOT
mcopy -i "$OUTER" BOOTAA64.EFI ::/EFI/BOOT/BOOTAA64.EFI
mcopy -i "$OUTER" kernel.elf    ::/kernel.elf
mcopy -i "$OUTER" "$INNER"      ::/payload.img

echo "inner $(stat -c%s "$INNER") B  outer $(stat -c%s "$OUTER") B"

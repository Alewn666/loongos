#!/bin/sh
set -e
cd "$(dirname "$0")"
fuser -k /tmp/disk.img 2>/dev/null || true
sleep 1
rm -f /tmp/i.sock /tmp/i.log
python3 -c "open('/tmp/disk.img','wb').write(b'\0'*64*1024*1024)"
nohup "$HOME/.qemu/qm.sh" \
  -machine virt,gic-version=2 -cpu cortex-a57 -m 2048 -smp 1 \
  -kernel kernel.elf -display none -serial file:/tmp/i.log \
  -qmp unix:/tmp/i.sock,server=on,wait=off \
  -device ramfb \
  -device qemu-xhci,id=xhci -device usb-tablet,bus=xhci.0,port=1 \
  -drive file=/tmp/disk.img,format=raw,if=none,id=hd0 \
  -device virtio-blk-pci,drive=hd0 \
  -fw_cfg name=opt/loongos.payload,file=/home/user/Doubao/chats/120008642706178/nas_pull/build/esp.img \
  >/tmp/i.out 2>&1 &
echo started

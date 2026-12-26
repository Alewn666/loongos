#!/usr/bin/env python3
# 用 pycdlib 组装 UEFI 可启动 ISO（本机无 xorriso）
# 结构对齐用户原盘：根 /KERNEL.ELF;1、/ESP.IMG;1、/EFI/BOOT/BOOTAA64.EFI，
# El Torito EFI 平台（platform_id=0xEF，noemul）指向 /ESP.IMG。
import os, sys, hashlib
import pycdlib

ROOT = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(ROOT, "iso", "loongos.iso")
ESP = os.path.join(ROOT, "build", "esp.img")
STUB = os.path.join(ROOT, "BOOTAA64.EFI")
KERN = os.path.join(ROOT, "kernel.elf")

def md5(p):
    h = hashlib.md5()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()

iso = pycdlib.PyCdlib()
iso.new(interchange_level=3, joliet=3, rock_ridge="1.09", vol_ident="LOONGOS")

iso.add_directory(iso_path="/EFI", rr_name="EFI", joliet_path="/EFI")
iso.add_directory(iso_path="/EFI/BOOT", rr_name="BOOT", joliet_path="/EFI/BOOT")
iso.add_file(filename=STUB, iso_path="/EFI/BOOT/BOOTAA64.EFI;1", rr_name="BOOTAA64.EFI", joliet_path="/EFI/BOOT/BOOTAA64.EFI")
iso.add_file(filename=KERN, iso_path="/KERNEL.ELF;1", rr_name="kernel.elf", joliet_path="/kernel.elf")
iso.add_file(filename=ESP, iso_path="/ESP.IMG;1", rr_name="esp.img", joliet_path="/esp.img")
# stub 从卷根读的是 \payload.img（不是 esp.img）；两份同内容，装盘时载荷一致
iso.add_file(filename=os.path.join(ROOT,"build","payload.img"), iso_path="/PAYLOAD.IMG;1", rr_name="payload.img", joliet_path="/payload.img")

iso.add_eltorito("/ESP.IMG;1", bootcatfile="/BOOT.CAT;1", rr_bootcatname="BOOT.CAT;1",
                 joliet_bootcatfile="/BOOT.CAT", platform_id=0xEF, efi=True, media_name="noemul")

os.makedirs(os.path.dirname(OUT), exist_ok=True)
iso.write(OUT)
iso.close()
print("ISO", OUT, os.path.getsize(OUT), "bytes")
print("kernel md5", md5(KERN), "esp md5", md5(ESP), "stub md5", md5(STUB))

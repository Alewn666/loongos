#!/usr/bin/env python3
"""在本地 QEMU 启动 LoongOS，等桌面就绪后截屏。"""
import json, os, socket, subprocess, sys, time
from PIL import Image

KERNEL = "/home/user/Doubao/chats/120008642706178/loongos_from_nas/arm/本体/kernel.elf"
SER    = "/tmp/loong_ser.sock"
QMP    = "/tmp/loong_qmp.sock"
LOG    = "/tmp/loong_serial.log"
SHOT   = sys.argv[1] if len(sys.argv) > 1 else "/tmp/loong_desktop.png"
WAIT   = float(sys.argv[2]) if len(sys.argv) > 2 else 30

for f in (SER, QMP, LOG):
    try: os.unlink(f)
    except FileNotFoundError: pass

cmd = ["qemu-system-aarch64","-machine","virt,gic-version=2","-cpu","cortex-a57",
       "-m","256","-smp","1","-kernel",KERNEL,"-display","none",
       "-serial","unix:%s,server=on,wait=off" % SER,
       "-qmp","unix:%s,server=on,wait=off" % QMP,
       "-device","ramfb","-device","qemu-xhci,id=xhci",
       "-device","usb-tablet,bus=xhci.0,port=1",
       "-device","usb-mouse,bus=xhci.0,port=2",
       "-device","usb-kbd,bus=xhci.0,port=3"]
proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    time.sleep(1.5)
    ser = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); ser.connect(SER); ser.settimeout(0.4)
    q = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); q.connect(QMP); q.settimeout(5)
    buf = b""
    q.recv(4096)  # greeting
    def qcmd(obj):
        q.sendall((json.dumps(obj)+"\n").encode())
        r = b""
        while b"\n" not in r: r += q.recv(4096)
        return json.loads(r.decode(errors="ignore").splitlines()[0])
    qcmd({"execute":"qmp_capabilities"})

    t0 = time.time(); ready = False; log = b""
    while time.time() - t0 < WAIT:
        try:
            d = ser.recv(65536)
            if d: log += d
        except socket.timeout: pass
        if "macOS 风格桌面已就绪".encode() in log:
            ready = True; break
        time.sleep(0.2)
    time.sleep(1.2)
    try:
        while True: log += ser.recv(65536) or b""
    except socket.timeout: pass
    open(LOG,"wb").write(log)

    ppm = "/tmp/loong_shot.ppm"
    qcmd({"execute":"screendump","arguments":{"filename":ppm}})
    time.sleep(0.8)
    if os.path.exists(ppm):
        Image.open(ppm).convert("RGB").save(SHOT)
    print("桌面就绪=%s  截图=%s  串口字节=%d" % (ready, SHOT, len(log)))
    tail = log.decode("utf-8","replace")[-600:]
    print("---- 串口尾部 ----"); print(tail)
finally:
    proc.terminate()
    try: proc.wait(timeout=5)
    except subprocess.TimeoutExpired: proc.kill()

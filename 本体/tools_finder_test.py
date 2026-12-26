#!/usr/bin/env python3
"""Finder 真实性验证：首屏必须是真实根目录，双击目录进入真实子目录，双击文件在真终端 cat。"""
import json, os, socket, subprocess, time, sys
from PIL import Image

KERNEL = "/home/user/Doubao/chats/120008642706178/loongos_from_nas/arm/本体/kernel.elf"
SER, QMP = "/tmp/f_ser.sock", "/tmp/f_qmp.sock"
proc = None
W, H = 800, 600

def boot():
    global proc
    for f in (SER, QMP):
        try: os.unlink(f)
        except FileNotFoundError: pass
    cmd = ["qemu-system-aarch64","-machine","virt,gic-version=2","-cpu","cortex-a57",
           "-m","256","-smp","1","-kernel",KERNEL,"-display","none",
           "-serial","unix:%s,server=on,wait=off"%SER,
           "-qmp","unix:%s,server=on,wait=off"%QMP,
           "-device","ramfb","-device","qemu-xhci,id=xhci",
           "-device","usb-tablet,bus=xhci.0,port=1",
           "-device","usb-mouse,bus=xhci.0,port=2",
           "-device","usb-kbd,bus=xhci.0,port=3"]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1.5)
    q = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); q.connect(QMP); q.settimeout(8)
    q.recv(4096)
    def qcmd(o):
        q.sendall((json.dumps(o)+"\n").encode())
        r=b""
        while b"\n" not in r: r += q.recv(4096)
        return json.loads(r.decode(errors="ignore").splitlines()[0])
    qcmd({"execute":"qmp_capabilities"})
    return q, qcmd

def move(qcmd, x, y):
    qcmd({"execute":"input-send-event","arguments":{"events":[
        {"type":"abs","data":{"axis":"x","value":int(x*32767/(W-1))}},
        {"type":"abs","data":{"axis":"y","value":int(y*32767/(H-1))}}]}})

def click(qcmd, x, y, hold=0.12):
    move(qcmd,x,y); time.sleep(hold)
    qcmd({"execute":"input-send-event","arguments":{"events":[{"type":"btn","data":{"down":True,"button":"left"}}]}})
    time.sleep(hold)
    qcmd({"execute":"input-send-event","arguments":{"events":[{"type":"btn","data":{"down":False,"button":"left"}}]}})
    time.sleep(0.3)

def dbl(qcmd, x, y):
    """双击：间隔压到 40ms（QEMU 事件延迟会把 0.25s 的窗口吃满）。"""
    click(qcmd,x,y,0.05); time.sleep(0.04); click(qcmd,x,y,0.05); time.sleep(0.9)

def shot(qcmd, path):
    ppm="/tmp/fshot.ppm"
    qcmd({"execute":"screendump","arguments":{"filename":ppm}})
    time.sleep(0.6)
    Image.open(ppm).convert("RGB").save(path)
    print("截图:", path)

try:
    q, qcmd = boot()
    time.sleep(18)
    shot(qcmd, "/tmp/find_1_root.png")
    dbl(qcmd, 311, 215)                  # 双击 etc
    shot(qcmd, "/tmp/find_2_etc.png")
    dbl(qcmd, 405, 215)                  # 双击 /etc 第一个条目
    shot(qcmd, "/tmp/find_3_file.png")

    click(qcmd, 140, 98)                 # 关掉终端（窗口 y=86，红按钮在 94..102）
    time.sleep(0.9)
    shot(qcmd, "/tmp/find_3b_after_close.png")
    click(qcmd, 272, 143)                # 后退箭头 → 应回到 "/"
    time.sleep(0.6)
    shot(qcmd, "/tmp/find_4_back.png")
    click(qcmd, 160, 192)                # 侧边栏「用户目录」→ /home
    time.sleep(0.6)
    shot(qcmd, "/tmp/find_5_home.png")
    click(qcmd, 160, 317)                # 侧边栏「进程」→ /proc（VFS 伪文件系统）
    time.sleep(0.8)
    shot(qcmd, "/tmp/find_6_proc.png")
finally:
    if proc:
        proc.terminate()
        try: proc.wait(timeout=5)
        except subprocess.TimeoutExpired: proc.kill()

#!/usr/bin/env python3
"""真终端验证：QMP 点 Dock 打开终端 → 点内容区聚焦 → HMP sendkey 输入 → 截图。"""
import json, os, socket, subprocess, sys, time
from PIL import Image

KERNEL = "/home/user/Doubao/chats/120008642706178/loongos_from_nas/arm/本体/kernel.elf"
SER, QMP = "/tmp/t_ser.sock", "/tmp/t_qmp.sock"
proc = None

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

W, H = 800, 600
def move(qcmd, x, y):
    qcmd({"execute":"input-send-event","arguments":{"events":[
        {"type":"abs","data":{"axis":"x","value":int(x*32767/(W-1))}},
        {"type":"abs","data":{"axis":"y","value":int(y*32767/(H-1))}}]}})

def click(qcmd, x, y, hold=0.12):
    move(qcmd,x,y); time.sleep(hold)
    qcmd({"execute":"input-send-event","arguments":{"events":[{"type":"btn","data":{"down":True,"button":"left"}}]}})
    time.sleep(hold)
    qcmd({"execute":"input-send-event","arguments":{"events":[{"type":"btn","data":{"down":False,"button":"left"}}]}})
    time.sleep(0.35)

def key(qcmd, k):
    qcmd({"execute":"human-monitor-command","arguments":{"command-line":"sendkey %s"%k}})
    time.sleep(0.06)

def typ(qcmd, s):
    mp = {" ":"spc","/":"slash","-":"minus",".":"dot","_":"shift-minus",
          "|":"shift-backslash",">":"shift-dot","<":"shift-comma",":":"shift-semicolon"}
    for ch in s:
        key(qcmd, mp.get(ch, ch))

def shot(qcmd, path):
    ppm="/tmp/shot.ppm"
    qcmd({"execute":"screendump","arguments":{"filename":ppm}})
    time.sleep(0.6)
    Image.open(ppm).convert("RGB").save(path)
    print("截图:", path)

try:
    q, qcmd = boot()
    time.sleep(18)                       # 等桌面起来
    shot(qcmd, "/tmp/step1_desktop.png")

    click(qcmd, 363, 555)                # Dock 第5个图标 = 终端
    time.sleep(0.8)
    shot(qcmd, "/tmp/step2_term_open.png")

    click(qcmd, 400, 330)                # 点内容区，拿输入焦点
    time.sleep(0.5)
    typ(qcmd, "whoami"); key(qcmd,"ret"); time.sleep(0.7)
    typ(qcmd, "pwd");    key(qcmd,"ret"); time.sleep(0.4)
    typ(qcmd, "ls /");   key(qcmd,"ret"); time.sleep(0.9)
    shot(qcmd, "/tmp/step3_term_cmds.png")

    # 管道 + 重定向（假终端不可能支持）
    typ(qcmd, "ls / | grep home"); key(qcmd,"ret"); time.sleep(1.0)
    shot(qcmd, "/tmp/step4_term_pipe.png")
    typ(qcmd, "ls / > /out.txt"); key(qcmd,"ret"); time.sleep(0.8)
    typ(qcmd, "cat /out.txt"); key(qcmd,"ret"); time.sleep(0.9)
    shot(qcmd, "/tmp/step5_term_redirect.png")
finally:
    if proc:
        proc.terminate()
        try: proc.wait(timeout=5)
        except subprocess.TimeoutExpired: proc.kill()

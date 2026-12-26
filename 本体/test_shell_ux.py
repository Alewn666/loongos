#!/usr/bin/env python3
"""62.0-ux 命令行效率套件判据：历史、Tab 补全（命令/路径）、echo/history。

沿用 test_behavior.py 的 QEMU 串口通道；不挂 framebuffer，直接进串口 shell。
"""
import os
import socket
import subprocess
import sys
import time

BASE = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.path.join(BASE, "kernel.elf")
SOCK = "/tmp/loongos_shell_ux.sock"


def drain(s, quiet=0.3, hard=3.0):
    buf = b""
    last = time.time()
    end = time.time() + hard
    while time.time() < end and time.time() - last < quiet:
        s.settimeout(0.1)
        try:
            d = s.recv(8192)
        except socket.timeout:
            continue
        if d:
            buf += d
            last = time.time()
    return buf


def main():
    for p in (SOCK,):
        try:
            os.unlink(p)
        except OSError:
            pass
    cmd = [
        "qemu-system-aarch64", "-machine", "virt,gic-version=2",
        "-cpu", "cortex-a57", "-m", "256", "-smp", "1",
        "-kernel", KERNEL, "-display", "none", "-monitor", "none",
        "-chardev", "socket,id=s0,path=%s,server=on,wait=on" % SOCK,
        "-serial", "chardev:s0",
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    s = None
    checks = []
    try:
        end = time.time() + 20
        while time.time() < end:
            if os.path.exists(SOCK):
                try:
                    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    s.connect(SOCK)
                    break
                except OSError:
                    s = None
            time.sleep(0.15)
        if s is None:
            raise RuntimeError("连不上串口 socket")
        boot = b""
        end = time.time() + 25
        while time.time() < end and b"> " not in boot:
            boot += drain(s, quiet=0.25, hard=1.0)
        drain(s, quiet=0.3)

        def send(data, wait=0.35):
            s.sendall(data)
            return drain(s, quiet=wait, hard=4.0)

        r = send(b"echo ux-one\n")
        checks.append(("echo 命令", b"ux-one" in r))
        r = send(b"echo ux-two\n")
        checks.append(("第二条历史写入", b"ux-two" in r))

        r = send(b"\x1b[A")
        checks.append(("↑ 调出上一条", b"echo ux-two" in r))
        r = send(b"\x1b[A")
        checks.append(("↑ 再上一条", b"echo ux-one" in r))
        r = send(b"\x1b[B")
        checks.append(("↓ 回到下一条", b"echo ux-two" in r))
        r = send(b"\n")
        checks.append(("历史行可执行", b"ux-two" in r))

        r = send(b"history\n")
        checks.append(("history 列出两条", b"echo ux-one" in r and b"echo ux-two" in r))

        r = send(b"ech\t tab-ok\n")
        checks.append(("Tab 补全命令", b"tab-ok" in r))

        r = send(b"cat /etc/hos\t\n")
        checks.append(("Tab 补全路径", b"/etc/hostname" in r))

        r = send(b"clear\n")
        checks.append(("clear 不报错", "未知命令".encode() not in r))

        for name, ok in checks:
            print(("  ✅ " if ok else "  ❌ ") + name)
        failed = [n for n, ok in checks if not ok]
        print("\n62.0-ux 判据：%d/%d 通过" % (len(checks) - len(failed), len(checks)))
        return 1 if failed else 0
    finally:
        if s:
            s.close()
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())

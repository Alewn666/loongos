#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""71.0-gpt 通用 GPT 分区表驱动端到端验收。

流程（同一块 16MB 空盘镜像，两次启动）：
  1. 第一次启动：gpt create yes → gpt show → gpt mkfs 1 yes → write /gpt_persist.txt
  2. （可选）sgdisk -v 交叉校验驱动写出的 GPT 头/分区数组/备份表 CRC
  3. 第二次启动：gpt show → gpt mount 1 → cat /gpt_persist.txt，验证持久化
  4. 同时检查无 GPT 签名的盘给出 no-signature，以及拒绝未确认的 create/mkfs

判定：所有关键断言通过才 ALL PASS。
"""
import os, sys, time, socket, subprocess, shutil

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import test_smp

KERNEL = os.path.join(HERE, "kernel.elf")
IMG    = "/tmp/loongos_gpt_e2e.img"
SOCK   = "/tmp/loongos_gpt_e2e.sock"


def slow_cmd(s, line):
    """写盘/格式化类慢命令：回显与结果之间可能超过 run_cmd 的 0.38s 静默窗口。"""
    test_smp.drain(s, quiet=0.12, hard=0.4)
    s.sendall((line + "\n").encode())
    return test_smp.drain(s, quiet=1.0, hard=8.0).decode("utf-8", "replace")


def boot(drive):
    try: os.unlink(SOCK)
    except OSError: pass
    cmd = [
        "qemu-system-aarch64", "-machine", "virt,gic-version=2",
        "-cpu", "cortex-a57", "-m", "256", "-smp", "1",
        "-kernel", KERNEL, "-display", "none", "-monitor", "none",
    ]
    if drive:
        cmd += ["-drive", "file=%s,if=virtio,format=raw" % IMG]
    cmd += ["-chardev", "socket,id=s0,path=%s,server=on,wait=on" % SOCK,
            "-serial", "chardev:s0"]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    s = None
    end = time.time() + 25
    while time.time() < end:
        if os.path.exists(SOCK):
            try:
                s = socket.socket(socket.AF_UNIX); s.connect(SOCK); break
            except OSError:
                s = None
        time.sleep(0.1)
    if not s:
        proc.terminate(); raise RuntimeError("QEMU socket 未就绪")
    test_smp.drain(s, quiet=0.3, hard=2.0)
    return proc, s


def shutdown(proc, s):
    s.close()
    proc.terminate()
    try: proc.wait(timeout=5)
    except Exception: proc.kill(); proc.wait()


def main():
    fails = 0
    def check(cond, msg):
        nonlocal fails
        print(("  OK   " if cond else "  FAIL ") + msg)
        if not cond: fails += 1

    # ---- 准备空盘 ----
    with open(IMG, "wb") as f:
        f.truncate(16 * 1024 * 1024)

    print("=== 阶段 1：无 GPT 盘 → 建表 → 格式化 → 写文件 ===")
    proc, s = boot(True)
    try:
        out = test_smp.run_cmd(s, "gpt", hard=5.0)
        check("no-signature" in out, "空盘报告 no-signature")

        out = test_smp.run_cmd(s, "gpt create", hard=5.0)
        check("确认请输入" in out, "create 需二次确认")

        out = slow_cmd(s, "gpt create yes")
        check("[gpt] create: OK" in out, "create 标准 GPT 成功")

        out = test_smp.run_cmd(s, "gpt probe", hard=5.0)
        check("hdr=92" in out and "entries=128x128" in out and "pmbr=1" in out,
              "GPT 头字段与保护性 MBR 正确")

        out = test_smp.run_cmd(s, "gpt show", hard=5.0)
        check("valid=2" in out and "#0 ESP" in out and "#1 LOONGOS" in out,
              "列出 ESP + LoongOS 两个分区")
        check("EFI System" in out and "LoongOS Data" in out, "UTF-16LE 分区名解码")
        check(out.count("\n  #") == 2, "仅列有效分区（不刷 126 个空槽）")

        out = test_smp.run_cmd(s, "gpt mkfs 1", hard=5.0)
        check("确认请输入" in out, "mkfs 需二次确认")

        out = slow_cmd(s, "gpt mkfs 1 yes")
        check("[gpt] mkfs #1" in out and "OK" in out, "数据分区格式化成功")

        out = test_smp.run_cmd(s, "write /gpt_persist.txt hello-gpt", hard=5.0)
        out = test_smp.run_cmd(s, "cat /gpt_persist.txt", hard=5.0)
        check("hello-gpt" in out, "GPT 分区上写入文件成功")
    finally:
        shutdown(proc, s)

    # ---- 外部工具交叉校验 ----
    if shutil.which("sgdisk"):
        print("=== 阶段 2：sgdisk -v 交叉校验驱动写出的 GPT ===")
        r = subprocess.run(["sgdisk", "-v", IMG], capture_output=True, text=True)
        check("No problems found" in r.stdout, "sgdisk 校验主/备头与数组 CRC 无误")
        p = subprocess.run(["sgdisk", "-p", IMG], capture_output=True, text=True)
        check("EF00" in p.stdout and "EFI System" in p.stdout, "sgdisk 识别 ESP 分区")
    else:
        print("=== 阶段 2：跳过（未安装 sgdisk）===")

    # ---- 第二次启动：挂载并读回 ----
    print("=== 阶段 3：重启后挂载 GPT 分区并验证持久化 ===")
    proc, s = boot(True)
    try:
        out = test_smp.run_cmd(s, "gpt show", hard=5.0)
        check("valid=2" in out and "recovered=0" in out, "重启后 GPT 仍有效")

        out = test_smp.run_cmd(s, "gpt mount 1", hard=5.0)
        check("-> OK" in out, "挂载 GPT 数据分区成功")

        out = test_smp.run_cmd(s, "cat /gpt_persist.txt", hard=5.0)
        check("hello-gpt" in out, "重启后文件内容持久化一致")
    finally:
        shutdown(proc, s)

    print("=== %s (%d failures) ===" % ("FAIL" if fails else "ALL PASS", fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())

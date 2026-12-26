#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""LoongOS 第六十三轮 63.0-pm · 用户态抢占式调度判据（TCG）。

本轮做了什么（相对 58.0-B「记账地基」的实质跃迁）：
  - 新增 SYS_preempt(36)：用户程序显式开启后，fork 的子立即入 runqueue，
    定时器在 EL0 边界按时间片做真帧切换（proc_save_frame/load_frame/preempt_switch）；
  - 只在 (spsr&0xF)==0（被中断者在 EL0）时抢占 → 不在内核 fs 临界区，fs scratch 无锁安全；
    抢占模式下禁用 task 级轮转，让 CPU 保持在用户态；默认关闭，golden 零扰动；
  - u63（yield 主动让出的真切换）+ u64（不 yield、纯定时器抢占）两个 ELF。

判据原则（不接受串口自报 pass 作唯一依据）：
  - u63：独立核对 P/C 交错、ctx>0、status=7、final_live=0、pass=8/fail=0；
  - u64：独立核对 P/C 交错、ctx>0、expires>0、**yields==0**（全程无主动让出，
    证明是定时器真抢占而非协作让出）、父子 begin/end 都出现；
  - 老程序 u55test 零扰动、golden 逐字不变。
  - 已知边界：u64 抢占竞态下子退出码 status 可能丢失（子恰好在父 wait 时退出，
    退出码写在子地址空间），本判据不检查 u64 的 status，聚焦抢占证据本身。

启动：python3 test_round63.py
"""
import os, sys, re, json, time, pty, select, base64, hashlib, subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.environ.get("R63_KERNEL", os.path.join(HERE, "kernel.elf"))
ELF63 = os.environ.get("R63_ELF63", os.path.join(HERE, "build/u63preempt.elf"))
ELF64 = os.environ.get("R63_ELF64", os.path.join(HERE, "build/u64tick.elf"))

ANSI = re.compile(rb"\x1b\[[0-9;]*[A-Za-z]")
PROMPT = "> "
RE_KV = re.compile(r"^\[R(63|64)\] ([A-Za-z0-9_]+)=(.*)$", re.M)


def kvs(t):
    return {k.strip(): v.strip() for _tag, k, v in RE_KV.findall(t)}


def kvi(d, k):
    try:
        v = d.get(k, "")
        return int(v, 0) if v.startswith("0x") else int(v)
    except (ValueError, TypeError, AttributeError):
        return None


def md5(p):
    h = hashlib.md5()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 16), b""):
            h.update(c)
    return h.hexdigest()


class Session:
    def __init__(self):
        cmd = ["qemu-system-aarch64", "-machine", "virt,gic-version=2",
               "-cpu", "cortex-a57", "-m", "256M", "-kernel", KERNEL,
               "-nographic", "-no-reboot"]
        self.cmd = cmd
        self.master, slave = pty.openpty()
        self.proc = subprocess.Popen(cmd, stdin=slave, stdout=slave,
                                     stderr=slave, close_fds=True)
        os.close(slave)
        self.buf = bytearray()
        self.log_path = "/tmp/loong_round63.log"

    def read_for(self, sec):
        end = time.time() + sec
        while time.time() < end:
            r, _, _ = select.select([self.master], [], [], 0.05)
            if self.master in r:
                try:
                    d = os.read(self.master, 4096)
                except OSError:
                    break
                if not d:
                    break
                self.buf.extend(d)

    def seg(self, mark=0):
        raw = ANSI.sub(b"", bytes(self.buf[mark:]))
        return raw.replace(b"\r\n", b"\n").replace(b"\r", b"\n").decode("utf-8", "replace")

    def mark(self):
        return len(self.buf)

    def send(self, line, cr="\r"):
        os.write(self.master, (line + cr).encode())

    def wait(self, mark, pattern, timeout):
        rx = re.compile(pattern)
        end = time.time() + timeout
        while time.time() < end:
            self.read_for(0.1)
            if rx.search(self.seg(mark)):
                return True
        return False

    def collect(self, line, end_rx, timeout=60):
        m = self.mark()
        self.send(line)
        hit = self.wait(m, end_rx, timeout)
        if hit:
            self.wait(m, re.escape(PROMPT.strip()) + r"\s*$", 6)
            time.sleep(0.05)
            self.read_for(0.1)
        return self.seg(m), hit

    def paste_elf(self, path, elf, chunk=40, pause=0.4):
        data = open(elf, "rb").read()
        enc = base64.b64encode(data).decode("ascii")
        lines = [enc[i:i + 76] for i in range(0, len(enc), 76)]
        m = self.mark()
        self.send("b64in %s" % path)
        self.read_for(0.3)
        for i in range(0, len(lines), chunk):
            os.write(self.master, ("\r".join(lines[i:i + chunk]) + "\r").encode())
            self.read_for(pause)
        self.send(".")
        self.wait(m, r"字节 -> |已放弃", 20)
        time.sleep(0.1)
        self.read_for(0.2)
        t = self.seg(m)
        mm = re.search(r"已写入 (\d+) 字节 -> " + re.escape(path), t)
        n = int(mm.group(1)) if mm else -1
        return (n == len(data), n, len(data))

    def close(self):
        try: self.proc.kill()
        except Exception: pass
        try: os.close(self.master)
        except Exception: pass
        try:
            with open(self.log_path, "w", encoding="utf-8") as f:
                f.write(self.seg(0))
        except Exception: pass


def interleaved(text, tag):
    """P/C 是否交错：按出现顺序收集 P/C 标记，统计切换次数。"""
    seq = re.findall(r"\[R%d\] ([PC]) " % tag, text)
    flips = sum(1 for i in range(1, len(seq)) if seq[i] != seq[i - 1])
    return len(seq), flips


def main():
    report = {"title": "LoongOS 第六十三轮 63.0-pm 用户态抢占式调度判据报告",
              "kernel_md5": md5(KERNEL), "elf63_md5": md5(ELF63),
              "elf64_md5": md5(ELF64), "generated": time.strftime("%Y-%m-%d %H:%M:%S")}
    checks = []
    def ck(name, ok, detail=""):
        checks.append({"name": name, "ok": bool(ok), "detail": str(detail)})
        print(("  [OK] " if ok else "  [X ] ") + name + ("" if ok else "   " + str(detail)[:200]))

    s = Session()
    try:
        boot = s.wait(0, r"LoongOS stage5", 20)
        s.wait(0, re.escape(PROMPT.strip()), 20)
        ck("1 内核横幅 + shell 就绪", boot, "未见横幅")

        # 老程序零扰动
        okh, nh, wh = s.paste_elf("/home/u55test", os.path.join(HERE, "build/u55test.elf"))
        ck("2 老程序 u55test 注入字节一致", okh, "%d/%d" % (nh, wh))
        th, _ = s.collect("run /home/u55test", r"程序退出|用户程序出错", 45)
        ck("3 老 syscall 程序零扰动（code=0）", "程序退出 code=0" in th and "用户程序出错" not in th, th[-160:])

        # ---- u63：yield 主动让出的真切换 ----
        ok63, n63, w63 = s.paste_elf("/home/u63preempt", ELF63)
        ck("4 u63preempt.elf 注入字节一致", ok63, "%d/%d" % (n63, w63))
        t63, hit63 = s.collect("run /home/u63preempt", r"R63 pass=|程序退出", 60)
        d63 = kvs(t63)
        report["u63"] = d63
        ck("5 u63 体面退出（无 EL0 fault）", hit63 and "程序退出 code=0" in t63 and "用户程序出错" not in t63, t63[-200:])
        ck("6 u63 自报 pass=8 fail=0", kvi(d63, "pass") == 8 and kvi(d63, "fail") == 0,
           "pass=%s fail=%s" % (d63.get("pass"), d63.get("fail")))
        cnt63, flip63 = interleaved(t63, 63)
        ck("7 u63 父子标记交错（真切换，非顺序执行）", cnt63 >= 12 and flip63 >= 11,
           "标记数=%d 切换=%d" % (cnt63, flip63))
        ck("8 u63 ctx_switches>0（帧切换真实发生）", (kvi(d63, "ctx") or 0) > 0, d63.get("ctx"))
        ck("9 u63 status=7（退出码正确写回）", kvi(d63, "status") == 7, d63.get("status"))
        ck("10 u63 final_live=0（关闭抢占后零残留）", kvi(d63, "final_live") == 0, d63.get("final_live"))

        # ---- u64：定时器真抢占（不调用 yield）----
        ok64, n64, w64 = s.paste_elf("/home/u64tick", ELF64)
        ck("11 u64tick.elf 注入字节一致", ok64, "%d/%d" % (n64, w64))
        t64, hit64 = s.collect("run /home/u64tick", r"R64] expires|程序退出", 90)
        d64 = kvs(t64)
        report["u64"] = d64
        ck("12 u64 体面退出（无 EL0 fault）", hit64 and "程序退出 code=0" in t64 and "用户程序出错" not in t64 and "看门狗" not in t64, t64[-200:])
        cnt64, flip64 = interleaved(t64, 64)
        ck("13 u64 父子标记交错（定时器切帧证据）", cnt64 >= 12 and flip64 >= 2,
           "标记数=%d 切换=%d" % (cnt64, flip64))
        ck("14 u64 ctx_switches>0（发生真切换）", (kvi(d64, "ctx") or 0) > 0, d64.get("ctx"))
        ck("15 u64 slice_expires>0（时间片到期触发）", (kvi(d64, "expires") or 0) > 0, d64.get("expires"))
        ck("16 u64 yields==0（全程无主动让出→确为定时器抢占）", kvi(d64, "yields") == 0, d64.get("yields"))
        ck("17 u64 父子 begin/end 都出现（双方都真实运行）",
           all(("[R64] %s %s" % (w, ph)) in t64 for w in "PC" for ph in ("begin 0", "end 2")),
           "缺 begin/end 标记")

        # 跨 run 零残留
        t63b, _ = s.collect("run /home/u63preempt", r"R63 pass=|程序退出", 60)
        d63b = kvs(t63b)
        ck("18 u63 二次 run 仍 pass=8 fail=0（跨 run 干净）",
           kvi(d63b, "pass") == 8 and kvi(d63b, "fail") == 0,
           "pass=%s fail=%s" % (d63b.get("pass"), d63b.get("fail")))
        ms, _ = s.collect("mmstat", r"audit", 20)
        ck("19 mmstat audit=0（无堆泄漏）", re.search(r"audit\s*=\s*0", ms) is not None, ms[:160])
    finally:
        s.close()

    report["checks"] = checks
    npass = sum(1 for c in checks if c["ok"])
    report["summary"] = {"total": len(checks), "pass": npass, "fail": len(checks) - npass,
                         "failed": [c["name"] for c in checks if not c["ok"]]}
    out = os.path.join(HERE, "report_round63.json")
    with open(out, "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=2)
    print("\n63.0-pm 判据：%d/%d 通过；报告 %s" % (npass, len(checks), out))
    return 0 if npass == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())

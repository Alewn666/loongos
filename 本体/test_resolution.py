#!/usr/bin/env python3
"""显示分辨率升级判据：多分辨率启动 + 真实 screendump 像素验证。

覆盖：
  1. 默认 800x600（不传 opt/loongos.res）：串口日志与真实画面保持原基线；
  2. 1024x768 / 1280x720 / 1600x1200 / 1920x1080 / 2560x1440：
     通过 QEMU -fw_cfg name=opt/loongos.res,string=WxH 指定；
  3. 非法/超大分辨率回退 800x600（白名单 + 16MB ramfb 窗口保护）；
  4. 经典桌面在 1280x720 下同样自适应（不是只改 mac 桌面）；
  5. UEFI ISO 路径（AAVMF + ramfb）下由内核重新协商 ramfb 到 1280x720。

每个用例都直接读 QMP screendump，验证尺寸、颜色数、非背景像素占比，
避免「串口说配置成功但屏幕还是旧尺寸/黑屏」的假绿。
"""
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time
from collections import Counter

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from qemu_guard import preflight, release

KERNEL = os.environ.get("KERNEL", os.path.join(HERE, "kernel.elf"))
ISO = os.path.join(HERE, "iso", "loongos.iso")
VARS_SRC = "/usr/share/AAVMF/AAVMF_VARS.fd"
CODE = "/usr/share/AAVMF/AAVMF_CODE.fd"
TAG = os.environ.get("TAG", "resolution")


class Qmp:
    def __init__(self, path):
        end = time.time() + 15
        while True:
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(path)
                break
            except OSError:
                if time.time() > end:
                    raise
                time.sleep(0.1)
        self.s.settimeout(8)
        self.buf = b""
        self._line()
        self.cmd("qmp_capabilities")

    def _line(self):
        while b"\n" not in self.buf:
            self.buf += self.s.recv(65536)
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8", "replace"))

    def cmd(self, execute, arguments=None):
        msg = {"execute": execute}
        if arguments:
            msg["arguments"] = arguments
        self.s.sendall((json.dumps(msg) + "\n").encode())
        while True:
            r = self._line()
            if "return" in r or "error" in r:
                return r

    def shot(self, path):
        try:
            os.unlink(path)
        except OSError:
            pass
        self.cmd("screendump", {"filename": path})
        for _ in range(60):
            if os.path.exists(path) and os.path.getsize(path) > 1000:
                break
            time.sleep(0.05)
        return path


def boot_and_check(name, res, exp_w, exp_h, classic=False, iso=False, timeout=45):
    slug = re.sub(r"[^0-9A-Za-z]", "_", name)
    log = "/tmp/loongos_%s_%s.log" % (TAG, slug)
    qmp = "/tmp/loongos_%s_%s.sock" % (TAG, slug)
    ppm = "/tmp/loongos_%s_%s.ppm" % (TAG, slug)
    varsf = "/tmp/loongos_%s_%s_vars.fd" % (TAG, slug)
    for p in (log, qmp, ppm):
        try:
            os.unlink(p)
        except OSError:
            pass

    cmd = ["qemu-system-aarch64", "-machine", "virt,gic-version=2",
           "-cpu", "cortex-a57", "-m", "256", "-smp", "1"]
    if iso:
        open(varsf, "wb").write(open(VARS_SRC, "rb").read())
        cmd += ["-drive", "if=pflash,format=raw,readonly=on,file=" + CODE,
                "-drive", "if=pflash,format=raw,file=" + varsf,
                "-cdrom", ISO, "-no-reboot"]
    else:
        cmd += ["-kernel", KERNEL]
    cmd += ["-display", "none", "-serial", "file:" + log,
            "-qmp", "unix:%s,server=on,wait=off" % qmp,
            "-device", "ramfb",
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-tablet,bus=xhci.0,port=1",
            "-device", "usb-mouse,bus=xhci.0,port=2",
            "-device", "usb-kbd,bus=xhci.0,port=3"]
    if res is not None:
        cmd += ["-fw_cfg", "name=opt/loongos.res,string=" + res]
    if classic:
        cmd += ["-fw_cfg", "name=opt/loongos.boot,string=classic"]

    marker = "图形桌面已就绪" if classic else "macOS 风格桌面已就绪"
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        end = time.time() + timeout
        raw = b""
        while time.time() < end:
            try:
                raw = open(log, "rb").read()
            except OSError:
                pass
            if marker.encode("utf-8") in raw:
                break
            if proc.poll() is not None:
                break
            time.sleep(0.15)
        if marker.encode("utf-8") not in raw:
            print("  ❌ %-28s 桌面未就绪（%s）" % (name, "ISO" if iso else "ELF"))
            print("     串口尾部：%r" % raw[-300:])
            return False
        text = raw.decode("utf-8", "replace")
        m = re.findall(r"\[fb  \].*?w=(\d+) h=(\d+)", text)
        log_size = (int(m[-1][0]), int(m[-1][1])) if m else None
        if res is None and not iso:
            if "[fb  ] fwcfg ramfb 已配置 800x600" not in text:
                print("  ❌ %-28s 默认启动日志不是 800x600" % name)
                return False

        time.sleep(0.9)                      # 等首帧全屏绘完
        q = Qmp(qmp)
        q.shot(ppm)
        from PIL import Image
        im = Image.open(ppm).convert("RGB")
        w, h = im.size
        if hasattr(im, "get_flattened_data"):
            pix = list(im.get_flattened_data())
        else:
            pix = list(im.getdata())
        colors = len(set(pix))
        cnt = Counter(pix)
        bg, bg_n = cnt.most_common(1)[0]
        nonbg = 1.0 - bg_n / float(w * h)
        ok_size = (w == exp_w and h == exp_h)
        ok_log = (log_size == (exp_w, exp_h))
        ok_color = (colors >= 16)
        ok_draw = (nonbg >= 0.01)
        ok = ok_size and ok_log and ok_color and ok_draw
        print("  %s %-28s 画面=%dx%d(期望 %dx%d) 日志=%s 颜色=%d 非背景=%.3f" %
              ("✅" if ok else "❌", name, w, h, exp_w, exp_h,
               "%dx%d" % log_size if log_size else "无", colors, nonbg))
        return ok
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


def main():
    if not preflight(need_mb=500, label=os.path.basename(__file__)):
        return 2
    try:
        cases = [
            ("默认 800x600", None, 800, 600, False, False),
            ("1024x768", "1024x768", 1024, 768, False, False),
            ("1280x720", "1280x720", 1280, 720, False, False),
            ("1600x1200", "1600x1200", 1600, 1200, False, False),
            ("1920x1080", "1920x1080", 1920, 1080, False, False),
            ("2560x1440", "2560x1440", 2560, 1440, False, False),
            ("非法分辨率回退", "9999x9999", 800, 600, False, False),
            ("经典桌面 1280x720", "1280x720", 1280, 720, True, False),
        ]
        if all(os.path.exists(p) for p in (ISO, VARS_SRC, CODE)):
            cases.append(("UEFI ISO 1280x720", "1280x720", 1280, 720, False, True))
        else:
            print("  - 跳过 UEFI ISO 用例（缺 ISO 或 AAVMF 固件）")
        ok_n = 0
        for c in cases:
            if boot_and_check(*c):
                ok_n += 1
        total = len(cases)
        print("\n分辨率升级判据：%d/%d 通过" % (ok_n, total))
        if ok_n == total:
            print("✅ 多分辨率显示验证全部通过")
            return 0
        return 1
    finally:
        release()


if __name__ == "__main__":
    sys.exit(main())

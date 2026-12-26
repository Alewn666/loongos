#!/usr/bin/env python3
"""显示分辨率升级判据：多分辨率启动 + 真实 screendump 像素验证。

覆盖：
  1. 默认 800x600（不传 opt/loongos.res）：串口日志与真实画面保持原基线；
  2. 1024x768 / 1280x720 / 1600x1200 / 1920x1080 / 2560x1440：
     通过 QEMU -fw_cfg name=opt/loongos.res,string=WxH 指定；
  3. 非法/超大分辨率回退 800x600（白名单 + 16MB ramfb 窗口保护）；
  4. 经典桌面在 1280x720 下同样自适应（不是只改 mac 桌面）；
  5. UEFI ISO 路径（AAVMF + ramfb）下由内核重新协商 ramfb 到 1280x720；
  6. 运行时切换：macOS 桌面「系统设置 → 显示器」点预设（800→1024x768→
     1920x1080→800x600）真实点击 + screendump 尺寸/内核 fb_w/fb_h；
  7. 运行时切换：经典桌面「设置 → 分辨率」循环切到 1024x768。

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

    def hmp(self, c):
        return self.cmd("human-monitor-command", {"command-line": c})

    def r32(self, addr):
        r = self.hmp("xp /1wx 0x%x" % addr)
        for tok in r.get("return", "").replace(":", " ").split():
            if tok.startswith("0x"):
                return int(tok, 16)
        return -1

    def click(self, x, y, W, H, wait=0.3):
        self.cmd("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (W - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (H - 1))}}]})
        time.sleep(0.08)
        self.cmd("input-send-event", {"events": [
            {"type": "btn", "data": {"down": True, "button": "left"}}]})
        time.sleep(0.06)
        self.cmd("input-send-event", {"events": [
            {"type": "btn", "data": {"down": False, "button": "left"}}]})
        time.sleep(wait)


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


def sym_addrs(elf):
    out = subprocess.check_output(["aarch64-linux-gnu-nm", "-n", elf], text=True)
    d = {}
    for l in out.splitlines():
        p = l.split()
        if len(p) == 3:
            try:
                d[p[2]] = int(p[0], 16)
            except ValueError:
                pass
    return d


def mac_offsets():
    src = ('#include "macwm.h"\n#include <stdio.h>\n#include <stddef.h>\n'
           'int main(){printf("%zu %zu %zu\\n", offsetof(struct mac_state, wins), '
           'sizeof(struct mac_win), offsetof(struct mac_state, dock_mask));return 0;}')
    c = "/tmp/loongos_rt_off.c"
    b = "/tmp/loongos_rt_off"
    open(c, "w").write(src)
    subprocess.check_call(["cc", "-I" + HERE, c, "-o", b])
    return tuple(int(x) for x in subprocess.check_output([b], text=True).split())


def rt_boot(tag, classic=False, timeout=45):
    """运行时切换用例专用启动（ramfb + 真键鼠输入），返回 (proc, log, qmp, ppm)。"""
    log = "/tmp/loongos_%s_%s.log" % (TAG, tag)
    qmp = "/tmp/loongos_%s_%s.sock" % (TAG, tag)
    ppm = "/tmp/loongos_%s_%s.ppm" % (TAG, tag)
    for p in (log, qmp, ppm):
        try:
            os.unlink(p)
        except OSError:
            pass
    cmd = ["qemu-system-aarch64", "-machine", "virt,gic-version=2",
           "-cpu", "cortex-a57", "-m", "256", "-smp", "1",
           "-kernel", KERNEL, "-display", "none", "-serial", "file:" + log,
           "-qmp", "unix:%s,server=on,wait=off" % qmp,
           "-device", "ramfb",
           "-device", "qemu-xhci,id=xhci",
           "-device", "usb-tablet,bus=xhci.0,port=1",
           "-device", "usb-mouse,bus=xhci.0,port=2",
           "-device", "usb-kbd,bus=xhci.0,port=3"]
    if classic:
        cmd += ["-fw_cfg", "name=opt/loongos.boot,string=classic"]
    marker = "图形桌面已就绪" if classic else "macOS 风格桌面已就绪"
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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
        proc.terminate()
        raise RuntimeError("桌面未就绪")
    time.sleep(0.9)                      # 等首帧全屏绘完
    return proc, log, qmp, ppm


def shot_stats(q, ppm):
    q.shot(ppm)
    from PIL import Image
    im = Image.open(ppm).convert("RGB")
    w, h = im.size
    pix = list(im.get_flattened_data()) if hasattr(im, "get_flattened_data") else list(im.getdata())
    colors = len(set(pix))
    bg, bn = Counter(pix).most_common(1)[0]
    return (w, h), colors, 1.0 - bn / float(w * h)


def runtime_mac_check():
    """macOS 桌面系统设置「显示器」页真实点击切换 + 回读 fb_w/fb_h + screendump。"""
    name = "运行时切换 macOS 设置"
    try:
        proc, log, qmp, ppm = rt_boot("rt_mac", False)
    except Exception as e:
        print("  ❌ %-28s 启动失败：%s" % (name, e))
        return False
    try:
        q = Qmp(qmp)
        A = sym_addrs(KERNEL)
        wins_off, wsize, dmask_off = mac_offsets()

        def win_of(app):
            for i in range(12):
                b = A["g_ms"] + wins_off + i * wsize
                v = q.r32(b + 16)
                if (v & 0xff) and ((v >> 8) & 0xff) == app:
                    v0 = q.r32(b)
                    v1 = q.r32(b + 4)
                    return (v0 & 0xffff, (v0 >> 16) & 0xffff,
                            v1 & 0xffff, (v1 >> 16) & 0xffff)
            return None

        def fb():
            return (q.r32(A["fb_w"]) & 0xffffffff, q.r32(A["fb_h"]) & 0xffffffff)

        dm = q.r32(A["g_ms"] + dmask_off)
        n = bin(dm & 0x7ff).count("1")
        ordn = sum(1 for a in range(8) if dm & (1 << a))
        x0 = max(4, (800 - (n * 45 - 5)) // 2)
        q.click(x0 + ordn * 45 + 20, 575, 800, 600, wait=0.8)
        wr = None
        for _ in range(10):
            wr = win_of(8)
            if wr:
                break
            time.sleep(0.15)
        ok_open = wr is not None
        if not ok_open:
            print("  ❌ %-28s 系统设置窗口未打开" % name)
            return False
        wx, wy, ww, wh = wr
        q.click(wx + 1 + 65, wy + 26 + 13 + 4 * 30 + 13, 800, 600, wait=0.4)
        ok_sel = q.r32(A["g_settings_sel"]) == 4

        # 1024x768：预设网格第 2 项（col=1,row=0）
        q.click(wx + 1 + 130 + 26 + 166 + 77, wy + 26 + 66 + 13, 800, 600, wait=1.2)
        sz1, c1, nb1 = shot_stats(q, ppm)
        t1 = open(log, "rb").read().decode("utf-8", "replace")
        ok1 = (sz1 == (1024, 768) and fb() == (1024, 768) and
               "已切换分辨率 1024x768" in t1 and c1 >= 16 and nb1 >= 0.01)

        # 1920x1080：预设第 9 项（col=0,row=4），窗口位置可能被夹，重新读
        wr2 = win_of(8) or wr
        wx, wy = wr2[0], wr2[1]
        q.click(wx + 1 + 130 + 26 + 77, wy + 26 + 66 + 4 * 32 + 13, 1024, 768, wait=1.6)
        sz2, c2, nb2 = shot_stats(q, ppm)
        t2 = open(log, "rb").read().decode("utf-8", "replace")
        ok2 = (sz2 == (1920, 1080) and fb() == (1920, 1080) and
               "已切换分辨率 1920x1080" in t2 and c2 >= 16 and nb2 >= 0.01)

        # 800x600：预设第 1 项（col=0,row=0）
        wr3 = win_of(8) or wr
        wx, wy = wr3[0], wr3[1]
        q.click(wx + 1 + 130 + 26 + 77, wy + 26 + 66 + 13, 1920, 1080, wait=1.6)
        sz3, c3, nb3 = shot_stats(q, ppm)
        ok3 = (sz3 == (800, 600) and fb() == (800, 600))

        ok = ok_open and ok_sel and ok1 and ok2 and ok3
        print("  %s %-28s 窗口=%s 左栏选中=%s 1024x768=%s 1920x1080=%s 回800x600=%s" %
              ("✅" if ok else "❌", name, ok_open, ok_sel, ok1, ok2, ok3))
        return ok
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


def runtime_classic_check():
    """经典桌面「设置 → 分辨率」点按循环：800x600 → 1024x768。"""
    name = "运行时切换经典桌面设置"
    try:
        proc, log, qmp, ppm = rt_boot("rt_classic", True)
    except Exception as e:
        print("  ❌ %-28s 启动失败：%s" % (name, e))
        return False
    try:
        q = Qmp(qmp)
        A = sym_addrs(KERNEL)
        q.click(49, 579, 800, 600, wait=0.5)          # 任务栏「开始」
        gmenu_n = q.r32(A["G_menu_n"])
        mh = 8 + gmenu_n * 26 + 8
        my = 600 - 42 - mh
        # 开始菜单第 7 项 = 设置（A_SET=6）
        q.click(10 + 8 + 108, my + 8 + 6 * 26 + 11, 800, 600, wait=0.8)
        # 设置窗口：open_app 第 5 个（G_open_seq=4）→ (144,140,380,300)
        q.click(144 + 1 + 196 + 81, 140 + 26 + 60 + 13, 800, 600, wait=1.2)
        (w, h), c, nb = shot_stats(q, ppm)
        txt = open(log, "rb").read().decode("utf-8", "replace")
        ok = ((w, h) == (1024, 768) and
              (q.r32(A["fb_w"]) & 0xffffffff, q.r32(A["fb_h"]) & 0xffffffff) == (1024, 768) and
              "已切换分辨率 1024x768" in txt and c >= 16 and nb >= 0.01)
        print("  %s %-28s 画面=%dx%d 日志=%s 颜色=%d 非背景=%.3f" %
              ("✅" if ok else "❌", name, w, h,
               "1024x768" if "已切换分辨率 1024x768" in txt else "无", c, nb))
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
        rt_cases = [("运行时切换 macOS 设置", runtime_mac_check),
                    ("运行时切换经典桌面设置", runtime_classic_check)]
        for _, fn in rt_cases:
            if fn():
                ok_n += 1
        total = len(cases) + len(rt_cases)
        print("\n分辨率升级判据：%d/%d 通过" % (ok_n, total))
        if ok_n == total:
            print("✅ 多分辨率显示验证全部通过")
            return 0
        return 1
    finally:
        release()


if __name__ == "__main__":
    sys.exit(main())

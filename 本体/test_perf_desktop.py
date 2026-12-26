#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""桌面性能与局部重绘基准（61.0-perf）。

用内核自带的只读性能计数（g_mac_present_cyc / g_mac_wall_cyc / g_mac_win_cyc /
g_mac_rest_cyc / g_mac_present_n / g_mac_redraw_n / g_mac_frq）在 QEMU TCG 下
测「一帧完整 desktop 帧」的 CPU 周期数，换算成毫秒。因为这些是客户机周期，
同一构建下跨宿主波动很小，适合当回归阈值。

四项场景（覆盖日常操作的主路径）：
  A 鼠标微动 ×20        光标移动 → 小脏区只该重画光标/悬停处
  B 聚焦搜索 开→输入5键→关   局部面板重绘 + 关闭后背景像素逐点恢复
  C 拖动 Finder 标题栏 ×6   拖动帧（双层投影 + 移动窗口重绘）
  D 空闲 1.2s              无输入时 presents/redraws 必须为 0（不空转重绘）

判据（阈值故意留足余量，只拦截「退回整屏重画」级别的退化）：
  A 鼠标帧均值 < 1.2ms（优化前 ~43.9ms）
  B 输入帧均值 < 8.0ms（优化前 ~51.5ms）
  C 拖动帧均值 < 6.0ms（优化前 ~47.0ms）
  D 空闲 presents / redraws == 0
"""
import json, os, socket, subprocess, sys, time
from PIL import Image, ImageChops
import numpy as np

BASE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, BASE)
from qemu_guard import preflight, release

TAG = "perfdesktop"
LOG = "/tmp/loongos_%s_serial.log" % TAG
QMP = "/tmp/loongos_%s_qmp.sock" % TAG
SHOTS = "/tmp/loongos_%s_shots" % TAG
JSON_OUT = "/tmp/loongos_perf_desktop.json"
os.makedirs(SHOTS, exist_ok=True)
for p in (LOG, QMP):
    try: os.unlink(p)
    except OSError: pass

W, H = 800, 600
SPOT_PANEL = (182, 80, 182 + 436, 80 + 352)     # (l,u,r,b)，同 macdesktop.c spot_panel_rect

# 阈值：毫秒
MAX_MOUSE_MS = 1.2
MAX_SPOT_MS = 8.0
MAX_DRAG_MS = 6.0


def syms(elf):
    out = subprocess.check_output(["aarch64-linux-gnu-nm", "-n", elf], text=True)
    d = {}
    for l in out.splitlines():
        p = l.split()
        if len(p) == 3:
            d[p[2]] = int(p[0], 16)
    return d


class Qmp:
    def __init__(self, path):
        end = time.time() + 15
        while True:
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(path); break
            except OSError:
                if time.time() > end: raise
                time.sleep(0.1)
        self.s.settimeout(10); self.buf = b""
        self._line(); self.cmd("qmp_capabilities")

    def _line(self):
        while b"\n" not in self.buf:
            self.buf += self.s.recv(65536)
        l, self.buf = self.buf.split(b"\n", 1)
        return json.loads(l.decode("utf-8", "replace"))

    def cmd(self, e, a=None):
        m = {"execute": e}
        if a: m["arguments"] = a
        self.s.sendall((json.dumps(m) + "\n").encode())
        while True:
            r = self._line()
            if "return" in r or "error" in r: return r

    def hmp(self, c):
        return self.cmd("human-monitor-command", {"command-line": c})

    def r64(self, name, A):
        txt = (self.hmp("xp /2wx 0x%x" % A[name]).get("return", "") or "")
        v = [int(t, 16) & 0xFFFFFFFF for t in txt.replace(":", " ").split() if t.startswith("0x")]
        return (v[0] | (v[1] << 32)) if len(v) >= 2 else 0

    def r32(self, name, A):
        txt = (self.hmp("xp /1wx 0x%x" % A[name]).get("return", "") or "")
        v = [int(t, 16) & 0xFFFFFFFF for t in txt.replace(":", " ").split() if t.startswith("0x")]
        return v[0] if v else 0

    def snap(self, A):
        return {"tot": self.r64("g_mac_present_cyc", A), "wall": self.r64("g_mac_wall_cyc", A),
                "win": self.r64("g_mac_win_cyc", A), "rest": self.r64("g_mac_rest_cyc", A),
                "n": self.r32("g_mac_present_n", A), "redraw": self.r32("g_mac_redraw_n", A)}

    def move(self, x, y):
        self.cmd("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (W - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (H - 1))}}]})

    def btn(self, down):
        self.cmd("input-send-event", {"events": [
            {"type": "btn", "data": {"down": bool(down), "button": "left"}}]})

    def key(self, qcode):
        self.cmd("send-key", {"keys": [{"type": "qcode", "data": qcode}]})

    def shot(self, name):
        ppm = os.path.join(SHOTS, name + ".ppm")
        png = os.path.join(SHOTS, name + ".png")
        try: os.unlink(ppm)
        except OSError: pass
        self.cmd("screendump", {"filename": ppm})
        for _ in range(80):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 1000: break
            time.sleep(0.03)
        im = Image.open(ppm).convert("RGB"); im.save(png); return im


def settle(q, A, quiet=0.35, timeout=8.0):
    t0 = time.time(); last = q.snap(A); last_t = time.time()
    while time.time() - t0 < timeout:
        time.sleep(0.12); cur = q.snap(A)
        if cur == last:
            if time.time() - last_t >= quiet: break
        else:
            last = cur; last_t = time.time()
    return last


def stats(a, b, frq):
    dn = b["n"] - a["n"]; dr = b["redraw"] - a["redraw"]
    if dn <= 0:
        return {"presents": dn, "redraws": dr, "avg_ms": None,
                "wall_ms": None, "win_ms": None, "rest_ms": None}
    ms = lambda x: (x / dn) / frq * 1000.0
    return {"presents": dn, "redraws": dr, "avg_ms": round(ms(b["tot"] - a["tot"]), 3),
            "wall_ms": round(ms(b["wall"] - a["wall"]), 3),
            "win_ms": round(ms(b["win"] - a["win"]), 3),
            "rest_ms": round(ms(b["rest"] - a["rest"]), 3),
            "cycles_total": b["tot"] - a["tot"], "cycles_wall": b["wall"] - a["wall"],
            "cycles_win": b["win"] - a["win"], "cycles_rest": b["rest"] - a["rest"]}


def changed_pixels(im_a, im_b, box):
    arr = np.asarray(ImageChops.difference(im_a, im_b).crop(box))
    return int((arr != 0).any(axis=2).sum())


def wait_boot(log, timeout=60):
    end = time.time() + timeout
    needle = "macOS 风格桌面已就绪".encode("utf-8")
    while time.time() < end:
        try:
            if needle in open(log, "rb").read(): return True
        except OSError:
            pass
        time.sleep(0.15)
    return False


def main():
    if not preflight(need_mb=400, label="test_perf_desktop"):
        return 2
    print("===== 桌面性能基准（61.0-perf） TAG=%s =====" % TAG)
    kernel = os.path.join(BASE, "kernel.elf")
    A = syms(kernel)
    for sym in ("g_mac_present_cyc", "g_mac_wall_cyc", "g_mac_win_cyc",
                "g_mac_rest_cyc", "g_mac_present_n", "g_mac_redraw_n", "g_mac_frq"):
        if sym not in A:
            print("  缺少性能计数符号 %s，FAIL" % sym); release(); return 1
    cmd = ["qemu-system-aarch64", "-machine", "virt,gic-version=2", "-cpu", "cortex-a57",
           "-m", "256", "-smp", "1", "-kernel", kernel, "-display", "none",
           "-serial", "file:" + LOG, "-qmp", "unix:%s,server=on,wait=off" % QMP,
           "-device", "ramfb", "-device", "qemu-xhci,id=xhci",
           "-device", "usb-tablet,bus=xhci.0,port=1",
           "-device", "usb-mouse,bus=xhci.0,port=2",
           "-device", "usb-kbd,bus=xhci.0,port=3"]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    fails = []
    result = {}
    try:
        if not wait_boot(LOG):
            print("  T0 未等到 macOS 桌面就绪，FAIL"); return 1
        q = Qmp(QMP); time.sleep(0.6)
        frq = q.r32("g_mac_frq", A) or 62500000
        print("  计数时基 g_mac_frq = %d Hz" % frq)
        result["frq"] = frq

        # ---- B 聚焦搜索：开 → 输入 5 键 → 关，并检查关闭后背景逐像素恢复 ----
        # 先做 B：此时指针只做过一次绝对跳转到空白桌面，窗口内容没有历史悬停残留
        q.move(650, 300); time.sleep(0.4); settle(q, A)
        s1 = q.snap(A)
        im_before = q.shot("before_spot")
        q.key("spc"); time.sleep(0.4); s2 = settle(q, A)
        im_open = q.shot("spot_open")
        open_diff = changed_pixels(im_before, im_open, SPOT_PANEL)
        for ch in "notes":
            q.key(ch); time.sleep(0.1)
        s3 = settle(q, A)
        b = stats(s2, s3, frq); result["spot_typing"] = b
        print("  B 聚焦搜索+5键    presents=%-2d redraws=%-2d avg=%s ms (wall=%s win=%s rest=%s)" %
              (b["presents"], b["redraws"], b["avg_ms"], b["wall_ms"], b["win_ms"], b["rest_ms"]))
        if open_diff < 5000:
            fails.append("Spotlight 面板未出现（面板区变化像素=%d）" % open_diff)
        if b["presents"] < 4 or b["avg_ms"] is None or b["avg_ms"] >= MAX_SPOT_MS:
            fails.append("聚焦搜索输入帧均耗时 %s ms ≥ %.1fms（presents=%d）" %
                         (b["avg_ms"], MAX_SPOT_MS, b["presents"]))
        q.key("esc"); time.sleep(0.45); settle(q, A)
        im_closed = q.shot("spot_closed")
        closed_diff = changed_pixels(im_before, im_closed, SPOT_PANEL)
        result["spot_panel"] = {"open_changed_px": open_diff, "closed_residual_px": closed_diff}
        print("  聚焦面板像素：打开变化=%d px，关闭后面板区残留差异=%d px" % (open_diff, closed_diff))
        if closed_diff != 0:
            fails.append("Spotlight 关闭后面板区域残留 %d 像素未恢复" % closed_diff)

        # ---- A 鼠标微动 ×20 ----
        q.move(400, 300); time.sleep(0.4); q.move(400, 300)
        s0 = settle(q, A)
        for i in range(20):
            q.move(300 + i * 4, 220 + (i % 5) * 3); time.sleep(0.025)
        s1 = settle(q, A)
        a = stats(s0, s1, frq); result["mouse"] = a
        print("  A 鼠标微动x20     presents=%-2d redraws=%-2d avg=%s ms (wall=%s win=%s rest=%s)" %
              (a["presents"], a["redraws"], a["avg_ms"], a["wall_ms"], a["win_ms"], a["rest_ms"]))
        if a["presents"] < 10:
            fails.append("鼠标微动未产生预期重绘 presents=%d" % a["presents"])
        if a["avg_ms"] is None or a["avg_ms"] >= MAX_MOUSE_MS:
            fails.append("鼠标帧均耗时 %s ms ≥ %.1fms" % (a["avg_ms"], MAX_MOUSE_MS))

        # ---- C 拖动 Finder 标题栏 ×6 ----
        q.move(300, 112); time.sleep(0.3); settle(q, A)
        q.btn(True); time.sleep(0.25); s5 = settle(q, A)
        for i in range(6):
            q.move(300 + (i + 1) * 25, 112 + (i + 1) * 18); time.sleep(0.03)
        s6 = settle(q, A); q.btn(False); time.sleep(0.3); settle(q, A)
        c = stats(s5, s6, frq); result["drag"] = c
        print("  C 拖动Finder x6   presents=%-2d redraws=%-2d avg=%s ms (wall=%s win=%s rest=%s)" %
              (c["presents"], c["redraws"], c["avg_ms"], c["wall_ms"], c["win_ms"], c["rest_ms"]))
        if c["presents"] < 4 or c["avg_ms"] is None or c["avg_ms"] >= MAX_DRAG_MS:
            fails.append("拖动帧均耗时 %s ms ≥ %.1fms（presents=%d）" %
                         (c["avg_ms"], MAX_DRAG_MS, c["presents"]))

        # ---- D 空闲 1.2s：不空转重绘 ----
        q.move(650, 300); time.sleep(0.35); settle(q, A)
        rem = time.time() % 60
        if rem > 56.5:                       # 避开整分时钟刷新，避免误报空闲重绘
            time.sleep(60 - rem + 0.5)
        s7 = q.snap(A); time.sleep(1.2); s8 = q.snap(A)
        idle_p = s8["n"] - s7["n"]; idle_r = s8["redraw"] - s7["redraw"]
        result["idle"] = {"presents": idle_p, "redraws": idle_r, "seconds": 1.2}
        print("  D 空闲 1.2s       presents=%d redraws=%d" % (idle_p, idle_r))
        if idle_p != 0 or idle_r != 0:
            fails.append("空闲 1.2s 出现 presents=%d redraws=%d" % (idle_p, idle_r))

        result["thresholds"] = {"mouse_ms": MAX_MOUSE_MS, "spot_ms": MAX_SPOT_MS,
                                "drag_ms": MAX_DRAG_MS}
        result["fails"] = fails
        try:
            with open(JSON_OUT, "w") as f:
                json.dump(result, f, ensure_ascii=False, indent=2)
        except OSError:
            pass
        print("  原始数据 JSON: %s" % JSON_OUT)
        ok = not fails
        print("===== 结果: %s =====" %
              ("ALL PASS" if ok else "FAIL -> " + " | ".join(fails)))
        return 0 if ok else 1
    finally:
        if p.poll() is None:
            p.send_signal(9)
            try: p.wait(timeout=5)
            except subprocess.TimeoutExpired: pass
        release()


if __name__ == "__main__":
    sys.exit(main())

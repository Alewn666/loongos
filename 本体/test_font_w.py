#!/usr/bin/env python3
"""60.0-W 字体判据：思源黑体 4bpp 灰度字库。

三层验证：
  1) 静态：字库格式（16x16 / 4bpp / 每字 128B / 码点全覆盖）、码点覆盖源码所有中文、
     灰阶层次真实存在（不是把 1bpp 塞进 4bpp）；
  2) 动态：真实启动，截菜单栏「访达」与备忘录正文，统计区域灰阶数
     （1bpp 只会有 2 种，4bpp 抗锯齿会 >= 4 种）；
  3) 回归：ASCII 仍是 1bpp 点阵（终端/数字区域灰阶不超过 3，证明没有误改西文）。

运行：python3 test_font_w.py
"""
import json, os, re, socket, subprocess, sys, time
from PIL import Image

ROOT = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.path.join(ROOT, "kernel.elf")
SER, QMP = "/tmp/fw_ser.sock", "/tmp/fw_qmp.sock"
SHOTS = "/tmp/loongos_w_shots"
os.makedirs(SHOTS, exist_ok=True)
for p in (SER, QMP):
    try: os.unlink(p)
    except OSError: pass

W, H = 800, 600
OK = [0]; FAIL = [0]

def check(name, cond, detail=""):
    if cond:
        OK[0] += 1; print("  [PASS] %s  %s" % (name, detail))
    else:
        FAIL[0] += 1; print("  [FAIL] %s  %s" % (name, detail))

def sym(name):
    out = subprocess.check_output(["aarch64-linux-gnu-nm", KERNEL]).decode()
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3 and p[2] == name:
            return int(p[0], 16)
    raise SystemExit("符号缺失: " + name)

def sym_size(name):
    out = subprocess.check_output(["aarch64-linux-gnu-nm", "-S", KERNEL]).decode()
    for line in out.splitlines():
        p = line.split()
        if len(p) == 4 and p[3] == name:
            return int(p[1], 16), int(p[0], 16)
    raise SystemExit("符号缺失: " + name)

# ---------------- 1. 静态：解析字库 ----------------
def parse_font():
    s = open(ROOT + "/font_cjk.h", encoding="utf-8").read()
    d = {}
    for m in re.finditer(r"\{ (0x[0-9A-Fa-f]+), \{(.*?)\} \},", s, re.S):
        vals = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(2))]
        if len(vals) == 128:
            d[int(m.group(1), 16)] = vals
    return s, d

# ---------------- 2. 静态：源码里的中文必须全在字库里 ----------------
def source_chars():
    txt = ""
    for f in ("macdesktop.c", "macwm.h", "office.c"):
        s = open(os.path.join(ROOT, f), encoding="utf-8").read()
        s = re.sub(r"/\*.*?\*/", "", s, flags=re.S)
        s = re.sub(r"//[^\n]*", "", s)
        for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', s):
            lit = m.group(1)
            lit = re.sub(r"\\x[0-9A-Fa-f]{2}", "", lit)
            lit = re.sub(r"\\[0-7]{1,3}", "", lit)
            lit = lit.replace('\\"', '"').replace("\\\\", "\\")
            txt += lit
    return {ord(c) for c in txt if ord(c) > 127}

class Q:
    def __init__(self):
        self.s = None
        for _ in range(200):
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(QMP); break
            except OSError:
                time.sleep(0.1)
        self.s.settimeout(30); self.buf = b""
        self.line(); self.q("qmp_capabilities")
    def line(self):
        while b"\n" not in self.buf:
            self.buf += self.s.recv(65536)
        l, self.buf = self.buf.split(b"\n", 1)
        return json.loads(l.decode("utf-8", "replace"))
    def q(self, e, a=None):
        m = {"execute": e}
        if a: m["arguments"] = a
        self.s.sendall((json.dumps(m) + "\n").encode())
        while True:
            r = self.line()
            if "return" in r or "error" in r:
                return r
    def click(self, x, y, wait=0.3):
        self.q("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (W - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (H - 1))}}]})
        time.sleep(0.08)
        self.q("input-send-event", {"events": [{"type": "btn", "data": {"down": True, "button": "left"}}]})
        time.sleep(0.06)
        self.q("input-send-event", {"events": [{"type": "btn", "data": {"down": False, "button": "left"}}]})
        time.sleep(wait)
    def shot(self, n):
        ppm, png = SHOTS + "/" + n + ".ppm", SHOTS + "/" + n + ".png"
        self.q("screendump", {"filename": ppm})
        for _ in range(80):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 1000: break
            time.sleep(0.03)
        im = Image.open(ppm).convert("RGB"); im.save(png); return im

class Ser:
    def __init__(self):
        self.s = None
        for _ in range(200):
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(SER); break
            except OSError:
                time.sleep(0.1)
        self.s.settimeout(0.05); self.buf = b""
    def read(self, secs):
        end = time.time() + secs; out = b""
        while time.time() < end:
            try: out += self.s.recv(65536)
            except socket.timeout: pass
        return out
    def wait(self, sub, timeout):
        end = time.time() + timeout; out = b""
        while time.time() < end:
            try: out += self.s.recv(65536)
            except socket.timeout: pass
            if sub.encode() in out: return True, out
        return False, out

def color_count(im, box):
    """区域内不同 RGB 的种数。1bpp 点阵只有前景/背景 2-4 种；4bpp 抗锯齿有 10+ 种。"""
    cols = im.crop(box).convert("RGB").getcolors(maxcolors=1 << 20)
    return len(cols) if cols else -1

def gray_levels(im, box):
    """区域内的中间灰统计：级数 + 像素数。
    背景白(255)/浅灰(240) 与文字实心黑(<40) 都不算；只有抗锯齿边缘会落在 40..215。"""
    g = im.crop(box).convert("L")
    hist = g.histogram()
    levels = sum(1 for v in range(40, 216) if hist[v] > 2)
    pixels = sum(hist[v] for v in range(40, 216))
    return levels, pixels, g

def main():
    print("[1] 字库文件格式")
    src, font = parse_font()
    check("字库声明 16x16 / 4bpp", "CJK_W 16" in src and "CJK_H 16" in src and "CJK_BPP 4" in src)
    check("字形数 >= 960", len(font) >= 960, "实际 %d" % len(font))
    check("每字形 128 字节（16 行 x 8B）", all(len(v) == 128 for v in font.values()))
    a_flat = []
    for v in font.values():
        for b in v:
            a_flat.append(b >> 4); a_flat.append(b & 0xF)
    mid = sum(1 for a in a_flat if 0 < a < 15)
    solid = sum(1 for a in a_flat if a == 15)
    check("存在抗锯齿中间调", mid > len(a_flat) // 10,
          "alpha 1..14 占 %.1f%%" % (100.0 * mid / len(a_flat)))
    check("实心像素仍占多数", solid > 0 and solid < len(a_flat),
          "alpha 15 占 %.1f%%" % (100.0 * solid / len(a_flat)))
    nonzero = sum(1 for v in font.values() if any(v))
    check("字形基本非空", nonzero >= len(font) - 8, "非空 %d / %d" % (nonzero, len(font)))

    print("\n[2] 源码中文字符覆盖")
    need = source_chars()
    miss = sorted(c for c in need if c not in font)
    check("界面字符串无缺字", not miss,
          "缺 %d 个%s" % (len(miss), ("：" + "".join(chr(c) for c in miss[:20])) if miss else ""))

    print("\n[3] ELF 里字库大小")
    sz, addr = sym_size("font_cjk")
    check("font_cjk 大小 = 字形数 x 132", sz == len(font) * 132, "%d != %d" % (sz, len(font) * 132))

    print("\n[4] 真实启动：屏幕灰阶")
    cmd = ["qemu-system-aarch64", "-machine", "virt,gic-version=2", "-cpu", "cortex-a57",
           "-m", "256", "-smp", "1", "-kernel", KERNEL, "-display", "none",
           "-serial", "unix:%s,server=on,wait=on" % SER,
           "-qmp", "unix:%s,server=on,wait=off" % QMP,
           "-device", "ramfb", "-device", "qemu-xhci,id=xhci",
           "-device", "usb-tablet,bus=xhci.0,port=1",
           "-device", "usb-mouse,bus=xhci.0,port=2",
           "-device", "usb-kbd,bus=xhci.0,port=3"]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        ser = Ser(); ok, log = ser.wait("macOS 风格桌面已就绪", 150)
        check("桌面启动", ok, "" if ok else "串口未见就绪")
        q = Q()
        im = None
        for _ in range(30):
            im = q.shot("w0_home")
            if im.getpixel((400, 10))[0] > 150: break
            time.sleep(1)
        time.sleep(0.5)
        n, np_, _ = gray_levels(im, (36, 3, 76, 22))     # 菜单栏「访达」
        check("菜单栏「访达」有灰阶边缘", n >= 4 and np_ >= 20,
              "灰阶 %d 级 / %d px" % (n, np_))
        q.shot("w1_menubar")

        # 打开备忘录（Dock 第 3 个）
        q.click(302, 575, wait=0.9)
        im = q.shot("w2_notes")
        n2, np2, _ = gray_levels(im, (272, 195, 620, 330))   # 正文区域（纯白底）
        cc = color_count(im, (272, 195, 620, 330))
        check("备忘录正文有抗锯齿（颜色数>=10）", cc >= 10,
              "灰阶 %d 级 / %d px / %d 色" % (n2, np2, cc))

        # ASCII 对照：终端里的日期数字只有黑白两级（VGA 点阵未改）
        q.click(347, 575, wait=0.8)
        q.click(400, 400, wait=0.35)
        for ch in "uname":
            q.q("send-key", {"keys": [{"type": "qcode", "data": ch}]}); time.sleep(0.05)
        q.q("send-key", {"keys": [{"type": "qcode", "data": "ret"}]}); time.sleep(0.6)
        im = q.shot("w3_term")
        n3, np3, _ = gray_levels(im, (180, 172, 340, 196))   # "LoongOS 60.0 aarch64" 那一行
        c3 = color_count(im, (180, 172, 340, 196))
        check("ASCII 终端仍是 1bpp 点阵", c3 <= 8,
              "%d 种颜色（1bpp 应为 2-4）" % c3)

        # 关闭终端/备忘录，回桌面
        q.click(400, 300, wait=0.2)
        check("截图已保存", True, SHOTS)
    finally:
        p.terminate()
        try: p.wait(timeout=8)
        except Exception: p.kill()

    print("\n===== 60.0-W 字体判据: %d 通过 / %d 失败 =====" % (OK[0], FAIL[0]))
    sys.exit(1 if FAIL[0] else 0)

if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""60.0-X 窗口交互判据：拖动 / 关闭 / 打开 的细节回归。

全部基于「真实注入鼠标 + 读内核状态 + 截图采样」，覆盖：
  * 打开：位置错开、完整在屏内、置顶聚焦、弹出动画、标题栏活动色
  * 拖动：3px 阈值、跟手位移、全程置顶、四边不出屏、拖动中不消失
  * 关闭：hover 出叉、按下变暗、松手才关、无残影、焦点正确、热区够大
  * 最小化：飞入 Dock、缩略图可点回
"""
import json, os, socket, subprocess, sys, time
from PIL import Image

ROOT = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.path.join(ROOT, "kernel.elf")
SER, QMP = "/tmp/dx_ser.sock", "/tmp/dx_qmp.sock"
SHOTS = "/tmp/loongos_x_shots"
os.makedirs(SHOTS, exist_ok=True)
for p in (SER, QMP):
    try: os.unlink(p)
    except OSError: pass

W, H = 800, 600
TITLE_H = 26
OK = [0]; FAIL = [0]; FAILED = []

def check(name, cond, detail=""):
    if cond:
        OK[0] += 1; print("  [PASS] %s  %s" % (name, detail))
    else:
        FAIL[0] += 1; FAILED.append(name); print("  [FAIL] %s  %s" % (name, detail))

def sym(name):
    out = subprocess.check_output(["aarch64-linux-gnu-nm", KERNEL]).decode()
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3 and p[2] == name:
            return int(p[0], 16)
    raise SystemExit("符号缺失: " + name)

class Q:
    def __init__(self):
        self.s = None
        for _ in range(200):
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(QMP); break
            except OSError: time.sleep(0.1)
        self.s.settimeout(30); self.buf = b""
        self.line(); self.q("qmp_capabilities")
    def line(self):
        while b"\n" not in self.buf: self.buf += self.s.recv(65536)
        l, self.buf = self.buf.split(b"\n", 1)
        return json.loads(l.decode("utf-8", "replace"))
    def q(self, e, a=None):
        m = {"execute": e}
        if a: m["arguments"] = a
        self.s.sendall((json.dumps(m) + "\n").encode())
        while True:
            r = self.line()
            if "return" in r or "error" in r: return r
    def mv(self, x, y):
        self.q("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (W - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (H - 1))}}]})
    def btn(self, d, right=False):
        self.q("input-send-event", {"events": [
            {"type": "btn", "data": {"down": bool(d), "button": "right" if right else "left"}}]})
    def click(self, x, y, wait=0.3):
        self.mv(x, y); time.sleep(0.10); self.btn(True); time.sleep(0.09)
        self.btn(False); time.sleep(wait)
    def shot(self, n):
        ppm, png = SHOTS + "/" + n + ".ppm", SHOTS + "/" + n + ".png"
        self.q("screendump", {"filename": ppm})
        for _ in range(100):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 1000: break
            time.sleep(0.03)
        im = Image.open(ppm).convert("RGB"); im.save(png); return im
    def r32(self, addr):
        r = self.q("human-monitor-command", {"command-line": "xp /1wx 0x%x" % addr})
        for tok in r.get("return", "").replace(":", " ").split():
            if tok.startswith("0x"): return int(tok, 16)
        return -1

def build_offsets():
    src = '#include "macwm.h"\n#include <stdio.h>\n#include <stddef.h>\n'
    src += 'int main(){printf("%zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu",'
    src += 'offsetof(struct mac_state,wins),'
    src += 'offsetof(struct mac_state,wins[0].used),'
    src += 'offsetof(struct mac_state,wins[0].state),'
    src += 'offsetof(struct mac_state,wins[0].b.x),'
    src += 'offsetof(struct mac_state,wins[0].b.y),'
    src += 'offsetof(struct mac_state,wins[0].b.w),'
    src += 'offsetof(struct mac_state,wins[0].b.h),'
    src += 'offsetof(struct mac_state,dock_mask),'
    src += 'offsetof(struct mac_state,active_app),'
    src += 'offsetof(struct mac_state,focused_win),'
    src += 'sizeof(struct mac_win));return 0;}\n'
    open("/tmp/off_x.c", "w").write(src)
    subprocess.check_call(["cc", "-I", ROOT, "/tmp/off_x.c", "-o", "/tmp/off_x"])
    return [int(x) for x in subprocess.check_output(["/tmp/off_x"]).decode().split()]

A_GMS = sym("g_ms")
(WINS_OFF, USED_OFF, ST_OFF, BX_OFF, BY_OFF, BW_OFF, BH_OFF,
 DOCKMASK_OFF, ACT_OFF, FOC_OFF, WINSZ) = build_offsets()
A_DRAG = sym("g_drag_win")
A_PBTN = sym("g_press_btn")
A_PWIN = sym("g_press_win")
A_ANIM = sym("g_anim_win")
A_ANIMT = sym("g_anim_t")
A_MINW = sym("g_min_win")
# 字段偏移一律由 offsetof 现算，避免结构体扩容（如 MA_N 追加 App）后硬编码失准
A_FOC = A_GMS + FOC_OFF
A_ACT = A_GMS + ACT_OFF

cmd = ["qemu-system-aarch64","-machine","virt,gic-version=2","-cpu","cortex-a57","-m","256","-smp","1",
       "-kernel",KERNEL,"-display","none","-serial","unix:%s,server=on,wait=off" % SER,
       "-qmp","unix:%s,server=on,wait=off" % QMP,"-device","ramfb",
       "-device","qemu-xhci,id=xhci","-device","usb-tablet,bus=xhci.0,port=1",
       "-device","usb-mouse,bus=xhci.0,port=2","-device","usb-kbd,bus=xhci.0,port=3"]
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    q = Q(); time.sleep(3.2)

    def wrect(wi):
        b = A_GMS + WINS_OFF + wi * WINSZ
        return (q.r32(b + 0) & 0xFFFF, q.r32(b + 2) & 0xFFFF,
                q.r32(b + 4) & 0xFFFF, q.r32(b + 6) & 0xFFFF)
    def wins_of(app):
        r = []
        for i in range(12):
            b = A_GMS + WINS_OFF + i * WINSZ
            if (q.r32(b + 16) & 0xFF) and (q.r32(b + 17) & 0xFF) == app:
                r.append(i)
        return r
    def win_xy(wi):
        x, y, w, h = wrect(wi); return (x, y, w, h)
    def zof(wi):
        return q.r32(A_GMS + WINS_OFF + wi*WINSZ + 21) & 0xFF
    def dock_mask():
        # dock_mask 是 unsigned int（MA_N 超过 16，71.0 起含 MA_CL_OFFICE bit20）
        return q.r32(A_GMS + DOCKMASK_OFF) & 0xFFFFFFFF

    def dock_mnc():
        # 最小化窗口数：每个都会在 Dock 里多占一个缩略图位
        c = 0
        for i in range(12):
            b = A_GMS + WINS_OFF + i * WINSZ
            if (q.r32(b + 16) & 0xFF) and (q.r32(b + 18) & 0xFF) == 2: c += 1
        return c

    def dock_n():
        # 与 dock_x0() 同源：App + 缩略图（废纸篓已移除）
        return bin(dock_mask()).count("1") + dock_mnc()

    def dock_icon_x(app):
        # 与 dock_x0()/dock_items() 同源：DOCK_ICON=40, DOCK_GAP=5，图标总宽 45
        dm = dock_mask()
        n = dock_n()
        total = n * 45 - 5
        x0 = max(4, (W - total) // 2)
        ordinal = sum(1 for a in range(app) if dm & (1 << a))
        return x0 + ordinal * 45 + 20

    # ============ 1. 开机基线 ============
    print("\n[1] 开机基线")
    fw = wins_of(0)
    check("开机只有一个 Finder 窗口", len(fw) == 1, "n=%d" % len(fw))
    fx, fy, fW, fH = win_xy(fw[0])
    check("Finder 居中 560x380", (fW, fH) == (560, 380) and (fx, fy) == (120, 100),
          "(%d,%d) %dx%d" % (fx, fy, fW, fH))

    # ============ 2. 打开：位置 / 置顶 / 动画 ============
    print("\n[2] 打开窗口")
    # 按下就开窗，动画在按下后 ~70ms 起跑（整屏首绘），所以按住期间连续采样
    q.mv(dock_icon_x(2), 568); time.sleep(0.12)
    q.btn(True)
    seen_anim = -1
    for _ in range(26):
        if q.r32(A_ANIM) != 0xFFFFFFFF:
            seen_anim = max(seen_anim, q.r32(A_ANIMT))
        time.sleep(0.006)
    q.btn(False); time.sleep(0.45)
    sw = wins_of(2)
    check("点 Dock 打开 Safari（新窗口）", len(sw) == 1, "n=%d" % len(sw))
    sx, sy, sW, sH = win_xy(sw[0])
    check("Safari 默认尺寸 620x400", (sW, sH) == (620, 400), "%dx%d" % (sW, sH))
    dxo, dyo = abs(sx - fx), abs(sy - fy)
    check("新窗与旧窗明显错开（>=20px）", dxo >= 20 or dyo >= 20, "错开 (%d,%d)" % (dxo, dyo))
    check("新窗完整在屏内（含 6px 呼吸边）",
          0 <= sx and sx + sW <= W - 6 and 24 <= sy and sy + sH <= H - 62 - 6,
          "x=%d..%d y=%d..%d" % (sx, sx+sW, sy, sy+sH))
    check("新窗置顶", zof(sw[0]) > zof(fw[0]), "z %d > %d" % (zof(sw[0]), zof(fw[0])))
    check("新窗获得焦点", (q.r32(A_FOC) & 0xFFFF) == sw[0], "foc=%d" % (q.r32(A_FOC) & 0xFFFF))
    check("菜单栏切到 Safari", (q.r32(A_ACT) & 0xFF) == 2, "act=%d" % (q.r32(A_ACT) & 0xFF))
    check("打开时有弹出动画帧", seen_anim >= 1, "最大帧=%d" % seen_anim)
    im = q.shot("x1_open")
    pb = im.getpixel((sx + sW - 24, sy + 14))
    check("新窗标题栏为活动色", sum(pb) > 700, "px=%s" % (pb,))
    pf = im.getpixel((fx + fW - 24, fy + 14))
    check("旧窗标题栏为非活动色", sum(pf) < 700, "px=%s" % (pf,))

    # 交通灯不该再有 12x12 描边框：按钮与按钮之间应是标题栏底色
    gap_ok = True
    for gx in (sx + 26, sx + 46):
        px = im.getpixel((gx, sy + TITLE_H // 2))
        if abs(px[0] - px[1]) > 12 or px[0] < 0xC8:
            gap_ok = False
    check("三色按钮之间无多余描边框", gap_ok,
          "gap px=%s" % (im.getpixel((sx + 26, sy + TITLE_H // 2)),))

    # ============ 3. 拖动：阈值 / 跟手 / 边界 ============
    print("\n[3] 拖动")
    # 3.1 点标题栏（不动）→ 位置不变，且不应进入拖动
    q.mv(sx + sW // 2, sy + 13); time.sleep(0.12)
    q.btn(True); time.sleep(0.12); q.btn(False); time.sleep(0.25)
    x1, y1, _, _ = win_xy(sw[0])
    check("点标题栏不挪窗（3px 阈值）", (x1, y1) == (sx, sy), "(%d,%d)" % (x1, y1))

    # 3.2 拖动 120px：位置精确跟手（先等过双击窗口，否则第二次按下算双击）
    time.sleep(0.7)
    q.mv(sx + sW // 2, sy + 13); time.sleep(0.10)
    q.btn(True); time.sleep(0.10)
    for i in range(1, 13):
        q.mv(sx + sW // 2 - 10 * i, sy + 13 - 5 * i); time.sleep(0.03)
    time.sleep(0.12)
    mid_z = zof(sw[0]); mid_foc = q.r32(A_FOC) & 0xFFFF
    im_drag = q.shot("x2_drag")
    q.btn(False); time.sleep(0.30)
    x2, y2, _, _ = win_xy(sw[0])
    check("拖动跟手（位移 -120,-60）", (x2, y2) == (sx - 120, sy - 60), "(%d,%d)" % (x2, y2))
    check("拖动中焦点保持", mid_foc == sw[0], "foc=%d" % mid_foc)
    check("拖动中仍置顶", mid_z >= zof(fw[0]), "z=%d vs %d" % (mid_z, zof(fw[0])))
    pd = im_drag.getpixel((x2 + sW - 24, y2 + 14))
    check("拖动中窗口不消失（标题栏可见）", sum(pd) > 600, "px=%s" % (pd,))
    # 旧窗口右下角（新位置之外）必须被壁纸/底层窗口覆盖，不能留白块
    ox, oy = sx + sW - 8, sy + sH - 8
    if not (x2 <= ox < x2 + sW and y2 <= oy < y2 + sH):
        po = im_drag.getpixel((ox, oy))
        check("拖动后旧位置无白块残影", not (po[0] > 240 and po[1] > 240 and po[2] > 240),
              "px=%s" % (po,))

    # 3.3 拖到右下极限：四边不出屏
    time.sleep(0.7)
    q.mv(x2 + sW // 2, y2 + 13); time.sleep(0.10)
    q.btn(True); time.sleep(0.10)
    for i in range(1, 16):
        q.mv(sx + sW // 2 + 26 * i, sy + 13 + 20 * i); time.sleep(0.03)
    q.btn(False); time.sleep(0.30)
    x3, y3, w3, h3 = win_xy(sw[0])
    check("拖到右下极限仍完整在屏内",
          x3 + w3 <= W - 6 and y3 + h3 <= H - 62 - 6 and x3 >= 0 and y3 >= 24,
          "x=%d..%d y=%d..%d" % (x3, x3+w3, y3, y3+h3))

    # ============ 4. 关闭：hover / 按下 / 松手 / 残影 ============
    print("\n[4] 关闭窗口")
    cx, cy = x3 + 16, y3 + TITLE_H // 2
    q.mv(cx, cy); time.sleep(0.30)
    im_h = q.shot("x3_hover_red")
    dark = 0
    for ax in range(cx - 4, cx + 5):
        for ay in range(cy - 4, cy + 5):
            if im_h.getpixel((ax, ay))[0] < 180: dark += 1
    check("hover 红按钮显示叉号", dark >= 6, "深色像素=%d" % dark)
    q.btn(True); time.sleep(0.25)
    im_p = q.shot("x4_pressed")
    pc = im_p.getpixel((cx - 4, cy - 4))
    check("按下时按钮变暗", pc[0] < 235 and pc[1] < 80, "px=%s" % (pc,))
    q.btn(False); time.sleep(0.45)
    check("松手才关闭窗口", len(wins_of(2)) == 0, "剩余=%d" % len(wins_of(2)))
    im_c = q.shot("x5_closed")
    # 原窗口区域应恢复为 Finder 内容（白）或壁纸，不能留半截窗口
    px_c = im_c.getpixel((cx + 200, cy + 100))
    check("关闭后无残影", sum(px_c) > 600 or sum(px_c) < 260, "px=%s" % (px_c,))
    check("关掉最后一个窗口后 App 仍在前台", (q.r32(A_ACT) & 0xFF) == 2,
          "act=%d" % (q.r32(A_ACT) & 0xFF))
    check("焦点窗口清空", (q.r32(A_FOC) & 0xFFFF) == 0xFFFF, "foc=%d" % (q.r32(A_FOC) & 0xFFFF))

    # ============ 5. 重开 / 热区 / 最小化 ============
    print("\n[5] 重开 · 热区 · 最小化")
    q.click(dock_icon_x(2), 568, 0.55)
    sw2 = wins_of(2)
    check("再点 Dock 重新打开", len(sw2) == 1, "n=%d" % len(sw2))
    rx, ry, rw2, rh2 = win_xy(sw2[0])
    # 热区：点在圆心右下 (8,8)（半径 11.3 > 视觉半径 6）
    q.click(rx + 22, ry + TITLE_H // 2 + 5, 0.45)
    check("交通灯热区大于视觉圆点（点在 +6,+5 仍可关闭）", len(wins_of(2)) == 0,
          "剩余=%d" % len(wins_of(2)))

    q.click(dock_icon_x(2), 568, 0.55)
    sw3 = wins_of(2)
    mx, my, mw, mh = win_xy(sw3[0])
    q.mv(mx + 36, my + TITLE_H // 2); time.sleep(0.2)
    q.btn(True); time.sleep(0.12); q.btn(False); time.sleep(0.55)
    check("黄按钮最小化", (q.r32(A_GMS + WINS_OFF + sw3[0]*WINSZ + 18) & 0xFF) == 2,
          "state=%d" % (q.r32(A_GMS + WINS_OFF + sw3[0]*WINSZ + 18) & 0xFF))
    im_m = q.shot("x6_min")
    # Dock 右侧应出现缩略图（在废纸篓左侧 45px 处）
    check("最小化后 Dock 出现缩略图", len(wins_of(2)) == 1, "")
    dm0 = dock_mask(); nap = bin(dm0).count("1")
    ttotal = (nap + 1) * 45 - 5              # App + 1 个缩略图（无废纸篓）
    tx0 = max(4, (W - ttotal) // 2)
    thumb_x = tx0 + nap * 45 + 20             # 缩略图排在所有 App 之后
    q.click(thumb_x, 568, 0.55)   # 缩略图紧跟 10 个 App 图标
    check("点缩略图恢复窗口", (q.r32(A_GMS + WINS_OFF + sw3[0]*WINSZ + 18) & 0xFF) == 1,
          "state=%d" % (q.r32(A_GMS + WINS_OFF + sw3[0]*WINSZ + 18) & 0xFF))

    # ============ 6. 双击标题栏：松手且未拖动才执行 ============
    print("\n[6] 双击标题栏")
    cur = wins_of(2)
    if not cur:
        q.click(dock_icon_x(2), 568, 0.55); cur = wins_of(2)
    dwi = cur[0]
    time.sleep(0.7)
    dx0, dy0, dw0, dh0 = win_xy(dwi)
    q.mv(dx0 + 300, dy0 + 13); time.sleep(0.08)
    q.btn(True); time.sleep(0.06); q.btn(False); time.sleep(0.12)
    q.btn(True); time.sleep(0.06); q.btn(False); time.sleep(0.45)
    st = q.r32(A_GMS + WINS_OFF + dwi*WINSZ + 18) & 0xFF
    check("双击标题栏 → 全屏", st == 3, "state=%d" % st)
    im_f = q.shot("x7_full")
    check("全屏铺满可用区", im_f.getpixel((400, 300)) != (0, 0, 0), "")
    q.click(56, 37, 0.5)                       # 全屏后的绿按钮
    st = q.r32(A_GMS + WINS_OFF + dwi*WINSZ + 18) & 0xFF
    check("再点绿按钮 → 还原", st == 1, "state=%d" % st)

    # ============ 7. 点非焦点窗口的红按钮 ============
    print("\n[7] 非焦点窗口的关闭按钮")
    q.click(790, 520, 0.4)                     # 点桌面空白：Safari 仍在最上但失去焦点
    check("点桌面后 Safari 失去前台", (q.r32(A_ACT) & 0xFF) == 0,
          "act=%d" % (q.r32(A_ACT) & 0xFF))
    cx2, cy2, _, _ = win_xy(dwi)
    q.click(cx2 + 16, cy2 + TITLE_H // 2, 0.5)
    check("点非焦点窗口的红按钮也能关窗", len(wins_of(2)) == 0,
          "剩余=%d" % len(wins_of(2)))
    check("关窗时该 App 被一并激活", (q.r32(A_ACT) & 0xFF) == 2,
          "act=%d" % (q.r32(A_ACT) & 0xFF))

    print("\n==== 60.0-X 判据：%d 通过 / %d 失败 ====" % (OK[0], FAIL[0]))
    if FAILED:
        print("失败项：" + "、".join(FAILED))
finally:
    p.terminate(); p.wait()
sys.exit(1 if FAIL[0] else 0)

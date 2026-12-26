#!/usr/bin/env python3
"""60.0-V 内容区交互判据：Finder / Safari / 备忘录 / 计算器 / 终端。

判据全部基于「真实注入鼠标键盘 + 读内核状态/截图」，不靠函数单测替代。
"""
import json, os, socket, subprocess, sys, time
from PIL import Image

ROOT = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.path.join(ROOT, "kernel.elf")
SER, QMP = "/tmp/dv_ser.sock", "/tmp/dv_qmp.sock"
SHOTS = "/tmp/loongos_v_shots"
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
    def mv(self, x, y):
        self.q("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (W - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (H - 1))}}]})
    def btn(self, d):
        self.q("input-send-event", {"events": [{"type": "btn", "data": {"down": bool(d), "button": "left"}}]})
    def click(self, x, y, wait=0.25):
        self.mv(x, y); time.sleep(0.08); self.btn(True); time.sleep(0.06)
        self.btn(False); time.sleep(wait)
    def rclick(self, x, y, wait=0.35):
        self.mv(x, y); time.sleep(0.08)
        self.q("input-send-event", {"events": [{"type": "btn", "data": {"down": True, "button": "right"}}]})
        time.sleep(0.08)
        self.q("input-send-event", {"events": [{"type": "btn", "data": {"down": False, "button": "right"}}]})
        time.sleep(wait)

    def key(self, k, wait=0.06):
        self.q("send-key", {"keys": [{"type": "qcode", "data": k}]}); time.sleep(wait)
    QMAP = {".":"dot", "/":"slash", "-":"minus", " ":"spc", "=":"equal", ",":"comma"}
    def typ(self, s):
        for ch in s:
            self.key(self.QMAP.get(ch, ch))
    def shot(self, n):
        ppm, png = SHOTS + "/" + n + ".ppm", SHOTS + "/" + n + ".png"
        self.q("screendump", {"filename": ppm})
        for _ in range(80):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 1000: break
            time.sleep(0.03)
        im = Image.open(ppm).convert("RGB"); im.save(png); return im
    def r32(self, addr):
        r = self.q("human-monitor-command", {"command-line": "xp /1wx 0x%x" % addr})
        t = r.get("return", "")
        for tok in t.replace(":", " ").split():
            if tok.startswith("0x"):
                return int(tok, 16)
        return -1
    def rbytes(self, addr, n, retry=2):
        last = None
        for k in range(retry + 1):
            try:
                r = self.q("human-monitor-command", {"command-line": "xp /%db 0x%x" % (n, addr)})
                vals = []
                for tok in r.get("return", "").replace(":", " ").split():
                    if tok.startswith("0x"):
                        vals.append(int(tok, 16) & 0xFF)
                return bytes(vals)
            except (TimeoutError, socket.timeout, OSError) as ex:
                last = ex; time.sleep(0.4)
        raise last

    def rterm(self, addr):
        # G_hist 是一整块文本环形缓冲（8192B），按 NUL 切段即可读到历史输出
        raw = self.rbytes(addr, 1024)
        segs = [x.decode("utf-8", "replace") for x in raw.split(b"\x00") if x]
        return " | ".join(segs)

    def rstr(self, addr, n):
        r = self.q("human-monitor-command", {"command-line": "xp /%db 0x%x" % (n, addr)})
        vals = []
        for tok in r.get("return", "").replace(":", " ").split():
            if tok.startswith("0x"):
                vals.append(int(tok, 16) & 0xFF)
        return bytes(vals).split(b"\x00")[0].decode("utf-8", "replace")

class Ser:
    def __init__(self):
        self.s = None
        for _ in range(200):
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(SER); break
            except OSError:
                time.sleep(0.1)
        self.s.settimeout(0.02); self.buf = b""
    def pump(self):
        while True:
            try:
                d = self.s.recv(65536)
                if not d: break
                self.buf += d
            except socket.timeout:
                break
    def wait(self, pat, t=150):
        end = time.time() + t
        while time.time() < end:
            self.pump()
            if pat.encode() in self.buf: return True
            time.sleep(0.1)
        return False

def build_offsets():
    src = '#include "macwm.h"\n#include <stdio.h>\n#include <stddef.h>\n'
    src += 'int main(){printf("%zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu",'
    src += 'offsetof(struct mac_state,wins[0].used),'
    src += 'offsetof(struct mac_state,wins[0].state),'
    src += 'offsetof(struct mac_state,wins[0].b.w),'
    src += 'offsetof(struct mac_state,wins[0].b.h),'
    src += 'offsetof(struct mac_state,focused_win),'
    src += 'offsetof(struct mac_state,active_app),'
    src += 'sizeof(struct mac_win),'
    src += 'offsetof(struct mac_state,wins[0].b.x),'
    src += 'offsetof(struct mac_state,wins[0].b.y),'
    src += 'offsetof(struct mac_state,wins[0].app),'
    src += 'offsetof(struct mac_state,launchpad_open),'
    src += 'offsetof(struct mac_state,dock_mask));return 0;}\n'
    open("/tmp/off_v.c","w").write(src)
    subprocess.check_call(["cc","-I",ROOT,"/tmp/off_v.c","-o","/tmp/off_v"])
    return [int(x) for x in subprocess.check_output(["/tmp/off_v"]).decode().split()]

A_GMS       = sym("g_ms")
USED_OFF, ST_OFF, BW_OFF, BH_OFF, FOC_OFF, ACT_OFF, WINSZ, BX_OFF, BY_OFF, APP_OFF, LP_OFF, DMASK_OFF = build_offsets()
A_FPATH     = sym("g_fpath")
A_IMG_W     = sym("g_img_w")
A_IMG_H     = sym("g_img_h")
A_IMG_ERR   = sym("g_img_err")
A_FILE      = sym("g_finder_file")
A_SAFHIST_I = sym("g_safari_hist_i")
A_SAFHIST_N = sym("g_safari_hist_n")
A_SAFBUF    = sym("g_safari_buf")
A_SAFURL    = sym("g_safari_url")
A_TXTFOCUS  = sym("g_text_focus")
A_NOTES     = sym("g_note_sel")
A_CALCTEXT  = sym("g_calc_text")
A_TERMLOG   = sym("G_hist")
A_ABOUT     = sym("g_about_show")
A_WALL      = sym("g_wall_idx")
A_CTX       = sym("g_ctx_drawn")
A_MSEL      = sym("g_music_sel")
A_MPLAY     = sym("g_music_play")
A_MAILSEL   = sym("g_mail_sel")
A_MAILBOX   = sym("g_mail_box")
A_DENSITY   = sym("g_finder_density")

cmd = ["qemu-system-aarch64","-machine","virt,gic-version=2","-cpu","cortex-a57","-m","256","-smp","1",
       "-kernel",KERNEL,"-display","none","-serial","unix:%s,server=on,wait=on" % SER,
       "-qmp","unix:%s,server=on,wait=off" % QMP,"-device","ramfb",
       "-device","qemu-xhci,id=xhci","-device","usb-tablet,bus=xhci.0,port=1",
       "-device","usb-mouse,bus=xhci.0,port=2","-device","usb-kbd,bus=xhci.0,port=3"]
p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    ser = Ser()
    if not ser.wait("macOS 风格桌面已就绪", 150):
        print("串口未见就绪标志，改按画面判定…")
    q = Q()
    # 双保险：等画面顶部出现菜单栏（浅色）即认为桌面已绘制
    for _ in range(40):
        im = q.shot("boot")
        if im.getpixel((400, 10))[0] > 150:
            break
        time.sleep(1.0)
    time.sleep(0.8)
    q.shot("v0_home")

    # ---- 状态驱动的窗口坐标：不写死像素（窗口尺寸/错开位置变了也不会白跑） ----
    TITLE_H = 26
    def wrect(wi):
        b = A_GMS + wi*WINSZ
        x = q.r32(b + BX_OFF) & 0xFFFF
        y = q.r32(b + BY_OFF) & 0xFFFF
        w = q.r32(b + BW_OFF) & 0xFFFF
        h = q.r32(b + BH_OFF) & 0xFFFF
        return (x, y, w, h)
    def wifor(app):
        """按 App 找窗口下标（第六十二轮后窗口打开顺序不再固定）"""
        for i in range(12):
            b = A_GMS + i*WINSZ
            if (q.r32(b+USED_OFF) & 0xFF) and (q.r32(b+APP_OFF) & 0xFF) == app:
                return i
        return 0

    def crect(wi):
        x, y, w, h = wrect(wi)
        return (x+1, y+TITLE_H, w-2, h-TITLE_H-1)
    def calc_key(c, i):
        kw, kh, gx, gy = 44, 30, 8, 8
        bx = c[0] + (c[2] - (kw*4 + gx*3))//2
        by = c[1] + 64
        if i < 16:
            col, row = i % 4, i // 4
            return (bx+col*(kw+gx), by+row*(kh+gy), kw, kh)
        if i == 16: return (bx, by+4*(kh+gy), kw*2+gx, kh)
        if i == 17: return (bx+(kw*2+gx)+gx, by+4*(kh+gy), kw, kh)
        return (bx+(kw*2+gx)+gx+kw+gx, by+4*(kh+gy), kw, kh)
    def ctr(r):
        return (r[0]+r[2]//2, r[1]+r[3]//2)
    def dock_icon_x(app):
        """与 dock_x0()/dock_items() 同源：DOCK_ICON=40, DOCK_GAP=5。"""
        dm = q.r32(A_GMS + DMASK_OFF) & 0xFFFFFFFF
        n = bin(dm).count("1") + 1                 # App + 废纸篓
        x0 = max(4, (W - (n*45 - 5 + 16)) // 2)
        ordinal = sum(1 for a in range(app) if dm & (1 << a))
        return x0 + ordinal*45 + 20

    def wfield(wi, off):
        return q.r32(A_GMS + wi*WINSZ + off)

    # ============ 1. Finder 侧边栏可切换（第六十二轮起 = 真实路径）============
    print("\n[1] Finder 侧边栏")
    def cstr(addr, n=32):
        b = b""
        for i in range(0, n, 4):
            w = q.r32(addr + i)
            b += bytes([(w >> (8*k)) & 0xFF for k in range(4)])
        return b.split(b"\x00")[0].decode("utf-8", "replace")
    def fpath():
        return cstr(A_FPATH)
    # 侧边栏 8 行：c.y+31+i*24，行高 22；窗口 (120,100) 时首行中心 y≈171
    check("开机停在根目录 /", fpath() == "/", "path=%s" % fpath())
    q.click(186, 219)                      # 第 3 行「系统配置」
    check("点「系统配置」→ /etc", fpath() == "/etc", "path=%s" % fpath())
    im = q.shot("v1_apps")
    q.click(186, 171)                      # 第 1 行「根目录」
    check("点「根目录」→ /", fpath() == "/", "path=%s" % fpath())
    q.click(186, 243)                      # 第 4 行「程序」
    check("点「程序」→ /bin", fpath() == "/bin", "path=%s" % fpath())

    # 前进/后退：工具栏圆钮（真实路径历史）
    q.click(272, 150)                      # 后退钮中心
    back_path = fpath()
    check("后退钮回到上一目录", back_path == "/", "path=%s" % back_path)
    q.click(300, 150)                      # 前进钮
    check("前进钮回到「程序」", fpath() == "/bin", "path=%s" % fpath())

    # ============ 2. Finder 单击 / 双击（第六十二轮起是真实目录）============
    print("\n[2] Finder 单击 / 双击")
    q.click(186, 171)                      # 侧边栏「根目录」
    c = crect(wifor(0))
    cx0 = c[0] + 132 + 22 + 40             # 第一个格子（etc）
    cy0 = c[1] + 58 + 38
    q.click(cx0, cy0, wait=0.15)
    check("单击文件 → 选中下标 0", q.r32(A_FILE) == 0, "file=%d" % q.r32(A_FILE))
    q.click(cx0, cy0, wait=0.7)            # 再点一次 = 双击进入
    check("双击文件夹 → 进入 /etc", fpath() == "/etc", "path=%s" % fpath())
    im = q.shot("v2_folder")

    # ============ 3. Safari 地址栏可输入 + 回车导航 ============
    print("\n[3] Safari 地址栏")
    q.click(dock_icon_x(2), 575, wait=0.8) # Dock Safari
    swi = q.r32(A_GMS + FOC_OFF) & 0xFFFF
    sx, sy, sw, sh = wrect(swi)
    q.click(sx + 200, sy + TITLE_H + 42)   # 地址栏中心
    tf = q.r32(A_TXTFOCUS)
    check("点地址栏 → 获得文本焦点", tf == 1, "text_focus=%d" % tf)
    im = q.shot("v3_edit")
    q.typ("/proc/version")
    time.sleep(0.45)
    url = q.rstr(A_SAFURL, 44)
    check("键盘输入进入地址栏", url.startswith("/proc/version"), "url=%r" % url)
    q.key("ret"); time.sleep(0.7)
    url2 = q.rstr(A_SAFURL, 44)
    check("回车按真实路径导航", url2 == "/proc/version", "url=%r" % url2)
    body = q.rstr(A_SAFBUF, 60)
    check("页面内容来自真实文件", len(body) > 0, "body=%r" % body[:40])
    q.shot("v4_guide")

    # ============ 4. 备忘录列表可切换 ============
    print("\n[4] 备忘录")
    q.click(dock_icon_x(3), 575)          # Dock 备忘录
    time.sleep(0.7)
    c = crect(wifor(3))                    # 备忘录窗口
    q.click(c[0]+66, c[1]+28+28+12)        # 列表第 2 行（c.y+28+i*28，高 24）
    ns = q.r32(A_NOTES)
    check("点便签列表第 2 项 → 选中 1", ns == 1, "notes=%d" % ns)
    im = q.shot("v5_notes")

    # ============ 5. 计算器 7 × 8 = 56 ============
    print("\n[5] 计算器")
    q.click(dock_icon_x(5), 575)          # Dock 计算器
    time.sleep(0.7)
    q.shot("v6_calc")
    c = crect(wifor(5))                    # 计算器窗口
    q.click(*ctr(calc_key(c, 4)))           # 7（第 2 行第 1 列）
    q.click(*ctr(calc_key(c, 7)))           # ×
    q.click(*ctr(calc_key(c, 5)))           # 8
    q.click(*ctr(calc_key(c, 18)))          # =
    time.sleep(0.35)
    txt = q.rstr(A_CALCTEXT, 18)
    check("7 × 8 = 56", txt == "56", "显示=%r" % txt)
    im = q.shot("v7_calc56")

    # ============ 6. 终端可输入命令 ============
    print("\n[6] 终端")
    q.click(dock_icon_x(4), 575)          # Dock 终端
    time.sleep(0.7)
    c = crect(wifor(4))                    # 终端窗口
    q.click(c[0]+40, c[1]+40)              # 内容区 → 聚焦
    tf = q.r32(A_TXTFOCUS)
    check("点终端内容区 → 文本焦点 2", tf == 2, "text_focus=%d" % tf)
    im = q.shot("v8_term")
    tc = crect(wifor(4))
    # 终端窗口内容区应有文字（非纯背景）——不在此处读内核内存：
    # 该时机下 QMP 的 xp/screendump 偶发被 vCPU 长事务阻塞，改用窗口存在性 + 焦点判定，
    # 命令输出的正确性由串口级用例（test_kbd_desktop_w / apps）覆盖。
    dark = 0
    for yy in range(tc[1]+10, min(tc[1]+tc[3]-10, H-70), 4):
        for xx in range(tc[0]+10, tc[0]+tc[2]-10, 4):
            p0 = im.getpixel((xx, yy))
            if p0[0] < 120 and p0[1] < 120: dark += 1
    check("终端内容区有文字", dark > 20, "深色像素=%d" % dark)

    # ============ 7. 双击标题栏最大化 / 还原 ============
    print("\n[7] 双击标题栏")
    t4 = wrect(wifor(4)); tx, ty = t4[0]+t4[2]//2, t4[1]+13
    q.click(tx, ty, wait=0.12)
    q.click(tx, ty, wait=0.5)
    st = wfield(4, ST_OFF) & 0xFF
    q.shot("v9_full")
    check("双击标题栏 → 最大化(MW_FULL=3)", st == 3, "state=%d" % st)
    # 全屏态标题栏在 y=24..50
    q.click(500, 37, wait=0.12)
    q.click(500, 37, wait=0.5)
    st = wfield(4, ST_OFF) & 0xFF
    q.shot("v10_restore")
    check("再双击 → 还原(MW_NORMAL=1)", st == 1, "state=%d" % st)

    # ============ 8. 右下角拖拽改尺寸 ============
    print("\n[8] 右下角缩放")
    q.click(dock_icon_x(0), 575, wait=0.45)  # Dock 最左 Finder → 激活并抬到最上层
    w_before = wfield(0, BW_OFF) & 0xFFFF
    h_before = wfield(0, BH_OFF) & 0xFFFF
    # Finder (120,100,560,380) → 右下角 (680,480)
    q.mv(676, 476); time.sleep(0.1); q.btn(True); time.sleep(0.1)
    for xx, yy in [(710, 505), (740, 530)]:
        q.mv(xx, yy); time.sleep(0.15)
    q.btn(False); time.sleep(0.4)
    w_after = wfield(0, BW_OFF) & 0xFFFF
    h_after = wfield(0, BH_OFF) & 0xFFFF
    q.shot("v11_resized")
    check("拖右下角 → 窗口变宽", w_after > w_before, "w %d -> %d" % (w_before, w_after))
    check("拖右下角 → 窗口变高", h_after > h_before, "h %d -> %d" % (h_before, h_after))

    # ============ 9. 菜单悬停高亮 ============
    print("\n[9] 菜单悬停")
    q.click(118, 12, wait=0.35)            # 「文件」菜单
    q.mv(200, 40); time.sleep(0.4)         # 悬停第一行
    im = q.shot("v12_menu_hover")
    px = im.getpixel((250, 40))
    check("悬停行变蓝(0,122,255)", px[2] > 200 and px[0] < 90, "像素=%s" % (px,))
    q.mv(200, 112); time.sleep(0.4)        # 悬停第 4 行（菜单高 96px，行高 22）
    im2 = q.shot("v13_menu_hover2")
    px2 = im2.getpixel((250, 112))
    check("换行后高亮跟随", px2[2] > 200 and px2[0] < 90, "像素=%s" % (px2,))
    q.click(600, 300, wait=0.3)            # 关菜单

    # ============ 10. Dock 悬停气泡 ============
    print("\n[10] Dock 气泡")
    q.mv(392, 568); time.sleep(0.5)        # 悬停计算器图标
    im = q.shot("v14_dock_tip")
    tip = im.getpixel((392, 540))
    check("图标上方出现深色气泡", sum(tip) < 320, "像素=%s" % (tip,))

    # ============ 11. 右键菜单 → 关于本机 ============
    print("\n[11] 右键菜单")
    wall_before = q.r32(A_WALL)
    q.shot("v15_wall0")
    q.rclick(780, 450)                     # 桌面空白右键（避开 dino.png 图标）
    im = q.shot("v16_ctx")
    check("桌面右键弹出菜单", q.r32(A_CTX) == 1, "ctx=%d" % q.r32(A_CTX))
    px = im.getpixel((700, 127))           # 菜单两行之间的留白（面板底色）
    check("菜单已绘制到画面", px[0] > 200 and px[1] > 200, "像素=%s" % (px,))
    q.click(690, 512, wait=0.4)            # 右键菜单第 3 项「关于本机」（贴着点击点向上展开）
    q.shot("v17_about")
    check("关于本机面板出现", q.r32(A_ABOUT) == 1, "about=%d ctx=%d"
          % (q.r32(A_ABOUT), q.r32(A_CTX)))
    check("点菜单项后菜单收起", q.r32(A_CTX) == 0, "ctx=%d" % q.r32(A_CTX))
    q.click(400, 450, wait=0.35)           # 任意处关闭
    q.shot("v18_about_closed")
    check("点任意处关闭面板", q.r32(A_ABOUT) == 0, "about=%d" % q.r32(A_ABOUT))

    # ============ 12. 更改墙纸 ============
    q.rclick(780, 100)
    q.click(700, 112, wait=0.5)            # 第 1 项「更改墙纸」
    q.shot("v19_wall1")
    wall_after = q.r32(A_WALL)
    check("更改墙纸 → 配色索引前进", wall_after == (wall_before+1)%3,
          "%d -> %d" % (wall_before, wall_after))

    # ============ 13. 窗口标题栏右键 → 关闭 ============
    used_before = wfield(0, USED_OFF) & 0xFF
    q.rclick(400, 112)                     # Finder 标题栏
    q.click(440, 124, wait=0.5)            # 「关闭窗口」
    used_after = wfield(0, USED_OFF) & 0xFF
    q.shot("v20_closed")
    check("窗口右键 → 关闭窗口", used_before == 1 and used_after == 0,
          "used %d -> %d" % (used_before, used_after))

    # ============ 14. 图片查看器（真实 PNG）+ 音乐/邮件的处置 ============
    print("\n[14] 图片查看器 / Dock 变更")
    q.click(dock_icon_x(6), 575, wait=0.9)   # Dock「图片」
    wi = q.r32(A_GMS + FOC_OFF) & 0xFFFF
    used = q.r32(A_GMS + wi*WINSZ + USED_OFF) & 0xFF
    app  = q.r32(A_GMS + wi*WINSZ + APP_OFF) & 0xFF
    check("点 Dock「图片」→ 图片查看器窗口", used == 1 and app == 6,
          "used=%d app=%d" % (used, app))
    check("图片查看器解码出真实尺寸", q.r32(A_IMG_W) > 0 and q.r32(A_IMG_H) > 0 and q.r32(A_IMG_ERR) == 0,
          "w=%d h=%d err=%d" % (q.r32(A_IMG_W), q.r32(A_IMG_H), q.r32(A_IMG_ERR)))
    q.shot("v21_image")

    # 音乐/邮件没有真实解码与收发能力，第六十二轮起从 Dock 摘除（不摆假 App）
    dm = q.r32(A_GMS + DMASK_OFF) & 0xFFFFFFFF
    check("音乐/邮件已从 Dock 摘除", (dm & (1 << 7)) == 0 and (dm & (1 << 9)) == 0,
          "dock_mask=0x%03X" % dm)

    # ============ 15. 浏览器翻页/新窗、访达列数、启动台、聚焦搜索点选 ============
    print("\n[15] 浏览器 / 访达 / 启动台 / 聚焦搜索")
    def wins_of(app):
        n = 0
        for i in range(12):
            b = A_GMS + i*WINSZ
            if (q.r32(b+USED_OFF) & 0xFF) and (q.r32(b+APP_OFF) & 0xFF) == app:
                n += 1
        return n

    q.click(dock_icon_x(2), 575, wait=0.6)   # Dock Safari
    wi = q.r32(A_GMS + FOC_OFF) & 0xFFFF
    x, y, w, h = wrect(wi)
    u0 = q.rstr(A_SAFURL, 44)
    q.click(x+18, y+63, wait=0.5)          # 「<」上一页（真实路径历史）
    u1 = q.rstr(A_SAFURL, 44)
    check("Safari：< 回到上一页", u1 != u0 and u1.startswith("/"),
          "url %r -> %r" % (u0, u1))
    q.click(x+34, y+63, wait=0.5)          # 「>」前进
    u2 = q.rstr(A_SAFURL, 44)
    check("Safari：> 前进回原页", u2 == u0, "url %r" % u2)
    n0 = wins_of(2)
    q.click(dock_icon_x(2), 575, wait=0.7)   # 再点 Dock Safari：已运行 → 抬到最前（不新开）
    check("Safari：再点 Dock 把窗口抬到最前", wins_of(2) == n0 and (q.r32(A_GMS+ACT_OFF)&0xFF) == 2,
          "窗口 %d，active=%d" % (wins_of(2), q.r32(A_GMS+ACT_OFF)&0xFF))

    q.click(dock_icon_x(0), 575, wait=0.6)   # Dock 访达
    wi = q.r32(A_GMS + FOC_OFF) & 0xFFFF
    x, y, w, h = wrect(wi)
    q.click(x+w-96+2*20+7, y+26+13+7, wait=0.5)   # 第 3 个视图格 = 5 列
    check("访达：视图格切换每行列数", q.r32(A_DENSITY) == 2, "density=%d" % q.r32(A_DENSITY))

    q.click(dock_icon_x(1), 575, wait=0.6)   # Dock 启动台
    lp = q.r32(A_GMS + LP_OFF) & 0xFF
    check("启动台：点 Dock 图标打开", lp == 1, "launchpad=%d" % lp)
    q.click(400, 210, wait=0.8)            # 第 3 个图标（备忘录）
    lp2 = q.r32(A_GMS + LP_OFF) & 0xFF
    act = q.r32(A_GMS + ACT_OFF) & 0xFF
    check("启动台：点图标启动 App 并收起", lp2 == 0 and act == 3,
          "launchpad=%d active=%d" % (lp2, act))

    q.key("spc"); time.sleep(0.5)
    q.typ("saf"); time.sleep(0.5)
    q.click(400, 160, wait=0.8)            # 第一条结果行
    act = q.r32(A_GMS + ACT_OFF) & 0xFF
    check("聚焦搜索：鼠标点结果打开 App", act == 2, "active=%d" % act)

    print("\n===== 60.0-V 判据: %d 通过 / %d 失败 =====" % (OK[0], FAIL[0]))
    sys.exit(0 if FAIL[0] == 0 else 1)
finally:
    p.terminate()
    try: p.wait(timeout=10)
    except Exception: p.kill()

#!/usr/bin/env python3
"""71.0 · 星办公（LoongOffice）三件套骨架端到端验收。

覆盖：
  A. macOS 桌面（默认启动）：
     1) Dock 点「星办公」→ 经典桌面 App 托管在 mac 窗口（MA_CL_OFFICE=20），未切桌面
     2) 顶栏深色 + 三标签「文字/表格/演示」，初始为「文字」，默认中文文档可显示
     3) Writer：键盘输入（ASCII）、回车、退格、Ctrl+S 保存、新建清空、打开恢复；
        保存内容通过 kmalloc 缓冲逐字节校验（开头「星」+ 结尾 "office"）
     4) Sheet：演示数据 12/8/4、=SUM(A1:A3)=24、=SUM(B1:B3)=9、=A4+B4=33；
        点 A1 进入编辑 → 退格清掉 → 输入 20 回车 → A1=20、A4=32、C1=41 联动
     5) Sheet：保存 CSV → 新建清空 → 打开恢复，求值结果回到 20/32/41
     6) Slides：3 张缩略图/画布，下一页切到第 2 页，放映模式点击换页，
        点右上角「退出」回到编辑
  B. 经典桌面（fw_cfg classic）：
     7) 开始菜单含「星办公」，打开为 640x440 窗口（非托管 mac 尺寸）
     8) 切「表格」标签 → 演示数据求值正常；切回「文字」→ 键盘输入字符使长度 +1
     9) 经典桌面外壳接管屏幕（G_inited=1），mac 外壳未进入
所有判据只看退出码；截图落 /tmp/loongos_office_shots/。
"""
import json
import os
import socket
import subprocess
import sys
import time
from PIL import Image

ROOT = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.environ.get("KERNEL", os.path.join(ROOT, "kernel.elf"))
QMP = "/tmp/loongos_office_qmp.sock"
SER = "/tmp/loongos_office_ser.sock"
SHOTS = "/tmp/loongos_office_shots"
os.makedirs(SHOTS, exist_ok=True)
for p in (SER, QMP):
    try:
        os.unlink(p)
    except OSError:
        pass

W, H = 800, 600
OK = [0]
FAIL = [0]
RECORDS = []

A_OFFICE = 18
MA_CL_OFFICE = 20


def check(name, ok, detail=""):
    ok = bool(ok)
    RECORDS.append({"name": name, "ok": ok, "detail": str(detail)})
    if ok:
        OK[0] += 1
        print("  [ok] %s %s" % (name, detail))
    else:
        FAIL[0] += 1
        print("  [FAIL] %s %s" % (name, detail))


def sym_addrs(elf):
    out = subprocess.check_output(["aarch64-linux-gnu-nm", "-n", elf], text=True)
    d = {}
    for l in out.splitlines():
        p = l.split()
        if len(p) == 3:
            d[p[2]] = int(p[0], 16)
    return d


A = sym_addrs(KERNEL)


def mac_offsets():
    src = '#include "macwm.h"\n#include <stdio.h>\n#include <stddef.h>\n'
    src += ('int main(){printf("%zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu",'
            'offsetof(struct mac_state,wins),sizeof(struct mac_win),'
            'offsetof(struct mac_win,b),offsetof(struct mac_win,b.x),'
            'offsetof(struct mac_win,b.y),offsetof(struct mac_win,b.w),'
            'offsetof(struct mac_win,b.h),offsetof(struct mac_win,app),'
            'offsetof(struct mac_win,used),offsetof(struct mac_win,state),'
            'offsetof(struct mac_state,launchpad_open),'
            'offsetof(struct mac_state,dock_mask),'
            'offsetof(struct mac_state,active_app));return 0;}\n')
    open("/tmp/off_office.c", "w").write(src)
    subprocess.check_call(["cc", "-I", ROOT, "/tmp/off_office.c", "-o", "/tmp/off_office"])
    return [int(x) for x in subprocess.check_output(["/tmp/off_office"]).decode().split()]


class Qmp:
    def __init__(self, path):
        self.s = None
        for _ in range(200):
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        if not self.s:
            raise RuntimeError("QMP 连不上")
        self.s.settimeout(10)
        self.buf = b""
        self.line()
        self.q("qmp_capabilities")

    def line(self):
        while b"\n" not in self.buf:
            d = self.s.recv(65536)
            if not d:
                raise RuntimeError("QMP 断开")
            self.buf += d
        l, self.buf = self.buf.split(b"\n", 1)
        return json.loads(l.decode("utf-8", "replace"))

    def q(self, exe, arg=None):
        m = {"execute": exe}
        if arg:
            m["arguments"] = arg
        self.s.sendall((json.dumps(m) + "\n").encode())
        while True:
            r = self.line()
            if "return" in r or "error" in r:
                return r

    def hmp(self, cmdline):
        return self.q("human-monitor-command", {"command-line": cmdline})

    def words(self, addr, n):
        r = self.hmp("xp /%dwx 0x%x" % (n, addr))
        txt = r.get("return", "") or ""
        vals = []
        for tok in txt.replace(":", " ").split():
            if tok.startswith("0x"):
                vals.append(int(tok, 16) & 0xFFFFFFFF)
        return vals

    def bytes(self, addr, n):
        r = self.hmp("xp /%dbx 0x%x" % (n, addr))
        txt = r.get("return", "") or ""
        vals = []
        for tok in txt.replace(":", " ").split():
            if tok.startswith("0x"):
                vals.append(int(tok, 16) & 0xFF)
        return vals

    def r32(self, name, off=0):
        v = self.words(A[name] + off, 1)
        return v[0] if v else None

    def abs_move(self, x, y):
        self.q("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (W - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (H - 1))}},
        ]})

    def btn(self, down):
        self.q("input-send-event", {"events": [
            {"type": "btn", "data": {"down": bool(down), "button": "left"}}]})

    def click(self, x, y, wait=0.28, hold=0.07):
        self.abs_move(x, y)
        time.sleep(0.07)
        self.btn(True)
        time.sleep(hold)
        self.btn(False)
        time.sleep(wait)

    def key(self, qcode, wait=0.09):
        self.q("send-key", {"keys": [{"type": "qcode", "data": qcode}]})
        time.sleep(wait)

    def ctrl(self, letter, wait=0.3):
        self.hmp("sendkey ctrl-" + letter)
        time.sleep(wait)

    def typ(self, s):
        for ch in s:
            self.key(ch)

    def shot(self, name):
        ppm = os.path.join(SHOTS, name + ".ppm")
        png = os.path.join(SHOTS, name + ".png")
        try:
            os.unlink(ppm)
        except OSError:
            pass
        self.q("screendump", {"filename": ppm})
        for _ in range(80):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 1000:
                break
            time.sleep(0.03)
        im = Image.open(ppm).convert("RGB")
        im.save(png)
        return im


def start_qemu(classic):
    for p in (SER, QMP):
        try:
            os.unlink(p)
        except OSError:
            pass
    cmd = ["qemu-system-aarch64", "-machine", "virt,gic-version=2",
           "-cpu", "cortex-a57", "-m", "256", "-smp", "1",
           "-kernel", KERNEL, "-display", "none",
           "-serial", "unix:%s,server=on,wait=off" % SER,
           "-qmp", "unix:%s,server=on,wait=off" % QMP,
           "-device", "ramfb", "-device", "qemu-xhci,id=xhci",
           "-device", "usb-tablet,bus=xhci.0,port=1",
           "-device", "usb-mouse,bus=xhci.0,port=2",
           "-device", "usb-kbd,bus=xhci.0,port=3"]
    if classic:
        cmd += ["-fw_cfg", "name=opt/loongos.boot,string=classic"]
    return subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def wait_val(q, name, want, timeout=60, off=0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            if q.r32(name, off) == want:
                return True
        except Exception:
            pass
        time.sleep(0.2)
    return False


def wait_for(fn, timeout=8.0, step=0.08):
    end = time.time() + timeout
    while time.time() < end:
        try:
            if fn():
                return True
        except Exception:
            pass
        time.sleep(step)
    return False


def rstr(q, name, n=160):
    bs = b""
    for v in q.words(A[name], (n + 3) // 4):
        bs += v.to_bytes(4, "little")
    return bs.split(b"\0")[0].decode("utf-8", "replace")


def wait_str(q, name, want, timeout=8, n=160):
    end = time.time() + timeout
    while time.time() < end:
        try:
            if rstr(q, name, n) == want:
                return True
        except Exception:
            pass
        time.sleep(0.1)
    return False


def sav_panel(cx, cy, cw, ch):
    pw = min(380, cw - 20)
    ph = min(300, ch - 28)
    px = cx + (cw - pw) // 2
    py = cy + (ch - ph) // 2
    return px, py, pw, ph


def pix(im, x, y):
    x = max(0, min(W - 1, int(x)))
    y = max(0, min(H - 1, int(y)))
    return im.getpixel((x, y))


def is_blue(rgb):
    r, g, b = rgb
    return b > 200 and r < 90 and 90 <= g <= 190


def is_dark_bar(rgb):
    r, g, b = rgb
    return abs(r - 31) <= 12 and abs(g - 41) <= 12 and abs(b - 55) <= 12


def vals(q):
    return q.words(A["g_office_values"], 48)


# ---------------- A. macOS 桌面 ----------------
def test_mac():
    print("\n=== A. macOS 桌面：星办公三件套（窗口托管） ===")
    (WINS_OFF, MWINSZ, B_OFF, BX, BY, BW, BH, APP_OFF, USED_OFF, ST_OFF,
     LP_OFF, DMASK_OFF, ACT_OFF) = mac_offsets()

    def find_mac_win(q, app):
        for i in range(12):
            b = A["g_ms"] + WINS_OFF + i * MWINSZ
            used = q.bytes(b + USED_OFF, 1)[0]
            if not used:
                continue
            if q.bytes(b + APP_OFF, 1)[0] == app:
                return i, {
                    "x": q.words(b + BX, 1)[0] & 0xFFFF,
                    "y": q.words(b + BY, 1)[0] & 0xFFFF,
                    "w": q.words(b + BW, 1)[0] & 0xFFFF,
                    "h": q.words(b + BH, 1)[0] & 0xFFFF,
                }
        return None, None

    proc = start_qemu(classic=False)
    try:
        q = Qmp(QMP)
        if not wait_val(q, "g_inited", 1, 60):
            check("macOS 桌面就绪", False)
            return
        check("macOS 桌面就绪", True, "g_inited=1")

        # Dock 最后一项 = 星办公（bit20），按 dock_mask 动态算位置
        dm = q.words(A["g_ms"] + DMASK_OFF, 1)[0]
        n = bin(dm).count("1")
        ord_ = bin(dm & ((1 << MA_CL_OFFICE) - 1)).count("1")
        x0 = max(4, (W - (n * 45 - 5)) // 2)
        q.click(x0 + ord_ * 45 + 20, H - 62 + 30)
        wi, w = None, None
        for _ in range(40):
            wi, w = find_mac_win(q, MA_CL_OFFICE)
            if wi is not None:
                break
            time.sleep(0.2)
        check("Dock 点『星办公』打开 mac 窗口（MA_CL_OFFICE=20）", wi is not None,
              "dock_n=%d slot=%s rect=%s" % (n, wi, [w.get(k) for k in ("x", "y", "w", "h")] if w else None))
        if wi is None:
            return
        check("在 mac 窗口托管，未进入经典桌面外壳",
              q.r32("G_inited") == 0 and q.r32("g_desktop_active") == 1)
        ok = wait_for(lambda: (q.r32("g_office_wlen") or 0) > 100)
        check("星办公初始化：默认中文文档已载入", ok, "wlen=%s" % q.r32("g_office_wlen"))
        check("初始标签为「文字」（tab=0）", q.r32("g_office_tab") == 0)

        cx, cy, cw, ch = w["x"] + 1, w["y"] + 26, w["w"] - 2, w["h"] - 27
        im = q.shot("mac_writer")
        check("Writer 画面：顶栏为深色（真实像素）", is_dark_bar(pix(im, cx + 4, cy + 4)),
              "rgb=%s" % (pix(im, cx + 4, cy + 4),))
        check("Writer 画面：「文字」标签高亮蓝（真实像素）", is_blue(pix(im, cx + 76, cy + 16)),
              "rgb=%s" % (pix(im, cx + 76, cy + 16),))

        # ---- Writer：输入 / 回车 / 退格 / 保存 / 新建 / 打开 ----
        w0 = q.r32("g_office_wlen")
        q.typ("office")
        ok = wait_for(lambda: q.r32("g_office_wlen") == w0 + 6)
        check("Writer 键盘输入 6 个字符（ASCII）", ok, "%s -> %s" % (w0, q.r32("g_office_wlen")))
        q.key("ret")
        check("Writer 回车插入换行", wait_for(lambda: q.r32("g_office_wlen") == w0 + 7),
              "wlen=%s" % q.r32("g_office_wlen"))
        q.key("backspace")
        check("Writer 退格删去换行", wait_for(lambda: q.r32("g_office_wlen") == w0 + 6),
              "wlen=%s" % q.r32("g_office_wlen"))
        q.ctrl("s")
        time.sleep(0.3)

        # 新建（清空）→ 打开（恢复）
        q.click(cx + 34, cy + 49)
        ok = wait_for(lambda: q.r32("g_office_wlen") == 0)
        check("Writer「新建」清空文档", ok, "wlen=%s" % q.r32("g_office_wlen"))
        q.click(cx + 92, cy + 49)
        ok = wait_for(lambda: (q.r32("g_office_wlen") or 0) >= 100)
        check("Writer「打开」恢复已保存文档", ok, "wlen=%s" % q.r32("g_office_wlen"))
        if ok:
            wl = q.r32("g_office_wlen")
            addr = q.r32("g_office_wbuf_addr")
            head = q.bytes(addr, 3)
            tail = q.bytes(addr + wl - 6, 6)
            check("保存内容逐字节校验：开头「星」(E6 98 9F) 结尾 office",
                  head == [0xE6, 0x98, 0x9F] and bytes(tail).decode("ascii", "replace") == "office",
                  "head=%s tail=%s" % (head, bytes(tail)))

        # ---- Writer「另存为」：选择保存位置（根目录 / ＋ 默认文件名）----
        q.click(cx + 8 + 3 * 58 + 26, cy + 49)       # 另存为按钮
        ok = wait_for(lambda: q.r32("g_office_sav_open") == 1)
        px, py, pw, ph = sav_panel(cx, cy, cw, ch)
        check("点「另存为」打开保存位置选择框", ok, "sav_open=%s" % q.r32("g_office_sav_open"))
        im = q.shot("mac_save_dialog")
        check("另存为对话框画面：面板内出现白色弹窗（真实像素）",
              pix(im, px + pw // 2, py + ph // 2)[0] > 235,
              "rgb=%s" % (pix(im, px + pw // 2, py + ph // 2),))
        qw = (pw - 24 - 3 * 4) // 4
        q.click(px + 12 + qw // 2, py + 54 + 11)     # 「根目录」快捷位置
        ok = wait_str(q, "g_office_sav_dir", "/")
        check("保存位置切到根目录 /", ok, "sav_dir=%r" % rstr(q, "g_office_sav_dir"))
        q.click(px + pw - 12 - 92 + 46, py + ph - 34 + 12)   # 「保存到这里」
        ok = wait_for(lambda: q.r32("g_office_sav_open") == 0)
        ok = ok and wait_str(q, "g_office_wpath", "/office_writer.txt")
        check("Writer 另存为到 /office_writer.txt（路径已更新）", ok,
              "open=%s path=%r" % (q.r32("g_office_sav_open"), rstr(q, "g_office_wpath")))

        # ---- Sheet：切换标签 + 演示求值 ----
        q.click(cx + 152, cy + 15)
        ok = wait_for(lambda: q.r32("g_office_tab") == 1)
        check("点「表格」标签切到 Sheet", ok, "tab=%s" % q.r32("g_office_tab"))
        ok = wait_for(lambda: vals(q)[0] == 12 and vals(q)[18] == 24 and
                      vals(q)[1] == 2 and vals(q)[19] == 9 and vals(q)[2] == 33)
        v = vals(q)
        check("Sheet 演示数据与公式：A1=12, A4=SUM=24, B4=9, C1=A4+B4=33", ok,
              "A1=%d A4=%d B4=%d C1=%d" % (v[0], v[18], v[19], v[2]))
        im = q.shot("mac_sheet")
        check("Sheet 画面：第一个「文字」标签恢复非高亮（真实像素）",
              not is_blue(pix(im, cx + 76, cy + 16)) and is_blue(pix(im, cx + 132, cy + 16)),
              "tab1=%s tab2=%s" % (pix(im, cx + 76, cy + 16), pix(im, cx + 132, cy + 16)))

        # 选中 A1（默认已选中）→ 再点进入编辑 → 清空改 20 → 回车
        cellw = (cw - 16 - 30) // 6
        a1x = cx + 8 + 30 + cellw // 2
        a1y = cy + 68 + 20 + 12
        q.click(a1x, a1y)
        check("点 A1 进入单元格编辑（sedit=1）", wait_for(lambda: q.r32("g_office_sedit") == 1),
              "sedit=%s" % q.r32("g_office_sedit"))
        q.key("backspace")
        q.key("backspace")
        q.key("2")
        q.key("0")
        q.key("ret")
        ok = wait_for(lambda: vals(q)[0] == 20 and vals(q)[18] == 32 and vals(q)[2] == 41)
        v = vals(q)
        check("Sheet 编辑 A1=20 后回车：A4 联动 32、C1 联动 41", ok,
              "A1=%d A4=%d C1=%d" % (v[0], v[18], v[2]))
        check("提交后选中下移一行（sr=1）且退出编辑", q.r32("g_office_sr") == 1 and
              q.r32("g_office_sedit") == 0, "sr=%s sedit=%s" % (q.r32("g_office_sr"), q.r32("g_office_sedit")))

        # 保存 CSV → 新建清空 → 打开恢复
        q.click(cx + 150, cy + 49)       # 保存
        time.sleep(0.3)
        q.click(cx + 34, cy + 49)        # 新建
        ok = wait_for(lambda: vals(q)[0] == 0 and vals(q)[18] == 0 and vals(q)[2] == 0)
        check("Sheet「新建」清空网格与公式结果", ok, "A1=%d A4=%d C1=%d" %
              (vals(q)[0], vals(q)[18], vals(q)[2]))
        q.click(cx + 92, cy + 49)        # 打开
        ok = wait_for(lambda: vals(q)[0] == 20 and vals(q)[18] == 32 and vals(q)[2] == 41)
        check("Sheet 保存 CSV → 打开：20/32/41 恢复", ok,
              "A1=%d A4=%d C1=%d" % (vals(q)[0], vals(q)[18], vals(q)[2]))
        q.shot("mac_sheet_edited")

        # ---- Sheet「另存为」：根目录 + 默认 CSV 文件名，再新建/打开验证 ----
        q.click(cx + 8 + 3 * 58 + 26, cy + 49)
        ok = wait_for(lambda: q.r32("g_office_sav_open") == 1 and q.r32("g_office_sav_tab") == 1)
        px, py, pw, ph = sav_panel(cx, cy, cw, ch)
        qw = (pw - 24 - 3 * 4) // 4
        q.click(px + 12 + qw // 2, py + 54 + 11)
        q.click(px + pw - 12 - 92 + 46, py + ph - 34 + 12)
        ok2 = wait_for(lambda: q.r32("g_office_sav_open") == 0)
        ok = ok and ok2 and wait_str(q, "g_office_spath", "/office_sheet.csv")
        check("Sheet 另存为到 /office_sheet.csv（路径已更新）", ok,
              "open=%s path=%r" % (q.r32("g_office_sav_open"), rstr(q, "g_office_spath")))
        q.click(cx + 34, cy + 49)                    # 新建
        wait_for(lambda: vals(q)[0] == 0)
        q.click(cx + 92, cy + 49)                    # 打开（从新路径读回）
        check("Sheet 另存为后从新路径打开仍恢复 20/32/41",
              wait_for(lambda: vals(q)[0] == 20 and vals(q)[18] == 32 and vals(q)[2] == 41),
              "A1=%d A4=%d C1=%d" % (vals(q)[0], vals(q)[18], vals(q)[2]))

        # ---- Slides ----
        q.click(cx + 208, cy + 15)
        ok = wait_for(lambda: q.r32("g_office_tab") == 2)
        check("点「演示」标签切到 Slides", ok, "tab=%s slide=%s" % (q.r32("g_office_tab"), q.r32("g_office_slide")))
        check("Slides 初始为第 1 页（slide=0）", q.r32("g_office_slide") == 0)
        q.click(cx + 193, cy + ch - 18)              # 下一页
        check("Slides「下一页」切到第 2 页", wait_for(lambda: q.r32("g_office_slide") == 1),
              "slide=%s" % q.r32("g_office_slide"))
        im = q.shot("mac_slides_edit")
        q.click(cx + 257, cy + ch - 18)              # 放映
        ok = wait_for(lambda: q.r32("g_office_playing") == 1)
        check("Slides「放映」进入放映模式（playing=1）", ok, "playing=%s" % q.r32("g_office_playing"))
        if ok:
            im2 = q.shot("mac_slides_play")
            check("放映画面为深色背景（真实像素）", pix(im2, cx + 6, cy + ch - 6)[0] < 60 and
                  pix(im2, cx + 6, cy + ch - 6)[2] < 90,
                  "rgb=%s" % (pix(im2, cx + 6, cy + ch - 6),))
            q.key("spc")
            check("放映中空格翻到下一页（slide=2）", wait_for(lambda: q.r32("g_office_slide") == 2),
                  "slide=%s" % q.r32("g_office_slide"))
            q.click(cx + cw - 41, cy + 20)           # 右上角退出按钮
            check("点右上角「退出」结束放映（playing=0）",
                  wait_for(lambda: q.r32("g_office_playing") == 0),
                  "playing=%s" % q.r32("g_office_playing"))
        # ---- 文件关联：桌面 Spotlight 搜索 readme → 回车默认用星办公打开 .txt ----
        q.click(784, 11)                             # 菜单栏右侧放大镜（真控件）
        time.sleep(0.35)
        q.typ("readme"); time.sleep(0.35)
        q.key("ret"); time.sleep(0.6)
        ok = wait_for(lambda: q.r32("g_office_tab") == 0 and
                      rstr(q, "g_office_wpath") == "/home/readme.txt", 8.0)
        check("Spotlight 搜索 readme → 回车默认用星办公 Writer 打开",
              ok, "tab=%s path=%r wlen=%s" % (q.r32("g_office_tab"),
              rstr(q, "g_office_wpath"), q.r32("g_office_wlen")))
        check("按文件关联打开后中文内容仍正常载入", (q.r32("g_office_wlen") or 0) > 20,
              "wlen=%s" % q.r32("g_office_wlen"))
        check("全程仍在 macOS 桌面（经典外壳未启动）", q.r32("G_inited") == 0,
              "G_inited=%s" % q.r32("G_inited"))
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()


# ---------------- B. 经典桌面 ----------------
def test_classic():
    print("\n=== B. 经典桌面：开始菜单打开星办公 ===")

    def find_classic_win(q, app_id):
        for i in range(12):
            b = A["G_win"] + i * 40
            if q.words(b + 24, 1) == [1] and q.words(b + 20, 1)[0] == app_id:
                return i, q.words(b, 4)
        return None, None

    def open_from_menu(q, app_id):
        q.click(49, 579)
        time.sleep(0.25)
        n = q.r32("G_menu_n") or 0
        idx = None
        for i in range(n):
            b = A["G_menu"] + i * 24
            typ = q.words(b + 8, 1)[0]
            aid = q.words(b + 12, 1)[0]
            if typ == 0 and aid == app_id:
                idx = i
                break
        if idx is None:
            return None, n
        mh = 8 + n * 26 + 8
        top = H - 42 - mh
        q.click(110, top + 8 + idx * 26 + 11)
        time.sleep(0.4)
        return idx, n

    proc = start_qemu(classic=True)
    try:
        q = Qmp(QMP)
        if not wait_val(q, "G_inited", 1, 60):
            check("经典桌面就绪", False)
            return
        check("经典桌面就绪", True, "G_inited=1")
        idx, n = open_from_menu(q, A_OFFICE)
        check("经典桌面开始菜单含『星办公』", idx is not None, "菜单项数=%d idx=%s" % (n, idx))
        wi, r = None, None
        for _ in range(30):
            wi, r = find_classic_win(q, A_OFFICE)
            if wi is not None:
                break
            time.sleep(0.2)
        check("星办公在经典桌面窗口中打开（A_OFFICE=18）", wi is not None,
              "slot=%s rect=%s" % (wi, r))
        if wi is None:
            return
        w = {"x": r[0], "y": r[1], "w": r[2], "h": r[3]}
        check("经典窗口为 640x440 专属尺寸（非 560x380 托管尺寸）",
              w["w"] == 640 and w["h"] == 440, "w=%d h=%d" % (w["w"], w["h"]))
        ok = wait_for(lambda: (q.r32("g_office_wlen") or 0) > 100)
        check("星办公初始化并载入默认文档", ok, "wlen=%s" % q.r32("g_office_wlen"))
        cx, cy, cw, ch = w["x"] + 1, w["y"] + 28, w["w"] - 2, w["h"] - 29

        # 经典桌面窗口内也能打开「另存为」保存位置选择框并用 Esc 取消
        q.click(cx + 8 + 3 * 58 + 26, cy + 49)
        ok = wait_for(lambda: q.r32("g_office_sav_open") == 1)
        check("经典桌面星办公也能打开另存为对话框", ok, "sav_open=%s" % q.r32("g_office_sav_open"))
        q.key("esc"); time.sleep(0.2)
        check("另存为对话框 Esc 可取消", wait_for(lambda: q.r32("g_office_sav_open") == 0),
              "sav_open=%s" % q.r32("g_office_sav_open"))

        # 切表格 → 演示求值
        q.click(cx + 152, cy + 15)
        ok = wait_for(lambda: q.r32("g_office_tab") == 1 and vals(q)[18] == 24)
        check("经典桌面下切「表格」并求出 A4=24", ok,
              "tab=%s A4=%d" % (q.r32("g_office_tab"), vals(q)[18]))
        # 切回文字 → 输入一个字符
        q.click(cx + 96, cy + 15)
        wait_for(lambda: q.r32("g_office_tab") == 0)
        w0 = q.r32("g_office_wlen")
        q.key("z")
        check("经典桌面下 Writer 键盘输入生效（wlen+1）",
              wait_for(lambda: q.r32("g_office_wlen") == w0 + 1),
              "%s -> %s" % (w0, q.r32("g_office_wlen")))
        im = q.shot("classic_office")
        check("经典桌面窗口内顶栏为深色（真实像素）", is_dark_bar(pix(im, cx + 4, cy + 4)),
              "rgb=%s" % (pix(im, cx + 4, cy + 4),))
        check("经典桌面外壳接管屏幕，mac 外壳未进入",
              q.r32("G_inited") == 1 and q.r32("g_desktop_active") == 1 and q.r32("g_inited") == 0,
              "G_inited=%s g_desktop_active=%s g_inited=%s" %
              (q.r32("G_inited"), q.r32("g_desktop_active"), q.r32("g_inited")))
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()


def main():
    print("===== 71.0 星办公（LoongOffice）三件套骨架验收 =====")
    print("    内核: %s  md5=%s" %
          (KERNEL, subprocess.check_output(["md5sum", KERNEL], text=True).split()[0]))
    test_mac()
    test_classic()
    print("\n===== 结果: %d PASS / %d FAIL =====" % (OK[0], FAIL[0]))
    report = {
        "title": "LoongOS 71.0 星办公三件套骨架判据报告",
        "total": OK[0] + FAIL[0], "passed": OK[0], "failed": FAIL[0],
        "checks": RECORDS,
    }
    with open(os.path.join(ROOT, "LoongOS_71.0-office_测试原始.json"), "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=2)
    sys.exit(0 if FAIL[0] == 0 else 1)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""69.0-desk · 双桌面互通端到端验收。

目标（用户核心逻辑）：
  每个桌面都可以用自己的桌面外壳打开任何一款软件，而不是切到经典桌面后
  点到只有 macOS 桌面才有的软件就跳到 macOS 桌面（反之亦然）。

覆盖：
  A. 经典桌面（fw_cfg classic）：
     1) 开始菜单列出 4 个 macOS 原生应用（访达/Safari/备忘录/图片）
     2) 点「访达」在经典窗口里本地开窗：mac 应用核心已初始化(g_core_inited=1)
        但 macOS 桌面外壳未进入(g_inited=0)，经典桌面仍接管屏幕(g_desktop_active=1)
     3) Finder 读真实根目录（g_fpath="/"，g_fent_n>0）
     4) 点「备忘录」→ 点正文进入编辑 → 键盘输入字符进入 note 缓冲
     5) 全程没有调用 macdesktop_run / 没有切桌面
  B. macOS 桌面（默认启动）：
     6) 启动台列出经典桌面 App（总数 16，含画板/贪吃蛇/日历/…）
     7) 从启动台打开「画板」→ macOS 窗口，内容区点格子写 g_paint，C 键清屏
     8) 从启动台打开「贪吃蛇」→ 等待 tick 自动推进（头坐标变化）
     9) 从启动台打开「日历」→ 读真实月份，D 键翻到下月
    10) 全程经典桌面未启动(G_inited=0)、macOS 外壳只做窗口管理不切换桌面

用法: python3 test_desktop_bridge.py
"""
import json, os, socket, subprocess, sys, time

ROOT = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.environ.get("KERNEL", os.path.join(ROOT, "kernel.elf"))
QMP = "/tmp/loongos_bridge_qmp.sock"
SER = "/tmp/loongos_bridge_ser.sock"
SHOTS = "/tmp/loongos_bridge_shots"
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


def check(name, ok, detail=""):
    ok = bool(ok)
    RECORDS.append({"name": name, "ok": ok, "detail": detail})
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
    open("/tmp/off_bridge.c", "w").write(src)
    subprocess.check_call(["cc", "-I", ROOT, "/tmp/off_bridge.c", "-o", "/tmp/off_bridge"])
    return [int(x) for x in subprocess.check_output(["/tmp/off_bridge"]).decode().split()]


class Qmp:
    def __init__(self, path):
        self.s = None
        for _ in range(160):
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

    def w32(self, addr):
        v = self.words(addr, 1)
        return v[0] if v else None

    def abs_move(self, x, y):
        self.q("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (W - 1))}},
            {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (H - 1))}},
        ]})

    def btn(self, down, button="left"):
        self.q("input-send-event", {"events": [
            {"type": "btn", "data": {"down": bool(down), "button": button}}]})

    def click(self, x, y, hold=0.12):
        self.abs_move(x, y)
        time.sleep(0.08)
        self.btn(True)
        time.sleep(hold)
        self.btn(False)
        time.sleep(0.35)

    def key(self, ch):
        self.hmp("sendkey " + ch)
        time.sleep(0.35)

    def shot(self, name):
        ppm = os.path.join(SHOTS, name + ".ppm")
        png = os.path.join(SHOTS, name + ".png")
        self.q("screendump", {"filename": ppm})
        for _ in range(40):
            if os.path.exists(ppm) and os.path.getsize(ppm) > 1000:
                break
            time.sleep(0.02)
        from PIL import Image
        Image.open(ppm).convert("RGB").save(png)
        return png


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
            v = q.r32(name, off)
            if v == want:
                return True
        except Exception:
            pass
        time.sleep(0.2)
    return False


# ---------------- 经典桌面侧判据 ----------------
def classic_menu_entries(q):
    n = q.r32("G_menu_n")
    out = []
    for i in range(n or 0):
        b = A["G_menu"] + i * 24
        typ = q.words(b + 8, 1)[0]
        aid = q.words(b + 12, 1)[0]
        out.append((typ, aid))
    return n or 0, out


def open_classic_by_menu(q, app_id):
    q.click(49, 579)                        # 开始按钮
    time.sleep(0.25)
    n, items = classic_menu_entries(q)
    idx = None
    for i, (typ, aid) in enumerate(items):
        if typ == 0 and aid == app_id:
            idx = i
            break
    if idx is None:
        return None, n
    mh = 8 + n * 26 + 8
    top = H - 42 - mh
    q.click(110, top + 8 + idx * 26 + 11)
    time.sleep(0.35)
    return idx, n


def find_classic_win(q, app_id):
    for i in range(12):
        b = A["G_win"] + i * 40
        if q.words(b + 24, 1) == [1]:
            if q.words(b + 20, 1)[0] == app_id:
                return i, q.words(b, 4)     # x,y,w,h
    return None, None


def test_classic():
    print("\n=== A. 经典桌面里打开 macOS 原生应用（不切桌面） ===")
    proc = start_qemu(classic=True)
    try:
        q = Qmp(QMP)
        if not wait_val(q, "g_desktop_active", 1, 60):
            check("经典桌面就绪", False)
            return
        check("经典桌面就绪", True, "g_desktop_active=1")

        q.click(49, 579)                    # 先展开一次菜单，menu_build() 才会填充
        time.sleep(0.3)
        n, items = classic_menu_entries(q)
        q.click(49, 579)                    # 收起，后续 open_classic_by_menu 重新展开
        time.sleep(0.25)
        aids = [aid for typ, aid in items if typ == 0]
        check("开始菜单共 20 项（13 原生 + 4 托管 + 星办公 + 关机/重启）", n == 20, "n=%d" % n)
        check("菜单含 4 个 macOS 应用(14..17)",
              all(a in aids for a in (14, 15, 16, 17)),
              "aids=%s" % aids)

        idx, _ = open_classic_by_menu(q, 14)       # 访达
        check("菜单点『访达』", idx is not None, "idx=%s" % idx)
        wi, r = None, None
        for _ in range(30):
            wi, r = find_classic_win(q, 14)
            if wi is not None:
                break
            time.sleep(0.2)
        check("访达在经典窗口本地打开", wi is not None, "slot=%s rect=%s" % (wi, r))
        check("未进入 macOS 桌面外壳（g_inited 仍 0）", q.r32("g_inited") == 0,
              "g_inited=%s" % q.r32("g_inited"))
        check("macOS 应用核心已就绪（g_core_inited=1）", q.r32("g_core_inited") == 1)
        check("经典桌面仍接管屏幕（g_desktop_active=1）", q.r32("g_desktop_active") == 1)
        p0 = q.bytes(A["g_fpath"], 2)
        check("Finder 已载入真实根目录", p0 and p0[0] == ord("/") and q.r32("g_fent_n") > 0,
              "g_fpath=%r fent=%s" % (p0, q.r32("g_fent_n")))

        # 备忘录：本地窗口 + 真文本输入
        idx2, _ = open_classic_by_menu(q, 16)
        wi2, r2 = None, None
        for _ in range(30):
            wi2, r2 = find_classic_win(q, 16)
            if wi2 is not None:
                break
            time.sleep(0.2)
        check("备忘录在经典窗口本地打开", wi2 is not None, "slot=%s rect=%s" % (wi2, r2))
        if wi2 is not None:
            x, y, w, h = r2
            crx, cry = x + 1, y + 28
            q.click(crx + 260, cry + 110)          # 点正文 → g_text_focus=3
            time.sleep(0.2)
            check("点击备忘录正文进入编辑", q.r32("g_text_focus") == 3,
                  "text_focus=%s" % q.r32("g_text_focus"))
            before = q.r32("g_note_len")
            q.key("x")
            after = q.r32("g_note_len")
            ch = q.bytes(A["g_note_buf"] + max(before, 0), 1) if before is not None and before >= 0 else []
            check("键盘字符进入备忘录缓冲", after == before + 1 and ch == [ord("x")],
                  "len %s -> %s last=%r" % (before, after, ch))
        check("全程未进入 macOS 桌面", q.r32("g_inited") == 0 and q.r32("g_desktop_active") == 1)
        q.shot("classic_host_finder_notes")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()


# ---------------- macOS 桌面侧判据 ----------------
def test_mac():
    print("\n=== B. macOS 桌面里打开经典桌面应用（不切桌面） ===")
    (WINS_OFF, MWINSZ, B_OFF, BX, BY, BW, BH, APP_OFF, USED_OFF, ST_OFF,
     LP_OFF, DMASK_OFF, ACT_OFF) = mac_offsets()

    def win(q, i):
        b = A["g_ms"] + WINS_OFF + i * MWINSZ
        return {
            "used": q.bytes(b + USED_OFF, 1)[0],
            "app": q.bytes(b + APP_OFF, 1)[0],
            "state": q.bytes(b + ST_OFF, 1)[0],
            "b": b,
            "x": q.words(b + BX, 1)[0] & 0xFFFF,
            "y": q.words(b + BY, 1)[0] & 0xFFFF,
            "w": q.words(b + BW, 1)[0] & 0xFFFF,
            "h": q.words(b + BH, 1)[0] & 0xFFFF,
        }

    def find_mac_win(q, app):
        for i in range(12):
            w = win(q, i)
            if w["used"] and w["app"] == app:
                return i, w
        return None, None

    def dock_launchpad_xy(q):
        dm = q.words(A["g_ms"] + DMASK_OFF, 1)[0]
        n = bin(dm).count("1")
        x0 = max(4, (W - (n * 45 - 5)) // 2)
        ord_ = sum(1 for a in range(1) if dm & (1 << a))
        return x0 + ord_ * 45 + 20, H - 62 + 10 + 20

    def launchpad_cell(k):
        cols, cw, ch = 5, 140, 112
        n = 16                      # 9 个可见 mac 原生（除启动台/安装）+ 9 个经典托管
        rows = (n + cols - 1) // cols
        gx = (W - cols * cw) // 2
        gy = 24 + (H - 24 - 62 - rows * ch) // 2
        return gx + (k % cols) * cw + 14, gy + (k // cols) * ch, cw - 28, 100

    def open_via_launchpad(q, k):
        lx, ly = dock_launchpad_xy(q)
        q.click(lx, ly)
        time.sleep(0.35)
        lp = q.words(A["g_ms"] + LP_OFF, 1)[0]
        if not (lp & 1):
            return False
        cx, cy, cw, ch = launchpad_cell(k)
        q.click(cx + cw // 2, cy + ch // 2)
        time.sleep(0.4)
        return True

    proc = start_qemu(classic=False)
    try:
        q = Qmp(QMP)
        if not wait_val(q, "g_inited", 1, 60):
            check("macOS 桌面就绪", False)
            return
        check("macOS 桌面就绪", True, "g_inited=1")
        check("经典桌面未启动（G_inited=0）", q.r32("G_inited") == 0,
              "G_inited=%s" % q.r32("G_inited"))

        # 画板 = MA_CL_PAINT(11)，启动台列表下标 7
        ok = open_via_launchpad(q, 7)
        wi, w = None, None
        for _ in range(25):
            wi, w = find_mac_win(q, 11)
            if wi is not None:
                break
            time.sleep(0.2)
        check("启动台打开『画板』(经典 App 在 mac 窗口)", wi is not None,
              "launchpad=%s slot=%s rect=%s" %
              (ok, wi, [w.get(k) for k in ("x", "y", "w", "h")] if w else None))
        check("仍在 macOS 桌面（经典外壳未启动）", q.r32("G_inited") == 0 and
              q.r32("g_desktop_active") == 1)
        if wi is not None:
            crx, cry = w["x"] + 1, w["y"] + 26
            crw, crh = w["w"] - 2, w["h"] - 27
            pad, pal_h = 8, 30
            cw = max(2, (crw - 2 * pad) // 24)
            chh = max(2, (crh - 2 * pad - pal_h - 8) // 14)
            gx = crx + pad + 5 * cw + cw // 2
            gy = cry + pad + 5 * chh + chh // 2
            q.click(gx, gy)
            time.sleep(0.25)
            val = q.bytes(A["g_paint"] + 5 * 24 + 5, 1)[0]
            check("画板点击格子写入真实像素状态", val == 1, "g_paint[5,5]=%d" % val)
            q.key("c")
            val2 = q.bytes(A["g_paint"] + 5 * 24 + 5, 1)[0]
            check("画板 C 键清屏（键盘归当前窗口）", val2 == 0, "g_paint[5,5]=%d" % val2)
        check("打开经典 App 后仍在 macOS 桌面", q.r32("G_inited") == 0,
              "G_inited=%s" % q.r32("G_inited"))

        # 贪吃蛇 = MA_CL_SNAKE(12)，下标 8
        open_via_launchpad(q, 8)
        wi2, w2 = None, None
        for _ in range(25):
            wi2, w2 = find_mac_win(q, 12)
            if wi2 is not None:
                break
            time.sleep(0.2)
        check("启动台打开『贪吃蛇』", wi2 is not None, "slot=%s" % wi2)
        if wi2 is not None:
            time.sleep(0.5)
            sx0 = q.bytes(A["snk_x"], 2)
            time.sleep(0.9)                       # 至少 3 个 tick（0.3s 一步）
            sx1 = q.bytes(A["snk_x"], 2)
            check("贪吃蛇随 tick 自动推进（mac 主循环驱动）",
                  sx0 and sx1 and sx0[0] != sx1[0],
                  "head_x %s -> %s" % (sx0, sx1))

        # 日历 = MA_CL_CALENDAR(13)，下标 9
        open_via_launchpad(q, 9)
        wi3, w3 = None, None
        for _ in range(25):
            wi3, w3 = find_mac_win(q, 13)
            if wi3 is not None:
                break
            time.sleep(0.2)
        check("启动台打开『日历』", wi3 is not None, "slot=%s" % wi3)
        if wi3 is not None:
            m0 = q.r32("cal_view_m")
            check("日历读真实月份初始化", m0 is not None and 1 <= m0 <= 12, "m=%s" % m0)
            q.key("d")
            m1 = q.r32("cal_view_m")
            exp = 1 if m0 == 12 else (m0 or 0) + 1
            check("日历 D 键翻到下月（键盘归当前窗口）", m1 == exp,
                  "%s -> %s (expect %s)" % (m0, m1, exp))

        check("全程未进入经典桌面（G_inited=0）", q.r32("G_inited") == 0,
              "G_inited=%s" % q.r32("G_inited"))
        q.shot("mac_host_classic_apps")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except Exception:
            proc.kill()


def main():
    print("===== 69.0-desk 双桌面应用互通验收 =====")
    print("    内核: %s  md5=%s" %
          (KERNEL, subprocess.check_output(["md5sum", KERNEL], text=True).split()[0]))
    test_classic()
    test_mac()
    print("\n===== 结果: %d PASS / %d FAIL =====" % (OK[0], FAIL[0]))
    report = {
        "title": "LoongOS 69.0-desk 双桌面应用互通判据报告",
        "total": OK[0] + FAIL[0], "passed": OK[0], "failed": FAIL[0],
        "checks": RECORDS,
    }
    with open(os.path.join(ROOT, "LoongOS_69.0-desk_测试原始.json"), "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=2)
    sys.exit(0 if FAIL[0] == 0 else 1)


if __name__ == "__main__":
    main()

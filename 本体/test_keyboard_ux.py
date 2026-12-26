#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""LoongOS 键盘输入重写验收（QEMU 双桌面）：语义按键事件层 + 各输入框真行编辑。

背景（用户反馈「键盘太难用了」）：
  旧实现把 USB HID 键码 / virtio 键码直接转成字节塞进 FIFO，方向键等
  变成 ESC [ D 一串字节，各输入框只会在末尾追加字符；于是终端/备忘录/
  Safari 地址栏/聚焦搜索里按方向键会出现 "[D" 乱码、无法移动插入点、
  Delete/Home/End/Ctrl+A/E/U/K/W 全部无效。

本轮重写：rust/keyboard.rs 统一两套驱动键码与修饰/CapsLock/NumLock/
小键盘/自动重复/热键，kernel.c 的 kbd_ev_next 解析 ESC/CSI/SS3 为语义
按键事件（KEV_*），各输入框升级为带插入点的行编辑。

本脚本用 QMP 鼠标点击 + HMP sendkey 注入真实按键，再用 xp 直接读内核
静态变量（G_line/G_llen/G_cur、g_note_buf、g_safari_url、g_spot、
ed_buf、g_office_wlen 等）逐项断言。

阶段 A（macOS 桌面）：
  A1 聚焦搜索：插入点编辑（方向/Home/End/Delete/Backspace/Ctrl+A/K/U）+ 回车启动备忘录
  A2 备忘录：多行插入点编辑（方向/Home/End/Delete/Up/Down/Ctrl+A/K/U/W）+ 无转义泄漏
  A3 Safari 地址栏：全选替换、方向/Home/End/Delete、Ctrl+A/B/E/F/K/U/W、Esc 取消恢复
  A4 托管终端（gfxterm）：行编辑 + CapsLock + 长按自动重复 + 回车执行 whoami
阶段 B（经典桌面 fw_cfg classic）：
  B1 终端：行编辑 + whoami 输出 root
  B2 文本编辑器（开始菜单 A_EDIT）：行编辑 + 上下行 + Ctrl+A/K/U
  B3 星办公（开始菜单 A_OFFICE）：方向/Home/End/Delete 被吞掉，不插转义字节
  B4 Ctrl+Shift+F1 退出桌面回串口终端
"""
import json, os, socket, subprocess, sys, time, signal

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_guard import preflight, release
if not preflight(need_mb=400, label=os.path.basename(__file__)):
    sys.exit(2)

BASE = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.path.join(BASE, "kernel.elf")
W, H = 800, 600

MA_SAFARI, MA_NOTES, MA_TERMINAL = 2, 3, 4
A_TERM, A_EDIT, A_OFFICE = 0, 9, 18

# ---------------------------------------------------------------------------
# 符号表（aarch64-linux-gnu-nm）
# ---------------------------------------------------------------------------
def load_syms():
    out = subprocess.check_output(["aarch64-linux-gnu-nm", "-n", KERNEL], text=True)
    d = {}
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3:
            d.setdefault(p[2], []).append(int(p[0], 16))
    return d


SYMS = load_syms()


def sym(name):
    if name not in SYMS:
        raise SystemExit("符号缺失: " + name)
    return SYMS[name][-1]


def sym_dup(name):
    if name not in SYMS:
        raise SystemExit("符号缺失: " + name)
    return SYMS[name]


A = {
    "g_ms": sym("g_ms"),
    "g_inited": sym("g_inited"),
    "G_inited": sym("G_inited"),
    "g_text_focus": sym("g_text_focus"),
    # Spotlight
    "g_spot": sym("g_spot"),
    "g_spot_n": sym("g_spot_n"),
    "g_spot_cur": sym("g_spot_cur"),
    # 备忘录
    "g_note_buf": sym("g_note_buf"),
    "g_note_len": sym("g_note_len"),
    "g_note_cur": sym("g_note_cur"),
    # Safari 地址栏
    "g_safari_url": sym("g_safari_url"),
    "g_safari_path": sym("g_safari_path"),
    "g_safari_edit": sym("g_safari_edit"),
    "g_safari_sel": sym("g_safari_sel"),
    "g_safari_caret": sym("g_safari_caret"),
    # gfxterm 终端（同名 G_cur 有两个，取离 G_line 最近的那个）
    "G_line": sym("G_line"),
    "G_llen": sym("G_llen"),
    "G_cur": min(sym_dup("G_cur"), key=lambda a: abs(a - sym("G_line"))),
    # 经典桌面
    "G_win": sym("G_win"),
    "G_menu": sym("G_menu"),
    "G_menu_n": sym("G_menu_n"),
    "G_focus": sym("G_focus"),
    # 文本编辑器
    "ed_buf": sym("ed_buf"),
    "ed_len": sym("ed_len"),
    "ed_cur": sym("ed_cur"),
    # 星办公
    "g_office_wlen": sym("g_office_wlen"),
}


def build_mac_offsets():
    src = r'''#include "macwm.h"
#include <stdio.h>
#include <stddef.h>
#define R(f) (offsetof(struct mac_state, wins[0].f) - offsetof(struct mac_state, wins[0]))
int main(void) {
    printf("%zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu",
        offsetof(struct mac_state, wins[0]),
        R(used), R(b.x), R(b.y), R(b.w), R(b.h), R(app),
        sizeof(struct mac_win),
        offsetof(struct mac_state, dock_mask),
        offsetof(struct mac_state, focused_win),
        offsetof(struct mac_state, spotlight_open),
        offsetof(struct mac_state, launchpad_open));
    return 0;
}
'''
    c = "/tmp/kbux_off.c"
    exe = "/tmp/kbux_off"
    with open(c, "w") as f:
        f.write(src)
    subprocess.check_call(["cc", "-I", BASE, c, "-o", exe])
    vals = [int(x) for x in subprocess.check_output([exe]).decode().split()]
    keys = ["WINS0", "REL_USED", "REL_BX", "REL_BY", "REL_BW", "REL_BH", "REL_APP",
            "WINSZ", "DMASK", "FOC", "SPOT_OPEN", "LPAD_OPEN"]
    return dict(zip(keys, vals))


OFF = build_mac_offsets()
GMS = A["g_ms"]

# ---------------------------------------------------------------------------
# QMP / 内存读取 / 输入注入
# ---------------------------------------------------------------------------
class Qmp:
    def __init__(self, path, timeout=30):
        self.s = None
        end = time.time() + timeout
        while time.time() < end:
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        if not self.s:
            raise RuntimeError("QMP 连不上: " + path)
        self.s.settimeout(15)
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


def r32(q, addr):
    r = q.hmp("xp /1wx 0x%x" % addr)
    for tok in (r.get("return") or "").replace(":", " ").split():
        if tok.startswith("0x"):
            return int(tok, 16) & 0xFFFFFFFF
    return None


def s32(q, addr):
    v = r32(q, addr)
    if v is None:
        return None
    return v - 0x100000000 if (v & 0x80000000) else v


def r8(q, addr):
    r = q.hmp("xp /1bx 0x%x" % addr)
    for tok in (r.get("return") or "").replace(":", " ").split():
        if tok.startswith("0x"):
            return int(tok, 16) & 0xFF
    return None


def rstr(q, addr, n):
    r = q.hmp("xp /%dbx 0x%x" % (n, addr))
    vals = []
    for tok in (r.get("return") or "").replace(":", " ").split():
        if tok.startswith("0x"):
            vals.append(int(tok, 16) & 0xFF)
    b = bytes(vals)
    return b.split(b"\0")[0].decode("utf-8", "replace")


def wait_for(fn, timeout=3.0, step=0.05):
    end = time.time() + timeout
    while True:
        try:
            v = fn()
            if v:
                return v
        except Exception:
            pass
        if time.time() >= end:
            return None
        time.sleep(step)


def send(q, name, wait=0.13):
    """HMP sendkey 注入单个按键/组合键（hold 默认 100ms）。"""
    q.hmp("sendkey " + name)
    time.sleep(wait)


def typ(q, text, wait=0.13):
    for ch in text:
        if ch == " ":
            send(q, "spc", wait)
        elif ch.islower() or ch.isdigit() or ch == "-":
            send(q, ch, wait)
        elif ch.isupper():
            send(q, "shift-" + ch.lower(), wait)
        else:
            raise ValueError("unsupported char: %r" % ch)


def click(q, x, y, wait=0.3, hold=0.07):
    q.q("input-send-event", {"events": [
        {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / (W - 1))}},
        {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / (H - 1))}},
    ]})
    time.sleep(0.06)
    q.q("input-send-event", {"events": [
        {"type": "btn", "data": {"down": True, "button": "left"}}]})
    time.sleep(hold)
    q.q("input-send-event", {"events": [
        {"type": "btn", "data": {"down": False, "button": "left"}}]})
    time.sleep(wait)


class Report:
    def __init__(self, title):
        self.title = title
        self.ok = 0
        self.fails = []

    def check(self, name, cond, detail=""):
        cond = bool(cond)
        if cond:
            self.ok += 1
            print("  [PASS] %s  %s" % (name, detail))
        else:
            self.fails.append(name + ((" " + str(detail)) if detail else ""))
            print("  [FAIL] %s  %s" % (name, detail))


def logtext(path):
    try:
        with open(path, "rb") as f:
            return f.read().decode("utf-8", "replace")
    except OSError:
        return ""


def start_qemu(tag, classic=False):
    log = "/tmp/loongos_%s_serial.log" % tag
    qmp = "/tmp/loongos_%s_qmp.sock" % tag
    for p in (log, qmp):
        try:
            os.unlink(p)
        except OSError:
            pass
    cmd = ["qemu-system-aarch64", "-machine", "virt,gic-version=2", "-cpu", "cortex-a57",
           "-m", "256", "-smp", "1", "-kernel", KERNEL, "-display", "none",
           "-serial", "file:" + log,
           "-qmp", "unix:%s,server=on,wait=off" % qmp,
           "-device", "ramfb", "-device", "qemu-xhci,id=xhci",
           "-device", "usb-tablet,bus=xhci.0,port=1",
           "-device", "usb-mouse,bus=xhci.0,port=2",
           "-device", "usb-kbd,bus=xhci.0,port=3"]
    if classic:
        cmd += ["-fw_cfg", "name=opt/loongos.boot,string=classic"]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return p, log, qmp


# ---------------------------------------------------------------------------
# mac 桌面辅助
# ---------------------------------------------------------------------------
def mac_win(q, app):
    for i in range(12):
        b = GMS + OFF["WINS0"] + i * OFF["WINSZ"]
        if r8(q, b + OFF["REL_USED"]) and r8(q, b + OFF["REL_APP"]) == app:
            def s16(off):
                return r32(q, b + off) & 0xFFFF
            return (s16(OFF["REL_BX"]), s16(OFF["REL_BY"]),
                    s16(OFF["REL_BW"]), s16(OFF["REL_BH"]))
    return None


def dock_x(q, app):
    dm = r32(q, GMS + OFF["DMASK"]) or 0
    n = bin(dm).count("1")
    ordinal = bin(dm & ((1 << app) - 1)).count("1")
    x0 = max(4, (W - (n * 45 - 5)) // 2)
    return x0 + ordinal * 45 + 20


# ---------------------------------------------------------------------------
# 阶段 A：macOS 桌面
# ---------------------------------------------------------------------------
def phase_mac():
    print("\n=== A. macOS 桌面：Spotlight / 备忘录 / Safari 地址栏 / 托管终端 ===")
    rep = Report("mac")
    proc, log, qmp = start_qemu("kbuxm", classic=False)
    try:
        q = Qmp(qmp, 30)
        if not wait_for(lambda: r32(q, A["g_inited"]) == 1, 60, 0.2):
            rep.check("macOS 桌面就绪（g_inited=1）", False, logtext(log)[-300:])
            return rep
        rep.check("macOS 桌面就绪（g_inited=1，HID 已枚举）", True)
        time.sleep(1.0)
        # 启动台若开着先 Esc 关掉
        if r8(q, GMS + OFF["LPAD_OPEN"]):
            send(q, "esc", 0.4)
        rep.check("启动台已关闭", not r8(q, GMS + OFF["LPAD_OPEN"]))

        # ---- A1. Spotlight（聚焦搜索）插入点编辑 ----
        click(q, 784, 11, 0.45)          # 菜单栏右侧放大镜（真控件）
        ok = wait_for(lambda: r8(q, GMS + OFF["SPOT_OPEN"]) == 1, 2)
        rep.check("点菜单栏放大镜打开聚焦搜索", ok)
        send(q, "ctrl-u", 0.2)
        rep.check("Ctrl+U 清空搜索框",
                  s32(q, A["g_spot_n"]) == 0 and rstr(q, A["g_spot"], 24) == "")
        typ(q, "no")
        wait_for(lambda: rstr(q, A["g_spot"], 24) == "no", 2)
        rep.check("输入 no（n=2，cur=2）",
                  rstr(q, A["g_spot"], 24) == "no" and s32(q, A["g_spot_n"]) == 2
                  and s32(q, A["g_spot_cur"]) == 2,
                  "spot=%r n=%s cur=%s" % (rstr(q, A["g_spot"], 24),
                                           s32(q, A["g_spot_n"]), s32(q, A["g_spot_cur"])))
        send(q, "left", 0.16)
        rep.check("LEFT 左移插入点（cur=1）", s32(q, A["g_spot_cur"]) == 1)
        typ(q, "x")
        rep.check("中间插入 x（no -> nxo）",
                  rstr(q, A["g_spot"], 24) == "nxo" and s32(q, A["g_spot_cur"]) == 2,
                  repr(rstr(q, A["g_spot"], 24)))
        send(q, "home", 0.16)
        rep.check("HOME 到行首（cur=0）", s32(q, A["g_spot_cur"]) == 0)
        typ(q, "a")
        rep.check("行首插入 a（anxo，cur=1）",
                  rstr(q, A["g_spot"], 24) == "anxo" and s32(q, A["g_spot_cur"]) == 1)
        send(q, "delete", 0.16)
        rep.check("DELETE 删插入点右侧字符（axo，cur=1）",
                  rstr(q, A["g_spot"], 24) == "axo" and s32(q, A["g_spot_cur"]) == 1
                  and s32(q, A["g_spot_n"]) == 3,
                  "spot=%r n=%s cur=%s" % (rstr(q, A["g_spot"], 24),
                                           s32(q, A["g_spot_n"]), s32(q, A["g_spot_cur"])))
        send(q, "backspace", 0.16)
        rep.check("BACKSPACE 删插入点左侧字符（xo，cur=0）",
                  rstr(q, A["g_spot"], 24) == "xo" and s32(q, A["g_spot_cur"]) == 0
                  and s32(q, A["g_spot_n"]) == 2,
                  "spot=%r n=%s cur=%s" % (rstr(q, A["g_spot"], 24),
                                           s32(q, A["g_spot_n"]), s32(q, A["g_spot_cur"])))
        send(q, "end", 0.16)
        rep.check("END 到行尾（cur=2）", s32(q, A["g_spot_cur"]) == 2)
        typ(q, "tes")
        rep.check("行尾追加 tes（xotes，cur=5）",
                  rstr(q, A["g_spot"], 24) == "xotes" and s32(q, A["g_spot_cur"]) == 5,
                  repr(rstr(q, A["g_spot"], 24)))
        send(q, "ctrl-a", 0.16)
        typ(q, "b")
        rep.check("Ctrl+A 到行首后插入 b（bxotes，cur=1）",
                  rstr(q, A["g_spot"], 24) == "bxotes" and s32(q, A["g_spot_cur"]) == 1,
                  repr(rstr(q, A["g_spot"], 24)))
        send(q, "ctrl-k", 0.16)
        rep.check("Ctrl+K 删到行尾（b，n=1）",
                  rstr(q, A["g_spot"], 24) == "b" and s32(q, A["g_spot_n"]) == 1,
                  "spot=%r n=%s" % (rstr(q, A["g_spot"], 24), s32(q, A["g_spot_n"])))
        send(q, "ctrl-u", 0.16)
        typ(q, "notes")
        send(q, "ret", 0.4)
        w = wait_for(lambda: (mac_win(q, MA_NOTES)
                              if r8(q, GMS + OFF["SPOT_OPEN"]) == 0 else None), 4)
        rep.check("Spotlight 输入 notes 回车：关闭面板并打开备忘录",
                  bool(w) and s32(q, A["g_spot_n"]) == 0, "win=%s" % (w,))

        # ---- A2. 备忘录：多行插入点编辑 ----
        if not w:
            rep.check("备忘录窗口存在（跳过后续）", False)
        else:
            sx, sy, sw, sh = w
            body_x, body_y = sx + 132 + (sw - 132) // 2, sy + 26 + 56 + 60
            click(q, body_x, body_y, 0.4)
            ok = wait_for(lambda: s32(q, A["g_text_focus"]) == 3, 2)
            rep.check("点备忘录正文进入编辑（g_text_focus=3）", ok,
                      "focus=%s" % s32(q, A["g_text_focus"]))

            def nstate():
                return (rstr(q, A["g_note_buf"], 200), s32(q, A["g_note_len"]),
                        s32(q, A["g_note_cur"]))

            base = nstate()
            rep.check("备忘录初始为空、插入点在文末",
                      base == ("", 0, 0), "len=%s cur=%s" % (base[1], base[2]))
            typ(q, "ab")
            wait_for(lambda: nstate()[0] == "ab", 2)
            rep.check("输入 ab", nstate() == ("ab", 2, 2), str(nstate()))
            send(q, "left", 0.16)
            rep.check("LEFT 左移插入点（cur=1）", s32(q, A["g_note_cur"]) == 1)
            typ(q, "X")
            rep.check("中间插入 X（aXb，cur=2）", nstate() == ("aXb", 3, 2), str(nstate()))
            send(q, "home", 0.16)
            rep.check("HOME 到行首（cur=0）", s32(q, A["g_note_cur"]) == 0)
            send(q, "delete", 0.16)
            rep.check("DELETE 删右侧 a（Xb，cur=0）", nstate() == ("Xb", 2, 0), str(nstate()))
            send(q, "end", 0.16)
            rep.check("END 到行尾（cur=2）", s32(q, A["g_note_cur"]) == 2)
            send(q, "backspace", 0.16)
            rep.check("BACKSPACE 删左侧 b（X，cur=1）", nstate() == ("X", 1, 1), str(nstate()))
            typ(q, "yz")
            rep.check("行尾输入 yz（Xyz）", nstate() == ("Xyz", 3, 3), str(nstate()))
            send(q, "ctrl-a", 0.16)
            send(q, "ctrl-k", 0.16)
            rep.check("Ctrl+A + Ctrl+K 清空当前行", nstate() == ("", 0, 0), str(nstate()))
            typ(q, "one")
            send(q, "ret", 0.16)
            typ(q, "two")
            rep.check("回车换行并输入 two（one\\ntwo）", nstate() == ("one\ntwo", 7, 7), str(nstate()))
            send(q, "up", 0.16)
            rep.check("UP 从第二行移到第一行同列（cur=3）",
                      s32(q, A["g_note_cur"]) == 3, "cur=%s" % s32(q, A["g_note_cur"]))
            send(q, "down", 0.16)
            rep.check("DOWN 回到第二行同列（cur=7）",
                      s32(q, A["g_note_cur"]) == 7, "cur=%s" % s32(q, A["g_note_cur"]))
            send(q, "home", 0.16)
            rep.check("HOME 到当前行行首（cur=4）",
                      s32(q, A["g_note_cur"]) == 4, "cur=%s" % s32(q, A["g_note_cur"]))
            typ(q, "T")
            rep.check("行首插入 T（one\\nTtwo，cur=5）", nstate() == ("one\nTtwo", 8, 5), str(nstate()))
            send(q, "ctrl-u", 0.16)
            rep.check("Ctrl+U 删到行首（one\\ntwo，cur=4）", nstate() == ("one\ntwo", 7, 4), str(nstate()))
            send(q, "end", 0.16)
            send(q, "ctrl-w", 0.16)
            rep.check("END + Ctrl+W 删前一个词（one\\n）", nstate() == ("one\n", 4, 4), str(nstate()))
            raw = nstate()[0]
            rep.check("备忘录缓冲区无 ESC / '[' 转义泄漏",
                      "\x1b" not in raw and "[" not in raw, repr(raw))
            send(q, "esc", 0.2)
            rep.check("Esc 退出备忘录编辑焦点", s32(q, A["g_text_focus"]) == 0)
            # 还原为空内容（本实例内存 fs，不影响其它用例）
            click(q, body_x, body_y, 0.35)
            wait_for(lambda: s32(q, A["g_text_focus"]) == 3, 2)
            send(q, "ctrl-a", 0.16)
            send(q, "ctrl-k", 0.16)     # 删第一行 one -> "\n"
            send(q, "delete", 0.16)     # 删 "\n" -> ""
            rep.check("备忘录内容还原为空", nstate() == ("", 0, 0), str(nstate()))
            send(q, "esc", 0.2)

        # ---- A3. Safari 地址栏 ----
        click(q, dock_x(q, MA_SAFARI), H - 62 + 30, 0.5)
        swin = wait_for(lambda: mac_win(q, MA_SAFARI), 4)
        rep.check("点 Dock 打开 Safari 窗口", bool(swin), str(swin))
        if not swin:
            return rep
        sx, sy, sw, sh = swin
        click(q, sx + 200, sy + 26 + 42, 0.4)
        ok = wait_for(lambda: s32(q, A["g_text_focus"]) == 1
                      and s32(q, A["g_safari_edit"]) == 1, 2)
        url = lambda: rstr(q, A["g_safari_url"], 160)
        caret = lambda: s32(q, A["g_safari_caret"])
        sel = lambda: s32(q, A["g_safari_sel"])
        rep.check("点地址栏进入编辑并全选当前地址",
                  ok and sel() == 1 and url() == "/home/readme.txt"
                  and caret() == len("/home/readme.txt"),
                  "focus=%s edit=%s sel=%s url=%r caret=%s" %
                  (s32(q, A["g_text_focus"]), s32(q, A["g_safari_edit"]),
                   sel(), url(), caret()))
        typ(q, "z")
        wait_for(lambda: url() == "z", 2)
        rep.check("全选态键入 z 替换整段地址（sel=0，caret=1）",
                  url() == "z" and sel() == 0 and caret() == 1,
                  "url=%r sel=%s caret=%s" % (url(), sel(), caret()))
        send(q, "left", 0.16)
        rep.check("LEFT 左移（caret=0）", caret() == 0)
        send(q, "right", 0.16)
        rep.check("RIGHT 右移（caret=1）", caret() == 1)
        send(q, "home", 0.16)
        rep.check("HOME 到行首（caret=0）", caret() == 0)
        send(q, "end", 0.16)
        rep.check("END 到行尾（caret=1）", caret() == 1)
        send(q, "left", 0.16)
        send(q, "delete", 0.16)
        rep.check("LEFT + DELETE 删右侧字符（地址清空）",
                  url() == "" and caret() == 0, "url=%r caret=%s" % (url(), caret()))
        typ(q, "abc")
        wait_for(lambda: url() == "abc", 2)
        send(q, "left", 0.16)
        send(q, "left", 0.16)
        rep.check("a|bc 中间左移两格（caret=1）", caret() == 1, "caret=%s" % caret())
        typ(q, "X")
        rep.check("中间插入 X（aXbc，caret=2）", url() == "aXbc" and caret() == 2,
                  "url=%r caret=%s" % (url(), caret()))
        send(q, "backspace", 0.16)
        rep.check("BACKSPACE 删 X（abc，caret=1）", url() == "abc" and caret() == 1,
                  "url=%r caret=%s" % (url(), caret()))
        send(q, "ctrl-a", 0.16)
        rep.check("Ctrl+A 全选（sel=1，caret=len）", sel() == 1 and caret() == 3,
                  "sel=%s caret=%s" % (sel(), caret()))
        typ(q, "q")
        rep.check("全选态键入 q 替换（sel=0）", url() == "q" and sel() == 0 and caret() == 1,
                  "url=%r sel=%s caret=%s" % (url(), sel(), caret()))
        typ(q, "w")
        rep.check("继续输入 w（qw，caret=2）", url() == "qw" and caret() == 2)
        send(q, "ctrl-a", 0.16)
        send(q, "ctrl-b", 0.16)
        rep.check("Ctrl+A 后 Ctrl+B 取消全选回到行首（sel=0，caret=0）",
                  sel() == 0 and caret() == 0, "sel=%s caret=%s" % (sel(), caret()))
        send(q, "ctrl-f", 0.16)
        rep.check("Ctrl+F 右移（caret=1）", caret() == 1)
        send(q, "ctrl-k", 0.16)
        rep.check("Ctrl+K 删到行尾（q，caret=1）", url() == "q" and caret() == 1,
                  "url=%r caret=%s" % (url(), caret()))
        typ(q, " ab")
        rep.check("行尾输入空格和 ab（q ab，caret=4）",
                  url() == "q ab" and caret() == 4, "url=%r caret=%s" % (url(), caret()))
        send(q, "ctrl-w", 0.16)
        rep.check("Ctrl+W 删前一个词（q ，caret=2）",
                  url() == "q " and caret() == 2, "url=%r caret=%s" % (url(), caret()))
        send(q, "ctrl-u", 0.16)
        rep.check("Ctrl+U 清空（caret=0）", url() == "" and caret() == 0,
                  "url=%r caret=%s" % (url(), caret()))
        typ(q, "zz")
        send(q, "esc", 0.25)
        rep.check("Esc 取消编辑：失焦并恢复原地址 /home/readme.txt",
                  s32(q, A["g_text_focus"]) == 0 and s32(q, A["g_safari_edit"]) == 0
                  and url() == "/home/readme.txt",
                  "focus=%s edit=%s url=%r" % (s32(q, A["g_text_focus"]),
                                               s32(q, A["g_safari_edit"]), url()))

        # ---- A4. 托管终端（gfxterm 行编辑 / CapsLock / 长按自动重复）----
        click(q, dock_x(q, MA_TERMINAL), H - 62 + 30, 0.5)
        twin = wait_for(lambda: mac_win(q, MA_TERMINAL), 4)
        rep.check("点 Dock 打开终端窗口", bool(twin), str(twin))
        if twin:
            tx, ty, tw, th = twin
            click(q, tx + tw // 2, ty + 26 + (th - 26) // 2, 0.4)
            ok = wait_for(lambda: s32(q, A["g_text_focus"]) == 2, 2)
            rep.check("点终端内容区进入输入焦点（g_text_focus=2）", ok,
                      "focus=%s" % s32(q, A["g_text_focus"]))
            send(q, "ctrl-u", 0.16)

            def gstate():
                return (rstr(q, A["G_line"], 64), s32(q, A["G_llen"]), s32(q, A["G_cur"]))

            rep.check("终端输入行初始为空", gstate() == ("", 0, 0), str(gstate()))
            typ(q, "abc")
            rep.check("输入 abc", gstate() == ("abc", 3, 3), str(gstate()))
            send(q, "left", 0.16)
            rep.check("LEFT 左移（cur=2）", s32(q, A["G_cur"]) == 2)
            typ(q, "X")
            rep.check("中间插入 X（abXc，cur=3）", gstate() == ("abXc", 4, 3), str(gstate()))
            send(q, "home", 0.16)
            rep.check("HOME 到行首（cur=0）", s32(q, A["G_cur"]) == 0)
            send(q, "delete", 0.16)
            rep.check("DELETE 删右侧 a（bXc，cur=0）", gstate() == ("bXc", 3, 0), str(gstate()))
            send(q, "end", 0.16)
            rep.check("END 到行尾（cur=3）", s32(q, A["G_cur"]) == 3)
            send(q, "backspace", 0.16)
            rep.check("BACKSPACE 删左侧 c（bX，cur=2）", gstate() == ("bX", 2, 2), str(gstate()))
            send(q, "ctrl-a", 0.16)
            send(q, "ctrl-k", 0.16)
            rep.check("Ctrl+A + Ctrl+K 清空输入行", gstate() == ("", 0, 0), str(gstate()))

            # CapsLock：大写字母，关闭后恢复小写
            send(q, "caps_lock", 0.25)
            typ(q, "ab")
            rep.check("CapsLock 开启：输入 ab 得到 AB",
                      gstate() == ("AB", 2, 2), str(gstate()))
            send(q, "caps_lock", 0.25)
            typ(q, "c")
            rep.check("CapsLock 关闭：再输入 c 得到 ABc",
                      gstate() == ("ABc", 3, 3), str(gstate()))
            send(q, "ctrl-u", 0.16)

            # 长按自动重复：按住 a 1.5 秒（500ms 后每 40ms 连发）
            q.hmp("sendkey a 1500")
            time.sleep(2.1)
            ln, ll, lc = gstate()
            rep.check("长按 a 1.5 秒触发自动重复（全为 a）",
                      len(ln) >= 6 and set(ln) == {"a"},
                      "line=%r len=%d" % (ln[:40], len(ln)))
            send(q, "ctrl-u", 0.16)

            # 回车执行 whoami：输出 root
            mark = len(logtext(log))
            typ(q, "whoami")
            wait_for(lambda: gstate() == ("whoami", 6, 6), 3)
            rep.check("输入 whoami 完整进入行缓冲", gstate() == ("whoami", 6, 6), str(gstate()))
            send(q, "ret", 0.4)
            okq = wait_for(lambda: "root" in logtext(log)[mark:], 10, 0.15)
            rep.check("回车执行 whoami：串口输出 root", okq)
            rep.check("提交后输入行已清空", gstate()[1] == 0, str(gstate()))
            rep.check("终端输入行无 ESC / '[' 转义泄漏",
                      "\x1b" not in rstr(q, A["G_line"], 64)
                      and "[" not in rstr(q, A["G_line"], 64))
        return rep
    finally:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


# ---------------------------------------------------------------------------
# 阶段 B：经典桌面
# ---------------------------------------------------------------------------
def classic_win(q, app_id):
    for i in range(12):
        b = A["G_win"] + i * 40
        if r32(q, b + 24) == 1:
            aid = r32(q, b + 20) & 0xFF
            if aid == app_id:
                rect = [r32(q, b + 4 * k) & 0xFFFF for k in range(4)]
                return i, rect
    return None, None


def open_from_menu(q, app_id):
    click(q, 49, 579, 0.3)
    n = s32(q, A["G_menu_n"]) or 0
    idx = None
    for i in range(n):
        b = A["G_menu"] + i * 24
        if r32(q, b + 8) == 0 and r32(q, b + 12) == app_id:
            idx = i
            break
    if idx is None:
        return None, n
    mh = 8 + n * 26 + 8
    top = H - 42 - mh
    click(q, 110, top + 8 + idx * 26 + 11, 0.5)
    return idx, n


def phase_classic():
    print("\n=== B. 经典桌面：终端 / 文本编辑器 / 星办公 / 退出热键 ===")
    rep = Report("classic")
    proc, log, qmp = start_qemu("kbuxc", classic=True)
    try:
        q = Qmp(qmp, 30)
        if not wait_for(lambda: r32(q, A["G_inited"]) == 1, 60, 0.2):
            rep.check("经典桌面就绪（G_inited=1）", False, logtext(log)[-300:])
            return rep
        rep.check("经典桌面就绪（G_inited=1，HID 已枚举）", True)
        time.sleep(1.0)

        # ---- B1. 终端：点击标题栏聚焦 ----
        click(q, 200, 55, 0.4)
        send(q, "ctrl-u", 0.16)

        def gstate():
            return (rstr(q, A["G_line"], 64), s32(q, A["G_llen"]), s32(q, A["G_cur"]))

        rep.check("经典终端输入行初始为空", gstate() == ("", 0, 0), str(gstate()))
        typ(q, "abc")
        wait_for(lambda: gstate()[1] == 3, 2)
        rep.check("输入 abc", gstate() == ("abc", 3, 3), str(gstate()))
        send(q, "left", 0.16)
        rep.check("LEFT 左移（cur=2）", s32(q, A["G_cur"]) == 2)
        typ(q, "X")
        rep.check("中间插入 X（abXc，cur=3）", gstate() == ("abXc", 4, 3), str(gstate()))
        send(q, "home", 0.16)
        rep.check("HOME 到行首（cur=0）", s32(q, A["G_cur"]) == 0)
        send(q, "delete", 0.16)
        rep.check("DELETE 删右侧 a（bXc，cur=0）", gstate() == ("bXc", 3, 0), str(gstate()))
        send(q, "end", 0.16)
        rep.check("END 到行尾（cur=3）", s32(q, A["G_cur"]) == 3)
        send(q, "backspace", 0.16)
        rep.check("BACKSPACE 删左侧 c（bX，cur=2）", gstate() == ("bX", 2, 2), str(gstate()))
        send(q, "ctrl-a", 0.16)
        send(q, "ctrl-k", 0.16)
        rep.check("Ctrl+A + Ctrl+K 清空输入行", gstate() == ("", 0, 0), str(gstate()))

        mark = len(logtext(log))
        typ(q, "whoami")
        rep.check("输入 whoami 完整进入行缓冲", gstate() == ("whoami", 6, 6), str(gstate()))
        send(q, "ret", 0.4)
        rep.check("回车执行 whoami：串口输出 root",
                  bool(wait_for(lambda: "root" in logtext(log)[mark:], 10, 0.15)))
        rep.check("终端输入行无 ESC / '[' 转义泄漏",
                  "\x1b" not in rstr(q, A["G_line"], 64)
                  and "[" not in rstr(q, A["G_line"], 64))

        # ---- B2. 文本编辑器（开始菜单 A_EDIT=9）----
        idx, n = open_from_menu(q, A_EDIT)
        rep.check("开始菜单含「文本编辑器」", idx is not None, "菜单项=%d idx=%s" % (n, idx))
        if idx is not None:
            ew = wait_for(lambda: classic_win(q, A_EDIT)[1], 3)
            rep.check("文本编辑器窗口已打开", bool(ew), str(ew))
            if ew:
                ex, ey, ew0, eh0 = ew
                click(q, ex + ew0 // 2, ey + 10, 0.35)   # 点标题栏聚焦
                wait_for(lambda: s32(q, A["ed_len"]) is not None, 1)

                def estate():
                    return (rstr(q, A["ed_buf"], 200), s32(q, A["ed_len"]),
                            s32(q, A["ed_cur"]))

                rep.check("文本编辑器初始为空", estate() == ("", 0, 0), str(estate()))
                typ(q, "abc")
                wait_for(lambda: estate()[1] == 3, 2)
                rep.check("输入 abc", estate() == ("abc", 3, 3), str(estate()))
                send(q, "left", 0.16)
                rep.check("LEFT 左移（cur=2）", s32(q, A["ed_cur"]) == 2)
                typ(q, "X")
                rep.check("中间插入 X（abXc，cur=3）", estate() == ("abXc", 4, 3), str(estate()))
                send(q, "home", 0.16)
                rep.check("HOME 到行首（cur=0）", s32(q, A["ed_cur"]) == 0)
                send(q, "delete", 0.16)
                rep.check("DELETE 删右侧 a（bXc，cur=0）", estate() == ("bXc", 3, 0), str(estate()))
                send(q, "end", 0.16)
                rep.check("END 到行尾（cur=3）", s32(q, A["ed_cur"]) == 3)
                send(q, "backspace", 0.16)
                rep.check("BACKSPACE 删左侧 c（bX，cur=2）", estate() == ("bX", 2, 2), str(estate()))
                send(q, "ctrl-a", 0.16)
                send(q, "ctrl-k", 0.16)
                rep.check("Ctrl+A + Ctrl+K 清空文档", estate() == ("", 0, 0), str(estate()))
                typ(q, "hi")
                send(q, "ret", 0.16)
                typ(q, "yo")
                rep.check("回车换行并输入 yo（hi\\nyo）", estate() == ("hi\nyo", 5, 5), str(estate()))
                send(q, "up", 0.16)
                rep.check("UP 跨到第一行同列（cur=2）", s32(q, A["ed_cur"]) == 2,
                          "cur=%s" % s32(q, A["ed_cur"]))
                send(q, "down", 0.16)
                rep.check("DOWN 回到第二行同列（cur=5）", s32(q, A["ed_cur"]) == 5,
                          "cur=%s" % s32(q, A["ed_cur"]))
                send(q, "home", 0.16)
                rep.check("HOME 到当前行行首（cur=3）", s32(q, A["ed_cur"]) == 3,
                          "cur=%s" % s32(q, A["ed_cur"]))
                send(q, "end", 0.16)
                rep.check("END 到当前行行尾（cur=5）", s32(q, A["ed_cur"]) == 5,
                          "cur=%s" % s32(q, A["ed_cur"]))
                send(q, "ctrl-u", 0.16)
                rep.check("Ctrl+U 删到行首（hi\\n，cur=3）", estate() == ("hi\n", 3, 3), str(estate()))
                raw = estate()[0]
                rep.check("编辑器缓冲区无 ESC / '[' 转义泄漏",
                          "\x1b" not in raw and "[" not in raw, repr(raw))

        # ---- B3. 星办公（开始菜单 A_OFFICE=18）：导航键不插入转义字节 ----
        idx, n = open_from_menu(q, A_OFFICE)
        rep.check("开始菜单含「星办公」", idx is not None, "菜单项=%d idx=%s" % (n, idx))
        if idx is not None:
            ow = wait_for(lambda: classic_win(q, A_OFFICE)[1], 3)
            rep.check("星办公窗口已打开", bool(ow), str(ow))
            if ow:
                ox, oy, ow0, oh0 = ow
                click(q, ox + ow0 // 2, oy + 10, 0.35)   # 点标题栏聚焦
                ok = wait_for(lambda: (s32(q, A["g_office_wlen"]) or 0) > 100, 8)
                rep.check("星办公载入默认文档", ok,
                          "wlen=%s" % s32(q, A["g_office_wlen"]))
                w0 = s32(q, A["g_office_wlen"]) or 0
                typ(q, "ab")
                wait_for(lambda: s32(q, A["g_office_wlen"]) == w0 + 2, 2)
                rep.check("Writer 输入 2 个字符（wlen +2）",
                          s32(q, A["g_office_wlen"]) == w0 + 2,
                          "w0=%d now=%s" % (w0, s32(q, A["g_office_wlen"])))
                for k in ("left", "right", "home", "end", "delete",
                          "up", "down", "pgup", "pgdn"):
                    send(q, k, 0.13)
                rep.check("Writer 中方向/Home/End/Delete/PgUp/PgDn 被吞掉不插转义字节（wlen 不变）",
                          s32(q, A["g_office_wlen"]) == w0 + 2,
                          "now=%s" % s32(q, A["g_office_wlen"]))
                send(q, "backspace", 0.16)
                send(q, "backspace", 0.16)
                rep.check("两次退格删回原长度（wlen=w0）",
                          s32(q, A["g_office_wlen"]) == w0,
                          "now=%s" % s32(q, A["g_office_wlen"]))

        # ---- B4. Ctrl+Shift+F1 退出桌面回串口终端 ----
        mark = len(logtext(log))
        send(q, "ctrl-shift-f1", 0.5)
        ok = wait_for(lambda: "已返回串口终端" in logtext(log)[mark:], 5, 0.1)
        rep.check("Ctrl+Shift+F1 退出桌面回串口终端", ok)
        return rep
    finally:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


def main():
    r1 = phase_mac()
    r2 = phase_classic()
    total_ok = r1.ok + r2.ok
    total_fail = r1.fails + r2.fails
    print("\n================ 汇总 ================")
    print("通过: %d 项   失败: %d 项" % (total_ok, len(total_fail)))
    for f in total_fail:
        print("  ✗", f)
    release()
    if total_fail:
        return 1
    print("ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())

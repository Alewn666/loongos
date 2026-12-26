#!/usr/bin/env python3
"""70.0-desk2 · 共享剪贴板 / 统一通知中心 / 截图工具 / 窗口吸附 端到端验收。

复用 test_desktop_bridge.py 的 QMP 框架与符号表，验证：
  A. 经典桌面：
     1) 编辑器 Ctrl+C → 共享剪贴板 → 经典窗口托管的 mac 备忘录 Ctrl+V（跨生态）
     2) mac 备忘录 Ctrl+C → 回到经典编辑器 Ctrl+V（反向跨生态）
     3) Ctrl+N 通知面板开关；F12 截图推送统一通知
     4) 设置页通知/吸附开关；拖窗口到左边缘吸附半屏、拖回中间还原
  B. macOS 桌面：
     5) Ctrl+N 操作同一份通知面板状态；F12 截图推送同一通知队列
     6) 通知面板「清空」按钮生效
     7) 拖 Finder 到左边缘吸附半屏

用法: python3 test_desk_extra.py
"""
import json, os, sys, time
import test_desktop_bridge as B

OK, FAIL, RECORDS = B.OK, B.FAIL, B.RECORDS
A = B.A

NOTICE_SZ = 72          # char[64] + u32 + u8 + 3B padding
CLIP_CAP = 256
MBAR_H = 24


def check(name, ok, detail=""):
    B.check(name, ok, detail)


def clip_text(q, n):
    return bytes(q.bytes(A["g_clip_buf"], min(n, CLIP_CAP))).decode("latin1")


def last_notice(q):
    head = q.r32("g_notice_head") or 0
    cnt = q.r32("g_notice_count") or 0
    if cnt <= 0:
        return ""
    i = (head + cnt - 1) % 8
    raw = bytes(q.bytes(A["g_notices"] + i * NOTICE_SZ, 40))
    return raw.split(b"\0", 1)[0].decode("utf-8", "replace")


def classic_win(q, app_id):
    return B.find_classic_win(q, app_id)


def drag_classic(q, x0, y0, x1, y1, hold=0.0):
    q.abs_move(x0, y0); time.sleep(0.1)
    q.btn(True); time.sleep(0.1)
    for k in range(1, 7):
        q.abs_move(x0 + (x1 - x0) * k // 6, y0 + (y1 - y0) * k // 6)
        time.sleep(0.04)
    if hold: time.sleep(hold)      # 边缘停顿 ≈0.23s 才武装吸附
    q.btn(False); time.sleep(0.4)


# ---------------- A. 经典桌面 ----------------
def test_classic():
    print("\n=== A. 经典桌面：跨生态剪贴板 / 通知 / 截图 / 吸附 ===")
    proc = B.start_qemu(classic=True)
    try:
        q = B.Qmp(B.QMP)
        if not B.wait_val(q, "g_desktop_active", 1, 60):
            check("经典桌面就绪", False); return
        check("经典桌面就绪", True)
        check("初始共享剪贴板为空", q.r32("g_clip_len") == 0,
              "len=%s" % q.r32("g_clip_len"))

        # 1) 打开文本编辑器（A_EDIT=9）并输入字符
        B.open_classic_by_menu(q, 9)
        wi, r = classic_win(q, 9)
        check("打开文本编辑器", wi is not None, "slot=%s rect=%s" % (wi, r))
        len0 = q.r32("ed_len") or 0
        q.key("q")
        len1 = q.r32("ed_len") or 0
        check("编辑器可输入字符", len1 > len0, "ed_len %s -> %s" % (len0, len1))
        q.key("ctrl-c")
        time.sleep(0.3)
        clen = q.r32("g_clip_len") or 0
        ctxt = clip_text(q, clen)
        check("Ctrl+C 复制编辑器内容到共享剪贴板", clen > 0 and ctxt.endswith("q"),
              "len=%s tail=%r" % (clen, ctxt[-24:]))

        # 2) 经典窗口托管 mac 备忘录（A_MAC_NOTES=16），输入 Z 后 Ctrl+C
        B.open_classic_by_menu(q, 16)
        mi, mr = classic_win(q, 16)
        check("经典窗口打开 mac 备忘录", mi is not None, "slot=%s rect=%s" % (mi, mr))
        # 备忘录正文：内容区 y >= 56；窗口标题栏 26px
        q.click(mr[0] + 260, mr[1] + 26 + 120)
        check("备忘录正文进入编辑", q.r32("g_text_focus") == 3,
              "focus=%s" % q.r32("g_text_focus"))
        nl0 = q.r32("g_note_len") or 0
        q.key("z")
        nl1 = q.r32("g_note_len") or 0
        check("托管备忘录可输入", nl1 > nl0, "note_len %s -> %s" % (nl0, nl1))
        q.key("ctrl-c")
        time.sleep(0.3)
        ctxt2 = clip_text(q, q.r32("g_clip_len") or 0)
        check("Ctrl+C 复制托管备忘录到共享剪贴板", ctxt2.endswith("z"),
              "tail=%r" % ctxt2[-24:])

        # 3) 回到经典编辑器 Ctrl+V（反向跨生态粘贴）
        B.open_classic_by_menu(q, 9)
        el0 = q.r32("ed_len") or 0
        q.key("ctrl-v")
        time.sleep(0.3)
        el1 = q.r32("ed_len") or 0
        clip_len = q.r32("g_clip_len") or 0
        check("Ctrl+V 把 mac 剪贴板内容粘进经典编辑器",
              el1 > el0 and el1 - el0 == clip_len,
              "ed_len %s -> %s clip=%s" % (el0, el1, clip_len))

        # 4) 通知面板热键 + F12 截图
        q.key("ctrl-n")
        check("Ctrl+N 展开通知面板", q.r32("g_notice_panel") == 1,
              "panel=%s" % q.r32("g_notice_panel"))
        q.key("ctrl-n")
        check("Ctrl+N 收起通知面板", q.r32("g_notice_panel") == 0,
              "panel=%s" % q.r32("g_notice_panel"))
        nc0 = q.r32("g_notice_count") or 0
        q.key("f12")
        time.sleep(1.5)
        nc1 = q.r32("g_notice_count") or 0
        msg = last_notice(q)
        check("F12 截图并推送统一通知", nc1 > nc0 and "截图" in msg,
              "count %s -> %s notice=%r" % (nc0, nc1, msg))
        q.shot("classic_extra_shot")

        # 5) 设置页开关（内容区按钮：通知 196,196；吸附 14,230）
        B.open_classic_by_menu(q, 6)
        si, sr = classic_win(q, 6)
        check("打开设置 App", si is not None, "slot=%s rect=%s" % (si, sr))
        q.click(sr[0] + 1 + 196 + 80, sr[1] + 26 + 196 + 13)
        check("设置页切换通知开关", q.r32("g_notify_enabled") == 0,
              "enabled=%s" % q.r32("g_notify_enabled"))
        q.click(sr[0] + 1 + 14 + 80, sr[1] + 26 + 230 + 13)
        check("设置页切换吸附开关", q.r32("g_snap_enabled") == 0,
              "snap=%s" % q.r32("g_snap_enabled"))
        q.click(sr[0] + 1 + 196 + 80, sr[1] + 26 + 196 + 13)
        q.click(sr[0] + 1 + 14 + 80, sr[1] + 26 + 230 + 13)
        check("设置页可恢复两个开关",
              q.r32("g_notify_enabled") == 1 and q.r32("g_snap_enabled") == 1)

        # 6) 窗口吸附：抓终端标题栏拖到左边缘
        ti, tr = classic_win(q, 0)
        check("找到终端窗口用于吸附", ti is not None, "rect=%s" % tr)
        drag_classic(q, tr[0] + 100, tr[1] + 12, 2, 120, hold=0.45)
        ti2, tr2 = classic_win(q, 0)
        check("拖到左边缘吸附半屏",
              tr2 is not None and tr2[0] <= 4 and abs(tr2[2] - (B.W - 6) // 2) <= 6,
              "rect=%s" % (tr2,))
        drag_classic(q, tr2[0] + 100, tr2[1] + 12, 400, 160)
        ti3, tr3 = classic_win(q, 0)
        check("拖回中间还原窗口尺寸",
              tr3 is not None and abs(tr3[2] - tr[2]) <= 6,
              "rect=%s (orig=%s)" % (tr3, tr))
        q.shot("classic_extra_snap")
    finally:
        proc.terminate()
        try: proc.wait(timeout=5)
        except Exception: proc.kill()


# ---------------- B. macOS 桌面 ----------------
def test_mac():
    print("\n=== B. macOS 桌面：统一通知中心 / 截图 / 吸附 ===")
    proc = B.start_qemu(classic=False)
    try:
        q = B.Qmp(B.QMP)
        if not B.wait_val(q, "g_inited", 1, 60):
            check("macOS 桌面就绪", False); return
        check("macOS 桌面就绪", True)

        q.key("ctrl-n")
        check("macOS Ctrl+N 展开同一通知面板", q.r32("g_notice_panel") == 1,
              "panel=%s" % q.r32("g_notice_panel"))
        nc0 = q.r32("g_notice_count") or 0
        q.key("f12")
        time.sleep(1.5)
        nc1 = q.r32("g_notice_count") or 0
        check("macOS F12 截图并推送统一通知", nc1 > nc0 and "截图" in last_notice(q),
              "count %s -> %s notice=%r" % (nc0, nc1, last_notice(q)))

        # 点击通知面板右下「清空」按钮：rect=(W-310, MBAR_H+8, 300, 186)
        W = B.W
        q.click(W - 310 + 300 - 76 + 33, MBAR_H + 8 + 186 - 30 + 11)
        check("通知面板清空共享队列",
              q.r32("g_notice_count") == 0 and q.r32("g_notice_panel") == 0,
              "count=%s panel=%s" % (q.r32("g_notice_count"), q.r32("g_notice_panel")))

        # 拖 Finder 窗口标题栏到左边缘（mac 拖动需先超过 3px 升级）
        off = B.mac_offsets()
        WINS_OFF, MWINSZ, B_OFF = off[0], off[1], off[2]
        BX, BY, BW, BH, APP_OFF, USED_OFF = off[3], off[4], off[5], off[6], off[7], off[8]
        fb = A["g_ms"] + WINS_OFF
        fx = q.words(fb + BX, 1)[0] & 0xFFFF
        fy = q.words(fb + BY, 1)[0] & 0xFFFF
        fw = q.words(fb + BW, 1)[0] & 0xFFFF
        fh = q.words(fb + BH, 1)[0] & 0xFFFF
        drag_classic(q, fx + fw // 2, fy + 14, 2, 120, hold=0.45)
        nx = q.words(fb + BX, 1)[0] & 0xFFFF
        nw = q.words(fb + BW, 1)[0] & 0xFFFF
        check("macOS 拖 Finder 到左边缘吸附半屏",
              nx <= 4 and abs(nw - (B.W - 6) // 2) <= 6,
              "before=[%s,%s,%s,%s] after x=%s w=%s" % (fx, fy, fw, fh, nx, nw))
        q.shot("mac_extra_snap")
    finally:
        proc.terminate()
        try: proc.wait(timeout=5)
        except Exception: proc.kill()


def main():
    print("===== 70.0-desk2 桌面体验补齐验收 =====")
    test_classic()
    test_mac()
    print("\n===== 结果: %d PASS / %d FAIL =====" % (OK[0], FAIL[0]))
    report = {
        "title": "LoongOS 70.0-desk2 桌面体验补齐判据报告",
        "total": OK[0] + FAIL[0], "passed": OK[0], "failed": FAIL[0],
        "checks": RECORDS,
    }
    with open(os.path.join(B.ROOT, "LoongOS_70.0-desk2_测试原始.json"), "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=2)
    sys.exit(0 if FAIL[0] == 0 else 1)


if __name__ == "__main__":
    main()

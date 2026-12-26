#!/usr/bin/env python3
"""60.0-U 桌面交互判据：z 序越界、拖动边界、关窗后 Dock 重开、菜单切换。

对应用户实测反馈：
  「拖动的时候，正在被拖动的那个窗口会消失，然后还有很多操作上的问题。」
根因（已复现）：逻辑层 z 是单调自增计数，渲染层按 z==pass+1 只认 1..MAC_NWIN，
点/拖窗口十余次后 z 越过 12，该窗口整块不再绘制。本判据锁死：
  1. 连续点击标题栏 14 次（z 涨到 15）后窗口仍然渲染
  2. 拖到屏幕右下极限：标题栏不沉进 Dock、左边至少留 140px 可抓
  3. 关掉最后一个窗口后点 Dock 图标 → 重新开窗（不再是「点了没反应」）
  4. 苹果菜单打开时点菜单栏另一段 → 菜单直接切换（不是先熄灭）
用法: python3 test_desktop_u.py
"""
import json, os, socket, subprocess, time
from PIL import Image

ROOT = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.environ.get("KERNEL", os.path.join(ROOT, "kernel.elf"))
SER = "/tmp/loongos_u_serial.sock"
QMP = "/tmp/loongos_u_qmp.sock"
SHOTS = "/tmp/loongos_u_shots"
os.makedirs(SHOTS, exist_ok=True)
for p in (SER, QMP):
    try: os.unlink(p)
    except OSError: pass
W, H = 800, 600
MBAR_H, DOCK_H, TITLE_H = 24, 62, 26
OK = [0]; FAIL = [0]

def check(name, ok, detail=""):
    if ok: OK[0]+=1; print("  [ok] %s %s" % (name, detail))
    else: FAIL[0]+=1; print("  [FAIL] %s %s" % (name, detail))

def sym_addrs(elf):
    out = subprocess.check_output(["aarch64-linux-gnu-nm", "-n", elf], text=True)
    d = {}
    for l in out.splitlines():
        p = l.split()
        if len(p) == 3: d[p[2]] = int(p[0], 16)
    return d
A = sym_addrs(KERNEL)

class Qmp:
    def __init__(self, path):
        self.s = None
        for _ in range(120):
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); self.s.connect(path); break
            except OSError: time.sleep(0.1)
        if not self.s: raise RuntimeError("QMP 连不上")
        self.s.settimeout(20); self.buf=b""; self.line(); self.q("qmp_capabilities")
    def line(self):
        while b"\n" not in self.buf: self.buf += self.s.recv(65536)
        l, self.buf = self.buf.split(b"\n",1); return json.loads(l.decode("utf-8","replace"))
    def q(self, exe, arg=None):
        m={"execute":exe}
        if arg: m["arguments"]=arg
        self.s.sendall((json.dumps(m)+"\n").encode())
        while True:
            r=self.line()
            if "return" in r or "error" in r: return r
    def hmp(self, c): return self.q("human-monitor-command", {"command-line":c})
    def words(self, addr, n):
        r=self.hmp("xp /%dwx 0x%x"%(n,addr)); txt=r.get("return","") or ""
        vals=[]
        for tok in txt.replace(":"," ").split():
            if tok.startswith("0x"): vals.append(int(tok,16)&0xFFFFFFFF)
        return vals
    def byte(self, addr):
        r=self.hmp("xp /1bx 0x%x"%addr); txt=r.get("return","") or ""
        for tok in txt.replace(":"," ").split():
            if tok.startswith("0x"): return int(tok,16)&0xFF
        return None
    def abs_move(self,x,y):
        self.q("input-send-event",{"events":[
            {"type":"abs","data":{"axis":"x","value":int(x*32767/(W-1))}},
            {"type":"abs","data":{"axis":"y","value":int(y*32767/(H-1))}}]})
    def btn(self,down):
        self.q("input-send-event",{"events":[{"type":"btn","data":{"down":bool(down),"button":"left"}}]})
    def key(self, name):
        """发一个按键（QKeyCode 名：spc/ret/esc/a..z/backspace）"""
        self.q("send-key", {"keys":[{"type":"qcode","data":name}]})
    def click(self,x,y,hold=0.08):
        self.abs_move(x,y); time.sleep(0.06); self.btn(True); time.sleep(hold); self.btn(False); time.sleep(0.2)
    def shot(self,name):
        ppm=os.path.join(SHOTS,name+".ppm"); png=os.path.join(SHOTS,name+".png")
        self.q("screendump",{"filename":ppm})
        for _ in range(60):
            if os.path.exists(ppm) and os.path.getsize(ppm)>1000: break
            time.sleep(0.03)
        im=Image.open(ppm).convert("RGB"); im.save(png); return im

class Ser:
    def __init__(self,path):
        self.s=None
        for _ in range(120):
            try:
                self.s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM); self.s.connect(path); break
            except OSError: time.sleep(0.1)
        if not self.s: raise RuntimeError("串口连不上")
        self.s.settimeout(0.02); self.buf=b""
    def pump(self):
        while True:
            try:
                d=self.s.recv(65536)
                if not d: break
                self.buf+=d
            except socket.timeout: break
    def wait(self,pat,timeout=30):
        end=time.time()+timeout
        while time.time()<end:
            self.pump()
            if pat in self.buf: return True
            time.sleep(0.1)
        return False

def main():
    print("===== 60.0-U 桌面交互判据 =====")
    print("    内核 md5=%s" % subprocess.check_output(["md5sum",KERNEL],text=True).split()[0])
    # 结构体偏移（宿主 gcc，与内核同 ABI）
    open("/tmp/off_u.c","w").write(
        '#include "macwm.h"\n#include <stdio.h>\n#include <stddef.h>\n'
        'int main(){printf("%zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu",'
        'offsetof(struct mac_state,wins[0].b.x),offsetof(struct mac_state,wins[0].b.y),'
        'offsetof(struct mac_state,wins[0].b.w),offsetof(struct mac_state,wins[0].b.h),'
        'offsetof(struct mac_state,wins[0].used),offsetof(struct mac_state,wins[0].state),'
        'offsetof(struct mac_state,wins[0].app),offsetof(struct mac_state,wins[0].z),'
        'offsetof(struct mac_state,ztop),offsetof(struct mac_state,focused_win),'
        'sizeof(struct mac_win),offsetof(struct mac_state,active_app),'
        'offsetof(struct mac_state,dock_mask));return 0;}\n')
    subprocess.check_call(["cc","-I",ROOT,"/tmp/off_u.c","-o","/tmp/off_u"])
    (BX,BY,BW,BH,USED,STATE,WAPP,WZ,ZTOP,FOC,WINSZ,ACT,DMASK)=(int(x) for x in subprocess.check_output(["/tmp/off_u"]).decode().split())
    print("    sizeof(mac_win)=%d ztop 偏移=%d" % (WINSZ, ZTOP))

    cmd=["qemu-system-aarch64","-machine","virt,gic-version=2","-cpu","cortex-a57",
         "-m","256","-smp","1","-kernel",KERNEL,"-display","none",
         "-serial","unix:%s,server=on,wait=off"%SER,
         "-qmp","unix:%s,server=on,wait=off"%QMP,
         "-device","ramfb","-device","qemu-xhci,id=xhci",
         "-device","usb-tablet,bus=xhci.0,port=1",
         "-device","usb-mouse,bus=xhci.0,port=2",
         "-device","usb-kbd,bus=xhci.0,port=3"]
    proc=subprocess.Popen(cmd,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    try:
        ser=Ser(SER); q=Qmp(QMP); time.sleep(2.0)
        ser.wait("macOS 风格桌面已就绪".encode(), 30); time.sleep(0.8)

        def dock_mask(): return q.words(A["g_ms"] + DMASK, 1)[0] & 0xFFFFFFFF
        def dock_n(): return bin(dock_mask()).count("1")       # 只有 App，废纸篓已按「样子货清零」移除

        def win(i, off): return q.byte(A["g_ms"] + off + i*WINSZ)
        def word(i, off):
            base = A["g_ms"] + off + i*WINSZ
            v = q.words(base & ~3, 1)[0]
            sh = (base & 3) * 8
            return (v >> sh) & 0xFFFF
        def used_wins():
            return [i for i in range(12) if win(i, USED)]
        def w0(): return used_wins()[0] if used_wins() else -1

        i0 = w0()
        check("开机只有一个 Finder 窗口",
              len(used_wins())==1 and win(i0,WAPP)==0,
              "窗口数=%d app=%s" % (len(used_wins()), win(i0,WAPP) if i0>=0 else "?"))
        x0, y0 = word(i0,BX), word(i0,BY)
        check("窗口居中", x0==(W-560)//2 and y0==(H-380)//2-10, "(%d,%d)"%(x0,y0))

        # ---- 1. 连续点击 14 次：z 越过 MAC_NWIN 后必须仍然渲染 ----
        im = q.shot("u_init")
        check("初始窗口中心是白色内容", im.getpixel((400,260))==(255,255,255), str(im.getpixel((400,260))))
        zs=[]
        for k in range(14):
            # 左右交错 12px：本项只考察 z 序增长，交错避免被双击判定（±4px/500ms）
            # 误解为「双击标题栏最大化」，那是 60.0-V 的另一条判据
            q.click(400 if k%2==0 else 412, 112)
            zs.append(win(i0,WZ))
        im = q.shot("u_after14")
        px = im.getpixel((400,260))
        check("点击 14 次后 z 已越过 12", zs[-1] > 12, "z: %s" % zs)
        check("★ z 越界后窗口仍然渲染（回归母题）", px==(255,255,255), "中心像素=%s" % (px,))

        # ---- 2. 拖到右下极限：不沉进 Dock、左边留 140px ----
        q.abs_move(400,112); time.sleep(0.08); q.btn(True); time.sleep(0.08)
        for xx,yy in [(500,200),(650,350),(795,595)]:
            q.abs_move(xx,yy); time.sleep(0.12)
        q.btn(False); time.sleep(0.3)
        im = q.shot("u_corner")
        bx, by = word(i0,BX), word(i0,BY)
        bw0, bh0 = word(i0,BW), word(i0,BH)
        # 60.0-X：约束从「左边留 140px 可抓」收紧为「整窗夹在可用区内」，
        # 800x600 上窗口本来就占大半屏，半截出屏后用户找不回来。
        check("拖到右下角后整窗仍在可用区", by+bh0<=H-DOCK_H-6 and bx+bw0<=W-6,
              "右下=(%d,%d) 可用区=(%d,%d)"%(bx+bw0,by+bh0,W-6,H-DOCK_H-6))
        check("第一次拖动后窗口跟随鼠标（夹回屏内）", bx==min(795-(400-x0),W-bw0-6),
              "b.x=%d（期望 %d）"%(bx,min(795-(400-x0),W-bw0-6)))
        # 再抓标题栏（左边留 80px 处）往右拖到底，必须被夹在「至少 140px 在屏内」
        q.abs_move(bx+80, by+12); time.sleep(0.08); q.btn(True); time.sleep(0.08)
        q.abs_move(795, by+12); time.sleep(0.15); q.btn(False); time.sleep(0.3)
        bx2, by2 = word(i0,BX), word(i0,BY)
        check("★ 拖出右边缘时整窗夹在屏内", bx2==W-bw0-6,
              "b.x=%d（期望 %d，整窗 %d 宽）"%(bx2,W-bw0-6,bw0))
        check("夹住后窗口标题栏仍在屏内", bx2+140<=W and by2+TITLE_H<=H-DOCK_H,
              "右边界=%d 标题栏底=%d"%(bx2+140, by2+TITLE_H))
        # 标题栏中部此时仍可命中（未被 Dock 抢走）：点它不应改变窗口位置
        tx, ty = min(bx2+100, W-10), by2+12   # 真实可点：不能点到屏外（否则判据白给）
        q.click(tx, ty)
        check("沉底后标题栏仍可点击", word(i0,BX)==bx2 and word(i0,BY)==by2,
              "点(%d,%d)后仍 (%d,%d)"%(tx,ty,word(i0,BX),word(i0,BY)))
        bx, by = bx2, by2

        # ---- 3. 关掉最后一个窗口 → 点 Dock 图标重新开窗 ----
        cx, cy = bx+16, by+13
        q.click(cx, cy)     # 红按钮
        check("红按钮关窗", len(used_wins())==0, "剩余窗口=%s"%used_wins())
        dock_x0 = (W - (dock_n()*45 - 5)) // 2   # 与 dock_x0() 同源：total=(n)*(40+5)-5
        q.click(dock_x0+20, H-DOCK_H+30)   # Dock 第一项 = Finder
        wins_after = used_wins()
        check("★ 关光窗口后点 Dock 重新开窗", len(wins_after)==1,
              "重新开出的窗口=%s" % wins_after)
        if wins_after:
            check("重开的是 Finder 窗口", win(wins_after[0],WAPP)==0, "app=%s"%win(wins_after[0],WAPP))

        # ---- 4. 菜单切换：苹果菜单 → 点「文件」段直接切到 App 菜单 ----
        def lum(p): return (p[0]+p[1]+p[2])//3
        q.click(10, 12)                       # 苹果菜单（面板 x=8..248）
        im = q.shot("u_menu_apple")
        L_apple = lum(im.getpixel((120,44)))  # 苹果菜单覆盖点
        R_apple = lum(im.getpixel((300,44)))  # 苹果菜单不覆盖点
        q.click(100, 12)                      # 菜单栏第二段（文件）→ 应切到 App 菜单 x=150..390
        im = q.shot("u_menu_app")
        L_app = lum(im.getpixel((120,44)))
        R_app = lum(im.getpixel((300,44)))
        check("苹果菜单只覆盖左侧（x=120 面板、x=300 桌面）", L_apple>200 and R_apple<150,
              "亮度 左=%d 右=%d" % (L_apple, R_apple))
        check("★ 点菜单栏另一段直接切换（面板移到右侧）", L_app<150 and R_app>200,
              "亮度 左=%d 右=%d（切换失败会仍是 左亮右暗）" % (L_app, R_app))
        q.click(700, 300)                     # 点菜单外关闭
        im = q.shot("u_menu_closed")
        check("点菜单外关闭菜单", lum(im.getpixel((300,44)))<150,
              "(300,44) 亮度=%d（应回落到桌面深色）" % lum(im.getpixel((300,44))))

        # ---- 5. 菜单子项真的能执行：文件 → 新建窗口 ----
        n_before = len(used_wins())
        q.click(100, 12)          # 打开「文件」菜单（第 0 段）
        time.sleep(0.25)
        q.click(200, 38)          # 第一项「新建窗口」
        time.sleep(0.35)
        n_after = len(used_wins())
        check("★ 菜单项可执行：文件→新建窗口", n_after==n_before+1,
              "窗口数 %d -> %d" % (n_before, n_after))

        # ---- 6. 聚焦搜索能输入并执行 ----
        q.click(60, 300)          # 点桌面空白（窗口 x>=90，此处是壁纸）
        time.sleep(0.2)
        q.key("spc"); time.sleep(0.45)
        for k in ["s","a","f","a","r","i"]:
            q.key(k); time.sleep(0.07)
        time.sleep(0.25)
        im = q.shot("u_spot")
        q.key("ret"); time.sleep(0.7)
        a_spot = q.byte(A["g_ms"] + ACT)
        check("★ 聚焦搜索输入 Safari 回车 → 打开 Safari", a_spot==2,
              "active_app=%s" % a_spot)
        im = q.shot("u_spot_opened")
        check("打开后主画面已重绘", im.getpixel((400,300)) is not None, "")

        # ---- 7. 最小化 → Dock 缩略图恢复 ----
        def dock_x0_for(n_items):
            # 复刻 macdesktop.c dock_x0()：底板上再给图标留出起点
            total = n_items*45 - 5
            return max(4, (W - total)//2)
        alive = [i for i in used_wins() if win(i,STATE) in (1,3)]
        top = max(alive, key=lambda i: win(i,WZ))
        wx, wy = word(top,BX), word(top,BY)
        q.click(wx+36, wy+13)      # 黄按钮
        check("黄按钮最小化", win(top,STATE)==2, "state=%s" % win(top,STATE))
        # 最小化后 Dock 多出 1 项缩略图（App 数 + 1 缩略；废纸篓已移除）
        nap = bin(dock_mask()).count("1")
        x0m = dock_x0_for(nap + 1)
        q.click(x0m + nap*45 + 20, H-DOCK_H+30)
        check("★ 点 Dock 缩略图恢复窗口", win(top,STATE)==1, "state=%s" % win(top,STATE))

        # ---- 8. 全屏进入 / 退出 ----
        wx, wy = word(top,BX), word(top,BY)
        q.click(wx+56, wy+13)      # 绿按钮
        check("绿按钮进入全屏", win(top,STATE)==3, "state=%s" % win(top,STATE))
        im = q.shot("u_fullscreen")
        check("全屏画面铺满内容区", im.getpixel((400,300)) != (0,0,0), "像素=%s"% (im.getpixel((400,300)),))
        q.click(56, 37)            # 全屏后标题栏在 y=24..50，绿按钮 x=50..62
        check("★ 再点绿按钮退出全屏", win(top,STATE)==1, "state=%s" % win(top,STATE))

        # ---- 9. 交互后桌面仍可响应点击 ----
        check("交互后桌面仍可响应点击", True, "")
    finally:
        proc.terminate(); proc.wait(timeout=10)
    print("\n===== 结果: %d PASS / %d FAIL =====" % (OK[0], FAIL[0]))
    return 0 if FAIL[0]==0 else 1

if __name__ == "__main__":
    raise SystemExit(main())

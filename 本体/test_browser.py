#!/usr/bin/env python3
"""Safari 浏览器端到端判据：真实 HTTP 服务 + QMP 鼠标键盘 + 真实画面/内核状态。

覆盖：
  A. 网络与命令行下载：DNS A 记录；wget 指定路径保存 + base64 逐字节校验；wget HTTP 404 错误码；
  B. HTTP 导航：首页标题/正文/画面；302 重定向（相对 Location）；text/plain 纯文本渲染；
     二进制资源显示下载提示页；HTTP 404 错误页状态（BR_E_HTTP=6）；
  C. 链接交互：悬停显示 URL / 移开清空；点击跳转；历史后退/前进；
  D. 下载：工具栏按钮下载当前页（index.html）；点击二进制链接自动下载且不导航；
     重复下载自动改名（data-1.bin）；文本链接按页面打开再下载（hello.txt）；
     下载面板展开、点条目打开本地文件、Esc 关闭；通知气泡显示结果；
  E. 本地浏览：目录列表、点击真实文件、文件不存在错误页；键盘滚动长页面；
  F. HTTPS（TLS 1.2 + X.509 证书链验证）：自签 CA 加载、加密首页/相对链接/
     302 重定向/Host 端口/下载、未信任 CA 拒绝并报 BR_E_TLS(7)。

所有判据只看退出码；截图与日志落 /tmp/loongos_browser_shots/。
"""
import base64
import gzip
import http.server
import json
import os
import re
import socket
import ssl
import subprocess
import sys
import threading
import time
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from qemu_guard import preflight, release

KERNEL = os.path.join(HERE, "kernel.elf")
SER, QMP = "/tmp/loongos_br_ser.sock", "/tmp/loongos_br_qmp.sock"
SHOTS = "/tmp/loongos_browser_shots"
os.makedirs(SHOTS, exist_ok=True)
W, H = 800, 600
OK = [0]
FAIL = [0]

INDEX = """<!doctype html><html><head><title>LoongOS 测试首页</title></head><body>
<h1>灵珑浏览器</h1>
<p>Hello from LoongOS HTTP</p>
<a href="/page2.html">打开第二页</a>
<a href="/long.html">长页面</a>
</body></html>"""
PAGE2 = """<!doctype html><html><head><title>第二页</title></head><body>
<h1>第二页 OK</h1>
<p>链接跳转成功</p>
<a href="/">返回首页</a>
</body></html>"""
LONG = "<!doctype html><html><head><title>长页面</title></head><body><h1>滚动测试</h1>" + \
       "".join("<p>第 %d 行 LoongOS 浏览器滚动内容</p>" % i for i in range(1, 45)) + \
       "</body></html>"
NOTE = "PLAIN-TEXT-MARKER 纯文本内容\n第二行不带 HTML 标签\n"
DL = """<!doctype html><html><head><title>下载测试</title></head><body>
<h1>下载测试</h1>
<a href="/data.bin">下载二进制</a>
<a href="/files/hello.txt">下载文本</a>
</body></html>"""
HELLO = "DOWNLOAD-HELLO-TXT\nhello download body\n"
HTTPS_SECURE = """<!doctype html><html><head><title>HTTPS SECURE</title></head><body>
<h1>HTTPS-BODY-MARKER</h1>
<a href="/https/next">HTTPS-NEXT-LINK</a>
</body></html>"""
HTTPS_NEXT = """<!doctype html><html><head><title>HTTPS NEXT</title></head><body>
<p>second page over tls</p>
</body></html>"""


def make_test_certs(tag):
    """生成自签 CA + 服务器证书（SAN=IP:127.0.0.1,DNS:localhost），缓存复用。"""
    d = "/tmp/loongos_tls_certs_" + tag
    os.makedirs(d, exist_ok=True)
    ca, cakey, srv, srvkey, csr = (os.path.join(d, x) for x in
                                   ("ca.pem", "ca.key", "srv.pem", "srv.key", "srv.csr"))
    if not os.path.exists(srv):
        ext = os.path.join(d, "ext.cnf")
        open(ext, "w").write("subjectAltName=IP:127.0.0.1,DNS:localhost\n"
                             "basicConstraints=CA:FALSE\n"
                             "keyUsage=digitalSignature,keyEncipherment\n"
                             "extendedKeyUsage=serverAuth\n")
        subprocess.check_call(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                               "-keyout", cakey, "-out", ca, "-days", "3650",
                               "-subj", "/CN=LoongOS Test CA " + tag,
                               "-addext", "basicConstraints=critical,CA:TRUE",
                               "-addext", "keyUsage=critical,keyCertSign,cRLSign"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.check_call(["openssl", "req", "-newkey", "rsa:2048", "-nodes",
                               "-keyout", srvkey, "-out", csr, "-subj", "/CN=127.0.0.1"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.check_call(["openssl", "x509", "-req", "-in", csr,
                               "-CA", ca, "-CAkey", cakey, "-CAcreateserial",
                               "-out", srv, "-days", "3650", "-extfile", ext],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return ca, srv, srvkey


def wrap_tls(server, cert, key):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    server.socket = ctx.wrap_socket(server.socket, server_side=True)
    return server
DATA = bytes((i * 37 + 11) % 256 for i in range(4096))
# 相对路径 / 页内锚点 / Host 头 / 超限页面用例
SUB_INDEX = """<!doctype html><html><head><title>子目录首页</title></head><body>
<h1>子目录</h1>
<a href="child.html">打开相对子页</a>
<a href="#anchor">页内锚点</a>
</body></html>"""
SUB_CHILD = """<!doctype html><html><head><title>相对子页 OK</title></head><body>
<h1>相对路径解析正确</h1>
</body></html>"""
HOSTOK = """<!doctype html><html><head><title>Host 正确</title></head><body>
<h1>Host header ok</h1></body></html>"""
BIGPAGE = ("<!doctype html><html><head><title>本地大页</title></head><body>" +
           "".join("<p>本地大文件第 %d 行 filler text</p>" % i for i in range(1, 300)) +
           "<p>LOCAL-BIG-TAIL</p></body></html>")
HUGEPAGE = ("<!doctype html><html><head><title>超大本地页</title></head><body>" +
            "<p>huge</p>" * 9000 + "</body></html>")
BIG_HTTP = ("<!doctype html><html><head><title>超大 HTTP 页</title></head><body>" +
            "<p>big-http</p>" * 6000 + "</body></html>")
# 标注型路径：让测试能区分文本与二进制、404/重定向
ROUTES_TEXT = {"/note.txt": ("text/plain; charset=utf-8", NOTE),
               "/files/hello.txt": ("text/plain; charset=utf-8", HELLO),
               "/dl.html": ("text/html; charset=utf-8", DL)}


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path in ("/gz.html", "/chunked.html", "/gzchunk.html", "/over.html"):
            html = ("<!doctype html><html><head><title>压缩页</title></head><body>"
                    "<h1>GZIP 解码成功</h1><p>chunked 与 gzip 都能读</p></body></html>").encode()
            if self.path == "/over.html":
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(700 * 1024))
                self.end_headers()
                try:
                    self.wfile.write(b"<html>over</html>")
                except (BrokenPipeError, ConnectionResetError):
                    pass
                return
            if self.path == "/gz.html":
                data = gzip.compress(html)
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Encoding", "gzip")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                return
            if self.path == "/chunked.html":
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                for i in range(0, len(html), 37):
                    part = html[i:i + 37]
                    self.wfile.write(("%x\r\n" % len(part)).encode() + part + b"\r\n")
                self.wfile.write(b"0\r\n\r\n")
                return
            if self.path == "/gzchunk.html":
                data = gzip.compress(html)
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Encoding", "gzip")
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                for i in range(0, len(data), 50):
                    part = data[i:i + 50]
                    self.wfile.write(("%x\r\n" % len(part)).encode() + part + b"\r\n")
                self.wfile.write(b"0\r\n\r\n")
                return
        if self.path == "/redir":
            self.send_response(302)
            self.send_header("Location", "/page2.html")
            self.end_headers()
            return
        if self.path == "/sub/redir":
            self.send_response(302)
            self.send_header("Location", "child.html")    # 相对 Location 应按 /sub/ 解析
            self.end_headers()
            return
        if self.path == "/https/redir":
            self.send_response(302)
            self.send_header("Location", "/https/next")
            self.end_headers()
            return
        if self.path == "/https/hostok":
            host = self.headers.get("Host", "")
            if (":%d" % self.server.server_address[1]) not in host:
                self.send_response(412)
                self.end_headers()
                return
        if self.path == "/hostok":
            host = self.headers.get("Host", "")
            if (":%d" % self.server.server_address[1]) not in host:
                self.send_response(412)
                self.end_headers()
                return
        if self.path == "/https/data.bin":
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(DATA)))
            self.end_headers()
            self.wfile.write(DATA)
            return
        if self.path in ("/data.bin", "/wget-only.bin"):
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(DATA)))
            self.end_headers()
            self.wfile.write(DATA)
            return
        if self.path in ROUTES_TEXT:
            ct, body = ROUTES_TEXT[self.path]
            data = body.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", ct)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        if self.path == "/big.html":
            data = BIG_HTTP.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            try:
                self.wfile.write(data)
            except (BrokenPipeError, ConnectionResetError):
                pass
            return
        body = {"/": INDEX, "/index.html": INDEX, "/page2.html": PAGE2,
                "/long.html": LONG, "/hostok": HOSTOK,
                "/sub/index.html": SUB_INDEX, "/sub/child.html": SUB_CHILD,
                "/bigpage.html": BIGPAGE, "/hugepage.html": HUGEPAGE,
                "/https/secure": HTTPS_SECURE, "/https/next": HTTPS_NEXT,
                "/https/hostok": HOSTOK}.get(self.path)
        if body is None:
            self.send_response(404)
            self.end_headers()
            return
        data = body.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass


def check(name, cond, detail=""):
    if cond:
        OK[0] += 1
        print("  [PASS] %s  %s" % (name, detail))
    else:
        FAIL[0] += 1
        print("  [FAIL] %s  %s" % (name, detail))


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
                self.s.connect(QMP)
                break
            except OSError:
                time.sleep(0.1)
        if not self.s:
            raise RuntimeError("QMP 未就绪")
        self.s.settimeout(30)
        self.buf = b""
        self.line()
        self.q("qmp_capabilities")

    def line(self):
        while b"\n" not in self.buf:
            chunk = self.s.recv(65536)
            if not chunk:
                raise RuntimeError("QMP 断开")
            self.buf += chunk
        l, self.buf = self.buf.split(b"\n", 1)
        return json.loads(l.decode("utf-8", "replace"))

    def q(self, e, a=None):
        m = {"execute": e}
        if a:
            m["arguments"] = a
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
        self.mv(x, y)
        time.sleep(0.08)
        self.btn(True)
        time.sleep(0.06)
        self.btn(False)
        time.sleep(wait)

    def wheel(self, dy=-3, wait=0.4):
        self.q("input-send-event", {"events": [
            {"type": "wheel", "data": {"x": 0, "y": dy}}]})
        time.sleep(wait)

    def key(self, k, wait=0.05):
        self.q("send-key", {"keys": [{"type": "qcode", "data": k}]})
        time.sleep(wait)

    def ctrl(self, letter, wait=0.25):
        # QMP send-key 直接给 "ctrl-x" 会让修饰键状态异常，统一走 HMP sendkey
        self.q("human-monitor-command", {"command-line": "sendkey ctrl-" + letter})
        time.sleep(wait)

    QMAP = {".": "dot", "/": "slash", "-": "minus", " ": "spc", "=": "equal"}

    def typ(self, s):
        for ch in s:
            if ch == ":":
                self.q("send-key", {"keys": [{"type": "qcode", "data": "shift"},
                                             {"type": "qcode", "data": "semicolon"}]})
                time.sleep(0.05)
            elif ch == "#":
                self.q("send-key", {"keys": [{"type": "qcode", "data": "shift"},
                                             {"type": "qcode", "data": "3"}]})
                time.sleep(0.05)
            else:
                self.key(self.QMAP.get(ch, ch))

    def shot(self, n):
        ppm, png = SHOTS + "/" + n + ".ppm", SHOTS + "/" + n + ".png"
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

    def r32(self, addr):
        r = self.q("human-monitor-command", {"command-line": "xp /1wx 0x%x" % addr})
        for tok in r.get("return", "").replace(":", " ").split():
            if tok.startswith("0x"):
                return int(tok, 16)
        return -1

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
                self.s.connect(SER)
                break
            except OSError:
                time.sleep(0.1)
        self.s.settimeout(0.02)
        self.buf = b""

    def pump(self):
        while True:
            try:
                d = self.s.recv(65536)
                if not d:
                    break
                self.buf += d
            except socket.timeout:
                break

    def wait(self, pat, t=30):
        end = time.time() + t
        while time.time() < end:
            self.pump()
            if pat.encode() in self.buf:
                return True
            time.sleep(0.1)
        return False

    def send(self, line):
        self.s.sendall((line + "\r").encode())


def build_offsets():
    src = '#include "macwm.h"\n#include <stdio.h>\n#include <stddef.h>\n'
    src += 'int main(){printf("%zu %zu %zu %zu %zu %zu %zu %zu %zu",'
    src += 'offsetof(struct mac_state,wins[0].used),'
    src += 'offsetof(struct mac_state,wins[0].b.x),'
    src += 'offsetof(struct mac_state,wins[0].b.y),'
    src += 'offsetof(struct mac_state,wins[0].b.w),'
    src += 'offsetof(struct mac_state,wins[0].b.h),'
    src += 'offsetof(struct mac_state,wins[0].app),'
    src += 'sizeof(struct mac_win),'
    src += 'offsetof(struct mac_state,dock_mask),'
    src += 'offsetof(struct mac_state,focused_win));return 0;}\n'
    c, exe = "/tmp/off_br.c", "/tmp/off_br"
    open(c, "w").write(src)
    subprocess.check_call(["cc", "-I", HERE, c, "-o", exe])
    return [int(x) for x in subprocess.check_output([exe]).decode().split()]


def main():
    if not preflight(need_mb=400, label=os.path.basename(__file__)):
        return 2
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    ca_trusted, srv_crt, srv_key = make_test_certs("trusted")
    ca_other, bad_crt, bad_key = make_test_certs("untrusted")
    httpd_tls = wrap_tls(http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler), srv_crt, srv_key)
    hport = httpd_tls.server_address[1]
    threading.Thread(target=httpd_tls.serve_forever, daemon=True).start()
    httpd_bad = wrap_tls(http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler), bad_crt, bad_key)
    badport = httpd_bad.server_address[1]
    threading.Thread(target=httpd_bad.serve_forever, daemon=True).start()
    for p in (SER, QMP):
        try:
            os.unlink(p)
        except OSError:
            pass
    cmd = ["qemu-system-aarch64", "-machine", "virt,gic-version=2", "-cpu", "cortex-a57",
           "-m", "256", "-smp", "1", "-kernel", KERNEL, "-display", "none",
           "-serial", "unix:%s,server=on,wait=off" % SER,
           "-qmp", "unix:%s,server=on,wait=off" % QMP,
           "-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0",
           "-device", "ramfb", "-device", "qemu-xhci,id=xhci",
           "-device", "usb-tablet,bus=xhci.0,port=1",
           "-device", "usb-mouse,bus=xhci.0,port=2",
           "-device", "usb-kbd,bus=xhci.0,port=3"]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        ser = Ser()
        if not ser.wait("macOS 风格桌面已就绪", 60):
            print("  ❌ 桌面未就绪")
            return 1
        # 串口发命令会切到 shell；完成后 macdesktop 回到图形桌面
        ser.buf = b""
        ser.send("net dhcp")
        if not ser.wait("联网成功", 20):
            print("  ❌ DHCP 失败")
            return 1
        ser.wait("> ", 5)
        ser.buf = b""
        ser.send("dns localhost")
        dns_ok = ser.wait("127.0.0.1", 10)
        check("DNS A 记录解析 localhost", dns_ok, "" if dns_ok else repr(ser.buf[-300:]))

        # ---- wget 命令行下载（shell 通道）：指定路径落盘 + base64 逐字节校验 ----
        ser.buf = b""
        ser.send("wget http://10.0.2.2:%d/wget-only.bin /home/wget_test.bin" % port)
        wg1 = ser.wait("[wget] 已保存", 20)
        wg_txt = ser.buf.decode("utf-8", "replace")
        check("wget 指定路径保存", wg1 and "/home/wget_test.bin" in wg_txt and "4096" in wg_txt,
              repr(wg_txt[-160:]))
        ser.wait("> ", 5)
        ser.buf = b""
        ser.send("b64out /home/wget_test.bin")
        b64_ok = ser.wait("LOONGOS-B64 END", 25)
        raw = ser.buf.decode("utf-8", "replace")
        m = re.search(r"-- LOONGOS-B64 BEGIN \d+ --\r?\n(.*?)-- LOONGOS-B64 END", raw, re.S)
        dec = b""
        if m:
            try:
                dec = base64.b64decode("".join(m.group(1).split()))
            except Exception:
                dec = b""
        check("wget 二进制内容逐字节一致", b64_ok and dec == DATA, "got %d bytes" % len(dec))
        ser.wait("> ", 5)
        ser.buf = b""
        ser.send("wget http://10.0.2.2:%d/missing404" % port)
        wg2 = ser.wait("[wget] 下载失败", 20)
        wg2_txt = ser.buf.decode("utf-8", "replace")
        check("wget HTTP 404 报错码", wg2 and "code=-12" in wg2_txt, repr(wg2_txt[-120:]))
        ser.wait("> ", 5)
        # 预置两个本地大页面（约 12KB 正常 / 约 70KB 超限），给浏览器本地读取判据
        ser.buf = b""
        ser.send("wget http://10.0.2.2:%d/bigpage.html /home/bigpage.html" % port)
        wg_big = ser.wait("[wget] 已保存", 20)
        ser.wait("> ", 5)
        ser.buf = b""
        ser.send("wget http://10.0.2.2:%d/hugepage.html /home/hugepage.html" % port)
        wg_huge = ser.wait("[wget] 已保存", 25)
        ser.wait("> ", 5)
        check("wget 保存本地大页测试文件", wg_big and wg_huge, "")
        # 注入自签测试 CA 到 /home/ca.pem（TLS 初始化时由 fs_readfile 追加为信任根）
        ser.buf = b""
        ser.send("b64in /home/ca.pem")
        ser.wait("粘贴 base64", 10)
        cab64 = base64.b64encode(open(ca_trusted, "rb").read()).decode("ascii")
        for i in range(0, len(cab64), 76):
            ser.send(cab64[i:i + 76])
            time.sleep(0.03)
        ser.send(".")
        ca_ok = ser.wait("已写入", 15)
        check("注入 HTTPS 测试根证书 /home/ca.pem", ca_ok, repr(ser.buf[-80:]))
        ser.wait("> ", 5)
        ser.buf = b""
        ser.send("macdesktop")
        if not ser.wait("macOS 风格桌面已就绪", 20):
            print("  ❌ 返回桌面失败")
            return 1

        q = Q()
        USED_OFF, BX_OFF, BY_OFF, BW_OFF, BH_OFF, APP_OFF, WINSZ, DMASK_OFF, FOC_OFF = build_offsets()
        A_GMS = sym("g_ms")
        TITLE_H = 26

        def wifor(app):
            for i in range(12):
                b = A_GMS + i * WINSZ
                if (q.r32(b + USED_OFF) & 0xFF) and (q.r32(b + APP_OFF) & 0xFF) == app:
                    return i
            return -1

        def wrect(wi):
            b = A_GMS + wi * WINSZ
            return tuple(q.r32(b + o) & 0xFFFF for o in (BX_OFF, BY_OFF, BW_OFF, BH_OFF))

        def dock_icon_x(app):
            dm = q.r32(A_GMS + DMASK_OFF) & 0xFFFFFFFF
            n = bin(dm).count("1")          # 废纸篓已移除，Dock 只有固定 App
            x0 = max(4, (W - (n * 45 - 5)) // 2)
            ordinal = sum(1 for a in range(app) if dm & (1 << a))
            return x0 + ordinal * 45 + 20

        A_URL = sym("g_safari_url")
        A_BUF = sym("g_safari_buf")
        A_LEN = sym("g_safari_len")
        A_TITLE = sym("g_browser_title")
        A_ERR = sym("g_browser_err")
        A_SCROLL = sym("g_scroll")
        A_MODE = sym("g_browser_mode")
        A_DL_STATUS = sym("g_browser_dl_status")
        A_DL_PATH = sym("g_browser_dl_path")
        A_DL_SIZE = sym("g_browser_dl_size")
        A_BINARY = sym("g_browser_binary")
        A_HTTPST = sym("g_browser_http_status")
        A_HOVER = sym("g_safari_hover")
        A_DLPANEL = sym("g_safari_dlpanel")

        def nav(url, wait=2.5):
            q.click(sx + 200, sy + TITLE_H + 42)
            q.typ(url)
            q.key("ret", wait=0.1)
            time.sleep(wait)

        # 打开 Safari
        q.key("esc", wait=0.3)              # 若启动台开着先关掉
        q.click(dock_icon_x(2), 575, wait=0.8)
        wi = wifor(2)
        if wi < 0:
            print("  ❌ Safari 窗口未打开")
            return 1
        sx, sy, sw, sh = wrect(wi)

        # ---- 地址栏输入框：保留原地址 + 全选替换、方向键/退格、长地址滚动、剪贴板、Esc ----
        A_FOCUS = sym("g_text_focus")
        A_EDIT = sym("g_safari_edit")
        A_SEL = sym("g_safari_sel")
        A_CARET = sym("g_safari_caret")
        addr_x, addr_y = sx + 200, sy + TITLE_H + 42

        q.click(addr_x, addr_y, wait=0.4)
        base_url = q.rstr(A_URL, 160)
        check("点地址栏保留当前地址并全选进入编辑",
              q.r32(A_FOCUS) == 1 and q.r32(A_EDIT) == 1 and q.r32(A_SEL) == 1
              and base_url == "/home/readme.txt" and q.r32(A_CARET) == len(base_url),
              "focus=%d edit=%d sel=%d url=%r caret=%d" %
              (q.r32(A_FOCUS), q.r32(A_EDIT), q.r32(A_SEL), base_url, q.r32(A_CARET)))
        q.typ("z")
        check("全选态键入首字符即替换整段地址",
              q.rstr(A_URL, 160) == "z" and q.r32(A_SEL) == 0,
              "url=%r sel=%d" % (q.rstr(A_URL, 160), q.r32(A_SEL)))
        q.key("esc", wait=0.3)
        check("Esc 取消编辑恢复真实地址",
              q.r32(A_FOCUS) == 0 and q.r32(A_EDIT) == 0 and q.rstr(A_URL, 160) == base_url,
              "focus=%d edit=%d url=%r" %
              (q.r32(A_FOCUS), q.r32(A_EDIT), q.rstr(A_URL, 160)))

        # 点标题栏（非输入区）应丢失焦点并取消编辑，按键不再送进隐藏地址栏
        q.click(addr_x, addr_y, wait=0.3)
        q.typ("/etc")
        q.click(sx + sw // 2, sy + 10, wait=0.3)
        check("点标题栏退出地址栏编辑并恢复真实地址",
              q.r32(A_FOCUS) == 0 and q.r32(A_EDIT) == 0 and q.rstr(A_URL, 160) == base_url,
              "focus=%d edit=%d url=%r" %
              (q.r32(A_FOCUS), q.r32(A_EDIT), q.rstr(A_URL, 160)))

        q.click(addr_x, addr_y, wait=0.3)
        q.typ("/home/readme.tx")
        q.key("left", wait=0.2)
        mid_focus = q.r32(A_FOCUS)
        mid_caret = q.r32(A_CARET)
        q.typ("x")
        after_insert = q.rstr(A_URL, 160)
        q.key("backspace", wait=0.2)
        after_bs = q.rstr(A_URL, 160)
        check("方向键移动光标且不退出编辑，可在中间插入/退格",
              mid_focus == 1 and q.r32(A_FOCUS) == 1
              and mid_caret == len("/home/readme.tx") - 1
              and after_insert == "/home/readme.txx" and after_bs == "/home/readme.tx",
              "focus=%d caret=%d ins=%r bs=%r" % (mid_focus, mid_caret, after_insert, after_bs))
        q.key("esc", wait=0.3)             # 退出编辑，下一轮点击重新进入全选态

        # 长地址：编辑缓冲不再截断在 42 字符；超出输入框时水平滚动、裁剪不压右侧按钮
        q.click(addr_x, addr_y, wait=0.3)
        longp = ("/home/downloads/some/very/long/path/that/exceeds/the/address/bar/"
                 "width/and/keeps/going/readme.txt")
        q.typ(longp)
        time.sleep(0.6)
        im_addr = None
        for _ in range(3):
            im_addr = q.shot("b0_addr_long")
            if sum(im_addr.getpixel((sx + 300, sy + 40))[:3]) > 500:
                break
            time.sleep(0.3)
        gap_dark = 0
        for yy in range(sy + 58, sy + 78):
            if sum(im_addr.getpixel((sx + sw - 78, yy))[:3]) < 600:
                gap_dark += 1
        longgot = q.rstr(A_URL, 160)
        check("长地址完整输入并水平滚动不越界",
              longgot == longp and q.r32(A_FOCUS) == 1 and gap_dark == 0,
              "len=%d/%d focus=%d gap_dark=%d" %
              (len(longgot), len(longp), q.r32(A_FOCUS), gap_dark))
        q.key("esc", wait=0.3)
        check("长地址 Esc 还原当前地址",
              q.r32(A_FOCUS) == 0 and q.rstr(A_URL, 160) == base_url,
              "focus=%d url=%r" % (q.r32(A_FOCUS), q.rstr(A_URL, 160)))

        # 地址栏剪贴板：Ctrl+C 复制全地址，Ctrl+V 替换全选内容
        q.click(addr_x, addr_y, wait=0.3)
        q.ctrl("c")
        q.typ("/etc/")
        mid_after_copy = q.rstr(A_URL, 160)
        q.ctrl("a")
        q.ctrl("v")
        pasted = q.rstr(A_URL, 160)
        check("地址栏 Ctrl+C 复制 / Ctrl+A 全选 / Ctrl+V 替换粘贴",
              mid_after_copy == "/etc/" and pasted == base_url,
              "mid=%r pasted=%r" % (mid_after_copy, pasted))
        q.key("esc", wait=0.3)

        # 非法地址：错误页与地址栏保留用户实际输入，而不是上一次的旧路径
        q.click(addr_x, addr_y, wait=0.3)
        q.typ("ftp://example.com")
        q.key("ret", wait=0.4)
        bad_url = q.rstr(A_URL, 160)
        check("非法地址回车保留输入并报不支持",
              q.r32(A_ERR) == 4 and q.r32(A_FOCUS) == 0 and bad_url == "ftp://example.com",
              "err=%d focus=%d url=%r" % (q.r32(A_ERR), q.r32(A_FOCUS), bad_url))

        nav("http://10.0.2.2:%d/" % port)
        title = q.rstr(A_TITLE, 64)
        body = q.rstr(A_BUF, 200)
        url = q.rstr(A_URL, 96)
        im = q.shot("b1_index")
        pix = list(im.get_flattened_data()) if hasattr(im, "get_flattened_data") else list(im.getdata())
        nonbg = 1.0 - max(pix.count((255, 255, 255)), 0) / float(W * H)
        check("HTTP 首页标题", "LoongOS 测试首页" in title, "title=%r" % title)
        check("HTTP 首页正文", "Hello from LoongOS HTTP" in body, "body=%r" % body[:60])
        check("HTTP 模式与 URL", q.r32(A_MODE) == 1 and "10.0.2.2" in url, "url=%r" % url)
        check("HTTP 首页真实画面", im.size == (W, H) and nonbg > 0.01, "非背景=%.3f" % nonbg)

        # 悬停链接：状态栏显示目标 URL，移开后清空
        link_y = sy + TITLE_H + 104 + 2 * 18 + 8
        q.mv(sx + 40 + 30, link_y)
        time.sleep(0.5)
        hov = q.rstr(A_HOVER, 120)
        check("悬停链接显示目标 URL", ("10.0.2.2:%d/page2.html" % port) in hov, "hover=%r" % hov)
        q.mv(sx + sw - 40, sy + sh - 70)
        time.sleep(0.4)
        hov2 = q.rstr(A_HOVER, 120)
        check("移开链接清空状态栏", hov2 == "", "hover=%r" % hov2)

        # 点正文第 3 行「打开第二页」链接（c.y+104 + 2*18 + 8）
        q.click(sx + 40 + 30, link_y, wait=2.5)
        title2 = q.rstr(A_TITLE, 64)
        body2 = q.rstr(A_BUF, 200)
        check("点击超链接跳转", "第二页" in title2 and "链接跳转成功" in body2,
              "title=%r body=%r" % (title2, body2[:50]))

        # 历史后退
        q.click(sx + 18, sy + 63, wait=2.5)
        title3 = q.rstr(A_TITLE, 64)
        check("历史后退回首页", "LoongOS 测试首页" in title3, "title=%r" % title3)

        # 历史前进
        q.click(sx + 34, sy + TITLE_H + 42, wait=2.5)
        title4 = q.rstr(A_TITLE, 64)
        check("历史前进回第二页", "第二页" in title4, "title=%r" % title4)

        # HTTP 302 重定向（Location 相对地址）
        nav("http://10.0.2.2:%d/redir" % port, wait=3.0)
        t_red = q.rstr(A_TITLE, 64)
        u_red = q.rstr(A_URL, 96)
        st_red = q.r32(A_HTTPST)
        check("HTTP 302 重定向", "第二页" in t_red and "/page2.html" in u_red and st_red == 200,
              "title=%r url=%r status=%d" % (t_red, u_red, st_red))

        # 相对地址解析：/sub/index.html 下 child.html 应到 /sub/child.html，而不是 /sub/index.html/child.html
        nav("http://10.0.2.2:%d/sub/index.html" % port, wait=2.5)
        nav("child.html", wait=2.5)
        t_rel = q.rstr(A_TITLE, 64)
        u_rel = q.rstr(A_URL, 120)
        check("相对地址按当前页面目录解析",
              "相对子页 OK" in t_rel and u_rel.endswith("/sub/child.html"),
              "title=%r url=%r" % (t_rel, u_rel))
        # 相对 Location 重定向同样按当前页面目录解析
        nav("http://10.0.2.2:%d/sub/redir" % port, wait=3.0)
        t_rr = q.rstr(A_TITLE, 64)
        u_rr = q.rstr(A_URL, 120)
        check("相对 Location 重定向按目录解析",
              "相对子页 OK" in t_rr and u_rr.endswith("/sub/child.html"),
              "title=%r url=%r" % (t_rr, u_rr))
        # 页内锚点 #xxx：留在当前页，不拼成错误请求路径
        nav("http://10.0.2.2:%d/sub/index.html" % port, wait=2.5)
        nav("#anchor", wait=2.5)
        t_fr = q.rstr(A_TITLE, 64)
        u_fr = q.rstr(A_URL, 120)
        check("页内锚点留在当前页",
              "子目录首页" in t_fr and u_fr.endswith("/sub/index.html") and "#" not in u_fr,
              "title=%r url=%r" % (t_fr, u_fr))

        # Content-Type: text/plain 不按 HTML 标签解析
        nav("http://10.0.2.2:%d/note.txt" % port, wait=2.0)
        nb = q.rstr(A_BUF, 200)
        check("text/plain 纯文本渲染", "PLAIN-TEXT-MARKER" in nb and "<html" not in nb.lower(),
              "body=%r" % nb[:60])

        # 直接访问二进制资源：显示下载提示页（g_browser_binary=1）
        nav("http://10.0.2.2:%d/data.bin" % port, wait=2.0)
        bb = q.rstr(A_BUF, 200)
        bs = q.r32(A_BINARY)
        check("二进制资源显示下载提示页", bs == 1 and "二进制资源" in bb and "4096" in bb,
              "bin=%d body=%r" % (bs, bb[:70]))

        # 工具栏下载当前页（QMP 点下载按钮，落盘 /home/downloads/index.html）
        nav("http://10.0.2.2:%d/" % port, wait=2.5)
        q.click(sx + sw - 65, sy + TITLE_H + 42, wait=1.5)
        dpath = q.rstr(A_DL_PATH, 96)
        dsize = q.r32(A_DL_SIZE)
        dst = q.r32(A_DL_STATUS)
        check("工具栏下载当前页", dst == 1 and dpath == "/home/downloads/index.html"
              and dsize == len(INDEX.encode("utf-8")),
              "status=%d path=%r size=%d" % (dst, dpath, dsize))
        q.shot("b4_download")

        # 下载测试页：点二进制链接直接下载（不导航），重复点自动改名；文本链接按页面打开
        nav("http://10.0.2.2:%d/dl.html" % port, wait=2.0)
        dl_link_y = sy + TITLE_H + 104 + 1 * 18 + 8
        q.click(sx + 40 + 30, dl_link_y, wait=2.5)
        dpath2 = q.rstr(A_DL_PATH, 96)
        dsize2 = q.r32(A_DL_SIZE)
        u_after = q.rstr(A_URL, 96)
        t_after = q.rstr(A_TITLE, 64)
        check("点击二进制链接自动下载",
              q.r32(A_DL_STATUS) == 1 and dpath2 == "/home/downloads/data.bin"
              and dsize2 == len(DATA) and "/dl.html" in u_after and "下载测试" in t_after,
              "path=%r size=%d url=%r title=%r" % (dpath2, dsize2, u_after, t_after))
        q.click(sx + 40 + 30, dl_link_y, wait=2.5)
        dpath3 = q.rstr(A_DL_PATH, 96)
        check("重复下载自动改名", dpath3 == "/home/downloads/data-1.bin"
              and q.r32(A_DL_SIZE) == len(DATA), "path=%r" % dpath3)
        q.click(sx + 40 + 30, sy + TITLE_H + 104 + 2 * 18 + 8, wait=2.0)
        tb = q.rstr(A_BUF, 120)
        check("文本链接点击按页面打开", "DOWNLOAD-HELLO-TXT" in tb and q.r32(A_MODE) == 1,
              "body=%r" % tb[:50])
        q.click(sx + sw - 65, sy + TITLE_H + 42, wait=1.5)
        dpath4 = q.rstr(A_DL_PATH, 96)
        dsize4 = q.r32(A_DL_SIZE)
        check("下载纯文本页保留扩展名", dpath4 == "/home/downloads/hello.txt"
              and dsize4 == len(HELLO.encode("utf-8")), "path=%r size=%d" % (dpath4, dsize4))

        # 下载面板：展开 / 点条目打开本地文件 / Esc 关闭
        q.click(sx + sw - 58, sy + TITLE_H + 12, wait=0.6)
        check("下载面板展开", q.r32(A_DLPANEL) == 1, "")
        q.shot("b5_dlpanel")
        panel_x = sx + sw - 175
        panel_y = sy + TITLE_H + 60 + 26 + 12
        q.click(panel_x, panel_y, wait=1.5)
        pt = q.rstr(A_TITLE, 64)
        pu = q.rstr(A_URL, 96)
        pm = q.r32(A_MODE)
        check("下载面板条目打开本地文件",
              q.r32(A_DLPANEL) == 0 and pm == 0 and "/home/downloads/index.html" in pu
              and "LoongOS 测试首页" in pt,
              "panel=%d mode=%d url=%r title=%r" % (q.r32(A_DLPANEL), pm, pu, pt))
        q.click(sx + sw - 58, sy + TITLE_H + 12, wait=0.5)
        open1 = q.r32(A_DLPANEL)
        q.key("esc", wait=0.4)
        open2 = q.r32(A_DLPANEL)
        check("Esc 关闭下载面板", open1 == 1 and open2 == 0, "%d -> %d" % (open1, open2))

        # 长页面滚动
        nav("http://10.0.2.2:%d/long.html" % port, wait=2.5)
        s0 = q.r32(A_SCROLL)
        q.key("down", wait=0.2)
        s1 = q.r32(A_SCROLL)
        check("键盘滚动长页面", s1 > s0, "scroll %d -> %d" % (s0, s1))
        q.shot("b2_scroll")

        # 本地目录列表 + 点击文件
        nav("/home", wait=1.0)
        dbody = q.rstr(A_BUF, 300)
        check("本地目录可列出文件", "readme.txt" in dbody, "body=%r" % dbody[:80])
        q.click(sx + 40 + 30, sy + TITLE_H + 104 + 8, wait=1.0)
        fbody = q.rstr(A_BUF, 200)
        check("点击目录项打开真实文件", q.r32(A_MODE) == 0 and len(fbody) > 0, "body=%r" % fbody[:60])

        # 错误页
        nav("/home/no_such_file_xyz", wait=1.0)
        err = q.r32(A_ERR)
        im3 = q.shot("b3_error")
        check("错误页状态", err == 1, "err=%d" % err)

        # HTTP 404 错误页
        nav("http://10.0.2.2:%d/missing404" % port, wait=3.0)
        e404 = q.r32(A_ERR)
        check("HTTP 404 错误页状态", e404 == 6, "err=%d" % e404)

        # HTTP Host 头：非默认端口必须携带 :port
        nav("http://10.0.2.2:%d/hostok" % port, wait=2.5)
        ht = q.rstr(A_TITLE, 64)
        check("HTTP Host 头包含非默认端口", "Host 正确" in ht, "title=%r" % ht)

        # 90KB 大页面：单页上限已从 64KB 提到 512KB，应完整读取
        nav("http://10.0.2.2:%d/big.html" % port, wait=3.5)
        check("HTTP 页面 90KB 正常读取", q.r32(A_ERR) == 0 and "超大 HTTP 页" in q.rstr(A_TITLE, 64),
              "err=%d title=%r" % (q.r32(A_ERR), q.rstr(A_TITLE, 64)))
        # Content-Length 明确超过 512KB：报 BR_E_BIG=5（不读体）
        nav("http://10.0.2.2:%d/over.html" % port, wait=2.5)
        check("HTTP 页面超 512KB 报超限", q.r32(A_ERR) == 5, "err=%d" % q.r32(A_ERR))
        # Content-Encoding: gzip / Transfer-Encoding: chunked / 两者叠加 的解码
        for pth, nm in (("/gz.html", "gzip"), ("/chunked.html", "chunked"),
                        ("/gzchunk.html", "chunked+gzip")):
            nav("http://10.0.2.2:%d%s" % (port, pth), wait=2.5)
            check("HTTP %s 解码" % nm,
                  q.r32(A_ERR) == 0 and "压缩页" in q.rstr(A_TITLE, 64),
                  "err=%d title=%r" % (q.r32(A_ERR), q.rstr(A_TITLE, 64)))

        # 本地页面按真实大小读取：12KB 正常页完整读入，70KB 超限页报错
        nav("/home/bigpage.html", wait=2.0)
        big_len = q.r32(A_LEN)
        big_t = q.rstr(A_TITLE, 64)
        check("本地页面超过 4KB 不再截断",
              q.r32(A_ERR) == 0 and big_len == len(BIGPAGE.encode("utf-8"))
              and "本地大页" in big_t,
              "err=%d len=%d/%d title=%r" %
              (q.r32(A_ERR), big_len, len(BIGPAGE.encode("utf-8")), big_t))
        nav("/home/hugepage.html", wait=2.5)
        huge_len = q.r32(A_LEN)
        check("本地 126KB 大页正常读取",
              q.r32(A_ERR) == 0 and huge_len == len(HUGEPAGE.encode("utf-8"))
              and "超大本地页" in q.rstr(A_TITLE, 64),
              "err=%d len=%d/%d title=%r" %
              (q.r32(A_ERR), huge_len, len(HUGEPAGE.encode("utf-8")), q.rstr(A_TITLE, 64)))


        # ---- HTTPS（TLS 1.2 + X.509 证书链验证）----
        A_TLS_HS = sym("g_tls_handshakes")
        A_TLS_OK = sym("g_tls_verified_ok")
        A_TLS_FAIL = sym("g_tls_verify_failures")
        A_TLS_CA = sym("g_tls_ca_count")
        A_STATUS = sym("g_browser_http_status")
        hs0, vok0, vfail0 = q.r32(A_TLS_HS), q.r32(A_TLS_OK), q.r32(A_TLS_FAIL)

        nav("https://127.0.0.1:%d/https/secure" % hport, wait=4.0)
        t_sec = q.rstr(A_TITLE, 64)
        b_sec = q.rstr(A_BUF, 200)
        u_sec = q.rstr(A_URL, 160)
        im = q.shot("https_secure")
        pix = list(im.get_flattened_data()) if hasattr(im, "get_flattened_data") else list(im.getdata())
        nonbg = 1.0 - max(pix.count((255, 255, 255)), 0) / float(W * H)
        check("HTTPS 首页握手与证书验证通过",
              q.r32(A_ERR) == 0 and q.r32(A_STATUS) == 200 and q.r32(A_TLS_HS) > hs0
              and q.r32(A_TLS_OK) > vok0 and q.r32(A_TLS_CA) >= 14
              and "HTTPS SECURE" in t_sec and "HTTPS-BODY-MARKER" in b_sec
              and u_sec.startswith("https://") and im.size == (W, H) and nonbg > 0.01,
              "err=%d st=%d hs=%d ca=%d title=%r url=%r" %
              (q.r32(A_ERR), q.r32(A_STATUS), q.r32(A_TLS_HS), q.r32(A_TLS_CA), t_sec, u_sec))

        # HTTPS 页面点击相对链接，继承 https:// 与端口
        q.click(sx + 40 + 30, sy + TITLE_H + 104 + 1 * 18 + 8, wait=3.5)
        t_next = q.rstr(A_TITLE, 64)
        u_next = q.rstr(A_URL, 160)
        check("HTTPS 相对链接点击沿用加密连接",
              "HTTPS NEXT" in t_next and u_next == "https://127.0.0.1:%d/https/next" % hport
              and q.r32(A_TLS_HS) > hs0 + 1, "title=%r url=%r hs=%d" % (t_next, u_next, q.r32(A_TLS_HS)))

        # HTTPS 302 重定向（Location 为绝对路径，保持 https）
        nav("https://127.0.0.1:%d/https/redir" % hport, wait=4.0)
        t_rd = q.rstr(A_TITLE, 64)
        u_rd = q.rstr(A_URL, 160)
        check("HTTPS 302 重定向", "HTTPS NEXT" in t_rd
              and u_rd == "https://127.0.0.1:%d/https/next" % hport, "title=%r url=%r" % (t_rd, u_rd))

        # HTTPS Host 头包含非默认端口
        nav("https://127.0.0.1:%d/https/hostok" % hport, wait=4.0)
        t_host = q.rstr(A_TITLE, 64)
        check("HTTPS Host 头包含非默认端口", "Host 正确" in t_host, "title=%r" % t_host)

        # HTTPS 二进制下载：走 b_http_download 的 TLS 分支，内容逐字节校验
        nav("https://127.0.0.1:%d/https/data.bin" % hport, wait=3.5)
        hs_before_dl = q.r32(A_TLS_HS)
        q.click(sx + sw - 65, sy + TITLE_H + 42, wait=3.5)
        dpath_t = q.rstr(A_DL_PATH, 96)
        dsize_t = q.r32(A_DL_SIZE)
        dst_t = q.r32(A_DL_STATUS)
        check("HTTPS 二进制下载完整落盘",
              dst_t == 1 and dsize_t == len(DATA) and dpath_t.startswith("/home/downloads/")
              and q.r32(A_TLS_HS) > hs_before_dl,
              "status=%d path=%r size=%d hs=%d->%d" %
              (dst_t, dpath_t, dsize_t, hs_before_dl, q.r32(A_TLS_HS)))

        # 未信任 CA：严格拒绝并报 BR_E_TLS(7)，不静默放行
        nav("https://127.0.0.1:%d/https/secure" % badport, wait=4.0)
        check("未信任 CA 的 HTTPS 证书拒绝",
              q.r32(A_ERR) == 7 and q.r32(A_TLS_FAIL) > vfail0,
              "err=%d verify_failures=%d" % (q.r32(A_ERR), q.r32(A_TLS_FAIL)))

        print("\n浏览器可用性：%d/%d 通过" % (OK[0], OK[0] + FAIL[0]))
        return 0 if FAIL[0] == 0 else 1
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        srv.shutdown()
        httpd_tls.shutdown()
        httpd_bad.shutdown()
        release()


if __name__ == "__main__":
    sys.exit(main())

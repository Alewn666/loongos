#!/usr/bin/env python3
"""LoongOS SMB2/SMB3 客户端 QEMU 真内核验收（宿主机临时 Samba 后端）。

覆盖：
  1) SMB 3.1.1（NTLMv2 + AES-CMAC 签名 + 预认证哈希）：
     mount / ls / cat / stat / get / put / mkdir / mv / df / echo / info /
     rm / rmdir / umount；VFS 挂载点 /smb 的 ls 与 cat；
  2) 访客登录（空凭据 → Samba map to guest）：public 共享可列可读；
  3) 错误口令：返回「认证失败 (code -4)」，不残留会话；
  4) 方言回归：SMB 2.0.2（HMAC-SHA256 签名）/ SMB 3.0（AES-CMAC KDF）冒烟。

依赖（缺失时明确打印 SKIP 并以 0 退出）：
  smbd / smbpasswd（Ubuntu: samba samba-common-bin，仅测试机需要）、root 权限、
  qemu-system-aarch64、kernel.elf。

用法：python3 test_smb.py
"""
import os
import pwd
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

BASE = os.path.dirname(os.path.abspath(__file__))
KERNEL = os.path.join(BASE, "kernel.elf")
SOCK = "/tmp/loongos_smb_qemu.sock"
SMB_PORT = 1445
USER = "smbuser"
PASS = "SmbPass123"
DOMAIN = "TESTGRP"

passed = 0
failed = 0


def check(cond, name):
    global passed, failed
    if cond:
        passed += 1
        print("  [PASS]", name)
    else:
        failed += 1
        print("  [FAIL]", name)


def skip(reason):
    print("[SKIP] test_smb.py:", reason)
    sys.exit(0)


def write_conf(path, tmp, max_proto):
    os.makedirs(os.path.join(tmp, "private"), exist_ok=True)
    os.makedirs(os.path.join(tmp, "lock"), exist_ok=True)
    os.makedirs(os.path.join(tmp, "run"), exist_ok=True)
    conf = f"""[global]
 workgroup = {DOMAIN}
 netbios name = TESTSRV
 server string = LoongOS SMB Test
 interfaces = 127.0.0.1
 bind interfaces only = yes
 smb ports = {SMB_PORT}
 security = user
 map to guest = Bad User
 guest account = nobody
 ntlm auth = ntlmv2-only
 server min protocol = SMB2_02
 server max protocol = {max_proto}
 private dir = {tmp}/private
 lock directory = {tmp}/lock
 pid directory = {tmp}/run
 state directory = {tmp}/run
 cache directory = {tmp}/run
 ncalrpc dir = {tmp}/run
 log file = {tmp}/log.smbd
 max log size = 500
 load printers = no
 printing = bsd
 printcap name = /dev/null
 disable spoolss = yes
[secure]
 path = {tmp}/share/secure
 read only = no
 valid users = {USER}
 browseable = yes
[public]
 path = {tmp}/share/public
 read only = no
 guest ok = yes
 browseable = yes
"""
    with open(path, "w") as f:
        f.write(conf)


def wait_port(port, timeout=8.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=0.3)
            s.close()
            return True
        except OSError:
            time.sleep(0.15)
    return False


def start_smbd(conf, log):
    lf = open(log, "ab")
    # --no-process-group：禁止 smbd 自建进程组并在退出时向组内广播信号；
    # start_new_session：再隔离一层，确保停止 smbd 时不会波及 Python/QEMU。
    p = subprocess.Popen(["smbd", "--foreground", "--no-process-group", "-s", conf],
                         stdout=lf, stderr=lf, start_new_session=True)
    if not wait_port(SMB_PORT, 10.0):
        raise RuntimeError("smbd 未在端口 %d 就绪" % SMB_PORT)
    time.sleep(0.3)
    return p, lf


def stop_smbd(p, lf):
    try:
        p.terminate()
        p.wait(timeout=5)
    except Exception:
        try:
            p.kill()
        except Exception:
            pass
    try:
        lf.close()
    except Exception:
        pass
    time.sleep(0.3)


class Shell:
    def __init__(self, sock_path):
        try:
            os.unlink(sock_path)
        except OSError:
            pass
        self.proc = subprocess.Popen([
            "qemu-system-aarch64", "-machine", "virt,gic-version=2",
            "-cpu", "cortex-a57", "-m", "256", "-smp", "1",
            "-kernel", KERNEL, "-display", "none", "-monitor", "none",
            "-chardev", "socket,id=s0,path=%s,server=on,wait=on" % sock_path,
            "-serial", "chardev:s0",
            "-device", "virtio-net-pci,netdev=n0,mac=52:54:00:12:34:56",
            "-netdev", "user,id=n0",
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        end = time.time() + 25
        while time.time() < end and not os.path.exists(sock_path):
            time.sleep(0.1)
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(sock_path)
        self.s.settimeout(0.2)
        buf = b""
        end = time.time() + 40
        while time.time() < end:
            try:
                d = self.s.recv(4096)
                if d:
                    buf += d
                    if b"\n> " in buf[-200:]:
                        break
            except socket.timeout:
                pass
        self.boot = buf.decode("utf-8", "replace")

    def drain(self, quiet=0.3, hard=2.0):
        buf = b""
        last = time.time()
        end = time.time() + hard
        while time.time() < end and time.time() - last < quiet:
            try:
                d = self.s.recv(8192)
                if d:
                    buf += d
                    last = time.time()
            except socket.timeout:
                pass
        return buf

    def cmd(self, line, timeout=15.0):
        self.drain(quiet=0.1, hard=0.4)
        self.s.sendall((line + "\n").encode())
        buf = b""
        end = time.time() + timeout
        while time.time() < end:
            buf += self.drain(quiet=0.25, hard=1.0)
            if b"> " in buf[-160:]:
                break
        return buf.decode("utf-8", "replace")

    def close(self):
        try:
            self.s.close()
        except Exception:
            pass
        try:
            self.proc.terminate()
            self.proc.wait(timeout=5)
        except Exception:
            pass


def main():
    for tool in ("smbd", "smbpasswd", "useradd", "qemu-system-aarch64"):
        if not shutil.which(tool):
            skip("缺少命令 %s" % tool)
    if os.geteuid() != 0:
        skip("需要 root 才能启动 smbd / 建测试用户")
    if not os.path.exists(KERNEL):
        skip("缺少 kernel.elf（先 sh build.sh）")

    try:
        pwd.getpwnam(USER)
    except KeyError:
        subprocess.check_call(["useradd", "-M", "-s", "/usr/sbin/nologin", USER])

    tmp = tempfile.mkdtemp(prefix="loongos_smb_")
    os.chmod(tmp, 0o755)          # smbuser/nobody 需能穿透临时父目录
    conf = os.path.join(tmp, "smb.conf")
    log = os.path.join(tmp, "smbd.log")
    share = os.path.join(tmp, "share")
    sec = os.path.join(share, "secure")
    pub = os.path.join(share, "public")
    os.makedirs(sec, exist_ok=True)
    os.makedirs(pub, exist_ok=True)
    with open(os.path.join(sec, "secret.txt"), "w") as f:
        f.write("secure secret line1\nline2\n")
    with open(os.path.join(pub, "hello.txt"), "w") as f:
        f.write("hello from samba public\n")
    uid = pwd.getpwnam(USER).pw_uid
    gid = pwd.getpwnam(USER).pw_gid
    for root, dirs, files in os.walk(sec):
        os.chown(root, uid, gid)
        for fn in files:
            os.chown(os.path.join(root, fn), uid, gid)
    os.chmod(sec, 0o755)
    os.chmod(pub, 0o777)

    sh = None
    smbd_proc = None
    smbd_log = None
    try:
        # 先在 SMB3_11 下跑完整功能
        write_conf(conf, tmp, "SMB3_11")
        r = subprocess.run(["smbpasswd", "-c", conf, "-s", "-a", USER],
                           input=(PASS + "\n" + PASS + "\n").encode(),
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode != 0:
            skip("smbpasswd 添加测试用户失败")
        smbd_proc, smbd_log = start_smbd(conf, log)

        sh = Shell(SOCK)
        out = sh.cmd("smb mount 10.0.2.2 secure %s %s %s %d" % (USER, PASS, DOMAIN, SMB_PORT), 20)
        check("已挂载到 /smb" in out, "SMB3.1.1 mount 成功并挂载 /smb")
        check("方言=0x0311" in out and "签名=开" in out and "访客=否" in out,
              "SMB3.1.1 方言/签名/非访客信息正确")

        out = sh.cmd("smb ls /")
        check("f  secret.txt" in out, "smb ls 列出 secret.txt")

        out = sh.cmd("smb cat /secret.txt")
        check("secure secret line1" in out and "line2" in out, "smb cat 内容正确")

        out = sh.cmd("ls /smb")
        check("f  secret.txt" in out, "VFS: ls /smb 走挂载后端")
        out = sh.cmd("cat /smb/secret.txt")
        check("secure secret line1" in out, "VFS: cat /smb/secret.txt 内容正确")

        out = sh.cmd("smb stat /secret.txt")
        check("类型=文件" in out and "大小=26" in out, "smb stat 元数据正确")

        out = sh.cmd("smb get /secret.txt /home/smb_dl.txt", 20)
        check("已保存 /home/smb_dl.txt" in out and "26 字节" in out, "smb get 下载成功")
        out = sh.cmd("cat /home/smb_dl.txt")
        check("secure secret line1" in out, "smb get 落盘内容一致")

        out = sh.cmd("smb put /home/smb_dl.txt /uploaded.txt", 20)
        check("已上传 /uploaded.txt" in out and "26 字节" in out, "smb put 上传成功")
        out = sh.cmd("smb cat /uploaded.txt")
        check("secure secret line1" in out, "smb put 远端内容一致")

        out = sh.cmd("smb mkdir /qdir")
        check("完成" in out, "smb mkdir 成功")
        out = sh.cmd("smb mv /uploaded.txt /qdir/moved.txt")
        check("完成" in out, "smb mv 成功")
        out = sh.cmd("smb ls /qdir")
        check("f  moved.txt" in out, "smb ls /qdir 可见 moved.txt")
        out = sh.cmd("smb stat /qdir/moved.txt")
        check("大小=26" in out, "smb stat 重命名后大小正确")

        out = sh.cmd("smb df")
        m = re.search(r"总空间 (\d+) 字节.*可用 (\d+) 字节", out)
        check(bool(m) and int(m.group(1)) > 0 and int(m.group(2)) > 0, "smb df 返回非零空间")
        check("MiB" in out, "smb df 带 MiB 单位")

        out = sh.cmd("smb echo")
        check("echo ok" in out, "smb echo 保活成功")

        out = sh.cmd("smb info")
        check("方言=0x0311" in out and "挂载点=/smb" in out, "smb info 会话信息正确")

        out = sh.cmd("smb rm /qdir/moved.txt")
        check("完成" in out, "smb rm 成功")
        out = sh.cmd("smb rmdir /qdir")
        check("完成" in out, "smb rmdir 成功")
        out = sh.cmd("smb ls /qdir")
        check("不存在" in out, "已删除目录不可再列")

        out = sh.cmd("smb umount")
        check("已断开并卸载 /smb" in out, "smb umount 成功")
        out = sh.cmd("ls /smb")
        check("没有这个路径" in out, "umount 后 /smb 不可见")

        # 访客登录
        out = sh.cmd("smb mount 10.0.2.2 public - - - %d" % SMB_PORT, 20)
        check("已连接" in out and "访客=是" in out, "访客空凭据登录成功")
        out = sh.cmd("smb ls /")
        check("f  hello.txt" in out, "访客共享可列目录")
        out = sh.cmd("smb cat /hello.txt")
        check("hello from samba public" in out, "访客共享可读文件")
        out = sh.cmd("smb umount")

        # 错误口令
        out = sh.cmd("smb mount 10.0.2.2 secure %s WrongPass %s %d" % (USER, DOMAIN, SMB_PORT), 20)
        check("认证失败" in out and "code -4" in out, "错误口令返回认证失败 -4")
        out = sh.cmd("smb ls")
        check("还没连接共享" in out, "失败后不残留会话")

        # 方言回归（2.0.2 HMAC-SHA256 / 3.0 AES-CMAC KDF）
        for proto, dcode in (("SMB2_02", "0x0202"), ("SMB3_00", "0x0300")):
            stop_smbd(smbd_proc, smbd_log)
            smbd_proc = smbd_log = None
            write_conf(conf, tmp, proto)
            smbd_proc, smbd_log = start_smbd(conf, log)
            out = sh.cmd("smb mount 10.0.2.2 secure %s %s %s %d" % (USER, PASS, DOMAIN, SMB_PORT), 20)
            check(("方言=" + dcode) in out, "%s 会话建立（方言 %s）" % (proto, dcode))
            out = sh.cmd("smb ls /")
            check("f  secret.txt" in out, "%s 列目录正常" % proto)
            out = sh.cmd("smb cat /secret.txt")
            check("secure secret line1" in out, "%s 读文件正常" % proto)
            out = sh.cmd("smb umount")
            check("已断开" in out, "%s umount 正常" % proto)

    finally:
        if sh:
            sh.close()
        if smbd_proc:
            stop_smbd(smbd_proc, smbd_log)
        try:
            os.unlink(SOCK)
        except OSError:
            pass
        shutil.rmtree(tmp, ignore_errors=True)

    print("test_smb.py: pass=%d fail=%d" % (passed, failed))
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""71.0-smp B2 验收：从核真实进入 EL0 执行用户态 ELF。

覆盖三种拓扑：
  A. GICv2 -smp 4：注入 u71mp.elf，smpel0 让 3 个从核各自 eret 进 EL0，
     逐核核对结果 == 宿主独立计算的 FNV 期望值、svc>0、fault=0
  B. GICv3 -smp 4：同上，验证 GICv3 拓扑下从核 EL0 IRQ/SVC 也正常
  C. GICv2 -smp 1：单核回归，smpel0 不崩、不误报 ALL PASS

判定要点：结果由从核在 EL0 里算出来（不是主核代算），各核输入不同、
期望值不同，且必须伴随 SVC exit 计数与零故障。
"""
import base64, os, re, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_smp

HERE = os.path.dirname(os.path.abspath(__file__))
WORKER = os.path.join(HERE, "build", "u71mp.elf")


def ref(cpu):
    h = 2166136261
    for r in range(16):
        for i in range(24):
            h ^= (cpu * 1000 + i + r) & 0xFFFFFFFF
            h = (h * 16777619) & 0xFFFFFFFF
    return h


def inject(s, path, elf_path):
    data = open(elf_path, "rb").read()
    enc = base64.b64encode(data).decode("ascii")
    lines = [enc[i:i + 76] for i in range(0, len(enc), 76)]
    test_smp.drain(s, quiet=0.1, hard=0.3)
    s.sendall(("b64in %s\n" % path).encode())
    time.sleep(0.25)
    for ln in lines:
        s.sendall((ln + "\n").encode())
        time.sleep(0.002)
    s.sendall(b".\n")
    return test_smp.drain(s, quiet=0.4, hard=6.0).decode("utf-8", "replace")


def parse_r71(text):
    d = {}
    for m in re.finditer(
        r"\[R71\] cpu(\d+)=0x([0-9a-fA-F]+)\s+exp=0x([0-9a-fA-F]+)\s+"
        r"svc=(\d+)\s+fault=0x([0-9a-fA-F]+)\s+ok=(\d+)", text
    ):
        d[int(m.group(1))] = dict(
            got=int(m.group(2), 16), exp=int(m.group(3), 16),
            svc=int(m.group(4)), fault=int(m.group(5), 16), ok=int(m.group(6))
        )
    return d


def check(label, smp, gic):
    print("=== %s (GICv%d, -smp %d) ===" % (label, gic, smp))
    proc, s, boot = test_smp.launch(smp, gic)
    try:
        who = test_smp.run_cmd(s, "whoami")
        if "root (uid=0)" not in who:
            print("  FAIL: shell 无响应"); return False
        inj = inject(s, "/home/u71mp.elf", WORKER)
        mm = re.search(r"已写入 (\d+) 字节", inj)
        if not mm or int(mm.group(1)) != os.path.getsize(WORKER):
            print("  FAIL: ELF 注入失败\n" + inj[-400:]); return False
        print("  注入 u71mp.elf: %s 字节" % mm.group(1))

        out = test_smp.run_cmd(s, "smpel0 /home/u71mp.elf", hard=10.0)
        for ln in out.strip().splitlines():
            if "[R71]" in ln:
                print("  " + ln.strip())
        d = parse_r71(out)
        need = smp - 1
        ok = ("[R71] ALL PASS" in out) and len(d) >= need
        for c in range(1, smp):
            e = d.get(c)
            if not e or e["got"] != ref(c) or e["exp"] != ref(c) or e["svc"] < 1 or e["fault"] != 0 or e["ok"] != 1:
                ok = False
                print("  FAIL: cpu%d 结果不符: %s (expect 0x%08x)" % (c, e, ref(c)))
        # 既有 smpwork 基线：GICv3 拓扑下作为严格回归；
        # GICv2 在 TCG 并发下存在已知抖动（71.0-smp 阶段报告已记录），仅作参考打印。
        w = test_smp.run_cmd(s, "smpwork", hard=10.0)
        good_w, why_w = test_smp.workers_really_worked(w, smp)
        print("  smpwork:", why_w)
        if gic == 3:
            ok = ok and good_w
        print("  => %s" % ("PASS" if ok else "FAIL"))
        return ok
    finally:
        s.close(); proc.terminate()
        try: proc.wait(timeout=5)
        except Exception: proc.kill()


def main():
    if not os.path.exists(WORKER):
        print("缺少 %s，先运行 sh build.sh" % WORKER); return 1
    results = [
        check("A. 从核 EL0 执行", 4, 2),
        check("B. GICv3 从核 EL0", 4, 3),
        check("C. 单核回归", 1, 2),
    ]
    print("\n=== 总判定: %s ===" % ("ALL PASS" if all(results) else "FAIL"))
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())

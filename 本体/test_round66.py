#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""LoongOS 第六十六轮 66.0-mp · 8 进程上限 + 多层 fork + 页对齐堆判据（TCG）。

本轮相对 63.0-pm 的实质跃迁：
  - proc.h NPROC 4→8、sched.h SCHED_NPROC 4→8、fdtab.h FDT_NOFD 12→32；
  - kernel.c SYS_schedstat 尾部偏移按 SCHED_NPROC*5 动态计算（不再写死 20）；
  - 合作式等待由单一全局 g_wait_ptr/g_waiting 改为每级 wait 的 LIFO 等待栈，
    procexit 按栈顶 pid 匹配父并切到**真正父进程 ppid 的 L3** 写回 status
    （修复多层 fork 时孙退出码丢失、退出回不到父的真实缺陷）；
  - mm.c 新增 mm_alloc_page/mm_free_page 4KB 页对齐单页分配，
    proc_alloc_page 由 kmalloc(8KB) 取对齐页改为直接分配 1 页（堆开销减半），
    8MB 堆可容纳 7 个 1MB 用户窗口的并发子进程；
  - 抢占模式 pid=1 现场在每次 SVC 返回 EL0 前刷新（避免重复 fork 路径）。

判据（不接受串口自报 pass 作唯一依据）：
  - u66mp：独立核对 3 轮父→子→孙退出码（10/11/12、20/21/22）、final_live=0、
    零 EL0 fault、mmstat audit=0；
  - u66preempt8：独立核对 forks_ok=7、live=8、max_pid=8、pid 1..8 均实际轮转
    打印、ctx>=8、expires>=8、yields==0（纯定时器真抢占）；
  - 老程序 u55test / u57proc / u63preempt / u64tick 零扰动。

启动：python3 test_round66.py
"""
import os, sys, re, json, time, hashlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import test_round63 as R63

KERNEL = os.environ.get("R66_KERNEL", os.path.join(HERE, "kernel.elf"))
ELF_MP = os.environ.get("R66_ELF_MP", os.path.join(HERE, "build/u66mp.elf"))
ELF_P8 = os.environ.get("R66_ELF_P8", os.path.join(HERE, "build/u66preempt8.elf"))

RE_KV = re.compile(r"^\[R(66|57|63|64)\] ([A-Za-z0-9_]+)=(.*)$", re.M)


def kvs(t):
    return {k.strip(): v.strip() for _tag, k, v in RE_KV.findall(t)}


def kvi(d, k):
    try:
        v = d.get(k, "")
        return int(v, 0) if v.startswith("0x") else int(v)
    except (ValueError, TypeError, AttributeError):
        return None


def md5(p):
    h = hashlib.md5()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 16), b""):
            h.update(c)
    return h.hexdigest()


def main():
    report = {
        "title": "LoongOS 第六十六轮 66.0-mp 8 进程与多层 fork 判据报告",
        "kernel_md5": md5(KERNEL), "elf_mp_md5": md5(ELF_MP),
        "elf_p8_md5": md5(ELF_P8), "generated": time.strftime("%Y-%m-%d %H:%M:%S"),
    }
    checks = []
    def ck(name, ok, detail=""):
        checks.append({"name": name, "ok": bool(ok), "detail": str(detail)})
        print(("  [OK] " if ok else "  [X ] ") + name + ("" if ok else "   " + str(detail)[:220]))

    R63.KERNEL = KERNEL
    s = R63.Session()
    try:
        boot = s.wait(0, r"LoongOS stage5", 20)
        s.wait(0, re.escape("> "), 20)
        ck("1 内核横幅 + shell 就绪", boot, "未见横幅")

        # 老程序零扰动
        for path, elf, expect in [
            ("/home/u55test", "build/u55test.elf", "程序退出 code=0"),
            ("/home/u57proc", "build/u57proc.elf", "程序退出 code=0"),
            ("/home/u63preempt", "build/u63preempt.elf", "程序退出 code=0"),
            ("/home/u64tick", "build/u64tick.elf", "程序退出 code=0"),
        ]:
            okh, nh, wh = s.paste_elf(path, os.path.join(HERE, elf))
            t, _ = s.collect("run " + path, r"程序退出|用户程序出错", 90)
            ck("老程序 %s 注入一致且零扰动" % os.path.basename(elf),
               okh and expect in t and "用户程序出错" not in t,
               "%d/%d | %s" % (nh, wh, t[-160:]))

        # ---- u66mp：多层 fork + 7 槽串行分配 ----
        okmp, nmp, wmp = s.paste_elf("/home/u66mp", ELF_MP)
        ck("u66mp.elf 注入字节一致", okmp, "%d/%d" % (nmp, wmp))
        tmp, hit_mp = s.collect("run /home/u66mp", r"程序退出|用户程序出错", 90)
        dmp = kvs(tmp)
        report["u66mp"] = dmp
        cs = [kvi(dmp, "child_status_%d" % i) for i in range(3)]
        gs = [kvi(dmp, "grand_status_%d" % i) for i in range(3)]
        # 同名 key 取最后一次：改用按轮次解析原文序列
        cseq = [int(x) for x in re.findall(r"\[R66\] child_status=(\d+)", tmp)]
        gseq = [int(x) for x in re.findall(r"\[R66\] grand_status=(\d+)", tmp)]
        child_pid_seq = [int(x) for x in re.findall(r"\[R66\] child_pid=(\d+)", tmp)]
        grand_pid_seq = [int(x) for x in re.findall(r"\[R66\] grand_pid=(\d+)", tmp)]
        ck("u66mp 体面退出（无 EL0 fault）",
           hit_mp and "程序退出 code=0" in tmp and "用户程序出错" not in tmp, tmp[-200:])
        ck("3 轮父→子→孙三级链都实际执行",
           len(child_pid_seq) == 3 and len(grand_pid_seq) == 3 and
           child_pid_seq == [2, 2, 2] and grand_pid_seq == [3, 3, 3],
           "child=%s grand=%s" % (child_pid_seq, grand_pid_seq))
        ck("孙退出码逐级精确写回（20/21/22）", gseq == [20, 21, 22], str(gseq))
        ck("子退出码逐级精确写回（10/11/12）", cseq == [10, 11, 12], str(cseq))
        ck("多层 fork 后调度视图零残留", kvi(dmp, "final_live") == 0,
           "final_live=%s" % dmp.get("final_live"))

        tmm, _ = s.collect("mmstat", r"> ", 10)
        maudit = re.search(r"audit\s*=\s*(\d+)", tmm)
        mfail = re.search(r"fail=(\d+)", tmm)
        mbad = re.search(r"badfree=(\d+)", tmm)
        ck("多层 fork 后堆账健康（audit=0 fail=0 badfree=0）",
           bool(maudit and mfail and mbad and
                maudit.group(1) == "0" and mfail.group(1) == "0" and mbad.group(1) == "0"),
           tmm[-260:])

        # ---- u66preempt8：8 实体抢占轮转 ----
        okp8, np8, wp8 = s.paste_elf("/home/u66preempt8", ELF_P8)
        ck("u66preempt8.elf 注入字节一致", okp8, "%d/%d" % (np8, wp8))
        tp8, hit_p8 = s.collect("run /home/u66preempt8", r"程序退出|用户程序出错", 150)
        dp8 = kvs(tp8)
        report["u66preempt8"] = dp8
        alive = sorted(set(int(x) for x in re.findall(r"\[R66\] alive pid=(\d+)", tp8)))
        ck("u66preempt8 体面退出（无 EL0 fault）",
           hit_p8 and "程序退出 code=0" in tp8 and "用户程序出错" not in tp8, tp8[-200:])
        ck("7 个子进程全部 fork 成功、无 fork_fail",
           kvi(dp8, "forks_ok") == 7 and "[R66] fork_fail" not in tp8,
           "forks_ok=%s" % dp8.get("forks_ok"))
        ck("8 个调度实体全部实际轮转打印（pid 1..8）",
           alive == list(range(1, 9)) and kvi(dp8, "live") == 8 and kvi(dp8, "max_pid") == 8,
           "alive=%s live=%s max_pid=%s" % (alive, dp8.get("live"), dp8.get("max_pid")))
        ck("纯定时器真抢占（ctx>=8 expires>=8 yields==0）",
           (kvi(dp8, "ctx") or 0) >= 8 and (kvi(dp8, "expires") or 0) >= 8 and
           kvi(dp8, "yields") == 0,
           "ctx=%s expires=%s yields=%s" % (dp8.get("ctx"), dp8.get("expires"), dp8.get("yields")))

        tmm2, _ = s.collect("mmstat", r"> ", 10)
        ck("8 进程并发后堆账健康（audit=0 fail=0 badfree=0）",
           bool(re.search(r"audit\s*=\s*0", tmm2) and
                re.search(r"fail=0", tmm2) and re.search(r"badfree=0", tmm2)),
           tmm2[-260:])
    finally:
        s.close()

    npass = sum(1 for c in checks if c["ok"])
    report["checks"] = checks
    report["passed"] = npass
    report["total"] = len(checks)
    out = os.path.join(HERE, "report_round66.json")
    with open(out, "w", encoding="utf-8") as f:
        json.dump(report, f, ensure_ascii=False, indent=2)
    print("\n66.0-mp 判据：%d/%d 通过；报告 %s" % (npass, len(checks), out))
    return 0 if npass == len(checks) else 1


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""LoongOS 第六十七轮 67.0-sec · 用户态身份与 syscall 鉴权判据（TCG）。

本轮相对 66.0-mp 的实质跃迁：
  - 阶段 5 的 DAC（uid / FM_PRIVATE / can_mutate）此前只在 shell 与 fs 层生效，
    EL0 用户态进程与 fork 子进程完全没有身份字段、syscall 无调用者鉴权；
  - proc.h 每进程增 uid，fork 继承，run_userprog 以 shell 身份初始化 pid=1；
  - svc_dispatch 外包一层：进入按 proc_cur_uid() 注入 fs_setuid，退出恢复 shell_uid；
    open/子进程 read、stat 对 FM_PRIVATE 按身份鉴权，kill 按 uid 限制；
  - 新增 syscall 38~42：getuid / geteuid / setuid / chmod / chown，
    非 root 只能设为自己 uid、不可提权、不可 chown、不可杀 root 进程。

判据（不接受串口自报 pass 作唯一依据）：
  - root 身份跑 u67sec：读私密成功 → setuid(1000) 降权 → 降权后读私密/提权/
    kill/chown 全拒，自己文件可 chmod，fork 子继承 1000 且同样受限；
  - demo 身份跑 u67sec：全程读私密/提权/kill/chown 被拒，自身文件与 fork 继承正常；
  - 老程序 u55test / u57proc / u63preempt / u66mp 零扰动，BSS 余量不回退。

启动：python3 test_round67.py
"""
import os, sys, re, json, time, hashlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import test_round63 as R63

KERNEL = os.environ.get("R67_KERNEL", os.path.join(HERE, "kernel.elf"))
ELF_SEC = os.environ.get("R67_ELF_SEC", os.path.join(HERE, "build/u67sec.elf"))
RE_KV = re.compile(r"^\[R67\] ([A-Za-z0-9_]+)=(.*)$", re.M)


def kvs(t):
    d = {}
    for k, v in RE_KV.findall(t):
        d[k.strip()] = v.strip()
    return d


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
        "title": "LoongOS 第六十七轮 67.0-sec 用户态身份与 syscall 鉴权判据报告",
        "kernel_md5": md5(KERNEL), "elf_sec_md5": md5(ELF_SEC),
        "generated": time.strftime("%Y-%m-%d %H:%M:%S"),
    }
    checks = []
    def ck(name, ok, detail=""):
        checks.append({"name": name, "ok": bool(ok), "detail": str(detail)})
        print(("  [OK] " if ok else "  [X ] ") + name + ("" if ok else "   " + str(detail)[:220]))

    # BSS 预算守卫
    budget = {}
    with open(os.path.join(HERE, "bss_budget.txt"), encoding="utf-8") as f:
        for line in f:
            if "=" in line and not line.startswith("#"):
                k, v = line.strip().split("=", 1)
                budget[k] = int(v, 0)
    ck("1 内核空间预算未回退", budget.get("margin_bytes", 0) >= 299008,  # 70.0-desk2：剪贴板/通知/吸附代码跨 4KB 对齐页
       "margin=%s" % budget.get("margin_bytes"))

    R63.KERNEL = KERNEL
    s = R63.Session()
    try:
        boot = s.wait(0, r"LoongOS stage5", 20)
        s.wait(0, re.escape("> "), 20)
        ck("2 内核横幅 + shell 就绪", boot, "未见横幅")

        # 老程序零扰动
        for idx, (path, elf, expect) in enumerate([
            ("/home/u55test", "build/u55test.elf", "程序退出 code=0"),
            ("/home/u57proc", "build/u57proc.elf", "程序退出 code=0"),
            ("/home/u63preempt", "build/u63preempt.elf", "程序退出 code=0"),
            ("/home/u66mp", "build/u66mp.elf", "程序退出 code=0"),
        ], start=3):
            okh, nh, wh = s.paste_elf(path, os.path.join(HERE, elf))
            t, _ = s.collect("run " + path, r"程序退出|用户程序出错", 90)
            ck("%d 老程序 %s 注入一致且零扰动" % (idx, os.path.basename(elf)),
               okh and expect in t and "用户程序出错" not in t,
               "%d/%d | %s" % (nh, wh, t[-160:]))

        # ---- root 身份跑 u67sec ----
        okh, nh, wh = s.paste_elf("/home/u67sec", ELF_SEC)
        ck("7 u67sec.elf 注入字节一致", okh, "%d/%d" % (nh, wh))
        tr, hit = s.collect("run /home/u67sec", r"程序退出|用户程序出错", 90)
        dr = kvs(tr)
        report["root_run"] = dr
        ck("8 root 身份启动 (uid=0/euid=0)",
           kvi(dr, "start_uid") == 0 and kvi(dr, "start_euid") == 0, dr)
        ck("9 root 可读私密 /etc/shadow（open+stat）",
           kvi(dr, "shadow_root") == 1 and kvi(dr, "stat_shadow_root") == 1, dr)
        ck("10 setuid(1000) 降权成功且 uid 已变",
           kvi(dr, "drop_to_1000") == 0 and kvi(dr, "uid_after_drop") == 1000, dr)
        ck("11 降权后读 /etc/shadow 被拒（open+stat）",
           kvi(dr, "shadow_low") == 0 and kvi(dr, "stat_shadow_low") == 0, dr)
        ck("12 降权后 setuid(0) 提权被拒",
           kvi(dr, "escalate_back") == -1, dr)
        ck("13 跨 uid 信号隔离（root→root 子允许，降权后→root 子拒绝）",
           kvi(dr, "kill_same_uid") == 0 and kvi(dr, "kill_other_uid") == -1 and
           kvi(dr, "root_child_status") == 0, dr)
        ck("14 降权后 chown 被拒",
           kvi(dr, "chown_denied") == -1, dr)
        ck("15 自有文件可建/可 chmod 私密/属主为 1000",
           kvi(dr, "own_create") == 0 and kvi(dr, "own_chmod") == 0 and
           kvi(dr, "own_stat") == 0 and kvi(dr, "own_stat_mode") == 1 and
           kvi(dr, "own_stat_uid") == 1000, dr)
        ck("16 fork 子继承 uid=1000 且受同样约束（同 uid 信号允许）",
           kvi(dr, "child_uid") == 1000 and kvi(dr, "child_euid") == 1000 and
           kvi(dr, "child_shadow") == 0 and kvi(dr, "child_escalate") == -1 and
           kvi(dr, "child_kill") == 0, dr)
        ck("17 wait 回收子退出码 0 + final_uid=1000",
           (kvi(dr, "child_ret") or 0) > 0 and kvi(dr, "child_status") == 0 and
           kvi(dr, "final_uid") == 1000 and hit and "程序退出 code=0" in tr, dr)

        # ---- su demo 身份 ----
        tsu, _ = s.collect("su demo", r"已经是|现在是", 30)
        ck("18 su demo 切换身份成功", "现在是 demo" in tsu, tsu[-160:])
        tw, _ = s.collect("whoami", r"demo|root", 15)
        ck("19 whoami 确认 demo", "demo" in tw, tw[-120:])
        tcat, _ = s.collect("cat /etc/shadow", r"权限|拒绝|root:|noop", 20)
        ck("20 demo 下 shell 读私密文件被拒",
           "root:" not in tcat and ("权限" in tcat or "拒绝" in tcat or "失败" in tcat), tcat[-160:])
        trun, _ = s.collect("run /etc/shadow", r"读文件失败|权限不够|不是 ELF|入口", 20)
        ck("21 demo 下 run /etc/shadow 被拒", "权限不够" in trun, trun[-160:])

        okd, nd, wd = s.paste_elf("/home/demo/u67sec", ELF_SEC)
        ck("22 demo 目录注入 u67sec 一致", okd, "%d/%d" % (nd, wd))
        td, hitd = s.collect("run /home/demo/u67sec", r"程序退出|用户程序出错", 90)
        dd = kvs(td)
        report["demo_run"] = dd
        ck("23 demo 身份启动 uid=1000",
           kvi(dd, "start_uid") == 1000 and kvi(dd, "start_euid") == 1000, dd)
        ck("24 demo 读私密 /etc/shadow 被拒（open+stat）",
           kvi(dd, "shadow_demo") == 0 and kvi(dd, "stat_shadow_low") == 0, dd)
        ck("25 demo setuid(0) 提权被拒且 uid 不变",
           kvi(dd, "escalate") == -1 and kvi(dd, "uid_after_escalate") == 1000, dd)
        ck("26 demo setuid(自身) 允许（Unix 语义）",
           kvi(dd, "setuid_self") == 0, dd)
        ck("27 demo 提权回 root / chown 被拒，同 uid pid=1 信号允许",
           kvi(dd, "escalate_back") == -1 and kvi(dd, "kill_root") == 0 and
           kvi(dd, "chown_denied") == -1, dd)
        ck("28 demo 自有文件建/chmod/属主正确",
           kvi(dd, "own_create") == 0 and kvi(dd, "own_chmod") == 0 and
           kvi(dd, "own_stat") == 0 and kvi(dd, "own_stat_mode") == 1 and
           kvi(dd, "own_stat_uid") == 1000, dd)
        ck("29 demo fork 子继承 1000 且受约束 + wait 回收",
           kvi(dd, "child_uid") == 1000 and kvi(dd, "child_shadow") == 0 and
           kvi(dd, "child_escalate") == -1 and kvi(dd, "child_kill") == 0 and
           (kvi(dd, "child_ret") or 0) > 0 and kvi(dd, "child_status") == 0 and
           kvi(dd, "final_uid") == 1000 and hitd and "程序退出 code=0" in td, dd)

        report["checks"] = checks
        report["passed"] = sum(1 for c in checks if c["ok"])
        report["total"] = len(checks)
        print("\n=== 67.0-sec 判据: %d/%d ===" % (report["passed"], report["total"]))
        with open(os.path.join(HERE, "LoongOS_67.0-sec_测试原始.json"), "w", encoding="utf-8") as f:
            json.dump(report, f, ensure_ascii=False, indent=2)
        return 0 if report["passed"] == report["total"] else 1
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())

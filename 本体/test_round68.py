#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""LoongOS 第六十八轮 68.0-elf · ELF64 加载器硬化与 C 工具链判据（TCG）。

本轮相对 67.0-sec 的实质跃迁：
  - kernel.c 新增统一 elf_validate()：run_userprog / load_elf_current 共用，
    校验 ET_EXEC / EM_AARCH64 / EI_CLASS64 / 小端 / 版本 / phnum 上限 /
    PT_LOAD 页同余、对齐、段不重叠、入口落在可执行段内；失败不写用户区；
  - 新增用户态 C 运行库：user/crt0.S（明确 _start）+ user/liblos.c
    （los_printf 格式化、64KB 静态堆 malloc/calloc/realloc/free、字符串工具）；
  - 新增 tools/los-gcc 一键交叉编译：任意 C 源码 → LoongOS ELF，
    彻底摆脱手写裸 ELF / 手填 -nostdlib 参数。

判据（不接受串口自报 pass 作唯一依据）：
  - 9 种畸形 ELF 逐一注入并 run，核对内核逐条拒跑原因 + shell 存活；
  - u68elf.elf 全部 [R68] 键值（格式化、堆、字符串、文件、fork/uid）；
  - 现场用 tools/los-gcc 新编一个 C 程序并跑通，证明工具链可复用；
  - 老程序零扰动，BSS 预算不回退。

启动：python3 test_round68.py
"""
import os, sys, re, json, time, struct, hashlib, subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import test_round63 as R63

KERNEL = os.environ.get("R68_KERNEL", os.path.join(HERE, "kernel.elf"))
ELF_APP = os.environ.get("R68_ELF_APP", os.path.join(HERE, "build/u68elf.elf"))
RE_KV = re.compile(r"^\[R68\] ([A-Za-z0-9_]+)=(.*)$", re.M)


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


def make_bad_elfs(base):
    """从合法 ELF 派生 9 种畸形 ELF，返回 [(名字, 字节, 期望拒跑原因)]。"""
    raw = bytearray(open(base, "rb").read())
    phoff = struct.unpack_from("<Q", raw, 32)[0]
    phentsize = struct.unpack_from("<H", raw, 54)[0]
    entry = struct.unpack_from("<Q", raw, 24)[0]
    ph0 = phoff
    ph1 = phoff + phentsize
    vaddr0 = struct.unpack_from("<Q", raw, ph0 + 16)[0]
    vaddr1 = struct.unpack_from("<Q", raw, ph1 + 16)[0]
    hint = "ELF 头不合法"
    out = []

    def variant(name, expect, fn):
        b = bytearray(raw)
        fn(b)
        out.append((name, bytes(b), expect))

    variant("bad_magic", "不是 ELF 文件", lambda b: b.__setitem__(0, 0x00))
    variant("bad_class", hint, lambda b: b.__setitem__(4, 1))
    variant("bad_type", hint, lambda b: struct.pack_into("<H", b, 16, 3))
    variant("bad_machine", hint, lambda b: struct.pack_into("<H", b, 18, 62))
    variant("bad_phnum", "ELF 程序头越界", lambda b: struct.pack_into("<H", b, 56, 64))
    variant("bad_align", "段对齐不合法",
            lambda b: struct.pack_into("<Q", b, ph1 + 48, 512))
    variant("bad_congruent", "段 vaddr/offset 页不同余",
            lambda b: struct.pack_into("<Q", b, ph1 + 8,
                                       struct.unpack_from("<Q", b, ph1 + 8)[0] + 0x100))
    def make_overlap(b):
        struct.pack_into("<Q", b, ph1 + 16, vaddr0)
        struct.pack_into("<Q", b, ph1 + 8, 0)   # 同步 offset 保持页同余
    variant("bad_overlap", "PT_LOAD 段重叠", make_overlap)
    variant("bad_entry", "入口不在可执行段",
            lambda b: struct.pack_into("<Q", b, 24, vaddr1))
    return out


def write_tmp(p, data):
    with open(p, "wb") as f:
        f.write(data)
    return p


def main():
    report = {
        "title": "LoongOS 第六十八轮 68.0-elf ELF64 硬化与 C 工具链判据报告",
        "kernel_md5": md5(KERNEL), "elf_app_md5": md5(ELF_APP),
        "generated": time.strftime("%Y-%m-%d %H:%M:%S"),
    }
    checks = []
    def ck(name, ok, detail=""):
        checks.append({"name": name, "ok": bool(ok), "detail": str(detail)})
        print(("  [OK] " if ok else "  [X ] ") + name + ("" if ok else "   " + str(detail)[:220]))

    budget = {}
    with open(os.path.join(HERE, "bss_budget.txt"), encoding="utf-8") as f:
        for line in f:
            if "=" in line and not line.startswith("#"):
                k, v = line.strip().split("=", 1)
                budget[k] = int(v, 0)
    ck("1 内核空间预算未回退", budget.get("margin_bytes", 0) >= 299008,  # 70.0-desk2：剪贴板/通知/吸附代码跨 4KB 对齐页
       "margin=%s" % budget.get("margin_bytes"))
    ck("2 los-gcc 工具链存在且可执行", os.access(os.path.join(HERE, "tools/los-gcc"), os.X_OK))

    # 现场用 los-gcc 编译一个全新 C 程序，验证工具链可复用
    custom_c = "/tmp/u68_custom.c"
    custom_elf = "/tmp/u68_custom.elf"
    with open(custom_c, "w", encoding="utf-8") as f:
        f.write('#include "loslib.h"\n'
                'int main(void){ char *p = los_malloc(32); los_strcpy(p,"C-TOOLCHAIN");\n'
                '  los_printf("[R68] custom=%s:%d\\n", p, los_atoi("7"));\n'
                '  los_free(p); return 0; }\n')
    r = subprocess.run([os.path.join(HERE, "tools/los-gcc"), custom_c, custom_elf],
                       capture_output=True, text=True)
    ck("3 tools/los-gcc 现场编译新 C 源码成功", r.returncode == 0 and os.path.exists(custom_elf),
       (r.stderr or "")[-200:])

    R63.KERNEL = KERNEL
    s = R63.Session()
    try:
        boot = s.wait(0, r"LoongOS stage5", 20)
        s.wait(0, re.escape("> "), 20)
        ck("4 内核横幅 + shell 就绪", boot, "未见横幅")

        # 老程序零扰动
        for idx, (path, elf, expect) in enumerate([
            ("/home/u55test", "build/u55test.elf", "程序退出 code=0"),
            ("/home/u66mp", "build/u66mp.elf", "程序退出 code=0"),
            ("/home/u67sec", "build/u67sec.elf", "程序退出 code=0"),
        ], start=5):
            okh, nh, wh = s.paste_elf(path, os.path.join(HERE, elf))
            t, _ = s.collect("run " + path, r"程序退出|用户程序出错", 90)
            ck("%d 老程序 %s 注入一致且零扰动" % (idx, os.path.basename(elf)),
               okh and expect in t and "用户程序出错" not in t,
               "%d/%d | %s" % (nh, wh, t[-160:]))

        # ---- 9 种畸形 ELF 拒绝 ----
        bads = make_bad_elfs(ELF_APP)
        for idx, (name, data, expect) in enumerate(bads, start=8):
            p = write_tmp("/tmp/%s.elf" % name, data)
            okh, nh, wh = s.paste_elf("/home/" + name, p)
            t, _ = s.collect("run /home/" + name,
                             r"拒跑|不是 ELF 文件|ELF 头不合法|ELF 程序头越界", 30)
            talive, _ = s.collect("echo alive", r"alive", 10)
            ck("%d 畸形 ELF %s 被拒（%s）且 shell 存活" % (idx, name, expect),
               okh and expect in t and "用户程序出错" not in t and "alive" in talive,
               "%d/%d | %s" % (nh, wh, t[-160:]))

        # ---- u68elf：C 工具链完整判据 ----
        okh, nh, wh = s.paste_elf("/home/u68elf", ELF_APP)
        ck("17 u68elf.elf 注入字节一致", okh, "%d/%d" % (nh, wh))
        tu, hit = s.collect("run /home/u68elf", r"程序退出|用户程序出错", 90)
        du = kvs(tu)
        report["u68_run"] = du
        ck("18 los_printf 格式化（%s/%d/%u/%x/%c/%%）",
           "[R68] fmt=ok:-42:42:1a:Z:%" in tu and kvi(du, "fmt_ok") == 1, tu[-280:])
        ck("19 静态堆 malloc/calloc/realloc/free 全通过",
           kvi(du, "heap_ok") == 1, du)
        ck("20 字符串工具 strcpy/strcmp/memcpy/memset/atoi",
           kvi(du, "str_ok") == 1 and kvi(du, "atoi") == -123, du)
        ck("21 POSIX 文件读 /home/readme.txt",
           (kvi(du, "file_read") or 0) > 0, du)
        ck("22 crt0 入口 + argc/argv 正确",
           kvi(du, "argc") == 1, du)
        ck("23 fork/wait 与 uid=0 继承正常",
           kvi(du, "child_uid") == 0 and (kvi(du, "child_ret") or 0) > 0 and
           kvi(du, "child_status") == 0 and kvi(du, "done") == 1 and
           hit and "程序退出 code=0" in tu, du)

        # ---- 现场编译的 C 程序 ----
        okc, nc, wc = s.paste_elf("/home/u68custom", custom_elf)
        tc, hitc = s.collect("run /home/u68custom", r"程序退出|用户程序出错", 90)
        ck("24 los-gcc 现场编译的 C 程序实机跑通",
           okc and "[R68] custom=C-TOOLCHAIN:7" in tc and
           hitc and "程序退出 code=0" in tc, "%d/%d | %s" % (nc, wc, tc[-200:]))

        report["checks"] = checks
        report["passed"] = sum(1 for c in checks if c["ok"])
        report["total"] = len(checks)
        print("\n=== 68.0-elf 判据: %d/%d ===" % (report["passed"], report["total"]))
        with open(os.path.join(HERE, "LoongOS_68.0-elf_测试原始.json"), "w", encoding="utf-8") as f:
            json.dump(report, f, ensure_ascii=False, indent=2)
        return 0 if report["passed"] == report["total"] else 1
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())

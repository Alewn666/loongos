#!/usr/bin/env python3
"""inflate 宿主回归：Python zlib 生成各种 DEFLATE/gzip/zlib 流 → test_inflate_host 逐字节比对。

覆盖：
  - stored / fixed / dynamic Huffman（压缩级别 0/1/6/9 + Z_FIXED / Z_HUFFMAN_ONLY）
  - 空数据、短串、重复数据、随机不可压缩数据、中文 HTML、512KB 大页
  - 输出截断（dstcap 小于真实长度）→ 返回 TRUNC 且已写前缀逐字节一致
  - gzip 多 member 拼接
  - 坏数据：篡改 CRC / 截断流 / 错 magic / 非 gzip 数据 → ERR
"""
import gzip
import os
import random
import subprocess
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "inflate.c")
TEST = os.path.join(HERE, "test_inflate_host.c")
BIN = "/tmp/test_inflate_host"

pass_n = [0]
fail_n = [0]


def check(name, cond, detail=""):
    if cond:
        pass_n[0] += 1
        print("  [PASS] %s" % name)
    else:
        fail_n[0] += 1
        print("  [FAIL] %s  %s" % (name, detail))


def run(mode, blob, cap=None):
    with tempfile.NamedTemporaryFile(delete=False) as fi:
        fi.write(blob)
        ip = fi.name
    op = "/tmp/ti_out.bin"
    try:
        cmd = [BIN, mode, ip, op]
        if cap is not None:
            cmd.append(str(cap))
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        out = b""
        if os.path.exists(op):
            out = open(op, "rb").read()
        return r.returncode, out
    finally:
        for p in (ip, op):
            try:
                os.unlink(p)
            except OSError:
                pass


def datas():
    rnd = random.Random(20261226)
    return [
        ("empty", b""),
        ("one", b"a"),
        ("short", b"hello loongos"),
        ("repeat-10k", (b"LoongOS 71.0-smp \xe7\x81\xb5\xe7\x8f\x91" * 400)),
        ("repeat-200k", b"A" * 200000),
        ("random-30k", bytes(rnd.randrange(256) for _ in range(30000))),
        ("random-2k", bytes(rnd.randrange(256) for _ in range(2048))),
        ("html-zh", (u"<!doctype html><html><body><h1>灵珑系统</h1>" + u"<p>从第一行启动代码开始，写到桌面。</p>" * 800 + u"</body></html>").encode()),
        ("big-512k", (b"0123456789abcdef" * 32768)),
    ]


def main():
    r = subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-Wextra", "-O2", "-I", HERE,
                        TEST, SRC, "-o", BIN], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        print(r.stdout.decode())
        print("编译失败")
        return 1

    for name, data in datas():
        co = zlib.compressobj(6, zlib.DEFLATED, -15)
        raw_def = co.compress(data) + co.flush()
        co = zlib.compressobj(0, zlib.DEFLATED, -15)
        raw_stored = co.compress(data) + co.flush()
        co = zlib.compressobj(6, zlib.DEFLATED, -15, 8, zlib.Z_FIXED)
        raw_fixed = co.compress(data) + co.flush()
        co = zlib.compressobj(9, zlib.DEFLATED, -15, 8, zlib.Z_HUFFMAN_ONLY)
        raw_huff = co.compress(data) + co.flush()
        combos = [
            ("gzip-l6", "gzip", gzip.compress(data, 6)),
            ("gzip-l1", "gzip", gzip.compress(data, 1)),
            ("gzip-l9", "gzip", gzip.compress(data, 9)),
            ("zlib-l6", "zlib", zlib.compress(data, 6)),
            ("deflate-l6", "deflate", raw_def),
            ("deflate-stored", "deflate", raw_stored),
            ("deflate-fixed", "deflate", raw_fixed),
            ("deflate-huffonly", "deflate", raw_huff),
        ]
        for tag, mode, blob in combos:
            code, out = run(mode, blob)
            ok = (code == 0 and out == data)
            check("%s %s (%dB -> %dB)" % (name, tag, len(data), len(blob)), ok,
                  "code=%d outlen=%d" % (code, len(out)))

    # 截断输出：dstcap 小于真实长度
    data = (b"LoongOS inflate trunc test \xe7\x81\xb5\xe7\x8f\x91" * 500)
    blob = gzip.compress(data, 6)
    for cap in (1, 100, len(data) - 1):
        code, out = run("gzip", blob, cap)
        check("trunc cap=%d" % cap, code == 2 and out == data[:cap], "code=%d got=%d" % (code, len(out)))

    # gzip 多 member
    a, b = b"member-one-" * 20, b"member-two-" * 30
    code, out = run("gzip", gzip.compress(a) + gzip.compress(b))
    check("gzip multi-member", code == 0 and out == a + b, "code=%d" % code)

    # 坏数据
    good = gzip.compress(b"hello corrupt world" * 10)
    bad_crc = bytearray(good); bad_crc[-5] ^= 0xFF
    code, _ = run("gzip", bytes(bad_crc))
    check("gzip bad crc -> ERR", code == 1, "code=%d" % code)
    code, _ = run("gzip", good[:-10])
    check("gzip truncated -> ERR", code == 1, "code=%d" % code)
    code, _ = run("gzip", b"not a gzip stream at all")
    check("gzip bad magic -> ERR", code == 1, "code=%d" % code)
    code, _ = run("deflate", b"\xff\xff\xff\xff\xff\xff")
    check("deflate garbage -> ERR", code == 1, "code=%d" % code)
    code, _ = run("zlib", b"\x78\x9c\x00")
    check("zlib short -> ERR", code == 1, "code=%d" % code)

    print("== inflate: %d PASS / %d FAIL ==" % (pass_n[0], fail_n[0]))
    return 0 if fail_n[0] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""16x16 4bpp 灰度中文字库生成器（思源黑体 Source Han Sans SC）。

60.0-W：字库从 1bpp 点阵升级为 4bpp（16 级灰阶）。裸机里没有矢量栅格化器，
所以在构建期用 FreeType 把字体渲染成位图。选思源黑体（Source Han Sans）是因为
它 16px 下笔画粗细均匀、横竖收笔干净，同一句话的"糊"比 DroidSansFallback
的 16px 二值化少很多；再叠 4bpp 灰度边缘，屏幕上才像黑体而不是像素块。

存储格式（每个字形 16 行 × 8 字节 = 128 字节）：
    每字节两个像素，高 4 位是左像素、低 4 位是右像素；
    alpha 0 = 完全透明，15 = 完全不透明。

用法（在本体/ 目录）：
    python3 tools/gen_font.py --font /path/SourceHanSansSC-Regular.otf  # 全量重建
    python3 tools/gen_font.py --check                                   # 检查 EXTRA 缺字
    python3 tools/gen_font.py                                           # 只补 EXTRA 缺字

字体许可：Source Han Sans 采用 SIL Open Font License 1.1，可随系统分发；
本仓库只提交渲染后的点阵（不含字体文件本身）。
"""
import os
import re
import sys

import freetype

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
OUT = os.path.join(ROOT, "font_cjk.h")

# 主字体（思源黑体 SC Regular）。沙箱里放在 /tmp/shs；CI/其他机器用 --font 指定。
DEFAULT_FONTS = [
    "/tmp/shs/shs.otf",
    "/tmp/shs/SourceHanSansSC-Regular.otf",
    "/usr/share/fonts/opentype/source-han-sans/SourceHanSansSC-Regular.otf",
]
# 思源黑体缺字时的兜底（Noto Sans CJK SC 与思源黑体同源同形，仅品牌名不同）
FALLBACK = ("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 2)

SIZE = 16
BASE_Y = 15          # 基线所在行（行号 0..15）
TARGET = freetype.FT_LOAD_RENDER | freetype.FT_LOAD_TARGET_LIGHT

# 需要新增显示的字。改中文 App 字符串后，把新出现的字加到这里再跑一次。
EXTRA = "乐书云划墙壁帮拖搜桌欢池浏焦牙称稿红纪纸络绿聚蓝览议迎邮音黄龙周愉祝钮年拽藏南添车销售享亮仓付击办包团均夹悬捷擎渲烧研角±“”−★♡⤢《》业丸乎乘九乱仿休伸似侥僵兵冻凶刀创剧副勉勘匀北升卸句叶吐吧呈员咬哑哨圆垂壳央奏契孔害富察尚尤山幅幸幽廓弄弯彩彻彼御怎恐恶悄悔感扁托扣扰承抑抖抠抬抽拔拦挖援摆摊摘撑撕擦敏救敛散晕智材杜柔梯横橙歪母毒毛毫气水治泡派浅浪浮海淡混渐滑滞漂激灯烈热熟玻璃甩申痕百益盒盾眉瞬矛社突窄竖笑策箭篓精糊紫繁纳绑绽缀缘罗罢罩耦胖脆脸舍航英苹药虽衰裂裕裹观讯论评诉豁货贯贵赌赞跃轨轻较辅辨迁迹逆透遮邀采金钝钩钳铁银铺锚闪阅阈阱阳阴陷隐露青顿颗颜额饰驻骤齿" \
        "卫夜守延张昨漫箱芯草迟思灰暗松" \
        "七例健偷偿八及坐堆展座康弱情懂扩拉捕旋既旦替灌熔熵监累色获详象软遇钉雅靶领鼠" \
        "借友圈客朋玲群聊钥" \
        "将星英衡辨迁颗骨"


def parse_old():
    """从现有 font_cjk.h 解析出 {码点: 位图字节}。
    增量补字必须保留旧位图——只拿码点列表会让 setdefault 填成全零，
    屏幕上所有已有汉字会集体消失（60.0-W 实测踩到）。"""
    txt = open(OUT, "r", encoding="utf-8").read()
    d = {}
    for m in re.finditer(r"\{ (0x[0-9A-Fa-f]+), \{(.*?)\} \},", txt, re.S):
        vals = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(2))]
        if len(vals) == 128:
            d[int(m.group(1), 16)] = bytes(vals)
    return d


def load_faces(font_path):
    faces = []
    for p in ([font_path] if font_path else DEFAULT_FONTS):
        if p and os.path.exists(p):
            try:
                faces.append((freetype.Face(p), os.path.basename(p)))
                print("[font] 主字体 %s" % p)
                break
            except Exception as e:                    # 文件损坏/截断
                print("[font] 跳过 %s：%s" % (p, e))
    p, idx = FALLBACK
    if os.path.exists(p):
        faces.append((freetype.Face(p, index=idx), "NotoSansCJK-Regular.ttc#%d" % idx))
    if not faces:
        raise SystemExit("找不到可用的思源黑体；用 --font 指定 OTF 路径")
    for f, _ in faces:
        f.set_pixel_sizes(0, SIZE)
    return faces


def render(cp, faces):
    """渲染一个码点为 16x16 4bpp（128 字节）。返回 (bytes, 来源字体名, 是否缺字)。"""
    for face, name in faces:
        if face.get_char_index(cp) == 0:
            continue
        face.load_char(chr(cp), TARGET)
        g = face.glyph
        bm = g.bitmap
        ox = g.bitmap_left
        oy = BASE_Y - g.bitmap_top
        if oy + bm.rows > SIZE:                       # 底部优先：宁可裁上沿
            oy = SIZE - bm.rows
        if oy < 0:
            oy = 0
        buf = bytearray(128)
        for y in range(bm.rows):
            yy = oy + y
            if not (0 <= yy < SIZE):
                continue
            for x in range(bm.width):
                xx = ox + x
                if not (0 <= xx < SIZE):
                    continue
                v = bm.buffer[y * bm.pitch + x]
                a = (v * 15 + 127) // 255             # 0..255 → 0..15 四舍五入
                if a <= 0:
                    continue
                i = yy * 8 + (xx >> 1)
                if xx & 1:
                    buf[i] = (buf[i] & 0xF0) | a
                else:
                    buf[i] = (buf[i] & 0x0F) | (a << 4)
        return bytes(buf), name, False
    return bytes(128), "-", True                      # 全字体都没有：空框由渲染层画


def write(d, src_names):
    empty = sum(1 for b in d.values() if not any(b))
    if len(d) > 50 and empty > len(d) // 2:
        raise SystemExit("[gen] 拒绝写入：%d/%d 字形为空（疑似丢了旧位图）" % (empty, len(d)))
    allcp = sorted(d)
    lines = [
        "/* 自动生成：CJK 16x16 4bpp 灰度字库，取自思源黑体 Source Han Sans SC Regular。",
        "   思源黑体采用 SIL Open Font License 1.1；本文件只含渲染后的点阵，不含字体文件。",
        "   收录内核源码里实际用到的 %d 个非 ASCII 字符。" % len(allcp),
        "   每个字形 128 字节：16 行 x 8 字节，每字节两像素（高 4 位在左），0=透明 15=实心。",
        "   生成器：tools/gen_font.py（改了中文字符串要重跑它再重编译）。别手改。 */",
        "#ifndef LOONGOS_FONTCJK_H", "#define LOONGOS_FONTCJK_H", "",
        "#define CJK_W 16", "#define CJK_H 16", "#define CJK_BPP 4",
        "#define CJK_COUNT %d" % len(allcp), "",
        "typedef struct { unsigned int cp; unsigned char bmp[128]; } cjk_glyph;", "",
        "static const cjk_glyph font_cjk[CJK_COUNT] = {",
    ]
    for cp in allcp:
        b = d[cp]
        rows = []
        for r in range(16):
            rows.append(", ".join("0x%02X" % v for v in b[r * 8:(r + 1) * 8]))
        lines.append("    { 0x%04X, {\n        %s\n    } }," % (cp, ",\n        ".join(rows)))
    lines += ["};", "", "#endif /* LOONGOS_FONTCJK_H */", ""]
    open(OUT, "w", encoding="utf-8").write("\n".join(lines))
    print("[gen] 已写 %s：%d 字形，%d 字节位图" % (OUT, len(allcp), len(allcp) * 128))
    if src_names:
        print("[gen] 字形来源：%s" % ", ".join(sorted(src_names)))


def main():
    args = sys.argv[1:]
    font_path = None
    if "--font" in args:
        i = args.index("--font")
        font_path = args[i + 1]

    faces = load_faces(font_path)
    old = parse_old()

    if "--check" in args:
        missing = sorted(set(ord(c) for c in EXTRA) - set(old))
        print("[check] 字库=%d 字，EXTRA 缺失=%d: %s" %
              (len(old), len(missing), " ".join("U+%04X(%s)" % (c, chr(c)) for c in missing)))
        sys.exit(1 if missing else 0)

    full = "--font" in args or "--all" in args
    targets = sorted(old.keys()) if full else sorted(set(ord(c) for c in EXTRA) - set(old))
    if not targets:
        print("[gen] EXTRA 全部已入库，无需改动（%d 字形）" % len(old))
        return

    d, srcs, absent = dict(old), set(), []
    for n, cp in enumerate(targets):
        b, name, miss = render(cp, faces)
        d[cp] = b
        if miss:
            absent.append(cp)
        else:
            srcs.add(name)
        if (n + 1) % 100 == 0:
            print("       ... %d/%d" % (n + 1, len(targets)))
    if absent:
        print("[gen] 缺字（字体里没有，渲染为空）：%s" %
              " ".join("U+%04X" % c for c in absent))
    write(d, srcs)


if __name__ == "__main__":
    main()

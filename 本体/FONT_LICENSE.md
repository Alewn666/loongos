# 字体许可与来源

`font_cjk.h` 是 **思源黑体（Source Han Sans SC Regular）** 的 16×16 4bpp 点阵化产物，
由 `tools/gen_font.py` 在构建期用 FreeType 渲染生成。

| 项目 | 内容 |
|---|---|
| 字体 | Source Han Sans SC Regular（思源黑体 简体中文 常规体） |
| 版权 | Copyright 2014-2021 Adobe (http://www.adobe.com/), with Reserved Font Name 'Source'. |
| 许可 | SIL Open Font License, Version 1.1 |
| 上游 | https://github.com/adobe-fonts/source-han-sans |

## 我们怎么用它

- 仓库里**不包含** OTF/TTF 字体文件，只提交渲染后的点阵位图（`font_cjk.h`，966 字形 × 128 字节）。
- 渲染参数：ppem 16、`FT_LOAD_TARGET_LIGHT`、4bpp 量化（alpha 0..15）。
- 缺字兜底：`Noto Sans CJK SC`（与思源黑体同源同形，仅品牌名不同）。本仓库 966 个码点
  全部由思源黑体直接渲染，未触发兜底。

## OFL 1.1 要点

1. 允许使用、复制、合并、修改、再分发字体及其衍生作品（含点阵化位图）。
2. 再分发时必须保留上述版权声明与本许可声明。
3. 不得单独出售字体本身。
4. 不得在修改版中使用 Reserved Font Name `Source`（本仓库不分发字体文件，
   点阵数据作为内核只读数据随系统一起分发）。
5. 完整许可文本见上游仓库 `LICENSE.txt`：
   https://github.com/adobe-fonts/source-han-sans/blob/master/LICENSE.txt

## 重新生成

```sh
# 需要先拿到 SourceHanSansSC-Regular.otf（约 16MB）
python3 tools/gen_font.py --font /path/to/SourceHanSansSC-Regular.otf   # 全量重建
python3 tools/gen_font.py --check                                       # 检查源码新增中文是否入库
```

`gen_font.py` 只依赖 `freetype-py`（宿主侧工具，不进内核）。

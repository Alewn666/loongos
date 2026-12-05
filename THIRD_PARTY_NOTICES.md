# 第三方组件声明 · Third-Party Notices

LoongOS（玲珑）本仓库公开的代码按 MIT 许可发布。完整源码包以及启用聊天 / TLS 的构建产物中另含下列第三方组件，各自适用其原始许可证。本文件用于保留这些组件的署名与许可信息。

---

## 1. Mbed TLS 2.28.8

- **用途**：`chat_app_src`（聊天与 TLS 客户端）的 TLS 握手、证书解析与校验。以源码形式编译链接，不修改其公开接口。
- **许可证**：上游为 **Apache-2.0 或 GPL-2.0-or-later** 双许可，本项目选择 **Apache-2.0**。
- **版权**：Copyright (C) 2006-2024, ARM Limited, All Rights Reserved；以及 Mbed TLS 贡献者。
- **分发说明**：源码包内 `third_party_mbedtls/LICENSE` 为上游原始许可证文件，需随任何再分发完整保留；如构建产物中包含 Mbed TLS，也应在随附文档中保留本段署名。
- **上游**：<https://github.com/Mbed-TLS/mbedtls>

> 本仓库（GitHub 公开部分）不包含 Mbed TLS 源码。若你只取本仓库代码自行构建内核，不会引入该组件。

---

## 2. Ubuntu Font Family

- **用途**：仅用于官网前端页面排版（`assets/fonts/*.woff2`），不进入 ISO，不参与系统构建。
- **许可证**：**Ubuntu Font Licence 1.0**（允许商用、修改与再分发，再分发时需附许可证与版权声明）。
- **版权**：Copyright 2010-2011 Canonical Ltd.；部分字形由 Dalton Maag Ltd. 设计。
- **分发说明**：官网静态资源目录内附 `LICENSE.txt`，与字体文件一同分发，字体文件未做修改。
- **许可证全文**：<https://ubuntu.com/legal/font-licence>

---

## 3. 未使用的第三方素材

- 系统界面、图标、壁纸、字体点阵（`font8x16.h` / `font_cjk.h`）与宣传素材均为本项目自绘或自行生成；ISO 内不含第三方字体文件。
- 未使用任何第三方操作系统的商标、图标、界面截图或主题资源。
- 项目名称与龙芯中科（Loongson）、统信软件（UOS / deepin）、Canonical（Ubuntu）无关，未获其授权，也不代表其立场。

---

如发现遗漏的第三方组件，请通过仓库 Issue 指出，会尽快补充署名。

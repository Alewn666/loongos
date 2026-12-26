# HTTPS / TLS 1.2 支持 · 阶段报告（2026-12-26）

## 目标与范围

为 Safari 浏览器与 `wget` 下载补齐 `https://host[:port]/path`，要求与 HTTP 共用 URL 解析、相对链接、重定向、Host 头和下载路径，并在传输层做标准 TLS 握手与 X.509 证书链验证，而不是「跳过证书校验的伪 HTTPS」。

涉及模块：

- 新增 `tls/`：`mbedTLS 3.6.4` 精简裸机库（213 个文件、5.9 MB，含头文件与 48 个编译单元）、`tls_config.h`、`tls_port.h/c`、`tls_api.h/c`、`certs/root_ca.h`。
- `build.sh`：新增 `build/libloongtls.a` 归档（`-Os` 编译，链接于 `$OBJS` 之后、Rust 静态库之前）；全局 `CFLAGS` 加 `-Itls`。
- `browser.c` / `browser.h`：`struct br_url` 新增 `https`；统一 `b_net_connect/send/recv/close`；新增 `BR_E_TLS=7`。
- `macdesktop.c`：错误页文案 `7`、地址栏占位文案与注释更新。
- `test_browser.py`：起双 TLS 1.2 服务器（可信 CA / 未信任 CA）、`b64in /home/ca.pem` 注入、7 项 HTTPS 判据。

## 实现要点

| 层次 | 做法 |
|---|---|
| 库裁剪 | 仅 TLS 1.2 客户端：ECDHE_RSA / ECDHE_ECDSA、P-256、AES-GCM/CCM/ChaCha20-Poly1305、SHA1/256/384/512、RSA、X.509/PEM；禁用 TLS 1.3/PSA/文件 IO/时间/调试/错误字符串；`MBEDTLS_AES_ROM_TABLES` 把 AES 表放 `.rodata` |
| 内存 | mbedTLS `calloc/free` 宏直连 `kzalloc/kfree`（8MB 堆，不占 `.bss` 预算）；`mbedtls_ssl_context/config`、DRBG、entropy、CA 链全部堆分配，`.bss` 仅一个指针与若干 int 计数 |
| 平台补齐 | `tls/tls_port.c` 实现 `strchr/strstr/inet_pton(AF_INET)` 与 `__memcpy_chk/__memset_chk/__memmove_chk/__explicit_bzero_chk`；补 `rsa_alt_helpers.c` |
| 熵源 | 优先探测 modern `virtio-rng-pci`（ECAM + virtqueue 0 读 64B 硬件随机数），不占 BSS；无该设备时回退 `cntpct_el0` + 地址 + 调用序列混合 |
| 证书信任 | 内嵌 13 个主流 RSA 根 CA（ISRG Root X1、DigiCert Global Root G2 / TLS RSA4096 Root G5 / Trusted Root G4、GTS Root R1、GlobalSign Root R6、Amazon Root CA 1、COMODO RSA、USERTrust RSA、Sectigo R46、CFCA EV ROOT、TrustAsia G3、IdenTrust Commercial Root CA 1）；`loongos_tls_init()` 追加 `/home/ca.pem`（经 `fs_readfile` 读 RAM 盘） |
| 握手验证 | `MBEDTLS_SSL_VERIFY_REQUIRED` + `mbedtls_ssl_set_hostname()`；验证失败返回 `TLS_E_VERIFY` → `BR_E_TLS(7)`，不重试；成功/失败计入 `g_tls_handshakes/verified_ok/verify_failures` |
| BIO | `bio_send` 按 `TCP_MSS=1460` 循环调用 `tcp_send`；`bio_recv` 调用 `tcp_recv`，`WANT_READ` 在总 deadline 内重试；握手总超时 8s |
| 构建体积 | mbedTLS 以 `-Os` 编译；`.text` 从 462.2 KB → 580.9 KB，`.rodata` 从 188.1 KB → 226.3 KB，`.data` 182.2 KB；内核上界余量 **20.0 KB（20,480 B）充裕 OK**（`bss_budget.txt` 已更新） |

## 回归验收（均在最新 `kernel.elf` 上实跑）

- `test_browser.py`：**53/53 通过**（原 46 项 + 7 项 HTTPS）
  - 注入 `/home/ca.pem` 可信根；`https://127.0.0.1:<port>/https/secure` 握手与证书验证通过（`err=0`、`st=200`、`hs=1`、`ca=14`、标题 `HTTPS SECURE`、真实像素）
  - 点击相对链接沿用加密连接（`HTTPS NEXT`、`hs=2`）
  - HTTPS 302 重定向、HTTPS `Host` 头带端口
  - HTTPS 二进制下载完整落盘（`status=1`、`size=4096`、`hs` 递增）
  - 未信任 CA 的第二个 HTTPS 服务严格拒绝（`err=7`、`verify_failures=1`）
- `sh check.sh -l 0`：PASS（构建 + 三道守卫）
- `test_behavior.py --compare golden_behavior.txt`：逐字一致（启动日志 + 29 条命令输出）
- `test_boot_desktop.py` 3/3、`test_desktop_u.py` 25/25、`test_resolution.py` 11/11、`test_desktop_apps.py` 22/22、`test_mousecal.py`、`test_framebuffer.py`、`test_iso_boot.py` 12/12 全过
- 内核余量：**20.0 KB（20,480 B）充裕 OK**
- 构建产物：`iso/loongos.iso` → `iso/LoongOS-71.0-smp.iso`，**28,125,184 字节**，MD5 `0a0f9247740da00e6184ca5c93a2366a`

## 诚实边界（本轮未做）

1. **仅 TLS 1.2**：未启用 TLS 1.3 / 0-RTT / 会话票据；mbedTLS 3.6 的 TLS 1.3 依赖 PSA Crypto 抽象，体积会突破当前 20KB 空间余量。
2. **不校验证书有效期与撤销**：内核未启用 `MBEDTLS_HAVE_TIME`，X.509 验证覆盖签名链与主机名，但不检查 notBefore/notAfter，也不做 CRL/OCSP。
3. **根 CA 覆盖有限**：内嵌 13 个主流 RSA 根，覆盖 Let's Encrypt / DigiCert / Google / Amazon / GlobalSign / Sectigo / 国内常用 CA；其余站点需把对应根 PEM 放到 `/home/ca.pem`。
4. **同步阻塞**：TLS 握手与收发仍发生在桌面事件循环内，慢站点会冻结桌面；单次 `tcp_recv` 超时 800ms，超慢响应可能被截断。
5. **熵源强度**：带 `-device virtio-rng-pci` 时为真硬件随机数；否则回退到单调计数器混合，非密码学安全，仅适合教学与测试环境。
6. **公网连通性**：本沙箱 QEMU SLIRP 无法直连公网 443（实测 `https://example.com/` 在 TCP 连接阶段即失败，`g_browser_err=3`），因此公网真站验证未能完成；HTTPS 全链路已由本地双 TLS 1.2 服务器 + 自签 CA 端到端验证。
7. 既有边界不变：不支持 JS/CSS/gzip/chunked/IME；HTML 折行按固定 99 字节；目录 64 项、下载面板前 6 项；本地下载不走 `/proc` 等 VFS 伪文件。

## 同步状态

- 源码树（含 `tls/` 全部文件）、报告、测试手册、`README.md`、`bss_budget.txt` 与唯一发布 ISO 同步至 NAS `loongos/`；`loongos/iso/` 仅保留 `LoongOS-71.0-smp.iso`。
- 本轮改动原子提交到 GitHub `Alewn666/loongos` `main`（`本体/` 目录）。

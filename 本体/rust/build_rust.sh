#!/bin/sh
# LoongOS Rust no_std 模块构建脚本
# ---------------------------------------------------------------------------
# 统一 crate 根 rust/lib.rs 产出两个静态库：
#   rust/libloongrust_aarch64.a  内核用（aarch64-unknown-none，由 build.sh 链入）
#   rust/libloongrust_host.a     宿主差分与单测用（x86_64-unknown-linux-gnu）
#
# 包含 21 个模块（另加统一 crate 根 rust/lib.rs；C 对照基线全部保留在 rust/baseline/）：
#   arch.rs       —— MMIO/屏障唯一 unsafe 边界（read_volatile + dsb sy）
#   gpt.rs        —— 通用 GPT 分区表驱动
#   deskgeom.rs   —— Mac + 经典桌面共用几何/脏矩形内核（gfx.h 条件切换）
#   macwm.rs      —— macOS 桌面窗口交互内核
#   b64.rs        —— base64 编解码
#   fdtab.rs      —— 每进程 FD 表 + OFD 引用计数
#   proc.rs       —— 进程模型纯逻辑
#   sched.rs      —— 五态调度器 + 每 CPU 运行队列
#   vfs.rs        —— VFS 挂载表 + devfs + procfs
#   loong.rs      —— LOONG 包管理器纯逻辑
#   rtc.rs        —— PL031 历法换算与格式化（MMIO 在 C 薄门面）
#   usysfd.rs     —— 统一 fd / pipe 环形缓冲（kmalloc/kfree 走 C 门面）
#   virtio_rng.rs —— virtio-rng 熵源驱动（驱动层 Rust 化试点）
#   deskextra.rs  —— 双桌面共享剪贴板与通知中心（截图在 C 薄壳）
#   path.rs       —— 路径拼接/取父目录纯函数（path.h 条件切换）
#   crypto.rs     —— SHA-256（aarch64 SHA2 指令加速）/ 迭代哈希 / 常量时间比较
#   tcp.rs        —— 最小 TCP 状态机与收发缓冲
#   net.rs        —— 以太网/ARP/IPv4/ICMP/UDP/DHCP/DNS 最小网络栈
#   keyboard.rs   —— USB HID / virtio 键盘核心：统一键码、修饰/CapsLock/NumLock、
#                    小键盘、导航/功能键、自动重复、Ctrl+Shift+F1 / F12 热键
#   smb_crypto.rs —— SMB2/3 + NTLMv2 密码学原语：MD4/MD5/HMAC/SHA-256/SHA-512/
#                    AES-128-CMAC/SP800-108 KDF/NTLMv2 证明
#   smb.rs        —— SMB2/SMB3 客户端协议核心：方言协商/NTLMv2 认证/签名/树连接/
#                    文件读写/目录/空间查询（传输层由 C 回调注入）
#
# 设计约束：
#   - 纯 rustc，无 Cargo.toml / 无外部 crate / 无网络依赖，与 build.sh 风格一致；
#   - panic=abort、relocation-model=static、target-cpu=cortex-a57 与 CFLAGS 对齐；
#   - 编译完成立即跑 19 组宿主单测 + 17 组 C vs Rust 逐字节差分守卫，失败即 fail fast；
#   - 宿主差分链接 rust/host_stubs.c 的弱桩，解决块设备/串口/堆门面符号解析。
set -e
cd "$(dirname "$0")/.."

if ! rustup target list --installed | grep -qx 'aarch64-unknown-none'; then
    echo '✗ 缺少 aarch64-unknown-none 目标，请先执行：rustup target add aarch64-unknown-none' >&2
    exit 1
fi

echo '   rustc rust/lib.rs -> rust/libloongrust_aarch64.a (aarch64-unknown-none)'
rustc --edition=2021 --crate-type=staticlib -O \
    -C panic=abort -C lto=no -C embed-bitcode=no -C strip=debuginfo \
    -C relocation-model=static -C target-cpu=cortex-a57 \
    --target aarch64-unknown-none rust/lib.rs -o rust/libloongrust_aarch64.a

echo '   rustc rust/lib.rs -> rust/libloongrust_host.a (host)'
rustc --edition=2021 --crate-type=staticlib -O \
    -C panic=abort -C lto=no -C embed-bitcode=no -C strip=debuginfo \
    rust/lib.rs -o rust/libloongrust_host.a

P=/tmp/loongos_rust_diff
mkdir -p "$P"

# ---- 1) GPT：C 基线 vs Rust ----
echo '   diff: test_gpt_host.c  C基线 vs Rust'
cc -std=gnu11 -O2 -I. test_gpt_host.c rust/baseline/gpt.c -o "$P/gpt_c"
cc -std=gnu11 -O2 -I. test_gpt_host.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/gpt_r"
"$P/gpt_c" > "$P/gpt_c.out"
"$P/gpt_r" > "$P/gpt_r.out"
diff -u "$P/gpt_c.out" "$P/gpt_r.out"

# ---- 2) 共用几何内核：gfx.h C inline vs rust/deskgeom.rs ----
echo '   diff: test_wm_host.c   C基线 vs Rust'
cc -std=gnu11 -O2 -I. test_wm_host.c -o "$P/wm_c"
cc -std=gnu11 -O2 -I. -DLOONGOS_DESKGEOM_RUST test_wm_host.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/wm_r"
"$P/wm_c" > "$P/wm_c.out"
"$P/wm_r" > "$P/wm_r.out"
diff -u "$P/wm_c.out" "$P/wm_r.out"

# ---- 3) Mac 桌面窗口内核：C 基线 vs rust/macwm.rs ----
echo '   diff: test_macwm_host.c C基线 vs Rust'
cc -std=gnu11 -O2 -I. test_macwm_host.c rust/baseline/macwm.c -o "$P/macwm_c"
cc -std=gnu11 -O2 -I. test_macwm_host.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/macwm_r"
"$P/macwm_c" > "$P/macwm_c.out"
"$P/macwm_r" > "$P/macwm_r.out"
diff -u "$P/macwm_c.out" "$P/macwm_r.out"

# ---- 4~9) 纯逻辑批：base64 / FD 表 / 调度器 / 每核运行队列 / 进程模型 / VFS ----
diff_pair() {
    name=$1; test=$2; base=$3; rsrc=$4
    echo "   diff: $test  C基线 vs Rust"
    cc -std=gnu11 -O2 -I. "$test" $base -o "$P/${name}_c"
    cc -std=gnu11 -O2 -I. "$test" $rsrc rust/host_stubs.c rust/libloongrust_host.a -o "$P/${name}_r"
    "$P/${name}_c" > "$P/${name}_c.out"
    "$P/${name}_r" > "$P/${name}_r.out"
    diff -u "$P/${name}_c.out" "$P/${name}_r.out"
}
diff_pair b64     test_b64_host.c     rust/baseline/b64.c
diff_pair fdtab   test_fdtab_host.c   rust/baseline/fdtab.c
diff_pair sched   test_sched_host.c   rust/baseline/sched.c
diff_pair schedmq test_sched_mq_host.c rust/baseline/sched.c
diff_pair proc    test_proc_host.c    rust/baseline/proc.c
diff_pair vfs     test_vfs_host.c     rust/baseline/vfs.c
diff_pair loong   test_loong_host.c   rust/baseline/loong.c
diff_pair rtc     test_mm_rtc_host.c  'mm.c rust/baseline/rtc.c' 'mm.c rtc.c'
diff_pair usysfd  test_usysfd_host.c  'rust/baseline/usysfd.c mm.c' 'mm.c'

# ---- 10) 路径纯函数：path.h C inline vs rust/path.rs ----
echo '   diff: test_path_host.c C基线 vs Rust'
cc -std=gnu11 -O2 -I. test_path_host.c -o "$P/path_c"
cc -std=gnu11 -O2 -I. -DLOONGOS_PATH_RUST test_path_host.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/path_r"
"$P/path_c" > "$P/path_c.out"
"$P/path_r" > "$P/path_r.out"
diff -u "$P/path_c.out" "$P/path_r.out"

# ---- 11) SHA-256 / 迭代哈希 / hex / ct_memeq：crypto.c C基线 vs rust/crypto.rs ----
echo '   diff: test_crypto_diff.c C基线 vs Rust'
cc -std=gnu11 -O2 -I. test_crypto_diff.c rust/baseline/crypto.c -o "$P/crypto_c"
cc -std=gnu11 -O2 -I. test_crypto_diff.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/crypto_r"
"$P/crypto_c" > "$P/crypto_c.out"
"$P/crypto_r" > "$P/crypto_r.out"
diff -u "$P/crypto_c.out" "$P/crypto_r.out"

# ---- 12) TCP 缓冲区 + 完整流程：C基线 vs rust/tcp.rs ----
echo '   diff: test_tcpbuf_host.c C基线 vs Rust'
cc -std=gnu11 -O2 -I. -Irust/baseline -DNET_NO_CNT test_tcpbuf_host.c -o "$P/tcpbuf_c"
cc -std=gnu11 -O2 -I. -DTCP_HOST_RUST test_tcpbuf_host.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/tcpbuf_r"
"$P/tcpbuf_c" > "$P/tcpbuf_c.out"
"$P/tcpbuf_r" > "$P/tcpbuf_r.out"
diff -u "$P/tcpbuf_c.out" "$P/tcpbuf_r.out"
echo '   diff: test_tcp_flow.c C基线 vs Rust'
cc -std=gnu11 -O2 -I. -Irust/baseline -DNET_NO_CNT test_tcp_flow.c -o "$P/tcpflow_c"
cc -std=gnu11 -O2 -I. -DTCP_HOST_RUST test_tcp_flow.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/tcpflow_r"
"$P/tcpflow_c" > "$P/tcpflow_c.out"
"$P/tcpflow_r" > "$P/tcpflow_r.out"
diff -u "$P/tcpflow_c.out" "$P/tcpflow_r.out"

# ---- 13) 网络栈：C基线 net.c vs rust/net.rs ----
echo '   diff: test_net_host.c  C基线 vs Rust'
cc -std=gnu11 -O2 -I. -Irust/baseline -DNET_NO_CNT test_net_host.c -o "$P/net_c"
cc -std=gnu11 -O2 -I. -DNET_HOST_RUST test_net_host.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/net_r"
"$P/net_c" > "$P/net_c.out"
"$P/net_r" > "$P/net_r.out"
diff -u "$P/net_c.out" "$P/net_r.out"

# ---- 14) 键盘核心：HID/virtio 键位、修饰键、重复、热键 ----
echo '   test: test_keyboard_host.c 键盘核心单测'
cc -std=gnu11 -O2 -I. test_keyboard_host.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/kbd"
"$P/kbd" > "$P/kbd.out"
tail -1 "$P/kbd.out"
grep -q 'fail=0' "$P/kbd.out"

# ---- 15) SMB2/SMB3 密码学原语：MD4/MD5/HMAC/SHA-512/AES-CMAC/KDF/NTLMv2 ----
echo '   test: test_smb_host.c SMB 密码学单测'
cc -std=gnu11 -O2 -I. test_smb_host.c rust/host_stubs.c rust/libloongrust_host.a -o "$P/smb"
"$P/smb" > "$P/smb.out"
tail -1 "$P/smb.out"
grep -q 'fail=0' "$P/smb.out"

echo '   [RUST GUARD] 19 组宿主单测 + 17 组 C vs Rust 逐字节差分 ALL PASS'

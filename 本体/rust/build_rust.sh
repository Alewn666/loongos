#!/bin/sh
# LoongOS Rust no_std 模块构建脚本
# ---------------------------------------------------------------------------
# 统一 crate 根 rust/lib.rs 产出两个静态库：
#   rust/libloongrust_aarch64.a  内核用（aarch64-unknown-none，由 build.sh 链入）
#   rust/libloongrust_host.a     宿主差分与单测用（x86_64-unknown-linux-gnu）
#
# 包含模块：
#   gpt.rs      —— 通用 GPT 分区表驱动（对照基线 rust/baseline/gpt.c）
#   deskgeom.rs —— Mac + 经典桌面共用几何/脏矩形内核（对照 gfx.h C inline）
#   macwm.rs    —— macOS 桌面交互内核（对照基线 rust/baseline/macwm.c）
#
# 设计约束：
#   - 纯 rustc，无 Cargo.toml / 无外部 crate / 无网络依赖，与 build.sh 风格一致；
#   - panic=abort、relocation-model=static、target-cpu=cortex-a57 与 CFLAGS 对齐；
#   - 编译完成立即跑 3 组宿主单测 + 3 组 C vs Rust 逐字节差分守卫，失败即 fail fast；
#   - 宿主差分链接 rust/host_stubs.c 的弱桩，解决 GPT 块设备门面符号解析。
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

echo '   [RUST GUARD] 3 组宿主单测 + 3 组 C vs Rust 逐字节差分 ALL PASS'

#!/bin/sh
# LoongOS Rust no_std 模块构建脚本
# ---------------------------------------------------------------------------
# 产出两个静态库：
#   rust/libgpt_aarch64.a  内核用（aarch64-unknown-none，由 build.sh 链入 kernel.elf）
#   rust/libgpt_host.a     宿主单测用（x86_64-unknown-linux-gnu）
#
# 设计约束：
#   - 纯 rustc，无 Cargo.toml / 无外部 crate / 无网络依赖，与 build.sh 风格一致；
#   - panic=abort、relocation-model=static、target-cpu=cortex-a57 与 CFLAGS 对齐；
#   - 编译完成立即跑一次 test_gpt_host.c 作为宿主等价性守卫，失败即 fail fast。
set -e
cd "$(dirname "$0")/.."

if ! rustup target list --installed | grep -qx 'aarch64-unknown-none'; then
    echo '✗ 缺少 aarch64-unknown-none 目标，请先执行：rustup target add aarch64-unknown-none' >&2
    exit 1
fi

echo '   rustc gpt.rs -> rust/libgpt_aarch64.a (aarch64-unknown-none)'
rustc --edition=2021 --crate-type=staticlib -O \
    -C panic=abort -C lto=no -C embed-bitcode=no -C strip=debuginfo \
    -C relocation-model=static -C target-cpu=cortex-a57 \
    --target aarch64-unknown-none rust/gpt.rs -o rust/libgpt_aarch64.a

echo '   rustc gpt.rs -> rust/libgpt_host.a (host)'
rustc --edition=2021 --crate-type=staticlib -O \
    -C panic=abort -C lto=no -C embed-bitcode=no -C strip=debuginfo \
    rust/gpt.rs -o rust/libgpt_host.a

echo '   host test: test_gpt_host.c + rust/libgpt_host.a'
cc -std=gnu11 -Wall -Werror -Wextra test_gpt_host.c rust/libgpt_host.a -o /tmp/loongos_test_gpt_host_rs
/tmp/loongos_test_gpt_host_rs

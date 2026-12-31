#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# sabotage.py 的验证器：先构建内核，再跑测试。返回非零即"红"。
#
# 用法（由 sabotage.py 通过 SABOTAGE_VERIFY 调用）：
#   SABOTAGE_VERIFY='bash scripts/dev/verify-gnos.sh' \
#     python3 scripts/dev/sabotage.py src/fs/core/vfs.c scripts/dev/cases/devpts.txt
#
# 构建失败打印 BUILD_FAILED 并退出非零：sabotage.py 靠这个词把"编不过"和
# "测试抓到"分开。分不清这两者，"每个用例都红了"和"每个用例都在工作"就是
# 同一件事。
#
# 没有 qemu 的机器上，变异能编过就算 green —— 这只抓得到编译级变异，语义
# 变异会一律判 NOT RED。要真正验证语义，得有 QEMU。

set -u
cd "$(dirname "$0")/../.." || exit 2

mkdir -p build

echo "[verify] build"
if ! make -j4 CC=gcc build/GNOSKr.elf >build/verify-build.log 2>&1; then
    echo BUILD_FAILED
    tail -25 build/verify-build.log
    exit 1
fi

if ! command -v qemu-system-x86_64 >/dev/null 2>&1; then
    echo "[verify] NO QEMU - 只证明变异能编译，不证明测试抓得到它"
    exit 0
fi

echo "[verify] make test"
if make -j4 CC=gcc test >build/verify-test.log 2>&1; then
    exit 0
fi

grep -E '^(FAIL| *[a-z_]+: FAIL )' build/verify-test.log | head -3
exit 1

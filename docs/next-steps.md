# GNOS 下一步

这份文档只回答一个问题：接下来做什么，按什么顺序，怎么算做完。参照
`Greepolis/GianoOS`（旧名 VibeOS）的工程做法——它有 2,269 个提交、11 个 CI
workflow、842 个变异探测器和几十个静态守卫，是同一技术栈里工程化程度最高的。

## 现在能测什么

| 层 | 现状 |
|---|---|
| 内核内断言 | `vfs_selftest()` 10 项、`vfs_mount_api_selftest()`、`sys_compat_selftest()` 8 组 |
| 用户态测试程序 | `MUSLPROGS` 里 25 个：ttytest、thrtest、drmtest、ptracetest、evtest、eventest、socktest、ipctest、cowtest、bufoktest、memtest、nettest、asmtest、spawntest… |
| 静态检查 | `make check` = check-format + check-syscalls + check-hdrs + test |
| CI | 无 |
| 变异测试 | 本次之前无 |

问题不在"有没有测试"，在**没有人证明过这些测试会失败**。一个从来没红过的测
试，还没有被证明它在测东西。

## 本次落地

借 GianoOS 的 sabotage 思路，自己重写了一份（对方是 GPL-3.0-or-later，本仓
库是 GPL-2.0，代码不能直接搬，只借方法）：

- `scripts/dev/sabotage.py` —— 把源码里一段换成更弱的版本，跑测试，看它变不变红
- `scripts/dev/verify-gnos.sh` —— 验证器：先构建，构建失败打 `BUILD_FAILED`，有 QEMU 才跑 `make test`
- `scripts/dev/cases/devpts.txt` —— 6 条探测器，对着 `vfs_mount_devpts()` 和 `bind_redirect()`
- `scripts/dev/cases/xattr.txt` —— 3 条探测器，对着 `xattr_key_same()` / `xattr_key_store()`

无 QEMU 的机器上只能跑锚点检查：

```sh
python3 scripts/dev/sabotage.py src/fs/core/vfs.c scripts/dev/cases/devpts.txt --anchors
```

有 QEMU 的机器上跑完整判定：

```sh
SABOTAGE_VERIFY='bash scripts/dev/verify-gnos.sh' \
  python3 scripts/dev/sabotage.py src/fs/core/vfs.c scripts/dev/cases/devpts.txt
```

## 待办

### M-1 让 `make test` 在没有 KVM 的机器上跑完

`make test` 依赖 `qemu-system-x86_64`，Makefile 里已有 `KVM=0` 走 TCG 的分支，
但开发机上连 qemu 都没装。这是所有测试工作的前提：没有它，主线上任何断言都
只活在"应该能过"里。

验收：`make test KVM=0` 在一台纯 TCG 的机器上跑完，末尾打印每项 PASS/FAIL。

### M-2 每个断言配一条探测器

现在 `vfs_selftest` 10 项、`sys_compat_selftest` 8 组，探测器只有 9 条。
做法：从断言出发反向写探测器——断言里那句 `if (!x) return -E...` 就是锚点。

验收：`scripts/dev/cases/` 里的用例数 ≥ 断言数，跑一遍全部 RED。

### M-3 把架构约定写成静态守卫

GianoOS 有几十个 `check-*.py`，每个守一条不能靠人记的约定。GNOS 先做三个：

1. `check-assertions-covered.py` —— 扫 `src/` 里返回错误码的分支，列出没有任何
   selftest 引用到的，按文件排序输出
2. `check-syscall-boundaries.py` —— syscall 层不许直接碰 `ext2_fs_t` / `pty_t` 内部
   结构，只能走 vfs / cdev 接口
3. `check-fs-types.py` —— `g_fs_types[]` 里不许再出现"映射到 ft_procfs 的假文件系统"，
   `securityfs`/`smackfs`/`pstore`/`bpf` 四条目前还是假的

验收：三个脚本各自 `exit 1` 能抓到至少一个现状问题（假 fs 那三条已经能抓到）。

### M-4 CI

最小集四个 job：`build`（gcc 零 error）、`check-format`、`check-syscalls`、
`boot-smoke`（TCG 起一次，抓 `self-test PASS` 两行）。GitHub runner 没有 KVM，
所以 `KVM=0` 是硬要求，M-1 不做完这步做不了。

验收：PR 上四个 job 全绿；故意改坏一行 format，`check-format` 变红。

### M-5 双平台 oracle

GianoOS 的手法是同一个 `.c` 在 Linux 上编译运行拿基准输出，再在 guest 里跑同
一份，逐字节比对。它那句验收标准值得抄："the same program passes on Linux"。

GNOS 已经有 i386/linux syscall 面（`sys_compat.c`），把 `tests/linux/` 那套搬过
来，先挑 3 个：`getxattr`/`setxattr` 往返、`mount`/`umount` 语义、`/proc/mounts` 格式。

验收：3 个程序在 Ubuntu 上跑出基准文件，在 GNOS 里产出逐字节相同。

### M-6 SPDX 与 REUSE

现状：部分文件有 `SPDX-License-Identifier`，不全会。GianoOS 有 `REUSE.toml` +
`LICENSES/` + OpenSSF Best Practices badge + SLSA 3。

验收：`reuse lint` 零 warning。

### M-7 仓库卫生

顶层现在有 30 多个不属于项目的文件：`conversation-2026-*.txt`、
`douyin_downloader.py`、`hello.gz`、`test.xz`、`ff.txt`、`g.txt`、`h.txt`、
`list`、`LIST2`、`xc.txt`、`dc.py`、`downloads/`、`gh_mirrors_douyin/`、
`cot/`、`dsh-lower-model/`、以及一个文件名就叫 `git commit -m feat:` 的条目；
还有 `VibeOS/`（1,267 个文件的完整 GianoOS 源码树）、`gnos-birth/`、`gnuos/`、
`gnuos-real/`、`Nox/`、`TacOS/`、`HBOS/` 参照树。

GianoOS 顶层是 22 个条目，全部有用途。建议不是删，而是移：参照树进
`reference/`，对话记录和脚本进 `archive/`，让 `ls` 一眼能看出这是个内核。

验收：顶层条目 ≤ 25 个，且每一个都能在 README 里找到一句解释。

## 顺序

| 顺序 | 项 | 成本 | 卡住谁 |
|---|---|---|---|
| 1 | M-1 无 KVM 跑测试 | 中 | 卡 M-2、M-4、M-5 |
| 2 | M-2 探测器铺满 | 低（每断言 10 分钟） | — |
| 3 | M-3 静态守卫 | 中 | 能立刻抓到 4 个假文件系统 |
| 4 | M-4 CI | 低（M-1 之后） | — |
| 5 | M-7 仓库卫生 | 低 | 影响所有外部读者的第一印象 |
| 6 | M-5 双平台 oracle | 高 | — |
| 7 | M-6 SPDX | 低 | — |

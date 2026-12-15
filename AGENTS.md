# AGENTS.md

本文件是 AI 编码代理（CodeBuddy / Codex / Claude Code / OpenCode 等）在 GNOS 仓库的项目级入口。
**它是规则源之一**；另外两份必读文件是 `GNOS-AI-CODING-MANIFESTO.md`（目标与定义）和
`docs/GNOS-FACTS.md`（源码事实与复核命令）。三者冲突时，以 **源码与构建文件** 为准。

## 先读（按顺序）

1. `README.md` — 项目定位、目录结构、用户态构成
2. `GNOS-AI-CODING-MANIFESTO.md` — 什么叫“最强”、五把尺子、ABI 契约
3. `docs/GNOS-FACTS.md` — 可复跑的源码事实清单；**旧对比文档的数字一律以它为准**
4. `追平Uinxed计划.md` — 当前阶段目标与差距清单
5. `CONTRIBUTING.md.en` — 贡献约定

## 项目概览

GNOS 是 x86_64 教学型 Unix-like 内核，Linux ABI 是唯一契约；真实用户态（musl、BusyBox、Bash、
coreutils、OpenRC）直接跑在内核上。内核为 `-static-pie` ELF，由 Limine 引导进高半区；
根文件系统是 256 MiB ext2 内存盘。代码前缀多为 GNU/gnucos，镜像名 `GNOSKr.elf`，许可 GPL-2.0。

## 硬性约束

1. **Linux/x86-64 ABI 唯一契约**：syscall 编号、寄存器约定、负 errno 全部对齐 Linux；内核与用户态
   共享 `src/include/uapi/linux/sysnum.h`。任何 syscall 改动必须同步：`sysnum.h` → `syscall.c`
   dispatch → 内核实现/错误码 → 用户态调用路径 → `docs/GNOS-FACTS.md` 数字。禁止翻译层。
2. **构建系统**：Makefile 默认 `CC=gcc-13`；所有 `.o` 平铺到 `build/`，`vpath` 按 **basename** 找源码，
   `-I` 由 `find src` 自动派生。因此：
   - **头文件 basename 必须全树唯一**（`make check-hdrs` 会断言）；
   - 新增 `.c` 必须把对应 `.o` 加进 `KOBJS`，否则不会链接；
   - 移动源文件后必须删除 `build/` 下对应的陈旧 `.d` **和 `.o`**（`make clean` 不删 `.d`），
     否则 make 会因旧 `.d` 里写死的路径报 “No rule to make target”。
3. **本机工具链（已实测 2026-12-16）**：Termux 是 aarch64，没有 `gcc-13`，但 **clang 21 +
   lld 可以交叉编译并链接出完整 x86-64 内核**，本机也装有 `qemu-system-x86_64`。
   Makefile 默认 `CC=gcc-13`，用命令行覆盖即可全量构建内核 ELF：
   `make CC='clang --target=x86_64-unknown-linux-gnu -fuse-ld=lld -Wno-unknown-warning-option' -j$(nproc) build/GNOSKr.elf`
   （产出 `build/GNOSKr.elf`，应为 x86-64 PIE、`nm -u` 零未定义符号）。
   缺 `mke2fs`/`e2fsck`，所以 `make`（ISO/initrd）和 ext 镜像相关的 e2fsck 验证仍需 x86 环境；
   但**内核编译/链接与 QEMU 冒烟可以在本机做**，不要再说"本机无法构建/运行 QEMU"。
4. **测试判读**：`make test` / `make headless` 的 `dbg.log` 存在早期空洞与行交错
   （见 `.atomcode/memory.md`），**不可只靠日志 marker 判断 PASS/FAIL**；需交叉核对具体 syscall
   trace 计数或 GUI 启动。
5. **语言与风格**：叙述、回复、代码注释一律中文（简体）；源码文件带 `SPDX-License-Identifier: GPL-2.0`；
   格式遵循 `.clang-format`。
6. **行为保持**：重构类改动严格不改行为；发现的既有 bug（例如 `ext2_chown` 结尾缺 `blk_put`）
   单独记录、另行修复，不顺手改。
7. **共享状态操作需授权**：push、合并、发版、对外发消息必须先获得用户明确许可；
   禁止 `--no-verify` 绕过 hook。不可逆操作先确认。

## 目录职责

| 路径 | 职责 |
|---|---|
| `src/arch/` | GDT/IDT/ISR、SMP 入口、页表后端（x86 / i386） |
| `src/fs/core/` | 通用 VFS 核心（`vfs.c`、dcache 等） |
| `src/fs/extfs/` | Ext 家族：`ext2/`、文件操作 `file.c`、journal `log.c` |
| `src/fs/{fat,fatfs,iso9660,proc,sysfs,kernfs,debugfs}/`、`src/fs/tmpfs.c` | 其他文件系统 |
| `src/mm/` | PMM/VMM、kheap、slab、`pagecache.c`、`swap.c` |
| `src/kernel/` | 进程/调度、syscall、同步、cgroup、module、printk、time |
| `src/net/` | TCP/UDP、sock、netlink、AF_UNIX |
| `src/drivers/` | PCI、块设备、USB、GPU/DRM、输入、tty、音频、ACPI |
| `src/include/gnos/` | 内核私有头；`src/include/uapi/linux/` 是内核/用户态共享 ABI 头 |
| `src/usr/`、`src/rootfs/` | 用户态程序与根文件系统内容 |
| `src/vendor/` | 第三方（fatfs、acpica、mbedtls 等），不从 vpath/include 自动排除的按 Makefile 规则处理 |

## 常用命令

```bash
make check-hdrs                                                          # 头文件 basename 唯一性
# 本机（Termux/aarch64）用 clang 覆盖 CC 构建内核 ELF：
make CC='clang --target=x86_64-unknown-linux-gnu -fuse-ld=lld -Wno-unknown-warning-option' -j$(nproc) build/GNOSKr.elf
make                                 # 完整 ISO（build/gnos.iso，需 mke2fs，本机缺）
make test / make headless            # QEMU 冒烟（需 ISO/initrd）
grep -c '^#define SYS_' src/include/gnos/sysnum.h
grep -rn '<term>' src/               # 定位事实，不靠记忆
```

## 标准作业流程

1. **定位**：Grep/Read 实际代码，不靠记忆或旧文档下结论。
2. **最小改动**：只改与任务直接相关的文件；先看后改。
3. **语法检查**：本机用 clang 交叉目标 `-fsyntax-only`（见约束 3）。
4. **全量构建**：在 x86 环境跑 `make`，确认无新增错误/警告/未定义符号。
5. **运行验证**：`make test` 或 `headless`，按约束 4 判读；必要时补 trace 核对。
6. **回填文档**：若结构/数字/接口变化，同步 `docs/GNOS-FACTS.md`、`追平Uinxed计划.md`、README 对应段落。
7. **提交**：小而逻辑完整的 commit，正文中文；提交前跑格式与测试；不跳过 hook。

## 验证陷阱（高频）

- 旧文档说“226/264 个 syscall”“单核”“无 swap”——**都是错的**，以 `docs/GNOS-FACTS.md` 为准（266、真 SMP、有 swap）。
- `docs/GNOS-FACTS.md` 里“`src/fs` 19 个顶层条目”在 `core/`、`extfs/` 引入后已过时，复核后再改。
- 新增同名 basename 的头文件会触发 `check-hdrs` 失败；新增 `.c` 忘了加 `KOBJS` 会链接缺符号。
- BKL 仍串行化 syscall 派发；新的并发/事务代码必须先界定锁域。
- 大文件移动后旧 `.d`/`.o` 不清理会导致构建失败或“看似构建成功但实际用旧对象”。

## 近期结构变更（2026-12-14）

- `src/fs/vfs.c` → `src/fs/core/vfs.c`（纯移动）。
- `src/fs/ext2/` → `src/fs/extfs/ext2/`；文件/元数据操作拆到 `src/fs/extfs/file.c`；
  journal 桩在 `src/fs/extfs/log.c`（面向 ext4，未接入 VFS）；共享 helper 在 `ext2_internal.h`。
- `Makefile` KOBJS 已加入 `file.o`、`log.o`；旧 `build/vfs.d`/`build/ext2.d`/`.o` 已清理。

## 禁止事项

- 不要凭旧对比文档的数字做决策或写进新代码/注释。
- 不要绕过 `check-hdrs`、编译错误或测试失败；不要提交未验证的“阉割版”实现。
- 不要新增相对路径 `#include`（统一用 `<gnos/...>` 或经 `-I` 可见的内部头）。
- 不要提交生成物、第三方大文件、日志或含敏感信息的文件。

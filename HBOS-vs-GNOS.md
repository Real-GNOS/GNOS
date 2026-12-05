# HBOS vs GNOS 全方位激烈吐槽（2026-11-21 源码复核版）

> 本版只认源码、构建文件与测试脚本。核对基线：
> **GNOS** 本仓库 `9972aee1`（2026-11-14，120 commits，工作区尚有 printk/cgroup 未提交改动）；
> **HBOS** 本地快照 `6220583`（2026-11-21）。注意：本地 HBOS 是浅克隆（depth=1），
> 提交总数无法在本地验证，上版记录的 315 commits（@`1e67acb`，2026-10-02）仅供参考。
> 所有行数用 tokei 统计（Lines / Code），行数口径与旧版（wc -l）不同，请勿直接对比。

## 一句话结论

| 你想干什么 | 选谁 |
|---|---|
| 开机直接进一个自己写的桌面 | **HBOS** |
| 跑 Alpine/apk/bash/coreutils/Python/curl | **GNOS** |
| 多核调度、内核模块、DRM、NVMe | **GNOS** |
| IPv6、内核 TLS 1.3、四种网卡 | **HBOS** |
| 图形"今天就能用" | **HBOS** |
| 图形驱动底座（DRM/KMS） | **GNOS** |

## 基本盘

| | HBOS | GNOS |
|---|---|---|
| 版本 | `version.mk` = 0.1-beta5-pre18 | 无版本号，commit 即版本 |
| 第一方代码 | `src` 74,914 行（59,473 code，312 文件）+ HIVE/HPT 子模块 | 108,658 行（78,674 code，376 文件） |
| vendor | mbedtls/lwip/limine-bin 等以子模块引入 | 328,996 行：mbedtls 167,071 / ACPICA 119,867 / fatfs 40,227 / elf2linux 1,831 |
| 系统调用 | native 140 个 `HBOS_SYS_*`（`int 0x80`）+ Linux 兼容层（`syscall`，`linux_compat.c` 2,335 行） | `sysnum.h` 264 个 `#define SYS_`（Linux x86-64 唯一 ABI） |
| 启动 | BIOS：GRUB2 multiboot2；UEFI：Limine | Limine，BIOS+UEFI 双模式 |
| 包管理 | HPT（自有格式/仓库，子模块） | apk（Alpine） |
| CI | 主仓库没有；HIVE/HPT 各有 GitHub Actions | 主仓库有：`ci.yml` |
| 子模块 | limine-bin / HPT / mbedtls / lwip / HIVE / HAX-Compile，不初始化编不过 | 无，vendor 直接进仓库 |

## 内核：EEVDF+SMP vs 轮转+仍是单核

| | HBOS | GNOS |
|---|---|---|
| 调度 | 全局循环链表轮转，PIT 抢占 | EEVDF，每核独立运行队列 |
| SMP | **实际单核**（`src/smp.c:156` `smp_init()` 仍是 `(void)start_ap;`，注释明说不敢真跳） | Limine SMP，最多 16 核，`make test` 用 `-smp 4` |
| 地址空间 | 每任务独立页表，COW fork | 每进程独立页表，COW，KASLR |
| 内核模块 | 无，全静态 | `insmod`/`rmmod`，ELF 模块 |
| 隔离 | 无 seccomp/namespace | seccomp 412 行、landlock 82 行、cgroup 1,751 行（含 cpu/mem 子系统）、pidfd、ptrace |

上版的核心暴击一个字没变：`smp.c` 里那句 `(void)start_ap` 还在，AP 跳板三重故障的问题没修，README 若仍把 SMP 当卖点就是继续撒谎。GNOS 这边没退步，且 cgroup 从旧版的 1,419 行涨到 1,751 行，多了 cpu/mem 控制器。

## 系统调用与 Linux ABI

- **HBOS**：native 140 个 `HBOS_SYS_*` 走 `int $0x80`；Linux 兼容层 `linux_compat.c` 已长到 2,335 行，epoll/futex/eventfd/inotify/memfd/AF_UNIX 全部用有界静态槽位表实现。`tests/` 35 个用例（比上版多 1 个），继续覆盖 musl/glibc 动态链接、clone/TLS 等。
- **GNOS**：单一 Linux ABI，264 个 syscall 名号（比上版 222 又多了一截， printk/cgroup 相关还在加）。Alpine 用户态直接跑。

双入口的维护成本对 HBOS 依然是长期税；但那份 2,335 行的兼容层 + 35 个 QEMU 用例仍是两家在 Linux ABI 上最认真的投入。

## 桌面：谁都没交房，但原因不同

- **HBOS**：桌面照旧编进内核——Makefile 链了 `gpu.c`、`graphics/gui_*`、`gui/compositor.c` 及全套内置应用。能开机进桌面，代价是 ring0 里跑合成器，一个空指针全机陪葬。
- **GNOS**：Makefile:475 说法变了——不再是 "DISABLED for headless ISO"，而是 "cross-built **by hand** into `build/desk/stage`"。initrd 的 labwc 段会从这个 stage 拷合成器和 xkb 数据。也就是说桌面从"明确禁用"变成了"默认带，但构建仍是手工产物"：`DESK_STAGE` 指向 gitignore 的 `build/` 目录，仓库里依旧没有可复现的桌面构建规则。比旧版前进半步，离"clone 下来就能跑桌面"还差一步。

## 用户态生态

| | HBOS | GNOS |
|---|---|---|
| 应用格式 | HAX（ELF + 元数据，ring3） | 标准 ELF |
| libc | 自研 libc + 自研 ldso | Alpine musl |
| 编译器 | 内嵌 TinyCC + QuickJS | binutils + GNU coreutils 9.9（ musl-gcc 手工交叉构建） |
| 包管理 | HPT | apk |

GNOS 的 Makefile 注释诚实到罕见：coreutils 的三条非显然 configure 选项（去掉 stdbuf、stub 掉 HELP2MAN、伪造 `<linux/version.h>` 报内核 0.0.0 骗 gnulib 走可移植路径）全写清楚了；binutils 2.47 也进了镜像。构建痕迹仍是手工，但"能跑真软件"的清单在变长。

## 网络与存储

- **HBOS 新增/保留**：`net6.c`（330 行，IPv6）和 `secure_https.c`（251 行）是这版的新面孔，加上原有 `tls.c`（1,215 行内核 TLS 1.3）、四种网卡（e1000/RTL8139/PCnet/VirtIO-net）、AHCI+ATA、xHCI（HID+MSC）。
- **GNOS**：仍只有 e1000，TCP/UDP 自研；有 NVMe、HDA+AC97、DRM（KMS/GEM/atomic + fbcon/fbdev）、xHCI（HID+MSC）。没有 AHCI、没有 IPv6、没有内核 TLS。

互补关系没变：HBOS 有 AHCI 和四种网卡没 NVMe/HDA/DRM；GNOS 有 NVMe/HDA/DRM 没 AHCI，网卡只有一块。HBOS 这轮先把 IPv6 补上了，GNOS 的网络短板原地踏步。

## KDE 兼容：路线图不是功能

"HBOS 能跑 KDE"这个说法源码不支持。`docs/LINUX_KDE_COMPAT.md` 自己把 KDE 列为**阶段 6**（最后一阶段），完整链路是 musl → libstdc++ → D-Bus → Wayland → Qt 6 → KDE Frameworks → KWin → Plasma，且文档明确警告"完整 TLS ABI、pthread 取消/异常恢复和复杂 glibc 依赖尚未完成，不能把它表述为任意发行版 Linux 二进制都已兼容"。

**已 QEMU 验证的**（认真但离 KDE 很远）：未修改 musl 1.2.5 / glibc 2.43 动态 hello、真实 pthread（4 线程 mutex/join）、dlopen 递归依赖 + General Dynamic TLS、GNU 符号版本、IFUNC、COW fork、epoll ET、inotify、signalfd、timerfd、AF_UNIX + SCM_RIGHTS、DNS、非阻塞 connect。

**KDE 还缺的**（文档"当前明确缺口"一节）：D-Bus daemon、Wayland compositor/协议端、DRM/KMS 对象模型、evdev/libinput、xkbcommon、fontconfig、locale/NSS、vDSO；`clone3` 的进程/pidfd/cgroup/namespace 形态；TCP listen 并发。

对照之下 GNOS 不存在"跑 KDE"的命题——它的用户态就是真 Alpine，理论上任何能静态/动态链接进来的 Linux 桌面软件都没有 ABI 翻译这一层，卡点只在驱动与桌面栈可复现性（见上节）。一句话：**HBOS 在认真修通往 KDE 的路，但还没走到；GNOS 不需要修这条路，但路上的设备门还没开。**



- **HBOS**：35 个测试文件继续躺 `tests/`，主仓库依旧没有 CI，全靠自觉手工跑。
- **GNOS**：`ci.yml` 在跑；但工作区当前有 10 个文件的未提交改动（printk 重构、cgroup、`tools/verify/boot_assert.py`），`src/include/gnos/printk.h` 还是 untracked——本文数字在下次提交后会再漂移。

## 总结陈词

- 这轮复核最大的变化是**桌面**：GNOS 从"Makefile 明确禁用"走到了"默认集成、构建仍靠手"（half- shipped）；HBOS 的 SMP 暴击点原封未动，倒是补了 IPv6 和 secure_https。
- **HBOS 赢在交付面**：开机有桌面、有 HPT/TCC/QuickJS 一条龙、网络栈更全。
- **GNOS 赢在地基**：真 SMP、EEVDF、cgroup/seccomp/landlock、DRM、264 个 syscall 喂真 Alpine 用户态、主仓库有 CI。
- 两家共同的病：桌面栈都不可复现（一个在 ring0 里，一个在 gitignore 里），文档都比实现跑得快。

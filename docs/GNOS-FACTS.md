# GNOS 源码事实清单（非文档推断）

> 基线：`ab9dd1ca`（2026-12-11）+ `kernel` 子模块 `ca25e3b`（2026-11-04）。
> 原则：**只认源码与构建文件**。每一项都附可复跑的验证命令；旧对比文档
> （`ANALYSIS.md`、`HBOS-vs-GNOS.md` 等）中的数字若与本文冲突，以本文为准。

## 如何复核

```sh
# 系统调用数量
grep -rh '^#define SYS_' src/include/gnos/sysnum.h | wc -l

# 调度器（EEVDF / 每核运行队列 / treap）
grep -n 'EEVDF\|treap\|rq_t\|vlag' src/kernel/scheduler/sched_eevdf.c src/include/gnos/proc.h | head -30

# SMP
grep -n 'MAX_CPUS\|smp_init\|lapic_timer_start' src/include/gnos/smp.h src/kernel/smp.c

# 安全子系统规模
wc -l src/kernel/seccomp.c src/kernel/landlock.c
find src/kernel/cgroup -type f -print0 | xargs -0 cat | wc -l

# swap：槽位表 + 缺页路径 + 低水位触发
grep -rn 'swap_read_frame\|swap_alloc_slot\|swap_init' src/mm src/kernel src/init
wc -l src/mm/swap.c

# capabilities：位定义 + capget/capset + 实际权限检查
grep -rn 'cap_have(\|__x64_sys_capget\|__x64_sys_capset' src/kernel src/fs src/include

# 驱动模型：device/bus/driver/class + uevent
grep -rn 'device_register\|bus_register\|driver_register\|class_register' src/drivers/base

# 代码量
tokei src -t C,H -e vendor
```

## 基本盘

| 项目 | 源码事实 | 验证依据 |
|---|---|---|
| 第一方代码 | tokei：C 代码 **69,039 行**（另有 H/汇编）；`wc -l` 口径 109,534 行 | `tokei src -t C,H -e vendor` |
| vendor | `src/vendor/`：mbedtls、acpica、fatfs 等直接进仓库（无 submodule） | `ls src/vendor` |
| 系统调用 | **266 个** `SYS_*`（`src/include/gnos/sysnum.h`，内核与用户态共享一份头） | `grep -c '^#define SYS_'` |
| 启动 | Limine，BIOS + UEFI 双模式 | `limine.conf`、Makefile |
| 包管理 | apk（Alpine） | `tools/install-alpine.sh` |
| CI | **有**：`.github/workflows/ci.yml`（syscall audit + clang-format gate） | `ls .github/workflows` |

## 内核

| 子系统 | 源码事实 |
|---|---|
| 调度 | **EEVDF**：每核独立 `rq_t`，底层是 `(virtual deadline, pid)` 为键的 **treap**；`vlag`/eligibility 判定在 `src/kernel/scheduler/sched_eevdf.c`。代码已从 `src/kernel/proc.c` 拆出：通用核心（运行队列、锁、上下文切换、阻塞/唤醒）在 `src/kernel/scheduler/sched_rr.c`，EEVDF 策略在 `sched_eevdf.c`，共享声明在 `src/include/gnos/proc.h`。 |
| SMP | **真 SMP**：`MAX_CPUS 16`（`src/include/gnos/smp.h:24`）；`smp_init()` 读取 Limine `cpu_count`，调用 `lapic_init()` + `lapic_timer_start()`，每核独立 GS/GDT/TSS/内核栈。旧对比文档说 GNOS 单核是**错的**（那个说法实际针对 HBOS 的 `smp.c`）。 |
| 地址空间 | 每进程独立页表、COW、KASLR；`src/mm/vmm.c`（1,411 行） |
| 内核模块 | `insmod`/`rmmod`，ELF 模块 + 符号导出表：`src/kernel/module/`、`exports.c` |
| 同步 | 每核运行队列自旋锁 + **大内核锁（BKL）**仍是主要共享状态保护；`src/kernel/mutex.c` |
| 安全 | seccomp **412 行**、landlock **82 行**、cgroup 目录合计 **1,671 行**、pidfd、ptrace、namespace（深度存疑） |
| swap | **有**：`src/mm/swap.c`（140 行）管理 `/swapfile` 槽位表与块 I/O；`src/mm/vmm.c:1342+` 在缺页路径 swap-in/out（PTE_P 清、PTE_AVL 作 swap 标记，槽号存在地址域）；`src/kernel/time/timer.c:71` 低水位触发；`src/init/main.c:608` 启动初始化。限制：根镜像必须预置 `/swapfile`，否则 fail-closed 禁用。 |
| capabilities | **有**：`src/include/gnos/capabilities.h`（Linux capability 位 + `cap_set_t`/`cap_have()`）；`src/kernel/syscall.c:9425+` 的 `capget(125)`/`capset(126)`（Linux wire format，version `0x20080522`）；`cap_have()` 检查散布在 proc/ptrace/syscall/timerfd。限制：只实现 word 0（caps 0..31）。 |
| 硬伤 | **BKL 当家**：`g_proc_lock` 保护运行队列，大内核锁串行化 syscall 派发，这是 SMP 扩展性的天花板。 |

## 文件系统（`src/fs`，19 个顶层条目）

VFS 挂载表 + fstab；ext2 读写（2,360 行）；FAT（vendored fatfs）；iso9660；
tmpfs / procfs / sysfs / debugfs；符号链接 / rename / 硬链接；epoll、inotify、
signalfd、timerfd、eventfd、anonfd；磁盘配额 `quota.c`。
根文件系统是 **256 MiB 内存盘**（ATA/NVMe/USB-MSC 驱动齐备但 boot 自 RAM）。

## 网络与驱动

- 网络：`src/drivers/ethernet`（e1000）、`virtio`，自研 TCP/UDP 协议栈、AF_UNIX
  （`src/net/`）；`net.c`/`sock.c`/`tcp.c`。无 IPv6、无内核 TLS、无防火墙。
- 存储：NVMe、ATA、USB-MSC（`src/drivers/nvme`、`usb`）。
- 图形：`src/drivers/gpu` 下的 DRM（legacy + ported）、fbdev `/dev/fb0`。
- 音频：HDA + AC97。
- 驱动模型：`src/drivers/base/device.c`（997 行）+ `subsys.c`（139 行）实现
  `device_register`/`bus_register`/`driver_register`/`class_register`、sysfs 属性、
  `kobject_uevent`、`DEVPATH`/`DEVNAME`/`DRIVER` 等 uevent 环境与 udev hotplug
  契约；USB core 与 DRM 已实际使用（`device_register(&device->dev)`、
  `device_create(&drm_class, ...)`）。用户态有 `src/usr/coldplug.c`
  （mdev/udev-trigger 语义）。`/dev` 仍由内核静态注册 + devtmpfs 提供
  （`init.d/gnos-dev` 自述 kernel registers /dev statically）。
  **eudev 已可用**：Alpine 镜像装 eudev + udev-init-scripts，`udev` 服务进
  sysinit runlevel；`make KVM=1 guistart` 实测同时启动 XFCE 桌面与
  `udevd[186]: starting eudev-3.2.15`。为跑通它修了三处内核/用户态问题：
  - AF_UNIX 接受 `SOCK_SEQPACKET`（eudev control socket 需要；固定大小报文
    用现有字节环承载，不强制记录边界），`/proc/net/unix` 按真实 type 输出；
  - AF_NETLINK：`g_nl_mcast` 数组按协议号索引扩到 16，`nl_bind()` 的
    `protocol >= 8` 误拦（KOBJECT_UEVENT=15）改为精确协议判断；
  - GNOS 专用 `init.d/udev` 去掉 Alpine `mountinfo` 预检（读 fstab/mounts
    会触发内核 reset），保留 devtmpfs/控制 socket 路径。
  限制：合成 uevent 路径，热插拔深度未验证；udevd 的若干 GROUP= 组名
  （dialout/kmem/input/...）在 /etc/group 中缺失，仅告警。

## 用户态与桌面

- ABI：**Linux x86-64 唯一契约**，不做翻译层。
- 用户态：Alpine musl 1.2.5、BusyBox 1.38、Bash 5.3、coreutils 9.9、
  binutils 2.47、curl/nano/python/fastfetch/openrc（见 Makefile 的构建配方）。
- 桌面：wayland/wlroots 0.19 + labwc 0.9，构建产物指向
  `DESK_STAGE := $(BUILD)/desk/stage`（`build/` 被 gitignore），
  即**仓库内没有可复现的桌面构建规则**，需要手工 stage。

## 旧文档数字对照（已删除的未跟踪文档 + 仍在库里的旧文档）

| 说法 | 旧文档 | 源码实测 |
|---|---|---|
| 系统调用 | 226 / 264 | **266** |
| cgroup | 1,419 / 1,751 行 | **1,671 行** |
| 调度数据结构 | 二叉最小堆 | **treap**（每核运行队列） |
| SMP | 一处误写为单核 | **真 SMP，最多 16 核** |
| seccomp / landlock | 412 / 82 行 | 一致 |
| swap | 无 | **有**：`src/mm/swap.c` 140 行 + vmm 缺页路径接入 + timer 低水位 |
| capabilities | 无 | **有**：`capabilities.h` + `capget`/`capset` + `cap_have()` 检查（仅 word 0） |
| 驱动模型 / 热插拔 | 无、硬编码、手写 udev | **有**：`drivers/base` 1,136 行 + uevent/sysfs + coldplug |
| CI | 有 | 有 |

## 结论

GNOS 是**正统 UNIX-like 内核**：Linux ABI 是唯一契约，EEVDF/真 SMP/seccomp/
landlock/ELF 内核模块等子系统照着 Linux 复刻，用户态直接跑 Alpine/GNU 软件。
它仍有几处看得见的门槛：**BKL 当家**（SMP 扩展性天花板）、capabilities 只覆盖
word 0、swap 依赖根镜像预置 `/swapfile`、桌面栈不可复现（产物在 gitignore 里）。
之前把 swap / capabilities / 驱动模型写成"缺失"的判断是错的，已按源码更正。

（本文所有结论以 `ab9dd1ca` 源码为准；源改动后请用上面的命令重新核对。）

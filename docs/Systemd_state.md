# systemd 启动状态（GNOS / CloudFurry rootfs）

> 基线：`aff69983`（2026-12-20）+ 本轮 tmpfs/propagation/mount 修复（未提交）。
> 原则：**只认源码与 QEMU 实测**。每项附可复跑的验证命令； dbg.log 在负载下
> 有字节丢失与行交错（见 `.atomcode/memory.md`），**不可只靠日志 marker 判读
> PASS/FAIL**，需交叉核对串口日志（`console=ttyS0` + `-serial file:`，无损）与
> syscall trace。

## 当前状态（2026-12-20 实测）

systemd 257 作为 PID 1 **已能启动进入 `main()` 并运行到退出**（QEMU exit 0，
非超时）。完整 banner 与早期初始化全部到位：

```
systemd 257.13-1~deb13u1 running in system mode (+PAM +AUDIT +SELINUX ...)
Detected virtualization qemu.
Detected architecture x86-64.
Detected first boot.
Hostname set to <cloudfurry>.
Initializing machine ID from random generator.
```

并成功 spawn 子进程（`sd-gens`）。这标志着多轮排查的决定性突破：此前 systemd
一直冻结在 PID 1 早期，从未到达 `main()`。

## 已修复的启动阻塞（按发现顺序）

| # | 阻塞 | 根因 | 修复 | 提交 |
|---|------|------|------|------|
| 1 | `Failed to fix up PID 1 environment` | `/dev/kmsg` 逐字节日志死循环 | sysctl_write 返回原始 len（bytes accepted）而非 post-trim 长度；glibc 无缓冲 stdio 对零进展写无限重试 | `c53ed86b` |
| 2 | cgroup2 挂载失败 | statx 对所有路径硬编码 `stx_mnt_id=1`，systemd `path_is_mount_point` 判不出 `/sys/fs/cgroup` 是挂载点 | statx per-mount mnt_id（`vfs_mount_id_for_path`/`vfs_file_mnt_id`），open 时缓存 | `c53ed86b` |
| 3 | **PID 1 冻结在 `main()` 之前** | `kmsg_write()` 行缓冲循环 `size_t` 下溢：无换行写入（systemd 的裸 `<28>` 优先级前缀）使 `left -= i + 1` 减成 `SIZE_MAX`，`while(left)` 死循环、`p` 越界 | 只在真正消费到换行时才 `+1`（`hit_nl` 标记） | `aff69983` |
| 4 | `Cannot write /run/machine-id: No space left` | systemd 以 `size=20%`（RAM 百分比）挂 `/run` tmpfs；GNOS `tmpfs_parse_data` 只解析数字+k/m/g，把 `20%` 读成 **20 字节**，任何写都触顶 ENOSPC | 支持 `size=N%`，按 `pmm_total_frames()*4096` 解析百分比并 clamp 到 arena | 本轮未提交 |
| 5 | `Failed to set up the root directory for shared mount propagation: No such device` | systemd 以 `mount(NULL,"/",NULL,MS_REC|MS_SHARED,NULL)` 标记 `/` shared；GNOS 无传播处理，空 fstype 落到 `vfs_find_fstype("")` → ENODEV | 补 MS_SHARED/PRIVATE/SLAVE/UNBINDABLE 常量 + `vfs_set_mount_propagation`（记录传播模式到 mount flags） | 本轮未提交 |
| 6 | 残留 no-fstype mount 警告 | 空 fstype 无源 mount（`/etc/machine-id` bind-remount 等）落到 `vfs_find_fstype("")` → ENODEV | 空 fstype 且无 dev 的 mount 作 no-op 成功（Linux 语义：只重述 mount 选项） | 本轮未提交 |

## 复测结果（本轮，QEMU exit 0）

```sh
# 构建 + 复跑（本机 Termux/aarch64 用 clang 覆盖 CC）
make USERLAND=CloudFurry CC=gcc-12 -j$(nproc) build/GNOSKr.elf
make USERLAND=CloudFurry CC=gcc-12 KCMD="TERM=linux console=ttyS0" build/gnos.iso
rm -f build/serial.log build/dbg.log
timeout 150 qemu-system-x86_64 -cdrom build/gnos.iso -m 2G -cpu qemu64 \
  -net none -display none -no-reboot -smp 2 \
  -serial file:build/serial.log \
  -device isa-debugcon,chardev=dbg -chardev file,id=dbg,path=build/dbg.log -monitor none
```

错误计数（dbg.log，`strings -n 8 | grep -ac`）：

| 错误 | 修复前 | 修复后 |
|------|--------|--------|
| `No space left`（/run ENOSPC） | ≥1 | **0** |
| `shared mount propagation ... No such device` | ≥1 | **0** |
| `Bad address`（/etc/machine-id bind-remount） | ≥1 | 1（systemd 显式 `ignoring`，容忍） |

QEMU 退出码 **0**（systemd 运行到退出，非超时 kill）。

## 残留（非阻塞，systemd 显式容忍）

- `Failed to mount n/a (type n/a) on /etc/machine-id (MS_RDONLY|MS_REMOUNT|MS_BIND ""): Bad address`
  —— 文件级 bind-remount 需 `/proc/self/fd` 符号链接解析，GNOS 未完整提供；systemd `ignoring`。
- `Failed to open netlink, ignoring: Bad address` —— netlink socket 语义缺口；`ignoring`。
- `Failed to copy os-release for propagation, ignoring: Is a directory` —— `ignoring`。
- `Failed to enable kbrequest handling, ignoring: Invalid argument` —— `ignoring`。
- `bpf-restrict-fs: BPF LSM hook not enabled` —— GNOS 无 BPF LSM；systemd 降级。

这些都不阻塞启动推进，属后续可选完善。

## 日志通道判读（重要，避免重蹈覆辙）

排查期间多次被 **debugcon(0xE9) 字节丢失**误导：dbg.log 在负载下产生二进制
垃圾、行交错，`RING0 FAULT`/`Kernel panic`/`Freezing execution` 等 marker 常为
**systemd 二进制内的格式字符串被 dump**，并非真实运行时事件。可靠判读手段：

1. **串口日志**（`console=ttyS0` + `-serial file:build/serial.log`）—— 无损，
   内核 printk 与 systemd kmsg 输出都经此（`serial_console_write` → `serial8250_putc`）。
2. **QEMU `-d int` trace** —— 宿主侧无损，判定 spinning（中断不停）vs blocked（中断停）。
3. **带值探针走 `dbg_putc`**（直接串口 tee）而非 `dbg_puts`（debugcon ring，丢字节）。
4. **QEMU 退出码** —— 0 = systemd 运行到退出；124 = timeout kill（可能 wedge 或慢启动）。

`nm` + KASLR base（dbg.log 头部 `kaslr base 0x...`）可把 fault rip / idle IP 映射
回 link-time 符号（本轮据此定位 `idle_main` 冻结点）。

## 关键源码位置

| 文件 | 职责 |
|------|------|
| `src/drivers/char/kmsg.c` | `/dev/kmsg` 字符设备；`kmsg_write` 行缓冲（devkmsg_write 语义） |
| `src/fs/tmpfs.c` | tmpfs；`tmpfs_parse_data` 解析 `size=`（含 `%` 百分比）、`tmpfs_statfs` |
| `src/fs/core/vfs.c` | VFS 核心；`vfs_mount_fs`/`vfs_find_fstype`/`vfs_set_mount_propagation`/`vfs_mount_id_for_path` |
| `src/kernel/syscall/syscall.c` | `sys_mount`（bind/remount/propagation/no-op 分派）、`sys_statx`（per-mount mnt_id） |
| `src/include/gnos/sysnum.h` | MS_* 挂载标志常量（含传播模式 MS_SHARED/PRIVATE/SLAVE/UNBINDABLE） |
| `src/kernel/printk/printk.c` | printk 环；`serial_console_write`/`console_drain`（串口日志通道） |
| `src/drivers/tty/serial8250.c` | 16550 UART；`serial8250_putc`（阻塞 TX，串口日志后端） |

## 复核命令

```sh
# systemd 版本与 rootfs 构成
grep -n 'systemd\|257' tools/build-cloudfurry-rootfs.sh | head
debugfs -R "stat usr/lib/systemd/systemd" build/initrd.img 2>/dev/null | grep -iE 'Size:|Type:'

# 本轮修复点
grep -n 'hit_nl\|consumed' src/drivers/char/kmsg.c          # 下溢修复
grep -n "size=\|'%'" src/fs/tmpfs.c | head                   # size=% 解析
grep -n 'vfs_set_mount_propagation\|MS_SHARED' src/fs/core/vfs.c src/kernel/syscall/syscall.c src/include/gnos/sysnum.h

# 门禁
make check-hdrs
make check-syscalls
```
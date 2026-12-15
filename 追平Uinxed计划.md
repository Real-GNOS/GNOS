# 追平 Uinxed-Kernel 计划

> 基线：2026-12-14，HEAD `b159199f` + 工作区 fs 重组（`vfs.c`→`src/fs/core/`，`ext2/`→`src/fs/extfs/`）。
> 对照：用户提供的 GNOS / Uinxed-Kernel 逐项对比表。
> 原则：只认源码与构建文件；数字口径见 §0；每一阶段都给出可复跑的验收命令；完成一项即回填本文状态。

## 0. 口径与真相源

对比表里的数字与仓库内两份文档口径不同，三者并存、不可互相替代：

| 口径 | GNOS | Uinxed | 出处 |
|---|---|---|---|
| 内核层代码 | 14,199 行 | 44,886 行 | 用户对比表 |
| 总代码量 | 32,539 行 | 47,725 行 | 用户对比表 |
| 第一方全量（C） | 69,039 行（`wc` 口径 109,534） | — | `docs/GNOS-FACTS.md`、`GNOS-AI-CODING-MANIFESTO.md`（74k code / 103k total） |

**做技术决策以 `docs/GNOS-FACTS.md` 为准**；对比表用于衡量相对差距，不作为源码事实。
旧对比文档（`ANALYSIS.md`、各 `*-vs-GNOS.md`）里的系统调用数、SMP 状态、swap 有无等说法已过时，禁止引用。

## 1. 差距总览

| 维度 | GNOS 现状 | Uinxed | 判定 |
|---|---|---|---|
| 内核层规模 | 14,199 行 | 44,886 行 | Uinxed 约 3 倍，但 GNOS 把大量能力放在用户态/细粒度驱动中，不能直接换算 |
| VFS 核心 | 3,038 + 173 行（`vfs.c`、`dcache.c`） | 5,167 行（`icache`、`superblock`、`inotify`、`fs_txn`） | **缺 icache / superblock 抽象与 fs_txn 事务接口** |
| 文件系统种类 | ext2、自研 fat + fatfs 适配、iso9660、tmpfs、proc、sysfs、kernfs、debugfs | extfs(ext2/3/4)、fatfs、ntfs、isofs、tmpfs、devtmpfs、proc、sysfs、cpio、cgroup | **缺 NTFS / devtmpfs / cpio / cgroup fs；ext 仅到 ext2** |
| ext 深度 | 纯 ext2 语义：`parse_sb()` 只接受 4 个 INCOMPAT 位（FILETYPE/EXTENTS/64BIT/FLEX_BG），RO_COMPAT 全忽略；extent 只读、无 journal、无 csum，写穿透 | 完整 ext2/3/4：清单见 §1.1，含 extent 读写、metadata_csum、journal replay、sparse_super2 | **最大缺口**。已有 extent 只读 + `extfs/log.c` 桩，详见 §1.1 |
| FAT 深度 | 747 行 + 499 行适配 | 18,292 行，基于 ChaN FatFs + 分区卷管理 | 缺分区/多卷管理 |
| 崩溃一致性 | 无日志，靠 write-through + ext2 内存盘 | 文件系统事务 + 预写日志（WAL），带 log mutex | **缺 WAL**；`log.c` 已预留接口 |
| 页缓存 | `src/mm/pagecache.c` | active/inactive 双链表 LRU，统一缓存普通文件内容 | 需补 LRU 分级 |
| swap | `/swapfile` 槽位表 + 缺页换出（`src/mm/swap.c`） | 根镜像作换出后备 + swapfile 挂载语义（禁 `truncate`/`fallocate`） | 缺挂载语义防护 |
| DRM | core/gem/kms/lib + simpledrm/svga/virtio + fbcon + CJK 点阵 | core/gem/kms/lib + simpledrm/virtio + fbcon + klogo | **GNOS 领先**（svga/CJK），仅缺 klogo |
| USB | 仅 XHCI + usb_msc + usb_hid | XHCI/EHCI/OHCI/UHCI 四套 + class(hid/hub/storage) | 缺 3 套 HCI + hub class |
| 存储 | PATA/IDE + AHCI/SATAPI + NVMe + 薄 SCSI | PATA/IDE + AHCI/SATAPI + NVMe（4,339 行含块层核心） | 基本持平，GNOS 多一层薄 SCSI |
| 网络 | e1000 + rtl8139 + rtl8169 + virtio-net | e1000 + rtl8139 + rtl8169（无 virtio-net） | **GNOS 领先** |
| 音频 | hda + calsa 混音 | HDA + SB16 + PC speaker | 缺 SB16 / PC speaker |
| 输入 | ps2 + input_core + evdev | ps2 + evdev（独立事件队列） | 基本持平 |
| 总线 | pci + base/device + subsys | pci + virtpci + i2c-core + base/device | 缺 virtpci、i2c-core |
| 固件/时间 | ACPI 接 ACPICA OSL | acpi/apic/facp/event 1,150 行；time 独立（hpet/rtc/tsc） | 缺 APIC/FACP/event、独立时间源 |
| 杂项 | char(chrdev/kmsg/mem)、hid、nvme 独立 | char 含 tpm、parport（并口 + ppdev） | 缺 TPM / parport |
| 定位 | QEMU 为主 | 自称 Dell PowerEdge R410 真机启动 | 缺真机验证 |

### 1.1 ext4 特性位对照（依据本地 `Uinxed-Kernel/fs/extfs` 源码）

**GNOS 事实**：`src/include/gnos/ext2.h:64,101-106` 定义位；`src/fs/extfs/ext2/ext2.c:857-864` 的
`parse_sb()` 仅以 `known = FILETYPE | EXTENTS | 64BIT | FLEX_BG` 作 INCOMPAT 掩码，其余一律拒绝；
RO_COMPAT 全忽略（`ext2.c:852-855`）。头文件虽定义了 `MMP`/`INLINE`，但不在 `known` 内，实际挂载会被拒。

**Uinxed 事实**：`Uinxed-Kernel/include/fs/extfs/extfs.h:55-88` 定义全套位；
`fs/extfs/super.c:452-490` 给出支持掩码；实现落在 `extents.c`（21 KB）、`extfs_jnl.c`（30 KB）、
`super.c` 的 csum 计算。

**INCOMPAT 位**（是否安全挂载的硬门槛）

| 位 | 值 | GNOS | Uinxed | 说明 |
|---|---|---|---|---|
| FILETYPE | 0x0002 | ✅ | ✅ | dirent 的 file_type 字段 |
| RECOVER | 0x0004 | ❌ | ✅ 支持 | ext3 journal 需 replay |
| JOURNAL_DEV | 0x0008 | ❌ | ❌ 显式拒绝 | 外部 journal 设备 |
| META_BG | 0x0010 | ❌ 拒绝 | ❌ 不在支持掩码 | 组描述符备份布局 |
| EXTENTS | 0x0040 | ⚠️ 仅只读 | ✅ 读写 | extent tree（`extents.c`） |
| 64BIT | 0x0080 | ✅ | ✅ | 64 位块号 |
| MMP | 0x0100 | ❌ 拒绝（虽已定义） | ❌ 不在支持掩码 | 多挂载保护 |
| FLEX_BG | 0x0200 | ✅ | ✅ | 位图在 flex group 内重排 |
| EA_INODE | 0x0400 | ❌ | ❌ 不在支持掩码 | 大 xattr 存 inode |
| DIRDATA | 0x1000 | ❌ | ❌ 不在支持掩码 | 目录内联数据 |
| CSUM_SEED | 0x2000 | ❌ 拒绝 | ✅ | `s_checksum_seed`（super.c:479） |
| LARGEDIR | 0x4000 | ❌ 拒绝 | ✅ | 大目录 htree |
| INLINE_DATA | 0x8000 | ❌ 拒绝（虽已定义） | ❌ 不在支持掩码 | 小文件内联 |
| ENCRYPT | 0x10000 | ❌ | ❌ 不在支持掩码 | 文件名加密 |

**RO_COMPAT 位**（GNOS 全部忽略，这是写坏卷的根源）

| 位 | 值 | GNOS | Uinxed | 说明 |
|---|---|---|---|---|
| SPARSE_SUPER | 0x0001 | ✅ 忽略即可 | ✅ | 稀疏 super 备份 |
| LARGE_FILE | 0x0002 | ✅ 忽略即可 | ✅ | >2 GiB 文件 |
| BTREE_DIR | 0x0004 | ✅ 忽略即可 | ✅ | htree 目录索引 |
| HUGE_FILE | 0x0008 | ⚠️ 忽略 i_size_high | ✅ | 大文件 size 高位 |
| GDT_CSUM | 0x0010 | ⚠️ 忽略 | ✅ | 组描述符校验 |
| DIR_NLINK | 0x0020 | ✅ 忽略即可 | ✅ | 目录 nlink 上限 |
| EXTRA_ISIZE | 0x0040 | ⚠️ 忽略 | ✅ | 额外 inode 字段 |
| QUOTA | 0x0100 | ⚠️ 忽略 | ⚠️ 不在支持掩码→只读 | 配额 inode |
| BIGALLOC | 0x0200 | ⚠️ 忽略 | ⚠️ 显式只读（super.c:473） | 大块分配 |
| METADATA_CSUM | 0x0400 | ❌ **忽略→可挂载但写坏** | ✅ 计算 group/inode/dir/sb 校验 | P0 必修 |
| READONLY | 0x1000 | ⚠️ 忽略 | ⚠️ 不在支持掩码→只读 | 强制只读 |
| PROJECT | 0x2000 | ⚠️ 忽略 | ⚠️ 不在支持掩码→只读 | 项目配额 |
| VERITY | 0x8000 | ⚠️ 忽略 | ⚠️ 不在支持掩码→只读 | 数据完整性 |
| ORPHAN_PRESENT | 0x10000 | ⚠️ 忽略 | ⚠️ 不在支持掩码→只读 | 孤儿 inode |

**COMPAT 位**

| 位 | 值 | GNOS | Uinxed | 说明 |
|---|---|---|---|---|
| HAS_JOURNAL | 0x0004 | ⚠️ 忽略，无 replay | ✅ `extfs_jnl.c` replay | journal 重放 |
| EXT_ATTR | 0x0008 | ✅ 忽略即可 | ✅ | 扩展属性 |
| DIR_INDEX | 0x0020 | ✅ 忽略即可 | ✅ | htree |
| SPARSE_SUPER2 | 0x0200 | ❌ 未识别 | ✅ 用于 ext4 版本判定（super.c:31,37） | 稀疏 super v2 |

**结论**：差距不在“定义了多少宏”，而在三处真实实现——extent 写路径（leaf 分裂/index 增长/unwritten）、
metadata_csum 计算、`journal replay`；对应 Uinxed 的 `extents.c` / `super.c` csum / `extfs_jnl.c`。
落地顺序按 P0：先 `EROFS` 兜底 → `metadata_csum` 卷拒绝写挂载 → extent free → extent 写 → csum 全量 → WAL/journal。

## 2. 阶段路线

### P0 — Ext 家族深度（最高优先，已开工）

**现状**：`src/fs/extfs/` 已建立——`ext2/ext2.c`（块缓存/分配/extent 只读/目录操作/path_walk）、`file.c`（文件/元数据操作）、`log.c` + `ext_journal.h`（ext4 journal 桩）、`ext2_internal.h`（共享 helper）。`vfs.c` 已收进 `src/fs/core/`。

1. **先补安全兜底**：`inode_free_blocks()` / `ext2_truncate()` / `ext2_unlink()` 遇到 extent inode 必须返回 `EROFS`，杜绝把 `i_block[]` 当间接块指针释放（`GNOS-WIP-PORT-PLAN.md` §5.3 已列为 P0 隐患）。
   - 文件：`src/fs/extfs/ext2/ext2.c`
2. **extent 写支持**：leaf 分裂、index 增长、unwritten extent；`ext2_write()` 去掉 “extent 只读” 分支。
   - 文件：`src/fs/extfs/ext2/ext2.c`、`src/fs/extfs/file.c`
3. **metadata_csum**：写入时更新校验和，否则带 `metadata_csum` 的卷挂载后写坏、`e2fsck` 报错。
4. **WAL 落地**：把 `log.c` 的桩升级为 descriptor + commit + replay，带 log mutex；与 Ext 事务接口对接。
   - 文件：`src/fs/extfs/log.c`、`src/fs/extfs/ext_journal.h`

**验收**：`mke2fs -t ext4 -O 64bit,^metadata_csum` 与 `-O metadata_csum` 两类镜像分别挂载；写文件 → 同步 → `e2fsck -fy` 零错误；断电模拟后 replay 一致；`make test` 根文件系统回归通过。

### P1 — VFS 核心抽象与崩溃一致性

1. **icache**：inode 缓存 + 别名链（硬链接身份统一）；文件：`src/fs/core/vfs.c`、`src/include/gnos/vfs.h`。
2. **superblock 抽象**：挂载表与 ops 分发从 ext2 专用解耦；文件：`src/fs/core/vfs.c`。
3. **fs_txn 事务接口**：统一 filesystem transaction，供 P0 的 WAL 调用。
4. **页缓存 LRU**：`src/mm/pagecache.c` 引入 active/inactive 双链表；统一缓存普通文件内容。
5. **swapfile 挂载语义**：挂载时标记 swap 文件，禁止 `truncate`/`fallocate`；文件：`src/fs/core/vfs.c`、`src/mm/swap.c`。

**验收**：`grep` 能定位 `icache`/`superblock`/`fs_txn` 符号；hardlink 两路径 `stat` 同一 inode；swapfile 上 `truncate` 返回 `EPERM`；`make test` 通过。

### P2 — 文件系统种类补齐

1. **devtmpfs**：基于现有 tmpfs + devfs 提供 `/dev` 动态节点。
2. **cpio**：initrd/固件镜像读取。
3. **NTFS 只读**：作为第二挂载/数据盘，先不写。
4. **FAT 分区卷管理**：与 ChaN FatFs 适配层整合分区表/多卷。
   - 文件：`src/fs/fat/`、`src/fs/fatfs/`

**验收**：`mount -t` 能识别新增类型；NTFS 镜像只读遍历 + `cat` 成功；多分区镜像按分区号挂载正确；`make test` 不受影响。

### P3 — 驱动与平台补齐

1. **USB**：EHCI / OHCI / UHCI + hub class（`src/drivers/usb/host/`）。
2. **音频**：SB16 + PC speaker（`src/drivers/char/`）。
3. **总线**：virtpci、i2c-core（`src/drivers/pci/` 旁新增）。
4. **固件/时间**：APIC/FACP/event、独立 time 源 hpet/rtc/tsc（`src/drivers/acpi/`、`src/kernel/time/`）。
5. **杂项**：TPM、parport/ppdev（`src/drivers/char/`）。

**验收**：各驱动 probe 在 QEMU 上可见；`lspci`/`lsusb`（用户态）枚举新增设备；`make test` + `make headless` 无回归。

### P4 — 真机验证

- 在 Dell PowerEdge R410 或等价物理机上启动、挂载 ext4 数据盘、跑 Bash/coreutils 自检。
- **验收**：真机 dmesg 无异常、文件系统读写与 `e2fsck` 通过；验收记录写回本文件。

## 3. 风险与约束

- **BKL 天花板**：大内核锁仍串行化 syscall 派发；新增事务/WAL 并发逻辑必须先明确锁域，不要在 BKL 外假设细粒度锁已存在。
- **本机工具链（已实测 2026-12-16）**：Termux/aarch64 无 `gcc-13`，但 clang 21 + lld 可交叉编译并链接完整 x86-64 内核，本机有 `qemu-system-x86_64`；用 `make CC='clang --target=x86_64-unknown-linux-gnu -fuse-ld=lld -Wno-unknown-warning-option' ... build/GNOSKr.elf` 即可。缺 `mke2fs`/`e2fsck`，ISO/initrd 与 ext 镜像的 e2fsck 验证仍需 x86 环境。
- **dbg.log 不可靠**：早期日志有空洞/交错，`make test` 的 PASS/FAIL 不可只靠 marker，需交叉核对具体 trace 或 GUI 启动。
- **数字口径漂移**：每完成一阶段，同步更新 `docs/GNOS-FACTS.md` 与本文 §1 表格，避免旧数字回流。

## 4. 跟踪方式

每完成一项，在对应任务后标注 `✅ <日期>`；若范围调整，改写任务而非新增平行计划。阶段状态：

- [ ] P0 Ext 家族深度（阶段 0 安全兜底 ✅ 2026-12-16；阶段 1 extent free ✅ 2026-12-16 clang 编译链接通过；阶段 2-4 进行中）
- [ ] P1 VFS 核心抽象与崩溃一致性
- [ ] P2 文件系统种类补齐
- [ ] P3 驱动与平台补齐
- [ ] P4 真机验证

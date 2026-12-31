# pipe 的 O_NONBLOCK 与唤醒：xfce4-session 为什么挂死，以及修了什么

**一句话**：GNOS 的 pipe 读既看不见描述符上的 `O_NONBLOCK`，又可能在跨核时丢掉唤醒。
GLib 的 `GMainContext` 唤醒管道正好同时踩这两点，于是每次同步 GDBus 调用都不返回，
`xfconf` 卡死，`xfce4-session` 停在 "正在启动会话"。修的是内核，不是 GLib。

## 症状

`tools/build-gdbus-fix.sh` 头部留下的原始描述：

> The worker signals completion by writing to the GMainContext wakeup fd. On GNOS
> that wakeup is a pipe whose 1-byte drain loop (`g_wakeup_acknowledge`) does not
> reliably terminate, so `check()`/`dispatch()` never run and the main loop never
> returns.

"reliably" 是关键：有时起、有时不起。这说明不是死逻辑，是竞态。

## GLib 那一侧在等什么

```c
static void
g_wakeup_acknowledge (GWakeup *wakeup)
{
  int res;
  do
    res = read (wakeup->fds[0], &buffer, sizeof (buffer));
  while (res == -1 && errno == EINTR);
}
```

三个前提，缺一就挂：

1. 唤醒 fd 是 **非阻塞** 的（`g_wakeup_new` 用 `O_NONBLOCK` 建管道），空管道读必须立刻
   返回 `-1 / EAGAIN`；
2. `EINTR` 表示"重来"，所以实现方**不能**在有 pending signal 时不断返回 `EINTR`；
3. 写端写字节后，睡眠的读端**一定会被唤醒**。

## 内核这一侧原来做了什么

`src/fs/core/vfs.c` 旧的 `pipe_node_read()`：

```c
    asm volatile("cli");
    while (p->count == 0) {
        if (p->writers == 0) { sti; return 0; }
        if (!me || proc_pending_signals(me)) { sti; return -E_INTR; }
        sched_block_irqoff(WAIT_PIPE);
    }
```

三处与上面三个前提对不上：

- **签名里没有 flags。** `vfs_ops_t.read` 是
  `(vfs_node*, off, buf, len)`，只有节点；`O_NONBLOCK` 在打开文件的描述符上。
  所以"空管道 + 非阻塞"根本区分不出来，一律 park。
- **`EINTR` 反而更糟。** 管道空且进程有 pending signal 时立刻返回 `EINTR`，
  GLib 的 `while (res == -1 && errno == EINTR)` 变成活锁：既不睡也不前进。
- **`cli` 挡不住别的核。** `cli` 只关本核中断。写者在另一个核上把字节写进 `count`
  并调 `sched_wake_reason(WAIT_PIPE)` 时，读者可能还没执行到
  `cur->state = PROC_BLOCKED`；那次 wake 落在"还在跑"的任务上，等于丢掉。
  读者接着睡下去，没有第二次唤醒。这正是"偶尔才挂"的来源。

同一把刀还割了两处：`vfs_file_unref()` 里关写端时 `writers--` 与
`sched_wake_reason()` 不在锁内，读者可能错过 EOF；读端读走数据后唤醒写者同理。

## 修法

**1. 让 stream 看得见描述符的 flags（`src/include/gnos/vfs.h`）**

```c
    int32_t (*read_f)(struct vfs_node *n, uint64_t off, void *buf, uint32_t len, int flags);
    int32_t (*write_f)(struct vfs_node *n, uint64_t off, const void *buf, uint32_t len,
                       int flags);
```

`vfs_file_read()` / `vfs_file_write()` 优先用 `*_f`、回退到旧钩子。加了两个字段而不是
改签名：25 个文件系统的 ops 初始化表一个字都不用动。

**2. pipe 的读写在 `g_proc_lock` 内判条件、在锁内发布 `PROC_BLOCKED`
（`src/fs/core/vfs.c`）**

```c
    for (;;) {
        spin_lock_irq(&g_proc_lock);
        if (p->count > 0) break;
        if (p->writers == 0) { unlock; return 0; }        /* EOF   */
        if (nonblock)        { unlock; return -E_AGAIN; } /* 前提 1 */
        if (!me || proc_pending_signals(me)) { unlock; return -E_INTR; }
        me->wait_reason = WAIT_PIPE;
        me->state       = PROC_BLOCKED;   /* 在锁内宣布要睡 */
        spin_unlock_irq(&g_proc_lock);
        sched_block_published();          /* 再切换 */
    }
```

`g_proc_lock` 正是唤醒方 `sched_wake_reason_locked()` 拿的那把锁。于是两种顺序都安全：

- 读者先拿锁：宣布 BLOCKED → 放锁 → 睡；写者随后拿锁 → 写字节 → 唤醒 → 命中 BLOCKED。
- 写者先拿锁：写字节 → 唤醒（读者还在跑，wake 无效但**无害**）→ 放锁；读者拿锁 → 看见
  `count > 0` → 直接读走，根本不睡。

这就是 `wait_event()` 的 `prepare_to_wait + schedule` 语义。写满时的 park 同样处理，
非阻塞满则返回 `-EAGAIN`（一个字节都没写进去时）。

**3. 新增 `sched_block_published()`（`src/kernel/scheduler/sched_rr.c`）**

调用者已在锁内发布 `PROC_BLOCKED` 并放了锁，这一步只剩上下文切换：

```c
void sched_block_published(void)
{
    proc_t *cur = cpu_self()->current;
    if (!cur) return;
    bkl_leave_for_switch(cur);
    schedule();            /* 自己拿 g_proc_lock；state 已是 BLOCKED */
    bkl_return_from_switch();
}
```

**4. 关端也要在同锁内计数 + 唤醒**：`vfs_file_unref()` 的 pipe 分支把
`writers-- / readers--` 与 `sched_wake_reason_locked(WAIT_PIPE)` 收进 `g_proc_lock`。

## 已经撤掉的绕过

| 绕过 | 现状 |
| --- | --- |
| `src/usr/gdbus-fix/libgio-2.0.so.0.9000.2`（50 ms 心跳补丁的 musl 重建 GLib，1.9 MB） | **删除**，镜像改用 Alpine 原版 libgio |
| `Makefile` 里 fold 之后强行覆盖 libgio | **删除**，只留注释说明原因 |
| `/etc/desktop.conf` 默认 `openbox` | 恢复 `xfce`（真 Xfce on Xorg） |
| prune 掉 `/usr/share/themes`、`/usr/share/icons/hicolor` | 不再 prune：Xfce 的控件主题与图标主题就在这里 |
| `tools/build-gdbus-fix.sh` | 顶部改为 OBSOLETE 记录 + `exit 1`，拒绝误用 |

`src/usr/gdbusrepro.c`（M1–M8 步进日志）**保留**，它是 GLib 层的回归探针。

## 验证

**内核层**：`src/usr/pipetest.c`，已在 `MUSLPROGS` 里编译进 initrd，`/etc/rc` 在拉起
桌面之前跑它，结果进 debugcon 日志。五项：

1. 空管道 + `O_NONBLOCK` → `-1 / EAGAIN`，随后写一个字节能用同一描述符读回；
2. 阻塞读 park，另一进程写 1 字节 → 被唤醒且字节正确；
3. 阻塞读 park，写端关闭 → 返回 `0`（EOF），不挂；
4. 满管道 + `O_NONBLOCK` → `-1 / EAGAIN`；
5. 4 个写者 × 250 字节、每次写 1 字节，读者每字节都要 park 一次、全程不用 `poll()`：
   1000 字节必须一个不少地到齐 —— 这就是跨核丢唤醒的窗口，重复 1000 次去撞它。

任一项失败，`pipetest` 的退出码即失败数，`PIPETEST: FAIL n` 会出现在 `make test` 的日志里。

**变异探测器**：`scripts/dev/cases/pipe.txt`，四条，锚点全部实测命中
（`python3 scripts/dev/sabotage.py src/fs/core/vfs.c scripts/dev/cases/pipe.txt --anchors`）：

- 删掉 `nonblock → -E_AGAIN` 分支：第 1 项应变 `HUNG`；
- 把"锁内发布 BLOCKED"换回 `sched_block_irqoff()`：第 5 项应偶发 `HUNG`；
- 删掉 unref 的 `sched_wake_reason_locked()`：第 3 项应 `HUNG`；
- 删掉读端唤醒写者那一句：写端 park 后应变 `HUNG`。

本机（2 核 3 GB，无 `/dev/kvm`、无 `qemu-system-x86_64`）只能跑到锚点这一层，
`HUNG` 的判定要在有 qemu 的机器上跑：

```sh
SABOTAGE_VERIFY='bash scripts/dev/verify-gnos.sh' \
  python3 scripts/dev/sabotage.py src/fs/core/vfs.c scripts/dev/cases/pipe.txt
```

**整机**：`make KVM=1 guistart`，镜像默认会话已是 `xfce`（真 Xorg 版）。
`gdbusrepro` 的 M1–M8 应跑完；`/tmp/xfce.out` 与 `xfconf-query` 不再挂住。

## 遗留

- `loaders.cache` 与 `gschemas.compiled` 由 `tools/build-alpine-rootfs.sh` 用
  `bwrap`/`chroot` 生成。非 root 且无 bwrap 的机器上会跳过，Xfce 会因图标 loader
  缺失在启动期 abort —— 这是**构建环境**问题，不是本次的内核问题。
- 唤醒仍是按 `wait_reason` 广播（`WAIT_PIPE` 一个值唤醒所有 pipe 睡眠者），
  不是 per-pipe wait queue。正确但会惊群；要不要拆成 `sched_wake_queue()` 的
  per-pipe 队列，等有实测数据再说。

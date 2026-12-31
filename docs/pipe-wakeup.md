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

**5. poll 起来的不止 pipe：单一通道 → 多通道 mask**

修好 pipe 的唤醒还不够。`do_ppoll()` 是 poll/ppoll/select/epoll_wait 的共用核心，它原来
只能"睡在一个通道上"——`wait_tty` 为真睡 `WAIT_TTY`，否则 `wait_net`，否则 `WAIT_PIPE`。
一个 poll 集合里同时有终端、socket 和 GLib 的唤醒管道时，后两者的唤醒全部落空。

于是 `do_ppoll` 顶上挂了一个绕过：

```c
    /* Bound infinite waits to 1 s: the loop re-scans on each expiry ... */
    if (ticks < 0)
        ticks = 100; /* 100 Hz -> 1 second */
```

任何无限 poll 都被改成 1 秒轮询一次。GLib 的 50 ms 心跳补丁之所以"看起来有效"，正是
和这个 1 秒重扫叠在一起：两个超时兜底互相遮丑。

改法：

- `proc_t` 加 `uint32_t wait_mask`（`1 << wait_reason` 的位图，0 表示单通道等待）；
- 新增 `sched_block_any(mask, ticks)`，同时听多个通道，可带截止时间；
- `sched_wake_reason_locked()` 遇到带 mask 的睡眠者按位判断，单通道睡眠者仍按
  `wait_reason` 精确比较；
- `sched_wake_locked()` 与被唤醒后的路径都清掉 mask，避免残留；
- `do_ppoll` 收集本次扫描碰到的所有通道成 mask，交给 `sched_block_any`；
- **删掉 1 秒上限**，无限 poll 重新是真正的无限等待。

顺手补上 `vfs_pipe_writable()` 让 pipe 分支老实报 `POLLOUT`，并置 `wait_pipe = 1`——
之前这一支既不报写就绪也不申请唤醒，写一个别人正在 poll 的 pipe 是唤不醒任何人的。

唤醒通道核对过：tty（`tty_core.c`/`vt.c`）、pty、evdev、socket（`WAIT_NET`）、pipe
（本次修）、eventfd/signalfd（`anonfd.c`/`signalfd.c`）、timerfd（`timerfd.c`，4 处）
都在数据到达时 `sched_wake_reason(WAIT_PIPE)` 或对应通道，所以撤掉 1 秒上限不会让谁
失去唯一的唤醒源。

## 后续：撤掉 1 秒上限后，openrc 早期停在日志不再滚动

原样：`make KVM=1 GNOS_DESKTOP=xfce guistart`，openrc 跑到早期就不再出日志，不继续、
不进入下一个服务，但系统还活着（别的进程照样跑）。

这是上一节那两条改动自己引入的，两处都在 `de9748e` 里：

**① 扫描与入睡之间那一下唤醒会丢（`do_ppoll` + `sched_block_any`）**

do_ppoll 的扫描不能持 `g_proc_lock`（每个 fd 的 probe 各摸各的数据结构，有的还要
睡），于是顺序是：扫描 → 发现都没就绪 → 算 mask → 睡前才置 `PROC_BLOCKED`。若生产
者在"扫描完"到"置 BLOCKED"之间产生数据并 `sched_wake_reason()`，它看到的是还在跑
的任务，wake 落空；读者随后带着 mask 睡下，**再没有第二次唤醒**。

这条窗口一直都在，之前靠 `if (ticks < 0) ticks = 100;` 那 1 秒重扫兜着——最坏卡 1
秒。上限一撤，卡 1 秒变成卡到永远。openrc 早期某个服务在 poll（socket / pipe / tty
都可能）上撞上了，整条引导链就停在那。

修法是标准的 wait_event 套路，给唤醒加**世代计数**：

- `sched_rr.c` 里 `static volatile uint64_t g_wake_seq`，
  `sched_wake_reason_locked()` 进门先 `g_wake_seq++`（**不管有没有叫醒谁**——
  "写数据时没人在睡"这一下也得让世代动，否则扫完就睡的还是它），`sched_wake_locked()`
  与 `sched_wake_queue()` 同样 ++；`sched_wake_seq()` 暴露只读（单个对齐 8 字节读，
  无锁）。
- `do_ppoll` 在**扫描之前** `uint64_t seq0 = sched_wake_seq();`。
- `sched_block_any(mask, ticks, seq)` 改为返回 `int`：进 `g_proc_lock` 后先比
  `g_wake_seq != seq`，不等就**放弃入睡**、原样返回 0，让调用方立刻重扫；相等才置
  `PROC_BLOCKED` 并 `schedule_locked()`（持锁切栈，和 `sched_block_irqoff` 同形）。

代价：世代是全局的，无关的 wake 也会让它动，忙时 poll 可能多扫几轮（每次重扫要
走一遍 fd 表）。这是正确性优先的取舍，记在这。

**② `sched_block_published()` 那套"先置 BLOCKED 再 schedule()"是错的**

上一节我把 pipe 的等待写成：

```c
        me->state = PROC_BLOCKED;
        spin_unlock_irq(&g_proc_lock);   /* ← 窗口 */
        sched_block_published();          /* 里面才 schedule() 取锁 */
```

放锁到 schedule() 重新取锁之间，另一核的唤醒方看见 BLOCKED 就会 `enqueue_fresh()`，
把它挂进运行队列；第三个核从它**过期的 saved_rsp** 恢复它，而本核还在它的内核栈里
执行——两个核一个栈。`sched_rr.c` 里 `enqueue_fresh()` 头顶那段注释（"双插会让两个
核心从两个队列选中它——同一内核栈在两颗核心上同时运行"）说的就是这件事。

sched_rr.c 的 `schedule_locked()` 头注释也早写明白了：判条件、置 BLOCKED、切栈必须
在同一个 `g_proc_lock` 临界区里（Xv6 式）。所以：

- 删掉 `sched_block_published()`；
- 新增 `sched_park_locked()`：**要求调用者已经持有 `g_proc_lock`、已经把 state 置成
  `PROC_BLOCKED`**，它只做 `bkl_leave_for_switch → schedule_locked() →
  bkl_return_from_switch()`，返回时锁已由 `schedule_locked` 的恢复路径放掉；
- `pipe_node_read_f` / `pipe_node_write_f` 的睡眠点改成：

```c
        me->wait_reason = WAIT_PIPE;
        me->state       = PROC_BLOCKED;
        sched_park_locked();   /* 锁一直拿着，直到切走 */
```

这样"判 count → 置 BLOCKED → 切栈"是一条不打断的临界区，唤醒方要么在生产前拿到
锁（读者已 BLOCKED，wake 命中），要么在读者放锁后拿到（读者已切走，不会双跑）；
不存在"已 BLOCKED 但还在跑"的中间态。

`g_wake_seq` 只在 `g_proc_lock` 下写，读是单个 8 字节对齐读，无锁读安全。**

## 已经撤掉的绕过

| 绕过 | 现状 |
| --- | --- |
| `src/usr/gdbus-fix/libgio-2.0.so.0.9000.2`（50 ms 心跳补丁的 musl 重建 GLib，1.9 MB） | **删除**，镜像改用 Alpine 原版 libgio |
| `Makefile` 里 fold 之后强行覆盖 libgio | **删除**，只留注释说明原因 |
| `/etc/desktop.conf` 默认 `openbox` | 恢复 `xfce`（真 Xfce on Xorg） |
| prune 掉 `/usr/share/themes`、`/usr/share/icons/hicolor` | 不再 prune：Xfce 的控件主题与图标主题就在这里 |
| `tools/build-gdbus-fix.sh` | 顶部改为 OBSOLETE 记录 + `exit 1`，拒绝误用 |
| `do_ppoll()` 把无限 poll 砍成 1 秒重扫（`if (ticks < 0) ticks = 100`） | **删除**，改为 `sched_block_any()` 多通道等待 |

`src/usr/gdbusrepro.c`（M1–M8 步进日志）**保留**，它是 GLib 层的回归探针。

## 验证

**内核层**：`src/usr/pipetest.c`，已在 `MUSLPROGS` 里编译进 initrd，`/etc/rc` 在拉起
桌面之前跑它，结果进 debugcon 日志。六项：

1. 空管道 + `O_NONBLOCK` → `-1 / EAGAIN`，随后写一个字节能用同一描述符读回；
2. 阻塞读 park，另一进程写 1 字节 → 被唤醒且字节正确；
3. 阻塞读 park，写端关闭 → 返回 `0`（EOF），不挂；
4. 满管道 + `O_NONBLOCK` → `-1 / EAGAIN`；
5. 4 个写者 × 250 字节、每次写 1 字节，读者每字节都要 park 一次、全程不用 `poll()`：
   1000 字节必须一个不少地到齐 —— 这就是跨核丢唤醒的窗口，重复 1000 次去撞它；
6. `poll(pipe, -1)`（**无截止时间**）必须被写唤醒、500 ms 内返回，连做 20 轮。老实现
   要等 1 秒重扫才返回，所以这条就是"1 秒上限已撤、真唤醒生效"的证据；它同时罩着
   `sched_block_any` 的世代检查（丢一次就是永久等待，不是慢 1 秒）。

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

- `loaders.cache` / `gschemas.compiled` / `mime/globs` 由
  `tools/build-alpine-rootfs.sh` 在 rootfs 里跑三个 trigger 生成。原来只有 bwrap 或
  root 两条路，普通用户 + 免密 sudo 的构建（CI 容器、开发 VM 的常态）三条都走不通，
  三件套静默跳过，只剩一句 "xfce will abort on icons" —— 而那不是警告，是必然 abort：
  没有 loaders.cache，gdk-pixbuf 解不了任何一种图标，xfce4-session 在启动期就退出。
  已补第三条路径（`$SUDO chroot`），实测三件套全部生成。
- 唤醒仍按 `wait_reason` 广播（`WAIT_PIPE` 一值唤醒所有 pipe 睡眠者），pipe 之间没有
  自己的等待队列。正确，但一次写会惊动所有 pipe 睡眠者；`sched_wake_queue()` 的
  per-queue 队列已经有现成机制（mqueue/DRM 在用），要不要把 pipe 也搬过去，等有
  CPU 占用的实测数据再定。
- 世代是全局的：任何 wake 都让它动，忙时 poll 会多扫几轮。要精确到"只关心我这几
  个通道"，得给每个通道各配一个世代或 per-waitqueue 队列，代价更大，先不做。

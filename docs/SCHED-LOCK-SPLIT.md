# 调度器锁拆分计划（基于 `ab9dd1ca` 之后的源码）

> 目标：把单一 `g_proc_lock` 拆成每核运行队列锁 + 独立 cgroup/进程表锁，
> 让不同核能并行调度。这是一次**分阶段**的内核核心重构，不能一次改完。

## 现状（源码事实）

| 项目 | 事实 |
|---|---|
| 全局锁 | `src/kernel/proc.c:138` `static spinlock_t g_proc_lock`，`schedule()` 在**整个** `schedule_locked()` 期间持有 |
| 直接引用 | 69 处 `g_proc_lock`（`src/kernel/proc.c` + 头文件注释） |
| cgroup 依赖 | `src/kernel/cgroup/cgroup.c` 30 处、`cgroup_fs.c` 28 处通过 `sched_lock()`/`sched_unlock()` 使用同一把锁 |
| 运行队列 | `NR_RQ=4`，`g_rqs[4]`；16 个核用 `id % NR_RQ` 映射，空闲核从最满的队列偷任务 |
| 跨锁切换 | `g_proc_lock` **跨** `switch_context()` 持有，由恢复方释放（`schedule_locked()` 注释） |
| BKL | 独立机制：`g_bkl` 由 `isr_dispatch` 在每次 ring3 trap 获取，`bkl_held` 跨上下文切换转移 |

## 阶段 1（已完成）：每核队列携带自己的锁

- `rq_t` 增加 `spinlock_t lock`。
- `rq_enqueue()` / `rq_dequeue()` / `rq_pick_best()` 用 `q->lock` 保护 treap 与时钟字段。
- 锁顺序统一为 **`g_proc_lock` → `rq.lock`**；所有调用点原本就在 `g_proc_lock` 下，
  因此嵌套安全，不改变外部行为。

**边界（重要）**：阶段 1 只是结构准备。`schedule_locked()` 和 `sched_tick()` 里
直接写 `q->vtime` 的路径仍只受 `g_proc_lock` 保护，**当前没有真正的并行收益**，
互斥仍由全局锁提供。真正的拆分必须完成阶段 2/3。

## 阶段 2：cgroup 锁独立

1. 在 `cgroup.c` 引入 `g_cg_lock` + `cg_lock()`/`cg_unlock()`。
2. 把 `cgroup.c` / `cgroup_fs.c` 的 58 处 `sched_lock()`/`sched_unlock()` 换成 `cg_*`。
3. 调度器调用 `cg_charge_runtime()` / `cg_chain_frozen()` / `cg_park()` 时改为持 `g_cg_lock`。

**难点**：`rq_enqueue()` 里调用 `cg_eff_latency_locked()`，`rq_pick_dispatch()` 里
调用 `cg_chain_frozen()` / `cg_park()`——锁顺序必须全局一致，否则会出现
`g_proc_lock → g_cg_lock` 与 `g_cg_lock → g_proc_lock` 的反转死锁。

## 阶段 3：调度器只拿每核队列锁

- `schedule()` 改为只持当前核 `rq.lock`，不再持 `g_proc_lock`。
- 跨核唤醒/work-stealing 需要同时锁两个队列，必须按固定下标顺序加锁（防反转）。
- `switch_context()` 跨锁的规则要重写：当前"由恢复方解锁"的约定依赖全局锁，
  逐队列锁下需要明确谁是解锁者。

## 阶段 4：进程表独立锁

把进程表、pid 哈希、`bkl_held` 等从 `g_proc_lock` 中拆到专用锁，
完成后的锁层级应写进 `smp.h` 的注释里（现在那段注释仍写着"everything else
under the BKL"）。

## 验证方法

```sh
make CC=gcc-12          # 本环境无 gcc-13
make test               # 无头 QEMU，-smp 4
```

每次阶段后必须跑 `make test`，重点看：多核并发唤醒、cgroup throttle/freeze、
fork/exec 后的首次切换、panic 路径。阶段 3/4 的竞态用普通启动很难暴露，
必须靠 `-smp 4` 的反复压力测试。

## 已修的相关 bug

`sched_tick()` 原先无条件调用 `bkl_return_from_switch()`，而 `schedule()` 在
"自我重选"或"无可运行任务"分支并不释放 BKL，导致对非递归锁二次获取而死锁。
已改为先 `bkl_leave_for_switch(cur)`（提交 `76a59888`）。

/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sched_eevdf.c — EEVDF 运行队列策略。
 *
 * 从 proc.c 拆出的 EEVDF 部分：treap 按 (虚拟截止时间, pid) 排序，
 * vlag / eligibility 决定谁有资格先跑。通用的调度循环、锁、阻塞/唤醒
 * 路径在 sched_rr.c；进程表、fork/exec/wait/signal 仍留在 proc.c。
 *
 * 虚拟时间是 1/1024 tick 的定点数，这样 cgroup 加权记账里的小步进不会
 * 舍入成 0 —— 否则一个 256 倍权重的任务永远等不到截止时间到期，也就
 * 永远不会让出 CPU。堆键、截止时间和 slice 都用这个单位，只有 `used`
 * 真实 tick 在记账点换算。
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/proc.h>
#include <gnos/cgroup.h>
#include <gnos/debugcon.h>

/* cpu.latency (0..19, effective = cgroup 祖先链上的最大值) 缩放 EEVDF
 * slice：每 5 级减半，从默认 5 tick 一直到 1 tick 下限。slice 越短意味着
 * 虚拟截止时间 (vruntime + slice) 越早，延迟敏感任务唤醒后更快被选中，
 * 代价是更多抢占、更低吞吐。VIRT_UNIT 是 1 个真实 tick 的虚拟时间单位。 */
static uint64_t slice_for_latency(int32_t eff)
{
    if (eff < 0)
        eff = 0;
    unsigned shift = (unsigned)eff / 5;
    uint64_t slice = (uint64_t)(EEVDF_SLICE_TICKS * VIRT_UNIT) >> shift;
    return slice < VIRT_UNIT ? VIRT_UNIT : slice;
}

/* `used` 个真实 tick 在有效权重 `w` 下的虚拟时间增量
 * (CG_NICE0 == 1024 为一个默认任务): dvr = used * 2^20 / w。 */
uint64_t virt_delta(uint64_t used, uint32_t w)
{
    if (w == 0)
        w = 1;
    return (used << (VIRT_SHIFT + 10)) / w;
}

/* ---- EEVDF run queue: treap + vlag/eligibility -------------------------
 * 任务按 (虚拟截止时间, pid) 排序。任务的 vlag（队列虚拟时钟减去它的
 * vruntime）<= 0 时它是 ELIGIBLE 的：消耗的份额没有超过公平份额。
 * pick() 把 CPU 交给截止时间最早的 eligible 任务；没有 eligible 任务时
 * 让最接近 eligible 的任务运行，这正是 EEVDF 的规定。vlag 跨睡眠保留，
 * 所以睡过头的任务重新进入时是 eligible，而霸占 CPU 的任务重新进入时
 * 欠着时间。 */
static int key_before(proc_t *a, proc_t *b)
{
    if (a->deadline != b->deadline)
        return a->deadline < b->deadline;
    return a->pid < b->pid; /* deterministic tie-break */
}

static proc_t *tr_merge(proc_t *l, proc_t *r)
{
    if (!l)
        return r;
    if (!r)
        return l;
    if (l->tprio > r->tprio) {
        l->tr = tr_merge(l->tr, r);
        return l;
    }
    r->tl = tr_merge(l, r->tl);
    return r;
}

static proc_t *tr_insert(proc_t *root, proc_t *p)
{
    if (!root) {
        p->tl = p->tr = NULL;
        return p;
    }
    if (key_before(p, root)) {
        root->tl = tr_insert(root->tl, p);
        if (root->tl->tprio > root->tprio) {
            proc_t *l = root->tl;
            root->tl  = l->tr;
            l->tr     = root;
            root      = l;
        }
    } else {
        root->tr = tr_insert(root->tr, p);
        if (root->tr->tprio > root->tprio) {
            proc_t *r = root->tr;
            root->tr  = r->tl;
            r->tl     = root;
            root      = r;
        }
    }
    return root;
}

static proc_t *tr_delete(proc_t *root, proc_t *p)
{
    if (!root)
        return NULL;
    if (root == p)
        return tr_merge(p->tl, p->tr);
    if (key_before(p, root))
        root->tl = tr_delete(root->tl, p);
    else
        root->tr = tr_delete(root->tr, p);
    return root;
}

static proc_t *tr_leftmost(proc_t *root)
{
    while (root && root->tl)
        root = root->tl;
    return root;
}

/* 中序遍历 = 截止时间递增。第一个 eligible 节点就是选中者；
 * ineligible 节点按 vlag 竞争作为后备。 */
static void tr_pick(proc_t *root, rq_t *q, proc_t **elig, proc_t **fb, int64_t *fb_vlag)
{
    if (!root || (*elig && *fb))
        return;
    tr_pick(root->tl, q, elig, fb, fb_vlag);
    if (*elig && *fb)
        return;
    int64_t vlag = (int64_t)q->vtime - (int64_t)root->vruntime;
    if (vlag <= 0) {
        if (!*elig)
            *elig = root;
    } else if (!*fb || vlag < *fb_vlag) {
        *fb      = root;
        *fb_vlag = vlag;
    }
    tr_pick(root->tr, q, elig, fb, fb_vlag);
}

void rq_enqueue(rq_t *q, proc_t *p)
{
    spin_lock(&q->lock);
    /* 每次 (重新) 入队都按 cgroup 的有效 cpu.latency 刷新 slice，
     * 这样 cpu.latency 写入在下一个调度点立即生效。g_proc_lock 在这里
     * 持有，也保护 cgroup 树，所以 cg_eff_latency_locked() 无需自己的锁。 */
    p->slice = slice_for_latency(cg_eff_latency_locked(p->cg));
    /* EEVDF 放置：任务带着记住的 vlag 回来，相对本队列的虚拟时钟定位。
     * 钳到放置下界，防止任务靠着欠账把自己插到队列最前面。 */
    p->vruntime = (uint64_t)((int64_t)q->vtime - p->vlag);
    if ((int64_t)(p->vruntime - q->min_vtime) < 0) {
        p->vruntime = q->min_vtime;
        p->vlag     = (int64_t)q->vtime - (int64_t)p->vruntime;
    }
    p->deadline = p->vruntime + p->slice;
    q->root     = tr_insert(q->root, p);
    q->count++;
    proc_t *lm = tr_leftmost(q->root);
    if (lm && (int64_t)(lm->vruntime - q->min_vtime) > 0)
        q->min_vtime = lm->vruntime;
    spin_unlock(&q->lock);
}

void rq_dequeue(rq_t *q, proc_t *p)
{
    spin_lock(&q->lock);
    q->root = tr_delete(q->root, p);
    if (q->count)
        q->count--;
    proc_t *lm = tr_leftmost(q->root);
    if (lm && (int64_t)(lm->vruntime - q->min_vtime) > 0)
        q->min_vtime = lm->vruntime;
    spin_unlock(&q->lock);
}

/* 从一个队列里挑出下一个任务并摘下。任务的 vlag 在离开前按本队列时钟
 * 结算，这样搬运路径可以在 steal 把它搬到别的队列时重新基准化。 */
static proc_t *rq_pick_best(rq_t *q)
{
    spin_lock(&q->lock);
    proc_t *elig = NULL, *fb = NULL;
    int64_t fb_vlag = 0;
    tr_pick(q->root, q, &elig, &fb, &fb_vlag);
    proc_t *pick = elig ? elig : fb;
    if (!pick) {
        spin_unlock(&q->lock);
        return NULL;
    }
    pick->vlag = (int64_t)q->vtime - (int64_t)pick->vruntime;
    q->root    = tr_delete(q->root, pick);
    if (q->count)
        q->count--;
    proc_t *lm = tr_leftmost(q->root);
    if (lm && (int64_t)(lm->vruntime - q->min_vtime) > 0)
        q->min_vtime = lm->vruntime;
    spin_unlock(&q->lock);
    return pick;
}

/* 挑出下一个可派发任务，把仍赖在运行队列里的冻结任务停车。冻结不会
 * 同步地把每个成员摘下队列，所以 picker 是 freezer 保证的后半段。
 * 调用者持 g_proc_lock。 */
proc_t *rq_pick_dispatch(rq_t *q)
{
    for (;;) {
        proc_t *p = rq_pick_best(q);
        if (!p || !cg_chain_frozen(p))
            return p;
        cg_park(p);
    }
}

/* 把进程放到它的运行队列上，slice 全新。调用者持 g_proc_lock。
 * cgroup 被节流或冻结的任务改为停车 (WAIT_CGROUP)；周期回绕或
 * cgroup.freeze 解冻时再释放。这是所有唤醒/入队路径的唯一收敛点。 */
void enqueue_fresh(proc_t *p)
{
#ifdef SYSTRACE
    if (p->name[0] == 'd' && p->name[1] == 'r' && p->name[2] == 'm') {
        extern void dbg_puts(const char *);
        dbg_puts("ENQ ");
        dbg_puts(p->name);
        dbg_puts("\n");
    }
#endif
    /* 已在运行队列 (PROC_READY) 的任务绝不能二次插入：rq_enqueue 是 treap
     * 插入，双插会让节点同时出现在两处，让两个核心从两个队列选中它 ——
     * 同一内核栈在两颗核心上同时运行，覆盖彼此的 switch_context 返回槽。
     * 唤醒路径 (sched_wake, SIGCONT, SIGKILL) 只对 BLOCKED/STOPPED 任务
     * 调到此处，所以这个守卫不会吞掉合法的首次入队。 */
    if (p->state == PROC_READY)
        return;
    if (cg_chain_frozen(p) || cg_chain_throttled(p)) {
        cg_park(p);
        return;
    }
    int want = proc_pick_cpu(p);
    if (p->rq_cpu < 0 || p->rq_cpu >= NR_RQ || !(proc_cpu_mask_of(p) & (1u << p->rq_cpu)))
        p->rq_cpu = want;
    if (!p->tprio)
        p->tprio = (uint32_t)(p->pid * 0x9E3779B9u) ^ 0x85EBCA6Bu;
    /* 排队 ⟺ 没在跑：丢掉残留的 "on a cpu" 标签。 */
    p->on_cpu = -1;
    rq_enqueue(&g_rqs[p->rq_cpu], p);
    p->state = PROC_READY;
}

/* 把一个已排队 (READY) 的任务从运行队列摘下 —— 退出/杀死路径用。
 * 调用者持 g_proc_lock；对不在队列上的任务空操作。 */
void rq_remove(proc_t *p)
{
    if (p->state != PROC_READY || p->rq_cpu < 0 || p->rq_cpu >= NR_RQ)
        return;
    p->vlag = (int64_t)g_rqs[p->rq_cpu].vtime - (int64_t)p->vruntime;
    rq_dequeue(&g_rqs[p->rq_cpu], p);
    p->rq_cpu = -1;
}

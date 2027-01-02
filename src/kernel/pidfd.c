/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pidfd.c — pidfd_open(434) / pidfd_send_signal(424) / pidfd_getfd(438).
 * (GPLv2)
 *
 * The descriptor is an anonymous VFS node whose private data is the pid,
 * which is enough to make the reference stable: the node keeps the process
 * slot alive for as long as the descriptor exists, so signalling through it
 * can never reach a recycled pid.
 */
#include <stdint.h>

#include <gnos/pidfd.h>
#include <gnos/proc.h>
#include <gnos/signal.h>
#include <gnos/anonfd.h>
#include <gnos/vfs.h>
#include <gnos/heap.h>
#include <gnos/kstring.h>
#include <gnos/syscall.h>
#include <gnos/types.h>
#include <gnos/vmm.h>

#define PIDFD_NONBLOCK 0x800 /* O_NONBLOCK (04000 octal), Linux x86_64 */

typedef struct {
    int pid;
} pidfd_t;

static int32_t pidfd_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)n;
    (void)off;
    (void)buf;
    (void)len;
    return 0; /* a pidfd is not readable */
}

static int32_t pidfd_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)n;
    (void)off;
    (void)buf;
    (void)len;
    return -E_INVAL;
}

/* Linux 6.13 pidfd_info（pidfd ioctl 的 ABI）。Rust std 用到的版本只看到
 * exit_code 为止（64 字节），6.15 之后扩到 72 字节；两者都接受，只回写调用
 * 方传入结构的大小，避免把旧调用方的栈写坏。 */
typedef struct {
    uint64_t mask;
    uint64_t cgroupid;
    uint32_t pid, tgid, ppid;
    uint32_t ruid, rgid, euid, egid, suid, sgid, fsuid, fsgid;
    int32_t  exit_code;
    uint32_t coredump_mask;
    uint32_t spare1;
} pidfd_info_t;

#define PIDFD_INFO_PID      (1ULL << 0)
#define PIDFD_INFO_CREDS    (1ULL << 1)
#define PIDFD_INFO_CGROUPID (1ULL << 2)
#define PIDFD_INFO_EXIT     (1ULL << 3)

#define PIDFD_GET_INFO_64 _IOC(_IOC_READ | _IOC_WRITE, 0xFF, 11, 64)
#define PIDFD_GET_INFO_72 _IOC(_IOC_READ | _IOC_WRITE, 0xFF, 11, 72)

static int32_t pidfd_ioctl(vfs_node_t *n, uint64_t cmd, uint64_t arg)
{
    if (!n || !n->priv)
        return -E_BADF;
    if (cmd != PIDFD_GET_INFO_64 && cmd != PIDFD_GET_INFO_72)
        return -E_NOTTY;
    uint32_t sz = _IOC_SIZE(cmd);
    if (!user_ptr_ok(arg, sz))
        return -E_FAULT;

    proc_t *t = proc_by_pid(((pidfd_t *)n->priv)->pid);
    if (!t)
        return -E_SRCH;

    uint64_t req = *(const uint64_t *)(uintptr_t)arg;
    pidfd_info_t info;
    memset(&info, 0, sizeof info);
    info.mask = (req & (PIDFD_INFO_PID | PIDFD_INFO_CREDS | PIDFD_INFO_CGROUPID |
                        PIDFD_INFO_EXIT)) |
                PIDFD_INFO_PID | PIDFD_INFO_CREDS;
    /* GNOS 不建模 cgroup 路径；不声称提供 CGROUPID。 */
    info.mask &= ~PIDFD_INFO_CGROUPID;

    info.pid  = (uint32_t)t->pid;
    info.tgid = (uint32_t)t->tgid;
    info.ppid = (uint32_t)t->ppid;
    info.ruid = t->uid;
    info.rgid = t->gid;
    info.euid = t->euid;
    info.egid = t->egid;
    info.suid = t->suid;
    info.sgid = t->sgid;
    info.fsuid = t->fsuid;
    info.fsgid = t->fsgid;

    if (info.mask & PIDFD_INFO_EXIT) {
        if (t->state == PROC_ZOMBIE) {
            info.exit_code = t->term_sig ? (int32_t)(t->term_sig & 0x7f)
                                         : (int32_t)((t->exit_status & 0xff) << 8);
        } else {
            info.mask &= ~PIDFD_INFO_EXIT;
        }
    }
    memcpy((void *)(uintptr_t)arg, &info, sz < sizeof(info) ? sz : sizeof(info));
    return 0;
}

/* pidfd 在目标进程退出（僵尸）或已经消失时变为可读，供 GLib/Rust 的
 * event loop 监听。 */
static int32_t pidfd_poll(vfs_node_t *n, int16_t events, int16_t *revents)
{
    int16_t r = 0;
    proc_t *t = (n && n->priv) ? proc_by_pid(((pidfd_t *)n->priv)->pid) : NULL;
    if (events & POLLIN) {
        if (!t || t->state == PROC_ZOMBIE)
            r |= POLLIN;
    }
    *revents = r;
    return 0;
}

static void pidfd_release(vfs_node_t *n)
{
    if (n && n->priv)
        kfree(n->priv);
}

static const vfs_ops_t g_pidfd_ops = {
    .read    = pidfd_read,
    .write   = pidfd_write,
    .ioctl   = pidfd_ioctl,
    .poll    = pidfd_poll,
    .release = pidfd_release,
};

/* Resolve a pidfd descriptor to the process it names.  Exported so the
 * other "operate on someone else's memory" calls can share it. */
/* The pid named by a pidfd descriptor, independent of whether the target's
 * process-table slot is still around: a pidfd outlives waitpid() reaping, and
 * waitid(P_PIDFD) on an already-reaped child must fail with ECHILD rather
 * than EBADF.  Returns -1 if fd is not a pidfd. */
int pidfd_target_pid(int fd)
{
    int h = fd_handle(fd);
    if (h < 0)
        return -1;
    const vfs_node_t *n = vfs_file_node(h);
    if (!n || n->ops != &g_pidfd_ops || !n->priv)
        return -1;
    return ((pidfd_t *)n->priv)->pid;
}

proc_t *pidfd_proc_of(int fd)
{
    int pid = pidfd_target_pid(fd);
    return pid >= 0 ? proc_by_pid(pid) : NULL;
}

int64_t sys_pidfd_open(uint64_t pid, uint64_t flags)
{
    if (flags & ~PIDFD_NONBLOCK)
        return -E_INVAL;
    if ((int)pid <= 0)
        return -E_INVAL;
    proc_t *target = proc_by_pid((int)pid);
    if (!target)
        return -E_SRCH;

    pidfd_t *pf = kmalloc(sizeof(pidfd_t));
    if (!pf)
        return -E_NOMEM;
    pf->pid = (int)pid;

    int h = vfs_anon_open(VFS_ANON, &g_pidfd_ops, pf,
                          O_RDONLY | (flags & PIDFD_NONBLOCK));
    if (h < 0) {
        kfree(pf);
        return h;
    }
    return anon_bind(h, 0);
}

int64_t sys_pidfd_send_signal(uint64_t pidfd, uint64_t sig, uint64_t uinfo, uint64_t flags)
{
    (void)uinfo; /* siginfo delivery not supported */
    if (flags)
        return -E_INVAL;
    proc_t *target = pidfd_proc_of((int)pidfd);
    if (!target)
        return -E_BADF;
    return proc_signal(target, (int)sig) == 0 ? 0 : -E_INVAL;
}

/* Not implemented: handing a descriptor from one process to another needs
 * the file table to be shared across a pidfd, which GNOS does not model. */
int64_t sys_pidfd_getfd(uint64_t pidfd, uint64_t targetfd, uint64_t flags)
{
    (void)pidfd;
    (void)targetfd;
    (void)flags;
    return -E_NOSYS;
}

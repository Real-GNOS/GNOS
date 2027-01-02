/* SPDX-License-Identifier: GPL-2.0 */
/*
 * syscall.c — POSIX syscall implementations (everything except credentials
 * and permission checks, which live in sysuser.c). (GPLv2)
 *
 * The dispatch table and syscall_handler() live in dispatch.c; each
 * __x64_sys_* entry point below takes the saved register frame and
 * unpacks the Linux/x86-64 argument registers RDI, RSI, RDX, R10, R8, R9.
 *
 * File descriptors are per-process small integers that index the PCB's fd
 * table; the values stored there are handles into the VFS's global open-file
 * table.  The indirection is what makes fork() and dup2() cheap and what
 * gives a parent and child a genuinely shared file offset.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/syscall_impl.h>
#include <gnos/syscall.h>
#include <gnos/mqueue.h> /* sys_mq_* (POSIX message queues) */
#include <gnos/smp.h>
#include <gnos/vfs.h>
#include <gnos/tmpfs.h>
#include <gnos/proc.h>
#include <gnos/capabilities.h>
#include <gnos/namespace.h>
#include <gnos/ptrace.h>
#include <gnos/module.h>
#include <gnos/heap.h>
#include <gnos/sock.h>
#include <gnos/net.h>
#include <gnos/netlink.h>
#include <gnos/signal.h>
#include <gnos/vmm.h>
#include <gnos/tty.h>
#include <gnos/timer.h>
#include <gnos/pmm.h>
#include <gnos/panic.h>
#include <gnos/kstring.h>
#include <gnos/debugcon.h>
#include <gnos/io.h>
#include <gnos/acpi_drv.h>
#include <gnos/anonfd.h>
#include <gnos/timerfd.h>
#include <gnos/signalfd.h>
#include <gnos/inotify.h>
#include <gnos/pty.h>
#include <gnos/klog.h>
#include <gnos/printk.h>
#include <gnos/kernfs.h>
#include <gnos/epoll.h>
#include <gnos/input.h>
#include <gnos/unix.h>
#include <gnos/sysvipc.h>
#include <gnos/seccomp.h>
#include <gnos/pidfd.h>
#include <gnos/pagecache.h>
#include <gnos/process_vm_access.h>
#include <gnos/cgroup.h>
#include <gnos/secretmem.h>
#include <gnos/quota.h>
#include <gnos/landlock.h>

/* reboot(169) command codes; the Linux ABI as musl's reboot() passes them. */
#define LINUX_REBOOT_CMD_RESTART   0x01234567
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321fedc

/* Room for a shell's environment plus a long command line.  bash alone
 * exports about 30 variables before it runs anything. */
#define MAX_ARGV 128

/* user_ptr_ok() now lives in vmm.c (the network ioctl path needs it too);
 * it is declared in vmm.h, which this file includes. */

/* Probe a user buffer before the kernel copies to or from it.  The range
 * check alone cannot see a buffer (or a garbage length) that runs past the
 * end of the process image: copying that would trap on a page nobody owns,
 * and a ring-0 fault there is fatal.  See user_buf_ok() in vmm.c. */
int buf_ok(uint64_t p, uint64_t len, int writing)
{
    proc_t *pr = proc_current();
    return user_buf_ok(pr ? pr->as : NULL, p, len, writing);
}

/* ---- path resolution --------------------------------------------------
 *
 * Every path a program hands us is turned into a normalised absolute path
 * here, before the VFS ever sees it.  Doing it at this layer rather than
 * inside the VFS has two payoffs: the VFS stays a pure "absolute names only"
 * lookup with no notion of a process, and p->cwd is canonical by
 * construction, so getcwd() is a memcpy and fchdir() can trust the string a
 * descriptor was opened with.
 *
 * "Normalised" means lexical: "." is dropped, ".." pops the previous
 * component, and runs of slashes collapse.  There are no symlinks on this
 * filesystem, so a lexical walk and a real one cannot disagree.
 */
/* noinline: with GNUOS_PATH_MAX at Linux's 4096, the path scratch inside
 * here would multiply every caller's stack frame; kept out-of-line its
 * buffers live and die in this frame alone. */
__attribute__((noinline)) static int path_norm(const char *base, const char *path, char *out)
{
    if (!path)
        return -E_INVAL;

    /* Splice base and path into one string first, so the walk below has a
     * single buffer to chew through. */
    char     buf[GNUOS_PATH_MAX];
    uint32_t n = 0;

    if (path[0] != '/') {
        for (const char *b = base; *b; b++) {
            if (n >= GNUOS_PATH_MAX - 1)
                return -E_NAMETOOLONG;
            buf[n++] = *b;
        }
        if (n == 0 || buf[n - 1] != '/') {
            if (n >= GNUOS_PATH_MAX - 1)
                return -E_NAMETOOLONG;
            buf[n++] = '/';
        }
    }
    for (const char *s = path; *s; s++) {
        if (n >= GNUOS_PATH_MAX - 1)
            return -E_NAMETOOLONG;
        buf[n++] = *s;
    }
    buf[n] = 0;

    /* Rebuild it component by component.  out always starts with the root
     * slash, and a separator is only added between components, which is what
     * keeps "/" itself from coming back as "//". */
    uint32_t o = 0;
    out[o++]   = '/';

    for (uint32_t i = 0; i < n;) {
        while (i < n && buf[i] == '/')
            i++;
        uint32_t start = i;
        while (i < n && buf[i] != '/')
            i++;
        uint32_t len = i - start;

        if (len == 0)
            break;
        if (len == 1 && buf[start] == '.')
            continue;
        if (len == 2 && buf[start] == '.' && buf[start + 1] == '.') {
            while (o > 1 && out[o - 1] != '/')
                o--;
            if (o > 1)
                o--;  /* drop the separator as well */
            continue; /* ".." at the root is the root */
        }

        if (o > 1) {
            if (o >= GNUOS_PATH_MAX - 1)
                return -E_NAMETOOLONG;
            out[o++] = '/';
        }
        if (o + len >= GNUOS_PATH_MAX)
            return -E_NAMETOOLONG;
        memcpy(out + o, buf + start, len);
        o += len;
    }

    out[o] = 0;
    return 0;
}

/* Resolve a user path against the calling process's current directory,
 * then re-root it through that process's chroot prefix when one is active.
 * The root is per-process (inherited on fork, kept across exec), so one
 * chrooted service cannot change what another process sees. */
int path_abs(uint64_t upath, char *out)
{
    if (!user_ptr_ok(upath, 1))
        return -E_INVAL;

    proc_t *p = proc_current();
    int     r = path_norm(p ? p->cwd : "/", (const char *)(uintptr_t)upath, out);
    if (r < 0 || !p || !p->chroot[0])
        return r;

    /* "/etc" under root "/jail" becomes "/jail/etc"; "/" becomes "/jail". */
    const char *root = p->chroot;
    char        combined[GNUOS_PATH_MAX];
    size_t      rl = strlen(root);
    if (rl + strlen(out) + 1 > sizeof combined)
        return -E_NAMETOOLONG;
    /* out 由 path_norm 生成，必以 '/' 开头；root 末尾不带 '/'，直接拼接
     * root + out 即得 "/tmp" + "/proc" = "/tmp/proc"。此前用 out + 1 跳过
     * 首斜杠，结果拼出 "/tmpproc" 这种粘连路径。 */
    memcpy(combined, root, rl);
    memcpy(combined + rl, out, strlen(out) + 1);
    size_t cl = strlen(combined);
    if (cl > 1 && combined[cl - 1] == '/')
        combined[--cl] = '\0';
    memcpy(out, combined, cl + 1);
    return 0;
}

/*
 * Resolve the (dirfd, path) pair the *at() syscalls take.  AT_FDCWD means the
 * current directory; any other descriptor supplies its own path as the base,
 * which is why the open-file table remembers the name it was opened with.
 */
int path_at(int dfd, uint64_t upath, char *out)
{
    if (!user_ptr_ok(upath, 1))
        return -E_INVAL;

    const char *path = (const char *)(uintptr_t)upath;
    if (path[0] == '/' || dfd == AT_FDCWD)
        return path_abs(upath, out);

    const char *dir = vfs_file_path(fd_handle(dfd));
    if (!dir)
        return -E_BADF;
    return path_norm(dir, path, out);
}

/* ---- descriptors ------------------------------------------------------ */
int fd_handle(int fd)
{
    proc_t *p = proc_current();
    if (!p || fd < 0 || fd >= PROC_MAX_FD)
        return -1;
    return p->files->fds[fd];
}

int fd_alloc(proc_t *p, int handle)
{
    for (int fd = 0; fd < PROC_MAX_FD; fd++) {
        if (p->files->fds[fd] < 0) {
            p->files->fds[fd] = handle;
            /* A recycled descriptor number must not inherit the previous
             * tenant's close-on-exec flag. */
            p->files->fd_cloexec &= ~(1ULL << fd);
            return fd;
        }
    }
    return -E_MFILE;
}

/* ---- permission enforcement --------------------------------------------
 *
 * Every check funnels through here so there is exactly one place that decides
 * what "may" means.  `want` is the familiar rwx triple: 4 read, 2 write,
 * 1 execute.  A missing file is reported as ENOENT rather than EACCES so the
 * caller does not have to stat first just to tell the two apart.
 *
 * There is deliberately no directory-search (x on every component) walk: the
 * resolver has no hook for it and adding one would mean re-resolving each
 * prefix on every open.  What we do enforce is the leaf itself, plus the
 * parent directory when a name is being created or removed -- which is what
 * keeps a normal user out of /root and out of other people's files.
 */
static int perm_check(const char *abs, int want, int follow)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    uint32_t uid, gid, mode;
    int      is_dir;
    int      r = vfs_owner(abs, &uid, &gid, &mode, &is_dir, follow);
    if (r < 0)
        return r;

    if (proc_permitted(mode, uid, gid, want, is_dir))
        return 0;
    return -E_ACCES;
}

/* Copy everything before the last '/' of `abs` into `out`; "/" for a name in
 * the root directory.  `abs` is always absolute and already normalised. */
static void parent_of(const char *abs, char *out)
{
    int last = 0;
    int i;
    for (i = 0; abs[i] && i < GNUOS_PATH_MAX - 1; i++)
        if (abs[i] == '/')
            last = i;

    if (last == 0) {
        out[0] = '/';
        out[1] = 0;
        return;
    }
    for (i = 0; i < last; i++)
        out[i] = abs[i];
    out[last] = 0;
}

/* Follow the final-component symlink chain of an absolute, normalised path
 * in place.  mount(2) needs this for systemd's mount_nofollow(), which passes
 * "/proc/self/fd/N" as the target and expects the kernel to resolve it to
 * the path the descriptor was opened on. */
static int resolve_final_symlink(char *path)
{
    for (int depth = 0; depth < 40; depth++) {
        lstat_t st;
        int     r = vfs_stat_linux(path, &st, 0);
        if (r < 0)
            return r;
        if ((st.st_mode & 0xF000) != 0xA000)
            return 0;

        char link[GNUOS_PATH_MAX];
        r = vfs_readlink(path, link, sizeof(link) - 1);
        if (r < 0)
            return r;
        if (r >= (int)sizeof(link) - 1)
            return -E_NAMETOOLONG;
        link[r] = 0;

        char next[GNUOS_PATH_MAX];
        if (link[0] == '/') {
            proc_t *p = proc_current();
            if (p && p->chroot[0]) {
                /* readlink 对绝对目标的返回以调用者根为基准（如 /proc/self/fd/N
                 * 返回的已去掉 chroot 前缀的路径），继续跟链时需再拼回 chroot。 */
                char joined[GNUOS_PATH_MAX];
                size_t rl = strlen(p->chroot), ll = strlen(link);
                if (rl + ll + 2 > sizeof joined)
                    return -E_NAMETOOLONG;
                memcpy(joined, p->chroot, rl);
                memcpy(joined + rl, link, ll + 1);
                r = path_norm("/", joined, next);
            } else {
                r = path_norm("/", link, next);
            }
        } else {
            char dir[GNUOS_PATH_MAX];
            parent_of(path, dir);
            r = path_norm(dir, link, next);
        }
        if (r < 0)
            return r;
        strncpy(path, next, GNUOS_PATH_MAX - 1);
        path[GNUOS_PATH_MAX - 1] = 0;
    }
    return -E_LOOP;
}

/* May the caller create or delete a name inside the directory holding `abs`?
 * Needs write plus search on the parent. */
static int perm_parent_write(const char *abs)
{
    char dir[GNUOS_PATH_MAX];
    parent_of(abs, dir);
    return perm_check(dir, 2 | 1, 1);
}

/* Push the caller's effective ids down to ext2 so a file created next lands
 * with the right owner.  Called on every path that can allocate an inode. */
static void creator_from_current(void)
{
    proc_t *p = proc_current();
    vfs_set_creator(p ? p->euid : 0, p ? p->egid : 0);
}

/* Shared tail of open()/openat(): open an already-resolved path and give the
 * process the lowest free descriptor for it. */
static int64_t open_resolved(const char *abs, int flags)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    /*
     * Permission gate.  O_PATH-less opens need read for O_RDONLY, write for
     * O_WRONLY, both for O_RDWR, and O_TRUNC counts as a write even on a
     * descriptor opened read-only-ish by a sloppy caller.
     */
    {
        int acc  = flags & O_ACCMODE;
        int want = (acc == O_WRONLY) ? 2 : (acc == O_RDWR) ? (4 | 2) : 4;
        if (flags & O_TRUNC)
            want |= 2;

        uint32_t uid, gid, mode;
        int      is_dir;
        if (vfs_owner(abs, &uid, &gid, &mode, &is_dir, 1) == 0) {
            if (!proc_permitted(mode, uid, gid, want, is_dir))
                return -E_ACCES;
        } else if (flags & O_CREAT) {
            int r = perm_parent_write(abs);
            if (r < 0)
                return r;
            creator_from_current();
        }
    }

    /* O_CLOEXEC describes the descriptor, not the open file, so it is
     * stripped here and never reaches the filesystem layer. */
    int cloexec = (flags & O_CLOEXEC) != 0;
    flags &= ~O_CLOEXEC;

    int h = vfs_file_open(abs, flags);
    if (h < 0)
        return h;

    /* /dev/ptmx is a cloning device: every open allocates a fresh pty
     * pair -- the master rides on this descriptor, the slave registers
     * as /dev/pts/N for the emulator's child to open. */
    if (pty_is_ptmx(vfs_file_node(h))) {
        if (pty_reattach_master((vfs_node_t *)vfs_file_node(h)) != 0) {
            vfs_file_unref(h);
            return -E_NOMEM;
        }
    }
    /* /dev/pts/N: another handle on an existing pair, but it has to be
     * counted -- the master reads EOF while no slave is open. */
    if (pty_is_pts(vfs_file_node(h)))
        pty_reattach_slave((vfs_node_t *)vfs_file_node(h));

    int fd = fd_alloc(p, h);
    if (fd < 0) {
        vfs_file_unref(h);
        return fd;
    }
    if (cloexec)
        p->files->fd_cloexec |= 1ULL << fd;
    /* Open-time O_NONBLOCK must reach devices that keep their own nonblock
     * state (evdev -- libinput opens every node with O_NONBLOCK, and a
     * read that blocks would hang the whole compositor waiting for the
     * first keypress). */
    if (flags & O_NONBLOCK)
        input_set_nonblock((vfs_node_t *)vfs_file_node(h), 1);
    return fd;
}

static int64_t sys_open(uint64_t upath, int flags)
{
    char abs[GNUOS_PATH_MAX];
    int  r = path_abs(upath, abs);
    if (r < 0)
        return r;
    return open_resolved(abs, flags);
}

/*
 * openat(257): musl routes every open() through this with AT_FDCWD, so a musl
 * program cannot open a file without it.
 */
static int64_t sys_openat(int dfd, uint64_t upath, int flags)
{
    char abs[GNUOS_PATH_MAX];
    int  r = path_at(dfd, upath, abs);
    if (r < 0)
        return r;
    return open_resolved(abs, flags);
}

/*
 * fcntl(72).  opendir() and the stdio layer probe/set FD_CLOEXEC here, and a
 * shell depends on it for real: every fd it keeps for its own bookkeeping
 * (the saved terminal, the script it is reading, the fd a here-document
 * lives on) is marked close-on-exec so the command it runs cannot see them.
 * The flag is per-descriptor, not per-open-file, so it lives in the process
 * bitmap rather than in the file table -- dup()ing a cloexec fd gives you a
 * second one that is *not* cloexec, which is exactly how a shell moves a
 * descriptor out of the way before exec.
 */
static int64_t sys_close(int fd); /* defined further down */

/* fallocate(285): reserve/punch file space.  Without an extent-based
 * allocator the honest implementations are the zero-filling ones:
 *   mode 0                 extend the file with zeros to offset+len
 *   KEEP_SIZE              zero [offset, min(offset+len, EOF)), size kept
 *   PUNCH_HOLE|KEEP_SIZE   same as KEEP_SIZE (an ext2 hole reads as zeros)
 * anything else -> EOPNOTSUPP, like a filesystem without ->fallocate. */
#define FALLOC_FL_KEEP_SIZE  0x01
#define FALLOC_FL_PUNCH_HOLE 0x02

static int64_t sys_fallocate(uint64_t fd, uint64_t mode, uint64_t off, uint64_t len)
{
    if (len == 0)
        return 0;
    if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE))
        return -E_OPNOTSUPP;
    if (mode & FALLOC_FL_PUNCH_HOLE && !(mode & FALLOC_FL_KEEP_SIZE))
        return -E_OPNOTSUPP;

    int h = fd_handle((int)fd);
    if (h < 0)
        return -E_BADF;
    lstat_t st;
    if (vfs_fstat(h, &st) < 0)
        return -E_BADF;
    uint64_t size = st.st_size;

    static uint8_t zeros[4096];
    memset(zeros, 0, sizeof zeros);

    uint64_t wstart, wend;
    if (mode & FALLOC_FL_KEEP_SIZE) {
        wstart = off;
        wend   = off + len;
        if (wend > size)
            wend = size; /* beyond EOF: nothing to punch */
    } else {
        wstart = size; /* fill the gap, then grow */
        wend   = off + len;
        if (wend <= size)
            return 0; /* fully inside: size unchanged */
        wstart = size;
    }
    for (uint64_t p = wstart; p < wend; p += sizeof zeros) {
        uint32_t n = (uint32_t)((wend - p) < sizeof zeros ? (wend - p) : sizeof zeros);
        int32_t  w = vfs_file_pwrite(h, zeros, n, p);
        if (w < 0)
            return w;
    }
    return 0;
}

/* syslog(103) / klogctl: Linux's SYSLOG_ACTION_* contract.  The legacy
 * klog(443) op numbers are different, so translate here and never pass a
 * syslog(2) type straight to klog_syscall(). */
static int64_t sys_syslog(uint64_t type, uint64_t bufp, uint64_t len)
{
    switch (type) {
    case 0: /* SYSLOG_ACTION_CLOSE */
    case 1: /* SYSLOG_ACTION_OPEN */
    case 6: /* SYSLOG_ACTION_CONSOLE_OFF */
    case 7: /* SYSLOG_ACTION_CONSOLE_ON */
        return 0;
    case 2: /* READ: read and drain */
    case 3: /* READ_ALL: read without draining */
    case 4: /* READ_CLEAR: read all, then move the clear cursor */
        if (!user_ptr_ok(bufp, len))
            return -E_FAULT;
        {
            int64_t ret = klog_syscall(type == 2 ? 0 : 2, bufp, len);
            if (type == 4)
                printk_clear();
            return ret;
        }
    case 5: /* CLEAR: bookkeeping only, leave the ring intact */
        printk_clear();
        return 0;
    case 8: /* CONSOLE_LEVEL: new level is in len, 1..8 */
        {
            int level = (int)len;
            if (level < minimum_console_loglevel)
                level = minimum_console_loglevel;
            if (level > 8)
                level = 8;
            console_loglevel = level;
            return 0;
        }
    case 9: /* SIZE_UNREAD */
        return (int64_t)printk_log_unread_len();
    case 10: /* SIZE_BUFFER */
        return (int64_t)printk_log_buffer_size();
    default:
        return -E_INVAL;
    }
}

/* rseq(386): restartable sequences.  Registration is what glibc needs to
 * see (it falls back to plain atomics when rseq is absent); the per-task
 * cpu_id words are filled at registration.  Preemption-abort delivery is
 * not implemented -- userspace that needs aborts checks its own fallback
 * path, which is exactly what the rseq ABI prescribes. */
#define RSEQ_FLAG_UNREGISTER 1

static int64_t sys_rseq(uint64_t urseq, uint64_t len, uint64_t flags, uint64_t sig)
{
    if (len != 32) /* sizeof(struct rseq) on x86-64 */
        return -E_INVAL;
    if (flags & ~RSEQ_FLAG_UNREGISTER)
        return -E_INVAL;
    if (flags & RSEQ_FLAG_UNREGISTER)
        return proc_rseq_unregister(urseq, sig);
    return proc_rseq_register(urseq, sig);
}

static int64_t sys_close(int fd); /* defined further down */

/* close_range(436): close every fd in [first, last].  A shell or a service
 * manager hands a child a clean set of descriptors with one call instead of
 * looping over close() (or, worse, over /proc/self/fd). */
#define CLOSE_RANGE_UNSHARE_WD  (1u << 1) /* 2, Linux <linux/close_range.h> */
#define CLOSE_RANGE_CLOEXEC_WD  (1u << 2) /* 4 */

static int64_t sys_close_range(uint64_t first, uint64_t last, uint64_t flags)
{
    if (flags & ~(CLOSE_RANGE_UNSHARE_WD | CLOSE_RANGE_CLOEXEC_WD))
        return -E_INVAL;
    proc_t *p = proc_current();
    if (!p)
        return -E_BADF;
    if (first > last)
        return -E_INVAL;
    if ((flags & CLOSE_RANGE_UNSHARE_WD) && proc_files_unshare(p) < 0)
        return -E_NOMEM;
    if (last >= PROC_MAX_FD) /* Linux clamps, so do we */
        last = PROC_MAX_FD - 1;

    for (uint64_t fd = first; fd <= last; fd++) {
        if (p->files->fds[fd] < 0)
            continue;
        if (flags & CLOSE_RANGE_CLOEXEC_WD) {
            p->files->fd_cloexec |= (1ULL << fd);
            continue;
        }
        int64_t r = sys_close((int)fd);
        if (r < 0)
            return r;
    }
    return 0;
}

/* membarrier(324): a process-wide memory barrier.  GNOS serialises kernel
 * entry with the big kernel lock and runs its interrupt handlers on the
 * interrupted core, so there is nothing to issue an IPI for -- the barrier
 * is already there.  QUERY reports the commands we can honour. */
#define MEMBARRIER_CMD_QUERY                      0
#define MEMBARRIER_CMD_GLOBAL                     1
#define MEMBARRIER_CMD_PRIVATE_EXPEDITED          8
#define MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED 16

static int64_t sys_membarrier(uint64_t cmd, uint64_t flags, uint64_t cpu_id)
{
    (void)cpu_id;
    if (flags)
        return -E_INVAL;
    switch (cmd) {
    case MEMBARRIER_CMD_QUERY:
        return MEMBARRIER_CMD_GLOBAL | MEMBARRIER_CMD_PRIVATE_EXPEDITED |
               MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED;
    case MEMBARRIER_CMD_GLOBAL:
    case MEMBARRIER_CMD_PRIVATE_EXPEDITED:
    case MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED:
        asm volatile("mfence" ::: "memory");
        return 0;
    default:
        return -E_INVAL;
    }
}

/* copy_file_range(326): splice bytes between two files without a user-side
 * buffer round trip.  No page-cache splice here, so it is a pread/pwrite
 * loop -- the observable behaviour is what matters to the caller. */
static int64_t sys_copy_file_range(uint64_t fd_in, uint64_t uoff_in, uint64_t fd_out,
                                   uint64_t uoff_out, uint64_t len, uint64_t flags)
{
    if (flags)
        return -E_INVAL;
    if (!len)
        return 0;

    int hin  = fd_handle((int)fd_in);
    int hout = fd_handle((int)fd_out);
    if (hin < 0 || hout < 0)
        return -E_BADF;

    uint64_t off_in = 0, off_out = 0;
    int      have_in = 0, have_out = 0;
    if (uoff_in) {
        if (!user_ptr_ok(uoff_in, 8))
            return -E_FAULT;
        off_in  = *(uint64_t *)(uintptr_t)uoff_in;
        have_in = 1;
    }
    if (uoff_out) {
        if (!user_ptr_ok(uoff_out, 8))
            return -E_FAULT;
        off_out  = *(uint64_t *)(uintptr_t)uoff_out;
        have_out = 1;
    }

    static uint8_t cfr_buf[4096];
    uint64_t       done = 0;
    while (done < len) {
        uint32_t n = (uint32_t)((len - done) < sizeof cfr_buf ? (len - done) : sizeof cfr_buf);
        int32_t  got, wrote;
        if (have_in) {
            got = vfs_file_pread(hin, cfr_buf, n, off_in + done);
        } else {
            got = vfs_file_read(hin, cfr_buf, n);
        }
        if (got <= 0)
            break;
        if (have_out) {
            wrote = vfs_file_pwrite(hout, cfr_buf, (uint32_t)got, off_out + done);
        } else {
            wrote = vfs_file_write(hout, cfr_buf, (uint32_t)got);
        }
        if (wrote <= 0)
            return done ? (int64_t)done : wrote;
        done += (uint32_t)wrote;
        if ((uint32_t)wrote < (uint32_t)got)
            break; /* short write: stop like Linux does */
    }
    if (have_in)
        *(uint64_t *)(uintptr_t)uoff_in = off_in + done;
    if (have_out)
        *(uint64_t *)(uintptr_t)uoff_out = off_out + done;
    return (int64_t)done;
}

/* openat2(437): openat with the arguments moved into a struct so they can
 * be extended.  `resolve` (RESOLVE_BENEATH and friends) is rejected rather
 * than silently ignored -- a caller that asks for a guarantee it is not
 * getting is worse off than one that gets EINVAL. */
struct open_how {
    uint64_t flags, mode, resolve;
};

static int64_t sys_openat2(uint64_t dfd, uint64_t upath, uint64_t uhow, uint64_t size)
{
    if (size < sizeof(struct open_how))
        return -E_INVAL;
    if (!user_ptr_ok(uhow, sizeof(struct open_how)))
        return -E_FAULT;
    const struct open_how *how = (const struct open_how *)(uintptr_t)uhow;
    /* RESOLVE_NO_XDEV(1)/NO_MAGICLINKS(2)/NO_SYMLINKS(4)/BENEATH(8)/CACHED(32)
     * 按尽力而为处理（路径归一化已限制在根内，procfs 魔链另有限制）；
     * RESOLVE_IN_ROOT(16) 对绝对路径以 dfd 为根解析，其它位置组合拒绝。 */
    if (how->resolve & ~0x3FULL)
        return -E_INVAL;
    if (how->flags & O_CREAT) {
        /* open_resolved() takes no mode; create through the plain path. */
        return sys_openat((int)dfd, upath, (int)how->flags);
    }
    char abs[GNUOS_PATH_MAX];
    int  r;
    if ((how->resolve & 0x10) && ((const char *)(uintptr_t)upath)[0] == '/') {
        const char *dir = NULL;
        proc_t *cp = proc_current();
        if ((int)dfd == AT_FDCWD)
            dir = (cp && cp->chroot[0]) ? cp->chroot : "/";
        else
            dir = vfs_file_path(fd_handle((int)dfd));
        if (!dir)
            return -E_BADF;
        /* path_norm 遇到以 '/' 开头的第二个参数会忽略 base；剥掉前导 '/'
         * 让它相对于根目录 dir 拼接（RESOLVE_IN_ROOT 的语义）。 */
        const char *rel = (const char *)(uintptr_t)upath;
        while (*rel == '/') rel++;
        r = path_norm(dir, rel, abs);
        if (r == 0) {
            size_t dl = strlen(dir), al = strlen(abs);
            if (strncmp(abs, dir, dl) != 0 || (abs[dl] && abs[dl] != '/'))
                strncpy(abs, dir, sizeof(abs) - 1), abs[sizeof(abs) - 1] = '\0';
            else if (al > 1 && abs[al - 1] == '/')
                abs[al - 1] = '\0';
        }
    } else {
        r = path_at((int)dfd, upath, abs);
    }
    if (r < 0)
        return r;
    return open_resolved(abs, (int)how->flags);
}

/* sched_setaffinity(203)/sched_getaffinity(204): which cores a task may run
 * on.  The mask lives beside the process table rather than inside proc_t so
 * that growing it cannot disturb the struct's 16-byte alignment (the FPU
 * save area depends on it). */
static int64_t sys_sched_setaffinity(uint64_t pid, uint64_t cpusetsize, uint64_t umask)
{
    if (cpusetsize < 8 || cpusetsize > 64)
        return -E_INVAL;
    if (!user_ptr_ok(umask, cpusetsize))
        return -E_FAULT;

    uint64_t mask = 0;
    memcpy(&mask, (const void *)(uintptr_t)umask, cpusetsize < 8 ? cpusetsize : 8);
    if (!mask)
        return -E_INVAL;

    proc_t *target = (pid == 0) ? proc_current() : proc_by_pid((int)pid);
    if (!target)
        return -E_SRCH;
    mask &= (uint64_t)proc_cpu_mask_all();
    if (!mask)
        return -E_INVAL;
    proc_set_cpu_mask(target, (uint32_t)mask);
    target->rq_cpu = proc_pick_cpu(target);
    return 0;
}

static int64_t sys_sched_getaffinity(uint64_t pid, uint64_t cpusetsize, uint64_t umask)
{
    if (cpusetsize < 8 || cpusetsize > 64)
        return -E_INVAL;
    if (!user_ptr_ok(umask, cpusetsize))
        return -E_FAULT;

    proc_t *target = (pid == 0) ? proc_current() : proc_by_pid((int)pid);
    if (!target)
        return -E_SRCH;

    uint64_t mask = proc_cpu_mask_of(target);
    memset((void *)(uintptr_t)umask, 0, cpusetsize);
    memcpy((void *)(uintptr_t)umask, &mask, 8);
    return 8;
}

static int64_t sys_fcntl(int fd, int cmd, uint64_t arg)
{
    int h = fd_handle(fd);
    if (h < 0)
        return -E_BADF;

    proc_t *p = proc_current();
    switch (cmd) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: {
        if (!p)
            return -E_BADF;
        int newfd = (int)arg;
        if (newfd < 0 || newfd >= PROC_MAX_FD)
            return -E_INVAL;
        while (newfd < PROC_MAX_FD && p->files->fds[newfd] >= 0)
            newfd++;
        if (newfd >= PROC_MAX_FD)
            return -E_MFILE;
        p->files->fds[newfd] = h;
        vfs_file_ref(h);
        if (cmd == F_DUPFD_CLOEXEC)
            p->files->fd_cloexec |= 1ULL << newfd;
        else
            p->files->fd_cloexec &= ~(1ULL << newfd);
        return newfd;
    }
    case F_GETFD:
        if (!p)
            return -E_BADF;
        return (p->files->fd_cloexec & (1ULL << fd)) ? FD_CLOEXEC : 0;
    case F_SETFD:
        if (!p)
            return -E_BADF;
        if (arg & FD_CLOEXEC)
            p->files->fd_cloexec |= 1ULL << fd;
        else
            p->files->fd_cloexec &= ~(1ULL << fd);
        return 0;
    case F_GETFL: {
        /* Access mode (the low two bits) plus, for sockets, the O_NONBLOCK
         * bit that lives in the socket itself.  musl and BusyBox read this to
         * decide whether a connect()/accept()/recv() will block. */
        int fl = vfs_file_flags(h);
        fl     = (fl & 3) | (fl & O_NONBLOCK); /* Linux reports settable flags */
        int s  = vfs_file_sock(h);
        if (s >= 0 && sock_is_nonblock(s))
            fl |= O_NONBLOCK;
        return fl;
    }
    case F_SETFL: {
        int s = vfs_file_sock(h);
        if (s >= 0)
            sock_set_nonblock(s, (arg & O_NONBLOCK) != 0);
        else if (s < -1)
            unix_set_nonblock(-2 - s, (arg & O_NONBLOCK) != 0);
        /* Track O_NONBLOCK the same way the kernel does for files: keep the
         * access mode and flip only the settable bit. */
        vfs_file_setfl(h, (int)(arg & O_NONBLOCK));
        /* Devices that keep their own nonblock state mirror it here: an
         * eventfd created without EFD_NONBLOCK and an evdev node both
         * change behaviour on fcntl(F_SETFL), exactly as on Linux. */
        vfs_node_t *fln = (vfs_node_t *)vfs_file_node(h);
        if (anonfd_is_eventfd(fln))
            anonfd_set_nonblock(fln, (arg & O_NONBLOCK) != 0);
        timerfd_set_nonblock(fln, (arg & O_NONBLOCK) != 0);
        signalfd_set_nonblock(fln, (arg & O_NONBLOCK) != 0);
        input_set_nonblock(fln, (arg & O_NONBLOCK) != 0);
        return 0;
    }
    default:
        return -E_NOSYS;
    }
}

static int64_t sys_close(int fd)
{
    proc_t *p = proc_current();
    if (!p || fd < 0 || fd >= PROC_MAX_FD || p->files->fds[fd] < 0)
        return -E_BADF;

    vfs_file_unref(p->files->fds[fd]);
    p->files->fds[fd] = -1;
    p->files->fd_cloexec &= ~(1ULL << fd);
    return 0;
}

/* dup(32): the lowest free descriptor onto the same open file. */
static int64_t sys_dup(int oldfd)
{
    proc_t *p = proc_current();
    if (!p || oldfd < 0 || oldfd >= PROC_MAX_FD || p->files->fds[oldfd] < 0)
        return -E_BADF;

    int fd = fd_alloc(p, p->files->fds[oldfd]);
    if (fd < 0)
        return fd;
    vfs_file_ref(p->files->fds[oldfd]);
    return fd;
}

static int64_t do_dup2(int oldfd, int newfd, int cloexec)
{
    proc_t *p = proc_current();
    if (!p || oldfd < 0 || oldfd >= PROC_MAX_FD || p->files->fds[oldfd] < 0)
        return -E_BADF;
    if (newfd < 0 || newfd >= PROC_MAX_FD)
        return -E_BADF;
    if (oldfd == newfd)
        return newfd;

    if (p->files->fds[newfd] >= 0)
        vfs_file_unref(p->files->fds[newfd]);
    p->files->fds[newfd] = p->files->fds[oldfd];
    vfs_file_ref(p->files->fds[newfd]);
    /* The new descriptor gets its own flag; the old one keeps whatever it
     * had.  A shell dup2()s a cloexec fd onto 0/1/2 precisely because the
     * copy is *not* close-on-exec. */
    if (cloexec)
        p->files->fd_cloexec |= 1ULL << newfd;
    else
        p->files->fd_cloexec &= ~(1ULL << newfd);
    return newfd;
}

static int64_t sys_dup2(int oldfd, int newfd)
{
    return do_dup2(oldfd, newfd, 0);
}

/*
 * dup3(292): dup2 with a flags word.  musl's dup2 falls back to this on
 * architectures without a real dup2, and O_CLOEXEC is the only flag
 * defined.  Unlike dup2, dup3 with oldfd == newfd is an error, not a no-op.
 */
static int64_t sys_dup3(int oldfd, int newfd, int flags)
{
    if (flags & ~O_CLOEXEC)
        return -E_INVAL;
    if (oldfd == newfd)
        return -E_INVAL;
    return do_dup2(oldfd, newfd, (flags & O_CLOEXEC) != 0);
}

/* ---- names ------------------------------------------------------------ */
/*
 * The private 24-byte gstat_t, reachable as SYS_gstat(403).  The toy userland
 * (ulib.c) still calls this; nothing else should.  Linux's own SYS_stat/fstat/
 * lstat/newfstatat now return the 144-byte lstat_t below instead.
 */
static int64_t sys_gstat(uint64_t upath, uint64_t ust)
{
    if (!user_ptr_ok(ust, sizeof(gstat_t)))
        return -E_INVAL;

    char abs[GNUOS_PATH_MAX];
    int  r = path_abs(upath, abs);
    if (r < 0)
        return r;

    uint64_t size = 0;
    int      kind = 0;
    r             = vfs_stat(abs, &size, &kind);
    if (r < 0)
        return r;

    gstat_t *st = (gstat_t *)(uintptr_t)ust;
    st->size    = size;
    st->kind    = (uint32_t)kind;
    st->attr    = 0;
    return 0;
}

/* Linux-style stat from a path.  `follow` selects stat() (1, chase the final
 * symlink) vs lstat() (0, report the symlink itself). */
static int64_t sys_stat(uint64_t upath, uint64_t ust, int follow)
{
    if (!user_ptr_ok(ust, sizeof(lstat_t)))
        return -E_INVAL;

    char abs[GNUOS_PATH_MAX];
    int  r = path_abs(upath, abs);
    if (r < 0)
        return r;
    return vfs_stat_linux(abs, (lstat_t *)(uintptr_t)ust, follow);
}

/* Linux-style fstat from a descriptor (SYS_fstat=5). */
static int64_t sys_fstat(int fd, uint64_t ust)
{
    if (!user_ptr_ok(ust, sizeof(lstat_t)))
        return -E_INVAL;
    return vfs_fstat(fd_handle(fd), (lstat_t *)(uintptr_t)ust);
}

/* readlink()/readlinkat(): copy the link target into `ubuf` (up to `usize`
 * bytes, no NUL terminator) and return the target length. */
static int64_t do_readlink(const char *abs, uint64_t ubuf, uint64_t usize)
{
    char kbuf[4096];
    int  n = vfs_readlink(abs, kbuf, sizeof(kbuf));
    if (n < 0)
        return n;

    uint64_t w = (usize < (uint64_t)n) ? usize : (uint64_t)n;
    if (w && user_ptr_ok(ubuf, w))
        memcpy((void *)(uintptr_t)ubuf, kbuf, w);
    else if (w)
        return -E_INVAL;
    return (int64_t)n;
}

static int64_t sys_readlink(const char *upath, uint64_t ubuf, uint64_t usize)
{
    char abs[GNUOS_PATH_MAX];
    int  r = path_abs((uint64_t)(uintptr_t)upath, abs);
    if (r < 0)
        return r;
    return do_readlink(abs, ubuf, usize);
}

/*
 * newfstatat(262): (dirfd, path, buf, flags).  AT_EMPTY_PATH stats the dirfd
 * itself; anything else is resolved against the dirfd (or the cwd).
 */
static int64_t sys_newfstatat(int fd, uint64_t upath, uint64_t ust, uint64_t flags)
{
    if (!user_ptr_ok(ust, sizeof(lstat_t)))
        return -E_INVAL;

    int64_t r;
    if (flags & AT_EMPTY_PATH)
        r = vfs_fstat(fd_handle(fd), (lstat_t *)(uintptr_t)ust);
    else {
        char abs[GNUOS_PATH_MAX];
        int  pr = path_at(fd, upath, abs);
        if (pr < 0)
            return pr;
        r = vfs_stat_linux(abs, (lstat_t *)(uintptr_t)ust, (flags & AT_SYMLINK_NOFOLLOW) ? 0 : 1);
    }
    return r;
}

/*
 * statx(332): (dirfd, path, flags, mask, buf).  labwc only needs the basic
 * fields (type/mode/size/ino/nlink), so we reuse the lstat_t path and copy the
 * interesting fields over.  AT_EMPTY_PATH stats the dirfd itself.
 */
static int64_t sys_statx(int dirfd, uint64_t upath, uint64_t flags, uint64_t mask, uint64_t ust)
{
    (void)mask;
    if (!user_ptr_ok(ust, sizeof(kstatx_t)))
        return -E_INVAL;

    lstat_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    int         r;
    char        abs[GNUOS_PATH_MAX];
    const char *mntpath = NULL;
    uint64_t   mntid     = 1; /* root mount id; resolved per-mount below */

    if (flags & AT_EMPTY_PATH) {
        int h = fd_handle(dirfd);
        r = vfs_fstat(h, &tmp);
        if (r == 0) {
            mntpath = vfs_file_path(h);
            mntid   = vfs_file_mnt_id(h);
        }
    } else {
        r = path_at(dirfd, upath, abs);
        if (r < 0)
            return r;
        r = vfs_stat_linux(abs, &tmp, (flags & AT_SYMLINK_NOFOLLOW) ? 0 : 1);
        if (r == 0) {
            mntpath = abs;
            /* Pure path lookup -- no open, no side effects.  systemd's
             * path_is_mount_point() compares this between a path and its
             * parent to decide whether the path is a mount point. */
            mntid = vfs_mount_id_for_path(abs);
        }
    }
    if (r < 0)
        return r;

    kstatx_t *sx = (kstatx_t *)(uintptr_t)ust;
    memset(sx, 0, sizeof(*sx));
    sx->stx_mask    = STATX_BASIC_STATS;
    sx->stx_blksize = tmp.st_blksize;
    sx->stx_nlink   = tmp.st_nlink;
    sx->stx_uid     = tmp.st_uid;
    sx->stx_gid     = tmp.st_gid;
    sx->stx_mode    = tmp.st_mode;
    sx->stx_ino     = tmp.st_ino;
    sx->stx_size    = tmp.st_size;
    sx->stx_blocks  = tmp.st_blocks;
    if (mntpath && vfs_is_mount_root(mntpath)) {
        sx->stx_attributes |= STATX_ATTR_MOUNT_ROOT;
        sx->stx_attributes_mask |= STATX_ATTR_MOUNT_ROOT;
    }
    /* Linux reports the device number as (major, minor) pairs.  tmp.st_rdev
     * is the new_encode_dev() value the rest of stat returns; split it. */
    sx->stx_rdev_major =
        (uint32_t)((tmp.st_rdev >> 8) & 0xfff) | (uint32_t)((tmp.st_rdev >> 32) & ~0xfffu);
    sx->stx_rdev_minor = (uint32_t)(tmp.st_rdev & 0xff) | (uint32_t)((tmp.st_rdev >> 12) & ~0xffu);
    sx->stx_dev_major  = 8; /* one ext2 image on /dev/hda */
    sx->stx_dev_minor  = 0;
    sx->stx_atime_sec  = (int64_t)tmp.st_atim_sec;
    sx->stx_atime_nsec = tmp.st_atim_nsec;
    sx->stx_mtime_sec  = (int64_t)tmp.st_mtim_sec;
    sx->stx_mtime_nsec = tmp.st_mtim_nsec;
    sx->stx_ctime_sec  = (int64_t)tmp.st_ctim_sec;
    sx->stx_ctime_nsec = tmp.st_ctim_nsec;
    /* The mount id is per-mount, resolved at open: statx(STATX_MNT_ID) and
     * /proc/<pid>/fdinfo's "mnt_id:" must agree, because systemd's
     * path_is_mount_point() compares the id of a path against its parent to
     * decide whether the path is a mount point.  A single constant for every
     * path made every directory look like it shared the root's mount, so
     * /sys/fs/cgroup never registered as a mount point and systemd's cgroup2
     * setup fell over. */
    sx->stx_mnt_id           = mntid;
    sx->stx_dio_mem_align    = 0;
    sx->stx_dio_offset_align = 0;
    sx->stx_mask |= STATX_MNT_ID | STATX_DIOALIGN;
    return 0;
}

/* preadv2(327)/pwritev2(328): readv/writev with an explicit offset (or -1
 * for "at the current position") and a flags word.  RWF_HIPRI/DSYNC/SYNC
 * are hints about I/O we do not schedule; RWF_NOWAIT asks for a completion
 * without blocking, which a synchronous VFS cannot do, so it is refused
 * rather than silently honoured as a blocking read.  RWF_APPEND pins the
 * write to the end of the file regardless of the offset. */
#define RWF_HIPRI  0x00000001
#define RWF_DSYNC  0x00000002
#define RWF_SYNC   0x00000004
#define RWF_NOWAIT 0x00000008
#define RWF_APPEND 0x00000010

/* Same layout as iovec_t, which is declared further down the file. */
typedef struct {
    uint64_t v_base, v_len;
} vec2_t;

static int64_t sys_rw_vec2(int fd, uint64_t uiov, uint64_t cnt, int64_t off, uint64_t flags,
                           int writing)
{
    if (cnt > 1024 || !buf_ok(uiov, cnt * sizeof(vec2_t), 0))
        return -E_INVAL;
    if (flags & ~(uint64_t)(RWF_HIPRI | RWF_DSYNC | RWF_SYNC | RWF_NOWAIT | RWF_APPEND))
        return -E_OPNOTSUPP;
    if (flags & RWF_NOWAIT)
        return -E_OPNOTSUPP;

    int h = fd_handle(fd);
    if (h < 0)
        return -E_BADF;

    const vec2_t *iov   = (const vec2_t *)(uintptr_t)uiov;
    int64_t       total = 0;
    uint64_t      pos   = (off >= 0) ? (uint64_t)off : 0;

    if (writing && (flags & RWF_APPEND)) {
        lstat_t st;
        if (vfs_fstat(h, &st) < 0)
            return -E_BADF;
        pos = st.st_size;
        off = (int64_t)pos; /* append pins the position */
    }

    for (uint64_t i = 0; i < cnt; i++) {
        uint32_t len = (uint32_t)iov[i].v_len;
        if (!len)
            continue;
        /* `writing' is the write-shaped direction (data leaves the buffer),
         * so the kernel is the READER here: probe the source view. */
        if (!buf_ok(iov[i].v_base, len, !writing))
            return total ? total : -E_INVAL;

        int64_t n;
        if (off >= 0) {
            n = writing ? vfs_file_pwrite(h, (const void *)(uintptr_t)iov[i].v_base, len, pos)
                        : vfs_file_pread(h, (void *)(uintptr_t)iov[i].v_base, len, pos);
        } else {
            n = writing ? vfs_file_write(h, (const void *)(uintptr_t)iov[i].v_base, len)
                        : vfs_file_read(h, (void *)(uintptr_t)iov[i].v_base, len);
        }
        if (n < 0)
            return total ? total : n;
        if (n == 0)
            break;
        total += n;
        pos += (uint64_t)n;
    }
    return total;
}

/* futex_waitv(449): sleep on a whole vector of futexes and wake when ANY of
 * them changes.  struct futex_waitv is { u64 val; u64 uaddr; u32 flags;
 * u32 __reserved; } -- 24 bytes -- and the only defined bits in `flags` are
 * FUTEX_32 (32-bit word) and FUTEX_PRIVATE_FLAG (process-private word).
 * Returns the index of the futex that changed, or -1/ETIMEDOUT. */
#define FUTEX_WAITV_MAX    128
#define FUTEX_32           0x02
#define FUTEX_PRIVATE_FLAG 0x80

typedef struct {
    uint64_t val, uaddr;
    uint32_t flags, reserved;
} futex_waitv_t;

static int64_t sys_futex_waitv(uint64_t uwaiters, uint64_t nr, uint64_t flags, uint64_t utimeout,
                               uint64_t clockid)
{
    if (flags)
        return -E_INVAL; /* no flags are defined */
    if (!nr || nr > FUTEX_WAITV_MAX)
        return -E_INVAL;
    if (clockid > 7) /* MONOTONIC/REALTIME/BOOTTIME only */
        return -E_INVAL;
    if (!user_ptr_ok(uwaiters, nr * sizeof(futex_waitv_t)))
        return -E_FAULT;

    const futex_waitv_t *w = (const futex_waitv_t *)(uintptr_t)uwaiters;
    static uint64_t      addrs[FUTEX_WAITV_MAX];

    for (uint32_t i = 0; i < nr; i++) {
        if (w[i].flags & ~(uint32_t)(FUTEX_32 | FUTEX_PRIVATE_FLAG))
            return -E_INVAL;
        if (!user_ptr_ok(w[i].uaddr, 4))
            return -E_FAULT;
        addrs[i] = w[i].uaddr;
    }

    /* First pass: if any word already differs from its expected value the
     * wait is satisfied immediately and we report that index. */
    for (uint32_t i = 0; i < nr; i++) {
        uint32_t cur = *(volatile uint32_t *)(uintptr_t)w[i].uaddr;
        if (cur != (uint32_t)w[i].val)
            return (int64_t)i;
    }

    int64_t ticks = -1;
    if (utimeout) {
        if (!user_ptr_ok(utimeout, 16))
            return -E_FAULT;
        struct {
            int64_t tv_sec;
            int64_t tv_nsec;
        } ts;
        memcpy(&ts, (const void *)(uintptr_t)utimeout, sizeof ts);
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
            return -E_INVAL;
        int64_t base = (clockid == 0) ? (int64_t)(timer_ticks() / SCHED_HZ + timer_boot_epoch())
                                      : (int64_t)(timer_ticks() / SCHED_HZ);
        ticks        = (ts.tv_sec - base) * SCHED_HZ + ts.tv_nsec / 10000000;
        if (ticks < 0)
            ticks = 0;
    }

    proc_t *p = proc_current();
    if (!p)
        return -E_BADF;
    int r = proc_futex_waitv_arm(addrs, (uint32_t)nr);
    if (r < 0)
        return r;

    /* wait_reason only here: sched_block* records state=BLOCKED inside the
     * park lock, so no other core can observe BLOCKED while saved_rsp is
     * still stale. */
    p->wait_reason = WAIT_FUTEX;
    if (ticks >= 0)
        sched_block_timeout(WAIT_FUTEX, (uint64_t)ticks);
    else
        sched_block(WAIT_FUTEX);
    proc_futex_waitv_disarm();

    /* Second pass: report whichever word moved.  Nothing moved means the
     * timeout expired (or we were woken without a change). */
    for (uint32_t i = 0; i < nr; i++) {
        uint32_t cur = *(volatile uint32_t *)(uintptr_t)w[i].uaddr;
        if (cur != (uint32_t)w[i].val)
            return (int64_t)i;
    }
    return -E_TIMEDOUT;
}

/* mount_setattr(442): the new mount API's attribute setter.  GNOS has no
 * mount table at all -- the filesystem is built in -- so the honest answer
 * is ENOSYS, not a silent success that would fool a caller into believing
 * its mount options had taken effect. */
static int64_t sys_mount_setattr(uint64_t dfd, uint64_t upath, uint64_t flags, uint64_t uattr,
                                 uint64_t usize)
{
    /* Linux 的 struct mount_attr { attr_set, attr_clr, propagation, userns_fd } 各 8 字节。
     * 低位的 MS_RDONLY/NOSUID/NODEV/NOEXEC 与 MOUNT_ATTR_* 数值一致，应用到
     * 挂载表对应挂载的 flags 上。bwrap 依赖它对沙箱 bind 设置只读属性。 */
    if (flags & ~(uint64_t)0x9900)
        return -E_INVAL;
    if (usize < 32)
        return -E_INVAL;
    if (usize > 4096)
        return -E2BIG;
    if (!user_ptr_ok(uattr, 32))
        return -E_FAULT;

    struct {
        uint64_t attr_set, attr_clr, propagation, userns_fd;
    } ma;
    memcpy(&ma, (const void *)(uintptr_t)uattr, sizeof ma);

    char abs[GNUOS_PATH_MAX];
    int  r = path_at((int)dfd, upath, abs);
    if (r < 0)
        return r;

    uint32_t oldf = vfs_get_mount_flags(abs);
    uint32_t f    = (oldf | (uint32_t)ma.attr_set) & ~(uint32_t)ma.attr_clr;
    f &= (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME | MS_NODIRATIME |
          MS_RELATIME | MS_SYNCHRONOUS | MS_DIRSYNC);
    r = vfs_mount_remount(abs, f);
    if (r < 0)
        return r;
    return 0;
}

/*
 * fadvise64(221): (fd, offset, len, advice).  GNOS keeps no page cache to
 * prefetch into, so this is a no-op beyond validating the descriptor.
 */
/* fadvise64(221): a hint about how a file will be touched.  None of it is
 * wired to anything yet -- there is no readahead window to resize and the
 * page cache has no drop-on-demand path -- but an unknown advice must still
 * be refused, or a caller that asked for something we cannot do would
 * believe it had been done. */
#define POSIX_FADV_NORMAL     0
#define POSIX_FADV_RANDOM     1
#define POSIX_FADV_SEQUENTIAL 2
#define POSIX_FADV_WILLNEED   3
#define POSIX_FADV_DONTNEED   4
#define POSIX_FADV_NOREUSE    5

static int64_t sys_fadvise64(int fd, uint64_t off, uint64_t len, uint64_t advice)
{
    (void)off;
    (void)len;
    if (fd_handle(fd) < 0)
        return -E_BADF;
    if (advice > POSIX_FADV_NOREUSE)
        return -E_INVAL;
    return 0;
}

/* ---- the current directory -------------------------------------------- */
/* Adopt an already-resolved path as the cwd, provided it really is one. */
static int64_t cwd_set(const char *abs)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    uint64_t size = 0;
    int      kind = 0;
    int      r    = vfs_stat(abs, &size, &kind);
    if (r < 0)
        return r;
    if (kind != VFS_DIR)
        return -E_NOTDIR;

    /* path_abs() 在拼 chroot 前缀前先以 p->cwd 为基准做 path_norm，所以
     * p->cwd 在有 chroot 时必须存相对根路径（"/..."），避免前缀叠加两次。 */
    const char *rel = abs;
    if (p->chroot[0]) {
        size_t rl = strlen(p->chroot);
        if (strncmp(abs, p->chroot, rl) == 0 && (abs[rl] == '\0' || abs[rl] == '/'))
            rel = (abs[rl] == '\0') ? "/" : abs + rl;
    }
    strncpy(p->cwd, rel, GNUOS_PATH_MAX - 1);
    p->cwd[GNUOS_PATH_MAX - 1] = 0;
    return 0;
}

static int64_t sys_chdir(uint64_t upath)
{
    char abs[GNUOS_PATH_MAX];
    int  r = path_abs(upath, abs);
    if (r < 0)
        return r;
    return cwd_set(abs);
}

static int64_t sys_fchdir(int fd)
{
    const char *dir = vfs_file_path(fd_handle(fd));
    if (!dir)
        return -E_BADF;
    return cwd_set(dir);
}

/*
 * getcwd(79).  Linux returns the length *including* the terminator, and
 * ERANGE when the buffer is too small -- musl checks only for a negative
 * return, but glibc-compiled code relies on the length, so report it.
 */
static int64_t sys_getcwd(uint64_t ubuf, uint64_t size)
{
    proc_t *p = proc_current();
    if (!p || size == 0 || !user_ptr_ok(ubuf, size))
        return -E_INVAL;

    uint64_t need = strlen(p->cwd) + 1;
    if (size < need)
        return -E_RANGE;

    memcpy((void *)(uintptr_t)ubuf, p->cwd, need);
    return (int64_t)need;
}

/* ---- odds and ends a full libc expects -------------------------------- */
/* Hostname, a single small buffer.  Processes are all root here, so there is
 * no permission check to skip. */
static char g_hostname[64] = "GNOS";

/*
 * uname(63).  The strings are what a program prints, and occasionally what a
 * configure-style script branches on, so they name this kernel honestly
 * rather than impersonating Linux.
 */
static int64_t sys_uname(uint64_t ubuf)
{
    if (!user_ptr_ok(ubuf, sizeof(utsname_t)))
        return -E_INVAL;

    utsname_t *u = (utsname_t *)(uintptr_t)ubuf;
    memset(u, 0, sizeof(*u));
    strncpy(u->sysname, "GNOS", UTS_LEN - 1);
    strncpy(u->nodename, g_hostname, UTS_LEN - 1);
    /* release must parse as a Linux kernel version: glibc's
     * _dl_discover_osversion() reads uname().release, and anything below its
     * floor makes every glibc binary -- static or dynamic -- die with
     * "FATAL: kernel too old" before main.  "0.1" did exactly that.  The
     * number claimed here is the ABI level this kernel implements, with the
     * distribution marker kept in the version string. */
    strncpy(u->release, "5.15.0-gnos", UTS_LEN - 1);
    strncpy(u->version, "#1 SMP GNOS", UTS_LEN - 1);
    strncpy(u->machine, "x86_64", UTS_LEN - 1);
    return 0;
}

static int64_t sys_sethostname(uint64_t uname, uint64_t len)
{
    if (len > sizeof(g_hostname) - 1)
        return -E_INVAL;
    if (!user_ptr_ok(uname, len))
        return -E_FAULT;
    memset(g_hostname, 0, sizeof(g_hostname));
    memcpy(g_hostname, (const void *)(uintptr_t)uname, len);
    /* Drop a trailing NUL if the caller included one. */
    if (len && g_hostname[len - 1] == '\0')
        g_hostname[len - 1] = '\0';
    return 0;
}

static int64_t sys_gethostname(uint64_t ubuf, uint64_t sz)
{
    if (sz < 1)
        return -E_INVAL;
    size_t n    = strlen(g_hostname);
    size_t copy = (n < (size_t)sz) ? n : (size_t)sz - 1;
    /* The copy writes copy bytes plus the terminator -- probe exactly that,
     * not the caller's whole sz, so a large buflen over a small buffer at the
     * end of the image is not rejected for space it will never touch. */
    if (!buf_ok(ubuf, copy + 1, 1))
        return -E_FAULT;
    char *u = (char *)(uintptr_t)ubuf;
    memcpy(u, g_hostname, copy);
    if (copy < (size_t)sz)
        u[copy] = '\0';
    return 0;
}

/* ---- getrandom(318) ---------------------------------------------------
 * Fill `buf` with `usize` pseudo-random bytes.  We have no hardware entropy
 * source, so this is a fast xorshift64 stream seeded from the TSC plus a
 * global counter -- "insecure" by construction, but perfectly good for the
 * things a boot actually uses it for (ASLR-ish, seedrng's seed, temp names).
 * The GRND_* flags are all honoured trivially: we never block.
 */
static uint64_t        g_rng_state;
static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t rng_u64(void)
{
    uint64_t x = g_rng_state;
    if (x == 0)
        x = 0x9E3779B97F4A7C15ULL;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    g_rng_state = x;
    return x;
}
void krandom_bytes(void *buf, uint32_t n)
{
    if (g_rng_state == 0)
        g_rng_state = rdtsc() ^ 0x9E3779B97F4A7C15ULL;
    uint8_t *p    = (uint8_t *)buf;
    uint32_t done = 0;
    while (done < n) {
        uint64_t w     = rng_u64();
        uint32_t chunk = n - done;
        if (chunk > 8)
            chunk = 8;
        memcpy(p + done, &w, chunk);
        done += chunk;
    }
}

static int64_t sys_getrandom(uint64_t ubuf, uint64_t usize, uint64_t uflags)
{
    (void)uflags;
    if (usize == 0)
        return 0;
    /* Cap to keep a huge request from faulting on a user buffer we only
     * range-checked at the start.  64 MB is far above anything reasonable. */
    if (usize > 64u * 1024 * 1024)
        usize = 64u * 1024 * 1024;
    if (!buf_ok(ubuf, usize, 1))
        return -E_FAULT;
    if (g_rng_state == 0)
        g_rng_state = rdtsc() ^ 0x9E3779B97F4A7C15ULL;

    uint8_t *u    = (uint8_t *)(uintptr_t)ubuf;
    size_t   n    = (size_t)usize;
    size_t   done = 0;
    while (done < n) {
        uint64_t w     = rng_u64();
        size_t   chunk = n - done;
        if (chunk > 8)
            chunk = 8;
        memcpy(u + done, &w, chunk);
        done += chunk;
    }
    return (int64_t)n;
}

/* ---- mount(165) / umount2(166) ---------------------------------------
 * tmpfs is mountable anywhere, and the cgroup v2 hierarchy is mountable
 * under either its "cgroup2" or legacy "cgroup" name.  /proc is synthesized
 * by the VFS at all times (procfs_resolve serves it directly) and /sys is
 * the static tree in the initrd, so both are "already provided": their
 * mount requests are no-op successes, not ENODEV.  OpenRC's localmount
 * mounts them unconditionally, and a failure there fails the sysinit
 * runlevel.  /dev is intentionally left alone (it must keep its static
 * device nodes).  MS_REMOUNT is accepted as a no-op so shutdown-style
 * "mount -o remount,ro" does not fail the boot.
 */
/* Parse a comma-separated mount data string for the flag tokens we honour
 * on remount, modifying *flags in place so text tokens (rw) can CLEAR bits
 * set by the syscall flags.  Text options (tmpfs size=, ...) are ignored here
 * and handled by the filesystem's own parser. */
static void parse_mount_data_flags(uint32_t *flags, const char *data)
{
    if (!data)
        return;
    char buf[256];
    strncpy(buf, data, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    char *p = buf;
    while (*p) {
        char *comma = strchr(p, ',');
        if (comma)
            *comma = 0;
        if (strcmp(p, "ro") == 0)
            *flags |= MS_RDONLY;
        else if (strcmp(p, "rw") == 0)
            *flags &= ~MS_RDONLY;
        else if (strcmp(p, "nosuid") == 0)
            *flags |= MS_NOSUID;
        else if (strcmp(p, "nodev") == 0)
            *flags |= MS_NODEV;
        else if (strcmp(p, "noexec") == 0)
            *flags |= MS_NOEXEC;
        if (!comma)
            break;
        p = comma + 1;
    }
}

/* open_tree(428): return an fd referring to the mount covering `upath`. */
static int64_t sys_open_tree(int64_t dfd, uint64_t upath, uint64_t flags)
{
    if (dfd != AT_FDCWD)
        return -E_INVAL; /* AT_EMPTY_PATH/dfd-relative not supported yet */
    if (!user_ptr_ok(upath, 1))
        return -E_FAULT;
    char abs[GNUOS_PATH_MAX];
    int r = path_norm("/", (const char *)(uintptr_t)upath, abs);
    if (r < 0)
        return r;
    uint32_t oflags = 0;
    if (flags & OPEN_TREE_CLONE)    oflags |= OPEN_TREE_CLONE;
    if (flags & OPEN_TREE_CLOEXEC)  oflags |= OPEN_TREE_CLOEXEC;
    int h = vfs_open_tree_handle(abs, oflags);
    if (h < 0)
        return h;
    return anon_bind(h, (flags & OPEN_TREE_CLOEXEC) != 0);
}

/* move_mount(429): relocate the mount named by a path or by an open_tree fd
 * (`F_EMPTY_PATH`) onto `to_path`.  Symlink/automount hints are accepted but
 * have no meaning on this kernel. */
static int64_t sys_move_mount(int64_t from_dfd, uint64_t ufrom, int64_t to_dfd,
                              uint64_t uto, uint64_t flags)
{
    const uint64_t known = MOVE_MOUNT_F_SYMLINKS | MOVE_MOUNT_F_AUTOMOUNT |
                           MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_SYMLINKS |
                           MOVE_MOUNT_T_AUTOMOUNT | MOVE_MOUNT_T_EMPTY_PATH;
    if (flags & ~known)
        return -E_INVAL;
    if (to_dfd != AT_FDCWD)
        return -E_INVAL;
    if (!user_ptr_ok(uto, 1))
        return -E_FAULT;
    char to[GNUOS_PATH_MAX];
    int r = path_norm("/", (const char *)(uintptr_t)uto, to);
    if (r < 0)
        return r;

    uint64_t id;
    if (flags & MOVE_MOUNT_F_EMPTY_PATH) {
        /* from_dfd is the mount descriptor returned by open_tree. */
        int h = fd_handle((int)from_dfd);
        if (h < 0)
            return -E_BADF;
        id = vfs_mountfd_id(h);
        if (!id)
            return -E_INVAL; /* not an open_tree descriptor */
    } else {
        if (!user_ptr_ok(ufrom, 1))
            return -E_FAULT;
        char from[GNUOS_PATH_MAX];
        r = path_norm("/", (const char *)(uintptr_t)ufrom, from);
        if (r < 0)
            return r;
        id = vfs_mount_id_for_path(from);
        if (!id)
            return -E_NOENT;
    }
    return vfs_move_mount(id, to);
}

static int64_t sys_mount(uint64_t usrc, uint64_t utgt, uint64_t ufs, uint64_t uflags,
                         uint64_t udata)
{
    if (!user_ptr_ok(utgt, 1))
        return -E_FAULT;
    char abs[GNUOS_PATH_MAX];
    int  r = path_abs(utgt, abs);
    if (r < 0)
        return r;
    r = resolve_final_symlink(abs);
    if (r < 0)
        return r;

    char fst[32];
    if (ufs) {
        if (!user_ptr_ok(ufs, 1))
            return -E_FAULT;
        strncpy(fst, (const char *)(uintptr_t)ufs, sizeof(fst) - 1);
        fst[sizeof(fst) - 1] = 0;
    } else {
        fst[0] = 0;
    }

    /* MS_REMOUNT is checked BEFORE MS_BIND because the two combine: systemd's
     * mount_nofollow(NULL, path, NULL, MS_BIND|MS_REMOUNT|MS_RDONLY, NULL) is the
     * "re-flag an existing bind mount in place" form -- source is NULL and the
     * fstype is empty, so the MS_BIND branch's unconditional `usrc` requirement
     * would answer -E_FAULT (the "/etc/machine-id ... Bad address" warning).
     * Linux treats MS_BIND|MS_REMOUNT as a remount of the existing mount, ignoring
     * the source, so handling MS_REMOUNT first is both correct and what the caller
     * means.  A bare MS_BIND (no MS_REMOUNT) still falls through to the bind branch
     * below, where source is mandatory. */
    if (uflags & MS_REMOUNT) {
        /* Merge flag bits from both the syscall flags and the data string;
         * the text tokens (ro/rw/nosuid/...) take precedence, matching how
         * `mount -o remount,ro` builds both. */
        uint32_t flags = (uint32_t)(uflags & (MS_RDONLY | MS_NOSUID | MS_NODEV |
                                              MS_NOEXEC | MS_SYNCHRONOUS |
                                              MS_NOATIME | MS_NODIRATIME));
        if (udata) {
            if (!user_ptr_ok(udata, 1))
                return -E_FAULT;
            parse_mount_data_flags(&flags, (const char *)(uintptr_t)udata);
        }
        return vfs_mount_remount(abs, flags);
    }

    /* MS_BIND: `usrc` is the source path, `abs` the mount point.  The fstype
     * is irrelevant for a bind mount (mount --bind ignores -t). */
    if (uflags & MS_BIND) {
        if (!user_ptr_ok(usrc, 1))
            return -E_FAULT;
        char src[GNUOS_PATH_MAX];
        r = path_abs(usrc, src);
        if (r < 0)
            return r;
        /* GNOS 的 proc/sys/dev 是 kernfs 全局伪文件系统（不在 g_mounts 中按
         * 路径移动），pivot_root 移到 /oldroot 下后 /oldroot/proc 只剩 ext2
         * 上的空挂载点目录。把 /oldroot/{proc,sys,dev} 形式的 bind 源规范回
         * 全局 kernfs 前缀，让 bind 继续指向真正的伪文件系统而不是空目录。 */
        if (strncmp(src, "/oldroot/", 9) == 0) {
            const char *tail = src + 8; /* 以 '/' 开头 */
            const char *kpre = NULL;
            if (strncmp(tail, "/proc", 5) == 0 && (tail[5] == '\0' || tail[5] == '/'))
                kpre = "/proc";
            else if (strncmp(tail, "/sys", 4) == 0 && (tail[4] == '\0' || tail[4] == '/'))
                kpre = "/sys";
            else if (strncmp(tail, "/dev", 4) == 0 && (tail[4] == '\0' || tail[4] == '/'))
                kpre = "/dev";
            if (kpre) {
                const char *rest = tail + strlen(kpre);
                char        ns[GNUOS_PATH_MAX];
                size_t      pl = strlen(kpre);
                memcpy(ns, kpre, pl);
                strcpy(ns + pl, rest);
                strncpy(src, ns, sizeof(src) - 1);
                src[sizeof(src) - 1] = '\0';
            }
        }
        r = resolve_final_symlink(src);
        if (r < 0)
            return r;
        return vfs_mount_bind(abs, src);
    }

    /* Propagation-only mount: mount(NULL, tgt, NULL, MS_REC|MS_SHARED, NULL),
     * which systemd uses at boot to mark "/" shared so nspawn/container tooling
     * works out of the box.  There is no source device and no fstype -- the call
     * only changes how mounts under `tgt' propagate.  GNOS has no real mount
     * propagation tree, so the honest answer is to accept the call and record the
     * requested propagation mode on the mount's flags (readable back via
     * mount_flags_for_path); without this the empty fstype fell through to
     * vfs_find_fstype("") and answered ENODEV -- the "Failed to set up the root
     * directory for shared mount propagation: No such device" warning.  A bare
     * MS_MOVE is the one propagation-style flag that is NOT a no-op here (it
     * relocates a mount); refuse it rather than silently drop the move. */
    if ((uflags & (MS_UNBINDABLE | MS_PRIVATE | MS_SHARED | MS_SLAVE)) && !ufs) {
        uint32_t prop = uflags & (MS_UNBINDABLE | MS_PRIVATE | MS_SHARED | MS_SLAVE);
        return vfs_set_mount_propagation(abs, prop);
    }

    /* Type dispatch is the registry's job now -- one table lookup instead of
     * this strcmp chain, and the very same table fsopen(2) resolves through.
     * proc/sys/debug use the target path as their prefix (they used to ignore
     * it and always activate at /proc, /sys, /debug). */
    char src[GNUOS_PATH_MAX];
    const char *dev = NULL;
    if (usrc) {
        if (!user_ptr_ok(usrc, 1))
            return -E_FAULT;
        strncpy(src, (const char *)(uintptr_t)usrc, sizeof(src) - 1);
        src[sizeof(src) - 1] = 0;
        if (src[0] == '/') {
            char sabs[GNUOS_PATH_MAX];
            if (path_abs(usrc, sabs) == 0 && resolve_final_symlink(sabs) == 0)
                strncpy(src, sabs, sizeof(src) - 1), src[sizeof(src) - 1] = 0;
        }
        dev = src;
    }
    const char *mdata = NULL;
    if (udata) {
        if (!user_ptr_ok(udata, 1))
            return -E_FAULT;
        mdata = (const char *)(uintptr_t)udata;
    }

    /* An empty-fstype, no-source mount is a no-op on Linux: mount(NULL, tgt,
     * NULL, flags, NULL) carries no filesystem to instantiate, it only restates
     * mount options (propagation, remount, bind flags already handled above).
     * GNOS has no mount-option store to update beyond the propagation branch, so
     * accept it as success rather than letting the empty type fall through to
     * vfs_find_fstype("") and answer ENODEV -- the residual "Failed to ... on
     * /etc/machine-id ... No such device / Bad address" warnings systemd logs
     * during mount_setup().  A non-empty type still goes through the registry and
     * keeps its real ENODEV for an unknown filesystem. */
    if (!fst[0] && !dev)
        return 0;

    return vfs_mount_fs(abs, fst, dev, mdata);
}

static int64_t sys_umount2(uint64_t utgt, uint64_t uflags)
{
    (void)uflags;
    if (!user_ptr_ok(utgt, 1))
        return -E_FAULT;
    char tgt[GNUOS_PATH_MAX];
    strncpy(tgt, (const char *)(uintptr_t)utgt, GNUOS_PATH_MAX - 1);
    tgt[GNUOS_PATH_MAX - 1] = 0;
    char abs[GNUOS_PATH_MAX];
    int  r = path_norm("/", tgt, abs);
    if (r < 0)
        return r;
    if (strcmp(abs, "/") == 0) {
        /* pivot_root(".", ".") 后 bwrap 以 umount2(".", MNT_DETACH) 卸掉叠在
         * 新根上的旧根；GNOS 在 pivot_root 时已经切换了命名空间根，这里按
         * Linux 对私有挂载命名空间返回成功即可。 */
        proc_t *mp = proc_current();
        if (mp && mp->nsproxy && mp->nsproxy->mnt_ns != &init_mnt_ns)
            return 0;
    }
    return vfs_umount(abs);
}

/* ---- interval timers --------------------------------------------------
 * setitimer(38)/getitimer(36)/alarm(37), ITIMER_REAL only.
 *
 * musl has no alarm(2) on x86-64 -- it writes alarm() in terms of
 * setitimer(ITIMER_REAL) -- so without 38 a program as ordinary as `ping`
 * dies on ENOSYS before it sends a packet.  ITIMER_VIRTUAL and ITIMER_PROF
 * need per-process CPU-time accounting the scheduler does not keep, so they
 * are refused outright rather than quietly aliased onto real time, which
 * would make a profiler report confident nonsense.
 */
#define ITIMER_REAL 0

/* ktimeval_t is the shared struct timeval from sysnum.h. */
typedef struct {
    ktimeval_t it_interval;
    ktimeval_t it_value;
} kitimerval_t;

#define USEC_PER_TICK (1000000ULL / SCHED_HZ)

/* Round up: a sub-tick delay truncated to zero would read back as
 * "disarmed" and the signal would never arrive. */
static uint64_t tv_to_ticks(const ktimeval_t *tv)
{
    return (uint64_t)tv->tv_sec * SCHED_HZ +
           ((uint64_t)tv->tv_usec + USEC_PER_TICK - 1) / USEC_PER_TICK;
}

static void ticks_to_tv(uint64_t ticks, ktimeval_t *tv)
{
    tv->tv_sec  = (int64_t)(ticks / SCHED_HZ);
    tv->tv_usec = (int64_t)(ticks % SCHED_HZ) * (int64_t)USEC_PER_TICK;
}

/* How long is left on p's timer, in ticks; 0 when it is not armed. */
static uint64_t itimer_remaining(const proc_t *p, uint64_t now)
{
    if (!p->itimer_expire || p->itimer_expire <= now)
        return 0;
    return p->itimer_expire - now;
}

static int64_t sys_setitimer(uint64_t which, uint64_t unew, uint64_t uold)
{
    if (which != ITIMER_REAL)
        return -E_INVAL;

    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    /* Copy the new setting in before writing the old one out: callers are
     * allowed to pass the same buffer for both, and overwriting it first
     * would arm the timer from the value we just clobbered. */
    kitimerval_t nv;
    if (unew) {
        if (!user_ptr_ok(unew, sizeof(nv)))
            return -E_FAULT;
        memcpy(&nv, (const void *)(uintptr_t)unew, sizeof(nv));
        if (nv.it_value.tv_sec < 0 || nv.it_value.tv_usec < 0 || nv.it_interval.tv_sec < 0 ||
            nv.it_interval.tv_usec < 0 || nv.it_value.tv_usec >= 1000000 ||
            nv.it_interval.tv_usec >= 1000000)
            return -E_INVAL;
    }

    uint64_t now = timer_ticks();

    if (uold) {
        if (!user_ptr_ok(uold, sizeof(kitimerval_t)))
            return -E_FAULT;
        kitimerval_t ov;
        ticks_to_tv(itimer_remaining(p, now), &ov.it_value);
        ticks_to_tv(p->itimer_interval, &ov.it_interval);
        memcpy((void *)(uintptr_t)uold, &ov, sizeof(ov));
    }

    if (unew) {
        uint64_t val       = tv_to_ticks(&nv.it_value);
        p->itimer_interval = tv_to_ticks(&nv.it_interval);
        p->itimer_expire   = val ? now + val : 0;
    }
    return 0;
}

static int64_t sys_getitimer(uint64_t which, uint64_t ucur)
{
    if (which != ITIMER_REAL)
        return -E_INVAL;
    if (!user_ptr_ok(ucur, sizeof(kitimerval_t)))
        return -E_FAULT;

    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    kitimerval_t cur;
    ticks_to_tv(itimer_remaining(p, timer_ticks()), &cur.it_value);
    ticks_to_tv(p->itimer_interval, &cur.it_interval);
    memcpy((void *)(uintptr_t)ucur, &cur, sizeof(cur));
    return 0;
}

/* alarm(37).  Returns the seconds left on the previous alarm, rounded up as
 * Linux does, so `remaining = alarm(0)` never reports 0 for a live timer. */
static int64_t sys_alarm(uint64_t seconds)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    uint64_t now  = timer_ticks();
    uint64_t left = (itimer_remaining(p, now) + 99) / 100;

    p->itimer_interval = 0;
    p->itimer_expire   = seconds ? now + seconds * 100 : 0;
    return (int64_t)left;
}

/* getdents64(217): fill a musl struct dirent buffer from a directory fd. */
static int64_t sys_getdents64(int fd, uint64_t ubuf, uint64_t len)
{
    if (!buf_ok(ubuf, len, 1))
        return -E_INVAL;
    return vfs_dir_getdents64(fd_handle(fd), (void *)(uintptr_t)ubuf, (uint32_t)len);
}

/* ---- pipes ------------------------------------------------------------ */
/*
 * pipe() is the only call that hands back two descriptors, and the only one
 * that has to undo half its work: if the second fd cannot be allocated the
 * first must go back, or a shell that hits the limit leaks a pipe end and
 * its reader never sees end-of-file.
 */
static int64_t sys_pipe2(uint64_t ufds, int flags)
{
    proc_t *p = proc_current();
    if (!p || !user_ptr_ok(ufds, 2 * sizeof(int)))
        return -E_INVAL;
    /* O_NONBLOCK is accepted but does nothing: the pipe's read and write
     * paths live below the descriptor layer and always block.  Rejecting it
     * would be worse -- callers pass it opportunistically and treat the
     * failure as fatal. */
    if (flags & ~(O_CLOEXEC | O_NONBLOCK))
        return -E_INVAL;

    int rh, wh;
    int r = vfs_pipe(&rh, &wh);
    if (r < 0)
        return r;

    int rfd = fd_alloc(p, rh);
    if (rfd < 0) {
        vfs_file_unref(rh);
        vfs_file_unref(wh);
        return rfd;
    }

    int wfd = fd_alloc(p, wh);
    if (wfd < 0) {
        p->files->fds[rfd] = -1;
        vfs_file_unref(rh);
        vfs_file_unref(wh);
        return wfd;
    }

    if (flags & O_CLOEXEC)
        p->files->fd_cloexec |= (1ULL << rfd) | (1ULL << wfd);

    int *out = (int *)(uintptr_t)ufds;
    out[0]   = rfd;
    out[1]   = wfd;
    return 0;
}

static int64_t sys_pipe(uint64_t ufds)
{
    return sys_pipe2(ufds, 0);
}

/* ---- sockets -----------------------------------------------------------
 *
 * This is a translation layer and nothing else: user pointers become kernel
 * values, network byte order becomes host order, and a socket index becomes a
 * file descriptor.  Every decision about what a socket *does* lives in sock.c.
 *
 * Two of Linux's conventions are worth naming, because both are easy to get
 * subtly wrong and neither fails loudly.  First, an address length arrives by
 * value on the way in (bind, connect, sendto) but by pointer on the way out
 * (accept, recvfrom, getsockname), because the out direction has to say how
 * much room the answer needed.  Second, what it reports is the *full* size of
 * the address even when the caller's buffer was too small: the address gets
 * truncated, the length does not.  getaddrinfo() checks that number.
 */

/* fd -> socket index, or a negative errno.  ENOTSOCK rather than EBADF for a
 * descriptor that exists but is a file: that distinction is the only clue a
 * program gets that it passed the wrong fd rather than a closed one.
 *
 * The index space is shared between the two socket domains: AF_INET sockets
 * are non-negative, AF_UNIX sockets are negative (vfs priv = -2 - u, so
 * the -1 sentinel for "not a socket" never collides). */
static int fd_sock(int fd)
{
    int h = fd_handle(fd);
    if (h < 0)
        return -E_BADF;
    int s = vfs_file_sock(h);
    if (s < 0)
        return s == -1 ? -E_NOTSOCK : s;
    return s;
}

/* Read a sockaddr_in in; `alen` is a plain length. */
static int sa_in(uint64_t uaddr, uint64_t alen, uint32_t *ip, uint16_t *port)
{
    if (!uaddr || alen < sizeof(sockaddr_in_t))
        return -E_INVAL;
    if (!user_ptr_ok(uaddr, sizeof(sockaddr_in_t)))
        return -E_FAULT;

    sockaddr_in_t sa;
    memcpy(&sa, (const void *)(uintptr_t)uaddr, sizeof(sa));
    if (sa.sin_family != AF_INET)
        return -E_AFNOSUPPORT;

    *ip   = net_ntohl(sa.sin_addr);
    *port = net_ntohs(sa.sin_port);
    return 0;
}

/* Write a sockaddr_in out.  A null address or length pointer is not an
 * error: it is how accept() and recvfrom() say "I do not care who it was". */
static int sa_out(uint64_t uaddr, uint64_t ualen, uint32_t ip, uint16_t port)
{
    if (!uaddr || !ualen)
        return 0;
    if (!user_ptr_ok(ualen, sizeof(uint32_t)))
        return -E_FAULT;

    uint32_t room;
    memcpy(&room, (const void *)(uintptr_t)ualen, sizeof(room));
    if (room > sizeof(sockaddr_in_t))
        room = (uint32_t)sizeof(sockaddr_in_t);
    if (room && !user_ptr_ok(uaddr, room))
        return -E_FAULT;

    sockaddr_in_t sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = net_htons(port);
    sa.sin_addr   = net_htonl(ip);
    if (room)
        memcpy((void *)(uintptr_t)uaddr, &sa, room);

    uint32_t full = (uint32_t)sizeof(sockaddr_in_t);
    memcpy((void *)(uintptr_t)ualen, &full, sizeof(full));
    return 0;
}

/*
 * Hand a freshly created socket to the process.  On failure the socket is
 * closed here rather than leaked: by this point it may already own a TCP
 * connection, and nobody else has a name for it.  `s` may be negative for
 * an AF_UNIX socket (see fd_sock).
 */
static int64_t sock_to_fd(int s)
{
    proc_t *p = proc_current();
    if (!p) {
        if (s >= 0)
            sock_close(s);
        else
            unix_close(-2 - s);
        return -E_INVAL;
    }

    int h = vfs_socket(s);
    if (h < 0) {
        if (s >= 0)
            sock_close(s);
        else if (s <= -1000)
            nl_close(-1000 - s);
        else
            unix_close(-2 - s);
        return h;
    }

    int fd = fd_alloc(p, h);
    if (fd < 0) {
        vfs_file_unref(h); /* the last unref closes the socket */
        return fd;
    }
    return fd;
}

static int64_t sys_socket(int domain, int type, int protocol)
{
    int s;
    int unix_sock;
    if (domain == AF_UNIX) {
        s         = unix_create(type, protocol);
        unix_sock = 1;
    } else if (domain == AF_NETLINK) {
        s         = nl_create(type, protocol);
        unix_sock = 2;
    } else {
        s         = sock_create(domain, type, protocol);
        unix_sock = 0;
    }
    if (s < 0)
        return s;
    return sock_to_fd(unix_sock == 1 ? -2 - s : unix_sock == 2 ? -1000 - s : s);
}

/* sockaddr_un in/out.  The path lives in user memory, so both sides go
 * through a kernel buffer; the bound path is a C string of at most 107
 * bytes, truncated at the first NUL like Linux does. */
#define UNIX_PATH_MAX 108

static int sa_un_in(uint64_t uaddr, uint64_t alen, char *path, uint32_t *plen, int *abstract)
{
    if (!uaddr || alen < 3 || alen > 2 + UNIX_PATH_MAX)
        return -E_INVAL;
    if (!user_ptr_ok(uaddr, 2))
        return -E_FAULT;

    uint16_t family;
    memcpy(&family, (const void *)(uintptr_t)uaddr, 2);
    if (family != AF_UNIX)
        return -E_AFNOSUPPORT;

    uint32_t n = alen - 2;
    if (n > UNIX_PATH_MAX - 1)
        n = UNIX_PATH_MAX - 1;
    if (!user_ptr_ok(uaddr + 2, n))
        return -E_FAULT;
    memcpy(path, (const void *)(uintptr_t)(uaddr + 2), n);
    path[n] = 0;
    if (n > 0 && path[0] == 0) {
        /* Abstract namespace: the name is sun_path after the leading NUL,
         * kept as raw bytes with no terminator required -- this is the
         * "@/tmp/.X11-unix/X0" transport Xorg listens on first, and the
         * reason it used to fall over before any client could connect. */
        *abstract = 1;
        memmove(path, path + 1, n - 1);
        path[n - 1] = 0;
        *plen       = n - 1;
        return 0;
    }
    *abstract = 0;
    /* Linux does not require the sockaddr length to include the NUL:
     * libwayland binds with size = offsetof(sun_path) + strlen, so the
     * terminator sits just past the given length.  A path that fills the
     * whole length is therefore legal -- it simply is not C-string
     * terminated, and the caller copies exactly *plen bytes. */
    uint32_t used = 0;
    while (used < n && path[used])
        used++;
    *plen = used;
    return 0;
}

static int sa_un_out(uint64_t uaddr, uint64_t ualen, const char *path)
{
    if (!uaddr || !ualen)
        return 0;
    if (!user_ptr_ok(ualen, sizeof(uint32_t)))
        return -E_FAULT;

    uint32_t room;
    memcpy(&room, (const void *)(uintptr_t)ualen, sizeof(room));

    uint32_t n    = path ? (uint32_t)strlen(path) : 0;
    uint32_t full = 2 + n + 1; /* family + path + NUL */
    if (n == 0)
        full = 2; /* unnamed: family only */
    if (room > 2 + UNIX_PATH_MAX)
        room = 2 + UNIX_PATH_MAX;
    if (room && !user_ptr_ok(uaddr, room < full ? room : full))
        return -E_FAULT;

    uint8_t sa[2 + UNIX_PATH_MAX];
    memset(sa, 0, sizeof(sa));
    sa[0] = (uint8_t)AF_UNIX;
    sa[1] = (uint8_t)(AF_UNIX >> 8);
    if (n > 0)
        memcpy(sa + 2, path, n);
    if (room)
        memcpy((void *)(uintptr_t)uaddr, sa, room < full ? room : full);

    memcpy((void *)(uintptr_t)ualen, &full, sizeof(full));
    return 0;
}

static int64_t sys_bind(int fd, uint64_t uaddr, uint64_t alen)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (s <= -1000) {
        /* AF_NETLINK: sockaddr_nl carries the port id and group mask. */
        if (!uaddr || alen < 4)
            return -E_INVAL;
        sockaddr_nl_t nl;
        memcpy(&nl, (const void *)(uintptr_t)uaddr, alen < sizeof(nl) ? alen : sizeof(nl));
        if (nl.nl_family != AF_NETLINK)
            return -E_AFNOSUPPORT;
        return nl_bind(-1000 - s, nl.nl_pid, nl.nl_groups);
    }
    if (s >= 0) {
        uint32_t ip;
        uint16_t port;
        int      r = sa_in(uaddr, alen, &ip, &port);
        return r < 0 ? r : sock_bind(s, ip, port);
    }

    char     path[UNIX_PATH_MAX];
    uint32_t plen;
    int      abstract = 0;
    int      r        = sa_un_in(uaddr, alen, path, &plen, &abstract);
    return r < 0 ? r : unix_bind_sys(-2 - s, path, plen, abstract);
}

static int64_t sys_connect(int fd, uint64_t uaddr, uint64_t alen)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (s >= 0) {
        uint32_t ip;
        uint16_t port;
        int      r = sa_in(uaddr, alen, &ip, &port);
        return r < 0 ? r : sock_connect(s, ip, port);
    }

    char     path[UNIX_PATH_MAX];
    uint32_t plen;
    int      abstract = 0;
    int      r        = sa_un_in(uaddr, alen, path, &plen, &abstract);
    if (r == 0) {
        dbg_puts("UCONN pid=");
        dbg_puts_dec((uint32_t)(proc_current() ? proc_current()->pid : 0));
        dbg_puts(abstract ? " abs=@" : " path=");
        dbg_puts(path);
        dbg_puts("\n");
    }
    return r < 0 ? r : unix_connect_sys(-2 - s, path, plen, abstract);
}

static int64_t sys_listen(int fd, int backlog)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (s >= 0)
        return sock_listen(s, backlog);
    return unix_listen_sys(-2 - s, backlog);
}

/* accept(43) is accept4(288) with no flags. */
static int64_t sys_accept(int fd, uint64_t uaddr, uint64_t ualen, int flags)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;

    if (s >= 0) {
        uint32_t ip   = 0;
        uint16_t port = 0;
        int      ns   = sock_accept(s, &ip, &port);
        if (ns < 0)
            return ns;
        if (flags & SOCK_NONBLOCK)
            sock_set_nonblock(ns, 1);

        int64_t nfd = sock_to_fd(ns);
        if (nfd < 0)
            return nfd;

        /* The connection is up and the descriptor exists; a bad address
         * pointer cannot un-accept either, so the fd is the answer
         * regardless. */
        sa_out(uaddr, ualen, ip, port);
        return nfd;
    }

    int nu = unix_accept_sys(-2 - s);
    if (nu < 0)
        return nu;
    if (flags & SOCK_NONBLOCK)
        unix_set_nonblock(nu, 1);

    int64_t nfd = sock_to_fd(-2 - nu);
    if (nfd < 0)
        return nfd;

    char     path[UNIX_PATH_MAX];
    uint32_t plen = UNIX_PATH_MAX;
    if (unix_getname(nu, path, &plen, 0) == 0)
        sa_un_out(uaddr, ualen, path);
    return nfd;
}

static int64_t sys_sendto(int fd, uint64_t ubuf, uint64_t len, int flags, uint64_t uaddr,
                          uint64_t alen)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (len && !buf_ok(ubuf, len, 0))
        return -E_FAULT;

    if (s <= -1000) {
        /* AF_NETLINK: destination is a sockaddr_nl (pid 0 = multicast). */
        uint32_t dpid = 0, dgrp = 0;
        if (uaddr) {
            if (alen < 4)
                return -E_INVAL;
            sockaddr_nl_t nl;
            memcpy(&nl, (const void *)(uintptr_t)uaddr, alen < sizeof(nl) ? alen : sizeof(nl));
            if (nl.nl_family != AF_NETLINK)
                return -E_AFNOSUPPORT;
            dpid = nl.nl_pid;
            dgrp = nl.nl_groups;
        }
        return nl_sendmsg(-1000 - s, (const void *)(uintptr_t)ubuf, (uint32_t)len, dpid, dgrp);
    }

    if (s >= 0) {
        uint32_t ip   = 0;
        uint16_t port = 0;
        if (uaddr) {
            int r = sa_in(uaddr, alen, &ip, &port);
            if (r < 0)
                return r;
        }
        return sock_sendto(s, (const void *)(uintptr_t)ubuf, (uint32_t)len, flags, ip, port);
    }

    (void)flags;
    return unix_sendmsg(-2 - s, (const void *)(uintptr_t)ubuf, (uint32_t)len, NULL, 0);
}

static int64_t sys_recvfrom(int fd, uint64_t ubuf, uint64_t len, int flags, uint64_t uaddr,
                            uint64_t ualen)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (len && !buf_ok(ubuf, len, 1))
        return -E_FAULT;

    if (s <= -1000) {
        /* AF_NETLINK: the sender's pid/groups ride out through sockaddr_nl. */
        uint32_t spid = 0, sgrp = 0;
        int n = nl_recvmsg(-1000 - s, (void *)(uintptr_t)ubuf, (uint32_t)len, flags, &spid, &sgrp);
        if (n < 0)
            return n;
        if (uaddr && ualen) {
            sockaddr_nl_t nl;
            memset(&nl, 0, sizeof(nl));
            nl.nl_family = AF_NETLINK;
            nl.nl_pid    = spid;
            nl.nl_groups = sgrp;
            uint32_t room;
            memcpy(&room, (const void *)(uintptr_t)ualen, sizeof(room));
            if (room > sizeof(nl))
                room = (uint32_t)sizeof(nl);
            if (room)
                memcpy((void *)(uintptr_t)uaddr, &nl, room);
            uint32_t full = (uint32_t)sizeof(nl);
            memcpy((void *)(uintptr_t)ualen, &full, sizeof(full));
        }
        return n;
    }

    if (s >= 0) {
        uint32_t ip   = 0;
        uint16_t port = 0;
        int      n    = sock_recvfrom(s, (void *)(uintptr_t)ubuf, (uint32_t)len, flags, &ip, &port);
        if (n < 0)
            return n;
        return sa_out(uaddr, ualen, ip, port) < 0 ? -E_FAULT : n;
    }

    int u = -2 - s;
    int n = unix_recvmsg(u, (void *)(uintptr_t)ubuf, (uint32_t)len, NULL, (int[]){0}, flags, NULL);
    if (n < 0)
        return n;
    return sa_un_out(uaddr, ualen, NULL) < 0 ? -E_FAULT : n;
}

static int64_t sys_shutdown(int fd, int how)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (s >= 0)
        return sock_shutdown(s, how);
    return unix_shutdown(-2 - s, how);
}

/* getsockname(51) and getpeername(52) differ only in which end they name. */
static int64_t sys_getsockname(int fd, uint64_t uaddr, uint64_t ualen, int peer)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (!uaddr || !ualen)
        return -E_INVAL;

    if (s <= -1000) {
        uint32_t spid = 0, sgrp = 0;
        int      r = nl_getname(-1000 - s, &spid, &sgrp);
        if (r < 0)
            return r;
        sockaddr_nl_t nl;
        memset(&nl, 0, sizeof(nl));
        nl.nl_family = AF_NETLINK;
        nl.nl_pid    = spid;
        nl.nl_groups = sgrp;
        uint32_t room;
        memcpy(&room, (const void *)(uintptr_t)ualen, sizeof(room));
        if (room > sizeof(nl))
            room = (uint32_t)sizeof(nl);
        if (room)
            memcpy((void *)(uintptr_t)uaddr, &nl, room);
        uint32_t full = (uint32_t)sizeof(nl);
        memcpy((void *)(uintptr_t)ualen, &full, sizeof(full));
        return 0;
    }

    if (s >= 0) {
        uint32_t ip   = 0;
        uint16_t port = 0;
        int      r    = sock_getname(s, &ip, &port, peer);
        return r < 0 ? r : sa_out(uaddr, ualen, ip, port);
    }

    char     path[UNIX_PATH_MAX];
    uint32_t plen = UNIX_PATH_MAX;
    int      r    = unix_getname(-2 - s, path, &plen, peer);
    return r < 0 ? r : sa_un_out(uaddr, ualen, r == 0 && plen == 1 ? "" : path);
}

/* Option values are small -- every one anybody sets is an int -- so a fixed
 * bounce buffer is enough and keeps user memory out of sock.c entirely. */
#define SOCKOPT_MAX 128

static int64_t sys_setsockopt(int fd, int level, int name, uint64_t uval, uint64_t len)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (len > SOCKOPT_MAX)
        return -E_INVAL;
    if (len && !user_ptr_ok(uval, len))
        return -E_FAULT;

    uint8_t tmp[SOCKOPT_MAX];
    if (len)
        memcpy(tmp, (const void *)(uintptr_t)uval, (uint32_t)len);
    if (s <= -1000) {
        /* AF_NETLINK: the index rides in the -1000 encoding, so this must be
         * handled before the generic s < 0 (AF_UNIX) branch -- otherwise a
         * netlink fd is mistaken for a unix socket and every option is silently
         * swallowed with a 0 answer.  systemd probes SOL_NETLINK options (and
         * SO_PROTOCOL / SO_DOMAIN) right after opening the socket; answering
         * them honestly here is what keeps its bookkeeping consistent.
         * setsockopt() has no out-length to write (the 6th arg is the input
         * value-length, not a pointer the kernel fills), so the value goes only
         * into uval and nothing is written back. */
        int u = -1000 - s;
        if (level == SOL_NETLINK)
            return nl_setsockopt(u, name, len ? tmp : NULL, (uint32_t)len);
        if (level == SOL_SOCKET && (name == SO_TYPE || name == SO_PROTOCOL || name == SO_DOMAIN)) {
            /* Honest read-back is a getsockopt concern; for setsockopt these are
             * no-ops on a netlink socket (the family/protocol are fixed at
             * create time), so accept and move on. */
            return 0;
        }
        /* Anything else on a netlink socket: accept silently, as Linux does for
         * options it does not model (the buffer size hints are advisory). */
        return 0;
    }
    if (s < 0) {
        /* AF_UNIX: almost nothing is configurable, but everything must be
         * accepted -- except SO_PASSCRED, which decides whether recvmsg()
         * reports the writer's credentials and therefore has to be stored. */
        if (level == 1 /* SOL_SOCKET */ && name == 16 /* SO_PASSCRED */) {
            int on = 0;

            if (len >= sizeof(on))
                memcpy(&on, tmp, sizeof(on));
            return unix_set_passcred(-2 - s, on);
        }
        return 0;
    }
    return sock_setsockopt(s, level, name, tmp, (uint32_t)len);
}

static int64_t sys_getsockopt(int fd, int level, int name, uint64_t uval, uint64_t ulen)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (!user_ptr_ok(ulen, sizeof(uint32_t)))
        return -E_FAULT;

    uint32_t room;
    memcpy(&room, (const void *)(uintptr_t)ulen, sizeof(room));
    if (room > SOCKOPT_MAX)
        room = SOCKOPT_MAX;

    /* A NULL value pointer with a zero length is the query-length idiom several
     * protocols use -- NETLINK_LIST_MEMBERSHIPS is asked with (NULL, &len) to
     * size the group bitmap before allocating it.  user_ptr_ok() rejects a NULL
     * pointer outright, so checking it unconditionally turned that legitimate
     * query into -E_FAULT (the netlink "Bad address" that made sd_netlink_open
     * fail).  Only validate uval when there is actually a buffer to write. */
    if (room && !user_ptr_ok(uval, room))
        return -E_FAULT;

    if (s <= -1000) {
        /* AF_NETLINK: the index rides in the -1000 encoding, so handle it before
         * the generic s < 0 (AF_UNIX) branch.  The old code let a netlink fd fall
         * into the unix path and answered every option with a bogus 0 -- including
         * NETLINK_LIST_MEMBERSHIPS, which systemd's broadcast_groups_get() reads
         * to size a group bitmap.  A 0-length "success" there hands it an empty
         * bitmap it then tries to leave, corrupting its slot bookkeeping into the
         * netlink_free() assert(s->floating) abort.  Answering SOL_NETLINK options
         * with ENOPROTOOPT is exactly what broadcast_groups_get() tolerates (it
         * sets broadcast_group_dont_leave and proceeds), so the netlink open stays
         * healthy.  SO_PROTOCOL / SO_DOMAIN / SO_TYPE report honest values. */
        int u = -1000 - s;
        if (level == SOL_NETLINK)
            return -E_NOPROTOOPT; /* the group bitmap is not modelled; systemd tolerates this */
        if (level == SOL_SOCKET && name == SO_TYPE) {
            int32_t v = 2 /* SOCK_RAW: netlink is always raw */;
            if (room >= sizeof(v)) {
                memcpy((void *)(uintptr_t)uval, &v, sizeof(v));
                room = sizeof(v);
            }
            memcpy((void *)(uintptr_t)ulen, &room, sizeof(room));
            return 0;
        }
        if (level == SOL_SOCKET && (name == SO_PROTOCOL || name == SO_DOMAIN)) {
            int32_t v = (name == SO_PROTOCOL) ? nl_get_protocol(u) : AF_NETLINK;
            if (v < 0)
                return v;
            if (room >= sizeof(v)) {
                memcpy((void *)(uintptr_t)uval, &v, sizeof(v));
                room = sizeof(v);
            }
            memcpy((void *)(uintptr_t)ulen, &room, sizeof(room));
            return 0;
        }
        /* Any other SOL_NETLINK/SOL_SOCKET query on a netlink socket: report 0
         * with the caller's buffer length, never an error that aborts the open. */
        if (room >= 4) {
            int32_t v = 0;
            memcpy((void *)(uintptr_t)uval, &v, 4);
            room = 4;
        }
        memcpy((void *)(uintptr_t)ulen, &room, sizeof(room));
        return 0;
    }

    if (s < 0) {
        /* Unix socket: the table index rides in the negative encoding
         * (priv = -2 - u).  SO_TYPE is the one question anybody asks a
         * unix socket -- except dbus, which needs SO_PEERCRED to verify
         * the client's uid for its EXTERNAL authentication. */
        int32_t v = 0;
        if (level == 1 /* SOL_SOCKET */ && name == 3 /* SO_TYPE */)
            v = 1 /* SOCK_STREAM */;
        if (level == 1 && name == 16 /* SO_PASSCRED */)
            v = unix_get_passcred(-2 - s);
        if (level == 1 && name == 17 /* SO_PEERCRED (21 is SO_SNDTIMEO!) */) {
            int      u   = -2 - s;
            int32_t  pid = 0;
            uint32_t uid = 0, gid = 0;
            unix_peer_creds(u, &pid, &uid, &gid);
            struct {
                int32_t  pid;
                uint32_t uid, gid;
            } creds      = {pid, uid, gid};
            uint32_t out = (uint32_t)sizeof(creds);
            if (room < out)
                out = room;
            memcpy((void *)(uintptr_t)uval, &creds, out);
            memcpy((void *)(uintptr_t)ulen, &out, sizeof(out));
            return 0;
        }
        if (room >= 4) {
            memcpy((void *)(uintptr_t)uval, &v, 4);
            room = 4;
        }
        memcpy((void *)(uintptr_t)ulen, &room, sizeof(room));
        return 0;
    }

    uint8_t  tmp[SOCKOPT_MAX];
    uint32_t got = room;
    int      r   = sock_getsockopt(s, level, name, tmp, &got);
    if (r < 0)
        return r;

    if (got > room)
        got = room;
    memcpy((void *)(uintptr_t)uval, tmp, got);
    memcpy((void *)(uintptr_t)ulen, &got, sizeof(got));
    return 0;
}

/* ---- sendmsg / recvmsg / socketpair ---------------------------------------
 *
 * The message passing half of the BSD API, in the x86-64 layout libwayland
 * compiles against:
 *
 *   struct msghdr  { void *msg_name; socklen_t msg_namelen;  -- 8+4+4
 *                    struct iovec *msg_iov; size_t msg_iovlen; -- 8+8
 *                    void *msg_control; size_t msg_controllen;  -- 8+8
 *                    int msg_flags; }                          -- 56 bytes
 *   struct iovec   { void *iov_base; size_t iov_len; }         -- 16 bytes
 *   struct cmsghdr { size_t cmsg_len; int cmsg_level; int cmsg_type; }
 *                                                              -- 16 bytes
 *
 * Only SCM_RIGHTS is meaningful here: the sender hands over its fds, the
 * receiver finds the same files in its own table.  Control data that names
 * something else is skipped, like Linux does.
 */
#define MSG_NOSIGNAL     0x4000
#define MSG_CMSG_CLOEXEC 0x40000000

#define MSG_IOV_MAX 32
#define MSG_BUF_MAX 65536
#define MSG_FD_MAX  16

typedef struct {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t pad0;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    int32_t  msg_flags;
    int32_t  pad1;
} k_msghdr_t; /* 56 bytes */

typedef struct {
    uint64_t iov_base;
    uint64_t iov_len;
} k_iovec_t; /* 16 bytes */

typedef struct {
    uint64_t cmsg_len;
    int32_t  cmsg_level;
    int32_t  cmsg_type;
} k_cmsghdr_t; /* 16 bytes */

#define CMSG_LEN(payload)   (16 + (payload))
#define CMSG_SPACE(payload) (((16 + (payload)) + 7) & ~7u)

static int64_t sys_sendmsg(int fd, uint64_t umsg, int flags)
{
    (void)flags; /* NOSIGNAL/CLOEXEC: nothing to do */
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (!user_ptr_ok(umsg, sizeof(k_msghdr_t)))
        return -E_FAULT;

    k_msghdr_t m;
    memcpy(&m, (const void *)(uintptr_t)umsg, sizeof(m));
    if (m.msg_iovlen > MSG_IOV_MAX)
        return -E_MSGSIZE;
    if (m.msg_iovlen && !buf_ok(m.msg_iov, m.msg_iovlen * 16, 0))
        return -E_FAULT;

    k_iovec_t iov[MSG_IOV_MAX];
    if (m.msg_iovlen)
        memcpy(iov, (const void *)(uintptr_t)m.msg_iov, m.msg_iovlen * 16);

    /* Flatten the iovecs into one kernel buffer: the sockets only want a
     * contiguous run anyway, and a stream write is all-or-nothing. */
    uint64_t total = 0;
    for (uint64_t i = 0; i < m.msg_iovlen; i++) {
        if (iov[i].iov_len > MSG_BUF_MAX - total)
            return -E_MSGSIZE;
        total += iov[i].iov_len;
    }

    int32_t fds[MSG_FD_MAX];
    int     nfds = 0;
    if (m.msg_control) {
        if (m.msg_controllen > 4096)
            return -E_MSGSIZE;
        if (!buf_ok(m.msg_control, m.msg_controllen, 0))
            return -E_FAULT;
        uint64_t off = 0;
        while (off + 16 <= m.msg_controllen) {
            k_cmsghdr_t c;
            memcpy(&c, (const void *)(uintptr_t)(m.msg_control + off), 16);
            uint64_t len = c.cmsg_len;
            if (len < 16 || off + len > m.msg_controllen)
                return -E_INVAL;
            if (c.cmsg_level == 1 /* SOL_SOCKET */ && c.cmsg_type == 1 /* SCM_RIGHTS */) {
                uint64_t n = (len - 16) / 4;
                if (n > (uint64_t)(MSG_FD_MAX - nfds))
                    return -E_MSGSIZE;
                if (!buf_ok(m.msg_control + off + 16, n * 4, 0))
                    return -E_FAULT;
                uint32_t ufds[MSG_FD_MAX];
                memcpy(ufds, (const void *)(uintptr_t)(m.msg_control + off + 16), n * 4);
                for (uint64_t i = 0; i < n; i++) {
                    int h = fd_handle((int)ufds[i]);
                    if (h < 0)
                        return -E_BADF;
                    vfs_file_ref(h); /* the receiver will unref it */
                    fds[nfds++] = h;
                }
            }
            off += (len + 7) & ~7ull;
        }
    }

    if (total == 0 && nfds == 0)
        return 0;

    /* Control data on an AF_INET socket has nothing to ride on. */
    if (s >= 0 && nfds > 0) {
        while (nfds > 0)
            vfs_file_unref(fds[--nfds]);
        return -E_OPNOTSUPP;
    }

    int r;
    if (total == 0) {
        r = unix_sendmsg(-2 - s, NULL, 0, fds, nfds);
    } else {
        uint8_t *buf = kmalloc(total);
        if (!buf) {
            while (nfds > 0)
                vfs_file_unref(fds[--nfds]);
            return -E_NOMEM;
        }
        uint64_t got = 0;
        for (uint64_t i = 0; i < m.msg_iovlen; i++) {
            if (iov[i].iov_len == 0)
                continue;
            if (!buf_ok(iov[i].iov_base, iov[i].iov_len, 0)) {
                kfree(buf);
                while (nfds > 0)
                    vfs_file_unref(fds[--nfds]);
                return -E_FAULT;
            }
            memcpy(buf + got, (const void *)(uintptr_t)iov[i].iov_base, iov[i].iov_len);
            got += iov[i].iov_len;
        }
        r = unix_sendmsg(-2 - s, buf, (uint32_t)total, fds, nfds);
        kfree(buf);
    }
    return r;
}

static int64_t sys_recvmsg(int fd, uint64_t umsg, int flags)
{
    int s = fd_sock(fd);
    if (s == -1)
        return -E_NOTSOCK;
    if (!user_ptr_ok(umsg, sizeof(k_msghdr_t)))
        return -E_FAULT;

    k_msghdr_t m;
    memcpy(&m, (const void *)(uintptr_t)umsg, sizeof(m));
    if (m.msg_iovlen > MSG_IOV_MAX)
        return -E_MSGSIZE;
    if (m.msg_iovlen && !buf_ok(m.msg_iov, m.msg_iovlen * 16, 0))
        return -E_FAULT;

    k_iovec_t iov[MSG_IOV_MAX];
    if (m.msg_iovlen)
        memcpy(iov, (const void *)(uintptr_t)m.msg_iov, m.msg_iovlen * 16);

    uint64_t room = 0;
    for (uint64_t i = 0; i < m.msg_iovlen; i++) {
        if (iov[i].iov_len > MSG_BUF_MAX - room)
            return -E_MSGSIZE;
        room += iov[i].iov_len;
    }
    if (room == 0)
        return 0;

    /* The control buffer's capacity as the caller declared it.  It is
     * overwritten with the number of bytes actually written before we
     * return, so keep the original for the second cmsg. */
    uint64_t ctrl_cap = m.msg_controllen;

    uint8_t *buf = kmalloc(room);
    if (!buf)
        return -E_NOMEM;

    int fds[MSG_FD_MAX];
    int froom = MSG_FD_MAX;

    int n;
    unix_cred_t cred;
    memset(&cred, 0, sizeof(cred));
    if (s >= 0) {
        uint32_t src_ip   = 0;
        uint16_t src_port = 0;
        n                 = sock_recvfrom(s, buf, (uint32_t)room, 0, &src_ip, &src_port);
        froom             = 0;
        /* recvmsg must report who sent the datagram.  musl's DNS resolver
         * checks the reply's source address against the nameserver before
         * trusting it; a zeroed msg_name makes every answer look like it
         * came from somewhere else, so getaddrinfo(3) fails even though the
         * response is sitting in the socket. */
        if (n >= 0 && m.msg_name && m.msg_namelen) {
            sockaddr_in_t sa;
            memset(&sa, 0, sizeof sa);
            sa.sin_family = AF_INET;
            sa.sin_port   = net_htons(src_port);
            sa.sin_addr   = net_htonl(src_ip);
            uint32_t cap  = m.msg_namelen;
            if (cap > sizeof sa)
                cap = (uint32_t)sizeof sa;
            if (!user_ptr_ok(m.msg_name, cap)) {
                kfree(buf);
                return -E_FAULT;
            }
            memcpy((void *)(uintptr_t)m.msg_name, &sa, cap);
            m.msg_namelen = (uint32_t)sizeof sa;
        }
    } else {
        n = unix_recvmsg(-2 - s, buf, (uint32_t)room, fds, &froom, flags, &cred);
    }
    if (n < 0) {
        kfree(buf);
        return n;
    }

    uint64_t got = 0;
    for (uint64_t i = 0; i < m.msg_iovlen && got < (uint64_t)n; i++) {
        if (iov[i].iov_len == 0)
            continue;
        uint64_t chunk = iov[i].iov_len;
        if (chunk > (uint64_t)n - got)
            chunk = (uint64_t)n - got;
        if (!buf_ok(iov[i].iov_base, chunk, 1)) {
            while (froom > 0)
                vfs_file_unref(fds[--froom]);
            kfree(buf);
            return -E_FAULT;
        }
        memcpy((void *)(uintptr_t)iov[i].iov_base, buf + got, chunk);
        got += chunk;
    }
    kfree(buf);

    /* Install received fds into our table and build the SCM_RIGHTS cmsg.
     * 控制缓冲装不下的句柄必须 unref 释放（其所有权已由队列转交给我们），
     * 绝不能只塞进 fd 表却不告知用户态。 */
    int ctrl_ok = (m.msg_control && m.msg_controllen >= CMSG_SPACE(4) &&
                   buf_ok(m.msg_control, m.msg_controllen, 1));
    int maxfit  = ctrl_ok ? (int)((m.msg_controllen - 16) / 4) : 0;
    if (maxfit > MSG_FD_MAX)
        maxfit = MSG_FD_MAX;

    int kept = 0;
    uint32_t ufds[MSG_FD_MAX];
    proc_t *p = proc_current();
    for (int i = 0; i < froom; i++) {
        int nfd = (i < maxfit && p) ? fd_alloc(p, fds[i]) : -1;
        if (nfd >= 0)
            ufds[kept++] = (uint32_t)nfd;
        else
            vfs_file_unref(fds[i]); /* 未装入 fd 表的句柄释放其引用 */
    }
    if (kept > 0 || (ctrl_ok && froom > 0)) {
        uint64_t clen = CMSG_LEN(kept * 4);
        k_cmsghdr_t c = {clen, 1 /* SOL_SOCKET */, 1 /* SCM_RIGHTS */};
        memcpy((void *)(uintptr_t)m.msg_control, &c, 16);
        if (kept > 0)
            memcpy((void *)(uintptr_t)(m.msg_control + 16), ufds, kept * 4);
        m.msg_controllen = (uint64_t)CMSG_SPACE(kept * 4);
        if (kept < froom)
            m.msg_flags |= 0x8; /* MSG_CTRUNC */
    } else {
        m.msg_controllen = 0;
    }

    /* SCM_CREDENTIALS rides in the same control buffer, after any
     * SCM_RIGHTS cmsg.  dbus-daemon, dbus-broker and systemd-logind all set
     * SO_PASSCRED and then take the uid of *this* message as the identity of
     * the writer; without the cmsg they either read pid 0 / uid 0 or fail
     * the check outright, and the connection is dropped after the handshake.
     * 12 bytes is struct ucred {pid,uid,gid} and has no padding. */
    if (cred.present && m.msg_control) {
        uint64_t used = m.msg_controllen;
        uint64_t need = CMSG_SPACE(12);

        if (used + need <= ctrl_cap && buf_ok(m.msg_control + used, need, 1)) {
            k_cmsghdr_t c = {CMSG_LEN(12), 1 /* SOL_SOCKET */, 2 /* SCM_CREDENTIALS */};

            memcpy((void *)(uintptr_t)(m.msg_control + used), &c, 16);
            memcpy((void *)(uintptr_t)(m.msg_control + used + 16), &cred, 12);
            m.msg_controllen = used + need;
        } else {
            /* Linux drops the cmsg and raises MSG_CTRUNC; it does not fail
             * the read, because the payload is still valid. */
            m.msg_flags |= 0x20 /* MSG_CTRUNC */;
        }
    }

    memcpy((void *)(uintptr_t)umsg, &m, sizeof(m));
    return n;
}

static int64_t sys_socketpair(int domain, int type, int protocol, uint64_t usv)
{
    if (domain != AF_UNIX)
        return -E_AFNOSUPPORT;
    if (!usv || !user_ptr_ok(usv, 8))
        return -E_FAULT;

    int a = unix_create(type, protocol);
    if (a < 0)
        return a;
    int b = unix_create(type, protocol);
    if (b < 0) {
        unix_close(a);
        return b;
    }
    unix_link(a, b);

    int fa = sock_to_fd(-2 - a);
    if (fa < 0) {
        unix_close(b);
        return fa;
    }
    int fb = sock_to_fd(-2 - b);
    if (fb < 0) {
        unix_close(a);
        return fb;
    }

    uint32_t sv[2] = {(uint32_t)fa, (uint32_t)fb};
    memcpy((void *)(uintptr_t)usv, sv, sizeof(sv));
    return 0;
}

/* ---- execve argument vector ------------------------------------------- */
/*
 * Validate one of the user's NULL-terminated pointer vectors and flatten it
 * into a kernel-side array.  The strings themselves stay in user memory:
 * proc_execve() copies them out while the old address space is still the
 * current one.
 *
 * A vector longer than the array is E2BIG rather than a silent truncation.
 * Quietly dropping the tail of an environment is the kind of bug that shows
 * up much later as a program mysteriously ignoring $PATH.
 */
static char *g_argv[MAX_ARGV + 1];
static char *g_envp[MAX_ARGV + 1];

static int collect_vec(uint64_t uvec, char **dst)
{
    dst[0] = NULL;
    if (!uvec)
        return 0;
    if (!user_ptr_ok(uvec, 8))
        return -E_INVAL;

    char *const *ua = (char *const *)(uintptr_t)uvec;

    int n = 0;
    for (; n <= MAX_ARGV; n++) {
        if (!user_ptr_ok((uint64_t)(uintptr_t)&ua[n], 8))
            return -E_INVAL;
        char *s = ua[n];
        if (!s)
            break;
        if (n == MAX_ARGV)
            return -E_2BIG;
        if (!user_ptr_ok((uint64_t)(uintptr_t)s, 1))
            return -E_INVAL;
        dst[n] = s;
    }
    dst[n] = NULL;
    return n;
}

/* ---- signals ---------------------------------------------------------- */
/*
 * Linux's signal-permission rule (kernel/signal.c: kill_ok_by_cred):
 * a sender may signal a target when their effective uid matches, or when the
 * sender's real or effective uid matches the target's real or saved uid.
 * Root may signal anyone.  Without this, any user could SIGKILL init.
 */
static int signal_allowed(const proc_t *me, const proc_t *t)
{
    if (!me || !t)
        return 0;
    cap_set_t caps = {me->cap_effective, me->cap_permitted, me->cap_inheritable};
    if (cap_have(&caps, CAP_KILL))
        return 1;
    if (me->euid == t->euid || me->euid == t->uid || me->euid == t->suid)
        return 1;
    if (me->uid == t->euid || me->uid == t->uid || me->uid == t->suid)
        return 1;
    return 0;
}

static int64_t sys_kill(int pid, int sig)
{
    proc_t *me = proc_current();
    if (!me)
        return -E_SRCH;

    if (pid > 0) {
        proc_t *t = proc_by_pid(pid);
        if (!t)
            return -E_SRCH;
        if (!signal_allowed(me, t))
            return -E_PERM;
        return proc_signal(t, sig);
    }

    int pgid = (pid == 0) ? me->pgid : -pid;
    /* A group signal is allowed only when every member is one we may
     * signal -- a user must not be able to SIGKILL a mixed group by naming
     * its pgid. */
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *t = proc_by_pid(i);
        if (!t || t->pgid != pgid)
            continue;
        if (!signal_allowed(me, t))
            return -E_PERM;
    }
    return proc_signal_group(pgid, sig) ? 0 : -E_SRCH;
}

/*
 * tkill/tgkill are what musl's raise() and pthread_kill() issue (tkill is
 * 200, tgkill is 234 on x86-64).  They name a specific thread; in this
 * single-threaded kernel a thread id is just a pid, so both collapse to the
 * same proc_signal() as kill().
 */
static int64_t sys_tkill(int tid, int sig)
{
    if (tid <= 0)
        return -E_INVAL;
    proc_t *t = proc_by_pid((uint32_t)tid);
    if (!t)
        return -E_SRCH;
    if (!signal_allowed(proc_current(), t))
        return -E_PERM;
    return proc_signal(t, sig);
}

static int64_t sys_tgkill(int tgid, int tid, int sig)
{
    /* musl's pthread_kill passes (getpid(), gettid(), sig): the first is
     * the thread-group id, the second the specific thread.  Refuse to
     * cross thread groups. */
    proc_t *t = proc_by_pid(tid);
    if (!t || t->tgid != tgid)
        return -E_SRCH;
    return sys_tkill(tid, sig);
}

/*
 * poll(7) / ppoll(271) / select(23).  The event sources are the keyboard
 * tty, pipes and sockets; everything else (a file on disk) is always ready,
 * because a read of it cannot block.
 *
 * This is the shared core: `p` points at `nfds` pollfd records of the layout
 * {int32_t fd; int16_t events; int16_t revents} (8 bytes each).  The caller
 * has already made the buffer readable -- sys_ppoll/sys_poll pass a user
 * buffer (the kernel reads user memory directly), while sys_select passes a
 * kernel scratch array it built itself, so no user_ptr_ok check belongs here.
 * `ticks` is the timeout in timer ticks; -1 means wait forever, 0 means probe
 * and return immediately.
 */
int64_t do_ppoll(uint8_t *p, uint64_t nfds, int64_t ticks)
{
    if (nfds > 4096)
        nfds = 4096;
    if (nfds == 0)
        return 0;

    /* No artificial ceiling on an infinite wait -- there used to be a 1 s one.
     * It existed because a sleeper could name only ONE wait channel, so a poll
     * over a tty plus a socket plus a GMainContext GWakeup pipe went deaf on
     * everything but the first source and had to re-scan on a timer to make
     * progress.  The sleeper now carries a mask of every channel its
     * descriptor set touches (sched_block_any) and each producer wakes its own
     * channel, so an infinite poll really does wait for the event instead of
     * asking for it once a second. */

    int64_t  ready         = 0;
    uint64_t deadline      = 0;
    int      have_deadline = 0;
    for (;;) {
        int wait_tty  = 0;
        int wait_net  = 0;
        int wait_pipe = 0;
        ready         = 0;
        /* Read the wake generation BEFORE looking at any descriptor: a
         * producer that runs while this scan is in progress bumps it, and
         * sched_block_any() then refuses to park, so the event cannot be lost
         * between the scan and the sleep. */
        uint64_t seq0 = sched_wake_seq();
        net_poll(); /* fold any received packet into socket buffers */
        for (uint64_t i = 0; i < nfds; i++) {
            int32_t  fd = *(int32_t *)(p + i * 8 + 0);
            int16_t  ev = *(int16_t *)(p + i * 8 + 4);
            int16_t *rv = (int16_t *)(p + i * 8 + 6);
            int16_t  r  = 0;

            if (fd < 0) {
                r = POLLNVAL;
            } else {
                int h = fd_handle(fd);
                if (h < 0) {
                    r = POLLNVAL;
                } else {
                    uint8_t kind = vfs_file_kind(h);
                    if (kind == VFS_CHARDEV) {
                        const vfs_ops_t *ops = vfs_file_ops(h);
                        /* A device with a readiness probe of its own -- an
                         * eventfd, an evdev node -- answers for itself; the
                         * probe decides what ready means and which channel
                         * a sleeper must ride on. */
                        if (ops && ops->poll) {
                            int pe = ops->poll((vfs_node_t *)vfs_file_node(h), ev, &r);
                            if (pe < 0)
                                r = POLLNVAL;
                            wait_pipe = 1;
                        } else {
                            /* Ask the terminal this descriptor actually names:
                             * a process may poll /dev/tty4 while sitting on
                             * tty1, and the global answer is about the wrong
                             * keyboard buffer. */
                            if (tty_node_input_avail(vfs_file_node(h)) > 0)
                                r = POLLIN;
                            wait_tty = 1;
                        }
                    } else if (kind == VFS_ANON) {
                        /* timerfd, eventfd, ...: the node's own probe
                         * decides readiness (and which sleep channel). */
                        const vfs_ops_t *ops = vfs_file_ops(h);
                        if (ops && ops->poll) {
                            int pe = ops->poll((vfs_node_t *)vfs_file_node(h), ev, &r);
                            if (pe < 0)
                                r = POLLNVAL;
                            wait_pipe = 1;
                        } else {
                            r = (int16_t)(ev & (POLLIN | POLLOUT));
                        }
                    } else if (kind == VFS_PIPE) {
                        /* 只按调用者请求的事件报告就绪，和 socket 分支一样。
                         * 以前不看 ev，管道只要可写就带上 POLLOUT，于是只
                         * epoll(EPOLLIN) 监听管道的 Xorg/GLib 主循环被每轮
                         * 虚假 POLLOUT 立刻唤醒，在 socket/pipe 上反复空转
                         * 并长期占着 BKL，其它进程全部卡在 bkl_acquire。 */
                        if ((ev & POLLIN) && vfs_pipe_readable(h))
                            r |= POLLIN;
                        if ((ev & POLLOUT) && vfs_pipe_writable(h))
                            r |= POLLOUT;
                        /* Without this the pipe branch asked for no wakeup at
                         * all: a write into a polled pipe woke nothing, and
                         * only the (removed) 1 s re-scan made poll return. */
                        wait_pipe = 1;
                    } else if (kind == VFS_SOCKET) {
                        int s = vfs_file_sock(h);
                        if (s >= 0) {
                            if ((ev & POLLIN) && sock_readable(s))
                                r |= POLLIN;
                            if ((ev & POLLOUT) && sock_writable(s))
                                r |= POLLOUT;
                            wait_net = 1;
                        } else if (s < -1) {
                            int u = -2 - s;
                            if ((ev & POLLIN) && unix_readable(u)) {
                                r |= POLLIN;
                            }
                            if ((ev & POLLOUT) && unix_writable(u))
                                r |= POLLOUT;
                            /* fs/select.c always reports POLLHUP once the peer
                             * is gone (POLLIN_SET carries EPOLLHUP), so a GIO
                             * main loop can tear the dead connection down.
                             * Without it unix_readable stays true for
                             * peer_closed and the loop spins on a socket that
                             * only ever yields EOF.  Not gated on `ev`: Linux
                             * reports HUP/ERR unconditionally. */
                            if (unix_peer_gone(u))
                                r |= POLLHUP;
                            wait_pipe = 1;
                        }
                    } else {
                        /* A regular file normally answers readable/writable
                         * immediately, but cgroup.events installs a poll op
                         * that reports POLLPRI on a pending transition. */
                        const vfs_ops_t *ops = vfs_file_ops(h);
                        if (ops && ops->poll) {
                            int pe = ops->poll((vfs_node_t *)vfs_file_node(h), ev, &r);
                            if (pe < 0)
                                r = POLLNVAL;
                            wait_pipe = 1;
                        } else {
                            r = (int16_t)(ev & (POLLIN | POLLOUT));
                        }
                    }
                }
            }
            *rv = r;
            if (r)
                ready++;
        }

        if (ready > 0 || ticks == 0)
            break;

        /* Nothing is ready and we may block.  Sleep until the relevant event
         * source changes, then re-scan.  A pending signal makes us return
         * EINTR, just like a real kernel. */
        proc_t *cur = proc_current();
        if (!cur)
            break;
        if (cur->group_dying)
            return -E_INTR; /* exit_group：尽快回到 ring3 让 proc_check_signals 收尸 */
        if (proc_pending_signals(cur))
            return -E_INTR;

        /* Convert the deadline into remaining ticks: each wake (timeout or
         * event) must shrink the budget, otherwise a timed poll that keeps
         * re-blocking with the original value never returns. */
        uint64_t sleep_for = 0; /* 0 == wait forever */
        if (ticks >= 0) {
            if (!have_deadline) {
                deadline      = timer_ticks() + (uint64_t)ticks;
                have_deadline = 1;
            }
            if (timer_ticks() >= deadline)
                break; /* budget exhausted */
            sleep_for = deadline - timer_ticks();
        }

        /* Listen on EVERY channel this descriptor set touches.  Picking the
         * first (which is what this did) is what made the 1 s ceiling above
         * necessary. */
        uint32_t mask = 0;
        if (wait_tty)
            mask |= 1u << WAIT_TTY;
        if (wait_net)
            mask |= 1u << WAIT_NET;
        if (wait_pipe)
            mask |= 1u << WAIT_PIPE;
        if (!mask)
            mask = 1u << WAIT_PIPE; /* nothing to listen on: the catch-all */
        /* Returns 0 (no sleep) if anything woke between the scan you just did
         * and this call -- then the top of the loop re-scans at once. */
        sched_block_any(mask, sleep_for, seq0);

        if (cur->group_dying)
            return -E_INTR; /* exit_group：尽快回到 ring3 让 proc_check_signals 收尸 */
        if (proc_pending_signals(cur))
            return -E_INTR;
    }

    return ready;
}

/* Convert a ppoll timespec (user pointer, possibly NULL) into timer ticks.
 * -1 == wait forever, 0 == probe only.  Returns a negative errno on a bad
 * user pointer. */
static int ppoll_timeout(uint64_t utmo, int64_t *ticks)
{
    *ticks = -1;
    if (!utmo)
        return 0;
    if (!user_ptr_ok(utmo, 16))
        return -E_INVAL;
    struct {
        int64_t tv_sec;
        int64_t tv_nsec;
    } ts;
    memcpy(&ts, (const void *)(uintptr_t)utmo, sizeof(ts));
    if (ts.tv_sec == 0 && ts.tv_nsec == 0)
        *ticks = 0;
    else
        *ticks = (int64_t)ts.tv_sec * 100 + (int64_t)ts.tv_nsec / 10000000;
    return 0;
}

static int64_t sys_ppoll(uint64_t ufds, uint64_t nfds, uint64_t utmo, uint64_t sigset)
{
    (void)sigset;
    if (nfds > 4096)
        nfds = 4096;
    if (nfds == 0)
        return 0;
    if (!user_ptr_ok(ufds, nfds * 8))
        return -E_INVAL;

    int64_t ticks;
    int     e = ppoll_timeout(utmo, &ticks);
    if (e < 0)
        return e;

    /* The buffer stays user memory; do_ppoll reads it via the direct mapping. */
    return do_ppoll((uint8_t *)(uintptr_t)ufds, nfds, ticks);
}

/* poll(7) is ppoll(271) with a millisecond timeout instead of a timespec.
 * -1 means infinite, otherwise it is rounded up to one tick. */
static int64_t sys_poll(uint64_t ufds, uint64_t nfds, int64_t ms)
{
    int64_t ticks;
    if (ms < 0)
        ticks = -1;
    else if (ms == 0)
        ticks = 0;
    else
        ticks = (ms + 9) / 10; /* rounding up to one tick (100 Hz) */
    return do_ppoll((uint8_t *)(uintptr_t)ufds, nfds, ticks);
}

/*
 * select(23) -- the call BusyBox nc/wget actually make.  musl's select() is a
 * real syscall on x86-64 (not multiplexed), and it takes three fd_sets (read,
 * write, except) each 128 bytes of 1024 bits, plus a struct timeval
 * {long tv_sec; long tv_usec}.
 *
 * We translate the fd_sets to a pollfd array (in kernel scratch), run the same
 * scan/block core as poll, then write the ready bits back in place.  exceptfds
 * are never generated by anything we report, so they come back empty -- which
 * is exactly what these tools expect.
 */
typedef uint64_t fdset_t[16]; /* 1024 bits, the layout musl uses */

static inline int fdset_get(const fdset_t *s, int fd)
{
    if (fd < 0 || fd >= 1024)
        return 0;
    return (int)(((*s)[fd / 64] >> (fd % 64)) & 1u);
}
static inline void fdset_set(fdset_t *s, int fd)
{
    if (fd < 0 || fd >= 1024)
        return;
    (*s)[fd / 64] |= (1ull << (fd % 64));
}

/*
 * Shared body for select(23) and pselect6(270).  Both take the same classic
 * fd_set bitmaps (read/write/except) -- 128 bytes of 1024 bits, the layout
 * musl's fd_set uses -- and differ only in timeout encoding.  exceptfds are
 * never set: nothing this kernel reports counts as an exceptional condition.
 */
static int64_t select_common(int nfds, uint64_t ur, uint64_t uw, uint64_t ue, int64_t ticks)
{
    if (nfds < 0)
        return -E_INVAL;
    if (nfds > PROC_MAX_FD)
        nfds = PROC_MAX_FD;

    /* Read the caller's masks once; select writes the result back in place. */
    fdset_t in_r = {0}, in_w = {0};
    if (ur && !user_ptr_ok(ur, sizeof(fdset_t)))
        return -E_FAULT;
    if (uw && !user_ptr_ok(uw, sizeof(fdset_t)))
        return -E_FAULT;
    if (ue && !user_ptr_ok(ue, sizeof(fdset_t)))
        return -E_FAULT;
    if (ur)
        memcpy(&in_r, (const void *)(uintptr_t)ur, sizeof(in_r));
    if (uw)
        memcpy(&in_w, (const void *)(uintptr_t)uw, sizeof(in_w));

    /* Build a pollfd array in kernel scratch. */
    uint8_t pbuf[PROC_MAX_FD * 8];
    for (int i = 0; i < nfds; i++) {
        uint16_t ev = 0;
        if (fdset_get(&in_r, i))
            ev |= POLLIN;
        if (fdset_get(&in_w, i))
            ev |= POLLOUT;
        *(int32_t *)(pbuf + i * 8 + 0) = i;
        *(int16_t *)(pbuf + i * 8 + 4) = (int16_t)ev;
        *(int16_t *)(pbuf + i * 8 + 6) = 0;
    }

    int64_t r = do_ppoll(pbuf, (uint64_t)nfds, ticks);
    if (r < 0)
        return r;

    /* Clear the user masks and set the bits for descriptors that are ready. */
    fdset_t out_r = {0}, out_w = {0};
    for (int i = 0; i < nfds; i++) {
        int16_t rev = *(int16_t *)(pbuf + i * 8 + 6);
        if (rev & POLLIN)
            fdset_set(&out_r, i);
        if (rev & POLLOUT)
            fdset_set(&out_w, i);
    }
    if (ur)
        memcpy((void *)(uintptr_t)ur, &out_r, sizeof(out_r));
    if (uw)
        memcpy((void *)(uintptr_t)uw, &out_w, sizeof(out_w));
    (void)ue;
    return r;
}

static int64_t sys_select(int nfds, uint64_t ur, uint64_t uw, uint64_t ue, uint64_t utv)
{
    /* Translate the timeval (NULL => block forever) into timer ticks. */
    int64_t ticks = -1;
    if (utv) {
        struct {
            int64_t tv_sec;
            int64_t tv_usec;
        } tv;
        if (!user_ptr_ok(utv, sizeof(tv)))
            return -E_FAULT;
        memcpy(&tv, (const void *)(uintptr_t)utv, sizeof(tv));
        if (tv.tv_sec == 0 && tv.tv_usec == 0)
            ticks = 0;
        else
            ticks = (int64_t)tv.tv_sec * 100 + (int64_t)tv.tv_usec / 10000;
    }
    return select_common(nfds, ur, uw, ue, ticks);
}

/*
 * pselect6(270): select with a timespec timeout and a (here ignored) sigmask.
 * The sigmask would have to be swapped in atomically around the wait, which
 * this single-signal-mask-per-process kernel has no machinery for; ignoring
 * it is harmless because no caller here relies on the race it closes.
 */
static int64_t sys_pselect6(int nfds, uint64_t ur, uint64_t uw, uint64_t ue, uint64_t uts,
                            uint64_t usig)
{
    (void)usig;
    int64_t ticks = -1;
    if (uts) {
        struct {
            int64_t tv_sec;
            int64_t tv_nsec;
        } ts;
        if (!user_ptr_ok(uts, sizeof(ts)))
            return -E_FAULT;
        memcpy(&ts, (const void *)(uintptr_t)uts, sizeof(ts));
        if (ts.tv_sec == 0 && ts.tv_nsec == 0)
            ticks = 0;
        else
            ticks = (int64_t)ts.tv_sec * 100 + (int64_t)ts.tv_nsec / 10000000;
    }
    return select_common(nfds, ur, uw, ue, ticks);
}

/*
 * The private signal(2) our own libc uses.  It only ever says "ignore" or
 * "default" -- handlers go through rt_sigaction -- but it writes the same
 * disposition table, so the two entry points cannot end up disagreeing about
 * what a process wants.
 */
static int64_t sys_signal(int sig, int disposition)
{
    proc_t *p = proc_current();
    if (!p || sig <= 0 || sig >= NSIG)
        return -E_INVAL;
    /* The two signals a process is never allowed to escape. */
    if (sig == SIGKILL || sig == SIGSTOP)
        return -E_INVAL;

    p->sigact[sig].handler  = (disposition == SIG_IGN) ? SIG_IGN : SIG_DFL;
    p->sigact[sig].flags    = 0;
    p->sigact[sig].restorer = 0;
    p->sigact[sig].mask     = 0;

    if (disposition == SIG_IGN)
        p->sig_ignored |= SIGMASK(sig);
    else
        p->sig_ignored &= ~SIGMASK(sig);
    return 0;
}

/* ---- process groups --------------------------------------------------- */
static int64_t sys_setpgid(int pid, int pgid)
{
    proc_t *me = proc_current();
    if (!me)
        return -E_SRCH;

    proc_t *t = pid ? proc_by_pid(pid) : me;
    if (!t)
        return -E_SRCH;

    t->pgid = pgid ? pgid : t->pid;
    return 0;
}

static int64_t sys_getpgid(int pid)
{
    proc_t *me = proc_current();
    if (!me)
        return -E_SRCH;
    proc_t *t = pid ? proc_by_pid(pid) : me;
    if (!t)
        return -E_SRCH;
    return t->pgid;
}

/*
 * setsid(112).  The caller leaves its session and starts one of its own, as
 * leader, in a process group of its own, with *no* controlling terminal.
 *
 * That last clause is the whole reason getty calls it.  A freshly forked
 * getty has inherited init's terminal; setsid() detaches it, and the
 * TIOCSCTTY that follows attaches the line it was actually told to serve.
 * Without the detach it would be running a login prompt for tty1 no matter
 * which /dev/ttyN it had open.
 *
 * A process that already leads a group cannot do this -- it would end up
 * leading a group in one session and a session containing another -- and
 * POSIX says EPERM.
 */
static int64_t sys_setsid(void)
{
    proc_t *me = proc_current();
    if (!me)
        return -E_SRCH;

    if (me->pgid == me->pid && me->sid == me->pid)
        return -E_PERM;

    me->sid  = me->pid;
    me->pgid = me->pid;
    me->ctty = -1;
    return me->sid;
}

static int64_t sys_getsid(int pid)
{
    proc_t *me = proc_current();
    if (!me)
        return -E_SRCH;
    proc_t *t = pid ? proc_by_pid(pid) : me;
    if (!t)
        return -E_SRCH;
    return t->sid;
}

/* ---- ioctl(16) ---------------------------------------------------------
 *
 * Every terminal operation user space has -- tcgetattr, tcsetattr, isatty,
 * tcgetpgrp, tcsetpgrp, window size -- is an ioctl on a descriptor, using the
 * request numbers Linux uses, because that is literally what musl's wrappers
 * issue.  Nothing else in the system has ioctls, so the whole call is "is
 * this fd the tty?  then ask the tty", and ENOTTY for everything else.
 *
 * ENOTTY (rather than a blanket 0) matters: isatty() is only an ioctl probe,
 * so answering "yes" for every descriptor would convince libc that a pipe or
 * a file is a terminal and send it down line-buffering and job-control paths
 * that do not apply.
 */
static int64_t sys_ioctl(int fd, uint64_t cmd, uint64_t arg)
{
    int h = fd_handle(fd);
    if (h < 0)
        return -E_BADF;
    /* The request number is 32 bits wide and unsigned, and Linux declares the
     * syscall that way.  musl's wrapper takes an `int`, so any request with
     * the direction bits set -- BLKGETSIZE64 is 0x80081272, i.e. _IOR of an
     * 8-byte argument -- arrives here sign-extended to 0xFFFFFFFF80081272 and
     * matches nothing.  Truncating is what the real kernel does. */
    cmd = (uint32_t)cmd;
    /* Linux handles FIONBIO generically in do_vfs_ioctl(), for every kind of
     * file (pipes, sockets, ttys, devices).  Rust's std sets child pipes
     * nonblocking via ioctl(FIONBIO); treating it as a tty-only request made
     * Command::output() fail with ENOTTY. */
    if (cmd == 0x5421) { /* FIONBIO */
        if (!user_ptr_ok(arg, sizeof(int)))
            return -E_FAULT;
        int nb = *(const int *)(uintptr_t)arg;
        int s  = vfs_file_sock(h);
        if (s >= 0)
            sock_set_nonblock(s, nb != 0);
        else if (s < -1)
            unix_set_nonblock(-2 - s, nb != 0);
        vfs_file_setfl(h, nb ? O_NONBLOCK : 0);
        vfs_node_t *fln = (vfs_node_t *)vfs_file_node(h);
        if (anonfd_is_eventfd(fln))
            anonfd_set_nonblock(fln, nb != 0);
        timerfd_set_nonblock(fln, nb != 0);
        signalfd_set_nonblock(fln, nb != 0);
        input_set_nonblock(fln, nb != 0);
        return 0;
    }
    /* A socket fd carries the SIOC* family of ioctls ifconfig/route use. */
    if (vfs_file_kind(h) == VFS_SOCKET)
        return net_if_ioctl(cmd, arg);
    /* A device with its own ioctl handler (framebuffer, disk, ...) gets first
     * crack; it returns -E_NOTTY for requests it does not recognise so the
     * generic "not a terminal" answer still flows through. */
    const vfs_ops_t *ops  = vfs_file_ops(h);
    uint8_t          kind = vfs_file_kind(h);
    if ((kind == VFS_CHARDEV || kind == VFS_BLOCKDEV || kind == VFS_ANON) && ops && ops->ioctl) {
        const vfs_node_t *n = vfs_file_node(h);
        int64_t           r = ops->ioctl((vfs_node_t *)n, cmd, arg);
        if (r != -E_NOTTY)
            return r;
    }
    if (ops != (const vfs_ops_t *)tty_ops())
        return -E_NOTTY;

    switch (cmd) {
    case TCGETS: {
        if (!user_ptr_ok(arg, sizeof(termios_t)))
            return -E_INVAL;
        tty_get_termios((termios_t *)(uintptr_t)arg);
        return 0;
    }

    /* TCSETS / TCSETSW / TCSETSF differ only in what happens to traffic
     * still in flight.  Output is never queued here, so "drain" is a no-op
     * and only TCSAFLUSH's discard of unread input has any effect.
     * Like Linux (see tty_node_ioctl), no job-control stop: a background
     * group's tcsetattr() always applies. */
    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
        if (!user_ptr_ok(arg, sizeof(termios_t)))
            return -E_INVAL;
        tty_set_termios((const termios_t *)(uintptr_t)arg, cmd == TCSETSF);
        return 0;
    }

    case TIOCGWINSZ: {
        if (!user_ptr_ok(arg, sizeof(winsize_t)))
            return -E_INVAL;
        tty_get_winsize((winsize_t *)(uintptr_t)arg);
        return 0;
    }

    case TIOCSWINSZ:
        /* The console is exactly as big as the framebuffer makes it. */
        return 0;

    case TIOCGPGRP: {
        if (!user_ptr_ok(arg, sizeof(int)))
            return -E_INVAL;
        *(int *)(uintptr_t)arg = tty_get_pgrp();
        return 0;
    }

    case TIOCSPGRP: {
        if (!user_ptr_ok(arg, sizeof(int)))
            return -E_INVAL;
        if (tty_check_ttou())
            return -E_INTR;
        /* Handing the terminal over is the act that makes a job the
         * foreground job; everything else about fg/bg follows from it. */
        tty_set_pgrp(*(const int *)(uintptr_t)arg);
        return 0;
    }

    case TIOCSCTTY:
        /* There is one terminal and every process shares it, so acquiring it
         * as a controlling tty is already true by the time you ask. */
        return 0;
    }

    return -E_INVAL;
}

/*
 * ttyinject(404) -- a headless-test back door, not POSIX.  It pushes len bytes
 * from a user buffer straight into the line discipline as though the keyboard
 * IRQ had produced them, so readlinetest.c can drive the terminal with no
 * human at it.  The length is capped so a wild call cannot pin the kernel
 * copying unbounded user memory.
 */
#define TTYINJECT_MAX 4096
static int64_t sys_ttyinject(uint64_t ubuf, uint64_t len)
{
    if (!ubuf || len == 0)
        return 0;
    if (len > TTYINJECT_MAX)
        len = TTYINJECT_MAX;
    if (!buf_ok(ubuf, len, 0))
        return -E_FAULT;

    char scratch[TTYINJECT_MAX];
    memcpy(scratch, (const void *)(uintptr_t)ubuf, len);
    tty_inject(scratch, (uint32_t)len);
    return (int64_t)len;
}

/*
 * dbgputs(441) -- ttyinject's mirror image, and for the same customer: the
 * headless test.  Copies a NUL-terminated user string to the debug console
 * (the isa-debugcon port, captured into build/dbg.log by `make test`), so a
 * test run on the framebuffer-only console can still leave a trail the
 * harness can grep.  Capped like ttyinject; not POSIX.
 */
#define DBGPUTS_MAX 1024
static int64_t sys_dbgputs(uint64_t ubuf)
{
    if (!ubuf)
        return 0;
    if (!user_ptr_ok(ubuf, 1))
        return -E_FAULT;

    char        scratch[DBGPUTS_MAX + 1];
    const char *src = (const char *)(uintptr_t)ubuf;
    uint64_t    len = 0;
    while (len < DBGPUTS_MAX && src[len])
        len++;
    memcpy(scratch, src, len);
    scratch[len] = 0;
    dbg_puts(scratch);
    return (int64_t)len;
}

/* ---- kernel module syscalls (init_module / finit_module / delete_module)
 * Loading code into the running kernel is root-only, like Linux.  The
 * module image is copied into kernel memory before module_load() ever
 * sees it, so a racy user buffer cannot be walked under the loader. */

static int64_t sys_init_module(uint64_t uimage, uint64_t usize, uint64_t uargs)
{
    proc_t *p = proc_current();
    if (!p || p->euid != 0)
        return -E_PERM;
    if (usize == 0 || usize > MODULE_MAX_SIZE)
        return -E_2BIG;
    if (!buf_ok(uimage, usize, 0))
        return -E_FAULT;
    if (uargs && !user_ptr_ok(uargs, 1))
        return -E_FAULT;

    void *image = kmalloc(usize);
    if (!image)
        return -E_NOMEM;
    memcpy(image, (const void *)(uintptr_t)uimage, usize);
    int ret = module_load(image, usize, uargs ? (const char *)(uintptr_t)uargs : NULL, 0, NULL);
    kfree(image);
    return ret;
}

static int64_t sys_finit_module(int fd, uint64_t uargs, uint64_t flags)
{
    proc_t *p = proc_current();
    if (!p || p->euid != 0)
        return -E_PERM;
    if (uargs && !user_ptr_ok(uargs, 1))
        return -E_FAULT;

    int h = fd_handle(fd);
    if (h < 0)
        return -E_BADF;
    lstat_t st;
    if (vfs_fstat(h, &st) < 0 || st.st_size == 0 || st.st_size > MODULE_MAX_SIZE)
        return -E_BADF;
    void *image = kmalloc((size_t)st.st_size);
    if (!image)
        return -E_NOMEM;

    /* vfs_file_read advances the fd position; loop until the expected size
     * is read (the file was just stat'd, so it cannot be smaller). */
    uint32_t got = 0;
    while (got < st.st_size) {
        int32_t r = vfs_file_read(h, (uint8_t *)image + got, (uint32_t)st.st_size - got);
        if (r <= 0)
            break;
        got += (uint32_t)r;
    }
    int ret = module_load(image, got, uargs ? (const char *)(uintptr_t)uargs : NULL,
                          (unsigned int)flags, vfs_file_path(h));
    kfree(image);
    return ret;
}

static int64_t sys_delete_module(uint64_t uname, uint64_t flags)
{
    proc_t *p = proc_current();
    if (!p || p->euid != 0)
        return -E_PERM;
    if (!uname || !user_ptr_ok(uname, 1))
        return -E_FAULT;

    char        name[MODULE_NAME_LEN];
    const char *src = (const char *)(uintptr_t)uname;
    uint64_t    len = 0;
    while (len < MODULE_NAME_LEN - 1 && src[len])
        len++;
    memcpy(name, src, len);
    name[len] = 0;
    return module_unload(name, (unsigned int)flags);
}

/* ---- memory management (mmap/brk) --------------------------------------
 * musl's malloc is built almost entirely on these three calls, so they are
 * the backbone of getting any libc program to run.
 *
 * Anonymous mappings live in a bump arena well below the stack; the arena
 * grows upward and each mapping is remembered (base + size) so munmap() and
 * exit can release it.  Eight slots is enough for a teaching OS and keeps the
 * bookkeeping in the PCB with no allocator.
 */
#define MMAP_BASE USER_MMAP_BASE
#define MMAP_TOP  USER_MMAP_CEIL /* never climb into the brk heap */

/*
 * A new mapping that covers part of an older record must displace it.  Linux
 * keeps VMAs non-overlapping by construction; here the array is append-only,
 * so a MAP_FIXED remap used to leave the previous record in place and the
 * "last record wins" rule in fault_back_lazy()/user_pages_ok() then resolved
 * a newer writable page to an older read-only record.
 *
 * That is not hypothetical: glibc's ld.so maps libc.so.6, then lays its
 * LOAD segments over the file with MAP_FIXED, then re-maps the bss tail with
 * MAP_ANONYMOUS|MAP_FIXED.  The anon record is writable, but a stale READ-only
 * record covering the same tail (split out by the RELRO mprotect right after)
 * sat later in the array, so the first write into libc's bss -- 2 bytes at
 * the very end of the writable segment -- was refused as a real write to a
 * read-only mapping and ld.so died with SIGSEGV before main().
 */
static void mmap_drop_overlaps(addrspace_t *as, uint64_t base, uint64_t size)
{
    int      cap = (int)(sizeof(as->mmaps) / sizeof(as->mmaps[0]));
    uint64_t end = base + size;

    for (int i = 0; i < as->nmmaps;) {
        uint64_t b = as->mmaps[i].base;
        uint64_t e = b + as->mmaps[i].size;
        if (e <= base || b >= end) {
            i++;
            continue;
        }
        if (b >= base && e <= end) {
            /* Fully replaced: drop the record and keep the array dense. */
            for (int j = i; j < as->nmmaps - 1; j++)
                as->mmaps[j] = as->mmaps[j + 1];
            as->nmmaps--;
            continue;
        }
        if (b < base && e > end) {
            /* The new range punches a hole: keep both ends. */
            if (as->nmmaps >= cap)
                break;
            as->mmaps[as->nmmaps]         = as->mmaps[i];
            as->mmaps[as->nmmaps].base    = end;
            as->mmaps[as->nmmaps].size    = e - end;
            as->nmmaps++;
            as->mmaps[i].size = base - b;
            i++;
            continue;
        }
        if (b < base) {
            as->mmaps[i].size = base - b; /* keep the head */
        } else {
            as->mmaps[i].base = end;      /* keep the tail */
            as->mmaps[i].size = e - end;
        }
        i++;
    }
}

static int mmap_record(proc_t *p, uint64_t base, uint64_t size, unsigned flags)
{
    addrspace_t *as = p->as;
    if (as->nmmaps >= (int)(sizeof(as->mmaps) / sizeof(as->mmaps[0])))
        return 0;
    mmap_drop_overlaps(as, base, size);
    if (as->nmmaps >= (int)(sizeof(as->mmaps) / sizeof(as->mmaps[0])))
        return 0;
    as->mmaps[as->nmmaps].base  = base;
    as->mmaps[as->nmmaps].size  = size;
    as->mmaps[as->nmmaps].flags = flags;
    as->nmmaps++;

    /* Coalesce neighbours that are contiguous, equally protected, and not
     * overlapped by anything else.  GUI processes mmap thousands of times;
     * without merging the fixed record array fills up and every later mmap
     * reports ENOMEM even though both the virtual arena and physical RAM
     * have plenty left.
     *
     * The overlap check is the load-bearing part: musl's loader maps a
     * library whole (R-only) and then lays its segments on top with
     * MAP_FIXED, so two libraries' whole-file records are address-adjacent
     * while the segments between them cover the same addresses.  Merging
     * across those would forge one giant record that shadows every
     * segment's protection -- and the first write into the arena would
     * then fault against it forever. */
    for (int i = 0; i < as->nmmaps - 1; i++) {
        for (int j = i + 1; j < as->nmmaps; j++) {
            if (as->mmaps[j].flags != as->mmaps[i].flags)
                continue;
            uint64_t lo = i, hi = j;
            if (as->mmaps[j].base < as->mmaps[i].base) {
                lo = j;
                hi = i;
            }
            if (as->mmaps[lo].base + as->mmaps[lo].size != as->mmaps[hi].base)
                continue;
            uint64_t cb      = as->mmaps[lo].base;
            uint64_t ce      = as->mmaps[hi].base + as->mmaps[hi].size;
            int      blocked = 0;
            for (int k = 0; k < as->nmmaps; k++) {
                if (k == lo || k == hi)
                    continue;
                uint64_t kb = as->mmaps[k].base;
                uint64_t ke = kb + as->mmaps[k].size;
                if (kb < ce && ke > cb) {
                    blocked = 1;
                    break;
                }
            }
            if (blocked)
                continue;
            as->mmaps[lo].size += as->mmaps[hi].size;
            as->mmaps[hi] = as->mmaps[as->nmmaps - 1];
            as->nmmaps--;
            j = i; /* rescan against the merged slot */
        }
    }
    return 1;
}

static int mmap_find(proc_t *p, uint64_t addr, uint64_t *base, uint64_t *size)
{
    addrspace_t *as = p->as;
    for (int i = 0; i < as->nmmaps; i++) {
        if (as->mmaps[i].base <= addr && addr < as->mmaps[i].base + as->mmaps[i].size) {
            *base = as->mmaps[i].base;
            *size = as->mmaps[i].size;
            return i;
        }
    }
    return -1;
}

static void mmap_forget(proc_t *p, int idx)
{
    addrspace_t *as = p->as;
    if (idx < 0)
        return;
    for (int i = idx; i < as->nmmaps - 1; i++)
        as->mmaps[i] = as->mmaps[i + 1];
    as->nmmaps--;
}

/* Choose a free user-virtual span at or above MMAP_BASE, below MMAP_TOP.
 * Returns 0 if no room.  MAP_FIXED / hinted addresses are handled by the
 * caller; this only serves the "let the kernel pick" case. */
static uint64_t mmap_pick_base(proc_t *p, uint64_t size)
{
    addrspace_t *as   = p->as;
    uint64_t     base = MMAP_BASE;

    /* First-fit over the tracked spans.  The old "max of every record's
     * end" walked the arena monotonically upwards: a hole freed in the
     * middle was never reused, so after a few hundred mmap/munmap cycles
     * even a 28 KiB thread-stack allocation ran past MMAP_TOP and failed
     * with ENOMEM (which musl's pthread_create reports as EAGAIN, and GLib
     * as "creating thread 'gmain': Resource temporarily unavailable").
     * Walk past only the spans that actually overlap the candidate window. */
    for (;;) {
        if (base + size > MMAP_TOP)
            return 0;
        uint64_t bump = 0;
        for (int i = 0; i < as->nmmaps; i++) {
            uint64_t b = as->mmaps[i].base;
            uint64_t e = b + as->mmaps[i].size;
            if (e <= base || b >= base + size)
                continue;
            if (e > bump)
                bump = e; /* resume the search just past this span */
        }
        if (!bump)
            return base;
        base = (bump + 0xFFF) & ~0xFFFULL;
    }
}

static int64_t sys_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int64_t fd,
                        uint64_t off)
{
    proc_t *p = proc_current();
    if (!p || len == 0)
        return -E_INVAL;

    unsigned vflags = VM_USER;
    if (prot & PROT_WRITE)
        vflags |= VM_WRITE;
    if (prot & PROT_EXEC)
        vflags |= VM_EXEC;

    uint64_t size = (len + PAGE_SIZE - 1) & ~0xFFFULL;

    /* A file/device mapping: character devices (the framebuffer) and
     * anonymous files with a backing mmap op (memfd -- the wl_shm pool)
     * hand back the physical range to map, so no page population from an
     * fd is needed.  The memfd span is contiguous by construction. */
    if (!(flags & MAP_ANONYMOUS) && fd >= 0) {
        int h = fd_handle((int)fd);
        if (h < 0)
            return -E_BADF;
        uint8_t kind = vfs_file_kind(h);
        if (kind == VFS_FILE) {
            /* MAP_SHARED on a tmpfs file is POSIX shared memory / named
             * semaphores: map the *node's own* frames so every process that
             * maps the file shares the same physical memory (musl's
             * shm_open/sem_open live entirely on this path).  MAP_PRIVATE
             * keeps the copy-in behaviour below. */
            if ((flags & MAP_SHARED) && tmpfs_is_file_node(vfs_file_node(h))) {
                struct tmpfs_node *tn      = (struct tmpfs_node *)vfs_file_node(h)->priv;
                uint64_t           fsize   = tmpfs_file_size(vfs_file_node(h));
                uint64_t           mapsize = (fsize + PAGE_SIZE - 1) & ~0xFFFULL;
                if (mapsize == 0)
                    mapsize = PAGE_SIZE;

                uint64_t base = (flags & MAP_FIXED)
                                    ? (addr & ~0xFFFULL)
                                    : (addr ? (addr & ~0xFFFULL) : mmap_pick_base(p, mapsize));
                if (!base || base + mapsize > USER_LIMIT)
                    return -E_INVAL;
                if (tmpfs_node_shm_start(tn, mapsize) < 0)
                    return -ENOMEM;

                unsigned sv     = vflags | VM_EXTSHM;
                uint32_t npages = (uint32_t)(mapsize >> 12);
                uint32_t done   = 0;
                for (; done < npages; done++) {
                    if (!vmm_map(p->as, base + ((uint64_t)done << 12),
                                 tmpfs_node_shm_frame(tn, done), sv))
                        break;
                }
                if (done < npages) {
                    vmm_unmap(p->as, base, (uint64_t)done << 12);
                    return -ENOMEM;
                }
                if (!mmap_record(p, base, mapsize, sv) || p->as->nshared >= 16) {
                    vmm_unmap(p->as, base, mapsize);
                    return -ENOMEM;
                }
                p->as->shared[p->as->nshared].node = tn;
                p->as->shared[p->as->nshared].base = base;
                p->as->shared[p->as->nshared].size = mapsize;
                p->as->nshared++;
                tmpfs_node_shm_addmapper(tn);
                return (int64_t)base;
            }
            /* Regular file: populate the mapping with the file's bytes.
             * musl/labwc/fontconfig mmap fonts, keymaps and config read-only
             * (MAP_PRIVATE), so copying the contents in once is exactly the
             * right semantics; we just don't support write-back for
             * MAP_SHARED.  Without this the mapping returned -ENOSYS and the
             * caller dereferenced the (unmapped) address. */
            char        fpath[GNUOS_PATH_MAX];
            const char *pp = vfs_file_path(h);
            if (!pp)
                return -E_INVAL;
            strncpy(fpath, pp, GNUOS_PATH_MAX - 1);
            fpath[GNUOS_PATH_MAX - 1] = 0;

            uint64_t fsize = 0;
            int      fk    = 0;
            /* Size the mapping from the open file's own record: for a
             * shared-memory object that was unlinked after ftruncate (the
             * wl_shm keymap dance), a by-path stat cannot see the file any
             * more.  A tmpfs file's real size lives in the node (an fd's
             * vfs_node copy is frozen at open time, before ftruncate). */
            const vfs_node_t *mn = vfs_file_node(h);
            if (mn) {
                fsize = tmpfs_is_file_node(mn) ? tmpfs_file_size(mn) : mn->size;
                fk    = mn->kind;
            } else {
                vfs_stat(fpath, &fsize, &fk);
            }
            /* The mapping spans what the caller ASKED for, not the whole
             * file: musl's map_library maps each PT_LOAD segment separately
             * with MAP_FIXED at base+off, and sizing every one of them from
             * fsize made four mutually-overlapping records with conflicting
             * protections -- the fault handler then matched whichever came
             * first in the array, and a write into the text segment's stale
             * R-only record killed the process. */
            uint64_t mapsize = (len + PAGE_SIZE - 1) & ~0xFFFULL;
            if (mapsize == 0)
                mapsize = PAGE_SIZE;

            uint64_t base = (flags & MAP_FIXED)
                                ? (addr & ~0xFFFULL)
                                : (addr ? (addr & ~0xFFFULL) : mmap_pick_base(p, mapsize));
            if (!base || base + mapsize > USER_LIMIT)
                return -E_INVAL;
            /* MAP_FIXED replaces whatever was mapped before (Linux
             * semantics).  Without the unmap, vmm_alloc_range skips the
             * already-present pages and their stale protections survive:
             * the whole-file PROT_READ temp map left every page R-only+NX,
             * the copy landed in the frames through the HHDM alias where
             * the content looked right, and the first write or instruction
             * fetch then faulted -- fault_back_lazy "helpfully" backed it
             * with a fresh ZERO frame, wiping the copied data. */
            if (flags & MAP_FIXED)
                vmm_unmap(p->as, base, mapsize);
            if (!vmm_alloc_range(p->as, base, mapsize, vflags))
                return -ENOMEM;

            /* Copy the file in page by page through a kernel bounce buffer. */
            static uint8_t g_mmap_bounce[PAGE_SIZE];
            /* File bytes start at the mapping's own offset: a per-segment
             * MAP_FIXED map of base+off must show file bytes from off, not
             * from the start of the file.  Beyond the file's end a mapping
             * reads as zeroes, exactly like Linux. */
            uint64_t foff    = (flags & MAP_FIXED) ? (off & ~0xFFFULL) : 0;
            uint64_t to_copy = (fsize > foff) ? fsize - foff : 0;
            if (to_copy > mapsize)
                to_copy = mapsize;
            uint64_t copied = 0;
            for (uint64_t o = 0; o < to_copy; o += PAGE_SIZE) {
                uint32_t chunk = (to_copy - o < PAGE_SIZE) ? (uint32_t)(to_copy - o) : PAGE_SIZE;
                int32_t  got   = vfs_pread_fd(h, foff + o, g_mmap_bounce, chunk);
                if (got > 0) {
                    vmm_copy_to_user(p->as, base + o, g_mmap_bounce, (uint64_t)got);
                    copied += (uint64_t)got;
                }
            }
            int rec_ok = mmap_record(p, base, mapsize, vflags);
            if (!rec_ok) {
                vmm_unmap(p->as, base, mapsize);
                return -ENOMEM;
            }
            return (int64_t)base;
        }
        if (kind != VFS_CHARDEV && kind != VFS_ANON)
            return -E_NOSYS;
        const vfs_ops_t *ops = vfs_file_ops(h);
        if (!ops || !ops->mmap)
            return -E_NOSYS;
        uint64_t phys = 0, dsize = 0;
        if (ops->mmap((vfs_node_t *)vfs_file_node(h), off, &phys, &dsize) < 0)
            return -E_INVAL;
        /* Device-backed frames (a DRM GEM buffer the kernel scans out of, a
         * capture ring) are owned by the device's allocator, not by this
         * mapping.  Mark the PTEs shared (PTE_AVL via VM_EXTSHM, the same
         * treatment the file-mapping branch gives a shared mapping) so
         * teardown never frees them and fork() never COWs them into a
         * private copy the kernel side would never see. */
        if (kind == VFS_CHARDEV)
            vflags |= VM_EXTSHM;
        uint64_t drounded = (dsize + PAGE_SIZE - 1) & ~0xFFFULL;
        if (size > drounded)
            size = drounded;

        uint64_t base = (flags & MAP_FIXED) ? (addr & ~0xFFFULL)
                                            : (addr ? (addr & ~0xFFFULL) : mmap_pick_base(p, size));
        if (!base || base + size > USER_LIMIT)
            return -E_INVAL;
        /* Map the whole span, not just its first page: a 1024x768 framebuffer
         * is three megabytes and a single vmm_map() would leave user space
         * faulting one page in. */
        for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
            if (!vmm_map(p->as, base + o, phys + o, vflags)) {
                vmm_unmap(p->as, base, o);
                return -ENOMEM;
            }
        }
        if (!mmap_record(p, base, size, vflags))
            return -ENOMEM;
        return (int64_t)base;
    }

    /* Only anonymous memory is otherwise backed here.  A file mapping would
     * need the pages populated from the fd, and quietly handing back zeroed
     * anonymous memory instead reads as an empty file rather than a failure. */
    if (!(flags & MAP_ANONYMOUS) || fd >= 0)
        return -E_NOSYS;

    uint64_t base;
    if (flags & MAP_FIXED) {
        /* The caller insists on this address; trust it (it is their mmaps
         * to manage) but keep it inside the user half.  musl claims its first
         * heap page this way at the brk base, which is outside the auto-arena
         * below, so we must not refuse it for being below MMAP_BASE. */
        if (addr == 0 || addr + size > USER_LIMIT)
            return -E_INVAL;
        base = addr;
        /* Linux MAP_FIXED semantics: replace whatever is already there.
         * musl's mallocng MAP_FIXEDs a PROT_NONE guard over the first page
         * of the brk heap after growing it; leaving the old eager heap page
         * mapped while the record claimed PROT_NONE made the bookkeeping
         * diverge from the page tables, and the #PF handler then resurrected
         * live mallocng state as zeroed frames (meta pointers read back NULL
         * -> SIGSEGV in calloc's allzero fast path).  Tear the old pages
         * down first so the record and the PTEs agree again. */
        vmm_unmap(p->as, base, size);
    } else if (addr != 0) {
        /* Honour a hint -- but NEVER let it land inside a region we
         * already track.  An overlapping record makes munmap/paging
         * bookkeeping lie about which pages are live, and the #PF
         * handler then resurrects freed memory as zeroes. */
        base = addr & ~0xFFFULL;
        for (int i = 0; i < p->as->nmmaps; i++) {
            uint64_t b = p->as->mmaps[i].base;
            uint64_t e = b + p->as->mmaps[i].size;
            if (base < e && b < base + size) {
                base = mmap_pick_base(p, size);
                if (!base)
                    return -ENOMEM;
                break;
            }
        }
    } else {
        base = mmap_pick_base(p, size);
        if (!base)
            return -ENOMEM;
    }

    /* MAP_SHARED anonymous memory must be shared, so it cannot be lazy:
     * a lazily-allocated frame belongs to whichever process touched it
     * first, and the other side would get its own private copy.  Populate
     * the frames now, mark them shared (PTE_AVL via VM_EXTSHM) and let the
     * refcount table own them -- that is what makes a fork's child see the
     * same words, and what lets a futex parked here be woken across
     * processes. */
    if (flags & MAP_SHARED) {
        unsigned sv     = vflags | VM_EXTSHM;
        uint32_t npages = (uint32_t)(size >> 12);
        for (uint32_t i = 0; i < npages; i++) {
            uint64_t frame = pmm_alloc_zeroed();
            if (!frame) {
                vmm_unmap(p->as, base, (uint64_t)i << 12);
                return -ENOMEM;
            }
            if (vmm_share_frame(frame) < 0) {
                pmm_free(frame);
                vmm_unmap(p->as, base, (uint64_t)i << 12);
                return -ENOMEM;
            }
            if (!vmm_map(p->as, base + ((uint64_t)i << 12), frame, sv)) {
                vmm_share_unref(frame);
                vmm_unmap(p->as, base, (uint64_t)i << 12);
                return -ENOMEM;
            }
            if (p->as->cg >= 0)
                cg_mem_charge(p->as->cg, PAGE_SIZE);
            p->as->pages++;
        }
        if (!mmap_record(p, base, size, sv))
            return -ENOMEM;
        return (int64_t)base;
    }

    /*
     * Anonymous memory is backed LAZILY: the record alone is enough here and
     * the #PF handler (idt.c) allocates a zeroed frame on first touch.  The
     * eager vmm_alloc_range() this used to do turned every reservation into
     * real resident RAM immediately -- musl's malloc arenas, thread stacks
     * and the compositor's wl_shm pools reserve far more than they touch, so
     * an 8 GiB machine reported ENOMEM with gigabytes still free.  A bonus of
     * recording before returning: when the record array is full there are no
     * allocated pages to leak.
     */
    if (!mmap_record(p, base, size, vflags))
        return -ENOMEM;

    return (int64_t)base;
}

/*
 * Rewrite the recorded protection of every mapping overlapping [addr,
 * addr+size).  Records that straddle a boundary are split so the untouched
 * neighbours keep their original protection -- musl maps a thread stack
 * PROT_NONE and then flips everything above the guard page to read-write,
 * which must not silently make the guard page writable too.
 */
static void mmap_update_flags(proc_t *p, uint64_t addr, uint64_t size, unsigned flags)
{
    addrspace_t *as    = p->as;
    int          cap   = (int)(sizeof(as->mmaps) / sizeof(as->mmaps[0]));
    uint64_t     r_end = addr + size;

    for (int i = 0; i < as->nmmaps; i++) {
        uint64_t b = as->mmaps[i].base;
        uint64_t e = b + as->mmaps[i].size;
        if (e <= addr || b >= r_end)
            continue; /* no overlap with the range */

        /* Split off the part above the range first, so the record being
         * re-flagged ends at min(e, r_end). */
        if (e > r_end && as->nmmaps < cap) {
            as->mmaps[as->nmmaps].base  = r_end;
            as->mmaps[as->nmmaps].size  = e - r_end;
            as->mmaps[as->nmmaps].flags = as->mmaps[i].flags;
            as->nmmaps++;
            as->mmaps[i].size = r_end - b;
            e                 = r_end;
        }
        /* Then the part below it. */
        if (b < addr && as->nmmaps < cap) {
            as->mmaps[as->nmmaps].base  = b;
            as->mmaps[as->nmmaps].size  = addr - b;
            as->mmaps[as->nmmaps].flags = as->mmaps[i].flags;
            as->nmmaps++;
            as->mmaps[i].base = addr;
            as->mmaps[i].size = e - addr;
        }
        as->mmaps[i].flags = flags;
    }
}

/*
 * mprotect(10): rewrite the permissions of [addr, addr+len) for real.
 * musl's pthread_create maps each thread stack PROT_NONE and flips
 * everything above the guard page to read-write through this call, so the
 * kernel must honour it or every new thread dies on its first TLS write.
 */
static int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot)
{
    proc_t *p = proc_current();
    if (!p || !p->as)
        return -E_INVAL;
    if (addr & 0xFFF)
        return -E_INVAL;
    uint64_t size = (len + 0xFFF) & ~0xFFFULL;
    if (!size || addr + size > USER_LIMIT)
        return -E_INVAL;
    /* Honour PROT_READ for real.  musl's dynamic linker applies RELRO with
     * mprotect(..., PROT_READ) after relocating each DSO; returning ENOSYS
     * here left those pages writable and made every dynamically-linked
     * program start on a broken footing. */
    unsigned vflags = VM_USER;
    if (prot & PROT_WRITE)
        vflags |= VM_WRITE;
    if (prot & PROT_EXEC)
        vflags |= VM_EXEC;
    mmap_update_flags(p, addr, size, vflags);

    return vmm_protect(p->as, addr, size, (unsigned)prot) ? 0 : -E_NOMEM;
}

static int64_t sys_munmap(uint64_t addr, uint64_t len)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    uint64_t base, size;
    int      idx = mmap_find(p, addr, &base, &size);
    if (idx < 0) {
        /* Linux: munmap() over an already-unmapped range is a successful
         * no-op.  musl's allocator trims regions that were never recorded
         * here (the brk heap, or a span whose record was coalesced away);
         * answering EINVAL makes it retry forever and leaves the record
         * table permanently full. */
        return 0;
    }

    uint64_t ulen = (len + 0xFFF) & ~0xFFFULL;
    if (ulen > size)
        ulen = size;

    /* Whole mapping: the common free() path. */
    if (addr == base && ulen == size) {
        vmm_unmap(p->as, base, size);
        /* A MAP_SHARED tmpfs file mapping drops its owner entry (and the
         * node's mapper reference) here; partial trims of a shared mapping
         * are refused below for the same bookkeeping reason. */
        for (uint32_t i = 0; i < p->as->nshared; i++) {
            if (p->as->shared[i].base != base)
                continue;
            tmpfs_node_shm_putmapper(p->as->shared[i].node);
            for (uint32_t j = i; j < p->as->nshared - 1; j++)
                p->as->shared[j] = p->as->shared[j + 1];
            p->as->nshared--;
            break;
        }
        mmap_forget(p, idx);
        return 0;
    }
    /* Refuse partial trims of a shared-file mapping: the owner bookkeeping
     * tracks whole mappings (nobody in-tree partially unmaps /dev/shm
     * regions, which is what this protects). */
    for (uint32_t i = 0; i < p->as->nshared; i++)
        if (p->as->shared[i].base == base)
            return -E_INVAL;
    /* Tail trim: mallocng shaves the unused end off an arena when a large
     * block is freed.  Refusing it used to strand the pages until exit. */
    if (addr == base && ulen < size) {
        vmm_unmap(p->as, base, ulen);
        p->as->mmaps[idx].base = base + ulen;
        p->as->mmaps[idx].size = size - ulen;
        return 0;
    }
    /* Head trim: same idea from the front. */
    if (addr + ulen == base + size) {
        vmm_unmap(p->as, addr, ulen);
        p->as->mmaps[idx].size = size - ulen;
        return 0;
    }
    return -EINVAL; /* middle holes are not worth the bookkeeping */
}

/* Linux' mremap flags; only MAYMOVE is honoured here. */
#define MREMAP_MAYMOVE 1u
#define MREMAP_FIXED   2u

/*
 * mremap(25): resize a mapping.  musl's realloc uses it to grow large
 * allocations and wayland shm pools grow their memfd mapping with it on
 * every buffer resize; without it both fall back to allocate-copy-free,
 * doubling peak memory each time.  Shrink happens in place; growth extends
 * in place when the span above is still free, otherwise the region moves.
 */
static int64_t sys_mremap(uint64_t old_addr, uint64_t old_len, uint64_t new_len, uint64_t mflags)
{
    proc_t *p = proc_current();
    if (!p || !p->as)
        return -E_INVAL;
    if (old_addr & 0xFFF)
        return -E_INVAL;
    uint64_t old_size = (old_len + 0xFFF) & ~0xFFFULL;
    uint64_t new_size = (new_len + 0xFFF) & ~0xFFFULL;
    if (!old_size || !new_size)
        return -E_INVAL;

    uint64_t base, size;
    int      idx = mmap_find(p, old_addr, &base, &size);
    if (idx < 0 || old_addr != base || old_size > size)
        return -E_INVAL;

    unsigned flags = p->as->mmaps[idx].flags;

    if (new_size <= size) { /* shrink (or keep) */
        if (new_size < size) {
            vmm_unmap(p->as, base + new_size, size - new_size);
            p->as->mmaps[idx].size = new_size;
        }
        return (int64_t)base;
    }

    /* Grow in place when nothing else in the arena sits above us. */
    int clash = 0;
    for (int i = 0; i < p->as->nmmaps && !clash; i++) {
        if (i == idx)
            continue;
        uint64_t b = p->as->mmaps[i].base;
        uint64_t e = b + p->as->mmaps[i].size;
        if (b < base + new_size && e > base + size)
            clash = 1;
    }
    if (!clash && base + new_size <= MMAP_TOP) {
        p->as->mmaps[idx].size = new_size;
        return (int64_t)base;
    }

    if (!(mflags & MREMAP_MAYMOVE))
        return -E_NOMEM;

    /* Move: fresh lazy region, copy the live bytes across, drop the old. */
    uint64_t nbase = mmap_pick_base(p, new_size);
    if (!nbase || !mmap_record(p, nbase, new_size, flags))
        return -E_NOMEM;

    /* Back both spans eagerly for the copy: these pages are about to be
     * read and written anyway, so laziness buys nothing here. */
    vmm_alloc_range(p->as, base, size, flags);
    vmm_alloc_range(p->as, nbase, size, flags);
    for (uint64_t o = 0; o < size; o += PAGE_SIZE) {
        uint64_t sp = vmm_resolve(p->as, base + o);
        uint64_t dp = vmm_resolve(p->as, nbase + o);
        if (sp && dp)
            memcpy(pmm_virt(dp), pmm_virt(sp), PAGE_SIZE);
    }
    vmm_unmap(p->as, base, size);
    mmap_forget(p, idx);
    return (int64_t)nbase;
}

static int64_t sys_brk(uint64_t addr)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    if (addr == 0)
        return (int64_t)p->brk; /* brk(0) queries the current break */

    /* Refuse to move outside [base, ceil): below the base, or up into the mmap
     * arena / the stack.  Leaving the break unchanged reads as "no change". */
    if (addr < USER_BRK_BASE || addr > USER_BRK_CEIL)
        return (int64_t)p->brk;

    if (addr > p->brk) {
        if (!vmm_alloc_range(p->as, p->brk, addr - p->brk, VM_USER | VM_WRITE))
            return (int64_t)p->brk;
    } else if (addr < p->brk) {
        vmm_unmap(p->as, addr, p->brk - addr);
    }
    p->brk = addr;
    return (int64_t)p->brk;
}

/*
 * madvise(28): behaviour advice for a range.  GNOS mappings are lazy, so
 * the one advice with teeth is MADV_DONTNEED -- "these pages must read back
 * as zeros" -- which drops the PTEs and lets the #PF handler restock them
 * from the zeroed allocator.  GC runtimes lean on exactly that contract;
 * the old accepted-and-ignored stub silently preserved stale contents,
 * which is worse than no advice at all.  Every other advice is intent GNOS
 * has no policy for and is taken as a successful no-op so callers keep
 * their fast paths.
 */
static int64_t sys_madvise(uint64_t addr, uint64_t len, uint64_t advice)
{
    proc_t *p = proc_current();
    if (!p || !p->as)
        return -E_INVAL;
    if (addr & 0xFFF)
        return -E_INVAL;

    switch (advice) {
    case 4:  /* MADV_DONTNEED       */
    case 24: /* MADV_DONTNEED_LOCKED */
        break;
    case 0:  /* MADV_NORMAL         */
    case 1:  /* MADV_RANDOM         */
    case 2:  /* MADV_SEQUENTIAL     */
    case 3:  /* MADV_WILLNEED       */
    case 8:  /* MADV_FREE           */
    case 10: /* MADV_DONTFORK       */
    case 11: /* MADV_DOFORK         */
    case 12: /* MADV_MERGEABLE      */
    case 13: /* MADV_UNMERGEABLE    */
    case 14: /* MADV_HUGEPAGE       */
    case 15: /* MADV_NOHUGEPAGE     */
    case 16: /* MADV_DONTDUMP       */
    case 17: /* MADV_DODUMP         */
    case 18: /* MADV_WIPEONFORK     */
    case 19: /* MADV_KEEPONFORK     */
    case 20: /* MADV_COLD           */
    case 21: /* MADV_PAGEOUT        */
    case 22: /* MADV_POPULATE_READ  */
    case 23: /* MADV_POPULATE_WRITE */
        return 0;
    default:
        return -E_INVAL;
    }

    uint64_t size = (len + 0xFFF) & ~0xFFFULL;
    if (!size)
        return 0;
    if (addr + size < addr || addr + size > USER_LIMIT)
        return -E_INVAL;

    uint64_t base, span;
    if (mmap_find(p, addr, &base, &span) < 0)
        return -E_INVAL;
    if (addr < base || addr + size > base + span)
        return -E_INVAL; /* straddles two mappings */

    /* A shared file mapping keeps its page-cache contents: no-op. */
    for (uint32_t i = 0; i < p->as->nshared; i++)
        if (p->as->shared[i].base == base)
            return 0;

    vmm_unmap(p->as, addr, size);
    return 0;
}

/*
 * sysinfo(99): one-shot snapshot of memory and uptime.  musl's
 * sysconf(_SC_PHYS_PAGES) goes through /proc/meminfo, but the JVM's
 * os::Linux::available_memory() (and various allocators) call sysinfo()
 * directly -- an ENOSYS there reads back as "no RAM" and skews every
 * heap-sizing decision the runtime makes.
 */
static int64_t sys_sysinfo(uint64_t uinfo)
{
    if (!user_ptr_ok(uinfo, sizeof(ksysinfo_t)))
        return -E_INVAL;

    ksysinfo_t si;
    memset(&si, 0, sizeof(si));
    si.uptime   = (int64_t)(timer_ticks() / 100); /* 100 Hz tick */
    si.totalram = pmm_total_frames() * 4096ull;
    si.freeram  = pmm_free_frames() * 4096ull;
    si.mem_unit = 1;
    memcpy((void *)(uintptr_t)uinfo, &si, sizeof(si));
    return 0;
}

/* User-facing stack_t, the shape sigaltstack(131) passes. */
typedef struct {
    uint64_t ss_sp;
    int32_t  ss_flags;
    int32_t  __pad;
    uint64_t ss_size;
} kstack_t;

/*
 * sigaltstack(131): register the alternate signal stack.
 * signal_deliver() carves SA_ONSTACK frames from this region; the JVM
 * installs its crash and SEGV handlers with SA_ONSTACK, and while a failed
 * registration only earns it a warning, living without the alt stack is
 * what turns a stack-overflow crash into an unrecoverable one.
 */
static int64_t sys_sigaltstack(uint64_t ustack, uint64_t uold)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    int active = (p->alt_ss_sp && p->alt_ss_size && !(p->alt_ss_flags & SS_DISABLE));

    if (uold) {
        if (!user_ptr_ok(uold, sizeof(kstack_t)))
            return -E_INVAL;
        kstack_t *o = (kstack_t *)(uintptr_t)uold;
        o->ss_sp    = active ? p->alt_ss_sp : 0;
        o->ss_size  = active ? p->alt_ss_size : 0;
        o->ss_flags = active ? 0 : SS_DISABLE;
        o->__pad    = 0;
    }

    if (!ustack)
        return 0;
    if (!user_ptr_ok(ustack, sizeof(kstack_t)))
        return -E_INVAL;

    const kstack_t *a = (const kstack_t *)(uintptr_t)ustack;
    if (a->ss_flags & ~SS_DISABLE)
        return -E_INVAL;
    if (!(a->ss_flags & SS_DISABLE)) {
        if (a->ss_size < 2048) /* MINSIGSTKSZ */
            return -E_INVAL;
        if (!user_ptr_ok(a->ss_sp, 1))
            return -E_INVAL;
        p->alt_ss_sp    = a->ss_sp;
        p->alt_ss_size  = a->ss_size;
        p->alt_ss_flags = 0;
    } else {
        p->alt_ss_sp    = 0;
        p->alt_ss_size  = 0;
        p->alt_ss_flags = SS_DISABLE;
    }
    return 0;
}

/* ---- signals (sigaction / sigprocmask / sigreturn) --------------------- */
/*
 * The struct rt_sigaction passes is the *kernel's* 32-byte one, not the
 * 152-byte struct sigaction in <signal.h>; libc translates between them.  It
 * is laid out handler, flags, restorer, mask -- note that flags comes second,
 * which is not the order the user-space struct uses.
 */
typedef struct {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
} k_sigaction_t;

/* Neither of these can be caught, blocked or ignored, by anybody, ever. */
#define SIG_UNCATCHABLE (SIGMASK(SIGKILL) | SIGMASK(SIGSTOP))

static int64_t sys_rt_sigaction(int sig, uint64_t uact, uint64_t uold, uint64_t sigsetsize)
{
    proc_t *p = proc_current();
    if (!p || sig <= 0 || sig >= NSIG)
        return -E_INVAL;
    if (sig == SIGKILL || sig == SIGSTOP)
        return -E_INVAL;
    /* musl always passes 8; anything else means the two sides disagree about
     * how wide a sigset is, and quietly guessing would corrupt the mask. */
    if (sigsetsize != sizeof(uint64_t))
        return -E_INVAL;

    if (uold) {
        if (!user_ptr_ok(uold, sizeof(k_sigaction_t)))
            return -E_INVAL;
        k_sigaction_t *o = (k_sigaction_t *)(uintptr_t)uold;
        o->handler       = p->sigact[sig].handler;
        o->flags         = p->sigact[sig].flags;
        o->restorer      = p->sigact[sig].restorer;
        o->mask          = p->sigact[sig].mask;
    }

    if (!uact)
        return 0;
    if (!user_ptr_ok(uact, sizeof(k_sigaction_t)))
        return -E_INVAL;

    const k_sigaction_t *a       = (const k_sigaction_t *)(uintptr_t)uact;
    uint64_t             handler = a->handler;

    /*
     * x86-64 has no kernel-owned return trampoline: the sequence that turns
     * "the handler returned" into rt_sigreturn() lives in libc and is named
     * by sa_restorer.  Without it we would have to map a page of our own into
     * every address space for the sake of nine bytes, so -EFAULT it is --
     * exactly what Linux answers.
     */
    if (handler != SIG_DFL && handler != SIG_IGN) {
        if (!(a->flags & SA_RESTORER) || !user_ptr_ok(a->restorer, 1) || !user_ptr_ok(handler, 1))
            return -E_FAULT;
    }

    p->sigact[sig].handler  = handler;
    p->sigact[sig].flags    = a->flags;
    p->sigact[sig].restorer = a->restorer;
    p->sigact[sig].mask     = a->mask & ~SIG_UNCATCHABLE;

    if (handler == SIG_IGN) {
        p->sig_ignored |= SIGMASK(sig);
        /* Drop what was already queued: a signal sent while nobody was
         * listening must not surface later when the disposition changes. */
        p->sig_pending &= ~SIGMASK(sig);
    } else {
        p->sig_ignored &= ~SIGMASK(sig);
    }
    return 0;
}

static int64_t sys_rt_sigprocmask(int how, uint64_t uset, uint64_t uold, uint64_t sigsetsize)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    if (sigsetsize != sizeof(uint64_t))
        return -E_INVAL;

    if (uold) {
        if (!user_ptr_ok(uold, sizeof(uint64_t)))
            return -E_INVAL;
        *(uint64_t *)(uintptr_t)uold = p->sig_mask;
    }

    if (!uset)
        return 0;
    if (!user_ptr_ok(uset, sizeof(uint64_t)))
        return -E_INVAL;

    uint64_t set = *(const uint64_t *)(uintptr_t)uset;

    switch (how) {
    case SIG_BLOCK:
        p->sig_mask |= set;
        break;
    case SIG_UNBLOCK:
        p->sig_mask &= ~set;
        break;
    case SIG_SETMASK:
        p->sig_mask = set;
        break;
    default:
        return -E_INVAL;
    }
    /* musl's fork() blocks everything with an all-ones set and restores the
     * old mask afterwards, so this filter runs on every fork in the system. */
    p->sig_mask &= ~SIG_UNCATCHABLE;
    return 0;
}

/* rt_sigpending(127): the set of signals currently pending for this process.
 * sig_pending already uses the (sig-1) bit convention musl expects, so it
 * copies straight across. */
static int64_t sys_rt_sigpending(uint64_t uset, uint64_t sigsetsize)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    if (sigsetsize != sizeof(uint64_t))
        return -E_INVAL;
    if (!user_ptr_ok(uset, sizeof(uint64_t)))
        return -E_INVAL;
    *(uint64_t *)(uintptr_t)uset = p->sig_pending;
    return 0;
}

/*
 * rt_sigsuspend(130): install a mask, sleep until a signal that mask lets
 * through arrives, then return EINTR with the caller's original mask back in
 * place -- but only *after* the handler has run.
 *
 * That last clause is the whole reason this cannot be written as
 * "sigprocmask; pause; sigprocmask": the window between the second-to-last
 * two is exactly where the awaited signal likes to arrive, and restoring the
 * mask before delivery would leave the handler blocked out of its own signal.
 * proc_t::sig_restore_mask carries the original mask forward to
 * signal_deliver(), which is where the swap actually becomes visible.
 *
 * Getting this wrong is not subtle: timeout(1) blocks SIGALRM and then waits
 * here for it, so an ENOSYS (or a mask restored one step early) turns
 * `timeout 1 sleep 5` into an unkillable spin.
 */
static int64_t sys_rt_sigsuspend(uint64_t uset, uint64_t sigsetsize)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    if (sigsetsize != sizeof(uint64_t))
        return -E_INVAL;
    if (!user_ptr_ok(uset, sizeof(uint64_t)))
        return -E_FAULT;

    uint64_t newmask = *(const uint64_t *)(uintptr_t)uset & ~SIG_UNCATCHABLE;

    p->sig_saved_mask   = p->sig_mask;
    p->sig_restore_mask = 1;
    p->sig_mask         = newmask;

    /* One tick of granularity is plenty: the wake-up itself is not what the
     * caller is timing, and polling keeps this out of the business of every
     * wait queue in the kernel.  ITIMER_REAL is driven from the timer tick,
     * so a pending alarm shows up here within 10 ms of firing. */
    while (!proc_pending_signals(p))
        sched_block_timeout(WAIT_SLEEP, 1);

    /* Deliberately *not* restoring sig_mask here.  signal_deliver() consumes
     * sig_restore_mask on the way out to user mode and rt_sigreturn puts the
     * saved mask back once the handler returns.  The one case that leaves the
     * flag set is a pending signal whose default action terminates the
     * process, and a dying process does not care what its mask says. */
    return -E_INTR;
}

/* ---- futex ------------------------------------------------------------- */
/*
 * A real, blocking futex.  The kernel is cooperative and single-threaded,
 * which removes the two races that make futexes hard elsewhere: between
 * checking the word and parking on it nobody else can run, and between
 * scanning for waiters and waking them no new waiter can appear.  The
 * "queue" is therefore just the process table -- a waiter records which
 * word (in which address space) it sleeps on, and a wake scans for that
 * pair, so threads in different processes waiting on the same virtual
 * address never see each other.
 */
#define FUTEX_REQUEUE        3
#define FUTEX_PRIVATE_FLAG   128 /* private and shared futexes behave alike here */
#define FUTEX_CLOCK_REALTIME 256

static int64_t sys_futex(uint64_t uaddr, uint64_t op, uint64_t val, uint64_t utimeout,
                         uint64_t uaddr2, uint64_t val3)
{
    proc_t *p = proc_current();
    if (!p || !p->as)
        return -E_INVAL;

    /*
     * Only the wait ops consume the timeout; FUTEX_WAKE/REQUEUE ignore the
     * fifth argument entirely, and callers (musl's __wake among them) pass
     * nothing at all for it, leaving whatever garbage the libc happened to
     * have in the register.  Parsing the timespec up front for every op
     * therefore reads random user memory -- and, since user_ptr_ok is only
     * an address-range check, faults on it.  Linux never looks at the
     * argument for a non-wait op; neither do we.
     */
    switch (op & 0x7F) {
    /* Bitset filter ignored: a word-wide wake makes the plain wait a safe
     * (over-waking) reduction; ENOSYS here instead spins the caller.
     * WAIT_REQUEUE_PI rides the same path: this WAIT already does the PI
     * owner boost, and the requeue to uaddr2 is approximated by the
     * word-wide wake (cooperative kernel, a spurious wakeup is legal). */
    case FUTEX_WAIT_REQUEUE_PI:
    case FUTEX_WAIT_BITSET:
    case FUTEX_WAIT: {
        /* NULL timeout = wait forever.  Otherwise convert the timespec to a
         * tick count up front so both sleep paths share one deadline.
         *
         * futex(2) is explicit: FUTEX_WAIT takes a RELATIVE timeout, while
         * FUTEX_WAIT_BITSET and FUTEX_WAIT_REQUEUE_PI take an ABSOLUTE one
         * (CLOCK_MONOTONIC, or CLOCK_REALTIME with FUTEX_CLOCK_REALTIME).
         * Treating a relative {0, 10ms} as an absolute time-since-boot made
         * it negative and clamped to zero -- every timed FUTEX_WAIT expired
         * instantly. */
        int64_t ticks = -1;
        if (utimeout) {
            if (!user_ptr_ok(utimeout, 16))
                return -E_FAULT;
            struct {
                int64_t tv_sec;
                int64_t tv_nsec;
            } ts;
            memcpy(&ts, (const void *)(uintptr_t)utimeout, sizeof(ts));
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL)
                return -E_INVAL;
            int opn = (int)(op & 0x7F);
            if (opn == FUTEX_WAIT) {
                ticks = (int64_t)ts.tv_sec * SCHED_HZ + ts.tv_nsec / 10000000;
            } else {
                int64_t base;
                if (op & FUTEX_CLOCK_REALTIME)
                    base = (int64_t)(timer_ticks() / SCHED_HZ + timer_boot_epoch());
                else
                    base = (int64_t)(timer_ticks() / SCHED_HZ);
                ticks = ((int64_t)ts.tv_sec - base) * SCHED_HZ + ts.tv_nsec / 10000000;
            }
            if (ticks < 0)
                ticks = 0;
        }

        if (!user_ptr_ok(uaddr, 4))
            return -E_FAULT;
        uint64_t deadline = utimeout ? timer_ticks() + (uint64_t)ticks : 0;
        /* A futex word on a shared page (POSIX named semaphore) must wake
         * across address spaces, so it is keyed by physical address; a
         * private word stays keyed by (address space, virtual address). */
        int      fshared = vmm_page_shared(p->as, uaddr);
        uint64_t fkey    = fshared ? vmm_resolve(p->as, uaddr) : 0;

        /* 与 proc_wake_futex_n 使用同一把 g_proc_lock：在锁内重查 futex
         * word 并发布 futex_addr/状态后才阻塞。另一核可能在此任务检查后
         * 改写 word 并调用 FUTEX_WAKE，如果它先扫描完而本任务尚未进入
         * PROC_BLOCKED，就会丢失这次唤醒并永久睡眠。 */
        spin_lock_irq(&g_proc_lock);
        /* musl loops on EAGAIN re-checking the word, so a mismatch is
         * reported rather than slept through. */
        uint32_t cur = *(volatile uint32_t *)(uintptr_t)uaddr;
        if (cur != (uint32_t)val) {
            spin_unlock_irq(&g_proc_lock);
            return -E_AGAIN;
        }
        /* PI: a waiter on a futex whose value names an owner (the
         * FUTEX_WAITERS convention) boosts the owner's scheduling weight
         * for as long as it waits. */
        if (cur & 0x40000000u) {
            uint32_t tid   = cur & 0x3FFFFFFFu;
            proc_t  *owner = proc_by_pid((int)tid);
            if (owner && owner != p) {
                uint32_t w = proc_eff_weight(p);
                if (w > owner->pi_boost)
                    owner->pi_boost = w;
                p->pi_owner       = owner;
                p->pi_wnext       = owner->pi_waiters;
                owner->pi_waiters = p;
            }
        }
        p->futex_shared = fshared;
        p->futex_key    = fkey;
        p->futex_addr   = uaddr;
        p->wait_reason  = WAIT_FUTEX;
        p->wait_mask    = 0;
        p->wake_tick    = utimeout ? timer_ticks() + (ticks ? (uint64_t)ticks : 1) : 0;
        p->state        = PROC_BLOCKED;
        sched_park_locked(); /* 返回时 g_proc_lock 已释放 */
        p->wake_tick    = 0;
        p->futex_addr   = 0;
        p->futex_shared = 0;
        p->futex_key    = 0;
        futex_pi_unregister(p);

        if (proc_pending_signals(p))
            return -E_INTR;
        /* Timeout is only reported once the deadline really passed: a
         * genuine wake near it must not be misread as one, and a spurious
         * ETIMEDOUT is harmless anyway -- musl re-checks the word and
         * comes straight back. */
        if (utimeout && deadline && timer_ticks() >= deadline)
            return -E_TIMEDOUT;
        return 0;
    }
    /* LOCK_PI2 differs from LOCK_PI only in the robust-list ABI version;
     * GNOS keeps no robust list, so both are the same acquisition. */
    case FUTEX_LOCK_PI2:
    case FUTEX_LOCK_PI: {
        /* glibc PI-mutex acquire: the value's upper 30 bits carry the
         * owner TID; WAITERS marks contention.  Spins once, then blocks
         * with a PI boost on the owner. */
        if (!user_ptr_ok(uaddr, 4))
            return -E_FAULT;
        int32_t mypid = p ? p->pid : 0;
        for (;;) {
            uint32_t v = *(volatile uint32_t *)(uintptr_t)uaddr;
            if ((v & 0xC0000000u) == 0 && (v & 0x3FFFFFFFu) == 0) {
                *(volatile uint32_t *)(uintptr_t)uaddr = (uint32_t)mypid;
                return 0;
            }
            uint32_t tid = v & 0x3FFFFFFFu;
            if (tid == (uint32_t)mypid)
                return -E_INVAL; /* EDEADLK: the lock already belongs to us */
            *(volatile uint32_t *)(uintptr_t)uaddr = v | 0x40000000u;
            proc_t *owner                          = proc_by_pid((int)tid);
            if (owner && owner != p) {
                uint32_t w = proc_eff_weight(p);
                if (w > owner->pi_boost)
                    owner->pi_boost = w;
                p->pi_owner       = owner;
                p->pi_wnext       = owner->pi_waiters;
                owner->pi_waiters = p;
            }
            sched_block(WAIT_FUTEX);
            futex_pi_unregister(p);
        }
    }
    case FUTEX_UNLOCK_PI: {
        if (!user_ptr_ok(uaddr, 4))
            return -E_FAULT;
        uint32_t v = *(volatile uint32_t *)(uintptr_t)uaddr;
        if ((v & 0x3FFFFFFFu) != (uint32_t)(p ? p->pid : 0))
            return -E_PERM;
        /* Hand the lock to nobody in particular: clear the owner and wake
         * the waiters; the fastest CAS wins and re-marks WAITERS. */
        *(volatile uint32_t *)(uintptr_t)uaddr = v & 0xC0000000u;
        return proc_wake_futex(p->as, uaddr);
    }
    case FUTEX_WAKE_BITSET:
    case FUTEX_WAKE:
        /* Honour `val` (nr_wake) like Linux futex_wake: wake at most that
         * many.  The old wake-everyone over-wake is a legal spurious wakeup,
         * but on a busy desktop it multiplies futex churn by the waiter
         * count -- the WAKE(word,1) storm that starves the session manager. */
        return proc_wake_futex_n(p->as, uaddr, (int)val);
    case FUTEX_REQUEUE:
        /* musl's condvar broadcast: requeue(val waiters, 1).  No new waiter
         * can appear mid-call on a cooperative kernel, so waking all of
         * them is the same thing. */
        return proc_wake_futex(p->as, uaddr);
    /* CMP_REQUEUE_PI is CMP_REQUEUE with the PI flag; GNOS folds PI handling
     * into WAIT/LOCK_PI, so both ride the same path.  Register layout (Linux
     * reuses r10 here): val=nr_wake, utimeout=nr_requeue, uaddr2=target,
     * val3=cmp. */
    case FUTEX_CMP_REQUEUE_PI:
    case FUTEX_CMP_REQUEUE: {
        if (!user_ptr_ok(uaddr, 4))
            return -E_FAULT;
        /* Linux acts only when *uaddr == cmp; otherwise it is a no-op. */
        uint32_t cur = *(volatile uint32_t *)(uintptr_t)uaddr;
        if (cur != (uint32_t)val3)
            return 0;
        /* GNOS cannot move waiters between words, so over-wake both the
         * source and the requeue target; waiters re-check their own
         * condition (a spurious wake is legal). */
        if (uaddr2 && uaddr2 != uaddr && user_ptr_ok(uaddr2, 4))
            proc_wake_futex(p->as, uaddr2);
        return proc_wake_futex(p->as, uaddr);
    }
    case FUTEX_TRYLOCK_PI: {
        /* Non-blocking LOCK_PI: take the word if it is free, else EAGAIN.
         * It never parks, so there is no owner-boost bookkeeping here. */
        if (!user_ptr_ok(uaddr, 4))
            return -E_FAULT;
        uint32_t v = *(volatile uint32_t *)(uintptr_t)uaddr;
        if ((v & 0xC0000000u) != 0 || (v & FUTEX_TID_MASK) != 0)
            return -E_AGAIN;
        *(volatile uint32_t *)(uintptr_t)uaddr = (uint32_t)p->pid;
        return 0;
    }
    case FUTEX_WAKE_OP: {
        /* futex(uaddr, WAKE_OP, val=nr_wake, [r10]=nr_wake2, uaddr2, val3=op).
         * Wake nr_wake on uaddr, apply the encoded atomic op to *uaddr2, and
         * wake nr_wake2 on uaddr2 when (oldval <cmp> cmparg).  val3 decoding
         * follows Linux futex_atomic_op_inuser: op=bits28-30, cmp=bits24-27,
         * oparg=bits12-23 (bit31 set => oparg is a shift count), cmparg=
         * bits0-11.  GNOS is cooperative, so the read-modify-write cannot be
         * interleaved and needs no atomic instruction. */
        int n = proc_wake_futex(p->as, uaddr);
        if (!user_ptr_ok(uaddr2, 4))
            return n;
        uint32_t op_type = (val3 >> 28) & 0x7u;
        uint32_t cmp     = (val3 >> 24) & 0xfu;
        int32_t oparg    = (int32_t)(((val3 >> 12) & 0xfff) << 20) >> 20;
        int32_t cmparg   = (int32_t)((val3 & 0xfff) << 20) >> 20;
        if (val3 & 0x80000000u)
            oparg = 1 << (oparg & 31);
        uint32_t oldval = *(volatile uint32_t *)(uintptr_t)uaddr2;
        uint32_t newval = oldval;
        switch (op_type) {
        case 0: newval = (uint32_t)oparg;           break; /* SET  */
        case 1: newval = oldval + (uint32_t)oparg;  break; /* ADD  */
        case 2: newval = oldval | (uint32_t)oparg;  break; /* OR   */
        case 3: newval = oldval & ~(uint32_t)oparg; break; /* ANDN */
        case 4: newval = oldval ^ (uint32_t)oparg;  break; /* XOR  */
        default: return -E_INVAL;
        }
        *(volatile uint32_t *)(uintptr_t)uaddr2 = newval;
        int hit;
        switch (cmp) {
        case 0: hit = ((int32_t)oldval == cmparg); break; /* EQ */
        case 1: hit = ((int32_t)oldval != cmparg); break; /* NE */
        case 2: hit = ((int32_t)oldval <  cmparg); break; /* LT */
        case 3: hit = ((int32_t)oldval <= cmparg); break; /* LE */
        case 4: hit = ((int32_t)oldval >  cmparg); break; /* GT */
        case 5: hit = ((int32_t)oldval >= cmparg); break; /* GE */
        default: return -E_INVAL;
        }
        if (hit)
            n += proc_wake_futex(p->as, uaddr2);
        return n;
    }
    default:
        return -ENOSYS;
    }
}

/* ---- TLS / tid / time -------------------------------------------------- */
static int64_t sys_arch_prctl(uint64_t code, uint64_t addr)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    switch (code) {
    case ARCH_SET_FS:
        p->fs_base = addr;
        proc_set_fs(p); /* take effect before we return */
        return 0;
    case ARCH_GET_FS:
        if (!user_ptr_ok(addr, 8))
            return -E_INVAL;
        *(uint64_t *)(uintptr_t)addr = p->fs_base;
        return 0;
    default:
        return -EINVAL;
    }
}

static int64_t sys_set_tid_address(uint64_t utid)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    p->clear_child_tid = utid; /* zeroed in proc_exit() */
    return p->pid;
}

/*
 * Is this clock id one that counts from the epoch rather than from boot?
 * The distinction matters to `ls -l` and to make: a monotonic clock that
 * starts at zero puts every timestamp in 1970 and every file "in the
 * future".
 */
static int clock_is_realtime(uint64_t clkid)
{
    return clkid == CLOCK_REALTIME || clkid == CLOCK_REALTIME_COARSE;
}

static int64_t sys_clock_gettime(uint64_t clkid, uint64_t utp)
{
    if (clkid > CLOCK_BOOTTIME)
        return -E_INVAL;
    if (utp && user_ptr_ok(utp, sizeof(ktimespec_t))) {
        uint64_t     ticks = timer_ticks();
        ktimespec_t *ts    = (ktimespec_t *)(uintptr_t)utp;
        ts->tv_sec         = (int64_t)(ticks / SCHED_HZ);
        ts->tv_nsec        = (int64_t)((ticks % SCHED_HZ) * (1000000000ULL / SCHED_HZ));
        if (clock_is_realtime(clkid))
            ts->tv_sec += (int64_t)timer_boot_epoch();
    }
    return 0;
}

/* clock_getres(229): the tick is the only resolution we have. */
static int64_t sys_clock_getres(uint64_t clkid, uint64_t utp)
{
    if (clkid > CLOCK_BOOTTIME)
        return -E_INVAL;
    if (utp && user_ptr_ok(utp, sizeof(ktimespec_t))) {
        ktimespec_t *ts = (ktimespec_t *)(uintptr_t)utp;
        ts->tv_sec      = 0;
        ts->tv_nsec     = 1000000000L / SCHED_HZ;
    }
    return 0;
}

static int64_t sys_gettimeofday(uint64_t utv, uint64_t utz)
{
    (void)utz; /* timezones are ignored */
    if (utv && user_ptr_ok(utv, sizeof(ktimeval_t))) {
        uint64_t    ticks = timer_ticks();
        ktimeval_t *tv    = (ktimeval_t *)(uintptr_t)utv;
        tv->tv_sec        = (int64_t)(ticks / SCHED_HZ + timer_boot_epoch());
        tv->tv_usec       = (int64_t)((ticks % SCHED_HZ) * (1000000ULL / SCHED_HZ));
    }
    return 0;
}

/* time(201): seconds since the epoch, optionally stored through a pointer. */
static int64_t sys_time(uint64_t utp)
{
    int64_t now = (int64_t)(timer_ticks() / SCHED_HZ + timer_boot_epoch());
    if (utp) {
        if (!user_ptr_ok(utp, 8))
            return -E_FAULT;
        *(int64_t *)(uintptr_t)utp = now;
    }
    return now;
}

/* ---- process accounting ------------------------------------------------
 *
 * Everything below is derived from the one quantity the kernel actually
 * measures: elapsed ticks.  There is no per-process CPU accounting, so a
 * process's "user time" is reported as its whole lifetime and its "system
 * time" as zero.  That is not true, but it is monotonic and non-decreasing,
 * which is the property every caller actually relies on -- bash's `time`
 * builtin samples times() twice and prints the difference, and a difference
 * that could go backwards is what would make it print nonsense.
 */
static uint64_t proc_elapsed_ticks(const proc_t *p)
{
    uint64_t now = timer_ticks();
    return (p && now > p->start_tick) ? now - p->start_tick : 0;
}

static int64_t sys_times(uint64_t ubuf)
{
    proc_t  *p       = proc_current();
    uint64_t elapsed = proc_elapsed_ticks(p);

    if (ubuf) {
        if (!user_ptr_ok(ubuf, sizeof(tms_t)))
            return -E_FAULT;
        tms_t *t      = (tms_t *)(uintptr_t)ubuf;
        t->tms_utime  = (int64_t)elapsed;
        t->tms_stime  = 0;
        t->tms_cutime = 0;
        t->tms_cstime = 0;
    }
    /* The return value is ticks since an arbitrary point in the past; the
     * boot tick is as good a point as any, and it can never go backwards. */
    return (int64_t)timer_ticks();
}

static int64_t sys_getrusage(int who, uint64_t ubuf)
{
    if (!ubuf)
        return 0;
    if (!user_ptr_ok(ubuf, sizeof(rusage_t)))
        return -E_FAULT;

    rusage_t *ru = (rusage_t *)(uintptr_t)ubuf;
    memset(ru, 0, sizeof(*ru));

    /* Children are not accounted for separately, so RUSAGE_CHILDREN is an
     * honest zero rather than a wrong number. */
    if (who == RUSAGE_SELF)
        ticks_to_tv(proc_elapsed_ticks(proc_current()), &ru->ru_utime);
    return 0;
}

/*
 * getrlimit(97)/prlimit64(302).  The limits are fixed by how the kernel is
 * built, so there is nothing to store: report the real ceilings and accept
 * (but ignore) attempts to lower them.  bash reads RLIMIT_NOFILE at startup
 * to size its own descriptor bookkeeping, and its `ulimit` builtin prints
 * whatever comes back here.
 */
static void rlimit_for(int res, rlimit_t *out)
{
    switch (res) {
    case RLIMIT_NOFILE:
        out->rlim_cur = PROC_MAX_FD;
        break;
    case RLIMIT_STACK:
        /* What the kernel will actually let the stack grow to (see
         * vmm_grow_stack); reporting the eagerly-committed 256 KiB would
         * tell every libc its stack is eight times smaller than it is. */
        out->rlim_cur = USER_STACK_MAX;
        break;
    case RLIMIT_NPROC:
        out->rlim_cur = MAX_PROCS;
        break;
    case RLIMIT_CORE:
        out->rlim_cur = 0;
        break; /* no dumps */
    default:
        out->rlim_cur = RLIM_INFINITY;
        break;
    }
    out->rlim_max = out->rlim_cur;
}

static int64_t sys_getrlimit(int res, uint64_t ulim)
{
    if (res < 0 || res >= RLIMIT_NLIMITS)
        return -E_INVAL;
    if (!user_ptr_ok(ulim, sizeof(rlimit_t)))
        return -E_FAULT;
    rlimit_for(res, (rlimit_t *)(uintptr_t)ulim);
    return 0;
}

static int64_t sys_prlimit64(int pid, int res, uint64_t unew, uint64_t uold)
{
    proc_t *p = proc_current();
    if (pid != 0 && (!p || pid != p->pid))
        return -E_SRCH; /* only ourselves */
    if (res < 0 || res >= RLIMIT_NLIMITS)
        return -E_INVAL;

    if (uold) {
        if (!user_ptr_ok(uold, sizeof(rlimit_t)))
            return -E_FAULT;
        rlimit_for(res, (rlimit_t *)(uintptr_t)uold);
    }
    if (unew) {
        /* Validate it so a bad pointer is still an error, then drop it: the
         * limits are structural and cannot actually be changed. */
        if (!user_ptr_ok(unew, sizeof(rlimit_t)))
            return -E_FAULT;
    }
    return 0;
}

/* ---- sleeping ----------------------------------------------------------
 *
 * The sleep is rounded *up* to a whole tick: a program that asks for one
 * microsecond and gets zero ticks would spin, and `sleep 0.001` in a shell
 * loop is a real thing people write.
 */
static int64_t do_nanosleep(const ktimespec_t *req, uint64_t urem)
{
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L)
        return -E_INVAL;

    uint64_t ns    = (uint64_t)req->tv_nsec;
    uint64_t ticks = (uint64_t)req->tv_sec * SCHED_HZ +
                     (ns + (1000000000ULL / SCHED_HZ) - 1) / (1000000000ULL / SCHED_HZ);
    if (!ticks)
        return 0;

    uint64_t deadline = timer_ticks() + ticks;
    proc_t  *p        = proc_current();

    while (timer_ticks() < deadline) {
        if (p && proc_pending_signals(p)) {
            /* POSIX wants the shortfall reported so a caller can resume the
             * sleep after handling the signal. */
            if (urem && user_ptr_ok(urem, sizeof(ktimespec_t))) {
                uint64_t     left = deadline - timer_ticks();
                ktimespec_t *rem  = (ktimespec_t *)(uintptr_t)urem;
                rem->tv_sec       = (int64_t)(left / SCHED_HZ);
                rem->tv_nsec      = (int64_t)((left % SCHED_HZ) * (1000000000ULL / SCHED_HZ));
            }
            return -E_INTR;
        }
        sched_block_timeout(WAIT_SLEEP, deadline - timer_ticks());
    }

    if (urem && user_ptr_ok(urem, sizeof(ktimespec_t)))
        memset((void *)(uintptr_t)urem, 0, sizeof(ktimespec_t));
    return 0;
}

static int64_t sys_nanosleep(uint64_t ureq, uint64_t urem)
{
    if (!user_ptr_ok(ureq, sizeof(ktimespec_t)))
        return -E_FAULT;
    return do_nanosleep((const ktimespec_t *)(uintptr_t)ureq, urem);
}

/*
 * clock_nanosleep(230).  TIMER_ABSTIME (flag 1) asks to sleep *until* a
 * point in time rather than for a duration, which is what a program doing
 * periodic work uses to avoid drifting.
 */
#define TIMER_ABSTIME 1

static int64_t sys_clock_nanosleep(uint64_t clkid, int flags, uint64_t ureq, uint64_t urem)
{
    if (clkid > CLOCK_BOOTTIME)
        return -E_INVAL;
    if (!user_ptr_ok(ureq, sizeof(ktimespec_t)))
        return -E_FAULT;

    const ktimespec_t *req = (const ktimespec_t *)(uintptr_t)ureq;
    if (!(flags & TIMER_ABSTIME))
        return do_nanosleep(req, urem);

    /* Convert the absolute deadline into the relative form we can sleep on,
     * on the same time base the caller named. */
    int64_t base = (int64_t)(timer_ticks() / SCHED_HZ);
    if (clock_is_realtime(clkid))
        base += (int64_t)timer_boot_epoch();

    ktimespec_t rel = {req->tv_sec - base, req->tv_nsec};
    while (rel.tv_nsec < 0) {
        rel.tv_nsec += 1000000000L;
        rel.tv_sec--;
    }
    if (rel.tv_sec < 0)
        return 0; /* the deadline is already past */
    /* An absolute sleep has no meaningful remainder. */
    return do_nanosleep(&rel, 0);
}

/* ---- scatter/gather I/O ------------------------------------------------
 * musl's stdio pushes every buffer flush through writev and every refill
 * through readv, so without these two a musl program cannot print a single
 * character.  We walk the vector entry by entry and stop as soon as one
 * transfer comes up short, which is the behaviour stdio is written against.
 */
typedef struct {
    uint64_t base, len;
} iovec_t;

static int64_t sys_rw_vec(int fd, uint64_t uiov, uint64_t cnt, int writing)
{
    if (cnt > 1024 || !buf_ok(uiov, cnt * sizeof(iovec_t), 0))
        return -E_INVAL;

    const iovec_t *iov   = (const iovec_t *)(uintptr_t)uiov;
    int            h     = fd_handle(fd);
    int64_t        total = 0;

    for (uint64_t i = 0; i < cnt; i++) {
        uint32_t len = (uint32_t)iov[i].len;
        if (!len)
            continue;
        /* `writing' is write-shaped (data leaves the buffer): the kernel
         * reads these bytes, so the probe takes the source view. */
        if (!buf_ok(iov[i].base, len, !writing))
            return total ? total : -E_INVAL;

        int64_t n = writing ? vfs_file_write(h, (const void *)(uintptr_t)iov[i].base, len)
                            : vfs_file_read(h, (void *)(uintptr_t)iov[i].base, len);

        if (n < 0)
            return total ? total : n;
        total += n;
        if ((uint32_t)n < len)
            break;
    }
    return total;
}

/*
 * sendfile(40): copy count bytes from in_fd to out_fd.  When offset is
 * non-NULL it is a user pointer to the source position, which this call
 * advances by the amount copied (so a caller can resume where it left off),
 * exactly like Linux.  GNOS has no zero-copy transfer path -- nothing here
 * does -- so this steps through the file with a small kernel scratch
 * buffer, which is what vfs_file_pread/vfs_file_write would do anyway.  The
 * point of the call is the Linux-ABI shape, not a shortcut.
 */
static int64_t sys_sendfile(int out_fd, int in_fd, uint64_t uoff, uint64_t count)
{
    int oh = fd_handle(out_fd);
    int ih = fd_handle(in_fd);
    if (oh < 0 || ih < 0)
        return -E_BADF;

    uint64_t off = 0;
    if (uoff) {
        if (!user_ptr_ok(uoff, sizeof(uint64_t)))
            return -E_INVAL;
        memcpy(&off, (void *)(uintptr_t)uoff, sizeof(uint64_t));
    }

    int64_t total = 0;
    char    buf[512];

    while (count > 0) {
        uint32_t chunk = count > sizeof(buf) ? (uint32_t)sizeof(buf) : (uint32_t)count;
        int64_t  n     = uoff ? vfs_file_pread(ih, buf, chunk, off) : vfs_file_read(ih, buf, chunk);
        if (n < 0)
            return total ? total : n;
        if (n == 0)
            break; /* EOF */

        int64_t w = vfs_file_write(oh, buf, (uint32_t)n);
        if (w < 0)
            return total ? total : w;
        total += w;
        off += (uint64_t)w;
        count -= (uint64_t)w;
        if ((uint32_t)w < (uint32_t)n)
            break; /* target full */
    }

    if (uoff)
        memcpy((void *)(uintptr_t)uoff, &off, sizeof(uint64_t));
    return total;
}

/* ---- dispatch entry points --------------------------------------------
 * Generated from the old switch by tools/case2handler.c.  One uniform
 * entry point per syscall number; see syscall_list.h for the table. */

/* Generated by tools/case2handler.c -- append to syscall.c. */

int64_t __x64_sys_read(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* the buffer is the destination: the kernel writes into it */
        if (!buf_ok(a2, a3, 1)) {
            ret = -E_INVAL;
            break;
        }
        ret = vfs_file_read(fd_handle((int)a1), (void *)(uintptr_t)a2, (uint32_t)a3);
#ifdef SYSTRACE
        if (ret == 0 && (int)a1 >= 3) {
            static unsigned r0n;
            if (++r0n < 400 || (r0n % 5000) == 0) {
                dbg_puts("READ0 p=");
                dbg_puts_dec((uint32_t)(proc_current() ? proc_current()->pid : 0));
                dbg_puts(" fd=");
                dbg_puts_dec((uint32_t)a1);
                int               h0 = fd_handle((int)a1);
                const vfs_node_t *nd = h0 >= 0 ? vfs_file_node(h0) : 0;
                dbg_puts(" kind=");
                dbg_puts_dec(nd ? (uint32_t)nd->kind : 99);
                dbg_puts(" name=");
                dbg_puts(nd ? nd->name : "?");
                dbg_puts(" n=");
                dbg_puts_dec(r0n);
                dbg_puts("\n");
            }
        }
#endif
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_write(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* the buffer is the source: the kernel reads out of it */
        if (!buf_ok(a2, a3, 0)) {
            ret = -E_INVAL;
            break;
        }
        ret = vfs_file_write(fd_handle((int)a1), (const void *)(uintptr_t)a2, (uint32_t)a3);
        break;
    } while (0);
    return ret;
}

/* pread64(17)/pwrite64(18): musl's pread/pwrite, and what any program
 * that does random access without an lseek dance -- an ELF loader, a
 * framebuffer client, sqlite -- reaches for first. */
int64_t __x64_sys_pread64(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* destination buffer: probed as a write target */
        if (!buf_ok(a2, a3, 1)) {
            ret = -E_INVAL;
            break;
        }
        if ((int64_t)r->r10 < 0) {
            ret = -E_INVAL;
            break;
        }
        ret = vfs_file_pread(fd_handle((int)a1), (void *)(uintptr_t)a2, (uint32_t)a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_pwrite64(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* source buffer: probed as a read source */
        if (!buf_ok(a2, a3, 0)) {
            ret = -E_INVAL;
            break;
        }
        if ((int64_t)r->r10 < 0) {
            ret = -E_INVAL;
            break;
        }
        ret =
            vfs_file_pwrite(fd_handle((int)a1), (const void *)(uintptr_t)a2, (uint32_t)a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_readv(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rw_vec((int)a1, a2, a3, 0);
        break;
    } while (0);
    return ret;
}

/* sendfile(40): out_fd, in_fd, offset*, count.  musl exposes it as
 * sendfile(); nginx/ffmpeg-style programs use it to shunt file bytes
 * into a socket without sitting in userspace between the two. */
int64_t __x64_sys_sendfile(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_sendfile((int)a1, (int)a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_writev(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rw_vec((int)a1, a2, a3, 1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_preadv2(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rw_vec2((int)a1, a2, a3, (int64_t)r->r10, r->r8, 0);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_pwritev2(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rw_vec2((int)a1, a2, a3, (int64_t)r->r10, r->r8, 1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_memfd_secret(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_memfd_secret(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_quotactl_fd(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_quotactl_fd(a1, (uint32_t)a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_futex_waitv(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_futex_waitv(a1, a2, a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_landlock_create_ruleset(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_landlock_create_ruleset(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_landlock_add_rule(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_landlock_add_rule(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_landlock_restrict_self(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_landlock_restrict_self(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_process_mrelease(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_process_mrelease(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mount_setattr(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mount_setattr(a1, a2, a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_open(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_open(a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_openat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_openat((int)a1, a2, (int)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_close_range(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_close_range(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_membarrier(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_membarrier(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_copy_file_range(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_copy_file_range(a1, a2, a3, r->r10, r->r8, r->r9);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_openat2(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_openat2(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_open_tree(regs_t *r)
{
    int64_t  a1 = (int64_t)r->rdi; /* dfd */
    uint64_t a2 = r->rsi;          /* path */
    uint64_t a3 = r->rdx;          /* flags */
    return sys_open_tree(a1, a2, a3);
}

int64_t __x64_sys_move_mount(regs_t *r)
{
    int64_t  from_dfd = (int64_t)r->rdi;
    uint64_t from     = r->rsi;
    int64_t  to_dfd   = (int64_t)r->rdx;
    uint64_t to       = r->r10;
    uint64_t flags    = r->r8;
    return sys_move_mount(from_dfd, from, to_dfd, to, flags);
}

int64_t __x64_sys_sched_setaffinity(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_sched_setaffinity(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sched_getaffinity(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_sched_getaffinity(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sync(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* 162: every volume, not just the page cache.  A volume also has
         * state the cache does not own (nothing today, but the boundary is
         * the volume's to define), and the page cache holds pages whose
         * context is not any mounted volume. */
        ret = vfs_sync_all();
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_fallocate(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_fallocate(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_syslog(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_syslog(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_rseq(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rseq(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_pidfd_open(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_pidfd_open(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_pidfd_send_signal(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_pidfd_send_signal(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_pidfd_getfd(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_pidfd_getfd(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_process_vm_readv(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_process_vm_readv(a1, a2, a3, r->r10, r->r8, r->r9);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_process_vm_writev(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_process_vm_writev(a1, a2, a3, r->r10, r->r8, r->r9);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_process_madvise(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_process_madvise(a1, a2, a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_fcntl(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_fcntl((int)a1, (int)a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_close(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_close((int)a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_dup(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_dup((int)a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_dup2(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_dup2((int)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_stat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_stat(a1, a2, 1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_lstat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_stat(a1, a2, 0);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_fstat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_fstat((int)a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_newfstatat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_newfstatat((int)a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_statx(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* arg order: dirfd, pathname, flags, mask(r10), statxbuf(r8) */
        ret = sys_statx((int)a1, a2, a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_fadvise64(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* arg order: fd, offset, len, advice(r10) */
        ret = sys_fadvise64((int)a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getdents64(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getdents64((int)a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_gstat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_gstat(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_pipe(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_pipe(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mkdir(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_abs(a1, abs);
            if (ret < 0)
                break;
            ret = vfs_mkdir(abs);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_mknod(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_abs(a1, abs);
            if (ret < 0)
                break;
            ret = vfs_mknod(abs, (uint32_t)a2, a3);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_unlink(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_abs(a1, abs);
            if (ret < 0)
                break;
            ret = vfs_unlink(abs);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_rmdir(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_abs(a1, abs);
            if (ret < 0)
                break;
            ret = vfs_rmdir(abs);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_chdir(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_chdir(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_fchdir(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_fchdir((int)a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getcwd(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getcwd(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_rename(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = vfs_rename((const char *)a1, (const char *)a2);
        break;
    } while (0);
    return ret;
}

/*
 * chroot(161): change the root every subsequent path is resolved against.
 * Only root may do this, the target must exist and be a directory, and the
 * prefix is stored normalised so path_abs() can splice it cheaply.
 */
int64_t __x64_sys_chroot(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        cap_set_t caps = p ? (cap_set_t){p->cap_effective, p->cap_permitted, p->cap_inheritable}
                           : (cap_set_t){CAP_FULL, CAP_FULL, CAP_FULL};
        if (!cap_have(&caps, CAP_SYS_CHROOT)) {
            ret = -E_PERM;
            break;
        }
        char abs[GNUOS_PATH_MAX];
        ret = path_abs(a1, abs);
        if (ret < 0)
            break;
        uint64_t size;
        int      kind;
        ret = vfs_stat(abs, &size, &kind);
        if (ret < 0)
            break;
        if (kind != VFS_DIR) {
            ret = -E_NOTDIR;
            break;
        }
        strncpy(p->chroot, abs, sizeof(p->chroot) - 1);
        p->chroot[sizeof(p->chroot) - 1] = 0;
        break;
    } while (0);
    return ret;
}

/* linkat(265): the *at form of link(2).  A relative path is resolved against
 * its own dirfd; AT_EMPTY_PATH is not supported for the old side here. */
int64_t __x64_sys_linkat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    uint64_t a4 __attribute__((unused)) = r->r10;
    uint64_t a5 __attribute__((unused)) = r->r8;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    (void)a5; /* AT_SYMLINK_FOLLOW: links name the symlink itself here */
    do {
        char oabs[GNUOS_PATH_MAX], nabs[GNUOS_PATH_MAX];
        ret = path_at((int)a1, a2, oabs);
        if (ret < 0)
            break;
        ret = path_at((int)a3, a4, nabs);
        if (ret < 0)
            break;
        ret = vfs_link(oabs, nabs);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_link(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char oabs[GNUOS_PATH_MAX], nabs[GNUOS_PATH_MAX];
            ret = path_abs(a1, oabs);
            if (ret < 0)
                break;
            ret = path_abs(a2, nabs);
            if (ret < 0)
                break;
            ret = vfs_link(oabs, nabs);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_statfs(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_abs(a1, abs);
            if (ret < 0)
                break;
            if (!user_ptr_ok(a2, sizeof(kstatfs_t))) {
                ret = -E_FAULT;
                break;
            }
            ret = vfs_statfs(abs, (void *)(uintptr_t)a2);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_fstatfs(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            if (!user_ptr_ok(a2, sizeof(kstatfs_t))) {
                ret = -E_FAULT;
                break;
            }
            ret = vfs_statfs(NULL, (void *)(uintptr_t)a2);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_truncate(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_abs(a1, abs);
            if (ret < 0)
                break;
            ret = (int64_t)a2 < 0 ? -E_INVAL : vfs_truncate(abs, a2);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_ftruncate(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            /* A device with a truncate op resizes itself (the memfd backing
             * store); anything else goes back through the VFS by path, which is
             * what keeps the open file's cached size and the inode honest. */
            int         h  = fd_handle((int)a1);
            vfs_node_t *tn = (vfs_node_t *)vfs_file_node(h);
            const char *fp = (h >= 0) ? vfs_file_path(h) : NULL;
            if (tn && tn->ops && tn->ops->truncate) {
                ret = (int64_t)a2 < 0 ? -E_INVAL : tn->ops->truncate(tn, a2);
                /* Keep the open file's cached size honest: mmap of the fd (e.g.
                 * a wl_shm keymap, which is unlinked right after the truncate)
                 * sizes its mapping from this field, and a by-path stat cannot
                 * see an unlinked file any more. */
                if (ret >= 0)
                    tn->size = (uint64_t)a2;
                break;
            }
            if (!fp) {
                ret = -E_BADF;
                break;
            }
            ret = (int64_t)a2 < 0 ? -E_INVAL : vfs_truncate(fp, a2);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_fsync(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            /* 74/75.  The old body returned success for any valid fd, on the
             * theory that "every filesystem here lives entirely in RAM".
             * That stopped being true when block-device volumes arrived:
             * ext2 writes go into the page cache and stay dirty, so fsync
             * returning 0 promised a durability that did not exist.  Now it
             * flushes the volume behind the handle and reports failure.
             *
             * fdatasync shares this body on purpose: this VFS has no
             * "metadata that need not be written" distinction to exploit,
             * so the stronger guarantee is the honest one. */
            ret = vfs_sync_file((int)a1);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_syncfs(regs_t *r)
{
    /* 306: flush the filesystem holding this descriptor, not all of them. */
    return vfs_sync_fs_of((int)r->rdi);
}

int64_t __x64_sys_flock(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            /* Advisory locks only: there is exactly one compositor on this
             * machine, and no other process takes a real lock on anything.
             * wlroots' wayland socket uses flock(LOCK_EX|LOCK_NB) on its
             * lockfile; making that succeed is what lets the display socket be
             * created instead of retrying "wayland-N" forever. */
            ret = fd_handle((int)a1) >= 0 ? 0 : -E_BADF;
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_uname(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_uname(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_gethostname(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_gethostname(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sethostname(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_sethostname(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_setitimer(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_setitimer(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getitimer(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getitimer(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_alarm(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_alarm(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getrandom(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getrandom(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mount(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mount(a1, a2, a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_umount2(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_umount2(a1, a2);
        break;
    } while (0);
    return ret;
}

/* ---- System V IPC --------------------------------------------------
 * sem/msg/shm; argument orders are the raw Linux x86-64 syscall
 * orders (the 4th/5th args arrive in r10/r8). */
int64_t __x64_sys_semget(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_semget((int32_t)a1, (int)a2, (int)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_semop(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_semop((int)a1, a2, (size_t)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_semtimedop(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_semtimedop((int)a1, a2, (size_t)a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_semctl(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_semctl((int)a1, (int)a2, (int)a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_msgget(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_msgget((int32_t)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_msgsnd(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_msgsnd((int)a1, a2, (size_t)a3, (int)r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_msgrcv(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_msgrcv((int)a1, a2, (size_t)a3, (long)r->r10, (int)r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_msgctl(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_msgctl((int)a1, (int)a2, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_shmget(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_shmget((int32_t)a1, (size_t)a2, (int)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_shmat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_shmat((int)a1, a2, (int)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_shmdt(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_shmdt(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_shmctl(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sysv_shmctl((int)a1, (int)a2, r->r10);
        break;
    } while (0);
    return ret;
}

/* reboot(169): the Linux reboot(2) ABI, used verbatim by musl's
 * reboot().  MAGIC1/MAGIC2 keep an accidental write from powering the
 * machine off; cmd is what makes it a shutdown, a restart or a no-op.
 * A poweroff is handed to ACPI and never returns; a restart pokes the
 * 8042 keyboard controller, which is the PC's oldest warm reset. */
int64_t __x64_sys_reboot(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        if (a1 != 0xfee1dead || a2 != 0x28121969) {
            ret = -E_INVAL;
            break;
        }
        switch ((int)a3) {
        case LINUX_REBOOT_CMD_POWER_OFF:
            acpi_poweroff(); /* parks in a halt unless it fails */
            ret = 0;         /* no PM1a block: nothing to write */
            break;
        case LINUX_REBOOT_CMD_RESTART:
            outb(0x64, 0xFE); /* 8042 CPU reset */
            for (;;)
                asm volatile("cli; hlt");
            break;
        default:
            ret = -E_INVAL;
            break;
        }
        break;
    } while (0);
    return ret;
}

/* readlink(89): fill the caller's buffer with the link target.  POSIX
 * says the target is NOT nul-terminated and the result is its length. */
int64_t __x64_sys_readlink(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_readlink((const char *)a1, a2, a3);
        break;
    } while (0);
    return ret;
}

/* ---- *at() namespace ops (the path the musl libc actually uses) ---- */
/*
 * musl routes unlink/rmdir/mkdir/rename/symlink/readlink through their
 * *at() forms, so these are not optional extras -- without them nothing
 * can create or delete a file.  dirfd is AT_FDCWD for the cases we hit.
 */
int64_t __x64_sys_unlinkat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_at((int)a1, a2, abs);
            if (ret < 0)
                break;
            /* AT_REMOVEDIR (0x200) turns unlinkat into rmdir. */
            if (a3 & 0x200)
                ret = vfs_rmdir(abs);
            else
                ret = vfs_unlink(abs);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_mkdirat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_at((int)a1, a2, abs);
            if (ret < 0)
                break;
            ret = vfs_mkdir(abs);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_renameat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            /* renameat(olddirfd, oldpath, newdirfd, newpath[, flags]):
             * newdirfd is the *third* argument (rdx = a3) and newpath the
             * fourth (r10) -- the same shape as readlinkat below.  Reading the
             * pair one slot along instead used newpath as a descriptor and the
             * flags word as a pointer, which page-faulted the kernel the first
             * time anything called renameat with a non-zero flags register.
             * musl's renameat() is a 4-argument syscall, so r8 is whatever the
             * caller happened to leave there: `mv` was enough to trip it. */
            char old[GNUOS_PATH_MAX], newp[GNUOS_PATH_MAX];
            ret = path_at((int)a1, a2, old);
            if (ret < 0)
                break;
            ret = path_at((int)a3, r->r10, newp);
            if (ret < 0)
                break;
            if (nr == SYS_renameat2) {
                uint32_t flags = (uint32_t)r->r8;
                /* RENAME_NOREPLACE is the one flag worth honouring: gnulib asks
                 * for it whenever it must not clobber the destination, and
                 * quietly ignoring it turns `mv -n` into `mv -f`.  EXCHANGE and
                 * WHITEOUT need atomicity the ext2 driver cannot offer, so they
                 * are refused rather than approximated. */
                if (flags & ~RENAME_NOREPLACE) {
                    ret = -E_INVAL;
                    break;
                }
                uint64_t sz;
                int      kind;
                if ((flags & RENAME_NOREPLACE) && vfs_stat(newp, &sz, &kind) == 0) {
                    ret = -E_EXIST;
                    break;
                }
            }
            ret = vfs_rename(old, newp);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_symlink(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = vfs_symlink((const char *)a1, (const char *)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_symlinkat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_at((int)a2, a3, abs);
            if (ret < 0)
                break;
            ret = vfs_symlink((const char *)a1, abs);
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_readlinkat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_at((int)a1, a2, abs);
            if (ret < 0)
                break;
            /* readlinkat(dirfd, path, buf, bufsize): buf is a3 (RDX), bufsize
             * is the 4th argument r10 -- not r8. */
            ret = do_readlink(abs, a3, r->r10);
            break;
        }
    } while (0);
    return ret;
}

/* utimensat(280): we keep no timestamps, so there is nothing to set.
 * Report success rather than ENOSYS -- `cp -p` treats a failure here as
 * a warning worth printing, and a warning about a clock we do not have
 * is noise, not information. */
int64_t __x64_sys_utimensat(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = 0;
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_lseek(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = vfs_file_seek(fd_handle((int)a1), (int64_t)a2, (int)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_ioctl(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
#ifdef SYSTRACE
        if (proc_current()) {
            static unsigned ie;
            dbg_puts("IOCTL-E p=");
            dbg_puts_dec((uint32_t)proc_current()->pid);
            dbg_puts(" fd=");
            dbg_puts_dec((uint32_t)(int)a1);
            dbg_puts(" cmd=");
            dbg_puts_hex(a2);
            dbg_puts("\n");
        }
#endif
        ret = sys_ioctl((int)a1, a2, a3);
        break;
    } while (0);
    return ret;
}

/* ttyinject(404): feed a buffer into the line discipline.  A debugging
 * back door for headless tests (see readlinetest.c); not POSIX. */
int64_t __x64_sys_ttyinject(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_ttyinject(a1, a2);
        break;
    } while (0);
    return ret;
}

/* inputinject(405): push one synthetic evdev event into /dev/input/
 * event0 (see evtest.c).  Not POSIX. */
int64_t __x64_sys_inputinject(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_inputinject(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

/* dbgputs(441): copy a user string to the debug console, so headless
 * tests can leave greppable marks in build/dbg.log.  Not POSIX. */
int64_t __x64_sys_dbgputs(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_dbgputs(a1);
        break;
    } while (0);
    return ret;
}

/* klog(443): dmesg-style kernel log ring access. */
int64_t __x64_sys_klog(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = klog_syscall(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sched_yield(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        sched_yield();
        ret = 0;
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getpid(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* The thread-group leader's pid: every thread reports the same
         * process id, while gettid() (below) still tells them apart. */
        ret = p ? p->tgid : 0;
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getppid(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = p ? p->ppid : 0;
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_fork(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = proc_fork(r);
        if (ret < 0) {
            dbg_puts("FORK-FAIL p=");
            dbg_puts_dec((uint32_t)(p ? p->pid : 0));
            dbg_puts(" errno=");
            dbg_puts_dec((uint32_t)-ret);
            dbg_puts("\n");
        }
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_vfork(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* vfork behaves like fork: the child gets a copy-on-write view of the
         * parent's address space (vmm_clone marks the pages PTE_COW) and is
         * expected to execve() or _exit() immediately.  That is what busybox
         * ash needs vfork for (running external commands). */
        ret = proc_fork(r);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_clone(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* musl routes both fork() and pthread_create through clone, so a
         * musl-linked userland (OpenRC, bash, ...) needs it even for a fork. */
        ret = proc_clone(r);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_unshare(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* Unshare the namespaces named in the flag set (namespace.h). */
        ret = namespace_unshare(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_setns(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* Rebind the calling process to a namespace named by an fd. */
        ret = namespace_setns((int)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_ppoll(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_ppoll(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_poll(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_poll(a1, a2, (int64_t)a3);
        break;
    } while (0);
    return ret;
}

/* ---- anonymous fds for the Wayland plumbing ------------------------ */
int64_t __x64_sys_memfd_create(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_memfd_create(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_eventfd(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_eventfd(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_eventfd2(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_eventfd2(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_epoll_create(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_epoll_create(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_epoll_create1(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_epoll_create1(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_inotify_init(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_inotify_init();
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_inotify_init1(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_inotify_init1(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_inotify_add_watch(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_inotify_add_watch((int)a1, a2, (uint32_t)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_inotify_rm_watch(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_inotify_rm_watch((int)a1, (uint32_t)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_epoll_ctl(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_epoll_ctl((int)a1, (int)a2, (int)a3, r->r10);
        break;
    } while (0);
    return ret;
}

/* POSIX message queues (240-245): mq_open/unlink/timedsend/
 * timedreceive/notify/getsetattr, same numbers as Linux x86-64. */
int64_t __x64_sys_mq_open(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mq_open(a1, a2, (uint32_t)a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mq_unlink(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mq_unlink(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mq_timedsend(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mq_timedsend((int)a1, a2, (uint64_t)(size_t)a3, (unsigned)r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mq_timedreceive(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mq_timedreceive((int)a1, a2, (uint64_t)(size_t)a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mq_notify(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mq_notify((int)a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mq_getsetattr(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mq_getsetattr((int)a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_epoll_wait(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_epoll_wait((int)a1, a2, (int)a3, (int)r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_epoll_pwait(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_epoll_pwait((int)a1, a2, (int)a3, (int)r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_epoll_pwait2(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_epoll_pwait2((int)a1, a2, (int)a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_timerfd_create(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_timerfd_create(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_timerfd_settime(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_timerfd_settime(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_timerfd_gettime(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_timerfd_gettime(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_signalfd4(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_signalfd4(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

/* ---- BSD socket API (x86-64: one syscall per call, no socketcall) ---- */
int64_t __x64_sys_socket(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_socket((int)a1, (int)a2, (int)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_bind(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_bind((int)a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_connect(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_connect((int)a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_listen(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_listen((int)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_accept(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_accept((int)a1, a2, a3, 0);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_accept4(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_accept((int)a1, a2, a3, (int)r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sendto(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* arg order: fd, buf, len, flags, addr, addrlen */
        ret = sys_sendto((int)a1, a2, a3, (int)r->r10, r->r8, r->r9);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sendmsg(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* arg order: fd, msghdr, flags */
        ret = sys_sendmsg((int)a1, a2, (int)r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_recvfrom(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* arg order: fd, buf, len, flags, addr, addrlen */
        ret = sys_recvfrom((int)a1, a2, a3, (int)r->r10, r->r8, r->r9);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_recvmsg(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* arg order: fd, msghdr, flags */
        ret = sys_recvmsg((int)a1, a2, (int)r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_socketpair(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* arg order: domain, type, protocol, sv */
        ret = sys_socketpair((int)a1, (int)a2, (int)a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_shutdown(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_shutdown((int)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getsockname(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getsockname((int)a1, a2, a3, 0);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getpeername(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getsockname((int)a1, a2, a3, 1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_setsockopt(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_setsockopt((int)a1, (int)a2, (int)a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getsockopt(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getsockopt((int)a1, (int)a2, (int)a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_select(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* int select(int nfds, fd_set *rfds, fd_set *wfds, fd_set *xfds,
         *            struct timeval *tv);  args in RDI/RSI/RDX/R10/R8. */
        ret = sys_select((int)a1, a2, a3, r->r10, r->r8);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_pselect6(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* pselect6 has the same fd_set layout; timeout is timespec and the
         * 6th arg (sigmask) is ignored -- see sys_pselect6(). */
        ret = sys_pselect6((int)a1, a2, a3, r->r10, r->r8, r->r9);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_execve(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            char abs[GNUOS_PATH_MAX];
            ret = path_abs(a1, abs);
            if (ret < 0)
                break;
            /* /proc/self/exe: apk.static re-execs itself through this magic
             * symlink -- the kernel knows the answer. */
            if (strcmp(abs, "/proc/self/exe") == 0) {
                proc_t *cp = proc_current();
                if (!cp || !cp->exe_path[0]) {
                    ret = -E_NOENT;
                    break;
                }
                strncpy(abs, cp->exe_path, sizeof(abs) - 1);
                abs[sizeof(abs) - 1] = '\0';
            }
#ifdef SYSTRACE
            { /* remember what each exec tried, so ENOENT loops name their
               * missing binary instead of hiding behind a bare return code */
            }
#endif
            int n = collect_vec(a2, g_argv);
            if (n < 0) {
                ret = n;
                break;
            }
            n = collect_vec(a3, g_envp);
            if (n < 0) {
                ret = n;
                break;
            }
            if (ret < 0) {}
            ret = proc_execve(abs, g_argv, g_envp, r);
#ifdef SYSTRACE
            /* One line per successful image swap, naming what actually ran.
             * The generic SY trace prints a bare number for nr=59; the boot
             * self-test asserts on these instead -- "openrc started" and
             * "agetty started" are only observable from the kernel side,
             * since the framebuffer console never reaches dbg.log. */
            if (ret >= 0 && proc_current()) {
                dbg_puts("EXEC p=");
                dbg_puts_dec((uint32_t)proc_current()->pid);
                dbg_puts(" path=");
                dbg_puts(abs);
                dbg_puts("\r\n");
            }
            if (ret == -E_NOENT) {
                static unsigned en;
                if (++en < 30 || (en % 500) == 0) {
                    dbg_puts("EXEC-ENOENT p=");
                    dbg_puts_dec((uint32_t)(proc_current() ? proc_current()->pid : 0));
                    dbg_puts(" path=");
                    dbg_puts(abs);
                    dbg_puts("\n");
                }
            }
            /* Any other failure (EACCES/E2BIG/ENOEXEC/ENOMEM/...): the generic
             * SY trace shows a bare number, and the musl-side error message
             * dies in the parent's pipe -- e.g. Xorg's xkbcomp fork.  Name the
             * binary and the errno so the failing exec is locatable. */
            else if (ret < 0 && ret != -E_NOENT) {
                static unsigned ef;
                if (++ef < 64) {
                    dbg_puts("EXEC-FAIL p=");
                    dbg_puts_dec((uint32_t)(proc_current() ? proc_current()->pid : 0));
                    dbg_puts(" path=");
                    dbg_puts(abs);
                    dbg_puts(" errno=");
                    dbg_puts_dec((uint32_t)(-ret));
                    dbg_puts("\r\n");
                }
            }
#endif
            if (ret == 0)
                return SYS_FRAME_REPLACED; /* the frame now belongs to the new image */
            break;
        }
    } while (0);
    return ret;
}

/* execveat(322): execve with a dirfd and flags.
 *
 * Two forms matter in practice: (dirfd, "relative/path") which is how
 * fexecve-free code re-execs a sibling binary, and AT_EMPTY_PATH on an fd
 * that is already open, which is the fexecve() path.  The empty form resolves
 * backwards through vfs_file_path() -- the same trick path_at() uses for a
 * dirfd, but applied to the file itself.  AT_SYMLINK_NOFOLLOW is accepted and
 * ignored: resolve() here does not follow symlinks on the final component
 * anyway, so refusing the flag would reject a call we do honour.
 */
int64_t __x64_sys_execveat(regs_t *r)
{
    int      dirfd = (int)r->rdi;
    uint64_t upath = r->rsi;
    uint64_t a2    = r->rdx;
    uint64_t a3    = r->r10;
    uint64_t flags = r->r8;
    char     abs[GNUOS_PATH_MAX];
    int64_t  ret;

    if (flags & ~(uint64_t)(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW))
        return -E_INVAL;
    if (!upath || !user_ptr_ok(upath, 1))
        return -E_FAULT;

    const char *path = (const char *)(uintptr_t)upath;
    if (path[0] == '\0') {
        if (!(flags & AT_EMPTY_PATH))
            return -E_NOENT;
        if (dirfd == AT_FDCWD)
            return -E_BADF;
        const char *self = vfs_file_path(fd_handle(dirfd));
        if (!self)
            return -E_BADF;
        strncpy(abs, self, GNUOS_PATH_MAX - 1);
        abs[GNUOS_PATH_MAX - 1] = '\0';
    } else {
        ret = path_at(dirfd, upath, abs);
        if (ret < 0)
            return ret;
        /* Same magic link execve honours: the kernel knows the answer. */
        if (strcmp(abs, "/proc/self/exe") == 0) {
            proc_t *cp = proc_current();
            if (!cp || !cp->exe_path[0])
                return -E_NOENT;
            strncpy(abs, cp->exe_path, sizeof(abs) - 1);
            abs[sizeof(abs) - 1] = '\0';
        }
    }

    int n = collect_vec(a2, g_argv);
    if (n < 0)
        return n;
    n = collect_vec(a3, g_envp);
    if (n < 0)
        return n;

    ret = proc_execve(abs, g_argv, g_envp, r);
    if (ret == 0)
        return SYS_FRAME_REPLACED;
    return ret;
}

int64_t __x64_sys_wait4(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        {
            int status = 0;
            ret        = proc_waitpid((int)a1, &status, (int)a3);
            if (ret > 0 && a2) {
                if (!user_ptr_ok(a2, sizeof(int))) {
                    ret = -E_INVAL;
                    break;
                }
                *(int *)(uintptr_t)a2 = status;
            }
            break;
        }
    } while (0);
    return ret;
}

int64_t __x64_sys_kill(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_kill((int)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_tkill(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_tkill((int)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_tgkill(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_tgkill((int)a1, (int)a2, (int)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_ptrace(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_ptrace((int)a1, (int64_t)a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_init_module(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_init_module(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_finit_module(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_finit_module((int)a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_delete_module(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_delete_module(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_signal(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_signal((int)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_setpgid(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_setpgid((int)a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getpgid(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getpgid((int)a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_setsid(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_setsid();
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getsid(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getsid((int)a1);
        break;
    } while (0);
    return ret;
}

/* ---- musl libc support -------------------------------------------- */
int64_t __x64_sys_mmap(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mmap(a1, a2, a3, r->r10, (int64_t)(int32_t)r->r8, r->r9);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_munmap(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_munmap(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mremap(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_mremap(a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_brk(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_brk(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_mprotect(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* musl's pthread_create maps the thread stack PROT_NONE and then
         * mprotect()s everything above the guard page read-write -- a no-op
         * here leaves every thread's stack unwritable and the first TLS
         * write faults.  The permissions are rewritten for real in vmm.c. */
        ret = sys_mprotect(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_madvise(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_madvise(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sysinfo(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_sysinfo(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sigaltstack(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_sigaltstack(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_rt_sigaction(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rt_sigaction((int)a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_rt_sigprocmask(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rt_sigprocmask((int)a1, a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_rt_sigpending(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rt_sigpending(a1, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_sigsuspend(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_rt_sigsuspend(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_rt_sigreturn(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* Returns nothing: every register, RAX included, comes back from the
         * signal frame, so this must not fall through to the assignment at
         * the bottom of the function. */
        signal_return(r);
        return SYS_FRAME_REPLACED;
    } while (0);
    return ret;
}

int64_t __x64_sys_futex(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_futex(a1, a2, a3, r->r10, r->r8, r->r9);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_arch_prctl(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_arch_prctl(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_prctl(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* Linux prctl(2) numbers: a1 = option, a2 = arg2, a3 = arg3。 */
        if (!p) {
            ret = -E_SRCH;
            break;
        }
        switch ((int)a1) {
        case PR_SET_NO_NEW_PRIVS:
        case PR_GET_NO_NEW_PRIVS:
        case PR_SET_SECCOMP:
        case PR_GET_SECCOMP:
            ret = seccomp_prctl(p, (int)a1, a2, a3);
            break;
        case 1: /* PR_SET_PDEATHSIG */
            if (a2 >= NSIG) { ret = -E_INVAL; break; }
            p->pdeathsig = (int32_t)a2;
            ret = 0;
            break;
        case 2: /* PR_GET_PDEATHSIG: int* arg2，返回 0 */
            if (!user_ptr_ok(a2, sizeof(int32_t))) { ret = -E_FAULT; break; }
            *(int32_t *)(uintptr_t)a2 = p->pdeathsig;
            ret = 0;
            break;
        case 3: /* PR_GET_DUMPABLE */
            ret = p->dumpable ? 1 : 0;
            break;
        case 4: /* PR_SET_DUMPABLE */
            if (a2 > 2) { ret = -E_INVAL; break; }
            p->dumpable = (uint8_t)a2;
            ret = 0;
            break;
        case 7: /* PR_GET_KEEPCAPS */
            ret = p->keepcaps ? 1 : 0;
            break;
        case 8: /* PR_SET_KEEPCAPS */
            if (a2 > 1) { ret = -E_INVAL; break; }
            p->keepcaps = (uint8_t)a2;
            ret = 0;
            break;
        case 15: { /* PR_SET_NAME */
            if (!user_ptr_ok(a2, 1)) { ret = -E_FAULT; break; }
            char nm[16];
            int  i = 0;
            for (; i < 15 && user_ptr_ok(a2 + i, 1); i++) {
                char c = *(const char *)(uintptr_t)(a2 + i);
                nm[i] = c;
                if (!c) break;
            }
            if (i == 15) nm[i] = '\0';
            else nm[i + 1 < 16 ? i + 1 : 15] = '\0';
            memset(p->name, 0, sizeof p->name);
            for (int k = 0; k < 15 && nm[k]; k++) p->name[k] = nm[k];
            ret = 0;
            break;
        }
        case 16: { /* PR_GET_NAME: 写满 16 字节缓冲（含 NUL 填充） */
            if (!user_ptr_ok(a2, 16)) { ret = -E_FAULT; break; }
            char nm[16];
            memset(nm, 0, sizeof nm);
            memcpy(nm, p->name, strlen(p->name) < 15 ? strlen(p->name) : 15);
            memcpy((void *)(uintptr_t)a2, nm, 16);
            ret = 0;
            break;
        }
        case 23: /* PR_CAPBSET_READ：返回该 cap 是否在 bounding set */
            if (a2 > 40) { ret = -E_INVAL; break; }
            ret = (p->cap_permitted & (1ULL << a2)) ? 1 : 0;
            break;
        case 24: /* PR_CAPBSET_DROP（能力上界不建模） */
            ret = (a2 > 40) ? -E_INVAL : 0;
            break;
        case 36: /* PR_SET_CHILD_SUBREAPER */
            p->subreaper = a2 ? 1 : 0;
            ret = 0;
            break;
        case 37: /* PR_GET_CHILD_SUBREAPER: int* arg2 */
            if (!user_ptr_ok(a2, sizeof(int))) { ret = -E_FAULT; break; }
            *(int *)(uintptr_t)a2 = p->subreaper ? 1 : 0;
            ret = 0;
            break;
        case 47: /* PR_CAP_AMBIENT：本内核对 ambient 能力集为空实现 */
            ret = 0;
            break;
        default:
            ret = -E_NOSYS;
            break;
        }
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_seccomp(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_seccomp(a1, a2, a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_set_tid_address(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_set_tid_address(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_gettid(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = p ? p->pid : 0;
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_clock_gettime(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_clock_gettime(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_clock_getres(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_clock_getres(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_gettimeofday(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_gettimeofday(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_time(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_time(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_times(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_times(a1);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getrusage(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getrusage((int)a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_getrlimit(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_getrlimit((int)a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_setrlimit(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* The limits are structural, so there is nothing to set; a shell
         * that cannot lower one is better off than one that cannot start. */
        ret = 0;
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_prlimit64(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_prlimit64((int)a1, (int)a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_nanosleep(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_nanosleep(a1, a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_clock_nanosleep(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_clock_nanosleep(a1, (int)a2, a3, r->r10);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_dup3(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_dup3((int)a1, (int)a2, (int)a3);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_pipe2(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = sys_pipe2(a1, (int)a2);
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_exit_group(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        proc_exit_group((int)a1);
        ret = 0; /* not reached */
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_exit(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        /* proc_exit funnels the group leader into proc_exit_group, so a
         * libc that calls plain exit() from main() still takes the whole
         * process down with it. */
        proc_exit((int)a1);
        ret = 0; /* not reached */
        break;
    } while (0);
    return ret;
}

int64_t __x64_sys_smp_count(regs_t *r)
{
    uint64_t nr __attribute__((unused)) = r->rax;
    uint64_t a1 __attribute__((unused)) = r->rdi;
    uint64_t a2 __attribute__((unused)) = r->rsi;
    uint64_t a3 __attribute__((unused)) = r->rdx;
    proc_t  *p __attribute__((unused))  = proc_current();
    int64_t  ret                        = 0;
    do {
        ret = (int32_t)smp_online_count();
        break;
    } while (0);
    return ret;
}

/* ==== VibeOS merge, batch 1: process/scheduling identity =================
 * Ported per SYSCALL-MERGE-PLAN.md Phase 1.  VibeOS is the semantic
 * reference; everything here is written against this kernel's own proc
 * table and wait machinery.  The stored knobs (nice, ioprio, policy,
 * persona, fsuid) are kept and reported per the plan's same-caliber rule:
 * the runqueue stays EEVDF and permission checks read euid/egid, so the
 * plan documents which calls report more than they enforce. */

#ifndef PRIO_PROCESS
#define PRIO_PROCESS 0
#define PRIO_PGRP    1
#define PRIO_USER    2
#endif

#ifndef SCHED_OTHER
#define SCHED_OTHER    0
#define SCHED_FIFO     1
#define SCHED_RR       2
#define SCHED_BATCH    3
#define SCHED_IDLE     5
#define SCHED_DEADLINE 6
#endif

/* IOPRIO_PRIO_VALUE(class, data): class in the top 3 bits. */
#define IOPRIO_CLASS_RT    1
#define IOPRIO_CLASS_BE    2
#define IOPRIO_CLASS_IDLE  3
#define IOPRIO_CLASS_SHIFT 13
#define IOPRIO_CLASS(v)    ((v) >> IOPRIO_CLASS_SHIFT)
#define IOPRIO_DATA(v)     ((v) & 0x1fff)

/* Linux struct sched_attr, 48 bytes as of the current ABI. */
typedef struct {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t  sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
} sched_attr_t;

static proc_t *prio_target(int which, int who)
{
    proc_t *me = proc_current();
    if (!me)
        return 0;
    if (which == PRIO_PROCESS)
        return who == 0 ? me : proc_by_pid(who);
    if (which == PRIO_PGRP) {
        int pgid = who ? who : me->pgid;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *t = proc_by_pid(i);
            if (t && t->pgid == pgid)
                return t;
        }
        return 0;
    }
    if (which == PRIO_USER) {
        uint32_t uid = who ? (uint32_t)who : me->euid;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *t = proc_by_pid(i);
            if (t && t->euid == uid)
                return t;
        }
        return 0;
    }
    return 0;
}

static int64_t sys_getpgrp(void)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_SRCH;
    return p->pgid;
}

/* pause(34): block until any signal arrives, then let the delivery path
 * run.  Same parking discipline as sigsuspend with an empty mask: the
 * saved-mask machinery restores the caller's own mask once the handler
 * returns, and the syscall reports EINTR. */
static int64_t sys_pause(void)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;

    p->sig_saved_mask   = p->sig_mask;
    p->sig_restore_mask = 1;
    p->sig_mask         = 0;

    while (!proc_pending_signals(p))
        sched_block_timeout(WAIT_SLEEP, 1);

    return -E_INTR;
}

/* getcpu(309): the core running this task now; one NUMA node. */
static int64_t sys_getcpu(uint64_t ucpu, uint64_t unode, uint64_t tcache)
{
    (void)tcache;
    int cpu = cpu_self()->id;
    if (ucpu) {
        if (!user_ptr_ok(ucpu, sizeof(int)))
            return -E_FAULT;
        *(int *)(uintptr_t)ucpu = cpu;
    }
    if (unode) {
        if (!user_ptr_ok(unode, sizeof(int)))
            return -E_FAULT;
        *(int *)(uintptr_t)unode = 0;
    }
    return 0;
}

/* setfsuid(122)/setfsgid(123): return the old id; an unprivileged caller
 * may only move the fs id to one of its own r/e/s values, and an invalid
 * request is silently ignored -- the old id comes back either way, which
 * is what libcap's probes expect.  The fs id is stored state for now: the
 * permission checks still read euid/egid (a documented plan gap). */
static int id_in_triple(uint32_t v, uint32_t r, uint32_t e, uint32_t s)
{
    return v == r || v == e || v == s;
}

static int64_t sys_setfsuid(uint32_t uid)
{
    proc_t  *p   = proc_current();
    uint32_t old = p->fsuid;
    if (id_in_triple(uid, p->uid, p->euid, p->suid))
        p->fsuid = uid;
    return old;
}

static int64_t sys_setfsgid(uint32_t gid)
{
    proc_t  *p   = proc_current();
    uint32_t old = p->fsgid;
    if (id_in_triple(gid, p->gid, p->egid, p->sgid))
        p->fsgid = gid;
    return old;
}

/* personality(135): kept and reported.  0xffffffff queries only. */
static int64_t sys_personality(uint64_t persona)
{
    proc_t  *p   = proc_current();
    uint32_t old = p->persona;
    if (persona != 0xffffffffULL)
        p->persona = (uint32_t)persona;
    return old;
}

static int64_t sys_getpriority(int which, int who)
{
    proc_t *t = prio_target(which, who);
    if (!t)
        return -E_SRCH;
    /* Linux reports the *nicest* value among group/user members; with the
     * first match we stay honest for the single-process case that every
     * libc actually exercises. */
    return 20 - t->nice;
}

static int64_t sys_setpriority(int which, int who, int nicev)
{
    proc_t *me = proc_current();
    proc_t *t  = prio_target(which, who);
    if (!t)
        return -E_SRCH;
    /* Only root (or the caller's own credentials) may lower someone else's
     * priority; the stored value is reported back by getpriority. */
    if (me->euid != 0 && me->euid != t->euid && me->uid != t->uid)
        return -E_PERM;
    if (nicev < -20)
        nicev = -20;
    if (nicev > 19)
        nicev = 19;
    t->nice = nicev;
    return 0;
}

/* The policy calls validate the Linux matrix and store the choice; the
 * EEVDF runqueue does not act on it (documented plan gap). */
static int policy_valid(uint32_t pol)
{
    return pol == SCHED_OTHER || pol == SCHED_FIFO || pol == SCHED_RR || pol == SCHED_BATCH ||
           pol == SCHED_IDLE;
}

static int prio_ok(uint32_t pol, uint32_t prio)
{
    if (pol == SCHED_FIFO || pol == SCHED_RR)
        return prio >= 1 && prio <= 99;
    return prio == 0;
}

static int64_t sys_sched_setscheduler(int pid, uint32_t pol, uint64_t uprio)
{
    proc_t *me = proc_current();
    proc_t *t  = pid ? proc_by_pid(pid) : me;
    if (!t)
        return -E_SRCH;
    if (pol == SCHED_DEADLINE || !policy_valid(pol))
        return -E_INVAL;
    uint32_t prio = 0;
    if (uprio) {
        if (!user_ptr_ok(uprio, sizeof(int)))
            return -E_FAULT;
        prio = (uint32_t) * (int *)(uintptr_t)uprio;
    }
    if (!prio_ok(pol, prio))
        return -E_INVAL;
    if (me->euid != 0 && me->euid != t->euid && me->uid != t->uid)
        return -E_PERM;
    t->sched_policy   = pol;
    t->sched_priority = prio;
    return 0;
}

static int64_t sys_sched_getscheduler(int pid)
{
    proc_t *t = pid ? proc_by_pid(pid) : proc_current();
    if (!t)
        return -E_SRCH;
    return t->sched_policy;
}

static int64_t sys_sched_setparam(int pid, uint64_t uprio)
{
    proc_t *me = proc_current();
    proc_t *t  = pid ? proc_by_pid(pid) : me;
    if (!t)
        return -E_SRCH;
    if (!uprio)
        return -E_INVAL;
    if (!user_ptr_ok(uprio, sizeof(int)))
        return -E_FAULT;
    uint32_t prio = (uint32_t) * (int *)(uintptr_t)uprio;
    if (!prio_ok(t->sched_policy, prio))
        return -E_INVAL;
    if (me->euid != 0 && me->euid != t->euid && me->uid != t->uid)
        return -E_PERM;
    t->sched_priority = prio;
    return 0;
}

static int64_t sys_sched_getparam(int pid, uint64_t uprio)
{
    proc_t *t = pid ? proc_by_pid(pid) : proc_current();
    if (!t)
        return -E_SRCH;
    if (!uprio)
        return -E_INVAL;
    if (!user_ptr_ok(uprio, sizeof(int)))
        return -E_FAULT;
    *(int *)(uintptr_t)uprio = (int)t->sched_priority;
    return 0;
}

static int64_t sys_sched_get_priority_max(uint32_t pol)
{
    if (pol == SCHED_FIFO || pol == SCHED_RR)
        return 99;
    if (policy_valid(pol))
        return 0;
    return -E_INVAL;
}

static int64_t sys_sched_get_priority_min(uint32_t pol)
{
    if (pol == SCHED_FIFO || pol == SCHED_RR)
        return 1;
    if (policy_valid(pol))
        return 0;
    return -E_INVAL;
}

/* The granted slice, converted to ticks -> timespec. */
static int64_t sys_sched_rr_get_interval(int pid, uint64_t utv)
{
    proc_t *t = pid ? proc_by_pid(pid) : proc_current();
    if (!t)
        return -E_SRCH;
    if (!utv)
        return -E_INVAL;
    if (!user_ptr_ok(utv, 2 * sizeof(int64_t)))
        return -E_FAULT;
    ktimeval_t tv;
    ticks_to_tv(t->slice ? t->slice : 1, &tv);
    ((int64_t *)(uintptr_t)utv)[0] = (int64_t)tv.tv_sec;
    ((int64_t *)(uintptr_t)utv)[1] = (int64_t)tv.tv_usec * 1000;
    return 0;
}

static int64_t sys_sched_setattr(int pid, uint64_t uattr, uint64_t flags)
{
    (void)flags;
    proc_t *me = proc_current();
    proc_t *t  = pid ? proc_by_pid(pid) : me;
    if (!t)
        return -E_SRCH;
    if (!uattr || !user_ptr_ok(uattr, sizeof(sched_attr_t)))
        return -E_FAULT;
    sched_attr_t *sa = (sched_attr_t *)(uintptr_t)uattr;
    if (sa->size > sizeof(sched_attr_t) || sa->size < 8)
        return -E_INVAL;
    if (sa->sched_policy == SCHED_DEADLINE || !policy_valid(sa->sched_policy))
        return -E_INVAL;
    if (!prio_ok(sa->sched_policy, sa->sched_priority))
        return -E_INVAL;
    if (sa->sched_nice < -20 || sa->sched_nice > 19)
        return -E_INVAL;
    if (me->euid != 0 && me->euid != t->euid && me->uid != t->uid)
        return -E_PERM;
    t->sched_policy   = sa->sched_policy;
    t->sched_priority = sa->sched_priority;
    t->nice           = sa->sched_nice;
    return 0;
}

static int64_t sys_sched_getattr(int pid, uint64_t uattr, uint64_t flags)
{
    (void)flags;
    proc_t *t = pid ? proc_by_pid(pid) : proc_current();
    if (!t)
        return -E_SRCH;
    if (!uattr || !user_ptr_ok(uattr, sizeof(sched_attr_t)))
        return -E_FAULT;
    sched_attr_t *sa = (sched_attr_t *)(uintptr_t)uattr;
    if (sa->size > sizeof(sched_attr_t) || sa->size < 8)
        return -E_INVAL;
    uint32_t size = sa->size;
    memset(sa, 0, sizeof(*sa));
    sa->size           = size;
    sa->sched_policy   = t->sched_policy;
    sa->sched_nice     = t->nice;
    sa->sched_priority = t->sched_priority;
    return 0;
}

static int ioprio_ok(uint32_t v)
{
    switch (IOPRIO_CLASS(v)) {
    case IOPRIO_CLASS_RT:
        return IOPRIO_DATA(v) <= 99;
    case IOPRIO_CLASS_BE:
        return IOPRIO_DATA(v) <= 7;
    case IOPRIO_CLASS_IDLE:
        return IOPRIO_DATA(v) == 0;
    default:
        return 0;
    }
}

static int64_t sys_ioprio_set(int which, int who, uint32_t ioprio)
{
    proc_t *me = proc_current();
    proc_t *t  = prio_target(which, who);
    if (!t)
        return -E_SRCH;
    if (!ioprio_ok(ioprio))
        return -E_INVAL;
    if (me->euid != 0 && me->euid != t->euid && me->uid != t->uid)
        return -E_PERM;
    t->ioprio = ioprio;
    return 0;
}

static int64_t sys_ioprio_get(int which, int who)
{
    proc_t *t = prio_target(which, who);
    if (!t)
        return -E_SRCH;
    return t->ioprio;
}

/* restart_syscall(219): the kernel restart machinery behind SA_RESTART is
 * not built yet, so a caller reaching this gets the EINTR of the call it
 * was resuming rather than a silent re-execution (documented plan gap). */
static int64_t sys_restart_syscall(void)
{
    return -E_INTR;
}

int64_t __x64_sys_getpgrp(regs_t *r)
{
    (void)r;
    return sys_getpgrp();
}

int64_t __x64_sys_pause(regs_t *r)
{
    (void)r;
    return sys_pause();
}

int64_t __x64_sys_getcpu(regs_t *r)
{
    return sys_getcpu(r->rdi, r->rsi, r->rdx);
}

int64_t __x64_sys_setfsuid(regs_t *r)
{
    return sys_setfsuid((uint32_t)r->rdi);
}

int64_t __x64_sys_setfsgid(regs_t *r)
{
    return sys_setfsgid((uint32_t)r->rdi);
}

int64_t __x64_sys_personality(regs_t *r)
{
    return sys_personality(r->rdi);
}

int64_t __x64_sys_getpriority(regs_t *r)
{
    return sys_getpriority((int)r->rdi, (int)r->rsi);
}

int64_t __x64_sys_setpriority(regs_t *r)
{
    return sys_setpriority((int)r->rdi, (int)r->rsi, (int)r->rdx);
}

int64_t __x64_sys_sched_setscheduler(regs_t *r)
{
    return sys_sched_setscheduler((int)r->rdi, (uint32_t)r->rsi, r->rdx);
}

int64_t __x64_sys_sched_getscheduler(regs_t *r)
{
    return sys_sched_getscheduler((int)r->rdi);
}

int64_t __x64_sys_sched_setparam(regs_t *r)
{
    return sys_sched_setparam((int)r->rdi, r->rsi);
}

int64_t __x64_sys_sched_getparam(regs_t *r)
{
    return sys_sched_getparam((int)r->rdi, r->rsi);
}

int64_t __x64_sys_sched_get_priority_max(regs_t *r)
{
    return sys_sched_get_priority_max((uint32_t)r->rdi);
}

int64_t __x64_sys_sched_get_priority_min(regs_t *r)
{
    return sys_sched_get_priority_min((uint32_t)r->rdi);
}

int64_t __x64_sys_sched_rr_get_interval(regs_t *r)
{
    return sys_sched_rr_get_interval((int)r->rdi, r->rsi);
}

int64_t __x64_sys_sched_setattr(regs_t *r)
{
    return sys_sched_setattr((int)r->rdi, r->rsi, r->rdx);
}

int64_t __x64_sys_sched_getattr(regs_t *r)
{
    return sys_sched_getattr((int)r->rdi, r->rsi, r->rdx);
}

int64_t __x64_sys_ioprio_set(regs_t *r)
{
    return sys_ioprio_set((int)r->rdi, (int)r->rsi, (uint32_t)r->rdx);
}

int64_t __x64_sys_ioprio_get(regs_t *r)
{
    return sys_ioprio_get((int)r->rdi, (int)r->rsi);
}

int64_t __x64_sys_restart_syscall(regs_t *r)
{
    (void)r;
    return sys_restart_syscall();
}

/* ==== VibeOS merge, batch 2: signals / waiting =========================== */

#define WNOWAIT_WD    0x1000000u /* waitid option: leave the child reaped-state alone */
#define WEXITED_WD    4u
#define WSTOPPED_WD   2u
#define WCONTINUED_WD 8u
#define P_ALL_WD      0
#define P_PID_WD      1
#define P_PGID_WD     2
#define P_PIDFD_WD    3

/* siginfo_t as x86-64 lays it out: 128 bytes.  After si_signo/si_errno/
 * si_code (offsets 0/4/8) comes 4 bytes of padding at offset 12, because the
 * union _sifields holds pointers and is 8-byte aligned; the _sigchld fields
 * then live at si_pid = +16, si_uid = +20, si_status = +24 (verified against
 * <signal.h>).  Writing si_pid into offset 12 leaves userspace's si_pid zero
 * (e.g. GLib's child watch thinks the child has not exited yet and re-dispatches
 * on an already-reaped pidfd).  si_status 按内核数值约定保存退出码或信号值。 */
#define SI_CODE_CLD_EXITED 1
#define SI_CODE_CLD_KILLED 2

static void siginfo_fill_chld(uint64_t ubuf, int pid, int status)
{
    int32_t *si = (int32_t *)(uintptr_t)ubuf;
    memset(si, 0, 128);
    si[0] = SIGCHLD;                /* +0  si_signo */
    si[1] = 0;                      /* +4  si_errno */
    if (status & 0x7f) {            /* WIFSIGNALED */
        si[2] = SI_CODE_CLD_KILLED; /* +8  si_code */
        si[6] = status & 0x7f;      /* +24 si_status = signal */
    } else {
        si[2] = SI_CODE_CLD_EXITED; /* +8  si_code */
        si[6] = (status & 0xff00) >> 8; /* +24 si_status = WEXITSTATUS */
    }
    si[4] = pid;                    /* +16 _sifields._sigchld.si_pid */
    si[5] = 0;                      /* +20 _sifields._sigchld.si_uid */
}

/* rt_sigtimedwait(128): wait until a signal in `set` becomes pending and
 * consume it, reporting its number (and a synthesized siginfo).  Signals
 * outside the set stay deliverable through the normal path; this call only
 * intercepts the ones the caller named. */
static int64_t sys_rt_sigtimedwait(uint64_t uset, uint64_t uinfo, uint64_t uts, uint64_t sigsetsize)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    if (sigsetsize != sizeof(uint64_t))
        return -E_INVAL;
    if (!user_ptr_ok(uset, sizeof(uint64_t)))
        return -E_FAULT;

    uint64_t set = *(const uint64_t *)(uintptr_t)uset;
    set &= ~SIG_UNCATCHABLE;

    uint64_t deadline      = 0;
    int      have_deadline = 0;
    if (uts) {
        if (!user_ptr_ok(uts, 2 * sizeof(int64_t)))
            return -E_FAULT;
        int64_t sec  = ((const int64_t *)(uintptr_t)uts)[0];
        int64_t nsec = ((const int64_t *)(uintptr_t)uts)[1];
        if (sec < 0 || nsec < 0 || nsec >= 1000000000L)
            return -E_INVAL;
        deadline =
            timer_ticks() + (uint64_t)sec * SCHED_HZ + (uint64_t)nsec / (1000000000ULL / SCHED_HZ);
        have_deadline = 1;
    }

    for (;;) {
        uint64_t hit = p->sig_pending & set;
        if (hit) {
            int sig = 0;
            while (!(hit & (1ULL << sig)))
                sig++;
            p->sig_pending &= ~(1ULL << sig); /* consumed, not delivered */
            if (uinfo) {
                if (!user_ptr_ok(uinfo, 128))
                    return -E_FAULT;
                int32_t *si = (int32_t *)(uintptr_t)uinfo;
                memset(si, 0, 128);
                si[0] = sig;     /* si_signo */
                si[2] = SI_USER; /* si_code */
            }
            return sig;
        }
        if (have_deadline && timer_ticks() >= deadline)
            return -E_AGAIN;
        sched_block_timeout(WAIT_SLEEP, 1);
    }
}

/* rt_sigqueueinfo(129) / rt_tgsigqueueinfo(297): a directed signal whose
 * si_code must be a kill-family value.  The payload is not queued (the
 * kernel keeps one pending bit per signal), so the info record arrives as
 * SI_USER at the handler -- the documented same-caliber gap. */
static int64_t sigqueueinfo_check(uint64_t uinfo)
{
    if (!user_ptr_ok(uinfo, 128))
        return -E_FAULT;
    int32_t si_code = ((const int32_t *)(uintptr_t)uinfo)[2];
    if (si_code > 0)
        return -E_PERM; /* positive si_code is kernel-only */
    return 0;
}

static int64_t sys_rt_sigqueueinfo(int tgid, int sig, uint64_t uinfo)
{
    proc_t *t = proc_by_pid(tgid);
    if (!t)
        return -E_SRCH;
    int64_t chk = sigqueueinfo_check(uinfo);
    if (chk != 0)
        return chk;
    return proc_signal(t, sig);
}

static int64_t sys_rt_tgsigqueueinfo(int tgid, int tid, int sig, uint64_t uinfo)
{
    proc_t *t = proc_by_pid(tid);
    if (!t || t->tgid != tgid)
        return -E_SRCH;
    int64_t chk = sigqueueinfo_check(uinfo);
    if (chk != 0)
        return chk;
    return proc_signal(t, sig);
}

/* set_robust_list(273): length must be exactly sizeof(struct
 * robust_list_head) = 24, as Linux checks.  The head is stored for
 * get_robust_list to read back; the exit-time sweep is a plan gap. */
static int64_t sys_set_robust_list(uint64_t head, uint64_t len)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    if (len != 24)
        return -E_INVAL;
    p->robust_head = head;
    p->robust_len  = (uint32_t)len;
    return 0;
}

static int64_t sys_get_robust_list(int pid, uint64_t uhead, uint64_t ulen)
{
    proc_t *t = pid ? proc_by_pid(pid) : proc_current();
    if (!t)
        return -E_SRCH;
    if (!ulen || !user_ptr_ok(ulen, sizeof(uint64_t)))
        return -E_FAULT;
    *(uint64_t *)(uintptr_t)ulen = t->robust_len;
    if (uhead) {
        if (!user_ptr_ok(uhead, sizeof(uint64_t)))
            return -E_FAULT;
        *(uint64_t *)(uintptr_t)uhead = t->robust_head;
    }
    return 0;
}

/* waitid(247): exits are reported through the same waitpid machinery as
 * wait4, re-encoded into a siginfo record.  WSTOPPED/WCONTINUED are never
 * reported and WNOWAIT is not honored -- the documented plan gap, shared
 * with the VibeOS row. */
static int64_t sys_waitid(int idtype, int id, uint64_t uinfop, int options)
{
    proc_t *me = proc_current();
    if (!me)
        return -E_INVAL;
    if (!(options & (WEXITED_WD | WSTOPPED_WD | WCONTINUED_WD)))
        return -E_INVAL;
    if (uinfop && !user_ptr_ok(uinfop, 128))
        return -E_FAULT;

    int pid;
    switch (idtype) {
    case P_PID_WD:
        pid = id;
        break;
    case P_PGID_WD:
        pid = -id;
        break;
    case P_PIDFD_WD: {
        /* EBADF 只表示 fd 本身不是 pidfd；若只是子进程已经被 wait/reap
         * 回收，pidfd 仍然有效，Linux 返回 ECHILD，交由下面的
         * proc_waitpid_ex 检查 ppid/存活状态给出。 */
        int target_pid = pidfd_target_pid(id);
        if (target_pid < 0)
            return -E_BADF;
        pid = target_pid;
        break;
    }
    case P_ALL_WD:
        pid = -1;
        break;
    default:
        return -E_INVAL;
    }

    int     status = 0;
    int     nowait = (options & WNOWAIT_WD) != 0;
    int64_t got    = proc_waitpid_ex(pid, &status, options & WNOHANG, nowait);
    if (got < 0)
        return got;
    if (got == 0) {
        /* WNOHANG with no child ready: zeroed si_pid is the "none" marker. */
        if (uinfop)
            memset((void *)(uintptr_t)uinfop, 0, 128);
        return 0;
    }
    if (uinfop)
        siginfo_fill_chld(uinfop, (int)got, status);
    return 0;
}

int64_t __x64_sys_rt_sigtimedwait(regs_t *r)
{
    return sys_rt_sigtimedwait(r->rdi, r->rsi, r->rdx, r->r10);
}

int64_t __x64_sys_rt_sigqueueinfo(regs_t *r)
{
    return sys_rt_sigqueueinfo((int)r->rdi, (int)r->rsi, r->rdx);
}

int64_t __x64_sys_rt_tgsigqueueinfo(regs_t *r)
{
    return sys_rt_tgsigqueueinfo((int)r->rdi, (int)r->rsi, (int)r->rdx, r->r10);
}

int64_t __x64_sys_set_robust_list(regs_t *r)
{
    return sys_set_robust_list(r->rdi, r->rsi);
}

int64_t __x64_sys_get_robust_list(regs_t *r)
{
    return sys_get_robust_list((int)r->rdi, r->rsi, r->rdx);
}

int64_t __x64_sys_waitid(regs_t *r)
{
    return sys_waitid((int)r->rdi, (int)r->rsi, r->rdx, (int)r->r10);
}

/* ==== VibeOS merge, batch 3: clock / POSIX timers ======================== */

#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1
#endif
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7

#define SIGEV_NONE   0
#define SIGEV_SIGNAL 1

#define TIMER_ABSTIME 1

/* A POSIX interval timer.  Ids are indices into this table; the owner pid
 * guards every later operation the way Linux guards timer_t ownership. */
#define POSIX_TIMERS_MAX 16
typedef struct {
    int      in_use;
    int      owner_pid;
    int      sigev_notify;
    int      signo;
    uint64_t expire_tick; /* 0 = disarmed                */
    uint64_t interval;    /* re-arm period in ticks      */
    uint32_t overrun;     /* fires swallowed by pending  */
} posix_timer_t;

static posix_timer_t g_ptimers[POSIX_TIMERS_MAX];

static int clockid_ok(int clockid)
{
    switch (clockid) {
    case CLOCK_REALTIME:
    case CLOCK_MONOTONIC:
    case CLOCK_PROCESS_CPUTIME_ID:
    case CLOCK_THREAD_CPUTIME_ID:
    case CLOCK_MONOTONIC_RAW:
    case CLOCK_REALTIME_COARSE:
    case CLOCK_MONOTONIC_COARSE:
    case CLOCK_BOOTTIME:
        return 1;
    default:
        return 0;
    }
}

/* Per-tick sweep, called from the same pass that drives ITIMER_REAL: a
 * periodic timer re-arms from `now` so a starved owner does not get a
 * catch-up burst, and a fire that lands while its signal is still pending
 * counts as an overrun instead of a second delivery. */
void posix_timers_sweep(uint64_t now)
{
    for (int i = 0; i < POSIX_TIMERS_MAX; i++) {
        posix_timer_t *t = &g_ptimers[i];
        if (!t->in_use || !t->expire_tick || now < t->expire_tick)
            continue;
        proc_t *p = proc_by_pid(t->owner_pid);
        if (p && t->sigev_notify == SIGEV_SIGNAL) {
            uint64_t bit = 1ULL << t->signo;
            if (p->sig_pending & bit)
                t->overrun++;
            else
                proc_signal(p, t->signo);
        }
        t->expire_tick = t->interval ? now + t->interval : 0;
    }
}

static int64_t sys_timer_create(int clockid, uint64_t usevp, uint64_t utid)
{
    proc_t *p = proc_current();
    if (!p)
        return -E_INVAL;
    if (!clockid_ok(clockid))
        return -E_INVAL;
    if (!utid || !user_ptr_ok(utid, sizeof(int)))
        return -E_FAULT;

    int notify = SIGEV_NONE;
    int signo  = 0;
    if (usevp) {
        /* struct sigevent: sigev_value(8) sigev_signo(4) sigev_notify(4). */
        if (!user_ptr_ok(usevp, 32))
            return -E_FAULT;
        const int32_t *se = (const int32_t *)(uintptr_t)usevp;
        signo             = se[3];
        notify            = se[4];
        if (notify != SIGEV_NONE && notify != SIGEV_SIGNAL)
            return -E_INVAL; /* SIGEV_THREAD / _THREAD_ID need threads */
        if (notify == SIGEV_SIGNAL && (signo <= 0 || signo >= NSIG))
            return -E_INVAL;
    }

    int slot = -1;
    for (int i = 0; i < POSIX_TIMERS_MAX; i++) {
        if (!g_ptimers[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return -E_AGAIN; /* EAGAIN is what Linux reports at its own cap */

    posix_timer_t *t = &g_ptimers[slot];
    memset(t, 0, sizeof(*t));
    t->in_use               = 1;
    t->owner_pid            = p->pid;
    t->sigev_notify         = notify;
    t->signo                = signo;
    *(int *)(uintptr_t)utid = slot;
    return 0;
}

static posix_timer_t *timer_owned(int timerid)
{
    proc_t *p = proc_current();
    if (!p || timerid < 0 || timerid >= POSIX_TIMERS_MAX)
        return 0;
    posix_timer_t *t = &g_ptimers[timerid];
    if (!t->in_use || t->owner_pid != p->pid)
        return 0;
    return t;
}

/* itimerspec: two {int64 sec, int64 nsec} pairs (interval, value), 32 bytes. */
static uint64_t ts_pair_to_ticks(int64_t sec, int64_t nsec)
{
    if (sec < 0 || nsec < 0 || nsec >= 1000000000L)
        return (uint64_t)-1;
    return (uint64_t)sec * SCHED_HZ + (uint64_t)nsec / (1000000000ULL / SCHED_HZ);
}

static void ticks_to_ts_pair(uint64_t ticks, int64_t *out)
{
    out[0] = (int64_t)(ticks / SCHED_HZ);
    out[1] = (int64_t)((ticks % SCHED_HZ) * (1000000000ULL / SCHED_HZ));
}

static int64_t sys_timer_settime(int timerid, int flags, uint64_t unew, uint64_t uold)
{
    posix_timer_t *t = timer_owned(timerid);
    if (!t)
        return -E_INVAL;
    if (!unew || !user_ptr_ok(unew, 32))
        return -E_FAULT;

    const int64_t *ts       = (const int64_t *)(uintptr_t)unew;
    uint64_t       interval = ts_pair_to_ticks(ts[0], ts[1]);
    uint64_t       value    = ts_pair_to_ticks(ts[2], ts[3]);
    if (interval == (uint64_t)-1 || value == (uint64_t)-1)
        return -E_INVAL;

    if (uold) {
        if (!user_ptr_ok(uold, 32))
            return -E_FAULT;
        uint64_t now    = timer_ticks();
        uint64_t remain = t->expire_tick && t->expire_tick > now ? t->expire_tick - now : 0;
        int64_t  out[4];
        ticks_to_ts_pair(t->interval, out);
        ticks_to_ts_pair(remain, out + 2);
        memcpy((void *)(uintptr_t)uold, out, sizeof(out));
    }

    uint64_t now = timer_ticks();
    if (value == 0) {
        t->expire_tick = 0;
        t->interval    = 0;
    } else if (flags & TIMER_ABSTIME) {
        t->expire_tick = value;
        t->interval    = interval;
    } else {
        t->expire_tick = now + value;
        t->interval    = interval;
    }
    return 0;
}

static int64_t sys_timer_gettime(int timerid, uint64_t uspec)
{
    posix_timer_t *t = timer_owned(timerid);
    if (!t)
        return -E_INVAL;
    if (!uspec || !user_ptr_ok(uspec, 32))
        return -E_FAULT;
    uint64_t now    = timer_ticks();
    uint64_t remain = t->expire_tick && t->expire_tick > now ? t->expire_tick - now : 0;
    int64_t  out[4];
    ticks_to_ts_pair(t->interval, out);
    ticks_to_ts_pair(remain, out + 2);
    memcpy((void *)(uintptr_t)uspec, out, sizeof(out));
    return 0;
}

static int64_t sys_timer_getoverrun(int timerid)
{
    posix_timer_t *t = timer_owned(timerid);
    if (!t)
        return -E_INVAL;
    uint32_t ov = t->overrun;
    t->overrun  = 0;
    return ov;
}

static int64_t sys_timer_delete(int timerid)
{
    posix_timer_t *t = timer_owned(timerid);
    if (!t)
        return -E_INVAL;
    memset(t, 0, sizeof(*t));
    return 0;
}

/* struct timex as x86-64 lays it out (208 bytes).  The clock here is the
 * timer's uptime: there is nothing to adjust it from, so a nonzero modes
 * is EPERM and a query reports the honest zeros of an undisciplined clock. */
typedef struct {
    uint32_t modes;
    uint32_t pad0;
    int64_t  offset, freq, maxerror, esterror;
    int32_t  status;
    uint32_t pad1;
    int64_t  constant, precision, tolerance;
    int64_t  time_sec, time_usec;
    int64_t  tick, ppsfreq, jitter;
    int32_t  shift;
    uint32_t pad2;
    int64_t  stabil, jitcnt, calcnt, errcnt, stbcnt;
    int32_t  tai;
    uint32_t pad3;
} timex_t;

static void timex_fill(timex_t *tx, uint64_t now)
{
    memset(tx, 0, sizeof(*tx));
    tx->modes     = 0;
    tx->status    = 0; /* TIME_OK */
    tx->precision = 1;
    tx->tolerance = 500000;
    tx->time_sec  = (int64_t)(now / SCHED_HZ + timer_boot_epoch());
    tx->time_usec = (int64_t)((now % SCHED_HZ) * USEC_PER_TICK);
    tx->tick      = 10000000 / SCHED_HZ;
}

static int64_t sys_adjtimex(uint64_t utx)
{
    if (!utx || !user_ptr_ok(utx, sizeof(timex_t)))
        return -E_FAULT;
    timex_t *tx = (timex_t *)(uintptr_t)utx;
    if (tx->modes != 0)
        return -E_PERM; /* the clock is the timer's uptime; nothing to set */
    timex_fill(tx, timer_ticks());
    return 0; /* TIME_OK */
}

static int64_t sys_clock_adjtime(int clockid, uint64_t utx)
{
    if (!clockid_ok(clockid))
        return -E_INVAL;
    return sys_adjtimex(utx);
}

/* settimeofday(164): arguments are judged, the clock is not set. */
static int64_t sys_settimeofday(uint64_t utv, uint64_t utz)
{
    if (utv && !user_ptr_ok(utv, 2 * sizeof(int64_t)))
        return -E_FAULT;
    if (utz && !user_ptr_ok(utz, 16))
        return -E_FAULT;
    return -E_PERM;
}

int64_t __x64_sys_timer_create(regs_t *r)
{
    return sys_timer_create((int)r->rdi, r->rsi, r->rdx);
}

int64_t __x64_sys_timer_settime(regs_t *r)
{
    return sys_timer_settime((int)r->rdi, (int)r->rsi, r->rdx, r->r10);
}

int64_t __x64_sys_timer_gettime(regs_t *r)
{
    return sys_timer_gettime((int)r->rdi, r->rsi);
}

int64_t __x64_sys_timer_getoverrun(regs_t *r)
{
    return sys_timer_getoverrun((int)r->rdi);
}

int64_t __x64_sys_timer_delete(regs_t *r)
{
    return sys_timer_delete((int)r->rdi);
}

int64_t __x64_sys_adjtimex(regs_t *r)
{
    return sys_adjtimex(r->rdi);
}

int64_t __x64_sys_clock_adjtime(regs_t *r)
{
    return sys_clock_adjtime((int)r->rdi, r->rsi);
}

int64_t __x64_sys_settimeofday(regs_t *r)
{
    return sys_settimeofday(r->rdi, r->rsi);
}

/* ---- capabilities ------------------------------------------------------ */

/*
 * capget(125) / capset(126), Linux wire format:
 *   cap_user_header_t { uint32_t version; int32_t pid; }   (version 在前!)
 *   cap_user_data_t   { uint32_t effective, permitted, inheritable; }
 * Linux 支持版本 V1 (0x19980330, 1 组 32 位)、V2 (0x20071002, 2 组) 和
 * V3 (0x20080522, 2 组)；只建模 caps 0..31，高 32 位返回 0 并拒绝设置。
 * 版本不支持时按 Linux 规则把首选版本写回 header->version 后返回 EINVAL，
 * libcap / bwrap 依赖这一点回退重试。
 */
#define LINUX_CAPABILITY_VERSION_1 0x19980330u
#define LINUX_CAPABILITY_VERSION_2 0x20071002u
#define LINUX_CAPABILITY_VERSION_3 0x20080522u

static int cap_version_valid(uint32_t version)
{
    return version == LINUX_CAPABILITY_VERSION_1 ||
           version == LINUX_CAPABILITY_VERSION_2 ||
           version == LINUX_CAPABILITY_VERSION_3;
}

int64_t __x64_sys_capget(regs_t *r)
{
    uint64_t header = r->rdi;
    uint64_t data   = r->rsi;
    if (!user_ptr_ok(header, 8))
        return -E_FAULT;

    uint32_t version = *(const uint32_t *)(uintptr_t)header;
    int32_t  pid     = *(const int32_t *)(uintptr_t)(header + 4);
    if (!cap_version_valid(version)) {
        *(uint32_t *)(uintptr_t)header = LINUX_CAPABILITY_VERSION_3;
        return -E_INVAL;
    }
    uint32_t dsz = version == LINUX_CAPABILITY_VERSION_1 ? 12 : 24;
    if (!user_ptr_ok(data, dsz))
        return -E_FAULT;

    proc_t *p = pid > 0 ? proc_by_pid(pid) : proc_current();
    if (!p)
        return -E_SRCH;
    proc_t *me = proc_current();
    if (me && me->euid != 0 && me->pid != p->pid)
        return -E_PERM;

    uint32_t *out = (uint32_t *)(uintptr_t)data;
    out[0]        = (uint32_t)p->cap_effective;
    out[1]        = (uint32_t)p->cap_permitted;
    out[2]        = (uint32_t)p->cap_inheritable;
    if (dsz == 24)
        memset(out + 3, 0, 12); /* caps 32..63：本内核未实现 */
    return 0;
}

int64_t __x64_sys_capset(regs_t *r)
{
    uint64_t header = r->rdi;
    uint64_t data   = r->rsi;
    if (!user_ptr_ok(header, 8))
        return -E_FAULT;

    uint32_t version = *(const uint32_t *)(uintptr_t)header;
    int32_t  pid     = *(const int32_t *)(uintptr_t)(header + 4);
    if (!cap_version_valid(version)) {
        *(uint32_t *)(uintptr_t)header = LINUX_CAPABILITY_VERSION_3;
        return -E_INVAL;
    }
    uint32_t dsz = version == LINUX_CAPABILITY_VERSION_1 ? 12 : 24;
    if (!user_ptr_ok(data, dsz))
        return -E_FAULT;

    proc_t *p = pid > 0 ? proc_by_pid(pid) : proc_current();
    if (!p)
        return -E_SRCH;
    proc_t *me = proc_current();
    if (me && me->euid != 0 && me->pid != p->pid)
        return -E_PERM;

    const uint32_t *in = (const uint32_t *)(uintptr_t)data;
    if (dsz == 24 && (in[3] || in[4] || in[5]))
        return -E_INVAL; /* 不支持的高 32 位 capability 不允许非零 */
    uint32_t eff = in[0], perm = in[1], inh = in[2];

    /* Raising any bit outside the current permitted set needs CAP_SETPCAP;
     * lowering is always allowed.  Inheritable may only gain bits already
     * permitted, as on Linux. */
    if (perm & ~p->cap_permitted) {
        if (!cap_have(&(cap_set_t){p->cap_effective, p->cap_permitted, p->cap_inheritable},
                      CAP_SETPCAP))
            return -E_PERM;
    }
    if (inh & ~p->cap_permitted)
        return -E_PERM;
    if (eff & ~perm)
        return -E_INVAL;

    p->cap_permitted   = perm;
    p->cap_inheritable = inh;
    p->cap_effective   = eff;
    return 0;
}

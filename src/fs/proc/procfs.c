/* SPDX-License-Identifier: GPL-2.0 */
/*
 * procfs.c — /proc, generated on read. (GPLv2)
 *
 * There is no state here at all: opening a file under /proc records which
 * generator to call, and each read() re-renders that generator's output into
 * a scratch buffer and returns the requested slice.  That costs a full render
 * per read, which for files measured in hundreds of bytes is free, and it
 * removes every question about cache invalidation -- a reader cannot see a
 * stale interface counter because nothing is ever kept.
 *
 * The one thing worth being careful about is the *format*.  BusyBox parses
 * these files with sscanf against Linux's exact layout: ifconfig skips two
 * header lines in /proc/net/dev and then splits on ':', route(8) expects
 * eleven tab-separated columns with addresses as little-endian hex.  Getting
 * a column count wrong produces confident nonsense rather than an error, so
 * the layouts below are copied from Linux and not improvised.
 */
#include <stdint.h>

#include <gnos/procfs.h>
#include <gnos/kernfs.h>
#include <gnos/sysnum.h> /* DT_DIR / DT_REG, the getdents64 file types */
#include <gnos/kstring.h>
#include <gnos/net.h>
#include <gnos/pmm.h>
#include <gnos/vmm.h> /* addrspace_t / VM_* / USER_STACK_TOP for /proc/self/maps */
#include <gnos/timer.h>
#include <gnos/vfs.h>
#include <gnos/proc.h>
#include <gnos/capabilities.h>
#include <gnos/cgroup.h>
#include <gnos/subsys.h>
#include <gnos/module.h>
#include <gnos/idt.h> /* irqstat_snapshot, MSI_VECTOR_BASE */
#include <gnos/slab.h>
#include <gnos/sock.h>  /* sock_udpinfo_next */
#include <gnos/unix.h>  /* unix_info_next for /proc/net/unix */
#include <gnos/cpuid.h> /* real CPUID data for /proc/cpuinfo */

/* One render never exceeds this; /proc/net/dev with two interfaces is the
 * largest and comes to a few hundred bytes. */
/* /proc/cpuinfo now renders real CPUID data (vendor, brand string, a decoded
 * flag list) once per online CPU, which is larger than the old fixed report. */
#define PROC_BUF 8192

/* ---- a tiny append-only string builder -------------------------------- */
/* The kernel has no snprintf, and /proc is the only place that needs one.
 * `pos` is allowed to run past `cap`: it then stops writing but keeps
 * counting, so a truncated render still reports the length it wanted. */
typedef struct {
    char    *buf;
    uint32_t cap;
    uint32_t pos;
} sbuf_t;

static void sb_char(sbuf_t *s, char c)
{
    if (s->pos < s->cap)
        s->buf[s->pos] = c;
    s->pos++;
}

static void sb_str(sbuf_t *s, const char *str)
{
    while (*str)
        sb_char(s, *str++);
}

/* Decimal, optionally right-aligned in `width` columns.  Alignment matters:
 * /proc/net/dev is a fixed-column table and ifconfig's parser walks past the
 * interface name by column, not by token. */
static void sb_dec(sbuf_t *s, uint64_t v, int width)
{
    char tmp[24];
    int  n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    for (int i = n; i < width; i++)
        sb_char(s, ' ');
    while (n--)
        sb_char(s, tmp[n]);
}

/* Zero-padded lower-case hex, exactly `digits` wide. */
static void sb_hex(sbuf_t *s, uint64_t v, int digits, int upper)
{
    const char *d = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--)
        sb_char(s, d[(v >> (i * 4)) & 0xF]);
}

/*
 * An IPv4 address the way Linux writes it into /proc/net/route: the __be32 as
 * it sits in memory, printed as a little-endian u32.  So 10.0.2.2, whose
 * bytes are 0a 00 02 02, comes out "0202000A".  Our addresses are kept in
 * host order, hence the byte swap.
 */
static void sb_route_addr(sbuf_t *s, uint32_t host_ip)
{
    uint32_t le = ((host_ip & 0xFF) << 24) | ((host_ip & 0xFF00) << 8) | ((host_ip >> 8) & 0xFF00) |
                  ((host_ip >> 24) & 0xFF);
    sb_hex(s, le, 8, 1);
}

/* ---- the generators ---------------------------------------------------- */
static void gen_net_dev(sbuf_t *s)
{
    sb_str(s,
           "Inter-|   Receive                                                |"
           "  Transmit\n");
    sb_str(s,
           " face |bytes    packets errs drop fifo frame compressed multicast|"
           "bytes    packets errs drop fifo colls carrier compressed\n");

    for (int i = 0; i < NET_IF_MAX; i++) {
        netif_t *n = net_if(i);
        if (!n || !n->name[0])
            continue;

        /* Linux right-aligns the name in six columns and follows it with the
         * colon ifconfig splits on. */
        uint32_t len = (uint32_t)strlen(n->name);
        for (uint32_t p = len; p < 6; p++)
            sb_char(s, ' ');
        sb_str(s, n->name);
        sb_char(s, ':');

        sb_dec(s, n->rx_bytes, 8);
        sb_dec(s, n->rx_packets, 8);
        sb_dec(s, 0, 5); /* errs */
        sb_dec(s, n->rx_dropped, 5);
        sb_str(s, "    0     0          0         0"); /* fifo..multicast */
        sb_dec(s, n->tx_bytes, 9);
        sb_dec(s, n->tx_packets, 8);
        sb_dec(s, 0, 5); /* errs */
        sb_dec(s, n->tx_dropped, 5);
        sb_str(s, "    0     0       0          0\n"); /* fifo..compressed */
    }
}

static void gen_net_route(sbuf_t *s)
{
    sb_str(s,
           "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask"
           "\t\tMTU\tWindow\tIRTT\n");

    for (int i = 0; i < NET_IF_MAX; i++) {
        netif_t *n = net_if(i);
        if (!n || !n->up || !n->name[0])
            continue;

        /* The on-link route for the interface's own subnet.  Flags 0x0001 is
         * RTF_UP; the gateway column is 0 because there is not one. */
        sb_str(s, n->name);
        sb_char(s, '\t');
        sb_route_addr(s, n->ip & n->netmask);
        sb_char(s, '\t');
        sb_route_addr(s, 0);
        sb_str(s, "\t0001\t0\t0\t0\t");
        sb_route_addr(s, n->netmask);
        sb_str(s, "\t0\t0\t0\n");

        /* ...and the default route through the gateway, if it has one.
         * 0x0003 is RTF_UP|RTF_GATEWAY. */
        if (n->gateway) {
            sb_str(s, n->name);
            sb_char(s, '\t');
            sb_route_addr(s, 0);
            sb_char(s, '\t');
            sb_route_addr(s, n->gateway);
            sb_str(s, "\t0003\t0\t0\t0\t");
            sb_route_addr(s, 0);
            sb_str(s, "\t0\t0\t0\n");
        }
    }
}

/* The resolver's view of the world.  musl reads /etc/resolv.conf itself, so
 * this exists for the programs that print "which addresses do I have". */
static void gen_net_if_inet6(sbuf_t *s)
{
    (void)s; /* no IPv6: the file exists but is empty */
}

static void gen_uptime(sbuf_t *s)
{
    uint64_t ticks = timer_ticks(); /* 100 Hz, so ticks are centiseconds */
    sb_dec(s, ticks / 100, 0);
    sb_char(s, '.');
    sb_dec(s, (ticks % 100) / 10, 0);
    sb_dec(s, ticks % 10, 0);
    /* Second field is idle time summed over CPUs.  We do not account for it,
     * and repeating uptime would be a lie, so it reads as zero. */
    sb_str(s, " 0.00\n");
}

/* /proc/stat: the aggregate "cpu " line plus one "cpu N" line per core, in
 * Linux's exact column layout: user nice system idle iowait irq softirq
 * steal guest guest_nice, all in USER_HZ ticks.  systemd's procfs_cpu_get_usage
 * parses the first line with sscanf("%lu %lu %lu %*u %*u %lu %lu %*u %lu %lu")
 * and only insists on the first five fields.  GNOS charges the timer tick into
 * user/system per core by the ring it landed in (see timer.c) and tracks no
 * idle split -- the idle loop's ticks land in ring 0 and so count as system
 * time, which over-states "busy" by the idle share.  That is the honest cost
 * of not tracking idle; the alternative (reading scheduler state from the tick
 * path) wedged the boot.  iowait/irq/softirq/steal/guest/guest_nice read zero
 * rather than being omitted -- a missing column would shift every field after
 * it and parse as garbage. */
static void gen_stat(sbuf_t *s)
{
    extern int g_ncpus;
    int n = (g_ncpus > 0) ? g_ncpus : 1;

    /* Aggregate line: sum of every core's two buckets. */
    uint64_t user = 0, system = 0;
    for (int i = 0; i < n; i++) {
        uint64_t u, sy;
        cpu_tick_buckets(i, &u, &sy);
        user   += u;
        system += sy;
    }
    sb_str(s, "cpu ");
    sb_dec(s, user, 0);   sb_char(s, ' ');
    sb_dec(s, 0, 0);     sb_char(s, ' ');   /* nice: never tracked */
    sb_dec(s, system, 0); sb_char(s, ' ');
    sb_dec(s, 0, 0);     sb_char(s, ' ');   /* idle: folded into system */
    /* iowait irq softirq: GNOS has no split for these; zero is honest. */
    sb_str(s, "0 0 0 ");
    /* steal guest guest_nice: zero. */
    sb_str(s, "0 0 0\n");

    /* Per-CPU lines. */
    for (int i = 0; i < n; i++) {
        uint64_t u, sy;
        cpu_tick_buckets(i, &u, &sy);
        sb_str(s, "cpu");
        sb_dec(s, (uint64_t)i, 0);
        sb_char(s, ' ');
        sb_dec(s, u, 0);   sb_char(s, ' ');
        sb_dec(s, 0, 0);   sb_char(s, ' ');   /* nice */
        sb_dec(s, sy, 0);  sb_char(s, ' ');
        sb_dec(s, 0, 0);   sb_char(s, ' ');   /* idle: folded into system */
        sb_str(s, "0 0 0 0 0 0\n");
    }

    /* The page/intr ctxt lines every reader (and `vmstat`) expects.  GNOS
     * does not count context switches or page faults per second, so they
     * read zero -- present so a line-counting parser does not mis-align. */
    sb_str(s, "procs_running 1\n");
    sb_str(s, "procs_blocked 0\n");
    sb_str(s, "softirq 0 0 0 0 0 0 0 0 0 0\n");
}

static void gen_meminfo(sbuf_t *s)
{
    uint64_t total_kb = pmm_total_frames() * 4;
    uint64_t free_kb  = pmm_free_frames() * 4;

    sb_str(s, "MemTotal:       ");
    sb_dec(s, total_kb, 8);
    sb_str(s, " kB\nMemFree:        ");
    sb_dec(s, free_kb, 8);
    sb_str(s, " kB\nMemAvailable:   ");
    sb_dec(s, free_kb, 8);
    sb_str(s,
           " kB\nBuffers:               0 kB\nCached:                0 kB\n"
           "SwapTotal:             0 kB\nSwapFree:              0 kB\n");
}

static void gen_version(sbuf_t *s)
{
    sb_str(s, "GNOS version 0.1 (x86_64)\n");
}

/* The boot command line captured by kernel.c from the Limine cmdline tag. */
extern char g_boot_cmdline[];

static void gen_cmdline(sbuf_t *s)
{
    sb_str(s, g_boot_cmdline);
    sb_str(s, "\n");
}

static void gen_filesystems(sbuf_t *s)
{
    sb_str(s, "\text2\nnodev\tproc\nnodev\tdevtmpfs\n"
             "nodev\tsysfs\nnodev\tcgroup2\nnodev\tdebugfs\n"
             "nodev\tsecurityfs\nnodev\tsmackfs\nnodev\tpstore\n"
             "nodev\tbpf\nnodev\tdevpts\n");
}

/* /proc/mounts and /proc/self/mounts are the same table.  An init system
 * reads this to decide whether it still has to mount /proc. */
static void gen_mounts(sbuf_t *s)
{
    sb_str(s, "/dev/root / ext2 rw,relatime 0 0\n");
    /* The tmpfs instances mount(2) attached at run time.  These have to show
     * up here and not only in the kernel's own table: `mount -a` skips a
     * target that already appears in this file, so without them it would
     * stack a second /run over the one holding OpenRC's pidfiles.  /dev and
     * /sys/fs/cgroup also appear here (MT_DEV / MT_CGROUP), so the kernfs
     * list below skips those two to avoid duplicates. */
    for (int i = 0; i < vfs_mount_count(); i++) {
        const char *m = vfs_mount_path(i);
        if (!m)
            continue;
        const char *src = vfs_mount_source(i);
        if (src) {
            /* bind mount: report source and target separately, like Linux. */
            sb_str(s, src);
            sb_str(s, " ");
            sb_str(s, m);
            sb_str(s, " none bind,rw,relatime 0 0\n");
            continue;
        }
        const char *fst = vfs_mount_fstype(i);
        if (!fst)
            fst = "tmpfs";
        sb_str(s, fst);
        sb_str(s, " ");
        sb_str(s, m);
        sb_str(s, " ");
        sb_str(s, fst);
        sb_str(s, " rw,nosuid,nodev,relatime 0 0\n");
    }
    /* Kernfs pseudo filesystems have no g_mounts entry -- mount(2) just
     * switches the built-in tree on -- so systemd would not see them in the
     * list above and would try to mount them a second time.  Report every
     * mounted pseudo root here. */
    static const struct {
        const char *path;
        const char *fstype;
    } pseudo[] = {
        {"/proc", "proc"},
        {"/sys", "sysfs"},
        {"/debug", "debugfs"},
        {"/sys/kernel/security", "securityfs"},
        {"/sys/fs/smackfs", "smackfs"},
        {"/sys/fs/pstore", "pstore"},
        {"/sys/fs/bpf", "bpf"},
        {"/dev/pts", "devpts"},
    };
    for (unsigned i = 0; i < sizeof(pseudo) / sizeof(pseudo[0]); i++) {
        if (!kernfs_mounted(pseudo[i].path))
            continue;
        sb_str(s, pseudo[i].fstype);
        sb_str(s, " ");
        sb_str(s, pseudo[i].path);
        sb_str(s, " ");
        sb_str(s, pseudo[i].fstype);
        sb_str(s, " rw,nosuid,nodev,noexec,relatime 0 0\n");
    }
}

/* ---- /proc/self/mountinfo ---------------------------------------------- */
/* systemd reads mountinfo, never mounts(5).  It needs the numeric mount ID
 * and the parent ID to rebuild the mount tree, the device number to tell a
 * bind mount from a fresh filesystem, and the per-mount option field; and it
 * re-reads the whole file after every mount(2) it issues.  A missing
 * mountinfo is not fatal to PID1, but it logs "Failed to read
 * /proc/self/mountinfo" once and then every mount-aware unit works off an
 * empty table: systemd-remount-fs and local-fs.target see no root, and the
 * RequiresMountsFor= ordering of /run, /var and /tmp has nothing to order
 * against -- which is how a unit ends up sitting in "activating" until its
 * 90 s timeout and then failing for a reason that names the wrong service.
 *
 * Format, proc(5) and util-linux:
 *   id parent major:minor root mountpoint opts optional - fstype source superopts
 * `optional` may be empty, which is what puts "-" immediately after opts.
 */

/* proc(5) escapes space, tab, newline and backslash in the path fields as
 * \ooo octal, and escapes nothing else, so this is the whole encoder. */
static void sb_mountinfo_field(sbuf_t *s, const char *p)
{
    char oct[5];

    if (!p || !*p) {
        sb_str(s, "/");
        return;
    }
    for (; *p; p++) {
        unsigned char c = (unsigned char)*p;

        if (c == ' ' || c == '\t' || c == '\n' || c == '\\') {
            oct[0] = '\\';
            oct[1] = (char)('0' + ((c >> 6) & 7));
            oct[2] = (char)('0' + ((c >> 3) & 7));
            oct[3] = (char)('0' + (c & 7));
            oct[4] = 0;
            sb_str(s, oct);
        } else {
            sb_char(s, (char)c);
        }
    }
}

/* One mountinfo line.  `devno` is synthetic (0:N): GNOS hands every mount to
 * the same VFS instead of to a block device, and systemd only relies on the
 * number being equal for two entries that really are one mount and distinct
 * otherwise.  Deriving it from the mount index gives both properties. */
static void mountinfo_line(sbuf_t *s, int id, int parent, int devno,
                           const char *target, const char *opts,
                           const char *fstype, const char *source)
{
    sb_dec(s, (uint64_t)id, 1);
    sb_char(s, ' ');
    sb_dec(s, (uint64_t)parent, 1);
    sb_str(s, " 0:");
    sb_dec(s, (uint64_t)devno, 1);
    sb_str(s, " / ");
    sb_mountinfo_field(s, target);
    sb_char(s, ' ');
    sb_str(s, opts);
    sb_str(s, " - ");
    sb_str(s, fstype ? fstype : "none");
    sb_char(s, ' ');
    if (source && *source)
        sb_mountinfo_field(s, source);
    else
        sb_str(s, "none");
    sb_str(s, " rw\n");
}

/* Parent of a mount point: the deepest other mount point that is a proper
 * prefix of it ("/ru" is not a parent of "/run").  Entry 1 is the root
 * filesystem, so runtime mount i is reported as 2+i. */
static int mountinfo_parent(const char *path, int self)
{
    int    n      = vfs_mount_count();
    int    parent = 1;
    size_t best   = 1; /* "/" */

    for (int j = 0; j < n; j++) {
        const char *q;
        size_t      l;

        if (j == self)
            continue;
        q = vfs_mount_path(j);
        if (!q || q[0] != '/' || q[1] == 0)
            continue; /* "/" is already entry 1, never a candidate child */
        l = strlen(q);
        if (l < best || strncmp(path, q, l) != 0 || path[l] != '/')
            continue;
        parent = 2 + j;
        best   = l;
    }
    return parent;
}

static void gen_mountinfo(sbuf_t *s)
{
    int n = vfs_mount_count();

    /* The root filesystem is its own parent, as in Linux. */
    sb_str(s, "1 1 8:1 / / rw,relatime - ext2 /dev/root rw\n");

    for (int i = 0; i < n; i++) {
        const char *m = vfs_mount_path(i);
        const char *src;
        const char *fst;

        if (!m)
            continue;
        src = vfs_mount_source(i); /* non-NULL for bind mounts */
        fst = vfs_mount_fstype(i);
        if (src)
            fst = "none"; /* gen_mounts reports bind as fstype "none" too */
        else if (!fst || !*fst)
            fst = "tmpfs";
        mountinfo_line(s, 2 + i, mountinfo_parent(m, i), 20 + i, m,
                       "rw,relatime", fst, src);
    }

    /* Kernfs pseudo filesystems are mounted by switching the built-in tree
     * on, so they have no g_mounts entry and would be absent here too.  A
     * /proc or /sys that is missing from mountinfo is not merely cosmetic:
     * systemd would mount a second instance over the live one. */
    static const struct {
        const char *path;
        const char *fstype;
    } pseudo[] = {
        {"/proc", "proc"},
        {"/sys", "sysfs"},
        {"/debug", "debugfs"},
        {"/sys/kernel/security", "securityfs"},
        {"/sys/fs/smackfs", "smackfs"},
        {"/sys/fs/pstore", "pstore"},
        {"/sys/fs/bpf", "bpf"},
        {"/dev/pts", "devpts"},
    };
    for (unsigned i = 0; i < sizeof(pseudo) / sizeof(pseudo[0]); i++) {
        int seen = 0;

        if (!kernfs_mounted(pseudo[i].path))
            continue;
        for (int j = 0; j < n; j++) {
            const char *q = vfs_mount_path(j);

            if (q && strcmp(q, pseudo[i].path) == 0) {
                seen = 1; /* already reported from g_mounts */
                break;
            }
        }
        if (seen)
            continue;
        mountinfo_line(s, 2 + n + (int)i, mountinfo_parent(pseudo[i].path, -1),
                       40 + (int)i, pseudo[i].path,
                       "rw,nosuid,nodev,noexec,relatime", pseudo[i].fstype,
                       pseudo[i].fstype);
    }
}

/* GNOS has no swap, but systemd's swap_list_get() reports a missing
 * /proc/swaps as an error at every boot.  Report the empty table instead of
 * an absent file. */
static void gen_swaps(sbuf_t *s)
{
    sb_str(s, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
}

/* /proc/devices, in Linux's exact layout: a "Character devices:" heading,
 * then one "<major> <name>" line per major number, then the block section.
 * BusyBox's mdev and a hand-written coldplug script both parse it, and the
 * majors are the real Linux ones so a node created from this file has the
 * same identity it would on Linux. */
static void gen_devices(sbuf_t *s)
{
    sb_str(s, "Character devices:\n");
    for (int i = 0; i < subsys_count(); i++) {
        const subsys_t *d = subsys_get(i);
        if (d->state != SUBSYS_STATE_LIVE || !d->dev[0])
            continue;
        /* One line per *major*, as Linux does -- the minors belong to the
         * individual nodes, not to the driver. */
        int seen = 0, shared = 0;
        for (int j = 0; j < subsys_count(); j++) {
            const subsys_t *e = subsys_get(j);
            if (j == i || e->state != SUBSYS_STATE_LIVE || !e->dev[0] || e->major != d->major)
                continue;
            shared = 1;
            if (j < i)
                seen = 1;
        }
        if (seen)
            continue;
        sb_dec(s, d->major, 3);
        sb_char(s, ' ');
        /* Linux names the line after the chrdev *registration*, which covers
         * every minor behind one major: "1 mem" for null/zero/full/random,
         * "5 tty" for tty and console, but "29 fb" for the lone framebuffer.
         * Falling back to the class name when a major is shared, and using
         * the driver's own name when it is not, reproduces that exactly --
         * and it matters, because a coldplug script greps for "fb". */
        sb_str(s, shared ? subsys_class_name(d->cls) : d->name);
        sb_char(s, '\n');
    }
    sb_str(s, "\nBlock devices:\n");
}

/* /proc/subsystems is ours, not Linux's: one line per registered driver, with
 * the /dev node it published and the state its probe reached.  /proc/devices
 * cannot carry this because it is keyed by major and has no place for a node
 * name, a minor or a failed probe -- and those three things are exactly what
 * a coldplug pass needs in order to create the right nodes and to notice a
 * device it should have found and did not. */
static void gen_subsystems(sbuf_t *s)
{
    for (int i = 0; i < subsys_count(); i++) {
        const subsys_t *d = subsys_get(i);
        sb_str(s, d->name);
        sb_char(s, '\t');
        sb_str(s, subsys_class_name(d->cls));
        sb_char(s, '\t');
        sb_str(s, d->state == SUBSYS_STATE_LIVE     ? "live"
                  : d->state == SUBSYS_STATE_FAILED ? "failed"
                                                    : "registered");
        sb_char(s, '\t');
        sb_str(s, d->dev[0] ? d->dev : "-");
        sb_char(s, '\t');
        sb_dec(s, d->major, 0);
        sb_char(s, ':');
        sb_dec(s, d->minor, 0);
        sb_char(s, '\n');
    }
}

/* /proc/modules: the Linux layout "name size refcount users state address",
 * so a `cat /proc/modules` written against Linux parses it the same way.
 * Loaded modules are generated by the module loader; the table stays
 * empty when no module has ever been loaded. */
static void gen_modules(sbuf_t *s)
{
    char   line[128];
    size_t n = module_format_proc(line, sizeof(line));
    for (size_t i = 0; i < n; i++)
        sb_char(s, line[i]);
}

/* /proc/cgroups: Linux's inventory of controllers and the hierarchy each
 * one is attached to.  GNOS has the single unified (v2) hierarchy, so every
 * controller reports hierarchy 1. */
static void gen_cgroups(sbuf_t *s)
{
    /* Designated initializers so the table cannot drift out of order when a
     * controller is inserted; CG_NCTRLS is the loop bound, so every entry
     * the cgroup core knows about must be present here. */
    static const char *const names[CG_NCTRLS] = {
        [CG_CTRL_CPU] = "cpu",
        [CG_CTRL_PIDS] = "pids",
        [CG_CTRL_MEM] = "memory",
        [CG_CTRL_CPUSET] = "cpuset",
    };
    int                      n                = cg_count();

    sb_str(s, "#subsys_name\thierarchy\tnum_cgroups\tenabled\n");
    for (int i = 0; i < CG_NCTRLS; i++) {
        sb_str(s, names[i]);
        sb_char(s, '\t');
        sb_dec(s, 1, 0);
        sb_char(s, '\t');
        sb_dec(s, (uint64_t)n, 0);
        sb_char(s, '\t');
        sb_dec(s, 1, 0);
        sb_char(s, '\n');
    }
}

/* /proc/self/cgroup (and every /proc/<pid>/cgroup): one line per hierarchy
 * in Linux's "hierarchy-ID:path" layout; v2 is always hierarchy 0. */
static void self_cgroup_line(sbuf_t *s, proc_t *p)
{
    char line[GNUOS_PATH_MAX + 8];
    int  len = cg_proc_cgroup_line(p, line, (int)sizeof(line));
    if (len < 0)
        return;
    for (int i = 0; i < len; i++)
        sb_char(s, line[i]);
}

/* /proc/<pid>/stat: Linux's 52-field, space-separated single line.  The
 * comm field (2) is the only one that can contain a space, so it is wrapped
 * in parentheses and every reader splits on the first ')' -- that is the whole
 * reason the format is as baroque as it is.  Fields GNOS does not track read
 * as their Linux "no information" value (0 for the counters, -1 for the
 * nonexistent ones); systemd's process-table walk only reads pid, ppid, state
 * and a handful of the others, and every tool that parses the line needs all
 * 52 present or it mis-counts the columns. */
static void gen_pid_stat(sbuf_t *s, proc_t *p)
{
    if (!p)
        return;

    /* Field 1-2: pid (comm).  comm is p->name, truncated to Linux's 15 chars
     * plus the NUL; a '/' inside it would confuse some parsers, so it reads
     * as the exec base name GNOS already stores. */
    sb_dec(s, (uint64_t)p->pid, 0);
    sb_str(s, " (");
    {
        char comm[16];
        uint32_t i = 0;
        while (i < sizeof(comm) - 1 && p->name[i] && p->name[i] != '/')
            comm[i] = p->name[i], i++;
        comm[i] = 0;
        sb_str(s, comm);
    }
    sb_str(s, ") ");

    /* Field 3: state.  GNOS's proc_state_t maps onto Linux's single letter:
     * READY/RUNNING -> R, BLOCKED -> S (interruptible sleep; GNOS has no
     * distinct D state), STOPPED -> T, ZOMBIE -> Z, UNUSED -> I (the idle
     * task Linux reports as such). */
    char st;
    switch (p->state) {
    case PROC_RUNNING:
    case PROC_READY:   st = 'R'; break;
    case PROC_BLOCKED: st = 'S'; break;
    case PROC_STOPPED: st = 'T'; break;
    case PROC_ZOMBIE:  st = 'Z'; break;
    default:           st = 'I'; break;
    }
    sb_char(s, st);
    sb_char(s, ' ');

    /* Field 4-5: ppid, pgrp.  pgrp is GNOS's pgid; a process with no group
     * yet reports its own pid, which is what a freshly forked child has. */
    sb_dec(s, (uint64_t)p->ppid, 0);
    sb_char(s, ' ');
    sb_dec(s, (uint64_t)(p->pgid ? p->pgid : p->pid), 0);
    sb_char(s, ' ');

    /* Field 6: session.  GNOS tracks sid; 0 means "no session yet". */
    sb_dec(s, (uint64_t)p->sid, 0);
    sb_char(s, ' ');

    /* Field 7-8: tty_nr, tpgid.  GNOS's ctty is a VT index, not a Linux
     * encoded device; report the Linux tty4 number (4:0 -> 0x0400) for VT
     * index n, -1 when there is no controlling terminal.  tpgid is the
     * foreground process group of that tty, which GNOS does not track per-tty,
     * so it reads as the process's own group (the common case for a session
     * leader) or -1 with no tty. */
    if (p->ctty >= 0) {
        sb_dec(s, (uint64_t)(0x0400u + (uint32_t)p->ctty), 0); /* tty4:n = 4<<8 | n */
        sb_char(s, ' ');
        sb_dec(s, (uint64_t)(p->pgid ? p->pgid : p->pid), 0);
    } else {
        sb_str(s, "-1 -1");
    }
    sb_char(s, ' ');

    /* Field 9: flags.  Linux's PF_* bits; GNOS does not keep them, so the
     * honest answer is 0 (no special flags). */
    sb_dec(s, 0, 0);
    sb_char(s, ' ');

    /* Field 10-19: min_flt cmin_flt maj_flt cmaj_flt utime stime cutime
     * cstime priority nice.  GNOS has no per-process CPU or fault accounting;
     * they all read 0 except nice, which GNOS tracks. */
    for (int i = 0; i < 9; i++) {
        sb_dec(s, 0, 0);
        sb_char(s, ' ');
    }
    sb_dec(s, (uint64_t)((int64_t)p->nice < 0 ? 0 : (uint64_t)p->nice), 0);
    sb_char(s, ' ');

    /* Field 20-51: num_threads it_real_value it_real_prof start_code end_code
     * start_stack kstk_esp kstk_eip signal blocked sigignore sigcatch wchan
     * nswap cnswap exit_signal processor rt_priority policy delayacct_blkio_ticks
     * guest_time cguest_time start_data end_data start_brk arg_start arg_end
     * env_start env_end exit_code (51 unused).  GNOS models one task per
     * proc_t and keeps none of these; the honest answer for every one is 0,
     * which is also what a reader that never dereferences them expects.  That
     * is 32 fields (20 through 51 inclusive). */
    for (int i = 0; i < 32; i++) {
        sb_dec(s, 0, 0);
        sb_char(s, ' ');
    }

    /* Field 52: cgroup id.  GNOS does not number processes into cgroups in
     * the stat line; 0 is the root cgroup, which is where everything lives. */
    sb_str(s, "0\n");
}

/* /proc/<pid>/status: the multi-line human-readable census.  systemd reads
 * Uid:/Gid: (get_process_id), CapEff: (get_process_capeff), Umask: and
 * TracerPid: out of it, and `ps`/top render the whole thing, so every field
 * Linux defines should be present even where GNOS has nothing interesting to
 * say -- a reader that counts lines or greps for a missing key mis-reports
 * the process otherwise.  Values GNOS does not track read as their Linux
 * "empty" form (0 for the counters, the same value as the readable twin for
 * the paired ids). */
static void gen_pid_status(sbuf_t *s, proc_t *p)
{
    if (!p)
        return;

    /* Name, then the state letter -- the same mapping gen_pid_stat uses. */
    sb_str(s, "Name:\t");
    {
        char comm[16];
        uint32_t i = 0;
        while (i < sizeof(comm) - 1 && p->name[i] && p->name[i] != '/')
            comm[i] = p->name[i], i++;
        comm[i] = 0;
        sb_str(s, comm);
    }
    sb_char(s, '\n');

    sb_str(s, "State:\t");
    switch (p->state) {
    case PROC_RUNNING:
    case PROC_READY:   sb_str(s, "R (running)\n"); break;
    case PROC_BLOCKED: sb_str(s, "S (sleeping)\n"); break;
    case PROC_STOPPED: sb_str(s, "T (stopped)\n"); break;
    case PROC_ZOMBIE:  sb_str(s, "Z (zombie)\n"); break;
    default:           sb_str(s, "I (idle)\n"); break;
    }

    sb_str(s, "Tgid:\t");
    sb_dec(s, (uint64_t)p->tgid, 0);
    sb_char(s, '\n');

    sb_str(s, "Ngroups:\t");
    sb_dec(s, (uint64_t)p->ngroups, 0);
    sb_char(s, '\n');

    sb_str(s, "Pid:\t");
    sb_dec(s, (uint64_t)p->pid, 0);
    sb_char(s, '\n');

    sb_str(s, "PPid:\t");
    sb_dec(s, (uint64_t)p->ppid, 0);
    sb_char(s, '\n');

    sb_str(s, "TracerPid:\t0\n");

    sb_str(s, "Uid:\t");
    sb_dec(s, (uint64_t)p->uid, 0);
    sb_char(s, '\t');
    sb_dec(s, (uint64_t)p->euid, 0);
    sb_char(s, '\t');
    sb_dec(s, (uint64_t)p->suid, 0);
    sb_char(s, '\t');
    sb_dec(s, (uint64_t)p->fsuid, 0);
    sb_char(s, '\n');

    sb_str(s, "Gid:\t");
    sb_dec(s, (uint64_t)p->gid, 0);
    sb_char(s, '\t');
    sb_dec(s, (uint64_t)p->egid, 0);
    sb_char(s, '\t');
    sb_dec(s, (uint64_t)p->sgid, 0);
    sb_char(s, '\t');
    sb_dec(s, (uint64_t)p->fsgid, 0);
    sb_char(s, '\n');

    /* Capability sets, Linux's hex layout.  systemd's get_process_capeff
     * reads CapEff: and parse_hex() it back into a cap set. */
    sb_str(s, "CapInherit:\t");
    sb_hex(s, p->cap_inheritable, 16, 0);
    sb_char(s, '\n');
    sb_str(s, "CapPerm:\t");
    sb_hex(s, p->cap_permitted, 16, 0);
    sb_char(s, '\n');
    sb_str(s, "CapEff:\t");
    sb_hex(s, p->cap_effective, 16, 0);
    sb_char(s, '\n');
    sb_str(s, "CapBnd:\t");
    sb_hex(s, ~0ULL, 16, 0); /* GNOS grants every capability to uid 0 */
    sb_char(s, '\n');
    sb_str(s, "CapAmb:\t0\n");

    /* The rest are fields systemd or a human reader may grep for; GNOS has
     * no value for them, so they carry the Linux "nothing to report" form. */
    sb_str(s, "Threads:\t1\n");
    sb_str(s, "SigPnd:\t0\n");
    sb_str(s, "ShdPnd:\t0\n");
    sb_str(s, "SigBlk:\t");
    sb_hex(s, p->sig_mask, 16, 0);
    sb_char(s, '\n');
    sb_str(s, "SigIgn:\t");
    sb_hex(s, p->sig_ignored, 16, 0);
    sb_char(s, '\n');
    sb_str(s, "SigCgt:\t0\n");
    sb_str(s, "voluntary_ctxt_switches:\t0\n");
    sb_str(s, "nonvoluntary_ctxt_switches:\t0\n");
}

/* ---- the file table ---------------------------------------------------- */
/* /proc/interrupts: one row per interrupt source, one count column per
 * CPU, then the handler's name -- Linux's layout, which tools like
 * mpstat(1) and `watch cat` expect.  Rows with no handler registered are
 * skipped: a line claiming an interrupt is served when nothing is attached
 * would be worse than omitting it. */
static void gen_interrupts(sbuf_t *s)
{
    irqstat_t st;
    irqstat_snapshot(&st);

    sb_str(s, "            ");
    for (int c = 0; c < IRQSTAT_CPUS; c++) {
        sb_str(s, "CPU");
        sb_dec(s, (uint64_t)c, 0);
        for (int pad = 0; pad < 8; pad++)
            sb_char(s, ' ');
    }
    sb_char(s, '\n');

    for (unsigned i = 0; i < 16; i++) {
        if (!st.pic_name[i])
            continue;
        uint32_t vec = (uint32_t)(0x20 + i);
        sb_dec(s, vec, 4);
        sb_str(s, ":  ");
        for (int c = 0; c < IRQSTAT_CPUS; c++) {
            sb_dec(s, st.pic[i][c], 10);
            sb_char(s, ' ');
        }
        sb_str(s, "  ");
        sb_str(s, st.pic_name[i]);
        sb_char(s, '\n');
    }

    for (unsigned i = 0; i < 16; i++) {
        if (!st.msi_name[i])
            continue;
        uint32_t vec = (uint32_t)(MSI_VECTOR_BASE + i);
        sb_dec(s, vec, 4);
        sb_str(s, ":  ");
        for (int c = 0; c < IRQSTAT_CPUS; c++) {
            sb_dec(s, st.msi[i][c], 10);
            sb_char(s, ' ');
        }
        sb_str(s, "  ");
        sb_str(s, st.msi_name[i]);
        sb_char(s, '\n');
    }

    sb_str(s, "LOC:  ");
    for (int c = 0; c < IRQSTAT_CPUS; c++) {
        sb_dec(s, st.lapic_timer[c], 10);
        sb_char(s, ' ');
    }
    sb_str(s, "  Local timer interrupt\n");
}

/* /proc/slabinfo: one line per object cache, Linux's column layout --
 * tools and humans both read the (name, active, num, objs/slab) prefix. */
static void gen_slabinfo(sbuf_t *s)
{
    sb_str(s, "slabinfo - version: 2.1 (GNOS)\n");
    sb_str(s,
           "# name            <active_objs> <num_objs> <objsize> "
           "<objperslab> <pagesperslab> : tunables : slabdata\n");
    int             it = 0;
    kmem_slabinfo_t si;
    while (kmem_slabinfo_next(&it, &si) == 0) {
        sb_str(s, si.name);
        sb_str(s, ":  ");
        sb_dec(s, si.active_objs, 0);
        sb_char(s, ' ');
        sb_dec(s, si.num_objs, 0);
        sb_char(s, ' ');
        sb_dec(s, si.obj_size, 0);
        sb_char(s, ' ');
        sb_dec(s, si.objs_per_slab, 0);
        sb_str(s, " : ");
        sb_dec(s, si.ac_hits, 0);
        sb_char(s, ' ');
        sb_dec(s, si.slab_hits, 0);
        sb_str(s, " : ");
        sb_dec(s, si.num_slabs, 0);
        sb_char(s, ' ');
        sb_dec(s, si.num_full, 0);
        sb_char(s, ' ');
        sb_dec(s, si.num_partial, 0);
        sb_char(s, '\n');
    }
}

/* dotted-quad, then :port in hex -- Linux writes IPv4 with the port
 * appended as %04X, and netstat expects exactly that */
static void sb_ipport(sbuf_t *s, uint32_t ip, uint16_t port)
{
    /* addresses are kept host-order internally, so the most significant
     * byte is the first octet of the dotted quad */
    static const char hx[] = "0123456789ABCDEF";
    sb_dec(s, (ip >> 24) & 0xFF, 0);
    sb_char(s, '.');
    sb_dec(s, (ip >> 16) & 0xFF, 0);
    sb_char(s, '.');
    sb_dec(s, (ip >> 8) & 0xFF, 0);
    sb_char(s, '.');
    sb_dec(s, ip & 0xFF, 0);
    sb_char(s, ':');
    for (int i = 12; i >= 0; i -= 4)
        sb_char(s, hx[(port >> i) & 0xF]);
}

/* /proc/net/udp: one line per bound datagram socket, Linux's column
 * layout -- netstat(8) parses exactly these columns. */
static void gen_net_udp(sbuf_t *s)
{
    sb_str(s, "  sl  local_address rem_address   st tx_queue rx_queue\n");
    int      it = 0, sl = 0;
    uint32_t lip, rip, rxq;
    uint16_t lport, rport;
    while (sock_udpinfo_next(&it, &lip, &lport, &rip, &rport, &rxq) == 0) {
        sb_dec(s, (uint64_t)sl, 4);
        sb_str(s, "  ");
        sb_ipport(s, lip, lport);
        sb_char(s, ' ');
        sb_ipport(s, rip, rport);
        sb_str(s, "  07 ");
        sb_dec(s, 0, 8); /* tx_queue: 0 */
        sb_char(s, ':');
        sb_dec(s, rxq, 8);
        sb_char(s, '\n');
        sl++;
    }
}

/* /proc/net/unix: AF_UNIX sockets in Linux's fixed-column format.  The
 * upstream udev init script probes for this file (`[ -e /proc/net/unix ]`)
 * before deciding whether AF_UNIX is available in the kernel, so a plain
 * header row plus one line per bound socket is enough to satisfy it. */
static void gen_net_unix(sbuf_t *s)
{
    sb_str(s, "Num       RefCount Protocol Flags    Type St Inode Path\n");
    int      it = 0, state = 0, sock_type = SOCK_STREAM;
    uint64_t inode = 0;
    char     path[UNIX_NAME_MAX + 2];
    while (unix_info_next(&it, path, sizeof(path), &state, &inode, &sock_type) == 0) {
        sb_hex(s, inode, 16, 0);
        sb_str(s, ": ");
        sb_dec(s, 2, 8);  /* RefCount */
        sb_str(s, " ");
        sb_dec(s, 0, 8);  /* Protocol */
        sb_str(s, " ");
        sb_hex(s, 0x10000, 8, 0); /* Flags */
        sb_str(s, " ");
        sb_hex(s, (uint64_t)sock_type, 4, 0); /* 0001 STREAM, 0005 SEQPACKET */
        sb_str(s, " ");
        sb_dec(s, (uint64_t)state, 2);
        sb_str(s, " ");
        sb_dec(s, inode & 0xFFFFFFFFu, 5);
        sb_str(s, " ");
        if (path[0])
            sb_str(s, path);
        sb_char(s, '\n');
    }
}

/* /proc/net/arp: the neighbour table, netstat/`route -n` format -- IP,
 * HW type 1 (ether), flags 0x2 (complete) or 0x0 (incomplete), MAC,
 * mask, device. */
static void gen_net_arp(sbuf_t *s)
{
    sb_str(s, "IP address       HW type     Flags       HW address            Mask     Device\n");
    int           it = 0;
    net_arpinfo_t ai;
    while (net_arpinfo_next(&it, &ai) == 0) {
        sb_dec(s, (ai.ip >> 24) & 0xFF, 0);
        sb_char(s, '.');
        sb_dec(s, (ai.ip >> 16) & 0xFF, 0);
        sb_char(s, '.');
        sb_dec(s, (ai.ip >> 8) & 0xFF, 0);
        sb_char(s, '.');
        sb_dec(s, ai.ip & 0xFF, 0);
        for (int pad = 0; pad < 8; pad++)
            sb_char(s, ' ');
        sb_str(s, "0x1        ");
        sb_str(s, ai.valid ? "0x2        " : "0x0        ");
        static const char hx[] = "0123456789ABCDEF";
        for (int i = 0; i < 6; i++) {
            sb_char(s, hx[ai.mac[i] >> 4]);
            sb_char(s, hx[ai.mac[i] & 0xF]);
            if (i < 5)
                sb_char(s, ':');
        }
        sb_str(s, "     *        eth0\n");
    }
}

typedef void (*proc_gen_t)(sbuf_t *s);

typedef struct {
    const char *path; /* absolute, always beginning "/proc" */
    proc_gen_t  gen;
} procfile_t;

/*
 * /proc/self/maps: the address-space census.  A JVM prints it in every crash
 * report and a few allocators parse it at startup; a missing file costs
 * diagnostics, not boot, but filling it turns "no clue" crashes into
 * readable ones.  Offsets and device numbers are zero -- every record is an
 * anonymous or lazily-backed mapping as far as this kernel tracks them.
 */
static void gen_maps(sbuf_t *s)
{
    proc_t *p = proc_current();
    if (!p || !p->as)
        return;
    addrspace_t *as = p->as;
    for (int i = 0; i < as->nmmaps; i++) {
        uint64_t lo = as->mmaps[i].base;
        uint64_t hi = lo + as->mmaps[i].size;
        sb_hex(s, lo, 12, 0);
        sb_char(s, '-');
        sb_hex(s, hi, 12, 0);
        /* Read is unconditional in this kernel's PTE model. */
        sb_str(s, " r");
        sb_char(s, (as->mmaps[i].flags & VM_WRITE) ? 'w' : '-');
        sb_char(s, (as->mmaps[i].flags & VM_EXEC) ? 'x' : '-');
        sb_str(s, "p 00:00 0");
        sb_char(s, '\n');
    }

    /*
     * The stack is mapped straight into the page tables at exec (it is not
     * one of the mmap records), and exec slides its top below USER_STACK_TOP,
     * so the only place that knows where it sits is as->stack_top.  List the
     * committed 256 KiB there with Linux's [stack] tag: crash reporters and
     * a few allocators look for that line to find the stack.
     */
    if (as->stack_top) {
        uint64_t lo = as->stack_top - USER_STACK_SIZE;
        uint64_t hi = as->stack_top;
        sb_hex(s, lo, 12, 0);
        sb_char(s, '-');
        sb_hex(s, hi, 12, 0);
        sb_str(s, " rw-p 00:00 0");
        sb_str(s, " [stack]");
        sb_char(s, '\n');
    }
}

/*
 * /proc/cpuinfo: per-CPU report rendered from the CPUID API, in Linux's
 * field layout and with its flag names.  The old report was a fixed string
 * with vendor "GNOS" and a made-up family; real programs (LTP decides it is
 * running virtualised from the "hypervisor" bit and the QEMU model name)
 * need the hardware's actual answer.  Feature bits come from leaf 1 EDX/ECX,
 * leaf 7 EBX/EDX and the extended leaf EDX/ECX, decoded with Linux's names.
 */
typedef struct {
    uint8_t reg; /* 0 = leaf 1 EDX, 1 = leaf 1 ECX, 2 = ext EDX,
                  * 3 = ext ECX, 4 = leaf 7 EBX, 5 = leaf 7 EDX */
    uint8_t     bit;
    const char *name;
} cpu_flag_t;

static const cpu_flag_t g_cpu_flags[] = {
    {0, 0, "fpu"},     {0, 1, "vme"},       {0, 2, "de"},       {0, 3, "pse"},
    {0, 4, "tsc"},     {0, 5, "msr"},       {0, 6, "pae"},      {0, 7, "mce"},
    {0, 8, "cx8"},     {0, 9, "apic"},      {0, 11, "sep"},     {0, 12, "mtrr"},
    {0, 13, "pge"},    {0, 14, "mca"},      {0, 15, "cmov"},    {0, 16, "pat"},
    {0, 17, "pse36"},  {0, 19, "clflush"},  {0, 23, "mmx"},     {0, 24, "fxsr"},
    {0, 25, "sse"},    {0, 26, "sse2"},     {0, 28, "ht"},      {2, 11, "syscall"},
    {2, 20, "nx"},     {2, 26, "pdpe1gb"},  {2, 27, "rdtscp"},  {2, 29, "lm"},
    {1, 0, "pni"},     {1, 1, "pclmulqdq"}, {1, 9, "ssse3"},    {1, 12, "fma"},
    {1, 13, "cx16"},   {1, 19, "sse4_1"},   {1, 20, "sse4_2"},  {1, 21, "x2apic"},
    {1, 22, "movbe"},  {1, 23, "popcnt"},   {1, 25, "aes"},     {1, 26, "xsave"},
    {1, 28, "avx"},    {1, 29, "f16c"},     {1, 30, "rdrand"},  {1, 31, "hypervisor"},
    {3, 0, "lahf_lm"}, {3, 5, "abm"},       {4, 0, "fsgsbase"}, {4, 3, "bmi1"},
    {4, 5, "avx2"},    {4, 8, "bmi2"},      {4, 9, "erms"},     {4, 18, "rdseed"},
    {4, 19, "adx"},    {4, 29, "sha_ni"},   {5, 26, "ibrs"},    {5, 27, "stibp"},
};

static void gen_cpuinfo(sbuf_t *s)
{
    uint32_t a, b, c, d;

    cpuid(0, &a, &b, &c, &d);
    uint32_t max_leaf = a;
    /* EBX, EDX, ECX in that order form the 12-byte vendor string. */
    char vendor[13];
    memcpy(vendor + 0, &b, 4);
    memcpy(vendor + 4, &d, 4);
    memcpy(vendor + 8, &c, 4);
    vendor[12] = 0;

    uint32_t family = 0, model = 0, stepping = 0;
    uint32_t f1c = 0, f7b = 0, f7d = 0, feat_edx = 0, ext_edx = 0, ext_ecx = 0;
    if (max_leaf >= 1) {
        cpuid(1, &a, &b, &c, &d);
        stepping = a & 0xF;
        model    = (a >> 4) & 0xF;
        family   = (a >> 8) & 0xF;
        if (family == 6 || family == 15)
            model += ((a >> 16) & 0xF) << 4;
        if (family == 15)
            family += (a >> 20) & 0xFF;
        f1c      = c;
        feat_edx = d;
    }
    if (max_leaf >= 7) {
        cpuid_count(7, 0, &a, &b, &c, &d);
        f7b = b;
        f7d = d;
    }
    cpuid(0x80000000u, &a, &b, &c, &d);
    if (a >= 0x80000001u) {
        cpuid(0x80000001u, &a, &b, &c, &d);
        ext_edx = d;
        ext_ecx = c;
    }

    /* The brand string is three consecutive extended leaves of 16 bytes. */
    char brand[49];
    memset(brand, 0, sizeof(brand));
    cpuid(0x80000000u, &a, &b, &c, &d);
    if (a >= 0x80000004u) {
        uint32_t *w = (uint32_t *)brand;
        cpuid(0x80000002u, &w[0], &w[1], &w[2], &w[3]);
        cpuid(0x80000003u, &w[4], &w[5], &w[6], &w[7]);
        cpuid(0x80000004u, &w[8], &w[9], &w[10], &w[11]);
        brand[48] = 0;
    }

    uint32_t regs[6] = {feat_edx, f1c, ext_edx, ext_ecx, f7b, f7d};

    extern int g_ncpus;
    int        n = (g_ncpus > 0) ? g_ncpus : 1;
    for (int i = 0; i < n; i++) {
        sb_str(s, "processor       : ");
        sb_dec(s, (uint64_t)i, 0);
        sb_str(s, "\nvendor_id       : ");
        sb_str(s, vendor);
        sb_str(s, "\ncpu family      : ");
        sb_dec(s, family, 0);
        sb_str(s, "\nmodel           : ");
        sb_dec(s, model, 0);
        sb_str(s, "\nmodel name      : ");
        sb_str(s, brand[0] ? brand : "x86-64 processor");
        sb_str(s, "\nstepping        : ");
        sb_dec(s, stepping, 0);
        sb_str(s, "\ncpu cores       : ");
        sb_dec(s, (uint64_t)n, 0);
        sb_str(s, "\nsiblings        : ");
        sb_dec(s, (uint64_t)n, 0);
        sb_str(s, "\nflags           : ");
        int first = 1;
        for (unsigned k = 0; k < sizeof(g_cpu_flags) / sizeof(g_cpu_flags[0]); k++) {
            const cpu_flag_t *f = &g_cpu_flags[k];
            if (!(regs[f->reg] & (1u << f->bit)))
                continue;
            if (!first)
                sb_char(s, ' ');
            sb_str(s, f->name);
            first = 0;
        }
        sb_str(s, "\n\n");
    }
}

static const procfile_t g_files[] = {
    {"/proc/net/dev", gen_net_dev},
    {"/proc/net/route", gen_net_route},
    {"/proc/net/if_inet6", gen_net_if_inet6},
    {"/proc/net/udp", gen_net_udp},
    {"/proc/net/unix", gen_net_unix},
    {"/proc/net/arp", gen_net_arp},
    {"/proc/uptime", gen_uptime},
    {"/proc/stat", gen_stat},
    {"/proc/meminfo", gen_meminfo},
    {"/proc/cpuinfo", gen_cpuinfo},
    {"/proc/self/maps", gen_maps},
    {"/proc/interrupts", gen_interrupts},
    {"/proc/slabinfo", gen_slabinfo},
    {"/proc/version", gen_version},
    {"/proc/cmdline", gen_cmdline},
    {"/proc/filesystems", gen_filesystems},
    {"/proc/mounts", gen_mounts},
    {"/proc/self/mounts", gen_mounts},
    {"/proc/self/mountinfo", gen_mountinfo},
    {"/proc/swaps", gen_swaps},
    {"/proc/devices", gen_devices},
    {"/proc/subsystems", gen_subsystems},
    {"/proc/modules", gen_modules},
    {"/proc/cgroups", gen_cgroups},
};
#define NFILES ((int)(sizeof(g_files) / sizeof(g_files[0])))

/* ---- /proc/sys: writable sysctl keys ---------------------------------- */
/* Linux exposes kernel tunables as writable files under /proc/sys, and the
 * sysctl service applies /lib/sysctl.d/<star>.conf by writing each key.  GNOS
 * has no networking stack, no bpf, and no protected-link enforcement, so
 * these keys are stored values rather than live controls -- but they are
 * real files: a read returns the current value, a write replaces it, and
 * the defaults match what /lib/sysctl.d/00-alpine.conf sets so that
 * applying that config at boot is a no-op that succeeds. */
typedef struct {
    const char *path; /* absolute, always beginning "/proc/sys" */
    char        val[64];
} sysctl_t;

static sysctl_t g_sysctls[] = {
    {"/proc/sys/net/ipv4/tcp_syncookies", "1"},
    {"/proc/sys/net/ipv4/conf/default/rp_filter", "1"},
    {"/proc/sys/net/ipv4/conf/all/rp_filter", "1"},
    {"/proc/sys/net/ipv4/ping_group_range", "999 59999"},
    {"/proc/sys/net/ipv4/conf/all/accept_redirects", "0"},
    {"/proc/sys/net/ipv4/conf/all/secure_redirects", "1"},
    {"/proc/sys/net/ipv6/conf/all/accept_redirects", "0"},
    {"/proc/sys/net/ipv4/conf/all/accept_source_route", "0"},
    {"/proc/sys/net/ipv6/conf/all/accept_source_route", "0"},
    {"/proc/sys/net/ipv4/tcp_rfc1337", "1"},
    {"/proc/sys/net/ipv6/conf/default/use_tempaddr", "2"},
    {"/proc/sys/net/ipv6/conf/all/use_tempaddr", "2"},
    {"/proc/sys/kernel/panic", "120"},
    {"/proc/sys/fs/protected_hardlinks", "1"},
    {"/proc/sys/fs/protected_symlinks", "1"},
    {"/proc/sys/kernel/unprivileged_bpf_disabled", "1"},
    /* systemd's boot probes for these and logs an "ignoring" line when they
     * are absent; present-and-correct lets the probe succeed instead of warn.
     * file-max/nr_open are the fd ceiling systemd tries to raise; cap_last_cap
     * is the highest capability number this kernel knows (GNOS defines up to
     * CAP_WAKE_ALARM=29, but the mask is 64-bit so 40 is the honest bound of
     * what a 64-bit cap set can name); core_pattern is where a core dumper
     * would be pointed (GNOS has none, so the default "core" is a no-op);
     * osrelease is the kernel release uname(2) reports; printk_devkmsg is the
     * /dev/kmsg log level (4 = stdout+kmsg, the Linux default); max_dgram_qlen
     * is the AF_UNIX datagram queue depth. */
    {"/proc/sys/fs/file-max", "65536"},
    {"/proc/sys/fs/nr_open", "1048576"},
    {"/proc/sys/kernel/cap_last_cap", "40"},
    {"/proc/sys/kernel/core_pattern", "core"},
    {"/proc/sys/kernel/osrelease", "0.1"},
    {"/proc/sys/kernel/printk_devkmsg", "1"},
    {"/proc/sys/net/unix/max_dgram_qlen", "512"},
    /* Bubblewrap (glycin 沙箱) 启动时读取 overflowuid/overflowgid，并在
     * unshare user 命名空间前检查 user 命名空间数量上限。 */
    {"/proc/sys/kernel/overflowuid", "65534"},
    {"/proc/sys/kernel/overflowgid", "65534"},
    {"/proc/sys/fs/mount-max", "100000"},
    {"/proc/sys/user/max_user_namespaces", "28633"},
    {"/proc/sys/user/max_mnt_namespaces", "1048576"},
    {"/proc/sys/user/max_pid_namespaces", "28633"},
};
#define NSYSCTLS ((int)(sizeof(g_sysctls) / sizeof(g_sysctls[0])))

static sysctl_t *sysctl_find(const char *path)
{
    for (int i = 0; i < NSYSCTLS; i++)
        if (strcmp(g_sysctls[i].path, path) == 0)
            return &g_sysctls[i];
    return NULL;
}

static int32_t sysctl_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    sysctl_t *k = (sysctl_t *)n->priv;
    if (!k)
        return -E_INVAL;
    /* 拼成 Linux sysctl 的「文本 + 换行」格式，而不是把 C 字符串末尾的 NUL
     * 当换行返回（此前 size = strlen+1 读出的最后一个字节是 '\0'）。 */
    char line[70];
    uint32_t vlen = (uint32_t)strlen(k->val);
    if (vlen > sizeof(line) - 3)
        vlen = sizeof(line) - 3;
    memcpy(line, k->val, vlen);
    line[vlen++] = '\n';
    line[vlen] = '\0';
    if (off >= vlen)
        return 0;
    uint32_t avail = vlen - (uint32_t)off;
    if (len > avail)
        len = avail;
    memcpy(buf, line + off, len);
    return (int32_t)len;
}

static int32_t sysctl_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)off; /* sysctl writes always target the whole value */
    sysctl_t *k = (sysctl_t *)n->priv;
    if (!k)
        return -E_INVAL;
    /* sysctl(8) writes the value followed by a newline; the stored value is
     * trimmed of trailing \n/\r so reads stay clean, but the *return* must be
     * the original len -- the bytes the caller submitted and this handler
     * accepted.  Returning the post-trim length made a 1-byte "\n" write look
     * like a zero-progress write, and glibc's unbuffered stdio (systemd's
     * WRITE_STRING_FILE_DISABLE_BUFFER path) retries a zero-progress write
     * forever: that is the "Failed to fix up PID 1 environment" byte loop.
     * Linux's proc sysctl handlers report bytes accepted, not bytes stored. */
    if (len >= sizeof(k->val))
        return -E_INVAL;
    memcpy(k->val, buf, len);
    k->val[len] = '\0';
    uint32_t slen = len; /* stored length, trimmed of trailing newline */
    while (slen > 0 && (k->val[slen - 1] == '\n' || k->val[slen - 1] == '\r'))
        k->val[--slen] = '\0';
    return (int32_t)len;
}

static const vfs_ops_t g_sysctl_ops = {.read = sysctl_read, .write = sysctl_write};

/* The directories.  There are few enough to list rather than derive. */
static const char *g_dirs[] = {
    "/proc",
    "/proc/net",
    "/proc/boot",
    "/proc/sys",
    "/proc/sys/kernel",
    "/proc/sys/user",
    "/proc/sys/fs",
    "/proc/sys/net",
    "/proc/sys/net/ipv4",
    "/proc/sys/net/ipv4/conf",
    "/proc/sys/net/ipv4/conf/all",
    "/proc/sys/net/ipv4/conf/default",
    "/proc/sys/net/ipv6",
    "/proc/sys/net/ipv6/conf",
    "/proc/sys/net/ipv6/conf/all",
    "/proc/sys/net/ipv6/conf/default",
};
#define NDIRS ((int)(sizeof(g_dirs) / sizeof(g_dirs[0])))

/* ---- blobs -------------------------------------------------------------- */
/* Not everything under /proc is generated.  The boot payload -- the kernel
 * image, the Limine stage files, even the root filesystem itself -- is
 * stored, and user space gets at it through /proc/boot.  This is what makes
 * a disk installer possible without the kernel inventing a filesystem for a
 * live CD only: the installer reads the payload from a pseudo-file and
 * writes it to a partition, and no part of that has to know where the bytes
 * came from.  blobs are registered at boot, before any user space runs, and
 * are then immutable. */
#define MAX_BLOBS 8

typedef struct {
    const char    *path;
    const uint8_t *data;
    uint32_t       size;
} proc_blob_t;

static proc_blob_t g_blobs[MAX_BLOBS];
static int         g_nblobs;

int procfs_add_blob(const char *path, const void *data, uint32_t size)
{
    if (!path || !data || size == 0)
        return -E_INVAL;
    if (strncmp(path, "/proc/boot/", 11) != 0)
        return -E_INVAL;
    if (g_nblobs >= MAX_BLOBS)
        return -E_NOSPC;

    proc_blob_t *b = &g_blobs[g_nblobs];
    b->path        = path;
    b->data        = (const uint8_t *)data;
    b->size        = size;
    g_nblobs++;
    return 0;
}

/* The only difference from a generated file is where the bytes live; a read
 * is a memcpy from the blob instead of a render into a scratch buffer. */
static int32_t blob_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    const proc_blob_t *b = (const proc_blob_t *)n->priv;
    if (!b)
        return -E_INVAL;
    if (off >= b->size)
        return 0;
    uint32_t avail = b->size - (uint32_t)off;
    if (len > avail)
        len = avail;
    memcpy(buf, b->data + off, len);
    return (int32_t)len;
}

static const vfs_ops_t g_blob_ops = {.read = blob_read, .write = NULL};

/* ---- /proc/self/fd ------------------------------------------------------
 * One symlink per open descriptor of the calling process, each pointing at
 * the path the descriptor was opened with.  Nothing reads this as much as
 * libc's ttyname(), which resolves its fd by readlink on /proc/self/fd/N
 * and then stat()s both ends: coreutils' `tty`, getlogin, and the shells
 * all reach for it, and on a kernel without the links they all report
 * "No such file or directory" for a perfectly good terminal. */
/* A symlink is resolved through readlink, not read; the ops exist only so
 * the node has a well-typed skeleton. */
static const vfs_ops_t g_fdlink_ops = {.read = NULL, .write = NULL};

static int fd_node(int fd, vfs_node_t *out)
{
    int orig = fd;
    memset(out, 0, sizeof(*out));
    /* decimal name, by hand: there is no snprintf in the kernel. */
    char tmp[8];
    int  n = 0;
    do {
        tmp[n++] = (char)('0' + fd % 10);
        fd /= 10;
    } while (fd);
    for (int i = 0; i < n; i++)
        out->name[i] = tmp[n - 1 - i];
    out->name[n] = 0;

    out->kind   = VFS_SYMLINK;
    out->ops    = &g_fdlink_ops;
    out->e2.ino = 0x8000 + (uint32_t)orig; /* unique per fd; ttyname()
                                            * only wants it to match the
                                            * target node it stat()s */
    return 0;
}

/* Per-process symlink kinds.  Linux exposes /proc/<pid>/{exe,root,cwd} as
 * symlinks into the process's own view of the world; systemd reads root (and
 * exe) via get_process_link_contents(), and `ps`/lsof read cwd. */
#define PLINK_EXE  0
#define PLINK_ROOT 1
#define PLINK_CWD  2

/* 匹配 "/proc/self/<link>" 或 "/proc/<pid>/<link>"：命中时 *out 指向对应任务、
 * *which 给出链接种类（进程已退出或不是该路径时为 NULL），返回 1；不匹配返回 0。
 * link 是 "/exe"、"/root" 或 "/cwd" 之一。 */
static int proc_link_match(const char *path, proc_t **out, int *which)
{
    const char *q;
    int         pid = -1;

    if (strncmp(path, "/proc/self/", 11) == 0) {
        q   = path + 11;
        *out = proc_current();
    } else if (strncmp(path, "/proc/", 6) == 0) {
        q = path + 6;
        if (*q < '0' || *q > '9')
            return 0;
        while (*q >= '0' && *q <= '9') {
            pid = pid * 10 + (*q - '0');
            if (pid > (1 << 22))
                return 0;
            q++;
        }
        *out = proc_by_pid(pid);
    } else {
        return 0;
    }

    if (strcmp(q, "/exe") == 0)       *which = PLINK_EXE;
    else if (strcmp(q, "/root") == 0) *which = PLINK_ROOT;
    else if (strcmp(q, "/cwd") == 0)  *which = PLINK_CWD;
    else return 0;
    return 1;
}

/* The symlink target string for a per-process link kind.  root falls back to
 * "/" when the process has no chroot (the common case: the process sees the
 * whole tree); cwd is always an absolute path; exe is the last exec'd image. */
static const char *proc_link_target(proc_t *p, int which)
{
    if (!p)
        return NULL;
    switch (which) {
    case PLINK_ROOT: return p->chroot[0] ? p->chroot : "/";
    case PLINK_CWD:  return p->cwd;
    default:         return p->exe_path[0] ? p->exe_path : NULL;
    }
}

/* Back-compat wrapper: the exe-only matcher the fd/existing call sites use. */
static int proc_exe_match(const char *path, proc_t **out)
{
    int which;
    if (!proc_link_match(path, out, &which))
        return 0;
    return which == PLINK_EXE;
}

/* Linux /proc/<pid>/ns 下的命名空间符号链接：bwrap 用 openat(..., "pid/ns",
 * O_PATH) 打开目录，再用 readlink 读取 "type:[inode]" 判断命名空间归属。 */
static const char *const g_ns_names[] = {
    "user", "mnt", "pid", "net", "uts", "ipc", "cgroup"
};
static const uint32_t g_ns_inos[] = {
    4026531837u, 4026531840u, 4026531836u, 4026531992u,
    4026531838u, 4026531839u, 4026531835u
};
#define NNS ((int)(sizeof(g_ns_names) / sizeof(g_ns_names[0])))

static int ns_name_index(const char *name, size_t len)
{
    for (int i = 0; i < NNS; i++) {
        const char *s = g_ns_names[i];
        size_t      l = strlen(s);
        if (l == len && strncmp(s, name, len) == 0)
            return i;
    }
    return -1;
}

/* 匹配 "/proc/self/ns" 或 "/proc/<pid>/ns"（含其下的单个条目），返回 pid。 */
static int proc_ns_path_parse(const char *path, int *out_pid, const char **entry, size_t *elen)
{
    const char *p;
    int         pid = 0;
    if (strncmp(path, "/proc/self/ns", 13) == 0 &&
        (path[13] == '\0' || path[13] == '/')) {
        proc_t *me = proc_current();
        if (!me)
            return -1;
        pid = me->pid;
        p   = path + 13;
    } else if (strncmp(path, "/proc/", 6) == 0) {
        p = path + 6;
        if (*p < '0' || *p > '9')
            return -1;
        while (*p >= '0' && *p <= '9') {
            pid = pid * 10 + (*p - '0');
            p++;
        }
        if (strncmp(p, "/ns", 3) != 0 || (p[3] != '\0' && p[3] != '/'))
            return -1;
        p += 3;
        if (!proc_by_pid(pid))
            return -1;
    } else {
        return -1;
    }
    if (*p == '\0') {
        *out_pid = pid;
        *entry   = NULL;
        *elen    = 0;
        return 0;
    }
    p++; /* '/' */
    if (!*p || strchr(p, '/'))
        return -1;
    *out_pid = pid;
    *entry   = p;
    *elen    = strlen(p);
    return 0;
}

static void fmt_u32(char *dst, uint32_t v)
{
    char tmp[12];
    int  n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    for (int i = 0; i < n; i++)
        dst[i] = tmp[n - 1 - i];
    dst[n] = '\0';
}

int procfs_readlink(const char *path, char *buf, uint32_t cap)
{
    /* /proc/self is Linux's magic link to the caller's /proc/<pid> entry;
     * readlink returns the decimal pid (relative target), not "/proc/<pid>". */
    if (strcmp(path, "/proc/self") == 0) {
        proc_t *me = proc_current();
        if (!me)
            return -E_NOENT;
        char tmp[12];
        int  n = 0;
        int  v = me->pid;
        do {
            tmp[n++] = (char)('0' + v % 10);
            v /= 10;
        } while (v);
        if (cap == 0)
            return -E_INVAL;
        if ((uint32_t)n > cap - 1)
            n = (int)(cap - 1);
        for (int i = 0; i < n; i++)
            buf[i] = tmp[n - 1 - i];
        buf[n] = 0;
        return n;
    }

    {
        int pid;
        const char *entry;
        size_t elen;
        if (proc_ns_path_parse(path, &pid, &entry, &elen) == 0 && entry) {
            int idx = ns_name_index(entry, elen);
            if (idx < 0)
                return -E_NOENT;
            /* 构造 "type:[inode]" 文本。 */
            char inobuf[16], out[64];
            fmt_u32(inobuf, g_ns_inos[idx]);
            size_t nlen = strlen(g_ns_names[idx]), o = 0;
            for (size_t i = 0; i < nlen; i++) out[o++] = g_ns_names[idx][i];
            out[o++] = ':';
            out[o++] = '[';
            for (size_t i = 0; inobuf[i]; i++) out[o++] = inobuf[i];
            out[o++] = ']';
            out[o] = '\0';
            if (cap == 0)
                return -E_INVAL;
            if (o > cap - 1)
                o = cap - 1;
            memcpy(buf, out, o);
            buf[o] = '\0';
            return (int)o;
        }
    }

    /* /proc/self/{exe,root,cwd} 与 /proc/<pid>/{exe,root,cwd}：符号链接目标。
     * exe 是最后一次 exec 装入的镜像；root 是 chroot 前缀（无 chroot 时为
     * "/"）；cwd 是当前工作目录。 */
    proc_t *link_owner;
    int     which;
    if (proc_link_match(path, &link_owner, &which)) {
        const char *tgt = proc_link_target(link_owner, which);
        if (!tgt || !tgt[0])
            return -E_NOENT;
        if (cap == 0)
            return -E_INVAL;
        uint32_t n = (uint32_t)strlen(tgt);
        if (n > cap - 1)
            n = cap - 1;
        memcpy(buf, tgt, n);
        buf[n] = '\0';
        return (int)n;
    }

    const char *pfx = "/proc/self/fd/";
    int         len = (int)strlen(pfx);
    if (strncmp(path, pfx, (size_t)len) != 0 || !path[len])
        return -E_INVAL;

    int fd = 0;
    for (const char *p = path + len; *p; p++) {
        if (*p < '0' || *p > '9')
            return -E_INVAL;
        fd = fd * 10 + (*p - '0');
        if (fd > 4096)
            return -E_INVAL;
    }
    {
        int n = vfs_path_of_fd(fd, buf, cap);
        /* /proc/self/fd/N 的目标相对于进程根：chroot 中不暴露 chroot 前缀，
         * 否则 bwrap 把 readlink 结果当沙箱内路径再用会拼出带前缀的错误路径。 */
        proc_t *me = proc_current();
        if (n >= 0 && me && me->chroot[0]) {
            size_t rl = strlen(me->chroot);
            if (rl > 1 && (size_t)n > rl && strncmp(buf, me->chroot, rl) == 0 && buf[rl] == '/') {
                memmove(buf, buf + rl, (size_t)n - rl + 1);
                return n - (int)rl;
            }
            if (rl > 1 && (size_t)n == rl && strncmp(buf, me->chroot, rl) == 0 && cap >= 2) {
                buf[0] = '/';
                buf[1] = '\0';
                return 1;
            }
        }
        return n;
    }
}

static int procfs_fd_resolve(const char *path, vfs_node_t *out)
{
    /* /proc/self/{exe,root,cwd} 与 /proc/<pid>/{exe,root,cwd}：只作为符号链接
     * 节点存在，目标由 readlink 提供。inode 号按链接种类分开编（exe 0x9000、
     * root 0xA000、cwd 0xB000 + pid），stat() 两端的 ino 才能对上。 */
    proc_t *link_owner;
    int     which;
    if (proc_link_match(path, &link_owner, &which)) {
        if (!link_owner)
            return -E_NOENT;
        const char *tgt = proc_link_target(link_owner, which);
        if (!tgt || !tgt[0])
            return -E_NOENT;
        memset(out, 0, sizeof(*out));
        strncpy(out->name, which == PLINK_EXE ? "exe" :
                             which == PLINK_ROOT ? "root" : "cwd",
                VFS_NAME_MAX - 1);
        out->kind   = VFS_SYMLINK;
        out->ops    = &g_fdlink_ops;
        out->e2.ino = (which == PLINK_EXE ? 0x9000u :
                      which == PLINK_ROOT ? 0xA000u : 0xB000u) +
                     (uint32_t)link_owner->pid;
        return 0;
    }

    const char *pfx = "/proc/self/fd/";
    if (strncmp(path, pfx, strlen(pfx)) != 0)
        return -E_NOENT;
    if (!path[strlen(pfx)])
        return -E_NOENT;

    int fd = 0;
    for (const char *p = path + strlen(pfx); *p; p++) {
        if (*p < '0' || *p > '9')
            return -E_NOENT;
        fd = fd * 10 + (*p - '0');
        if (fd > 4096) /* no PROC_MAX_FD in the interface */
            return -E_NOENT;
    }
    return fd_node(fd, out);
}

/* ---- read -------------------------------------------------------------- */
/* Per-process files carry the pid in priv with the low bit set (marker) and
 * the next three bits selecting which file: 0 = cgroup, 1 = cmdline,
 * 2 = environ, 3 = stat.  Every real table entry points at static data, whose
 * kernel addresses never have the low bit set, so this cannot collide with
 * them.  Three selector bits (pid << 4) leave room for two more per-pid files
 * before the pid field would run into the sign bit on a 32-bit build. */
#define PIDPRIV_CGROUP  0
#define PIDPRIV_CMDLINE 1
#define PIDPRIV_ENVIRON 2
#define PIDPRIV_STAT    3
#define PIDPRIV_STATUS  4
#define PIDPRIV(pid, sel) \
    ((void *)(uintptr_t)((((uint64_t)(pid) << 4) | 1) | ((uint64_t)(sel) << 1)))
static int priv_pid(const void *priv)
{
    return (int)((uintptr_t)priv >> 4);
}
static int priv_sel(const void *priv)
{
    return (int)(((uintptr_t)priv >> 1) & 7);
}

/* Copy from another address space at va, through the HHDM.  A hole ends the
 * read early instead of faulting: the target may have unmapped the page or
 * never faulted it in, and a short read is what Linux reports too. */
static int32_t procfs_copy_proc_user(addrspace_t *as, void *dst, uint64_t va, uint64_t n)
{
    extern uint64_t g_hhdm;
    uint8_t       *d    = (uint8_t *)dst;
    uint64_t       done = 0;

    while (done < n) {
        uint64_t cur  = va + done;
        uint64_t phys = vmm_resolve(as, cur & ~0xFFFULL);
        if (!phys)
            break;
        uint64_t in_page = 0x1000 - (cur & 0xFFF);
        uint64_t chunk   = (n - done < in_page) ? (n - done) : in_page;
        memcpy(d + done, (const void *)(uintptr_t)(phys + g_hhdm + (cur & 0xFFF)), chunk);
        done += chunk;
    }
    return (int32_t)done;
}

static int32_t procfs_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    static char scratch[PROC_BUF];
    sbuf_t      s = {scratch, PROC_BUF, 0};

    if ((uintptr_t)n->priv & 1) {
        proc_t *p = proc_by_pid(priv_pid(n->priv));
        if (priv_sel(n->priv) == PIDPRIV_CMDLINE) {
            /* /proc/<pid>/cmdline: the NUL-separated, NUL-terminated
             * argument vector, exactly as Linux renders it.  A reader that
             * splits on NUL (ps, top, libproc) gets the argv; one that
             * prints raw bytes sees the program name followed by its args. */
            if (p && p->cmdline_len)
                for (uint32_t i = 0; i < p->cmdline_len && s.pos < PROC_BUF; i++)
                    sb_char(&s, p->cmdline[i]);
        } else if (priv_sel(n->priv) == PIDPRIV_ENVIRON) {
            /* /proc/<pid>/environ: the initial environment block, read out of
             * the target's own pages.  Linux gates this on ptrace-read access
             * -- the block routinely carries tokens, credentials embedded in
             * URLs and PATH overrides -- so: same euid, or CAP_SYS_PTRACE held
             * by the *reader*.  Reading your own environment always works. */
            if (!p || !p->as || p->env_end <= p->env_start)
                return 0;
            proc_t *me = proc_current();
            if (me && me != p) {
                cap_set_t caps = {me->cap_effective, me->cap_permitted, me->cap_inheritable};
                if (me->euid != p->euid && !cap_have(&caps, CAP_SYS_PTRACE))
                    return -E_ACCES;
            }
            uint64_t total = p->env_end - p->env_start;
            if (off >= total)
                return 0; /* end of file */
            uint64_t want = total - off;
            if (want > len)
                want = len;
            return procfs_copy_proc_user(p->as, buf, p->env_start + off, want);
        } else if (priv_sel(n->priv) == PIDPRIV_STAT) {
            /* /proc/<pid>/stat: the 52-field single line.  Rendered fresh on
             * every read like every other generated file, so a reader that
             * polls it sees the process's current state. */
            if (p)
                gen_pid_stat(&s, p);
        } else if (priv_sel(n->priv) == PIDPRIV_STATUS) {
            /* /proc/<pid>/status: the multi-line census systemd reads Uid:/
             * Gid:/CapEff: out of. */
            if (p)
                gen_pid_status(&s, p);
        } else if (p) {
            self_cgroup_line(&s, p);
        }
    } else {
        const procfile_t *f = (const procfile_t *)n->priv;
        if (!f)
            return -E_INVAL;
        f->gen(&s);
    }

    uint32_t size = (s.pos < PROC_BUF) ? s.pos : PROC_BUF;
    if (off >= size)
        return 0; /* end of file */

    uint32_t avail = size - (uint32_t)off;
    if (len > avail)
        len = avail;
    memcpy(buf, scratch + off, len);
    return (int32_t)len;
}

static const vfs_ops_t g_proc_ops = {.read = procfs_read, .write = NULL};

/* A directory's read is never called -- getdents64 goes through
 * procfs_readdir -- but the node needs non-NULL ops so an accidental read()
 * reports EISDIR-ish behaviour instead of dereferencing NULL. */
static int32_t procdir_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)n;
    (void)off;
    (void)buf;
    (void)len;
    return -E_ISDIR;
}

static const vfs_ops_t g_procdir_ops = {.read = procdir_read, .write = NULL};

/* ---- lookup ------------------------------------------------------------ */
/* Parse "/proc/<pid>[/cgroup]" into *pid.  Returns 0 when the path is a
 * numeric pid dir (optionally with the cgroup file below it), with *rest
 * pointing at what follows the pid ("", "/cgroup" or "/cgroup/..."), or a
 * negative errno when the path is not pid-shaped at all. */
static int pid_path_parse(const char *path, int *pid, const char **rest)
{
    if (!path || strncmp(path, "/proc/", 6) != 0)
        return -E_INVAL;
    const char *p = path + 6;
    if (*p < '0' || *p > '9')
        return -E_NOENT; /* not pid-shaped */
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (uint64_t)(*p - '0');
        if (v > (1u << 22))
            return -E_NOENT; /* absurd pid: give up quietly */
        p++;
    }
    if (!proc_by_pid((int)v))
        return -E_NOENT;
    *pid  = (int)v;
    *rest = p;
    return 0;
}

/* The last component of a path, which is what a directory entry is named. */
static const char *basename_of(const char *path)
{
    const char *slash = path;
    for (const char *p = path; *p; p++)
        if (*p == '/')
            slash = p + 1;
    return slash;
}

/* Build the node for one of the five pid-addressed files.  `name` is the bare
 * file name ("environ", "stat", ...).  Returns 1 on a hit, 0 if the name is
 * not one of them.  Used for /proc/<pid>/... and for the magic /proc/self/...
 * path, whose pid is resolved from proc_current() on every lookup. */
static int pid_file_node(const char *name, int pid, vfs_node_t *out)
{
    int sel;
    if (strcmp(name, "cgroup") == 0)       sel = PIDPRIV_CGROUP;
    else if (strcmp(name, "cmdline") == 0) sel = PIDPRIV_CMDLINE;
    else if (strcmp(name, "environ") == 0) sel = PIDPRIV_ENVIRON;
    else if (strcmp(name, "stat") == 0)    sel = PIDPRIV_STAT;
    else if (strcmp(name, "status") == 0)  sel = PIDPRIV_STATUS;
    else return 0;
    memset(out, 0, sizeof(*out));
    strncpy(out->name, name, VFS_NAME_MAX - 1);
    out->kind = VFS_FILE;
    out->ops  = &g_proc_ops;
    out->priv = PIDPRIV(pid, sel);
    out->size = 0;
    return 1;
}

/* Linux 的 uid/gid 映射文件：bwrap 在 user namespace 里写 uid_map/gid_map
 * （以及 setgroups）。内核不把 user namespace 隔离落地，这里提供符合 Linux
 * 文本格式、可写可读的节点，让 bwrap 的映射写入流程走完。 */
static int32_t nsmap_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    static const char map_line[] = "         0          0 4294967295\n";
    const char *text = map_line;
    uint32_t    size = (uint32_t)strlen(map_line);
    char        sg[] = "allow\n";
    if (n && n->name[0] == 's') {
        text = sg;
        size = (uint32_t)strlen(sg);
    }
    if (off >= size)
        return 0;
    uint32_t avail = size - (uint32_t)off;
    if (len > avail)
        len = avail;
    memcpy(buf, text + off, len);
    return (int32_t)len;
}

static int32_t nsmap_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)n;
    (void)off;
    (void)buf;
    return (int32_t)len; /* 映射不落到页表/凭据，但按 Linux 接受并报告写入字节数 */
}

static const vfs_ops_t g_nsmap_ops = {.read = nsmap_read, .write = nsmap_write};

static int nsmap_file_node(const char *name, vfs_node_t *out)
{
    if (strcmp(name, "uid_map") != 0 && strcmp(name, "gid_map") != 0 &&
        strcmp(name, "setgroups") != 0)
        return 0;
    memset(out, 0, sizeof(*out));
    strncpy(out->name, name, VFS_NAME_MAX - 1);
    out->kind = VFS_FILE;
    out->ops  = &g_nsmap_ops;
    out->size = 0;
    return 1;
}

int procfs_resolve(const char *path, vfs_node_t *out)
{
    if (!path || strncmp(path, "/proc", 5) != 0)
        return -E_INVAL;
    /* "/proc" itself, or something below it -- but not "/procfoo". */
    if (path[5] != '\0' && path[5] != '/')
        return -E_INVAL;

    for (int i = 0; i < NDIRS; i++) {
        if (strcmp(path, g_dirs[i]) != 0)
            continue;
        memset(out, 0, sizeof(*out));
        strncpy(out->name, basename_of(g_dirs[i]), VFS_NAME_MAX - 1);
        out->kind = VFS_DIR;
        out->ops  = &g_procdir_ops;
        out->priv = NULL;
        return 0;
    }

    /* /proc/self is a magic symlink (readlink returns the caller's pid), and
     * the files underneath it must exist by that name even though there is no
     * /proc/self directory node in g_dirs.  OpenRC's init.sh probes
     * /proc/self/environ before deciding whether procfs is mounted; without
     * this it always printed "Mounting /proc" and re-mounted. */
    if (strcmp(path, "/proc/self") == 0) {
        proc_t *me = proc_current();
        memset(out, 0, sizeof(*out));
        strncpy(out->name, "self", VFS_NAME_MAX - 1);
        out->kind   = VFS_SYMLINK;
        out->ops    = &g_fdlink_ops;
        out->e2.ino = 0xC000u + (uint32_t)(me ? me->pid : 0);
        return 0;
    }
    if (strncmp(path, "/proc/self/", 11) == 0) {
        const char *rest = path + 11;
        proc_t     *me   = proc_current();
        if (strcmp(rest, "fd") == 0) {
            memset(out, 0, sizeof(*out));
            strncpy(out->name, "fd", VFS_NAME_MAX - 1);
            out->kind = VFS_DIR;
            out->ops  = &g_procdir_ops;
            out->priv = NULL;
            return 0;
        }
        if (nsmap_file_node(rest, out))
            return 0;
        if (me && strchr(rest, '/') == NULL && pid_file_node(rest, me->pid, out))
            return 0;
        /* exe/root/cwd and fd/N are answered by procfs_fd_resolve below;
         * maps/mounts/mountinfo fall through to the g_files table. */
    }

    /* The per-descriptor links come before the file table: "/proc/self/fd/0"
     * is no entry in it. */
    {
        int r = procfs_fd_resolve(path, out);
        if (r >= 0 || r != -E_NOENT)
            return r;
    }

    {
        int pid;
        const char *entry;
        size_t elen;
        if (proc_ns_path_parse(path, &pid, &entry, &elen) == 0) {
            memset(out, 0, sizeof(*out));
            if (!entry) {
                strncpy(out->name, "ns", VFS_NAME_MAX - 1);
                out->kind = VFS_DIR;
                out->ops  = &g_procdir_ops;
                return 0;
            }
            int idx = ns_name_index(entry, elen);
            if (idx < 0)
                return -E_NOENT;
            out->kind   = VFS_SYMLINK;
            out->ops    = &g_fdlink_ops;
            out->e2.ino = g_ns_inos[idx];
            memcpy(out->name, entry, elen);
            out->name[elen] = '\0';
            return 0;
        }
    }

    /* Numeric pid directories: "/proc/<pid>" names the directory and
     * "/proc/<pid>/cgroup" the one per-process cgroup file.  Anything else
     * below a pid dir (Linux has many files there) is not present here. */
    {
        int         pid;
        const char *rest;
        int         r = pid_path_parse(path, &pid, &rest);
        if (r == 0) {
            memset(out, 0, sizeof(*out));
            if (rest[0] == '/' && nsmap_file_node(rest + 1, out))
                return 0;
            if (rest[0] == 0) {
                strncpy(out->name, path + 6, VFS_NAME_MAX - 1);
                out->kind = VFS_DIR;
                out->ops  = &g_procdir_ops;
                return 0;
            }
            if (strcmp(rest, "/cgroup") == 0) {
                strncpy(out->name, "cgroup", VFS_NAME_MAX - 1);
                out->kind = VFS_FILE;
                out->ops  = &g_proc_ops;
                out->priv = PIDPRIV(pid, PIDPRIV_CGROUP);
                out->size = 0;
                return 0;
            }
            if (strcmp(rest, "/cmdline") == 0) {
                strncpy(out->name, "cmdline", VFS_NAME_MAX - 1);
                out->kind = VFS_FILE;
                out->ops  = &g_proc_ops;
                out->priv = PIDPRIV(pid, PIDPRIV_CMDLINE);
                out->size = 0;
                return 0;
            }
            if (strcmp(rest, "/environ") == 0) {
                strncpy(out->name, "environ", VFS_NAME_MAX - 1);
                out->kind = VFS_FILE;
                out->ops  = &g_proc_ops;
                out->priv = PIDPRIV(pid, PIDPRIV_ENVIRON);
                out->size = 0;
                return 0;
            }
            if (strcmp(rest, "/stat") == 0) {
                strncpy(out->name, "stat", VFS_NAME_MAX - 1);
                out->kind = VFS_FILE;
                out->ops  = &g_proc_ops;
                out->priv = PIDPRIV(pid, PIDPRIV_STAT);
                out->size = 0;
                return 0;
            }
            if (strcmp(rest, "/status") == 0) {
                strncpy(out->name, "status", VFS_NAME_MAX - 1);
                out->kind = VFS_FILE;
                out->ops  = &g_proc_ops;
                out->priv = PIDPRIV(pid, PIDPRIV_STATUS);
                out->size = 0;
                return 0;
            }
            return -E_NOENT;
        }
        if (r != -E_NOENT)
            return r; /* not "/proc" shaped at all */
    }

    for (int i = 0; i < NFILES; i++) {
        if (strcmp(path, g_files[i].path) != 0)
            continue;
        memset(out, 0, sizeof(*out));
        strncpy(out->name, basename_of(g_files[i].path), VFS_NAME_MAX - 1);
        out->kind = VFS_FILE;
        out->ops  = &g_proc_ops;
        out->priv = (void *)&g_files[i];
        /* Linux reports size 0 for generated files and every reader copes by
         * reading until EOF; claiming a size we would have to render twice to
         * know would be worse. */
        out->size = 0;
        return 0;
    }

    /* Sysctl keys are writable files; they resolve like the generated ones
     * but carry a stored value and a write handler. */
    {
        sysctl_t *k = sysctl_find(path);
        if (k) {
            memset(out, 0, sizeof(*out));
            strncpy(out->name, basename_of(path), VFS_NAME_MAX - 1);
            out->kind = VFS_FILE;
            out->ops  = &g_sysctl_ops;
            out->priv = (void *)k;
            out->size = 0;
            return 0;
        }
    }

    /* Blobs are the one kind of procfs node that knows its size; it is a
     * stored byte count, not a rendered one. */
    for (int i = 0; i < g_nblobs; i++) {
        if (strcmp(path, g_blobs[i].path) != 0)
            continue;
        memset(out, 0, sizeof(*out));
        strncpy(out->name, basename_of(g_blobs[i].path), VFS_NAME_MAX - 1);
        out->kind = VFS_FILE;
        out->ops  = &g_blob_ops;
        out->priv = (void *)&g_blobs[i];
        out->size = g_blobs[i].size;
        return 0;
    }

    return -E_NOENT;
}

/* ---- readdir ----------------------------------------------------------- */
/* Is `path` a direct child of `dir`?  "/proc/net/dev" is a child of
 * "/proc/net" but not of "/proc", which is what keeps `ls /proc` from listing
 * the whole table flat. */
static int is_child_of(const char *dir, const char *path)
{
    size_t dl = strlen(dir);
    if (strncmp(path, dir, dl) != 0 || path[dl] != '/')
        return 0;
    for (const char *p = path + dl + 1; *p; p++)
        if (*p == '/')
            return 0;
    return 1;
}

int procfs_readdir(const char *dirpath, uint32_t index, char *name, uint8_t *type)
{
    /* A directory is either one of the well-known table dirs or a numeric
     * pid dir (which resolves only while the process exists). */
    {
        int npid;
        const char *nentry;
        size_t nlen;
        if (proc_ns_path_parse(dirpath, &npid, &nentry, &nlen) == 0 && !nentry) {
            uint32_t n = 0;
            if (index == n++) {
                strncpy(name, ".", VFS_NAME_MAX - 1);
                *type = DT_DIR;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "..", VFS_NAME_MAX - 1);
                *type = DT_DIR;
                return 0;
            }
            uint32_t k = index - n;
            if (k < (uint32_t)NNS) {
                strncpy(name, g_ns_names[k], VFS_NAME_MAX - 1);
                *type = DT_LNK;
                return 0;
            }
            return -E_NOENT;
        }
    }

    int is_dir = (strcmp(dirpath, "/proc/self") == 0 ||
                  strcmp(dirpath, "/proc/self/fd") == 0);
    for (int i = 0; i < NDIRS; i++)
        if (strcmp(dirpath, g_dirs[i]) == 0)
            is_dir = 1;
    if (!is_dir) {
        int         pid;
        const char *rest;
        if (pid_path_parse(dirpath, &pid, &rest) == 0 && rest[0] == 0)
            is_dir = 1;
    }
    if (!is_dir)
        return -E_NOTDIR;

    /* "." and ".." come first, as they do on a real directory: shells and
     * find(1) both notice when they are missing. */
    uint32_t n = 0;
    if (index == n++) {
        strncpy(name, ".", VFS_NAME_MAX - 1);
        *type = DT_DIR;
        return 0;
    }
    if (index == n++) {
        strncpy(name, "..", VFS_NAME_MAX - 1);
        *type = DT_DIR;
        return 0;
    }

    for (int i = 0; i < NDIRS; i++) {
        if (!is_child_of(dirpath, g_dirs[i]))
            continue;
        if (index == n++) {
            strncpy(name, basename_of(g_dirs[i]), VFS_NAME_MAX - 1);
            *type = DT_DIR;
            return 0;
        }
    }

    for (int i = 0; i < NFILES; i++) {
        if (!is_child_of(dirpath, g_files[i].path))
            continue;
        if (index == n++) {
            strncpy(name, basename_of(g_files[i].path), VFS_NAME_MAX - 1);
            *type = DT_REG;
            return 0;
        }
    }

    for (int i = 0; i < NSYSCTLS; i++) {
        if (!is_child_of(dirpath, g_sysctls[i].path))
            continue;
        if (index == n++) {
            strncpy(name, basename_of(g_sysctls[i].path), VFS_NAME_MAX - 1);
            *type = DT_REG;
            return 0;
        }
    }

    for (int i = 0; i < g_nblobs; i++) {
        if (!is_child_of(dirpath, g_blobs[i].path))
            continue;
        if (index == n++) {
            strncpy(name, basename_of(g_blobs[i].path), VFS_NAME_MAX - 1);
            *type = DT_REG;
            return 0;
        }
    }

    /* Everything /proc/self exposes resolves against the calling process, so
     * its listing matches /proc/<pid>: the fd dir, the five generated files
     * and the three per-process links.  (maps/mounts/mountinfo come from the
     * g_files loop above.) */
    if (strcmp(dirpath, "/proc/self") == 0) {
        static const char *const self_entries[] = {
            "fd", "cmdline", "cgroup", "environ", "exe", "root", "cwd", "stat", "status", "ns",
            "uid_map", "gid_map", "setgroups",
        };
        for (unsigned i = 0; i < sizeof(self_entries) / sizeof(self_entries[0]); i++) {
            if (index != n++)
                continue;
            const char *e = self_entries[i];
            strncpy(name, e, VFS_NAME_MAX - 1);
            name[VFS_NAME_MAX - 1] = 0;
            if (strcmp(e, "fd") == 0)
                *type = DT_DIR;
            else if (strcmp(e, "exe") == 0 || strcmp(e, "root") == 0 || strcmp(e, "cwd") == 0)
                *type = DT_LNK;
            else if (strcmp(e, "ns") == 0)
                *type = DT_DIR;
            else
                *type = DT_REG;
            return 0;
        }
    }

    /* /proc/self/fd: one entry per open descriptor of the *calling* process.
     * The links are also in g_dirs so the directory itself exists; contents
     * are this loop. */
    if (strcmp(dirpath, "/proc/self/fd") == 0) {
        proc_t *p = proc_current();
        if (p) {
            for (int fd = 0; fd < PROC_MAX_FD; fd++) {
                if (p->files->fds[fd] < 0)
                    continue;
                if (index == n++) {
                    char tmp[8];
                    int  k = 0;
                    int  v = fd;
                    do {
                        tmp[k++] = (char)('0' + v % 10);
                        v /= 10;
                    } while (v);
                    for (int w = 0; w < k; w++)
                        name[w] = tmp[k - 1 - w];
                    name[k] = 0;
                    *type   = DT_LNK;
                    return 0;
                }
            }
        }
    }

    /* A numeric pid dir lists its per-process files. */
    {
        int         pid;
        const char *rest;
        if (pid_path_parse(dirpath, &pid, &rest) == 0 && rest[0] == 0) {
            if (index == n++) {
                strncpy(name, "cmdline", VFS_NAME_MAX - 1);
                *type = DT_REG;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "cgroup", VFS_NAME_MAX - 1);
                *type = DT_REG;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "environ", VFS_NAME_MAX - 1);
                *type = DT_REG;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "exe", VFS_NAME_MAX - 1);
                *type = DT_LNK;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "root", VFS_NAME_MAX - 1);
                *type = DT_LNK;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "cwd", VFS_NAME_MAX - 1);
                *type = DT_LNK;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "stat", VFS_NAME_MAX - 1);
                *type = DT_REG;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "status", VFS_NAME_MAX - 1);
                *type = DT_REG;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "ns", VFS_NAME_MAX - 1);
                *type = DT_DIR;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "uid_map", VFS_NAME_MAX - 1);
                *type = DT_REG;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "gid_map", VFS_NAME_MAX - 1);
                *type = DT_REG;
                return 0;
            }
            if (index == n++) {
                strncpy(name, "setgroups", VFS_NAME_MAX - 1);
                *type = DT_REG;
                return 0;
            }
            return -E_NOENT;
        }
    }

    /* The top of /proc appends one directory per live process, in ascending
     * pid order, after the static entries. */
    if (strcmp(dirpath, "/proc") == 0 && index >= n) {
        if (index == n++) {
            strncpy(name, "self", VFS_NAME_MAX - 1);
            *type = DT_LNK;
            return 0;
        }
        uint32_t k    = index - n; /* k-th live pid (ascending) */
        int      last = 0;
        int      best = -1;
        for (;;) {
            best = -1;
            for (int i = 0; i < proc_capacity(); i++) {
                proc_t *q = proc_at(i);
                if (!q || q->state == PROC_UNUSED)
                    continue;
                if (q->pid > last && (best == -1 || q->pid < best))
                    best = q->pid;
            }
            if (best == -1)
                return -E_NOENT;
            if (k-- == 0)
                break;
            last = best;
        }
        char tmp[12];
        int  m = 0;
        int  v = best;
        do {
            tmp[m++] = (char)('0' + v % 10);
            v /= 10;
        } while (v);
        for (int w = 0; w < m; w++)
            name[w] = tmp[m - 1 - w];
        name[m] = 0;
        *type   = DT_DIR;
        return 0;
    }

    return -E_NOENT;
}

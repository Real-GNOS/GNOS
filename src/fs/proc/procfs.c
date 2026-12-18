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
    static const char *const names[CG_NCTRLS] = {"cpu", "pids", "memory"};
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

static void gen_self_cgroup(sbuf_t *s)
{
    self_cgroup_line(s, proc_current());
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
        if (hi == USER_STACK_TOP)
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
    {"/proc/devices", gen_devices},
    {"/proc/subsystems", gen_subsystems},
    {"/proc/modules", gen_modules},
    {"/proc/cgroups", gen_cgroups},
    {"/proc/self/cgroup", gen_self_cgroup},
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
    uint32_t size = (uint32_t)strlen(k->val) + 1; /* include the newline */
    if (off >= size)
        return 0;
    uint32_t avail = size - (uint32_t)off;
    if (len > avail)
        len = avail;
    memcpy(buf, k->val + off, len);
    return (int32_t)len;
}

static int32_t sysctl_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)off; /* sysctl writes always target the whole value */
    sysctl_t *k = (sysctl_t *)n->priv;
    if (!k)
        return -E_INVAL;
    /* sysctl(8) writes the value followed by a newline; keep the bytes as
     * given but drop a trailing newline so the stored value stays clean. */
    if (len >= sizeof(k->val))
        return -E_INVAL;
    memcpy(k->val, buf, len);
    k->val[len] = '\0';
    while (len > 0 && (k->val[len - 1] == '\n' || k->val[len - 1] == '\r'))
        k->val[--len] = '\0';
    return (int32_t)len;
}

static const vfs_ops_t g_sysctl_ops = {.read = sysctl_read, .write = sysctl_write};

/* The directories.  There are few enough to list rather than derive. */
static const char *g_dirs[] = {
    "/proc",
    "/proc/net",
    "/proc/self",
    "/proc/self/fd",
    "/proc/boot",
    "/proc/sys",
    "/proc/sys/kernel",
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

/* 匹配 "/proc/self/exe" 或 "/proc/<pid>/exe"：命中时 *out 指向对应任务
 * （进程已退出或不是 exe 路径时为 NULL），返回 1；不匹配返回 0。 */
static int proc_exe_match(const char *path, proc_t **out)
{
    if (strcmp(path, "/proc/self/exe") == 0) {
        *out = proc_current();
        return 1;
    }
    if (strncmp(path, "/proc/", 6) != 0)
        return 0;
    const char *q = path + 6;
    if (*q < '0' || *q > '9')
        return 0;
    int pid = 0;
    while (*q >= '0' && *q <= '9') {
        pid = pid * 10 + (*q - '0');
        if (pid > (1 << 22))
            return 0;
        q++;
    }
    if (strcmp(q, "/exe") != 0)
        return 0;
    *out = proc_by_pid(pid);
    return 1;
}

int procfs_readlink(const char *path, char *buf, uint32_t cap)
{
    /* /proc/self/exe 与 /proc/<pid>/exe：该任务最后一次 exec 装入的镜像。 */
    proc_t *exe_owner;
    if (proc_exe_match(path, &exe_owner)) {
        if (!exe_owner || !exe_owner->exe_path[0])
            return -E_NOENT;
        if (cap == 0)
            return -E_INVAL;
        uint32_t n = (uint32_t)strlen(exe_owner->exe_path);
        if (n > cap - 1)
            n = cap - 1;
        memcpy(buf, exe_owner->exe_path, n);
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
    return vfs_path_of_fd(fd, buf, cap);
}

static int procfs_fd_resolve(const char *path, vfs_node_t *out)
{
    /* /proc/self/exe 与 /proc/<pid>/exe：只作为符号链接节点存在，目标由
     * readlink 提供（execve 另有 /proc/self/exe 的直接分发）。 */
    proc_t *exe_owner;
    if (proc_exe_match(path, &exe_owner)) {
        if (!exe_owner)
            return -E_NOENT;
        memset(out, 0, sizeof(*out));
        strncpy(out->name, "exe", VFS_NAME_MAX - 1);
        out->kind   = VFS_SYMLINK;
        out->ops    = &g_fdlink_ops;
        out->e2.ino = 0x9000 + (uint32_t)exe_owner->pid;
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
 * the next bit selecting which file: 0 = cgroup, 1 = cmdline.  Every real
 * table entry points at static data, whose kernel addresses never have the
 * low bit set, so this cannot collide with them. */
#define PIDPRIV_CGROUP  0
#define PIDPRIV_CMDLINE 1
#define PIDPRIV(pid, sel) \
    ((void *)(uintptr_t)((((uint64_t)(pid) << 2) | 1) | ((uint64_t)(sel) << 1)))
static int priv_pid(const void *priv)
{
    return (int)((uintptr_t)priv >> 2);
}
static int priv_sel(const void *priv)
{
    return (int)(((uintptr_t)priv >> 1) & 1);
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

    /* The per-descriptor links come before the file table: "/proc/self/fd/0"
     * is no entry in it. */
    {
        int r = procfs_fd_resolve(path, out);
        if (r >= 0 || r != -E_NOENT)
            return r;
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
    int is_dir = 0;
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

    /* /proc/self 下的 exe 链接（指向调用者当前的可执行文件）。 */
    if (strcmp(dirpath, "/proc/self") == 0) {
        if (index == n++) {
            strncpy(name, "exe", VFS_NAME_MAX - 1);
            *type = DT_LNK;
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
                if (p->fds[fd] < 0)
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
                strncpy(name, "exe", VFS_NAME_MAX - 1);
                *type = DT_LNK;
                return 0;
            }
            return -E_NOENT;
        }
    }

    /* The top of /proc appends one directory per live process, in ascending
     * pid order, after the static entries. */
    if (strcmp(dirpath, "/proc") == 0 && index >= n) {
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

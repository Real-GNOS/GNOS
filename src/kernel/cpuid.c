/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cpuid.c — x86 CPUID: a small kernel API and the /dev/cpu/N/cpuid device.
 * (GPLv2)
 *
 * Kernel side (cpuid.h) is the usual Linux pair: cpuid() for a leaf and
 * cpuid_count() for a leaf with a subleaf.  Everything else in the tree that
 * needs CPU features calls those directly.
 *
 * User side follows Linux's arch/x86/kernel/cpuid.c: a character device per
 * online CPU, published through the chrdev registry (GNOS's devtmpfs).  The
 * file position is the input: its low 32 bits are EAX (the leaf) and its high
 * 32 bits are ECX (the subleaf).  A read must be a multiple of 16 bytes; each
 * 16-byte chunk returns EAX, EBX, ECX, EDX in that order and advances the leaf
 * by one, so reading several chunks walks consecutive leaves.  The CPU number
 * is the device minor, so CPU 0 is /dev/cpu/0/cpuid.
 *
 * Linux executes the instruction on the named CPU via smp_call_function_single.
 * GNOS has no cross-CPU call facility, so this implementation runs CPUID on
 * whichever core the reader is on; on the homogeneous x86-64 machines GNOS
 * targets every core reports the same leaves.  That deviation is intentional
 * and documented rather than hidden.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/cpuid.h>
#include <gnos/chrdev.h>
#include <gnos/smp.h>
#include <gnos/vfs.h>
#include <gnos/proc.h>
#include <gnos/debugcon.h>

#define CPUID_MAJOR 26 /* Linux's major for /dev/cpu/N/cpuid */
#define CPUID_REGS  16 /* four 32-bit registers per leaf */

/* ---- kernel API ------------------------------------------------------- */
void cpuid_count(uint32_t leaf, uint32_t subleaf, uint32_t *a, uint32_t *b, uint32_t *c,
                 uint32_t *d)
{
    asm volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(subleaf));
}

void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    cpuid_count(leaf, 0, a, b, c, d);
}

/* ---- the character device -------------------------------------------- */
static int32_t cpuid_read(struct vfs_node *n, uint64_t off, void *buf, uint32_t len)
{
    proc_t *p = proc_current();

    /* The minor is the CPU this node names; only publish online CPUs, so a
     * node for an offline one would be a bug rather than a normal case. */
    uint32_t minor = (uint32_t)(n->rdev & 0xff);
    if (minor >= MAX_CPUS || !g_cpu[minor].online)
        return -E_NODEV;
    (void)p;

    if (len == 0 || (len % CPUID_REGS) != 0)
        return -E_INVAL; /* Linux rejects a partial register set */
    if (!user_buf_ok(p ? p->as : NULL, (uint64_t)(uintptr_t)buf, len, 1))
        return -E_FAULT;

    uint8_t *out  = (uint8_t *)buf;
    uint64_t pos  = off;
    int32_t  done = 0;
    while ((uint32_t)done < len) {
        uint32_t a, b, c, d;
        cpuid_count((uint32_t)pos, (uint32_t)(pos >> 32), &a, &b, &c, &d);
        memcpy(out + done, &a, 4);
        memcpy(out + done + 4, &b, 4);
        memcpy(out + done + 8, &c, 4);
        memcpy(out + done + 12, &d, 4);
        done += CPUID_REGS;
        pos++; /* next 16-byte chunk reports the next leaf */
    }
    return done;
}

/* Linux's no_seek_end_llseek: the absolute position is the input EAX/ECX.
 * vfs_file_seek resolves SEEK_CUR for us and rejects SEEK_END. */
static int64_t cpuid_seek(struct vfs_node *n, int64_t off, int whence)
{
    (void)n;
    (void)whence;
    if (off < 0)
        return -E_INVAL;
    return off;
}

static const vfs_ops_t g_cpuid_ops = {
    .read = cpuid_read,
    .seek = cpuid_seek,
};

/* "cpu/<n>" for the registry's dir field, built without snprintf so this
 * file needs no formatting header. */
static void cpuid_dir(char *out, uint32_t cpu)
{
    out[0] = 'c';
    out[1] = 'p';
    out[2] = 'u';
    out[3] = '/';
    int i  = 4;
    if (cpu >= 10)
        out[i++] = (char)('0' + cpu / 10);
    out[i++] = (char)('0' + cpu % 10);
    out[i]   = 0;
}

void cpuid_init(void)
{
    for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
        if (!g_cpu[cpu].online)
            continue;
        char dir[16];
        cpuid_dir(dir, cpu);
        cdev_add_vfs(dir, "cpuid", CPUID_MAJOR, cpu, 1, 0600, 0, 0, &g_cpuid_ops, NULL);
    }
    dbg_puts("CPUID: /dev/cpu/N/cpuid ready\r\n");
}

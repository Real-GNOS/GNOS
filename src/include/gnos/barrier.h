/* SPDX-License-Identifier: GPL-2.0 */
/*
 * barrier.h — CPU memory-ordering primitives. (GPLv2)
 *
 * A driver that shares memory with a device must publish its writes before
 * the indices the device reads, and read the indices the device writes
 * before the data those indices guard.  x86's strong memory model (TSO)
 * happens to preserve the store-store and load-load orderings the split
 * virtqueue protocol needs, but the VirtIO spec is written for every
 * architecture, and no CPU model stops the compiler from reordering plain
 * accesses.  Each fence below therefore carries the "memory" clobber: the
 * CPU instruction orders the hardware, the clobber orders the compiler.
 *
 * Where the split virtqueue uses them (see src/drivers/virtio/):
 *   - after writing a descriptor chain, before bumping avail->idx: wmb()
 *   - after observing a new used->idx, before reading the used element or
 *     the descriptors it references: rmb()
 *   - mb() is reserved for teardown paths, where the device may still be
 *     touching memory the driver is about to hand back.
 *
 * Spin loops polling a volatile device field already get their compiler
 * barrier from io_delay()'s own "memory" clobber (src/include/gnos/io.h);
 * these three serve the publish/consume points the spec names.
 */
#ifndef GNOS_BARRIER_H
#define GNOS_BARRIER_H

/* Full barrier: every access before it is ordered before every access after. */
static inline void mb(void)
{
    asm volatile("mfence" ::: "memory");
}

/* Store barrier: stores before it are observed before stores after it. */
static inline void wmb(void)
{
    asm volatile("sfence" ::: "memory");
}

/* Load barrier: loads before it are observed before loads after it. */
static inline void rmb(void)
{
    asm volatile("lfence" ::: "memory");
}

#endif

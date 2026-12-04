/* SPDX-License-Identifier: GPL-2.0 */
/*
 * rmap.h — reverse mappings: which virtual addresses name a physical frame.
 * (GPLv2)
 *
 * A PTE tells you where a virtual page goes; it cannot tell you who else maps
 * the same frame.  COW break, reclaim and teardown all ask that question.  The
 * old code answered it with a frame refcount, which said "how many" but not
 * "who" -- so it could not find the other mappings to invalidate.  rmap keeps
 * the answer: for each tracked frame, a list of (address space, virtual page)
 * holders, from a fixed pool so it never allocates on a fault path.
 */
#ifndef GNUCOS_RMAP_H
#define GNUCOS_RMAP_H

#include <stdint.h>

struct addrspace;

/* One (as, va) mapping of a frame.  Registered at fork/map time, removed at
 * unmap/COW-break; a frame with no holders is simply absent from the table. */
int rmap_add(uint64_t frame, struct addrspace *as, uint64_t va);
int rmap_del(uint64_t frame, struct addrspace *as, uint64_t va);

/* How many mappings a frame currently has, or 0 when untracked. */
uint32_t rmap_count(uint64_t frame);

/* Drop every holder belonging to `as` (called when an address space dies). */
void rmap_drop_as(struct addrspace *as);

/* Host-style self-test: a few frames, a few spaces, counts and drops. */
void rmap_selftest(void);

#endif /* GNUCOS_RMAP_H */

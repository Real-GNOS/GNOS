/* SPDX-License-Identifier: GPL-2.0 */
/*
 * rmap.c — reverse mappings (frame -> virtual holders). (GPLv2)
 *
 * A fixed pool of holders chained by frame hash.  The frame refcount in vmm.c
 * is kept for the shared/COW bookkeeping that already works; rmap is the
 * complementary "who maps this frame" answer, so reclaim can later walk every
 * holder rather than guess from a count.  Nothing here allocates, which is
 * what makes it safe on a page-fault path.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/rmap.h>
#include <gnos/vmm.h>
#include <gnos/heap.h>
#include <gnos/kstring.h>
#include <gnos/debugcon.h>

#define RMAP_BUCKETS 1024u
#define RMAP_SLOTS   8192u

typedef struct rmap_slot {
    uint64_t          frame;
    uint64_t          va;
    struct addrspace *as;
    struct rmap_slot *next; /* chain within a bucket */
    int               used;
} rmap_slot_t;

static rmap_slot_t  g_slots[RMAP_SLOTS];
static rmap_slot_t *g_buckets[RMAP_BUCKETS];

static unsigned rmap_hash(uint64_t frame)
{
    uint64_t h = (frame >> 12) * 0x9E3779B97F4A7C15ULL;
    return (unsigned)((h >> 32) & (RMAP_BUCKETS - 1));
}

static rmap_slot_t *rmap_find(uint64_t frame, struct addrspace *as, uint64_t va,
                              rmap_slot_t **prev_out)
{
    rmap_slot_t *prev = NULL;
    for (rmap_slot_t *s = g_buckets[rmap_hash(frame)]; s; s = s->next) {
        if (s->frame == frame && s->as == as && s->va == va) {
            if (prev_out)
                *prev_out = prev;
            return s;
        }
        prev = s;
    }
    return NULL;
}

int rmap_add(uint64_t frame, struct addrspace *as, uint64_t va)
{
    frame &= ~0xFFFULL;
    va &= ~0xFFFULL;
    if (rmap_find(frame, as, va, NULL))
        return 0; /* already mapped */

    rmap_slot_t *s = NULL;
    for (uint32_t i = 0; i < RMAP_SLOTS; i++) {
        if (!g_slots[i].used) {
            s = &g_slots[i];
            break;
        }
    }
    if (!s)
        return -1; /* pool exhausted: caller keeps its old behaviour */

    s->frame     = frame;
    s->va        = va;
    s->as        = as;
    s->used      = 1;
    unsigned h   = rmap_hash(frame);
    s->next      = g_buckets[h];
    g_buckets[h] = s;
    return 0;
}

int rmap_del(uint64_t frame, struct addrspace *as, uint64_t va)
{
    frame &= ~0xFFFULL;
    va &= ~0xFFFULL;
    rmap_slot_t *prev = NULL;
    rmap_slot_t *s    = rmap_find(frame, as, va, &prev);
    if (!s)
        return -1;

    unsigned h = rmap_hash(frame);
    if (prev)
        prev->next = s->next;
    else
        g_buckets[h] = s->next;
    s->used  = 0;
    s->as    = NULL;
    s->frame = 0;
    return 0;
}

uint32_t rmap_count(uint64_t frame)
{
    frame &= ~0xFFFULL;
    uint32_t n = 0;
    for (rmap_slot_t *s = g_buckets[rmap_hash(frame)]; s; s = s->next)
        if (s->frame == frame)
            n++;
    return n;
}

void rmap_drop_as(struct addrspace *as)
{
    if (!as)
        return;
    for (uint32_t i = 0; i < RMAP_SLOTS; i++) {
        rmap_slot_t *s = &g_slots[i];
        if (!s->used || s->as != as)
            continue;
        unsigned     h    = rmap_hash(s->frame);
        rmap_slot_t *prev = NULL;
        for (rmap_slot_t *c = g_buckets[h]; c; c = c->next) {
            if (c == s) {
                if (prev)
                    prev->next = s->next;
                else
                    g_buckets[h] = s->next;
                break;
            }
            prev = c;
        }
        s->used  = 0;
        s->as    = NULL;
        s->frame = 0;
    }
}

void rmap_selftest(void)
{
    struct addrspace *a     = (struct addrspace *)0x1000;
    struct addrspace *b     = (struct addrspace *)0x2000;
    uint64_t          frame = 0x500000;

    rmap_add(frame, a, 0x400000);
    rmap_add(frame, b, 0x400000);
    rmap_add(frame, a, 0x400000); /* duplicate must not count */
    dbg_puts("RMAP: two holders=");
    dbg_puts_dec(rmap_count(frame));
    dbg_puts(" (want 2)\r\n");

    rmap_del(frame, a, 0x400000);
    dbg_puts("RMAP: after one del=");
    dbg_puts_dec(rmap_count(frame));
    dbg_puts(" (want 1)\r\n");

    rmap_drop_as(b);
    dbg_puts("RMAP: after drop_as=");
    dbg_puts_dec(rmap_count(frame));
    dbg_puts(" (want 0)\r\n");
}

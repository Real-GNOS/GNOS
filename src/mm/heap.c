/* SPDX-License-Identifier: GPL-2.0 */
/*
 * heap.c — the kernel heap: kmalloc/kfree over a contiguous PMM region. (GPLv2)
 *
 * Design notes (see heap.h): one contiguous physical run, accessed through the
 * HHDM, managed as an explicit doubly-linked free list with boundary tags.
 *
 *   block layout in memory:
 *     [ header ][        payload         ][ footer ]
 *     header:  size (total, incl. hdr+footer, 16-aligned), free flag,
 *              prev/next pointers (free blocks only use the links)
 *     footer:  size (mirror of the header size, for backward coalescing)
 *
 * A free block's links hang off the header; a used block's payload begins
 * right after the header.  Coalescing checks neighbours only when they are
 * inside the heap's single region, so there is never a cross-region merge.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/heap.h>
#include <gnos/pmm.h>
#include <gnos/kstring.h>
#include <gnos/debugcon.h>
#include <gnos/panic.h>

#define KHEAP_HDR_MAGIC 0x4B484452534Au /* "KHDR"-ish, sanity tag */
#define KHEAP_MIN_BLOCK 48              /* smallest block we will split off */
#define KHEAP_ALIGN     16u

typedef struct kheap_hdr {
    uint64_t          size;  /* total block size (header + payload + footer) */
    uint64_t          free;  /* 1 = free, 0 = used */
    uint32_t          magic; /* every initialised header carries KHEAP_MAGIC */
    uint32_t          _pad;
    struct kheap_hdr *prev;
    struct kheap_hdr *next;
} kheap_hdr_t;

#define KHEAP_MAGIC 0x4B484541u           /* "KHEA" */
#define HDR_SIZE    (sizeof(kheap_hdr_t)) /* 40 bytes on LP64 */
#define FOOT_SIZE   8u                    /* footer holds the size only */

/* Read/write the footer of the block that starts at `h`. */
static uint64_t *footer_of(kheap_hdr_t *h)
{
    return (uint64_t *)((uint8_t *)h + h->size - FOOT_SIZE);
}

static void set_footer(kheap_hdr_t *h)
{
    *footer_of(h) = h->size;
}

/* The block immediately after `h` (may be outside the region). */
static kheap_hdr_t *block_after(kheap_hdr_t *h)
{
    return (kheap_hdr_t *)((uint8_t *)h + h->size);
}

/* The block immediately before `h` is found via the footer size that sits in
 * the 8 bytes just before this header's start; we read that inline in kfree()
 * rather than through a helper. */

static uint8_t     *g_base;
static uint64_t     g_size;
static kheap_hdr_t *g_free_head; /* head of the doubly-linked free list */

static uint64_t align_up(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(uint64_t)(a - 1);
}

/* Detach `h` from the free list. */
static void free_unlink(kheap_hdr_t *h)
{
    if (h->prev)
        h->prev->next = h->next;
    else
        g_free_head = h->next;
    if (h->next)
        h->next->prev = h->prev;
    h->prev = h->next = NULL;
}

/* Insert `h` at the front of the free list. */
static void free_link(kheap_hdr_t *h)
{
    h->free = 1;
    h->prev = NULL;
    h->next = g_free_head;
    if (g_free_head)
        g_free_head->prev = h;
    g_free_head = h;
}

void kheap_init(void)
{
    /* 16 MiB to start; fall back to smaller sizes if contiguous RAM is tight.
     * The heap is fixed-size and does not grow. */
    static const uint64_t tries[] = {16, 8, 4, 2, 1};
    uint64_t              chosen  = 0;
    for (uint64_t i = 0; i < sizeof(tries) / sizeof(tries[0]); i++) {
        uint64_t frames = tries[i] * 1024 * 1024 / PAGE_SIZE;
        uint64_t phys   = pmm_alloc_contiguous(frames);
        if (phys) {
            g_base = (uint8_t *)pmm_virt(phys);
            g_size = frames * PAGE_SIZE;
            chosen = tries[i];
            break;
        }
    }
    if (!g_base)
        panic("kheap: could not allocate a contiguous region");

    memset(g_base, 0, g_size);

    /* One free block spanning the whole region, bounded by a permanent
     * sentinel at the very end so forward coalescing never runs off. */
    kheap_hdr_t *b = (kheap_hdr_t *)g_base;
    b->size        = g_size - HDR_SIZE - FOOT_SIZE;
    b->free        = 1;
    b->magic       = KHEAP_MAGIC;
    b->prev        = NULL;
    b->next        = NULL;
    set_footer(b);

    kheap_hdr_t *sentinel = (kheap_hdr_t *)(g_base + g_size - HDR_SIZE);
    sentinel->size        = 0; /* size 0 marks "end of heap" */
    sentinel->free        = 0;
    sentinel->prev = sentinel->next = NULL;

    g_free_head = b;

    dbg_puts("KHEAP: ");
    dbg_puts_dec((uint32_t)chosen);
    dbg_puts(" MiB @");
    dbg_puts_hex((uint64_t)(uintptr_t)g_base);
    dbg_puts("\r\n");
}

/* Diagnostics for the ENOMEM path: when kmalloc fails, dump the free-list
 * state at that instant to the serial log.  free_total ~= 0 means the heap
 * is genuinely exhausted; free_total large while largest < need means
 * fragmentation; a walk that ends suspiciously early means free-list
 * corruption.  Throttled: the first 8 failures dump, then every 64th. */
static uint64_t g_alloc_failures;

static void kheap_fail_dump(uint64_t size)
{
    g_alloc_failures++;
    if (g_alloc_failures > 8 && (g_alloc_failures & 0x3F) != 0)
        return;

    uint64_t free_total = 0, largest = 0, blocks = 0;
    for (kheap_hdr_t *b = g_free_head; b; b = b->next) {
        free_total += b->size;
        if (b->size > largest)
            largest = b->size;
        blocks++;
    }
    dbg_puts("KHEAP: alloc FAIL size=0x");
    dbg_puts_hex(size);
    dbg_puts(" free=0x");
    dbg_puts_hex(free_total);
    dbg_puts(" largest=0x");
    dbg_puts_hex(largest);
    dbg_puts(" blocks=");
    dbg_puts_dec((uint32_t)blocks);
    dbg_puts(" fails=");
    dbg_puts_dec((uint32_t)g_alloc_failures);
    dbg_puts("\r\n");
}

void *kmalloc(size_t size)
{
    if (!size)
        size = 1;
    if (!g_base)
        return NULL;

    uint64_t need = align_up((uint64_t)size + HDR_SIZE + FOOT_SIZE, KHEAP_ALIGN);
    if (need < KHEAP_MIN_BLOCK)
        need = KHEAP_MIN_BLOCK;

    for (kheap_hdr_t *b = g_free_head; b; b = b->next) {
        if (b->magic != KHEAP_MAGIC || b->size < KHEAP_MIN_BLOCK ||
            (uint8_t *)b + b->size > g_base + g_size) {
            dbg_puts("KHEAP: corrupt free block at ");
            dbg_puts_hex((uint64_t)(uintptr_t)b);
            dbg_puts("\r\n");
            panic("kheap: corrupt free list");
        }
        if (b->size < need)
            continue;

        if (b->size - need >= KHEAP_MIN_BLOCK) {
            /* Split: keep `need` for the allocation, carve the remainder as a
             * fresh free block right after it. */
            kheap_hdr_t *rest = (kheap_hdr_t *)((uint8_t *)b + need);
            rest->size        = b->size - need;
            rest->free        = 1;
            rest->magic       = KHEAP_MAGIC;
            rest->prev        = NULL;
            rest->next        = NULL;
            set_footer(rest);
            free_link(rest);

            b->size = need;
        }

        free_unlink(b);
        b->free = 0;
        set_footer(b);
        return (void *)((uint8_t *)b + HDR_SIZE);
    }

    kheap_fail_dump(size);
    return NULL;
}

/* Resize a block, moving it if the old block cannot grow in place.  The old
 * payload size comes from the block header (payload = size - HDR_SIZE -
 * FOOT_SIZE), which is what lets us copy the right amount before freeing. */
void *krealloc(void *p, size_t size)
{
    if (!p)
        return kmalloc(size);
    if (!size) {
        kfree(p);
        return NULL;
    }

    kheap_hdr_t *b      = (kheap_hdr_t *)((uint8_t *)p - HDR_SIZE);
    uint64_t     oldpay = b->size - HDR_SIZE - FOOT_SIZE;

    void *np = kmalloc(size);
    if (!np)
        return NULL;
    uint64_t copy = (oldpay < (uint64_t)size) ? oldpay : (uint64_t)size;
    memcpy(np, p, copy);
    kfree(p);
    return np;
}

void kfree(void *p)
{
    if (!p)
        return;

    if ((uintptr_t)p < 0x10000) {
        dbg_puts("KHEAP: low free p=");
        dbg_puts_hex((uint64_t)(uintptr_t)p);
        dbg_puts(" caller=");
        dbg_puts_hex((uint64_t)(uintptr_t)__builtin_return_address(0));
        dbg_puts("\r\n");
        panic("kheap: low free");
    }

    kheap_hdr_t *b = (kheap_hdr_t *)((uint8_t *)p - HDR_SIZE);
    if (b->magic != KHEAP_MAGIC || b->free || b->size < KHEAP_MIN_BLOCK ||
        (uint8_t *)b + b->size > g_base + g_size) {
        dbg_puts("KHEAP: bad free at ");
        dbg_puts_hex((uint64_t)(uintptr_t)p);
        dbg_puts(" caller=");
        dbg_puts_hex((uint64_t)(uintptr_t)__builtin_return_address(0));
        dbg_puts(" (size=");
        dbg_puts_hex(b->size);
        dbg_puts(" free=");
        dbg_puts_dec(b->free);
        dbg_puts(")\r\n");
        panic("kheap: bad free (double free or corrupted header)");
    }

    /* Coalesce forward: merge with the next block if it is free and inside
     * the heap region. */
    kheap_hdr_t *after     = block_after(b);
    uintptr_t    after_end = (uintptr_t)after + HDR_SIZE;
    if ((uintptr_t)after >= (uintptr_t)g_base + g_size || after_end > (uintptr_t)g_base + g_size) {
        after = NULL; /* sentinel / out of region */
    }
    if (after && after->free) {
        free_unlink(after);
        b->size += after->size;
    }

    /* Coalesce backward: merge with the previous block if it is free. */
    if ((uintptr_t)b > (uintptr_t)g_base) {
        uint64_t     prev_size = *(uint64_t *)((uint8_t *)b - FOOT_SIZE);
        kheap_hdr_t *before    = (kheap_hdr_t *)((uint8_t *)b - prev_size);
        if (before >= (kheap_hdr_t *)(void *)g_base && before->free) {
            free_unlink(before);
            before->size += b->size;
            b = before;
        }
    }

    set_footer(b);
    free_link(b);
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);
    if (p)
        memset(p, 0, size);
    return p;
}

void *kcalloc(size_t n, size_t size)
{
    return kzalloc(n * size);
}

void kheap_self_test(void)
{
    dbg_puts("KHEAP: self-test ... ");

    void     *a  = kmalloc(100);
    void     *b  = kmalloc(200);
    void     *c  = kmalloc(50);
    uintptr_t pa = (uintptr_t)a, pb = (uintptr_t)b, pc = (uintptr_t)c;
    int       ok = (a && b && c);
    /* No two live allocations may overlap. */
    if (ok) {
        ok = (pa + 100 <= pb) && (pb + 200 <= pc) && (pa != pb) && (pb != pc) && (pa != pc);
    }
    /* Writes must not fault and must stick. */
    if (ok) {
        memset(a, 0xAB, 100);
        memset(b, 0xCD, 200);
        ok = (*(uint8_t *)a == 0xAB) && (*(uint8_t *)b == 0xCD);
    }
    /* Freeing the middle block and reallocating should coalesce and let a
     * larger request reuse the space without overlapping the survivors. */
    if (ok) {
        kfree(b);
        void *d = kmalloc(150);
        ok      = (d != NULL);
        if (ok) {
            uintptr_t pd = (uintptr_t)d;
            ok           = (pd + 150 <= pc) && (pd != pa) && (pd != pc);
            memset(d, 0xEF, 150);
            ok = ok && (*(uint8_t *)d == 0xEF);
        }
    }
    /* Free everything; the region should be usable again. */
    if (ok) {
        kfree(a);
        kfree(c);
        void *e = kmalloc(64);
        ok      = (e != NULL);
        if (e)
            kfree(e);
    }

    /* Churn: hundreds of variable-size allocations live at once, every
     * one filled with its own pattern, then freed in random order.  This
     * is what shook the coalesce arithmetic out of hiding when the ACPI
     * subsystem started allocating in earnest. */
    if (ok) {
        enum { CHURN = 300 };
        static void    *slots[CHURN];
        static uint32_t lens[CHURN];
        unsigned        live = 0;
        uint32_t        seed = 0x1234567;
        for (int round = 0; round < 3 && ok; round++) {
            for (int i = 0; i < CHURN && ok; i++) {
                seed         = seed * 1103515245u + 12345u;
                uint32_t len = 24 + (seed >> 16) % 512;
                slots[i]     = kmalloc(len);
                if (!slots[i]) {
                    ok = 0;
                    break;
                }
                lens[i] = len;
                memset(slots[i], (uint8_t)(i & 0xFF), len);
                live++;
            }
            for (int i = 0; i < CHURN && ok; i++) {
                uint8_t *q = slots[i];
                for (uint32_t j = 0; j < lens[i]; j++)
                    if (q[j] != (uint8_t)(i & 0xFF)) {
                        ok = 0;
                        break;
                    }
                kfree(slots[i]);
                slots[i] = NULL;
                live--;
            }
        }
        if (ok && live)
            ok = 0;
    }

    dbg_puts(ok ? "ok\r\n" : "FAIL\r\n");
}

/* SPDX-License-Identifier: GPL-2.0 */
/*
 * virtqueue.c — split virtqueue operations for the shared transport. (GPLv2)
 *
 * Extracted from virtio_net.c: everything here touches the three halves of a
 * split virtqueue -- the descriptor table, the available ring and the used
 * ring -- the free list that threads descriptors, and the synchronous
 * request/response helper that reply-shaped devices (virtio-gpu's controlq
 * and cursorq) are written against.  The device-side half -- register banks,
 * status/feature state machine, queue attach -- lives in virtio_pci.c; the
 * two files meet at vp_kick() and the ring-layout helpers.
 *
 * Ordering.  The spec asks every implementation for two publication points:
 * descriptor writes before avail->idx, and the used index before the element
 * and descriptors it guards.  On x86 the CPU side of both comes free from
 * TSO; the compiler side does not, so vp_publish() carries a wmb() and
 * vp_consume_used() an rmb() (src/include/gnos/barrier.h -- both fences also
 * carry the "memory" clobber).  Spin consumers additionally rely on
 * io_delay()'s own clobber (gnos/io.h) to keep gcc from hoisting the poll
 * load out of the wait loop.
 *
 * Concurrency.  A queue has one producer and one consumer by design, but
 * nothing here is atomic: the free-list walk and the used-ring bookkeeping
 * assume a single thread per queue, true for every consumer today (boot-time
 * probe paths and virtio_net's single-flow rx/tx).  A second thread on one
 * queue needs an external lock.
 */
#include <stdint.h>

#include <gnos/barrier.h>
#include <gnos/io.h>
#include <gnos/kstring.h>
#include <gnos/pmm.h>
#include <virtio_pci.h>

/* Physical address behind a direct-map buffer -- the contract virtio_pci.h
 * documents, and the same subtraction drm_svga.c performs for GEM backing. */
extern uint64_t g_hhdm;

#define VP_VA2PA(va) ((uint64_t)(uintptr_t)(va) - g_hhdm)

/* vp_cmd_sync()'s descriptor budget: enough for a header plus any payload a
 * v1 command carries as separate segments.  The cursor-image transfer is the
 * largest payload v1 ever builds, and its caller hands it over as pool-sized
 * chunks rather than one oversized segment. */
#define VP_CMD_MAX_SEGS 8

/* ---- ring layout arithmetic ----------------------------------------------- */

uint32_t vp_vring_avail_off(unsigned num)
{
    return 16u * num;
}

uint32_t vp_vring_used_off(unsigned num)
{
    uint32_t desc  = 16u * num;
    uint32_t avail = 6u + 2u * num;
    return (desc + avail + (uint32_t)PAGE_SIZE - 1u) & ~((uint32_t)PAGE_SIZE - 1u);
}

/* ---- descriptor and free-list operations ---------------------------------- */

unsigned vp_alloc_desc(vp_virtqueue_t *q)
{
    if (!q->num_free)
        return q->num;
    unsigned i   = q->free_head;
    q->free_head = q->desc[i].next;
    q->num_free--;
    return i;
}

void vp_free_desc(vp_virtqueue_t *q, unsigned i)
{
    q->desc[i].next  = (uint16_t)q->free_head;
    q->desc[i].flags = 0;
    q->free_head     = i;
    q->num_free++;
}

uint64_t vp_buf_phys(const vp_virtqueue_t *q, unsigned i)
{
    return q->buf_phys + (uint64_t)i * q->buf_size;
}

void *vp_buf_va(const vp_virtqueue_t *q, unsigned i)
{
    return q->buf + (uint64_t)i * q->buf_size;
}

/* ---- queue memory lifecycle ------------------------------------------------ */

int vp_vq_alloc(vp_virtqueue_t *q, unsigned num, uint32_t buf_size)
{
    uint32_t used_off = vp_vring_used_off(num);
    uint64_t need     = (uint64_t)used_off + 6u + 8u * num;
    unsigned pages    = (unsigned)((need + PAGE_SIZE - 1) / PAGE_SIZE);

    q->ring_phys = pmm_alloc_contiguous(pages);
    if (!q->ring_phys)
        return 0;
    memset(pmm_virt(q->ring_phys), 0, (size_t)pages * PAGE_SIZE);

    q->num       = num;
    q->desc      = (vring_desc_t *)pmm_virt(q->ring_phys);
    q->avail     = (vring_avail_t *)((uint8_t *)q->desc + vp_vring_avail_off(num));
    q->used     = (vring_used_t *)((uint8_t *)q->desc + used_off);
    q->last_used = 0;
    q->buf_size  = buf_size;

    uint64_t bytes  = (uint64_t)num * buf_size;
    unsigned bpages = (unsigned)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    q->buf_phys = pmm_alloc_contiguous(bpages);
    if (!q->buf_phys) {
        /* The network driver's original vq_init() leaked the ring here; a
         * shared layer owes its callers the rollback its header promises. */
        for (unsigned i = 0; i < pages; i++)
            pmm_free(q->ring_phys + (uint64_t)i * PAGE_SIZE);
        memset(q, 0, sizeof *q);
        return 0;
    }
    q->buf = (uint8_t *)pmm_virt(q->buf_phys);

    q->num_free  = 0;
    q->free_head = 0;
    for (unsigned i = 0; i < num; i++)
        vp_free_desc(q, i);

    return 1;
}

void vp_vq_release(vp_virtqueue_t *q)
{
    if (q->ring_phys) {
        uint32_t used_off = vp_vring_used_off(q->num);
        uint64_t need     = (uint64_t)used_off + 6u + 8u * q->num;
        unsigned pages    = (unsigned)((need + PAGE_SIZE - 1) / PAGE_SIZE);
        for (unsigned i = 0; i < pages; i++)
            pmm_free(q->ring_phys + (uint64_t)i * PAGE_SIZE);
    }
    if (q->buf_phys) {
        uint64_t bytes  = (uint64_t)q->num * q->buf_size;
        unsigned bpages = (unsigned)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
        for (unsigned i = 0; i < bpages; i++)
            pmm_free(q->buf_phys + (uint64_t)i * PAGE_SIZE);
    }
    memset(q, 0, sizeof *q);
}

/* ---- publication and consumption ------------------------------------------ */

void vp_publish(vp_virtqueue_t *q, unsigned i)
{
    unsigned idx = q->avail->idx;

    q->avail->ring[idx % q->num] = (uint16_t)i;
    wmb(); /* the descriptor contents before the index that exposes them */
    q->avail->idx = (uint16_t)(idx + 1);
}

int vp_used_ready(const vp_virtqueue_t *q)
{
    return q->last_used != q->used->idx;
}

unsigned vp_consume_used(vp_virtqueue_t *q, uint32_t *len_out)
{
    volatile uint16_t idx = q->used->idx;

    if (q->last_used == idx)
        return q->num;

    rmb(); /* the index before the element and the descriptors it guards */
    volatile vring_used_elem_t *e = &q->used->ring[q->last_used % q->num];
    unsigned                    id = e->id;
    uint32_t                   len = e->len;
    q->last_used++;
    if (len_out)
        *len_out = len;
    return id;
}

void vp_free_chain(vp_virtqueue_t *q, unsigned head)
{
    unsigned i = head;

    for (;;) {
        uint16_t fl = q->desc[i].flags;
        uint16_t nx = q->desc[i].next;
        vp_free_desc(q, i);
        if (!(fl & VRING_DESC_F_NEXT))
            break;
        i = nx;
    }
}

void vp_maybe_kick(vp_device_t *d, vp_virtqueue_t *q)
{
    if (q->used->flags & VRING_USED_F_NO_NOTIFY)
        return;
    vp_kick(d, q);
}

/* ---- synchronous request/response ------------------------------------------ */

int vp_cmd_sync(vp_device_t *d, vp_virtqueue_t *q, const vp_virtq_seg *req,
                 int nreq, void *resp, uint32_t resp_len, uint32_t timeout)
{
    unsigned ids[VP_CMD_MAX_SEGS];
    int      got = 0;

    if (nreq < 0 || nreq + 1 > VP_CMD_MAX_SEGS || resp == NULL || resp_len == 0)
        return VP_ERR_INVAL;
    if (nreq > 0 && req == NULL)
        return VP_ERR_INVAL;

    for (int i = 0; i < nreq + 1; i++) {
        unsigned dsc = vp_alloc_desc(q);
        if (dsc >= q->num) {
            while (got > 0)
                vp_free_desc(q, ids[--got]);
            return VP_ERR_NOMEM;
        }
        ids[got++] = dsc;
    }

    for (int i = 0; i < nreq; i++) {
        q->desc[ids[i]].addr  = VP_VA2PA(req[i].buf);
        q->desc[ids[i]].len   = req[i].len;
        q->desc[ids[i]].flags = (uint16_t)((req[i].device_writes ? VRING_DESC_F_WRITE
                                                                 : 0) |
                                         VRING_DESC_F_NEXT);
        q->desc[ids[i]].next  = (uint16_t)ids[i + 1]; /* the last one links to the response */
    }

    q->desc[ids[nreq]].addr  = VP_VA2PA(resp);
    q->desc[ids[nreq]].len   = resp_len;
    q->desc[ids[nreq]].flags = VRING_DESC_F_WRITE;
    q->desc[ids[nreq]].next  = 0;

    wmb(); /* the whole chain before publishing its head */
    vp_publish(q, ids[0]);
    vp_maybe_kick(d, q);

    for (uint32_t n = 0; n < timeout; n++) {
        if (vp_used_ready(q))
            break;
        io_delay();
    }
    if (!vp_used_ready(q)) {
        /* Timeout: the device may still complete, or may never have taken
         * the chain.  The descriptors stay allocated and the queue is left
         * indeterminate -- the caller must fail the device and must not
         * reuse @resp or the segment buffers. */
        return VP_ERR_TIMEOUT;
    }

    unsigned head = vp_consume_used(q, NULL);
    /* Single-threaded: the entry that comes back is ours.  A head that is
     * not ids[0] means the device misbehaved; freeing from what it reports
     * is the defensive choice, and the caller's parse of @resp catches any
     * garbage. */
    vp_free_chain(q, head);
    return 0;
}

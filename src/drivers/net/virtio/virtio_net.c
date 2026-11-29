/* SPDX-License-Identifier: GPL-2.0 */
/*
 * virtio_net.c — VirtIO network device, modern and legacy transports. (GPLv2)
 *
 * A modern VirtIO PCI function does not expose a fixed register window.  Its
 * four register banks (common config, notify, ISR and device config) are
 * described by vendor-specific PCI capabilities, each naming a BAR and an
 * offset inside it.  The legacy transport is the older fixed I/O-BAR layout.
 * QEMU gives a transitional device for `-device virtio-net-pci` and a
 * modern-only one when `disable-legacy=on` is added; both are handled here.
 *
 * Each virtqueue is a descriptor table, an available ring and a used ring in
 * physically contiguous memory.  The driver publishes a descriptor index on
 * the available ring and the device reports completion on the used ring; no
 * descriptor carries a "done" bit.  Two queues are used: 0 receives and 1
 * transmits.  Every frame is preceded by a zeroed 10-byte virtio_net_hdr,
 * because no offload or mergeable-buffer feature is negotiated.
 */
#include "virtio_net.h"
#include "nic.h"
#include "pci.h"
#include "io.h"
#include "idt.h"
#include "pmm.h"
#include "kstring.h"
#include "timer.h"
#include "debugcon.h"
#include "net.h"
#include "proc.h"

#define VIRTIO_VENDOR_ID       0x1AF4
#define VIRTIO_DEV_NET_MODERN  0x1041
#define VIRTIO_DEV_NET_LEGACY  0x1000

/* VirtIO PCI capability types. */
#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG    3
#define VIRTIO_PCI_CAP_DEVICE_CFG 4

/* Device status bits. */
#define VIRTIO_STATUS_ACKNOWLEDGE 1
#define VIRTIO_STATUS_DRIVER      2
#define VIRTIO_STATUS_DRIVER_OK   4
#define VIRTIO_STATUS_FEATURES_OK 8
#define VIRTIO_STATUS_FAILED      128

/* Feature bits. */
#define VIRTIO_NET_F_MAC        5
#define VIRTIO_NET_F_STATUS     16
#define VIRTIO_F_VERSION_1      32
#define VIRTIO_MSI_NO_VECTOR    0xFFFF

/* Descriptor flags and used-ring flags. */
#define VRING_DESC_F_NEXT       1
#define VRING_DESC_F_WRITE      2
#define VRING_USED_F_NO_NOTIFY  1

/* Modern common-configuration offsets. */
#define VIO_CMN_DEV_FEAT_SEL   0
#define VIO_CMN_DEV_FEAT       4
#define VIO_CMN_DRV_FEAT_SEL   8
#define VIO_CMN_DRV_FEAT       12
#define VIO_CMN_CFG_MSIX_VEC   16
#define VIO_CMN_NUM_QUEUES     18
#define VIO_CMN_DEV_STATUS     20
#define VIO_CMN_QUEUE_SEL      22
#define VIO_CMN_QUEUE_SIZE     24
#define VIO_CMN_QUEUE_MSIX_VEC 26
#define VIO_CMN_QUEUE_ENABLE   28
#define VIO_CMN_QUEUE_NOTIFY   30
#define VIO_CMN_QUEUE_DESC     32
#define VIO_CMN_QUEUE_AVAIL    40
#define VIO_CMN_QUEUE_USED     48

/* Legacy I/O-BAR offsets. */
#define VIO_LEG_HOST_FEAT      0x00
#define VIO_LEG_GUEST_FEAT     0x04
#define VIO_LEG_QUEUE_PFN      0x08
#define VIO_LEG_QUEUE_NUM      0x0C
#define VIO_LEG_QUEUE_SEL      0x0E
#define VIO_LEG_QUEUE_NOTIFY   0x10
#define VIO_LEG_DEV_STATUS     0x12
#define VIO_LEG_ISR            0x13
#define VIO_LEG_DEV_CFG        20

/* Device-config offsets for a network device. */
#define VIO_NET_CFG_MAC        0
#define VIO_NET_CFG_STATUS     6

#define VIO_RX_QUEUE_MAX  128
#define VIO_TX_QUEUE_MAX  64
#define VIO_TX_TIMEOUT    2000000

typedef struct {
    int               is_io;
    volatile uint8_t *mem;
    uint16_t          io;
} vio_bar_t;

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vring_desc_t;

typedef struct {
    volatile uint16_t flags;
    volatile uint16_t idx;
    volatile uint16_t ring[];
} vring_avail_t;

typedef struct {
    volatile uint32_t id;
    volatile uint32_t len;
} vring_used_elem_t;

typedef struct {
    volatile uint16_t      flags;
    volatile uint16_t      idx;
    volatile vring_used_elem_t ring[];
} vring_used_t;

typedef struct {
    unsigned      num;
    unsigned      num_free;
    unsigned      free_head;
    unsigned      last_used;
    vring_desc_t *desc;
    vring_avail_t *avail;
    vring_used_t  *used;
    uint16_t      notify_off;
    uint64_t      ring_phys;
    uint8_t      *buf;
    uint64_t      buf_phys;
    uint32_t      buf_size;
} virtq_t;

static int      g_ok;
static int      g_modern;
static int      g_has_status;
static uint8_t  g_mac[6];
static uint8_t  g_irq;
static uint16_t g_num_queues;

static vio_bar_t g_common;
static uint32_t  g_common_off;
static vio_bar_t g_notify;
static uint32_t  g_notify_off;
static uint32_t  g_notify_mult;
static vio_bar_t g_isr;
static uint32_t  g_isr_off;
static vio_bar_t g_devcfg;
static uint32_t  g_devcfg_off;
static uint16_t  g_ioaddr;

static uint64_t  g_hdr_phys;
static virtq_t   g_rxq;
static virtq_t   g_txq;
static uint64_t  g_tx_frames;
static uint64_t  g_rx_frames;
static uint64_t  g_irqs;

static const uint8_t *virtio_net_mac(void);
static int virtio_net_link_up(void);
static int virtio_net_send(const void *frame, uint16_t len);
static uint16_t virtio_net_recv(void *buf, uint16_t max);
static int virtio_net_selftest(void);

/* One cache per BAR.  All four modern capabilities commonly point into the
 * same BAR, and mapping it four times would leak page tables for no gain. */
static vio_bar_t g_bar_cache[6];
static uint8_t   g_bar_state[6]; /* 0 unknown, 1 I/O, 2 memory, 3 failed */

static inline uint8_t vio_read8(const vio_bar_t *b, uint32_t off)
{
    return b->is_io ? inb((uint16_t)(b->io + off))
                    : *(volatile uint8_t *)(b->mem + off);
}

static inline uint16_t vio_read16(const vio_bar_t *b, uint32_t off)
{
    return b->is_io ? inw((uint16_t)(b->io + off))
                    : *(volatile uint16_t *)(b->mem + off);
}

static inline uint32_t vio_read32(const vio_bar_t *b, uint32_t off)
{
    return b->is_io ? inl((uint16_t)(b->io + off))
                    : *(volatile uint32_t *)(b->mem + off);
}

static inline void vio_write8(const vio_bar_t *b, uint32_t off, uint8_t v)
{
    if (b->is_io)
        outb((uint16_t)(b->io + off), v);
    else
        *(volatile uint8_t *)(b->mem + off) = v;
}

static inline void vio_write16(const vio_bar_t *b, uint32_t off, uint16_t v)
{
    if (b->is_io)
        outw((uint16_t)(b->io + off), v);
    else
        *(volatile uint16_t *)(b->mem + off) = v;
}

static inline void vio_write32(const vio_bar_t *b, uint32_t off, uint32_t v)
{
    if (b->is_io)
        outl((uint16_t)(b->io + off), v);
    else
        *(volatile uint32_t *)(b->mem + off) = v;
}

static void vio_write64(const vio_bar_t *b, uint32_t off, uint64_t v)
{
    if (b->is_io) {
        outl((uint16_t)(b->io + off), (uint32_t)v);
        outl((uint16_t)(b->io + off + 4), (uint32_t)(v >> 32));
    } else {
        *(volatile uint64_t *)(b->mem + off) = v;
    }
}

static uint8_t vio_get_status(void)
{
    return g_modern ? vio_read8(&g_common, g_common_off + VIO_CMN_DEV_STATUS)
                    : inb((uint16_t)(g_ioaddr + VIO_LEG_DEV_STATUS));
}

static void vio_set_status(uint8_t v)
{
    if (g_modern)
        vio_write8(&g_common, g_common_off + VIO_CMN_DEV_STATUS, v);
    else
        outb((uint16_t)(g_ioaddr + VIO_LEG_DEV_STATUS), v);
}

/* half 0 is feature bits 0..31; half 1 is bits 32..63.  Legacy hardware has
 * no second half and this driver never needs a feature above bit 31 there. */
static uint32_t vio_dev_feature(int half)
{
    if (g_modern) {
        vio_write32(&g_common, g_common_off + VIO_CMN_DEV_FEAT_SEL,
                    (uint32_t)half);
        return vio_read32(&g_common, g_common_off + VIO_CMN_DEV_FEAT);
    }
    return half ? 0u : inl((uint16_t)(g_ioaddr + VIO_LEG_HOST_FEAT));
}

static void vio_set_feature(int half, uint32_t v)
{
    if (g_modern) {
        vio_write32(&g_common, g_common_off + VIO_CMN_DRV_FEAT_SEL,
                    (uint32_t)half);
        vio_write32(&g_common, g_common_off + VIO_CMN_DRV_FEAT, v);
    } else if (!half) {
        outl((uint16_t)(g_ioaddr + VIO_LEG_GUEST_FEAT), v);
    }
}

static uint8_t vio_devcfg_read8(uint32_t off)
{
    return g_modern ? vio_read8(&g_devcfg, g_devcfg_off + off)
                    : inb((uint16_t)(g_ioaddr + VIO_LEG_DEV_CFG + off));
}

static uint8_t vio_read_isr(void)
{
    return g_modern ? vio_read8(&g_isr, g_isr_off)
                    : inb((uint16_t)(g_ioaddr + VIO_LEG_ISR));
}

static void vio_kick(const virtq_t *q, unsigned qidx)
{
    if (g_modern) {
        uint32_t off = q->notify_off;
        if (g_notify_mult)
            off *= g_notify_mult;
        vio_write16(&g_notify, g_notify_off + off, (uint16_t)qidx);
    } else {
        outw((uint16_t)(g_ioaddr + VIO_LEG_QUEUE_NOTIFY), (uint16_t)qidx);
    }
}

static void vq_free_desc(virtq_t *q, unsigned i)
{
    q->desc[i].next  = (uint16_t)q->free_head;
    q->desc[i].flags = 0;
    q->free_head     = i;
    q->num_free++;
}

static unsigned vq_alloc_desc(virtq_t *q)
{
    if (!q->num_free)
        return q->num;
    unsigned i = q->free_head;
    q->free_head = q->desc[i].next;
    q->num_free--;
    return i;
}

static void vq_publish(virtq_t *q, unsigned i)
{
    unsigned idx = q->avail->idx;
    q->avail->ring[idx % q->num] = (uint16_t)i;
    q->avail->idx = (uint16_t)(idx + 1);
}

static void vq_maybe_kick(virtq_t *q, unsigned qidx)
{
    if (q->used->flags & VRING_USED_F_NO_NOTIFY)
        return;
    vio_kick(q, qidx);
}

static uint32_t vring_avail_off(unsigned num)
{
    return 16u * num;
}

static uint32_t vring_used_off(unsigned num)
{
    uint32_t desc  = 16u * num;
    uint32_t avail = 6u + 2u * num;
    return (desc + avail + (uint32_t)PAGE_SIZE - 1u) &
           ~((uint32_t)PAGE_SIZE - 1u);
}

static int vq_init(virtq_t *q, unsigned num, uint32_t buf_size)
{
    uint32_t used_off = vring_used_off(num);
    uint64_t need     = (uint64_t)used_off + 6u + 8u * num;
    unsigned pages    = (unsigned)((need + PAGE_SIZE - 1) / PAGE_SIZE);

    q->ring_phys = pmm_alloc_contiguous(pages);
    if (!q->ring_phys)
        return 0;
    memset(pmm_virt(q->ring_phys), 0, (size_t)pages * PAGE_SIZE);

    q->num       = num;
    q->desc      = (vring_desc_t *)pmm_virt(q->ring_phys);
    q->avail     = (vring_avail_t *)((uint8_t *)q->desc + vring_avail_off(num));
    q->used      = (vring_used_t *)((uint8_t *)q->desc + used_off);
    q->last_used = 0;
    q->buf_size  = buf_size;

    uint64_t bytes  = (uint64_t)num * buf_size;
    unsigned bpages = (unsigned)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    q->buf_phys     = pmm_alloc_contiguous(bpages);
    if (!q->buf_phys)
        return 0;
    q->buf = (uint8_t *)pmm_virt(q->buf_phys);

    q->num_free  = 0;
    q->free_head = 0;
    for (unsigned i = 0; i < num; i++)
        vq_free_desc(q, i);

    return 1;
}

static uint64_t vq_buf_phys(const virtq_t *q, unsigned i)
{
    return q->buf_phys + (uint64_t)i * q->buf_size;
}

static void vq_attach(virtq_t *q, unsigned qidx)
{
    if (g_modern) {
        vio_write16(&g_common, g_common_off + VIO_CMN_QUEUE_SEL,
                    (uint16_t)qidx);
        vio_write16(&g_common, g_common_off + VIO_CMN_QUEUE_SIZE,
                    (uint16_t)q->num);
        vio_write16(&g_common, g_common_off + VIO_CMN_QUEUE_MSIX_VEC,
                    VIRTIO_MSI_NO_VECTOR);
        vio_write64(&g_common, g_common_off + VIO_CMN_QUEUE_DESC,
                    q->ring_phys);
        vio_write64(&g_common, g_common_off + VIO_CMN_QUEUE_AVAIL,
                    q->ring_phys + vring_avail_off(q->num));
        vio_write64(&g_common, g_common_off + VIO_CMN_QUEUE_USED,
                    q->ring_phys + vring_used_off(q->num));
        vio_write16(&g_common, g_common_off + VIO_CMN_QUEUE_ENABLE, 1);
        q->notify_off = vio_read16(&g_common,
                                   g_common_off + VIO_CMN_QUEUE_NOTIFY);
    } else {
        outw((uint16_t)(g_ioaddr + VIO_LEG_QUEUE_SEL), (uint16_t)qidx);
        outl((uint16_t)(g_ioaddr + VIO_LEG_QUEUE_PFN),
             (uint32_t)(q->ring_phys / PAGE_SIZE));
        q->notify_off = (uint16_t)qidx;
    }
}

static int vio_map_bar(const pci_dev_t *d, uint8_t idx, vio_bar_t *out)
{
    if (idx > 5)
        return 0;
    if (g_bar_state[idx] == 3)
        return 0;
    if (g_bar_state[idx] == 0) {
        if (d->bar[idx] & 1) {
            uint16_t io = pci_bar_io(d, idx);
            if (!io) {
                g_bar_state[idx] = 3;
                return 0;
            }
            g_bar_cache[idx].is_io = 1;
            g_bar_cache[idx].io    = io;
            g_bar_cache[idx].mem   = (volatile uint8_t *)0;
            g_bar_state[idx]       = 1;
        } else {
            uint64_t va = pci_map_bar(d, idx);
            if (!va) {
                g_bar_state[idx] = 3;
                return 0;
            }
            g_bar_cache[idx].is_io = 0;
            g_bar_cache[idx].io    = 0;
            g_bar_cache[idx].mem   = (volatile uint8_t *)(uintptr_t)va;
            g_bar_state[idx]       = 2;
        }
    }
    *out = g_bar_cache[idx];
    return 1;
}

static int cap_map(const pci_dev_t *d, uint8_t cap_off, vio_bar_t *bar,
                   uint32_t *off_out, uint32_t *len_out)
{
    uint8_t  bar_idx = (uint8_t)(pci_cfg_read8(d, (uint16_t)(cap_off + 4)) & 0x7);
    uint32_t o = (uint32_t)pci_cfg_read8(d, (uint16_t)(cap_off + 8)) |
                 ((uint32_t)pci_cfg_read8(d, (uint16_t)(cap_off + 9)) << 8) |
                 ((uint32_t)pci_cfg_read8(d, (uint16_t)(cap_off + 10)) << 16) |
                 ((uint32_t)pci_cfg_read8(d, (uint16_t)(cap_off + 11)) << 24);
    uint32_t l = (uint32_t)pci_cfg_read8(d, (uint16_t)(cap_off + 12)) |
                 ((uint32_t)pci_cfg_read8(d, (uint16_t)(cap_off + 13)) << 8) |
                 ((uint32_t)pci_cfg_read8(d, (uint16_t)(cap_off + 14)) << 16) |
                 ((uint32_t)pci_cfg_read8(d, (uint16_t)(cap_off + 15)) << 24);

    if (bar_idx > 5 || l == 0)
        return 0;
    if (!vio_map_bar(d, bar_idx, bar))
        return 0;

    *off_out = o;
    if (len_out)
        *len_out = l;
    return 1;
}

static int find_caps(const pci_dev_t *d)
{
    int have_common = 0, have_notify = 0, have_isr = 0, have_devcfg = 0;

    for (uint8_t off = 0;
         (off = pci_find_next_cap(d, PCI_CAP_ID_VENDOR_SPECIFIC, off)) != 0;) {
        uint8_t type = pci_cfg_read8(d, (uint16_t)(off + 3));
        switch (type) {
        case VIRTIO_PCI_CAP_COMMON_CFG:
            have_common = cap_map(d, off, &g_common, &g_common_off, NULL);
            break;
        case VIRTIO_PCI_CAP_NOTIFY_CFG:
            have_notify = cap_map(d, off, &g_notify, &g_notify_off, NULL);
            if (have_notify)
                g_notify_mult =
                    (uint32_t)pci_cfg_read8(d, (uint16_t)(off + 16)) |
                    ((uint32_t)pci_cfg_read8(d, (uint16_t)(off + 17)) << 8) |
                    ((uint32_t)pci_cfg_read8(d, (uint16_t)(off + 18)) << 16) |
                    ((uint32_t)pci_cfg_read8(d, (uint16_t)(off + 19)) << 24);
            break;
        case VIRTIO_PCI_CAP_ISR_CFG:
            have_isr = cap_map(d, off, &g_isr, &g_isr_off, NULL);
            break;
        case VIRTIO_PCI_CAP_DEVICE_CFG:
            have_devcfg = cap_map(d, off, &g_devcfg, &g_devcfg_off, NULL);
            break;
        default:
            break;
        }
    }

    return have_common && have_notify && have_isr && have_devcfg;
}

static void rx_post_all(virtq_t *q)
{
    for (unsigned i = 0; i < q->num; i++) {
        q->desc[i].addr  = vq_buf_phys(q, i);
        q->desc[i].len   = q->buf_size;
        q->desc[i].flags = VRING_DESC_F_WRITE;
        q->desc[i].next  = 0;
        vq_publish(q, i);
    }
    q->num_free = 0;
}

static void rx_post_one(virtq_t *q, unsigned i)
{
    q->desc[i].addr  = vq_buf_phys(q, i);
    q->desc[i].len   = q->buf_size;
    q->desc[i].flags = VRING_DESC_F_WRITE;
    q->desc[i].next  = 0;
    vq_publish(q, i);
    vio_kick(q, VIRTIO_NET_Q_RX);
}

static void tx_reap(void)
{
    virtq_t *q = &g_txq;

    while (q->last_used != q->used->idx) {
        volatile vring_used_elem_t *e = &q->used->ring[q->last_used % q->num];
        unsigned i = e->id;
        q->last_used++;

        for (;;) {
            uint16_t fl = q->desc[i].flags;
            uint16_t nx = q->desc[i].next;
            vq_free_desc(q, i);
            if (!(fl & VRING_DESC_F_NEXT))
                break;
            i = nx;
        }
    }
}

static void virtio_irq(regs_t *r)
{
    (void)r;
    uint8_t isr = vio_read_isr();
    if (!isr)
        return;

    g_irqs++;

    if (isr & 0x1) {
        net_poll();
        sched_wake_reason(WAIT_NET);
    }
    if (isr & 0x2) {
        dbg_puts("virtio_net: link ");
        dbg_puts(virtio_net_link_up() ? "up\r\n" : "down\r\n");
    }
}

static const uint8_t *virtio_net_mac(void)
{
    return g_mac;
}

static int virtio_net_link_up(void)
{
    if (!g_ok)
        return 0;
    if (!g_has_status)
        return 1;

    uint16_t st = (uint16_t)(vio_devcfg_read8(VIO_NET_CFG_STATUS) |
                             ((uint16_t)vio_devcfg_read8(VIO_NET_CFG_STATUS + 1) << 8));
    return (st & 0x1) ? 1 : 0;
}

static int virtio_net_send(const void *frame, uint16_t len)
{
    if (!g_ok || len == 0 || len > VIRTIO_NET_MAX_FRAME)
        return 0;

    tx_reap();

    unsigned hdr = vq_alloc_desc(&g_txq);
    if (hdr >= g_txq.num) {
        tx_reap();
        hdr = vq_alloc_desc(&g_txq);
        if (hdr >= g_txq.num)
            return 0;
    }
    unsigned pkt = vq_alloc_desc(&g_txq);
    if (pkt >= g_txq.num) {
        vq_free_desc(&g_txq, hdr);
        return 0;
    }

    g_txq.desc[hdr].addr  = g_hdr_phys;
    g_txq.desc[hdr].len   = VIRTIO_NET_HDR_LEN;
    g_txq.desc[hdr].flags = VRING_DESC_F_NEXT;
    g_txq.desc[hdr].next  = (uint16_t)pkt;

    memcpy(g_txq.buf + (uint64_t)pkt * g_txq.buf_size, frame, len);
    g_txq.desc[pkt].addr  = vq_buf_phys(&g_txq, pkt);
    g_txq.desc[pkt].len   = len;
    g_txq.desc[pkt].flags = 0;
    g_txq.desc[pkt].next  = 0;

    vq_publish(&g_txq, hdr);
    vq_maybe_kick(&g_txq, VIRTIO_NET_Q_TX);

    for (unsigned n = 0; n < VIO_TX_TIMEOUT; n++) {
        if (g_txq.last_used != g_txq.used->idx) {
            tx_reap();
            g_tx_frames++;
            return 1;
        }
        io_delay();
    }
    return 0;
}

static uint16_t virtio_net_recv(void *buf, uint16_t max)
{
    virtq_t *q = &g_rxq;
    if (!g_ok)
        return 0;

    if (q->last_used == q->used->idx)
        return 0;

    volatile vring_used_elem_t *e = &q->used->ring[q->last_used % q->num];
    unsigned id  = e->id;
    uint32_t len = e->len;
    q->last_used++;

    if (len <= VIRTIO_NET_HDR_LEN || len > q->buf_size) {
        rx_post_one(q, id);
        return 0;
    }

    uint32_t flen = len - VIRTIO_NET_HDR_LEN;
    if (flen > max)
        flen = max;
    memcpy(buf, q->buf + (uint64_t)id * q->buf_size + VIRTIO_NET_HDR_LEN,
           flen);

    rx_post_one(q, id);
    g_rx_frames++;
    return (uint16_t)flen;
}

#define ETHERTYPE_ARP 0x0806

static const uint8_t IP_SELF[4] = {10, 0, 2, 15};
static const uint8_t IP_GW[4]   = {10, 0, 2, 2};

static uint16_t recv_wait(void *buf, uint16_t max, int tries)
{
    for (int n = 0; n < tries; n++) {
        uint16_t len = virtio_net_recv(buf, max);
        if (len)
            return len;
        io_delay();
    }
    return 0;
}

static int test_arp(void)
{
    static uint8_t got[VIRTIO_NET_BUF_SIZE];
    uint8_t        f[42];

    if (!virtio_net_link_up()) {
        dbg_puts("virtio_net: ARP skipped (no link)\r\n");
        return 1;
    }

    memset(f, 0, sizeof f);
    memset(f + 0, 0xFF, 6);
    memcpy(f + 6, g_mac, 6);
    f[12] = ETHERTYPE_ARP >> 8;
    f[13] = ETHERTYPE_ARP & 0xFF;
    f[14] = 0x00;
    f[15] = 0x01;
    f[16] = 0x08;
    f[17] = 0x00;
    f[18] = 6;
    f[19] = 4;
    f[20] = 0x00;
    f[21] = 0x01;
    memcpy(f + 22, g_mac, 6);
    memcpy(f + 28, IP_SELF, 4);
    memcpy(f + 38, IP_GW, 4);

    if (!virtio_net_send(f, sizeof f)) {
        dbg_puts("virtio_net: ARP FAIL (request never left the device)\r\n");
        return 0;
    }

    for (int round = 0; round < 40; round++) {
        uint16_t len = recv_wait(got, sizeof got, 20000);
        if (!len || len < 42)
            continue;
        if ((uint16_t)((got[12] << 8) | got[13]) != ETHERTYPE_ARP)
            continue;
        if (got[20] != 0x00 || got[21] != 0x02)
            continue;
        if (memcmp(got + 28, IP_GW, 4) != 0)
            continue;

        dbg_puts("virtio_net: ARP PASS, 10.0.2.2 is at ");
        for (int i = 0; i < 6; i++) {
            dbg_puts_hexn(got[22 + i], 2);
            if (i != 5)
                dbg_puts(":");
        }
        dbg_puts("\r\n");
        return 1;
    }

    dbg_puts("virtio_net: ARP FAIL (no reply from 10.0.2.2)\r\n");
    return 0;
}

static int virtio_net_selftest(void)
{
    if (!g_ok)
        return 0;

    int nonzero = 0;
    for (int i = 0; i < 6; i++)
        nonzero |= g_mac[i];
    if (!nonzero) {
        dbg_puts("virtio_net: selftest FAIL (MAC is all zeroes)\r\n");
        return 0;
    }
    if (g_mac[0] & 0x01) {
        dbg_puts("virtio_net: selftest FAIL (MAC is a group address)\r\n");
        return 0;
    }

    timer_delay_ms(100);
    int ok = test_arp();

    dbg_puts("virtio_net: tx=");
    dbg_puts_dec((uint32_t)g_tx_frames);
    dbg_puts(" rx=");
    dbg_puts_dec((uint32_t)g_rx_frames);
    dbg_puts(" irqs=");
    dbg_puts_dec((uint32_t)g_irqs);
    dbg_puts("\r\n");
    return ok;
}

static const nic_ops_t virtio_nic = {
    .name     = "virtio_net",
    .mac      = virtio_net_mac,
    .link_up  = virtio_net_link_up,
    .send     = virtio_net_send,
    .recv     = virtio_net_recv,
    .selftest = virtio_net_selftest,
};

static void vio_fail(const char *why)
{
    dbg_puts("virtio_net: ");
    dbg_puts(why);
    dbg_puts("\r\n");
    vio_set_status(VIRTIO_STATUS_FAILED);
}

static unsigned vio_queue_max(unsigned qidx)
{
    if (g_modern) {
        vio_write16(&g_common, g_common_off + VIO_CMN_QUEUE_SEL,
                    (uint16_t)qidx);
        return vio_read16(&g_common, g_common_off + VIO_CMN_QUEUE_SIZE);
    }
    outw((uint16_t)(g_ioaddr + VIO_LEG_QUEUE_SEL), (uint16_t)qidx);
    return inw((uint16_t)(g_ioaddr + VIO_LEG_QUEUE_NUM));
}

static void vio_print_mac(const uint8_t *mac)
{
    for (int i = 0; i < 6; i++) {
        dbg_puts_hexn(mac[i], 2);
        if (i != 5)
            dbg_puts(":");
    }
}

int virtio_net_init(void)
{
    g_ok        = 0;
    g_modern    = 0;
    g_has_status = 0;
    g_irq       = 0;
    g_num_queues = 0;
    g_notify_mult = 0;
    g_tx_frames = g_rx_frames = g_irqs = 0;
    memset(g_bar_cache, 0, sizeof(g_bar_cache));
    memset(g_bar_state, 0, sizeof(g_bar_state));

    const pci_dev_t *d = pci_find(VIRTIO_VENDOR_ID, VIRTIO_DEV_NET_MODERN);
    if (!d)
        d = pci_find(VIRTIO_VENDOR_ID, VIRTIO_DEV_NET_LEGACY);
    if (!d) {
        dbg_puts("virtio_net: no 1af4:1000/1041 on the bus, skipping\r\n");
        return 0;
    }

    pci_enable(d);

    /*
     * pci_init() switches functions with MSI/MSI-X onto message interrupts
     * before a driver sees them.  This driver uses the legacy INTx line (the
     * old virtio transport and the modern common config both route queue
     * interrupts there when no MSI vector is assigned), so put the function
     * back on INTx before installing the handler.
     */
    pci_disable_msi(d);
    g_irq = d->irq_line;

    if (find_caps(d)) {
        g_modern = 1;
    } else {
        uint16_t io = pci_bar_io(d, 0);
        if (!io) {
            dbg_puts("virtio_net: no capabilities and no legacy I/O BAR\r\n");
            return 0;
        }
        g_modern = 0;
        g_ioaddr = io;
    }

    /* Reset: status must read back zero before feature negotiation. */
    vio_set_status(0);
    for (int i = 0; i < 1000 && vio_get_status(); i++)
        io_delay();

    vio_set_status(VIRTIO_STATUS_ACKNOWLEDGE);
    vio_set_status((uint8_t)(VIRTIO_STATUS_ACKNOWLEDGE |
                             VIRTIO_STATUS_DRIVER));

    uint32_t dev0 = vio_dev_feature(0);
    uint32_t dev1 = vio_dev_feature(1);
    uint32_t want0 = 0, want1 = 0;

    if (g_modern) {
        if (!(dev1 & (1u << (VIRTIO_F_VERSION_1 - 32)))) {
            vio_fail("device does not offer VIRTIO_F_VERSION_1");
            return 0;
        }
        want1 = 1u << (VIRTIO_F_VERSION_1 - 32);
    }

    if (!(dev0 & (1u << VIRTIO_NET_F_MAC))) {
        vio_fail("device offers no MAC address");
        return 0;
    }
    want0 |= 1u << VIRTIO_NET_F_MAC;
    if (dev0 & (1u << VIRTIO_NET_F_STATUS)) {
        want0 |= 1u << VIRTIO_NET_F_STATUS;
        g_has_status = 1;
    }

    vio_set_feature(0, want0);
    vio_set_feature(1, want1);

    vio_set_status((uint8_t)(VIRTIO_STATUS_ACKNOWLEDGE |
                             VIRTIO_STATUS_DRIVER |
                             VIRTIO_STATUS_FEATURES_OK));
    if (!(vio_get_status() & VIRTIO_STATUS_FEATURES_OK)) {
        vio_fail("device rejected our feature set");
        return 0;
    }

    if (g_modern) {
        g_num_queues = vio_read16(&g_common, g_common_off + VIO_CMN_NUM_QUEUES);
        if (g_num_queues < 2) {
            vio_fail("device reports fewer than two virtqueues");
            return 0;
        }
        vio_write16(&g_common, g_common_off + VIO_CMN_CFG_MSIX_VEC,
                    VIRTIO_MSI_NO_VECTOR);
    } else {
        g_num_queues = 2;
    }

    unsigned rx_max = vio_queue_max(VIRTIO_NET_Q_RX);
    unsigned tx_max = vio_queue_max(VIRTIO_NET_Q_TX);
    if (!rx_max || !tx_max) {
        vio_fail("device reports a zero-sized virtqueue");
        return 0;
    }
    unsigned rx_num = rx_max < VIO_RX_QUEUE_MAX ? rx_max : VIO_RX_QUEUE_MAX;
    unsigned tx_num = tx_max < VIO_TX_QUEUE_MAX ? tx_max : VIO_TX_QUEUE_MAX;

    g_hdr_phys = pmm_alloc_zeroed();
    if (!g_hdr_phys) {
        vio_fail("out of memory for the transmit header");
        return 0;
    }
    if (!vq_init(&g_rxq, rx_num, VIRTIO_NET_BUF_SIZE) ||
        !vq_init(&g_txq, tx_num, VIRTIO_NET_BUF_SIZE)) {
        vio_fail("out of memory building the rings");
        return 0;
    }

    vq_attach(&g_rxq, VIRTIO_NET_Q_RX);
    vq_attach(&g_txq, VIRTIO_NET_Q_TX);
    rx_post_all(&g_rxq);

    for (int i = 0; i < 6; i++)
        g_mac[i] = vio_devcfg_read8((uint32_t)(VIO_NET_CFG_MAC + i));

    if (g_irq < 16)
        irq_install(g_irq, virtio_irq, "virtio_net");

    vio_set_status((uint8_t)(VIRTIO_STATUS_ACKNOWLEDGE |
                             VIRTIO_STATUS_DRIVER |
                             VIRTIO_STATUS_FEATURES_OK |
                             VIRTIO_STATUS_DRIVER_OK));

    /* The spec forbids notifying before DRIVER_OK; publish first, kick now. */
    vio_kick(&g_rxq, VIRTIO_NET_Q_RX);

    g_ok = 1;

    dbg_puts("virtio_net: 1af4:");
    dbg_puts_hexn(d->device, 4);
    dbg_puts(" ");
    dbg_puts(g_modern ? "modern" : "legacy");
    dbg_puts(" transport, ");
    dbg_puts_dec(g_num_queues);
    dbg_puts(" queues (rx ");
    dbg_puts_dec(rx_num);
    dbg_puts(", tx ");
    dbg_puts_dec(tx_num);
    dbg_puts("), mac ");
    vio_print_mac(g_mac);
    dbg_puts(", irq ");
    dbg_puts_dec(g_irq);
    dbg_puts(", link ");
    dbg_puts(virtio_net_link_up() ? "up" : "down");
    dbg_puts("\r\n");

    (void)nic_register(&virtio_nic);
    return 1;
}

/* SPDX-License-Identifier: GPL-2.0 */
/*
 * virtio_pci.c — the device side of the shared VirtIO PCI transport. (GPLv2)
 *
 * Extracted from virtio_net.c: capability discovery (modern) or the fixed
 * I/O-BAR layout (legacy), the per-BAR mapping cache, the status and feature
 * state machine, queue geometry and attach, device-config access, and the
 * kick path.  The ring side -- descriptor arithmetic, the free list, the
 * synchronous command helper -- lives in virtqueue.c; the two files meet at
 * vp_kick() and the vp_vring_* layout helpers.
 *
 * Interrupt policy: nothing here installs a handler.  pci_scan_bus() puts
 * every MSI-capable function onto message interrupts with a stub handler and
 * masks INTx; vp_setup() parks the config MSI-X vector on
 * VIRTIO_MSI_NO_VECTOR so a polling consumer's device has nothing to signal.
 * A consumer that wants interrupts undoes the scan-time policy itself
 * (virtio_net: pci_disable_msi() and its legacy INTx line) -- that dance is
 * a policy choice, not a transport fact, so it stays in the device driver.
 *
 * One struct per PCI function, no globals: a machine binds a virtio NIC and
 * a virtio GPU at the same time.  Function bodies are inherited from the
 * network driver as verbatim as the rename allows, so the rebase stays a
 * rename and nothing else.
 */
#include <stdint.h>
#include <stddef.h>

#include <gnos/debugcon.h>
#include <gnos/io.h>
#include <gnos/kstring.h>
#include <gnos/pmm.h>
#include <gnos/pci.h>
#include <virtio_pci.h>

/* ---- register-bank access --------------------------------------------------
 * Inherited verbatim from the network driver.  A bank is either an I/O window
 * or a memory mapping; every access goes through these so neither the state
 * machine nor a device driver ever branches on which one it got. */

static inline uint8_t vio_read8(const vio_bar_t *b, uint32_t off)
{
    return b->is_io ? inb((uint16_t)(b->io + off)) : *(volatile uint8_t *)(b->mem + off);
}

static inline uint16_t vio_read16(const vio_bar_t *b, uint32_t off)
{
    return b->is_io ? inw((uint16_t)(b->io + off)) : *(volatile uint16_t *)(b->mem + off);
}

static inline uint32_t vio_read32(const vio_bar_t *b, uint32_t off)
{
    return b->is_io ? inl((uint16_t)(b->io + off)) : *(volatile uint32_t *)(b->mem + off);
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

/* ---- BAR cache and capability discovery ---------------------------------- */

/* One cache per BAR.  All four modern capabilities commonly point into the
 * same BAR, and mapping it four times would leak page tables for no gain. */
static int vio_map_bar(vp_device_t *d, uint8_t idx, vio_bar_t *out)
{
    if (idx > 5)
        return 0;
    if (d->bar_state[idx] == 3)
        return 0;
    if (d->bar_state[idx] == 0) {
        if (d->pci->bar[idx] & 1) {
            uint16_t io = pci_bar_io(d->pci, idx);
            if (!io) {
                d->bar_state[idx] = 3;
                return 0;
            }
            d->bar_cache[idx].is_io = 1;
            d->bar_cache[idx].io    = io;
            d->bar_cache[idx].mem   = (volatile uint8_t *)0;
            d->bar_state[idx]       = 1;
        } else {
            uint64_t va = pci_map_bar(d->pci, idx);
            if (!va) {
                d->bar_state[idx] = 3;
                return 0;
            }
            d->bar_cache[idx].is_io = 0;
            d->bar_cache[idx].io    = 0;
            d->bar_cache[idx].mem   = (volatile uint8_t *)(uintptr_t)va;
            d->bar_state[idx]       = 2;
        }
    }
    *out = d->bar_cache[idx];
    return 1;
}

static int cap_map(vp_device_t *d, uint8_t cap_off, vio_bar_t *bar, uint32_t *off_out,
                   uint32_t *len_out)
{
    uint8_t  bar_idx = (uint8_t)(pci_cfg_read8(d->pci, (uint16_t)(cap_off + 4)) & 0x7);
    uint32_t o       = (uint32_t)pci_cfg_read8(d->pci, (uint16_t)(cap_off + 8)) |
                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(cap_off + 9)) << 8) |
                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(cap_off + 10)) << 16) |
                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(cap_off + 11)) << 24);
    uint32_t l = (uint32_t)pci_cfg_read8(d->pci, (uint16_t)(cap_off + 12)) |
                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(cap_off + 13)) << 8) |
                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(cap_off + 14)) << 16) |
                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(cap_off + 15)) << 24);

    if (bar_idx > 5 || l == 0)
        return 0;
    if (!vio_map_bar(d, bar_idx, bar))
        return 0;

    *off_out = o;
    if (len_out)
        *len_out = l;
    return 1;
}

static int find_caps(vp_device_t *d)
{
    int have_common = 0, have_notify = 0, have_isr = 0, have_devcfg = 0;

    for (uint8_t off = 0; (off = pci_find_next_cap(d->pci, PCI_CAP_ID_VENDOR_SPECIFIC, off)) != 0;) {
        uint8_t type = pci_cfg_read8(d->pci, (uint16_t)(off + 3));
        switch (type) {
        case VIRTIO_PCI_CAP_COMMON_CFG:
            have_common = cap_map(d, off, &d->common, &d->common_off, NULL);
            break;
        case VIRTIO_PCI_CAP_NOTIFY_CFG:
            have_notify = cap_map(d, off, &d->notify, &d->notify_off, NULL);
            if (have_notify)
                d->notify_mult = (uint32_t)pci_cfg_read8(d->pci, (uint16_t)(off + 16)) |
                                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(off + 17)) << 8) |
                                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(off + 18)) << 16) |
                                 ((uint32_t)pci_cfg_read8(d->pci, (uint16_t)(off + 19)) << 24);
            break;
        case VIRTIO_PCI_CAP_ISR_CFG:
            have_isr = cap_map(d, off, &d->isr, &d->isr_off, NULL);
            break;
        case VIRTIO_PCI_CAP_DEVICE_CFG:
            have_devcfg = cap_map(d, off, &d->devcfg, &d->devcfg_off, NULL);
            break;
        default:
            break;
        }
    }

    return have_common && have_notify && have_isr && have_devcfg;
}

/* ---- discovery and bring-up ----------------------------------------------- */

const pci_dev_t *vp_find(vp_device_t *d, const char *name, uint16_t dev_modern,
                          uint16_t dev_legacy)
{
    const pci_dev_t *p = pci_find(VIRTIO_VENDOR_ID, dev_modern);
    if (!p)
        p = pci_find(VIRTIO_VENDOR_ID, dev_legacy);
    if (!p)
        return NULL;

    memset(d, 0, sizeof *d);
    d->pci  = p;
    d->name = name;
    return p;
}

int vp_setup(vp_device_t *d)
{
    if (find_caps(d)) {
        d->modern = 1;
    } else {
        uint16_t io = pci_bar_io(d->pci, 0);
        if (!io) {
            vp_fail(d, "no capabilities and no legacy I/O BAR");
            return 0;
        }
        d->modern = 0;
        d->ioaddr = io;
    }

    /* Reset: status must read back zero before feature negotiation.  The
     * bound is inherited from the network driver -- a device that never
     * clears is failed downstream, by the feature check, not here. */
    vp_set_status(d, 0);
    for (int i = 0; i < 1000 && vp_get_status(d); i++)
        io_delay();

    vp_set_status(d, VIRTIO_STATUS_ACKNOWLEDGE);
    vp_set_status(d, (uint8_t)(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER));

    /* Park the config MSI-X vector so a polling consumer's device stays
     * silent.  The network driver writes the same value later in its own
     * flow; the shared layer owns it now, and the redundant write was
     * dropped in the rebase rather than kept twice. */
    if (d->modern)
        vio_write16(&d->common, d->common_off + VIO_CMN_CFG_MSIX_VEC, VIRTIO_MSI_NO_VECTOR);

    return 1;
}

uint8_t vp_get_status(vp_device_t *d)
{
    return d->modern ? vio_read8(&d->common, d->common_off + VIO_CMN_DEV_STATUS)
                     : inb((uint16_t)(d->ioaddr + VIO_LEG_DEV_STATUS));
}

void vp_set_status(vp_device_t *d, uint8_t v)
{
    if (d->modern)
        vio_write8(&d->common, d->common_off + VIO_CMN_DEV_STATUS, v);
    else
        outb((uint16_t)(d->ioaddr + VIO_LEG_DEV_STATUS), v);
}

/* half 0 is feature bits 0..31; half 1 is bits 32..63.  Legacy hardware has
 * no second half and reads there report zero. */
uint32_t vp_dev_feature(vp_device_t *d, int half)
{
    if (d->modern) {
        vio_write32(&d->common, d->common_off + VIO_CMN_DEV_FEAT_SEL, (uint32_t)half);
        return vio_read32(&d->common, d->common_off + VIO_CMN_DEV_FEAT);
    }
    return half ? 0u : inl((uint16_t)(d->ioaddr + VIO_LEG_HOST_FEAT));
}

void vp_set_feature(vp_device_t *d, int half, uint32_t v)
{
    if (d->modern) {
        vio_write32(&d->common, d->common_off + VIO_CMN_DRV_FEAT_SEL, (uint32_t)half);
        vio_write32(&d->common, d->common_off + VIO_CMN_DRV_FEAT, v);
    } else if (!half) {
        outl((uint16_t)(d->ioaddr + VIO_LEG_GUEST_FEAT), v);
    }
}

int vp_negotiate(vp_device_t *d, uint64_t want, uint64_t *got)
{
    if (d->modern) {
        /* Bit 32 (VERSION_1) is bit 0 of the second feature half.  A modern
         * driver must negotiate it, so the transport adds it itself -- no
         * caller can forget -- and the device must offer it. */
        uint32_t dev1   = vp_dev_feature(d, 1);
        uint32_t v1_bit = 1u << (VIRTIO_F_VERSION_1 - 32);
        if ((dev1 & v1_bit) == 0) {
            vp_fail(d, "device does not offer VIRTIO_F_VERSION_1");
            return 0;
        }
        want |= 1ull << VIRTIO_F_VERSION_1;
    }

    vp_set_feature(d, 0, (uint32_t)want);
    vp_set_feature(d, 1, (uint32_t)(want >> 32));

    vp_set_status(d, (uint8_t)(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                               VIRTIO_STATUS_FEATURES_OK));
    if (!(vp_get_status(d) & VIRTIO_STATUS_FEATURES_OK)) {
        vp_fail(d, "device rejected our feature set");
        return 0;
    }

    if (got)
        *got = want;
    return 1;
}

unsigned vp_queue_max(vp_device_t *d, unsigned qidx)
{
    if (d->modern) {
        vio_write16(&d->common, d->common_off + VIO_CMN_QUEUE_SEL, (uint16_t)qidx);
        return vio_read16(&d->common, d->common_off + VIO_CMN_QUEUE_SIZE);
    }
    outw((uint16_t)(d->ioaddr + VIO_LEG_QUEUE_SEL), (uint16_t)qidx);
    return inw((uint16_t)(d->ioaddr + VIO_LEG_QUEUE_NUM));
}

uint16_t vp_num_queues(vp_device_t *d)
{
    if (!d->modern)
        return 0;
    return vio_read16(&d->common, d->common_off + VIO_CMN_NUM_QUEUES);
}

/* ---- device config, ISR, logging, kick ------------------------------------ */

uint8_t vp_devcfg_read8(vp_device_t *d, uint32_t off)
{
    return d->modern ? vio_read8(&d->devcfg, d->devcfg_off + off)
                     : inb((uint16_t)(d->ioaddr + VIO_LEG_DEV_CFG + off));
}

uint16_t vp_devcfg_read16(vp_device_t *d, uint32_t off)
{
    return (uint16_t)(vp_devcfg_read8(d, off) |
                     ((uint16_t)vp_devcfg_read8(d, off + 1) << 8));
}

uint32_t vp_devcfg_read32(vp_device_t *d, uint32_t off)
{
    return (uint32_t)vp_devcfg_read8(d, off) |
           ((uint32_t)vp_devcfg_read8(d, off + 1) << 8) |
           ((uint32_t)vp_devcfg_read8(d, off + 2) << 16) |
           ((uint32_t)vp_devcfg_read8(d, off + 3) << 24);
}

void vp_devcfg_write8(vp_device_t *d, uint32_t off, uint8_t v)
{
    if (d->modern)
        vio_write8(&d->devcfg, d->devcfg_off + off, v);
    else
        outb((uint16_t)(d->ioaddr + VIO_LEG_DEV_CFG + off), v);
}

void vp_devcfg_write32(vp_device_t *d, uint32_t off, uint32_t v)
{
    vp_devcfg_write8(d, off, (uint8_t)v);
    vp_devcfg_write8(d, off + 1, (uint8_t)(v >> 8));
    vp_devcfg_write8(d, off + 2, (uint8_t)(v >> 16));
    vp_devcfg_write8(d, off + 3, (uint8_t)(v >> 24));
}

uint8_t vp_read_isr(vp_device_t *d)
{
    return d->modern ? vio_read8(&d->isr, d->isr_off)
                     : inb((uint16_t)(d->ioaddr + VIO_LEG_ISR));
}

void vp_fail(vp_device_t *d, const char *why)
{
    dbg_puts(d->name ? d->name : "virtio");
    dbg_puts(": ");
    dbg_puts(why);
    dbg_puts("\r\n");
    vp_set_status(d, VIRTIO_STATUS_FAILED);
}

void vp_kick(vp_device_t *d, vp_virtqueue_t *q)
{
    if (d->modern) {
        uint32_t off = q->notify_off;
        if (d->notify_mult)
            off *= d->notify_mult;
        vio_write16(&d->notify, d->notify_off + off, (uint16_t)q->qidx);
    } else {
        outw((uint16_t)(d->ioaddr + VIO_LEG_QUEUE_NOTIFY), (uint16_t)q->qidx);
    }
}

/* ---- queue lifecycle ------------------------------------------------------ */

int vp_setup_vq(vp_device_t *d, unsigned qidx, unsigned num, uint32_t buf_size,
                 vp_virtqueue_t *q)
{
    q->qidx = qidx;
    if (!vp_vq_alloc(q, num, buf_size))
        return 0;

    if (d->modern) {
        vio_write16(&d->common, d->common_off + VIO_CMN_QUEUE_SEL, (uint16_t)qidx);
        vio_write16(&d->common, d->common_off + VIO_CMN_QUEUE_SIZE, (uint16_t)q->num);
        vio_write16(&d->common, d->common_off + VIO_CMN_QUEUE_MSIX_VEC, VIRTIO_MSI_NO_VECTOR);
        vio_write64(&d->common, d->common_off + VIO_CMN_QUEUE_DESC, q->ring_phys);
        vio_write64(&d->common, d->common_off + VIO_CMN_QUEUE_AVAIL,
                    q->ring_phys + vp_vring_avail_off(q->num));
        vio_write64(&d->common, d->common_off + VIO_CMN_QUEUE_USED,
                    q->ring_phys + vp_vring_used_off(q->num));
        vio_write16(&d->common, d->common_off + VIO_CMN_QUEUE_ENABLE, 1);
        q->notify_off = vio_read16(&d->common, d->common_off + VIO_CMN_QUEUE_NOTIFY);
    } else {
        outw((uint16_t)(d->ioaddr + VIO_LEG_QUEUE_SEL), (uint16_t)qidx);
        outl((uint16_t)(d->ioaddr + VIO_LEG_QUEUE_PFN), (uint32_t)(q->ring_phys / PAGE_SIZE));
        q->notify_off = (uint16_t)qidx;
    }
    return 1;
}

void vp_del_vq(vp_device_t *d, vp_virtqueue_t *q)
{
    if (q->desc == NULL)
        return;

    if (d->modern) {
        vio_write16(&d->common, d->common_off + VIO_CMN_QUEUE_SEL, (uint16_t)q->qidx);
        vio_write16(&d->common, d->common_off + VIO_CMN_QUEUE_ENABLE, 0);
    }
    /* The legacy layout has no enable bit and no detach command; the caller
     * that reaches this is failing its probe anyway, and the frames go back
     * to the PMM regardless. */

    vp_vq_release(q);
}

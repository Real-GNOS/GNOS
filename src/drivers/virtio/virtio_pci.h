/* SPDX-License-Identifier: GPL-2.0 */
/*
 * virtio_pci.h — the shared VirtIO PCI transport layer. (GPLv2)
 *
 * Extracted from virtio_net.c so that further virtio devices (virtio-gpu
 * today, virtio-snd per VIRTIO-SND-DESIGN.md tomorrow) sit on one transport
 * instead of carrying their own copy of the vring code.  What lives here:
 * capability discovery (modern) or the fixed I/O-BAR layout (legacy), the
 * device status/feature state machine, split virtqueue setup and descriptor
 * arithmetic, and a synchronous request/response helper for devices whose
 * commands are reply-shaped (virtio-gpu's controlq/cursorq).
 *
 * One struct per PCI function and no globals: a machine can bind a virtio
 * NIC and a virtio GPU at the same time.  Constant names (VIO_CMN_*,
 * VIO_LEG_*, VRING_*) are inherited verbatim from the network driver so the
 * rebase stays a rename and nothing else.
 *
 * Buffer contract: every buffer a caller hands to a descriptor must live in
 * the kernel direct map -- the contract svga_blit() already documents --
 * because the transport needs the physical address behind each buffer and
 * derives it by subtracting g_hhdm.  Queue-owned buffers (the per-queue pool
 * behind vp_setup_vq) come from the PMM and satisfy this by construction.
 *
 * Interrupts: nothing here installs a handler.  pci_scan_bus() puts every
 * MSI-capable function onto message interrupts with a stub handler and masks
 * INTx; a consumer that wants interrupts assigns vectors and installs its
 * handler itself (virtio_net keeps its legacy INTx dance), and a consumer
 * that polls simply stays silent: vp_setup() parks the config vector on
 * VIRTIO_MSI_NO_VECTOR so the device has nothing to signal.
 */
#ifndef GNOS_VIRTIO_PCI_H
#define GNOS_VIRTIO_PCI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <gnos/pci.h>

#define VIRTIO_VENDOR_ID      0x1AF4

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

/* Standard feature bits; device-specific bits stay with the device driver. */
#define VIRTIO_F_VERSION_1   32
#define VIRTIO_MSI_NO_VECTOR 0xFFFF

/* Descriptor flags and used-ring flags. */
#define VRING_DESC_F_NEXT      1
#define VRING_DESC_F_WRITE     2
#define VRING_USED_F_NO_NOTIFY 1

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
#define VIO_LEG_HOST_FEAT    0x00
#define VIO_LEG_GUEST_FEAT   0x04
#define VIO_LEG_QUEUE_PFN    0x08
#define VIO_LEG_QUEUE_NUM    0x0C
#define VIO_LEG_QUEUE_SEL    0x0E
#define VIO_LEG_QUEUE_NOTIFY 0x10
#define VIO_LEG_DEV_STATUS   0x12
#define VIO_LEG_ISR          0x13
#define VIO_LEG_DEV_CFG      20

/* One cache per BAR.  All four modern capabilities commonly point into the
 * same BAR, and mapping it four times would leak page tables for no gain.
 * (Comment inherited from the network driver.) */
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
    volatile uint16_t          flags;
    volatile uint16_t          idx;
    volatile vring_used_elem_t ring[];
} vring_used_t;

/* One virtio PCI function; vp_find() zeroes it. */
typedef struct {
    const pci_dev_t *pci;
    const char     *name;   /* log prefix, e.g. "virtio_net" */
    int              modern; /* 0 = legacy fixed I/O-BAR layout */

    vio_bar_t common;
    uint32_t  common_off;
    vio_bar_t notify;
    uint32_t  notify_off;
    uint32_t  notify_mult;
    vio_bar_t isr;
    uint32_t  isr_off;
    vio_bar_t devcfg;
    uint32_t  devcfg_off;
    uint16_t  ioaddr; /* legacy I/O BAR base; 0 when modern */

    /* Per-BAR mapping cache, one entry per BAR index. */
    vio_bar_t bar_cache[6];
    uint8_t   bar_state[6]; /* 0 unknown, 1 I/O, 2 memory, 3 failed */
} vp_device_t;

/* One virtqueue: the three ring halves, the free list, the per-descriptor
 * buffer pool, and bookkeeping the device driver reads directly (the fields
 * are public on purpose -- virtio_net's rx/tx paths are written around them).
 */
typedef struct {
    unsigned        num;
    unsigned        num_free;
    unsigned        free_head;
    unsigned        last_used;
    unsigned        qidx; /* queue index; vp_kick() signals this one */
    vring_desc_t   *desc;
    vring_avail_t  *avail;
    vring_used_t   *used;
    uint16_t        notify_off;
    uint64_t        ring_phys;
    uint8_t        *buf;    /* pool, one buf_size slot per descriptor */
    uint64_t        buf_phys;
    uint32_t        buf_size;
} vp_virtqueue_t;

/* ---- discovery and bring-up (virtio_pci.c) -------------------------------- */

/* Find the first device matching the vendor and the (modern|transitional)
 * id pair and claim it for @d, which this zeroes.  Returns the pci_dev_t, or
 * NULL when neither id is on the bus.  Bus-master enable stays with the
 * caller (pci_enable) so the interrupt policy remains visible in the device
 * driver. */
const pci_dev_t *vp_find(vp_device_t *d, const char *name, uint16_t dev_modern,
                          uint16_t dev_legacy);

/* Capability discovery (modern) or the legacy I/O-BAR fallback, then the
 * reset and the status chain up to DRIVER: status must read back 0 before
 * ACK, and the config MSI-X vector is parked on VIRTIO_MSI_NO_VECTOR so a
 * polling consumer's device stays silent.  Features are not negotiated
 * here.  Returns 1; on 0 the reason is already logged via vp_fail(). */
int vp_setup(vp_device_t *d);

uint8_t vp_get_status(vp_device_t *d);
void   vp_set_status(vp_device_t *d, uint8_t v);

/* Feature halves: 0 = bits 0..31, 1 = bits 32..63.  Legacy hardware has no
 * second half; reads there return 0 and writes are ignored. */
uint32_t vp_dev_feature(vp_device_t *d, int half);
void     vp_set_feature(vp_device_t *d, int half, uint32_t v);

/* Write @want, set FEATURES_OK, verify the device accepted.  On the modern
 * path the device must offer VIRTIO_F_VERSION_1, which the transport adds to
 * @want itself so no caller can forget.  *got receives the accepted mask
 * (may be NULL).  Returns 1; on 0 the reason is logged. */
int vp_negotiate(vp_device_t *d, uint64_t want, uint64_t *got);

/* Queue geometry: the device's own limit for @qidx (0 = refused) and the
 * modern NUM_QUEUES count (0 on the legacy layout). */
unsigned  vp_queue_max(vp_device_t *d, unsigned qidx);
uint16_t vp_num_queues(vp_device_t *d);

/* Device-config-space access, both layouts.  Reads are assembled from 8-bit
 * accesses so no field needs to be naturally aligned in the BAR; writes are
 * rare (event acknowledgement) and follow the same rule. */
uint8_t  vp_devcfg_read8(vp_device_t *d, uint32_t off);
uint16_t vp_devcfg_read16(vp_device_t *d, uint32_t off);
uint32_t vp_devcfg_read32(vp_device_t *d, uint32_t off);
void     vp_devcfg_write8(vp_device_t *d, uint32_t off, uint8_t v);
void     vp_devcfg_write32(vp_device_t *d, uint32_t off, uint32_t v);

/* The ISR status byte (device-specific bit meanings). */
uint8_t vp_read_isr(vp_device_t *d);

/* Log "<name>: <why>" and park the device on VIRTIO_STATUS_FAILED. */
void vp_fail(vp_device_t *d, const char *why);

/* Signal @q (its own qidx). */
void vp_kick(vp_device_t *d, vp_virtqueue_t *q);

/* Signal unless the device asked not to be disturbed (VRING_USED_F_NO_NOTIFY
 * set on the used ring). */
void vp_maybe_kick(vp_device_t *d, vp_virtqueue_t *q);

/* ---- queue lifecycle ------------------------------------------------------ */

/* Allocate the ring and the per-descriptor buffer pool from the PMM
 * (contiguous, page-aligned), thread the free list, and attach the queue to
 * the device (modern: sel/size/NO_VECTOR/desc/avail/used/enable plus the
 * notify offset; legacy: sel + PFN).  Returns 1; on 0 everything already
 * acquired is released again. */
int  vp_setup_vq(vp_device_t *d, unsigned qidx, unsigned num, uint32_t buf_size,
                 vp_virtqueue_t *q);

/* Detach and release.  Only failure paths use this today -- GNOS has no
 * module unload -- but the promise is "nothing of this queue survives". */
void vp_del_vq(vp_device_t *d, vp_virtqueue_t *q);

/* Queue memory lifecycle, shared between vp_setup_vq/vp_del_vq and device
 * drivers that manage a queue by hand (virtio_net's rx repost path). */
int  vp_vq_alloc(vp_virtqueue_t *q, unsigned num, uint32_t buf_size);
void vp_vq_release(vp_virtqueue_t *q);

/* Ring layout arithmetic (shared between the two .c files): desc table,
 * then avail, then used, the used half page-aligned per the split-ring
 * layout QEMU implements. */
uint32_t vp_vring_avail_off(unsigned num);
uint32_t vp_vring_used_off(unsigned num);

/* ---- descriptor and ring operations (virtqueue.c) ------------------------- */

unsigned vp_alloc_desc(vp_virtqueue_t *q); /* q->num when the pool is dry */
void     vp_free_desc(vp_virtqueue_t *q, unsigned i);
uint64_t vp_buf_phys(const vp_virtqueue_t *q, unsigned i);
void     *vp_buf_va(const vp_virtqueue_t *q, unsigned i);

/* Publish descriptor @i on the available ring (wmb before the idx bump). */
void vp_publish(vp_virtqueue_t *q, unsigned i);

/* Used-ring consumption.  vp_used_ready() is the "device answered" test;
 * vp_consume_used() pops one entry -- rmb first -- returning its descriptor
 * head (q->num when the ring is empty) and, optionally, its length;
 * vp_free_chain() walks the VRING_DESC_F_NEXT chain from @head and returns
 * every descriptor to the free list. */
int      vp_used_ready(const vp_virtqueue_t *q);
unsigned vp_consume_used(vp_virtqueue_t *q, uint32_t *len_out);
void     vp_free_chain(vp_virtqueue_t *q, unsigned head);

/* ---- synchronous request/response (virtqueue.c) ----------------------------- */

/* One descriptor's worth of caller buffer.  @buf must live in the kernel
 * direct map (header contract); @device_writes marks the descriptor
 * device-writable (VRING_DESC_F_WRITE). */
typedef struct {
    void    *buf;
    uint32_t len;
    bool     device_writes;
} vp_virtq_seg;

#define VP_ERR_TIMEOUT (-1)
#define VP_ERR_NOMEM   (-2)
#define VP_ERR_INVAL   (-3)

/* Submit the @nreq request descriptors backed by @req plus one
 * device-writable response descriptor backed by @resp/@resp_len, publish,
 * kick (honouring VRING_USED_F_NO_NOTIFY), then spin (io_delay between polls)
 * until the device returns the chain or @timeout spins elapse.  On success the
 * response descriptor is back on the free list and the response contents stay
 * in @resp for the caller to parse.  Returns 0, VP_ERR_NOMEM (pool dry),
 * VP_ERR_INVAL (bad parameters), or VP_ERR_TIMEOUT -- on timeout the
 * descriptors stay allocated and the queue is left indeterminate: the caller
 * must fail the device and must not reuse @resp or the segment buffers.
 * Single-threaded callers only: the free-list walk is not atomic -- true for
 * every consumer today (boot-time probe paths). */
int vp_cmd_sync(vp_device_t *d, vp_virtqueue_t *q, const vp_virtq_seg *req,
                 int nreq, void *resp, uint32_t resp_len, uint32_t timeout);

#endif

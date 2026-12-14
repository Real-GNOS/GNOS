/* SPDX-License-Identifier: GPL-2.0 */
/*
 * virtio_net.c — VirtIO network device. (GPLv2)
 *
 * The transport this driver rides on lives in src/drivers/virtio/ -- it was
 * extracted from this file when virtio-gpu landed, so a second virtio device
 * would not carry another copy of the vring code.  What stays here is the
 * device-specific half: the receive and transmit paths over the two queues
 * (0 receives, 1 transmits, every frame preceded by a zeroed 10-byte
 * virtio_net_hdr because no offload or mergeable-buffer feature is
 * negotiated), the MAC and link-status device-config reads, the INTx policy
 * (pci_scan_bus parks every MSI-capable function on message interrupts with
 * a stub handler; this driver wants its INTx line, so it undoes that with
 * pci_disable_msi before installing its handler), and the selftest.
 *
 * QEMU gives a transitional device for `-device virtio-net-pci` and a
 * modern-only one when `disable-legacy=on` is added; vp_setup() handles both
 * layouts, and nothing below branches on which one it got.
 */
#include <gnos/virtio_net.h>
#include <gnos/nic.h>
#include <gnos/pci.h>
#include <gnos/io.h>
#include <gnos/idt.h>
#include <gnos/pmm.h>
#include <gnos/kstring.h>
#include <gnos/timer.h>
#include <gnos/debugcon.h>
#include <gnos/net.h>
#include <gnos/proc.h>
#include <virtio_pci.h>

#define VIRTIO_DEV_NET_MODERN 0x1041
#define VIRTIO_DEV_NET_LEGACY 0x1000

/* Feature bits. */
#define VIRTIO_NET_F_MAC     5
#define VIRTIO_NET_F_STATUS  16

/* Device-config offsets for a network device. */
#define VIO_NET_CFG_MAC    0
#define VIO_NET_CFG_STATUS 6

#define VIO_RX_QUEUE_MAX 128
#define VIO_TX_QUEUE_MAX 64
#define VIO_TX_TIMEOUT   2000000

static vp_device_t    g_vdev;
static int            g_ok;
static int            g_has_status;
static uint8_t        g_mac[6];
static uint8_t        g_irq;
static uint16_t       g_num_queues;

static uint64_t      g_hdr_phys;
static vp_virtqueue_t g_rxq;
static vp_virtqueue_t g_txq;
static uint64_t     g_tx_frames;
static uint64_t     g_rx_frames;
static uint64_t     g_irqs;

static const uint8_t *virtio_net_mac(void);
static int            virtio_net_link_up(void);
static int             virtio_net_send(const void *frame, uint16_t len);
static uint16_t       virtio_net_recv(void *buf, uint16_t max);
static int             virtio_net_selftest(void);

static void rx_post_all(vp_virtqueue_t *q)
{
    for (unsigned i = 0; i < q->num; i++) {
        q->desc[i].addr  = vp_buf_phys(q, i);
        q->desc[i].len   = q->buf_size;
        q->desc[i].flags = VRING_DESC_F_WRITE;
        q->desc[i].next  = 0;
        vp_publish(q, i);
    }
    q->num_free = 0;
}

static void rx_post_one(vp_virtqueue_t *q, unsigned i)
{
    q->desc[i].addr  = vp_buf_phys(q, i);
    q->desc[i].len   = q->buf_size;
    q->desc[i].flags = VRING_DESC_F_WRITE;
    q->desc[i].next  = 0;
    vp_publish(q, i);
    vp_kick(&g_vdev, q);
}

static void tx_reap(void)
{
    while (vp_used_ready(&g_txq)) {
        unsigned i = vp_consume_used(&g_txq, NULL);
        vp_free_chain(&g_txq, i);
    }
}

static void virtio_irq(regs_t *r)
{
    (void)r;
    uint8_t isr = vp_read_isr(&g_vdev);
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

    uint16_t st = (uint16_t)(vp_devcfg_read8(&g_vdev, VIO_NET_CFG_STATUS) |
                             ((uint16_t)vp_devcfg_read8(&g_vdev, VIO_NET_CFG_STATUS + 1) << 8));
    return (st & 0x1) ? 1 : 0;
}

static int virtio_net_send(const void *frame, uint16_t len)
{
    if (!g_ok || len == 0 || len > VIRTIO_NET_MAX_FRAME)
        return 0;

    tx_reap();

    unsigned hdr = vp_alloc_desc(&g_txq);
    if (hdr >= g_txq.num) {
        tx_reap();
        hdr = vp_alloc_desc(&g_txq);
        if (hdr >= g_txq.num)
            return 0;
    }
    unsigned pkt = vp_alloc_desc(&g_txq);
    if (pkt >= g_txq.num) {
        vp_free_desc(&g_txq, hdr);
        return 0;
    }

    g_txq.desc[hdr].addr  = g_hdr_phys;
    g_txq.desc[hdr].len   = VIRTIO_NET_HDR_LEN;
    g_txq.desc[hdr].flags = VRING_DESC_F_NEXT;
    g_txq.desc[hdr].next  = (uint16_t)pkt;

    memcpy(g_txq.buf + (uint64_t)pkt * g_txq.buf_size, frame, len);
    g_txq.desc[pkt].addr  = vp_buf_phys(&g_txq, pkt);
    g_txq.desc[pkt].len   = len;
    g_txq.desc[pkt].flags = 0;
    g_txq.desc[pkt].next  = 0;

    vp_publish(&g_txq, hdr);
    vp_maybe_kick(&g_vdev, &g_txq);

    for (unsigned n = 0; n < VIO_TX_TIMEOUT; n++) {
        if (vp_used_ready(&g_txq)) {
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
    vp_virtqueue_t *q = &g_rxq;
    if (!g_ok)
        return 0;

    if (!vp_used_ready(q))
        return 0;

    uint32_t len;
    unsigned id = vp_consume_used(q, &len);

    if (len <= VIRTIO_NET_HDR_LEN || len > q->buf_size) {
        rx_post_one(q, id);
        return 0;
    }

    uint32_t flen = len - VIRTIO_NET_HDR_LEN;
    if (flen > max)
        flen = max;
    memcpy(buf, (uint8_t *)vp_buf_va(q, id) + VIRTIO_NET_HDR_LEN, flen);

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
    g_ok         = 0;
    g_has_status = 0;
    g_irq        = 0;
    g_num_queues = 0;
    g_tx_frames = g_rx_frames = g_irqs = 0;

    if (!vp_find(&g_vdev, "virtio_net", VIRTIO_DEV_NET_MODERN, VIRTIO_DEV_NET_LEGACY)) {
        dbg_puts("virtio_net: no 1af4:1000/1041 on the bus, skipping\r\n");
        return 0;
    }

    pci_enable(g_vdev.pci);

    /*
     * pci_init() switches functions with MSI/MSI-X onto message interrupts
     * before a driver sees them.  This driver uses the legacy INTx line (the
     * old virtio transport and the modern common config both route queue
     * interrupts there when no MSI vector is assigned), so put the function
     * back on INTx before installing the handler.
     */
    pci_disable_msi(g_vdev.pci);
    g_irq = g_vdev.pci->irq_line;

    /* Capability discovery or the legacy I/O-BAR fallback, then reset and the
     * status chain up to DRIVER -- vp_setup() owns that walk now, including
     * the config MSI-X vector park the old flow did later by hand. */
    if (!vp_setup(&g_vdev))
        return 0; /* already logged */

    uint32_t dev0  = vp_dev_feature(&g_vdev, 0);
    uint32_t dev1  = vp_dev_feature(&g_vdev, 1);
    uint32_t want0 = 0, want1 = 0;

    if (g_vdev.modern) {
        if (!(dev1 & (1u << (VIRTIO_F_VERSION_1 - 32)))) {
            vp_fail(&g_vdev, "device does not offer VIRTIO_F_VERSION_1");
            return 0;
        }
        want1 = 1u << (VIRTIO_F_VERSION_1 - 32);
    }

    if (!(dev0 & (1u << VIRTIO_NET_F_MAC))) {
        vp_fail(&g_vdev, "device offers no MAC address");
        return 0;
    }
    want0 |= 1u << VIRTIO_NET_F_MAC;
    if (dev0 & (1u << VIRTIO_NET_F_STATUS)) {
        want0 |= 1u << VIRTIO_NET_F_STATUS;
        g_has_status = 1;
    }

    vp_set_feature(&g_vdev, 0, want0);
    vp_set_feature(&g_vdev, 1, want1);

    vp_set_status(&g_vdev,
                  (uint8_t)(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                            VIRTIO_STATUS_FEATURES_OK));
    if (!(vp_get_status(&g_vdev) & VIRTIO_STATUS_FEATURES_OK)) {
        vp_fail(&g_vdev, "device rejected our feature set");
        return 0;
    }

    if (g_vdev.modern) {
        g_num_queues = vp_num_queues(&g_vdev);
        if (g_num_queues < 2) {
            vp_fail(&g_vdev, "device reports fewer than two virtqueues");
            return 0;
        }
    } else {
        g_num_queues = 2;
    }

    unsigned rx_max = vp_queue_max(&g_vdev, VIRTIO_NET_Q_RX);
    unsigned tx_max = vp_queue_max(&g_vdev, VIRTIO_NET_Q_TX);
    if (!rx_max || !tx_max) {
        vp_fail(&g_vdev, "device reports a zero-sized virtqueue");
        return 0;
    }
    unsigned rx_num = rx_max < VIO_RX_QUEUE_MAX ? rx_max : VIO_RX_QUEUE_MAX;
    unsigned tx_num = tx_max < VIO_TX_QUEUE_MAX ? tx_max : VIO_TX_QUEUE_MAX;

    g_hdr_phys = pmm_alloc_zeroed();
    if (!g_hdr_phys) {
        vp_fail(&g_vdev, "out of memory for the transmit header");
        return 0;
    }
    if (!vp_setup_vq(&g_vdev, VIRTIO_NET_Q_RX, rx_num, VIRTIO_NET_BUF_SIZE, &g_rxq) ||
        !vp_setup_vq(&g_vdev, VIRTIO_NET_Q_TX, tx_num, VIRTIO_NET_BUF_SIZE, &g_txq)) {
        vp_fail(&g_vdev, "out of memory building the rings");
        return 0;
    }

    rx_post_all(&g_rxq);

    for (int i = 0; i < 6; i++)
        g_mac[i] = vp_devcfg_read8(&g_vdev, VIO_NET_CFG_MAC + i);

    if (g_irq < 16)
        irq_install(g_irq, virtio_irq, "virtio_net");

    vp_set_status(&g_vdev, (uint8_t)(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                             VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK));

    /* The spec forbids notifying before DRIVER_OK; publish first, kick now. */
    vp_kick(&g_vdev, &g_rxq);

    g_ok = 1;

    dbg_puts("virtio_net: 1af4:");
    dbg_puts_hexn(g_vdev.pci->device, 4);
    dbg_puts(" ");
    dbg_puts(g_vdev.modern ? "modern" : "legacy");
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

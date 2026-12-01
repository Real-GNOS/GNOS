/* SPDX-License-Identifier: GPL-2.0 */
/*
 * virtio_net.h — VirtIO network device. (GPLv2)
 *
 * The driver implements both the modern (VirtIO 1.0) capability layout and
 * the legacy I/O-BAR layout, because QEMU exposes both depending on whether
 * `disable-legacy=on` is used.  Above the transport both paths use two
 * virtqueues (0 = receive, 1 = transmit) and a 10-byte virtio_net_hdr in
 * front of every frame.
 */
#ifndef GNOS_VIRTIO_NET_H
#define GNOS_VIRTIO_NET_H

#include <stdint.h>

#define VIRTIO_NET_Q_RX 0
#define VIRTIO_NET_Q_TX 1

/* vnet_hdr: flags, gso_type, hdr_len, gso_size, csum_start, csum_offset.
 * The extra num_buffers field only exists with mergeable RX buffers, which
 * this driver deliberately does not negotiate. */
#define VIRTIO_NET_HDR_LEN 10

/* Header plus a full Ethernet frame, rounded so two buffers fit in a page. */
#define VIRTIO_NET_BUF_SIZE 2048

#define VIRTIO_NET_MAX_FRAME 1514

int virtio_net_init(void);

#endif

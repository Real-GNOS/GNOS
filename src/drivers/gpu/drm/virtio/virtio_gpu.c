/* SPDX-License-Identifier: GPL-2.0 */
/*
 * virtio_gpu.c — the VirtIO GPU probe skeleton. (GPLv2)
 *
 * P1 of VIRTIO-GPU-DESIGN.md: find the device, bring the transport up,
 * negotiate the minimum feature set, stand up the control queue, and ask the
 * one read-only question every virtio-gpu implementation answers --
 * GET_DISPLAY_INFO.  What this file deliberately does NOT do yet: claim the
 * scanout (P2, via drm_scanout_set), take a subsys slot, or touch a KMS
 * object.  The log lines below are the P1 acceptance evidence.
 *
 * Interrupts: none.  Every command here is a boot-time request/response, so
 * vp_cmd_sync() polls the used ring with a bounded spin, and vp_setup()
 * parked the config MSI-X vector on VIRTIO_MSI_NO_VECTOR -- the device has
 * nothing to signal and the scan-time MSI policy stays dormant.
 *
 * Protocol constants (command codes, ctrl header layout, display-info
 * payload) are cross-checked against the OASIS spec and Linux's
 * include/uapi/linux/virtio_gpu.h -- a BSD-3 header whose license permits
 * using its definitions for compatible drivers.  The implementation is
 * original.  x86 is little-endian, so the spec's le32 fields are native.
 */
#include <stdint.h>
#include <stddef.h>

#include <gnos/debugcon.h>
#include <gnos/pmm.h>
#include <gnos/pci.h>
#include <drm/virtio_gpu.h>
#include <virtio_pci.h>

#define VIRTIO_DEV_GPU_MODERN 0x1050
#define VIRTIO_DEV_GPU_LEGACY 0x1010

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  pad[3];
} virtio_gpu_ctrl_hdr_t;

/* The 2D commands P1 touches.  The rest of the 0x0100 range and the whole
 * 0x0200 (3D) range are out of scope per the design doc. */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO 0x0100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO 0x1101

#define VIRTIO_GPU_MAX_SCANOUTS 16

typedef struct {
    uint32_t x, y, width, height; /* struct virtio_gpu_rect */
    uint32_t enabled;
    uint32_t flags;
} virtio_gpu_display_one_t;

typedef struct {
    virtio_gpu_ctrl_hdr_t    hdr;
    virtio_gpu_display_one_t pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} virtio_gpu_resp_display_info_t;

/* Device-config field offsets (struct virtio_gpu_config). */
#define VIRTIO_GPU_CFG_EVENTS_READ   0
#define VIRTIO_GPU_CFG_EVENTS_CLEAR  4
#define VIRTIO_GPU_CFG_NUM_SCANOUTS  8
#define VIRTIO_GPU_CFG_NUM_CAPSETS   12

/* One command in flight at a time (vp_cmd_sync is single-threaded), so a
 * small queue is ample; the pool slots are future posting headroom -- the
 * command path works from caller buffers. */
#define VP_GPU_CTRLQ_MAX   16
#define VP_GPU_CTRLQ_BUFSZ 1024

/* Boot-time command budget: the order the network driver's transmit timeout
 * (VIO_TX_TIMEOUT) uses, which QEMU's effectively-synchronous 2D path clears
 * with room to spare. */
#define VP_GPU_CMD_TIMEOUT 2000000u

static vp_device_t    g_gpu;
static vp_virtqueue_t g_ctrlq;
static uint64_t      g_cmd_phys;
static uint64_t      g_resp_phys;
static int           g_ok;

int virtio_gpu_init(void)
{
    if (!vp_find(&g_gpu, "virtio-gpu", VIRTIO_DEV_GPU_MODERN, VIRTIO_DEV_GPU_LEGACY)) {
        dbg_puts("virtio-gpu: no 1af4:1010/1050 on the bus, skipping\r\n");
        return 0;
    }

    pci_enable(g_gpu.pci);

    if (!vp_setup(&g_gpu))
        return 0; /* already logged */

    /* The 2D path needs no device-specific feature: not VIRGL, not EDID, not
     * UUID, not BLOB -- nothing is offered that is not implemented, and the
     * transport adds VERSION_1 itself on the modern path. */
    if (!vp_negotiate(&g_gpu, 0, NULL))
        return 0; /* already logged */

    unsigned qmax = vp_queue_max(&g_gpu, 0);
    if (!qmax) {
        vp_fail(&g_gpu, "device refuses the control queue");
        return 0;
    }
    unsigned qnum = qmax < VP_GPU_CTRLQ_MAX ? qmax : VP_GPU_CTRLQ_MAX;
    if (!vp_setup_vq(&g_gpu, 0, qnum, VP_GPU_CTRLQ_BUFSZ, &g_ctrlq)) {
        vp_fail(&g_gpu, "out of memory building the control ring");
        return 0;
    }

    /* Command and response buffers: PMM frames, zeroed, and therefore in the
     * kernel direct map -- the contract virtio_pci.h documents for
     * vp_cmd_sync()'s segments.  On timeout nothing is released: the device
     * may still complete, and freeing the frames under it would hand it
     * memory the allocator can reuse. */
    g_cmd_phys  = pmm_alloc_zeroed();
    g_resp_phys = g_cmd_phys ? pmm_alloc_zeroed() : 0;
    if (!g_cmd_phys || !g_resp_phys) {
        if (g_cmd_phys)
            pmm_free(g_cmd_phys);
        vp_fail(&g_gpu, "out of memory for the command buffers");
        return 0;
    }

    /* DRIVER_OK: the queue is live now.  The spec forbids notifying before
     * this point; there is nothing pending to notify, so no kick here. */
    vp_set_status(&g_gpu, (uint8_t)(VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                               VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK));

    virtio_gpu_ctrl_hdr_t *cmd = (virtio_gpu_ctrl_hdr_t *)pmm_virt(g_cmd_phys);
    virtio_gpu_resp_display_info_t *resp =
        (virtio_gpu_resp_display_info_t *)pmm_virt(g_resp_phys);
    cmd->type     = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;
    cmd->flags    = 0;
    cmd->fence_id = 0;
    cmd->ctx_id   = 0;

    vp_virtq_seg seg = { .buf = cmd, .len = sizeof *cmd, .device_writes = false };
    int rc = vp_cmd_sync(&g_gpu, &g_ctrlq, &seg, 1, resp, sizeof *resp,
                          VP_GPU_CMD_TIMEOUT);
    if (rc == VP_ERR_TIMEOUT) {
        vp_fail(&g_gpu, "GET_DISPLAY_INFO timed out");
        return 0;
    }
    if (rc) {
        vp_fail(&g_gpu, "the control ring refused the command");
        return 0;
    }
    if (resp->hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
        dbg_puts("virtio-gpu: GET_DISPLAY_INFO answered ");
        dbg_puts_hexn(resp->hdr.type, 4);
        dbg_puts(", expected 1101\r\n");
        vp_set_status(&g_gpu, VIRTIO_STATUS_FAILED);
        return 0;
    }

    /* Events: read once, clear, ignore thereafter (design doc §1).  Handling
     * display-change events is L4 territory. */
    uint32_t events = vp_devcfg_read32(&g_gpu, VIRTIO_GPU_CFG_EVENTS_READ);
    if (events)
        vp_devcfg_write32(&g_gpu, VIRTIO_GPU_CFG_EVENTS_CLEAR, events);

    uint32_t scanouts = vp_devcfg_read32(&g_gpu, VIRTIO_GPU_CFG_NUM_SCANOUTS);
    uint32_t capsets  = vp_devcfg_read32(&g_gpu, VIRTIO_GPU_CFG_NUM_CAPSETS);
    if (!scanouts) {
        vp_fail(&g_gpu, "device reports no scanouts");
        return 0;
    }
    virtio_gpu_display_one_t *d0 = &resp->pmodes[0];

    g_ok = 1;

    dbg_puts("virtio-gpu: 1af4:");
    dbg_puts_hexn(g_gpu.pci->device, 4);
    dbg_puts(g_gpu.modern ? " modern transport, " : " legacy transport, ");
    dbg_puts_dec(scanouts);
    dbg_puts(" scanouts, ");
    dbg_puts_dec(capsets);
    dbg_puts(" capsets, scanout0 ");
    dbg_puts_dec(d0->width);
    dbg_puts("x");
    dbg_puts_dec(d0->height);
    dbg_puts(d0->enabled ? " enabled" : " disabled");
    dbg_puts("\r\n");
    return 1;
}

int virtio_gpu_present(void)
{
    return g_ok;
}

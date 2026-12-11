/* SPDX-License-Identifier: GPL-2.0 */
/*
 * virtio_gpu.h — VirtIO GPU scanout driver interface. (GPLv2)
 *
 * P1 of VIRTIO-GPU-DESIGN.md: the probe skeleton.  The shape mirrors
 * drm_svga.h on purpose -- when P2 lands, virtio_gpu_init() claims the
 * scanout through drm_scanout_set() exactly the way svga_init() does, and
 * the display chain in main.c picks the first provider that answers.
 *
 * Once P2 claims scanout, the drm_svga.h:26-28 ordering contract applies
 * unchanged: after pci_init(), after fbcon has its geometry, before the KMS
 * pipeline is built.  P1 only probes and logs, so its only ordering
 * requirement is pci_init().
 */
#ifndef INCLUDE_DRM_VIRTIO_GPU_H_
#define INCLUDE_DRM_VIRTIO_GPU_H_

/*
 * Find the device (1af4:1050 modern / 1af4:1010 transitional), bring the
 * transport up, and answer GET_DISPLAY_INFO as the read-only smoke command.
 * Returns 0 when there is no device or any step fails -- the reason is
 * already logged -- and non-zero when the device is up and understood.
 * Call once; a failure parks the device on FAILED and is not retried.
 */
int virtio_gpu_init(void);

/* Did virtio_gpu_init() succeed? */
int virtio_gpu_present(void);

#endif /* INCLUDE_DRM_VIRTIO_GPU_H_ */

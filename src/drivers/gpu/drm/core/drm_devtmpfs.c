/* SPDX-License-Identifier: GPL-2.0 */
/*
 * drm_devtmpfs.c — GNOS bridge for Uinxed's devtmpfs_register_char_device.
 * (GPLv2)
 *
 * Uinxed's DRM core describes its nodes with a tmpfs_device_ops_t table of
 * per-open callbacks.  GNOS's chrdev registry accepts those entries through
 * cdev_add(); this file is the adapter that publishes them.  GNOS's VFS has
 * no devtmpfs, so /dev nodes are published with vfs_register_devnum() and
 * dispatched through a flat vfs_ops_t keyed on the node.
 *
 * Every open of a /dev/dri node gets its own struct drm_file.  The VFS copies
 * the resolved vfs_node_t into each open-file description and invokes the new
 * ops->open() hook on that copy, so per-open state lives in the copy's priv:
 *
 *   struct drm_bridge_file { tmpfs_device_ops_t *ops; struct drm_file *file; }
 *
 * `ops` is the device-level table shared by every open of the node; `file` is
 * private to the open-file description.  The last close runs ops->close(),
 * which calls drm_release() and frees the wrapper.  ioctl/mmap/read/poll
 * unwrap the two and forward to the Uinxed table with the per-open file.
 *
 * The path argument is "/dev/dri/card0"-style; vfs_register_devnum wants
 * the name relative to /dev ("dri/card0").
 */
#include <drm/drm_devtmpfs.h>
#include <gnos/chrdev.h>
#include <gnos/kstring.h>
#include <drm/drm_device.h> /* drm_open, drm_release */
#include <drm/drm_init.h>   /* drm_get_singleton */

extern uint64_t g_hhdm; /* HHDM offset, defined in kernel.c */

/* Per-open-file state: the device-level ops table plus this descriptor's
 * DRM file.  Stored in the vfs_node_t copy owned by each open-file slot. */
struct drm_bridge_file {
    tmpfs_device_ops_t *ops;
    struct drm_file    *file;
};

static struct drm_bridge_file *bridge_of(vfs_node_t *n)
{
    return (struct drm_bridge_file *)n->priv;
}

/* vfs_ops_t::open -- one struct drm_file per open of a /dev/dri node. */
static int drm_bridge_open(vfs_node_t *n)
{
    tmpfs_device_ops_t     *ops = (tmpfs_device_ops_t *)n->priv;
    struct drm_device      *dev;
    struct drm_bridge_file *bf;
    struct drm_file        *fp;
    int                     ret;

    if (!ops)
        return -E_INVAL;
    dev = drm_get_singleton();
    if (!dev)
        return -E_NODEV;

    bf = kmalloc(sizeof(*bf));
    if (!bf)
        return -E_NOMEM;
    fp = malloc(sizeof(*fp));
    if (!fp) {
        kfree(bf);
        return -E_NOMEM;
    }
    memset(fp, 0, sizeof(*fp));
    ret = drm_open(dev, fp);
    if (ret != 0) {
        free(fp);
        kfree(bf);
        return ret;
    }
    /* GNOS runs one root compositor; DRM_AUTH is not a security boundary
     * here and libdrm expects the primary fd to be authenticated already. */
    fp->authenticated = true;

    bf->ops  = ops;
    bf->file = fp;
    n->priv  = bf;
    return 0;
}

/* vfs_ops_t::close -- undo open() when the last descriptor goes away. */
static void drm_bridge_close(vfs_node_t *n)
{
    struct drm_bridge_file *bf = bridge_of(n);

    if (!bf)
        return;
    if (bf->file)
        drm_release(bf->file);
    kfree(bf);
}

/* GNOS vfs_ops_t callbacks forwarding into the Uinxed table. */
static int32_t drm_bridge_ioctl(vfs_node_t *n, uint64_t cmd, uint64_t arg)
{
    struct drm_bridge_file *bf  = bridge_of(n);
    tmpfs_device_ops_t     *ops = bf ? bf->ops : NULL;
    struct drm_file        *fp  = bf ? bf->file : NULL;

    if (!ops || !ops->file_ioctl)
        return -E_NOTTY;
    if (!fp)
        return -E_NOMEM;
    return ops->file_ioctl(ops->ctx, fp, 0, (size_t)cmd, (void *)(uintptr_t)arg);
}

static int drm_bridge_mmap(vfs_node_t *n, uint64_t offset, uint64_t *phys, uint64_t *size)
{
    struct drm_bridge_file *bf       = bridge_of(n);
    tmpfs_device_ops_t     *ops      = bf ? bf->ops : NULL;
    struct drm_file        *fp       = bf ? bf->file : NULL;
    struct vm_area          fake_vma = {0}; /* GNOS has no VMAs; Uinxed's
                                               mmap callback wants one anyway */
    void *p;

    if (!ops || !ops->mmap)
        return -E_INVAL;
    if (!fp)
        return -E_NOMEM;
    p = ops->mmap(ops->ctx, fp, (uint64_t)offset, 0, 0, &fake_vma);
    if (!p)
        return -E_INVAL;
    /* p is a kernel-virtual (HHDM) pointer to the backing memory; sys_mmap
     * needs the *physical* address to build the user PTEs, so convert it. */
    *phys = ((uint64_t)(uintptr_t)p >= g_hhdm) ? (uint64_t)(uintptr_t)p - g_hhdm
                                               : (uint64_t)(uintptr_t)p;
    if (size) {
        /* Report the real GEM buffer size so sys_mmap() maps the whole
         * span; returning 0 would clamp the request to zero and leave the
         * mapping with no PTEs (user write -> page fault). */
        struct drm_gem_object *obj = drm_gem_object_lookup_by_offset(fp, offset);
        *size                      = obj ? obj->size : 0;
        if (obj)
            drm_gem_object_put(obj);
    }
    return 0;
}

static int32_t drm_bridge_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    struct drm_bridge_file *bf  = bridge_of(n);
    tmpfs_device_ops_t     *ops = bf ? bf->ops : NULL;
    struct drm_file        *fp  = bf ? bf->file : NULL;

    if (!ops || !ops->file_read)
        return 0;
    /* drm_read keeps its event queue per open file description; passing
     * NULL here made every read fail with -EINVAL while poll still
     * reported the fd readable -- Xorg's drmHandleEvent read loop then
     * span at 4000 iterations a second. */
    if (!fp)
        return -E_NOMEM;
    return (int32_t)ops->file_read(ops->ctx, fp, 0, buf, (size_t)off, (size_t)len);
}

static int32_t drm_bridge_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    struct drm_bridge_file *bf  = bridge_of(n);
    tmpfs_device_ops_t     *ops = bf ? bf->ops : NULL;
    struct drm_file        *fp  = bf ? bf->file : NULL;

    if (!ops || !ops->file_write)
        return 0;
    if (!fp)
        return -E_NOMEM;
    return (int32_t)ops->file_write(ops->ctx, fp, 0, buf, (size_t)off, (size_t)len);
}

static int drm_bridge_poll(vfs_node_t *n, int16_t events, int16_t *revents)
{
    struct drm_bridge_file *bf  = bridge_of(n);
    tmpfs_device_ops_t     *ops = bf ? bf->ops : NULL;
    struct drm_file        *fp  = bf ? bf->file : NULL;
    int                     mask;

    if (!ops || !ops->file_poll || !fp) {
        if (revents) {
            *revents = 0;
        }
        return 0;
    }
    mask = ops->file_poll(ops->ctx, fp, 0, (size_t)events);
    /* drm_poll answers in the same bit space as poll(2): POLLIN=0x1,
     * POLLOUT=0x4.  revents must carry the READY bits, not the requested
     * ones -- reporting the requested mask unconditionally (the old
     * behaviour) made every epoll wait succeed instantly. */
    if (revents) {
        *revents = (int16_t)(mask & ((int)events & (POLLIN | POLLOUT)));
    }
    return 0;
}

static const vfs_ops_t g_drm_ops = {
    .ioctl = drm_bridge_ioctl,
    .mmap  = drm_bridge_mmap,
    .read  = drm_bridge_read,
    .write = drm_bridge_write,
    .poll  = drm_bridge_poll,
    .open  = drm_bridge_open,
    .close = drm_bridge_close,
};

int devtmpfs_register_char_device(const char *path, uint64_t devt, uint64_t devt2,
                                  int file_stream_flags, tmpfs_device_ops_t *ops)
{
    char     name[64];
    uint32_t maj = (uint32_t)((devt >> 8) & 0xfff);
    uint32_t min = (uint32_t)((devt & 0xff) | ((devt >> 12) & 0xfffff00));

    (void)devt2;
    (void)file_stream_flags;

    if (!path || path[0] != '/' || !ops)
        return -E_INVAL;

    /* Uinxed's caller hands us a stack-local tmpfs_device_ops_t; the VFS
     * keeps the pointer in the node's priv, so it must survive the caller's
     * frame.  Copy it to the kernel heap. */
    tmpfs_device_ops_t *keep = kmalloc(sizeof(*keep));
    if (!keep)
        return -E_NOMEM;
    memcpy(keep, ops, sizeof(*keep));

    /* "/dev/dri/card0" -> "dri/card0" */
    if (strncmp(path, "/dev/", 5) == 0)
        path += 5;
    if (strlen(path) >= sizeof name) {
        kfree(keep);
        return -E_NAMETOOLONG;
    }
    memcpy(name, path, strlen(path) + 1);

    return vfs_register_devnum(name, &g_drm_ops, keep, maj, min);
}

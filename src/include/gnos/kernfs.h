/* SPDX-License-Identifier: GPL-2.0 */
/*
 * kernfs.h — the tree layer shared by every pseudo filesystem. (GPLv2)
 *
 * /proc, /sys, /debug, /sys/fs/cgroup and devtmpfs all generate their nodes
 * from live kernel state.  Each of them keeps its own content generator, but
 * the *tree* side (path routing, parent/children/sibling links, node lookup
 * and getdents64 enumeration) is identical.  kernfs owns that side so a node
 * resolved through any pseudo filesystem carries the same links as a tmpfs
 * or ext2 node.
 */
#ifndef GNUOS_KERNFS_H
#define GNUOS_KERNFS_H

#include <stdint.h>

#include <gnos/vfs.h>

typedef struct kernfs_node kernfs_node_t;

/* A pseudo filesystem registers one root with these two callbacks.  `abs` is
 * the absolute path the caller asked for, `rel` is that path with the root
 * prefix removed (always '/' for the root itself).  `resolve` returns 0 with
 * a filled node, a negative errno, or -E_INVAL to mean "not mine" so the VFS
 * keeps walking its other backends.  `readdir` uses the same index contract
 * as procfs_readdir()/debugfs_readdir(): 0 on success, negative when done. */
typedef int (*kernfs_resolve_fn)(const char *abs, const char *rel, int follow, vfs_node_t *out);
typedef int (*kernfs_readdir_fn)(const char *abs, const char *rel, uint32_t index, char *name,
                                 uint8_t *dt);

struct kernfs_node {
    char           name[VFS_NAME_MAX];
    int            kind;
    uint16_t       mode;
    uint32_t       uid, gid;
    /* The last resolve of this path is recorded here so a tree walk
     * (kernfs_parent/kernfs_child, getdents-driven lookups) hands back the
     * same device metadata a direct lookup does: rdev for stat(2), and the
     * driver's own ops/priv so open() reaches the driver and not the kernfs
     * placeholder. */
    uint32_t       rdev;
    const vfs_ops_t *ops;
    void          *priv;
    kernfs_node_t *parent;
    kernfs_node_t *children;
    kernfs_node_t *sibling;
};

typedef struct {
    char     prefix[GNUOS_PATH_MAX];
    uint32_t prefix_len;
    kernfs_resolve_fn resolve;
    kernfs_readdir_fn readdir;
    kernfs_node_t     root;
    int               used;
    int               mounted; /* only mounted roots are visible in the VFS */
} kernfs_t;

/* Register a pseudo filesystem root.  Registration is the kernel's early
 * "build the tree" step (like devtmpfs_init); it does NOT put the tree at its
 * formal path -- that only happens through kernfs_mount() (mount(2)). */
int kernfs_register(const char *prefix, kernfs_resolve_fn resolve, kernfs_readdir_fn readdir);

/* Activate (or query) a registered root at its formal path.  Idempotent. */
int kernfs_mount(const char *prefix);
int kernfs_unmount(const char *prefix);
int kernfs_mounted(const char *prefix);

/* Find the root covering `abs` and write the relative path into `rel`. */
kernfs_t *kernfs_route(const char *abs, char *rel);

/* Route and dispatch a path resolution.  -E_INVAL means no pseudo filesystem
 * owns the path, in which case the VFS falls through to disk/tmpfs. */
int kernfs_resolve(const char *abs, vfs_node_t *out, int follow);

/* Enumerate the directory named by `abs`. */
int kernfs_readdir(const char *abs, uint32_t index, char *name, uint8_t *dt);

/* Fill a VFS node from a kernfs node, keeping the tree links. */
void kernfs_fill(const kernfs_node_t *kn, vfs_node_t *out);

/* Tree navigation for vfs_node_parent()/vfs_node_child(). */
int kernfs_parent(const vfs_node_t *node, vfs_node_t *out);
int kernfs_child(const vfs_node_t *node, const char *name, vfs_node_t *out);

/* Called once before any user space runs. */
void kernfs_init(void);

#endif

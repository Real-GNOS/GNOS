/* SPDX-License-Identifier: GPL-2.0 */
/*
 * kernfs.c — shared tree layer for GNOS pseudo filesystems. (GPLv2)
 *
 * Content generation stays in procfs/sysfs/debugfs/cgroup/devtmpfs; kernfs
 * owns the dentry-shaped part: one registered root per pseudo filesystem, a
 * persistent node pool with parent/children/sibling links, a common resolver
 * and a common getdents64 enumerator.  Every node handed to the VFS therefore
 * has non-NULL ops and the same tree links a tmpfs/ext2 node would have.
 */
#include <stddef.h>
#include <stdint.h>

#include <gnos/kernfs.h>
#include <gnos/kstring.h>

#define KERNFS_MAX_ROOTS  12
#define KERNFS_MAX_NODES  2048

static kernfs_t       g_roots[KERNFS_MAX_ROOTS];
static kernfs_node_t  g_nodes[KERNFS_MAX_NODES];
static uint32_t       g_node_used;

static int32_t kernfs_dir_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)n; (void)off; (void)buf; (void)len;
    return -E_ISDIR;
}

static int32_t kernfs_file_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)n; (void)off; (void)buf; (void)len;
    return -E_INVAL;
}

static const vfs_ops_t g_kernfs_dir_ops = {.read = kernfs_dir_read, .write = NULL};
static const vfs_ops_t g_kernfs_file_ops = {.read = kernfs_file_read, .write = NULL};

void kernfs_init(void)
{
    memset(g_roots, 0, sizeof(g_roots));
    memset(g_nodes, 0, sizeof(g_nodes));
    g_node_used = 0;
}

static kernfs_node_t *node_alloc(void)
{
    if (g_node_used >= KERNFS_MAX_NODES)
        return NULL;
    kernfs_node_t *n = &g_nodes[g_node_used++];
    memset(n, 0, sizeof(*n));
    n->ops    = &g_kernfs_file_ops;
    n->mode   = 0644;
    return n;
}

int kernfs_register(const char *prefix, kernfs_resolve_fn resolve, kernfs_readdir_fn readdir)
{
    if (!prefix || prefix[0] != '/' || !resolve || !readdir)
        return -E_INVAL;
    for (int i = 0; i < KERNFS_MAX_ROOTS; i++) {
        if (g_roots[i].used)
            continue;
        kernfs_t *k = &g_roots[i];
        strncpy(k->prefix, prefix, GNUOS_PATH_MAX - 1);
        k->prefix[GNUOS_PATH_MAX - 1] = 0;
        k->prefix_len = (uint32_t)strlen(k->prefix);
        k->resolve    = resolve;
        k->readdir    = readdir;
        k->used       = 1;

        const char *leaf = k->prefix;
        for (const char *p = k->prefix; *p; p++)
            if (*p == '/' && p[1])
                leaf = p + 1;
        strncpy(k->root.name, leaf, VFS_NAME_MAX - 1);
        k->root.name[VFS_NAME_MAX - 1] = 0;
        k->root.kind = VFS_DIR;
        k->root.mode = 0755;
        k->root.ops  = &g_kernfs_dir_ops;
        return 0;
    }
    return -E_NOMEM;
}

int kernfs_mount(const char *prefix)
{
    if (!prefix || prefix[0] != '/')
        return -E_INVAL;
    for (int i = 0; i < KERNFS_MAX_ROOTS; i++) {
        kernfs_t *k = &g_roots[i];
        if (k->used && strcmp(k->prefix, prefix) == 0) {
            k->mounted = 1;
            return 0;
        }
    }
    return -E_NOENT;
}

int kernfs_unmount(const char *prefix)
{
    if (!prefix || prefix[0] != '/')
        return -E_INVAL;
    for (int i = 0; i < KERNFS_MAX_ROOTS; i++) {
        kernfs_t *k = &g_roots[i];
        if (k->used && strcmp(k->prefix, prefix) == 0) {
            k->mounted = 0;
            return 0;
        }
    }
    return -E_NOENT;
}

int kernfs_mounted(const char *prefix)
{
    if (!prefix || prefix[0] != '/')
        return 0;
    for (int i = 0; i < KERNFS_MAX_ROOTS; i++)
        if (g_roots[i].used && g_roots[i].mounted && strcmp(g_roots[i].prefix, prefix) == 0)
            return 1;
    return 0;
}

kernfs_t *kernfs_route(const char *abs, char *rel)
{
    if (!abs || abs[0] != '/')
        return NULL;
    kernfs_t *best = NULL;
    uint32_t  bestlen = 0;
    for (int i = 0; i < KERNFS_MAX_ROOTS; i++) {
        kernfs_t *k = &g_roots[i];
        if (!k->used || !k->mounted)
            continue;
        if (strcmp(abs, k->prefix) == 0) {
            if (k->prefix_len >= bestlen) {
                best = k;
                bestlen = k->prefix_len;
                if (rel) { rel[0] = '/'; rel[1] = 0; }
            }
            continue;
        }
        if (strncmp(abs, k->prefix, k->prefix_len) == 0 && abs[k->prefix_len] == '/' &&
            k->prefix_len >= bestlen) {
            best = k;
            bestlen = k->prefix_len;
            if (rel) {
                strncpy(rel, abs + k->prefix_len, GNUOS_PATH_MAX - 1);
                rel[GNUOS_PATH_MAX - 1] = 0;
            }
        }
    }
    return best;
}

static kernfs_node_t *find_child(kernfs_node_t *dir, const char *name)
{
    if (!dir || !name)
        return NULL;
    for (kernfs_node_t *c = dir->children; c; c = c->sibling)
        if (strcmp(c->name, name) == 0)
            return c;
    return NULL;
}

static void attach(kernfs_node_t *dir, kernfs_node_t *child)
{
    child->parent  = dir;
    child->sibling = dir->children;
    dir->children  = child;
}

static kernfs_node_t *make_child(kernfs_node_t *dir, const char *name, int kind, uint8_t dt)
{
    kernfs_node_t *n = find_child(dir, name);
    if (n)
        return n;
    n = node_alloc();
    if (!n)
        return NULL;
    strncpy(n->name, name, VFS_NAME_MAX - 1);
    n->name[VFS_NAME_MAX - 1] = 0;
    n->kind  = kind;
    n->mode  = (kind == VFS_DIR) ? 0755 : 0644;
    n->ops   = (kind == VFS_DIR) ? &g_kernfs_dir_ops : &g_kernfs_file_ops;
    if (dt == 6)
        n->kind = VFS_BLOCKDEV;
    else if (dt == 2)
        n->kind = VFS_CHARDEV;
    else if (dt == 4)
        n->kind = VFS_DIR;
    attach(dir, n);
    return n;
}

/* Walk a root-relative path, creating cached directory nodes on the way. */
static kernfs_node_t *walk_dir(kernfs_t *k, const char *rel)
{
    kernfs_node_t *n = &k->root;
    if (!rel || rel[0] != '/')
        return n;
    const char *p = rel + 1;
    while (*p) {
        const char *slash = p;
        while (*slash && *slash != '/')
            slash++;
        size_t len = (size_t)(slash - p);
        if (len && !(len == 1 && p[0] == '.') && !(len == 2 && p[0] == '.' && p[1] == '.')) {
            char name[VFS_NAME_MAX];
            size_t take = len < sizeof(name) - 1 ? len : sizeof(name) - 1;
            memcpy(name, p, take);
            name[take] = 0;
            kernfs_node_t *c = find_child(n, name);
            if (!c)
                c = make_child(n, name, VFS_DIR, 4);
            if (!c)
                return NULL;
            n = c;
        }
        p = *slash ? slash + 1 : slash;
    }
    return n;
}

static kernfs_node_t *node_for_path(const char *abs, vfs_node_t *out)
{
    char rel[GNUOS_PATH_MAX];
    kernfs_t *k = kernfs_route(abs, rel);
    if (!k)
        return NULL;
    /* The mount point itself is the registered root node.  Treating it like
     * any other leaf made a child named after the last path component under
     * that root (e.g. /dev -> root --"dev"--> node), so the returned node was
     * the root's child and had no children of its own: /dev's tree walk saw
     * an empty directory while /dev/null resolved fine. */
    if (strcmp(rel, "/") == 0)
        return &k->root;
    kernfs_node_t *dir = walk_dir(k, rel);
    if (!dir)
        return NULL;
    const char *leaf = out->name[0] ? out->name : abs;
    for (const char *p = abs; *p; p++)
        if (*p == '/' && p[1])
            leaf = p + 1;
    return make_child(dir, leaf, out->kind, 0);
}

void kernfs_fill(const kernfs_node_t *kn, vfs_node_t *out)
{
    if (!kn || !out)
        return;
    memset(out, 0, sizeof(*out));
    strncpy(out->name, kn->name, VFS_NAME_MAX - 1);
    out->name[VFS_NAME_MAX - 1] = 0;
    out->kind      = kn->kind;
    out->ops       = kn->ops ? kn->ops : &g_kernfs_file_ops;
    out->priv      = kn->priv;
    out->mode      = kn->mode;
    out->uid       = kn->uid;
    out->gid       = kn->gid;
    out->rdev      = kn->rdev;
    out->parent    = (void *)kn->parent;
    out->children  = (void *)kn->children;
    out->sibling   = (void *)kn->sibling;
    out->kfn       = (void *)kn;
}

int kernfs_resolve(const char *abs, vfs_node_t *out, int follow)
{
    char rel[GNUOS_PATH_MAX];
    kernfs_t *k = kernfs_route(abs, rel);
    if (!k)
        return -E_INVAL;
    int r = k->resolve(abs, rel, follow, out);
    if (r < 0)
        return r;
    /* A pseudo filesystem must never hand the VFS a directory with no ops:
     * several read paths assume a resolved node is callable. */
    if (!out->ops)
        out->ops = (out->kind == VFS_DIR) ? &g_kernfs_dir_ops : &g_kernfs_file_ops;
    kernfs_node_t *kn = node_for_path(abs, out);
    if (kn) {
        /* Keep the cached tree node in step with the generator's answer.  A
         * /dev entry's rdev, mode and driver ops come from the live device
         * registry on every resolve; without this the node cached here would
         * still describe what the path looked like the first time (0644,
         * rdev 0, kernfs placeholder ops) when reached from a tree walk. */
        kn->kind  = out->kind;
        kn->mode  = out->mode;
        kn->uid   = out->uid;
        kn->gid   = out->gid;
        kn->rdev  = out->rdev;
        kn->ops   = out->ops;
        kn->priv  = out->priv;
        out->parent   = (void *)kn->parent;
        out->children = (void *)kn->children;
        out->sibling  = (void *)kn->sibling;
        out->kfn      = (void *)kn;
    }
    return 0;
}

int kernfs_readdir(const char *abs, uint32_t index, char *name, uint8_t *dt)
{
    char rel[GNUOS_PATH_MAX];
    kernfs_t *k = kernfs_route(abs, rel);
    if (!k)
        return -E_INVAL;
    int r = k->readdir(abs, rel, index, name, dt);
    if (r < 0)
        return r;
    if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
        kernfs_node_t *dir = walk_dir(k, rel);
        if (dir)
            make_child(dir, name, (int)(*dt == 4 ? VFS_DIR : VFS_FILE), *dt);
    }
    return 0;
}

/* Rebuild the absolute path of a cached tree node so navigation can ask the
 * filesystem's own resolver for fresh metadata instead of trusting the copy
 * cached at the last resolve.  Returns 0 and fills `buf` when the node belongs
 * to a registered kernfs root. */
static int node_abs_path(const kernfs_node_t *kn, char *buf, size_t cap)
{
    const kernfs_node_t *chain[32];
    int depth = 0;
    const kernfs_node_t *n = kn;
    while (n && depth < (int)(sizeof(chain) / sizeof(chain[0]))) {
        chain[depth++] = n;
        if (!n->parent)
            break;
        n = n->parent;
    }
    if (depth == 0 || chain[depth - 1]->parent)
        return -E_INVAL; /* not attached under any root */

    kernfs_t *root = NULL;
    for (int i = 0; i < KERNFS_MAX_ROOTS; i++) {
        if (g_roots[i].used && &g_roots[i].root == chain[depth - 1]) {
            root = &g_roots[i];
            break;
        }
    }
    if (!root)
        return -E_NOENT;

    size_t pl = root->prefix_len;
    if (pl + 1 > cap)
        return -E_NAMETOOLONG;
    memcpy(buf, root->prefix, pl);
    size_t len = pl;
    for (int i = depth - 2; i >= 0; i--) { /* children below the root, top down */
        const char *name = chain[i]->name;
        size_t      nl   = strlen(name);
        if (len + 1 + nl + 1 > cap)
            return -E_NAMETOOLONG;
        buf[len++] = '/';
        memcpy(buf + len, name, nl);
        len += nl;
    }
    buf[len] = 0;
    return 0;
}

int kernfs_parent(const vfs_node_t *node, vfs_node_t *out)
{
    kernfs_node_t *kn = node ? (kernfs_node_t *)node->kfn : NULL;
    if (!kn || !kn->parent)
        return -E_NOENT;
    char path[GNUOS_PATH_MAX];
    if (node_abs_path(kn->parent, path, sizeof(path)) == 0 &&
        kernfs_resolve(path, out, 0) == 0)
        return 0;
    kernfs_fill(kn->parent, out);
    return 0;
}

int kernfs_child(const vfs_node_t *node, const char *name, vfs_node_t *out)
{
    kernfs_node_t *kn = node ? (kernfs_node_t *)node->kfn : NULL;
    if (!kn || !name)
        return -E_INVAL;
    kernfs_node_t *c = find_child(kn, name);
    if (!c)
        return -E_NOENT;
    /* Resolve by path so the answer reflects the live generator: a device
     * that has been unregistered since readdir() must disappear, and a live
     * one must carry its rdev and driver ops, not the cached placeholder. */
    char path[GNUOS_PATH_MAX];
    if (node_abs_path(c, path, sizeof(path)) == 0) {
        int r = kernfs_resolve(path, out, 0);
        if (r == 0)
            return 0;
        if (r == -E_NOENT)
            return r;
    }
    kernfs_fill(c, out);
    return 0;
}

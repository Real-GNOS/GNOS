/* SPDX-License-Identifier: GPL-2.0 */
/*
 * cgroup_fs.c - cgroupfs directory and control-file implementation.
 *
 * Resolves paths below the cgroupfs mount, renders the v2 control files and
 * applies writes.  Every public entry point takes the scheduler lock for the
 * duration of the operation; the internal walkers below expect it held.
 */
#include <gnos/cgroup_internal.h>
#include <gnos/debugcon.h>
#include <gnos/kstring.h>

/* ------------------------------------------------------------------ */
/* Small text writers (numbers into a caller scratch buffer)          */
/* ------------------------------------------------------------------ */

typedef struct {
    char *buf;
    int   cap;
    int   len;
} cgbuf_t;

static void cg_char(cgbuf_t *b, char c)
{
    if (b->len < b->cap - 1)
        b->buf[b->len++] = c;
}

static void cg_str(cgbuf_t *b, const char *s)
{
    while (*s)
        cg_char(b, *s++);
}

static void cg_u64(cgbuf_t *b, uint64_t v)
{
    char tmp[24];
    int  n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        cg_char(b, tmp[--n]);
}
/* Number of live descendants (cgroup.stat's nr_descendants). */
static int count_descendants(int cg)
{
    int n = 0;
    for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling)
        n += 1 + count_descendants(c);
    return n;
}
/* ==== cgroupfs (resolve/readdir/control files) ========================= */

/* The well-known control files of a cgroup directory.  The always-present
 * ones are the v2 core files; the controller files exist only while that
 * controller is usable on the directory (enabled from the root). */
enum {
    F_PROCS,
    F_CONTROLLERS,
    F_SUBTREE,
    F_EVENTS,
    F_FREEZE,
    F_STAT,
    F_CPU_WEIGHT,
    F_CPU_LATENCY,
    F_CPU_MAX,
    F_CPU_STAT,
    F_PIDS_MAX,
    F_PIDS_CURRENT,
    F_MEM_CURRENT,
    F_MEM_MAX,
    F_MEM_STAT,
    F_MAX
};

typedef struct {
    const char *name;
    uint8_t     file; /* F_* */
    uint8_t     ctrl; /* CG_NCTRLS == always present */
} cgfile_t;

static const cgfile_t g_files[] = {
    {"cgroup.procs", F_PROCS, CG_NCTRLS},
    {"cgroup.controllers", F_CONTROLLERS, CG_NCTRLS},
    {"cgroup.subtree_control", F_SUBTREE, CG_NCTRLS},
    {"cgroup.events", F_EVENTS, CG_NCTRLS},
    {"cgroup.freeze", F_FREEZE, CG_NCTRLS},
    {"cgroup.stat", F_STAT, CG_NCTRLS},
    {"cpu.weight", F_CPU_WEIGHT, CG_CTRL_CPU},
    {"cpu.latency", F_CPU_LATENCY, CG_CTRL_CPU},
    {"cpu.max", F_CPU_MAX, CG_CTRL_CPU},
    {"cpu.stat", F_CPU_STAT, CG_CTRL_CPU},
    {"pids.max", F_PIDS_MAX, CG_CTRL_PIDS},
    {"pids.current", F_PIDS_CURRENT, CG_CTRL_PIDS},
    {"memory.current", F_MEM_CURRENT, CG_CTRL_MEM},
    {"memory.max", F_MEM_MAX, CG_CTRL_MEM},
    {"memory.stat", F_MEM_STAT, CG_CTRL_MEM},
};
#define NFILES ((int)(sizeof(g_files) / sizeof(g_files[0])))

/* Encode (cg, file) in the node's priv pointer: the pool is small, the
 * shift keeps both fields in 32 bits and 0 stays an invalid id. */
#define PRIV(cg, f)  ((void *)(uintptr_t)((((cg) + 1) << 8) | (f)))
#define PRIV_CG(p)   ((int)(((uintptr_t)(p) >> 8) - 1))
#define PRIV_FILE(p) ((int)((uintptr_t)(p) & 0xFF))

/* Directory reads are EISDIR; the children come back through getdents64,
 * which the VFS routes to cgfs_readdir() by mount path. */
static int32_t cgdir_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)n;
    (void)off;
    (void)buf;
    (void)len;
    return -E_ISDIR;
}

static const vfs_ops_t g_cgdir_ops = {.read = cgdir_read, .write = NULL};
/* Defined with cgfile_read/cgfile_write below; forward-declared so the
 * resolver above can reference it. */
static const vfs_ops_t g_cgfile_ops;

/* ---- rendering --------------------------------------------------------- */
static void render_file(int cg, int f, cgbuf_t *b)
{
    cgroup_t *g = &g_cgs[cg];
    switch (f) {
    case F_PROCS:
        /* Thread-group leaders that are direct members, ascending. */
        for (int i = 0; i < proc_capacity(); i++) {
            proc_t *q = proc_at(i);
            if (q->state == PROC_UNUSED || q->cg != cg || q->pid != q->tgid)
                continue;
            cg_u64(b, (uint64_t)q->pid);
            cg_char(b, '\n');
        }
        break;
    case F_CONTROLLERS: {
        for (int k = 0; k < CG_NCTRLS; k++) {
            if (!cg_ctrl_usable(cg, CG_CTRL_BIT(k)))
                continue;
            if (b->len > 0 && b->buf[b->len - 1] != '\n' && b->buf[b->len - 1] != ' ')
                cg_char(b, ' ');
            cg_str(b, (k == CG_CTRL_CPU) ? "cpu" : (k == CG_CTRL_PIDS) ? "pids" : "memory");
        }
        cg_char(b, '\n');
        break;
    }
    case F_SUBTREE:
        for (int k = 0; k < CG_NCTRLS; k++) {
            if (!(g->subtree_ctl & CG_CTRL_BIT(k)))
                continue;
            cg_char(b, '+');
            cg_str(b, (k == CG_CTRL_CPU) ? "cpu" : (k == CG_CTRL_PIDS) ? "pids" : "memory");
            cg_char(b, ' ');
        }
        if (b->len > 0 && b->buf[b->len - 1] == ' ')
            b->len--;
        cg_char(b, '\n');
        break;
    case F_EVENTS:
        cg_str(b, "populated ");
        cg_u64(b, g->populated ? 1 : 0);
        cg_str(b, "\nfrozen ");
        cg_u64(b, cg_frozen_effective(cg));
        cg_char(b, '\n');
        break;
    case F_FREEZE:
        cg_u64(b, g->frozen ? 1 : 0);
        cg_char(b, '\n');
        break;
    case F_STAT:
        cg_str(b, "nr_descendants ");
        cg_u64(b, count_descendants(cg));
        cg_str(b, "\nnr_dying_descendants 0\n");
        break;
    case F_CPU_WEIGHT:
        cg_u64(b, g->weight);
        cg_char(b, '\n');
        break;
    case F_CPU_LATENCY:
        cg_u64(b, (uint64_t)g->latency);
        cg_char(b, '\n');
        break;
    case F_CPU_MAX:
        if (g->quota_ticks == 0)
            cg_str(b, "max ");
        else {
            cg_u64(b, g->quota_ticks * 10000ULL); /* ticks -> usec */
            cg_char(b, ' ');
        }
        cg_u64(b, g->period_ticks * 10000ULL);
        cg_char(b, '\n');
        break;
    case F_CPU_STAT:
        cg_str(b, "usage_usec ");
        cg_u64(b, g->usage_total * 10000ULL);
        cg_str(b, "\nthrottled_usec ");
        cg_u64(b, g->throttled_total * 10000ULL);
        cg_str(b, "\nnr_throttled ");
        cg_u64(b, g->nr_throttled);
        cg_char(b, '\n');
        break;
    case F_PIDS_MAX:
        if (g->pids_max < 0)
            cg_str(b, "max\n");
        else {
            cg_u64(b, (uint64_t)g->pids_max);
            cg_char(b, '\n');
        }
        break;
    case F_PIDS_CURRENT:
        cg_u64(b, cg_subtree_tasks_locked(cg));
        cg_char(b, '\n');
        break;
    case F_MEM_CURRENT:
        cg_u64(b, g->mem_bytes);
        cg_char(b, '\n');
        break;
    case F_MEM_MAX:
        if (g->mem_max == ~0ULL)
            cg_str(b, "max\n");
        else {
            cg_u64(b, g->mem_max);
            cg_char(b, '\n');
        }
        break;
    case F_MEM_STAT:
        cg_str(b, "anon ");
        cg_u64(b, g->mem_anon);
        cg_str(b, "\nfile ");
        cg_u64(b, g->mem_file);
        cg_str(b, "\n");
        break;
    default:
        break;
    }
}

/* ---- file read/write node ops ------------------------------------------ */

static int32_t cgfile_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    static char scratch[1024];

    int cg = PRIV_CG(n->priv);
    int f  = PRIV_FILE(n->priv);

    /* The scratch buffer is shared, so the render and the copy out both
     * happen under the sched lock. */
    sched_lock();
    cg_lock();
    if (!cg_live(cg)) {
        cg_unlock();
        sched_unlock();
        return -E_NOENT;
    }
    cgbuf_t b = {scratch, (int)sizeof(scratch), 0};
    render_file(cg, f, &b);
    uint32_t size   = (uint32_t)b.len;
    uint32_t copied = 0;
    if (off < size) {
        uint32_t avail = size - (uint32_t)off;
        if (len > avail)
            len = avail;
        memcpy(buf, scratch + off, len);
        copied = len;
    }
    /* Reading cgroup.events consumes the pending notification, so a poller
     * that comes back after the read only sees the next state transition. */
    if (f == F_EVENTS && off == 0 && copied > 0)
        g_cgs[cg].events_pending = 0;
    cg_unlock();
    sched_unlock();
    return (int32_t)copied;
}

/* Skip leading whitespace and parse the next unsigned token; `max` maps to
 * ~0ULL.  Returns 0 on success and advances *pp past the token. */
static int parse_u64(const char **pp, uint64_t *out)
{
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    if (p[0] == 'm' && p[1] == 'a' && p[2] == 'x' &&
        (p[3] == 0 || p[3] == ' ' || p[3] == '\n' || p[3] == '\r')) {
        *out = ~0ULL;
        *pp  = p + 3;
        return 0;
    }
    if (*p < '0' || *p > '9')
        return -E_INVAL;
    uint64_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (uint64_t)(*p - '0');
        p++;
    }
    *out = v;
    *pp  = p;
    return 0;
}

static int parse_s32(const char **pp, int *out)
{
    uint64_t v;
    int      r = parse_u64(pp, &v);
    if (r < 0)
        return r;
    if (v == ~0ULL)
        return -E_INVAL;
    *out = (int)v;
    return 0;
}

/* Apply a write to a control file.  The whole buffer is one logical write
 * regardless of the file offset, as on Linux. */
static int apply_write(int cg, int f, const char *data, uint32_t len)
{
    cgroup_t   *g   = &g_cgs[cg];
    const char *p   = data;
    const char *end = data + len;

    switch (f) {
    case F_PROCS: {
        /* One or more pids (thread-group leaders or members); each moves
         * that task's whole thread group into cg. */
        for (;;) {
            while (p < data + len && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
                p++;
            if (p >= data + len)
                break;
            uint64_t pid;
            if (parse_u64(&p, &pid) < 0)
                return -E_INVAL;
            if (pid > 0x7FFFFFFFULL)
                return -E_INVAL;
            int r = cg_move_tgid_locked((int)pid, cg); /* lock already held */
            if (r < 0)
                return r;
        }
        return (int)len;
    }
    case F_SUBTREE: {
        uint32_t want = g->subtree_ctl;
        for (;;) {
            while (p < data + len && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
                p++;
            if (p >= data + len)
                break;
            if (*p != '+' && *p != '-')
                return -E_INVAL;
            int on = (*p == '+');
            p++;
            uint32_t bit;
            if (strncmp(p, "cpu", 3) == 0)
                bit = CG_CTRL_BIT(CG_CTRL_CPU), p += 3;
            else if (strncmp(p, "pids", 4) == 0)
                bit = CG_CTRL_BIT(CG_CTRL_PIDS), p += 4;
            else if (strncmp(p, "memory", 6) == 0)
                bit = CG_CTRL_BIT(CG_CTRL_MEM), p += 6;
            else
                return -E_INVAL;
            if (on) {
                if (!cg_ctrl_usable(cg, bit))
                    return -E_INVAL; /* enable top-down first */
                /* "no internal processes": a cgroup with member tasks may
                 * not hand controllers down to its children (the root is
                 * exempt so the tree can be re-armed after a boot-time
                 * "-cpu" without moving init out of the way). */
                if (cg != CG_ROOT && cg_member_count(cg) > 0)
                    return -E_BUSY;
                want |= bit;
            } else {
                want &= ~bit;
            }
        }
        g->subtree_ctl = want;
        cg_refresh_weights_locked();
        return (int)len;
    }
    case F_CPU_WEIGHT: {
        int w;
        if (parse_s32(&p, &w) < 0)
            return -E_INVAL;
        if (w < CG_WEIGHT_MIN || w > CG_WEIGHT_MAX)
            return -E_RANGE;
        g->weight = (uint32_t)w;
        cg_refresh_weights_locked();
        return (int)len;
    }
    case F_CPU_LATENCY: {
        int v;
        if (parse_s32(&p, &v) < 0)
            return -E_INVAL;
        if (v < CG_LATENCY_MIN || v > CG_LATENCY_MAX)
            return -E_RANGE;
        /* No cached state to refresh: rq_enqueue() derives the slice from
         * the effective cpu.latency at every scheduling point. */
        g->latency = (int32_t)v;
        return (int)len;
    }
    case F_CPU_MAX: {
        uint64_t quota, period;
        if (parse_u64(&p, &quota) < 0)
            return -E_INVAL;
        if (parse_u64(&p, &period) < 0)
            return -E_INVAL;
        if (period == 0 || period == ~0ULL)
            return -E_INVAL;
        if (period < 10000) /* one tick minimum */
            period = 10000;
        uint32_t ticks = (uint32_t)((period + 9999) / 10000);
        if (ticks > 10000) /* cap at ~100 s */
            return -E_RANGE;
        uint64_t qticks = (quota == ~0ULL) ? 0 : (uint64_t)((quota + 9999) / 10000);
        /* A new, larger period may already be over: sync now. */
        cg_cpu_set_max(g, qticks, ticks);
        return (int)len;
    }
    case F_PIDS_MAX: {
        /* cgroup v2 spells the unlimited limit "max"; systemd writes it
         * when configuring slices, and the read side reports it back.
         * The token has to be exactly "max": a three-byte prefix match also
         * accepted "maxx" and "maximum", which no kernel takes. */
        if (end - p >= 3 && p[0] == 'm' && p[1] == 'a' && p[2] == 'x' &&
            (p + 3 == end || p[3] == '\n')) {
            g->pids_max = -1;
            return (int)len;
        }
        int v;
        if (parse_s32(&p, &v) < 0)
            return -E_INVAL;
        g->pids_max = (v < 0) ? -1 : v;
        return (int)len;
    }
    case F_MEM_MAX: {
        uint64_t v;
        if (parse_u64(&p, &v) < 0)
            return -E_INVAL;
        g->mem_max = v; /* stored; no enforcement */
        return (int)len;
    }
    case F_FREEZE: {
        int v;
        if (parse_s32(&p, &v) < 0)
            return -E_INVAL;
        if (v != 0 && v != 1)
            return -E_INVAL;
        cg_set_frozen(cg, v);
        return (int)len;
    }
    default:
        return -E_ROFS;
    }
}

static int32_t cgfile_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)off;
    int cg = PRIV_CG(n->priv);
    int f  = PRIV_FILE(n->priv);
    if (!cg_live(cg))
        return -E_NOENT;
    if (len == 0)
        return 0;
    /* The buffer must be usable as a C string for the token parsers; a
     * control-file write never exceeds one small line. */
    if (len > 255)
        return -E_INVAL;
    char tmp[256];
    memcpy(tmp, buf, len);
    tmp[len] = 0;

    sched_lock();
    cg_lock();
    int r = apply_write(cg, f, tmp, len);
    cg_unlock();
    sched_unlock();
    return (r < 0) ? r : (int32_t)len;
}

/* ---- poll --------------------------------------------------------------- */

/* cgroup.events reports POLLPRI while a state change is pending.  The core
 * clears events_pending when the file is read. */
static int cgfile_poll(vfs_node_t *n, int16_t events, int16_t *revents)
{
    int cg = PRIV_CG(n->priv);
    int f  = PRIV_FILE(n->priv);

    int16_t r = 0;
    sched_lock();
    cg_lock();
    if (!cg_live(cg)) {
        cg_unlock();
        sched_unlock();
        return -E_NOENT;
    }
    if (f == F_EVENTS && g_cgs[cg].events_pending)
        r = (int16_t)(events & POLLPRI);
    *revents = r;
    cg_unlock();
    sched_unlock();
    return 0;
}

/* ---- lookup ------------------------------------------------------------- */

static int name_to_file(int cg, const char *name, int *file_out)
{
    for (int i = 0; i < NFILES; i++) {
        if (g_files[i].ctrl != CG_NCTRLS && !cg_ctrl_usable(cg, CG_CTRL_BIT(g_files[i].ctrl)))
            continue;
        if (strcmp(g_files[i].name, name) == 0) {
            *file_out = i;
            return 1;
        }
    }
    return 0;
}

/* Split `rel` into components and walk the tree to the cgroup directory
 * named by everything but the last component.  Returns the cg slot, or -1.
 * When the last component is a control file of that directory, *file_out
 * receives its index and the return is still the directory's cg.  Caller
 * holds the sched lock. */
static int walk_rel(const char *rel, char *leaf, int leaf_cap, int *file_out)
{
    if (!rel || rel[0] != '/')
        return -1;
    if (file_out)
        *file_out = -1;

    int         cg = CG_ROOT;
    const char *p  = rel + 1;
    for (;;) {
        if (*p == 0)
            return cg; /* exactly a directory */
        while (*p == '/')
            p++;
        if (*p == 0)
            return cg;
        const char *start = p;
        while (*p && *p != '/')
            p++;
        int n = (int)(p - start);
        if (n > CG_NAME_MAX || n <= 0)
            return -1;

        /* A further component follows: this must be a child cgroup. */
        if (*p == '/') {
            int child = -1;
            for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling)
                if (g_cgs[c].live && (int)strlen(g_cgs[c].name) == n &&
                    memcmp(g_cgs[c].name, start, (size_t)n) == 0) {
                    child = c;
                    break;
                }
            if (child == -1)
                return -1;
            cg = child;
            continue;
        }

        /* Last component: a control file of cg, a child cgroup, or
         * nothing.  Control files win if a cgroup name collides with one. */
        char tmp[CG_NAME_MAX + 1];
        memcpy(tmp, start, (size_t)n);
        tmp[n] = 0;
        int idx;
        if (name_to_file(cg, tmp, &idx)) {
            if (leaf && leaf_cap > 0) {
                memcpy(leaf, tmp, (size_t)n + 1);
            }
            if (file_out)
                *file_out = idx;
            return cg;
        }
        for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling) {
            if (g_cgs[c].live && (int)strlen(g_cgs[c].name) == n &&
                memcmp(g_cgs[c].name, start, (size_t)n) == 0) {
                if (leaf && leaf_cap > 0)
                    memcpy(leaf, tmp, (size_t)n + 1);
                return c;
            }
        }
        return -1;
    }
}

int cgfs_resolve(const char *rel, vfs_node_t *out)
{
    if (!out)
        return -E_INVAL;
    memset(out, 0, sizeof(*out));

    sched_lock();
    cg_lock();
    char leaf[CG_NAME_MAX + 1];
    int  file = -1;
    int  cg   = walk_rel(rel, leaf, (int)sizeof(leaf), &file);
    if (cg < 0 || !cg_live(cg)) {
        cg_unlock();
        sched_unlock();
        return -E_NOENT;
    }
    if (file >= 0) {
        strncpy(out->name, g_files[file].name, VFS_NAME_MAX - 1);
        out->kind = VFS_FILE;
        out->size = 0;
        out->ops  = &g_cgfile_ops;
        out->priv = PRIV(cg, g_files[file].file);
    } else {
        strncpy(out->name, leaf[0] ? leaf : "cgroup", VFS_NAME_MAX - 1);
        out->kind = VFS_DIR;
        out->ops  = &g_cgdir_ops;
    }
    cg_unlock();
    sched_unlock();
    return 0;
}

int cgfs_readdir(const char *rel, uint32_t index, char *name, uint8_t *type)
{
    sched_lock();
    cg_lock();
    int cg = walk_rel(rel, NULL, 0, NULL);
    if (cg < 0 || !cg_live(cg)) {
        cg_unlock();
        sched_unlock();
        return -E_NOTDIR;
    }

    uint32_t n = 0;
    if (index == n++) {
        strncpy(name, ".", VFS_NAME_MAX - 1);
        *type = DT_DIR;
        cg_unlock();
        sched_unlock();
        return 0;
    }
    if (index == n++) {
        strncpy(name, "..", VFS_NAME_MAX - 1);
        *type = DT_DIR;
        cg_unlock();
        sched_unlock();
        return 0;
    }

    /* Child cgroups first, then the control files. */
    for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling) {
        if (!g_cgs[c].live)
            continue;
        if (index == n++) {
            strncpy(name, g_cgs[c].name, VFS_NAME_MAX - 1);
            *type = DT_DIR;
            cg_unlock();
            sched_unlock();
            return 0;
        }
    }
    for (int i = 0; i < NFILES; i++) {
        if (g_files[i].ctrl != CG_NCTRLS && !cg_ctrl_usable(cg, CG_CTRL_BIT(g_files[i].ctrl)))
            continue;
        if (index == n++) {
            strncpy(name, g_files[i].name, VFS_NAME_MAX - 1);
            *type = DT_REG;
            cg_unlock();
            sched_unlock();
            return 0;
        }
    }
    cg_unlock();
    sched_unlock();
    return -E_NOENT;
}

/* ------------------------------------------------------------------ */
/* mkdir / rmdir                                                      */
/* ------------------------------------------------------------------ */

static int name_ok(const char *name)
{
    if (!name || name[0] == 0)
        return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    for (const char *p = name; *p; p++) {
        if (*p == '/')
            return 0;
    }
    return (int)strlen(name) <= CG_NAME_MAX;
}

int cgfs_mkdir(const char *rel)
{
    if (!rel || rel[0] != '/')
        return -E_INVAL;
    if (rel[1] == 0)
        return -E_EXIST; /* "mkdir /" */

    /* Split off the final component: the parent directory must exist and
     * the child name must be a fresh one. */
    const char *slash = rel;
    for (const char *p = rel; *p; p++)
        if (*p == '/')
            slash = p;

    char parent_rel[GNUOS_PATH_MAX];
    int  plen = (int)(slash - rel);
    if (plen == 0) {
        strncpy(parent_rel, "/", sizeof(parent_rel) - 1);
    } else {
        memcpy(parent_rel, rel, (size_t)plen);
        parent_rel[plen] = 0;
    }
    const char *name = slash + 1;
    if (!name_ok(name))
        return -E_INVAL;

    sched_lock();
    cg_lock();
    int cg = walk_rel(parent_rel, NULL, 0, NULL);
    if (cg < 0 || !cg_live(cg)) {
        cg_unlock();
        sched_unlock();
        return -E_NOENT;
    }
    for (int c = g_cgs[cg].first_child; c != -1; c = g_cgs[c].next_sibling)
        if (g_cgs[c].live && strcmp(g_cgs[c].name, name) == 0) {
            cg_unlock();
            sched_unlock();
            return -E_EXIST;
        }

    /* A fresh static slot. */
    int slot = -1;
    for (int i = CG_ROOT + 1; i < MAX_CGS; i++)
        if (!g_cgs[i].live) {
            slot = i;
            break;
        }
    if (slot == -1) {
        cg_unlock();
        sched_unlock();
        return -E_NOSPC; /* static pool exhausted (never reused) */
    }

    cgroup_t *g = &g_cgs[slot];
    memset(g, 0, sizeof(*g));
    strncpy(g->name, name, CG_NAME_MAX);
    g->live               = 1;
    g->parent             = cg;
    g->first_child        = -1;
    g->next_sibling       = g_cgs[cg].first_child;
    g_cgs[cg].first_child = slot;
    g->weight             = CG_WEIGHT_DEFAULT;
    g->latency            = CG_LATENCY_DEFAULT;
    g->period_ticks       = CG_PERIOD_DEFAULT_TICKS;
    g->quota_ticks        = 0;
    g->pids_max           = -1;
    g->mem_max            = ~0ULL;
    g->park_head          = -1;
    g_nlive++;
    cg_refresh_weights_locked();
    cg_unlock();
    sched_unlock();
    return 0;
}

int cgfs_rmdir(const char *rel)
{
    if (!rel || rel[0] != '/' || strcmp(rel, "/") == 0)
        return -E_INVAL;

    sched_lock();
    cg_lock();
    int cg = walk_rel(rel, NULL, 0, NULL);
    if (cg < 0 || !cg_live(cg)) {
        cg_unlock();
        sched_unlock();
        return -E_NOENT;
    }
    if (cg == CG_ROOT) {
        cg_unlock();
        sched_unlock();
        return -E_BUSY;
    }
    if (cg_member_count(cg) > 0 || g_cgs[cg].first_child != -1 || g_cgs[cg].subtree_ctl != 0 ||
        g_cgs[cg].park_head != -1) {
        cg_unlock();
        sched_unlock();
        return -E_BUSY; /* not empty (tasks/children/controllers) */
    }
    g_cgs[cg].live = 0;
    g_nlive--;

    /* Unlink from the parent's child list. */
    int  parent = g_cgs[cg].parent;
    int *link   = &g_cgs[parent].first_child;
    while (*link != -1) {
        if (*link == cg) {
            *link = g_cgs[cg].next_sibling;
            break;
        }
        link = &g_cgs[*link].next_sibling;
    }
    cg_refresh_weights_locked();
    cg_unlock();
    sched_unlock();
    return 0;
}

/* ------------------------------------------------------------------ */
/* init and procfs helpers                                            */
/* ------------------------------------------------------------------ */

static const vfs_ops_t g_cgfile_ops = {
    .read = cgfile_read, .write = cgfile_write, .poll = cgfile_poll};

#ifdef SYSTRACE
/* Boot-time smoke test for the core event/freeze files.  This exercises the
 * same node ops user space uses: read cgroup.events, write cgroup.freeze,
 * poll for POLLPRI, read again, thaw and remove the test cgroup. */
void cgfs_selftest(void)
{
    char       buf[64];
    vfs_node_t ev;
    vfs_node_t fr;

    if (cgfs_mkdir("/selftest") < 0) {
        dbg_puts("CGROUP: selftest mkdir failed\r\n");
        return;
    }
    if (cgfs_resolve("/selftest/cgroup.events", &ev) < 0 ||
        cgfs_resolve("/selftest/cgroup.freeze", &fr) < 0) {
        dbg_puts("CGROUP: selftest resolve failed\r\n");
        cgfs_rmdir("/selftest");
        return;
    }

    int32_t n = ev.ops->read(&ev, 0, buf, sizeof(buf) - 1);
    if (n <= 0) {
        dbg_puts("CGROUP: selftest events read failed\r\n");
        cgfs_rmdir("/selftest");
        return;
    }
    buf[n] = 0;
    if (strcmp(buf, "populated 0\nfrozen 0\n") != 0) {
        dbg_puts("CGROUP: selftest bad initial events\r\n");
        cgfs_rmdir("/selftest");
        return;
    }

    if (fr.ops->write(&fr, 0, "1\n", 2) != 2) {
        dbg_puts("CGROUP: selftest freeze write failed\r\n");
        cgfs_rmdir("/selftest");
        return;
    }
    int16_t revents = 0;
    if (!ev.ops->poll || ev.ops->poll(&ev, POLLPRI, &revents) < 0 || !(revents & POLLPRI)) {
        dbg_puts("CGROUP: selftest poll failed\r\n");
        cgfs_rmdir("/selftest");
        return;
    }
    n = ev.ops->read(&ev, 0, buf, sizeof(buf) - 1);
    if (n <= 0) {
        dbg_puts("CGROUP: selftest events reread failed\r\n");
        cgfs_rmdir("/selftest");
        return;
    }
    buf[n] = 0;
    if (strcmp(buf, "populated 0\nfrozen 1\n") != 0) {
        dbg_puts("CGROUP: selftest bad frozen events\r\n");
        cgfs_rmdir("/selftest");
        return;
    }

    int32_t wr = fr.ops->write(&fr, 0, "0\n", 2);
    int32_t rr = cgfs_rmdir("/selftest");
    if (wr != 2 || rr < 0) {
        dbg_puts("CGROUP: selftest thaw/rmdir failed wr=");
        dbg_puts_hex((uint64_t)(int64_t)wr);
        dbg_puts(" rmdir=");
        dbg_puts_hex((uint64_t)(int64_t)rr);
        dbg_puts("\r\n");
        return;
    }
    dbg_puts("CGROUP: selftest ok\r\n");
}
#endif

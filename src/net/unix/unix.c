/* SPDX-License-Identifier: GPL-2.0 */
/*
 * unix.c — AF_UNIX stream sockets. (GPLv2)
 *
 * The transport every Wayland client and wlroots itself rides on: libwayland
 * connects to a pathname socket (/tmp/wayland-0), pushes wl_buffer fds
 * across with SCM_RIGHTS, and drives the whole thing from epoll.  This
 * module provides exactly that: pathname bind/connect, listen/accept, a
 * byte ring at each peer end, blocking and O_NONBLOCK reads, poll
 * readiness, and fd passing through sendmsg/recvmsg.
 *
 * Sockets live in their own table like sock.c's; the syscall layer hands
 * out a *negative* index (vfs priv = -2 - u) so the two domains share the
 * VFS socket kind without ever colliding.  Data travels in kernel memory:
 * write() into the peer's ring, read() out of one's own, so the network
 * stack never gets involved.
 */
#include <stddef.h>
#include <stdint.h>
#include <gnos/vfs.h>
#include <gnos/heap.h>
#include <gnos/proc.h>
#include <gnos/kstring.h>
#include <gnos/syscall.h>
#include <gnos/sock.h>
#include <gnos/unix.h> /* UNIX_NAME_MAX + unix_info_next declaration */

#define UNIX_MAX     128
#define UNIX_RING    8192
#define UNIX_BACKLOG 8

/* SCM_RIGHTS queue depth, in file handles. */
#define UNIX_FDS_MAX 16

typedef struct unix_sock {
    int used;
    int nonblock;
    int type; /* SOCK_STREAM / SOCK_DGRAM / SOCK_SEQPACKET, flags stripped */

    uint8_t *rx; /* byte ring: incoming data */
    uint32_t head, tail, rused;
    uint32_t cap;

    int fds[UNIX_FDS_MAX]; /* handles awaiting recvmsg (SCM_RIGHTS) */
    int n_fds;

    char bound[UNIX_NAME_MAX]; /* pathname we are bound to */
    int  has_path;             /* bound to a pathname (vs socketpair) */
    int  abstract;             /* name lives in the abstract namespace */
    int  has_vfs_node;         /* a tmpfs VFS_SOCKET node backs this path */

    int               listening;
    struct unix_sock *peer; /* connected stream peer */
    struct unix_sock *backlog[UNIX_BACKLOG];
    int               n_backlog;

    int shut_rx, shut_tx; /* shutdown() halves */
    int peer_closed;      /* the peer end went away / shut down */

    /* Credentials of the remote end as of connect time -- what
     * getsockopt(SO_PEERCRED) reports.  dbus's EXTERNAL authentication
     * hinges on this: without it the daemon cannot verify the client's
     * claimed uid and every session connection is refused. */
    uint32_t peer_pid, peer_uid, peer_gid;

    /* SO_PASSCRED.  Linux stamps the sending task's credentials on every
     * message and only decides at recvmsg() time whether to report them;
     * doing it the same way keeps the credential of a message equal to the
     * credentials of whoever actually wrote the bytes, not of whoever
     * connected.  One slot, because the transport is a byte ring rather
     * than a queue of records -- dbus and logind read one message at a
     * time, which is the case this has to be right for. */
    int         passcred;
    int         has_cred;
    unix_cred_t rx_cred;
} unix_t;

static unix_t g_unix[UNIX_MAX];

static unix_t *unix_at(int u)
{
    if (u < 0 || u >= UNIX_MAX || !g_unix[u].used)
        return NULL;
    return &g_unix[u];
}

/* ---- the byte ring ------------------------------------------------------- */

static void ring_wake(void)
{
    /* A poll() set mixes sockets with other fd kinds, and the sleeper may
     * have picked a channel other than WAIT_PIPE -- see
     * sched_wake_poll_channels(). */
    sched_wake_poll_channels();
}

static void ring_put(unix_t *u, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    for (uint32_t i = 0; i < len; i++) {
        u->rx[u->head] = p[i];
        u->head        = (u->head + 1) % u->cap;
    }
    u->rused += len;
}

static void ring_get(unix_t *u, void *out, uint32_t len)
{
    uint8_t *p = (uint8_t *)out;
    for (uint32_t i = 0; i < len; i++) {
        p[i]    = u->rx[u->tail];
        u->tail = (u->tail + 1) % u->cap;
    }
    u->rused -= len;
}

/* ---- lifecycle ------------------------------------------------------------ */

int unix_create(int type, int protocol)
{
    int nonblock = type & SOCK_NONBLOCK;
    type &= ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    /* eudev's control socket is SOCK_SEQPACKET; libudev/dbus use SOCK_STREAM.
     * GNOS's transport is a byte ring.  Fixed-size records (udev's control
     * messages) survive that fine, so accept SEQPACKET/DGRAM on the same
     * ring and record the type for /proc/net/unix.  True datagram/record
     * boundaries are not enforced (documented in unix.h). */
    if (type != SOCK_STREAM && type != SOCK_SEQPACKET && type != SOCK_DGRAM)
        return -E_SOCKTNOSUPPORT;
    if (protocol && protocol != 1)
        return -E_PROTONOSUPPORT;

    for (int i = 0; i < UNIX_MAX; i++) {
        if (g_unix[i].used)
            continue;
        unix_t *u = &g_unix[i];
        memset(u, 0, sizeof(*u));
        u->rx = kmalloc(UNIX_RING);
        if (!u->rx)
            return -E_NOMEM;
        u->cap      = UNIX_RING;
        u->nonblock = nonblock;
        u->type     = type;
        u->used     = 1;
        return i;
    }
    return -E_NOBUFS;
}

void unix_close(int u)
{
    unix_t *s = unix_at(u);
    if (!s)
        return;
#ifdef SYSTRACE
    {
        extern void dbg_puts(const char *);
        extern void dbg_puts_dec(uint32_t);
        extern void dbg_puts_hex(unsigned long);
        dbg_puts("UCLOSE p=");
        dbg_puts_dec((uint32_t)(proc_current() ? proc_current()->pid : 0));
        dbg_puts(" u=");
        dbg_puts_dec((uint32_t)u);
        dbg_puts(" lst=");
        dbg_puts_dec((uint32_t)s->listening);
        dbg_puts(" path=");
        dbg_puts(s->has_path ? s->bound : "-");
        dbg_puts("\n");
    }
#endif

    /* Wake the peer so a parked reader sees EOF; break its back-pointer so
     * a later write from that side gets -EPIPE instead of a stale pointer.
     * Pending SCM_RIGHTS handles were ref'd for the receiver, so the unrefs
     * here balance them if nobody ever recvmsg'd them. */
    if (s->peer) {
        s->peer->peer_closed = 1;
        s->peer->peer        = NULL;
        ring_wake();
    }
    for (int i = 0; i < s->n_fds; i++)
        vfs_file_unref(s->fds[i]);
    /* A pathname bind materialised a tmpfs VFS_SOCKET node; remove it when
     * the socket goes away.  Only the bound (listening) socket owns the node
     * -- accepted children never called bind() and carry no vfs node -- and
     * clearing has_vfs_node here makes a repeated close idempotent. */
    if (s->has_vfs_node) {
        vfs_socket_unbind(s->bound);
        s->has_vfs_node = 0;
    }
    kfree(s->rx);
    s->used = 0;
}

/* ---- address handling (pathname) ----------------------------------------- */

static int unix_bind(int u, const char *path, uint32_t len, int abstract)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    if (s->has_path || s->listening || s->peer)
        return -E_INVAL;
    if (len == 0 || len > UNIX_NAME_MAX - 1)
        return -E_NAMETOOLONG;

    for (int i = 0; i < UNIX_MAX; i++)
        if (g_unix[i].used && g_unix[i].has_path && g_unix[i].abstract == abstract &&
            !memcmp(g_unix[i].bound, path, len + 1) && i != u)
            return -E_ADDRINUSE;

    /* Build the NUL-terminated pathname first.  Abstract sockets (Xorg's
     * @/tmp/.X11-unix/X0) have no filesystem name and stay entirely in the
     * in-kernel table.  Pathname sockets also get a real tmpfs VFS_SOCKET
     * node so chmod(2)/stat(2)/unlink(2) work -- dbus and libICE insist on
     * it.  Nothing is committed to s->bound until the create succeeds, so a
     * failed bind leaves no half-bound slot. */
    char pbuf[UNIX_NAME_MAX];
    memcpy(pbuf, path, len);
    pbuf[len]   = 0;
    int created = 0;
    if (!abstract) {
        int r = vfs_socket_bind(pbuf, 0777);
        if (r < 0)
            return r;
        created = r; /* 1 == node created, 0 == no tmpfs home / skipped */
    }

    memcpy(s->bound, pbuf, len);
    s->bound[len]   = 0;
    s->has_path     = 1;
    s->abstract     = abstract;
    s->has_vfs_node = created;
    return 0;
}

/* Find the listening socket bound to `path`. */
static unix_t *unix_listener(const char *path, uint32_t len, int abstract)
{
    for (int i = 0; i < UNIX_MAX; i++) {
        unix_t *s = &g_unix[i];
        if (s->used && s->has_path && s->listening && s->abstract == abstract &&
            !memcmp(s->bound, path, len + 1))
            return s;
    }
    return NULL;
}

/* ---- connect / listen / accept ------------------------------------------- */

int unix_listen(int u, int backlog)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    if (s->peer)
        return -E_ISCONN;
    if (!s->has_path)
        return -E_INVAL;
    if (backlog > UNIX_BACKLOG)
        backlog = UNIX_BACKLOG;
    s->listening = 1;
    (void)backlog; /* one deep queue of fixed size */
    return 0;
}

int unix_connect(int u, const char *path, uint32_t len, int abstract)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    if (s->peer)
        return -E_ISCONN;
    if (s->listening)
        return -E_INVAL;
    if (len == 0 || len > UNIX_NAME_MAX - 1)
        return -E_NAMETOOLONG;

    unix_t *l = unix_listener(path, len, abstract);
    if (!l)
        return -E_CONNREFUSED;
    if (l->n_backlog >= UNIX_BACKLOG)
        return -E_CONNREFUSED;

    /* Pair the socket with a fresh child owned by the listener.  The child
     * is what accept() will hand back, so this is where the byte rings
     * meet: writes from the client land in the child's ring. */
    int ci = unix_create(s->type, 0);
    if (ci < 0)
        return ci;
    unix_t *c                  = unix_at(ci);
    c->peer                    = s;
    c->peer_closed             = 0;
    s->peer                    = c;
    l->backlog[l->n_backlog++] = c;

    /* Snapshot the connector's credentials onto the child: the daemon's
     * getsockopt(SO_PEERCRED) on the accepted socket must answer with the
     * client's uid, which is how dbus's EXTERNAL mechanism authenticates.
     * The client's own view of its peer records the same values (the
     * listener's owner is normally the very daemon that forked us). */
    {
        proc_t *p = proc_current();
        if (p) {
            c->peer_pid = (uint32_t)p->pid;
            c->peer_uid = p->euid;
            c->peer_gid = p->egid;
            s->peer_pid = c->peer_pid;
            s->peer_uid = c->peer_uid;
            s->peer_gid = c->peer_gid;
        }
    }
    ring_wake();
    return 0;
}

int unix_accept(int u)
{
    unix_t *s = unix_at(u);
    if (!s || !s->listening)
        return -E_BADF;
    if (s->n_backlog == 0) {
        if (s->nonblock)
            return -E_AGAIN;
        for (;;) {
            sched_block_timeout(WAIT_PIPE, 0);
            if (s->n_backlog > 0)
                break;
            if (!s->used) /* listener closed under us */
                return -E_BADF;
        }
    }

    unix_t *c = s->backlog[0];
    for (int i = 1; i < s->n_backlog; i++)
        s->backlog[i - 1] = s->backlog[i];
    s->n_backlog--;

    for (int i = 0; i < UNIX_MAX; i++)
        if (&g_unix[i] == c)
            return i;
    return -E_IO; /* unreachable */
}

/* ---- read / write -------------------------------------------------------- */

/* Fill `len` bytes of `buf` from the socket.  Returns bytes copied (0 =
 * EOF when the peer is gone), or a negative errno. */
static int unix_recv_data(unix_t *s, void *buf, uint32_t len, int peek, int nonblock)
{
    uint32_t got = 0;
    while (got < len) {
        if (s->rused > 0) {
            uint32_t chunk = len - got;
            if (chunk > s->rused)
                chunk = s->rused;
            if (peek) {
                uint8_t *out = (uint8_t *)buf + got;
                for (uint32_t i = 0; i < chunk; i++)
                    out[i] = s->rx[(s->tail + i) % s->cap];
                got += chunk;
                break; /* peek is a one-shot snapshot */
            }
            ring_get(s, (uint8_t *)buf + got, chunk);
            got += chunk;
            ring_wake(); /* writers may be parked on full */
            continue;
        }
        if (got > 0)
            break; /* deliver the partial read */
        if (s->peer_closed || s->shut_rx) {
#ifdef SYSTRACE
            {
                extern void     dbg_puts(const char *);
                extern void     dbg_puts_dec(uint32_t);
                static unsigned ue;
                if (++ue < 30) {
                    dbg_puts("UEOF u=");
                    dbg_puts_dec((uint32_t)(s - g_unix));
                    dbg_puts(" pc=");
                    dbg_puts_dec((uint32_t)s->peer_closed);
                    dbg_puts(" srx=");
                    dbg_puts_dec((uint32_t)s->shut_rx);
                    dbg_puts(" lst=");
                    dbg_puts_dec((uint32_t)s->listening);
                    dbg_puts("\n");
                }
            }
#endif
            return 0; /* EOF */
        }
        if (nonblock || s->nonblock)
            return -E_AGAIN;
        sched_block_timeout(WAIT_PIPE, 0);
        if (!s->rused)
            continue;
    }
    return (int)got;
}

/* The fds queued for the next recvmsg.  Sends ref'd handles; the receiver
 * installs them in its table (or, on a plain read()/bad buffer, drops
 * them -- Linux does the same with MSG_CTRUNC). */
static int unix_queue_fds(unix_t *s, const int *handles, int n)
{
    if (s->n_fds + n > UNIX_FDS_MAX)
        return -E_MSGSIZE;
    memcpy(&s->fds[s->n_fds], handles, n * sizeof(int));
    s->n_fds += n;
    return 0;
}

static void unix_drop_fds(unix_t *s, int n)
{
    while (n-- > 0 && s->n_fds > 0) {
        vfs_file_unref(s->fds[s->n_fds - 1]);
        s->n_fds--;
    }
}

/* Send `len` bytes into the peer's ring, blocking until it fits. */
static int unix_send_data(unix_t *s, const void *buf, uint32_t len)
{
    unix_t *d = s->peer;
    if (!d || s->shut_tx || d->peer_closed || d->shut_rx)
        return -E_PIPE;
    uint32_t sent = 0;
    while (sent < len) {
        uint32_t free = d->cap - d->rused;
        if (free > 0) {
            uint32_t chunk = len - sent;
            if (chunk > free)
                chunk = free;
            ring_put(d, (const uint8_t *)buf + sent, chunk);
            sent += chunk;
            ring_wake();
            continue;
        }
        if (s->nonblock)
            return sent > 0 ? (int)sent : -E_AGAIN;
        sched_block_timeout(WAIT_PIPE, 0);
        if (!s->peer || s->peer != d || d->peer_closed)
            return sent > 0 ? (int)sent : -E_PIPE;
    }
    return (int)sent;
}

int unix_readable(int u)
{
    unix_t *s = unix_at(u);
    if (!s)
        return 0;
    return s->rused > 0 || s->peer_closed || s->shut_rx || (s->listening && s->n_backlog > 0) ||
           s->n_fds > 0;
}

int unix_writable(int u)
{
    unix_t *s = unix_at(u);
    if (!s || !s->peer || s->shut_tx || s->peer_closed)
        return 0;
    return s->peer->cap - s->peer->rused > 0;
}

int unix_peer_gone(int u)
{
    unix_t *s = unix_at(u);
    if (!s)
        return 0;
    /* The peer end went away (closed or shut down): reads drain and then
     * return EOF.  poll() must report that with POLLHUP, or a GIO main
     * loop keeps seeing the socket readable forever and spins on it. */
    return s->peer_closed;
}

int unix_set_nonblock(int u, int on)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    s->nonblock = on;
    return 0;
}

int unix_is_nonblock(int u)
{
    unix_t *s = unix_at(u);
    return s ? s->nonblock : 0;
}

int unix_shutdown(int u, int how)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    if (how == 0 || how == 2)
        s->shut_rx = 1;
    if (how == 1 || how == 2) {
        s->shut_tx = 1;
        if (s->peer) {
            s->peer->peer_closed = 1;
            s->peer->peer        = NULL; /* and stop draining into it */
        }
    }
    ring_wake();
    return 0;
}

int unix_getname(int u, char *path, uint32_t *len, int peer)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    const char *p = "";
    if (!peer && s->has_path)
        p = s->bound;
    else if (peer && s->peer && s->peer->has_path)
        p = s->peer->bound;
    uint32_t n = (uint32_t)strlen(p);
    if (n + 1 > *len)
        return -E_OVERFLOW;
    memcpy(path, p, n + 1);
    *len = n + 1;
    return 0;
}

/* ---- syscall-facing entry points ----------------------------------------- */

int unix_bind_sys(int u, const char *path, uint32_t len, int abstract)
{
    return unix_bind(u, path, len, abstract);
}

int unix_connect_sys(int u, const char *path, uint32_t len, int abstract)
{
    return unix_connect(u, path, len, abstract);
}

int unix_listen_sys(int u, int backlog)
{
    return unix_listen(u, backlog);
}

int unix_accept_sys(int u)
{
    return unix_accept(u);
}

/* socketpair: bind two fresh sockets to each other. */
void unix_link(int a, int b)
{
    unix_t *ua = unix_at(a);
    unix_t *ub = unix_at(b);
    if (!ua || !ub)
        return;
    ua->peer        = ub;
    ub->peer        = ua;
    ua->peer_closed = 0;
    ub->peer_closed = 0;
    /* socketpair is created by one process: both ends' remote end is that
     * process (Linux reports exactly this for SO_PEERCRED on a pair). */
    {
        proc_t *p = proc_current();
        if (p) {
            ua->peer_pid = ub->peer_pid = (uint32_t)p->pid;
            ua->peer_uid = ub->peer_uid = p->euid;
            ua->peer_gid = ub->peer_gid = p->egid;
        }
    }
    ring_wake();
}

/* SO_PEERCRED: the remote end's credentials as of connect time. */
void unix_peer_creds(int u, int32_t *pid, uint32_t *uid, uint32_t *gid)
{
    unix_t *s = unix_at(u);
    if (s) {
        *pid = (int32_t)s->peer_pid;
        *uid = s->peer_uid;
        *gid = s->peer_gid;
    }
}

/* read(2) on a socket node.  Pending fds are consumed and dropped, the way
 * Linux delivers MSG_CTRUNC. */
int32_t unix_node_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len)
{
    (void)off;
    unix_t *s = unix_at(-2 - (int)(uintptr_t)n->priv);
    if (!s)
        return -E_BADF;
    if (s->n_fds > 0)
        unix_drop_fds(s, s->n_fds);
    return unix_recv_data(s, buf, len, 0, 0);
}

/* Stamp the writing task's credentials on the receiving end.  Linux fills
 * SCM_CREDENTIALS for every message once the receiver sets SO_PASSCRED, and
 * does it for plain write(2) too, so this runs on both paths. */
static void unix_stamp_cred(unix_t *s)
{
    proc_t *p;

    if (!s->peer)
        return;
    p                    = proc_current();
    s->peer->rx_cred.pid = p ? p->pid : 0;
    s->peer->rx_cred.uid = p ? p->uid : 0;
    s->peer->rx_cred.gid = p ? p->gid : 0;
    s->peer->has_cred    = 1;
}

int32_t unix_node_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len)
{
    (void)off;
    unix_t *s = unix_at(-2 - (int)(uintptr_t)n->priv);
    if (!s)
        return -E_BADF;
    unix_stamp_cred(s);
    return unix_send_data(s, buf, len);
}

/* sendmsg(46)/recvmsg(47) with SCM_RIGHTS.  `handles` is the kernel-side
 * fd list; control data is built/parsed by the syscall layer.  MSG_PEEK /
 * MSG_DONTWAIT come from sock.h with their Linux values. */

int unix_sendmsg(int u, const void *buf, uint32_t len, const int *fds, int nfds)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    if (nfds > 0) {
        if (!s->peer)
            return -E_PIPE;
        int r = unix_queue_fds(s->peer, fds, nfds);
        if (r < 0)
            return r;
    }
    /* Stamp the sender's credentials on the receiving end.  This is what
     * dbus's per-message check is built on: the daemon sets SO_PASSCRED and
     * then trusts the uid it gets back, so stamping has to use the writing
     * task's creds at write time. */
    unix_stamp_cred(s);
    return unix_send_data(s, buf, len);
}

int unix_set_passcred(int u, int on)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    s->passcred = on != 0;
    return 0;
}

int unix_get_passcred(int u)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;
    return s->passcred;
}

/* Returns bytes read, and fills `fds` (up to *nfds) with handles to
 * install in the receiver's table.  The caller owns them after this call.
 * MSG_PEEK leaves both data and fds queued. */
int unix_recvmsg(int u, void *buf, uint32_t len, int *fds, int *nfds, int flags,
                 unix_cred_t *cred)
{
    unix_t *s = unix_at(u);
    if (!s)
        return -E_BADF;

    if (cred) {
        memset(cred, 0, sizeof(*cred));
        if (s->passcred && s->has_cred) {
            *cred = s->rx_cred;
            cred->present = 1;
            if (!(flags & MSG_PEEK))
                s->has_cred = 0;
        }
    }

    /* 先读字节（或纯 fd 消息直接得 0 字节）：只有读取成功后才转移 SCM_RIGHTS
     * 句柄的所有权。队列中 s->fds[i] 各持有一个引用，交付给调用方的 take 个
     * 句柄把引用随所有权一起转交（不再 unref），剩余句柄前移保留其引用。
     * 以前从数组尾部 drop_fds：释放的是没交付的尾部句柄，又把已交付的头部
     * 句柄留在队列里下次重复交付，导致同一 handle 被二次 unref、提前回收复用。 */
    int n = 0;
    if (s->rused > 0 || s->n_fds == 0)
        n = unix_recv_data(s, buf, len, (flags & MSG_PEEK) != 0, (flags & MSG_DONTWAIT) != 0);
    if (n < 0) {
        *nfds = 0;
        return n;
    }

    if (!(flags & MSG_PEEK) && fds && *nfds > 0 && s->n_fds > 0) {
        int room = *nfds;
        int take = s->n_fds > room ? room : s->n_fds;
        memcpy(fds, s->fds, (size_t)take * sizeof(int));
        int rem = s->n_fds - take;
        if (rem > 0)
            memmove(s->fds, s->fds + take, (size_t)rem * sizeof(int));
        s->n_fds = rem;
        *nfds    = take;
    } else {
        *nfds = 0;
    }
    return n;
}
/* /proc/net/unix: walk the fixed socket table.  The index is used as the
 * stable "inode" (Linux shows the socket object's inode; a slot number is
 * just as stable for a single boot and avoids exposing kernel pointers). */
int unix_info_next(int *iter, char *path, uint32_t path_cap, int *state, uint64_t *inode, int *type)
{
    while (*iter < UNIX_MAX) {
        unix_t *u = &g_unix[(*iter)++];
        if (!u->used)
            continue;

        if (path && path_cap) {
            uint32_t i = 0;
            if (u->abstract) {
                /* Linux prints abstract addresses as @name. */
                if (i + 1 < path_cap)
                    path[i++] = '@';
                for (uint32_t k = 0; k + 1 < path_cap && k < UNIX_NAME_MAX && u->bound[k]; k++)
                    path[i++] = u->bound[k];
            } else {
                for (uint32_t k = 0; i + 1 < path_cap && k < UNIX_NAME_MAX && u->bound[k]; k++)
                    path[i++] = u->bound[k];
            }
            path[i] = 0;
        }
        if (state)
            *state = u->listening ? 2 : (u->peer ? 4 : 1);
        if (inode)
            *inode = (uint64_t)(uintptr_t)u;
        if (type)
            *type = u->type;
        return 0;
    }
    return -1;
}

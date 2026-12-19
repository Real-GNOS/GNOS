/* SPDX-License-Identifier: GPL-2.0 */
/*
 * unix.h — AF_UNIX stream sockets. (GPLv2)
 *
 * All functions take the unix-table index u (>= 0), never the VFS priv.
 * The syscall layer converts: vfs priv = -2 - u.
 */
#ifndef GNUCOS_UNIX_H
#define GNUCOS_UNIX_H

#include <stdint.h>
#include <gnos/vfs.h>

/* sockaddr_un.sun_path capacity (Linux: 108 bytes). */
#define UNIX_NAME_MAX 108

int  unix_create(int type, int protocol);
void unix_close(int u);

int unix_bind_sys(int u, const char *path, uint32_t len, int abstract);
int unix_connect_sys(int u, const char *path, uint32_t len, int abstract);
int unix_listen_sys(int u, int backlog);
int unix_accept_sys(int u);

/* socketpair(53): link two fresh sockets as peers. */
void unix_link(int a, int b);

/* read()/write() on the vfs node (dispatch targets for sock.c). */
int32_t unix_node_read(vfs_node_t *n, uint64_t off, void *buf, uint32_t len);
int32_t unix_node_write(vfs_node_t *n, uint64_t off, const void *buf, uint32_t len);

/* Credentials carried by SCM_CREDENTIALS: the first three members are laid
 * out exactly like struct ucred, so recvmsg() can copy the first 12 bytes
 * straight into the caller's control buffer.  `present` is kernel-side
 * bookkeeping and never leaves the syscall layer. */
typedef struct {
    int32_t  pid;
    uint32_t uid;
    uint32_t gid;
    int      present;
} unix_cred_t;

/* SO_PASSCRED: when set, recvmsg() reports the credentials of the task that
 * sent the most recent message.  The kernel stamps every send regardless;
 * this flag only decides whether the receiver is told. */
int unix_set_passcred(int u, int on);
int unix_get_passcred(int u);

/* sendmsg/recvmsg with SCM_RIGHTS; `fds` are vfs handles.  `cred` is filled
 * on recvmsg when the socket has SO_PASSCRED set. */
int unix_sendmsg(int u, const void *buf, uint32_t len, const int *fds, int nfds);
int unix_recvmsg(int u, void *buf, uint32_t len, int *fds, int *nfds, int flags,
                 unix_cred_t *cred);

int unix_readable(int u);
int unix_writable(int u);
int unix_peer_gone(int u); /* peer end gone: poll() reports POLLHUP */
int unix_set_nonblock(int u, int on);
int unix_is_nonblock(int u);
int unix_shutdown(int u, int how);

/* getname(sockaddr_un path out); `len` is in/out. */
int unix_getname(int u, char *path, uint32_t *len, int peer);

/* SO_PEERCRED: the remote end's credentials as of connect time. */
void unix_peer_creds(int u, int32_t *pid, uint32_t *uid, uint32_t *gid);

/* /proc/net/unix support: iterate the used socket slots.  `*iter` starts at
 * 0 and advances past each slot; returns 0 with the fields filled, or -1
 * when there are no more.  `state` uses Linux's St codes (01 unconnected,
 * 02 listening, 04 connected); `inode` is a stable per-socket value.
 * `type` is the SOCK_* value.  Note: DGRAM/SEQPACKET share the byte-ring
 * transport (no enforced record boundaries); fixed-size records such as
 * eudev's control messages work correctly. */
int unix_info_next(int *iter, char *path, uint32_t path_cap, int *state, uint64_t *inode, int *type);

#endif
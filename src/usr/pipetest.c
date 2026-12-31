/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pipetest.c — pipe(2) semantics self-test. (GPLv2, musl)
 *
 * The kernel's pipe hooks were rewritten for two reasons that broke every
 * GLib synchronous GDBus call in the tree (and with them xfce4-session):
 *
 *   - a read had no way to see the descriptor's O_NONBLOCK, so an empty
 *     non-blocking pipe parked instead of answering EAGAIN, and GLib's
 *
 *         do res = read (wakeup->fds[0], &b, sizeof b);
 *         while (res == -1 && errno == EINTR);
 *
 *     could not terminate; reporting EINTR instead is no cure, because that
 *     same loop treats EINTR as "retry" and spins;
 *
 *   - the test-and-sleep used cli, which masks interrupts on one core only,
 *     so a writer on another core could store its byte and call
 *     sched_wake_reason(WAIT_PIPE) before the reader had published
 *     PROC_BLOCKED -- the wakeup landed on a running task and was dropped,
 *     and the reader then slept forever.
 *
 * This program is the boot-time proof of the properties that rewrite is for,
 * in the order they broke the wakeup:
 *
 *   1. empty pipe + O_NONBLOCK        => -1 / EAGAIN, not a park
 *   2. parked reader + another process writes 1 byte => it is woken with it
 *   3. parked reader + write end closed              => EOF (0), not a hang
 *   4. full pipe + O_NONBLOCK                        => -1 / EAGAIN
 *   5. 4 writers x 250 bytes, one byte at a time, through a reader that parks
 *      between every byte and never calls poll(): no lost wakeup, and all
 *      1000 bytes arrive.  This is the cross-core window a bare cli left
 *      open, run often enough to catch it.
 *
 * Every check prints PIPETEST: PASS n / FAIL n and the exit status is the
 * number of failures.  /etc/rc asserts on it, like the rest of the boot-time
 * tests.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>

static int g_fail;

static void verdict(const char *name, int ok, const char *detail)
{
    printf("PIPETEST: %s %s%s%s\n", ok ? "PASS" : "FAIL", name,
           (detail && *detail) ? " " : "", detail ? detail : "");
    fflush(stdout);
    if (!ok)
        g_fail++;
}

static void nap_ms(long ms)
{
    struct timespec ts;

    ts.tv_sec  = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* 1. An empty non-blocking pipe must answer EAGAIN; the byte written after
 * that must then be readable through the same non-blocking descriptor. */
static void t_nonblock_empty(void)
{
    int   p[2];
    char  c = 0;
    int   e;
    ssize_t n;

    if (pipe(p) != 0) {
        verdict("1/nonblock-empty", 0, "pipe() failed");
        return;
    }
    if (fcntl(p[0], F_SETFL, O_NONBLOCK) != 0) {
        verdict("1/nonblock-empty", 0, "fcntl(O_NONBLOCK) failed");
        close(p[0]);
        close(p[1]);
        return;
    }

    n = read(p[0], &c, 1);
    e = errno;
    verdict("1/nonblock-empty-eagain", n == -1 && e == EAGAIN,
            n == -1 ? strerror(e) : "read returned instead of EAGAIN");

    if (write(p[1], "x", 1) == 1) {
        n = read(p[0], &c, 1);
        verdict("1/nonblock-data-read", n == 1 && c == 'x', NULL);
    } else {
        verdict("1/nonblock-data-read", 0, "write() failed");
    }

    close(p[0]);
    close(p[1]);
}

/* 2. A blocking read on an empty pipe parks; a byte from another process
 * wakes it and comes back intact. */
static void t_blocked_wake(void)
{
    int     p[2];
    char    c = 0;
    pid_t   pid;
    ssize_t n;

    if (pipe(p) != 0) {
        verdict("2/blocked-wake", 0, "pipe() failed");
        return;
    }

    pid = fork();
    if (pid == 0) {
        close(p[0]);
        nap_ms(50); /* let the parent park first */
        _exit(write(p[1], "Z", 1) == 1 ? 0 : 1);
    }
    if (pid < 0) {
        verdict("2/blocked-wake", 0, "fork() failed");
        close(p[0]);
        close(p[1]);
        return;
    }

    close(p[1]);
    n = read(p[0], &c, 1);
    verdict("2/blocked-read-woken", n == 1 && c == 'Z',
            n == 1 ? NULL : (n == 0 ? "EOF" : "read() error"));

    close(p[0]);
    waitpid(pid, NULL, 0);
}

/* 3. Closing the write end must wake a parked reader with EOF -- this is the
 * close-on-exec error pipe g_spawn() and GDBus wait on. */
static void t_eof_wake(void)
{
    int     p[2];
    char    c;
    pid_t   pid;
    ssize_t n;

    if (pipe(p) != 0) {
        verdict("3/eof-wake", 0, "pipe() failed");
        return;
    }

    pid = fork();
    if (pid == 0) {
        close(p[0]);
        nap_ms(50); /* park the reader, then drop the only remaining writer */
        close(p[1]);
        _exit(0);
    }
    if (pid < 0) {
        verdict("3/eof-wake", 0, "fork() failed");
        close(p[0]);
        close(p[1]);
        return;
    }

    close(p[1]);
    n = read(p[0], &c, 1);
    verdict("3/blocked-read-eof", n == 0,
            n == 0 ? NULL : (n > 0 ? "read returned data" : "read() error"));

    close(p[0]);
    waitpid(pid, NULL, 0);
}

/* 4. A full pipe with O_NONBLOCK must answer EAGAIN once it is full, not
 * park: this is the write half of the same contract GLib relies on. */
static void t_nonblock_full(void)
{
    int     p[2];
    char    buf[4096];
    long    total = 0;
    int     saw_eagain = 0;
    ssize_t n;

    if (pipe(p) != 0) {
        verdict("4/nonblock-full", 0, "pipe() failed");
        return;
    }
    memset(buf, 'a', sizeof buf);

    if (fcntl(p[1], F_SETFL, O_NONBLOCK) != 0) {
        verdict("4/nonblock-full", 0, "fcntl(O_NONBLOCK) failed");
        close(p[0]);
        close(p[1]);
        return;
    }

    for (;;) {
        n = write(p[1], buf, sizeof buf);
        if (n > 0) {
            total += n;
            continue;
        }
        if (n == -1 && errno == EAGAIN) {
            saw_eagain = 1;
            break;
        }
        break; /* EINTR / EPIPE / anything else: fall through to the verdict */
    }

    verdict("4/nonblock-full-eagain", saw_eagain && total > 0,
            saw_eagain ? NULL : "write() on a full pipe did not return EAGAIN");

    /* And a reader drains it again so the buffer is not left full. */
    char drain[512];
    while (read(p[0], drain, sizeof drain) > 0)
        ;

    close(p[0]);
    close(p[1]);
}

/* 5. The lost-wakeup race itself: four writers trickle bytes into one pipe
 * while the reader parks between every single byte.  No poll() anywhere, so
 * only the kernel wakeup can make progress; a dropped wakeup hangs the read
 * loop instead of returning. */
static void t_lost_wakeup(void)
{
    enum { WRITERS = 4, BYTES = 250 };
    int   p[2];
    long  got = 0;
    int   failed_children = 0;

    if (pipe(p) != 0) {
        verdict("5/lost-wakeup", 0, "pipe() failed");
        return;
    }

    for (int i = 0; i < WRITERS; i++) {
        pid_t pid = fork();

        if (pid == 0) {
            int left = BYTES;

            close(p[0]);
            while (left > 0) {
                char c = 'w';

                if (write(p[1], &c, 1) != 1)
                    _exit(1);
                left--;
                if ((left % 50) == 0)
                    nap_ms(1); /* give the reader time to park each time */
            }
            close(p[1]);
            _exit(0);
        }
        if (pid < 0) {
            verdict("5/lost-wakeup", 0, "fork() failed");
            close(p[0]);
            close(p[1]);
            return;
        }
    }

    close(p[1]);

    for (;;) {
        char    buf[64];
        ssize_t n = read(p[0], buf, sizeof buf);

        if (n > 0) {
            got += n;
            continue;
        }
        if (n == 0)
            break; /* every write end is closed */
        if (n == -1 && errno == EINTR)
            continue;
        break;
    }

    for (int i = 0; i < WRITERS; i++) {
        int st = 0;

        if (waitpid(-1, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
            failed_children++;
    }

    verdict("5/lost-wakeup-bytes", got == (long)WRITERS * BYTES,
            got == (long)WRITERS * BYTES ? NULL : "byte count mismatch");
    verdict("5/lost-wakeup-writers", failed_children == 0,
            failed_children == 0 ? NULL : "a writer failed");

    close(p[0]);
}

/* 6. poll(2) on a pipe with no deadline must be woken by the write, not by a
 * timer.  do_ppoll used to cap every infinite wait at 1 s and re-scan, which
 * is why this asserts the return happens well under that.  Repeated, because
 * the bug this guards against is a race: the wakeup used to be able to fire
 * between the readiness scan and the park, and with the 1 s ceiling gone that
 * turned into a wait that never returns.  One round would pass by luck. */
static void t_poll_wake_once(void)
{
    struct pollfd   fd;
    struct timespec a, b;
    int             p[2];
    int             n;
    long            ms;
    pid_t           pid;
    char            detail[64];

    if (pipe(p) != 0) {
        verdict("6/poll-wake", 0, "pipe() failed");
        return;
    }

    pid = fork();
    if (pid == 0) {
        close(p[0]);
        nap_ms(50); /* let the parent reach poll() first */
        _exit(write(p[1], "p", 1) == 1 ? 0 : 1);
    }
    if (pid < 0) {
        verdict("6/poll-wake", 0, "fork() failed");
        close(p[0]);
        close(p[1]);
        return;
    }

    close(p[1]);

    fd.fd      = p[0];
    fd.events  = POLLIN;
    fd.revents = 0;

    clock_gettime(CLOCK_MONOTONIC, &a);
    n = poll(&fd, 1, -1); /* no deadline at all */
    clock_gettime(CLOCK_MONOTONIC, &b);

    ms = (long)(b.tv_sec - a.tv_sec) * 1000 + (long)(b.tv_nsec - a.tv_nsec) / 1000000L;

    snprintf(detail, sizeof detail, "poll returned in %ld ms with revents 0x%x", ms,
             (unsigned)(unsigned short)fd.revents);
    verdict("6/poll-pipe-woken", n == 1 && (fd.revents & POLLIN) && ms < 500, detail);

    close(p[0]);
    waitpid(pid, NULL, 0);
}

static void t_poll_wake(void)
{
    for (int round = 0; round < 20; round++)
        t_poll_wake_once();
}

int main(void)
{
    printf("PIPETEST: start\n");
    fflush(stdout);

    t_nonblock_empty();
    t_blocked_wake();
    t_eof_wake();
    t_nonblock_full();
    t_lost_wakeup();
    t_poll_wake();

    printf("PIPETEST: done, %d failure(s)\n", g_fail);
    fflush(stdout);
    return g_fail;
}

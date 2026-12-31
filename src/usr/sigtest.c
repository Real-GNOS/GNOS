/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sigtest.c — signal frame delivery self-test. (GPLv2, musl)
 *
 * exec slides the user stack top down by up to 8 MiB (proc.c
 * STACK_ASLR_SPAN).  signal_deliver() used to validate the frame against the
 * constant window [USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP), which
 * after the slide is not where the process's stack is: every caught signal
 * then failed with "PROC: pid N has no stack for a signal frame" and the
 * process was killed with SIGSEGV -- openrc died on its first SIGCHLD while
 * "Caching service dependencies", and the boot stopped there.  The checks
 * below are the properties the fix (signal_frame_ok() asks the page tables
 * via user_buf_ok() instead of the constant window) has to keep:
 *
 *   1. a raised caught signal reaches its handler and returns: the frame was
 *      carved below the slid RSP and rt_sigreturn read it back -- 100 times,
 *      since a slide is drawn per exec and only 1 in 2048 lands on the old
 *      window's upper edge
 *   2. the handler runs on the alternate stack when SA_ONSTACK is set
 *   3. a signal that arrives while the process is parked in poll(-1) both
 *      interrupts the call (EINTR) and runs the handler
 *   4. the same holds for a process that recursed 1.5 MiB down:
 *      past the 256 KiB committed up front, so the kernel had to grow the
 *      slid stack (vmm_grow_stack anchored at as->stack_top) for the frame
 *      to fit
 *
 * Every check prints SIGTEST: PASS/FAIL and the exit status is the number of
 * failures, like pipetest; /etc/rc asserts on it.
 */
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static int g_fail;

static void verdict(const char *name, int ok, const char *detail)
{
    printf("SIGTEST: %s %s%s%s\n", ok ? "PASS" : "FAIL", name,
           (detail && *detail) ? " " : "", detail ? detail : "");
    fflush(stdout);
    if (!ok)
        g_fail++;
}

static volatile sig_atomic_t g_hits;
static volatile sig_atomic_t g_on_alt;

static void on_sig(int sig)
{
    (void)sig;
    g_hits++;
}

static void on_sig_alt(int sig)
{
    (void)sig;
    stack_t cur;

    g_hits++;
    if (sigaltstack(NULL, &cur) == 0 && (cur.ss_flags & SS_ONSTACK))
        g_on_alt = 1;
}

static int arm(int sig, void (*fn)(int), int flags)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fn;
    sa.sa_flags   = flags;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL);
}

/*
 * Burn a megabyte of stack, one 1 KiB array per frame, touching the array so
 * the compiler cannot fold the chain away, then let the caller raise.  The
 * touched pages sit below the 256 KiB committed at exec, so the kernel has to
 * grow the stack on its way down.
 */
static int deep_raise(int n)
{
    volatile char pad[1024];

    pad[0]    = (char)n;
    pad[1023] = (char)(n ^ 0x5a);
    if (n <= 0) {
        raise(SIGUSR1);
        return 0;
    }
    int r = deep_raise(n - 1);

    return r + pad[0] + pad[1023];
}

int main(void)
{
    /* 1. raise -> handler -> rt_sigreturn, 100 rounds on the exec's slid
     *    stack. */
    g_hits = 0;
    if (arm(SIGUSR1, on_sig, SA_RESTART) != 0) {
        verdict("raise", 0, "sigaction failed");
    } else {
        for (int i = 0; i < 100; i++)
            raise(SIGUSR1);
        char d[64];
        snprintf(d, sizeof d, "hits=%d", (int)g_hits);
        verdict("raise", g_hits == 100, d);
    }

    /* 2. SA_ONSTACK: the handler must run on the alternate stack. */
    static char altstack[64 * 1024];
    stack_t     ss;
    memset(&ss, 0, sizeof ss);
    ss.ss_sp    = altstack;
    ss.ss_size  = sizeof altstack;
    ss.ss_flags = 0;
    g_hits      = 0;
    g_on_alt    = 0;
    if (sigaltstack(&ss, NULL) != 0 || arm(SIGUSR1, on_sig_alt, SA_ONSTACK) != 0) {
        verdict("altstack", 0, "sigaltstack/sigaction failed");
    } else {
        raise(SIGUSR1);
        verdict("altstack", g_hits == 1 && g_on_alt, g_on_alt ? "" : "handler not on alt stack");
    }
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);

    /* 3. SIGUSR1 lands while the process is parked in poll(-1). */
    g_hits = 0;
    if (arm(SIGUSR1, on_sig, 0) != 0) {
        verdict("poll-eintr", 0, "sigaction failed");
    } else {
        pid_t child = fork();
        if (child == 0) {
            usleep(50 * 1000);
            kill(getppid(), SIGUSR1);
            _exit(0);
        }
        int     rc  = poll(NULL, 0, -1);
        int     e   = errno;
        int     got = 0;
        waitpid(child, &got, 0);
        char d[96];
        snprintf(d, sizeof d, "rc=%d errno=%d hits=%d", rc, e, (int)g_hits);
        verdict("poll-eintr", rc == -1 && e == EINTR && g_hits == 1, d);
    }

    /* 4. the same signal taken with 1.5 MiB of stack in use. */
    g_hits = 0;
    if (arm(SIGUSR1, on_sig, SA_RESTART) != 0) {
        verdict("deep-stack", 0, "sigaction failed");
    } else {
        deep_raise(1500);
        char d[64];
        snprintf(d, sizeof d, "hits=%d", (int)g_hits);
        verdict("deep-stack", g_hits == 1, d);
    }

    printf("SIGTEST: %d failure(s)\n", g_fail);
    fflush(stdout);
    return g_fail;
}

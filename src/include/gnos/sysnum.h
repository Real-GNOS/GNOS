/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sysnum.h — the kernel/user contract: syscall numbers, signals, flags.
 * (GPLv2)
 *
 * Included by both sides so the two can never drift apart.  The numbers and
 * the register convention follow Linux/x86-64 (nr in RAX, args in RDI, RSI,
 * RDX, R10, R8, R9; result in RAX; errors as negative errno) wherever a
 * Linux call means the same thing, so user code written against the familiar
 * interface behaves the way you would expect.  The two calls Linux does not
 * have are pushed up out of the way at 400.
 */
#ifndef GNUCOS_SYSNUM_H
#define GNUCOS_SYSNUM_H

#include <stdint.h>

/* Maximum length of a path the kernel will store or resolve.  Matches
 * Linux's PATH_MAX so the ABI stops truncating real-world paths; kernel
 * stack buffers sized by this must stay within KSTACK_SIZE (see the
 * -Wframe-larger-than audit in the Makefile check target). */
#define GNUOS_PATH_MAX 4096

#define SYS_read            0
#define SYS_write           1
#define SYS_open            2
#define SYS_close           3
#define SYS_stat            4
#define SYS_fstat           5
#define SYS_lstat           6
#define SYS_lseek           8
#define SYS_ioctl           16
#define SYS_readv           19
#define SYS_writev          20
#define SYS_pipe            22
#define SYS_sched_yield     24
#define SYS_dup             32
#define SYS_dup2            33
#define SYS_getpid          39
#define SYS_sendfile        40
#define SYS_fork            57
#define SYS_vfork           58
#define SYS_execve          59
#define SYS_exit            60
#define SYS_wait4           61
#define SYS_kill            62
#define SYS_ptrace          101
#define SYS_poll            7
#define SYS_ppoll           271
#define SYS_getcwd          79
#define SYS_chdir           80
#define SYS_fchdir          81
#define SYS_rename          82
#define SYS_mkdir           83
#define SYS_unlink          87
#define SYS_setpgid         109
#define SYS_getppid         110
#define SYS_getpgid         121
#define SYS_mprotect        10
#define SYS_mmap            9
#define SYS_munmap          11
#define SYS_mremap          25
#define SYS_brk             12
#define SYS_rt_sigaction    13
#define SYS_rt_sigprocmask  14
#define SYS_rt_sigreturn    15
#define SYS_rt_sigpending   127
#define SYS_tkill           200
#define SYS_tgkill          234
#define SYS_gettimeofday    96
#define SYS_getuid          102
#define SYS_getgid          104
#define SYS_geteuid         107
#define SYS_getegid         108
#define SYS_arch_prctl      158
#define SYS_prctl           157
#define SYS_seccomp         317
#define SYS_gettid          186
#define SYS_futex           202
#define SYS_set_tid_address 218
#define SYS_clock_gettime   228
#define SYS_exit_group      231
#define SYS_madvise         28
#define SYS_getdents64      217
#define SYS_newfstatat      262
#define SYS_fcntl           72
#define SYS_openat          257
#define SYS_uname           63
#define SYS_umask           95
/*
 * System V IPC (sem/msg/shm).  x86-64 numbers, matching musl's
 * arch/x86_64/bits/syscall.h.in: semget/semop/semctl live at 64-66,
 * shmget/shmat/shmctl at 29-31, shmdt at 67, msgget/msgsnd/msgrcv/msgctl
 * at 68-71 and semtimedop at 220.  ftok needs no syscall: musl builds the
 * key from stat(2) itself.  The sem_* and shm_* syscalls are also what
 * musl's POSIX adaptors ultimately rest on where they use the kernel
 * objects rather than /dev/shm files.
 */
#define SYS_shmget     29
#define SYS_shmat      30
#define SYS_shmctl     31
#define SYS_semget     64
#define SYS_semop      65
#define SYS_semctl     66
#define SYS_shmdt      67
#define SYS_msgget     68
#define SYS_msgsnd     69
#define SYS_msgrcv     70
#define SYS_msgctl     71
#define SYS_semtimedop 220
/*
 * gethostname is NOT a Linux system call -- glibc and musl both synthesise it
 * from uname(2).  It used to sit at 100, which on Linux/x86-64 is times(2):
 * bash's `time` builtin and every libc clock() call issue 100 and hand the
 * kernel a `struct tms` to fill, so the old number meant a hostname string
 * got memcpy'd over the caller's timing buffer.  Moved into the private 400
 * block where nothing from Linux can ever collide with it again.
 */
#define SYS_gethostname 401
#define SYS_sethostname 170
#define SYS_times       100
/* Interval timers.  musl has no alarm(2) of its own on x86-64: alarm() is
 * written in terms of setitimer(ITIMER_REAL), so a program as ordinary as
 * `ping` fails on a kernel that only implements 37. */
#define SYS_getitimer 36
#define SYS_alarm     37
#define SYS_setitimer 38
#define SYS_chmod     90
#define SYS_readlink  89
#define SYS_utimensat 280
#define SYS_access    21
#define SYS_faccessat 269
#define SYS_chown     92
#define SYS_fchown    93
#define SYS_lchown    94
#define SYS_fchmod    91

/* ---- what bash needs on top of the above -------------------------------
 * Every one of these was reached by an interactive bash at some point during
 * bring-up and answered with ENOSYS.  nanosleep and times are the two that
 * cannot be faked: `sleep` is a bash builtin loop around the former and the
 * `time` keyword reports the latter.
 */
#define SYS_nanosleep   35
#define SYS_pread64     17
#define SYS_pwrite64    18
#define SYS_getrusage   98
#define SYS_sysinfo     99
#define SYS_getrlimit   97
#define SYS_setrlimit   160
#define SYS_prlimit64   302
#define SYS_getgroups   115
#define SYS_setgroups   116
#define SYS_getresuid   118
#define SYS_getresgid   120
#define SYS_setresuid   117
#define SYS_setresgid   119
#define SYS_sigaltstack 131
#define SYS_sigsuspend  130
#define SYS_mknod       133
#define SYS_statfs      137
#define SYS_fstatfs     138
#define SYS_fadvise64   221
#define SYS_flock       73
#define SYS_fsync       74
#define SYS_fdatasync   75
#define SYS_ftruncate   77
#define SYS_truncate    76
#define SYS_time        201
#define SYS_getrandom   318
#define SYS_setuid      105
#define SYS_setgid      106
#define SYS_setreuid    113
#define SYS_setregid    114
#define SYS_setsid      112
#define SYS_getsid      124
#define SYS_capget      125
#define SYS_capset      126
#define SYS_getpgrp     111
#define SYS_pipe2       293
#define SYS_dup3        292
#define SYS_rmdir       84
#define SYS_symlink     88
#define SYS_symlinkat   266
#define SYS_link        86
#define SYS_linkat      265
#define SYS_readlinkat  267
#define SYS_unlinkat    263
#define SYS_mkdirat     258
#define SYS_renameat    264
#define SYS_renameat2   316
#define SYS_statx       332
#define SYS_fchmodat    268
#define SYS_fchownat    260
#define SYS_clone       56
#define SYS_mount       165
#define SYS_umount2     166
#define SYS_chroot      161
#define SYS_reboot      169
#define SYS_personality 135

/* Kernel module syscalls, same numbers as Linux x86-64.  init_module
 * loads an image from memory, finit_module from an fd, delete_module
 * unloads by name. */
#define SYS_init_module       175
#define SYS_delete_module     176
#define SYS_finit_module      313
#define SYS_sched_setaffinity 203
#define SYS_sched_getaffinity 204

/* Anonymous-fd syscalls for the Wayland plumbing (wl_shm pools, the
 * compositor's event loop), same numbers as Linux x86-64: memfd_create
 * backs wl_shm, eventfd/eventfd2 carry wakeups, epoll drives the loop. */
#define SYS_epoll_create      213
#define SYS_epoll_wait        232
#define SYS_epoll_ctl         233
#define SYS_epoll_pwait       281
#define SYS_mq_open           240
#define SYS_mq_unlink         241
#define SYS_mq_timedsend      242
#define SYS_mq_timedreceive   243
#define SYS_mq_notify         244
#define SYS_mq_getsetattr     245
#define SYS_eventfd           284
#define SYS_eventfd2          290
#define SYS_epoll_create1     291
#define SYS_inotify_init      253
#define SYS_inotify_add_watch 254
#define SYS_inotify_rm_watch  255
#define SYS_inotify_init1     294
#define SYS_timerfd_create    283
#define SYS_timerfd_settime   286
#define SYS_timerfd_gettime   287
#define SYS_signalfd4         289
#define SYS_memfd_create      319
#define SYS_clock_getres      229
#define SYS_clock_nanosleep   230

#define SYS_signal 400 /* signal(sig, SIG_DFL|SIG_IGN) */
#define SYS_gstat  403 /* private: the old 24-byte gstat_t */
/*
 * ttyinject(404) is a debugging back door, not POSIX.  It pushes bytes
 * straight into the line discipline as though the keyboard IRQ had produced
 * them, which is the only way to exercise readline's raw-mode cursor
 * handling on a headless `make test` run -- see src/user/readlinetest.c.
 */
#define SYS_ttyinject 404

/*
 * inputinject(405) is the input twin of ttyinject(404): it pushes one
 * synthetic evdev event (type/code/value triple) into the /dev/input/event0
 * queue as though the PS/2 keyboard IRQ had produced it.  Headless tests
 * use it to drive read/poll/ioctl on the evdev node -- see src/user/evtest.c.
 */
#define SYS_inputinject 405

/* ---- sockets -----------------------------------------------------------
 * x86-64 has no socketcall(2) multiplexer -- that is a 32-bit i386 thing --
 * so musl issues every one of these as its own syscall number.  They all
 * have to be dispatched individually; a missing one surfaces in user space
 * as a bare ENOSYS with nothing to say which call went unanswered.
 */
#define SYS_socket      41
#define SYS_connect     42
#define SYS_accept      43
#define SYS_sendto      44
#define SYS_recvfrom    45
#define SYS_sendmsg     46
#define SYS_recvmsg     47
#define SYS_shutdown    48
#define SYS_bind        49
#define SYS_listen      50
#define SYS_getsockname 51
#define SYS_getpeername 52
#define SYS_socketpair  53
#define SYS_setsockopt  54
#define SYS_getsockopt  55
#define SYS_accept4     288

/* select(2) comes along with them: BusyBox's nc and wget multiplex with
 * select, not poll, and musl's select() is this call verbatim (pselect6 is
 * a separate number and is *not* what select() compiles to on x86-64). */
#define SYS_select   23
#define SYS_pselect6 270
/* faccessat2(439) is what musl's faccessat() actually issues on a kernel that
 * advertises it (it is the modern, flags-carrying replacement for faccessat).
 * bash's trap handling reaches it during startup; it is just access() with an
 * explicit dirfd and flags, both of which this single-root kernel can ignore. */
#define SYS_faccessat2 439

/* Report how many cores came online (BSP + any APs Limine started).  Lets a
 * boot assertion program confirm SMP bring-up without parsing the boot log. */
/* ---- GNOS-private syscalls --------------------------------------------
 * These have no Linux equivalent and must not squat on Linux numbers:
 * 440..450 are process_madvise / epoll_pwait2 / mount_setattr /
 * quotactl_fd / landlock_* / memfd_secret / futex_waitv on x86-64, and a
 * Linux binary that asks for one of those would get GNOS's instead.  The
 * house numbers live at SYS_GNOS_BASE and above, which the Linux ABI
 * leaves empty. */
#define SYS_GNOS_BASE 1000
#define SYS_smp_count (SYS_GNOS_BASE + 0)

/*
 * dbgputs(441) -- copy a NUL-terminated user string to the debug console
 * (isa-debugcon), the mirror image of ttyinject(404).  Headless tests write
 * their verdicts through this so `make test` can grep build/dbg.log.  A
 * GNOS extension, not a Linux syscall.
 */
#define SYS_dbgputs (SYS_GNOS_BASE + 1)
#define SYS_klog    (SYS_GNOS_BASE + 2)

/*
 * struct sockaddr_in as it crosses the syscall boundary: 16 bytes, and the
 * only place in this kernel where network byte order appears in a
 * user-visible structure.  sin_port and sin_addr are big-endian; everything
 * inside the kernel past the syscall layer is host order, so the conversion
 * happens exactly once, here at the edge.
 */
typedef struct {
    uint16_t sin_family; /* AF_INET */
    uint16_t sin_port;   /* network order */
    uint32_t sin_addr;   /* network order */
    uint8_t  sin_zero[8];
} sockaddr_in_t;

/* arch_prctl() codes (x86-64). */
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003

/* mmap() flags and prot bits (subsets Linux uses). */
#define PROT_READ     0x1
#define PROT_WRITE    0x2
#define PROT_EXEC     0x4
#define MAP_PRIVATE   0x02
#define MAP_SHARED    0x01
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20

/* futex() operations we recognise. */
#define FUTEX_WAIT      0
#define FUTEX_WAKE      1
#define FUTEX_LOCK_PI   6
#define FUTEX_UNLOCK_PI 7
/* Bitset variants.  This kernel wakes every waiter on a word unconditionally,
 * so both reduce safely to their plain counterparts (an over-wake is a legal
 * spurious wakeup); refusing them with ENOSYS instead leaves callers such as
 * xfdesktop spinning in a retry loop on the error. */
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET  10
/* Remaining Linux futex ops.  GNOS serves them with safe approximations
 * (cooperative kernel => an over-wake is a legal spurious wakeup); see
 * sys_futex for how each reduces. */
#define FUTEX_CMP_REQUEUE     4
#define FUTEX_WAKE_OP         5
#define FUTEX_TRYLOCK_PI     8
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI  12
#define FUTEX_LOCK_PI2        13
/* PI futex value conventions (uapi/futex.h). */
#define FUTEX_TID_MASK    0x3FFFFFFFu
#define FUTEX_WAITERS_BIT 0x40000000u

/* signal() dispositions.  Anything else is the address of a handler. */
#define SIG_DFL 0
#define SIG_IGN 1

/*
 * sigaction() flags, Linux values.
 *
 * SA_RESTORER is the interesting one: on x86-64 the kernel does not own a
 * return trampoline, so the *caller* has to supply the few instructions that
 * turn "the handler returned" into rt_sigreturn().  musl always sets the flag
 * and points sa_restorer at its own __restore_rt, and we require the same --
 * the alternative is mapping a kernel-owned page into every address space for
 * the sake of nine bytes.
 */
#define SA_NOCLDSTOP 0x00000001
#define SA_NOCLDWAIT 0x00000002
#define SA_SIGINFO   0x00000004
#define SA_ONSTACK   0x08000000
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000
#define SA_RESTORER  0x04000000

/* sigprocmask() operations. */
#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

/* siginfo si_code: sent by kill() rather than by the kernel itself. */
#define SI_USER 0

/* Signals (Linux numbering). */
#define SIGHUP  1
#define SIGINT  2
#define SIGQUIT 3
#define SIGILL  4
/* SIGTRAP is only produced by ptrace: the tracer's wait status after a
 * PTRACE_SYSCALL/PTRACE_CONT stop. */
#define SIGTRAP 5
#define SIGABRT 6
#define SIGFPE  8
#define SIGKILL 9
#define SIGUSR1 10 /* VT_PROCESS release signal used by Xorg */
#define SIGSEGV 11
#define SIGUSR2 12 /* VT_PROCESS acquire signal used by Xorg */
#define SIGPIPE 13
#define SIGALRM 14
#define SIGTERM 15
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGTSTP 20
#define SIGTTIN 21
#define SIGTTOU 22

/* waitpid() options and status decoding. */
#define WNOHANG    1
#define WUNTRACED  2
#define WCONTINUED 8

#define WIFSTOPPED(s)  (((s) & 0xFF) == 0x7F)
#define WIFSIGNALED(s) (((s) & 0x7F) != 0 && ((s) & 0xFF) != 0x7F)
#define WIFEXITED(s)   (((s) & 0x7F) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xFF)
#define WTERMSIG(s)    ((s) & 0x7F)
#define WSTOPSIG(s)    (((s) >> 8) & 0xFF)

/* open() flags.  The access mode is the low two bits, the rest are flags,
 * with the same values Linux uses so the numbers look familiar. */
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#ifndef O_ACCMODE
#define O_ACCMODE 3
#endif
#define O_CREAT     0100
#define O_EXCL      0200
#define O_NOCTTY    0400
#define O_TRUNC     01000
#define O_APPEND    02000
#define O_NONBLOCK  04000
#define O_DIRECTORY 0200000
#define O_NOFOLLOW  0400000
/*
 * O_CLOEXEC is 02000000 on Linux -- deliberately far above the flags the VFS
 * itself understands, because it is a *descriptor* property rather than an
 * open-file one.  open() strips it before the VFS sees it and records the bit
 * in files_struct_t.fd_cloexec instead.
 */
#define O_CLOEXEC 02000000

/* fcntl() commands musl actually issues for stdio/opendir. */
#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_DUPFD_CLOEXEC 1030
#define FD_CLOEXEC      1

/* ---- terminal control (ioctl(16)) --------------------------------------
 * Everything a terminal needs -- line discipline settings, window size, the
 * foreground process group -- goes through ioctl() with the same request
 * numbers Linux uses, because that is what musl's <termios.h> wrappers issue:
 * tcgetattr() is ioctl(fd, TCGETS, tio), tcsetattr(fd, act, tio) is
 * ioctl(fd, TCSETS + act, tio), and isatty() is a TIOCGWINSZ that succeeds.
 */
#define TCGETS    0x5401
#define TCSETS    0x5402
#define TCSETSW   0x5403 /* == TCSETS + TCSADRAIN */
#define TCSETSF   0x5404 /* == TCSETS + TCSAFLUSH */
#define TIOCSCTTY 0x540E
/* UNIX98 pty cloning (ptmx). */
#define TIOCGPTN   0x80045430
#define TIOCSPTLCK 0x40045431
#define FIONREAD   0x541B
#define SIGWINCH   28
#define TIOCPKT    0x5420
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCEXCL   0x540C
#define TIOCNXCL   0x540D
#define TCFLSH     0x540B
#define TCXONC     0x540A
#define TIOCOUTQ   0x5411
#define TIOCSTI    0x5412
#define TIOCSIG    0x40045436
/* TCFLSH / TCXONC arguments. */
#define TCIFLUSH  0
#define TCOFLUSH  1
#define TCIOFLUSH 2
#define TCOOFF    0
#define TCOON     1
#define TCIOFF    2
#define TCION     3
/* TIOCPKT flags. */
#define TIOCPKT_DATA       0x00
#define TIOCPKT_FLUSHREAD  0x01
#define TIOCPKT_FLUSHWRITE 0x02
#define TIOCPKT_STOP       0x04
#define TIOCPKT_START      0x08
#define TIOCPKT_NOSTOP     0x10
#define TIOCPKT_DOSTOP     0x20
#define TIOCSPGRP          0x5410
#define TIOCGWINSZ         0x5413
#define TIOCSWINSZ         0x5414
#define TIOCNOTTY          0x5422

/* ---- virtual terminals (ioctl on any /dev/tty*) -------------------------
 * The console is not one terminal but several, only one of which is on
 * screen; Ctrl-Alt-F<n> puts a different one there.  These are the same
 * request numbers Linux uses, so chvt/openvt-style programs work unchanged,
 * and -- more usefully here -- a headless test can drive a console switch
 * without a keyboard.
 *
 * VT_ACTIVATE and VT_WAITACTIVE take the terminal number *by value* in the
 * argument, numbered from 1 like the /dev/ttyN names.  VT_OPENQRY and
 * VT_GETSTATE take pointers.
 */
#define VT_OPENQRY     0x5600 /* int *: lowest terminal with no session   */
#define VT_GETMODE     0x5601 /* struct vt_mode *                         */
#define VT_SETMODE     0x5602 /* struct vt_mode *                         */
#define VT_GETSTATE    0x5603 /* struct vt_stat *                         */
#define VT_RELDISP     0x5605 /* int: VT_PROCESS release/acquire ack      */
#define VT_ACTIVATE    0x5606 /* int: switch to this terminal             */
#define VT_WAITACTIVE  0x5607 /* int: block until it is the one on screen */
#define VT_DISALLOCATE 0x5608 /* int: release a terminal                  */

/* Console display/keyboard modes (Linux <linux/kd.h>).  Xorg uses
 * KDSETMODE(KD_GRAPHICS) to own the framebuffer and KDSKBMODE(K_RAW) to get
 * raw scancodes from the keyboard instead of translated text. */
#define KDGETMODE   0x4B3B
#define KDSETMODE   0x4B3A
#define KD_TEXT     0x00
#define KD_GRAPHICS 0x01

#define KDGKBMODE 0x4B44
#define KDSKBMODE 0x4B45
#define KDGKBTYPE 0x4B33
#define KDGETLED  0x4B31
#define KDSETLED  0x4B32
#define KDENABIO  0x4B36
#define KDDISABIO 0x4B37

#define K_RAW         0x00 /* raw scancodes                  */
#define K_XLATE       0x01 /* translated text (default)      */
#define K_MEDIUMRAW   0x02 /* raw keycodes with E0/E1 flags  */
#define K_UNICODE     0x03 /* UTF-8 translated text          */
#define K_OFF         0x04 /* no input at all                */
#define KB_84         0x01
#define KB_101        0x02
#define KB_OTHER      0x03
#define KB_LED_SCROLL 0x01
#define KB_LED_NUM    0x02
#define KB_LED_CAPS   0x04

/* VT_GETSTATE payload.  v_state is a bitmap of terminals in use, bit N for
 * terminal N, with bit 0 set for historical reasons. */
typedef struct {
    uint16_t v_active; /* the terminal currently on screen */
    uint16_t v_signal; /* unused, reported as 0 */
    uint16_t v_state;  /* bitmap of allocated terminals */
} vt_stat_t;

/* VT_GETMODE/VT_SETMODE payload.  VT_AUTO lets the kernel switch on its own
 * authority; VT_PROCESS hands control to the process that set the mode: a
 * switch away sends relsig and waits for VT_RELDISP(1), a switch back sends
 * acqsig.  This is the handshake Xorg needs. */
#define VT_AUTO    0x00
#define VT_PROCESS 0x01

typedef struct {
    uint8_t mode;
    uint8_t waitv;
    int16_t relsig;
    int16_t acqsig;
    int16_t frsig;
} vt_mode_t;

/*
 * struct termios, in the *kernel's* x86-64 layout: 36 bytes, c_cc[19].
 *
 * This is deliberately not musl's user-space struct, which is 60 bytes
 * (c_cc[32] plus __c_ispeed/__c_ospeed).  The kernel layout is a strict
 * prefix of musl's, and musl never reads past it: cfget/cfsetospeed only
 * touch c_cflag & CBAUD, cfmakeraw() writes at most c_cc[VEOL2] (index 16),
 * and the two speed fields have no reader anywhere in musl's C code.  So
 * copying 36 bytes in either direction is safe, and it keeps us honest with
 * anything (BusyBox, strace output) that assumes the Linux ABI.
 */
#define GNUOS_NCCS 19

typedef struct {
    uint32_t c_iflag;          /* input modes    */
    uint32_t c_oflag;          /* output modes   */
    uint32_t c_cflag;          /* control modes  */
    uint32_t c_lflag;          /* local modes    */
    uint8_t  c_line;           /* line discipline (always 0 here) */
    uint8_t  c_cc[GNUOS_NCCS]; /* control characters */
} termios_t;

/* TIOCGWINSZ/TIOCSWINSZ payload.  Pixel dimensions are reported as 0. */
typedef struct {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
} winsize_t;

/* c_cc[] indices. */
#define VINTR    0
#define VQUIT    1
#define VERASE   2
#define VKILL    3
#define VEOF     4
#define VTIME    5
#define VMIN     6
#define VSWTC    7
#define VSTART   8
#define VSTOP    9
#define VSUSP    10
#define VEOL     11
#define VREPRINT 12
#define VDISCARD 13
#define VWERASE  14
#define VLNEXT   15
#define VEOL2    16

/* c_iflag bits. */
#define IGNBRK  0000001
#define BRKINT  0000002
#define IGNPAR  0000004
#define PARMRK  0000010
#define INPCK   0000020
#define ISTRIP  0000040
#define INLCR   0000100
#define IGNCR   0000200
#define ICRNL   0000400
#define IXON    0002000
#define IXANY   0004000
#define IXOFF   0010000
#define IMAXBEL 0020000
#define IUTF8   0040000

/* c_oflag bits. */
#define OPOST  0000001
#define ONLCR  0000004
#define OCRNL  0000010
#define ONOCR  0000020
#define ONLRET 0000040

/* c_cflag bits.  Only the baud field and CS8 mean anything to a frame
 * buffer, but programs read them back and expect what they set. */
#define CSIZE  0000060
#define CS8    0000060
#define CSTOPB 0000100
#define CREAD  0000200
#define PARENB 0000400
#define PARODD 0001000
#define HUPCL  0002000
#define CLOCAL 0004000
#define CBAUD  0010017
#define B0     0000000
#define B9600  0000015
#define B38400 0000017

/* c_lflag bits. */
#define ISIG    0000001
#define ICANON  0000002
#define ECHO    0000010
#define ECHOE   0000020
#define ECHOK   0000040
#define ECHONL  0000100
#define NOFLSH  0000200
#define TOSTOP  0000400
#define ECHOCTL 0001000
#define ECHOKE  0004000
#define IEXTEN  0100000

/* tcsetattr() actions, as the low bits of TCSETS/TCSETSW/TCSETSF. */
#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

/* pollfd event bits (Linux values), shared by poll(7)/ppoll(271). */
#define POLLIN   0x001
#define POLLPRI  0x002
#define POLLOUT  0x004
#define POLLERR  0x008
#define POLLHUP  0x010
#define POLLNVAL 0x020

/* errno values, as returned negated in RAX. */
#define EPERM  1
#define ENOENT 2
#define ESRCH  3
#define EINTR  4
#define EIO    5
#define E2BIG  7
/* ENOEXEC matters more than it looks: bash only retries a failed execve as a
 * shell script when it sees this, so returning EINVAL for "not an ELF" makes
 * `./script-without-shebang` fail outright instead of being run by sh. */
#define ENOEXEC      8
#define EBADF        9
#define ECHILD       10
#define EAGAIN       11
#define ENOMEM       12
#define EACCES       13
#define EFAULT       14
#define EBUSY        16
#define EEXIST       17
#define EXDEV        18
#define ENODEV       19
#define EISDIR       21
#define ENOTDIR      20
#define EINVAL       22
#define ENFILE       23
#define EMFILE       24
#define ENOTTY       25
#define ENOSPC       28
#define EROFS        30
#define EPIPE        32
#define ERANGE       34
#define ENAMETOOLONG 36
#define ENOSYS       38
#define ENOTEMPTY    39
#define ELOOP        40
#define EOVERFLOW    75

/*
 * What a name refers to.  The numbers match the VFS's internal node kinds so
 * the kernel can hand its own value straight back.
 */
#define GK_FILE    1
#define GK_DIR     2
#define GK_CHARDEV 3
#define GK_PIPE    4
#define GK_SYMLINK 6

/* stat(): just enough to answer "does this exist, and what is it?" */
typedef struct {
    uint64_t size;
    uint32_t kind; /* GK_* */
    uint32_t attr; /* raw FAT attribute byte, 0 for devices */
} gstat_t;

/*
 * The Linux x86-64 struct stat musl and BusyBox decode.  The layout is copied
 * from musl's arch/x86_64/bits/stat.h: __pad0 is a 4-byte hole between st_gid
 * and st_rdev, and each timestamp is a {sec, nsec} pair.  It MUST stay 144
 * bytes -- the whole contract with user-space libc depends on it.
 */
typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    uint64_t st_size;
    uint64_t st_blksize;
    uint64_t st_blocks;
    uint64_t st_atim_sec;
    uint64_t st_atim_nsec;
    uint64_t st_mtim_sec;
    uint64_t st_mtim_nsec;
    uint64_t st_ctim_sec;
    uint64_t st_ctim_nsec;
    uint64_t __unused[3];
} lstat_t;

/*
 * Linux x86-64 struct statx musl decodes.  Layout copied from musl's
 * sys/stat.h; each statx_timestamp is {int64_t tv_sec; uint32_t tv_nsec,__pad}
 * (16 bytes).  MUST stay 256 bytes to match the user-space contract.
 */
typedef struct {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __pad0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    int64_t  stx_atime_sec;
    uint32_t stx_atime_nsec;
    uint32_t stx_atime_pad;
    int64_t  stx_btime_sec;
    uint32_t stx_btime_nsec;
    uint32_t stx_btime_pad;
    int64_t  stx_ctime_sec;
    uint32_t stx_ctime_nsec;
    uint32_t stx_ctime_pad;
    int64_t  stx_mtime_sec;
    uint32_t stx_mtime_nsec;
    uint32_t stx_mtime_pad;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t __pad1[11];
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align;
    uint32_t stx_dio_offset_align;
    uint64_t stx_subvol;
} kstatx_t;

#define STATX_TYPE        0x0001
#define STATX_MODE        0x0002
#define STATX_NLINK       0x0004
#define STATX_UID         0x0008
#define STATX_GID         0x0010
#define STATX_ATIME       0x0020
#define STATX_MTIME       0x0040
#define STATX_CTIME       0x0080
#define STATX_INO         0x0100
#define STATX_SIZE        0x0200
#define STATX_BLOCKS      0x0400
#define STATX_BASIC_STATS 0x07ff
#define STATX_MNT_ID      0x1000
#define STATX_DIOALIGN    0x2000
#define STATX_BTIME       0x0800
#define STATX_ATTR_MOUNT_ROOT 0x00002000 /* stx_attributes bit */

/*
 * Reading a directory descriptor yields a whole number of these records
 * instead of raw bytes.  Fixed-size records mean no getdents-style parsing
 * and no allocator in user space: read() into an array and you are done.
 */
#define GDIRENT_NAME 16

typedef struct {
    char     name[GDIRENT_NAME];
    uint32_t size;
    uint32_t kind; /* GK_FILE or GK_DIR */
} gdirent_t;

/*
 * getdents64(217) record, in the layout musl's struct dirent expects.  The
 * kernel writes the fields with memcpy so alignment and strict-aliasing are
 * never an issue; d_reclen is rounded up to a multiple of 8 like Linux.
 */
typedef struct {
    uint64_t d_ino;
    uint64_t d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[256];
} ldirent64_t;

/* d_type values for getdents64 records (match <dirent.h>). */
#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8
#define DT_LNK     10
#define DT_SOCK    12

/* newfstatat(262) flag bits. */
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EMPTY_PATH       0x1000
#define AT_FDCWD            (-100)

/* mount(2) MS_* flag bits (Linux UAPI). */
#define MS_RDONLY     0x1
#define MS_NOSUID     0x2
#define MS_NODEV      0x4
#define MS_NOEXEC     0x8
#define MS_SYNCHRONOUS 0x10
#define MS_REMOUNT    0x20
#define MS_MANDLOCK   0x40
#define MS_DIRSYNC    0x80
#define MS_NOATIME    0x400
#define MS_NODIRATIME 0x800
#define MS_BIND       0x1000
#define MS_REC        0x4000
#define MS_SILENT     0x8000

/* Mount-propagation and atime flags (Linux asm/mount.h values).  systemd marks
 * "/" shared at boot with mount(NULL, "/", NULL, MS_REC|MS_SHARED, NULL); without
 * these the call falls through to a no-fstype mount and answers ENODEV.  The
 * propagation modes are mutually exclusive (UNBINDABLE|PRIVATE|SHARED|SLAVE). */
#define MS_UNBINDABLE 0x20000
#define MS_PRIVATE    0x40000
#define MS_SHARED     0x100000
#define MS_SLAVE      0x80000
#define MS_RELATIME    0x200000
#define MS_STRICTATIME 0x1000000
#define MS_MOVE       0x4000

/* open_tree(2) flags. */
#define OPEN_TREE_CLONE    0x1
#define OPEN_TREE_CLOEXEC  O_CLOEXEC

/* move_mount(2) flags (Linux UAPI).  GNOS honours F_EMPTY_PATH/T_EMPTY_PATH
 * (the descriptor/path source forms); the symlink/automount bits are accepted
 * but meaningless on this kernel and are ignored. */
#define MOVE_MOUNT_F_SYMLINKS   0x00000001
#define MOVE_MOUNT_F_AUTOMOUNT  0x00000002
#define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#define MOVE_MOUNT_T_SYMLINKS   0x00000008
#define MOVE_MOUNT_T_AUTOMOUNT  0x00000010
#define MOVE_MOUNT_T_EMPTY_PATH 0x00000020

/* renameat2(316) flags.  Only NOREPLACE is implemented -- see the syscall. */
#define RENAME_NOREPLACE (1u << 0)
#define RENAME_EXCHANGE  (1u << 1)
#define RENAME_WHITEOUT  (1u << 2)

/*
 * uname(63).  Linux's new_utsname: six fixed 65-byte fields, no padding.
 * musl's struct utsname always reserves the sixth (as `domainname` under
 * _GNU_SOURCE and `__domainname` otherwise), so writing all 390 bytes is safe
 * whichever way the program was compiled.
 */
#define UTS_LEN 65
typedef struct {
    char sysname[UTS_LEN];
    char nodename[UTS_LEN];
    char release[UTS_LEN];
    char version[UTS_LEN];
    char machine[UTS_LEN];
    char domainname[UTS_LEN];
} utsname_t;

/*
 * times(100).  clock_t is a signed 64-bit count of clock ticks on x86-64, and
 * the tick rate libc reports through sysconf(_SC_CLK_TCK) is 100 -- which is
 * also SCHED_HZ, so the kernel's own tick counter can be handed over as-is
 * with no scaling.  bash's `time` keyword and the `times` builtin both read
 * this; so does every libc clock().
 */
typedef struct {
    int64_t tms_utime;
    int64_t tms_stime;
    int64_t tms_cutime;
    int64_t tms_cstime;
} tms_t;

/* getrlimit(97)/prlimit64(302).  RLIM_INFINITY is ~0 rather than -1 because
 * the field is unsigned; bash's ulimit builtin prints "unlimited" for it. */
#define RLIMIT_CPU     0
#define RLIMIT_FSIZE   1
#define RLIMIT_DATA    2
#define RLIMIT_STACK   3
#define RLIMIT_CORE    4
#define RLIMIT_NOFILE  7
#define RLIMIT_AS      9
#define RLIMIT_NPROC   6
#define RLIMIT_NLIMITS 16
#define RLIM_INFINITY  (~0ULL)

typedef struct {
    uint64_t rlim_cur;
    uint64_t rlim_max;
} rlimit_t;

/* getrusage(98).  Only the two time fields are ever non-zero here. */
typedef struct {
    int64_t tv_sec;
    int64_t tv_usec;
} ktimeval_t;
typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} ktimespec_t;

typedef struct {
    ktimeval_t ru_utime;
    ktimeval_t ru_stime;
    int64_t    ru_maxrss, ru_ixrss, ru_idrss, ru_isrss;
    int64_t    ru_minflt, ru_majflt, ru_nswap;
    int64_t    ru_inblock, ru_oublock;
    int64_t    ru_msgsnd, ru_msgrcv;
    int64_t    ru_nsignals, ru_nvcsw, ru_nivcsw;
} rusage_t;

#define RUSAGE_SELF     0
#define RUSAGE_CHILDREN (-1)

/* clock_gettime(228) ids.  The kernel keeps one monotonic tick counter and
 * offsets it by the boot wall-clock epoch for the REALTIME family. */
#define CLOCK_REALTIME           0
#define CLOCK_MONOTONIC          1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID  3
#define CLOCK_MONOTONIC_RAW      4
#define CLOCK_REALTIME_COARSE    5
#define CLOCK_MONOTONIC_COARSE   6
#define CLOCK_BOOTTIME           7
#define CLOCK_REALTIME_ALARM     8
#define CLOCK_BOOTTIME_ALARM     9

/*
 * statfs(137)/fstatfs(138).  Linux's x86-64 struct statfs, byte for byte as
 * musl declares it: 120 bytes with f_fsid as two ints.  df(1) reads f_blocks,
 * f_bfree and f_bavail; `stat -f` prints the rest.
 */
typedef struct {
    uint64_t f_type;
    uint64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t  f_fsid[2];
    uint64_t f_namelen;
    uint64_t f_frsize;
    uint64_t f_flags;
    uint64_t f_spare[4];
} kstatfs_t;

/* f_type magics, from Linux's magic.h -- coreutils recognises these by name. */
#define EXT2_SUPER_MAGIC 0xEF53
#define TMPFS_MAGIC      0x01021994
#define PROC_SUPER_MAGIC 0x9FA0
#define SYSFS_MAGIC       0x62656572
#define CGROUP2_SUPER_MAGIC 0x63677270
#define DEBUGFS_MAGIC     0x64626720
#define SECURITYFS_MAGIC  0x73636673
#define SMACKFS_MAGIC     0x43415d53
#define PSTORE_MAGIC      0x6165676c
#define BPF_FS_MAGIC      0xcafe4a11
#define DEVPTS_SUPER_MAGIC 0x1cd1

/*
 * sysinfo(99).  Linux's struct sysinfo on 64-bit: no padding needed because
 * every field is already 8 bytes except the trailing pair, and `_f` pads the
 * whole thing out to 112 bytes.
 */
typedef struct {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
    char     _f[8];
} ksysinfo_t;

/* ---- auxv (AT_*) -------------------------------------------------------
 * Types passed to a new process on its initial stack, right after envp and
 * before AT_NULL.  libc's _start walks this list, so the values must match
 * what a Linux x86-64 loader would supply.
 */
#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_BASE   7
#define AT_ENTRY  9
#define AT_UID    11
#define AT_EUID   12
#define AT_GID    13
#define AT_EGID   14
#define AT_CLKTCK 17
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_EXECFN 31

/* ---- prctl() option numbers ------------------------------------------- */
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39
#define PR_SET_SECCOMP      22
#define PR_GET_SECCOMP      21

/* ---- seccomp modes ---------------------------------------------------- */
#define SECCOMP_MODE_DISABLED 0
#define SECCOMP_MODE_STRICT   1
#define SECCOMP_MODE_FILTER   2

/* ---- seccomp(2) operations -------------------------------------------- */
#define SECCOMP_SET_MODE_FILTER  1
#define SECCOMP_GET_ACTION_AVAIL 2

/* seccomp filter return values (action | data). */
#define SECCOMP_RET_KILL_PROCESS 0x00000000 /* kill the process */
#define SECCOMP_RET_KILL_THREAD  0x00010000 /* kill the thread */
#define SECCOMP_RET_TRAP         0x00020000 /* send SIGSYS */
#define SECCOMP_RET_ERRNO        0x00050000 /* return -errno (data = errno) */
#define SECCOMP_RET_USER_NOTIF   0x7fc00000 /* notif to userspace (stub) */
#define SECCOMP_RET_TRACE        0x7ff00000 /* ptrace event */
#define SECCOMP_RET_LOG          0x7ffc0000 /* allow + log */
#define SECCOMP_RET_ALLOW        0x7fff0000 /* allow */
#define SECCOMP_RET_ACTION       0xffff0000 /* mask for action bits */

/* ---- classic BPF constants for seccomp -------------------------------- */
#define SECCOMP_BPF_MAXINSNS 256
struct sock_fprog {
    unsigned short      len; /* number of BPF instructions */
    struct sock_filter *filter;
};
struct sock_filter {
    unsigned short code;
    unsigned char  jt;
    unsigned char  jf;
    unsigned int   k;
};

/* BPF opcodes (subset used by seccomp). */
#define BPF_LD   0x00
#define BPF_LDX  0x01
#define BPF_ST   0x02
#define BPF_STX  0x03
#define BPF_ALU  0x04
#define BPF_JMP  0x05
#define BPF_RET  0x06
#define BPF_MISC 0x07

/* BPF size bits (in code, upper 3 bits of load/store size). */
#define BPF_W 0x00
#define BPF_H 0x08
#define BPF_B 0x10

/* BPF source bits (in code). */
#define BPF_K 0x00
#define BPF_X 0x08

/* BPF modifier for LD/LDX. */
#define BPF_ABS 0x20
#define BPF_IND 0x40
#define BPF_MEM 0x60

/* BPF ALU operations. */
#define BPF_ADD 0x00
#define BPF_SUB 0x10
#define BPF_MUL 0x20
#define BPF_DIV 0x30
#define BPF_AND 0x50
#define BPF_OR  0x40
#define BPF_LSH 0x60
#define BPF_RSH 0x70

/* BPF jump operations. */
#define BPF_JA   0x00
#define BPF_JEQ  0x10
#define BPF_JGT  0x20
#define BPF_JGE  0x30
#define BPF_JSET 0x40

/* BPF misc operations. */
#define BPF_TAX 0x00
#define BPF_TXA 0x80
#define BPF_A   0x10

/* Special BPF return values for seccomp. */
#define SECCOMP_RET_ACTION_MASK 0xffff0000

#endif

#define SYS_process_vm_readv 310

#define SYS_process_vm_writev 311

#define SYS_membarrier 324

#define SYS_copy_file_range 326

#define SYS_pidfd_send_signal 424

#define SYS_pidfd_open 434

#define SYS_close_range 436

/* open_tree(428)/move_mount(429): mount API (Linux 5.2+). */
#define SYS_open_tree  428
#define SYS_move_mount 429

#define SYS_openat2 437

#define SYS_pidfd_getfd 438

#define SYS_syslog 103

#define SYS_fallocate 285

/* 334, not 386: 386 belongs to no x86-64 syscall, so the entry pointed at a
 * hole in sys_call_table and every rseq() landed in the ENOSYS logger.  glibc
 * registers rseq during startup and treats ENOSYS as "fall back to atomics",
 * which is why nothing noticed. */
#define SYS_rseq 334

#define SYS_epoll_pwait2 441

#define SYS_preadv2 327

#define SYS_pwritev2 328

#define SYS_mount_setattr 442

#define SYS_process_madvise 440

#define SYS_quotactl_fd 443

#define SYS_memfd_secret 447

#define SYS_futex_waitv 449

#define SYS_landlock_create_ruleset 444

#define SYS_landlock_add_rule 445

#define SYS_landlock_restrict_self 446

#define SYS_process_mrelease 448

#define SYS_sync 162

/* Namespace isolation (Linux numbers, wired to namespace.h). */
#define SYS_unshare 272
#define SYS_setns   308

/* ---- VibeOS merge batch 1: process/scheduling identity ----------------- */
#define SYS_pause                  34
#define SYS_getpgrp                111
#define SYS_setfsuid               122
#define SYS_setfsgid               123
#define SYS_getpriority            140
#define SYS_setpriority            141
#define SYS_sched_setparam         142
#define SYS_sched_getparam         143
#define SYS_sched_setscheduler     144
#define SYS_sched_getscheduler     145
#define SYS_sched_get_priority_max 146
#define SYS_sched_get_priority_min 147
#define SYS_sched_rr_get_interval  148
#define SYS_restart_syscall        219
#define SYS_ioprio_set             251
#define SYS_ioprio_get             252
#define SYS_getcpu                 309
#define SYS_sched_setattr          314
#define SYS_sched_getattr          315

/* ---- VibeOS merge batch 2: signals / waiting --------------------------- */
#define SYS_rt_sigtimedwait   128
#define SYS_rt_sigqueueinfo   129
#define SYS_waitid            247
#define SYS_set_robust_list   273
#define SYS_get_robust_list   274
#define SYS_rt_tgsigqueueinfo 297

/* ---- VibeOS merge batch 3: clock / POSIX timers ------------------------ */
#define SYS_adjtimex         159
#define SYS_settimeofday     164
#define SYS_timer_create     222
#define SYS_timer_settime    223
#define SYS_timer_gettime    224
#define SYS_timer_getoverrun 225
#define SYS_timer_delete     226
#define SYS_clock_adjtime    305

/* ---- systemd ABI gap batch (A/B level) -------------------------------- */
/* A level: systemd calls these with no fallback. */
#define SYS_setxattr          188
#define SYS_lsetxattr         189
#define SYS_fsetxattr         190
#define SYS_getxattr          191
#define SYS_lgetxattr         192
#define SYS_fgetxattr         193
#define SYS_listxattr         194
#define SYS_llistxattr        195
#define SYS_flistxattr        196
#define SYS_removexattr       197
#define SYS_lremovexattr      198
#define SYS_fremovexattr      199
#define SYS_mlockall          151
#define SYS_munlockall        152
#define SYS_pivot_root        155
#define SYS_swapoff           168
#define SYS_quotactl          179
#define SYS_preadv            295
#define SYS_pwritev           296
#define SYS_fanotify_init     300
#define SYS_fanotify_mark     301
#define SYS_name_to_handle_at 303
#define SYS_open_by_handle_at 304
#define SYS_clock_settime     227
#define SYS_set_mempolicy     238
#define SYS_get_mempolicy     239
#define SYS_add_key           248
#define SYS_request_key       249
#define SYS_keyctl            250
#define SYS_mknodat           259
#define SYS_kcmp              312
#define SYS_bpf               321
#define SYS_execveat          322
#define SYS_splice            275
#define SYS_io_uring_setup    425
#define SYS_io_uring_enter    426
#define SYS_io_uring_register 427
#define SYS_fsopen            430
#define SYS_fsconfig          431
#define SYS_fsmount           432
#define SYS_fspick            433
#define SYS_syncfs            306
#define SYS_clone3            435

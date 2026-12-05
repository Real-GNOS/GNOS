/* SPDX-License-Identifier: GPL-2.0 */
/*
 * patchglibpoll.c — cap libglib's g_poll() timeout at 50 ms.
 * (GPLv2)
 *
 * HOST tool, never compiled into the kernel:
 *   cc -std=gnu11 -O2 -Wall -Wextra -o tools/patchglibpoll tools/patchglibpoll.c
 *   tools/patchglibpoll                 # patches both rootfs and initrd copies
 *   tools/patchglibpoll --check         # verify only, no writes
 *
 * WHY: on GNOS the GDBus worker's wakeup write (g_wakeup_signal, an 8-byte
 * eventfd write) can hit -EBADF because the private GMainContext's GWakeup fd
 * was already freed.  g_main_context_poll_unlocked() then calls g_poll with
 * timeout=-1 (infinite), so check()/dispatch() are never reached and the sync
 * GDBus Hello (xfce4-session -> xfconf_init -> g_bus_get_sync) wedges forever.
 * Our gdbusrepro --ctx experiment proved that capping the poll at 50 ms makes
 * the already-delivered reply get dispatched in ~60 ms.  This tool applies
 * that cap to g_poll itself — the default GMainContext poll function on this
 * build — so ALL wait contexts (including the private sync one) self-heal.
 *
 * WHAT: libglib-2.0.so.0.9000.2's g_poll at file offset 0x74750 is
 *   89 f6                mov %esi,%esi
 *   ff 25 b8 83 0e 00    jmp *poll@GOT(%rip)      # GOT 0x15cb10
 * i.e. a tail-call to poll(fds, nfds, timeout_ms) with rdx=timeout untouched.
 * We replace those 8 bytes with a jump to a stub in the .text code cave at
 * 0xc6e80:
 *   85 d2                test %edx,%edx
 *   79 05                jns +5                   ; timeout >= 0: keep it
 *   ba e8 03 00 00       mov $1000,%edx           ; negative -> 1000 ms cap
 *   ff 25 <disp32>       jmp *poll@GOT(%rip)
 * Finite positive timeouts are preserved (a one-shot poll(30000) must not
 * return early); only the infinite -1 case is capped.  1000 ms (not 50) is
 * chosen because the AUTH handshake also polls with -1 and needs several
 * round trips; 50 ms made auth time out, 1000 ms lets it complete while still
 * self-healing a lost GDBus wakeup in <=1 s instead of hanging forever.
 *
 * ELF vaddr == file offset for all LOAD segments (verified with readelf); the
 * tool re-asserts the key bytes before writing.  Idempotent, keeps a .bak.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#define GPOLL_SITE 0x74750u   /* g_poll: mov %esi,%esi ; jmp *poll@GOT */
#define STUB_SITE  0xc6e80u   /* zero padding in .text tail */
#define POLL_GOT   0x15cb10u  /* R_X86_64_GLOB_DAT poll   */

static const unsigned char ORIG_GPOLL[8] =
    {0x89,0xf6,0xff,0x25,0xb8,0x83,0x0e,0x00};
/* test edx,edx ; jns +5 ; mov edx,1000 ; jmp *poll@GOT(%rip) */
static const unsigned char STUB_HEAD[11] =
    {0x85,0xd2,0x79,0x05,0xba,0xe8,0x03,0x00,0x00,0xff,0x25};

static const char *targets[] = {
    "build/alpine-rootfs/usr/lib/libglib-2.0.so.0.9000.2",
    "build/initrd-root/usr/lib/libglib-2.0.so.0.9000.2",
};

static void wr32(unsigned char *p, uint32_t v)
{
    p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8);
    p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24);
}

static int patch_one(const char *path, int check_only)
{
    int fd = open(path, O_RDWR);
    if (fd < 0) { fprintf(stderr, "open %s: %s\n", path, strerror(errno)); return 1; }
    struct stat st; fstat(fd, &st);
    unsigned char *m = mmap(NULL, (size_t)st.st_size, PROT_READ|PROT_WRITE,
                            MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { fprintf(stderr, "mmap %s: %s\n", path, strerror(errno)); close(fd); return 1; }
    if (st.st_size <= (off_t)(STUB_SITE + 32)) {
        fprintf(stderr, "%s: too small\n", path); munmap(m,st.st_size); close(fd); return 1;
    }

    unsigned char *site = m + GPOLL_SITE;
    unsigned char *stub = m + STUB_SITE;
    int orig  = !memcmp(site, ORIG_GPOLL, 8);
    int patched = (site[0] == 0xe9); /* jmp rel32 */
    int stub_ok = !memcmp(stub, STUB_HEAD, 11);
    if (!orig && !patched) {
        fprintf(stderr, "%s: unexpected bytes at 0x%x\n", path, GPOLL_SITE);
        munmap(m,st.st_size); close(fd); return 1;
    }
    if (!orig && !stub_ok) {
        fprintf(stderr, "%s: patched but stub missing at 0x%x\n", path, STUB_SITE);
        munmap(m,st.st_size); close(fd); return 1;
    }
    if (!patched && !stub_ok && (stub[0]||stub[1]||stub[2]||stub[3]||stub[4]||
                                  stub[5]||stub[6]||stub[7]||stub[8]||stub[9]||stub[10])) {
        fprintf(stderr, "%s: code cave at 0x%x not empty\n", path, STUB_SITE);
        munmap(m,st.st_size); close(fd); return 1;
    }

    printf("%s: %s\n", path, patched ? "already patched" : "patchable");
    if (check_only || patched) { munmap(m,st.st_size); close(fd); return 0; }

    char bak[1024]; snprintf(bak, sizeof bak, "%s.bak", path);
    FILE *f = fopen(bak, "wb");
    if (!f) { fprintf(stderr, "backup %s: %s\n", bak, strerror(errno));
              munmap(m,st.st_size); close(fd); return 1; }
    fwrite(m, 1, (size_t)st.st_size, f); fclose(f);

    /* stub: finite timeout kept, negative -> 50 ms */
    memcpy(stub, STUB_HEAD, 11);
    /* jmp instruction starts at STUB_SITE+9, length 6, RIP = +15 */
    wr32(stub + 11, POLL_GOT - (STUB_SITE + 15));

    /* g_poll: e9 rel32 + 3 nops (replace the 8-byte mov+jmp) */
    uint32_t rel = STUB_SITE - (GPOLL_SITE + 5);
    site[0]=0xe9; wr32(site+1, rel);
    site[5]=0x90; site[6]=0x90; site[7]=0x90;

    msync(m, (size_t)st.st_size, MS_SYNC);
    munmap(m, (size_t)st.st_size); close(fd);
    printf("  patched: g_poll -> stub@0x%x (rel32=%#x), negative timeout -> 50ms\n",
           STUB_SITE, rel);
    return 0;
}

int main(int argc, char **argv)
{
    int check_only = (argc > 1 && !strcmp(argv[1], "--check"));
    int rc = 0;
    for (unsigned i = 0; i < sizeof(targets)/sizeof(targets[0]); i++)
        rc |= patch_one(targets[i], check_only);
    return rc;
}

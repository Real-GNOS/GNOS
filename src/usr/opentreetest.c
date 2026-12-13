/* opentreetest.c — verify open_tree(428): mount subtree fd via syscall. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <errno.h>

#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#ifndef OPEN_TREE_CLONE
#define OPEN_TREE_CLONE 1
#endif
#ifndef AT_FDCWD
#define AT_FDCWD (-100)
#endif

int main(void)
{
    if (mount("tmpfs", "/mnt", "tmpfs", 0, NULL) < 0) {
        printf("OPENTREE FAIL: mount: %s\n", strerror(errno)); return 1;
    }

    long fd = syscall(SYS_open_tree, (long)AT_FDCWD, "/mnt", 0UL);
    if (fd < 0) {
        printf("OPENTREE FAIL: open_tree: %s\n", strerror(errno)); return 1;
    }
    printf("OPENTREE OK: open_tree returned fd=%ld\n", fd);

    struct stat st;
    if (fstat((int)fd, &st) < 0) {
        printf("OPENTREE FAIL: fstat: %s\n", strerror(errno)); return 1;
    }
    if (!S_ISDIR(st.st_mode)) {
        printf("OPENTREE FAIL: fd is not a dir (mode=%o)\n", (unsigned)st.st_mode);
        return 1;
    }
    printf("OPENTREE OK: fstat reports directory\n");
    close((int)fd);

    long fd2 = syscall(SYS_open_tree, (long)AT_FDCWD, "/mnt", (unsigned long)OPEN_TREE_CLONE);
    if (fd2 < 0) {
        printf("OPENTREE FAIL: open_tree CLONE: %s\n", strerror(errno)); return 1;
    }
    printf("OPENTREE OK: open_tree CLONE returned fd=%ld\n", fd2);
    close((int)fd2);

    printf("OPENTREE ALL OK\n");
    return 0;
}

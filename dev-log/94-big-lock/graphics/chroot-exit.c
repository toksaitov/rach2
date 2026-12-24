/* chroot-exit.c: children of a chrooted process that end, 400 at a time and
 * four times, beside new names in a tmpfs that use the same heap; as process 1. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
    int main(void)
{
    int i, k, s, bad = 0;
    char n[40], t[40], b[64];
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (mount("t", "/mnt", "tmpfs", 0, 0) || chroot("/mnt") || chdir("/"))
        printf("chr: no root\n");
    for (k = 0; k < 4; k++) {
        for (i = 0; i < 400; i++) {
            if (fork() == 0) {
                snprintf(n, sizeof n, "/l%d-%d", k, i);
                snprintf(t, sizeof t, "to %d", i * 7);
                symlink(t, n);
                _exit(0);
            }
            if (i % 40 == 39)
                while (wait(&s) > 0)
                    if (s)
                        bad++;
        }
        while (wait(&s) > 0)
            if (s)
                bad++;
        for (i = 0; i < 400; i++) {
            snprintf(n, sizeof n, "/l%d-%d", k, i);
            snprintf(t, sizeof t, "to %d", i * 7);
            s = readlink(n, b, sizeof b - 1);
            b[s > 0 ? s : 0] = 0;
            if (__builtin_strcmp(b, t))
                bad++;
        }
    }
    printf("chr: 1600 children, %d wrong: %s\n", bad, bad ? "WRONG" : "OK");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}

/* Two faults of the end and the rename of an overlay's node. First, 3,000 times:
 * the last hold of a file's node goes on processor 3, and the overlay itself ends
 * on processor 0 right after, so that the callbacks that free the two wait in the
 * lists of two processors. Then: does getcwd in a directory of an overlay ever
 * answer ENOENT while the directory is renamed? Process 1 of a guest with 4
 * processors; the console's log shows a fault of the kernel. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
static volatile int go, done, fd3 = -1;
static void pin(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof s, &s); }
static void *closer(void *a)
{
    pin(3);
    for (;;) {
        while (!go) { }
        go = 0;
        if (fd3 == -2) return 0;
        close(fd3);
        done = 1;
    }
}
static volatile int stop; static unsigned long asked, lost;
static void *asker(void *a)
{
    char b[256];
    pin(2);
    while (!stop) { asked++; if (!getcwd(b, sizeof b)) lost++; }
    return 0;
}
static int put(const char *p) { int f = open(p, O_CREAT | O_WRONLY, 0644); if (f < 0) return -1; write(f, "x", 1); return close(f); }
int main(void)
{
    pthread_t t; int i, bad = 0, n = 0, moved = 0;
    mkdir("/mnt/t", 0755);
    if (mount("t", "/mnt", "tmpfs", 0, 0)) { printf("tmpfs: %s\n", strerror(errno)); goto out; }
    mkdir("/mnt/l", 0755); mkdir("/mnt/u", 0755); mkdir("/mnt/w", 0755); mkdir("/mnt/o", 0755);
    put("/mnt/l/low");
    pin(0);
    pthread_create(&t, 0, closer, 0);
    for (i = 0; i < 3000; i++) {
        char a[64], b[64]; int keep, f;
        if (mount("o", "/mnt/o", "overlay", 0, "lowerdir=/mnt/l,upperdir=/mnt/u,workdir=/mnt/w")) { bad++; if (bad == 1) printf("mount: %s\n", strerror(errno)); continue; }
        sprintf(a, "/mnt/o/a"); sprintf(b, "/mnt/o/a-longer-name-of-the-file-%d", i);
        put(a);
        if (i & 1) { if (rename(a, b) == 0) moved++; else bad++; }
        f = open(i & 1 ? b : a, O_RDONLY);
        keep = open("/mnt/o/low", O_RDONLY);
        if (f < 0 || keep < 0) { bad++; }
        unlink(i & 1 ? b : a);
        if (umount2("/mnt/o", MNT_DETACH)) bad++;
        fd3 = f; done = 0; go = 1;
        while (!done) { }
        close(keep);
        n++;
    }
    fd3 = -2; go = 1; pthread_join(t, 0);
    printf("OVEND %d overlays, %d moved, %d bad\n", n, moved, bad);
    if (mount("o", "/mnt/o", "overlay", 0, "lowerdir=/mnt/l,upperdir=/mnt/u,workdir=/mnt/w")) bad++;
    mkdir("/mnt/o/d0", 0755);
    if (chdir("/mnt/o/d0")) printf("chdir: %s\n", strerror(errno));
    pthread_create(&t, 0, asker, 0);
    for (i = 0; i < 200000; i++) { if (rename(i & 1 ? "/mnt/o/d1" : "/mnt/o/d0", i & 1 ? "/mnt/o/d0" : "/mnt/o/d1")) bad++; }
    stop = 1; pthread_join(t, 0);
    printf("CWD %d renames, %lu getcwd, %lu answered ENOENT, %d bad\n", i, asked, lost, bad);
    { int f = open("/mnt/after", O_CREAT | O_RDWR, 0600); printf("after: %s\n", f < 0 ? strerror(errno) : "ok"); }
out:
    fflush(stdout); sleep(1); sync(); reboot(RB_POWER_OFF); return 0;
}

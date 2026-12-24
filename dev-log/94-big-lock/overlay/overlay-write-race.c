/* A write of an overlay's upper file that began before the file was mapped,
 * beside a fault of the mapping that reads the page before the write's bytes are
 * in the file: does the mapping, and then the file, keep the old bytes? Process 1
 * of a guest whose kernel holds the write of page 7 for 10 ms before its bytes
 * go to the layer and the fault of page 7 for 20 ms between its read and the
 * page's joining the file's pages. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
#define AT (7 * 4096)
static int fd, want;
static volatile int go;
static void *writer(void *a)
{
    char b[4];
    (void)a;
    while (!go)
        ;
    memset(b, want, 4);
    if (pwrite(fd, b, 4, AT) != 4)
        perror("pwrite");
    return NULL;
}
static void must(int ok, const char *w)
{
    if (!ok) {
        printf("orace: stop: %s %s\n", w, strerror(errno));
        reboot(RB_POWER_OFF);
    }
}
int main(void)
{
    static char page[16 * 4096];
    int i, stale = 0, lost = 0, rounds = 20;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/tmp/back", 0755);
    mkdir("/tmp/merged", 0755);
    must(mount("/dev/disk0", "/tmp/back", "ext2", 0, NULL) == 0, "disk");
    mkdir("/tmp/back/low", 0755);
    mkdir("/tmp/back/up", 0755);
    mkdir("/tmp/back/work", 0755);
    must(mount("overlay", "/tmp/merged", "overlay", 0,
               "lowerdir=/tmp/back/low,upperdir=/tmp/back/up,workdir=/tmp/back/work") == 0, "overlay");
    for (i = 0; i < rounds; i++) {
        pthread_t t;
        char name[64], b[4];
        volatile char *p;
        snprintf(name, sizeof(name), "/tmp/merged/f%d", i);
        fd = open(name, O_CREAT | O_RDWR, 0644);
        memset(page, 'o', sizeof(page));
        must(fd >= 0 && write(fd, page, sizeof(page)) == sizeof(page), "write");
        want = 'A' + i;
        go = 0;
        pthread_create(&t, NULL, writer, NULL);
        usleep(2000);
        go = 1;
        usleep(3000);
        p = mmap(NULL, sizeof(page), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        must(p != MAP_FAILED, "map");
        (void)p[AT];
        pthread_join(t, NULL);
        stale += p[AT] != want;
        p[AT + 100] = 's';
        msync((void *)p, sizeof(page), MS_SYNC);
        munmap((void *)p, sizeof(page));
        must(pread(fd, b, 4, AT) == 4, "read");
        lost += b[0] != want;
        close(fd);
    }
    printf("ORACE %d rounds: %d mappings kept the old bytes, %d writes lost\n", rounds, stale, lost);
    reboot(RB_POWER_OFF);
    return 0;
}

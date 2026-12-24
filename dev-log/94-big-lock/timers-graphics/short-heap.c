/* short-heap: fill the buffer cache with the indirect blocks of a file of holes,
 * then open TCP connections on the loopback, 10 ms apart, whose rings come from
 * the kernel heap, until one is refused: how many the heap gave, and what the
 * cache still held. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static long kib(const char *name)
{
    static char b[4096]; int f = open("/proc/meminfo", O_RDONLY); long n = read(f, b, sizeof(b) - 1); char *p;
    close(f); b[n > 0 ? n : 0] = 0; p = strstr(b, name); return p ? atol(p + strlen(name)) : -1;
}
int main(void)
{
    static char buf[1 << 20]; struct rlimit r = {8192, 8192}; struct sockaddr_in a; socklen_t len = sizeof(a);
    int d, l, c = 0, s = 0, n; long got = 0, k; double t; const char *what = "socket";
    setvbuf(stdout, NULL, _IONBF, 0);
    if (setrlimit(RLIMIT_NOFILE, &r)) perror("rlimit");
    
    if ((d = open("/dev/disk0", O_RDONLY)) < 0) perror("disk0");
    close(d); mkdir("/tmp/mnt", 0755); if (mount("/dev/disk0", "/tmp/mnt", "ext2", MS_RDONLY, NULL)) perror("mount");
    if ((d = open("/tmp/mnt/holes", O_RDONLY | O_LARGEFILE)) < 0) perror("holes");
    for (k = 0; k < 34000; k++) got += pread(d, buf, 1, (off_t)k << 22) == 1;
    printf("ROW read %ld bytes, each behind a block of its own, Buffers %ld KiB\n", got, kib("Buffers:"));
    memset(&a, 0, sizeof(a)); a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    l = socket(AF_INET, SOCK_STREAM, 0); if (bind(l, (void *)&a, len) || listen(l, 16) || getsockname(l, (void *)&a, &len)) perror("listen");
    for (t = now(), n = 0; n < 4000; n++) {
        what = "socket"; if ((c = socket(AF_INET, SOCK_STREAM, 0)) < 0) break;
        what = "connect"; if (connect(c, (void *)&a, sizeof(a))) break;
        what = "accept"; if ((s = accept(l, NULL, NULL)) < 0) break;
        usleep(10000);
        if (n % 20 == 19) printf("%d connections, %.0f ms, Buffers %ld KiB\n", n + 1, now() - t, kib("Buffers:"));
    }
    printf("ROW %d connections in %.0f ms, then %s: %s; Buffers %ld KiB\n", n, now() - t, what, strerror(errno), kib("Buffers:"));
    return 0;
}

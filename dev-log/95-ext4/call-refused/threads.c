/* threads THREADS SPARE FILE CURRENT LIMIT: a program in a group of memory.max
 * LIMIT bytes, whose memory.current is the file CURRENT, that takes memory of
 * its own until SPARE pages are left, and whose THREADS then read 4096 pages of
 * the mapped FILE twice, each its own part. As process 1 of a guest it makes
 * the groups on an ext4 disk's file and says of how many of three tries the
 * program lived, for each count of threads and of pages. On Linux:
 * systemd-run --user --scope -p MemoryMax=16M -p MemorySwapMax=0 threads ... */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static int each;
#define EACH each
static volatile unsigned char *f; static pthread_barrier_t b;
static long num(const char *p) { char s[64]; int fd = open(p, O_RDONLY); ssize_t n = fd < 0 ? -1 : read(fd, s, 63); if (fd >= 0) close(fd); if (n <= 0) return -1; s[n] = 0; return atol(s); }
static void *work(void *a) { long t = (long)a, i, k; unsigned s = 0; pthread_barrier_wait(&b); for (k = 0; k < 2; k++) for (i = 0; i < EACH; i++) s += f[(t * EACH + i) * 4096]; return (void *)(long)s; }
static int one(int n, long spare, const char *file, const char *cur, long limit)
{
    pthread_t t[64]; long i; int fd; each = 4096 / n; fd = open(file, O_RDONLY); volatile unsigned char *a;
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    f = mmap(NULL, (size_t)n * EACH * 4096, PROT_READ, MAP_SHARED, fd, 0);
    a = mmap(NULL, limit, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fd < 0 || f == MAP_FAILED || a == MAP_FAILED) return 9;
    madvise((void *)f, (size_t)n * EACH * 4096, MADV_RANDOM); madvise((void *)a, limit, MADV_NOHUGEPAGE);
    pthread_barrier_init(&b, NULL, n + 1);
    for (i = 0; i < n; i++) if (pthread_create(&t[i], NULL, work, (void *)i)) return 8;
    for (i = 0; i < limit / 4096 && num(cur) < limit - spare * 4096; i++) a[i * 4096] = 1;
    pthread_barrier_wait(&b);
    for (i = 0; i < n; i++) pthread_join(t[i], NULL);
    if (getenv("SHOW")) { char e[256], q[512]; ssize_t k; snprintf(q, sizeof q, "%.*sevents", (int)(strlen(cur) - 7), cur); fd = open(q, O_RDONLY); k = read(fd, e, 255); e[k > 0 ? k : 0] = 0; printf("current %ld\n%s", num(cur), e); }
    return 0;
}
static int put(const char *p, const char *s) { int fd = open(p, O_WRONLY), r = fd < 0 ? -1 : (int)write(fd, s, strlen(s)); if (r < 0) printf("put %s: %s\n", p, strerror(errno)); if (fd >= 0) close(fd); return r; }
int main(int argc, char **argv)
{
    static const int threads[] = {1, 4, 8, 16}, spares[] = {8, 16, 24, 40, 72, 104, 200}; unsigned i, j; int r, fd; static char buf[65536];
    if (argc == 6) return one(atoi(argv[1]), atol(argv[2]), argv[3], argv[4], atol(argv[5]));
    fd = open("/dev/console", O_RDWR); dup2(fd, 1); dup2(fd, 2); setvbuf(stdout, NULL, _IOLBF, 0);
    if (mount("/dev/disk0", "/mnt", "ext4", 0, NULL)) perror("THREADS mount");
    fd = open("/mnt/f", O_CREAT | O_RDWR, 0644); for (i = 0; i < 256; i++) if (write(fd, buf, sizeof buf) < 0) perror("write"); fsync(fd); close(fd);
    mkdir("/tmp/cg", 0755); if (mount("cg", "/tmp/cg", "cgroup2", 0, NULL)) perror("cgroup2");
    put("/tmp/cg/cgroup.subtree_control", "+memory");
    for (i = 0; i < 4; i++) {
        printf("THREADS %2d:", threads[i]);
        for (j = 0; j < 7; j++) {
            int lived = 0;
            for (r = 0; r < 3; r++) {
                int st; pid_t c; char s[32], n[16], k[16]; mkdir("/tmp/cg/g", 0755); put("/tmp/cg/g/memory.max", "16777216");
                if (!(c = fork())) { fd = open("/mnt/f", O_RDONLY); posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); close(fd); snprintf(s, sizeof s, "%d", getpid()); put("/tmp/cg/g/cgroup.procs", s); snprintf(n, sizeof n, "%d", threads[i]); snprintf(k, sizeof k, "%d", spares[j]); execl("/sbin/init", "threads", n, k, "/mnt/f", "/tmp/cg/g/memory.current", "16777216", NULL); _exit(7); }
                waitpid(c, &st, 0); lived += st == 0; if (st && !WIFSIGNALED(st)) printf(" [exit %d]", WEXITSTATUS(st));
                for (st = 0; st < 100 && rmdir("/tmp/cg/g") && errno == EBUSY; st++) usleep(10000);
            }
            printf(" %d:%d/3", spares[j], lived);
        }
        printf("\n");
    }
    printf("THREADS end\n"); reboot(RB_POWER_OFF);
    return 0;
}

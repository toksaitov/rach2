/* What mappings, reads and programs of an overlay's files do, as process 1 of
 * a guest or as root in a mount namespace of a Linux: omap LOWER UPPER, each
 * ext2 or tmpfs, or both words on the kernel's command line. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define SIZE (40 * 4096 + 1234)

static int bad, rows;
static char low[8] = "ext2", up[8] = "ext2";
static char lower[64], upper[64], work[64];

static void row(int ok, const char *what)
{
    rows++;
    if (!ok) {
        bad++;
        printf("BAD %s (errno %d %s)\n", what, errno, strerror(errno));
    }
}
static void must(int ok, const char *what)
{
    if (!ok) {
        printf("omap: stop: %s: %s\n", what, strerror(errno));
        fflush(stdout);
        if (getpid() == 1) {
            sync();
            reboot(RB_POWER_OFF);
        }
        _exit(1);
    }
}
static unsigned char pat(size_t i, unsigned seed)
{
    return (unsigned char)((i * 7 + i / 4096 * 31 + seed) & 0xff);
}
static void fill(const char *name, size_t n, unsigned seed)
{
    static unsigned char b[4096];
    int fd = open(name, O_CREAT | O_TRUNC | O_RDWR, 0644);
    size_t at, i, k;

    must(fd >= 0, name);
    for (at = 0; at < n; at += k) {
        k = n - at < sizeof(b) ? n - at : sizeof(b);
        for (i = 0; i < k; i++)
            b[i] = pat(at + i, seed);
        must(write(fd, b, k) == (ssize_t)k, "fill");
    }
    must(close(fd) == 0, "close");
}
static int same(const volatile unsigned char *p, size_t n, unsigned seed)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (p[i] != pat(i, seed))
            return 0;
    return 1;
}
/* The /proc/self/maps line of the region at p, into line. */
static int map_line(const void *p, char *line, size_t cap)
{
    FILE *f = fopen("/proc/self/maps", "r");
    unsigned long a, b;
    int found = 0;
    must(f != NULL, "maps");
    while (!found && fgets(line, (int)cap, f)) {
        if (sscanf(line, "%lx-%lx", &a, &b) == 2 && (unsigned long)p >= a && (unsigned long)p < b)
            found = 1;
    }
    fclose(f);
    line[strcspn(line, "\n")] = 0;
    return found;
}
/* Whether the region at p is shown as PERMS of the file st at PATH. */
static int shown(const void *p, const char *perms, const struct stat *st, const char *path)
{
    char line[512], got[8], *at;
    unsigned long a, b, off, ino;
    unsigned maj, min;
    if (!map_line(p, line, sizeof(line)))
        return 0;
    if (sscanf(line, "%lx-%lx %7s %lx %x:%x %lu", &a, &b, got, &off, &maj, &min, &ino) != 7)
        return 0;
    at = strchr(line, '/');
    if (strcmp(got, perms) == 0 && at && strcmp(at, path) == 0 && maj == major(st->st_dev) &&
        min == minor(st->st_dev) && ino == (unsigned long)st->st_ino)
        return 1;
    printf("  line: %s\n  want: %s %x:%x %lu %s\n", line, perms, major(st->st_dev), minor(st->st_dev),
           (unsigned long)st->st_ino, path);
    return 0;
}
static sigjmp_buf env;
static void on_bus(int s) { siglongjmp(env, s); }
/* The signal a read of *p gives, or 0. */
static int touch(const volatile unsigned char *p)
{
    int s = sigsetjmp(env, 1);
    if (s == 0) {
        signal(SIGBUS, on_bus);
        signal(SIGSEGV, on_bus);
        (void)*p;
    }
    signal(SIGBUS, SIG_DFL);
    signal(SIGSEGV, SIG_DFL);
    return s;
}
static void overlay(void)
{
    char o[256];
    snprintf(o, sizeof(o), "lowerdir=%s,upperdir=%s,workdir=%s", lower, upper, work);
    must(mount("overlay", "/tmp/merged", "overlay", 0, o) == 0, "mount overlay");
}
static int get(int fd, off_t at)
{
    unsigned char c;
    return pread(fd, &c, 1, at) == 1 ? c : -1;
}
static int file_is(const char *name, size_t n, unsigned seed)
{
    static unsigned char b[SIZE + 1];
    int fd = open(name, O_RDONLY), ok;
    ssize_t got;
    if (fd < 0)
        return 0;
    got = read(fd, b, sizeof(b));
    ok = got == (ssize_t)n && same(b, n, seed);
    close(fd);
    return ok;
}

static void lower_file(void)
{
    struct stat st;
    unsigned char *p, *q, *r;
    unsigned char b[9000];
    int fd = open("/tmp/merged/data", O_RDONLY), out;
    off_t at;
    size_t i;

    must(fd >= 0 && fstat(fd, &st) == 0, "open lower");
    p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    q = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, 0);
    must(p != MAP_FAILED && q != MAP_FAILED, "map lower");
    row(same(p, SIZE, 1) && same(q, SIZE, 1), "a mapping of a lower file has its bytes");
    for (i = SIZE; i % 4096; i++)
        if (p[i] || q[i])
            break;
    row(i % 4096 == 0, "and zeros past its end");
    p[4097] = 'X';
    row(q[4097] == pat(4097, 1) && get(fd, 4097) == pat(4097, 1), "a private store stays private");
    row(mprotect(q, 4096, PROT_READ | PROT_WRITE) < 0 && errno == EACCES,
        "a shared mapping of a descriptor for reading is never writable");
    row(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EACCES,
        "nor made so");
    row(shown(q, "r--s", &st, "/tmp/merged/data"), "maps shows the overlay's file, shared");
    row(shown(p, "rw-p", &st, "/tmp/merged/data"), "maps shows the overlay's file, private");
    for (at = 0, i = 1; at < SIZE && i; at += 7001) {
        ssize_t n = pread(fd, b, sizeof(b), at);
        size_t k, want = SIZE - at < (off_t)sizeof(b) ? (size_t)(SIZE - at) : sizeof(b);
        if (n != (ssize_t)want)
            i = 0;
        for (k = 0; i && k < want; k++)
            if (b[k] != pat((size_t)at + k, 1))
                i = 0;
    }
    row(i != 0, "reads across pages");
    row(pread(fd, b, 10, SIZE) == 0 && pread(fd, b, 10, SIZE - 3) == 3, "reads at the end");
    row(posix_fadvise(fd, 0, 0, POSIX_FADV_WILLNEED) == 0 && readahead(fd, 0, SIZE) == 0 &&
            posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) == 0 && file_is("/tmp/merged/data", SIZE, 1),
        "advice, and a read after the pages were dropped");
    out = open("/tmp/copy", O_CREAT | O_TRUNC | O_RDWR, 0600);
    at = 0;
    while (at < SIZE && sendfile(out, fd, &at, SIZE) > 0)
        ;
    close(out);
    row(at == SIZE && file_is("/tmp/copy", SIZE, 1), "sendfile from a lower file");
    row(umount("/tmp/merged") < 0 && errno == EBUSY, "a mapped file keeps the overlay mounted");
    close(fd);
    row(umount("/tmp/merged") < 0 && errno == EBUSY, "without its descriptor too");

    /* A copy-up beside the mappings. */
    out = open("/tmp/merged/data", O_RDWR);
    must(out >= 0, "copy up");
    row(pwrite(out, "Z", 1, 0) == 1 && get(out, 0) == 'Z', "a write after the copy-up");
    row(q[0] == pat(0, 1) && p[0] == pat(0, 1), "mappings made before keep the lower file");
    r = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, out, 0);
    must(r != MAP_FAILED, "map upper");
    row(r[0] == 'Z' && same(r + 1, 0, 1) && r[1] == pat(1, 1), "one made after has the new one");
    munmap(r, SIZE);
    close(out);
    must(unlink("/tmp/merged/data") == 0, "unlink");
    row(shown(q, "r--s", &st, "/tmp/merged/data (deleted)"), "maps shows the removed file as deleted");
    row(q[8192] == pat(8192, 1) && p[4097] == 'X', "a removed file's mapping lives");
    munmap(p, SIZE);
    munmap(q, SIZE);
}

static void upper_file(void)
{
    struct stat st;
    unsigned char *s, *r, *c;
    int fd = open("/tmp/merged/next", O_RDWR), ro, other, i;
    char name[80];

    must(fd >= 0 && fstat(fd, &st) == 0, "open upper");
    s = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    r = mmap(NULL, SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    c = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    must(s != MAP_FAILED && r != MAP_FAILED && c != MAP_FAILED, "map upper");
    row(same(s, SIZE, 2) && same(r, SIZE, 2) && same(c, SIZE, 2), "mappings of an upper file");
    row(shown(s, "rw-s", &st, "/tmp/merged/next"), "maps shows the overlay's file, writable");
    c[5002] = 'C';
    s[5000] = 'Y';
    row(r[5000] == 'Y' && c[5000] == pat(5000, 2) && get(fd, 5000) == 'Y', "a shared store is seen");
    row(pwrite(fd, "W", 1, 5001) == 1 && s[5001] == 'W' && r[5001] == 'W' && get(fd, 5001) == 'W',
        "a write is seen in the mappings");
    row(s[5002] == pat(5002, 2) && c[5002] == 'C', "a private copy is seen nowhere");
    ro = open("/tmp/merged/next", O_RDONLY);
    row(get(ro, 5000) == 'Y' && get(ro, 5001) == 'W', "another descriptor reads both");
    row(msync(s, SIZE, MS_SYNC) == 0 && fsync(fd) == 0, "msync and fsync");
    snprintf(name, sizeof(name), "%s/next", upper);
    other = open(name, O_RDONLY);
    row(get(other, 5000) == 'Y' && get(other, 5001) == 'W' && get(other, 5003) == pat(5003, 2),
        "the layer's file has them");
    s[9000] = 'V';
    row(ftruncate(fd, 6000) == 0 && touch(s + 8192) == SIGBUS && touch(r + 8192) == SIGBUS &&
            touch(s + 5000) == 0,
        "a truncation takes the pages past the end");
    row(s[6001] == 0, "and clears the rest of the last");
    row(ftruncate(fd, SIZE) == 0 && s[9000] == 0 && s[6001] == 0 && s[5000] == 'Y', "growth gives zeros");
    s[20000] = 'U';
    munmap(s, SIZE);
    munmap(r, SIZE);
    munmap(c, SIZE);
    close(fd);
    close(ro);
    row(get(other, 20000) == 'U', "the last unmap leaves the store in the layer's file");
    close(other);

    /* Shared mapping of a hole, and a new file. */
    fd = open("/tmp/merged/new", O_CREAT | O_RDWR | O_EXCL, 0644);
    must(fd >= 0 && ftruncate(fd, SIZE) == 0, "new file");
    s = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    must(s != MAP_FAILED, "map new");
    for (i = 0; i < SIZE; i++)
        s[i] = pat((size_t)i, 3);
    munmap(s, SIZE);
    close(fd);
    snprintf(name, sizeof(name), "%s/new", upper);
    row(file_is("/tmp/merged/new", SIZE, 3) && file_is(name, SIZE, 3), "a file written by its mapping alone");
    s = NULL;
    fd = open("/tmp/merged/new", O_RDWR);
    r = mmap(NULL, SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
    row(same(r, SIZE, 3), "a private mapping of it");
    for (i = 0; i < 40; i++)
        must(pwrite(fd, "new page", 8, i * 4096L) == 8, "write under a mapping");
    for (i = 0; i < 40; i++)
        if (memcmp(r + i * 4096L, "new page", 8))
            break;
    row(i == 40, "which sees each write");
    munmap(r, SIZE);
    close(fd);
}

static int run(const char *path)
{
    int st = 0;
    pid_t pid = fork();
    if (pid == 0) {
        execl(path, path, "child", "x", (char *)NULL);
        _exit(100 + errno);
    }
    must(waitpid(pid, &st, 0) == pid, "wait");
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}

static void programs(void)
{
    int fd, pfd[2], st;
    char c;
    pid_t pid;
    int rc;

    rc = run("/tmp/merged/prog");
    row(rc == 42, "a program of the lower layer");
    row(run("/tmp/merged/prog") == 42, "again");
    must(pipe(pfd) == 0, "pipe");
    pid = fork();
    if (pid == 0) {
        dup2(pfd[1], 9);
        execl("/tmp/merged/prog", "prog", "hold", "x", (char *)NULL);
        _exit(1);
    }
    must(read(pfd[0], &c, 1) == 1, "held");
    fd = open("/tmp/merged/prog", O_RDWR);
    printf("write open of a running lower program: %s\n", fd < 0 ? strerror(errno) : "opened");
    if (fd >= 0)
        close(fd);
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    fd = open("/tmp/merged/prog", O_RDWR);
    must(fd >= 0, "copy the program up");
    close(fd);
    row(run("/tmp/merged/prog") == 42, "a program of the upper layer");
    row(run("/tmp/merged/prog") == 42, "again");
    pid = fork();
    if (pid == 0) {
        dup2(pfd[1], 9);
        execl("/tmp/merged/prog", "prog", "hold", "x", (char *)NULL);
        _exit(1);
    }
    must(read(pfd[0], &c, 1) == 1, "held");
    fd = open("/tmp/merged/prog", O_RDWR);
    row(fd < 0 && errno == ETXTBSY, "a running upper program is not written");
    row(umount("/tmp/merged") < 0 && errno == EBUSY, "a running program keeps the overlay");
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
}

static int child(const char *what)
{
    char line[512];
    static int data[5000] = {1, 2, 3};
    int i, sum = 0;
    if (strcmp(what, "hold") == 0) {
        write(9, "x", 1);
        for (;;)
            pause();
    }
    for (i = 0; i < 5000; i++) {
        data[i] += i;
        sum += data[i];
    }
    if (!map_line((void *)child, line, sizeof(line)) || !strstr(line, "/tmp/merged/prog"))
        return 41;
    return sum == 4999 * 2500 + 6 ? 42 : 40;
}

static void copy(const char *from, const char *to)
{
    static char b[65536];
    int in = open(from, O_RDONLY), out = open(to, O_CREAT | O_TRUNC | O_WRONLY, 0755);
    ssize_t n;
    must(in >= 0 && out >= 0, to);
    while ((n = read(in, b, sizeof(b))) > 0)
        must(write(out, b, (size_t)n) == n, "copy");
    close(in);
    close(out);
}

int main(int argc, char **argv)
{
    char line[512] = "", base[2][32], *p;
    struct stat st;
    int fd, i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && (!strcmp(argv[1], "child") || !strcmp(argv[1], "hold")))
        return child(argv[1]);
    mkdir("/tmp", 0777);
    if (argc >= 3 && getpid() != 1) {
        snprintf(low, sizeof(low), "%s", argv[1]);
        snprintf(up, sizeof(up), "%s", argv[2]);
    } else if ((fd = open("/proc/cmdline", O_RDONLY)) >= 0) {
        i = (int)read(fd, line, sizeof(line) - 1);
        line[i > 0 ? i : 0] = 0;
        if ((p = strstr(line, "low=")))
            sscanf(p, "low=%7[a-z0-9]", low);
        if ((p = strstr(line, "up=")))
            sscanf(p, "up=%7[a-z0-9]", up);
    }
    mkdir("/tmp/back", 0755);
    mkdir("/tmp/mem", 0755);
    mkdir("/tmp/merged", 0755);
    if (strcmp(low, "ext2") == 0 || strcmp(up, "ext2") == 0) {
        const char *dev = getenv("DISK");
        const char *type = getenv("TYPE");
        if (!dev)
            dev = stat("/dev/disk0", &st) == 0 ? "/dev/disk0" : "/dev/vda";
        must(mount(dev, "/tmp/back", type ? type : "ext2", 0, NULL) == 0, "mount disk");
    }
    must(mount("tmpfs", "/tmp/mem", "tmpfs", 0, "size=32m") == 0, "mount tmpfs");
    snprintf(base[0], 32, "%s", strcmp(low, "ext2") ? "/tmp/mem" : "/tmp/back");
    snprintf(base[1], 32, "%s", strcmp(up, "ext2") ? "/tmp/mem" : "/tmp/back");
    snprintf(lower, sizeof(lower), "%s/low", base[0]);
    snprintf(upper, sizeof(upper), "%s/up", base[1]);
    snprintf(work, sizeof(work), "%s/work", base[1]);
    must(mkdir(lower, 0755) == 0 && mkdir(upper, 0755) == 0 && mkdir(work, 0755) == 0, "layers");
    snprintf(line, sizeof(line), "%s/data", lower);
    fill(line, SIZE, 1);
    snprintf(line, sizeof(line), "%s/next", lower);
    fill(line, SIZE, 2);
    snprintf(line, sizeof(line), "%s/prog", lower);
    copy(argv[0], line);
    overlay();
    printf("omap: lower %s, upper %s\n", low, up);
    lower_file();
    upper_file();
    programs();
    fd = 0;
    while (umount("/tmp/merged") < 0 && fd++ < 100)
        usleep(20000);
    row(fd == 0, "unmount at once");
    if (fd > 100)
        row(0, "unmount at all");
    snprintf(line, sizeof(line), "%s/data", lower);
    row(file_is(line, SIZE, 1), "the lower file is as it was");
    row(umount("/tmp/mem") == 0, "unmount the memory");
    if (strcmp(low, "ext2") == 0 || strcmp(up, "ext2") == 0)
        row(umount("/tmp/back") == 0, "unmount the disk");
    printf("OMAP %s lower %s upper %s: %d rows, %d bad\n", bad ? "FAIL" : "OK", low, up, rows, bad);
    if (getpid() == 1)
        reboot(RB_POWER_OFF);
    return bad != 0;
}

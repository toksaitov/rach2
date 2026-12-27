/* loop.c: the init of a guest that writes in a file system on a loop device
 * whose file is on a mount with `sync`, while the kernel finds no memory for
 * some of it. The kernel's line says how:
 *
 *   c.load=once   nothing beside the writes, for the trial kernel, which refuses
 *                 each request for memory once
 *   c.load=burst  four processes of root fill pipes and close them again and
 *                 again beside a full file cache, which takes the last frames
 *                 for moments
 *   c.load=limit  the writer's memory group is at its memory.max. With
 *                 c.end=other a process beside it may be ended; with none there
 *                 is nobody else, and nobody may be ended; with self there is
 *                 nobody else, and the writer is ended
 *   c.low=TYPE    the type of /dev/disk1, the volume of the image files; or
 *                 tmpfs, or overlay, one on that volume as ext4 or ext2
 *   c.time=N      rounds of the writes in each image, 2 unless given
 *
 * /dev/disk0 is an ext2 volume with an image up.TYPE for each inner type and
 * the file big. A call that fails, a mount that has become read-only and a file
 * that does not read back whole each have a line that begins with LOOP BAD.
 *
 * What is shared with call.c is taken from it whole. */
#define main call_main
#include "call.c"
#undef main
#include <sys/ioctl.h>
#include <sys/statvfs.h>

#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01
#define FILES       12
#define PIECE       20000
#define GROUP       "/tmp/group/w"

static const char *ups[] = { "ext4", "ext2", "vfat", "exfat", "krffs" };
static const char *up, *low;
static volatile int *bads;

static int bad(const char *what, int i)
{
    int e = errno;

    (*bads)++;
    printf("LOOP BAD %s on %s: %s %d: %s\n", up, low, what, i, strerror(e));
    fflush(stdout);
    return -1;
}

/* The bytes of file `i` in round `k`. */
static void bytes(char *to, int i, int k)
{
    int n;

    for (n = 0; n < PIECE; n++) {
        to[n] = (char)(i * 7 + k * 13 + n + (n >> 8));
    }
}

/* Copy the image with a hole for each block of zeros, which a write through
 * the device then has to fill. */
static void copy(const char *from, const char *to)
{
    static char block[4096], zeros[4096];
    int in = open(from, O_RDONLY), out = open(to, O_RDWR | O_CREAT | O_TRUNC, 0600);
    off_t at = 0;
    ssize_t n;

    while ((n = read(in, block, sizeof(block))) > 0) {
        if (memcmp(block, zeros, sizeof(block)) != 0 && pwrite(out, block, (size_t)n, at) != n) {
            bad("copy of the image", 0);
            break;
        }
        at += n;
    }
    if (in < 0 || out < 0 || n < 0 || ftruncate(out, at) != 0 || fsync(out) != 0) {
        bad("copy of the image", 1);
    }
    close(in);
    close(out);
}

/* Write, sync, extend, rename, cut and remove files in /tmp/up. */
static void work(int k)
{
    static char data[PIECE];
    char name[64], other[64];
    int i, fd;

    for (i = 0; i < FILES; i++) {
        snprintf(name, sizeof(name), "/tmp/up/new%d", i);
        snprintf(other, sizeof(other), "/tmp/up/file%d", i);
        bytes(data, i, k);
        fd = open(name, O_RDWR | O_CREAT | O_TRUNC | (i % 3 == 0 ? O_SYNC : 0), 0600);
        if (fd < 0) {
            bad("open", i);
            continue;
        }
        if (write(fd, data, PIECE / 2) != PIECE / 2 ||
            write(fd, data + PIECE / 2, PIECE - PIECE / 2) != PIECE - PIECE / 2) {
            bad("write", i);
        }
        if (i % 3 == 1 && fsync(fd) != 0) {
            bad("fsync", i);
        }
        if (close(fd) != 0) {
            bad("close", i);
        }
        if (rename(name, other) != 0) {
            bad("rename", i);
        }
    }
    snprintf(name, sizeof(name), "/tmp/up/dir%d", k);
    if (mkdir(name, 0700) != 0 || rmdir(name) != 0) {
        bad("mkdir and rmdir", k);
    }
    sync();
    fd = open("/tmp/up", O_RDONLY);
    if (syncfs(fd) != 0) {
        bad("syncfs", k);
    }
    close(fd);
}

static void look(int k)
{
    static char data[PIECE], got[PIECE + 1];
    struct statvfs st;
    char name[64];
    int i, fd;

    if (statvfs("/tmp/up", &st) != 0 || (st.f_flag & ST_RDONLY)) {
        errno = EROFS;
        bad("the mount", k);
    }
    for (i = 0; i < FILES; i++) {
        snprintf(name, sizeof(name), "/tmp/up/file%d", i);
        bytes(data, i, k);
        fd = open(name, O_RDONLY);
        errno = 0;
        if (read(fd, got, sizeof(got)) != PIECE || memcmp(data, got, PIECE) != 0) {
            bad("the bytes of file", i);
        }
        close(fd);
    }
}

static void put(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, value, strlen(value)) != (ssize_t)strlen(value)) {
        bad(path, 0);
    }
    close(fd);
}

/* Have the group give back every page it can, by a limit of 1 MiB for a moment,
 * set its limit at what is left and 128 KiB, beside a process with 8 MiB for
 * c.end=other, and write 4 MiB in the image, whose pages the group has to have,
 * or 384 KiB for c.end=none, where each transfer first looks for pages to take
 * back in vain. The writer has its own pages locked. */
static void limited(void)
{
    static char block[1 << 16];
    char number[32];
    int i, fd, other = strstr(cmd, "c.end=other") != NULL;
    int many = strstr(cmd, "c.end=none") ? 6 : 64;
    double t;
    pid_t pid = 0;
    ssize_t n = 0;

    memset(block, 7, sizeof(block));
    adjust("-1000");
    sync();
    put(GROUP "/memory.max", "1048576");
    put(GROUP "/memory.max", "max");
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        bad("mlockall", 0);
    }
    if (other && (pid = fork()) == 0) {
        adjust("1000");
        memset(malloc(8u << 20), 1, 8u << 20);
        for (;;) {
            pause();
        }
    }
    adjust(strstr(cmd, "c.end=self") ? "0" : "-1000");
    usleep(200000);
    field(GROUP "/memory.current", "none");
    snprintf(number, sizeof(number), "%ld", atol(text) + 131072);
    fd = open("/tmp/up/grown", O_RDWR | O_CREAT | O_SYNC, 0600);
    put(GROUP "/memory.max", number);
    t = now();
    for (i = 0; i < many && n >= 0; i++) {
        n = write(fd, block, sizeof(block));
    }
    if (n != sizeof(block) || fsync(fd) != 0) {
        bad("a write at the limit", i);
    }
    printf("LOOP at the limit: %d writes of 64 KiB in %.1f s\n", i, now() - t);
    put(GROUP "/memory.max", "max");
    close(fd);
    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
}

/* What the writer left in the image when it was ended in it. */
static void ended(void)
{
    struct statvfs st;
    int fd;

    put(GROUP "/memory.max", "max");
    fd = open("/tmp/up/after", O_RDWR | O_CREAT, 0600);
    if (statvfs("/tmp/up", &st) != 0 || (st.f_flag & ST_RDONLY) || write(fd, "x", 1) != 1 ||
        fsync(fd) != 0) {
        bad("the mount after the writer's end", 0);
    }
    close(fd);
    if (umount("/tmp/up") != 0 || umount("/tmp/low") != 0) {
        fd = open("/dev/loop0", O_RDWR);
        ioctl(fd, LOOP_CLR_FD, 0);
        close(fd);
        umount("/tmp/low");
    }
}

/* Mount the place of the image files, with `flags`. */
static int below(unsigned long flags)
{
    int over = !strcmp(low, "overlay"), rc;

    if (!strcmp(low, "tmpfs")) {
        return mount("tmpfs", "/tmp/low", low, flags, "size=90m");
    }
    rc = mount("/dev/disk1", over ? "/tmp/layers" : "/tmp/low", over ? "ext4" : low, flags, NULL);
    if (rc != 0 && over) { /* a kernel with no ext4, or a volume that is ext2 */
        rc = mount("/dev/disk1", "/tmp/layers", "ext2", flags, NULL);
    }
    if (rc == 0 && over && !(flags & MS_REMOUNT)) {
        mkdir("/tmp/layers/l", 0755);
        mkdir("/tmp/layers/u", 0755);
        mkdir("/tmp/layers/w", 0755);
        rc = mount("overlay", "/tmp/low", low, 0,
                   "lowerdir=/tmp/layers/l,upperdir=/tmp/layers/u,workdir=/tmp/layers/w");
    }
    return rc;
}

/* The writes in one image, by a child, since the trial kernel refuses process
 * 1 nothing. */
static void image(int rounds)
{
    char from[64];
    int k, file, dev;

    snprintf(from, sizeof(from), "/tmp/mnt/up.%s", up);
    if (below(0) != 0) {
        bad("mount below", 0);
        return;
    }
    copy(from, "/tmp/low/image");
    if (below(MS_REMOUNT | MS_SYNCHRONOUS) != 0) {
        bad("remount with sync", 0);
    }
    file = open("/tmp/low/image", O_RDWR);
    dev = open("/dev/loop0", O_RDWR);
    if (ioctl(dev, LOOP_SET_FD, file) != 0) {
        bad("LOOP_SET_FD", 0);
    }
    close(file);
    if (mount("/dev/loop0", "/tmp/up", up, 0, NULL) != 0) {
        bad("mount", 0);
    } else {
        for (k = 0; k < rounds; k++) {
            work(k);
        }
        if (strstr(cmd, "c.load=limit")) {
            limited();
        }
        look(rounds - 1);
        if (umount("/tmp/up") != 0) {
            bad("umount", 0);
        }
        if (mount("/dev/loop0", "/tmp/up", up, 0, NULL) != 0) {
            bad("second mount", 0);
        } else {
            look(rounds - 1);
            umount("/tmp/up");
        }
    }
    if (ioctl(dev, LOOP_CLR_FD, 0) != 0) {
        bad("LOOP_CLR_FD", 0);
    }
    close(dev);
    unlink("/tmp/low/image");
    if (umount("/tmp/low") != 0 || (!strcmp(low, "overlay") && umount("/tmp/layers") != 0)) {
        bad("umount below", 0);
    }
}

/* Take 12 MiB in pipes and give them back, without end. */
static void filler(void)
{
    static char block[1 << 16];
    struct rlimit files = { 100000, 100000 };
    static int fd[2 * 192];
    int i, n;

    setrlimit(RLIMIT_NOFILE, &files);
    for (;;) {
        for (n = 0; n < 192 && pipe2(fd + 2 * n, O_NONBLOCK) == 0; n++) {
            if (write(fd[2 * n + 1], block, sizeof(block)) < 0) {
                n++;
                break;
            }
        }
        for (i = 0; i < 2 * n; i++) {
            close(fd[i]);
        }
    }
}

int main(void)
{
    static char type[16];
    pid_t pids[4], pid;
    unsigned i;
    int st, was, burst, limit;
    double t;
    char *p;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mkdir("/tmp", 01777);
    mkdir("/tmp/mnt", 0755);
    mkdir("/tmp/low", 0755);
    mkdir("/tmp/up", 0755);
    mkdir("/tmp/layers", 0755);
    mkdir("/tmp/group", 0755);
    if (access("/proc/cmdline", R_OK) != 0) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    field("/proc/cmdline", "none");
    memcpy(cmd, text, sizeof(cmd) - 1);
    p = strstr(cmd, "c.low=");
    sscanf(p ? p + 6 : "ext4", "%15s", type);
    low = type;
    burst = strstr(cmd, "c.load=burst") != NULL;
    bads = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("/dev/disk0", "/tmp/mnt", "ext2", MS_RDONLY, NULL) != 0) {
        perror("LOOP BAD images");
    }
    limit = strstr(cmd, "c.load=limit") != NULL;
    if (limit) {
        if (mount("cgroup2", "/tmp/group", "cgroup2", 0, NULL) != 0) {
            perror("LOOP BAD cgroup2");
        }
        put("/tmp/group/cgroup.subtree_control", "+memory");
        mkdir(GROUP, 0755);
    }
    for (i = 0; burst && i < 4; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            filler();
        }
    }
    for (i = 0; i < sizeof(ups) / sizeof(ups[0]); i++) {
        up = ups[i];
        was = *bads;
        t = now();
        pid = fork();
        if (pid == 0) {
            if (limit) {
                put(GROUP "/cgroup.procs", "0");
            }
            image(option("c.time=", 2));
            _exit(0);
        }
        while (waitpid(pid, &st, WNOHANG) == 0) {
            if (burst) {
                fill(8192);
            }
            usleep(20000);
        }
        if (limit && WIFSIGNALED(st)) {
            ended();
        }
        if (limit) {
            printf("LOOP group: at its limit %ld times, ended %ld, most %ld KiB\n",
                   field(GROUP "/memory.events", "max"), field(GROUP "/memory.events", "oom_kill"),
                   (field(GROUP "/memory.peak", "none"), atol(text) / 1024));
        }
        printf("LOOP %s on %s: %d bad, status %#x, %.1f s\n", up, low, *bads - was, st, now() - t);
    }
    for (i = 0; burst && i < 4; i++) {
        kill(pids[i], SIGKILL);
        waitpid(pids[i], NULL, 0);
    }
    printf("LOOP end: %d bad, oom_kill %ld\n", *bads, field("/proc/vmstat", "oom_kill"));
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}

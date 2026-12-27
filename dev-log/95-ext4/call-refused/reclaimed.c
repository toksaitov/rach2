/* reclaimed.c: the init of a guest in which kswapd writes to a loop device
 * while no frame is free. /dev/disk0, of the type that d.type= on the kernel's
 * line names, ext4 unless given, has the file img, an image of the same type
 * with the file big, whose blocks are holes of img. The guest writes every
 * other block of big, so that each write to the image fills a hole and the tree
 * of the image's file splits often. Beside it a process that cannot be ended
 * for want of memory holds all but KEEP and takes and gives back MORE, and the
 * flusher's timer is off, so that kswapd writes the dirty buffers. The guest
 * then says what `fsync` answers, unmounts, mounts again and reads the file
 * back. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOP_SET_FD 0x4C00
#define LOOP_CLR_FD 0x4C01
#define BLOCK       4096
#define KEEP        (10L << 20)
#define MORE        (16L << 20)
#define STEP        (256L << 10)
#define SECONDS     4

static char type[8] = "ext4";

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* Say what the call `what` answered. */
static void told(const char *what, int rc)
{
    printf("RECLAIMED %s: %d %s\n", what, rc, rc ? strerror(errno) : "");
    fflush(stdout);
}

static void end(void)
{
    fflush(stdout);
    usleep(200000);
    reboot(RB_AUTOBOOT);
    for (;;) {
        pause();
    }
}

static void must(int ok, const char *what)
{
    if (!ok) {
        told(what, -1);
        end();
    }
}

static void put(const char *name, const char *value)
{
    int fd = open(name, O_WRONLY);

    must(fd >= 0 && write(fd, value, strlen(value)) > 0, name);
    close(fd);
}

/* The bytes of the line `key` of /proc/meminfo. */
static long memory(const char *key)
{
    char text[4096], *at;
    int fd = open("/proc/meminfo", O_RDONLY);
    ssize_t n = read(fd, text, sizeof(text) - 1);

    close(fd);
    text[n > 0 ? n : 0] = 0;
    at = strstr(text, key);
    return at ? atol(at + strlen(key)) * 1024 : 0;
}

/* What block `i` of the file has. */
static void bytes(unsigned char *to, int i)
{
    int n;

    for (n = 0; n < BLOCK; n++) {
        to[n] = (unsigned char)(i * 7 + (i >> 8) * 31 + n * 3 + 1);
    }
}

static void up(void)
{
    int loop, fd;

    must(mount("/dev/disk0", "/disk", type, 0, 0) == 0, "the mount of the disk");
    loop = open("/dev/loop0", O_RDWR);
    fd = open("/disk/img", O_RDWR);
    must(loop >= 0 && fd >= 0 && ioctl(loop, LOOP_SET_FD, fd) == 0, "the loop device");
    close(fd);
    close(loop);
    must(mount("/dev/loop0", "/up", type, 0, 0) == 0, "the mount of the image");
}

static void down(void)
{
    int fd;

    told("umount", umount("/up"));
    fd = open("/dev/loop0", O_RDWR);
    must(ioctl(fd, LOOP_CLR_FD, 0) == 0, "the end of the loop device");
    close(fd);
    must(umount("/disk") == 0, "the unmount of the disk");
}

/* Hold all but KEEP, say so on `ready`, and go on asking for MORE. */
static void hold(int ready)
{
    long all = memory("MemTotal:"), have, i;
    char *at =
        mmap(0, all, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    must(at != MAP_FAILED, "the memory");
    put("/proc/self/oom_score_adj", "-1000");
    for (have = 0; have < all - MORE && memory("MemFree:") > KEEP; have += STEP) {
        for (i = 0; i < STEP; i += BLOCK) {
            at[have + i] = 1;
        }
    }
    must(write(ready, "x", 1) == 1, "the pipe");
    for (;;) {
        for (i = 0; i < MORE && have + i < all; i += BLOCK) {
            at[have + i] = 1;
        }
        usleep(2000);
        madvise(at + have, MORE, MADV_DONTNEED);
        usleep(2000);
    }
}

int main(void)
{
    static unsigned char want[BLOCK], got[BLOCK];
    int ready[2], who[2], fd, blocks, i, wrong = 0, zeros = 0, refused = 0;
    char line[512];
    const char *word;
    struct statvfs volume;
    struct stat st;
    double from;
    pid_t pid;

    mkdir("/disk", 0755);
    mkdir("/up", 0755);
    mkdir("/proc", 0755);
    must(mount("proc", "/proc", "proc", 0, 0) == 0, "the mount of proc");
    fd = open("/proc/cmdline", O_RDONLY);
    i = (int)read(fd, line, sizeof(line) - 1);
    close(fd);
    line[i > 0 ? i : 0] = 0;
    word = strstr(line, "d.type=");
    if (word) {
        sscanf(word, "d.type=%7[a-z0-9]", type);
    }
    up();
    put("/proc/sys/vm/dirty_background_ratio", "60");
    put("/proc/sys/vm/dirty_ratio", "80");
    put("/proc/sys/vm/dirty_writeback_centisecs", "0");
    fd = open("/up/big", O_RDWR);
    must(fd >= 0 && fstat(fd, &st) == 0 && pipe(ready) == 0 && pipe(who) == 0, "the file");
    blocks = (int)(st.st_size / BLOCK);

    /* It ends the holder. It is made first and has its pages in memory, since a
     * fork and a fault wait for memory as the holder does. */
    if (fork() == 0) {
        put("/proc/self/oom_score_adj", "-1000");
        must(mlockall(MCL_CURRENT) == 0, "mlockall");
        if (read(who[0], &pid, sizeof(pid)) == sizeof(pid)) {
            sleep(SECONDS);
            kill(pid, SIGKILL);
        }
        _exit(0);
    }
    pid = fork();
    if (pid == 0) {
        hold(ready[1]);
    }
    must(write(who[1], &pid, sizeof(pid)) == sizeof(pid), "the pipe");
    must(read(ready[0], line, 1) == 1, "the pipe");

    from = now();
    for (i = 0; i < blocks; i += 2) {
        bytes(want, i);
        if (pwrite(fd, want, BLOCK, (off_t)i * BLOCK) != BLOCK && refused++ == 0) {
            told("write", -1);
        }
    }
    printf("RECLAIMED %d blocks written in %.1f s, and %d refused\n", blocks / 2 - refused,
           now() - from, refused);
    waitpid(pid, NULL, 0);
    told("fsync", fsync(fd));
    told("fsync again", fsync(fd));
    told("close", close(fd));
    statvfs("/up", &volume);
    printf("RECLAIMED the volume is %s\n", volume.f_flag & ST_RDONLY ? "read-only" : "writable");
    down();

    up();
    fd = open("/up/big", O_RDONLY);
    for (i = 0; i < blocks; i += 2) {
        bytes(want, i);
        if (pread(fd, got, BLOCK, (off_t)i * BLOCK) != BLOCK || memcmp(got, want, BLOCK) != 0) {
            wrong++;
            memset(want, 0, BLOCK);
            zeros += memcmp(got, want, BLOCK) == 0;
        }
    }
    close(fd);
    printf("RECLAIMED read back: %d of %d blocks wrong, %d of them zeros\n", wrong, blocks / 2,
           zeros);
    down();
    end();
}

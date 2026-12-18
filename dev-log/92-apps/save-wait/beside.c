/*
 * beside.c: process 1 of a guest that times an editor's saves of a small
 * file while a large file is copied beside it on an ext2 volume, as the
 * demo's measurement of 17 December timed them (#6502), for run.sh.
 *
 * The volume is the guest's first disk, mounted at /data. A sparse source of
 * `beside.mib=` MiB is made there. Then, for each row, the copy and the
 * document are made, the near row's one after the other, so that the saved
 * file's inode lies in the copy's inode table block, and the far row's with
 * 64 empty files between; a child copies the source over the copy, 128 KiB a
 * read and a write, as `cp` does; and `beside.saves=` saves go half a second
 * apart: 4 KiB written to doc.tmp, fsync'd, and renamed over doc. Each save
 * prints `beside: ROW N: fsync F s, rename R s, inode I, copy C, cp STATE`;
 * each row ends with the copy's time, the time of a `sync` once it has
 * ended, and `beside: ROW: N saves beside the copy, middle M s, longest L
 * s`, of the saves that ended while the copy ran, a save's time being that
 * of its create, write, fsync and rename. The guest then powers off.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DIR       "/data/beside"
#define PIECE     (128 * 1024)
#define PADS      64
#define SAVE      4096
#define MOST_SAVE 64

static char cmdline[4096];

/** Say what failed, and power off. */
static void require(int ok, const char *what)
{
    if (!ok) {
        dprintf(1, "beside: fail: %s: %s\n", what, strerror(errno));
        sync();
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

/** The value of the kernel's argument `key`, or `dflt`. */
static long opt(const char *key, long dflt)
{
    const char *at = strstr(cmdline, key);

    return at ? strtol(at + strlen(key), NULL, 10) : dflt;
}

/** The seconds of the monotonic clock. */
static double now(void)
{
    struct timespec t;

    require(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "clock_gettime");
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** Make the empty file `path`; return its inode. */
static unsigned long make(const char *path)
{
    struct stat st;
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);

    require(fd >= 0 && fstat(fd, &st) == 0 && close(fd) == 0, path);
    return (unsigned long)st.st_ino;
}

/** Copy `from` over `to`, a piece at a time, and exit. */
static void copier(const char *from, const char *to)
{
    static char buf[PIECE];
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_TRUNC);
    ssize_t n;

    require(in >= 0 && out >= 0, "open the copy");
    while ((n = read(in, buf, sizeof(buf))) > 0)
        require(write(out, buf, (size_t)n) == n, "write the copy");
    require(n == 0 && close(in) == 0 && close(out) == 0, "end the copy");
    _exit(0);
}

/** Sort the `n` doubles at `t`, few. */
static void sort(double *t, int n)
{
    int i, j;

    for (i = 1; i < n; i++)
        for (j = i; j > 0 && t[j - 1] > t[j]; j--) {
            double x = t[j];

            t[j] = t[j - 1];
            t[j - 1] = x;
        }
}

/** Run row `row`, with PADS empty files between the copy and the document
 * when `far` is set, of `saves` saves beside a copy of the source of `mib`
 * MiB. */
static void row(const char *name, int far, long saves, long mib)
{
    static char page[SAVE];
    char path[64];
    double took[MOST_SAVE], t0, t1, t2, began;
    unsigned long copy, ino;
    int i, n = 0, fd, status;
    pid_t cp;

    copy = make(DIR "/copy");
    for (i = 0; far && i < PADS; i++) {
        snprintf(path, sizeof(path), DIR "/pad.%d", i);
        make(path);
    }
    make(DIR "/doc");
    sync();
    began = now();
    cp = fork();
    require(cp >= 0, "fork");
    if (cp == 0)
        copier(DIR "/src", DIR "/copy");
    for (i = 0; i < saves; i++) {
        struct stat st;
        int state;

        usleep(500000);
        memset(page, 'a' + i % 26, sizeof(page));
        t0 = now();
        fd = open(DIR "/doc.tmp", O_CREAT | O_WRONLY | O_TRUNC, 0644);
        require(fd >= 0 && write(fd, page, sizeof(page)) == sizeof(page), "write doc.tmp");
        require(fsync(fd) == 0 && fstat(fd, &st) == 0 && close(fd) == 0, "fsync doc.tmp");
        t1 = now();
        require(rename(DIR "/doc.tmp", DIR "/doc") == 0, "rename doc.tmp");
        t2 = now();
        ino = (unsigned long)st.st_ino;
        state = waitpid(cp, &status, WNOHANG) == 0;
        if (!state)
            cp = -1;
        dprintf(1, "beside: %s %d: fsync %.2f s, rename %.2f s, inode %lu, copy %lu, cp %s\n", name,
                i + 1, t1 - t0, t2 - t1, ino, copy, state ? "running" : "done");
        if (state)
            took[n++] = t2 - t0;
    }
    if (cp > 0)
        require(waitpid(cp, &status, 0) == cp && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "wait for the copy");
    t0 = now();
    dprintf(1, "beside: %s: copy of %ld MiB in %.1f s\n", name, mib, t0 - began);
    sync();
    dprintf(1, "beside: %s: sync %.2f s\n", name, now() - t0);
    sort(took, n);
    if (n > 0)
        dprintf(1, "beside: %s: %d saves beside the copy, middle %.2f s, longest %.2f s\n", name,
                n, n % 2 ? took[n / 2] : (took[n / 2 - 1] + took[n / 2]) / 2, took[n - 1]);
    else
        dprintf(1, "beside: %s: no save beside the copy\n", name);
    require(unlink(DIR "/copy") == 0 && unlink(DIR "/doc") == 0, "remove the row's files");
    for (i = 0; far && i < PADS; i++) {
        snprintf(path, sizeof(path), DIR "/pad.%d", i);
        require(unlink(path) == 0, path);
    }
    sync();
}

int main(void)
{
    long mib, saves;
    int fd;

    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    fd = open("/proc/cmdline", O_RDONLY);
    require(fd >= 0 && read(fd, cmdline, sizeof(cmdline) - 1) >= 0 && close(fd) == 0,
            "/proc/cmdline");
    mib = opt("beside.mib=", 4096);
    saves = opt("beside.saves=", 10);
    require(mib > 0 && saves > 0 && saves <= MOST_SAVE, "the arguments");
    require(mkdir("/data", 0755) == 0 && mount("/dev/disk0", "/data", "ext2", 0, NULL) == 0,
            "mount the volume");
    require(mkdir(DIR, 0755) == 0, DIR);
    fd = open(DIR "/src", O_CREAT | O_WRONLY | O_EXCL, 0644);
    require(fd >= 0 && ftruncate(fd, (off_t)mib << 20) == 0 && close(fd) == 0, "make the source");
    sync();
    row("near", 0, saves, mib);
    row("far", 1, saves, mib);
    require(umount("/data") == 0, "unmount the volume");
    dprintf(1, "beside: done\n");
    reboot(RB_POWER_OFF);
    return 1;
}

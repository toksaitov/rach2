/*
 * lastuse.c: the races that open once the calls run with no lock of the whole
 * kernel, as the init of a guest of guest.sh. `flags`: FS_IOC_SETFLAGS of a
 * file's owner beside root's that makes the file immutable, which the owner's
 * must never undo, on a tmpfs and on ext2. `msr`: writes of /dev/cpu/N/msr at
 * once, of which one in an interval is warned of; the interval of lastoff.py's
 * kernels is 20 ms, and on any other the row counts nothing. `sets`: an epoll
 * set inside another whose members come and go while a third thread waits on the
 * outer for a count that a fourth raises. In an odd round one of the members is
 * always ready and may end the wait first; in an even one the count alone may,
 * and `early` counts the waits that began before it rose.
 */
#define _GNU_SOURCE
#include "../virtio-locks/crew.h"
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>

#define GETFLAGS _IOR('f', 1, long)
#define SETFLAGS _IOW('f', 2, long)
#define NODUMP 0x40
#define FIXED 0x10
#ifdef __i386__
#define SETRESUID SYS_setresuid32
#else
#define SETRESUID SYS_setresuid
#endif

/* ---- flags ---- */

static const char *flag_path;
static int set_flags(int fd, int f) { return ioctl(fd, SETFLAGS, &f); }
static void flags_crew(int t)
{
    int fd, f, r, k;
    fd = open(flag_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { bad("an open", t, 0); return; }
    if (t) syscall(SETRESUID, 1000, 1000, 1000); /* this thread alone, without a capability */
    meet(THREADS, 0);
    for (r = 0; t ? !sh->at[0] : r < rounds * 4; r++) {
        if (t) {
            if (set_flags(fd, r & 1 ? NODUMP : 0) != 0 && errno != EPERM) bad("an owner's call", t, r);
            continue;
        }
        if (set_flags(fd, FIXED) != 0) bad("root's call", t, r);
        for (k = 0; k < 20; k++) {
            f = -1;
            if (ioctl(fd, GETFLAGS, &f) != 0 || !(f & FIXED)) { bad("an owner undid the immutable flag", f, r); break; }
        }
        if (set_flags(fd, 0) != 0) bad("root's clear", t, r);
        spin(r * 37 % 400);
    }
    if (!t) sh->at[0] = 1;
    close(fd);
}
static void flags(void)
{
    static const char *const paths[] = {"/tmp/flags", "/mnt/flags"};
    int i;
    mount("/dev/disk0", "/mnt", "ext2", 0, NULL);
    for (i = 0; i < 2; i++) {
        int fd = open(paths[i], O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (fd < 0 || fchown(fd, 1000, 1000) != 0) bad("a file", i, 0);
        close(fd);
        flag_path = paths[i];
        sh->at[0] = 0;
        crew(flags_crew);
        unlink(paths[i]);
    }
    umount("/mnt");
}

/* ---- msr ---- */

static int msr_log;
static int warnings(void)
{
    char line[1024];
    int n, seen = 0;
    while ((n = read(msr_log, line, sizeof(line) - 1)) > 0 || (n < 0 && errno == EPIPE)) {
        line[n > 0 ? n : 0] = 0;
        seen += strstr(line, "unrecognized MSR") != NULL;
    }
    return seen;
}
static void msr_crew(int t)
{
    char path[32], b[8] = "";
    int fd, r, n, all = 0;
    snprintf(path, sizeof(path), "/dev/cpu/%d/msr", t);
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) { bad("an open of msr", t, 0); fd = -1; }
    pin(t);
    for (r = 0; r < rounds / 4 + 2; r++) {
        if (t == 0) { usleep(30000); (void)warnings(); }
        meet(THREADS, 2 * r);
        /* The filter judges the write before its length, which is none a register has. */
        if (pwrite(fd, b, 4, 0x10) != -1 || errno != EINVAL) bad("a write of 4 bytes", t, r);
        meet(THREADS, 2 * r + 1);
        if (t) continue;
        n = warnings();
        all += n;
        if (all > 1 && n != 1) bad("warnings of one moment", n, r);
    }
    close(fd);
}
static void msr(void)
{
    msr_log = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    lseek(msr_log, 0, SEEK_END);
    crew(msr_crew);
    close(msr_log);
}

/* ---- sets ---- */

static int outer, inner, count;
#define rose sh->at[1]   /* the count is about to be raised, or was */
#define early sh->at[2] /* even rounds whose wait began before that */
static void sets_crew(int t)
{
    struct epoll_event e = {EPOLLIN, {0}}, got;
    int r, k, p[2], proc = open("/proc/mounts", O_RDONLY | O_CLOEXEC), one[3];
    uint64_t v = 1;
    pipe(p);
    one[0] = p[0]; one[1] = proc; one[2] = socket(AF_INET, SOCK_DGRAM, 0);
    for (r = 0; r < rounds; r++) {
        if (t == 1) { read(count, &v, 8); v = 1; rose = 0; }
        meet(THREADS, 2 * r);
        switch (t) {
        case 0:
            k = !rose;
            if (epoll_wait(outer, &got, 1, 2000) != 1) bad("a wait on the outer set", r, 0);
            if (r % 2 == 0 && !rose) bad("a wait that nothing ended", r, 0);
            if (r % 2 == 0 && k) early++;
            break;
        case 1: spin(r * 13 % 2000); rose = 1; write(count, &v, 8); break;
        case 2:
            for (k = 0; k < 6; k++)
                if ((r % 2 || k / 2 != 1) && epoll_ctl(inner, k & 1 ? EPOLL_CTL_DEL : EPOLL_CTL_ADD, one[k / 2], &e) != 0) bad("a member", k, r);
            break;
        default: epoll_wait(inner, &got, 1, 0); poll(NULL, 0, 0); break;
        }
        meet(THREADS, 2 * r + 1);
    }
    for (k = 0; k < 3; k++) close(one[k]);
    close(p[1]);
}
static void sets(void)
{
    struct epoll_event e = {EPOLLIN, {0}};
    outer = epoll_create1(EPOLL_CLOEXEC); inner = epoll_create1(EPOLL_CLOEXEC);
    count = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (epoll_ctl(inner, EPOLL_CTL_ADD, count, &e) || epoll_ctl(outer, EPOLL_CTL_ADD, inner, &e)) bad("a set", 0, 0);
    crew(sets_crew);
    printf("row sets: %ld of %d waits begun before the count rose\n", early, (rounds + 1) / 2);
    close(outer); close(inner); close(count);
}

static const struct row rows[] = {{"flags", flags}, {"msr", msr}, {"sets", sets}};
int main(void) { return crew_main("lastuse", rows, sizeof(rows) / sizeof(rows[0])); }

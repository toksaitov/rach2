/*
 * refused.c: as process 1 of a guest, on Rach2 or on Linux, what one write that
 * the disk refuses costs on ext2, ext3, ext4, FAT32, exFAT and KRFFS: which
 * calls hear of it, what the files hold then, and what goes on.
 *
 * run.py starts it with the disks that refuse.c spoils. `rf.disks=` names them
 * in their order, as `ext2-data`, a type and what the disk refuses, or
 * `vfat.4k-data` with the size of the clusters behind the type. A line of
 * the result is `refused: DISK: WHAT: ANSWER`, where the answer to a call is 0
 * or the name of its error, and the answer to a look at a file is one letter
 * for each of its blocks:
 *
 *   n  what was written last       R  the bytes that the disk refused
 *   w  what the file held before   O  the bytes of a file removed before
 *   .  zeros                       ?  anything else
 *
 * With `rf.cut=1` it stops before it unmounts, for run.py to end the machine
 * as a loss of power would, and with `rf.look=1` it does only the last look.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define BLOCK  4096
#define SECTOR 512
#define COUNT  16 /* the blocks of a file */
#define BAD    5  /* the one that the disk refuses */
#define DIRECT 11 /* and the one that O_DIRECT writes */

static const char *disk; /* the name the lines carry */
static char at[32];      /* its mount point */
static int linux_guest;
static char block[BLOCK] __attribute__((aligned(BLOCK)));

static void say(const char *what, const char *fmt, ...)
{
    va_list ap;

    printf("refused: %s: %s: ", disk, what);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

/** Say the answer to the call `what`, whose result is `rc`; return whether it
 * passed. */
static int answer(const char *what, long rc)
{
    int e = errno;

    say(what, "%s", rc >= 0 ? "0" : e == EIO ? "EIO" : e == EROFS ? "EROFS" : strerror(e));
    return rc >= 0;
}

static void need(int ok, const char *what)
{
    if (!ok) {
        printf("refused: %s: %s: cannot go on: %s\n", disk ? disk : "-", what, strerror(errno));
        sync();
        reboot(RB_POWER_OFF);
    }
}

/** The path of file `name` of the volume. */
static const char *path(const char *name)
{
    static char text[2][64];
    static int turn;

    turn = !turn;
    snprintf(text[turn], sizeof(text[turn]), "%s/%s", at, name);
    return text[turn];
}

/** Fill the block with sectors that begin with `word`. */
static void fill(const char *word)
{
    int i;

    memset(block, 'x', sizeof(block));
    for (i = 0; i < BLOCK; i += SECTOR) {
        snprintf(block + i, 32, "%-16s", word);
    }
}

/** Write blocks [`from`, `to`) of `fd`, with `word` in each, all of them though
 * one fails, whose error it then is. */
static int put(int fd, int from, int to, const char *word)
{
    int e = 0;

    fill(word);
    for (; from < to; from++) {
        ssize_t n = pwrite(fd, block, BLOCK, (off_t)from * BLOCK);

        if (n != BLOCK && e == 0) {
            e = n < 0 ? errno : ENOSPC;
        }
    }
    errno = e;
    return e ? -1 : 0;
}

/** Write a whole file by `fd`, with what the disk refuses in its block BAD: the
 * rest too where the write of that block says so itself. */
static int put_bad(int fd)
{
    int before = put(fd, 0, BAD, "NEW_DATA"), bad = put(fd, BAD, BAD + 1, "REFUSED_DATA"), e = errno;
    int after = put(fd, BAD + 1, COUNT, "NEW_DATA");

    errno = bad != 0 ? e : errno;
    return before == 0 && bad == 0 && after == 0 ? 0 : -1;
}

/** The letter of the block just read: of its sectors' own, or `?`. */
static char letter(void)
{
    static const struct {
        const char *word;
        char letter;
    } words[] = {{"NEW_DATA", 'n'}, {"REFUSED_DATA", 'R'}, {"WAS_HERE", 'w'}, {"OLD_BYTES", 'O'}};
    char found = 0, one;
    size_t k;
    int i, j;

    for (i = 0; i < BLOCK; i += SECTOR) {
        one = '.';
        for (j = 0; j < SECTOR; j++) {
            one = block[i + j] ? '?' : one;
        }
        for (k = 0; k < sizeof(words) / sizeof(words[0]); k++) {
            if (strncmp(block + i, words[k].word, strlen(words[k].word)) == 0) {
                one = words[k].letter;
            }
        }
        if (found && one != found) {
            return '?';
        }
        found = one;
    }
    return found;
}

/** Store a whole file through a mapping of `fd`, with what the disk refuses in
 * its block BAD, and say what msync answers. */
static void store_bad(int fd)
{
    char *to;
    int i;

    if (!answer("the size of a file to map", ftruncate(fd, COUNT * BLOCK))) {
        return;
    }
    to = mmap(0, COUNT * BLOCK, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (to == MAP_FAILED) {
        answer("a shared mapping to write", -1); /* not on FAT32, exFAT and KRFFS here */
        return;
    }
    for (i = 0; i < COUNT; i++) {
        fill(i == BAD ? "REFUSED_DATA" : "NEW_DATA");
        memcpy(to + i * BLOCK, block, BLOCK);
    }
    answer("msync of a mapping", msync(to, COUNT * BLOCK, MS_SYNC));
    munmap(to, COUNT * BLOCK);
}

/** Say what file `name` holds, `when`. */
static void look(const char *when, const char *name)
{
    char text[COUNT * 4 + 1], what[64];
    int fd = open(path(name), O_RDONLY), n = 0;
    ssize_t got = 0;

    snprintf(what, sizeof(what), "%s holds, %s", name, when);
    if (fd < 0) {
        answer(what, -1);
        return;
    }
    while (n < (int)sizeof(text) - 1 && (got = read(fd, block, BLOCK)) == BLOCK) {
        text[n++] = letter();
    }
    text[n] = 0;
    say(what, "%s%s", text, got ? " and then an error or less than a block" : "");
    close(fd);
}

static const char *const files[] = {"over", "new", "closed", "mapped", "beside", "later"};

static void look_all(const char *when)
{
    size_t i;

    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        look(when, files[i]);
    }
}

static void set(const char *file, const char *text)
{
    int fd = open(file, O_WRONLY);

    if (fd >= 0) {
        (void)!write(fd, text, strlen(text));
        close(fd);
    }
}

/** Fill the volume with a file and remove it, so that every block the later
 * files can get holds its bytes. */
static void leave_old_bytes(void)
{
    static char many[64 * BLOCK];
    int fd = open(path("gone"), O_CREAT | O_RDWR, 0600), n;

    need(fd >= 0, "the file to remove");
    fill("OLD_BYTES");
    for (n = 0; n < 64; n++) {
        memcpy(many + n * BLOCK, block, BLOCK);
    }
    /* In long writes, since each is one wait for the disk on some types. */
    for (n = 0; pwrite(fd, many, sizeof(many), (off_t)n * BLOCK) == sizeof(many);) {
        n += 64;
    }
    while (put(fd, n, n + 1, "OLD_BYTES") == 0) {
        n++;
    }
    need(errno == ENOSPC && n > 1000, "fill the volume");
    need(fsync(fd) == 0 && close(fd) == 0 && unlink(path("gone")) == 0, "remove the file");
    fd = open(path("over"), O_CREAT | O_RDWR, 0600);
    need(fd >= 0 && put(fd, 0, COUNT, "WAS_HERE") == 0 && fsync(fd) == 0 && close(fd) == 0,
         "the file to write over");
    sync();
    if (!linux_guest) {
        sleep(1); /* a removed file's blocks are given back behind the call */
    }
}

/** The disk that refuses data: each way to write it, and who hears of it. */
static void data_disk(void)
{
    int root = open(at, O_RDONLY | O_DIRECTORY), beside, a, b, c;

    leave_old_bytes();
    beside = open(path("beside"), O_CREAT | O_RDWR, 0600);
    need(root >= 0 && beside >= 0, "open");
    answer("write of beside, which nobody syncs", put(beside, 0, COUNT, "NEW_DATA"));

    a = open(path("over"), O_RDWR);
    b = open(path("over"), O_RDWR);
    answer("write over old bytes", put_bad(a));
    answer("its fsync", fsync(a));
    answer("its next fsync", fsync(a));
    answer("fsync by another descriptor", fsync(b));
    answer("the next by that one", fsync(b));
    look("after the error", "over");
    answer("syncfs", syscall(SYS_syncfs, root));
    answer("the next syncfs", syscall(SYS_syncfs, root));
    close(b);

    b = open(path("new"), O_CREAT | O_RDWR, 0600);
    answer("write of new blocks", put_bad(b));
    sleep(4); /* the flusher, set to a second, writes them */
    look("after the flusher", "new");
    answer("fsync after the flusher", fsync(b));
    answer("the next fsync after it", fsync(b));
    close(b);

    b = open(path("closed"), O_CREAT | O_RDWR, 0600);
    answer("write of a file that is closed", put_bad(b));
    answer("its close", close(b));
    answer("syncfs after the close", syscall(SYS_syncfs, root));
    b = open(path("closed"), O_RDWR);
    answer("fsync of the file opened again", fsync(b));
    answer("the next fsync of it", fsync(b));
    close(b);

    b = open(path("mapped"), O_CREAT | O_RDWR, 0600);
    c = open(path("mapped"), O_RDWR);
    store_bad(b);
    answer("fsync of the mapped file by another descriptor", fsync(c));
    answer("the next fsync of the mapped file", fsync(c));
    close(b);
    close(c);

    b = open(path("over"), O_RDWR | O_DIRECT);
    answer("O_DIRECT write", put(b, DIRECT, DIRECT + 1, "REFUSED_DATA"));
    answer("O_DIRECT write of what the disk takes", put(b, DIRECT + 1, DIRECT + 2, "NEW_DATA"));
    close(b);
    b = open(path("over"), O_RDWR | O_SYNC);
    answer("O_SYNC write", put(b, DIRECT, DIRECT + 1, "REFUSED_DATA"));
    answer("O_SYNC write of what the disk takes", put(b, DIRECT + 1, DIRECT + 2, "NEW_DATA"));
    answer("the fsync after it", fsync(b));
    close(b);
    close(a);

    b = open(path("later"), O_CREAT | O_RDWR, 0600);
    if (answer("a new file after it all", b)) {
        answer("its write", put(b, 0, COUNT, "NEW_DATA"));
        answer("the fsync of the new file", fsync(b));
        close(b);
    }
    close(beside);
    close(root);
    look_all("before the unmount");
}

/** The disks that refuse a flush, or a name in the log or at its place: whether
 * the volume stops. */
static void stop_disk(const char *what)
{
    int fd, dir, i;

    if (strcmp(what, "flush") == 0) {
        fd = open(path("arm"), O_CREAT | O_RDWR, 0600);
        need(fd >= 0, "the file that arms");
        if (put(fd, 0, 1, "ARM_THE_FLUSH") != 0) {
            answer("a write that waits for a flush that fails", -1);
        }
        answer("fsync with a flush that fails", fsync(fd));
        close(fd);
    } else {
        fd = open(path("REFUSED_NAME"), O_CREAT | O_RDWR, 0600);
        if (fd < 0) {
            answer("the open that makes the name", fd);
        }
        dir = open(at, O_RDONLY | O_DIRECTORY);
        need(dir >= 0, "the directory");
        answer("fsync of the directory with the name", fsync(dir));
        for (i = 0; i < 3000 && strcmp(what, "place") == 0 && strncmp(disk, "ext", 3) == 0; i++) {
            /* Fill the log, until the block has to go to its place. */
            if (fchmod(fd, 0600 + (i & 1)) != 0 || fsync(fd) != 0) {
                break;
            }
        }
        if (i > 0) {
            say("the log goes round", "%s", i < 3000 ? "stopped" : "no error");
        }
        close(dir);
        close(fd);
    }
    fd = open(path("later"), O_CREAT | O_RDWR, 0600);
    answer("a new file after it", fd);
    close(fd);
}

/** Mount disk `n`, whose type its name begins with. */
static int mount_disk(int n, int flags)
{
    char dev[24], type[8];

    snprintf(dev, sizeof(dev), linux_guest ? "/dev/vd%c" : "/dev/disk%d", linux_guest ? 'a' + n : n);
    snprintf(type, sizeof(type), "%.*s", (int)strcspn(disk, ".-"), disk);
    snprintf(at, sizeof(at), "/mnt/%d", n);
    mkdir(at, 0755);
    return mount(dev, at, type, flags, "");
}

static void start(void)
{
    char module[16];
    int fd, n;

    mkdir("/dev", 0755);
    mkdir("/proc", 0755);
    mkdir("/mnt", 0755);
    mount("none", "/dev", "devtmpfs", 0, NULL);
    mount("none", "/proc", "proc", 0, NULL);
    mount("none", "/mnt", "tmpfs", 0, NULL);
    for (n = 0; snprintf(module, sizeof(module), "/%d.ko", n), (fd = open(module, O_RDONLY)) >= 0;
         n++) {
        need(syscall(SYS_finit_module, fd, "", 0) == 0, module);
        close(fd);
    }
    linux_guest = n > 0;
    if (linux_guest) {
        fd = open("/dev/console", O_RDWR);
        dup2(fd, 1);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    set("/proc/sys/vm/dirty_writeback_centisecs", "100");
    set("/proc/sys/vm/dirty_expire_centisecs", "100");
}

/** Disk `n`, all of it: its case unless `only` the last look is asked, and
 * then, unless the machine is to be `cut`, the unmount and the look. */
static void one_disk(int n, int cut, int only)
{
    const char *what = strchr(disk, '-') + 1;
    int data = strcmp(what, "data") == 0;

    if (!only) {
        need(mount_disk(n, 0) == 0, "mount");
        if (data) {
            data_disk();
        } else {
            stop_disk(what);
        }
        if (cut) {
            return;
        }
        answer("unmount", umount(at));
    }
    if (data && answer("mount again", mount_disk(n, 0))) {
        look_all(only ? "after the cut" : "after the unmount");
        answer("unmount again", umount(at));
    }
}

int main(void)
{
    static char words[4096], names[4096];
    char *list, *save = NULL;
    int fd, n, cut, only;

    start();
    fd = open("/proc/cmdline", O_RDONLY);
    need(fd >= 0 && read(fd, words, sizeof(words) - 1) > 0, "/proc/cmdline");
    cut = strstr(words, "rf.cut=1") != NULL;
    only = strstr(words, "rf.look=1") != NULL;
    list = strstr(words, "rf.disks=");
    need(list != NULL, "rf.disks=");
    list[strcspn(list, " \n")] = 0;
    strcpy(names, list + 9);
    for (n = 0, disk = strtok_r(names, ",", &save); disk; disk = strtok_r(NULL, ",", &save), n++) {
        /* Each in a session of its own, since a session that lost data hears
         * of it at a removal on another volume too (vfs_given_write). */
        pid_t pid = fork();

        need(pid >= 0, "fork");
        if (pid == 0) {
            setsid();
            one_disk(n, cut, only);
            fflush(stdout);
            _exit(0);
        }
        need(waitpid(pid, NULL, 0) == pid, "wait");
    }
    disk = "all";
    if (cut) {
        say("ready for the cut", "0");
        for (;;) {
            pause();
        }
    }
    say("done", "0");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}

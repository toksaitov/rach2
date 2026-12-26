/*
 * broken.c: the loads of the ext4 suite on a disk that fails: a write or a
 * flush in the journal, of a file's data, in place, or of a mount, a replay or
 * an unmount; and the first file of a volume, made, synced and cut. disk.py is
 * the disk. It is told by `arm` which request to fail from then on, and
 * answers whether the one told before has failed. The records and names are
 * those of the other loads, so replay.py knows each file's bytes.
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
#include <unistd.h>

#include "../ext2cut/cut.h"

/* The most files a load here keeps, and the most bytes of one. */
#define KEPT   1024
#define MOST   (4 * CHUNK)
#define DIR    VOLUME "/p0"
/* The file that nobody syncs, by its number, and the name that the one whose
 * data the disk refused gets, one that replay.py knows for a load's. */
#define BESIDE 0xbe51deu
#define LOST   DIR "/a.fffff"

/* The files that a sync answered for: each one's number is its place. */
static struct {
    long size;
    unsigned long sum;
} kept[KEPT];
static unsigned files;
/* The files that the volume had before, whose numbers no other may take. */
static unsigned had;

/** The path of file `id`, in one of two buffers of the function's. */
static const char *path(unsigned id)
{
    static char buf[2][64];
    static int n;

    n = !n;
    snprintf(buf[n], sizeof(buf[n]), DIR "/a.%x", id);
    return buf[n];
}

/** The digest of file `id`, open as `fd`, of `size` bytes. */
static unsigned long sum_of(int fd, long size)
{
    static const long long chunks[MOST / CHUNK] = {0, 1, 2, 3};

    return digest(fd, size, chunks, MOST / CHUNK);
}

/** Make the next file and sync it and its name; return 0 when the disk's
 * failure was told by any of the calls, and else tell the host of the file. */
static int make_kept(void)
{
    static char buf[MOST];
    long size = RECORD * (1 + chance(MOST / RECORD));
    unsigned id = had + files + 1;
    int fd, dir, ok;

    require(files < KEPT, "room for one more file");
    fd = open(path(id), O_CREAT | O_EXCL | O_RDWR, 0644);
    if (fd < 0)
        return 0;
    records(buf, id, 1, 0, size);
    ok = pwrite(fd, buf, (size_t)size, 0) == size && fsync(fd) == 0;
    dir = open(DIR, O_RDONLY | O_DIRECTORY);
    ok = ok && dir >= 0 && fsync(dir) == 0;
    if (dir >= 0)
        (void)close(dir);
    if (ok) {
        kept[files].size = size;
        kept[files++].sum = sum_of(fd, size);
        say("ext2cut: synced f %s %ld %08lx\n", path(id), size, kept[files - 1].sum);
    }
    (void)close(fd);
    return ok;
}

/** Read every file that was kept and stop at one that is not as it was. */
static void check_kept(void)
{
    struct stat st;
    const char *p;
    unsigned i;
    int fd;

    for (i = 0; i < files; i++) {
        p = path(had + i + 1);
        fd = open(p, O_RDONLY);
        require(fd >= 0 && fstat(fd, &st) == 0, p);
        if (st.st_size != kept[i].size || sum_of(fd, st.st_size) != kept[i].sum)
            fail("%s is not what was synced", p);
        require(close(fd) == 0, p);
    }
}

/** Have the disk fail the request of kind `place` that comes after `n` others
 * of it, or none for "none"; return whether the one named before failed. */
static int arm(const char *place, long n)
{
    return question("arm %s %ld", place, n) == 'y';
}

/** Write generation `gen` of the file that nobody syncs over the one before. */
static void put_beside(unsigned gen)
{
    static char buf[MOST];
    int fd = open(path(BESIDE), O_CREAT | O_RDWR, 0644);

    records(buf, BESIDE, gen, 0, MOST);
    require(fd >= 0 && pwrite(fd, buf, MOST, 0) == MOST && close(fd) == 0, path(BESIDE));
}

/** Read the file at `p`, of file `id` and its generation `gen`: how many of its
 * records are zeros. Stop at one that is neither those nor its own. */
static long zeros_of(const char *p, unsigned id, unsigned gen)
{
    static const char none[RECORD];
    static char buf[MOST], own[MOST];
    int fd = open(p, O_RDONLY);
    long size = fd < 0 ? -1 : read(fd, buf, MOST), at, zeros = 0;

    require(size >= 0 && close(fd) == 0, p);
    records(own, id, gen, 0, size);
    for (at = 0; at < size; at += RECORD) {
        if (memcmp(buf + at, none, RECORD) == 0)
            zeros++;
        else if (memcmp(buf + at, own + at, RECORD) != 0)
            fail("%s has other bytes at %ld: %.31s", p, at, buf + at);
    }
    return zeros;
}

/** The disk has refused data of the last file made: go on writing, with that
 * file under the name LOST, whose loss was told once. */
static void go_on(void)
{
    const char *p = path(had + files + 1);
    int fd = open(p, O_RDWR), i;

    require(fd >= 0 && fsync(fd) == 0 && close(fd) == 0, "a second fsync after the loss");
    require(rename(p, LOST) == 0, "a rename after the loss");
    for (i = 0; i < 3; i++)
        require(make_kept(), "a file after the loss");
}

/** Write the bytes of file `id` under the name LOST once more, now that the
 * disk takes them, sync it and tell the host of the file. */
static void lost_again(unsigned id)
{
    static char buf[MOST];
    struct stat st;
    int fd = open(LOST, O_RDWR);

    require(fd >= 0 && fstat(fd, &st) == 0, LOST);
    records(buf, id, 1, 0, (long)st.st_size);
    require(pwrite(fd, buf, (size_t)st.st_size, 0) == st.st_size && fsync(fd) == 0,
            "the lost bytes, written again");
    say("ext2cut: synced f %s %ld %08lx\n", LOST, (long)st.st_size, sum_of(fd, (long)st.st_size));
    require(close(fd) == 0 && zeros_of(LOST, id, 1) == 0, LOST);
}

/** The first file of a volume, `cut.first=` of them, each synced. */
void first_load(void)
{
    long n = opt("cut.first=", 1);

    enter(opt("cut.seed=", 6988), 0);
    require(mkdir(DIR, 0755) == 0, DIR);
    while (n-- > 0)
        require(make_kept(), "a file");
}

/** Stop unless each call that changes the volume is refused. */
static void refused(void)
{
    static char buf[RECORD];
    const char *done = NULL;
    int fd = open(path(1), O_RDWR);

    if (open(DIR "/new", O_CREAT | O_EXCL | O_WRONLY, 0644) >= 0)
        done = "create";
    else if (mkdir(DIR "/newdir", 0755) == 0)
        done = "mkdir";
    else if (unlink(path(1)) == 0)
        done = "unlink";
    else if (rename(path(1), DIR "/moved") == 0)
        done = "rename";
    else if (link(path(1), DIR "/linked") == 0)
        done = "link";
    else if (symlink("a", DIR "/symlink") == 0)
        done = "symlink";
    else if (chmod(path(1), 0600) == 0)
        done = "chmod";
    else if (truncate(path(1), 1) == 0)
        done = "truncate";
    else if (fd >= 0 && pwrite(fd, buf, RECORD, 0) == RECORD && fsync(fd) == 0)
        done = "a write and its fsync";
    if (done != NULL)
        fail("%s was done after the disk had failed", done);
    if (fd >= 0)
        require(close(fd) == 0, "close");
}

/**
 * Make files, each synced, until the disk fails the request `cut.fail=PLACE`
 * after `cut.after=` others and a call tells of it, `cut.files=` at most. From
 * then on no change is taken, every synced file reads as it was, and the
 * volume can be unmounted; mounted again, unless the disk is gone, it has the
 * files too and takes a new one. A disk that is not gone works again as soon
 * as the call has told: what the driver writes then, the host judges.
 *
 * With `data` for PLACE the file alone loses what the disk refused. Changes go
 * on, a file that is written before each of the others and never synced has its
 * last bytes in the next mount, and the one that lost some has zeros for them
 * until they are written again.
 */
void broken_load(void)
{
    long n = opt("cut.files=", 400), i, zeros;
    char place[16];
    const char *then;
    unsigned lost;
    int data;

    argument("cut.fail=", "log", place, sizeof(place));
    then = strcmp(place, "gone") == 0 ? "gone" : "none";
    data = strcmp(place, "data") == 0;
    enter(opt("cut.seed=", 6988), 0);
    require(mkdir(DIR, 0755) == 0 && make_kept(), DIR);
    put_beside(1);
    sync();
    (void)arm(place, opt("cut.after=", 0));
    for (i = 0; i < n; i++) {
        if (data)
            put_beside((unsigned)i + 2);
        if (!make_kept())
            break;
    }
    if (!arm(then, 0))
        fail(i == n ? "the disk failed nothing in %ld files"
                    : "file %ld was refused and the disk has failed nothing",
             i);
    if (i == n)
        fail("no call told of the failure in %ld files", n);
    lost = had + files + 1;
    if (data)
        go_on();
    else
        refused();
    check_kept();
    require(umount(VOLUME) == 0, "unmount the volume after the failure");
    (void)arm(then, 0);
    if (strcmp(place, "gone") == 0) {
        say("ext2cut: did gone %u\n", files);
        say("ext2cut: unmounted\n");
        reboot(RB_POWER_OFF);
    }
    require(mount_volume("/dev/disk0", 0) == 0, "mount the volume again");
    check_kept();
    if (data) {
        require(zeros_of(path(BESIDE), BESIDE, (unsigned)i + 2) == 0, "the file nobody synced");
        zeros = zeros_of(LOST, lost, 1);
        if (zeros == 0)
            fail("void: the file that lost bytes has all");
        say("ext2cut: did lose %ld\n", zeros);
        lost_again(lost);
    }
    /* The refused file's name may be there. */
    had++;
    require(unlink(path(had + files)) == 0 || errno == ENOENT, path(had + files));
    had += files;
    files = 0;
    require(make_kept(), "a file after the failure");
    say("ext2cut: did whole %u\n", had);
}

/**
 * Mount the volume, whose journal may be one to replay, and fail one request
 * after the other on the way: a mount that met a failure is refused, and the
 * one that met none has everything. Then the same for its ends: an unmount,
 * and a remount to read-only before one. After each the next mount must have
 * every file that was synced. The volume, on which `cut.have=` files stand,
 * is left mounted.
 */
void mounts_load(void)
{
    long k, way, met = 0;
    int rc, fell;

    enter(opt("cut.seed=", 6988), 0);
    had = (unsigned)opt("cut.have=", 0);
    for (k = 0;; k++) {
        (void)arm("any", k);
        rc = mount_volume("/dev/disk0", 0);
        fell = arm("none", 0);
        if (!fell)
            break;
        if (rc == 0)
            fail("a mount that met a failure at its request %ld was not refused", k);
        met++;
    }
    require(rc == 0, "mount the volume");
    say("ext2cut: did mounts %ld\n", met);
    require(mkdir(DIR, 0755) == 0 || errno == EEXIST, DIR);
    for (way = 0; way < 2; way++) {
        for (k = 0, fell = 1; fell; k++) {
            require(make_kept(), "a file");
            (void)arm("any", k);
            rc = way ? mount(NULL, VOLUME, NULL, MS_REMOUNT | MS_RDONLY, NULL) : 0;
            require(umount(VOLUME) == 0, "unmount the volume");
            fell = arm("none", 0);
            if (!fell)
                require(rc == 0, "make the volume read-only");
            require(mount_volume("/dev/disk0", 0) == 0, "mount the volume again");
            check_kept();
        }
        say("ext2cut: did ends %ld %ld\n", way, k - 1);
    }
}

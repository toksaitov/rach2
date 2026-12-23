/* A guest init checking ordinary watched-file I/O and statx mount roots. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define WORKERS 4
#define ROUNDS 500000
#define MOUNT_ROOT 0x2000u

/** Check the events of one open, read and close of a watched directory's file. */
static int events(int fd, int wd)
{
    union {
        struct inotify_event align;
        char bytes[256];
    } buf;
    const uint32_t masks[] = {IN_OPEN, IN_ACCESS, IN_CLOSE_NOWRITE};
    ssize_t n = read(fd, buf.bytes, sizeof(buf.bytes));
    size_t pos = 0, i;

    for (i = 0; i < sizeof(masks) / sizeof(masks[0]); i++) {
        const struct inotify_event *ev;

        if (n < 0 || (size_t)n - pos < sizeof(*ev)) {
            return -1;
        }
        ev = (const struct inotify_event *)(buf.bytes + pos);
        if (ev->len > (size_t)n - pos - sizeof(*ev) || ev->wd != wd ||
            ev->mask != masks[i] || ev->len < 5 || memcmp(ev->name, "file", 5) != 0) {
            return -1;
        }
        pos += sizeof(*ev) + ev->len;
    }
    return pos == (size_t)n ? 0 : -1;
}

/** Read a private file and drain its directory's queue once per open. */
static void *worker(void *arg)
{
    unsigned id = (unsigned)(uintptr_t)arg, i;
    char dir[64], path[80], byte;
    int fd = -1, in = -1, wd, rc = 1;

    snprintf(dir, sizeof(dir), "/mnt/worker%u", id);
    snprintf(path, sizeof(path), "%s/file", dir);
    if (mkdir(dir, 0700) != 0) {
        goto done;
    }
    fd = open(path, O_CREAT | O_WRONLY, 0600);
    if (fd < 0 || write(fd, "a", 1) != 1 || close(fd) != 0) {
        goto done;
    }
    fd = -1;
    in = inotify_init1(IN_NONBLOCK);
    if (in < 0) {
        goto done;
    }
    wd = inotify_add_watch(in, dir, IN_OPEN | IN_ACCESS | IN_CLOSE_NOWRITE);
    if (wd < 0) {
        goto done;
    }
    for (i = 0; i < ROUNDS; i++) {
        fd = open(path, O_RDONLY);
        if (fd < 0 || read(fd, &byte, 1) != 1 || byte != 'a' || close(fd) != 0) {
            goto done;
        }
        fd = -1;
        if (events(in, wd) != 0) {
            printf("watch: worker %u failed at round %u\n", id, i);
            goto done;
        }
        if ((i + 1) % 25000 == 0) {
            printf("watch: worker %u: %u rounds\n", id, i + 1);
        }
    }
    rc = 0;
done:
    if (fd >= 0) {
        close(fd);
    }
    if (in >= 0) {
        close(in);
    }
    unlink(path);
    rmdir(dir);
    return (void *)(uintptr_t)rc;
}

/** Compare statx of a file bind mount by path and by open descriptor. */
static int bound_file(void)
{
    const char *path = "/mnt/version";
    struct statx by_path, by_fd;
    int fd = creat(path, 0600), rc = 1;

    if (fd < 0) {
        return 1;
    }
    close(fd);
    if (mount("/proc/version", path, NULL, MS_BIND, NULL) != 0) {
        perror("statx: bind");
        goto done;
    }
    fd = open(path, O_RDONLY);
    if (fd >= 0 && syscall(SYS_statx, AT_FDCWD, path, 0, STATX_BASIC_STATS, &by_path) == 0 &&
        syscall(SYS_statx, fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &by_fd) == 0) {
        printf("statx: mount-root by path %d, by fd %d\n",
               !!(by_path.stx_attributes & MOUNT_ROOT), !!(by_fd.stx_attributes & MOUNT_ROOT));
        rc = !(by_path.stx_attributes & by_fd.stx_attributes & MOUNT_ROOT);
    }
    if (fd >= 0) {
        close(fd);
    }
    umount(path);
done:
    unlink(path);
    return rc;
}

/** Run both checks on the guest's disposable ext2 disk and power off. */
int main(void)
{
    pthread_t threads[WORKERS];
    unsigned i, made = 0;
    int failed = 0;
    void *result;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (mount("/dev/disk0", "/mnt", "ext2", MS_NOATIME, NULL) != 0) {
        perror("watch: mount");
        failed = 1;
        goto end;
    }
    failed |= bound_file();
    for (i = 0; i < WORKERS; i++) {
        if (pthread_create(&threads[i], NULL, worker, (void *)(uintptr_t)i) != 0) {
            failed = 1;
            break;
        }
        made++;
    }
    for (i = 0; i < made; i++) {
        if (pthread_join(threads[i], &result) != 0 || result != NULL) {
            failed = 1;
        }
    }
    if (umount("/mnt") != 0) {
        failed = 1;
    }
end:
    printf("LOCK HOLDERS CHECK %s\n", failed ? "FAIL" : "OK");
    sync();
    reboot(RB_POWER_OFF);
    return failed;
}

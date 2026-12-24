/* Check held directory names and ordinary file opens in a fresh guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

struct worker {
    char base[80];
    int failed;
};

/** Check that a descriptor and a path name the same file. */
static int same_file(int fd, const char *path)
{
    struct stat a, b;

    return fstat(fd, &a) == 0 && stat(path, &b) == 0 && a.st_dev == b.st_dev &&
           a.st_ino == b.st_ino;
}

/** Create and remove one tree, checking the directory before and after a rename. */
static void *check_tree(void *arg)
{
    struct worker *w = arg;
    char a[128], b[128], oldfile[160], newfile[160];
    int dir = -1, file = -1, bydir = -1;
    int i, moved = 0;

    snprintf(a, sizeof(a), "%s/a", w->base);
    snprintf(b, sizeof(b), "%s/b", w->base);
    snprintf(oldfile, sizeof(oldfile), "%s/file", a);
    snprintf(newfile, sizeof(newfile), "%s/file", b);
    if (mkdir(w->base, 0700) || mkdir(a, 0700)) {
        goto fail;
    }
    file = open(oldfile, O_CREAT | O_RDWR | O_EXCL, 0600);
    dir = open(a, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (file < 0 || dir < 0 || !same_file(file, oldfile)) {
        goto fail;
    }
    for (i = 0; i < 32; i++) {
        const char *path = moved ? newfile : oldfile;

        bydir = openat(dir, "file", O_RDONLY | O_CLOEXEC);
        if (bydir < 0 || !same_file(bydir, path)) {
            goto fail;
        }
        if (close(bydir)) {
            goto fail;
        }
        bydir = -1;
        if (rename(moved ? b : a, moved ? a : b)) {
            goto fail;
        }
        moved = !moved;
    }
    goto out;
fail:
    fprintf(stderr, "steam-join: %s: tree check failed: %s\n", w->base, strerror(errno));
    w->failed = 1;
out:
    if (bydir >= 0) {
        close(bydir);
    }
    if (file >= 0) {
        close(file);
    }
    if (dir >= 0) {
        close(dir);
    }
    unlink(moved ? newfile : oldfile);
    rmdir(moved ? b : a);
    rmdir(w->base);
    return NULL;
}

/** Check that an open through a symbolic link reports its target's name. */
static int check_watch(void)
{
    char buf[512];
    const struct inotify_event *ev = (const struct inotify_event *)buf;
    int fd = -1, watch = -1, rc = 1;
    ssize_t n;

    if (mkdir("/join-watch", 0700)) {
        return 1;
    }
    fd = open("/join-watch/file", O_CREAT | O_WRONLY, 0600);
    if (fd < 0 || close(fd)) {
        goto out;
    }
    fd = -1;
    if (symlink("/join-watch/file", "/join-link")) {
        goto out;
    }
    watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch < 0 || inotify_add_watch(watch, "/join-watch", (IN_OPEN | IN_CLOSE_NOWRITE)) < 0) {
        goto out;
    }
    fd = open("/join-link", O_RDONLY);
    if (fd < 0) {
        goto out;
    }
    n = read(watch, buf, sizeof(buf));
    if (n >= (ssize_t)sizeof(*ev) && (ev->mask & IN_OPEN) && ev->len &&
        n >= (ssize_t)(sizeof(*ev) + ev->len) && strcmp(ev->name, "file") == 0) {
        if (rename("/join-watch/file", "/join-watch/renamed")) {
            goto out;
        }
        rc = close(fd) != 0;
        fd = -1;
        if (rc) {
            goto out;
        }
        rc = 1;
        n = read(watch, buf, sizeof(buf));
        if (n >= (ssize_t)sizeof(*ev) && (ev->mask & IN_CLOSE_NOWRITE) && ev->len &&
            n >= (ssize_t)(sizeof(*ev) + ev->len)) {
            printf("steam-join: close event: %s\n", ev->name);
            rc = strcmp(ev->name, "renamed") != 0;
        }
    }
out:
    if (fd >= 0) {
        close(fd);
    }
    if (watch >= 0) {
        close(watch);
    }
    unlink("/join-link");
    unlink("/join-watch/file");
    unlink("/join-watch/renamed");
    rmdir("/join-watch");
    if (rc) {
        fprintf(stderr, "steam-join: watch check failed\n");
    }
    return rc;
}

/** Run four workers on independent trees, then stop the guest. */
int main(void)
{
    struct worker workers[4] = {0};
    pthread_t threads[4];
    int i, count = 0, failed = 0;

    if (mount("tmpfs", "/tmp", "tmpfs", 0, "size=16m")) {
        perror("steam-join: mount tmpfs");
        failed = 1;
    } else {
        for (i = 0; i < 4; i++) {
            snprintf(workers[i].base, sizeof(workers[i].base), "%s/join-%d", i < 2 ? "" : "/tmp", i);
            if (pthread_create(&threads[i], NULL, check_tree, &workers[i])) {
                failed = 1;
                break;
            }
            count++;
        }
        for (i = 0; i < count; i++) {
            pthread_join(threads[i], NULL);
            failed |= workers[i].failed;
        }
        if (!failed) {
            puts("steam-join: tree checks passed");
        }
        failed |= umount("/tmp") != 0;
    }
    failed |= check_watch();
    printf("STEAM JOIN %s\n", failed ? "FAIL" : "OK");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return failed;
}

/**
 * heldcopy.c: show which holds on another namespace's copy of a mount refuse
 * the unmount of the mount itself.
 *
 * One process mounts a tmpfs on a shared mount. A child copies the mount
 * namespace, makes its mounts peers, slaves or private ones of the first's,
 * and opens a descriptor on its own copy of the tmpfs or none. The first,
 * which holds nothing, then unmounts the tmpfs. Each row prints what the
 * unmount answered, so that the output on Rach2 can be compared with
 * Linux's. The last row unmounts with MNT_DETACH.
 *
 * It takes no argument and must run as root or, on Linux, as a user who may
 * make a user namespace. It works in a namespace of its own on a tmpfs at
 * /tmp. Status 0 when the table is printed, 2 when a step before an unmount
 * failed.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define TOP "/tmp/shared"
#define AT  TOP "/at"

/** End the program, or the child, with the failed step `what`. */
static void die(const char *what)
{
    fprintf(stderr, "heldcopy: %s: %s\n", what, strerror(errno));
    _exit(2);
}

/** Write `text` to the file `path`. */
static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, text, strlen(text)) < 0) {
        die(path);
    }
    close(fd);
}

/** The child: copy the namespace, give the copy the propagation `type`, 0
 * for a peer, open its copy of AT when `hold` is set, write a byte to
 * `ready` and end when `go` is closed. */
static void copy_held(unsigned long type, int hold, int ready, int go)
{
    char c;

    if (unshare(CLONE_NEWNS) != 0 ||
        (type && mount(NULL, "/", NULL, MS_REC | type, NULL) != 0) ||
        (hold && open(AT, O_PATH) < 0) || write(ready, "x", 1) != 1 || read(go, &c, 1) != 0) {
        die("copy");
    }
    _exit(0);
}

/** Print the row `name`: the answer to an unmount of AT with `flags` beside
 * a child of `copy_held`. */
static void row(const char *name, unsigned long type, int hold, int flags)
{
    int ready[2], go[2], rc;
    pid_t pid;
    char c;

    if (mount("tmpfs", AT, "tmpfs", 0, "") != 0 || pipe(ready) != 0 || pipe(go) != 0) {
        die("mount");
    }
    pid = fork();
    if (pid == 0) {
        close(ready[0]);
        close(go[1]);
        copy_held(type, hold, ready[1], go[0]);
    }
    close(ready[1]);
    close(go[0]);
    if (pid < 0 || read(ready[0], &c, 1) != 1) {
        die("child");
    }
    rc = umount2(AT, flags);
    printf("%-22s %s\n", name, rc == 0 ? "unmounted" : errno == EBUSY ? "EBUSY" : strerror(errno));
    close(go[1]);
    close(ready[0]);
    waitpid(pid, NULL, 0);
    if (rc != 0 && umount2(AT, 0) != 0) {
        die("unmount after the copy's end");
    }
}

int main(void)
{
    unsigned uid = geteuid(), gid = getegid();
    char map[32];

    setvbuf(stdout, NULL, _IONBF, 0);
    if (unshare(uid ? CLONE_NEWUSER | CLONE_NEWNS : CLONE_NEWNS) != 0) {
        die("unshare");
    }
    if (uid) {
        put("/proc/self/setgroups", "deny");
        snprintf(map, sizeof(map), "0 %u 1", uid);
        put("/proc/self/uid_map", map);
        snprintf(map, sizeof(map), "0 %u 1", gid);
        put("/proc/self/gid_map", map);
    }
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0 ||
        mount("tmpfs", "/tmp", "tmpfs", 0, "") != 0 || mkdir(TOP, 0755) != 0 ||
        mount("tmpfs", TOP, "tmpfs", 0, "") != 0 ||
        mount(NULL, TOP, NULL, MS_SHARED, NULL) != 0 || mkdir(AT, 0755) != 0) {
        die("setup");
    }
    row("peer", 0, 0, 0);
    row("slave", MS_SLAVE, 0, 0);
    row("peer, held", 0, 1, 0);
    row("slave, held", MS_SLAVE, 1, 0);
    row("private, held", MS_PRIVATE, 1, 0);
    row("slave, held, detach", MS_SLAVE, 1, MNT_DETACH);
    printf("heldcopy: end\n");
    return 0;
}

/*
 * driverrace.c: forced races of virtiofs and of the drivers of PCI functions,
 * as a guest's init: one share mounted by several threads, two shares brought
 * up at once, a share unbound while it is read, while it is mounted and while
 * the other is read, one
 * function bound by several threads, and one bound while its card comes and
 * goes (hotplug.py). guest.sh gives it the shares `share0` and `share1` at
 * 00:10.0 and 00:11.0 with SHARES=2, and BARE a function no driver serves.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <sys/statfs.h>

#define DRIVERS "/sys/bus/pci/drivers/"
#define PCI     DRIVERS "virtio-pci"
#define SHARE0  "0000:00:10.0"
#define SHARE1  "0000:00:11.0"
#define BARE    "0000:00:12.0"
#define PLUGGED "0000:00:13.0"

/* The virtio devices in a directory, or -1. */
static int devices_in(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;
    int n = 0;
    if (!d) return -1;
    while ((e = readdir(d))) n += strncmp(e->d_name, "virtio", 6) == 0;
    closedir(d);
    return n;
}
/* Whether an open of a share that has gone is refused so. */
static int refused(const char *path)
{
    int fd = open(path, O_RDONLY);
    if (fd >= 0) close(fd);
    return fd < 0 && errno == ENOTCONN;
}
/* A write of `text` to the file `path`: 0 or the error. */
static int tell(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC), rc;
    if (fd < 0) return errno;
    rc = write(fd, text, strlen(text)) == (ssize_t)strlen(text) ? 0 : errno;
    close(fd);
    return rc;
}
/* A write to the file `what` of virtio-pci: 0 or the error. */
static int driver(const char *what, const char *function)
{
    char path[80];
    snprintf(path, sizeof(path), PCI "/%s", what);
    return tell(path, function);
}

/* ---- one share mounted by four threads: one has it, the others -EBUSY */

static void mounts_thread(int me)
{
    char at[16];
    int i, rc;
    pin(me % 3);
    snprintf(at, sizeof(at), "/mnt/d%d", me);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 3);
        rc = mount("share0", at, "virtiofs", 0, NULL);
        if (rc == 0) __sync_fetch_and_add(&sh->at[0], 1);
        else if (errno != EBUSY) bad("mount of one share", errno, i);
        meet(THREADS, i * 3 + 1);
        if (me == 0) { if (sh->at[0] != 1) bad("mounts of one share", sh->at[0], i); sh->at[0] = 0; }
        if (rc == 0 && access(at, F_OK) != 0) bad("access to a share", errno, i);
        if (rc == 0 && umount(at) != 0) bad("umount of a share", errno, i);
        meet(THREADS, i * 3 + 2);
    }
}
static void mounts_child(void) { alarm(25); crew(mounts_thread); }
static void mounts(void) { apart(mounts_child, 0); }

/* ---- two shares brought up at once, each read, both let go of */

static void both_thread(int me)
{
    static const char *const tag[2] = {"share0", "share1"};
    char at[16], file[32], text[16];
    int i;
    pin(me % 3);
    snprintf(at, sizeof(at), "/mnt/d%d", me);
    snprintf(file, sizeof(file), "/mnt/d%d/file", me);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 2);
        if (me > 1) { meet(THREADS, i * 2 + 1); continue; }
        if (mount(tag[me], at, "virtiofs", 0, NULL) != 0) bad("mount of two shares", errno, i);
        else {
            if (slurp(file, text, sizeof(text)) != 7 || strncmp(text, tag[me], 6) != 0) bad("text of a share", me, i);
            if (umount(at) != 0) bad("umount of two shares", errno, i);
        }
        meet(THREADS, i * 2 + 1);
    }
}
static void both_child(void) { alarm(40); crew(both_thread); }
static void both(void) { apart(both_child, 0); }

/* ---- a share unbound while three threads read it */

static void reads_thread(int me)
{
    char text[16];
    int i, fd, k, n;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        if (me == 0 && mount("share0", "/mnt/d0", "virtiofs", 0, NULL) != 0) bad("mount before an unbind", errno, i);
        meet(THREADS, i * 3);
        if (me == 0) {
            spin(i % 64 * 300);
            if ((k = driver("unbind", SHARE0)) != 0) bad("unbind under reads", k, i);
        } else {
            for (k = 0; k < 400; k++) {
                errno = 0;
                if ((fd = open("/mnt/d0/file", O_RDONLY)) < 0) { if (errno != ENOTCONN && errno != ECONNABORTED) bad("open under an unbind", errno, i); break; }
                n = pread(fd, text, 7, 0);
                if (n != 7 && errno != ENOTCONN && errno != ECONNABORTED) bad("read under an unbind", n, i);
                close(fd);
                if (n != 7) break;
            }
        }
        meet(THREADS, i * 3 + 1);
        if (me == 0) {
            if (!refused("/mnt/d0/file")) bad("a share after its unbind", errno, i);
            if (umount("/mnt/d0") != 0) bad("umount after an unbind", errno, i);
            if ((k = driver("bind", SHARE0)) != 0) bad("bind of a share", k, i);
        }
        meet(THREADS, i * 3 + 2);
    }
}
static void reads_child(void) { alarm(25); crew(reads_thread); }
static void reads(void) { apart(reads_child, 0); }

/* ---- a share unbound while it is mounted */

static void late_thread(int me)
{
    int i, k;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 2);
        if (me == 0) {
            usleep(i % 32 * 500);
            if ((k = driver("unbind", SHARE0)) != 0) bad("unbind beside a mount", k, i);
        } else if (me == 1) {
            k = mount("share0", "/mnt/d1", "virtiofs", 0, NULL) == 0 ? 0 : errno;
            if (k != 0 && k != EINVAL && k != ENOTCONN && k != ECONNABORTED) bad("mount beside an unbind", k, i);
            sh->at[1] = k;
        }
        meet(THREADS, i * 2 + 1);
        if (me != 1) continue;
        if (sh->at[1] == 0) {
            if (!refused("/mnt/d1/file")) bad("a mount that an unbind met", errno, i);
            if (umount("/mnt/d1") != 0) bad("umount of what an unbind met", errno, i);
        }
        if ((k = driver("bind", SHARE0)) != 0) bad("bind after a mount", k, i);
    }
}
static void late_child(void) { alarm(25); crew(late_thread); }
static void late(void) { apart(late_child, 0); }

/* ---- a share that is not mounted unbound and bound, while reads of the other
 * have the worker walk both */

static void walks_thread(int me)
{
    char text[16];
    int i, k;
    pin(me % 3);
    if (me == 0 && mount("share1", "/mnt/d1", "virtiofs", 0, NULL) != 0) bad("mount beside unbinds", errno, 0);
    meet(THREADS, 0);
    for (i = 0; i < rounds; i++) {
        if (me == 0) {
            if ((k = driver("unbind", SHARE0)) != 0) bad("unbind beside reads", k, i);
            if ((k = driver("bind", SHARE0)) != 0) bad("bind beside reads", k, i);
        } else {
            for (k = 0; k < 3; k++) if (slurp("/mnt/d1/file", text, sizeof(text)) != 7) bad("read beside unbinds", errno, i);
        }
    }
    meet(THREADS, 1);
    if (me == 0 && umount("/mnt/d1") != 0) bad("umount beside unbinds", errno, 0);
}
static void walks_child(void) { alarm(25); crew(walks_thread); }
static void walks(void) { apart(walks_child, 0); }

/* ---- one function bound, then unbound, by four threads */

static void binds_thread(int me)
{
    int i, k;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 4);
        k = driver("unbind", BARE);
        if (k == 0) __sync_fetch_and_add(&sh->at[0], 1);
        else if (k != ENODEV) bad("unbind of one function", k, i);
        meet(THREADS, i * 4 + 1);
        if (me == 0) {
            if (sh->at[0] != 1 || devices_in("/sys/bus/pci/devices/" BARE) != 0) bad("unbinds of one function", sh->at[0], devices_in("/sys/bus/pci/devices/" BARE));
            sh->at[0] = 0;
        }
        meet(THREADS, i * 4 + 2);
        k = driver("bind", BARE);
        if (k == 0) __sync_fetch_and_add(&sh->at[1], 1);
        else if (k != EBUSY) bad("bind of one function", k, i);
        meet(THREADS, i * 4 + 3);
        if (me == 0) {
            if (sh->at[1] != 1 || devices_in("/sys/bus/pci/devices/" BARE) != 1) bad("binds of one function", sh->at[1], devices_in("/sys/bus/pci/devices/" BARE));
            sh->at[1] = 0;
        }
    }
}
static void binds_child(void) { alarm(25); crew(binds_thread); }
static void binds(void) { apart(binds_child, 0); }

/* ---- a network card of each kind given up and taken back by two threads, when
 * the guest has them at 00:14.0 and 00:15.0 */

static void nets_thread(int me)
{
    static const char *const at[2][2] = {{DRIVERS "e1000/unbind", DRIVERS "e1000/bind"}, {PCI "/unbind", PCI "/bind"}};
    static const char *const function[2] = {"0000:00:14.0", "0000:00:15.0"};
    int i, k;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 2);
        k = tell(at[me & 1][0], function[me & 1]);
        if (k != 0 && k != ENODEV) bad("unbind of a card", k, me);
        meet(THREADS, i * 2 + 1);
        k = tell(at[me & 1][1], function[me & 1]);
        if (k != 0 && k != (me & 1 ? EBUSY : ENODEV)) bad("bind of a network card", k, me);
    }
}
static void nets(void)
{
    if (access("/sys/bus/pci/devices/0000:00:14.0", F_OK) != 0) return;
    crew(nets_thread);
    if (access("/sys/bus/pci/devices/0000:00:14.0/driver", F_OK) != 0 || access("/sys/bus/pci/devices/0000:00:15.0/driver", F_OK) != 0) bad("a card without its driver", 0, 0);
}

/* ---- one function wanted by virtio-pci and by vfio-pci, on a guest with an
 * IOMMU: after each round it has one driver, and it says which */

static void owners_thread(int me)
{
    static const char *const file[4] = {PCI "/unbind", DRIVERS "vfio-pci/unbind", "/sys/bus/pci/drivers_probe", "/sys/bus/pci/drivers_probe"};
    char to[80], *of;
    int i, k, n;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 3);
        if (me == 0) k = tell("/sys/bus/pci/devices/" BARE "/driver_override", i & 1 ? "vfio-pci" : "\n");
        meet(THREADS, i * 3 + 1);
        k = tell(file[me], BARE);
        if (k != 0 && (me > 1 || k != ENODEV)) bad("one function of two drivers", k, me);
        if (me > 1) tell(file[me], BARE);
        meet(THREADS, i * 3 + 2);
        if (me != 0) continue;
        tell(file[2], BARE);
        n = readlink("/sys/bus/pci/devices/" BARE "/driver", to, sizeof(to) - 1);
        to[n < 0 ? 0 : n] = 0;
        of = strrchr(to, '/');
        k = !of ? 0 : strcmp(of, "/virtio-pci") == 0 ? 1 : strcmp(of, "/vfio-pci") == 0 ? 2 : 3;
        if (k == 0 || k == 3 || (k == 1) != (access(PCI "/" BARE, F_OK) == 0) || (k == 2) != (access(DRIVERS "vfio-pci/" BARE, F_OK) == 0) ||
            devices_in("/sys/bus/pci/devices/" BARE) != (k == 1)) bad("the driver of a function", k, i);
        sh->at[k]++;
    }
}
static void owners(void)
{
    if (access("/sys/bus/pci/devices/" BARE "/driver_override", F_OK) != 0) return;
    crew(owners_thread);
    printf("driverrace: owners: virtio-pci %ld, vfio-pci %ld\n", sh->at[1], sh->at[2]);
    if (!sh->at[1] || !sh->at[2]) bad("one driver alone", sh->at[1], sh->at[2]);
}

/* ---- a function bound and unbound while its card comes and goes: once it has
 * gone, nothing of it is left */

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void cards_thread(int me)
{
    long end = now_ms() + rounds * 20, seen = 0;
    int k, i;
    pin(me % 3);
    for (i = 0; now_ms() < end; i++) {
        if (me == 3) {
            if (access("/sys/bus/pci/devices/" PLUGGED, F_OK) != 0) {
                usleep(300);
                if (access(PCI "/" PLUGGED "/vendor", F_OK) == 0 && access("/sys/bus/pci/devices/" PLUGGED, F_OK) != 0) bad("a card that has gone", 0, i);
            } else seen++;
            continue;
        }
        k = driver(i + me & 1 ? "unbind" : "bind", PLUGGED);
        if (k == 0) sh->at[me]++;
        if (k != 0 && k != ENODEV && k != EBUSY) bad("bind of a card", k, i);
    }
    if (me == 3) printf("driverrace: cards: seen %ld times\n", seen);
}
static void cards(void)
{
    int devices = devices_in("/sys/bus/virtio/devices"), i;
    crew(cards_thread);
    printf("driverrace: cards: %ld binds and unbinds\n", sh->at[0] + sh->at[1] + sh->at[2]);
    if (sh->at[0] + sh->at[1] + sh->at[2] == 0) bad("no card came", 0, 0);
    /* The count falls back when the card is out. */
    for (i = 0; i < 3000 && (access("/sys/bus/pci/devices/" PLUGGED, F_OK) == 0 || devices_in("/sys/bus/virtio/devices") > devices); i++) usleep(1000);
    if (i == 3000) bad("devices left by the cards", devices_in("/sys/bus/virtio/devices"), devices);
}

static const struct row rows[] = {{"mounts", mounts}, {"both", both}, {"reads", reads}, {"late", late}, {"walks", walks}, {"binds", binds}, {"nets", nets}, {"owners", owners}, {"cards", cards}};
/* Run again from a tmpfs, so that nothing walks the KRFFS root, for which a
 * mount takes the big lock and which driveroff.py lets it pass over. */
static void leave_root(void)
{
    static char text[1 << 16];
    int in = open("/sbin/init", O_RDONLY), out, n;
    mount("root", "/mnt", "tmpfs", 0, NULL);
    mkdir("/mnt/old", 0755); mkdir("/mnt/mnt", 0755); mkdir("/mnt/tmp", 01777);
    out = open("/mnt/init", O_WRONLY | O_CREAT, 0755);
    while ((n = read(in, text, sizeof(text))) > 0) write(out, text, n);
    close(in); close(out);
    if (syscall(SYS_pivot_root, "/mnt", "/mnt/old") != 0 || chdir("/") != 0) bad("pivot_root", 0, 0);
    execl("/init", "init", "again", NULL);
}
int main(int argc, char **argv)
{
    static struct shared early;
    char at[16];
    int i;
    crew_name = "driverrace"; sh = &early;
    if (argc < 2 || strcmp(argv[1], "again") != 0) leave_root();
    if (umount2("/old", MNT_DETACH) != 0) bad("umount of the root", 0, 0);
    mount("mnt", "/mnt", "tmpfs", 0, NULL);
    for (i = 0; i < THREADS; i++) { snprintf(at, sizeof(at), "/mnt/d%d", i); mkdir(at, 0755); }
    return crew_main("driverrace", rows, sizeof(rows) / sizeof(rows[0]));
}

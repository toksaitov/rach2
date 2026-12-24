/*
 * start: the holds of the big lock while QEMU starts a Debian guest under
 * Rach2's KVM, while the guest works, and at its end; once with a tap, once
 * with a tap and vhost-net, and once with a PCI function given to it through
 * VFIO.
 *
 * Run as init by guest.py on a root with QEMU, the guest's kernel and its two
 * initramfs, whose /init is load-init. Prints debugfs's bkl/calls at each
 * change of phase, its rows with holds, the live objects of KVM and VFIO before
 * and after each guest, and powers off.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TUNSETIFF     0x400454ca
#define TUNSETPERSIST 0x400454cb
#define NIC           "0000:01:00.0"
#define ROWS          4096

static char text[1 << 19];
static int calls = -1;

struct row {
    char kind[16], number[24], name[24];
    unsigned long count, holds, us;
};
static struct row rows[ROWS];

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int by_holds(const void *a, const void *b)
{
    const struct row *x = a, *y = b;

    return x->holds < y->holds ? 1 : x->holds > y->holds ? -1 : 0;
}

/* Print the rows of bkl/calls with holds since the last call, and zero it. */
static void phase(const char *name, double took)
{
    ssize_t got = pread(calls, text, sizeof(text) - 1, 0);
    unsigned long wall, wait, holds = 0, us = 0, kvm = 0, kvm_calls = 0, vfio = 0, vfio_calls = 0;
    int n = 0, i;
    char *at;

    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at && n < ROWS; at = strtok(NULL, "\n")) {
        struct row *r = &rows[n];

        r->name[0] = 0;
        if (sscanf(at, "%15s %23s %lu %lu %lu %lu %lu %23s", r->kind, r->number, &r->count, &wall,
                   &r->holds, &r->us, &wait, r->name) < 7) {
            continue;
        }
        if (strcmp(r->kind, "ioctl") == 0) {
            unsigned long req = strtoul(r->number, NULL, 0);

            /* An ioctl's holds are counted in its system call's row too. */
            if (((req >> 8) & 0xff) == 0xae) {
                kvm += r->holds;
                kvm_calls += r->count;
            } else if (((req >> 8) & 0xff) == 0x3b) {
                vfio += r->holds;
                vfio_calls += r->count;
            }
        } else {
            holds += r->holds;
            us += r->us;
        }
        n++;
    }
    printf("start: %-26s %6.1f s %8lu holds %8lu us; KVM's ioctls %lu, %lu holds; VFIO's %lu, %lu holds\n",
           name, took, holds, us, kvm_calls, kvm, vfio_calls, vfio);
    qsort(rows, (size_t)n, sizeof(rows[0]), by_holds);
    for (i = 0; i < n && i < 28 && rows[i].holds; i++) {
        printf("start:   %s %s %s calls %lu holds %lu us %lu\n", rows[i].kind, rows[i].number,
               rows[i].name, rows[i].count, rows[i].holds, rows[i].us);
    }
    if (write(calls, "0", 1) < 0) {
        printf("start: bkl/calls: %s\n", strerror(errno));
    }
}

static void put(const char *path, const char *what)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, what, strlen(what)) < 0) {
        printf("start: %s: %s: %s\n", path, what, strerror(errno));
    }
    close(fd);
}

static void live(const char *when)
{
    FILE *f = fopen("/proc/stat", "r");
    char line[256];

    printf("start: live %s:", when);
    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, "vfio_", 5) == 0 || strncmp(line, "kvm_vms", 7) == 0 ||
            strncmp(line, "kvm_vcpus", 9) == 0 || strncmp(line, "kvm_slots", 9) == 0 ||
            strncmp(line, "kvm_run_m", 9) == 0 || strncmp(line, "kvm_tdp_pages", 13) == 0 ||
            strncmp(line, "msi_vectors_free", 16) == 0 || strncmp(line, "iommu_", 6) == 0) {
            line[strcspn(line, "\n")] = 0;
            printf(" %s", line);
        }
    }
    printf("\n");
    if (f) {
        fclose(f);
    }
}

static void tap(void)
{
    int fd = open("/dev/net/tun", O_RDWR), s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq r;
    struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;

    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "tap0");
    r.ifr_flags = 0x5002; /* IFF_TAP | IFF_NO_PI | IFF_VNET_HDR */
    if (ioctl(fd, TUNSETIFF, &r) != 0 || ioctl(fd, TUNSETPERSIST, 1) != 0) {
        printf("start: tap0: %s\n", strerror(errno));
    }
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = inet_addr("10.77.0.2");
    if (ioctl(s, SIOCSIFADDR, &r) != 0) {
        printf("start: address: %s\n", strerror(errno));
    }
    a->sin_addr.s_addr = inet_addr("255.255.255.0");
    (void)ioctl(s, SIOCSIFNETMASK, &r);
    r.ifr_flags = IFF_UP | IFF_RUNNING;
    if (ioctl(s, SIOCSIFFLAGS, &r) != 0) {
        printf("start: up: %s\n", strerror(errno));
    }
    close(s);
    close(fd);
}

/* Run QEMU with `argv` and print its lines; the phases change at load-init's. */
static void guest(const char *what, char *const argv[])
{
    static char line[4096];
    char name[64];
    int p[2], st;
    double t = now();
    pid_t pid;
    FILE *f;

    printf("start: == %s\n", what);
    live("before");
    fflush(stdout);
    (void)!write(calls, "0", 1);
    (void)!pipe(p);
    pid = fork();
    if (pid == 0) {
        dup2(open("/dev/null", O_RDONLY), 0);
        dup2(p[1], 1);
        dup2(p[1], 2);
        close(p[0]);
        close(p[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(p[1]);
    f = fdopen(p[0], "r");
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strstr(line, "GUEST LOAD START")) {
            snprintf(name, sizeof(name), "%s, start", what);
            phase(name, now() - t);
            t = now();
        } else if (strstr(line, "GUEST LOAD END")) {
            snprintf(name, sizeof(name), "%s, load", what);
            phase(name, now() - t);
            t = now();
        }
        printf("guest: %s\n", line);
    }
    fclose(f);
    waitpid(pid, &st, 0);
    snprintf(name, sizeof(name), "%s, end", what);
    phase(name, now() - t);
    printf("start: %s: qemu ended with 0x%x\n", what, (unsigned)st);
    live("after");
    fflush(stdout);
}

static char *const tapped[] = {
    "/qemu/bin/qemu-system-x86_64", "-nodefaults", "-no-reboot", "-display", "none", "-accel",
    "kvm", "-cpu", "host", "-m", "256", "-smp", "2", "-kernel", "/vmlinuz", "-initrd",
    "/load.initrd", "-append",
    "console=ttyS0 panic=-1 no_timer_check quiet guestnet=10.77.0.1:10.77.0.2 load=8", "-serial",
    "stdio", "-netdev", "tap,id=n,ifname=tap0,script=no,downscript=no", "-device",
    "virtio-net-pci,netdev=n", NULL};

/* The assign suite's QEMU has no vhost-net; the host's own has. */
static char *const vhost[] = {
    "/usr/bin/qemu-system-x86_64", "-nodefaults", "-no-reboot", "-display", "none", "-accel",
    "kvm", "-cpu", "host", "-m", "256", "-smp", "2", "-kernel", "/vmlinuz", "-initrd",
    "/load.initrd", "-append",
    "console=ttyS0 panic=-1 no_timer_check quiet guestnet=10.77.0.1:10.77.0.2 load=8", "-serial",
    "stdio", "-netdev", "tap,id=n,ifname=tap0,script=no,downscript=no,vhost=on", "-device",
    "virtio-net-pci,netdev=n,romfile=", NULL};

static char *const given[] = {
    "/qemu/bin/qemu-system-x86_64", "-nodefaults", "-no-reboot", "-display", "none", "-machine",
    "q35,kernel-irqchip=split", "-accel", "kvm", "-cpu", "host", "-m", "256", "-smp", "2",
    "-kernel", "/vmlinuz", "-initrd", "/assign.initrd", "-append",
    "console=ttyS0 panic=-1 no_timer_check quiet guestnet=10.0.3.15:10.0.3.2 load=8", "-serial",
    "stdio", "-device", "vfio-pci,host=" NIC, NULL};

int main(void)
{
    struct rlimit all = {RLIM_INFINITY, RLIM_INFINITY};
    static const char *dirs[] = {"/proc", "/sys", "/t", "/g", "/dev", NULL};
    int i;

    for (i = 0; dirs[i]; i++) {
        mkdir(dirs[i], 0755);
    }
    mount("proc", "/proc", "proc", 0, "");
    mount("sys", "/sys", "sysfs", 0, "");
    mount("t", "/t", "tmpfs", 0, "");
    mount("g", "/g", "debugfs", 0, "");
    setenv("TMPDIR", "/t", 1);
    setrlimit(RLIMIT_MEMLOCK, &all);
    calls = open("/g/bkl/calls", O_RDWR);
    sleep(2);
    phase("until init", 0);
    sleep(8);
    phase("idle, 8 s", 8);
    tap();
    guest("tap", tapped);
    guest("tap and vhost-net", vhost);
    put("/sys/bus/pci/devices/" NIC "/driver_override", "vfio-pci");
    put("/sys/bus/pci/drivers/virtio-pci/unbind", NIC);
    put("/sys/bus/pci/drivers/vfio-pci/bind", NIC);
    guest("VFIO", given);
    printf("start: end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}

/* port-poll: the timer's interrupts of four seconds, idle and with one busy
 * thread, written to a disk, since the guest may have no serial port. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
static volatile int stop;
static void *spin(void *a) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(0, &s); sched_setaffinity(0, sizeof(s), &s); (void)a; while (!stop) { } return NULL; }
static void take(const char *what, int out)
{
    static char b[16384]; const char *T = "/sys/kernel/debug/bkl/tick"; long n; int fd = open(T, O_WRONLY);
    if (fd < 0 || write(fd, "0", 1) != 1) dprintf(out, "no tick table\n");
    close(fd); sleep(4); fd = open(T, O_RDONLY); dprintf(out, "== %s\n", what);
    while ((n = read(fd, b, sizeof(b))) > 0) (void)!write(out, b, n);
    close(fd);
}
int main(void)
{
    pthread_t t; int out;
    mount("dev", "/dev", "devtmpfs", 0, NULL); mount("proc", "/proc", "proc", 0, NULL); mount("sys", "/sys", "sysfs", 0, NULL); mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL);
    mount("/dev/disk0", "/mnt", "ext2", 0, NULL);
    out = open("/mnt/out", O_CREAT | O_RDWR, 0644);
    sleep(1); take("idle", out);
    pthread_create(&t, NULL, spin, NULL); take("busy", out); stop = 1;
    close(out); umount("/mnt"); sync(); reboot(RB_POWER_OFF); return 0;
}

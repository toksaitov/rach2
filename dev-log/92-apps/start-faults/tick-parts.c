/* tick-parts.c: as process 1, load four processors with computing and
 * sleeping threads for three seconds, print debugfs's bkl/tick, power off. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static volatile int stop;
static void *spin(void *a) { volatile unsigned long n = 0; (void)a; while (!stop) n++; return 0; }
static void *nap(void *a) { struct timespec t = {0, 700000}; (void)a; while (!stop) nanosleep(&t, 0); return 0; }
int main(void)
{
    static char b[16384]; pthread_t t[12]; int i, fd; long n;
    mkdir("/tmp/d", 0755);
    if (mount("d", "/tmp/d", "debugfs", 0, 0) != 0) perror("mount");
    fd = open("/tmp/d/bkl/tick", O_WRONLY); if (fd < 0 || write(fd, "0", 1) != 1) perror("zero"); close(fd);
    for (i = 0; i < 12; i++) pthread_create(&t[i], 0, i < 8 ? spin : nap, 0);
    sleep(3); stop = 1; for (i = 0; i < 12; i++) pthread_join(t[i], 0);
    fd = open("/tmp/d/bkl/tick", O_RDONLY); n = read(fd, b, sizeof(b) - 1);
    printf("read %ld\n%s\ntick-parts: done\n", n, n > 0 ? b : "nothing"); fflush(stdout); sync(); reboot(RB_POWER_OFF); return 0;
}

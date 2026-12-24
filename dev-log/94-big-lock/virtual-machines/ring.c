/*
 * ring: a request copied into a FUSE server's ring while the server unmaps the
 * ring's buffer, forced once without the entry's lock and once with it, on a
 * kernel with the holds of hold.py.
 *
 * Run as init by guest.py with CPUS=2, which the server of
 * tests/system/fuse/uring/check.c counts on. Powers off.
 */
#define main check_main
#include "tests/system/fuse/uring/check.c"
#undef main
#include <sys/prctl.h>

static long ctl(int cmd, long off, long spot)
{
    return prctl(0x52414346, cmd, off, spot, 0);
}

static void on(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

/* A write over the ring of processor 0 by a client on it, held as the kernel
 * copies the data into the server's buffer, which the server then unmaps. */
static void race(int off)
{
    struct daemon *d = &server;
    struct fuse_init_reply init = {
        .major = 7, .minor = 42, .flags = INIT_EXT | FUSE_BIG_WRITES, .max_write = PAYLOAD};
    static char data[PAGE];
    char options[96];
    int life[2], go[2], status, early, file;
    struct request r;
    long bad;
    pid_t pid;

    on(1);
    ctl(1, 0, 0);
    memset(d, 0, sizeof(*d));
    d->device = open("/dev/fuse", O_RDWR | O_NONBLOCK);
    require(d->device >= 0 && pipe(life) == 0 && pipe(go) == 0, "open transport");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", d->device);
    require(mount("probe", PLACE, "fuse", 0, options) == 0, "mount");
    r = take(d, life[0]);
    init.flags2 = OVER_RING;
    reply(d, &r, &init, sizeof(init), 0);
    open_ring(d);
    pid = fork();
    if (pid == 0) {
        close(d->device);
        close(d->ring);
        on(0);
        file = open(PLACE "/item", O_RDWR);
        require(file >= 0, "open the file");
        ctl(1, off, 22);
        (void)!pwrite(file, data, PAGE, 0);
        _exit(0);
    }
    do {
        r = take(d, life[0]);
        (void)serve(d, &r, 1);
    } while (r.in.opcode != FUSE_OPEN);
    while (ctl(2, 0, 0) != 1) {
    }
    ctl(11, 0, 0);
    ctl(11, 0, 0);
    munmap(d->entries[0].payload - 7, PAYLOAD + PAGE);
    early = ctl(2, 0, 0) == 1;
    ctl(3, 0, 0);
    while (ctl(2, 0, 0) == 1) {
    }
    bad = ctl(14, 0, 0);
    printf("ring: a request copied as its ring goes  protection %-3s the other %-8s %-5s %s\n",
           off ? "off" : "on", early ? "went on" : "waited", bad ? "WRONG" : "right",
           bad ? "the frames were freed under the copy" : "no frame freed in use");
    fflush(stdout);
    close(d->ring);
    close(d->device);
    waitpid(pid, &status, 0);
    umount2(PLACE, MNT_DETACH);
}

int main(void)
{
    mkdir(PLACE, 0755);
    mkdir("/proc", 0555);
    mount("proc", "/proc", "proc", 0, NULL);
    race(0);
    race(1048576);
    printf("ring: end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}

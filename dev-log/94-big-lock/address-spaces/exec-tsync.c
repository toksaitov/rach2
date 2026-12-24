/*
 * exec-tsync.c: as process 1 of a guest, a set-user-ID program that one thread
 * starts while another gives every thread of the process no_new_privs and a
 * filter of its own (seccomp(2), SECCOMP_FILTER_FLAG_TSYNC). The program must
 * not run with both root's rights and the filter. Its first disk is an empty
 * ext2 volume. ../timers-graphics/build.sh builds it.
 *
 * The filter answers getppid(2) with error 77. The second thread acts some ms
 * after the first has called execve(2), so a kernel that waits before the commit
 * of such an exec meets it every time.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define USER   1000
#define ROUNDS 20

/* What musl has no header for: <linux/filter.h> and <linux/seccomp.h>. */
#define SET_MODE_FILTER 1u
#define FLAG_TSYNC      1u
#define RET_ERRNO       0x00050000u
#define RET_ALLOW       0x7fff0000u
#define LOAD_WORD       0x20 /* BPF_LD | BPF_W | BPF_ABS */
#define JUMP_EQUAL      0x15 /* BPF_JMP | BPF_JEQ | BPF_K */
#define RETURN          0x06 /* BPF_RET | BPF_K */
struct sock_filter {
    unsigned short code;
    unsigned char yes, no;
    unsigned int k;
};
struct sock_fprog {
    unsigned short len;
    struct sock_filter *filter;
};

static volatile int calling;

/** The second thread. */
static void *filter(void *arg)
{
    struct sock_filter code[] = {
        {LOAD_WORD, 0, 0, 0},
        {JUMP_EQUAL, 0, 1, SYS_getppid},
        {RETURN, 0, 0, RET_ERRNO | 77},
        {RETURN, 0, 0, RET_ALLOW},
    };
    struct sock_fprog prog = {4, code};

    (void)arg;
    while (!calling) {
    }
    usleep(20000);
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    syscall(SYS_seccomp, SET_MODE_FILTER, FLAG_TSYNC, &prog);
    pause();
    return NULL;
}

int main(int argc, char **argv)
{
    static char buf[65536];
    char *args[] = {"/mnt/suid", "new", NULL};
    int i, in, out, st, count[4] = {0};
    ssize_t n;
    pthread_t t;

    if (argc > 1) {
        /* Bit 0: root's rights; bit 1: the other thread's filter. */
        return (geteuid() == 0) | (syscall(SYS_getppid) == -1 && errno == 77) << 1;
    }
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        mknod("/dev/vda", S_IFBLK | 0600, makedev(254, 0));
        mount("/dev/vda", "/mnt", "ext2", 0, NULL);
    }
    chmod("/mnt", 0755);
    in = open("/sbin/init", O_RDONLY);
    out = open("/mnt/suid", O_WRONLY | O_CREAT, 0600);
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        write(out, buf, n);
    }
    fchmod(out, 04755);
    close(out);
    for (i = 0; i < ROUNDS; i++) {
        if (fork() == 0) {
            setresuid(USER, USER, USER);
            pthread_create(&t, NULL, filter, NULL);
            usleep(5000);
            calling = 1;
            execv(args[0], args);
            _exit(100 + errno);
        }
        wait(&st);
        if (WIFEXITED(st) && WEXITSTATUS(st) < 4) {
            count[WEXITSTATUS(st)]++;
        } else {
            printf("exec-tsync: status 0x%x: %s\n", st,
                   WIFEXITED(st) ? strerror(WEXITSTATUS(st) - 100) : "a signal");
        }
    }
    printf("exec-tsync: of %d: neither %d, root alone %d, the filter alone %d, both %d\n", ROUNDS,
           count[0], count[1], count[2], count[3]);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}

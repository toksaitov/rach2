/*
 * nouring.c: run a command with io_uring refused to it and its children, as
 * posix_refuse_uring of tools/etude refuses it to every QEMU of a run.
 */
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <unistd.h>

/**
 * Install a seccomp filter that gives io_uring_setup(2), 425 on every
 * architecture, the error EPERM, and run argv[1] with the rest as its
 * arguments. QEMU 10.2 then runs its main loop on epoll. Returns 2 for no
 * command, 1 when the filter is refused and 127 when the exec fails.
 */
int main(int argc, char **argv)
{
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 425, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog f = {sizeof(code) / sizeof(code[0]), code};

    if (argc < 2)
        return 2;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &f, 0, 0) != 0) {
        perror("nouring");
        return 1;
    }
    execvp(argv[1], argv + 1);
    perror("nouring: exec");
    return 127;
}

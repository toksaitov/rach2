/*
 * sockrace.c: forced races of what sockets, FIFOs and eventfds took the big
 * lock for, as a guest's init: the pidfd of a socket's peer, its credentials
 * seen from namespaces, the ends of a FIFO, descriptors in flight, and an
 * eventfd's last close beside the end of what is hooked on it, the vGPU's
 * shared region and a virtual machine.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include "rach2/sys/virtio/vgpushm.h"

#define SO_PEERPIDFD_ 77
#define RECORD 64

static int sv[2];

/* ---- the peer's pidfd: threads that make and end pidfds of one process */

static void peer_thread(int me)
{
    char path[64], b[512], *w;
    int i;
    pin(me % 3);
    for (i = 0; i < rounds * 20; i++) {
        int fd = -1;
        socklen_t n = sizeof(fd);
        if (getsockopt(sv[0], SOL_SOCKET, SO_PEERPIDFD_, &fd, &n) != 0) { bad("peerpidfd", errno, i); return; }
        if (i % 16 == 0) {
            snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
            if (slurp(path, b, sizeof(b)) < 0 || !(w = strstr(b, "Pid:")) || atoi(w + 4) != getpid()) bad("pidfd's pid", w ? atoi(w + 4) : -1, i);
        }
        close(fd);
    }
}
static void peer(void)
{
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    crew(peer_thread);
    close(sv[0]); close(sv[1]);
}

/* ---- credentials from a PID namespace, beside the peer's end and reap */

static int conn;
static volatile int want, over;
static void *cred_reader(void *arg)
{
    (void)arg;
    while (!over) {
        struct ucred c;
        socklen_t n = sizeof(c);
        if (conn >= 0 && getsockopt(conn, SOL_SOCKET, SO_PEERCRED, &c, &n) == 0 && c.pid != want && c.pid != 0) bad("peer's pid", c.pid, want);
    }
    return NULL;
}
static void cred_init(void)
{
    struct sockaddr_un a = {AF_UNIX, "\0peer"};
    int l = socket(AF_UNIX, SOCK_STREAM, 0), i, st;
    bind(l, (void *)&a, sizeof(a)); listen(l, 4);
    for (i = 0; i < rounds; i++) {
        pthread_t t;
        pid_t p = fork();
        if (p == 0) {
            int s = socket(AF_UNIX, SOCK_STREAM, 0);
            char c;
            connect(s, (void *)&a, sizeof(a));
            read(s, &c, 1);
            _exit(0);
        }
        conn = accept(l, NULL, NULL);
        want = p; over = 0;
        pthread_create(&t, NULL, cred_reader, NULL);
        spin(2000);
        write(conn, "x", 1);
        waitpid(p, &st, 0);
        spin(2000);
        over = 1;
        pthread_join(t, NULL);
        close(conn);
    }
    _exit(0);
}
static void cred_space(void)
{
    int st;
    pid_t p;
    if (unshare(CLONE_NEWPID) != 0) { bad("unshare pid", errno, 0); return; }
    if ((p = fork()) == 0) cred_init();
    waitpid(p, &st, 0);
    if (st) bad("namespace's end", st, 0);
}
static void cred(void) { apart(cred_space, 0); }

/* ---- the ids of a peer beside the one write of the namespace's map */

static void idmap(void)
{
    int i;
    for (i = 0; i < rounds; i++) {
        int up[2], st;
        char path[64], c;
        pid_t p;
        pipe(up);
        socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
        sh->at[0] = 0;
        if ((p = fork()) == 0) {
            long turns = 0;
            struct ucred u;
            socklen_t n = sizeof(u);
            unshare(CLONE_NEWUSER);
            write(up[1], "x", 1);
            do {
                if (getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &u, &n) != 0) _exit(1);
                if (u.uid != 65534 && u.uid != 5) bad("peer's uid", u.uid, i);
                if (sh->at[0]) turns++;
            } while (turns < 20);
            if (u.uid != 5) bad("mapped uid", u.uid, i);
            _exit(0);
        }
        read(up[0], &c, 1);
        spin(i % 64 * 50);
        snprintf(path, sizeof(path), "/proc/%d/uid_map", p);
        if (put(path, "5 0 1\n") != 6) bad("uid_map", errno, i);
        sh->at[0] = 1;
        waitpid(p, &st, 0);
        if (st) bad("mapped child", st, i);
        close(up[0]); close(up[1]); close(sv[0]); close(sv[1]);
    }
}

/* ---- a FIFO with two writers and two readers, that all close at once */

static const char *fifo_dir;
static volatile long took;
static void fifo_thread(int me)
{
    char path[64], rec[RECORD], in[RECORD];
    int i, k;
    pin(me % 3);
    signal(SIGPIPE, SIG_IGN);
    for (i = 0; i < rounds; i++) {
        int fd;
        snprintf(path, sizeof(path), "%s/f%d", fifo_dir, i);
        if (me == 0) { took = 0; if (mkfifo(path, 0600) != 0) bad("mkfifo", errno, i); }
        meet(THREADS, i * 3);
        fd = open(path, (me & 1) ? O_RDONLY : O_WRONLY);
        if (fd < 0) { bad("open", errno, i); _exit(1); }
        meet(THREADS, i * 3 + 1);
        if (me & 1) {
            struct timespec a, b;
            clock_gettime(CLOCK_MONOTONIC, &a);
            fcntl(fd, F_SETFL, O_NONBLOCK);
            for (;;) {
                int n = read(fd, in, RECORD);
                if (n == RECORD) {
                    for (k = 1; k < RECORD; k++) if (in[k] != in[0]) { bad("record", in[k], in[0]); break; }
                    __sync_fetch_and_add(&took, 1);
                    continue;
                }
                if (n == 0) break;
                if (n > 0) { bad("short record", n, i); break; }
                clock_gettime(CLOCK_MONOTONIC, &b);
                if (b.tv_sec - a.tv_sec > 2) { bad("no end of file", me, i); break; }
                sched_yield();
            }
        } else {
            for (k = 0; k < 32; k++) {
                memset(rec, me * 32 + k + 1, RECORD);
                if (write(fd, rec, RECORD) != RECORD) bad("write", errno, i);
            }
        }
        close(fd);
        meet(THREADS, i * 3 + 2);
        if (me == 0) {
            struct stat st;
            if (took != 64) bad("records", took, i);
            /* No pipe is left: an open to write alone finds no reader. */
            if ((fd = open(path, O_WRONLY | O_NONBLOCK)) >= 0) { bad("a reader left", fd, i); close(fd); }
            if (stat(path, &st) != 0 || !S_ISFIFO(st.st_mode)) bad("stat", errno, i);
            unlink(path);
        }
    }
}
/* The writers close at once while the readers wait for the end of file, and
 * then the readers, the last. */
static void fifo_end(int me)
{
    char path[64], c;
    struct stat st;
    unsigned long was = 0;
    int i;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        int fd;
        snprintf(path, sizeof(path), "%s/e%d", fifo_dir, i);
        if (me == 0) mkfifo(path, 0600);
        meet(THREADS, i * 4);
        fd = open(path, (me & 1) ? O_RDONLY : O_WRONLY);
        meet(THREADS, i * 4 + 1);
        if (me & 1) {
            struct pollfd p = {fd, POLLIN, 0};
            if (poll(&p, 1, 2000) != 1 || !(p.revents & POLLHUP)) bad("no hangup", p.revents, i);
            else if (read(fd, &c, 1) != 0) bad("no end", errno, i);
        }
        if (me == 0) { fstat(fd, &st); was = st.st_ino; }
        if (!(me & 1)) close(fd);
        meet(THREADS, i * 4 + 2);
        if (me & 1) close(fd);
        meet(THREADS, i * 4 + 3);
        if (me == 0) {
            /* An fstat gives the pipe's number: every end closed, it is gone. */
            fd = open(path, O_RDWR);
            if (fd < 0 || fstat(fd, &st) != 0 || st.st_ino == was) bad("the pipe left", st.st_ino, i);
            close(fd);
            unlink(path);
        }
    }
}
static void fifo_tmpfs(void) { fifo_dir = "/tmp"; crew(fifo_thread); crew(fifo_end); }
static void fifo_ext2(void)
{
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) { bad("mount", errno, 0); return; }
    fifo_dir = "/mnt"; crew(fifo_thread); crew(fifo_end);
    if (umount("/mnt") != 0) bad("umount", errno, 0);
}
static void fifo_root(void) { mkdir("/f", 0755); fifo_dir = "/f"; crew(fifo_thread); crew(fifo_end); }

/* ---- a FIFO's ends in flight, taken by one thread or dropped by another */

static void rights_thread(int me)
{
    static int pair[2], ends[2];
    int i;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        char path[64], cbuf[CMSG_SPACE(3 * sizeof(int))], c = 'x';
        struct iovec v = {&c, 1};
        struct msghdr m = {0};
        struct cmsghdr *h;
        m.msg_iov = &v; m.msg_iovlen = 1; m.msg_control = cbuf; m.msg_controllen = sizeof(cbuf);
        snprintf(path, sizeof(path), "%s/r%d", i & 1 ? "/tmp" : "/f", i);
        if (me == 0) {
            int fds[3];
            socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
            mkfifo(path, 0600);
            ends[0] = open(path, O_RDONLY | O_NONBLOCK);
            ends[1] = open(path, O_WRONLY);
            fds[0] = ends[1]; fds[1] = ends[1]; fds[2] = eventfd(0, 0);
            h = CMSG_FIRSTHDR(&m);
            h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(fds));
            memcpy(CMSG_DATA(h), fds, sizeof(fds));
            if (sendmsg(pair[0], &m, 0) != 1) bad("sendmsg", errno, i);
            close(fds[2]);
        }
        meet(THREADS, i * 2);
        if (me == 0) { close(ends[1]); unlink(path); }
        if (me == 1 && recvmsg(pair[1], &m, MSG_DONTWAIT) == 1 && (h = CMSG_FIRSTHDR(&m))) {
            int k, *f = (int *)CMSG_DATA(h);
            for (k = 0; k < (int)((h->cmsg_len - CMSG_LEN(0)) / sizeof(int)); k++) close(f[k]);
        }
        if (me == 2) { spin(i % 32 * 20); shutdown(pair[1], SHUT_RDWR); close(pair[1]); }
        if (me == 3) { spin(i % 16 * 40); close(pair[0]); }
        meet(THREADS, i * 2 + 1);
        if (me == 0) {
            if (read(ends[0], &c, 1) != 0) bad("an end left", errno, i);
            close(ends[0]);
        }
    }
}
static void rights(void) { mkdir("/f", 0755); crew(rights_thread); }

/* ---- the vGPU's shared region: a doorbell's last close and the detach */

static int bells[4], ctl;
static void bell_thread(int me)
{
    int i;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        if (me == 0) {
            struct vgs_attach a;
            int k, mem = memfd_create("region", MFD_ALLOW_SEALING);
            memset(&a, 0, sizeof(a));
            ftruncate(mem, 1 << 20);
            fcntl(mem, F_ADD_SEALS, F_SEAL_SHRINK);
            for (k = 0; k < 4; k++) bells[k] = eventfd(0, 0);
            a.memfd = mem; a.bell_in[0] = bells[0]; a.bell_in[1] = bells[1];
            a.bell_out[0] = bells[2]; a.bell_out[1] = bells[3]; a.peer = 1;
            if (ioctl(ctl, VGS_IOC_ATTACH, &a) != 0) { bad("attach", errno, i); }
            close(mem);
        }
        meet(THREADS, i * 2);
        if (me == 0) {
            uint32_t how = VGS_DETACH_ORDERLY;
            spin(i % 64 * 40);
            if (ioctl(ctl, VGS_IOC_DETACH, &how) != 0) bad("detach", errno, i);
        } else {
            if (me == 3) { uint64_t one = 1; write(bells[1], &one, 8); }
            close(bells[me == 3 ? 3 : me - 1]);
        }
        meet(THREADS, i * 2 + 1);
        if (me == 0) close(bells[2]);
    }
}
static void bell(void)
{
    if ((ctl = open("/dev/vgpu-shm", O_RDWR)) < 0) { printf("no /dev/vgpu-shm\n"); return; }
    crew(bell_thread);
    close(ctl);
}

/* ---- an irqfd: its eventfd's last close and the machine's */

struct irqfd_arg { uint32_t fd, gsi, flags, resample; uint8_t pad[16]; };
#define KVM(n) _IO(0xAE, n)
static int kvm, vm, irq[2];
static void irqfd_thread(int me)
{
    int i;
    if (me > 2) return;
    pin(me);
    for (i = 0; i < rounds; i++) {
        if (me == 0) {
            int k;
            vm = ioctl(kvm, KVM(0x01), 0);
            if (vm < 0 || ioctl(vm, KVM(0x60), 0) != 0) bad("machine", errno, i);
            for (k = 0; k < 2; k++) {
                struct irqfd_arg a = {0};
                a.fd = irq[k] = eventfd(0, 0); a.gsi = 5 + k;
                if (ioctl(vm, _IOW(0xAE, 0x76, struct irqfd_arg), &a) != 0) bad("irqfd", errno, i);
            }
        }
        meet(3, i * 2);
        spin(me ? i % 32 * 20 : i % 8 * 100);
        close(me == 0 ? vm : irq[me - 1]);
        meet(3, i * 2 + 1);
    }
}
static void irqfd(void)
{
    if ((kvm = open("/dev/kvm", O_RDWR)) < 0) { printf("no /dev/kvm\n"); return; }
    crew(irqfd_thread);
    close(kvm);
}

static const struct row all_rows[] = {
    {"peerpid", peer}, {"cred", cred}, {"idmap", idmap}, {"fifotmp", fifo_tmpfs}, {"fifoext", fifo_ext2},
    {"fiforoot", fifo_root}, {"rights", rights}, {"bell", bell}, {"irqfd", irqfd},
};
int main(void) { return crew_main("sockrace", all_rows, sizeof(all_rows) / sizeof(all_rows[0])); }

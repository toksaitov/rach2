/*
 * nsrace.c: threads that ask a namespace's descriptor for its parent while the
 * last hold on both goes, and threads that make buffers of a file in memory
 * (/dev/udmabuf) while another seals it against writing.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <sys/ioctl.h>

#define NS_GET_PARENT  0xb702
#define NS_GET_NSTYPE  0xb703
#define UDMABUF_CREATE 0x40187542
#define SPACE          500 /* the namespace's descriptor, above those the calls take */

/* at[0] says how far the maker of the namespaces is, at[1] the inner one's
 * parent's inode, at[2] and at[3] count the calls that found it and that came
 * too late. */
static long inode(const char *path)
{
    struct stat st;
    return stat(path, &st) ? -1 : (long)st.st_ino;
}
static void maker(void)
{
    if (unshare(CLONE_NEWUSER)) _exit(1);
    sh->at[1] = inode("/proc/self/ns/user");
    if (unshare(CLONE_NEWUSER)) _exit(2);
    sh->at[0] = 1;
    while (sh->at[0] != 2) sched_yield();
    _exit(0);
}
static void f_names(int me)
{
    int i;
    for (i = 0; i < rounds; i++) {
        if (me == 0) {
            char path[64];
            int fd, st;
            pid_t p;
            sh->at[0] = 0;
            p = fork();
            if (p == 0) maker();
            while (!sh->at[0]) sched_yield();
            snprintf(path, sizeof(path), "/proc/%d/ns/user", (int)p);
            fd = open(path, O_RDONLY);
            if (fd < 0 || dup2(fd, SPACE) != SPACE) bad("the namespace's file", fd, i);
            close(fd);
            sh->at[0] = 2;
            if (waitpid(p, &st, 0) != p || st) bad("the maker's end", st, i);
        }
        meet(THREADS, i * 2);
        if (me == 0) {
            spin(i * 71 % 4000);
            if (close(SPACE)) bad("the last close", i, 0);
        } else {
            int n, up;
            for (n = 0; n < 40; n++) {
                struct stat st;
                up = ioctl(SPACE, NS_GET_PARENT);
                if (up < 0) {
                    if (errno != EBADF) bad("a parent", up, i);
                    __sync_fetch_and_add(&sh->at[3], 1);
                    break;
                }
                __sync_fetch_and_add(&sh->at[2], 1);
                if (fstat(up, &st) || (long)st.st_ino != sh->at[1]) bad("the parent's number", (long)st.st_ino, sh->at[1]);
                if (ioctl(up, NS_GET_NSTYPE) != CLONE_NEWUSER) bad("the parent's kind", i, 0);
                close(up);
            }
        }
        meet(THREADS, i * 2 + 1);
    }
}
static void r_names(void)
{
    crew(f_names);
    printf("row names: %ld parents, %ld too late\n", sh->at[2], sh->at[3]);
    if (!sh->at[2] || !sh->at[3]) bad("no parent, or none too late", sh->at[2], sh->at[3]);
}

/* A file whose sealing succeeds has no buffer, and one with a buffer refuses it. */
static int file, maker_fd, sealed;
static void f_buffers(int me)
{
    int i;
    for (i = 0; i < rounds; i++) {
        int b = -1;
        if (me == 0) {
            sh->at[0] = 0;
            file = memfd_create("race", MFD_ALLOW_SEALING);
            if (file < 0 || ftruncate(file, 65536) || fcntl(file, F_ADD_SEALS, F_SEAL_SHRINK)) bad("the file", file, i);
        }
        meet(THREADS, i * 3);
        spin((i * 37 + me * 911) % 3000);
        if (me == 0) {
            sealed = fcntl(file, F_ADD_SEALS, F_SEAL_WRITE) == 0;
            if (!sealed && errno != EBUSY) bad("a seal", i, 0);
        } else {
            struct { uint32_t memfd, flags; uint64_t offset, size; } c = {0, 1, 0, 65536};
            c.memfd = file;
            b = ioctl(maker_fd, UDMABUF_CREATE, &c);
            if (b >= 0) __sync_fetch_and_add(&sh->at[0], 1);
            else if (errno != EINVAL) bad("a buffer", i, me);
        }
        meet(THREADS, i * 3 + 1);
        if (me == 0) {
            sh->at[sealed ? 1 : 2]++;
            if (sealed ? sh->at[0] != 0 : sh->at[0] == 0) bad("sealed and the buffers", sealed, sh->at[0]);
        }
        meet(THREADS, i * 3 + 2);
        if (b >= 0) close(b);
        if (me == 0) close(file);
    }
}
static void r_buffers(void)
{
    maker_fd = open("/dev/udmabuf", O_RDWR);
    if (maker_fd < 0) { bad("/dev/udmabuf", 0, 0); return; }
    crew(f_buffers);
    close(maker_fd);
    printf("row buffers: %ld sealed, %ld refused\n", sh->at[1], sh->at[2]);
    if (!sh->at[1] || !sh->at[2]) bad("never sealed, or never refused", sh->at[1], sh->at[2]);
}

static const struct row rows[] = {{"names", r_names}, {"buffers", r_buffers}};
int main(void) { return crew_main("nsrace", rows, sizeof(rows) / sizeof(rows[0])); }

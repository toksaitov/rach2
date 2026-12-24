/*
 * answers: what the calls on files in memory answer and leave behind, one line
 * each, for a comparison of two kernels, or of one with Linux.
 *
 * Run as init of a guest it mounts what it needs and powers off at the end.
 * Under another pid it works in the directory of its argument, a tmpfs of its
 * own of size=1m,nr_inodes=64.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define NOREPLACE 1
#define EXCHANGE  2

static char buf[1 << 21];
static int row;

/* One line: the call as it is written, its answer or its error. */
static long say(const char *call, long rc)
{
    if (rc < 0) {
        printf("answers: %3d %-52s %s\n", ++row, call, strerror(errno));
    } else {
        printf("answers: %3d %-52s %ld\n", ++row, call, rc);
    }
    return rc;
}

/* A call that gives a descriptor, whose number is nobody's business. */
static int desc(const char *call, int fd)
{
    say(call, fd < 0 ? -1 : 0);
    return fd;
}

#define SAY(call)  say(#call, (long)(call))
#define OPEN(call) desc(#call, call)

static void state(const char *name)
{
    struct stat st;

    if (lstat(name, &st) != 0) {
        printf("answers: %3d   %s: %s\n", ++row, name, strerror(errno));
        return;
    }
    printf("answers: %3d   %s: mode %o links %d size %ld blocks %ld rdev %lx\n", ++row, name,
           (unsigned)st.st_mode, (int)st.st_nlink, (long)st.st_size, (long)st.st_blocks,
           (unsigned long)st.st_rdev);
}

static void space(void)
{
    struct statvfs s;

    statvfs(".", &s);
    printf("answers: %3d   the mount: %ld of %ld blocks and %ld of %ld files free\n", ++row,
           (long)s.f_bfree, (long)s.f_blocks, (long)s.f_ffree, (long)s.f_files);
}

static void names(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char all[400] = "";
    int n = 0;

    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            n++;
        }
    }
    if (d) {
        closedir(d);
    }
    (void)all;
    printf("answers: %3d   %s has %d names\n", ++row, dir, n);
}

static long rename2(const char *a, const char *b, int flags)
{
    return syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, flags);
}

static void name_calls(void)
{
    int fd, dir;

    SAY(mkdir("d", 0755));
    SAY(mkdir("d", 0755));
    SAY(mkdir("d/e", 0711));
    state("d");
    fd = OPEN(open("d/f", O_CREAT | O_EXCL | O_RDWR, 0640));
    OPEN(open("d/f", O_CREAT | O_EXCL | O_RDWR, 0640));
    OPEN(open("d/none/f", O_CREAT | O_RDWR, 0640));
    OPEN(open("d/f/g", O_CREAT | O_RDWR, 0640));
    SAY(rmdir("d"));
    SAY(rmdir("d/f"));
    SAY(unlink("d/e"));
    SAY(link("d/f", "g"));
    SAY(link("d/f", "g"));
    SAY(link("d", "h"));
    state("g");
    SAY(symlink("g", "l"));
    SAY(symlink("g", "l"));
    state("l");
    SAY(readlink("l", buf, 100));
    SAY(link("l", "l2"));
    state("l2");
    SAY(mknod("p", S_IFIFO | 0600, 0));
    SAY(mknod("q", S_IFREG | 0600, 0));
    SAY(mknod("q", S_IFREG | 0600, 0));
    SAY(mknod("s", S_IFSOCK | 0600, 0));
    SAY(mknod("r", S_IFDIR | 0600, 0));
    state("p");
    state("q");
    state("s");
    names(".");
    space();
    SAY(rename("g", "d/f"));
    names("d");
    SAY(rename("d", "d/e/x"));
    SAY(rename("q", "d"));
    SAY(rename("d", "q"));
    SAY(rename("none", "q"));
    SAY(rename("q", "d/e/q"));
    SAY(rename("d/e/q", "q"));
    SAY(rename2("q", "p", NOREPLACE));
    SAY(rename2("q", "d", EXCHANGE));
    state("q");
    state("d");
    SAY(rename2("q", "d", EXCHANGE));
    SAY(rename2("q", "none", EXCHANGE));
    SAY(rename2("q", "d", EXCHANGE | NOREPLACE));
    SAY(mkdir("m", 0755));
    SAY(rename("m", "d"));
    SAY(rename("d", "m"));
    state("m");
    SAY(rename("m", "d"));
    dir = OPEN(open("d/e", O_RDONLY | O_DIRECTORY));
    SAY(rmdir("d/e"));
    OPEN(openat(dir, "new", O_CREAT | O_RDWR, 0600));
    SAY(mkdirat(dir, "new", 0700));
    SAY(linkat(AT_FDCWD, "q", dir, "new", 0));
    SAY(renameat(AT_FDCWD, "q", dir, "new"));
    SAY(openat(dir, "none", O_RDONLY));
    close(dir);
    SAY(unlink("d/f"));
    SAY(write(fd, "after", 5));
    SAY(linkat(fd, "", AT_FDCWD, "back", AT_EMPTY_PATH));
    close(fd);
    SAY(rmdir("d"));
    SAY(unlink("none"));
    SAY(unlink("."));
    SAY(rmdir("."));
    unlink("g");
    unlink("l");
    unlink("l2");
    unlink("p");
    unlink("q");
    unlink("s");
    names(".");
    space();
}

static sigjmp_buf back;

static void on_bus(int sig)
{
    siglongjmp(back, sig);
}

static int touch(volatile char *p)
{
    int sig = sigsetjmp(back, 1);

    if (sig == 0) {
        *p = 1;
    }
    return sig;
}

static void data_calls(void)
{
    int fd = OPEN(open("f", O_CREAT | O_RDWR, 0644)), i;
    char *m, *own;

    signal(SIGBUS, on_bus);
    memset(buf, 'a', sizeof(buf));
    SAY(pwrite(fd, buf, 10000, 0));
    state("f");
    SAY(ftruncate(fd, 5000));
    SAY(ftruncate(fd, 9000));
    memset(buf, 'z', 9000);
    SAY(pread(fd, buf, 9000, 0));
    for (i = 0; i < 9000 && buf[i] == 'a'; i++) {
    }
    printf("answers: %3d   the first zero is at %d\n", ++row, i);
    SAY(pwrite(fd, "end", 3, 100000));
    state("f");
    SAY(lseek(fd, 0, SEEK_HOLE));
    SAY(lseek(fd, 20000, SEEK_DATA));
    SAY(lseek(fd, 100003, SEEK_DATA));
    SAY(fallocate(fd, FALLOC_FL_KEEP_SIZE, 200000, 5000));
    state("f");
    SAY(fallocate(fd, FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE, 100, 4096));
    state("f");
    SAY(pread(fd, buf, 200, 0));
    printf("answers: %3d   byte 99 %d, byte 100 %d\n", ++row, buf[99], buf[100]);
    SAY(fallocate(fd, 0, 0, 300000));
    state("f");
    SAY(ftruncate(fd, 8192));
    m = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    own = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    SAY(touch(m + 4096));
    SAY(touch(m + 8192));
    SAY(touch(own));
    SAY(touch(own + 12288));
    SAY(pread(fd, buf, 1, 0));
    printf("answers: %3d   the file has %d, the copy %d\n", ++row, buf[0], own[0]);
    SAY(ftruncate(fd, 100));
    SAY(touch(m + 4096));
    SAY(ftruncate(fd, 8192));
    SAY(touch(m + 4096));
    printf("answers: %3d   the byte after is %d\n", ++row, m[4097]);
    SAY(msync(m, 8192, MS_SYNC));
    munmap(m, 16384);
    munmap(own, 16384);
    space();
    memset(buf, 'a', sizeof(buf));
    SAY(pwrite(fd, buf, sizeof(buf), 0));
    space();
    SAY(ftruncate(fd, 0));
    SAY(fallocate(fd, 0, 0, sizeof(buf)));
    space();
    SAY(unlink("f"));
    SAY(pwrite(fd, buf, 5000, 0));
    space();
    close(fd);
    space();
    SAY(setxattr("d", "user.a", "1", 1, 0));
    fd = OPEN(open("x", O_CREAT | O_RDWR, 0644));
    SAY(fsetxattr(fd, "user.a", "one", 3, 0));
    SAY(fsetxattr(fd, "user.a", "one", 3, XATTR_CREATE));
    SAY(fgetxattr(fd, "user.a", buf, 100));
    SAY(flistxattr(fd, buf, 100));
    SAY(fremovexattr(fd, "user.a"));
    SAY(fgetxattr(fd, "user.a", buf, 100));
    SAY(fchmod(fd, 04755));
    state("x");
    close(fd);
    SAY(unlink("x"));
    for (i = 0; i < 100; i++) {
        char name[16];

        snprintf(name, sizeof(name), "n%d", i);
        fd = open(name, O_CREAT | O_RDWR, 0600);
        if (fd < 0) {
            break;
        }
        close(fd);
    }
    printf("answers: %3d   the mount took %d files: %s\n", ++row, i, strerror(errno));
    while (i-- > 0) {
        char name[16];

        snprintf(name, sizeof(name), "n%d", i);
        unlink(name);
    }
    space();
}

/* The calls each seal forbids. */
static void seal(const char *which, int seals)
{
    int fd = memfd_create("s", MFD_ALLOW_SEALING);
    char *m;

    pwrite(fd, buf, 8192, 0);
    printf("answers: %3d %s\n", ++row, which);
    SAY(fcntl(fd, F_ADD_SEALS, seals));
    SAY(fcntl(fd, F_GET_SEALS));
    SAY(pwrite(fd, "w", 1, 0));
    SAY(pwrite(fd, "w", 1, 8192));
    SAY(ftruncate(fd, 4096));
    SAY(ftruncate(fd, 12288));
    SAY(fallocate(fd, 0, 0, 20000));
    SAY(fallocate(fd, FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE, 0, 4096));
    m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    SAY(m == MAP_FAILED ? -1 : 0);
    if (m != MAP_FAILED) {
        munmap(m, 4096);
    }
    m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    SAY(m == MAP_FAILED ? -1 : 0);
    if (m != MAP_FAILED) {
        SAY(mprotect(m, 4096, PROT_READ | PROT_WRITE));
        munmap(m, 4096);
    }
    m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    SAY(m == MAP_FAILED ? -1 : 0);
    munmap(m, 4096);
    SAY(fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL));
    SAY(fcntl(fd, F_ADD_SEALS, F_SEAL_GROW));
    close(fd);
}

static void seal_mapped(void)
{
    int fd = memfd_create("s", MFD_ALLOW_SEALING);
    char *m, *r;
    pid_t pid;

    pwrite(fd, buf, 8192, 0);
    printf("answers: %3d a seal beside mappings\n", ++row);
    m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    SAY(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE));
    SAY(fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE));
    SAY(touch(m));
    SAY(munmap(m, 4096));
    SAY(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE));
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        pause();
        _exit(0);
    }
    SAY(munmap(m + 4096, 4096));
    SAY(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE));
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    r = mmap(NULL, 8192, PROT_READ, MAP_SHARED, fd, 0);
    SAY(r == MAP_FAILED ? -1 : 0);
    SAY(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE));
    SAY(mprotect(r, 4096, PROT_READ | PROT_WRITE));
    close(fd);
    fd = memfd_create("s", 0);
    SAY(fcntl(fd, F_GET_SEALS));
    SAY(fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE));
    close(fd);
    fd = OPEN(open("t", O_CREAT | O_RDWR, 0600));
    SAY(fcntl(fd, F_GET_SEALS));
    close(fd);
    unlink("t");
}

int main(int argc, char **argv)
{
    int init = getpid() == 1 && argc < 2;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
        mkdir("/proc", 0755);
        mount("proc", "/proc", "proc", 0, NULL);
        mkdir("/t", 0755);
        if (mount("t", "/t", "tmpfs", 0, "size=1m,nr_inodes=64") != 0) {
            printf("answers: mount: %s\n", strerror(errno));
        }
    }
    umask(022);
    if (chdir(init ? "/t" : argv[1]) != 0) {
        return 1;
    }
    name_calls();
    data_calls();
    memset(buf, 'a', 8192);
    seal("F_SEAL_SHRINK", F_SEAL_SHRINK);
    seal("F_SEAL_GROW", F_SEAL_GROW);
    seal("F_SEAL_WRITE", F_SEAL_WRITE);
    seal("F_SEAL_FUTURE_WRITE", F_SEAL_FUTURE_WRITE);
    seal_mapped();
    printf("answers: end\n");
    if (init) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}

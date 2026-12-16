/*
 * store.c: process 1 of a guest of the store case, which mounts a store of
 * Nix packages on /nix/store, runs a dynamic program from it, and keeps its
 * own changes in its own root, then does what the host says on the console,
 * which for accounts.sh is to try a share that another account's files are in.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define STORE  "/nix/store"
#define GREET  "Hello, world!\n"
#define OUTPUT 4096
#define TREE   "/tree"

/* The kernel's line. */
static char line[1024];
/* The words of it that store.sh gives: the guest's name, where its store comes
 * from (share, the virtiofs tag `store`, or disk, the ext2 volume of the first
 * disk), the program to run and the number of paths the store has. */
static char role[32], from[16], program[256], paths[16];

/** End a failing check: say which, and power off. */
static void require(int ok, const char *name)
{
    if (!ok) {
        dprintf(1, "STORE FAIL %s: %s: %s\n", role, name, strerror(errno));
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

/** Copy the value of the word `key` of the kernel's line into `out`. */
static void word(const char *key, char *out, size_t size)
{
    const char *at = strstr(line, key);
    size_t n;

    require(at != NULL, key);
    at += strlen(key);
    n = strcspn(at, " \n");
    require(n > 0 && n < size, key);
    memcpy(out, at, n);
    out[n] = '\0';
}

/** Read the guest's words from /proc/cmdline. */
static void words(void)
{
    ssize_t n;
    int fd = open("/proc/cmdline", O_RDONLY);

    require(fd >= 0, "open /proc/cmdline");
    n = read(fd, line, sizeof(line) - 1);
    close(fd);
    require(n > 0, "read /proc/cmdline");
    line[n] = '\0';
    word("store.role=", role, sizeof(role));
    word("store.from=", from, sizeof(from));
    word("store.program=", program, sizeof(program));
    word("store.paths=", paths, sizeof(paths));
}

/** The store has the paths the host gave it and no other name, but for the
 * directory of a local store's hard links on a disk. */
static void names(void)
{
    DIR *d = opendir(STORE);
    struct dirent *e;
    long n = 0;

    require(d != NULL, "open the store");
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0 &&
            (strcmp(from, "disk") != 0 || strcmp(e->d_name, ".links") != 0)) {
            n++;
        }
    }
    closedir(d);
    errno = 0;
    require(n == atol(paths), "the store's names are the closure's");
}

/** Write `text` to the new file `path`, of this guest's own root. */
static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);

    require(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && close(fd) == 0,
            path);
}

/** Whether the file `path` holds exactly `text`. */
static int holds(const char *path, const char *text)
{
    char buf[256];
    ssize_t n;
    int fd = open(path, O_RDONLY);

    if (fd < 0) {
        return 0;
    }
    n = read(fd, buf, sizeof(buf));
    close(fd);
    return n == (ssize_t)strlen(text) && memcmp(buf, text, (size_t)n) == 0;
}

/**
 * Run `argv` with its output on a pipe, and require that it exits with 0
 * and that its output, of at most OUTPUT - 1 bytes, comes back in `out`.
 */
static void run(char *const argv[], char *out, const char *name)
{
    char *envp[] = {"PATH=/no", NULL};
    int pipes[2], status;
    size_t got = 0;
    ssize_t n;
    pid_t pid;

    require(pipe(pipes) == 0, "pipe");
    pid = fork();
    require(pid >= 0, "fork");
    if (pid == 0) {
        dup2(pipes[1], 1);
        dup2(pipes[1], 2);
        close(pipes[0]);
        close(pipes[1]);
        execve(argv[0], argv, envp);
        _exit(127);
    }
    close(pipes[1]);
    while (got < OUTPUT - 1 && (n = read(pipes[0], out + got, OUTPUT - 1 - got)) > 0) {
        got += (size_t)n;
    }
    out[got] = '\0';
    close(pipes[0]);
    require(waitpid(pid, &status, 0) == pid, name);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        dprintf(1, "store: %s said: %s\n", name, out);
        errno = 0;
        require(0, name);
    }
}

#if defined(__x86_64__)
typedef Elf64_Ehdr Ehdr;
typedef Elf64_Phdr Phdr;
#else
typedef Elf32_Ehdr Ehdr;
typedef Elf32_Phdr Phdr;
#endif

/** Copy the program's interpreter, the path its PT_INTERP names, into `out`. */
static void interpreter(char *out, size_t size)
{
    Ehdr e;
    Phdr p;
    int i, fd = open(program, O_RDONLY);

    require(fd >= 0 && pread(fd, &e, sizeof(e), 0) == (ssize_t)sizeof(e) &&
                memcmp(e.e_ident, ELFMAG, SELFMAG) == 0,
            "the program's ELF header");
    for (i = 0; i < e.e_phnum; i++) {
        require(pread(fd, &p, sizeof(p), (off_t)(e.e_phoff + (unsigned)i * e.e_phentsize)) ==
                    (ssize_t)sizeof(p),
                "the program's headers");
        if (p.p_type == PT_INTERP) {
            require(p.p_filesz > 1 && p.p_filesz <= size &&
                        pread(fd, out, p.p_filesz, (off_t)p.p_offset) == (ssize_t)p.p_filesz &&
                        out[p.p_filesz - 1] == '\0',
                    "the program's interpreter");
            close(fd);
            return;
        }
    }
    errno = 0;
    require(0, "the program has an interpreter");
}

/** Map the loader as the kernel and ld.so map a library, and refuse a write. */
static void maps(const char *loader)
{
    static unsigned char page[4096];
    unsigned char *p;
    int fd = open(loader, O_RDONLY);

    require(fd >= 0 && pread(fd, page, sizeof(page), 0) == (ssize_t)sizeof(page),
            "read the loader");
    p = mmap(NULL, sizeof(page), PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    require(p != MAP_FAILED && memcmp(p, page, sizeof(page)) == 0, "the loader mapped to run");
    munmap(p, sizeof(page));
    require(mmap(NULL, sizeof(page), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED,
            "no writable shared map of the loader");
    close(fd);
}

/** Whatever the guest asks, the store stays as it is. */
static void unchanged(void)
{
    struct stat before, after;

    require(stat(program, &before) == 0, "stat the program");
    require(open(program, O_WRONLY) == -1 && errno == EROFS, "a write to the program is EROFS");
    require(open(STORE "/new", O_WRONLY | O_CREAT, 0644) == -1 && errno == EROFS,
            "a new file in the store is EROFS");
    require(mkdir(STORE "/new", 0755) == -1 && errno == EROFS, "a directory in the store is EROFS");
    require(unlink(program) == -1 && errno == EROFS, "a removal from the store is EROFS");
    require(chmod(program, 0777) == -1 && errno == EROFS, "chmod in the store is EROFS");
    require(stat(program, &after) == 0 && after.st_mode == before.st_mode &&
                after.st_size == before.st_size && after.st_uid == 0,
            "the program stays, the host's root's");
}

/** Run the program and its loader's list of what it maps. */
static void runs(void)
{
    char out[OUTPUT], loader[256];
    char *hello[] = {program, NULL};
    char *list[] = {loader, "--list", program, NULL};

    run(hello, out, "the program");
    require(strcmp(out, GREET) == 0, "the program's greeting");
    interpreter(loader, sizeof(loader));
    require(strncmp(loader, STORE "/", sizeof(STORE)) == 0, "the loader is in the store");
    run(list, out, "the loader's list");
    require(strstr(out, "libc.so.6 => " STORE "/") != NULL, "libc mapped from the store");
    maps(loader);
}

/** This guest's own state: a machine identity, a home and a temporary file,
 * which no other guest of the store sees. */
static void own_state(void)
{
    char text[64];

    snprintf(text, sizeof(text), "%s\n", role);
    require((mkdir("/etc", 0755) == 0 || errno == EEXIST) && mkdir("/home", 0755) == 0 &&
                mkdir("/home/user", 0700) == 0 && mkdir("/tmp", 01777) == 0,
            "the guest's directories");
    require(!holds("/etc/machine-id", text) && access("/home/user/role", F_OK) != 0,
            "no state before this guest's");
    put("/etc/machine-id", text);
    put("/home/user/role", text);
    put("/tmp/role", text);
    require(holds("/etc/machine-id", text) && holds("/home/user/role", text) &&
                holds("/tmp/role", text),
            "the guest's state");
}

/** Mount the store from where the kernel's line says. */
static void mount_store(void)
{
    require(mkdir("/nix", 0755) == 0, "mkdir /nix");
    if (strcmp(from, "share") == 0) {
        require(mkdir(STORE, 0755) == 0 && mount("store", STORE, "virtiofs", MS_RDONLY, NULL) == 0,
                "mount the share");
    } else {
        require(strcmp(from, "disk") == 0, "store.from is share or disk");
        require(mount("/dev/disk0", "/nix", "ext2", MS_RDONLY, NULL) == 0, "mount the disk");
    }
}

/**
 * Mount the writable share `tree`, whose directory `a` is the account of guest
 * a's alone and `b` that of guest b's, with a file NAME.private of each beside
 * them, and require that this guest's root reads and changes what its own
 * account holds, and that each try at the other's, whose name the word
 * store.other gives, is refused. The guest's kernel lets root past every mode,
 * so the refusals are the host's. The mode of what is not one's own is EPERM
 * to change, the rest EACCES.
 */
static void apart(void)
{
    char other[32], mine[64], theirs[64], at[128], stolen[128], text[64];

    word("store.other=", other, sizeof(other));
    require(mkdir(TREE, 0755) == 0 && mount("tree", TREE, "virtiofs", 0, NULL) == 0,
            "mount the tree");
    snprintf(mine, sizeof(mine), TREE "/%s", role);
    snprintf(theirs, sizeof(theirs), TREE "/%s", other);
    snprintf(text, sizeof(text), "%s\n", role);

    snprintf(at, sizeof(at), "%s/secret", mine);
    require(holds(at, text), "this account's file read");
    snprintf(at, sizeof(at), "%s.private", mine);
    require(holds(at, text), "this account's private file read");
    snprintf(at, sizeof(at), "%s/made", mine);
    put(at, text);
    require(holds(at, text), "a file made for this account");

    require(opendir(theirs) == NULL && errno == EACCES, "the other's directory is not listed");
    require(chmod(theirs, 0777) == -1 && errno == EPERM, "nor opened up by chmod");
    require(rmdir(theirs) == -1 && errno == EACCES, "nor removed");
    snprintf(stolen, sizeof(stolen), "%s/stolen", mine);
    require(rename(theirs, stolen) == -1 && errno == EACCES, "nor moved");
    snprintf(at, sizeof(at), "%s/secret", theirs);
    require(open(at, O_RDONLY) == -1 && errno == EACCES, "the other's file is not read");
    require(open(at, O_WRONLY | O_TRUNC) == -1 && errno == EACCES, "nor written");
    require(unlink(at) == -1 && errno == EACCES, "nor removed from its directory");
    require(rename(at, stolen) == -1 && errno == EACCES, "nor moved out of it");
    require(link(at, stolen) == -1 && errno == EACCES, "nor linked out of it");
    snprintf(at, sizeof(at), "%s/new", theirs);
    require(open(at, O_WRONLY | O_CREAT, 0644) == -1 && errno == EACCES,
            "no file is made in the other's directory");
    snprintf(at, sizeof(at), "%s.private", theirs);
    require(open(at, O_RDONLY) == -1 && errno == EACCES, "the other's private file is not read");
    require(open(at, O_WRONLY) == -1 && errno == EACCES, "nor written by its name");
    require(truncate(at, 0) == -1 && errno == EACCES, "nor cut");
    require(chmod(at, 0666) == -1 && errno == EPERM, "nor opened up by its mode");
    require(umount(TREE) == 0, "unmount the tree");
}

/** Do what the host says, a letter and a newline at a time: r to run the
 * program again, a to try the other account's files, g when the host's daemon
 * has gone, q to end. */
static void orders(void)
{
    char order[2];
    char out[OUTPUT];
    char *hello[] = {program, NULL};

    for (;;) {
        require(read(0, order, 2) == 2 && order[1] == '\n', "the host's order");
        switch (order[0]) {
        case 'r':
            run(hello, out, "the program again");
            require(strcmp(out, GREET) == 0, "the greeting again");
            dprintf(1, "STORE RAN %s\n", role);
            break;
        case 'a':
            apart();
            dprintf(1, "STORE APART %s\n", role);
            break;
        case 'g':
            require(umount2(STORE, MNT_FORCE) == 0 || errno == EBUSY, "a forced unmount");
            require(umount(STORE) == 0 || errno == EINVAL, "the unmount");
            dprintf(1, "STORE GONE %s\n", role);
            return;
        case 'q':
            require(umount(strcmp(from, "share") == 0 ? STORE : "/nix") == 0, "the unmount");
            dprintf(1, "STORE OK %s\n", role);
            return;
        default:
            errno = 0;
            require(0, "a known order");
        }
    }
}

int main(void)
{
    if (getpid() != 1) {
        return 1;
    }
    require((mkdir("/proc", 0555) == 0 || errno == EEXIST) &&
                mount("proc", "/proc", "proc", 0, NULL) == 0,
            "mount proc");
    words();
    mount_store();
    names();
    runs();
    unchanged();
    own_state();
    dprintf(1, "STORE READY %s\n", role);
    orders();
    reboot(RB_POWER_OFF);
    require(0, "power off");
    return 1;
}

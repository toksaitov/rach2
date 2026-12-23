/*
 * guest.h: what the programs here need to run as process 1 of a guest that
 * run.sh boots, on Rach2 or on Linux: the file systems of the kernel, on Linux
 * the modules that /mods/list names, the words of the kernel's line, and the
 * mount of the file system under test at /mnt.
 */
#ifndef GUEST_H
#define GUEST_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static char guest_line[1024];

/** The number after `word`, such as "on.tmpfs=", on the kernel's line, or
 * `unless`. */
static int guest_word(const char *word, int unless)
{
    const char *at = strstr(guest_line, word);

    return at ? atoi(at + strlen(word)) : unless;
}

/** End the guest, after what was printed has left it. */
static void guest_end(void)
{
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    _exit(0);
}

/** End the guest when a step that must succeed did not. */
static void need(const char *what, int rc)
{
    if (rc < 0) {
        printf("%s: %s\n", what, strerror(errno));
        guest_end();
    }
}

/** Load the modules of /mods/list, in its order. */
static void guest_modules(void)
{
    char name[256], path[300];
    FILE *in = fopen("/mods/list", "r");
    int fd;

    while (in && fscanf(in, "%255s", name) == 1) {
        snprintf(path, sizeof(path), "/mods/%s", name);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            syscall(SYS_finit_module, fd, "", 0);
            close(fd);
        }
    }
    if (in) {
        fclose(in);
    }
}

/** Make the process the guest's first: its console, /proc, and the words. */
static void guest_begin(void)
{
    int fd;

    mkdir("/proc", 0555);
    mkdir("/mnt", 0755);
    if (access("/proc/cmdline", R_OK) != 0) {
        mkdir("/dev", 0755);
        mount("proc", "/proc", "proc", 0, NULL);
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        fd = open("/dev/console", O_WRONLY);
        dup2(fd, 1);
        guest_modules();
    }
    fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
    guest_line[fd >= 0 ? read(fd, guest_line, sizeof(guest_line) - 1) : 0] = 0;
    close(fd);
}

/** Mount the ext2 of the first disk at `where`. */
static void guest_disk(const char *where)
{
    static const char *const disks[] = {"/dev/disk0", "/dev/vda", "/dev/sda"};
    int i, tries;

    for (tries = 0; tries < 100; tries++) {
        for (i = 0; i < 3; i++) {
            if (access(disks[i], F_OK) == 0) {
                if (mount(disks[i], where, "ext2", 0, NULL) != 0) {
                    need("ext4", mount(disks[i], where, "ext4", 0, NULL));
                }
                return;
            }
        }
        usleep(50000);
    }
    need("a disk", -1);
}

/** Mount at /mnt a tmpfs of `inodes` inodes, or with on.tmpfs=0 the ext2 of the
 * first disk. With ps.file=1 what is printed goes to the file `results` of the
 * disk, where run.sh looks for it and no line of a kernel's log cuts it. */
static void guest_mount(int inodes)
{
    char options[32];
    int in_memory = guest_word("on.tmpfs=", 1);

    if (in_memory) {
        snprintf(options, sizeof(options), "nr_inodes=%d", inodes);
        need("tmpfs", mount("tmpfs", "/mnt", "tmpfs", 0, options));
    } else {
        guest_disk("/mnt");
    }
    if (guest_word("ps.file=", 0)) {
        if (in_memory) {
            mkdir("/out", 0755);
            guest_disk("/out");
        }
        if (!freopen(in_memory ? "/out/results" : "/mnt/results", "w", stdout)) {
            need("results", -1);
        }
    }
}

#endif

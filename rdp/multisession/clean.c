/*
 * clean.c: what rdp-login removes when a session ends: its mounts, its
 * processes and its runtime directory.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

#include "clean.h"

/* How long a program has to end by itself, in tenths of a second. */
#define GRACE 50

/** Undo the octal escapes of a path in mountinfo, in place. */
static void unescape(char *s)
{
    char *out = s;

    while (*s) {
        if (*s == '\\' && s[1] >= '0' && s[1] <= '3' && isdigit((unsigned char)s[2]) &&
            isdigit((unsigned char)s[3])) {
            *out++ = (char)((s[1] - '0') << 6 | (s[2] - '0') << 3 | (s[3] - '0'));
            s += 4;
        } else {
            *out++ = *s++;
        }
    }
    *out = '\0';
}

void clean_mounts(const char *dir)
{
    size_t len = strlen(dir), size = 0;
    char *line = NULL, *mounts[64];
    FILE *fp = fopen("/proc/self/mountinfo", "re");
    int n = 0;

    if (!fp)
        return;
    while (n < 64 && getline(&line, &size, fp) > 0) {
        char path[PATH_MAX];

        if (sscanf(line, "%*s %*s %*s %*s %4095s", path) != 1)
            continue;
        unescape(path);
        if (strncmp(path, dir, len) == 0 && path[len] == '/' && (mounts[n] = strdup(path)))
            n++;
    }
    free(line);
    fclose(fp);
    /* The last mounted first, since it may lie on an earlier one. */
    while (n-- > 0) {
        if (umount2(mounts[n], MNT_DETACH | UMOUNT_NOFOLLOW) < 0)
            fprintf(stderr, "rdp-login: %s: %s\n", mounts[n], strerror(errno));
        free(mounts[n]);
    }
}

/** The file that lists the processes of this one's session. Returns 0, or -1
 * when it is in none. */
static int session_procs(char *out, size_t size)
{
    char line[PATH_MAX], *name;
    FILE *fp = fopen("/proc/self/cgroup", "re");
    int n = -1;

    if (!fp)
        return -1;
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\n")] = '\0';
        if (strncmp(line, "0::/", 4) != 0)
            continue;
        name = strrchr(line, '/') + 1;
        /* Of the service itself nothing may be ended. */
        if (strncmp(name, "session-", 8) == 0 && strlen(name) > 6 &&
            strcmp(name + strlen(name) - 6, ".scope") == 0)
            n = snprintf(out, size, "/sys/fs/cgroup%s/cgroup.procs", line + 3);
    }
    fclose(fp);
    return n < 0 || (size_t)n >= size ? -1 : 0;
}

/** Send a signal to every process of the list but this one. Returns how many
 * there were. */
static int signal_all(const char *procs, int sig)
{
    FILE *fp = fopen(procs, "re");
    int pid, n = 0;

    if (!fp)
        return 0;
    while (fscanf(fp, "%d", &pid) == 1)
        if (pid > 0 && pid != getpid()) {
            kill(pid, sig);
            n++;
        }
    fclose(fp);
    return n;
}

void clean_processes(void)
{
    char procs[PATH_MAX + 32];
    int i;

    if (session_procs(procs, sizeof(procs)) < 0 || !signal_all(procs, SIGTERM))
        return;
    for (i = 0; i < GRACE; i++) {
        usleep(100000);
        if (!signal_all(procs, 0))
            return;
    }
    /* One that forks while it is killed is met again. */
    for (i = 0; i < GRACE && signal_all(procs, SIGKILL); i++)
        usleep(20000);
}

/** Remove one file or empty directory of the walk. */
static int remove_one(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
    (void)st;
    (void)type;
    (void)ftw;
    if (remove(path) < 0)
        fprintf(stderr, "rdp-login: %s: %s\n", path, strerror(errno));
    return 0;
}

void clean_directory(const struct passwd *pw, const char *dir)
{
    /* The user may have put a link to anything here: only what that user can
     * remove is removed. */
    if (setegid(pw->pw_gid) < 0 || seteuid(pw->pw_uid) < 0)
        return;
    nftw(dir, remove_one, 16, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
    if (seteuid(0) < 0 || setegid(0) < 0)
        _exit(1);
}

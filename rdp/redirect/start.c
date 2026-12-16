/*
 * start.c: starting and ending rdp-files, one at a time, since each takes
 * the same directory.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cliptypes.h"
#include "start.h"

/** In the child: run the rdp-files that lies beside this program. */
static void run(int sock)
{
    char path[PATH_MAX], dir[PATH_MAX], *slash;
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    sigset_t none;

    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    if (n < 0 || clip_files_dir(dir, sizeof(dir)) < 0)
        _exit(127);
    path[n] = '\0';
    slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) + sizeof("/rdp-files") > sizeof(path))
        _exit(127);
    strcpy(slash, "/rdp-files");
    /* Descriptor 3, the listening socket here, is the connection's there. */
    if ((sock == 3 ? 0 : dup2(sock, 3)) < 0)
        _exit(127);
    execl(path, "rdp-files", dir, (char *)NULL);
    fprintf(stderr, "rdp-session: rdp-files: %s\n", strerror(errno));
    _exit(127);
}

/** Start one for the connection that waits, if there is one. */
static void start(struct rdp_files *f)
{
    pid_t pid;

    if (f->next < 0)
        return;
    pid = fork();
    if (pid == 0)
        run(f->next);
    if (pid < 0)
        fprintf(stderr, "rdp-session: rdp-files: %s\n", strerror(errno));
    else
        f->pid = pid;
    close(f->next);
    f->next = -1;
}

void rdp_files_init(struct rdp_files *f)
{
    f->pid = 0;
    f->next = -1;
}

void rdp_files_give(struct rdp_files *f, int sock)
{
    if (f->next >= 0)
        close(f->next);
    f->next = sock;
    if (f->pid > 0)
        kill(f->pid, SIGTERM);
    else
        start(f);
}

void rdp_files_reap(struct rdp_files *f)
{
    if (f->pid > 0 && waitpid(f->pid, NULL, WNOHANG) == f->pid) {
        f->pid = 0;
        start(f);
    }
}

void rdp_files_stop(struct rdp_files *f)
{
    if (f->next >= 0)
        close(f->next);
    f->next = -1;
    if (f->pid > 0) {
        kill(f->pid, SIGTERM);
        waitpid(f->pid, NULL, 0);
    }
    f->pid = 0;
}

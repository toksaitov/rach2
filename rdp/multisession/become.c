/*
 * become.c: becoming a user whose desktop is about to start.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "become.h"

#define MAX_ENV 64

void rdp_close_from(int low)
{
    long max = sysconf(_SC_OPEN_MAX);
    int fd;

    if (max < 0 || max > 65536)
        max = 65536;
    for (fd = low; fd < max; fd++)
        close(fd);
}

/** Add NAME=VALUE to an environment that ends with NULL, unless NAME is there. */
static void add_env(char **envp, const char *pair)
{
    size_t name = strcspn(pair, "=") + 1;
    int n;

    for (n = 0; envp[n]; n++)
        if (strncmp(envp[n], pair, name) == 0)
            return;
    if (n < MAX_ENV - 1 && (envp[n] = strdup(pair)) == NULL)
        _exit(127);
}

/** The same from its two halves. */
static void set_env(char **envp, const char *name, const char *value)
{
    char *pair;

    if (asprintf(&pair, "%s=%s", name, value) < 0)
        _exit(127);
    add_env(envp, pair);
    free(pair);
}

void rdp_session_become(const struct passwd *pw, int lfd, const char *runtime, const char *program,
                        const char *desktop, char **more)
{
    /* The system's keyboards, which the desktop's keymap begins with, and
     * the GPU on which its compositor draws. */
    static const char *const kept[] = {
        "XKB_DEFAULT_RULES", "XKB_DEFAULT_MODEL", "XKB_DEFAULT_LAYOUT",
        "XKB_DEFAULT_VARIANT", "XKB_DEFAULT_OPTIONS", "RDP_RENDER_NODE",
    };
    int null = open("/dev/null", O_RDWR);
    char *envp[MAX_ENV] = {NULL};
    const char *value;
    size_t i;

    if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 || (lfd != 3 && dup2(lfd, 3) < 0))
        _exit(127);
    fcntl(3, F_SETFD, 0);
    rdp_close_from(4);
    setsid();
    if (geteuid() == 0 && (initgroups(pw->pw_name, pw->pw_gid) < 0 || setgid(pw->pw_gid) < 0 ||
                           setuid(pw->pw_uid) < 0)) {
        fprintf(stderr, "rdpd: cannot become %s: %s\n", pw->pw_name, strerror(errno));
        _exit(127);
    }
    if (chdir(pw->pw_dir) < 0 && chdir("/") < 0)
        _exit(127);
    set_env(envp, "HOME", pw->pw_dir);
    set_env(envp, "USER", pw->pw_name);
    set_env(envp, "LOGNAME", pw->pw_name);
    set_env(envp, "SHELL", pw->pw_shell);
    set_env(envp, "XDG_RUNTIME_DIR", runtime);
    /* fusermount3, which mounts for a user, is among NixOS's wrappers. */
    set_env(envp, "PATH",
            "/run/wrappers/bin:/run/current-system/sw/bin:/usr/local/bin:/usr/bin:/bin");
    set_env(envp, "XDG_SESSION_TYPE", "wayland");
    for (i = 0; i < sizeof(kept) / sizeof(kept[0]); i++)
        if ((value = getenv(kept[i])) != NULL)
            set_env(envp, kept[i], value);
    for (; more && *more; more++)
        add_env(envp, *more);
    execle(program, "rdp-session", "-d", desktop, (char *)NULL, envp);
    fprintf(stderr, "rdpd: %s: %s\n", program, strerror(errno));
    _exit(127);
}

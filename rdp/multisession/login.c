/*
 * login.c: rdp-login, a login session around a user's desktop. rdpd starts it
 * as root with the desktop's listening socket on descriptor 3. It opens a PAM
 * session, by which logind knows the desktop as the user's, remote and apart
 * from any other, starts rdp-session as the user in a runtime directory of
 * its own, and when that ends removes what is left of it: its mounts, its
 * processes and the directory.
 *
 * The password was checked by rdpd, so PAM is asked only whether the account
 * may log in now, and for the session.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "become.h"
#include "clean.h"

#define LISTEN_FD 3

/** Nobody is there to answer a question of PAM's. */
static int converse(int n, const struct pam_message **msg, struct pam_response **resp, void *arg)
{
    (void)n;
    (void)msg;
    (void)resp;
    (void)arg;
    return PAM_CONV_ERR;
}

/** Say what PAM refused and end. */
static void fail(pam_handle_t *pam, const char *what, int err)
{
    fprintf(stderr, "rdp-login: %s: %s\n", what, pam_strerror(pam, err));
    pam_end(pam, err);
    exit(1);
}

/** Open the PAM session of `pw` for a client at `host`. */
static pam_handle_t *open_session(const char *service, const struct passwd *pw, const char *host,
                                  const char *desktop)
{
    static const struct pam_conv conv = {converse, NULL};
    pam_handle_t *pam = NULL;
    char name[64];
    int err = pam_start(service, pw->pw_name, &conv, &pam);

    if (err != PAM_SUCCESS) {
        fprintf(stderr, "rdp-login: PAM does not start\n");
        exit(1);
    }
    snprintf(name, sizeof(name), "XDG_SESSION_DESKTOP=%s", desktop);
    if (host)
        pam_set_item(pam, PAM_RHOST, host);
    pam_putenv(pam, "XDG_SESSION_TYPE=wayland");
    pam_putenv(pam, "XDG_SESSION_CLASS=user");
    pam_putenv(pam, name);
    err = pam_acct_mgmt(pam, PAM_SILENT);
    if (err != PAM_SUCCESS)
        fail(pam, "the account may not log in", err);
    if (initgroups(pw->pw_name, pw->pw_gid) < 0)
        fail(pam, "the groups", PAM_SYSTEM_ERR);
    err = pam_setcred(pam, PAM_ESTABLISH_CRED | PAM_SILENT);
    if (err != PAM_SUCCESS)
        fail(pam, "the credentials", err);
    err = pam_open_session(pam, PAM_SILENT);
    if (err != PAM_SUCCESS)
        fail(pam, "the session", err);
    return pam;
}

/**
 * Make the session's own runtime directory: in the one logind made for the
 * user, or else in `fallback`. Returns 0 or -errno.
 */
static int make_runtime(pam_handle_t *pam, const struct passwd *pw, const char *fallback, char *out,
                        size_t size)
{
    const char *base = pam_getenv(pam, "XDG_RUNTIME_DIR");
    int err = 0;

    if (!base)
        base = fallback;
    if (snprintf(out, size, "%s/rdp-%d", base, (int)getpid()) >= (int)size)
        return -ENAMETOOLONG;
    /* As the user, whose directory it is and who could have put a link there. */
    if (setegid(pw->pw_gid) < 0 || seteuid(pw->pw_uid) < 0)
        return -errno;
    if (mkdir(out, 0700) < 0)
        err = -errno;
    if (seteuid(0) < 0 || setegid(0) < 0)
        _exit(1);
    return err;
}

/** Wait for the session's end, which a SIGTERM to this process asks for. */
static void wait_session(pid_t pid)
{
    sigset_t set;
    int sig;

    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGHUP);
    sigaddset(&set, SIGCHLD);
    while (waitpid(pid, NULL, WNOHANG) == 0)
        if (sigwait(&set, &sig) == 0 && sig != SIGCHLD)
            kill(pid, SIGTERM);
}

/** rdp-login -s SERVICE -p RDP-SESSION -d DESKTOP -r DIRECTORY [-h HOST] USER */
int main(int argc, char **argv)
{
    const char *service = NULL, *host = NULL, *desktop = NULL, *fallback = NULL, *program = NULL;
    const struct passwd *pw;
    char runtime[PATH_MAX];
    pam_handle_t *pam;
    sigset_t set, none;
    pid_t pid;
    int o, err;

    while ((o = getopt(argc, argv, "s:p:d:r:h:")) != -1) {
        if (o == 's')
            service = optarg;
        else if (o == 'p')
            program = optarg;
        else if (o == 'd')
            desktop = optarg;
        else if (o == 'r')
            fallback = optarg;
        else if (o == 'h')
            host = optarg;
    }
    if (!service || !program || !desktop || !fallback || optind != argc - 1 || geteuid() != 0 ||
        fcntl(LISTEN_FD, F_GETFD) < 0) {
        fprintf(stderr, "rdp-login: rdpd starts this program\n");
        return 2;
    }
    pw = getpwnam(argv[optind]);
    if (!pw || pw->pw_uid == 0)
        return 2;
    sigemptyset(&none);
    sigfillset(&set);
    sigdelset(&set, SIGSEGV);
    sigdelset(&set, SIGABRT);
    /* The modules of PAM start programs, which must not inherit the mask. */
    pam = open_session(service, pw, host, desktop);
    sigprocmask(SIG_BLOCK, &set, NULL);
    err = make_runtime(pam, pw, fallback, runtime, sizeof(runtime));
    if (err) {
        fprintf(stderr, "rdp-login: %s: %s\n", runtime, strerror(-err));
    } else {
        fprintf(stderr, "rdp-login: session %s of %s opens\n",
                pam_getenv(pam, "XDG_SESSION_ID") ? pam_getenv(pam, "XDG_SESSION_ID") : "-",
                pw->pw_name);
        pid = fork();
        if (pid == 0) {
            sigprocmask(SIG_SETMASK, &none, NULL);
            rdp_session_become(pw, LISTEN_FD, runtime, program, desktop, pam_getenvlist(pam));
        }
        /* The socket is the session's alone: once it ends, rdpd finds nobody
         * there and starts another. */
        close(LISTEN_FD);
        if (pid > 0)
            wait_session(pid);
        clean_mounts(runtime);
        clean_processes();
        clean_mounts(runtime);
        clean_directory(pw, runtime);
        fprintf(stderr, "rdp-login: session of %s closes\n", pw->pw_name);
    }
    pam_close_session(pam, PAM_SILENT);
    pam_setcred(pam, PAM_DELETE_CRED | PAM_SILENT);
    pam_end(pam, PAM_SUCCESS);
    return err ? 1 : 0;
}

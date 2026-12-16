/*
 * rdpd.c: the RDP service. It listens before anyone logs in, starts an
 * unprivileged process for each connection, checks the NTLMv2 responses
 * those processes forward against the users' RDP credentials, and hands an
 * authenticated connection to its user's session, which it starts when the
 * user has none.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <openssl/crypto.h>

#include "auth.h"
#include "proto.h"
#include "tcp.h"

#define RDPD_MAX_CONNS     64
/* How long a wrong response waits for its answer, so that a guesser gets
 * one try a second for each connection. */
#define RDPD_DENY_DELAY_MS 1000
/* The tries one connection has before it is closed. */
#define RDPD_MAX_FAILS     3

/** One connection's process, as rdpd knows it. */
struct conn {
    pid_t pid;
    int ctl;           /* the control socket, or -1 once it closed */
    char peer[64];     /* the client's address, for the log */
    char user[64];     /* the local user its client proved, "" before */
    uid_t uid;         /* that user's */
    int authed;        /* 1 once a response was right */
    uint32_t perms;    /* RDP_PERM_* of that user */
    int fails;         /* wrong responses so far */
    long long deny_at; /* when the delayed answer to a wrong one is due, ms */
};

/** What rdpd was started with. */
struct options {
    const char *addr;
    const char *port;
    const char *cert;
    const char *key;
    const char *credfile;
    const char *connuser;
    const char *desktop;
    const char *libexec;
    const char *rundir;
    const char *pidfile;
    uint32_t fps;
};

static struct options opt;
static struct conn conns[RDPD_MAX_CONNS];
static struct rdp_creds creds;
static struct stat creds_stat;
static char *cert_pem, *key_pem;
static size_t cert_len, key_len;
static char hostname[64];

/** Milliseconds of the monotonic clock. */
static long long now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/** Read a whole file of at most 1 MiB. Returns 0 or -errno. */
static int read_file(const char *path, char **out, size_t *len)
{
    FILE *fp = fopen(path, "re");
    char *buf;
    size_t n;

    if (!fp)
        return -errno;
    buf = malloc(1 << 20);
    if (!buf) {
        fclose(fp);
        return -ENOMEM;
    }
    n = fread(buf, 1, (1 << 20) - 1, fp);
    if (ferror(fp) || !feof(fp)) {
        fclose(fp);
        free(buf);
        return -EFBIG;
    }
    fclose(fp);
    buf[n] = '\0';
    *out = buf;
    *len = n + 1;
    return 0;
}

/**
 * Read the credentials again when the file changed since the last read, or
 * when `force`. Returns 1 when they were read again.
 */
static int creds_refresh(int force)
{
    struct rdp_creds fresh;
    struct stat st;
    int err;

    if (stat(opt.credfile, &st) < 0)
        memset(&st, 0, sizeof(st));
    if (!force && st.st_ino == creds_stat.st_ino &&
        st.st_mtim.tv_sec == creds_stat.st_mtim.tv_sec &&
        st.st_mtim.tv_nsec == creds_stat.st_mtim.tv_nsec && st.st_size == creds_stat.st_size)
        return 0;
    /* The verifiers are as good as passwords: a file others can read or
     * write, or that another user owns, is not taken. */
    if (st.st_ino && ((st.st_mode & 077) || st.st_uid != geteuid())) {
        fprintf(stderr, "rdpd: %s: open to other users; the credentials read before stay\n",
                opt.credfile);
        creds_stat = st;
        return 0;
    }
    err = rdp_creds_load(opt.credfile, &fresh);
    if (err) {
        fprintf(stderr, "rdpd: %s: %s; the credentials read before stay\n", opt.credfile,
                strerror(-err));
        return 0;
    }
    rdp_creds_free(&creds);
    creds = fresh;
    creds_stat = st;
    return 1;
}

/** End the connections whose users lost their credentials. */
static void enforce_revocations(void)
{
    int i;

    for (i = 0; i < RDPD_MAX_CONNS; i++) {
        struct conn *c = &conns[i];

        if (c->pid > 0 && c->authed && !rdp_creds_find(&creds, c->user)) {
            fprintf(stderr, "rdpd: revoke: ending %s's connection from %s\n", c->user, c->peer);
            kill(c->pid, SIGTERM);
        }
    }
}

/** Send a message to a connection, closing its control socket on failure. */
static void conn_send(struct conn *c, uint32_t type, const void *body, size_t len, const int *fds,
                      int nfds)
{
    int err;

    if (c->ctl < 0)
        return;
    err = rdp_msg_send(c->ctl, type, body, len, fds, nfds);
    if (err) {
        fprintf(stderr, "rdpd: connection %d: %s\n", (int)c->pid, strerror(-err));
        close(c->ctl);
        c->ctl = -1;
    }
}

/** Close every descriptor from `low` up, in a child before exec. */
static void close_from(int low)
{
    long max = sysconf(_SC_OPEN_MAX);
    int fd;

    if (max < 0 || max > 65536)
        max = 65536;
    for (fd = low; fd < max; fd++)
        close(fd);
}

/** The path of a program of the libexec directory, in a static buffer. */
static const char *libexec_path(const char *name)
{
    static char path[PATH_MAX];

    snprintf(path, sizeof(path), "%s/%s", opt.libexec, name);
    return path;
}

/**
 * In the child of a new connection: become the unprivileged account, put
 * the client's socket on 3 and the control socket on 4, and run
 * rdp-connection.
 */
static void exec_connection(int client, int ctl)
{
    int null = open("/dev/null", O_RDWR);
    const char *home = getenv("HOME");

    /* FreeRDP logs to stdout, which goes to rdpd's log with stderr. */
    if (null < 0 || dup2(null, 0) < 0 || dup2(2, 1) < 0)
        _exit(127);
    if (dup2(client, 3) < 0 || dup2(ctl, 4) < 0)
        _exit(127);
    close_from(5);
    if (geteuid() == 0) {
        struct passwd *pw = getpwnam(opt.connuser);

        if (!pw || setgroups(0, NULL) < 0 || setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0) {
            fprintf(stderr, "rdpd: cannot become %s: %s\n", opt.connuser, strerror(errno));
            _exit(127);
        }
        home = pw->pw_dir;
    }
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());

        home = pw && pw->pw_dir[0] ? pw->pw_dir : "/var/empty";
    }
    if (setenv("HOME", home, 1) < 0) {
        fprintf(stderr, "rdpd: cannot set the connection's home: %s\n", strerror(errno));
        _exit(127);
    }
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    execl(libexec_path("rdp-connection"), "rdp-connection", (char *)NULL);
    fprintf(stderr, "rdpd: %s: %s\n", libexec_path("rdp-connection"), strerror(errno));
    _exit(127);
}

/** Accept a client and start its connection's process. */
static void accept_client(int lfd)
{
    struct rdp_msg_setup setup;
    struct conn *c = NULL;
    int client, pair[2], i;
    pid_t pid;

    client = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (client < 0)
        return;
    for (i = 0; i < RDPD_MAX_CONNS && !c; i++)
        if (conns[i].pid == 0)
            c = &conns[i];
    if (!c) {
        fprintf(stderr, "rdpd: refusing a client: %d connections already\n", RDPD_MAX_CONNS);
        close(client);
        return;
    }
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) {
        close(client);
        return;
    }
    rdp_tcp_tune(client);
    memset(c, 0, sizeof(*c));
    rdp_tcp_peer(client, c->peer, sizeof(c->peer));
    pid = fork();
    if (pid == 0) {
        sigset_t none;

        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        exec_connection(client, pair[1]);
    }
    close(client);
    close(pair[1]);
    if (pid < 0) {
        fprintf(stderr, "rdpd: fork: %s\n", strerror(errno));
        close(pair[0]);
        return;
    }
    c->pid = pid;
    c->ctl = pair[0];
    c->deny_at = 0;
    fprintf(stderr, "rdpd: connection %d: from %s\n", (int)pid, c->peer);
    memset(&setup, 0, sizeof(setup));
    setup.fps = opt.fps;
    snprintf(setup.hostname, sizeof(setup.hostname), "%s", hostname);
    conn_send(c, RDP_MSG_SETUP, &setup, sizeof(setup), NULL, 0);
    conn_send(c, RDP_MSG_PEM, cert_pem, cert_len, NULL, 0);
    conn_send(c, RDP_MSG_PEM, key_pem, key_len, NULL, 0);
}

/** Check a forwarded NTLMv2 response. */
static void handle_check(struct conn *c, const struct rdp_msg *m)
{
    const struct rdp_msg_check *q = (const void *)m->body;
    struct rdp_msg_checked a;
    const struct rdp_cred *cred;
    const char *why = "no credential";
    char user[RDP_NAME_MAX], domain[RDP_NAME_MAX];
    int ok = 0;

    memset(&a, 0, sizeof(a));
    if (!rdp_msg_fits(m, sizeof(*q)) || q->proof_len > sizeof(q->proof) || c->authed) {
        fprintf(stderr, "rdpd: connection %d: a malformed check\n", (int)c->pid);
        kill(c->pid, SIGTERM);
        return;
    }
    memcpy(user, q->user, sizeof(user));
    memcpy(domain, q->domain, sizeof(domain));
    user[sizeof(user) - 1] = domain[sizeof(domain) - 1] = '\0';
    creds_refresh(0);
    cred = rdp_creds_find(&creds, user);
    if (cred && rdp_account_usable(cred, &why) == 0) {
        int r = rdp_ntlmv2_check(cred->nthash, user, domain, q->proof, q->proof_len, q->ntproofstr,
                                 a.basekey);

        why = r == 1 ? NULL : "a wrong password";
        ok = r == 1;
    }
    if (ok && geteuid() != 0 && cred->uid != geteuid()) {
        why = "rdpd runs unprivileged and serves only its own user";
        ok = 0;
    }
    if (ok) {
        a.ok = 1;
        a.perms = cred->perms;
        c->perms = cred->perms;
        snprintf(a.user, sizeof(a.user), "%s", cred->user);
        snprintf(c->user, sizeof(c->user), "%s", cred->user);
        c->uid = cred->uid;
        c->authed = 1;
        fprintf(stderr, "rdpd: connection %d: %s proved their password\n", (int)c->pid, c->user);
        conn_send(c, RDP_MSG_CHECKED, &a, sizeof(a), NULL, 0);
    } else {
        fprintf(stderr, "rdpd: connection %d: denied %s from %s: %s\n", (int)c->pid, user, c->peer,
                why);
        c->fails++;
        c->deny_at = now_ms() + RDPD_DENY_DELAY_MS;
    }
    OPENSSL_cleanse(&a, sizeof(a));
}

/** Make the directory `path`, mode `mode`, owned by `uid`, if it is not there. */
static int make_dir(const char *path, mode_t mode, uid_t uid, gid_t gid)
{
    struct stat st;

    if (mkdir(path, mode) < 0 && errno != EEXIST)
        return -errno;
    if (lstat(path, &st) < 0)
        return -errno;
    if (!S_ISDIR(st.st_mode))
        return -ENOTDIR;
    if (geteuid() == 0 && (st.st_uid != uid || (st.st_mode & 07777) != mode)) {
        if (chown(path, uid, gid) < 0 || chmod(path, mode) < 0)
            return -errno;
    }
    return 0;
}

/**
 * In the child of a new session: become the user, with the session's
 * listening socket on 3, and run rdp-session.
 */
static void exec_session(const struct passwd *pw, int lfd, const char *runtime)
{
    int null = open("/dev/null", O_RDWR);
    char env_home[PATH_MAX + 8], env_user[80], env_logname[80], env_shell[PATH_MAX + 8],
        env_rt[PATH_MAX + 20];
    char *envp[8];

    if (null < 0 || dup2(null, 0) < 0 || dup2(null, 1) < 0 || dup2(lfd, 3) < 0)
        _exit(127);
    close_from(4);
    setsid();
    if (geteuid() == 0 && (initgroups(pw->pw_name, pw->pw_gid) < 0 || setgid(pw->pw_gid) < 0 ||
                           setuid(pw->pw_uid) < 0)) {
        fprintf(stderr, "rdpd: cannot become %s: %s\n", pw->pw_name, strerror(errno));
        _exit(127);
    }
    if (chdir(pw->pw_dir) < 0 && chdir("/") < 0)
        _exit(127);
    snprintf(env_home, sizeof(env_home), "HOME=%s", pw->pw_dir);
    snprintf(env_user, sizeof(env_user), "USER=%s", pw->pw_name);
    snprintf(env_logname, sizeof(env_logname), "LOGNAME=%s", pw->pw_name);
    snprintf(env_shell, sizeof(env_shell), "SHELL=%s", pw->pw_shell);
    snprintf(env_rt, sizeof(env_rt), "XDG_RUNTIME_DIR=%s", runtime);
    envp[0] = env_home;
    envp[1] = env_user;
    envp[2] = env_logname;
    envp[3] = env_shell;
    envp[4] = env_rt;
    envp[5] = (char *)"PATH=/run/current-system/sw/bin:/usr/local/bin:/usr/bin:/bin";
    envp[6] = (char *)"XDG_SESSION_TYPE=wayland";
    envp[7] = NULL;
    execle(libexec_path("rdp-session"), "rdp-session", "-d", opt.desktop, (char *)NULL, envp);
    fprintf(stderr, "rdpd: %s: %s\n", libexec_path("rdp-session"), strerror(errno));
    _exit(127);
}

/**
 * Start a session for `pw`: a listening socket at `path`, which the session
 * takes, and its runtime directory. Returns 0 or -errno.
 */
static int start_session(const struct passwd *pw, const char *path)
{
    struct sockaddr_un sa;
    char runtime[PATH_MAX];
    struct stat st;
    int lfd, err;
    pid_t pid;

    /* The user's own /run/user/UID when it is there; an unprivileged rdpd,
     * a test's, keeps it under its own run directory. */
    snprintf(runtime, sizeof(runtime), "/run/user/%u", (unsigned)pw->pw_uid);
    if (strcmp(opt.desktop, "xfce") == 0 || geteuid() != 0 || stat(runtime, &st) < 0 ||
        st.st_uid != pw->pw_uid) {
        snprintf(runtime, sizeof(runtime), "%s/runtime-%u", opt.rundir, (unsigned)pw->pw_uid);
        err = make_dir(runtime, 0700, pw->pw_uid, pw->pw_gid);
        if (err)
            return err;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path))
        return -ENAMETOOLONG;
    strcpy(sa.sun_path, path);
    lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (lfd < 0)
        return -errno;
    unlink(path);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(lfd, 8) < 0) {
        err = -errno;
        close(lfd);
        return err;
    }
    pid = fork();
    if (pid == 0) {
        sigset_t none;

        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        exec_session(pw, lfd, runtime);
    }
    close(lfd);
    if (pid < 0) {
        err = -errno;
        unlink(path);
        return err;
    }
    fprintf(stderr, "rdpd: session %d: started for %s\n", (int)pid, pw->pw_name);
    return 0;
}

/**
 * Connect to the session of `uid`, starting one when it has none. Only rdpd
 * makes the sockets of the sessions' directory, which nobody else may enter,
 * so whatever answers there is the user's session. Returns the connected
 * socket or -errno.
 */
static int reach_session(const struct passwd *pw)
{
    struct sockaddr_un sa;
    char path[PATH_MAX];
    int fd, err, tries;

    snprintf(path, sizeof(path), "%s/sessions/%u", opt.rundir, (unsigned)pw->pw_uid);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path))
        return -ENAMETOOLONG;
    strcpy(sa.sun_path, path);
    for (tries = 0; tries < 2; tries++) {
        fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return -errno;
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
            return fd;
        err = -errno;
        close(fd);
        if (err != -ENOENT && err != -ECONNREFUSED)
            return err;
        if (tries == 0) {
            err = start_session(pw, path);
            if (err)
                return err;
        }
    }
    return err;
}

/** Give an authenticated connection its user's session. */
static void handle_attach(struct conn *c, const struct rdp_msg *m)
{
    const struct rdp_msg_attach *q = (const void *)m->body;
    struct rdp_msg_attached a;
    struct passwd *pw;
    int fd;

    memset(&a, 0, sizeof(a));
    if (!c->authed || !rdp_msg_fits(m, sizeof(*q))) {
        fprintf(stderr, "rdpd: connection %d: asked for a session before a logon\n", (int)c->pid);
        kill(c->pid, SIGTERM);
        return;
    }
    if (q->flags & RDP_ATTACH_SCREEN) {
        /* The machine's own screen is a desktop of its own, which a user
         * reaches only by a permission rdp-cred allow grants. */
        snprintf(a.reason, sizeof(a.reason), "%s",
                 c->perms & RDP_PERM_SCREEN ? "this rdpd serves no screen of the machine"
                                            : "no permission for the machine's screen");
        fprintf(stderr, "rdpd: connection %d: %s: %s\n", (int)c->pid, c->user, a.reason);
        conn_send(c, RDP_MSG_ATTACHED, &a, sizeof(a), NULL, 0);
        return;
    }
    pw = getpwnam(c->user);
    if (!pw || pw->pw_uid != c->uid) {
        snprintf(a.reason, sizeof(a.reason), "the account changed");
        conn_send(c, RDP_MSG_ATTACHED, &a, sizeof(a), NULL, 0);
        return;
    }
    fd = reach_session(pw);
    if (fd < 0) {
        snprintf(a.reason, sizeof(a.reason), "no session: %s", strerror(-fd));
        fprintf(stderr, "rdpd: connection %d: %s: %s\n", (int)c->pid, c->user, a.reason);
        conn_send(c, RDP_MSG_ATTACHED, &a, sizeof(a), NULL, 0);
        return;
    }
    a.ok = 1;
    conn_send(c, RDP_MSG_ATTACHED, &a, sizeof(a), &fd, 1);
    close(fd);
    fprintf(stderr, "rdpd: connection %d: attached to %s's session\n", (int)c->pid, c->user);
}

/** Read a message from a connection's control socket. */
static void conn_readable(struct conn *c)
{
    static struct rdp_msg m;
    int r = rdp_msg_recv(c->ctl, &m);

    if (r == -EAGAIN)
        return;
    if (r <= 0) {
        close(c->ctl);
        c->ctl = -1;
        return;
    }
    if (c->deny_at) {
        /* Nothing is read from a connection while it waits for a denial. */
        rdp_msg_close_fds(&m);
        return;
    }
    if (m.hdr.type == RDP_MSG_CHECK)
        handle_check(c, &m);
    else if (m.hdr.type == RDP_MSG_ATTACH)
        handle_attach(c, &m);
    else
        fprintf(stderr, "rdpd: connection %d: an unknown message %u\n", (int)c->pid, m.hdr.type);
    rdp_msg_close_fds(&m);
}

/** Send the delayed denials whose time has come. */
static void send_denials(void)
{
    long long now = now_ms();
    int i;

    for (i = 0; i < RDPD_MAX_CONNS; i++) {
        struct conn *c = &conns[i];
        struct rdp_msg_checked a;

        if (c->pid <= 0 || !c->deny_at || c->deny_at > now)
            continue;
        c->deny_at = 0;
        memset(&a, 0, sizeof(a));
        conn_send(c, RDP_MSG_CHECKED, &a, sizeof(a), NULL, 0);
        if (c->fails >= RDPD_MAX_FAILS) {
            fprintf(stderr, "rdpd: connection %d: %d wrong passwords; closing\n", (int)c->pid,
                    c->fails);
            kill(c->pid, SIGTERM);
        }
    }
}

/** Reap children, and forget the connections that ended. */
static void reap(void)
{
    int status, i;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (i = 0; i < RDPD_MAX_CONNS; i++) {
            struct conn *c = &conns[i];

            if (c->pid != pid)
                continue;
            if (WIFSIGNALED(status))
                fprintf(stderr, "rdpd: connection %d: ended by signal %d\n", (int)pid,
                        WTERMSIG(status));
            else
                fprintf(stderr, "rdpd: connection %d: ended\n", (int)pid);
            if (c->ctl >= 0)
                close(c->ctl);
            memset(c, 0, sizeof(*c));
            c->ctl = -1;
        }
    }
}

/** Print the usage and exit 2. */
static void usage(void)
{
    fprintf(stderr, "usage: rdpd -c CERT -k KEY [-a ADDR] [-p PORT] [-f CREDENTIALS] [-u USER]\n"
                    "            [-d DESKTOP] [-L LIBEXEC] [-r RUNDIR] [-P PIDFILE] [-F 30|60]\n");
    exit(2);
}

/** The directory of the running program, for its sibling programs. */
static const char *own_dir(void)
{
    static char dir[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", dir, sizeof(dir) - 1);
    char *slash;

    if (n <= 0)
        return ".";
    dir[n] = '\0';
    slash = strrchr(dir, '/');
    if (slash)
        *slash = '\0';
    return dir;
}

/** Read the options into `opt`. */
static void parse_options(int argc, char **argv)
{
    int o;

    opt.port = "3389";
    opt.credfile = RDP_CRED_FILE;
    opt.connuser = "rdp";
    opt.desktop = "memory";
    opt.rundir = "/run/rdp";
    opt.pidfile = NULL;
    opt.fps = 30;
    while ((o = getopt(argc, argv, "a:p:c:k:f:u:d:L:r:P:F:")) != -1) {
        switch (o) {
        case 'a':
            opt.addr = optarg;
            break;
        case 'p':
            opt.port = optarg;
            break;
        case 'c':
            opt.cert = optarg;
            break;
        case 'k':
            opt.key = optarg;
            break;
        case 'f':
            opt.credfile = optarg;
            break;
        case 'u':
            opt.connuser = optarg;
            break;
        case 'd':
            opt.desktop = optarg;
            break;
        case 'L':
            opt.libexec = optarg;
            break;
        case 'r':
            opt.rundir = optarg;
            break;
        case 'P':
            opt.pidfile = optarg;
            break;
        case 'F':
            if (strcmp(optarg, "30") != 0 && strcmp(optarg, "60") != 0)
                usage();
            opt.fps = (uint32_t)atoi(optarg);
            break;
        default:
            usage();
        }
    }
    if (!opt.cert || !opt.key || optind != argc)
        usage();
    if (!opt.libexec)
        opt.libexec = own_dir();
}

/** Read the certificate and key, and make the run directory. */
static void setup(void)
{
    char path[PATH_MAX];
    int err;

    err = read_file(opt.cert, &cert_pem, &cert_len);
    if (!err)
        err = read_file(opt.key, &key_pem, &key_len);
    if (err) {
        fprintf(stderr, "rdpd: %s: %s\n", cert_pem ? opt.key : opt.cert, strerror(-err));
        exit(1);
    }
    if (geteuid() == 0 && !getpwnam(opt.connuser)) {
        fprintf(stderr, "rdpd: %s: no such account to run connections as\n", opt.connuser);
        exit(1);
    }
    snprintf(path, sizeof(path), "%s/sessions", opt.rundir);
    err = make_dir(opt.rundir, 0755, geteuid(), getegid());
    if (!err)
        err = make_dir(path, 0700, geteuid(), getegid());
    if (err) {
        fprintf(stderr, "rdpd: %s: %s\n", path, strerror(-err));
        exit(1);
    }
    if (gethostname(hostname, sizeof(hostname) - 1) < 0)
        snprintf(hostname, sizeof(hostname), "rach2");
    creds_refresh(1);
    if (opt.pidfile) {
        FILE *fp = fopen(opt.pidfile, "we");

        if (fp) {
            fprintf(fp, "%d\n", (int)getpid());
            fclose(fp);
        }
    }
}

/** Poll the listeners, the signals and the connections until SIGTERM. */
static int serve(const int *lfds, int nl, int sfd)
{
    struct pollfd pfd[RDP_TCP_MAX_LISTEN + 1 + RDPD_MAX_CONNS];
    int map[RDPD_MAX_CONNS];

    for (;;) {
        int n = 0, i, timeout = -1, nc = 0;
        long long now = now_ms();

        for (i = 0; i < nl; i++) {
            pfd[n].fd = lfds[i];
            pfd[n++].events = POLLIN;
        }
        pfd[n].fd = sfd;
        pfd[n++].events = POLLIN;
        for (i = 0; i < RDPD_MAX_CONNS; i++) {
            if (conns[i].pid <= 0)
                continue;
            if (conns[i].deny_at) {
                long long wait = conns[i].deny_at - now;

                if (wait < 0)
                    wait = 0;
                if (timeout < 0 || wait < timeout)
                    timeout = (int)wait;
            }
            if (conns[i].ctl < 0)
                continue;
            map[nc++] = i;
            pfd[n].fd = conns[i].ctl;
            pfd[n++].events = POLLIN;
        }
        if (poll(pfd, (nfds_t)n, timeout) < 0 && errno != EINTR) {
            fprintf(stderr, "rdpd: poll: %s\n", strerror(errno));
            return 1;
        }
        if (pfd[nl].revents & POLLIN) {
            struct signalfd_siginfo si;

            while (read(sfd, &si, sizeof(si)) == sizeof(si)) {
                if (si.ssi_signo == SIGCHLD) {
                    reap();
                } else if (si.ssi_signo == SIGHUP) {
                    creds_refresh(1);
                    enforce_revocations();
                } else {
                    fprintf(stderr, "rdpd: stopping on signal %u\n", si.ssi_signo);
                    return 0;
                }
            }
        }
        for (i = 0; i < nc; i++)
            if (pfd[nl + 1 + i].revents && conns[map[i]].ctl >= 0)
                conn_readable(&conns[map[i]]);
        send_denials();
        for (i = 0; i < nl; i++)
            if (pfd[i].revents & POLLIN)
                accept_client(lfds[i]);
        if (creds_refresh(0))
            enforce_revocations();
    }
}

/** rdpd: see usage(). */
int main(int argc, char **argv)
{
    int lfds[RDP_TCP_MAX_LISTEN], nl, sfd, i, rc;
    sigset_t mask;

    parse_options(argc, argv);
    setup();
    for (i = 0; i < RDPD_MAX_CONNS; i++)
        conns[i].ctl = -1;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);
    sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    nl = rdp_tcp_listen(opt.addr, opt.port, lfds);
    if (nl < 0 || sfd < 0)
        return 1;
    fprintf(stderr, "rdpd: listening on %s port %d\n", opt.addr ? opt.addr : "every address",
            rdp_tcp_port(lfds[0]));
    rc = serve(lfds, nl, sfd);
    for (i = 0; i < RDPD_MAX_CONNS; i++)
        if (conns[i].pid > 0)
            kill(conns[i].pid, SIGTERM);
    if (opt.pidfile)
        unlink(opt.pidfile);
    return rc;
}

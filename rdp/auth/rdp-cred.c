/*
 * rdp-cred.c: rdp-cred, which enrols a local user's RDP credential, revokes
 * it, grants and takes back its permissions, and lists who has one.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <openssl/crypto.h>

#include "auth.h"

/* The file whose process rdp-cred tells of a change, when it has one. */
#define RDPD_PID_FILE "/run/rdpd.pid"

/** Print the usage and return 2. */
static int usage(void)
{
    fprintf(stderr, "usage: rdp-cred [-f FILE] [-p PIDFILE] add [-s] USER\n"
                    "       rdp-cred [-f FILE] [-p PIDFILE] revoke USER\n"
                    "       rdp-cred [-f FILE] [-p PIDFILE] allow|deny USER PERMISSION\n"
                    "       rdp-cred [-f FILE] list\n"
                    "permissions: microphone, screen, files, drives\n");
    return 2;
}

/**
 * Read one line into `buf`, without its newline, from the terminal with echo
 * off when `tty`, else from stdin. Returns 0, -1 at the end of input, or -2
 * for a line longer than `size` - 1 bytes, whose rest is read and dropped.
 */
static int read_line(const char *prompt, int tty, char *buf, size_t size)
{
    struct termios old, quiet;
    int restore = 0, rc = 0, ch;
    size_t len;

    if (tty) {
        fputs(prompt, stderr);
        fflush(stderr);
        if (tcgetattr(STDIN_FILENO, &old) == 0) {
            quiet = old;
            quiet.c_lflag &= ~(tcflag_t)ECHO;
            restore = tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet) == 0;
        }
    }
    if (!fgets(buf, (int)size, stdin)) {
        buf[0] = '\0';
        rc = -1;
    }
    len = strlen(buf);
    if (len && buf[len - 1] == '\n') {
        buf[--len] = '\0';
    } else if (!rc && len == size - 1 && (ch = getchar()) != EOF && ch != '\n') {
        while ((ch = getchar()) != EOF && ch != '\n')
            ;
        rc = -2;
    }
    if (restore) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
        if (rc != -1)
            fputc('\n', stderr);
    }
    return rc;
}

/** The characters of a string of UTF-8: its bytes that begin one. */
static size_t characters(const char *s)
{
    size_t n = 0;

    for (; *s; s++)
        n += ((unsigned char)*s & 0xc0) != 0x80;
    return n;
}

/**
 * Take the lock of the credentials file `path`: `path`.lock, which no rename
 * replaces, held so that one rdp-cred at a time reads the file, changes it
 * and writes it anew. Returns its descriptor, which close(2) lets go, or
 * -errno.
 */
static int lock_creds(const char *path)
{
    char name[4096];
    int fd, err;

    if (snprintf(name, sizeof(name), "%s.lock", path) >= (int)sizeof(name))
        return -ENAMETOOLONG;
    fd = open(name, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    while (flock(fd, LOCK_EX) < 0) {
        if (errno != EINTR) {
            err = -errno;
            close(fd);
            return err;
        }
    }
    return fd;
}

/**
 * Lock the file of credentials and read it. Returns the lock's descriptor,
 * or -1 with a message.
 */
static int open_creds(const char *file, struct rdp_creds *creds)
{
    int fd = lock_creds(file), err;

    if (fd < 0) {
        fprintf(stderr, "rdp-cred: %s.lock: %s\n", file, strerror(-fd));
        return -1;
    }
    err = rdp_creds_load(file, creds);
    if (err) {
        fprintf(stderr, "rdp-cred: %s: %s\n", file, strerror(-err));
        close(fd);
        return -1;
    }
    return fd;
}

/** Signal the rdpd whose pid the file names, so that it reads the change. */
static void tell_rdpd(const char *pidfile)
{
    FILE *fp = fopen(pidfile, "re");
    long pid = 0;

    if (!fp)
        return;
    if (fscanf(fp, "%ld", &pid) == 1 && pid > 1 && kill((pid_t)pid, SIGHUP) != 0)
        fprintf(stderr, "rdp-cred: rdpd %ld: %s\n", pid, strerror(errno));
    fclose(fp);
}

/** Ask for the password, twice on a terminal, and set its hash in `c`. */
static int ask_password(int from_stdin, struct rdp_cred *c)
{
    char pw[512], again[512];
    int tty = !from_stdin && isatty(STDIN_FILENO), rc = 1, r;

    again[0] = '\0';
    r = read_line("RDP password: ", tty, pw, sizeof(pw));
    if (r == -1) {
        fprintf(stderr, "rdp-cred: no password given\n");
    } else if (r == -2) {
        fprintf(stderr, "rdp-cred: the password is longer than %zu bytes\n", sizeof(pw) - 1);
    } else if (tty &&
               (read_line("Again: ", tty, again, sizeof(again)) != 0 || strcmp(pw, again) != 0)) {
        fprintf(stderr, "rdp-cred: the passwords differ\n");
    } else if (rdp_nt_hash(pw, c->nthash) < 0) {
        fprintf(stderr, "rdp-cred: the password is not UTF-8\n");
    } else if (characters(pw) < RDP_CRED_MIN_PASSWORD) {
        fprintf(stderr, "rdp-cred: the password is shorter than %d characters\n",
                RDP_CRED_MIN_PASSWORD);
    } else {
        rc = 0;
    }
    OPENSSL_cleanse(pw, sizeof(pw));
    OPENSSL_cleanse(again, sizeof(again));
    return rc;
}

/** Write the credentials anew. Returns 0, or 1 with a message. */
static int save_creds(const char *file, const struct rdp_creds *creds)
{
    int err = rdp_creds_save(file, creds);

    if (err)
        fprintf(stderr, "rdp-cred: %s: %s\n", file, strerror(-err));
    return err ? 1 : 0;
}

/**
 * rdp-cred add [-s] USER. The password is asked for before the file is read,
 * under its lock, so that no change made while the user types is lost.
 */
static int cmd_add(const char *file, int from_stdin, const char *user)
{
    struct rdp_creds creds;
    struct rdp_cred c, *grown;
    const struct rdp_cred *old;
    struct passwd *pw;
    int fd, rc = 1;

    pw = getpwnam(user);
    if (!pw) {
        fprintf(stderr, "rdp-cred: %s: no such account\n", user);
        return 1;
    }
    if (strlen(user) >= sizeof(c.user) || strchr(user, ':')) {
        fprintf(stderr, "rdp-cred: %s: a name rdp-cred cannot keep\n", user);
        return 1;
    }
    memset(&c, 0, sizeof(c));
    strcpy(c.user, user);
    c.uid = pw->pw_uid;
    if (ask_password(from_stdin, &c))
        return 1;
    fd = open_creds(file, &creds);
    if (fd < 0) {
        OPENSSL_cleanse(&c, sizeof(c));
        return 1;
    }
    old = rdp_creds_find(&creds, user);
    if (old) {
        c.perms = old->perms;
        creds.cred[old - creds.cred] = c;
        rc = 0;
    } else if ((grown = realloc(creds.cred, (creds.n + 1) * sizeof(*grown)))) {
        creds.cred = grown;
        creds.cred[creds.n++] = c;
        rc = 0;
    } else {
        fprintf(stderr, "rdp-cred: out of memory\n");
    }
    OPENSSL_cleanse(&c, sizeof(c));
    if (!rc)
        rc = save_creds(file, &creds);
    rdp_creds_free(&creds);
    close(fd);
    if (!rc)
        printf("rdp-cred: %s: enrolled\n", user);
    return rc;
}

/** rdp-cred revoke USER */
static int cmd_revoke(const char *file, const char *user)
{
    struct rdp_creds creds;
    const struct rdp_cred *c;
    size_t i;
    int fd = open_creds(file, &creds), rc = 1;

    if (fd < 0)
        return 1;
    c = rdp_creds_find(&creds, user);
    if (c) {
        i = (size_t)(c - creds.cred);
        OPENSSL_cleanse(&creds.cred[i], sizeof(creds.cred[i]));
        memmove(&creds.cred[i], &creds.cred[i + 1], (creds.n - i - 1) * sizeof(creds.cred[i]));
        creds.n--;
        rc = save_creds(file, &creds);
    } else {
        fprintf(stderr, "rdp-cred: %s: has no credential\n", user);
    }
    rdp_creds_free(&creds);
    close(fd);
    if (!rc)
        printf("rdp-cred: %s: revoked\n", user);
    return rc;
}

/** rdp-cred allow|deny USER PERMISSION */
static int cmd_perm(const char *file, int allow, const char *user, const char *perm)
{
    struct rdp_creds creds;
    const struct rdp_cred *c;
    uint32_t bit = rdp_perm_bit(perm);
    struct rdp_cred *w;
    int fd, rc = 1;

    if (!bit) {
        fprintf(stderr, "rdp-cred: %s: no such permission\n", perm);
        return 2;
    }
    fd = open_creds(file, &creds);
    if (fd < 0)
        return 1;
    c = rdp_creds_find(&creds, user);
    if (c) {
        w = &creds.cred[c - creds.cred];
        if (allow)
            w->perms |= bit;
        else
            w->perms &= ~bit;
        rc = save_creds(file, &creds);
    } else {
        fprintf(stderr, "rdp-cred: %s: has no credential\n", user);
    }
    rdp_creds_free(&creds);
    close(fd);
    if (!rc)
        printf("rdp-cred: %s: %s %s\n", user, allow ? "allowed" : "denied", perm);
    return rc;
}

/** rdp-cred list: each user with its permissions. */
static int cmd_list(const char *file)
{
    struct rdp_creds creds;
    size_t i;
    int err = rdp_creds_load(file, &creds);

    if (err) {
        fprintf(stderr, "rdp-cred: %s: %s\n", file, strerror(-err));
        return 1;
    }
    for (i = 0; i < creds.n; i++) {
        const char *sep = " ";
        int j;

        printf("%s", creds.cred[i].user);
        for (j = 0; rdp_perm_names[j].name; j++)
            if (creds.cred[i].perms & rdp_perm_names[j].bit) {
                printf("%s%s", sep, rdp_perm_names[j].name);
                sep = ",";
            }
        putchar('\n');
    }
    rdp_creds_free(&creds);
    return 0;
}

/** rdp-cred [-f FILE] [-p PIDFILE] add|revoke|allow|deny|list ... */
int main(int argc, char **argv)
{
    const char *file = RDP_CRED_FILE, *pidfile = RDPD_PID_FILE;
    int opt, from_stdin = 0, rc;

    while ((opt = getopt(argc, argv, "+f:p:")) != -1) {
        if (opt == 'f')
            file = optarg;
        else if (opt == 'p')
            pidfile = optarg;
        else
            return usage();
    }
    if (optind >= argc)
        return usage();
    umask(077);
    if (strcmp(argv[optind], "list") == 0 && optind + 1 == argc) {
        rc = cmd_list(file);
    } else if (strcmp(argv[optind], "add") == 0) {
        optind++;
        if (optind < argc && strcmp(argv[optind], "-s") == 0) {
            from_stdin = 1;
            optind++;
        }
        if (optind + 1 != argc)
            return usage();
        rc = cmd_add(file, from_stdin, argv[optind]);
        if (rc == 0)
            tell_rdpd(pidfile);
    } else if (strcmp(argv[optind], "revoke") == 0 && optind + 2 == argc) {
        rc = cmd_revoke(file, argv[optind + 1]);
        if (rc == 0)
            tell_rdpd(pidfile);
    } else if ((strcmp(argv[optind], "allow") == 0 || strcmp(argv[optind], "deny") == 0) &&
               optind + 3 == argc) {
        rc = cmd_perm(file, argv[optind][0] == 'a', argv[optind + 1], argv[optind + 2]);
        if (rc == 2)
            rc = usage();
        else if (rc == 0)
            tell_rdpd(pidfile);
    } else {
        rc = usage();
    }
    return rc;
}

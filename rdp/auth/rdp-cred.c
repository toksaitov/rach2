/*
 * rdp-cred.c: rdp-cred, which enrols a local user's RDP credential, revokes
 * it, grants and takes back its permissions, and lists who has one.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
 * off when `tty`, else from stdin. Returns 0, or -1 at the end of input.
 */
static int read_line(const char *prompt, int tty, char *buf, size_t size)
{
    struct termios old, quiet;
    int restore = 0;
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
        if (restore)
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
        return -1;
    }
    if (restore) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
        fputc('\n', stderr);
    }
    len = strlen(buf);
    if (len && buf[len - 1] == '\n')
        buf[--len] = '\0';
    return 0;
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
    int tty = !from_stdin && isatty(STDIN_FILENO), rc = 1;

    if (read_line("RDP password: ", tty, pw, sizeof(pw)) < 0) {
        fprintf(stderr, "rdp-cred: no password given\n");
        return 1;
    }
    if (tty && (read_line("Again: ", tty, again, sizeof(again)) < 0 || strcmp(pw, again) != 0)) {
        fprintf(stderr, "rdp-cred: the passwords differ\n");
    } else if (strlen(pw) < RDP_CRED_MIN_PASSWORD) {
        fprintf(stderr, "rdp-cred: the password is shorter than %d characters\n",
                RDP_CRED_MIN_PASSWORD);
    } else if (rdp_nt_hash(pw, c->nthash) < 0) {
        fprintf(stderr, "rdp-cred: the password is not UTF-8\n");
    } else {
        rc = 0;
    }
    OPENSSL_cleanse(pw, sizeof(pw));
    OPENSSL_cleanse(again, sizeof(again));
    return rc;
}

/** rdp-cred add [-s] USER */
static int cmd_add(const char *file, int from_stdin, const char *user, struct rdp_creds *creds)
{
    struct rdp_cred c, *grown;
    const struct rdp_cred *old;
    struct passwd *pw;
    int err;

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
    old = rdp_creds_find(creds, user);
    if (old) {
        c.perms = old->perms;
        creds->cred[old - creds->cred] = c;
    } else {
        grown = realloc(creds->cred, (creds->n + 1) * sizeof(*grown));
        if (!grown) {
            fprintf(stderr, "rdp-cred: out of memory\n");
            return 1;
        }
        creds->cred = grown;
        creds->cred[creds->n++] = c;
    }
    OPENSSL_cleanse(&c, sizeof(c));
    err = rdp_creds_save(file, creds);
    if (err) {
        fprintf(stderr, "rdp-cred: %s: %s\n", file, strerror(-err));
        return 1;
    }
    printf("rdp-cred: %s: enrolled\n", user);
    return 0;
}

/** rdp-cred revoke USER */
static int cmd_revoke(const char *file, const char *user, struct rdp_creds *creds)
{
    const struct rdp_cred *c = rdp_creds_find(creds, user);
    size_t i;
    int err;

    if (!c) {
        fprintf(stderr, "rdp-cred: %s: has no credential\n", user);
        return 1;
    }
    i = (size_t)(c - creds->cred);
    OPENSSL_cleanse(&creds->cred[i], sizeof(creds->cred[i]));
    memmove(&creds->cred[i], &creds->cred[i + 1], (creds->n - i - 1) * sizeof(creds->cred[i]));
    creds->n--;
    err = rdp_creds_save(file, creds);
    if (err) {
        fprintf(stderr, "rdp-cred: %s: %s\n", file, strerror(-err));
        return 1;
    }
    printf("rdp-cred: %s: revoked\n", user);
    return 0;
}

/** rdp-cred allow|deny USER PERMISSION */
static int cmd_perm(const char *file, int allow, const char *user, const char *perm,
                    struct rdp_creds *creds)
{
    const struct rdp_cred *c = rdp_creds_find(creds, user);
    uint32_t bit = rdp_perm_bit(perm);
    struct rdp_cred *w;
    int err;

    if (!bit) {
        fprintf(stderr, "rdp-cred: %s: no such permission\n", perm);
        return 2;
    }
    if (!c) {
        fprintf(stderr, "rdp-cred: %s: has no credential\n", user);
        return 1;
    }
    w = &creds->cred[c - creds->cred];
    if (allow)
        w->perms |= bit;
    else
        w->perms &= ~bit;
    err = rdp_creds_save(file, creds);
    if (err) {
        fprintf(stderr, "rdp-cred: %s: %s\n", file, strerror(-err));
        return 1;
    }
    printf("rdp-cred: %s: %s %s\n", user, allow ? "allowed" : "denied", perm);
    return 0;
}

/** rdp-cred [-f FILE] [-p PIDFILE] add|revoke|allow|deny|list ... */
int main(int argc, char **argv)
{
    const char *file = RDP_CRED_FILE, *pidfile = RDPD_PID_FILE;
    struct rdp_creds creds;
    int opt, from_stdin = 0, rc, err;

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
    err = rdp_creds_load(file, &creds);
    if (err) {
        fprintf(stderr, "rdp-cred: %s: %s\n", file, strerror(-err));
        return 1;
    }
    if (strcmp(argv[optind], "list") == 0 && optind + 1 == argc) {
        size_t i;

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
        rc = 0;
    } else if (strcmp(argv[optind], "add") == 0) {
        optind++;
        if (optind < argc && strcmp(argv[optind], "-s") == 0) {
            from_stdin = 1;
            optind++;
        }
        if (optind + 1 != argc) {
            rdp_creds_free(&creds);
            return usage();
        }
        rc = cmd_add(file, from_stdin, argv[optind], &creds);
        if (rc == 0)
            tell_rdpd(pidfile);
    } else if (strcmp(argv[optind], "revoke") == 0 && optind + 2 == argc) {
        rc = cmd_revoke(file, argv[optind + 1], &creds);
        if (rc == 0)
            tell_rdpd(pidfile);
    } else if ((strcmp(argv[optind], "allow") == 0 || strcmp(argv[optind], "deny") == 0) &&
               optind + 3 == argc) {
        rc = cmd_perm(file, argv[optind][0] == 'a', argv[optind + 1], argv[optind + 2], &creds);
        if (rc == 2)
            rc = usage();
        else if (rc == 0)
            tell_rdpd(pidfile);
    } else {
        rc = usage();
    }
    rdp_creds_free(&creds);
    return rc;
}

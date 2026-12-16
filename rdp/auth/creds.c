/*
 * creds.c: the file of RDP credentials, and whether an account may use its
 * credential now.
 *
 * The file has a line for each enrolled user, `NAME:UID:HASH[:PERMS]`,
 * HASH the NT hash in 32 lowercase hexadecimal digits and PERMS the
 * permissions rdp_perm_names lists, separated by commas. Lines that begin
 * with `#` and empty lines are skipped.
 */

#define _GNU_SOURCE /* getspnam */
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <openssl/crypto.h>

#include "auth.h"
#include "proto.h"

const struct rdp_perm_name rdp_perm_names[] = {
    {"microphone", RDP_PERM_MICROPHONE},
    {"screen", RDP_PERM_SCREEN},
    {"files", RDP_PERM_FILES},
    {"drives", RDP_PERM_DRIVES},
    {NULL, 0},
};

/** Find a permission by name. */
uint32_t rdp_perm_bit(const char *name)
{
    int i;

    for (i = 0; rdp_perm_names[i].name; i++)
        if (strcmp(rdp_perm_names[i].name, name) == 0)
            return rdp_perm_names[i].bit;
    return 0;
}

/** Parse a list of permissions. Returns 0, or -1 for a name not known. */
static int parse_perms(char *list, uint32_t *perms)
{
    char *save = NULL, *name;

    *perms = 0;
    for (name = strtok_r(list, ",", &save); name; name = strtok_r(NULL, ",", &save)) {
        uint32_t bit = rdp_perm_bit(name);

        if (!bit)
            return -1;
        *perms |= bit;
    }
    return 0;
}

/** The value of a hexadecimal digit, or -1. */
static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/** Parse one line into `c`. Returns 0, or -1 when it is malformed. */
static int parse_line(char *line, struct rdp_cred *c)
{
    char *uid_s, *hash_s, *perms_s, *end;
    unsigned long uid;
    int i;

    uid_s = strchr(line, ':');
    if (!uid_s)
        return -1;
    *uid_s++ = '\0';
    hash_s = strchr(uid_s, ':');
    if (!hash_s)
        return -1;
    *hash_s++ = '\0';
    perms_s = strchr(hash_s, ':');
    if (perms_s)
        *perms_s++ = '\0';
    if (parse_perms(perms_s ? perms_s : (char *)"", &c->perms) < 0)
        return -1;
    if (line[0] == '\0' || strlen(line) >= sizeof(c->user) || strlen(hash_s) != 32)
        return -1;
    uid = strtoul(uid_s, &end, 10);
    if (*uid_s == '\0' || *end != '\0' || uid > 0x7fffffffUL)
        return -1;
    for (i = 0; i < 16; i++) {
        int hi = hexval(hash_s[2 * i]), lo = hexval(hash_s[2 * i + 1]);

        if (hi < 0 || lo < 0)
            return -1;
        c->nthash[i] = (uint8_t)(hi << 4 | lo);
    }
    strcpy(c->user, line);
    c->uid = (uid_t)uid;
    return 0;
}

/** Read every credential of the file. */
int rdp_creds_load(const char *path, struct rdp_creds *creds)
{
    char line[256];
    FILE *fp;
    int lineno = 0, err = 0;

    creds->cred = NULL;
    creds->n = 0;
    fp = fopen(path, "re");
    if (!fp)
        return errno == ENOENT ? 0 : -errno;
    while (fgets(line, sizeof(line), fp)) {
        struct rdp_cred c, *grown;
        size_t len = strlen(line);

        lineno++;
        if (len && line[len - 1] == '\n')
            line[--len] = '\0';
        if (len == 0 || line[0] == '#')
            continue;
        if (parse_line(line, &c) < 0) {
            fprintf(stderr, "rdp: %s:%d: not a credential\n", path, lineno);
            err = -EINVAL;
            break;
        }
        grown = realloc(creds->cred, (creds->n + 1) * sizeof(*grown));
        if (!grown) {
            err = -ENOMEM;
            break;
        }
        creds->cred = grown;
        creds->cred[creds->n++] = c;
        OPENSSL_cleanse(&c, sizeof(c));
    }
    OPENSSL_cleanse(line, sizeof(line));
    if (!err && ferror(fp))
        err = -EIO;
    fclose(fp);
    if (err)
        rdp_creds_free(creds);
    return err;
}

/** Wipe and free the credentials. */
void rdp_creds_free(struct rdp_creds *creds)
{
    if (creds->cred)
        OPENSSL_cleanse(creds->cred, creds->n * sizeof(*creds->cred));
    free(creds->cred);
    creds->cred = NULL;
    creds->n = 0;
}

/** Find a user's credential by name. */
const struct rdp_cred *rdp_creds_find(const struct rdp_creds *creds, const char *user)
{
    size_t i;

    for (i = 0; i < creds->n; i++)
        if (strcmp(creds->cred[i].user, user) == 0)
            return &creds->cred[i];
    return NULL;
}

/** Write the file anew and rename it into place. */
int rdp_creds_save(const char *path, const struct rdp_creds *creds)
{
    char tmp[4096];
    FILE *fp;
    size_t i;
    int fd, err = 0;

    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid()) >= (int)sizeof(tmp))
        return -ENAMETOOLONG;
    fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return -errno;
    fp = fdopen(fd, "w");
    if (!fp) {
        err = -errno;
        close(fd);
        unlink(tmp);
        return err;
    }
    fprintf(fp, "# RDP credentials: NAME:UID:NT-HASH[:PERMISSIONS]. Edit with rdp-cred(8).\n");
    for (i = 0; i < creds->n; i++) {
        const struct rdp_cred *c = &creds->cred[i];
        int j;
        char sep;

        fprintf(fp, "%s:%lu:", c->user, (unsigned long)c->uid);
        for (j = 0; j < 16; j++)
            fprintf(fp, "%02x", c->nthash[j]);
        for (j = 0, sep = ':'; rdp_perm_names[j].name; j++)
            if (c->perms & rdp_perm_names[j].bit) {
                fprintf(fp, "%c%s", sep, rdp_perm_names[j].name);
                sep = ',';
            }
        fputc('\n', fp);
    }
    if (fflush(fp) != 0 || fsync(fileno(fp)) != 0)
        err = -errno;
    if (fclose(fp) != 0 && !err)
        err = -errno;
    if (!err && rename(tmp, path) != 0)
        err = -errno;
    if (err)
        unlink(tmp);
    return err;
}

/** Whether a shell refuses logins, as nologin and false do. */
static int refusing_shell(const char *shell)
{
    const char *base = strrchr(shell, '/');

    base = base ? base + 1 : shell;
    return strcmp(base, "nologin") == 0 || strcmp(base, "false") == 0;
}

/** Check the account behind a credential. */
int rdp_account_usable(const struct rdp_cred *cred, const char **why)
{
    struct passwd *pw;
    struct spwd *sp;

    errno = 0;
    pw = getpwnam(cred->user);
    if (!pw) {
        *why = "no such account";
        return -ENOENT;
    }
    if (pw->pw_uid != cred->uid) {
        *why = "the account was made again since the enrolment";
        return -EPERM;
    }
    if (pw->pw_shell && refusing_shell(pw->pw_shell)) {
        *why = "the account's shell refuses logins";
        return -EPERM;
    }
    sp = getspnam(cred->user);
    if (sp) {
        /* `!` before a hash is usermod -L's lock; `!` or `*` alone is an
         * account that never had a password, which an RDP credential
         * stands in for. */
        if (sp->sp_pwdp && sp->sp_pwdp[0] == '!' && sp->sp_pwdp[1] != '\0') {
            *why = "the account is locked";
            return -EPERM;
        }
        if (sp->sp_expire >= 0 && (long)(time(NULL) / 86400) >= sp->sp_expire) {
            *why = "the account has expired";
            return -EPERM;
        }
    }
    *why = NULL;
    return 0;
}

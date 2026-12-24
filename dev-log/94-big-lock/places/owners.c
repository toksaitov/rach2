/*
 * owners.c: process 1 that lets a user who owns a device change its bits, its group or its ACL in the moment root takes the
 * device back. Each change must come before root's or be refused; a kernel with hook11.py's window and k11dev.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>
#define DEV "/dev/zero"
#define ACL "system.posix_acl_access"
static const unsigned char acl[] = {2, 0, 0, 0, 1, 0, 6, 0, 255, 255, 255, 255, 2, 0, 6, 0, 232, 3, 0, 0, 4, 0, 0, 0, 255, 255, 255, 255, 16, 0, 6, 0, 255, 255, 255, 255, 32, 0, 0, 0, 255, 255, 255, 255};
static int user(int k)
{
    switch (k) {
    case 0: return chmod(DEV, 0666);
    case 1: return chown(DEV, -1, 1000);
    case 2: return setxattr(DEV, ACL, acl, sizeof(acl), 0);
    default: return removexattr(DEV, ACL);
    }
}
int main(void)
{
    static const char *what[] = {"chmod", "chgrp", "set an ACL", "remove the ACL"};
    struct stat st; char b[100]; int f, k, i, s, bad, no;
    mount("proc", "/proc", "proc", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2);
    for (k = 0; k < 4; k++) {
        for (i = bad = no = 0; i < 20; i++) {
            removexattr(DEV, ACL); chown(DEV, 1000, 0); chmod(DEV, 0600);
            if (k == 3 && setxattr(DEV, ACL, acl, sizeof(acl), 0)) printf("acl %d\n", errno);
            if (k == 3 && i == 0) { stat(DEV, &st); printf("with the ACL the mode is %o\n", st.st_mode & 0777); }
            fflush(stdout);
            if (!fork()) { gid_t g = 1000; setgroups(1, &g); setgid(1000); setuid(1000); _exit(user(k) ? errno : 0); }
            usleep(9000);

            chown(DEV, 0, 0); chmod(DEV, 0600);
            wait(&s); s = WEXITSTATUS(s); stat(DEV, &st);
            if (st.st_uid || st.st_gid || (st.st_mode & 0777) != 0600 || (k != 3 && getxattr(DEV, ACL, b, sizeof(b)) >= 0)) bad++;
            if (k == 3 && i == 0) printf("then %o\n", st.st_mode & 0777);
            if (s) no++;
        }
        printf("owners: %s: wrong %d of 20, refused %d, last %d\n", what[k], bad, no, s);
    }
    printf("end\n"); fflush(stdout); sync(); reboot(RB_POWER_OFF); return 0;
}

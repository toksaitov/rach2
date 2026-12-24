/* userns.c: process 1; a chown by the owner of a user namespace that maps 0 to 3 of ten ids, by each kind of file and path. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static void put(const char *p, const char *t) { int f = open(p, O_WRONLY); if (write(f, t, strlen(t)) < 0) printf("%s %d\n", p, errno); close(f); }
int main(void)
{
    static const char *n[] = {"/t/f", "f", "../t/f", "/ext/f", "/t/l", "."}; struct stat st; char m[60]; int f, i, go[2]; pid_t p;
    mount("proc", "/proc", "proc", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0);
    f = open("/out", O_WRONLY | O_CREAT | O_TRUNC, 0644); dup2(f, 1); dup2(f, 2); setvbuf(stdout, 0, _IONBF, 0);
    mount("t", "/t", "tmpfs", 0, 0); close(open("/t/f", O_CREAT | O_WRONLY, 0644)); close(open("/ext/f", O_CREAT | O_WRONLY, 0644)); symlink("f", "/t/l");
    chown("/t/f", 3, 3); chown("/ext/f", 3, 3); chown("/t", 3, 3); chmod("/t", 0755); chdir("/t"); pipe(go);
    if (!(p = fork())) {
        setgid(3); setuid(3); unshare(CLONE_NEWUSER); write(go[1], "x", 1); usleep(50000);
        for (i = 0; i < 6; i++) { int rc = chown(n[i], 0, 0), e = rc ? errno : 0; stat(n[i], &st); printf("%s: %d, then %d:%d\n", n[i], e, (int)st.st_uid, (int)st.st_gid); }
        _exit(0);
    }
    read(go[0], m, 1); sprintf(m, "/proc/%d/uid_map", p); put(m, "0 3 10"); sprintf(m, "/proc/%d/gid_map", p); put(m, "0 3 10");
    wait(&f); printf("end\n"); sync(); reboot(RB_POWER_OFF); return 0;
}

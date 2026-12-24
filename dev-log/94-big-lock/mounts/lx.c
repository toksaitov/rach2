/* lx.c: process 1 on Linux: a tmpfs over the root of the initramfs, moved to /, as switch_root does, then the program. */
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>
static void copy(const char *a, const char *b) { static char t[65536]; int f = open(a, O_RDONLY), g = open(b, O_CREAT | O_WRONLY, 0755), n; if (f < 0) return; while ((n = read(f, t, sizeof t)) > 0) write(g, t, n); close(f); close(g); }
int main(int c, char **v) { mkdir("/new", 0755); mount("root", "/new", "tmpfs", 0, NULL); mkdir("/new/sbin", 0755); mkdir("/new/proc", 0755); mkdir("/new/sys", 0755); mkdir("/new/dev", 0755); mkdir("/new/tmp", 01777); mkdir("/new/mnt", 0755); copy("/prog", "/new/sbin/init"); copy("/img", "/new/img"); chdir("/new"); mount(".", "/", NULL, MS_MOVE, NULL); chroot("."); chdir("/"); execl("/sbin/init", "init", NULL); perror("exec"); for (;;) pause(); }

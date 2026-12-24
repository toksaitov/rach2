/* stress.c: starts of a sandbox, counted and timed alone, and then beside
 * walks, mounts at one place, renames above a mount, setns into namespaces that
 * end, readers of their tables and a volume's mounts, on every processor. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static struct { volatile int stop; volatile int pid[4]; volatile unsigned long ok[32], no[32], bad[32]; volatile int err[32]; volatile int load; volatile unsigned long tn[8], tt[8], tm[8]; } *s;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static volatile int step;
static void bad(int k, int e) { e += 1000 * step; if (__sync_fetch_and_add(&s->bad[k], 1) == 0) s->err[k] = e; }

static void took(int k, double t) { unsigned long u = (unsigned long)((now() - t) * 1e6); if (!s || !s->load) return; __sync_fetch_and_add(&s->tn[k], 1); __sync_fetch_and_add(&s->tt[k], u); if (u > s->tm[k]) s->tm[k] = u; }
static int t_mount(const char *a, const char *b, const char *c, unsigned long f, const void *d) { double t = now(); int r = mount(a, b, c, f, d), e = errno; took(f & MS_BIND ? f & MS_REMOUNT ? 2 : 1 : f & (MS_SLAVE | MS_PRIVATE) ? 3 : 0, t); errno = e; return r; }
static int t_umount2(const char *a, int f) { double t = now(); int r = umount2(a, f), e = errno; took(f ? 4 : 5, t); errno = e; return r; }
static int t_unshare(int f) { double t = now(); int r = unshare(f), e = errno; took(6, t); errno = e; return r; }
#define mount t_mount
#define umount2 t_umount2
#define unshare t_unshare
/* A start of bubblewrap's shape: 0, or the step that failed. */
static int sandbox(int extra)
{
    char p[80]; int i, o;
    if (unshare(CLONE_NEWNS | extra)) return 1;
    if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL)) return 2;
    if (mount("tmpfs", "/tmp/base", "tmpfs", MS_NOSUID | MS_NODEV, NULL)) return 3;
    if (chdir("/tmp/base")) return 4;
    mkdir("newroot", 0755); mkdir("oldroot", 0755);
    if (mount("newroot", "newroot", NULL, MS_BIND | MS_REC, NULL)) return 5;
    if (syscall(SYS_pivot_root, "/tmp/base", "oldroot")) return 6;
    if (chdir("/")) return 7;
    for (i = 0; i < 20; i++) {
        static const char *const from[] = {"/oldroot/sbin", "/oldroot/dev", "/oldroot/tmp/some", "/oldroot/proc", "/oldroot/sys"};
        sprintf(p, "/newroot/d%d", i); mkdir(p, 0755);
        if (mount(from[i % 5], p, NULL, MS_BIND | MS_REC, NULL)) return 10 + i;
        if (mount("none", p, NULL, MS_BIND | MS_REMOUNT | MS_NOSUID | (i & 1 ? MS_RDONLY : 0), NULL)) return 40 + i;
    }
    for (i = 0; i < 5; i++) { sprintf(p, "/newroot/t%d", i); mkdir(p, 0755); if (mount("tmpfs", p, "tmpfs", MS_NOSUID, "mode=0755")) return 70 + i; }
    if (mount("oldroot", "oldroot", NULL, MS_REC | MS_PRIVATE, NULL)) return 80;
    if (umount2("oldroot", MNT_DETACH)) return 81;
    o = open("/", O_DIRECTORY | O_RDONLY); if (chdir("/newroot")) return 82;
    if (syscall(SYS_pivot_root, ".", ".")) return 83;
    if (fchdir(o) || umount2(".", MNT_DETACH) || chdir("/")) return 84;
    close(o);
    return access("/d2/file", F_OK) ? 85 : access("/tmp", F_OK) == 0 ? 86 : 0;
}
static int run(int extra, int slot) { int p = fork(), st; if (!p) { int r; if (slot >= 0) s->pid[slot] = getpid(); r = sandbox(extra); if (slot >= 0) usleep(rand() % 300); _exit(r); } if (p < 0) return 200; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 100 + WTERMSIG(st); }

static void sandboxes(int k) { int r = run(k == 1 ? CLONE_NEWUTS | CLONE_NEWIPC : k == 2 ? CLONE_NEWNET | CLONE_NEWPID : 0, k); if (r) bad(k, r); else s->ok[k]++; }
static void walker(int k) { struct stat st; static const char *const w[] = {"/tmp/m/a/b/f", "/tmp/m/a/../a/b", "/tmp/m2/p/in/x", "/tmp/m2/q/in/x", "/tmp/m/a"}; int i; for (i = 0; i < 50; i++) { if (stat(w[i % 5], &st) == 0) s->ok[k]++; else if (errno == ENOENT) s->no[k]++; else bad(k, errno); } }
static void mounter(int k) { step = 1; if (mount("t", "/tmp/m/a", "tmpfs", 0, NULL)) { bad(k, errno); return; } step = 2; mkdir("/tmp/m/a/b", 0755); close(open("/tmp/m/a/b/f", O_CREAT | O_RDWR, 0644)); if (umount2("/tmp/m/a", rand() & 1 ? MNT_DETACH : 0) == 0) s->ok[k]++; else if (errno == EBUSY) { s->no[k]++; umount2("/tmp/m/a", MNT_DETACH); } else if (errno == EINVAL) s->no[k]++; else bad(k, errno); }
static void renamer(int k) { if (rename("/tmp/m2/p", "/tmp/m2/q") == 0) s->ok[k]++; else bad(k, errno); if (rename("/tmp/m2/q", "/tmp/m2/p")) bad(k, errno); }
static void below(int k) { step = 1; if (mount("t", "/tmp/m2/p/in", "tmpfs", 0, NULL) == 0) { step = 2; s->ok[k]++; if (umount2("/tmp/m2/p/in", MNT_DETACH) && umount2("/tmp/m2/q/in", MNT_DETACH)) { if (errno == EINVAL || errno == ENOENT) s->no[k]++; else bad(k, errno); } } else if (errno == ENOENT) s->no[k]++; else bad(k, errno); }
static void joiner(int k) { char f[60]; int fd, p, st; sprintf(f, "/proc/%d/ns/mnt", s->pid[rand() & 3]); fd = open(f, O_RDONLY); if (fd < 0) { s->no[k]++; return; } p = fork(); if (!p) { struct stat x; if (setns(fd, CLONE_NEWNS)) _exit(errno == EINVAL ? 1 : 2); stat("/d2/file", &x); mount("t", "/t4", "tmpfs", 0, NULL); _exit(0); } waitpid(p, &st, 0); close(fd); if (st == 0) s->ok[k]++; else if (WIFEXITED(st) && WEXITSTATUS(st) == 1) s->no[k]++; else bad(k, st); }
static void reader(int k) { static char b[65536]; char f[60]; int fd, n; if (rand() & 1) sprintf(f, "/proc/%d/mountinfo", s->pid[rand() & 3]); else strcpy(f, "/proc/self/mounts"); fd = open(f, O_RDONLY); if (fd < 0) { if (errno == ENOENT || errno == EINVAL || errno == ESRCH) s->no[k]++; else bad(k, errno); return; } while ((n = read(fd, b, sizeof b)) > 0) ; if (n < 0) bad(k, errno); else s->ok[k]++; close(fd); }
static void volume(int k) { int fd; if (mount("/dev/loop0", "/tmp/v", "ext2", 0, NULL)) { if (errno == EBUSY) s->no[k]++; else bad(k, errno); return; } fd = open("/tmp/v/f", O_CREAT | O_RDWR, 0644); if (fd < 0 || write(fd, "x", 1) != 1) bad(k, errno); close(fd); if (umount("/tmp/v") == 0) s->ok[k]++; else { s->no[k]++; umount2("/tmp/v", MNT_DETACH); } }
static void cloner(int k) { double t = now(); int p = syscall(SYS_clone, CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWCGROUP | SIGCHLD, 0, 0, 0, 0), st; if (p) took(7, t); if (!p) { mount("t", "/tmp/base", "tmpfs", 0, NULL); _exit(0); } if (p < 0) { bad(k, errno); return; } waitpid(p, &st, 0); if (st) bad(k, st); else s->ok[k]++; }

static const struct { const char *n; void (*f)(int); int k, many; } T[] = {
    {"sandbox", sandboxes, 0, 1}, {"sandbox uts ipc", sandboxes, 1, 1}, {"sandbox net pid", sandboxes, 2, 1}, {"sandbox", sandboxes, 3, 1}, {"walk", walker, 4, 3}, {"mount at one place", mounter, 5, 2},
    {"rename above", renamer, 6, 1}, {"mount below", below, 7, 1}, {"setns", joiner, 8, 2}, {"tables", reader, 9, 2}, {"volume", volume, 10, 1}, {"clone", cloner, 11, 1}};
#define NT (sizeof T / sizeof T[0])

static char t0[65536], t1[65536];
static void table(char *b) { int fd = open("/proc/self/mountinfo", O_RDONLY), n = 0, r; while ((r = read(fd, b + n, 65535 - n)) > 0) n += r; b[n] = 0; close(fd); }
static void lack(const char *w, char *a, char *b) { char *l = a, *e; int n = 0; while (*l && (e = strchr(l, '\n'))) { *e = 0; if (!strstr(b, l) && n++ < 6) printf("T %s: %s\n", w, l); *e = '\n'; l = e + 1; } }
static int count(void) { static char b[65536]; int fd = open("/proc/self/mountinfo", O_RDONLY), n = 0, r, i, k = 0; while ((r = read(fd, b + n, sizeof b - n)) > 0) n += r; close(fd); for (i = 0; i < n; i++) k += b[i] == '\n'; return k; }
struct calls { unsigned long calls, wall, holds, held; };
static void calls(struct calls *c) { static char b[131072]; int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY), n = 0, r; char *l, *v; memset(c, 0, 512 * sizeof *c); if (fd < 0) return; while ((r = read(fd, b + n, sizeof b - 1 - n)) > 0) n += r; close(fd); b[n] = 0; for (l = strtok_r(b, "\n", &v); l; l = strtok_r(NULL, "\n", &v)) { unsigned long k, x, w, h, d; if (sscanf(l, "syscall %lu %lu %lu %lu %lu", &k, &x, &w, &h, &d) == 5 && k < 512) { c[k].calls = x; c[k].wall = w; c[k].holds = h; c[k].held = d; } } }

static void dbgs(int show, const char *w, int n) { static unsigned long a[16], b[16]; static char x[131072]; int fd = open("/sys/kernel/debug/bkl/calls", O_RDONLY), k = 0, r; char *l; if (fd < 0) return; while ((r = read(fd, x + k, sizeof x - 1 - k)) > 0) k += r; close(fd); x[k] = 0; if (show && n == 200) for (l = x; (l = strstr(l, "who ")); l += 4) printf("W %.80s\n", strtok(strdup(l), "\n")); for (l = x; (l = strstr(l, "dbg ")); l += 4) { unsigned long i, c, d; if (sscanf(l, "dbg %lu %lu %lu", &i, &c, &d) == 3 && i < 16) { if (show && c != a[i]) printf("D %s %lu: %.2f times, %.1f us, a start\n", w, i, (c - a[i]) / (double)n, (d - b[i]) / (double)n); a[i] = c; b[i] = d; } } }
int main(void)
{
    static struct calls c0[512], c1[512]; int first = getpid() == 1, i, m, secs = 14, was; double t; char *e;
    if (first) { mount("proc", "/proc", "proc", 0, NULL); mount("sysfs", "/sys", "sysfs", 0, NULL); mount("dev", "/dev", "devtmpfs", 0, NULL); static char w[4096]; { int q = open("/proc/cmdline", O_RDONLY); if (q >= 0) { read(q, w, sizeof w - 1); close(q); } } if ((e = strstr(w, "secs="))) secs = atoi(e + 5); int c = open("/dev/console", O_RDWR); if (strstr(w, "tofile")) { int v = open("/out", O_RDWR | O_CREAT | O_TRUNC, 0644); if (v >= 0) c = v; } if (c >= 0) { dup2(c, 0); dup2(c, 1); dup2(c, 2); } mount("d", "/sys/kernel/debug", "debugfs", 0, NULL); }
    setvbuf(stdout, NULL, _IOLBF, 0); syscall(SYS_syslog, 8, 0, 1);
    s = mmap(NULL, sizeof *s, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mount("base", "/tmp", "tmpfs", 0, NULL); mkdir("/tmp/base", 0755); mkdir("/tmp/some", 0755); close(open("/tmp/some/file", O_CREAT | O_RDWR, 0644)); mkdir("/tmp/m", 0755); mkdir("/tmp/m/a", 0755); mkdir("/tmp/m2", 0755); mkdir("/tmp/m2/p", 0755); mkdir("/tmp/m2/p/in", 0755); mkdir("/tmp/v", 0755);
    { int l = open("/dev/loop0", O_RDWR), f = open("/img", O_RDWR); if (l >= 0 && f >= 0) ioctl(l, 0x4C00, f); close(l); close(f); }
    was = count(); table(t0);
    for (i = 0; i < 3; i++) if ((m = run(0, -1))) printf("A first: %d\n", m);
    dbgs(0, "", 1); calls(c0); t = now(); for (i = 0; i < 200; i++) if ((m = run(0, -1))) { printf("A alone: %d\n", m); break; } t = now() - t; calls(c1);
    printf("T one start of a sandbox %.0f us\n", t / 200 * 1e6);
    for (i = 0; i < 512; i++) if (c1[i].calls - c0[i].calls >= 100) printf("T call %d: %.1f calls, %.2f holds, %.2f us held, %.1f us in it, a start\n", i, (c1[i].calls - c0[i].calls) / 200., (c1[i].holds - c0[i].holds) / 200., (c1[i].held - c0[i].held) / 200., (c1[i].wall - c0[i].wall) / 200.);
    dbgs(1, "alone", 200); t = now(); m = 0; for (i = 0; i < 4; i++) if (!fork()) { int j; for (j = 0; j < 200; j++) if (run(0, -1)) _exit(1); _exit(0); } while (wait(&i) > 0) m |= i; printf("T four at once %.0f us a start, %d\n", (now() - t) / 800 * 1e6, m); dbgs(1, "four", 800);
    s->load = 1; fflush(stdout);
    for (i = 0; i < (int)NT; i++) for (m = 0; m < T[i].many; m++) if (!fork()) { srand(getpid()); while (!s->stop) T[i].f(T[i].k); _exit(0); }
    sleep(secs); s->stop = 1; s->load = 0; for (i = 0; i < 8; i++) { static const char *const w[] = {"mount", "bind", "remount", "propagation", "detach", "umount", "unshare", "clone"}; printf("L %-12s %8lu calls %8lu us each %8lu us the longest\n", w[i], s->tn[i], s->tt[i] / (s->tn[i] + 1), s->tm[i]); }
    { int st, sig = 0; while (wait(&st) > 0) if (WIFSIGNALED(st)) sig = WTERMSIG(st); printf("A ended by signal: %d\n", sig); }
    for (i = 0; i < (int)NT; i++) { printf("T %s: %lu done, %lu refused\n", T[i].n, s->ok[T[i].k], s->no[T[i].k]); printf("A %s: %lu wrong%s%s\n", T[i].n, s->bad[T[i].k], s->bad[T[i].k] ? ", first " : "", s->bad[T[i].k] ? strerror(s->err[T[i].k] % 1000) : ""); if (s->bad[T[i].k]) printf("T first %d\n", s->err[T[i].k]); if (!s->ok[T[i].k]) printf("A %s: none done\n", T[i].n); }
    for (i = 0; i < 100000 && umount2("/tmp/m/a", MNT_DETACH) == 0; i++) ; printf("T left at one place %d\n", i);
    for (i = 0; i < 100000 && umount2("/tmp/m2/p/in", MNT_DETACH) == 0; i++) ; umount2("/tmp/v", MNT_DETACH);
    table(t1); lack("gone", t0, t1); lack("new", t1, t0); printf("A mounts: %s\n", count() == was ? "as before" : "more or fewer"); printf("A tmp: %s\n", umount("/tmp") ? strerror(errno) : "unmounted");
    puts("STRESS DONE"); fflush(stdout); if (first) { sync(); reboot(RB_POWER_OFF); } return 0;
}

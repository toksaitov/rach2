/* c32: the time of a call on a warm name by a 32-bit and a 64-bit program of
 * the same source, with no library: the 32-bit one enters by the vDSO's
 * __kernel_vsyscall, as glibc does, and by int 0x80. The least and the middle
 * of 40 batches of 500. */
typedef unsigned long ul;
#ifdef __x86_64__
enum { WRITE = 1, OPEN = 2, CLOSE = 3, STAT = 4, ACCESS = 21, PPID = 110, MKDIR = 83, MOUNT = 165, CHROOT = 161, CHDIR = 80,
       REBOOT = 169, CLOCK = 228, READLINK = 89, OPENAT = 257, STATX = 332, FSTAT = 5, PREAD = 17, FORK = 57, EXECVE = 59, WAIT4 = 61 };
#define WAYS 1
static const char *const way[] = {"64-bit"};
static long sc(int how, long n, long a, long b, long c, long d, long e)
{
    long r;
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e;

    (void)how;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8) : "rcx", "r11", "memory");
    return r;
}
#else
enum { WRITE = 4, OPEN = 5, CLOSE = 6, STAT = 195, ACCESS = 33, PPID = 64, MKDIR = 39, MOUNT = 21, CHROOT = 61, CHDIR = 12,
       REBOOT = 88, CLOCK = 265, READLINK = 85, OPENAT = 295, STATX = 383, FSTAT = 197, PREAD = 180, FORK = 2, EXECVE = 11, WAIT4 = 114 };
#define WAYS 2
static const char *const way[] = {"32-bit", "int 0x80"};
static ul entry;
static long sc(int how, long n, long a, long b, long c, long d, long e)
{
    long r;

    if (how == 1 || !entry) {
        __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e) : "memory");
    } else {
        __asm__ volatile("call *entry" : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d), "D"(e) : "memory");
    }
    return r;
}
#endif
struct ts { long s, n; };
static char out[256];
static int len;

static void str(const char *s) { while (*s) out[len++] = *s++; }
static void num(ul v, int w)
{
    char b[24];
    int n = 0;

    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (w-- > n) out[len++] = ' ';
    while (n) out[len++] = b[--n];
}
static void line(void) { out[len++] = '\n'; sc(0, WRITE, 1, (long)out, len, 0, 0); len = 0; }
static ul now(void)
{
    struct ts t;

    sc(0, CLOCK, 1, (long)&t, 0, 0, 0);
    return (ul)(t.s % 1000) * 1000000000ul % 4000000000ul + (ul)t.n; /* only differences below a second */
}

static const char *const ops[] = {"getppid", "stat", "access", "readlink, file", "statx", "fstat", "open, close", "openat, close", "O_PATH, close",
                                  "pread 64", "open, absent"};
static const char path[] = "/usr/lib/steam/steamrt/file";
static long fdir, ffile;
static char buf[512];

static void one(int how, int op)
{
    long fd;

    switch (op) {
    case 0: sc(how, PPID, 0, 0, 0, 0, 0); break;
    case 1: sc(how, STAT, (long)path, (long)buf, 0, 0, 0); break;
    case 2: sc(how, ACCESS, (long)path, 4, 0, 0, 0); break;
    case 3: sc(how, READLINK, (long)path, (long)buf, 64, 0, 0); break;
    case 4: sc(how, STATX, -100, (long)path, 0, 0x7ff, (long)buf); break;
    case 5: sc(how, FSTAT, ffile, (long)buf, 0, 0, 0); break;
    case 6: fd = sc(how, OPEN, (long)path, 0, 0, 0, 0); sc(how, CLOSE, fd, 0, 0, 0, 0); break;
    case 7: fd = sc(how, OPENAT, fdir, (long)"lib/steam/steamrt/file", 0, 0, 0); sc(how, CLOSE, fd, 0, 0, 0, 0); break;
    case 8: fd = sc(how, OPEN, (long)path, 010000000, 0, 0, 0); sc(how, CLOSE, fd, 0, 0, 0, 0); break;
    case 9: sc(how, PREAD, ffile, (long)buf, 64, 0, 0); break;
    case 10: sc(how, OPEN, (long)"/usr/lib/steam/steamrt/none", 0, 0, 0, 0); break;
    }
}

static ul diff(ul a, ul b)
{
    ul d = b - a;

    return d > 2000000000ul ? 0xfffffffful : d;
}

static void table(void)
{
    ul t[40], x;
    int how, op, i, k, j;

    for (op = 0; op < 11; op++) {
        for (how = 0; how < WAYS; how++) {
            for (i = 0; i < 40; i++) {
                x = now();
                for (k = 0; k < 500; k++) {
                    one(how, op);
                }
                t[i] = diff(x, now());
                for (j = i; j > 0 && t[j] < t[j - 1]; j--) {
                    x = t[j]; t[j] = t[j - 1]; t[j - 1] = x;
                }
            }
            str("c32: "); str(ops[op]);
            while (len < 22) out[len++] = ' ';
            str(way[how]);
            while (len < 32) out[len++] = ' ';
            num(t[0] / 500, 7); num(t[20] / 500, 7);
            line();
        }
    }
}

void start(ul *sp)
{
    ul n = sp[0], *a = sp + n + 2;
    long p;
    static const char *const dirs[] = {"/usr", "/usr/lib", "/usr/lib/steam", "/usr/lib/steam/steamrt"};
    int i;

    while (*a) a++;
    for (a++; a[0]; a += 2) {
#ifndef __x86_64__
        if (a[0] == 32) entry = a[1];
#endif
    }
    if (n < 2) {
        sc(0, MKDIR, (long)"/dev", 0755, 0, 0, 0);
        sc(0, MOUNT, (long)"devtmpfs", (long)"/dev", (long)"devtmpfs", 0, 0);
        sc(0, MKDIR, (long)"/mnt", 0755, 0, 0, 0);
        if (sc(0, MOUNT, (long)"/dev/vda", (long)"/mnt", (long)"ext2", 0, 0) != 0 && sc(0, MOUNT, (long)"/dev/disk0", (long)"/mnt", (long)"ext2", 0, 0) != 0 &&
            sc(0, MOUNT, (long)"/dev/disk1", (long)"/mnt", (long)"ext2", 0, 0) != 0 && sc(0, MOUNT, (long)"t", (long)"/mnt", (long)"tmpfs", 0, 0) != 0) {
            str("c32: no volume"); line();
        }
    }
    sc(0, CHROOT, (long)"/mnt", 0, 0, 0, 0);
    sc(0, CHDIR, (long)"/", 0, 0, 0, 0);
    for (i = 0; i < 4; i++) sc(0, MKDIR, (long)dirs[i], 0755, 0, 0, 0);
    ffile = sc(0, OPEN, (long)path, 0102, 0644, 0, 0);
    sc(0, WRITE, ffile, (long)path, 28, 0, 0);
    { long f2 = ffile; char z[64]; for (i = 0; i < 64; i++) z[i] = 'z'; sc(0, WRITE, f2, (long)z, 64, 0, 0); }
    fdir = sc(0, OPEN, (long)"/usr", 0200000, 0, 0, 0);
#ifndef __x86_64__
    str(entry ? "c32: by the vDSO" : "c32: no vDSO"); line();
#endif
    table();
    str("c32: done"); line();
    (void)p;
    sc(0, REBOOT, 0xfee1dead, 672274793, 0x4321fedc, 0, 0);
    for (;;) { }
}
#ifdef __x86_64__
__asm__(".globl _start\n_start: mov %rsp, %rdi\n and $-16, %rsp\n call start\n");
#else
__asm__(".globl _start\n_start: mov %esp, %eax\n and $-16, %esp\n sub $12, %esp\n push %eax\n call start\n");
#endif

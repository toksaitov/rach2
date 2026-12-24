/*
 * copy.c: as process 1 of a guest, without a C library, for i686 and x86-64:
 * the text of a symbolic link as readlink gives it back, for each length of 1
 * to 70 bytes at each place of a word, followed by bytes that are not zero,
 * and with its NUL as the last byte of a page before one that is not mapped;
 * and EFAULT for a string that runs into that page.
 */
#ifdef __x86_64__
enum { WRITE = 1, OPEN = 2, MMAP = 9, MUNMAP = 11, SYMLINK = 88, READLINK = 89, UNLINK = 87, MKDIR = 83, MOUNT = 165, REBOOT = 169, DUP2 = 33 };
static long call(long n, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d, r8 __asm__("r8") = e, r9 __asm__("r9") = f;
    __asm__ __volatile__("syscall" : "+a"(n) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                         : "rcx", "r11", "memory");
    return n;
}
#else
enum { WRITE = 4, OPEN = 5, MMAP = 192, MUNMAP = 91, SYMLINK = 83, READLINK = 85, UNLINK = 10, MKDIR = 39, MOUNT = 21, REBOOT = 88, DUP2 = 63 };
static long call(long n, long a, long b, long c, long d, long e, long f)
{
    long v[7] = {n, a, b, c, d, e, f};
    __asm__ __volatile__("pushl %%ebx; pushl %%ebp; movl 4(%%eax), %%ebx; movl 8(%%eax), %%ecx;"
                         "movl 12(%%eax), %%edx; movl 16(%%eax), %%esi; movl 20(%%eax), %%edi;"
                         "movl 24(%%eax), %%ebp; movl (%%eax), %%eax; int $0x80; popl %%ebp; popl %%ebx"
                         : "=a"(n) : "a"(v) : "ecx", "edx", "esi", "edi", "memory");
    return n;
}
#endif
#define P(x) ((long)(x))

static void put(const char *s, long v)
{
    char b[24];
    int i = 24, n = 0;

    while (s[n]) {
        n++;
    }
    call(WRITE, 1, P(s), n, 0, 0, 0);
    b[--i] = '\n';
    do {
        b[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    call(WRITE, 1, P(b + i), 24 - i, 0, 0, 0);
}

static long wrong, count;

static void one(char *s, int len)
{
    char got[128];
    long rc, i;

    for (i = 0; i < len; i++) {
        s[i] = (char)(i % 5 == 4 ? 0x80 + i : i % 7 == 3 ? 1 : 0xff - i);
    }
    s[len] = 0;
    for (i = 0; i < 128; i++) {
        got[i] = 0x55;
    }
    rc = call(SYMLINK, P(s), P("/mnt/l"), 0, 0, 0, 0);
    if (rc == 0) {
        rc = call(READLINK, P("/mnt/l"), P(got), 128, 0, 0, 0);
        call(UNLINK, P("/mnt/l"), 0, 0, 0, 0, 0);
    }
    count++;
    if (rc != len) {
        wrong++;
        put("copy: length ", len);
        return;
    }
    for (i = 0; i < len && got[i] == s[i]; i++) {
    }
    wrong += i != len || got[len] != 0x55;
}

void begin(void)
{
    char *m;
    int len, at;
    long i;

    call(MKDIR, P("/dev"), 0755, 0, 0, 0, 0);
    call(MOUNT, P("devtmpfs"), P("/dev"), P("devtmpfs"), 0, 0, 0);
    call(DUP2, call(OPEN, P("/dev/console"), 2, 0, 0, 0, 0), 1, 0, 0, 0, 0);
    put("copy: mount ", -call(MOUNT, P("tmpfs"), P("/mnt"), P("tmpfs"), 0, 0, 0));
    m = (char *)call(MMAP, 0, 8192, 3, 0x22, -1, 0);
    call(MUNMAP, P(m + 4096), 4096, 0, 0, 0, 0);
    for (len = 1; len <= 70; len++) {
        for (at = 0; at < 16; at++) {
            for (i = 0; i < 256; i++) {
                m[i] = 'z';
            }
            one(m + at, len);
        }
        one(m + 4095 - len, len);
        for (i = 0; i < len; i++) {
            m[4096 - len + i] = 'x';
        }
        count++;
        wrong += call(SYMLINK, P(m + 4096 - len), P("/mnt/l"), 0, 0, 0, 0) != -14;
    }
    put("copy: strings ", count);
    put("copy: wrong ", wrong);
    call(REBOOT, 0xfee1dead, 672274793, 0x4321fedc, 0, 0, 0);
    for (;;) {
    }
}
#ifdef __x86_64__
__asm__(".globl _start\n_start: andq $-16, %rsp\ncall begin\n");
#else
__asm__(".globl _start\n_start: andl $-16, %esp\ncall begin\n");
#endif

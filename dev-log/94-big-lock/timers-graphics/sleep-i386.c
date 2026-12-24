/* sleep-i386: the i386 sleeps by int 0x80, with no library: nanosleep,
 * clock_nanosleep and clock_nanosleep_time64, whole and cut short by an
 * interval timer's signal. It is built by
 * i686-elf-gcc -O2 -w -static -nostdlib -nostartfiles -ffreestanding \
 *     -o OUT sleep-i386.c $(i686-elf-gcc -print-libgcc-file-name) */
typedef long long i64;
static long sc(long n, long a, long b, long c, long d) { long r; __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "b"(a), "c"(b), "d"(c), "S"(d) : "memory"); return r; }
struct t32 { int s, ns; }; struct t64 { i64 s; int ns, hi; };
static char out[4096]; static int len, bad;
static void str(const char *s) { while (*s) out[len++] = *s++; }
static void num(int v) { char b[12]; int i = 0; unsigned u = v < 0 ? -(unsigned)v : (unsigned)v; if (v < 0) out[len++] = '-'; do b[i++] = '0' + u % 10; while (u /= 10); while (i) out[len++] = b[--i]; }
static int us(void) { struct t32 t; sc(265, 1, (long)&t, 0, 0); return t.s * 1000000 + t.ns / 1000; }
static void row(int ok, const char *w, int rc, int took, int left) { bad += !ok; str("sleep-i386: "); str(ok ? "ok: " : "FAILED: "); str(w); str(": "); num(rc); str(", "); num(took); str(" us, "); num(left); str(" us left\n"); }
static void hand(int s) { (void)s; }
static void rest(void);
__asm__(".text\nrest: movl $173, %eax\nint $0x80\n");
struct ksa { void (*h)(int); unsigned long fl; void (*re)(void); unsigned mask[2]; };
struct itv { int is, iu, vs, vu; };
void _start(void) {
    struct ksa sa = {hand, 0x04000004, rest, {0, 0}}; struct itv iv = {0, 0, 0, 30000}; struct t32 a, r; struct t64 b, q; int k, t, rc;
    sc(174, 14, (long)&sa, 0, 8);
    for (k = 0; k < 2; k++) {
        a.s = 0; a.ns = 60000000; r.s = r.ns = 0; if (k) sc(104, 0, (long)&iv, 0, 0); t = us(); rc = sc(162, (long)&a, (long)&r, 0, 0); t = us() - t; row(k ? rc == -4 && t >= 29000 && t < 45000 && r.ns / 1000 + t > 58000 : rc == 0 && t >= 60000 && t < 70000, "nanosleep 60 ms", rc, t, r.ns / 1000);
        r.s = r.ns = 0; if (k) sc(104, 0, (long)&iv, 0, 0); t = us(); rc = sc(267, 1, 0, (long)&a, (long)&r); t = us() - t; row(k ? rc == -4 && t >= 29000 && t < 45000 && r.ns / 1000 + t > 58000 : rc == 0 && t >= 60000 && t < 70000, "clock_nanosleep 60 ms", rc, t, r.ns / 1000);
        b.s = 0; b.ns = 60000000; b.hi = 0; q.s = q.ns = q.hi = 0; if (k) sc(104, 0, (long)&iv, 0, 0); t = us(); rc = sc(407, 1, 0, (long)&b, (long)&q); t = us() - t; row(k ? rc == -4 && t >= 29000 && t < 45000 && q.ns / 1000 + t > 58000 : rc == 0 && t >= 60000 && t < 70000, "clock_nanosleep_time64 60 ms", rc, t, q.ns / 1000);
    }
    str("sleep-i386: "); num(bad); str(" failed\n"); sc(4, 1, (long)out, len, 0); sc(1, bad, 0, 0, 0); }

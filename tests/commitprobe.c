/**
 * commitprobe: the committed memory, Committed_AS of /proc/meminfo, and the
 * overcommit policy, judged by Linux's rules (mm/mmap.c, mm/mprotect.c,
 * mm/mremap.c, kernel/fork.c, mm/shmem.c, ipc/shm.c, mm/util.c). Each row
 * reads Committed_AS before and after one change and requires the change
 * Linux makes to it, in kilobytes, within the few pages other processes may
 * charge meanwhile (`near`).
 *
 * Under overcommit_memory 0, the default: a private writable mapping
 * charges its length and its munmap gives it back; a read-only one and one
 * with MAP_NORESERVE charge nothing; shared anonymous memory charges its
 * length whatever its protection, and with MAP_NORESERVE each page as it is
 * touched; mprotect charges a private region it first makes writable, and
 * gives the charge back when the region stops being writable before a page
 * of it was written, but not after, and charges nothing in a region made
 * with MAP_NORESERVE; a MAP_FIXED mapping charges only what the region it
 * replaces did not; mremap charges and gives back the change of length; brk
 * charges its growth, and the stack its growth below the region exec made;
 * a fork's child charges its copy of the parent's charged regions, less
 * those with MADV_DONTFORK, and gives the charge back when it exits, and a
 * write that copies a page charges nothing; a memfd charges each page
 * written and gives it back at a truncation, and a System V segment
 * charges its size at shmget, or nothing with SHM_NORESERVE, and gives it
 * back at IPC_RMID. The reservations of the managed runtimes take Linux's
 * charges: a PROT_NONE reservation with MAP_NORESERVE committed by an mmap
 * with MAP_FIXED, as HotSpot commits its heap, charges what it commits and
 * gives it back at the PROT_NONE mmap that uncommits it; the same
 * reservation made writable by mprotect, as CoreCLR commits its heap,
 * charges nothing; and a writable chunk, as Mono's collector maps one,
 * charges its length. One mapping larger than memory and swap is ENOMEM,
 * with nothing charged.
 *
 * Under overcommit_memory 1 that mapping is made. Under overcommit_memory 2,
 * with vm.overcommit_kbytes 24 MiB above the committed memory and
 * vm.user_reserve_kbytes 0, a 16 MiB mapping is made and every charge that
 * would pass the limit is refused, with the committed memory left as it
 * was: a second mapping, one with MAP_NORESERVE, which the policy ignores,
 * shared anonymous memory, brk, mprotect, mremap, fork and shmget are
 * ENOMEM, and a memfd's write stops short. /proc/meminfo has CommitLimit,
 * half of MemTotal under the defaults, overcommit_kbytes when it is set,
 * and the four files the policy reads take Linux's values and writes.
 *
 * It runs as root, writes the overcommit settings, and puts back what it
 * found on every exit. Prints "COMMITPROBE OK" and exits 0 when every check
 * passes, and otherwise "COMMITPROBE FAIL count=N" and exits with N.
 *
 * etude's report (probe_report.h), for the case ETUDE_CASE names, has an
 * assertion for each check, which `check` names: `fields`, `sysctl`,
 * `private`, `readonly`, `noreserve`, `shared`, `shared-noreserve`,
 * `mprotect`, `mprotect-noreserve`, `fixed`, `mremap`, `brk`, `stack`,
 * `fork`, `fork-dontfork`, `cow`, `memfd`, `sysv`, `hotspot`, `coreclr`,
 * `mono`, `guess`, `always`, `never` and `never-kept`.
 */

#include "probe.h"
#include "probe_report.h"

#define PAGE  4096L
#define MIB   (1024L * 1024L)
#define SLACK 128L /* kilobytes */

#define PROT_NONE      0x0
#define PROT_READ      0x1
#define PROT_WRITE     0x2
#define MAP_SHARED     0x01
#define MAP_PRIVATE    0x02
#define MAP_FIXED      0x10
#define MAP_ANONYMOUS  0x20
#define MAP_NORESERVE  0x4000
#define MREMAP_MAYMOVE 1
#define MADV_DONTFORK  10
#define O_RDONLY       0
#define O_WRONLY       1
#define IPC_PRIVATE    0
#define IPC_CREAT      01000
#define IPC_RMID       0
#define SHM_NORESERVE  010000
#define ENOMEM         12
#define ENOSPC         28

#if defined __x86_64__
#define NR_MADVISE      28
#define NR_SHMGET       29
#define NR_SHMCTL       31
#define NR_MEMFD_CREATE 319
#else
#define NR_MADVISE      219
#define NR_SHMGET       395
#define NR_SHMCTL       396
#define NR_MEMFD_CREATE 356
#endif

/* The overcommit settings, which the probe writes and puts back. */
#define VM_MODE   "/proc/sys/vm/overcommit_memory"
#define VM_RATIO  "/proc/sys/vm/overcommit_ratio"
#define VM_KBYTES "/proc/sys/vm/overcommit_kbytes"
#define VM_USER   "/proc/sys/vm/user_reserve_kbytes"

static int fails;
static long saved_mode = -1, saved_ratio = -1, saved_kbytes = -1, saved_user = -1;
static char page_bytes[PAGE];
static int fds[2]; /* the pipe a fork's child reports its readings on */

/** The length of the string `s`. */
static long length(const char *s)
{
    long n = 0;

    while (s[n] != '\0') {
        n++;
    }
    return n;
}

/** Write `s` to standard output. */
static void out(const char *s)
{
    syscall3(SYS_WRITE, 1, (long)s, length(s));
}

/** `v` in decimal, with its sign, in `buf`, which holds 24 bytes. */
static char *decimal(char *buf, long v)
{
    char *p = buf + 23;
    unsigned long u = v < 0 ? 0UL - (unsigned long)v : (unsigned long)v;

    *p = '\0';
    do {
        *--p = (char)('0' + u % 10);
        u /= 10;
    } while (u != 0);
    if (v < 0) {
        *--p = '-';
    }
    return p;
}

/** Begin the part of the assertion `id` (probe_report.h), unless it is the
 * part open. */
static void part(const char *id)
{
    static const char *open;
    int i = 0;

    if (open != 0) {
        while (id[i] != '\0' && open[i] == id[i]) {
            i++;
        }
        if (open[i] == id[i]) {
            return;
        }
    }
    report_part(id);
    open = id;
}

/** Count a failure of the assertion `id` when `cond` is false, printing
 * `msg` and `seen`, the value the probe read. */
static void check(int cond, const char *id, const char *msg, long seen)
{
    char buf[24];

    part(id);
    if (!cond) {
        fails++;
        out("  FAIL: ");
        out(msg);
        out(": ");
        out(decimal(buf, seen));
        out("\n");
        report_miss(msg);
    }
}

/** The number after `key` in /proc/meminfo, in kilobytes, or -1. The file is
 * read whole, which a 4 KiB buffer holds. */
static long meminfo(const char *key)
{
    static char text[4096];
    long fd = syscall3(SYS_OPEN, (long)"/proc/meminfo", O_RDONLY, 0);
    long n, i, k;

    if (fd < 0) {
        return -1;
    }
    n = syscall3(SYS_READ, fd, (long)text, (long)sizeof(text) - 1);
    syscall1(SYS_CLOSE, fd);
    if (n <= 0) {
        return -1;
    }
    text[n] = '\0';
    for (i = 0; i < n; i++) {
        if (i != 0 && text[i - 1] != '\n') {
            continue;
        }
        for (k = 0; key[k] != '\0' && text[i + k] == key[k]; k++) {
        }
        if (key[k] == '\0') {
            long v = 0;

            i += k;
            while (text[i] == ' ') {
                i++;
            }
            while (text[i] >= '0' && text[i] <= '9') {
                v = v * 10 + (text[i++] - '0');
            }
            return v;
        }
    }
    return -1;
}

/** Whether `d`, a change of Committed_AS in kilobytes, is `want` within
 * SLACK: the count is the whole machine's, and etude's agent, which reads the
 * probe's output, maps and frees a page or two of its own meanwhile. Each
 * change a check tells apart is 1 MiB or more. */
static int near(long d, long want)
{
    return d >= want - SLACK && d <= want + SLACK;
}

/** Committed_AS, in kilobytes. */
static long committed(void)
{
    return meminfo("Committed_AS:");
}

/** The number in the /proc/sys file `path`, or -1. */
static long sysctl_get(const char *path)
{
    unsigned v = probe_procfield(path, "");

    return v == 0xFFFFFFFFu ? -1 : (long)v;
}

/** Write `v` to the /proc/sys file `path`: the write's result. */
static long sysctl_put(const char *path, long v)
{
    char buf[24], line[25];
    const char *s = decimal(buf, v);
    long fd = syscall3(SYS_OPEN, (long)path, O_WRONLY, 0);
    long n, rc;

    if (fd < 0) {
        return fd;
    }
    for (n = 0; s[n] != '\0'; n++) {
        line[n] = s[n];
    }
    line[n++] = '\n';
    rc = syscall3(SYS_WRITE, fd, (long)line, n);
    syscall1(SYS_CLOSE, fd);
    return rc;
}

/** Put back the overcommit settings the probe found: the mode first, so that
 * the others never act under overcommit_memory 2, and the ratio after the
 * kilobytes, since a write of either sets the other to 0. */
static void restore(void)
{
    if (saved_mode >= 0) {
        sysctl_put(VM_MODE, saved_mode);
    }
    if (saved_kbytes > 0) {
        sysctl_put(VM_KBYTES, saved_kbytes);
    } else if (saved_ratio >= 0) {
        sysctl_put(VM_RATIO, saved_ratio);
    }
    if (saved_user >= 0) {
        sysctl_put(VM_USER, saved_user);
    }
}

/** A private anonymous mapping of `len` bytes with `prot` and the extra
 * `flags`: its address, or a negated errno. */
static long map(long len, long prot, long flags)
{
    return probe_mmap(0, len, prot, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
}

/** munmap of [addr, addr + len). */
static long unmap(long addr, long len)
{
    return syscall2(SYS_MUNMAP, addr, len);
}

/** Write one byte in each of `pages` pages from `addr`. */
static void touch(long addr, long pages)
{
    long i;

    for (i = 0; i < pages; i++) {
        ((volatile char *)addr)[i * PAGE] = 1;
    }
}

/** Recurse `depth` frames of 1 KiB, each written, and return Committed_AS
 * read in the deepest. */
static long deep(int depth)
{
    volatile char frame[1024];
    long c;
    int i;

    for (i = 0; i < (int)sizeof(frame); i += 64) {
        frame[i] = (char)depth;
    }
    c = depth > 0 ? deep(depth - 1) : committed();
    return c + frame[0] - (char)depth;
}

/** Fork a child that reads Committed_AS, writes one byte in each of `pages`
 * pages from `addr`, reads it again and exits. The child's first reading
 * less the parent's before the fork in `*charge`, its second less its first
 * in `*cow`; the fork's result when it failed, or 0 once the child is
 * reaped. */
static long fork_charge(long addr, long pages, long *charge, long *cow)
{
    long before = committed();
    long seen[2] = {-1, -1};
    long pid;
    int status = 0;

    if (syscall1(SYS_PIPE, (long)fds) != 0) {
        return -1;
    }
    pid = syscall0(SYS_FORK);
    if (pid == 0) {
        seen[0] = committed();
        touch(addr, pages);
        seen[1] = committed();
        syscall3(SYS_WRITE, fds[1], (long)seen, (long)sizeof(seen));
        syscall1(SYS_EXIT_GROUP, 0);
    }
    syscall1(SYS_CLOSE, fds[1]);
    if (pid > 0) {
        syscall3(SYS_READ, fds[0], (long)seen, (long)sizeof(seen));
        syscall4(SYS_WAIT4, pid, (long)&status, 0, 0);
    }
    syscall1(SYS_CLOSE, fds[0]);
    *charge = seen[0] - before;
    *cow = seen[1] - seen[0];
    return pid < 0 ? pid : 0;
}

/** The rows of overcommit_memory 0 that need no setting written. */
static void guess_rows(void)
{
    long c, d, p, q;

    c = committed();
    p = map(16 * MIB, PROT_READ | PROT_WRITE, 0);
    d = committed() - c;
    check(!sys_failed(p) && near(d, 16384), "private", "a private writable mapping charges 16 MiB",
          d);
    unmap(p, 16 * MIB);
    d = committed() - c;
    check(near(d, 0), "private", "its munmap gives the 16 MiB back", d);

    p = map(16 * MIB, PROT_READ, 0);
    d = committed() - c;
    check(!sys_failed(p) && near(d, 0), "readonly", "a read-only private mapping charges nothing",
          d);
    unmap(p, 16 * MIB);

    p = map(16 * MIB, PROT_READ | PROT_WRITE, MAP_NORESERVE);
    d = committed() - c;
    check(!sys_failed(p) && near(d, 0), "noreserve", "MAP_NORESERVE charges nothing", d);
    unmap(p, 16 * MIB);

    p = probe_mmap(0, 16 * MIB, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    d = committed() - c;
    check(!sys_failed(p) && near(d, 16384), "shared",
          "read-only shared anonymous memory charges its 16 MiB", d);
    unmap(p, 16 * MIB);
    d = committed() - c;
    check(near(d, 0), "shared", "its munmap gives the 16 MiB back", d);

    p = probe_mmap(0, 16 * MIB, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE,
                   -1, 0);
    d = committed() - c;
    check(!sys_failed(p) && near(d, 0), "shared-noreserve",
          "shared anonymous memory with MAP_NORESERVE charges nothing", d);
    if (!sys_failed(p)) {
        touch(p, 256);
        d = committed() - c;
        check(near(d, 1024), "shared-noreserve", "256 pages touched charge 1 MiB", d);
        unmap(p, 16 * MIB);
    }
    d = committed() - c;
    check(near(d, 0), "shared-noreserve", "its munmap gives the pages back", d);

    p = map(16 * MIB, PROT_READ, 0);
    syscall3(SYS_MPROTECT, p, 16 * MIB, PROT_READ | PROT_WRITE);
    d = committed() - c;
    check(near(d, 16384), "mprotect", "mprotect making a private region writable charges it", d);
    syscall3(SYS_MPROTECT, p, 16 * MIB, PROT_READ);
    d = committed() - c;
    check(near(d, 0), "mprotect", "read-only again before a write gives the charge back", d);
    syscall3(SYS_MPROTECT, p, 16 * MIB, PROT_READ | PROT_WRITE);
    touch(p, 1);
    syscall3(SYS_MPROTECT, p, 16 * MIB, PROT_READ);
    d = committed() - c;
    check(near(d, 16384), "mprotect", "read-only after a write keeps the charge", d);
    unmap(p, 16 * MIB);

    p = map(16 * MIB, PROT_NONE, MAP_NORESERVE);
    syscall3(SYS_MPROTECT, p, 16 * MIB, PROT_READ | PROT_WRITE);
    d = committed() - c;
    check(!sys_failed(p) && near(d, 0), "mprotect-noreserve",
          "mprotect of a MAP_NORESERVE region charges nothing", d);
    unmap(p, 16 * MIB);

    p = map(16 * MIB, PROT_READ | PROT_WRITE, 0);
    q = probe_mmap(p + 4 * MIB, 4 * MIB, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    d = committed() - c;
    check(q == p + 4 * MIB && near(d, 16384), "fixed",
          "MAP_FIXED over a charged range charges nothing more", d);
    q = probe_mmap(p + 8 * MIB, 4 * MIB, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    d = committed() - c;
    check(q == p + 8 * MIB && near(d, 12288), "fixed",
          "MAP_FIXED with MAP_NORESERVE gives the range's charge back", d);
    unmap(p, 16 * MIB);

    p = map(4 * MIB, PROT_READ | PROT_WRITE, 0);
    q = syscall5(SYS_MREMAP, p, 4 * MIB, 12 * MIB, MREMAP_MAYMOVE, 0);
    d = committed() - c;
    check(!sys_failed(q) && near(d, 12288), "mremap", "mremap from 4 MiB to 12 MiB charges 8 MiB",
          d);
    if (!sys_failed(q)) {
        p = q;
        q = syscall5(SYS_MREMAP, p, 12 * MIB, 2 * MIB, 0, 0);
        d = committed() - c;
        check(q == p && near(d, 2048), "mremap", "mremap down to 2 MiB gives 10 MiB back", d);
    }
    unmap(p, 2 * MIB);

    p = syscall1(SYS_BRK, 0);
    q = syscall1(SYS_BRK, p + MIB);
    d = committed() - c;
    check(q == p + MIB && near(d, 1024), "brk", "brk growing by 1 MiB charges it", d);
    syscall1(SYS_BRK, p);
    d = committed() - c;
    check(near(d, 0), "brk", "brk back gives it back", d);
}

/** The rows of the stack, a fork and the files of shared memory. */
static void sharing_rows(void)
{
    long c, d, p, x, y, fd, i, done;
    long charge[3], cow, spare, forked;

    c = committed();
    d = deep(384) - c;
    check(d >= 128 && d <= 512 && d % 4 == 0, "stack",
          "384 KiB of stack charges its growth below exec's region", d);
    d = committed() - c;
    check(d >= 128, "stack", "the grown stack keeps its charge", d);

    x = map(8 * MIB, PROT_READ | PROT_WRITE, 0);
    y = map(4 * MIB, PROT_READ | PROT_WRITE, 0);
    syscall3(NR_MADVISE, y, 4 * MIB, MADV_DONTFORK);
    touch(x, 16);
    c = committed();
    forked = fork_charge(x, 16, &charge[0], &cow);
    d = committed() - c;
    unmap(y, 4 * MIB);
    fork_charge(x, 0, &charge[1], &spare);
    unmap(x, 8 * MIB);
    fork_charge(x, 0, &charge[2], &spare);
    check(forked == 0 && charge[0] > 8192, "fork", "a fork's child charges its copy", charge[0]);
    check(near(d, 0), "fork", "the child's exit gives its charge back", d);
    check(near(charge[1] - charge[2], 8192), "fork", "an 8 MiB region charges 8 MiB to the child",
          charge[1] - charge[2]);
    check(near(charge[1], charge[0]), "fork-dontfork",
          "a region with MADV_DONTFORK is not charged to the child", charge[1] - charge[0]);
    check(near(cow, 0), "cow", "the child's writes that copy 16 pages charge nothing", cow);

    c = committed();
    fd = syscall2(NR_MEMFD_CREATE, (long)"commitprobe", 0);
    probe_ftruncate64((int)fd, 16 * MIB);
    d = committed() - c;
    check(fd >= 0 && near(d, 0), "memfd", "a memfd's size charges nothing", d);
    for (i = 0; i < 256; i++) {
        syscall3(SYS_WRITE, fd, (long)page_bytes, PAGE);
    }
    d = committed() - c;
    check(near(d, 1024), "memfd", "256 pages written charge 1 MiB", d);
    probe_ftruncate64((int)fd, 0);
    d = committed() - c;
    check(near(d, 0), "memfd", "a truncation to 0 gives them back", d);
    syscall1(SYS_CLOSE, fd);

    i = syscall3(NR_SHMGET, IPC_PRIVATE, 16 * MIB, IPC_CREAT | 0600);
    d = committed() - c;
    check(i >= 0 && near(d, 16384), "sysv", "shmget of 16 MiB charges it", d);
    syscall3(NR_SHMCTL, i, IPC_RMID, 0);
    d = committed() - c;
    check(near(d, 0), "sysv", "IPC_RMID gives it back", d);
    i = syscall3(NR_SHMGET, IPC_PRIVATE, 16 * MIB, IPC_CREAT | SHM_NORESERVE | 0600);
    d = committed() - c;
    check(i >= 0 && near(d, 0), "sysv", "shmget with SHM_NORESERVE charges nothing", d);
    syscall3(NR_SHMCTL, i, IPC_RMID, 0);

    p = map(64 * MIB, PROT_NONE, MAP_NORESERVE);
    done = probe_mmap(p + 8 * MIB, 8 * MIB, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    d = committed() - c;
    check(!sys_failed(p) && done == p + 8 * MIB && near(d, 8192), "hotspot",
          "a commit by MAP_FIXED in a MAP_NORESERVE reservation charges 8 MiB", d);
    probe_mmap(p + 8 * MIB, 8 * MIB, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    d = committed() - c;
    check(near(d, 0), "hotspot", "the uncommit by a PROT_NONE mapping gives it back", d);
    syscall3(SYS_MPROTECT, p + 16 * MIB, 8 * MIB, PROT_READ | PROT_WRITE);
    touch(p + 16 * MIB, 16);
    d = committed() - c;
    check(near(d, 0), "coreclr", "a commit by mprotect in the reservation charges nothing", d);
    unmap(p, 64 * MIB);
    p = map(4 * MIB, PROT_READ | PROT_WRITE, 0);
    d = committed() - c;
    check(!sys_failed(p) && near(d, 4096), "mono", "a writable 4 MiB chunk charges it", d);
    unmap(p, 4 * MIB);
}

/** The rows of the three modes, which write the settings. */
static void mode_rows(void)
{
    long total = meminfo("MemTotal:");
    long c, d, p, q, x, fd, i, done, charge, cow;

    c = committed();
    p = map((total + 4096) * 1024, PROT_READ | PROT_WRITE, 0);
    d = committed() - c;
    check(p == -ENOMEM && near(d, 0), "guess",
          "under mode 0 a mapping larger than memory is ENOMEM, charging nothing", p);
    p = map(total / 2 * 1024, PROT_READ | PROT_WRITE, 0);
    check(!sys_failed(p), "guess", "under mode 0 a mapping of half of memory is made", p);
    unmap(p, total / 2 * 1024);

    check(sysctl_put(VM_MODE, 1) > 0, "always", "overcommit_memory takes 1", 1);
    p = map(2 * total * 1024, PROT_READ | PROT_WRITE, 0);
    d = committed() - c;
    check(!sys_failed(p) && near(d, 2 * total), "always",
          "under mode 1 a mapping of twice memory is made and charged", d);
    unmap(p, 2 * total * 1024);
    sysctl_put(VM_MODE, 0);

    sysctl_put(VM_USER, 0);
    c = committed();
    sysctl_put(VM_KBYTES, c + 24576);
    check(sysctl_put(VM_MODE, 2) > 0, "never", "overcommit_memory takes 2", 2);
    x = map(16 * MIB, PROT_READ | PROT_WRITE, 0);
    d = committed() - c;
    check(!sys_failed(x) && near(d, 16384), "never", "a 16 MiB mapping under the limit is made", d);
    p = map(16 * MIB, PROT_READ | PROT_WRITE, 0);
    check(p == -ENOMEM, "never", "a second 16 MiB mapping is ENOMEM", p);
    p = map(16 * MIB, PROT_READ | PROT_WRITE, MAP_NORESERVE);
    check(p == -ENOMEM, "never", "MAP_NORESERVE is ENOMEM too", p);
    p = probe_mmap(0, 16 * MIB, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(p == -ENOMEM, "never", "shared anonymous memory is ENOMEM", p);
    p = syscall1(SYS_BRK, 0);
    q = syscall1(SYS_BRK, p + 16 * MIB);
    check(q == p, "never", "brk keeps its break", q - p);
    p = map(16 * MIB, PROT_READ, 0);
    q = syscall3(SYS_MPROTECT, p, 16 * MIB, PROT_READ | PROT_WRITE);
    check(!sys_failed(p) && q == -ENOMEM, "never", "mprotect making it writable is ENOMEM", q);
    unmap(p, 16 * MIB);
    q = syscall5(SYS_MREMAP, x, 16 * MIB, 32 * MIB, MREMAP_MAYMOVE, 0);
    check(q == -ENOMEM, "never", "mremap growing to 32 MiB is ENOMEM", q);
    q = fork_charge(x, 0, &charge, &cow);
    check(q == -ENOMEM, "never", "fork is ENOMEM", q);
    i = syscall3(NR_SHMGET, IPC_PRIVATE, 16 * MIB, IPC_CREAT | 0600);
    check(i == -ENOMEM, "never", "shmget is ENOMEM", i);
    if (i >= 0) {
        syscall3(NR_SHMCTL, i, IPC_RMID, 0);
    }
    fd = syscall2(NR_MEMFD_CREATE, (long)"commitprobe", 0);
    for (i = done = 0; i < 4096; i++) {
        q = syscall3(SYS_WRITE, fd, (long)page_bytes, PAGE);
        if (q != PAGE) {
            break;
        }
        done += q;
    }
    check(fd >= 0 && done < 16 * MIB && (q == -ENOSPC || q >= 0), "never",
          "a memfd's write of 16 MiB stops short", done / 1024);
    syscall1(SYS_CLOSE, fd);
    d = committed() - c;
    check(near(d, 16384), "never-kept", "the refusals leave the committed memory as it was", d);
    unmap(x, 16 * MIB);
    x = map(16 * MIB, PROT_READ | PROT_WRITE, 0);
    d = committed() - c;
    check(!sys_failed(x) && near(d, 16384), "never-kept",
          "a 16 MiB mapping is made again after the first goes", d);
    unmap(x, 16 * MIB);
    restore();
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** The probe: the rows of the opening comment, each counted by `check`;
 * `_start` calls it with the initial stack. */
void probe_main(unsigned long *sp)
{
    char buf[24];
    long total, limit;

    report_begin(report_case((char **)(sp + 1) + sp[0] + 1, "guest.default.commitprobe"));
    out("commitprobe: start\n");
    saved_mode = sysctl_get(VM_MODE);
    saved_ratio = sysctl_get(VM_RATIO);
    saved_kbytes = sysctl_get(VM_KBYTES);
    saved_user = sysctl_get(VM_USER);

    total = meminfo("MemTotal:");
    limit = meminfo("CommitLimit:");
    check(committed() > 0 && meminfo("SwapTotal:") == 0 && limit == total / 4 * 50 / 100 * 4,
          "fields", "CommitLimit is half of MemTotal with no swap", limit);
    check(saved_mode == 0 && saved_ratio == 50 && saved_kbytes == 0 && saved_user > 0, "sysctl",
          "the settings start at Linux's defaults", saved_mode);
    check(sysctl_put(VM_MODE, 3) == -22 && sysctl_get(VM_MODE) == 0, "sysctl",
          "overcommit_memory refuses 3 with EINVAL", sysctl_get(VM_MODE));
    sysctl_put(VM_KBYTES, 65536);
    check(sysctl_get(VM_RATIO) == 0 && meminfo("CommitLimit:") == 65536, "sysctl",
          "overcommit_kbytes sets CommitLimit and makes the ratio 0", meminfo("CommitLimit:"));
    sysctl_put(VM_RATIO, 50);
    check(sysctl_get(VM_KBYTES) == 0 && meminfo("CommitLimit:") == limit, "sysctl",
          "overcommit_ratio makes overcommit_kbytes 0", sysctl_get(VM_KBYTES));
    restore();

    guess_rows();
    sharing_rows();
    mode_rows();
    restore();
    report_finish();

    if (fails == 0) {
        out("COMMITPROBE OK\n");
    } else {
        out("COMMITPROBE FAIL count=");
        out(decimal(buf, fails));
        out("\n");
    }
    syscall1(SYS_EXIT_GROUP, fails);
}

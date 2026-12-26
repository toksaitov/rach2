/**
 * memprobe: memory above the kernel's 64 MiB identity window, from user
 * space.
 *
 * `memprobe MIB`: the probe maps MIB megabytes anonymously, writes each page
 * a pattern of its own index, and reads every page back, so that the frames
 * above the identity window (HARD_MEMORY_LIMIT), which the kernel reaches
 * only by mapping them, hold what was written and no two pages share a
 * frame. Then it forks: the child rewrites every fourth page and checks the
 * rest, and the parent, once the child has exited, finds every page as it
 * wrote it, which is the copy-on-write copy through the kernel's temporary
 * mappings. Then a child executes `memprobe fresh`, which maps 16 MiB and
 * requires every byte zero, since a frame that held the pattern a moment ago
 * must come back clean. Then the mapping is unmapped, and the available
 * memory `/proc/meminfo` reports must not have fallen by more than 256 KiB,
 * the mapping's page tables aside, which stay with the process until it
 * exits, so the frames came back, and the kernel's records of the pages,
 * the reverse map's among them, went with them. It is MemAvailable, which
 * counts the runs the kernel heap keeps mapped for reuse (KReclaimable),
 * and not MemFree, which falls as the heap keeps the runs the records were
 * in. A failure prints MemFree, MemAvailable and HeapPages before the
 * mapping and after the unmap. The mapping and the pattern come first and the
 * fork after, so that the fork's page tables and directory, which the kernel
 * takes from its heap, are taken while the frames below the window are in
 * use. On x86-64 MIB may pass 4096, and a mapping of more memory than lies
 * below 4 GiB has pages in the frames above it, as `tests/run bigmem` asks.
 *
 * `memprobe fail`, under `rach2.framefail`: with a patterned mapping of its
 * own, for each count from one to thirty-two the probe arms that frame
 * allocation to fail and forks, and then forks a child that arms it itself
 * and execs `memprobe fresh`. A fork or an exec that meets the failure
 * answers ENOMEM, or the child exits as it would without it, or, for an exec
 * that met it after the old image was gone, the kernel ends the child. After
 * every attempt the parent's pages read as it wrote them and take a write,
 * and the available memory is within 64 KiB of what it was, so nothing
 * leaked and nothing that survived was changed. It is MemAvailable, which
 * counts the runs the kernel heap keeps mapped for reuse (KReclaimable),
 * and not MemFree, which falls as those fill with the lengths a failed
 * fork or exec freed. It is read once RcuPending is 0, since an exited
 * child's records go only after a grace period. Last it stacks mounts on
 * /proc, the first frame of each refused, and every one is made: the VFS asks
 * again for its memory, which the kernel heap refused with no frame to be had.
 *
 * `memprobe total` prints the MemTotal `/proc/meminfo` reports, in KiB, as
 * `MEMPROBE MemTotal N kB`, for a suite to judge against the machine's size.
 *
 * `memprobe zap MIB`: the probe maps MIB megabytes anonymously and writes
 * each page, lets the pages go with one madvise(MADV_DONTNEED), finds them
 * zero, writes each again and unmaps the range with one munmap. Each of the
 * two calls must give back the frame of every page of the range, by the free
 * memory just before and after it.
 *
 * `memprobe hog`, under vm.overcommit_memory 2 as an ordinary user: the
 * probe maps anonymous memory a megabyte at a time and writes each page,
 * until an mmap is refused with ENOMEM, which it is once the committed
 * memory would pass CommitLimit less vm.admin_reserve_kbytes, the share
 * Linux keeps for a caller with CAP_SYS_ADMIN; then a fork, which commits a
 * copy of every region, must be refused with ENOMEM, the probe prints
 * "MEMPROBE HOG: fork refused with ENOMEM", and it waits in pause holding
 * what it took until it is killed, ignoring the hangup its shell's exit
 * sends. The mount suite then logs in as root beside it, in the room the
 * reserve kept, and kills it. Under the other policies nothing refuses a
 * runaway short of memory, which reclaim or the OOM killer then ends, so
 * the probe fails at once unless the policy is 2.
 *
 * The probe executes itself as `/memprobe`, or by the absolute path it was
 * started by (probe_args.h), as a native run starts it from its workspace.
 * Given `machine=native` as well, `memprobe MIB` leaves out the fall of the
 * available memory after the unmap, since on a machine that is already up
 * the other processes move it.
 *
 * Prints "MEMPROBE OK" or "MEMPROBE FAIL: reason". Freestanding; direct
 * system calls (probe.h).
 */

#include "probe.h"
#include "probe_args.h"

#define PROT_READ     0x1
#define PROT_WRITE    0x2
#define MAP_PRIVATE   0x02
#define MAP_ANONYMOUS 0x20
#define O_RDONLY      0
#define O_WRONLY      1
#define ENOMEM        12

#define PAGE 4096u

/* madvise(2), mount(2) and umount2(2), by their numbers on the architecture,
 * and MADV_DONTNEED. */
#if defined __x86_64__
#define SYS_MADVISE 28
#define SYS_MOUNT   165
#define SYS_UMOUNT2 166
#else
#define SYS_MADVISE 219
#define SYS_MOUNT   21
#define SYS_UMOUNT2 52
#endif
#define MADV_DONTNEED 4

/* The KiB of page tables a mapping of `pages` pages keeps until the process
 * exits, by the kernel's architecture, which an i386 program on the x86-64
 * kernel has too: on i686 a table for each 4 MiB, and on x86-64 a table for
 * each 2 MiB, a directory for each GiB and a pointer table for the 512 GiB
 * the mapping is in, each a page and one more of each for a mapping across a
 * boundary. */
#define TABLE_KIB(pages)                                                     \
    (probe_kernel_wide() ? ((pages) / 512 + (pages) / (512ul * 512) + 4) * 4 \
                         : ((pages) / 1024 + 1) * 4)

/** An anonymous mapping of `len` bytes; its address, or a negated errno. */
static unsigned long mmap_anon(unsigned long len)
{
    return (unsigned long)probe_mmap(0, (long)len, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

/** exit(2); does not return. */
static void sys_exit(int status)
{
    syscall1(SYS_EXIT, status);
    __builtin_unreachable();
}

/** The length of the string `s`. */
static size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

/** Write the string `s` to standard output. */
static void print(const char *s)
{
    syscall3(SYS_WRITE, 1, (long)s, (int)strlen(s));
}

/** Write `v` in decimal to standard output. */
static void print_num(unsigned long v)
{
    char tmp[21];
    int n = 0;

    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) {
        syscall3(SYS_WRITE, 1, (long)&tmp[--n], 1);
    }
}

/** Write the string `s` and a newline to standard output. */
static void puts(const char *s)
{
    syscall3(SYS_WRITE, 1, (long)s, (int)strlen(s));
    syscall3(SYS_WRITE, 1, (long)"\n", 1);
}

/** Print "MEMPROBE FAIL: `why`" and exit 1. */
static void fail(const char *why)
{
    syscall3(SYS_WRITE, 1, (long)"MEMPROBE FAIL: ", 15);
    puts(why);
    sys_exit(1);
}

/** The value page `i` of a mapping holds in its word `w`. */
static unsigned pattern(unsigned i, unsigned w)
{
    return (i * 0x9E3779B1u) ^ (w * 0x01000193u) ^ 0xA5A5A5A5u;
}

/** Write the pattern of page `i` to every 64th word of the page at `p`. */
static void write_page(unsigned *p, unsigned i)
{
    unsigned w;

    for (w = 0; w < PAGE / 4; w += 64) {
        p[w] = pattern(i, w);
    }
}

/** Whether the page at `p` holds the pattern of page `i` in every 64th
 * word. */
static int check_page(const unsigned *p, unsigned i)
{
    unsigned w;

    for (w = 0; w < PAGE / 4; w += 64) {
        if (p[w] != pattern(i, w)) {
            return 0;
        }
    }
    return 1;
}

/** The field `key`, with its colon, of /proc/meminfo, in KiB, or 0. */
static unsigned long meminfo_kib(const char *key)
{
    static char buf[1024];
    int fd = syscall3(SYS_OPEN, (long)"/proc/meminfo", O_RDONLY, 0);
    int n, i;

    if (fd < 0) {
        return 0;
    }
    n = syscall3(SYS_READ, fd, (long)buf, (int)sizeof(buf) - 1);
    syscall1(SYS_CLOSE, fd);
    if (n <= 0) {
        return 0;
    }
    buf[n] = 0;
    for (i = 0; i + 8 < n; i++) {
        int k;

        for (k = 0; key[k] && buf[i + k] == key[k]; k++) {
        }
        if (!key[k]) {
            unsigned long v = 0;

            i += k;
            while (buf[i] == ' ') {
                i++;
            }
            while (buf[i] >= '0' && buf[i] <= '9') {
                v = v * 10 + (unsigned long)(buf[i] - '0');
                i++;
            }
            return v;
        }
    }
    return 0;
}

/** MemFree from /proc/meminfo, in KiB, or 0. */
static unsigned long mem_free_kib(void)
{
    return meminfo_kib("MemFree:");
}

/** MemAvailable, in KiB: the free memory and what reclaim gives back, once
 * the records of the children that are gone have gone too
 * (`probe_meminfo_settled`). Given `machine=native`, whose other processes
 * leave such records at any time, and on a kernel that does not count them, it
 * is read at once. */
static unsigned long mem_available_kib(void)
{
    unsigned settled = probe_native() ? 0xFFFFFFFFu : probe_meminfo_settled("MemAvailable:");

    return settled != 0xFFFFFFFFu ? settled : meminfo_kib("MemAvailable:");
}

/* MemFree, MemAvailable and HeapPages before the mapping, for the record
 * a failed `check_frames_back` prints. */
static unsigned long free_before, available_before, heap_before;

/** Print a line `MEMPROBE WHEN: MemFree F MemAvailable A HeapPages H`. */
static void print_memory(const char *when, unsigned long f, unsigned long a, unsigned long h)
{
    print("MEMPROBE ");
    print(when);
    print(": MemFree ");
    print_num(f);
    print(" MemAvailable ");
    print_num(a);
    print(" HeapPages ");
    print_num(h);
    print("\n");
}

/** Fail unless the available memory has come back after the unmap of
 * `pages` pages to within 256 KiB of `before`, the mapping's page tables
 * (TABLE_KIB), which stay with the process, aside; given `machine=native`,
 * whose other processes move it, make no comparison. A failure prints the
 * counts before the mapping and now. */
static void check_frames_back(unsigned long before, unsigned long pages)
{
    if (!probe_native() && mem_available_kib() + 256 + TABLE_KIB(pages) < before) {
        print_memory("before", free_before, available_before, heap_before);
        print_memory("after", mem_free_kib(), mem_available_kib(), meminfo_kib("HeapPages:"));
        fail("the frames did not come back");
    }
}

/** `memprobe total`: print the MemTotal /proc/meminfo reports and exit. */
static void run_total(void)
{
    unsigned long total = meminfo_kib("MemTotal:");

    if (total == 0) {
        fail("MemTotal");
    }
    print("MEMPROBE MemTotal ");
    print_num(total);
    print(" kB\n");
    sys_exit(0);
}

/** The decimal number at the start of `s`, 0 when there is none. */
static unsigned parse_mib(const char *s)
{
    unsigned v = 0;

    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (unsigned)(*s - '0');
        s++;
    }
    return v;
}

/** Wait for the child `pid`: its wait status, or -1 when waitpid fails. */
static int wait_status(int pid)
{
    int status = -1;

    if (syscall3(SYS_WAITPID, pid, (long)&status, 0) != pid) {
        return -1;
    }
    return status;
}

/** `memprobe fresh`: 16 MiB mapped, every word zero. Exits 0, 2 when the
 * mapping fails, or 3 at a word that is not zero. */
static void run_fresh(void)
{
    unsigned len = 16u << 20;
    unsigned long base = mmap_anon(len);
    unsigned i, w;

    if (sys_failed((long)base)) {
        sys_exit(2);
    }
    for (i = 0; i < len / PAGE; i++) {
        const unsigned *p = (const unsigned *)(base + i * PAGE);

        for (w = 0; w < PAGE / 4; w++) {
            if (p[w] != 0) {
                sys_exit(3);
            }
        }
    }
    sys_exit(0);
}

/* `/dev/framefail`, which `run_fail` opens before it arms the first count. */
static int framefail = -1;

/**
 * Arm the frame allocator to fail its `n`-th allocation in a system call, or
 * disarm it with 0. The count goes through the descriptor `run_fail` opened
 * once: an open allocates, and a count a fork or an exec left unspent would
 * fail the open that was to disarm it. The write allocates nothing.
 */
static void arm(unsigned n)
{
    char digits[12];
    int i = 0;
    unsigned v = n;

    do {
        digits[i++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    for (v = 0; v < (unsigned)i / 2; v++) {
        char t = digits[v];
        digits[v] = digits[i - 1 - (int)v];
        digits[i - 1 - (int)v] = t;
    }
    if (syscall3(SYS_WRITE, framefail, (long)digits, i) != i) {
        fail("rach2.framefail is not on this boot's line");
    }
}

/** Check that the parent's `pages` pages at `base` hold the pattern of the
 * round `round` after an attempt, then write the next round's. */
static void survivors(unsigned long base, unsigned pages, unsigned round)
{
    unsigned i;

    for (i = 0; i < pages; i++) {
        if (!check_page((const unsigned *)(base + i * PAGE), i + round * 0x1000u)) {
            fail("a surviving page changed under a failed attempt");
        }
        write_page((unsigned *)(base + i * PAGE), i + (round + 1) * 0x1000u);
    }
}

/* The mounts `mounts_refused` stacks: a page of the heap holds three of their
 * records at most, so that many of them take a new one. */
#define MOUNTS 96

/** Stack MOUNTS mounts of mqueue on /proc, each with the first frame it asks
 * for refused, and take them off again. Every one is to be made. */
static void mounts_refused(void)
{
    int i, rc = 0;

    for (i = 0; rc == 0 && i < MOUNTS; i++) {
        arm(1);
        rc = (int)syscall5(SYS_MOUNT, (long)"none", (long)"/proc", (long)"mqueue", 0, 0);
        arm(0);
    }
    i -= rc != 0;
    while (i-- > 0) {
        if (syscall3(SYS_UMOUNT2, (long)"/proc", 0, 0) != 0) {
            fail("a mount made with a frame refused did not come off");
        }
    }
    if (rc != 0) {
        fail("a mount that a frame was refused was not made");
    }
}

/** `memprobe fail`, the rows of the opening comment; exits with MEMPROBE OK,
 * or fails the probe. */
static void run_fail(void)
{
    unsigned pages = 256;
    unsigned long base = mmap_anon(pages * PAGE);
    unsigned long baseline;
    unsigned n, i, round = 0;

    if (sys_failed((long)base)) {
        fail("the mapping");
    }
    for (i = 0; i < pages; i++) {
        write_page((unsigned *)(base + i * PAGE), i);
    }
    framefail = syscall3(SYS_OPEN, (long)"/dev/framefail", O_WRONLY, 0);
    if (framefail < 0) {
        fail("/dev/framefail did not open");
    }
    baseline = mem_available_kib();
    for (n = 1; n <= 32; n++) {
        int pid, status;
        unsigned long avail;

        arm(n);
        pid = syscall1(SYS_FORK, 0);
        if (pid == 0) {
            sys_exit(0);
        }
        arm(0);
        if (pid < 0 && pid != -ENOMEM) {
            fail("a fork that met the failure did not answer ENOMEM");
        }
        if (pid > 0 && wait_status(pid) != 0) {
            fail("a child that was forked did not run");
        }
        survivors(base, pages, round++);
        avail = mem_available_kib();
        if (avail + 64 < baseline || avail > baseline + 64) {
            fail("memory leaked or was freed twice around a fork");
        }
        pid = syscall1(SYS_FORK, 0);
        if (pid == 0) {
            char *args[3];

            /* Armed by the child, so the parent's calls cannot spend it. */
            arm(n);
            args[0] = (char *)"memprobe";
            args[1] = (char *)"fresh";
            args[2] = 0;
            status = syscall3(SYS_EXECVE, (long)probe_self("/memprobe"), (long)args, 0);
            sys_exit(status == -ENOMEM ? 7 : 5);
        }
        if (pid < 0) {
            fail("the fork before an exec failed");
        }
        if (pid > 0) {
            status = wait_status(pid);
            /* A count the exec did not spend is still armed. */
            arm(0);
            /* Ran, ENOMEM (7), or ended past the old image by a signal. */
            if (status != 0 && status != (7 << 8) && (status & 0x7f) == 0) {
                fail("an exec that met the failure neither ran nor answered ENOMEM nor ended");
            }
        }
        survivors(base, pages, round++);
        avail = mem_available_kib();
        if (avail + 64 < baseline || avail > baseline + 64) {
            print("MEMPROBE count ");
            print_num(n);
            print(" available ");
            print_num(avail);
            print(" baseline ");
            print_num(baseline);
            print(" status ");
            print_num((unsigned)status);
            print("\n");
            fail("memory leaked or was freed twice around an exec");
        }
    }
    mounts_refused();
    puts("MEMPROBE OK");
    sys_exit(0);
}

/* The text `read_text` read last, of a file of a few bytes. */
static char text[64];

/** Read the file `path` into `text`, as much as fits, ended by a NUL: its
 * length, or -1 when it cannot be opened. */
static int read_text(const char *path)
{
    int fd = syscall3(SYS_OPEN, (long)path, O_RDONLY, 0);
    int n = 0, got;

    if (fd < 0) {
        return -1;
    }
    while (n < (int)sizeof(text) - 1 &&
           (got = syscall3(SYS_READ, fd, (long)(text + n), (int)sizeof(text) - 1 - n)) > 0) {
        n += got;
    }
    syscall1(SYS_CLOSE, fd);
    text[n] = 0;
    return n;
}

/** Fail with `why` unless the free memory has grown since `before` KiB by
 * the `mib` MiB a zap let go, less 256 KiB: the zap gave back the frame of
 * every page of its range. The range's page tables and the kernel's blocks
 * of reverse-map records stay, so the memory free before the range was
 * written is no measure. */
static void check_zap_freed(unsigned long before, unsigned mib, const char *why)
{
    unsigned long after = mem_free_kib();

    if (after + 256 < before + ((unsigned long)mib << 10)) {
        print("MEMPROBE MemFree ");
        print_num(before);
        print(" kB before the zap, ");
        print_num(after);
        print(" kB after\n");
        fail(why);
    }
}

/** `memprobe zap MIB`, the rows of the opening comment. */
static void run_zap(unsigned mib)
{
    unsigned long len = (unsigned long)mib << 20, pages = len / PAGE, base, before, i;

    if (mib == 0) {
        fail("a size in MiB");
    }
    base = mmap_anon(len);
    if (sys_failed((long)base)) {
        fail("the mapping");
    }
    for (i = 0; i < pages; i++) {
        write_page((unsigned *)(base + i * PAGE), (unsigned)i);
    }
    before = mem_free_kib();
    if (syscall3(SYS_MADVISE, (long)base, (long)len, MADV_DONTNEED) != 0) {
        fail("madvise(MADV_DONTNEED)");
    }
    check_zap_freed(before, mib, "madvise did not give back the frames of its range");
    for (i = 0; i < pages; i += 64) {
        const unsigned *p = (const unsigned *)(base + i * PAGE);

        if (p[0] != 0 || p[PAGE / 4 - 1] != 0) {
            fail("a page read what was written before MADV_DONTNEED");
        }
    }
    for (i = 0; i < pages; i++) {
        write_page((unsigned *)(base + i * PAGE), (unsigned)i);
    }
    before = mem_free_kib();
    if (syscall2(SYS_MUNMAP, (long)base, (long)len) != 0) {
        fail("munmap");
    }
    check_zap_freed(before, mib, "munmap did not give back the frames of its range");
    puts("MEMPROBE OK");
    sys_exit(0);
}

#define SIGHUP 1

/** `memprobe hog`, the rows of the opening comment; does not return. */
static void run_hog(void)
{
    struct {
        unsigned long handler, flags, restorer;
        unsigned long long mask;
    } act;
    unsigned long base;
    unsigned taken = 0;
    int pid;

    if (read_text("/proc/sys/vm/overcommit_memory") < 1 || text[0] != '2') {
        fail("vm.overcommit_memory is not 2");
    }
    act.handler = 1; /* SIG_IGN */
    act.flags = 0;
    act.restorer = 0;
    act.mask = 0;
    if (syscall4(SYS_RT_SIGACTION, SIGHUP, (long)&act, 0, 8) != 0) {
        fail("ignoring SIGHUP");
    }
    while (!sys_failed((long)(base = mmap_anon(1u << 20)))) {
        unsigned off;

        for (off = 0; off < (1u << 20); off += PAGE) {
            *(volatile unsigned char *)(base + off) = 1;
        }
        taken++;
    }
    if ((long)base != -ENOMEM) {
        fail("an mmap past the commit limit was not refused with ENOMEM");
    }
    if (taken == 0) {
        fail("the commit limit refused the first megabyte");
    }
    pid = syscall1(SYS_FORK, 0);
    if (pid == 0) {
        sys_exit(0);
    }
    if (pid != -ENOMEM) {
        if (pid > 0) {
            wait_status(pid);
        }
        fail("the fork at the commit limit was not refused with ENOMEM");
    }
    print("MEMPROBE HOG: ");
    print_num(taken);
    puts(" MiB committed");
    puts("MEMPROBE HOG: fork refused with ENOMEM");
    for (;;) {
        syscall0(SYS_PAUSE);
    }
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** Run the mode `mode` names by its first letters, `fresh`, `hog`, `total`,
 * `zap` or `fail`, none of which returns; return for any other word. */
static void run_named(const char *mode)
{
    if (mode[0] == 'f' && mode[1] == 'r') {
        run_fresh();
    }
    if (mode[0] == 'h') {
        run_hog();
    }
    if (mode[0] == 't') {
        run_total();
    }
    if (mode[0] == 'z') {
        run_zap(probe_word(2) != 0 ? parse_mib(probe_word(2)) : 0);
    }
    if (mode[0] == 'f') {
        run_fail();
    }
}

/** The probe's entry, given the initial stack `sp`: a mode by the first
 * positional argument (`run_named`), and otherwise `memprobe MIB`, 64 MiB
 * by default. */
void probe_main(unsigned long *sp)
{
    const char *mode;
    unsigned mib;
    unsigned long len, base, pages, i, before;
    int pid, status;

    probe_args((int)sp[0], (char **)(sp + 1));
    mode = probe_word(1);
    mib = mode != 0 ? parse_mib(mode) : 64;
    if (mode != 0) {
        run_named(mode);
    }
    if (mib == 0) {
        fail("a size in MiB");
    }
    len = (unsigned long)mib << 20;
    pages = len / PAGE;
    before = mem_available_kib();
    if (before == 0) {
        fail("MemAvailable");
    }
    free_before = mem_free_kib();
    available_before = before;
    heap_before = meminfo_kib("HeapPages:");
    base = mmap_anon(len);
    if (sys_failed((long)base)) {
        fail("the mapping");
    }
    for (i = 0; i < pages; i++) {
        write_page((unsigned *)(base + i * PAGE), (unsigned)i);
    }
    for (i = 0; i < pages; i++) {
        if (!check_page((const unsigned *)(base + i * PAGE), (unsigned)i)) {
            fail("a page did not read back what was written");
        }
    }

    pid = syscall1(SYS_FORK, 0);
    if (pid < 0) {
        fail("fork with the frames below the window in use");
    }
    if (pid == 0) {
        for (i = 0; i < pages; i += 4) {
            write_page((unsigned *)(base + i * PAGE), (unsigned)i + 0x100000u);
        }
        for (i = 0; i < pages; i++) {
            unsigned want = (i % 4 == 0) ? (unsigned)i + 0x100000u : (unsigned)i;

            if (!check_page((const unsigned *)(base + i * PAGE), want)) {
                sys_exit(4);
            }
        }
        sys_exit(0);
    }
    status = wait_status(pid);
    if (status != 0) {
        fail("the child's copies");
    }
    for (i = 0; i < pages; i++) {
        if (!check_page((const unsigned *)(base + i * PAGE), (unsigned)i)) {
            fail("a page changed under the parent when the child wrote its copy");
        }
    }

    pid = syscall1(SYS_FORK, 0);
    if (pid < 0) {
        fail("fork for exec");
    }
    if (pid == 0) {
        char *args[3];

        args[0] = (char *)"memprobe";
        args[1] = (char *)"fresh";
        args[2] = 0;
        syscall3(SYS_EXECVE, (long)probe_self("/memprobe"), (long)args, 0);
        sys_exit(5);
    }
    status = wait_status(pid);
    if (status != 0) {
        fail("a fresh image did not see zeroed pages");
    }

    if (syscall2(SYS_MUNMAP, (long)base, (long)len) != 0) {
        fail("munmap");
    }
    check_frames_back(before, pages);
    puts("MEMPROBE OK");
    sys_exit(0);
}

/**
 * coremusl: check core files, made in /dev/shm, a tmpfs that keeps the holes
 * of a file.
 *
 * The files are made in /dev/shm/coremusl.d, or in the directory the argument
 * `dir=PATH` names, which must be on a tmpfs, as a native run gives it under
 * the case's own (tests/native/Readme.md); a relative PATH is taken from the
 * working directory.
 *
 * A child that raises its soft RLIMIT_CORE and aborts leaves "core" in its
 * working directory, where a symbolic link had the name: the parent's wait
 * reports SIGABRT with WCOREDUMP, the link's target is never created, and the
 * file is an ELF core of the architecture, i386 or x86-64, whose NT_PRSTATUS
 * has the child's pid and SIGABRT, whose NT_PRPSINFO has the program's name,
 * whose NT_AUXV has the page size, and whose PT_LOAD for the child's data has
 * the word the child stored there. A child whose soft limit is two pages leaves
 * no WCOREDUMP and a file of its own, with the child's notes, that stops before
 * its last segment ends and has no more than two pages of bytes that are not
 * zero, since only a hole reads as zeros without being written. A child of two
 * threads whose main thread aborts while the other spins in user mode leaves
 * WCOREDUMP and a core with a status for each thread, the aborting one's first.
 * A child that makes a system call and then writes to address 0 leaves a core
 * whose NT_PRSTATUS has SIGSEGV and -1 in orig_eax or orig_rax, which Linux
 * writes on every entry to the kernel that is not a system call, and not the
 * number of the call before the fault.
 * One whose limit is 0, and one that is not dumpable, leave no file and no
 * WCOREDUMP.
 *
 * Of seven written pages that a child has from its parent, the parent marked
 * four with MADV_DONTDUMP, cleared one of the four again with MADV_DODUMP, made
 * one read-only and moved one with mremap. The child's core has the bytes of
 * the four without the mark and none of the other three, whose segments still
 * tell their size.
 *
 * A dump whose last readable region ends in a page never touched is given
 * a zero at its last byte, so the file has its whole length, and that zero
 * counts toward the limit. Two children show it. Each maps two pages over
 * the top of its stack, marks the first and leaves the second untouched,
 * and maps the stack's top page, where its arguments are, with no access,
 * all from a handler on an alternate stack; it then counts the bytes its
 * dump writes before that zero, from /proc/self/maps and mincore, and sets
 * its soft limit to one byte less than the count, or to the count, each in
 * a directory of its own. Both run before either file is read, so that the
 * parent forks them from one state and their counts agree. The first file
 * ends before the marked page, which shows the count is not more than the
 * dump writes; the second has the marked page and ends with it, and its wait
 * status has no WCOREDUMP, since the zero no longer fits.
 *
 * It prints "COREMUSL OK" and exits 0 on success, or prints "COREMUSL FAIL
 * (detail: errno N)" and exits 1 at the first failure. It writes etude's
 * report records (../probe_report.h) for the case ETUDE_CASE names, an
 * assertion for each check `checks` lists; a failure leaves the checks after
 * it not run.
 */

#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../probe_args.h"
#include "../probe_report.h"

/* The directory the cores are made in, absolute, and its two files: the
 * core and the target of the link that has its name at first. */
static char dir_path[256], core_path[272], target_path[272];
#define DIR_PATH    dir_path
#define CORE_PATH   core_path
#define TARGET_PATH target_path
#define MARK        0x5ca1ab1eu

/*
 * A core file's layout on each architecture: its ELF class and machine, and
 * the offsets of what the rows read in the notes, NT_PRSTATUS's signal and
 * pid and NT_PRPSINFO's program name, whose structs Linux lays out with
 * longs; NT_AUXV is pairs of longs.
 */
#if defined __x86_64__
typedef Elf64_Ehdr Ehdr;
typedef Elf64_Phdr Phdr;
typedef Elf64_Nhdr Nhdr;
#define ELF_CLASS     ELFCLASS64
#define ELF_MACHINE   EM_X86_64
#define PRSTATUS_SIZE 336
#define PR_PID        32
#define PRPSINFO_SIZE 136
#define PR_FNAME      40
/* r12, the fourth register of pr_reg, which starts at 112. */
#define PR_SPIN_REG   136
#define SPIN_LOOP     "xorl %%r12d, %%r12d\n1:\tincq %%r12\n\tmovq %%r12, %0\n\tjmp 1b"
#define SPIN_REG_NAME "r12"
/* orig_rax, the sixteenth register of pr_reg. */
#define PR_ORIG       232
#else
typedef Elf32_Ehdr Ehdr;
typedef Elf32_Phdr Phdr;
typedef Elf32_Nhdr Nhdr;
#define ELF_CLASS     ELFCLASS32
#define ELF_MACHINE   EM_386
#define PRSTATUS_SIZE 144
#define PR_PID        24
#define PRPSINFO_SIZE 124
#define PR_FNAME      28
/* esi, the fourth register of pr_reg, which starts at 72. */
#define PR_SPIN_REG   84
#define SPIN_LOOP     "xorl %%esi, %%esi\n1:\tincl %%esi\n\tmovl %%esi, %0\n\tjmp 1b"
#define SPIN_REG_NAME "esi"
/* orig_eax, the twelfth register of pr_reg. */
#define PR_ORIG       116
#endif
#define PR_CURSIG 12

/* The pages `hole_dump` maps over the top of the stack: two readable ones,
 * the first marked and the second never touched, and the top page, where
 * the arguments are, with no access, so that the dump reads nothing there.
 * `stack_top` is the end of the stack, which a kernel that randomizes the
 * layout moves at each exec: the end of the page AT_EXECFN's string, the
 * highest, ends in. */
static uintptr_t stack_top;
#define HOLE_BASE  (stack_top - 3u * 4096u)
#define HOLE_FILL  0xA5
#define ARGS_FLOOR (stack_top - 4096u)

/* The word an aborting child stores MARK in, for its core to have. */
static volatile uint32_t marker;

/* The bytes of the note segment of a process of one thread, which the first
 * core file has; the address of the first argument; the pipe a counting
 * child sends its count through, and what it takes off the count for its
 * limit; and what its count is read into, touched before it counts. */
static uint32_t note_bytes;
static uintptr_t first_arg;
static int count_pipe[2];
static rlim_t count_less;
static char alt_stack[65536];
static char maps_text[16384];
static unsigned char in_core[1024];

/* The checks, one assertion each, in the order the program makes them, and
 * the text it prints for each that fails. */
enum {
    DIR_PATH_OK,
    DIR_AND_LINK,
    ABORT_CORE,
    FILE_WHERE_LINK,
    READ_CORE,
    ELF_HEADER,
    ONE_NOTE,
    PRSTATUS,
    PRPSINFO,
    AUXV,
    SEGMENTS_INSIDE,
    MARK_WORD,
    TWO_PAGE,
    READ_SHORT,
    SHORT_HEADER,
    SHORT_NOTES_WHOLE,
    SHORT_NOTES,
    SHORT_CUT,
    SHORT_LIMIT,
    THREADS_CORE,
    THREADS_STATUS,
    THREADS_REGS,
    SEGV_CORE,
    SEGV_ORIG,
    DUMP_MARKS,
    DUMP_LEFT_OUT,
    LIMIT_ZERO,
    NOT_DUMPABLE,
    HOLE_DIRS,
    HOLE_CHILDREN,
    HOLE_COUNT,
    HOLE_ZERO,
    CHECKS
};

static const char *const check_ids[CHECKS] = {
    "dir-path",          "dir-and-link", "abort-core",   "file-where-link", "read-core",
    "elf-header",        "one-note",     "prstatus",     "prpsinfo",        "auxv",
    "segments-inside",   "mark",         "two-page",     "read-short",      "short-header",
    "short-notes-whole", "short-notes",  "short-cut",    "short-limit",     "threads-core",
    "threads-status",    "threads-regs", "segv-core",    "segv-orig",       "dump-marks",
    "dump-left-out",     "limit-zero",   "not-dumpable", "hole-dirs",       "hole-children",
    "hole-count",        "hole-zero",
};

/** In the process that began the report, report every check before `check`
 * as held, `check` as failed with `why`, those after it as not run, and the
 * report's end; with `check` CHECKS, every check held. */
static void report_at(int check, const char *why)
{
    int i;

    if (report_ended || report_getpid() != report_owner) {
        return;
    }
    for (i = 0; i < CHECKS; i++) {
        if (i < check) {
            report_pass(check_ids[i]);
        } else if (i == check) {
            report_fail(check_ids[i], why);
        } else {
            report_notrun(check_ids[i], "an earlier check failed");
        }
    }
    report_end();
}

/** Report that the check `check` failed as `what`, with errno, and return 1,
 * the failure status. */
static int fail(int check, const char *what)
{
    printf("COREMUSL FAIL (%s: errno %d)\n", what, errno);
    report_at(check, what);
    return 1;
}

/**
 * Set `DIR_PATH` from the argument `dir`, made absolute from the working
 * directory, or to /dev/shm/coremusl.d without it, and the paths of its two
 * files. Returns 1, or 0 when a path does not fit.
 */
static int set_paths(void)
{
    const char *dir = probe_arg("dir", "/dev/shm/coremusl.d");
    char cwd[200];
    int n;

    if (dir[0] == '/') {
        n = snprintf(dir_path, sizeof(dir_path), "%s", dir);
    } else if (getcwd(cwd, sizeof(cwd)) != NULL) {
        n = snprintf(dir_path, sizeof(dir_path), "%s/%s", cwd, dir);
    } else {
        return 0;
    }
    if (n < 0 || (size_t)n >= sizeof(dir_path)) {
        return 0;
    }
    snprintf(core_path, sizeof(core_path), "%s/core", dir_path);
    snprintf(target_path, sizeof(target_path), "%s/target", dir_path);
    return 1;
}

/**
 * Fork a child that sets its soft core limit to `limit`, and with `dumpable`
 * 0 clears its dumpable flag, stores the mark and aborts in `DIR_PATH`.
 * Returns the child's pid, with its wait status in `*status`, or -1.
 */
static pid_t abort_child(rlim_t limit, int dumpable, int *status)
{
    pid_t pid = fork();

    if (pid == 0) {
        struct rlimit rl;

        if (chdir(DIR_PATH) != 0 || getrlimit(RLIMIT_CORE, &rl) != 0) {
            _exit(2);
        }
        rl.rlim_cur = limit;
        if (setrlimit(RLIMIT_CORE, &rl) != 0 ||
            (!dumpable && prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0)) {
            _exit(3);
        }
        marker = MARK;
        abort();
    }
    if (pid < 0 || waitpid(pid, status, 0) != pid) {
        return -1;
    }
    return pid;
}

/**
 * Read the whole file at `path` into a buffer from the heap, which the caller
 * frees; its size goes to `*size`. Returns NULL when it cannot be read.
 */
static unsigned char *slurp(const char *path, size_t *size)
{
    struct stat st;
    unsigned char *buf;
    size_t done = 0;
    int fd = open(path, O_RDONLY);

    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        !(buf = malloc(st.st_size ? st.st_size : 1))) {
        return NULL;
    }
    while (done < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + done, st.st_size - done);

        if (n <= 0) {
            free(buf);
            close(fd);
            return NULL;
        }
        done += n;
    }
    close(fd);
    *size = done;
    return buf;
}

/**
 * Check the notes of the segment `seg` of `core`: the status and signal of
 * `child`, its name and its page size, as the checks `check`, `check + step`
 * and `check + 2 * step`. Returns 0, or 1 after the failure is printed.
 */
static int notes_check(const unsigned char *core, const Phdr *seg, pid_t child, int check, int step)
{
    const unsigned char *p = core + seg->p_offset;
    const unsigned char *end = p + seg->p_filesz;
    int status = 0, info = 0, auxv = 0;

    while (p + 12 <= end) {
        const Nhdr *n = (const Nhdr *)p;
        const unsigned char *desc = p + 12 + ((n->n_namesz + 3) & ~3u);

        if (n->n_type == NT_PRSTATUS && n->n_descsz == PRSTATUS_SIZE && !status) {
            int16_t cursig;
            int32_t pid;

            memcpy(&cursig, desc + PR_CURSIG, sizeof(cursig));
            memcpy(&pid, desc + PR_PID, sizeof(pid));
            status = cursig == SIGABRT && pid == child;
        } else if (n->n_type == NT_PRPSINFO && n->n_descsz == PRPSINFO_SIZE) {
            info = strncmp((const char *)desc + PR_FNAME, "coremusl", 16) == 0;
        } else if (n->n_type == NT_AUXV) {
            const unsigned long *a = (const unsigned long *)desc;
            uint32_t i;

            for (i = 0; i + 1 < n->n_descsz / sizeof(*a) && a[i] != AT_NULL; i += 2) {
                if (a[i] == AT_PAGESZ) {
                    auxv = a[i + 1] == 4096;
                }
            }
        }
        p = desc + ((n->n_descsz + 3) & ~3u);
    }
    if (!status || !info || !auxv) {
        errno = 0;
        return fail(!status ? check
                    : !info ? check + step
                            : check + 2 * step,
                    !status ? "NT_PRSTATUS"
                    : !info ? "NT_PRPSINFO"
                            : "NT_AUXV");
    }
    return 0;
}

/**
 * Check the core file of `child`: an ELF core of the architecture whose notes
 * are right and whose memory has the mark at the marker's address. Sets
 * `note_bytes`. Returns 0, or 1 after the failure is printed.
 */
static int core_check(pid_t child)
{
    size_t size;
    unsigned char *core = slurp(CORE_PATH, &size);
    const Ehdr *eh = (const Ehdr *)core;
    uintptr_t at = (uintptr_t)&marker;
    int notes = 0, found = 0;
    int i;

    if (!core || size < sizeof(*eh)) {
        return fail(READ_CORE, "reading the core file");
    }
    errno = 0;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELF_CLASS ||
        eh->e_type != ET_CORE || eh->e_machine != ELF_MACHINE || eh->e_phentsize != sizeof(Phdr) ||
        eh->e_phoff + (size_t)eh->e_phnum * sizeof(Phdr) > size) {
        return fail(ELF_HEADER, "the ELF header");
    }
    for (i = 0; i < eh->e_phnum; i++) {
        const Phdr *ph = (const Phdr *)(core + eh->e_phoff) + i;

        if ((size_t)ph->p_offset + ph->p_filesz > size) {
            return fail(SEGMENTS_INSIDE, "a segment past the end of the file");
        }
        if (ph->p_type == PT_NOTE) {
            if (notes++ != 0 || notes_check(core, ph, child, PRSTATUS, 1) != 0) {
                return notes > 1 ? fail(ONE_NOTE, "two note segments") : 1;
            }
            note_bytes = ph->p_filesz;
        } else if (ph->p_type == PT_LOAD && at >= ph->p_vaddr &&
                   at + 4 <= ph->p_vaddr + ph->p_filesz) {
            uint32_t word;

            memcpy(&word, core + ph->p_offset + (at - ph->p_vaddr), sizeof(word));
            found = word == MARK;
        }
    }
    free(core);
    if (!notes || !found) {
        return fail(!notes ? ONE_NOTE : MARK_WORD,
                    !notes ? "no note segment" : "the mark in the child's data");
    }
    return 0;
}

/**
 * Check the core file a child whose limit was `limit` bytes left: its notes are
 * the child's, it stops before its last segment ends, and no more than `limit`
 * of its bytes are not zero. Returns 0, or 1 after the failure is printed.
 */
static int short_check(pid_t child, size_t limit)
{
    size_t size, i, end = 0, written = 0;
    unsigned char *core = slurp(CORE_PATH, &size);
    const Ehdr *eh = (const Ehdr *)core;
    int notes = 0;
    int k;

    if (!core || size < sizeof(*eh)) {
        return fail(READ_SHORT, "reading the short core file");
    }
    errno = 0;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_type != ET_CORE ||
        eh->e_phoff + (size_t)eh->e_phnum * sizeof(Phdr) > size) {
        return fail(SHORT_HEADER, "the short core's ELF header");
    }
    for (k = 0; k < eh->e_phnum; k++) {
        const Phdr *ph = (const Phdr *)(core + eh->e_phoff) + k;

        if (ph->p_type == PT_NOTE) {
            if ((size_t)ph->p_offset + ph->p_filesz > size) {
                return fail(SHORT_NOTES_WHOLE, "the short core's notes cut short");
            }
            if (notes_check(core, ph, child, SHORT_NOTES, 0) != 0) {
                return 1;
            }
            notes = 1;
        } else if (ph->p_type == PT_LOAD && (size_t)ph->p_offset + ph->p_filesz > end) {
            end = (size_t)ph->p_offset + ph->p_filesz;
        }
    }
    for (i = 0; i < size; i++) {
        written += core[i] != 0;
    }
    free(core);
    if (!notes || size >= end || written > limit) {
        return fail(!notes        ? SHORT_NOTES
                    : size >= end ? SHORT_CUT
                                  : SHORT_LIMIT,
                    !notes        ? "no note segment in the short core"
                    : size >= end ? "a short core with every segment whole"
                                  : "a short core with more bytes than its limit");
    }
    return 0;
}

/**
 * The bytes the dump of this process writes before the zero at the file's
 * end, holes excepted: the ELF header, a program header for the notes and
 * one for each region, the notes, and each page of a readable region that
 * is in memory, the pages `core_write` does not leave as holes. The regions
 * come from /proc/self/maps and the pages from mincore. Each page of code is
 * read first, so that the calls made after the count bring in no page the
 * count left out. Returns 0 when either cannot be read.
 */
static uint32_t dump_bytes(void)
{
    uint32_t regions = 0, pages = 0;
    char *line = maps_text;
    ssize_t len;
    int fd = open("/proc/self/maps", O_RDONLY);

    if (fd < 0) {
        return 0;
    }
    len = read(fd, maps_text, sizeof(maps_text) - 1);
    close(fd);
    if (len <= 0) {
        return 0;
    }
    maps_text[len] = '\0';
    while (line && *line) {
        unsigned long start = strtoul(line, &line, 16);
        unsigned long end = strtoul(line + 1, &line, 16);
        unsigned long at, n = 0;

        regions++;
        for (at = start; line[1] == 'r' && line[3] == 'x' && at < end; at += 4096ul) {
            (void)*(volatile const char *)at;
        }
        /* Step by the pages asked, not the vector's size: a step past `end`
         * wraps for an i386 stack within 4 MiB of the top of 4 GiB. */
        for (at = start; line[1] == 'r' && at < end; at += n * 4096ul) {
            unsigned long i;

            n = (end - at) / 4096ul;
            if (n > sizeof(in_core)) {
                n = sizeof(in_core);
            }
            if (mincore((void *)at, n * 4096ul, in_core) != 0) {
                return 0;
            }
            for (i = 0; i < n; i++) {
                pages += in_core[i] & 1u;
            }
        }
        line = strchr(line, '\n');
        line = line ? line + 1 : NULL;
    }
    return sizeof(Ehdr) + sizeof(Phdr) * (regions + 1u) + note_bytes + 4096u * pages;
}

/**
 * The handler of the counting child's SIGUSR1, on the alternate stack:
 * rebuild the top of the stack, which nothing runs on now, count the bytes
 * the dump will write before its zero, send the count to the parent, set the
 * soft RLIMIT_CORE to it less `count_less`, and abort.
 */
static void hole_dump(int sig)
{
    struct rlimit rl;
    uint32_t n;

    (void)sig;
    if (mmap((void *)HOLE_BASE, 2u * 4096u, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED ||
        mmap((void *)ARGS_FLOOR, 4096u, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1,
             0) == MAP_FAILED) {
        _exit(4);
    }
    memset((void *)HOLE_BASE, HOLE_FILL, 4096);
    n = dump_bytes();
    if (n == 0 || write(count_pipe[1], &n, sizeof(n)) != (ssize_t)sizeof(n) ||
        getrlimit(RLIMIT_CORE, &rl) != 0) {
        _exit(5);
    }
    rl.rlim_cur = n - count_less;
    if (setrlimit(RLIMIT_CORE, &rl) != 0) {
        _exit(6);
    }
    abort();
}

/**
 * Fork a child that counts the bytes its dump writes before the zero at its
 * end and aborts in the directory `dir` with a limit of the count less
 * `less`, as `hole_dump` does, its arguments being in the stack's top page.
 * Returns the child's pid, or -1, with its wait status in `*status` and its
 * count in `*counted`, 0 when it sent none.
 */
static pid_t hole_child(const char *dir, rlim_t less, int *status, uint32_t *counted)
{
    pid_t pid;

    *counted = 0;
    if (pipe(count_pipe) != 0) {
        return -1;
    }
    count_less = less;
    pid = fork();
    if (pid == 0) {
        struct sigaction sa;
        stack_t ss;

        memset(alt_stack, 0, sizeof(alt_stack));
        memset(maps_text, 0, sizeof(maps_text));
        memset(in_core, 0, sizeof(in_core));
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = hole_dump;
        sa.sa_flags = SA_ONSTACK;
        ss.ss_sp = alt_stack;
        ss.ss_size = sizeof(alt_stack);
        ss.ss_flags = 0;
        close(count_pipe[0]);
        if (first_arg < ARGS_FLOOR || chdir(dir) != 0 || sigaltstack(&ss, NULL) != 0 ||
            sigaction(SIGUSR1, &sa, NULL) != 0) {
            _exit(2);
        }
        kill(getpid(), SIGUSR1);
        _exit(3);
    }
    close(count_pipe[1]);
    if (pid > 0 && read(count_pipe[0], counted, sizeof(*counted)) != (ssize_t)sizeof(*counted)) {
        *counted = 0;
    }
    close(count_pipe[0]);
    if (pid < 0 || waitpid(pid, status, 0) != pid) {
        return -1;
    }
    return pid;
}

/**
 * Check whether the core file at `path` ends with the marked page after the
 * pages before it. Returns 1 when its size is at least the marked page's end
 * and that page is all the mark, 0 when it is not, and -1 when the file is no
 * ELF core. The file's size goes to `*size` and the length its program
 * headers give it to `*whole`.
 */
static int marked_page(const char *path, size_t *size, size_t *whole)
{
    unsigned char *core = slurp(path, size);
    const Ehdr *eh = (const Ehdr *)core;
    size_t end = 0, i;
    int k, marked = 0;

    if (!core || *size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
        eh->e_phoff + (size_t)eh->e_phnum * sizeof(Phdr) > *size) {
        free(core);
        return -1;
    }
    for (k = 0; k < eh->e_phnum; k++) {
        const Phdr *ph = (const Phdr *)(core + eh->e_phoff) + k;

        if (ph->p_type == PT_LOAD && (size_t)ph->p_offset + ph->p_filesz > end) {
            end = (size_t)ph->p_offset + ph->p_filesz;
        }
    }
    *whole = end;
    if (end >= 2u * 4096u && *size >= end - 4096u) {
        marked = 1;
        for (i = end - 2u * 4096u; i < end - 4096u; i++) {
            marked &= core[i] == HOLE_FILL;
        }
    }
    free(core);
    return marked;
}

/**
 * Check that the limit counts the zero a dump that ends in a hole writes at
 * its last byte: the child whose limit is one byte less than its count
 * leaves a file that ends before its marked page, and the child whose limit
 * is its count leaves one that ends with that page, with no WCOREDUMP.
 * Returns 0, or 1 after the failure is printed.
 */
static int hole_row(void)
{
    char dirs[2][sizeof(dir_path) + 8];
    char cores[2][sizeof(dir_path) + 16];
    uint32_t counted[2];
    size_t size[2], whole[2];
    int status[2], marked[2];
    int i, ran = 1;

    snprintf(dirs[0], sizeof(dirs[0]), "%s/short", DIR_PATH);
    snprintf(dirs[1], sizeof(dirs[1]), "%s/exact", DIR_PATH);
    snprintf(cores[0], sizeof(cores[0]), "%s/core", dirs[0]);
    snprintf(cores[1], sizeof(cores[1]), "%s/core", dirs[1]);
    for (i = 0; i < 2; i++) {
        unlink(cores[i]);
        if (mkdir(dirs[i], 0700) != 0 && errno != EEXIST) {
            return fail(HOLE_DIRS, "the directories of the counting children");
        }
    }
    for (i = 0; i < 2; i++) {
        ran &= hole_child(dirs[i], i == 0 ? 1 : 0, &status[i], &counted[i]) > 0 &&
               counted[i] != 0 && WIFSIGNALED(status[i]) && WTERMSIG(status[i]) == SIGABRT;
    }
    for (i = 0; i < 2; i++) {
        marked[i] = ran ? marked_page(cores[i], &size[i], &whole[i]) : -1;
        unlink(cores[i]);
        rmdir(dirs[i]);
    }
    if (!ran) {
        return fail(HOLE_CHILDREN, "a child that rebuilt its stack's top and aborted");
    }
    errno = 0;
    if (counted[0] != counted[1] || WCOREDUMP(status[0]) || marked[0] != 0 || marked[1] != 1) {
        return fail(HOLE_COUNT, "the limit a child counted from its regions");
    }
    if (WCOREDUMP(status[1]) || size[1] != whole[1] - 4096u) {
        return fail(HOLE_ZERO, "a limit of the bytes before the zero at the end took the zero");
    }
    return 0;
}

/* The thread id of the thread `spin_thread` runs, which it stores before it
 * spins, and the count it keeps in memory. */
static volatile pid_t spinner;
static volatile unsigned long spin_count;

/**
 * Store the thread's id in `spinner` and spin in user mode for ever, counting
 * in a register and storing each count in `spin_count`.
 */
static void *spin_thread(void *arg)
{
    (void)arg;
    spinner = (pid_t)syscall(SYS_gettid);
    __asm__ __volatile__(SPIN_LOOP : "=m"(spin_count) : : SPIN_REG_NAME, "memory");
    return NULL;
}

/**
 * Read the pids of the NT_PRSTATUS notes of the core file at `CORE_PATH`, at
 * most `most` of them, into `pids`. Returns their count, or -1 when the file
 * cannot be read. The last note's counting register goes into `*reg` and the
 * word of the core's memory at the address of `spin_count` into `*mem`, each
 * 0 when not found.
 */
static int status_pids(pid_t *pids, int most, unsigned long *reg, unsigned long *mem)
{
    size_t size;
    unsigned char *core = slurp(CORE_PATH, &size);
    const Ehdr *eh = (const Ehdr *)core;
    int i, count = 0;

    uintptr_t at = (uintptr_t)&spin_count;

    *reg = *mem = 0;
    if (!core || size < sizeof(*eh) || eh->e_phoff + (size_t)eh->e_phnum * sizeof(Phdr) > size) {
        free(core);
        return -1;
    }
    for (i = 0; i < eh->e_phnum; i++) {
        const Phdr *ph = (const Phdr *)(core + eh->e_phoff) + i;
        const unsigned char *p = core + ph->p_offset;
        const unsigned char *end = p + ph->p_filesz;

        if ((size_t)ph->p_offset + ph->p_filesz > size) {
            continue;
        }
        if (ph->p_type == PT_LOAD && at >= ph->p_vaddr &&
            at - ph->p_vaddr + sizeof(*mem) <= ph->p_filesz) {
            memcpy(mem, p + (at - ph->p_vaddr), sizeof(*mem));
        }
        if (ph->p_type != PT_NOTE) {
            continue;
        }
        while (p + 12 <= end) {
            const Nhdr *n = (const Nhdr *)p;
            const unsigned char *desc = p + 12 + ((n->n_namesz + 3) & ~3u);

            if (n->n_type == NT_PRSTATUS && n->n_descsz == PRSTATUS_SIZE && count < most) {
                int32_t pid;

                memcpy(&pid, desc + PR_PID, sizeof(pid));
                memcpy(reg, desc + PR_SPIN_REG, sizeof(*reg));
                pids[count++] = pid;
            }
            p = desc + ((n->n_descsz + 3) & ~3u);
        }
    }
    free(core);
    return count;
}

/**
 * Check a child of two threads whose main thread aborts while the other spins
 * in user mode, on another processor where there is one: the wait reports
 * WCOREDUMP, and the core has a status for each thread, the aborting one's
 * first, so the spinning thread parked for the dump and ended after it. The
 * spinning thread's count in its register, in the core, is the count in memory
 * or one ahead of it: the thread stopped before its memory was copied. A frame
 * left from before, of a thread still running while its memory was copied, is
 * far behind the memory. Returns 0, or 1 after the failure is printed.
 */
static int threads_row(void)
{
    pid_t pids[4];
    unsigned long reg, mem;
    int status;
    pid_t child = fork();

    if (child == 0) {
        struct rlimit rl;
        pthread_t t;

        if (chdir(DIR_PATH) != 0 || getrlimit(RLIMIT_CORE, &rl) != 0) {
            _exit(2);
        }
        rl.rlim_cur = RLIM_INFINITY;
        if (setrlimit(RLIMIT_CORE, &rl) != 0 || pthread_create(&t, NULL, spin_thread, NULL) != 0) {
            _exit(3);
        }
        while (!spinner) {
            sched_yield();
        }
        abort();
    }
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGABRT || !WCOREDUMP(status)) {
        return fail(THREADS_CORE, "a process of two threads left no core");
    }
    errno = 0;
    if (status_pids(pids, 4, &reg, &mem) != 2 || pids[0] != child || pids[1] <= 0 ||
        pids[1] == child) {
        return fail(THREADS_STATUS, "the core of two threads has no status for each");
    }
    if (reg - mem > 1) {
        return fail(THREADS_REGS, "the spinning thread's registers in the core are not the ones it "
                                  "stopped with before its memory was copied");
    }
    return 0;
}

/**
 * Check the core of a child that faults after a system call: it ends by
 * SIGSEGV with WCOREDUMP, and its NT_PRSTATUS has SIGSEGV and an orig_eax or
 * orig_rax of -1. Returns 0, or 1 after the failure is printed.
 */
static int segv_row(void)
{
    int status, found = 0;
    size_t size;
    unsigned char *core;
    const Ehdr *eh;
    pid_t child = fork();
    int i;

    if (child == 0) {
        struct rlimit rl = {RLIM_INFINITY, RLIM_INFINITY};

        if (chdir(DIR_PATH) != 0 || setrlimit(RLIMIT_CORE, &rl) != 0) {
            _exit(2);
        }
        syscall(SYS_getpid);
        /* Fault at address 0 without undefined C pointer dereferencing. */
        __asm__ __volatile__("movl $1, (%0)" : : "r"(0UL) : "memory");
        _exit(3);
    }
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGSEGV || !WCOREDUMP(status) || !(core = slurp(CORE_PATH, &size)) ||
        size < sizeof(*eh)) {
        return fail(SEGV_CORE, "a fault's core");
    }
    eh = (const Ehdr *)core;
    for (i = 0; i < eh->e_phnum && eh->e_phoff + (size_t)(i + 1) * sizeof(Phdr) <= size; i++) {
        const Phdr *ph = (const Phdr *)(core + eh->e_phoff) + i;
        const unsigned char *p = core + ph->p_offset;

        const unsigned char *end = p + ph->p_filesz;

        while (ph->p_type == PT_NOTE && ph->p_offset + ph->p_filesz <= size && p + 12 <= end) {
            const Nhdr *n = (const Nhdr *)p;
            const unsigned char *desc = p + 12 + ((n->n_namesz + 3) & ~3u);
            long orig;
            int16_t cursig;

            if (n->n_type == NT_PRSTATUS && n->n_descsz == PRSTATUS_SIZE &&
                desc + PRSTATUS_SIZE <= end) {
                memcpy(&cursig, desc + PR_CURSIG, sizeof(cursig));
                memcpy(&orig, desc + PR_ORIG, sizeof(orig));
                found = cursig == SIGSEGV && orig == -1;
                break;
            }
            p = desc + ((n->n_descsz + 3) & ~3u);
        }
    }
    free(core);
    unlink(CORE_PATH);
    if (!found) {
        errno = 0;
        return fail(SEGV_ORIG, "orig_eax or orig_rax of a fault's core is not -1");
    }
    return 0;
}

/* The pages of `dump_row`, and those whose memory its core lacks. */
#define DUMP_PAGES  7
#define DUMP_OUT(i) ((i) == 1 || (i) == 3 || (i) == 5)

/**
 * How the core at `CORE_PATH` has the page at `at`: 1 with the word `word` at
 * its start, 0 with no byte of it in a segment that covers it, and -1
 * otherwise.
 */
static int page_in_core(const volatile void *at, uint32_t word)
{
    size_t size;
    unsigned char *core = slurp(CORE_PATH, &size);
    const Ehdr *eh = (const Ehdr *)core;
    uintptr_t addr = (uintptr_t)at;
    int i, has = -1;

    if (!core || size < sizeof(*eh) || eh->e_phoff + (size_t)eh->e_phnum * sizeof(Phdr) > size) {
        free(core);
        return -1;
    }
    for (i = 0; i < eh->e_phnum; i++) {
        const Phdr *ph = (const Phdr *)(core + eh->e_phoff) + i;
        uint32_t got;

        if (ph->p_type != PT_LOAD || addr < ph->p_vaddr || addr - ph->p_vaddr >= ph->p_memsz) {
            continue;
        }
        if (ph->p_filesz == 0) {
            has = 0;
        } else if (addr - ph->p_vaddr + 4096u <= ph->p_filesz &&
                   (size_t)ph->p_offset + ph->p_filesz <= size) {
            memcpy(&got, core + ph->p_offset + (addr - ph->p_vaddr), sizeof(got));
            has = got == word ? 1 : -1;
        }
    }
    free(core);
    return has;
}

/**
 * Check that a core leaves out the memory MADV_DONTDUMP marked: of seven
 * pages, with a word each, the pages 1 to 3 and 5 are marked, 2 is cleared
 * again by MADV_DODUMP, 3 made read-only and 5 moved by mremap, and a child of
 * fork, which has the marks too, aborts. Returns 0, or 1 after the failure is
 * printed.
 */
static int dump_row(void)
{
    volatile uint32_t *at[DUMP_PAGES];
    char *m =
        mmap(NULL, DUMP_PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *to = mmap(NULL, 3 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int i, status;
    pid_t child;

    if (m == MAP_FAILED || to == MAP_FAILED) {
        return fail(DUMP_MARKS, "the pages to mark");
    }
    for (i = 0; i < DUMP_PAGES; i++) {
        at[i] = (volatile uint32_t *)(void *)(m + i * 4096);
        *at[i] = MARK + (uint32_t)i;
    }
    if (madvise(m + 4096, 3 * 4096, MADV_DONTDUMP) != 0 ||
        madvise(m + 5 * 4096, 4096, MADV_DONTDUMP) != 0 ||
        madvise(m + 2 * 4096, 4096, MADV_DODUMP) != 0 ||
        mprotect(m + 3 * 4096, 4096, PROT_READ) != 0 ||
        mremap(m + 5 * 4096, 4096, 4096, MREMAP_MAYMOVE | MREMAP_FIXED, to + 4096) != to + 4096) {
        return fail(DUMP_MARKS, "a call that marks the pages");
    }
    at[5] = (volatile uint32_t *)(void *)(to + 4096);
    child = abort_child(RLIM_INFINITY, 1, &status);
    if (child < 0 || !WIFSIGNALED(status) || !WCOREDUMP(status)) {
        return fail(DUMP_LEFT_OUT, "a process with marked pages left no core");
    }
    errno = 0;
    for (i = 0; i < DUMP_PAGES; i++) {
        if (page_in_core(at[i], MARK + (uint32_t)i) != !DUMP_OUT(i)) {
            return fail(DUMP_LEFT_OUT, DUMP_OUT(i) ? "the core has a page of MADV_DONTDUMP"
                                                   : "the core lacks a page with no mark");
        }
    }
    munmap(m, DUMP_PAGES * 4096);
    munmap(to, 3 * 4096);
    unlink(CORE_PATH);
    return 0;
}

/**
 * Check the children that leave no core file: one whose limit is 0 and one
 * that is not dumpable. Returns 0, or 1 after the failure is printed.
 */
static int no_core_rows(void)
{
    int status;
    pid_t child = abort_child(0, 1, &status);

    if (child < 0 || !WIFSIGNALED(status) || WCOREDUMP(status) || access(CORE_PATH, F_OK) == 0) {
        return fail(LIMIT_ZERO, "a core with the limit 0");
    }
    child = abort_child(RLIM_INFINITY, 0, &status);
    if (child < 0 || !WIFSIGNALED(status) || WCOREDUMP(status) || access(CORE_PATH, F_OK) == 0) {
        return fail(NOT_DUMPABLE, "a core from a process that is not dumpable");
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct stat st;
    int status;
    pid_t child;

    first_arg = argc > 0 ? (uintptr_t)argv[0] : 0;
    stack_top = getauxval(AT_EXECFN);
    stack_top = (stack_top + strlen((const char *)stack_top) + 4096u) & ~(uintptr_t)4095u;
    probe_args(argc, argv);
    report_begin(report_case(environ, "guest.default.coremusl"));
    if (!set_paths()) {
        return fail(DIR_PATH_OK, "the directory's path");
    }

    unlink(CORE_PATH);
    unlink(TARGET_PATH);
    if ((mkdir(DIR_PATH, 0700) != 0 && errno != EEXIST) || symlink(TARGET_PATH, CORE_PATH) != 0) {
        return fail(DIR_AND_LINK, "making the directory and the link");
    }
    child = abort_child(RLIM_INFINITY, 1, &status);
    if (child < 0 || !WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT || !WCOREDUMP(status)) {
        return fail(ABORT_CORE, "an abort with no core flag");
    }
    if (lstat(CORE_PATH, &st) != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 07777) != 0600 ||
        access(TARGET_PATH, F_OK) == 0) {
        return fail(FILE_WHERE_LINK, "the file where the link was");
    }
    if (core_check(child) != 0) {
        return 1;
    }

    unlink(CORE_PATH);
    child = abort_child(8192, 1, &status);
    if (child < 0 || !WIFSIGNALED(status) || WCOREDUMP(status)) {
        return fail(TWO_PAGE, "a core past a two-page limit");
    }
    if (short_check(child, 8192) != 0) {
        return 1;
    }
    unlink(CORE_PATH);
    if (threads_row() != 0) {
        return 1;
    }
    unlink(CORE_PATH);
    if (segv_row() != 0 || dump_row() != 0 || no_core_rows() != 0 || hole_row() != 0) {
        return 1;
    }
    rmdir(DIR_PATH);
    report_at(CHECKS, NULL);
    printf("COREMUSL OK\n");
    return 0;
}

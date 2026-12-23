/*
 * kprof.c: sample where Linux's kernel spends its time, until stdin closes, in
 * the form of Rach2's bkl/profile.
 *
 * Usage: kprof [CYCLES]
 *
 * Each processor gives a sample for every 4 ms that it spends in the kernel
 * and not idle, or with CYCLES for every so many cycles of its kernel, by the
 * counter's own interrupt, which code with interrupts off does not hold back. Ten times a second the program prints `at SECONDS LOST`, the
 * monotonic clock and the samples the kernel has dropped so far, and then a
 * line `KIND NUMBER PC PC PC PC COUNT` for each kind it saw since the last:
 * how the kernel was entered, `syscall` and the call's number, or 999 when the
 * chain does not show it, `vector 14` for a page fault, `vector 0` for an
 * interrupt and `thread 0` for a thread of the kernel, and the four innermost
 * addresses. calls.h, which run.sh makes of
 * <sys/syscall.h>, has the calls' names in the order of their numbers.
 */
#include <errno.h>
#include <linux/perf_event.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PERIOD 4000000 /* nanoseconds of a processor's kernel time */
#define PAGES  64      /* of each processor's ring, a power of two */
#define CPUS   256
#define ROWS   8192
#define DEPTH  4

static const char *const calls[] = {
#include "calls.h"
};

/* The kernel's functions by address, and what an entry through each is: a
 * call's number, or one of the kinds below. */
enum { NONE = -1, FAULT = -2, INTERRUPT = -3, SOME_CALL = 999 };
static struct symbol {
    unsigned long at;
    int entry;
} *symbols;
static size_t nsymbols;

static struct row {
    int entry;
    unsigned long pc[DEPTH];
    long n;
} rows[ROWS];
static int nrows;
static unsigned long long lost;

/** What the kernel's function `name` says of how the kernel was entered. */
static int entry_of(const char *name)
{
    static const char *const prefixes[] = {"__x64_sys_", "__ia32_sys_", "__do_sys_", "__se_sys_", "ksys_"};
    size_t i, k;

    if (strcmp(name, "asm_exc_page_fault") == 0) {
        return FAULT;
    }
    if (strncmp(name, "asm_sysvec_", 11) == 0 || strcmp(name, "asm_common_interrupt") == 0) {
        return INTERRUPT;
    }
    if (strcmp(name, "do_syscall_64") == 0 || strcmp(name, "__do_fast_syscall_32") == 0) {
        return SOME_CALL;
    }
    for (k = 0; k < sizeof(prefixes) / sizeof(prefixes[0]); k++) {
        if (strncmp(name, prefixes[k], strlen(prefixes[k])) == 0) {
            break;
        }
    }
    if (k == sizeof(prefixes) / sizeof(prefixes[0])) {
        return NONE;
    }
    name += strlen(prefixes[k]);
    for (i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        /* newstat, newfstat and their like serve the calls without `new`. */
        if (calls[i] && (strcmp(name, calls[i]) == 0 ||
                         (strncmp(name, "new", 3) == 0 && strcmp(name + 3, calls[i]) == 0))) {
            return (int)i;
        }
    }
    return NONE;
}

/** Order two symbols by address, for qsort. */
static int by_address(const void *a, const void *b)
{
    unsigned long x = ((const struct symbol *)a)->at, y = ((const struct symbol *)b)->at;

    return x < y ? -1 : x > y;
}

/** Read /proc/kallsyms into `symbols`; 0, or -1 when it tells nothing. */
static int read_symbols(void)
{
    FILE *f = fopen("/proc/kallsyms", "r");
    size_t room = 0;
    unsigned long at;
    char line[640], name[512], type;

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%lx %c %511s", &at, &type, name) != 3 || at == 0) {
            continue;
        }
        if (nsymbols == room) {
            room = room ? 2 * room : 1 << 17;
            symbols = realloc(symbols, room * sizeof(*symbols));
            if (!symbols) {
                fclose(f);
                return -1;
            }
        }
        symbols[nsymbols].at = at;
        symbols[nsymbols++].entry = entry_of(name);
    }
    fclose(f);
    qsort(symbols, nsymbols, sizeof(*symbols), by_address);
    return nsymbols ? 0 : -1;
}

/** The entry that the function around the address `pc` is, or NONE. Several
 * names may have one address, and any of them may be the entry's. */
static int entry_at(unsigned long pc)
{
    size_t low = 0, high = nsymbols, mid, i;

    while (low < high) {
        mid = (low + high) / 2;
        if (symbols[mid].at <= pc) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    for (i = low; i > 0 && symbols[i - 1].at == symbols[low - 1].at; i--) {
        if (symbols[i - 1].entry != NONE) {
            return symbols[i - 1].entry;
        }
    }
    return NONE;
}

/** Count one sample, whose chain is the `n` words at `ip`, innermost first. */
static void count(const unsigned long long *ip, unsigned long long n)
{
    struct row r = {NONE, {0}, 1};
    unsigned long long i;
    int depth = 0, k;

    for (i = 0; i < n; i++) {
        if (ip[i] >= PERF_CONTEXT_MAX) {
            continue; /* a mark between the parts of the chain */
        }
        if (depth < DEPTH) {
            r.pc[depth++] = (unsigned long)ip[i];
        }
        if (r.entry == NONE) {
            r.entry = entry_at((unsigned long)ip[i]);
        }
    }
    for (k = 0; k < nrows; k++) {
        if (rows[k].entry == r.entry && memcmp(rows[k].pc, r.pc, sizeof(r.pc)) == 0) {
            rows[k].n++;
            return;
        }
    }
    if (nrows < ROWS) {
        rows[nrows++] = r;
    } else {
        lost++;
    }
}

/** Take every record out of the ring `ring`, whose data follow its first page. */
static void drain(struct perf_event_mmap_page *ring, size_t page)
{
    static unsigned long long copy[8192];
    const char *data = (const char *)ring + page;
    size_t size = PAGES * page, i;
    unsigned long long head = __atomic_load_n(&ring->data_head, __ATOMIC_ACQUIRE), tail = ring->data_tail;

    while (tail < head) {
        struct perf_event_header h;

        /* Records are of whole 8-byte words, so a header never wraps. */
        memcpy(&h, data + tail % size, sizeof(h));
        if (h.size <= sizeof(copy)) {
            for (i = 0; i < h.size; i += 8) {
                memcpy((char *)copy + i, data + (tail + i) % size, 8);
            }
            if (h.type == PERF_RECORD_SAMPLE) {
                count(copy + 2, copy[1]);
            } else if (h.type == PERF_RECORD_LOST) {
                lost += copy[2];
            }
        }
        tail += h.size;
    }
    __atomic_store_n(&ring->data_tail, tail, __ATOMIC_RELEASE);
}

/** Print the kinds counted since the last call and forget them. */
static void flush(void)
{
    struct timespec now;
    int i, k;

    clock_gettime(CLOCK_MONOTONIC, &now);
    printf("at %ld.%03ld %llu\n", (long)now.tv_sec, now.tv_nsec / 1000000, lost);
    for (i = 0; i < nrows; i++) {
        const struct row *r = &rows[i];

        printf("%s %d", r->entry >= 0 ? "syscall" : r->entry == NONE ? "thread" : "vector",
               r->entry >= 0 ? r->entry : r->entry == FAULT ? 14 : 0);
        for (k = 0; k < DEPTH; k++) {
            printf(" %lx", r->pc[k]);
        }
        printf(" %ld\n", r->n);
    }
    nrows = 0;
}

int main(int argc, char **argv)
{
    static struct perf_event_mmap_page *rings[CPUS];
    struct perf_event_attr attr;
    struct pollfd in = {0, POLLIN, 0};
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int cpus = (int)sysconf(_SC_NPROCESSORS_CONF), cpu, fd, open_ones = 0;

    if (read_symbols() != 0) {
        fputs("kprof: /proc/kallsyms: no addresses\n", stderr);
        return 1;
    }
    memset(&attr, 0, sizeof(attr));
    attr.size = sizeof(attr);
    attr.type = argc > 1 ? PERF_TYPE_HARDWARE : PERF_TYPE_SOFTWARE;
    attr.config = argc > 1 ? PERF_COUNT_HW_CPU_CYCLES : PERF_COUNT_SW_CPU_CLOCK;
    attr.sample_period = argc > 1 ? strtoul(argv[1], NULL, 10) : PERIOD;
    attr.sample_type = PERF_SAMPLE_CALLCHAIN;
    attr.exclude_user = 1;
    attr.exclude_idle = 1;
    attr.exclude_callchain_user = 1;
    for (cpu = 0; cpu < cpus && cpu < CPUS; cpu++) {
        void *ring;

        fd = (int)syscall(SYS_perf_event_open, &attr, -1, cpu, -1, PERF_FLAG_FD_CLOEXEC);
        if (fd < 0) {
            if (errno == ENODEV) { /* a processor that is off */
                continue;
            }
            perror("kprof: perf_event_open");
            return 1;
        }
        ring = mmap(NULL, (PAGES + 1) * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ring == MAP_FAILED) {
            perror("kprof: mmap");
            return 1;
        }
        rings[open_ones++] = ring;
    }
    while (poll(&in, 1, 100) == 0) {
        for (cpu = 0; cpu < open_ones; cpu++) {
            drain(rings[cpu], page);
        }
        flush();
    }
    for (cpu = 0; cpu < open_ones; cpu++) {
        drain(rings[cpu], page);
    }
    flush();
    return 0;
}

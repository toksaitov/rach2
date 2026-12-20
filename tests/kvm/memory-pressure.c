/* Grow six anonymous working sets while making independent SSH logins. */

#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKERS    6
#define PAGE_WORDS 1024u
#define PAGE_BYTES (PAGE_WORDS * sizeof(uint32_t))

/* The resident sizes in hundredths of GiB of the six largest programs. */
static const unsigned weights[WORKERS] = {510, 250, 110, 85, 75, 65};
#define WEIGHT_SUM 1095u

struct worker {
    pid_t pid;
    int command, reply;
};

static struct worker workers[WORKERS];
static unsigned logins;
static double baseline, longest;
static unsigned completed;

/** Kill and reap the workers still owned by the controller. */
static void cleanup(void)
{
    unsigned i;

    for (i = 0; i < WORKERS; i++) {
        if (workers[i].pid > 0) {
            kill(workers[i].pid, SIGKILL);
            while (waitpid(workers[i].pid, NULL, 0) < 0 && errno == EINTR) {
            }
            close(workers[i].command);
            close(workers[i].reply);
        }
    }
}

/** Stop the controller or its child at the first failed operation. */
static void check(int held, const char *what)
{
    if (!held) {
        fprintf(stderr, "memory-pressure: failed: %s\n", what);
        exit(1);
    }
}

/** Read a named number from a proc or sysfs file containing named counts. */
static unsigned long count(const char *path, const char *name)
{
    FILE *fp = fopen(path, "r");
    char line[256], key[80];
    unsigned long value;

    check(fp != NULL, path);
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (sscanf(line, "%79s %lu", key, &value) == 2 && strcmp(key, name) == 0) {
            fclose(fp);
            return value;
        }
    }
    fclose(fp);
    check(0, name);
    return 0;
}

/** Protect the controller, or give a worker the ordinary OOM score. */
static void adjustment(const char *value)
{
    FILE *fp = fopen("/proc/self/oom_score_adj", "w");

    check(fp != NULL && fputs(value, fp) >= 0 && fclose(fp) == 0, "set oom adjustment");
}

/** Write or check every word of a page, with a pattern unique to its worker
 * and page and compressible by LZ4. */
static void pattern(volatile uint32_t *p, unsigned worker, unsigned page, int write_page)
{
    unsigned j;
    uint32_t value = ((uint32_t)worker << 24) | page;

    for (j = 0; j < PAGE_WORDS; j++) {
        uint32_t word = value ^ (j % 16u);

        if (write_page) {
            p[j] = word;
        } else if (p[j] != word) {
            _exit(2);
        }
    }
}

/** In a worker, take commands giving a new page count, or zero to verify
 * all pages committed so far. Reply only after the operation completes. */
static void work(unsigned index, unsigned capacity, int input, int output)
{
    volatile uint32_t *memory;
    unsigned pages = 0, target, i;
    ssize_t n;

    adjustment("0");
    check(setgid(1000) == 0 && setuid(1000) == 0, "drop worker credentials");
    memory = mmap(NULL, (size_t)capacity * PAGE_BYTES, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(memory != MAP_FAILED, "map working set");
    while ((n = read(input, &target, sizeof(target))) == sizeof(target)) {
        if (target == 0) {
            for (i = 0; i < pages; i++) {
                pattern(memory + (size_t)i * PAGE_WORDS, index, i, 0);
            }
        } else {
            check(target >= pages && target <= capacity, "working set size");
            for (; pages < target; pages++) {
                pattern(memory + (size_t)pages * PAGE_WORDS, index, pages, 1);
            }
        }
        check(write(output, "r", 1) == 1, "reply to controller");
    }
    _exit(n == 0 ? 0 : 1);
}

/** Start a worker with its own command and reply pipes. */
static void start(unsigned index, unsigned capacity)
{
    int command[2], reply[2];
    pid_t pid;
    unsigned i;

    check(pipe(command) == 0 && pipe(reply) == 0, "worker pipes");
    pid = fork();
    check(pid >= 0, "fork worker");
    if (pid == 0) {
        for (i = 0; i < index; i++) {
            close(workers[i].command);
            close(workers[i].reply);
            workers[i].pid = 0;
        }
        close(command[1]);
        close(reply[0]);
        work(index, capacity, command[0], reply[1]);
    }
    close(command[0]);
    close(reply[1]);
    workers[index].pid = pid;
    workers[index].command = command[1];
    workers[index].reply = reply[0];
}

/** Make a new authenticated connection to the guest's own SSH listener,
 * recording the elapsed guest monotonic seconds for the run's log. */
static void login(void)
{
    struct timespec a, b;
    double elapsed;

    check(clock_gettime(CLOCK_MONOTONIC, &a) == 0, "read clock");
    check(system("/bin/dropbearmulti dbclient -y -y -T -p 2222 -i /tmp/pressure-key "
                 "root@127.0.0.1 'echo memory-pressure: ssh reply'") == 0,
          "ssh login");
    check(clock_gettime(CLOCK_MONOTONIC, &b) == 0, "read clock");
    elapsed = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
    logins++;
    if (elapsed > longest) {
        longest = elapsed;
    }
    printf("memory-pressure: ssh %u %.3f s\n", logins, elapsed);
    fflush(stdout);
    if (baseline > 0.0) {
        check(elapsed <= 40.0 * baseline, "ssh took over forty times its unloaded baseline");
    }
}

/** Reap a dead worker, requiring the first and only victim to be the largest
 * working set and to have died of SIGKILL. Wait for worker `closed` if its
 * pipe closed; -1 polls all workers. Return 1 if the victim has died. */
static int victim(int allowed, int closed)
{
    int status, killed = 0;
    pid_t pid;
    unsigned i;

    for (i = 0; i < WORKERS; i++) {
        if (workers[i].pid == 0) {
            continue;
        }
        pid = waitpid(workers[i].pid, &status, (int)i == closed ? 0 : WNOHANG);
        check(pid >= 0, "wait for worker");
        if (pid != 0) {
            workers[i].pid = 0;
            close(workers[i].command);
            close(workers[i].reply);
            check(allowed && i == 0 && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
                  "largest working set must be the only victim");
            printf("memory-pressure: victim %ld\n", (long)pid);
            fflush(stdout);
            killed = 1;
        }
    }
    return killed;
}

/** Ask a worker to grow or check its pages. Keep making independent SSH
 * logins until it acknowledges or the expected OOM victim is reaped. */
static int step(unsigned index, unsigned pages, int allow_kill)
{
    struct worker *w = &workers[index];
    struct pollfd p = {w->reply, POLLIN, 0};
    char mark;
    int ready, killed = 0;

    check(write(w->command, &pages, sizeof(pages)) == sizeof(pages), "send worker command");
    do {
        login();
        if (victim(allow_kill, -1)) {
            killed = 1;
            if (w->pid == 0) {
                return 1;
            }
        }
        ready = poll(&p, 1, 0);
        check(ready >= 0, "poll worker reply");
    } while (!ready);
    if (read(w->reply, &mark, 1) != 1) {
        check(victim(allow_kill, (int)index), "worker pipe closed before its reply");
        return 1;
    }
    check(mark == 'r', "worker reply");
    printf("memory-pressure: done %u\n", ++completed);
    fflush(stdout);
    return killed;
}

/** Grow all six working sets in size order to a fraction of managed RAM. */
static int grow(unsigned total, int allow_kill)
{
    unsigned i, pages;

    for (i = 0; i < WORKERS; i++) {
        pages = total * weights[i] / WEIGHT_SUM;
        printf("memory-pressure: worker %u target %u pages\n", i, pages);
        fflush(stdout);
        if (step(i, pages, allow_kill)) {
            return 1;
        }
    }
    return 0;
}

/** Check that zswap's pool holds pages and takes fewer frames for them than
 * the pages themselves, as /proc/meminfo's Zswap and Zswapped count them. */
static void compressed(void)
{
    unsigned long pool = count("/proc/meminfo", "Zswap:");
    unsigned long held = count("/proc/meminfo", "Zswapped:");

    printf("memory-pressure: zswap pool %lu kB holds %lu kB\n", pool, held);
    fflush(stdout);
    check(held > 0 && pool < held, "compressed pool");
}

/** Require paging past physical RAM with swap, then exhaust RAM and swap to
 * check victim choice. With no swap the first growth must choose the victim.
 * The partition and file modes page to the disk with zswap off, and the
 * zswap mode pages through zswap's pool. */
int main(int argc, char **argv)
{
    const char *meminfo = "/proc/meminfo", *vmstat = "/proc/vmstat";
    const char *outs, *ins;
    unsigned i, total, limit;
    unsigned long kills, out, in, pooled, swap;
    int use_swap, use_pool;

    if (getpid() == 1) {
        execl("/bin/sh", "sh", "/bin/memory-pressure-init", NULL);
        puts("memory-pressure: status 1");
        fflush(stdout);
        for (;;) {
            pause();
        }
    }
    check(argc == 2, "expected swap mode");
    use_swap = strcmp(argv[1], "none") != 0;
    use_pool = strcmp(argv[1], "zswap") == 0;
    outs = use_pool ? "zswpout" : "pswpout";
    ins = use_pool ? "zswpin" : "pswpin";
    signal(SIGPIPE, SIG_IGN);
    adjustment("-1000");
    check(atexit(cleanup) == 0, "register cleanup");
    total = (unsigned)(count(meminfo, "MemTotal:") / 4);
    swap = count(meminfo, "SwapTotal:") / 4;
    check(total > 0 && (use_swap ? swap > total / 4 : swap == 0), "swap configuration");
    limit = use_swap ? 2 * (total + (unsigned)swap) : total * 5 / 4;
    kills = count(vmstat, "oom_kill");
    pooled = count(vmstat, "zswpout");
    for (i = 0; i < WORKERS; i++) {
        start(i, limit * weights[i] / WEIGHT_SUM);
    }
    for (i = 0; i < 3; i++) {
        login();
    }
    baseline = longest;
    check(baseline > 0.0, "measure unloaded ssh baseline");
    printf("memory-pressure: unloaded ssh %.3f s\n", baseline);
    fflush(stdout);
    check(!grow(total * 3 / 4, 0), "all six working sets fit below ram");
    if (use_swap) {
        out = count(vmstat, outs);
        in = count(vmstat, ins);
        check(!grow(total * 5 / 4, 0), "all working sets fit with swap");
        printf("memory-pressure: pswpout %lu zswpout %lu zswpwb %lu\n", count(vmstat, "pswpout"),
               count(vmstat, "zswpout"), count(vmstat, "zswpwb"));
        fflush(stdout);
        check(count(vmstat, outs) > out, "page-out count grew");
        if (use_pool) {
            compressed();
        } else {
            check(count(vmstat, "zswpout") == pooled, "zswap stored no page");
        }
        for (i = 0; i < WORKERS; i++) {
            step(i, 0, 0);
        }
        check(count(vmstat, ins) > in, "page-in count grew");
        check(count(vmstat, "oom_kill") == kills, "no premature victim with swap");
        puts("memory-pressure: swap readback ok");
    }
    check(grow(limit, 1), "memory exhaustion must choose a victim");
    for (i = 1; i < WORKERS; i++) {
        step(i, 0, 0);
    }
    login();
    check(!victim(0, -1), "all smaller workers survive");
    check(count(vmstat, "oom_kill") == kills + 1, "one oom kill");
    printf("memory-pressure: %u ssh logins; longest %.3f s\n", logins, longest);
    puts("memory-pressure: workload ok");
    return 0;
}

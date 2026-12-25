/* threadscaling: count process, VMA and selection work beside blocked
 * threads. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../probe_report.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t started = PTHREAD_COND_INITIALIZER;
static pthread_cond_t release = PTHREAD_COND_INITIALIZER;
static unsigned int waiting;
static int go;
static int runner_stop;
/* The work counts read, and the place of each in a reading. */
enum { PID_STEPS, UID_STEPS, GAP_STEPS, PICKS, PICK_STEPS, NKEYS };
static const char *keys[NKEYS] = {"process_pid_steps", "process_uid_steps", "vm_gap_steps",
                                  "scheduler_picks", "scheduler_steps"};

/** Read the work counts, each modulo 2^32; -1 if any field is absent. */
static int counts(uint32_t value[NKEYS])
{
    FILE *f = fopen("/proc/stat", "r");
    char line[256], key[80];
    unsigned long n;
    unsigned int i, found = 0;

    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%79s %lu", key, &n) != 2) {
            continue;
        }
        for (i = 0; i < NKEYS; i++) {
            if (strcmp(key, keys[i]) == 0) {
                value[i] = (uint32_t)n;
                found |= 1u << i;
            }
        }
    }
    fclose(f);
    return found == (1u << NKEYS) - 1u ? 0 : -1;
}

/** Announce entry and wait under the mutex until the parent releases all. */
static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    waiting++;
    pthread_cond_signal(&started);
    while (!go) {
        pthread_cond_wait(&release, &lock);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

/** Keep a second thread runnable until the parent ends the sample. */
static void *runner(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&runner_stop, __ATOMIC_SEQ_CST)) {
        sched_yield();
    }
    return NULL;
}

/** Count selection work beside n blocked threads with two runnable
 * threads, the caller and a runner, both kept on the caller's processor so
 * that each yield selects: a yield with nothing else ready on its processor
 * returns without a selection. Restore the caller's affinity and join the
 * runner before returning. Return -1 when the affinity, the runner or the
 * bound fails, and zero otherwise. */
static int selections(unsigned int n)
{
    pthread_t running;
    uint32_t before[NKEYS], after[NKEYS];
    cpu_set_t all, one;
    unsigned int i;
    int failed = 0, running_made = 0, rc, cpu = sched_getcpu();

    CPU_ZERO(&one);
    if (cpu < 0 || cpu >= CPU_SETSIZE || sched_getaffinity(0, sizeof(all), &all) != 0) {
        fprintf(stderr, "threadscaling: cannot read the processor or its affinity\n");
        return -1;
    }
    CPU_SET(cpu, &one);
    if (sched_setaffinity(0, sizeof(one), &one) != 0) {
        fprintf(stderr, "threadscaling: cannot keep to processor %d\n", cpu);
        return -1;
    }
    runner_stop = 0;
    /* the runner inherits the caller's single processor */
    rc = pthread_create(&running, NULL, runner, NULL);
    if (rc == 0) {
        running_made = 1;
    } else {
        fprintf(stderr, "threadscaling: held %u: runner: pthread_create: %s\n", n, strerror(rc));
        failed = 1;
    }
    if (counts(before) != 0) {
        fprintf(stderr, "threadscaling: cannot read the work counts\n");
        failed = 1;
    } else {
        for (i = 0; i < 1024; i++) {
            sched_yield();
        }
        if (counts(after) != 0) {
            fprintf(stderr, "threadscaling: cannot read the work counts\n");
            failed = 1;
        } else {
            uint32_t picks = after[PICKS] - before[PICKS];
            uint32_t steps = after[PICK_STEPS] - before[PICK_STEPS];

            printf("threadscaling: held %u: picks %u entries %u\n", n, picks, steps);
            if (picks < 1024 || (uint64_t)steps > 8u * (uint64_t)picks + 64u) {
                fprintf(stderr, "threadscaling: held %u: picks %u entries %u: over the bound\n", n,
                        picks, steps);
                failed = 1;
            }
        }
    }
    __atomic_store_n(&runner_stop, 1, __ATOMIC_SEQ_CST);
    if (running_made && (rc = pthread_join(running, NULL)) != 0) {
        fprintf(stderr, "threadscaling: held %u: runner: pthread_join: %s\n", n, strerror(rc));
        failed = 1;
    }
    if (sched_setaffinity(0, sizeof(all), &all) != 0) {
        fprintf(stderr, "threadscaling: cannot restore the affinity: %s\n", strerror(errno));
        failed = 1;
    }
    return failed ? -1 : 0;
}

/** The most regions the searches for n threads' stacks may look at. Each search
 * climbs from the highest region to the root of the address space's AVL tree
 * and comes down to a hole, so it looks at no more than twice the tree's
 * height, which is under 3/2 of the logarithm of the regions: a stack and its
 * guard for each thread, and fewer than 64 others. */
static uint32_t gap_bound(unsigned int n)
{
    unsigned int log = 0;

    while ((1u << log) < 2u * n + 64u) {
        log++;
    }
    return (3u * log + 1u) * n + 64u;
}

/** Count process and VMA work with n blocked threads, then the selection work
 * beside them (`selections`). Release and join all created threads on success
 * or failure. Name each failure on stderr. Return -1 when creation, joining or
 * a work bound fails, and zero otherwise. */
static int batch(unsigned int n)
{
    pthread_t threads[256];
    uint32_t before[NKEYS], after[NKEYS], pids, uids, gaps;
    unsigned int made = 0, i;
    int failed = 0, rc;

    waiting = 0;
    go = 0;
    if (counts(before) != 0) {
        fprintf(stderr, "threadscaling: cannot read the work counts\n");
        return -1;
    }
    while (made < n) {
        rc = pthread_create(&threads[made], NULL, worker, NULL);
        if (rc != 0) {
            fprintf(stderr, "threadscaling: pthread_create %u: %s\n", made, strerror(rc));
            failed = 1;
            break;
        }
        made++;
    }
    pthread_mutex_lock(&lock);
    while (waiting != made) {
        pthread_cond_wait(&started, &lock);
    }
    pthread_mutex_unlock(&lock);
    for (i = 0; i < made; i++) {
        if ((rc = pthread_kill(threads[i], 0)) != 0) {
            fprintf(stderr, "threadscaling: pthread_kill %u: %s\n", i, strerror(rc));
            failed = 1;
        }
    }
    if (counts(after) != 0) {
        fprintf(stderr, "threadscaling: cannot read the work counts\n");
        failed = 1;
    } else {
        pids = after[PID_STEPS] - before[PID_STEPS];
        uids = after[UID_STEPS] - before[UID_STEPS];
        gaps = after[GAP_STEPS] - before[GAP_STEPS];
        printf("threadscaling: held %u: pid %u uid %u gaps %u\n", made, pids, uids, gaps);
        if (pids > 32u * n + 64u || uids > 8u * n + 64u || gaps > gap_bound(n)) {
            fprintf(stderr, "threadscaling: held %u: process or gap work over the bound\n", n);
            failed = 1;
        }
        if (selections(n) != 0) {
            failed = 1;
        }
    }
    pthread_mutex_lock(&lock);
    go = 1;
    pthread_cond_broadcast(&release);
    pthread_mutex_unlock(&lock);
    for (i = 0; i < made; i++) {
        if ((rc = pthread_join(threads[i], NULL)) != 0) {
            fprintf(stderr, "threadscaling: pthread_join %u: %s\n", i, strerror(rc));
            failed = 1;
        }
    }
    return failed ? -1 : 0;
}

/** Exercise the unprivileged process limit path with 16, 64 and 256 threads. */
int main(void)
{
    static const char *assertions[] = {"identity", "threads-16", "threads-64", "threads-256"};
    static const unsigned int sizes[] = {16, 64, 256};
    unsigned int i;

    report_begin(report_case(environ, "guest.default.threadscaling"));
    for (i = 0; i < sizeof(assertions) / sizeof(assertions[0]); i++) {
        report_plan(assertions[i]);
    }
    if (getuid() == 0 && setuid(1000) != 0) {
        report_stop("setuid failed");
        return 1;
    }
    if (getuid() == 0) {
        report_stop("real uid is still root");
        return 1;
    }
    report_held();
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        if (batch(sizes[i]) != 0) {
            report_stop("thread creation, lookup, joining or work count failed");
            return 1;
        }
        report_held();
    }
    report_end();
    puts("THREADSCALING OK");
    return 0;
}

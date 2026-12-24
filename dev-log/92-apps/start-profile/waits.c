/*
 * waits.c: sample what the threads of a cgroup wait on, until stdin closes.
 *
 * Usage: waits CGROUP [names]
 *
 * Every 10 ms it reads the state of each process's main thread, and every
 * tenth time that of all threads, with /proc's wchan for those that do not
 * run. After each tenth time it prints `at SECONDS TICKS`, the monotonic
 * clock and the clock ticks that the threads' finished waits for the disk
 * have taken so far, and then a line `COUNT main|all PID NAME STATE WCHAN` for
 * each kind it saw since the last. In state D, WCHAN ends in a slash and the
 * number of the system call the thread is in, -1 for a page fault. A sample of `main` stands for 10 ms of one
 * thread and one of `all` for 100 ms. With `names` there is also a line
 * `names REMOVED MADE` after each `at`, the calls of unlink, unlinkat and
 * rmdir and those of mkdir, link and symlink that the machine has made so far
 * by Rach2's bkl/calls, a line `usage MICROSECONDS` with the processors' time
 * of the cgroup, and for each process a line `cpu PID PPID USER SYSTEM
 * CHILDREN-USER CHILDREN-SYSTEM COMMAND`, in clock ticks since its start.
 */
#include <dirent.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ROWS 4096

static struct row {
    char key[160];
    long n;
} rows[ROWS];
static int nrows;

/* Each thread's waits for the disk as last read, by its number, and their
 * sum over all threads, those that have ended among them. */
#define TIDS 65536
static long disk_of[TIDS];
static long disk;

/** Count one sample of `key`; a kind past the table's end is dropped. */
static void count(const char *key)
{
    int i;

    for (i = 0; i < nrows; i++) {
        if (strcmp(rows[i].key, key) == 0) {
            rows[i].n++;
            return;
        }
    }
    if (nrows < ROWS) {
        snprintf(rows[nrows].key, sizeof(rows[0].key), "%s", key);
        rows[nrows++].n = 1;
    }
}

/** Read the file `path` into `buf` of `size` bytes as a string; its length,
 * or -1 when it cannot be opened. */
static int slurp(const char *path, char *buf, int size)
{
    FILE *f = fopen(path, "r");
    int n;

    if (!f) {
        return -1;
    }
    n = (int)fread(buf, 1, (size_t)size - 1, f);
    fclose(f);
    buf[n] = '\0';
    return n;
}

/** Count the state of the thread `tid` of process `pid`, whose directory of
 * /proc is `dir`, and what it has waited for the disk since it was last read. */
static void sample(const char *what, const char *dir, int pid, int tid)
{
    char path[320], stat[600], wchan[80], call[200], key[160], *name, *end, *at;
    long waited;
    int field;

    snprintf(path, sizeof(path), "%s/stat", dir);
    if (slurp(path, stat, sizeof(stat)) <= 0) {
        return;
    }
    name = strchr(stat, '(');
    end = strrchr(stat, ')');
    if (!name || !end) {
        return;
    }
    *end = '\0';
    /* Field 42 is delayacct_blkio_ticks; the state after the name is 3. */
    for (field = 3, at = end + 2; at && field < 42; field++) {
        at = strchr(at + 1, ' ');
    }
    if (at) {
        waited = atol(at);
        if (waited < disk_of[tid % TIDS]) { /* the number is another thread's now */
            disk_of[tid % TIDS] = 0;
        }
        disk += waited - disk_of[tid % TIDS];
        disk_of[tid % TIDS] = waited;
    }
    wchan[0] = '\0';
    if (end[2] != 'R') {
        snprintf(path, sizeof(path), "%s/wchan", dir);
        slurp(path, wchan, sizeof(wchan));
    }
    if (end[2] == 'D') {
        snprintf(path, sizeof(path), "%s/syscall", dir);
        if (slurp(path, call, sizeof(call)) > 0) {
            snprintf(wchan + strlen(wchan), sizeof(wchan) - strlen(wchan), "/%d", atoi(call));
        }
    }
    snprintf(key, sizeof(key), "%s %d %.15s %c %s", what, pid, name + 1, end[2], wchan);
    count(key);
}

/** Print the calls of debugfs's calls that have removed names and made them;
 * a kernel with a big lock has the file in bkl/. */
static void print_names(void)
{
    static char text[65536];
    char *line;
    long gone = 0, made = 0, calls;
    int number;

    if (slurp("/sys/kernel/debug/bkl/calls", text, sizeof(text)) <= 0 &&
        slurp("/sys/kernel/debug/calls", text, sizeof(text)) <= 0) {
        return;
    }
    for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        if (sscanf(line, "syscall %d %ld", &number, &calls) != 2) {
            continue;
        }
        switch (number) {
        case 84: case 87: case 263:
            gone += calls;
            break;
        case 83: case 86: case 88: case 258: case 265: case 266:
            made += calls;
            break;
        }
    }
    printf("names %ld %ld\n", gone, made);
}

/** Print the processors' time of the cgroup `group` and of each of its
 * processes, with its parent and its command. */
static void print_times(const char *group)
{
    char path[320], text[600], list[16384], *pid, *at;
    long t[4], usage;
    int parent, n, i;

    snprintf(path, sizeof(path), "%s/cpu.stat", group);
    if (slurp(path, text, sizeof(text)) > 0 && sscanf(text, "usage_usec %ld", &usage) == 1) {
        printf("usage %ld\n", usage);
    }
    snprintf(path, sizeof(path), "%s/cgroup.procs", group);
    if (slurp(path, list, sizeof(list)) < 0) {
        return;
    }
    for (pid = strtok(list, "\n"); pid; pid = strtok(NULL, "\n")) {
        snprintf(path, sizeof(path), "/proc/%.20s/stat", pid);
        if (slurp(path, text, sizeof(text)) <= 0 || !(at = strrchr(text, ')')) ||
            sscanf(at + 2, "%*c %d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld %ld %ld", &parent, &t[0], &t[1], &t[2],
                   &t[3]) != 5) {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%.20s/cmdline", pid);
        n = slurp(path, text, 200);
        for (i = 0; i < n; i++) {
            if (text[i] < ' ') {
                text[i] = ' ';
            }
        }
        printf("cpu %s %d %ld %ld %ld %ld %s\n", pid, parent, t[0], t[1], t[2], t[3], n > 0 ? text : "");
    }
}

/** Print the kinds counted since the last call and forget them, and with
 * a `group` the names made and removed and the times of its processes. */
static void flush(const char *group)
{
    struct timespec now;
    int i;

    clock_gettime(CLOCK_MONOTONIC, &now);
    printf("at %ld.%03ld %ld\n", (long)now.tv_sec, now.tv_nsec / 1000000, disk);
    if (group) {
        print_names();
        print_times(group);
    }
    for (i = 0; i < nrows; i++) {
        printf("%ld %s\n", rows[i].n, rows[i].key);
    }
    nrows = 0;
}

int main(int argc, char **argv)
{
    struct pollfd in = {0, POLLIN, 0};
    char list[16384], path[320], dir[64], *pid;
    long tick = 0;

    if (argc != 2 && (argc != 3 || strcmp(argv[2], "names") != 0)) {
        fputs("usage: waits CGROUP [names]\n", stderr);
        return 2;
    }
    while (poll(&in, 1, 10) == 0) {
        snprintf(path, sizeof(path), "%s/cgroup.procs", argv[1]);
        if (slurp(path, list, sizeof(list)) < 0) {
            continue;
        }
        for (pid = strtok(list, "\n"); pid; pid = strtok(NULL, "\n")) {
            struct dirent *e;
            DIR *tasks;

            snprintf(dir, sizeof(dir), "/proc/%.20s", pid);
            sample("main", dir, atoi(pid), atoi(pid));
            snprintf(path, sizeof(path), "%s/task", dir);
            if (tick % 10 != 0 || !(tasks = opendir(path))) {
                continue;
            }
            while ((e = readdir(tasks)) != NULL) {
                if (e->d_name[0] != '.') {
                    snprintf(path, sizeof(path), "%s/task/%.20s", dir, e->d_name);
                    sample("all", path, atoi(pid), atoi(e->d_name));
                }
            }
            closedir(tasks);
        }
        if (tick % 10 == 0) {
            flush(argc == 3 ? argv[1] : NULL);
        }
        tick++;
    }
    flush(argc == 3 ? argv[1] : NULL);
    return 0;
}

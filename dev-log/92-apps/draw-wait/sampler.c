/* sampler.c: what the threads of some programs wait for beside a load.
 *
 * Usage: sampler SECONDS EVERY_MS NAME...
 *
 * Every EVERY_MS it reads each thread of the processes whose name begins with a
 * NAME: its state, its wait channel and its counts of page faults. It prints a
 * line a second with each process's minor and major faults and the share of
 * samples by channel, and the sums at the end. Its own memory is locked. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define THREADS 256
#define CHANNELS 48
struct thread { int pid, tid, name; unsigned long min, maj; char seen; };
struct sum { unsigned long min, maj, n, ch[CHANNELS]; };
static struct thread th[THREADS];
static int nth, nch, nnames;
static char chan[CHANNELS][40];
static struct sum sec[16], all[16];

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int slurp(const char *path, char *to, int size)
{
    int fd = open(path, O_RDONLY), n = fd < 0 ? -1 : (int)read(fd, to, (size_t)size - 1);
    if (fd >= 0) close(fd);
    to[n > 0 ? n : 0] = 0;
    return n;
}

static int channel(const char *s)
{
    int i;
    for (i = 0; i < nch; i++) if (!strcmp(chan[i], s)) return i;
    if (nch == CHANNELS) return CHANNELS - 1;
    snprintf(chan[nch], sizeof(chan[0]), "%s", s);
    return nch++;
}

static void find(char **names)
{
    DIR *d = opendir("/proc"), *t;
    struct dirent *e, *f;
    char path[64], comm[64];
    int i, k, pid;
    while (d && (e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        pid = atoi(e->d_name);
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        if (slurp(path, comm, sizeof(comm)) <= 0) continue;
        for (k = 0; k < nnames && strncmp(comm, names[k], strlen(names[k])); k++) {}
        if (k == nnames) continue;
        snprintf(path, sizeof(path), "/proc/%d/task", pid);
        t = opendir(path);
        while (t && (f = readdir(t))) {
            int tid = atoi(f->d_name);
            if (tid <= 0) continue;
            for (i = 0; i < nth && th[i].tid != tid; i++) {}
            if (i == nth && nth < THREADS) th[nth].pid = pid, th[nth].tid = tid, th[nth].name = k, th[nth].seen = 0, nth++;
        }
        if (t) closedir(t);
    }
    if (d) closedir(d);
}

static void print(const char *head, struct sum *s, char **names)
{
    int k, c;
    for (k = 0; k < nnames; k++) {
        if (!s[k].n) continue;
        printf("%s %s: min %lu maj %lu", head, names[k], s[k].min, s[k].maj);
        for (c = 0; c < nch; c++) if (s[k].ch[c]) printf(" %s=%lu", chan[c], s[k].ch[c]);
        printf("\n");
    }
}

int main(int argc, char **argv)
{
    double begin = now(), end, next, tick;
    int i, every, fd;
    if (argc < 4) { fputs("usage: sampler SECONDS EVERY_MS NAME...\n", stderr); return 2; }
    end = begin + atof(argv[1]), every = atoi(argv[2]);
    argv += 3, nnames = argc - 3 > 16 ? 16 : argc - 3;
    if ((fd = open("/proc/self/oom_score_adj", O_WRONLY)) >= 0) { (void)!write(fd, "-1000", 5); close(fd); }
    if (mlockall(MCL_CURRENT | MCL_FUTURE)) perror("sampler: mlockall");
    find(argv);
    for (next = now(), tick = begin + 1; now() < end;) {
        for (i = 0; i < nth; i++) {
            char path[64], b[512], *p, state;
            unsigned long min, maj;
            struct sum *s = &sec[th[i].name];
            int c;
            snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", th[i].pid, th[i].tid);
            if (slurp(path, b, sizeof(b)) <= 0 || !(p = strrchr(b, ')'))) { th[i--] = th[--nth]; continue; }
            state = p[2];
            if (sscanf(p + 4, "%*d %*d %*d %*d %*d %*u %lu %*u %lu", &min, &maj) != 2) continue;
            if (th[i].seen) s->min += min - th[i].min, s->maj += maj - th[i].maj;
            th[i].min = min, th[i].maj = maj, th[i].seen = 1;
            if (state == 'R') c = channel("run");
            else {
                snprintf(path, sizeof(path), "/proc/%d/task/%d/wchan", th[i].pid, th[i].tid);
                slurp(path, b, sizeof(b));
                if (state == 'D') { char w[40]; snprintf(w, sizeof(w), "D:%.36s", b); c = channel(w); }
                else c = channel(b[0] ? b : "?");
            }
            s->n++, s->ch[c]++;
        }
        if (now() >= tick) {
            char head[24];
            int k, c;
            snprintf(head, sizeof(head), "t%.0f", tick - begin);
            print(head, sec, argv);
            for (k = 0; k < nnames; k++) {
                all[k].min += sec[k].min, all[k].maj += sec[k].maj, all[k].n += sec[k].n;
                for (c = 0; c < nch; c++) all[k].ch[c] += sec[k].ch[c];
            }
            memset(sec, 0, sizeof(sec));
            find(argv), tick += 1;
        }
        next += every / 1e3;
        if (now() < next) usleep((useconds_t)((next - now()) * 1e6)); else next = now();
    }
    print("all", all, argv);
    return 0;
}

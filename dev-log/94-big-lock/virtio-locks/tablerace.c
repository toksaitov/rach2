/*
 * tablerace.c: races of the debugfs files that run without the big lock, as the
 * init of a guest of tables.sh: the text of an EDID override beside writes of
 * it, the runtime and the period of a fair server set at once, two sleeps of
 * the lockup test asked for at once, seeks beside a read and beside each other
 * on one description, two reads of bkl/profile at once, reads of bkl/trace
 * beside its clearing; and, with the fake i915, two runs of first light at once
 * and the files that read the chip beside an unbind.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <glob.h>

#define DBG "/sys/kernel/debug/"

static char edid_path[256], fake_path[256], fake_dir[256];

/* ---- edid ---- */

static unsigned char edids[2][384];
static const int edid_len[2] = {128, 384};

static void edid_make(void)
{
    static const unsigned char head[8] = {0, 255, 255, 255, 255, 255, 255, 0};
    int k, b, i;
    for (k = 0; k < 2; k++) {
        for (b = 0; b * 128 < edid_len[k]; b++) {
            unsigned char *p = edids[k] + b * 128, sum = 0;
            memset(p, k ? 0x22 : 0x11, 128);
            if (b == 0) { memcpy(p, head, 8); p[18] = 1; p[19] = 3; p[126] = (unsigned char)(edid_len[k] / 128 - 1); }
            else { p[0] = 0x02; p[1] = 3; p[2] = 4; p[3] = 0; }
            for (i = 0; i < 127; i++) sum += p[i];
            p[127] = (unsigned char)-sum;
        }
    }
}
static void edid_crew(int t)
{
    unsigned char b[4096];
    int r, fd, n;
    for (r = 0; r < rounds; r++) {
        if (t == 0) {
            fd = open(edid_path, O_WRONLY | O_CLOEXEC);
            n = write(fd, edids[r & 1], edid_len[r & 1]);
            if (n != edid_len[r & 1]) bad("a write of an EDID", n, r);
            if (r % 5 == 0 && write(fd, "reset", 5) != 5) bad("a reset", 0, r);
            close(fd);
        } else {
            fd = open(edid_path, O_RDONLY | O_CLOEXEC);
            n = read(fd, b, sizeof(b));
            if (n != 0 && !(n == 128 && !memcmp(b, edids[0], 128)) && !(n == 384 && !memcmp(b, edids[1], 384)))
                bad("the text of an EDID", n, b[20]);
            close(fd);
        }
    }
}
static void edid(void)
{
    if (!edid_path[0]) { bad("no connector", 0, 0); return; }
    crew(edid_crew);
    put(edid_path, "reset");
}

/* ---- server ---- */

static long number(const char *path)
{
    char b[64];
    return slurp(path, b, sizeof(b)) > 0 ? atol(b) : -1;
}
static void server_crew(int t)
{
    static const char *const path[2] = {DBG "sched/fair_server/cpu1/runtime", DBG "sched/fair_server/cpu1/period"};
    char line[32];
    int r;
    if (t > 1) return;
    for (r = 0; r < rounds; r++) {
        snprintf(line, sizeof(line), "%d", (t ? 1000000000 : 50000000) + r + 1);
        meet(2, 3 * r);
        if (put(path[t], line) <= 0) bad("a write of a server", t, r);
        meet(2, 3 * r + 1);
        if (number(path[t]) != (t ? 1000000000 : 50000000) + r + 1) bad("a server's value lost", t, number(path[t]));
        meet(2, 3 * r + 2);
    }
}
static void server(void) { crew(server_crew); put(DBG "sched/fair_server/cpu1/runtime", "50000000"); put(DBG "sched/fair_server/cpu1/period", "1000000000"); }

/* ---- hung ---- */

static void hung_crew(int t)
{
    int r, n = rounds > 100 ? 3 : 1;
    for (r = 0; r < n; r++) {
        meet(THREADS, 2 * r);
        if (put(DBG "test_lockup", "hung 1") == 6) __sync_fetch_and_add(&sh->at[r], 1);
        else if (errno != EBUSY) bad("a refused sleep", t, r);
        meet(THREADS, 2 * r + 1);
        if (t == 0 && sh->at[r] != 1) bad("sleeps at once", sh->at[r], r);
    }
}
static void hung(void) { crew(hung_crew); }

/* ---- seek ---- */

static int seek_fd;
static void seek_crew(int t)
{
    char b[16];
    long at;
    int r;
    for (r = 0; r < rounds; r++) {
        if (t == 0) lseek(seek_fd, 100, SEEK_SET);
        meet(THREADS, 3 * r);
        if (r & 1) {
            if (lseek(seek_fd, 1, SEEK_CUR) < 0) bad("a seek", t, r);
        } else if (t == 0) {
            if (read(seek_fd, b, 10) != 10) bad("a read", t, r);
        } else if (t == 1) {
            spin(r * 7 % 300);
            if (lseek(seek_fd, 500, SEEK_SET) != 500) bad("a seek", t, r);
        }
        meet(THREADS, 3 * r + 1);
        if (t == 0) {
            at = lseek(seek_fd, 0, SEEK_CUR);
            if ((r & 1) ? at != 100 + THREADS : at != 500 && at != 510) bad((r & 1) ? "steps lost" : "a seek lost", at, r);
        }
        meet(THREADS, 3 * r + 2);
    }
}
static void seek(void)
{
    char b[64];
    seek_fd = open(DBG "sched/debug", O_RDONLY | O_CLOEXEC);
    if (seek_fd < 0 || read(seek_fd, b, sizeof(b)) != sizeof(b)) { bad("sched/debug", seek_fd, 0); return; }
    crew(seek_crew);
    close(seek_fd);
}

/* ---- profile ---- */

static char profile_text[2][1 << 20];
static void profile_crew(int t)
{
    static char zero[2][65536];
    int r, fd, n;
    if (t > 1) {
        fd = open("/dev/zero", O_RDONLY | O_CLOEXEC);
        while (sh->at[0] < 2) read(fd, zero[t - 2], 65536);
        close(fd);
        return;
    }
    for (r = 0; r < rounds / 4 + 1; r++) {
        char *b = profile_text[t], *w, *e;
        long sum = 0, samples, lost;
        if (t == 0 && r % 16 == 0) put(DBG "bkl/profile", "kernel");
        fd = open(DBG "bkl/profile", O_RDONLY | O_CLOEXEC);
        n = read(fd, b, sizeof(profile_text[0]) - 1);
        close(fd);
        if (n <= 0) { bad("bkl/profile", n, r); continue; }
        b[n] = 0;
        samples = atol(b + 8);
        w = strchr(b, '\n') + 1;
        lost = atol(w + 5);
        for (w = strchr(w, '\n') + 1; *w && (e = strchr(w, '\n')); w = e + 1) { *e = 0; sum += atol(strrchr(w, ' ')); }
        if (sum + lost != samples) bad("samples and their rows", samples, sum + lost);
        usleep(1000);
    }
    __sync_fetch_and_add(&sh->at[0], 1);
}
static void profile(void) { crew(profile_crew); put(DBG "bkl/profile", "off"); }

/* ---- trace ---- */

static char trace_text[2][1 << 22];
static void trace_crew(int t)
{
    int r, fd, n, i;
    /* The first thread's rounds are the row's; the others go on until its end. */
    for (r = 0; t == 0 ? r < rounds : !sh->at[1]; r++) {
        if (t == 0) {
            if (put(DBG "bkl/trace", "start") != 5) bad("a start of the trace", 0, r);
            usleep(200);
            if (put(DBG "bkl/trace", "stop") != 4) bad("a stop of the trace", 0, r);
            usleep(500);
        } else if (t == 1) {
            usleep(4000 + r % 7 * 900); put(DBG "bkl/trace", "clear");
        } else {
            unsigned *h = (unsigned *)trace_text[t - 2];
            fd = open(DBG "bkl/trace", O_RDONLY | O_CLOEXEC);
            n = read(fd, h, sizeof(trace_text[0]));
            if (n < 0 ? errno != EBUSY : n != 64 + (int)h[1] * 40) bad("bkl/trace", n, n < 0 ? 0 : (long)h[1]);
            for (i = 0; n > 64 && i < (int)h[1]; i++) {
                unsigned long long at = *(unsigned long long *)((char *)h + 64 + i * 40), from = *(unsigned long long *)(h + 4);
                if (at + 1000000000ull < from || at > from + 100000000000ull) { bad("a row of the trace", i, (long)h[1]); break; }
            }
            if (n > 64) __sync_fetch_and_add(&sh->at[0], 1);
            close(fd);
        }
    }
    if (t == 0) sh->at[1] = 1;
}
static void trace(void) { crew(trace_crew); if (sh->at[0] < rounds / 20) bad("traces with rows", sh->at[0], 0); put(DBG "bkl/trace", "clear"); }

/* ---- the fake i915 ---- */

static int fake_find(void)
{
    glob_t g;
    int found = 0;
    size_t i;
    if (glob(DBG "dri/*/i915_fake", 0, NULL, &g) == 0) {
        for (i = 0; i < g.gl_pathc; i++) {
            snprintf(fake_path, sizeof(fake_path), "%s", g.gl_pathv[i]);
            snprintf(fake_dir, sizeof(fake_dir), "%.*s", (int)(strlen(fake_path) - 10), fake_path);
            found = 1;
        }
        globfree(&g);
    }
    return found;
}
static void light_crew(int t)
{
    char b[4096];
    int r;
    for (r = 0; r < rounds / 4 + 1; r++) {
        int fd = open(fake_path, O_RDWR | O_CLOEXEC), n;
        if (t < 2 && write(fd, "light", 5) != 5) bad("light", t, r);
        n = read(fd, b, sizeof(b) - 1);
        b[n > 0 ? n : 0] = 0;
        close(fd);
        if (!strstr(b, "light ok") && !strstr(b, "light never")) {
            char *w = strstr(b, "light error");
            bad("first light", w ? atol(w + 11) : 0, r);
        }
    }
}
static void light(void) { if (fake_find()) crew(light_crew); }

static void unbind_crew(int t)
{
    static const char *const names[] = {"i915_engine_info", "i915_frequency_info", "i915_rps_boost_info", "i915_lpsp_status",
                                        "i915_gpu_info", "i915_forcewake_user", "i915_capabilities", "i915_error_state"};
    static char b[THREADS][65536];
    char path[300], dir[256];
    int r = 0, i, n;
    snprintf(dir, sizeof(dir), "%s", fake_dir);
    if (t == 0) {
        for (r = 0; r < rounds / 20 + 1 || (sh->at[1] < 100 && r < 400); r++) {
            usleep(3000 + r * 137 % 2000);
            if (put("/sys/bus/pci/drivers/i915/unbind", "0000:00:15.0") != 12) bad("unbind", 0, r);
            if (put("/sys/bus/pci/drivers/i915/bind", "0000:00:15.0") != 12) bad("bind", 0, r);
        }
        sh->at[0] = 1;
        return;
    }
    while (!sh->at[0]) {
        glob_t g;
        if (glob(DBG "dri/*/i915_engine_info", 0, NULL, &g) == 0) {
            snprintf(dir, sizeof(dir), "%.*s", (int)(strlen(g.gl_pathv[0]) - 17), g.gl_pathv[0]);
            globfree(&g);
        }
        for (i = 0; i < 8; i++, r++) {
            snprintf(path, sizeof(path), "%s/%s", dir, names[(i + t) % 8]);
            n = slurp(path, b[t], sizeof(b[t]));
            if (n >= 0) {
                __sync_fetch_and_add(&sh->at[1], 1);
                if (strstr(b[t], "6b6b6b6b 6b6b6b6b")) bad("a freed page in the text", t, r);
            } else if (errno != ENOENT && errno != ENODEV && errno != EIO) bad(names[(i + t) % 8], n, r);
        }
    }
}
static void unbind(void)
{
    if (!fake_find()) return;
    crew(unbind_crew);
    if (sh->at[1] < 100) bad("texts read beside the unbinds", sh->at[1], 0);
}

static const struct row rows[] = {{"edid", edid}, {"server", server}, {"hung", hung}, {"seek", seek},
                                  {"profile", profile}, {"trace", trace}, {"light", light}, {"unbind", unbind}};

int main(void)
{
    glob_t g;
    mkdir("/sys", 0755);
    mount("sys", "/sys", "sysfs", 0, NULL);
    if (mount("debug", "/sys/kernel/debug", "debugfs", 0, NULL) != 0) puts("tablerace: no debugfs");
    edid_make();
    if (glob(DBG "dri/*/*/edid_override", 0, NULL, &g) == 0) snprintf(edid_path, sizeof(edid_path), "%s", g.gl_pathv[0]);
    return crew_main("tablerace", rows, sizeof(rows) / sizeof(rows[0]));
}

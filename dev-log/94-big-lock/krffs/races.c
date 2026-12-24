/*
 * races: each race of KRFFS and of the page cache, forced once with its
 * protection off and once with it, on a kernel with the holds of hold.py.
 *
 * Run as init by run.sh with ROOT=disk: the first root is a KRFFS partition,
 * whose blocks the page cache holds, and the first disk is a KRFFS volume, whose
 * blocks the buffer cache holds. The races of the page cache are on a file of
 * words that each say their number. Powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { MOVES = 1, LOOK = 2, LAST = 4, OPEN = 8, WRITE = 16, ATTRS = 32, NAMES = 64, REAP = 128,
       TWICE = 256, FILL = 512, MARK = 1024, HOLD = 2048, FLIGHT = 4096 };

/* What the processes tell each other. */
struct told {
    volatile long a, b, c;
    volatile int done, ready, over, bad;
};
static struct told *told;
static const char *what;
static const char *at; /* the directory of the race: on the root or on the volume */
static int faults[2], met, unmet;

static long ctl(int cmd, int off, int spot, int nth)
{
    return prctl(0x52414346, cmd, off, spot, nth);
}

static void ms(int n)
{
    struct timespec t;

    t.tv_sec = n / 1000;
    t.tv_nsec = n % 1000 * 1000000L;
    nanosleep(&t, NULL);
}

/* Run `held`, which stops at the `nth` visit of `spot`, and `rival`, a process
 * made before, once it stands there. Say whether the rival's calls ended before
 * the held call went on: 1, or 0 when they waited, or -1 when the held call never
 * came to the spot. */
static int meet(int off, int spot, int nth, void (*held)(void), void (*rival)(void))
{
    pid_t a, b;
    int st, early = 0;

    told->a = told->b = told->c = 0;
    told->done = told->ready = told->over = 0;
    ctl(1, off, 0, 0);
    fflush(stdout);
    b = fork();
    if (b == 0) {
        told->ready = 1;
        while (ctl(2, 0, 0, 0) != 1) {
            if (told->over) {
                _exit(0);
            }
        }
        rival();
        told->done = 1;
        _exit(0);
    }
    while (!told->ready) {
        ms(1);
    }
    a = fork();
    if (a == 0) {
        ctl(1, off, spot, nth);
        held();
        _exit(0);
    }
    while (ctl(2, 0, 0, 0) != 1) {
        if (waitpid(a, &st, WNOHANG) == a) {
            told->over = 2;
            waitpid(b, &st, 0);
            ctl(1, 0, 0, 0);
            return -1;
        }
        __asm__ volatile("pause");
    }
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = told->done;
    }
    ctl(3, 0, 0, 0);
    waitpid(a, &st, 0);
    told->over = 1;
    waitpid(b, &st, 0);
    told->c = ctl(5, 0, 0, 0);
    ctl(1, 0, 0, 0);
    return early;
}

static void verdict(int off, int early, int wrong, const char *text)
{
    printf("races: %-7s %-36s protection %-3s the other %-8s %-5s %s\n",
           strcmp(at, "/v") == 0 ? "volume," : "root,", what, off ? "off" : "on",
           early < 0 ? "-"
           : early   ? "went on"
                     : "waited",
           early < 0 ? "UNMET"
           : wrong   ? "WRONG"
                     : "right",
           text);
    faults[off != 0] += wrong && early >= 0;
    unmet += early < 0;
    met++;
}

/* The path of `name` in the race's directory, one of four at a time. */
static const char *in(const char *name)
{
    static char path[4][64];
    static int n;

    n = (n + 1) % 4;
    snprintf(path[n], sizeof(path[n]), "%s/%s", at, name);
    return path[n];
}

/* A call that must work. */
static long must(const char *name, long rc)
{
    if (rc < 0) {
        printf("races: %s: %s: %s\n", what, name, strerror(errno));
        told->bad++;
    }
    return rc;
}

/* The errno of a call, or 0. */
static long answer(long rc)
{
    return rc < 0 ? errno : 0;
}

/* Add `size` bytes `c` to the end of `name`, made when it is missing. */
static void add(const char *name, char c, size_t size)
{
    static char page[8192];
    int fd = (int)must("open to add", open(in(name), O_CREAT | O_WRONLY | O_APPEND, 0644));

    memset(page, c, sizeof(page));
    must("add", write(fd, page, size));
    close(fd);
}

/* Remove the names of the races. */
static void clean(void)
{
    static const char *const names[] = {"f", "g", "h", "n", "o", NULL};
    int i;

    for (i = 0; names[i]; i++) {
        unlink(in(names[i]));
    }
    rmdir(in("d"));
}

/* ---- the locks of KRFFS ---- */

/* `f` of `size` bytes 'F' and `n` right after it, so that `f` moves to grow. */
static void neighbours(size_t size)
{
    clean();
    add("f", 'F', size);
    add("n", 'N', 1024);
}

static void read_held(void)
{
    char b[512];
    int fd = open(in("f"), O_RDONLY);

    told->a = pread(fd, b, sizeof(b), 0);
    told->b = b[0];
}

static void move_rival(void)
{
    add("f", 'F', 3000);
    add("g", 'G', 512);
}

static void moves(int off)
{
    char text[100];
    int early;

    what = "a read and a move";
    neighbours(512);
    early = meet(off, 1, 1, read_held, move_rival);
    snprintf(text, sizeof(text), "the read of f got %ld bytes '%c'", told->a, (int)told->b);
    verdict(off, early, told->b != 'F', text);
}

static void cut_rival(void)
{
    must("truncate", truncate(in("f"), 0));
    add("g", 'G', 1024);
}

static void cuts(int off)
{
    char text[100];
    int early;

    what = "a read and a truncation";
    neighbours(4000);
    early = meet(off, 1, 1, read_held, cut_rival);
    snprintf(text, sizeof(text), "the read of f got %ld bytes '%c'", told->a,
             told->a > 0 ? (int)told->b : '-');
    verdict(off, early, told->a > 0 && told->b != 'F', text);
}

static void look_held(void)
{
    char b = '-';
    int fd = open(in("f"), O_RDONLY);

    told->a = fd < 0 ? errno : 0;
    if (fd >= 0) {
        (void)!read(fd, &b, 1);
    }
    told->b = b;
    told->ready = (int)lseek(fd, 0, SEEK_END);
}

static void grow_rival(void)
{
    add("f", 'F', 3000);
}

static void look(int off)
{
    char text[100];
    int early;

    what = "a lookup and a move";
    neighbours(512);
    early = meet(off, 2, 2, look_held, grow_rival);
    snprintf(text, sizeof(text), "f has %d bytes of 512 or 3512 '%c'", told->ready, (int)told->b);
    verdict(off, early, told->b != 'F' || (told->ready != 512 && told->ready != 3512), text);
}

static void put_held(void)
{
    int fd = open(in("f"), O_RDONLY);

    told->a = answer(close(fd));
}

static void stat_rival(void)
{
    struct stat st;

    told->b = answer(stat(in("f"), &st));
}

static void put(int off)
{
    char text[100];
    int early;

    what = "the last put and a lookup";
    neighbours(512);
    early = meet(off, 3, 1, put_held, stat_rival);
    snprintf(text, sizeof(text), "%ld times a record was found going or gone", told->c);
    verdict(off, early, told->c != 0, text);
}

static void dir_held(void)
{
    int fd = open(in("d"), O_RDONLY | O_DIRECTORY);

    told->a = fd < 0 ? errno : 0;
    while (!told->done) {
        ms(1);
    }
}

static void rmdir_rival(void)
{
    told->b = answer(rmdir(in("d")));
}

static void opened(int off)
{
    char text[100];
    int early;

    what = "an open and an rmdir";
    clean();
    must("mkdir", mkdir(in("d"), 0755));
    early = meet(off, 4, 1, dir_held, rmdir_rival);
    snprintf(text, sizeof(text), "the open: %s, the rmdir: %s", strerror((int)told->a),
             strerror((int)told->b));
    verdict(off, early, told->a == 0 && told->b == 0, text);
}

static void append_held(void)
{
    add("f", 'a', 700); /* in two pieces */
}

static void append_rival(void)
{
    add("f", 'b', 700);
}

static void append(int off)
{
    char text[100];
    struct stat st;
    int early;

    what = "two appends";
    clean();
    add("f", 'F', 0);
    early = meet(off, 5, 1, append_held, append_rival);
    must("stat", stat(in("f"), &st));
    snprintf(text, sizeof(text), "the file has %ld bytes of 1400", (long)st.st_size);
    verdict(off, early, st.st_size != 1400, text);
}

static void times_held(void)
{
    struct timespec t[2];

    t[0].tv_sec = t[1].tv_sec = 5000;
    t[0].tv_nsec = t[1].tv_nsec = 0;
    told->a = answer(utimensat(AT_FDCWD, in("f"), t, 0));
}

static void times_rival(void)
{
    struct stat st;

    must("stat", stat(in("f"), &st));
    told->b = (st.st_atim.tv_sec == 5000) + (st.st_mtim.tv_sec == 5000);
}

static void times(int off)
{
    char text[100];
    int early;

    what = "a change of both times and a stat";
    neighbours(512);
    early = meet(off, 6, 1, times_held, times_rival);
    snprintf(text, sizeof(text), "the stat saw %ld of the 2 new times", told->b);
    verdict(off, early, told->b == 1, text);
}

static void rename_held(void)
{
    told->a = answer(rename(in("f"), in("o")));
}

static void list_rival(void)
{
    DIR *d = opendir(at);
    struct dirent *e;

    while ((e = readdir(d)) != NULL) {
        told->b += strcmp(e->d_name, "f") == 0 || strcmp(e->d_name, "o") == 0;
        told->ready += strcmp(e->d_name, "o") == 0 ? 10 : 0;
    }
    closedir(d);
}

static void names(int off)
{
    char text[100];
    int early;

    what = "a rename over a name and a listing";
    neighbours(512);
    add("o", 'O', 512);
    early = meet(off, 7, 1, rename_held, list_rival);
    snprintf(text, sizeof(text), "the listing has %s", told->ready > 1 ? "o" : "no o");
    verdict(off, early, told->ready <= 1, text);
}

/* The free bytes and the bytes of `g`, which a merge with an old length loses. */
static void reap_held(void)
{
    int fd = open(in("f"), O_RDWR);

    must("unlink", unlink(in("f")));
    told->a = answer(close(fd));
}

static void make_rival(void)
{
    add("g", 'G', 700);
}

static void reap(int off)
{
    char text[100], b = '-';
    int early, fd;

    what = "a last put that frees and a creation";
    clean();
    add("f", 'F', 512);
    early = meet(off, 8, 1, reap_held, make_rival);
    fd = open(in("g"), O_RDONLY);
    snprintf(text, sizeof(text), "g: %s", fd < 0 ? strerror(errno) : "there");
    if (fd >= 0) {
        (void)!read(fd, &b, 1);
        close(fd);
    }
    verdict(off, early, b != 'G', text);
}

static void second_rival(void)
{
    int fd = open(in("f"), O_RDONLY);

    told->b = fd;
    told->done = 1;
    while (!told->over) { /* the first record is in use until the end */
        ms(1);
    }
}

static void twice(int off)
{
    char text[100];
    int early;

    what = "two first lookups of a node";
    neighbours(512);
    early = meet(off, 9, 1, look_held, second_rival);
    snprintf(text, sizeof(text), "%ld nodes had a second record", told->c);
    verdict(off, early, told->c != 0, text);
}

static void unlink_held(void)
{
    told->a = answer(unlink(in("f")));
}

static int left = -1; /* the descriptor of f that the rival has alone */

static void close_rival(void)
{
    told->b = answer(close(left));
}

static void inside(void)
{
    struct statvfs was, now;
    char text[100];
    pid_t keeper;
    int early, st;

    what = "an unlink and the last close";
    clean();
    statvfs(at, &was);
    add("f", 'F', 8000);
    fflush(stdout);
    keeper = fork();
    if (keeper == 0) {
        left = open(in("f"), O_RDONLY);
        early = meet(0, 10, 1, unlink_held, close_rival);
        _exit(early < 0 ? 100 : early);
    }
    waitpid(keeper, &st, 0);
    early = WEXITSTATUS(st) == 100 ? -1 : WEXITSTATUS(st);
    statvfs(at, &now);
    snprintf(text, sizeof(text), "the unlink: %s, %ld KiB not given back",
             strerror((int)told->a), (long)was.f_bfree - (long)now.f_bfree);
    verdict(0, early, told->a != 0 || was.f_bfree != now.f_bfree, text);
}

/* ---- the page cache ---- */

#define WORDS (256 * 1024 / 8)
static int big;          /* the file of words */
static unsigned base;    /* where it begins in the root's region */
static unsigned page_no; /* the next page of the region no race has used */

static unsigned long long word(unsigned i)
{
    return 0xB16B00B500000000ull | i;
}

/* Whether the eight bytes at `off` of the region are the word of their place;
 * from the file. */
static int whole(unsigned off)
{
    unsigned long long w = 0;
    int fd = open("/tmp/words", O_RDONLY);
    int right = pread(fd, &w, 8, off - base) == 8 && w == word((off - base) / 8);

    close(fd);
    return right;
}

/* The words' file, and where it lies: a scan of the raw partition. */
static void words(void)
{
    static unsigned long long b[8192];
    unsigned i, n;
    int raw;

    big = open("/tmp/words", O_CREAT | O_RDWR, 0644);
    for (i = 0; i < WORDS; i += 8192) {
        for (n = 0; n < 8192; n++) {
            b[n] = word(i + n);
        }
        must("write the words", write(big, b, sizeof(b)));
    }
    must("fsync", fsync(big));
    raw = open("/dev/disk1p1", O_RDONLY);
    for (i = 0; !base && read(raw, b, sizeof(b)) == (ssize_t)sizeof(b); i += sizeof(b)) {
        unsigned char *p = (unsigned char *)b;

        for (n = 0; !base && n + 24 < sizeof(b); n++) {
            unsigned long long w[2];

            memcpy(w, p + n, 16);
            if ((w[0] >> 32) == 0xB16B00B5u && w[1] == w[0] + 1) {
                base = i + n - (unsigned)w[0] * 8;
            }
        }
    }
    close(raw);
    page_no = base / 4096 + 2;
    printf("races: the words begin at %u of the region\n", base);
}

/* The first word of the region's page `n`, and its offset there. */
static unsigned word_of(unsigned n)
{
    return base + (n * 4096 - base + 7) / 8 * 8;
}

static unsigned pg;

static void fill_held(void)
{
    told->a = whole(word_of(pg));
}

static void fill_rival(void)
{
    told->b = whole(word_of(pg) + 512);
}

static void filled(int off)
{
    char text[100];
    int early;

    what = "two readers of a page not there";
    pg = page_no++;
    ctl(7, 0, 0, 0);
    ctl(6, 0, 0, 0);
    whole(word_of(page_no + 20));
    early = meet(off, 11, 1, fill_held, fill_rival);
    snprintf(text, sizeof(text), "the words read are %s and %s", told->a ? "right" : "WRONG",
             told->b ? "right" : "WRONG");
    verdict(off, early, !told->a || !told->b, text);
}

static void sync_held(void)
{
    told->a = ctl(7, 0, 0, 0);
}

static void store_rival(void)
{
    must("store", pwrite(big, "NEWWORDS", 8, word_of(pg) - base));
}

static void marked(int off)
{
    char text[100], b[9] = "";
    int early;

    what = "a store and a page's write";
    pg = page_no++;
    ctl(7, 0, 0, 0);
    must("store", ctl(8, (int)word_of(pg), 0, 0)); /* the page alone is dirty */
    early = meet(off, 13, 1, sync_held, store_rival);
    ctl(6, 0, 0, 0);
    must("read", pread(big, b, 8, word_of(pg) - base));
    snprintf(text, sizeof(text), "the page read again has %s", b);
    verdict(off, early, strcmp(b, "NEWWORDS") != 0, text);
}

static void edge_held(void)
{
    told->a = ctl(8, (int)(pg * 4096 + 4092), 0, 0);
}

static void evict_rival(void)
{
    unsigned i;

    ctl(6, 0, 0, 0);
    for (i = 0; i < 16; i++) {
        whole(word_of(page_no + 1 + i));
    }
}

static void held_page(int off)
{
    char text[100], b[9] = "";
    int early;

    what = "a store of two pages and an eviction";
    pg = page_no;
    page_no += 2;
    ctl(7, 0, 0, 0);
    ctl(6, 0, 0, 0);
    early = meet(off, 11, 2, edge_held, evict_rival);
    ctl(7, 0, 0, 0);
    ctl(6, 0, 0, 0);
    must("read", pread(big, b, 8, pg * 4096 + 4092 - base));
    snprintf(text, sizeof(text), "%d of the 8 bytes are there",
             (memcmp(b, "ZZZZ", 4) == 0) * 4 + (memcmp(b + 4, "ZZZZ", 4) == 0) * 4);
    verdict(off, early, strcmp(b, "ZZZZZZZZ") != 0, text);
}

static void fsync_rival(void)
{
    told->b = answer(fsync(open("/tmp/words", O_RDONLY)));
}

static void flight(int off)
{
    char text[100];
    int early;

    what = "an fsync and a write in flight";
    pg = page_no++;
    ctl(7, 0, 0, 0);
    must("store", pwrite(big, "INFLIGHT", 8, word_of(pg) - base));
    early = meet(off, 12, 1, sync_held, fsync_rival);
    snprintf(text, sizeof(text), "the fsync ended %s the write did", early ? "before" : "after");
    verdict(off, early, early, text);
}

/* Each race of KRFFS once without its protection and once with it. */
static void both(void (*race)(int), int off)
{
    race(off);
    race(0);
}

int main(void)
{
    static const char *const places[] = {"/t", "/v"};
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    told = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    what = "setup";
    mkdir("/t", 0755);
    mkdir("/v", 0755);
    must("mount", mount("/dev/disk0", "/v", "krffs", 0, ""));
    for (i = 0; i < 2; i++) {
        at = places[i];
        both(moves, MOVES);
        both(cuts, MOVES);
        both(look, LOOK);
        both(put, LAST);
        both(opened, OPEN);
        both(append, WRITE);
        both(times, ATTRS);
        both(names, NAMES);
        both(twice, TWICE);
        inside();
    }
    at = "/t";
    words();
    both(filled, FILL);
    both(marked, MARK);
    both(held_page, HOLD);
    both(flight, FLIGHT);
    for (i = 0; i < 2; i++) {
        at = places[1 - i];
        reap(0);
    }
    for (i = 0; i < 2; i++) {
        at = places[1 - i];
        reap(REAP);
    }
    printf("races: %d runs, %d unmet, %d wrong without the protection, %d wrong with it, %d calls "
           "failed\n",
           met, unmet, faults[1], faults[0], told->bad);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}

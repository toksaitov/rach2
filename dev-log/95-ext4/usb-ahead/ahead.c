/*
 * ahead.c: process 1 of the runs of run.py, on a volume of ext2 on a USB disk
 * whose file /big has the number of each page in its first and its last word.
 * Two readers go through the file by a mapping, so that its windows are read
 * ahead, while the disk stalls, fails, falls silent, refuses a read or is
 * pulled. Then the pages are read again, the volume is unmounted, and after a
 * pull the next stick is read whole. With `case=gone` nothing waits for the
 * windows but the unmount.
 */
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG      4096
#define WORDS   (PG / sizeof(unsigned))
#define READERS 2
#define F       "/data/big"

/* What one reader met. */
struct tally {
    unsigned refused, wrong, right;
};

static struct tally *tally; /* shared with the readers, one for each */
static unsigned long pages;
static sigjmp_buf back;

static void refused(int sig)
{
    siglongjmp(back, sig);
}

static void off(void)
{
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}

static void say(const char *what)
{
    printf("ahead: %s\n", what);
    fflush(stdout);
}

/** Read the pages from `from` to before `to` of `fd` by a mapping, and stop at
 * the `most`th one that is refused. */
static void walk(int fd, unsigned long from, unsigned long to, struct tally *t, unsigned most)
{
    static volatile unsigned long k;
    volatile unsigned *p = mmap(NULL, pages * PG, PROT_READ, MAP_SHARED, fd, 0);

    if (p == MAP_FAILED) {
        perror("ahead: mmap");
        exit(1);
    }
    signal(SIGBUS, refused);
    for (k = from; k < to; k++) {
        if (sigsetjmp(back, 1)) {
            if (++t->refused >= most) {
                break;
            }
            continue;
        }
        if (p[k * WORDS] != k || p[k * WORDS + WORDS - 1] != k) {
            t->wrong++;
        } else {
            t->right++;
        }
    }
}

/** Have the readers go through the file, and return how many pages were
 * refused or wrong. */
static int by_mapping(const char *what, unsigned most)
{
    struct tally all = {0, 0, 0};
    struct stat s;
    int i, status, fd = open(F, O_RDONLY);

    if (fd < 0 || fstat(fd, &s) != 0) {
        perror("ahead: " F);
        return 1;
    }
    pages = (unsigned long)s.st_size / PG;
    memset(tally, 0, READERS * sizeof(*tally));
    for (i = 0; i < READERS; i++) {
        if (fork() == 0) {
            walk(fd, pages / READERS * i, pages / READERS * (i + 1), &tally[i], most);
            _exit(0);
        }
    }
    for (i = 0; i < READERS; i++) {
        if (wait(&status) < 0 || status != 0) {
            printf("ahead: a reader ended with %x\n", status);
            all.wrong++;
        }
    }
    for (i = 0; i < READERS; i++) {
        all.refused += tally[i].refused;
        all.wrong += tally[i].wrong;
        all.right += tally[i].right;
    }
    close(fd);
    printf("ahead: %s: %u pages read, %u refused, %u wrong\n", what, all.right, all.refused,
           all.wrong);
    fflush(stdout);
    return (int)(all.refused + all.wrong);
}

/** The same by read(2), one page a call. */
static int by_call(void)
{
    static unsigned page[WORDS];
    unsigned bad = 0;
    unsigned long k;
    int fd = open(F, O_RDONLY);

    for (k = 0; k < pages; k++) {
        if (pread(fd, page, PG, (off_t)k * PG) != PG || page[0] != k || page[WORDS - 1] != k) {
            bad++;
        }
    }
    close(fd);
    printf("ahead: read(2): %u refused or wrong\n", bad);
    fflush(stdout);
    return (int)bad;
}

static void mounted(void)
{
    int i;

    for (i = 0; i < 100; i++) {
        if (mount("/dev/disk0", "/data", "ext2", MS_RDONLY, NULL) == 0) {
            return;
        }
        usleep(100000);
    }
    perror("ahead: mount");
    off();
}

static int unmounted(void)
{
    if (umount("/data") != 0) {
        perror("ahead: umount");
        return 1;
    }
    say("unmounted");
    return 0;
}

/** Ask for eight windows over the file and wait for none. */
static void ask(void)
{
    struct stat s;
    int i, fd = open(F, O_RDONLY);

    fstat(fd, &s);
    for (i = 0; i < 8; i++) {
        posix_fadvise(fd, s.st_size / 8 * i, 64 * PG, POSIX_FADV_WILLNEED);
    }
    close(fd);
}

int main(void)
{
    char line[1024] = "";
    int bad = 0, fd = open("/proc/cmdline", O_RDONLY), pull, gone;

    (void)!read(fd, line, sizeof(line) - 1);
    close(fd);
    pull = strstr(line, "case=pull") != NULL;
    gone = strstr(line, "case=gone") != NULL;
    tally = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mounted();
    say("reading");
    if (gone) {
        ask();
    } else if (pull) {
        by_mapping("mapping", 64);
    } else {
        bad = by_mapping("mapping", ~0u);
        bad += by_call();
        bad += by_mapping("mapping again", ~0u);
    }
    bad += unmounted();
    if (pull || gone) {
        say("plug");
        sleep(1);
        mounted();
        bad += by_mapping("the next stick", ~0u);
        bad += by_call();
        bad += unmounted();
    }
    say(bad ? "RESULT bad" : "RESULT good");
    off();
    return 0;
}

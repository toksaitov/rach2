/*
 * linkfd: an unprivileged process links what a descriptor of its own is open on
 * (linkat with AT_EMPTY_PATH) while a thread of it puts, at the same number,
 * now that file and now one that another process opened and only handed over,
 * which linkat must refuse. Counts the links to the second. Run as init; powers
 * off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define AT 50

static int own, handed;
static volatile int over;

static void *swap(void *arg)
{
    (void)arg;
    while (!over) {
        dup2(own, AT);
        dup2(handed, AT);
    }
    return NULL;
}

static const char *answer(int rc)
{
    return rc == 0 ? "0" : strerror(errno);
}

/* Link for `s` seconds with `flags` beside the thread, and count. */
static void load(const char *how, int flags, int s)
{
    struct stat st, theirs;
    long calls = 0, links = 0, wrong = 0, refused = 0, other = 0;
    time_t end = time(NULL) + s;
    pthread_t t;

    fstat(handed, &theirs);
    over = 0;
    dup2(own, AT);
    pthread_create(&t, NULL, swap, NULL);
    while (time(NULL) < end) {
        calls++;
        if (linkat(AT, "", AT_FDCWD, "/t/x", flags) == 0) {
            links++;
            wrong += stat("/t/x", &st) == 0 && st.st_ino == theirs.st_ino;
            unlink("/t/x");
        } else {
            refused += errno == ENOENT;
            other += errno != ENOENT;
        }
    }
    over = 1;
    pthread_join(t, NULL);
    printf("linkfd: %s: %s: %ld calls, %ld links, %ld refused, %ld other, %ld to the file handed over\n",
           how, wrong ? "WRONG" : "right", calls, links, refused, other, wrong);
}

int main(void)
{
    int st;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/t", 0755);
    if (mount("t", "/t", "tmpfs", 0, "mode=1777") != 0) {
        printf("linkfd: tmpfs: %s\n", strerror(errno));
    }
    handed = open("/t/theirs", O_CREAT | O_RDWR, 0644);
    fchown(handed, 1000, 1000);
    if (fork() == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0) {
            printf("linkfd: setuid: %s\n", strerror(errno));
        }
        own = open("/t/own", O_CREAT | O_RDWR, 0644);
        printf("linkfd: its own answers %s\n", answer(linkat(own, "", AT_FDCWD, "/t/a", AT_EMPTY_PATH)));
        printf("linkfd: the handed one %s\n",
               answer(linkat(handed, "", AT_FDCWD, "/t/b", AT_EMPTY_PATH)));
        load("without the big lock", AT_EMPTY_PATH, 5);
        load("under it", AT_EMPTY_PATH | AT_SYMLINK_FOLLOW, 5);
        _exit(0);
    }
    wait(&st);
    printf("linkfd: end %d\n", st);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}

/*
 * cardrace.c: a network card unbound from its driver and bound again while
 * three threads read its counts in /proc/net/dev and in its directory of /sys,
 * as a guest's init. cardhold.py gives the kernel's e1000 counts that take
 * 2 ms; the guest needs the card at 00:04.0.
 */
#define _GNU_SOURCE
#include "../last-places/crew.h"

#define CARD "0000:00:04.0"

static volatile int over;

/* A write of the card's name to the file `what` of its driver: 0 or the error. */
static int driver(const char *what)
{
    char path[80];
    int fd, rc;
    snprintf(path, sizeof(path), "/sys/bus/pci/drivers/e1000/%s", what);
    if ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0) return errno;
    rc = write(fd, CARD, strlen(CARD)) == (ssize_t)strlen(CARD) ? 0 : errno;
    close(fd);
    return rc;
}

/* Thread 0 unbinds and binds the card `rounds` times; the others read. */
static void counts_thread(int me)
{
    char text[2048];
    int i, rc;
    pin(me % 4);
    if (me == 0) {
        for (i = 0; i < rounds; i++) {
            usleep(i % 7 * 500);
            if ((rc = driver("unbind")) != 0) bad("unbind", rc, i);
            if ((rc = driver("bind")) != 0) bad("bind", rc, i);
        }
        over = 1;
        return;
    }
    while (!over) {
        if (me == 3) {
            if (slurp("/sys/class/net/eth0/statistics/multicast", text, sizeof(text)) < 2) bad("a count", me, 0);
        } else if (slurp("/proc/net/dev", text, sizeof(text)) < 100 || !strstr(text, "eth0:")) {
            bad("the table", me, 0);
        }
        __sync_fetch_and_add(&sh->at[0], 1);
    }
}

static void counts(void)
{
    over = 0;
    crew(counts_thread);
    printf("cardrace: %ld reads\n", sh->at[0]);
}

static const struct row rows[] = {{"counts", counts}};
int main(void) { return crew_main("cardrace", rows, 1); }

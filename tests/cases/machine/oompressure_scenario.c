/* Judge the guest's SSH session and match its victim to the kernel log. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lifecycle.h"

/** Match the PID reaped by the SSH workload to the kernel's line of its
 * kill, `memory: oom: killed pid N (COMM), reason R, K kib resident, ...,
 * oom_score_adj A`, with the 6 MiB it filled and its adjustment. */
static int match_victim(const char *console, long pid)
{
    char prefix[80];
    const char *line;
    unsigned long kib;
    int adjustment;

    snprintf(prefix, sizeof(prefix), "memory: oom: killed pid %ld (", pid);
    line = strstr(console, prefix);
    return line != NULL &&
           sscanf(line + strlen(prefix),
                  "%*[^)]), reason %*[^,], %lu kib resident, %*u kib swapped, %*u kib page "
                  "tables, oom_score_adj %d",
                  &kib, &adjustment) == 2 &&
           kib >= 6 * 1024u && adjustment == 950;
}

/** Run the fixture in QEMU. libetude-case stops the machine on every exit. */
int etude_scenario(struct etude_case *c)
{
    static const char *const ids[] = {"ssh-session", "victim-log", NULL};
    struct lc l;
    struct etude_case_machine *guest;
    uint64_t at = 0;
    char *console = NULL;
    const char *record;
    long pid = 0;

    lc_begin(&l, c, ids);
    if (lc_step(&l, "boot") && (guest = lc_boot(&l, "guest")) != NULL &&
        lc_wait(&l, guest, "oompressure: ready", &at, NULL) && lc_step(&l, "pressure") &&
        lc_wait(&l, guest, "oompressure: ssh status ", &at, NULL) &&
        lc_wait(&l, guest, "\n", &at, NULL)) {
        console = lc_console(&l, "guest", 0, at);
        lc_quit(&l, guest, NULL);
    }
    record = console != NULL ? strstr(console, "oompressure: victim ") : NULL;
    lc_assert(&l, "ssh-session",
              record != NULL && sscanf(record, "oompressure: victim %ld", &pid) == 1 &&
                  strstr(console, "OOMPRESSURE OK") != NULL &&
                  strstr(console, "oompressure: ssh status 0\r\n") != NULL,
              "the SSH command did not finish its pressure workload");
    lc_assert(&l, "victim-log", pid > 1 && match_victim(console, pid),
              "kernel did not name the victim and its resident size");
    free(console);
    return lc_finish(&l);
}

/* Judge the memory pressure workload on a machine of its own. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lifecycle.h"

struct result {
    int workload, victim, cleanup;
};

/** Read and report each workload record as it arrives, marking progress
 * once a worker has finished a growth or a readback. */
static void records(struct lc *l, struct etude_case_machine *guest, struct result *r)
{
    static const char prefix[] = "memory-pressure: ";
    uint64_t at = 0, from;
    char *line, *record;
    unsigned done;
    int status;

    while (lc_wait(l, guest, prefix, &at, NULL)) {
        from = at - (sizeof(prefix) - 1);
        if (!lc_wait(l, guest, "\n", &at, NULL)) {
            return;
        }
        line = lc_console(l, "guest", from, at);
        if (line == NULL) {
            return;
        }
        printf("%s", line);
        fflush(stdout);
        record = line + sizeof(prefix) - 1;
        if (sscanf(record, "done %u", &done) == 1) {
            etude_progress(l->c, "operation", done);
        }
        if (strncmp(record, "workload ok", 11) == 0) {
            r->workload = 1;
        }
        if (strncmp(record, "victim ", 7) == 0) {
            r->victim = 1;
        }
        if (sscanf(record, "status %d", &status) == 1) {
            r->cleanup = status == 0;
            free(line);
            return;
        }
        free(line);
    }
}

/** Boot the guest and read its whole result. The library stops QEMU on
 * every exit and keeps the console on failure. */
int etude_scenario(struct etude_case *c)
{
    static const char *const ids[] = {"workload", "victim", "cleanup", NULL};
    struct lc l;
    struct etude_case_machine *guest;
    struct result r = {0, 0, 0};

    lc_begin(&l, c, ids);
    if (lc_step(&l, "boot") && (guest = lc_boot(&l, "guest")) != NULL && lc_step(&l, "pressure")) {
        records(&l, guest, &r);
        lc_quit(&l, guest, NULL);
    }
    lc_assert(&l, "workload", r.workload, "the working sets, SSH logins or swap readback failed");
    lc_assert(&l, "victim", r.victim, "the largest working set did not die of SIGKILL");
    lc_assert(&l, "cleanup", r.cleanup, "the workload or guest cleanup returned an error");
    return lc_finish(&l);
}

/* Boot the cgroup2 check as process 1 and judge its lines and its power-off. */

#include <stdio.h>

#include "lifecycle.h"

/**
 * Wait for `text`, the line that ends a part of the check, and report
 * assertion `id` by it. A check that fails names what failed on a line of its
 * own and powers the machine off, which ends the wait; that line is then the
 * assertion's detail.
 */
static void part(struct lc *l, struct etude_case_machine *m, const char *id, const char *text,
                 uint64_t *at)
{
    char why[160] = "";
    int held;

    if (!lc_ok(l))
        return;
    held = lc_wait(l, m, text, at, NULL);
    if (!held)
        lc_text(l, "guest.1.console", "CGROUP2 FAIL: ", 0, why, sizeof(why));
    lc_assert(l, id, held, why[0] != '\0' ? why : "the machine ended before this part did");
}

/** Run the check in QEMU. libetude-case stops the machine on every exit. */
int etude_scenario(struct etude_case *c)
{
    static const char *const ids[] = {"membership", "delegation", "kill", "power-off", NULL};
    struct etude_termination end;
    struct etude_case_machine *guest;
    struct lc l;
    uint64_t at = 0;

    lc_begin(&l, c, ids);
    if (lc_step(&l, "boot") && (guest = lc_boot(&l, "guest")) != NULL && lc_step(&l, "check")) {
        part(&l, guest, "membership", "cgroup2: membership and manager restart passed", &at);
        part(&l, guest, "delegation", "cgroup2: delegation passed", &at);
        part(&l, guest, "kill", "CGROUP2 OK", &at);
        if (lc_ok(&l) && lc_end(&l, guest, &end))
            lc_assert(&l, "power-off", end.end == ETUDE_END_SHUTDOWN,
                      "the machine did not power off");
    }
    return lc_finish(&l);
}

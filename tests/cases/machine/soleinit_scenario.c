/*
 * soleinit_scenario.c: judge a check that is process 1 of a RAM root and the
 * only program there, as the cgroup2 and devbpf cases have one
 * (tests/cases/machine.cgroup2.json, tests/cases/machine.devbpf.json).
 *
 * Such a check prints a line as each of its parts passes and powers the
 * machine off after the last. One that fails names what failed on a line of
 * its own and powers the machine off at once.
 */
#include <stdio.h>
#include <string.h>

#include "lifecycle.h"

#define MAX_PARTS 7

/* A case: the start of the line that names a failure, and its parts in
 * order, each an assertion and the line that its pass prints. */
static const struct sole {
    const char *id, *failed;
    struct {
        const char *id, *line;
    } parts[MAX_PARTS];
} soles[] = {
    {"machine.cgroup2.hierarchy",
     "CGROUP2 FAIL: ",
     {{"membership", "cgroup2: membership and manager restart passed"},
      {"delegation", "cgroup2: delegation passed"},
      {"kill", "CGROUP2 OK"}}},
    {"machine.devbpf.devices",
     "DEVBPF FAIL: ",
     {{"refusals", "devbpf: checker refusals passed"},
      {"maps", "devbpf: maps passed"},
      {"packets", "devbpf: packets passed"},
      {"rule", "devbpf: rule passed"},
      {"replacement", "devbpf: replacement passed"},
      {"child", "devbpf: child passed"},
      {"detach", "DEVBPF OK"}}},
};

/** Wait for part `i` of `s` in the console past `*at` and report its
 * assertion, whose detail is the check's own line when it failed. */
static void part(struct lc *l, struct etude_case_machine *m, const struct sole *s, size_t i,
                 uint64_t *at)
{
    char why[160] = "";
    int held;

    if (!lc_ok(l))
        return;
    held = lc_wait(l, m, s->parts[i].line, at, NULL);
    if (!held)
        lc_text(l, "guest.1.console", s->failed, 0, why, sizeof(why));
    lc_assert(l, s->parts[i].id, held,
              why[0] != '\0' ? why : "the machine ended before this part did");
}

/** Run the case's check in QEMU. libetude-case stops the machine on every
 * exit. */
int etude_scenario(struct etude_case *c)
{
    const char *ids[MAX_PARTS + 2] = {NULL};
    const struct sole *s = soles;
    struct etude_termination end;
    struct etude_case_machine *guest;
    struct lc l;
    uint64_t at = 0;
    size_t i, n = 0;

    while (strcmp(s->id, etude_case_id(c)) != 0)
        if (++s == soles + sizeof(soles) / sizeof(soles[0])) {
            fprintf(stderr, "soleinit_scenario: %s: no such case\n", etude_case_id(c));
            return 2;
        }
    while (n < MAX_PARTS && s->parts[n].id != NULL) {
        ids[n] = s->parts[n].id;
        n++;
    }
    ids[n] = "power-off";
    lc_begin(&l, c, ids);
    if (lc_step(&l, "boot") && (guest = lc_boot(&l, "guest")) != NULL && lc_step(&l, "check")) {
        for (i = 0; i < n; i++)
            part(&l, guest, s, i, &at);
        if (lc_ok(&l) && lc_end(&l, guest, &end))
            lc_assert(&l, "power-off", end.end == ETUDE_END_SHUTDOWN,
                      "the machine did not power off");
    }
    return lc_finish(&l);
}

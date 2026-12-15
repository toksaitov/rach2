/*
 * steam_scenario.c: the scenario of tests/cases/machine.steam.json, Valve's
 * Steam started through rach2-steam in the Xfce session. The guest probe,
 * tests/graphics/steam.py, runs the case's rows in the guest with zoom.py
 * beside it; the scenario follows them as the case's steps and judges the
 * result each reports.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netcase.h"

/* The guest paths of the probe, of the Zoom probe whose session and
 * compositor it uses, of the directory where it keeps its screen captures,
 * and of their archive. */
#define PROBE    "/tmp/steam.py"
#define HELPER   "/tmp/zoom.py"
#define CAPTURES "/tmp/steam-probe"
#define ARCHIVE  "/tmp/steam-probe.tar"

/* The probe's command, and its rows in their order, each a step and an
 * assertion of the manifest. */
static const char *const probe_argv[] = {"/usr/bin/python3", PROBE, "start", NULL};
static const char *const probe_rows[] = {"session", "nodata", "space",  "update",
                                         "restart", "moved",  "faults", NULL};

/** Boot machine `steam` into `b`, log in as root and open the guest command
 * channel, as step `boot`. */
static void booted(struct net_case *u, struct net_boot *b)
{
    char password[128];

    net_secret(u, "demo-password", password, sizeof(password));
    if (net_step(u, "boot") == ETUDE_OK)
        net_boot(b, u, "steam", 1, NULL);
    net_seen(b, "ext2: root: /dev/disk0p1");
    net_seen(b, "rach2 login");
    if (net_login(b, "root", password, "# ") == ETUDE_OK && etude_guest_open(b->m) != ETUDE_OK)
        net_fail(u, "the guest command channel did not open");
}

/**
 * Run the probe, begin each row's step as the probe reaches it, and report
 * each row's assertion by its result line. The probe prints `steam: done:
 * ROW` when a row has ended, held or not, and goes on to the next, so a row
 * that fails leaves the later ones judged on their own.
 */
static void rows(struct net_case *u, struct net_boot *b)
{
    struct etude_guest_result result;
    struct net_run r;
    char text[96], reason[400];
    const char *path, *failed;
    size_t from = 0;
    unsigned i;
    int started = 0, held;

    memset(&r, 0, sizeof(r));
    for (i = 0; probe_rows[i] != NULL && net_step(u, probe_rows[i]) == ETUDE_OK; i++) {
        if (!started) {
            started = etude_guest_start(b->m, probe_argv, NULL, NULL) == ETUDE_OK;
            if (!started) {
                net_fail(u, "the probe did not start");
                break;
            }
        }
        snprintf(text, sizeof(text), "steam: done: %s\n", probe_rows[i]);
        if (etude_guest_output_wait_from(b->m, text, &from) != ETUDE_OK) {
            net_fail(u, "the probe ended before its row %s did", probe_rows[i]);
            break;
        }
    }
    if (started && etude_guest_finish(b->m, !net_ok(u), "probe", &result) == ETUDE_OK) {
        path = etude_evidence(u->c, "probe");
        r.end = result.termination;
        r.out = net_file(path != NULL ? path : "");
    }
    for (i = 0; probe_rows[i] != NULL; i++) {
        snprintf(text, sizeof(text), "steam: result: %s: ", probe_rows[i]);
        held = r.out != NULL && net_find(r.out, text) != NULL;
        snprintf(text, sizeof(text), "steam: failed: %s: ", probe_rows[i]);
        failed = r.out != NULL ? net_find(r.out, text) : NULL;
        net_assert(u, probe_rows[i], net_ok(u) && held, "%s; see probe and probe.err",
                   failed != NULL ? net_copy_line(failed, reason, sizeof(reason))
                                  : "the probe reported no result of the row");
    }
    net_run_free(&r);
}

/** Fetch the probe's screen captures as the evidence `captures.tar`, as step
 * `collect`. A probe that ended before its first capture left none. */
static void collect(struct net_case *u, struct net_boot *b)
{
    static const char *const pack[] = {
        "/bin/sh", "-c", "[ ! -d " CAPTURES " ] || tar -cf " ARCHIVE " -C " CAPTURES " .", NULL};
    static const char *const made[] = {"/bin/sh", "-c", "[ -f " ARCHIVE " ] && echo archive", NULL};
    struct net_run r;
    int have;

    if (net_step(u, "collect") != ETUDE_OK)
        return;
    net_guest(u, b->m, pack, NULL, NULL, "pack", &r);
    if (net_ok(u) && !net_exited0(&r))
        net_fail(u, "the probe's captures could not be packed; see pack.err");
    net_run_free(&r);
    net_guest(u, b->m, made, NULL, NULL, "packed", &r);
    have = net_ok(u) && r.out != NULL && strstr(r.out, "archive") != NULL;
    net_run_free(&r);
    if (have && etude_guest_get(b->m, ARCHIVE, "captures.tar") != ETUDE_OK)
        net_fail(u, "the probe's captures could not be fetched");
}

/**
 * Run the case: boot the root with Steam, put the probe and the Zoom probe
 * it uses in the guest, follow its rows and fetch its captures.
 */
int etude_scenario(struct etude_case *c)
{
    struct net_case u;
    struct net_boot b;

    net_case(&u, c);
    memset(&b, 0, sizeof(b));
    b.u = &u;
    booted(&u, &b);
    if (net_ok(&u) &&
        (etude_guest_put(b.m, etude_artifact(c, "zoom-probe"), HELPER, "0644") != ETUDE_OK ||
         etude_guest_put(b.m, etude_artifact(c, "steam-probe"), PROBE, "0755") != ETUDE_OK))
        net_fail(&u, "the probes did not reach the guest as %s and %s", HELPER, PROBE);
    rows(&u, &b);
    collect(&u, &b);
    return net_end(&u);
}

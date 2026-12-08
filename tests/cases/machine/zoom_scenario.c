/*
 * zoom_scenario.c: the scenarios of tests/cases/machine.zoom.json, Debian's
 * Zoom in the Xfce session, each case a boot of its own. The guest probe,
 * tests/graphics/zoom.py, runs a case's rows in the guest; the scenario
 * follows them as the case's steps and judges the result each reports.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netcase.h"

/* The guest paths of the probe, of the directory where it keeps its screen
 * captures, and of their archive. */
#define PROBE    "/tmp/zoom.py"
#define CAPTURES "/tmp/zoom-probe"
#define ARCHIVE  "/tmp/zoom-probe.tar"

/* One case of the family. */
struct zoom_case {
    const char *name;        /* the part of its identity after the last dot */
    const char *const *argv; /* the probe's command */
    const char *const *rows; /* the probe's rows in their order, each a step
                                and an assertion of the manifest, then NULL */
};

/** Boot machine `zoom` into `b`, log in as root and open the guest command
 * channel, as step `boot`. */
static void booted(struct net_case *u, struct net_boot *b)
{
    char password[128];

    net_secret(u, "demo-password", password, sizeof(password));
    if (net_step(u, "boot") == ETUDE_OK)
        net_boot(b, u, "zoom", 1, NULL);
    net_seen(b, "ext2: root: /dev/disk0p1");
    net_seen(b, "rach2 login");
    if (net_login(b, "root", password, "# ") == ETUDE_OK && etude_guest_open(b->m) != ETUDE_OK)
        net_fail(u, "the guest command channel did not open");
}

/**
 * Run the probe's command of `z`, begin each row's step as the probe reaches
 * it, and report each row's assertion by its result line. The probe prints
 * `zoom: done: ROW` when a row has ended, held or not, and goes on to the
 * next, so a row that fails leaves the later ones judged on their own.
 */
static void rows(struct net_case *u, struct net_boot *b, const struct zoom_case *z)
{
    struct etude_guest_result result;
    struct net_run r;
    char text[96], reason[400];
    const char *path, *failed;
    size_t from = 0;
    unsigned i;
    int started = 0, held;

    memset(&r, 0, sizeof(r));
    for (i = 0; z->rows[i] != NULL && net_step(u, z->rows[i]) == ETUDE_OK; i++) {
        if (!started) {
            started = etude_guest_start(b->m, z->argv, NULL, NULL) == ETUDE_OK;
            if (!started) {
                net_fail(u, "the probe did not start");
                break;
            }
        }
        snprintf(text, sizeof(text), "zoom: done: %s\n", z->rows[i]);
        if (etude_guest_output_wait_from(b->m, text, &from) != ETUDE_OK) {
            net_fail(u, "the probe ended before its row %s did", z->rows[i]);
            break;
        }
    }
    if (started && etude_guest_finish(b->m, !net_ok(u), "probe", &result) == ETUDE_OK) {
        path = etude_evidence(u->c, "probe");
        r.end = result.termination;
        r.out = net_file(path != NULL ? path : "");
    }
    for (i = 0; z->rows[i] != NULL; i++) {
        snprintf(text, sizeof(text), "zoom: result: %s: ", z->rows[i]);
        held = r.out != NULL && net_find(r.out, text) != NULL;
        snprintf(text, sizeof(text), "zoom: failed: %s: ", z->rows[i]);
        failed = r.out != NULL ? net_find(r.out, text) : NULL;
        net_assert(u, z->rows[i], net_ok(u) && held, "%s; see probe and probe.err",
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

/* The start case: Zoom left alone for five minutes before the click on its
 * Settings button. */
static const char *const start_argv[] = {"/usr/bin/python3", PROBE, "start", "300", NULL};
static const char *const start_rows[] = {"session", "window", "pulse",  "bus", "settings",
                                         "preview", "conf",   "faults", NULL};

/* The meeting case: Zoom's public test meeting, joined without an account,
 * and its test of the camera, the speaker and the microphone. */
static const char *const meeting_argv[] = {"/usr/bin/python3", PROBE, "meeting", NULL};
static const char *const meeting_rows[] = {"session", "join",   "selfview", "level",
                                           "leave",   "faults", NULL};

/* The family's cases. */
static const struct zoom_case cases[] = {
    {"start", start_argv, start_rows},
    {"meeting", meeting_argv, meeting_rows},
};

/**
 * Run the case of `c` by its name: boot the root with Zoom, put the probe in
 * the guest, follow its rows and fetch its captures.
 */
int etude_scenario(struct etude_case *c)
{
    struct net_case u;
    struct net_boot b;
    const char *id = etude_case_id(c), *dot = strrchr(id, '.');
    unsigned i;

    net_case(&u, c);
    memset(&b, 0, sizeof(b));
    b.u = &u;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (dot == NULL || strcmp(dot + 1, cases[i].name) != 0)
            continue;
        booted(&u, &b);
        if (net_ok(&u) &&
            etude_guest_put(b.m, etude_artifact(c, "zoom-probe"), PROBE, "0755") != ETUDE_OK)
            net_fail(&u, "the probe did not reach the guest as %s", PROBE);
        rows(&u, &b, &cases[i]);
        collect(&u, &b);
        return net_end(&u);
    }
    net_fail(&u, "no case %s", id);
    return net_end(&u);
}

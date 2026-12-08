/*
 * obs_scenario.c: the scenarios of tests/cases/machine.obs.json, OBS Studio
 * recording the screen and a tone in a desktop's session, each case a boot
 * of its own. The guest probe, tests/graphics/obs.py, runs the case's rows
 * in the guest, and the scenario opens the session's menu through QMP when
 * the probe asks; the same probe then judges the recording on the host.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netcase.h"

/* The guest paths of the probe's work directory, the probe, the pattern
 * client's sources, the recording and the archive of the probe's logs. */
#define WORK      "/tmp/obs-probe"
#define PROBE     WORK "/obs.py"
#define SOURCES   WORK "/screencast"
#define RECORDING WORK "/recording.mkv"
#define ARCHIVE   "/tmp/obs-probe.tar"

/*
 * The least frames whose step the judge must read in the 10 s recording,
 * and the least distinct steps among them: 90% of Debian's recording of the
 * same pattern, 302 frames and 299 steps, rounded up (dev-log/91-obs/91-1.md).
 */
#define LEAST_FRAMES "272"
#define LEAST_STEPS  "270"

/* What a person types in the session's menu: OBS's display name. */
#define OBS_NAME "OBS Studio"

/* A desktop of the family: its session and its menu key, as QMP's qcodes
 * pressed together. */
struct desktop {
    const char *name;
    const char *const *menu;
};

static const char *const super[] = {"meta_l", NULL};
static const char *const super_d[] = {"meta_l", "d", NULL};
static const struct desktop desktops[] = {
    {"xfce", super},
    {"sway", super_d},
};

/* The guest's rows, in the probe's order, each a step and an assertion. */
static const char *const guest_rows[] = {"session", "menu", "setup", "record", "restore", NULL};

/* The host's rows, each an assertion of the judge step. */
static const char *const host_rows[] = {"tracks", "marks", "steps", "tone", NULL};

/** Send QMP's `execute` with `arguments`, failing the case on an error. */
static void qmp(struct net_case *u, struct net_boot *b, const char *execute, const char *arguments)
{
    char *reply = NULL;

    if (net_ok(u) && etude_qmp(b->m, execute, arguments, &reply) != ETUDE_OK)
        net_fail(u, "QMP %s %s: %s", execute, arguments, reply != NULL ? reply : "no reply");
    free(reply);
}

/** Press the keys of `keys`, QMP's qcodes ended by NULL, together, and
 * release them. */
static void chord(struct net_case *u, struct net_boot *b, const char *const keys[])
{
    char arguments[256];
    size_t n;
    unsigned i;

    n = (size_t)snprintf(arguments, sizeof(arguments), "{\"keys\": [");
    for (i = 0; keys[i] != NULL && n < sizeof(arguments); i++)
        n += (size_t)snprintf(arguments + n, sizeof(arguments) - n,
                              "%s{\"type\": \"qcode\", \"data\": \"%s\"}", i ? ", " : "", keys[i]);
    if (n < sizeof(arguments))
        snprintf(arguments + n, sizeof(arguments) - n, "]}");
    qmp(u, b, "send-key", arguments);
}

/** Type `text`, of letters and spaces, on a US keyboard, and press Return. */
static void type(struct net_case *u, struct net_boot *b, const char *text)
{
    const char *keys[3];
    char letter[2];

    letter[1] = '\0';
    for (; *text != '\0' && net_ok(u); text++) {
        keys[2] = NULL;
        if (*text == ' ') {
            keys[0] = "spc";
            keys[1] = NULL;
        } else if (*text >= 'A' && *text <= 'Z') {
            letter[0] = (char)(*text - 'A' + 'a');
            keys[0] = "shift";
            keys[1] = letter;
        } else if (*text >= 'a' && *text <= 'z') {
            letter[0] = *text;
            keys[0] = letter;
            keys[1] = NULL;
        } else {
            net_fail(u, "the scenario cannot type '%c'", *text);
            return;
        }
        chord(u, b, keys);
    }
    keys[0] = "ret";
    keys[1] = NULL;
    chord(u, b, keys);
}

/** Open the menu of `d` by its key once the probe has seen the screen
 * settle, and type OBS's name and Return once the probe has seen the menu
 * show, reading the probe's output from `at`. */
static void menu(struct net_case *u, struct net_boot *b, const struct desktop *d, size_t at)
{
    chord(u, b, d->menu);
    if (net_ok(u) && etude_guest_output_wait_from(b->m, "obs: ready: type\n", &at) != ETUDE_OK) {
        net_fail(u, "the probe never saw the menu of %s show", d->name);
        return;
    }
    type(u, b, OBS_NAME);
}

/** Boot machine `obs` into `b`, log in as root, open the guest command
 * channel, and give the guest the probe and the pattern client's sources,
 * as step `boot`. */
static void booted(struct net_case *u, struct net_boot *b)
{
    static const char *const mkdir[] = {"/bin/mkdir", "-p", SOURCES, NULL};
    static const char *const unpack[] = {"/bin/tar",          "-C", SOURCES, "-xf",
                                         WORK "/pattern.tar", NULL};
    char password[128];
    struct net_run r;

    net_secret(u, "demo-password", password, sizeof(password));
    if (net_step(u, "boot") != ETUDE_OK)
        return;
    net_boot(b, u, "obs", 1, NULL);
    net_seen(b, "ext2: root: /dev/disk0p1");
    if (net_login(b, "root", password, "# ") == ETUDE_OK && etude_guest_open(b->m) != ETUDE_OK)
        net_fail(u, "the guest command channel did not open");
    net_guest(u, b->m, mkdir, NULL, NULL, "mkdir", &r);
    net_run_free(&r);
    if (net_ok(u) &&
        etude_guest_put(b->m, etude_artifact(u->c, "obs-probe"), PROBE, "0755") != ETUDE_OK)
        net_fail(u, "the probe did not reach the guest as %s", PROBE);
    if (net_ok(u) && etude_guest_put(b->m, etude_artifact(u->c, "pattern-sources"),
                                     WORK "/pattern.tar", "0644") != ETUDE_OK)
        net_fail(u, "the pattern client's sources did not reach the guest");
    net_guest(u, b->m, unpack, NULL, NULL, "unpack", &r);
    if (net_ok(u) && !net_exited0(&r))
        net_fail(u, "the pattern client's sources did not unpack; see unpack.err");
    net_run_free(&r);
}

/**
 * Report each row of `rows` by the result line of output `out`: `obs:
 * result: ROW: ` when it held, `obs: failed: ROW: REASON` when it did not.
 * `held` is false when the rows' run itself failed, which fails them all;
 * `evidence` names the output for the reader.
 */
static void judge_rows(struct net_case *u, const char *const rows[], const char *out, int held,
                       const char *evidence)
{
    char text[96], reason[400];
    const char *failed;
    int ok;
    unsigned i;

    for (i = 0; rows[i] != NULL; i++) {
        snprintf(text, sizeof(text), "obs: result: %s: ", rows[i]);
        ok = held && out != NULL && net_find(out, text) != NULL;
        snprintf(text, sizeof(text), "obs: failed: %s: ", rows[i]);
        failed = out != NULL ? net_find(out, text) : NULL;
        net_assert(u, rows[i], ok, "%s; see %s and %s.err",
                   failed != NULL ? net_copy_line(failed, reason, sizeof(reason))
                                  : "the probe reported no result of the row",
                   evidence, evidence);
    }
}

/**
 * Run the probe's rows for desktop `d`, begin each row's step as the probe
 * reaches it, open the menu when the probe asks, and give the probe's output,
 * which the caller frees, or NULL when it did not run to its end. The probe
 * prints `obs: done: ROW` when a row has ended, held or not, and restore
 * runs after a failed row as after a good one.
 */
static char *rows(struct net_case *u, struct net_boot *b, const struct desktop *d)
{
    const char *argv[] = {"/usr/bin/python3", "-I", PROBE, "run", d->name, NULL};
    struct etude_guest_result result;
    char text[96];
    const char *path;
    char *out = NULL;
    size_t from = 0;
    unsigned i;
    int started = 0;

    for (i = 0; guest_rows[i] != NULL && net_step(u, guest_rows[i]) == ETUDE_OK; i++) {
        if (!started) {
            started = etude_guest_start(b->m, argv, NULL, NULL) == ETUDE_OK;
            if (!started) {
                net_fail(u, "the probe did not start");
                break;
            }
        }
        if (strcmp(guest_rows[i], "menu") == 0) {
            size_t at = from;

            if (etude_guest_output_wait_from(b->m, "obs: ready: menu\n", &at) == ETUDE_OK)
                menu(u, b, d, at);
        }
        snprintf(text, sizeof(text), "obs: done: %s\n", guest_rows[i]);
        if (etude_guest_output_wait_from(b->m, text, &from) != ETUDE_OK) {
            net_fail(u, "the probe ended before its row %s did", guest_rows[i]);
            break;
        }
    }
    if (started && etude_guest_finish(b->m, !net_ok(u), "probe", &result) == ETUDE_OK) {
        path = etude_evidence(u->c, "probe");
        out = net_file(path != NULL ? path : "");
    }
    judge_rows(u, guest_rows, out, net_ok(u), "probe");
    return out;
}

/** Fetch the recording as evidence `recording.mkv` and the probe's logs, the
 * pattern client's, paplay's and OBS's, as `logs.tar`, as step `collect`;
 * give whether the recording came. */
static int collect(struct net_case *u, struct net_boot *b)
{
    static const char *const pack[] = {"/bin/sh", "-c",
                                       "cd " WORK " && set -- *.log && [ -e \"$1\" ] && "
                                       "tar -cf " ARCHIVE " \"$@\" && echo packed",
                                       NULL};
    static const char *const made[] = {"/bin/sh", "-c", "[ -f " RECORDING " ] && echo recording",
                                       NULL};
    struct net_run r;
    int have;

    if (net_step(u, "collect") != ETUDE_OK)
        return 0;
    net_guest(u, b->m, pack, NULL, NULL, "pack", &r);
    have = net_ok(u) && r.out != NULL && strstr(r.out, "packed") != NULL;
    net_run_free(&r);
    if (have && etude_guest_get(b->m, ARCHIVE, "logs.tar") != ETUDE_OK)
        net_fail(u, "the probe's logs could not be fetched");
    net_guest(u, b->m, made, NULL, NULL, "made", &r);
    have = net_ok(u) && r.out != NULL && strstr(r.out, "recording") != NULL;
    net_run_free(&r);
    if (have && etude_guest_get(b->m, RECORDING, "recording.mkv") != ETUDE_OK) {
        net_fail(u, "the recording could not be fetched");
        have = 0;
    }
    return have;
}

/**
 * Judge the recording on the host with the probe's judge, as step `judge`,
 * at the output's size the probe's session row gave in `out`.
 */
static void judge(struct net_case *u, const char *out, int have)
{
    char *argv[9], file[4096], width[16], height[16];
    const char *line = out != NULL ? net_find(out, "obs: result: session: ") : NULL;
    const char *size = line != NULL ? strstr(line, ", output ") : NULL;
    const char *path;
    unsigned w = 0, h = 0;
    struct net_run r;

    memset(&r, 0, sizeof(r));
    if (net_step(u, "judge") != ETUDE_OK)
        return;
    path = etude_evidence(u->c, "recording.mkv");
    if (have && path != NULL && strlen(path) < sizeof(file) && size != NULL &&
        sscanf(size, ", output %ux%u", &w, &h) == 2) {
        strcpy(file, path);
        snprintf(width, sizeof(width), "%u", w);
        snprintf(height, sizeof(height), "%u", h);
        argv[0] = "python3";
        argv[1] = (char *)etude_artifact(u->c, "obs-probe");
        argv[2] = "judge";
        argv[3] = file;
        argv[4] = width;
        argv[5] = height;
        argv[6] = LEAST_FRAMES;
        argv[7] = LEAST_STEPS;
        argv[8] = NULL;
        net_host(u, argv, "judge", &r);
    }
    judge_rows(u, host_rows, r.out, net_ok(u) && r.out != NULL, "judge");
    net_run_free(&r);
}

/**
 * Run the case of `c` by the desktop its name ends in: boot the root with
 * OBS, run the probe's rows in its session, fetch the recording and judge
 * it on the host.
 */
int etude_scenario(struct etude_case *c)
{
    struct net_case u;
    struct net_boot b;
    const char *id = etude_case_id(c), *dot = strrchr(id, '.');
    char *out;
    unsigned i;
    int have;

    net_case(&u, c);
    memset(&b, 0, sizeof(b));
    b.u = &u;
    for (i = 0; i < sizeof(desktops) / sizeof(desktops[0]); i++) {
        if (dot == NULL || strcmp(dot + 1, desktops[i].name) != 0)
            continue;
        booted(&u, &b);
        out = rows(&u, &b, &desktops[i]);
        have = collect(&u, &b);
        judge(&u, out, have);
        free(out);
        return net_end(&u);
    }
    net_fail(&u, "no case %s", id);
    return net_end(&u);
}

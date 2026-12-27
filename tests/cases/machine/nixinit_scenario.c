/*
 * nixinit_scenario.c: judge nix-init from the console of a machine whose
 * root image it is process 1 of (tests/cases/machine.nix-init.json).
 *
 * Each case boots a disk of tests/system/nixinit_disk.sh, which says what is
 * wrong with it. The generation on it prints lines that begin `gen-init: `,
 * so the console tells whether nix-init started it and what it found, and
 * lines that begin `gen-left: ` once it has left the root image.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lifecycle.h"

#define SAYS     "nix-init: "
#define PROGRESS "nix-init: starting "
#define ENOENT_  "No such file or directory"

/* The generation, and the store path that no disk has, of nixinit_disk.sh. */
#define GEN     "/nix/store/0123456789abcdfghijklmnpqrsvwxyz-nixos-system-check-1"
#define MISSING "/nix/store/abcdfghijklmnpqrsvwxyz0123456789-nixos-system-check-2"

/* A damaged disk's case, and the one fault nix-init must name. */
static const struct fault {
    const char *id, *said;
} faults[] = {
    {"machine.nix-init.no-record", "no record: /etc/rach2/generation: " ENOENT_},
    {"machine.nix-init.record-cut-short",
     "bad record: /etc/rach2/generation: no newline at its end"},
    {"machine.nix-init.no-store", "no store: /data/nix/store: " ENOENT_},
    {"machine.nix-init.no-generation", "no generation: " MISSING ": " ENOENT_},
    {"machine.nix-init.no-mount", "cannot mount: /data/home on /home: " ENOENT_},
    {"machine.nix-init.initrd-generation",
     "bad generation: " GEN ": built for an initrd, so its init is systemd"},
    {"machine.nix-init.no-interpreter", "cannot start: " GEN "/init: " ENOENT_},
};

/* A case whose generation leaves the root image, the end it asks for, and
 * whether the image and its volume stay mounted. */
static const struct leaving {
    const char *id;
    enum etude_end end;
    int busy;
} leavings[] = {
    {"machine.nix-init.left-restart", ETUDE_END_RESET, 0},
    {"machine.nix-init.left-off", ETUDE_END_SHUTDOWN, 0},
    {"machine.nix-init.left-busy", ETUDE_END_RESET, 1},
};

/**
 * Give the next line of `*text` in `line` of `size` bytes, without its end,
 * and move `*text` past it.
 *
 * @return 1, or 0 at the end of the text.
 */
static int next_line(const char **text, char *line, size_t size)
{
    size_t n = strcspn(*text, "\r\n");

    if (**text == '\0')
        return 0;
    snprintf(line, size, "%.*s", (int)n, *text);
    *text += n;
    *text += strspn(*text, "\r\n");
    return 1;
}

/** Say whether a whole line of `text` is `want`. */
static int has_line(const char *text, const char *want)
{
    char line[512];

    while (next_line(&text, line, sizeof(line)))
        if (strcmp(line, want) == 0)
            return 1;
    return 0;
}

/** Say whether the generation printed a mount at `point`. */
static int has_mount(const char *text, const char *point)
{
    char line[512], at[256];

    while (next_line(&text, line, sizeof(line)))
        if (sscanf(line, "gen-init: mount %*s %255s", at) == 1 && strcmp(at, point) == 0)
            return 1;
    return 0;
}

/**
 * Count the lines of `text` that begin with nix-init's name and are not its
 * progress, and copy the first of them into `first` of `size` bytes.
 */
static int faults_said(const char *text, char *first, size_t size)
{
    char line[512];
    int n = 0;

    first[0] = '\0';
    while (next_line(&text, line, sizeof(line))) {
        if (strncmp(line, SAYS, strlen(SAYS)) != 0 ||
            strncmp(line, PROGRESS, strlen(PROGRESS)) == 0)
            continue;
        if (n++ == 0)
            snprintf(first, size, "%s", line);
    }
    return n;
}

/**
 * Count the lines of `text` that are nix-init's progress, and copy into
 * `other` of `size` bytes the first of them that is not `want`, or nothing.
 */
static int progress_said(const char *text, const char *want, char *other, size_t size)
{
    char line[512];
    int n = 0;

    other[0] = '\0';
    while (next_line(&text, line, sizeof(line))) {
        if (strncmp(line, PROGRESS, strlen(PROGRESS)) != 0)
            continue;
        n++;
        if (other[0] == '\0' && strcmp(line, want) != 0)
            snprintf(other, size, "%s", line);
    }
    return n;
}

/** Judge the case whose generation must start. */
static void judge_started(struct lc *l, const char *text, const struct etude_termination *end)
{
    static const char *const points[] = {"/run", "/run/keys", "/nix", "/home"};
    char first[512], other[512], why[640];
    int faults, progress;
    size_t i;

    lc_assert(l, "process-1",
              has_line(text, "gen-init: pid 1") && has_line(text, "gen-init: args " GEN "/init"),
              "the generation did not say that it is process 1 at its own path");
    for (i = 0; i < sizeof(points) / sizeof(points[0]) && has_mount(text, points[i]); i++)
        ;
    snprintf(why, sizeof(why), "%s is not mounted",
             i < sizeof(points) / sizeof(points[0]) ? points[i] : "");
    lc_assert(l, "mounts", i == sizeof(points) / sizeof(points[0]), why);
    lc_assert(l, "homes", has_line(text, "gen-init: home alice"),
              "the data partition's home is not in /home");
    faults = faults_said(text, first, sizeof(first));
    progress = progress_said(text, PROGRESS GEN "/init", other, sizeof(other));
    if (faults != 0)
        snprintf(why, sizeof(why), "nix-init said: %s", first);
    else
        snprintf(why, sizeof(why), "%d lines of progress%s%s", progress,
                 other[0] != '\0' ? ", the first wrong one: " : "", other);
    lc_assert(l, "quiet", faults == 0 && progress == 1 && other[0] == '\0', why);
    lc_assert(l, "volumes",
              strstr(text, "shutdown: /dev/disk0p1: unmounted") != NULL &&
                  strstr(text, "shutdown: root: unmounted") != NULL,
              "the shutdown did not unmount the root and the volume of its image");
    lc_assert(l, "end", end->end == ETUDE_END_SHUTDOWN && has_line(text, "gen-init: done"),
              "the generation did not reach its power-off");
}

/** Judge the case `v`, whose generation leaves the root image before it ends
 * the machine. */
static void judge_left(struct lc *l, const char *text, const struct leaving *v,
                       const struct etude_termination *end)
{
    const char *image = strstr(text, "shutdown: /dev/loop0: unmounted");
    const char *volume = strstr(text, "shutdown: /dev/disk0p1: unmounted");

    lc_assert(l, "left",
              has_line(text, "gen-left: done") &&
                  (strstr(text, "gen-left: mount /dev/loop0 /old ") != NULL) == v->busy &&
                  (strstr(text, "gen-left: mount /dev/disk0p1 /data ") != NULL) == v->busy,
              "the root image and its volume were not left as the case leaves them");
    if (v->busy)
        lc_assert(l, "volumes", image != NULL && volume != NULL && image < volume,
                  "the shutdown did not unmount the root image and then its volume");
    lc_assert(l, "shut-down", strstr(text, "shutdown: Stopping the system. Goodbye!") != NULL,
              "the shutdown did not reach its end");
    lc_assert(l, "end", end->end == v->end, "the machine did not end as it was asked to");
}

/** Judge a damaged disk's case by the line `said`. */
static void judge_refused(struct lc *l, const char *text, const char *said,
                          const struct etude_termination *end)
{
    char first[512], want[512], why[640];
    int n = faults_said(text, first, sizeof(first));

    snprintf(want, sizeof(want), SAYS "%s; restarting", said);
    snprintf(why, sizeof(why), "%d lines, the first: %s", n, first[0] != '\0' ? first : "none");
    lc_assert(l, "line", n == 1 && strcmp(first, want) == 0, why);
    lc_assert(l, "not-started", strstr(text, "gen-init: ") == NULL, "the generation started");
    lc_assert(l, "end", end->end == ETUDE_END_RESET, "the machine did not restart");
}

/** Boot the case's disk until the machine ends. libetude-case stops it on
 * every other exit. */
int etude_scenario(struct etude_case *c)
{
    static const char *const started[] = {"process-1", "mounts", "homes", "quiet",
                                          "volumes",   "end",    NULL};
    static const char *const refused[] = {"line", "not-started", "end", NULL};
    static const char *const left[] = {"left", "shut-down", "end", NULL};
    static const char *const busy[] = {"left", "volumes", "shut-down", "end", NULL};
    const struct fault *f = NULL;
    const struct leaving *v = NULL;
    struct etude_termination end;
    struct etude_case_machine *m;
    struct lc l;
    char *text;
    size_t i;

    for (i = 0; i < sizeof(faults) / sizeof(faults[0]); i++)
        if (strcmp(etude_case_id(c), faults[i].id) == 0)
            f = &faults[i];
    for (i = 0; i < sizeof(leavings) / sizeof(leavings[0]); i++)
        if (strcmp(etude_case_id(c), leavings[i].id) == 0)
            v = &leavings[i];
    lc_begin(&l, c, f != NULL ? refused : v == NULL ? started : v->busy ? busy : left);
    if (lc_step(&l, "boot") && (m = lc_boot(&l, "nixos")) != NULL && lc_step(&l, "end") &&
        lc_end(&l, m, &end) && (text = lc_console(&l, "nixos", 0, end.console_offset)) != NULL) {
        if (f != NULL)
            judge_refused(&l, text, f->said, &end);
        else if (v != NULL)
            judge_left(&l, text, v, &end);
        else
            judge_started(&l, text, &end);
        free(text);
    }
    return lc_finish(&l);
}

/*
 * nixcheck.c: a case of one of the scripts that boot a NixOS on Rach2 in QEMU
 * and type at its console, that share the host's files and store with
 * guests, or that cut the power at points of a logged run of a load. The
 * arguments name the suite and the script's case, which is the case
 * host.SUITE.NAME, NAME having a dash where the script's has an underscore
 * (tests/cases/host.nix-boot.json, host.nix-systemd.json,
 * host.nix-generations.json, host.nix-containers.json,
 * host.installed-tailscale.json, host.installed-desktop.json,
 * host.virtiofs.json and host.ext2cut.json); the script's pass is the case's
 * assertion.
 *
 * A Python script waits for a machine as long as it runs, --patient being
 * given, so that the bounds of the case are etude's alone; a shell script,
 * whose name ends in .sh, always does.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native.h"

#ifndef _WIN32
static struct native_case test;

/* The suites' scripts. `made` is what the suite's preparation makes for the
 * script, its argument before the case, or NULL; `named` is 0 for a script
 * that has one case and takes no name; `says` begins the lines of verdicts. */
static const struct script {
    const char *suite, *path, *made;
    int named;
    const char *says;
} scripts[] = {
    {"nix-boot", "nix/boot/check.py", NULL, 1, "check"},
    {"nix-systemd", "tests/system/systemd/check.py", "build/nix/console.disk", 1, "systemd"},
    {"nix-generations", "tests/system/generations/check.py", "build/nix/generations", 1,
     "generations"},
    {"nix-containers", "tests/system/containers/runtime/engine/check.py",
     "build/nix/containers.disk", 0, "engine"},
    {"installed-tailscale", "tests/system/tailscale/installed/check.py", "build/nix/tailscale", 1,
     "tailscale-installed"},
    {"installed-desktop", "tests/system/installed-desktop/check.py", "build/nix/desktop-check.disk",
     1, "desktop"},
    {"virtiofs", "tests/system/virtiofs/run.sh", NULL, 1, "virtiofs"},
    {"ext2cut", "tests/system/ext2cut/check.py", NULL, 1, "ext2cut"},
};

/** Copy the last line the script printed, its verdict, into `why` of `size`
 * bytes. */
static void verdict(char *why, size_t size)
{
    char path[4096], *line, *next;
    unsigned char *text;
    size_t n;

    snprintf(why, size, "the script said nothing");
    if (native_path(path, test.work, "command-1.out") || (text = native_read(path, &n)) == NULL)
        return;
    for (line = strtok((char *)text, "\r\n"); line != NULL; line = next) {
        next = strtok(NULL, "\r\n");
        if (next == NULL)
            snprintf(why, size, "%s", line);
    }
    free(text);
}

/** Run the case that the arguments name, its machine's files in the work
 * directory, which a failure keeps. */
int main(int argc, char **argv)
{
    char id[80], path[4096], made[4096], pass[80], why[400], *p;
    const char *run[9] = {"/usr/bin/env", "python3", "-B", "-I", path, "--patient"};
    const struct script *s = scripts;
    size_t length;
    int rc, n = 6;

    while (argc == 3 && strcmp(s->suite, argv[1]) != 0)
        if (++s == scripts + sizeof(scripts) / sizeof(scripts[0]))
            argc = 0;
    if (argc != 3) {
        fprintf(stderr, "usage: nixcheck SUITE CASE\n");
        return 2;
    }
    snprintf(id, sizeof(id), "host.%s.%s", s->suite, argv[2]);
    for (p = id; (p = strchr(p, '_')) != NULL;)
        *p = '-';
    if (native_begin(&test, id) || native_path(path, test.tree, s->path) ||
        (s->made != NULL && native_path(made, test.tree, s->made)) ||
        setenv("TMPDIR", test.work, 1) != 0)
        return 2;
    length = strlen(s->path);
    if (length > 3 && strcmp(s->path + length - 3, ".sh") == 0) {
        run[1] = "sh";
        run[2] = path;
        n = 3;
    }
    if (s->made != NULL)
        run[n++] = made;
    if (s->named)
        run[n++] = argv[2];
    rc = native_run(&test, run);
    verdict(why, sizeof(why));
    if (s->named)
        snprintf(pass, sizeof(pass), "%s: %s: pass", s->says, argv[2]);
    else
        snprintf(pass, sizeof(pass), "%s: pass", s->says);
    native_assert(&test, "passed", rc == 0 && strncmp(why, pass, strlen(pass)) == 0, why);
    printf("@etude 1 progress cases 1\n");
    return native_end(&test);
}
#else
/** Refuse a host that has no sfdisk and runs no program of Rach2's. */
int main(void)
{
    fprintf(stderr, "nixcheck: the boots of a NixOS run on Linux\n");
    return 1;
}
#endif

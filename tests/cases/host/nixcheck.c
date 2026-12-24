/*
 * nixcheck.c: a case of one of the scripts that boot a NixOS on Rach2 in QEMU
 * and type at its console, that share the host's files and store with guests,
 * that cut the power at points of a logged run of a load, or that fault a disk
 * under a load of numbered blocks. The arguments name the suite, a row of
 * `scripts` below, and the script's case, which is the case host.SUITE.NAME of
 * tests/cases/host.SUITE.json, NAME having a dash where the script's has an
 * underscore; the script's pass, its last line `SAYS: NAME: pass` and the
 * status 0, is the case's assertion.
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
 * script, its argument before the case, or NULL; `says` begins the lines of
 * verdicts. */
static const struct script {
    const char *suite, *path, *made, *says;
} scripts[] = {
    {"nix-boot", "nix/boot/check.py", NULL, "check"},
    {"nix-release", "nix/boot/release_check.py", NULL, "check"},
    {"nix-systemd", "tests/system/systemd/check.py", "build/nix/console.disk", "systemd"},
    {"nix-generations", "tests/system/generations/check.py", "build/nix/generations",
     "generations"},
    {"nix-packages", "tests/system/nix/check.py", "build/nix/packages", "nix"},
    {"nix-containers", "tests/system/containers/check.py", "build/nix/containers.disk",
     "containers"},
    {"installed-tailscale", "tests/system/tailscale/installed/check.py", "build/nix/tailscale",
     "tailscale-installed"},
    {"installed-desktop", "tests/system/installed-desktop/check.py", "build/nix/desktop-check.disk",
     "desktop"},
    {"installed-rdp", "tests/system/rdp/clients/check.py", "build/nix/rdp", "rdp-installed"},
    {"virtiofs", "tests/system/virtiofs/run.sh", NULL, "virtiofs"},
    {"ext2cut", "tests/system/ext2cut/check.py", NULL, "ext2cut"},
    {"ext4cut", "tests/system/ext4/check.py", NULL, "ext4"},
    {"ahcisafe", "tests/system/ahcisafe/check.py", NULL, "ahcisafe"},
};

/** Copy the last line the script printed, its verdict, into `why` of `size`
 * bytes. */
static void verdict(char *why, size_t size)
{
    char path[4096], *line, *next;
    unsigned char *text;
    size_t n;

    snprintf(why, size, "the script said nothing");
    if (native_path(path, test.logs, "command-1.out") || (text = native_read(path, &n)) == NULL)
        return;
    for (line = strtok((char *)text, "\r\n"); line != NULL; line = next) {
        next = strtok(NULL, "\r\n");
        if (next == NULL)
            snprintf(why, size, "%s", line);
    }
    free(text);
}

/** Run the case that the arguments name. Etude's scratch keeps the script's
 * output on a failure or a bound. The machine writes in separate work space. */
int main(int argc, char **argv)
{
    char id[80], path[4096], made[4096], logs[4096], pass[80], why[400], *p;
    const char *run[10] = {"/usr/bin/env", "python3", "-u", "-B", "-I", path, "--patient"};
    const char *scratch = getenv("TMPDIR");
    const struct script *s = scripts;
    size_t length;
    int rc, n = 7;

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
        (s->made != NULL && native_path(made, test.tree, s->made)))
        return 2;
    if (getenv("ETUDE_CASE") != NULL && scratch != NULL) {
        if (realpath(scratch, logs) == NULL)
            return 2;
        test.logs = logs;
    }
    if (setenv("TMPDIR", test.work, 1) != 0)
        return 2;
    length = strlen(s->path);
    if (length > 3 && strcmp(s->path + length - 3, ".sh") == 0) {
        run[1] = "sh";
        run[2] = path;
        n = 3;
    }
    if (s->made != NULL)
        run[n++] = made;
    run[n++] = argv[2];
    run[n] = NULL;
    rc = native_run(&test, run);
    verdict(why, sizeof(why));
    snprintf(pass, sizeof(pass), "%s: %s: pass", s->says, argv[2]);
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

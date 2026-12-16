/*
 * nixboot.c: a case of nix/boot/check.py, named by the argument, as the case
 * host.nix-boot.NAME, NAME having a dash where the script's has an underscore
 * (tests/cases/host.nix-boot.json). The script boots a made-up NixOS in QEMU
 * through GRUB and types at its console; its pass is the case's assertion.
 *
 * The script waits for a machine as long as it runs, --patient being given,
 * so that the bounds of the case are etude's alone.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native.h"

#ifndef _WIN32
static struct native_case test;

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

/** Run the case that the argument names, its machine's files in the work
 * directory, which a failure keeps. */
int main(int argc, char **argv)
{
    char id[80], script[4096], pass[80], why[400], *p;
    const char *run[] = {"/usr/bin/env", "python3", "-I", script, "--patient", NULL, NULL};
    int rc;

    if (argc != 2) {
        fprintf(stderr, "usage: nixboot CASE\n");
        return 2;
    }
    snprintf(id, sizeof(id), "host.nix-boot.%s", argv[1]);
    for (p = id; (p = strchr(p, '_')) != NULL;)
        *p = '-';
    if (native_begin(&test, id) || native_path(script, test.tree, "nix/boot/check.py") ||
        setenv("TMPDIR", test.work, 1) != 0)
        return 2;
    run[5] = argv[1];
    rc = native_run(&test, run);
    verdict(why, sizeof(why));
    snprintf(pass, sizeof(pass), "check: %s: pass", argv[1]);
    native_assert(&test, "passed", rc == 0 && strncmp(why, pass, strlen(pass)) == 0, why);
    printf("@etude 1 progress cases 1\n");
    return native_end(&test);
}
#else
/** Refuse a host that has no sfdisk and runs no program of Rach2's. */
int main(void)
{
    fprintf(stderr, "nixboot: the boots of a made-up NixOS run on Linux\n");
    return 1;
}
#endif

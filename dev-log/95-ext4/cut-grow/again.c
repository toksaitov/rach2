/*
 * again.c: growroot's checks and grow of the volume in a file, as a run that
 * finds the entry at its size makes them, with the e2fsck and the resize2fs of
 * the build of e2fsprogs that E2FSPROGS names. Usage: again FILE
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/** Start the build's program in place of the one in /sbin. */
static int build_execve(const char *path, char *const argv[], char *const env[])
{
    const char *name = strrchr(path, '/') + 1;
    char built[4096];

    snprintf(built, sizeof(built), "%s/%s/%s", getenv("E2FSPROGS"),
             strcmp(name, "e2fsck") == 0 ? "e2fsck" : "resize", name);
    return execve(built, argv, env);
}

#define execve build_execve
#define main   growroot_main
#include "../../../utils/growroot.c"
#undef main

int main(int argc, char **argv)
{
    if (argc != 2 || getenv("E2FSPROGS") == NULL) {
        fprintf(stderr, "usage: E2FSPROGS=BUILD again FILE\n");
        return 2;
    }
    return grow_volume(argv[1], 1, 0);
}

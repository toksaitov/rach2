/**
 * bootreturn_hosttest.c: `bootctl return` on the fallback after the
 * candidate's root image did not come up.
 *
 * host-tools: mkfatfixture
 * host-deps: tests/host/compat/command_host.c tools/etude/capture.c
 * host-deps: tools/etude/posix/exec.c tools/etude/posix/keeper.c
 * host-deps: tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: utils/bootslot.c utils/bootverb.c utils/grubslot.c
 * host-deps: tests/host/compat/fixdir_host.c
 *
 * `utils/bootctl.c` is included whole and works on the FAT32 image that
 * mkfatfixture makes, in place of the boot partition, with a boot line the
 * rows give it. The host has no root image under /data, so a row that comes as
 * far as the image finds nothing to mend there.
 */
#define main bootctl_main
#include "../../utils/bootctl.c"
#undef main

#include "command_host.h"
#include "fixdir_host.h"

/* The environment block a boot of the fallback finds, NULL for a key that is
 * not there, and what `return` is to do. */
static const struct row {
    const char *name;
    const char *line;                          /* the boot's */
    const char *mark, *next, *check, *returns; /* recordfail and the others */
    int restarts;                              /* it ends with 0, which restarts the machine */
    const char *then;                          /* the count of returns after it, or NULL */
} rows[] = {
    {"a check is armed", "rach2.slot=fallback\n", "1", NULL, "armed-1", NULL, 1, "1"},
    {"a second one", "rach2.slot=fallback\n", "1", NULL, "armed-2", "1", 1, "2"},
    {"none is armed", "rach2.slot=fallback\n", "1", NULL, NULL, NULL, 0, NULL},
    {"one was cut off", "rach2.slot=fallback\n", "1", NULL, "ran-1", NULL, 0, NULL},
    {"three returns", "rach2.slot=fallback\n", "1", NULL, "armed-1", "3", 0, "3"},
    {"the image came up", "rach2.slot=fallback\n", NULL, NULL, "armed-1", NULL, 0, NULL},
    {"a trial is armed", "rach2.slot=fallback\n", "1", "recovery", "armed-1", NULL, 0, NULL},
    {"the candidate", "rach2.slot=candidate\n", "1", NULL, "armed-1", NULL, 0, NULL},
};

/** Whether the environment block on the image has `key` as `want`, or has it
 * not when that is NULL. */
static int env_is(const char *key, const char *want)
{
    static uint8_t env[BOOTSLOT_ENV_BYTES];
    char value[BOOTSLOT_ENV_BYTES];

    if (env_load(env) != 0) {
        return 0;
    }
    return env_value(env, key, value, sizeof(value)) ? want && strcmp(value, want) == 0 : !want;
}

/** Run `return` as the row `r` says. Returns how many of its checks failed. */
static int run(const struct row *r)
{
    const char *argv[] = {host_tool_path("mkfatfixture"), boot_partition, NULL};
    struct bootslot_env_change changes[6];
    int rc, bad;

    changes[0].key = IMAGE_KEY;
    changes[0].value = "UUID=01234567-89ab-cdef-0123-456789abcdef:/rach2-hosttest.img";
    changes[1].key = "saved_entry";
    changes[1].value = "candidate";
    changes[2].key = "recordfail";
    changes[2].value = r->mark;
    changes[3].key = "next_entry";
    changes[3].value = r->next;
    changes[4].key = CHECK_KEY;
    changes[4].value = r->check;
    changes[5].key = RETURNS_KEY;
    changes[5].value = r->returns;
    strcpy(cmdline, r->line);
    cmdline_ready = 1;
    if (host_command(argv, NULL, NULL, NULL, 0) != 0 || open_slot() != 0 ||
        env_change(changes, 6) != 0) {
        fprintf(stderr, "bootreturn_hosttest: the fixture was not made\n");
        exit(1);
    }
    close(devfd);
    devfd = -1;
    rc = cmd_return();
    bad = (rc == 0) != r->restarts;
    bad += !env_is("recordfail", r->restarts ? NULL : r->mark);
    bad += !env_is(RETURNS_KEY, r->then);
    bad += !env_is(CHECK_KEY, r->check);
    bad += !env_is("saved_entry", "candidate");
    bad += (fcntl(devfd, F_GETFL) & O_DSYNC) == 0; /* no write waits in a cache */
    close(devfd);
    if (bad) {
        fprintf(stderr, "  FAIL: %s: return answers %d\n", r->name, rc);
    }
    return bad;
}

/** Run the rows. Returns 1 when a check failed, else 0. */
int main(void)
{
    unsigned i;
    int fails = 0;

    boot_partition = fix_path("boot.img");
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fails += run(&rows[i]);
    }
    if (fails == 0) {
        fix_passed();
    }
    printf("bootreturn_hosttest: %s\n", fails ? "FAIL" : "pass");
    return fails != 0;
}

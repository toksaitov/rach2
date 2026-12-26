/*
 * bootverb.c: bootctl's command line, resolved to a verb and nothing else.
 *
 * Split from the tool so a host test can drive every line it takes and every
 * line it does not without a boot partition to open. No I/O, no state.
 */

#include <string.h>

#include "bootverb.h"

/* One catalog serves both entry points, so a verb cannot be added to the
 * parser and missed by the diagnosis, where it would compile and then report
 * itself as no verb at all. The operand counts bound the words after the
 * verb. */
static const struct {
    const char *name;
    enum bootverb verb;
    int min_operands;
    int max_operands;
} verbs[] = {{"status", BOOTVERB_STATUS, 0, 0},
             {"commit", BOOTVERB_COMMIT, 0, 0},
             {"cancel", BOOTVERB_CANCEL, 0, 0},
             {"kernel", BOOTVERB_KERNEL, 1, 1},
             {"config", BOOTVERB_CONFIG, 1, 1},
             {"grub", BOOTVERB_GRUB, 1, 1},
             {"trial", BOOTVERB_TRIAL, 1, 1},
             {"env", BOOTVERB_ENV, 1, 2},
             {"fallback", BOOTVERB_FALLBACK, 0, 0},
             {"rootimage", BOOTVERB_ROOTIMAGE, 1, 1},
             {"booted", BOOTVERB_BOOTED, 0, 0},
             {"fsck", BOOTVERB_FSCK, 1, 1},
             {"image", BOOTVERB_IMAGE, 0, 1},
             {"generation", BOOTVERB_GENERATION, 0, 1},
             {"return", BOOTVERB_RETURN, 0, 0},
             {"checked", BOOTVERB_CHECKED, 0, 1},
             {"check-config", BOOTVERB_CHECK_CONFIG, 1, 1},
             {"mend", BOOTVERB_MEND, 0, 0}};

#define VERB_COUNT ((int)(sizeof(verbs) / sizeof(verbs[0])))

enum bootverb bootverb_parse(int argc, char **argv, const char **out_arg, const char **out_arg2)
{
    int i;

    if (out_arg) {
        *out_arg = 0;
    }
    if (out_arg2) {
        *out_arg2 = 0;
    }
    if (argc < 2 || !argv || !argv[1]) {
        return BOOTVERB_NONE;
    }

    for (i = 0; i < VERB_COUNT; i++) {
        int operands = argc - 2;

        if (strcmp(argv[1], verbs[i].name) != 0) {
            continue;
        }
        if (operands < verbs[i].min_operands || operands > verbs[i].max_operands) {
            return BOOTVERB_NONE;
        }
        if (operands >= 1) {
            if (!argv[2]) {
                return BOOTVERB_NONE;
            }
            if (out_arg) {
                *out_arg = argv[2];
            }
        }
        if (operands >= 2) {
            if (!argv[3]) {
                return BOOTVERB_NONE;
            }
            if (out_arg2) {
                *out_arg2 = argv[3];
            }
        }
        return verbs[i].verb;
    }
    return BOOTVERB_NONE;
}

int bootverb_known(const char *word)
{
    int i;

    if (!word) {
        return 0;
    }
    for (i = 0; i < VERB_COUNT; i++) {
        if (strcmp(word, verbs[i].name) == 0) {
            return 1;
        }
    }
    return 0;
}

/*
 * menu_scenario.c: the scenario of machine.menu.staged
 * (tests/cases/machine.menu.json): the boot menu that bootctl writes anew
 * and keeps a copy of, and the stub menu that it cannot, in four boots of one
 * GRUB disk.
 *
 * GRUB reads two files on the disk. /boot/grub/grub.cfg, the stub, is
 * written once when the disk is made; it defines every entry the machine
 * needs and then sources /boot/boot.cfg, the menu that `bootctl config`
 * writes to the spare file /boot/boot.bak before the two change places. The
 * stub's entries are defined first, so they keep the low numbers whatever the
 * menu holds, and `set fallback` takes a number, that of the stub's submenu
 * "Advanced options", whose first entry is the previous kernel. The first
 * boot stages a menu of two entries the stub lacks, round-trips a grubenv key
 * and destroys the candidate kernel; the second must fall back to the stub's
 * submenu and boot its previous kernel, with both staged entries listed after
 * the stub's; the third, with the menu cut from the host as a loss of power
 * cut one that an older bootctl wrote in place, must still boot through the
 * stub, and its system puts the menu back from the copy; the fourth has both
 * staged entries again.
 *
 * No boot lets the staged file choose the default: a file that is damaged all
 * the same must not be able to point the machine at anything.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netcase.h"

/* The bytes of /boot/boot.cfg, and of a sector, the most that a disk writes
 * at once. */
#define SLOT_BYTES   8192
#define SECTOR_BYTES 512

/* The first line of the staged menu, which the host finds on the disk. */
#define STAGED_HEAD "menuentry stagedone --id stagedone"

/* The staged menu, in two lines typed apart, since one line holding both
 * would overrun the buffer of the console's line discipline; printf's %b
 * turns each \n into a newline. The second entry has a comment of
 * STAGED_COMMENT bytes, so that the menu's first sector ends in it. */
#define STAGED_COMMENT "420"
#define MENU_ONE                                        \
    "menuentry stagedone --id stagedone {\\nmultiboot " \
    "/boot/fallback rach2.root=disk rach2.menu=stagedone\\nboot\\n}\\n"
#define MENU_TWO_HEAD "menuentry stagedtwo --id stagedtwo {\\n"
#define MENU_TWO_REST "multiboot /boot/fallback rach2.root=disk rach2.menu=stagedtwo\\nboot\\n}\\n"

/* What init's `bootctl booted` prints when it puts the menu back. */
#define PUT_BACK "it is put back from its kept copy, boot.bak"

/* The titles of the menu's top level in the order of their numbers: the
 * stub's two, since the disk's root offers no desktop, then the two
 * staged. */
static const char *const titles[] = {"Rach2 with a command line only, no desktop",
                                     "Advanced options", "stagedone", "stagedtwo"};

/* What one attempt shares among its steps. */
struct menu_case {
    struct net_case u;
    char password[128];
    long menu; /* boot.cfg's first sector in its partition once staged, or -1 */
};

/** Give the first sector that `text`, the output of bootctl status, names for
 * the file `name`, or -1 when it names none. */
static long first_sector(const char *text, const char *name)
{
    char pattern[80];
    const char *line;

    snprintf(pattern, sizeof(pattern), "bootctl: %s: first sector #", name);
    line = net_find(text, pattern);
    return line != NULL ? strtol(strstr(line, "first sector ") + strlen("first sector "), NULL, 10)
                        : -1;
}

/**
 * Give the first place in `text` after `lead` and one quote character where
 * `title` and the closing quote follow, so that a title that begins with
 * the same words cannot match; NULL when there is none.
 */
static const char *quoted_after(const char *text, const char *lead, const char *title)
{
    const char *p;
    size_t n = strlen(title);

    for (p = strstr(text, lead); p != NULL; p = strstr(p + 1, lead)) {
        p += strlen(lead);
        if (*p != '\0' && strncmp(p + 1, title, n) == 0 && p[1 + n] == '\'')
            return p + 1 + n;
    }
    return NULL;
}

/**
 * Say whether the console's text has GRUB's `Falling back to` the stub's
 * submenu, its title in quotes, and after it the kernel's first record. GRUB
 * starts the submenu's first entry, the previous kernel, with no line of its
 * own, and the candidate slot is destroyed, so a kernel that starts is the
 * fallback slot's.
 */
static int fell_back_to_stub(const char *text)
{
    const char *p = quoted_after(text, "Falling back to ", "Advanced options");

    return p != NULL && strstr(p, "boot: Rach2 Booting") != NULL;
}

/**
 * Say whether the titles GRUB drew on the console `text` are `titles`, in
 * that order, each kept once. GRUB draws one title to a row of the serial
 * console, after the cursor escape `ESC [ ROW ;3H`, and marks the
 * highlighted one with a leading asterisk. Give the titles drawn, separated
 * by `|`, in `seen` of `size` bytes.
 */
static int menu_in_order(const char *text, char *seen, size_t size)
{
    const char *kept[32];
    size_t lens[32], nkept = 0, i, n, used = 0;
    const char *p, *s;
    int same;

    seen[0] = '\0';
    for (p = strchr(text, '\033'); p != NULL; p = strchr(p + 1, '\033')) {
        s = p + 1;
        if (*s++ != '[' || *s < '0' || *s > '9')
            continue;
        while (*s >= '0' && *s <= '9')
            s++;
        if (strncmp(s, ";3H", 3) != 0)
            continue;
        s += 3;
        s += strspn(s, " *");
        n = strcspn(s, "\033\r\n");
        while (n > 0 && s[n - 1] == ' ')
            n--;
        if (n == 0)
            continue;
        for (i = 0; i < nkept && (lens[i] != n || memcmp(kept[i], s, n) != 0); i++)
            ;
        if (i < nkept || nkept == sizeof(kept) / sizeof(kept[0]))
            continue;
        kept[nkept] = s;
        lens[nkept++] = n;
        if (used + n + 2 < size) {
            used += (size_t)snprintf(seen + used, size - used, "%s%.*s", nkept > 1 ? "|" : "",
                                     (int)n, s);
        }
    }
    same = nkept == sizeof(titles) / sizeof(titles[0]);
    for (i = 0; same && i < nkept; i++)
        same = lens[i] == strlen(titles[i]) && memcmp(kept[i], titles[i], lens[i]) == 0;
    return same;
}

/** Run `command` at the root shell of `b` and give the console between the
 * typed line and `marker`, or NULL after the attempt failed. */
static char *run(struct net_boot *b, const char *command, const char *marker)
{
    char *text = NULL;

    net_command(b, command, marker, &text);
    return text;
}

/** End boot `b` with QMP's `quit` and wait for the machine to end. */
static void quit(struct net_boot *b)
{
    struct etude_termination end;
    char *reply = NULL;

    if (!net_ok(b->u))
        return;
    etude_qmp(b->m, "quit", NULL, &reply);
    free(reply);
    etude_wait_end(b->m, &end);
}

/** End boot `b` with `poweroff -f` typed at its shell, and require the
 * machine's shutdown. */
static void power_off(struct net_boot *b)
{
    struct etude_termination end;

    if (net_line(b, "poweroff -f") != ETUDE_OK)
        return;
    if (etude_wait_end(b->m, &end) != ETUDE_OK || end.end != ETUDE_END_SHUTDOWN)
        net_fail(b->u, "poweroff -f did not shut the machine down");
}

/**
 * Step `stage`: log in, stage the two entries, note where boot.cfg and its
 * copy are, round-trip next_entry through bootctl env and bootctl cancel, and
 * zero the candidate kernel's first sector, so that the next boot must take
 * the fallback.
 */
static void stage(struct menu_case *s)
{
    struct net_boot b;
    char *config = NULL, *armed = NULL, *cancelled = NULL, *zeroed = NULL, *status = NULL;
    long copy;

    if (net_step(&s->u, "stage") == ETUDE_OK && net_boot(&b, &s->u, "menu", 1, NULL) == ETUDE_OK &&
        net_login(&b, "root", s->password, "# ") == ETUDE_OK) {
        free(run(&b, "busybox printf '%b' '" MENU_ONE "' > /tmp/m.cfg; echo PART\"\"ONE",
                 "PARTONE"));
        config = run(&b,
                     "busybox printf '%b#%" STAGED_COMMENT "s\\n%b' '" MENU_TWO_HEAD
                     "' '' '" MENU_TWO_REST "' >> /tmp/m.cfg; "
                     "bootctl config /tmp/m.cfg && echo STAGED\"\"OK; echo CONFIG\"\"DONE",
                     "CONFIGDONE");
        status = run(&b, "bootctl status; echo STATUS\"\"DONE", "STATUSDONE");
        armed = run(&b,
                    "bootctl env next_entry candidate > /dev/null; "
                    "bootctl env next_entry | busybox sed s/^/ENVA\"\"=/; echo ENVA\"\"DONE",
                    "ENVADONE");
        cancelled = run(&b,
                        "bootctl cancel > /dev/null && "
                        "bootctl env next_entry | busybox sed s/^/ENVB\"\"=/; echo ENVB\"\"DONE",
                        "ENVBDONE");
        zeroed = run(&b,
                     "S=$(bootctl status | busybox awk '/^bootctl: candidate: first sector/"
                     "{print $5}' | busybox tr -d ,); busybox dd if=/dev/zero of=/dev/bootpart "
                     "bs=512 seek=$S count=1 2>/dev/null && echo CORRUPT\"\"OK; "
                     "echo CORRUPT\"\"DONE",
                     "CORRUPTDONE");
        power_off(&b);
    }
    net_assert(&s->u, "staged", net_find(config, "STAGEDOK") != NULL,
               "bootctl config did not take the menu");
    s->menu = first_sector(status, "boot.cfg");
    copy = first_sector(status, "boot.bak");
    net_assert(&s->u, "copy-kept", s->menu > 0 && copy > 0 && copy != s->menu,
               "bootctl status names sector %ld for boot.cfg and %ld for boot.bak", s->menu, copy);
    net_assert(&s->u, "env-armed", net_find(armed, "ENVA=*candidate") != NULL,
               "bootctl env did not read back the armed value");
    net_assert(&s->u, "env-cancelled", net_find(cancelled, "ENVB=*absent") != NULL,
               "bootctl cancel did not remove the trial key, so it left the consumed marker");
    net_assert(&s->u, "corrupted", net_find(zeroed, "CORRUPTOK") != NULL,
               "the candidate's first sector was not zeroed through /dev/bootpart");
    free(config);
    free(status);
    free(armed);
    free(cancelled);
    free(zeroed);
}

/**
 * Step `fallback`: the candidate no longer loads, so GRUB takes the
 * fallback number. That number indexes the merged list, which is why the
 * stub's entries are defined before the slot is sourced: entry 1 must
 * still be the stub's own fallback and not whatever a staged menu put
 * there.
 */
static void fallback(struct menu_case *s)
{
    struct net_boot b;
    char *text = NULL, seen[400] = "";
    int ordered = 0;

    if (net_step(&s->u, "fallback") == ETUDE_OK &&
        net_boot(&b, &s->u, "menu", 2, NULL) == ETUDE_OK &&
        net_wait(&b, "rach2 login:") == ETUDE_OK) {
        quit(&b);
        text = net_file(b.console);
        ordered = menu_in_order(text, seen, sizeof(seen));
    }
    net_assert(&s->u, "staged-entries",
               text != NULL && strstr(text, "stagedone") != NULL &&
                   strstr(text, "stagedtwo") != NULL,
               "the staged menu's entries are not both in the menu");
    net_assert(&s->u, "fallback-stub", text != NULL && fell_back_to_stub(text),
               "the fallback number did not select the stub's own fallback entry");
    net_assert(&s->u, "menu-order", ordered, "the menu drawn was %s", seen);
    net_assert(&s->u, "fallback-not-staged",
               text != NULL && net_find(text, "Falling back to*staged") == NULL,
               "the fallback number selected a staged entry");
    free(text);
}

/**
 * Cut the menu in the disk's copy: boot.cfg keeps its first sector, which ends
 * in the second entry, and the rest of it is `#`, as an older bootctl, which
 * wrote the new menu over an empty one, left it at a loss of power. The file
 * keeps its size and nothing of the FAT changes. Partition 1 begins where the
 * MBR's first entry says. Report `menu-found`, and give 1 when it was cut.
 */
static int tear(struct menu_case *s)
{
    const char *copy = etude_private_copy(s->u.c, "menu-disk");
    static const char head[] = STAGED_HEAD " {\n";
    unsigned char sector[SECTOR_BYTES];
    char rest[SLOT_BYTES - SECTOR_BYTES];
    FILE *f = copy != NULL ? fopen(copy, "r+b") : NULL;
    long at = 0;
    int found, ok = 0;

    found = f != NULL && s->menu > 0 && fread(sector, 1, sizeof(sector), f) == sizeof(sector);
    if (found) {
        at = (long)(sector[454] | sector[455] << 8 | sector[456] << 16 |
                    (unsigned long)sector[457] << 24);
        at = (at + s->menu) * SECTOR_BYTES;
        found = fseek(f, at, SEEK_SET) == 0 &&
                fread(sector, 1, sizeof(sector), f) == sizeof(sector) &&
                memcmp(sector, head, sizeof(head) - 1) == 0 && sector[SECTOR_BYTES - 1] == ' ';
    }
    net_assert(&s->u, "menu-found", found,
               "the staged menu is not in boot.cfg's sectors on the disk, from byte %ld on", at);
    if (found) {
        memset(rest, '#', sizeof(rest));
        ok = fseek(f, at + SECTOR_BYTES, SEEK_SET) == 0 &&
             fwrite(rest, 1, sizeof(rest), f) == sizeof(rest);
    }
    if (f != NULL)
        ok = fclose(f) == 0 && ok;
    if (found && !ok)
        net_fail(&s->u, "the menu could not be cut in the disk's copy");
    return ok;
}

/** Say whether `text` has `word` in any case. */
static int has_any_case(const char *text, const char *word)
{
    size_t i, n = strlen(word);

    for (; *text != '\0'; text++) {
        for (i = 0; i < n && text[i] != '\0' && tolower((unsigned char)text[i]) == word[i]; i++)
            ;
        if (i == n)
            return 1;
    }
    return 0;
}

/** Step `torn`: GRUB must report the parse error and the machine must still
 * boot, since the stub defined its own entries before it read the menu, and
 * the system that comes up must put the menu back and say so. */
static void torn(struct menu_case *s)
{
    struct net_boot b;
    char *text = NULL;
    int booted = 0;

    if (net_step(&s->u, "torn") != ETUDE_OK)
        net_assert(&s->u, "menu-found", 0, "");
    else if (tear(s) && net_boot(&b, &s->u, "menu", 3, NULL) == ETUDE_OK &&
             net_wait(&b, "rach2 login:") == ETUDE_OK) {
        booted = 1;
        quit(&b);
        text = net_file(b.console);
    }
    net_assert(&s->u, "torn-boots", booted, "the machine did not boot with the menu cut");
    net_assert(&s->u, "torn-error", text != NULL && has_any_case(text, "error"),
               "a cut menu gave no loader error, so GRUB did not read it");
    net_assert(&s->u, "torn-not-staged",
               text != NULL && net_find(text, "Falling back to*staged") == NULL,
               "a cut menu still reached one of its own entries");
    net_assert(&s->u, "torn-put-back", text != NULL && net_find(text, "*" PUT_BACK) != NULL,
               "the system that came up did not say that it puts the menu back");
    free(text);
}

/** Step `after`: GRUB has both staged entries again, bootctl status has
 * nothing to say of the menu, and the volume, mounted, has boot.cfg and its
 * copy with the same bytes. */
static void after(struct menu_case *s)
{
    struct net_boot b;
    char *status = NULL, *mounted = NULL, *text = NULL, seen[400] = "";
    int ordered = 0;

    if (net_step(&s->u, "after") == ETUDE_OK && net_boot(&b, &s->u, "menu", 4, NULL) == ETUDE_OK &&
        net_login(&b, "root", s->password, "# ") == ETUDE_OK) {
        text = net_file(b.console);
        ordered = menu_in_order(text, seen, sizeof(seen));
        status = run(&b, "bootctl status; echo STATUS\"\"DONE", "STATUSDONE");
        mounted = run(&b,
                      "busybox mkdir /tmp/b; busybox mount -t vfat -o ro /dev/bootpart /tmp/b && "
                      "busybox cmp /tmp/b/boot/boot.cfg /tmp/b/boot/boot.bak && "
                      "busybox grep -c '^menuentry staged' /tmp/b/boot/boot.cfg | "
                      "busybox sed s/^/SAME\"\"=/; busybox umount /tmp/b; echo SAME\"\"DONE",
                      "SAMEDONE");
        power_off(&b);
    }
    net_assert(&s->u, "entries-again", ordered, "the menu drawn was %s", seen);
    net_assert(&s->u, "menu-whole",
               first_sector(status, "boot.cfg") > 0 && net_find(status, "*damaged") == NULL,
               "bootctl status still finds the menu damaged, or no menu");
    net_assert(&s->u, "copy-same", net_find(mounted, "SAME=2") != NULL,
               "the mounted volume has not the staged menu in both boot.cfg and boot.bak");
    free(status);
    free(mounted);
    free(text);
}

int etude_scenario(struct etude_case *c)
{
    struct menu_case s;

    memset(&s, 0, sizeof(s));
    net_case(&s.u, c);
    net_secret(&s.u, "demo-password", s.password, sizeof(s.password));
    stage(&s);
    fallback(&s);
    torn(&s);
    after(&s);
    return net_end(&s.u);
}

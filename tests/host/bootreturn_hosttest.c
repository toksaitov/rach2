/**
 * bootreturn_hosttest.c: `bootctl return` on the fallback after the
 * candidate's root image did not come up, and the blocks `bootctl` puts in a
 * menu that a loss of power cut short, in a block of its own or in a command
 * of the user's, what it reads of a menu with a block that is not whole, what
 * a loss of power leaves of an entry behind a block that is replaced, a slot
 * with a line joined to a block or the rest of one, which the next command
 * mends, both on a disk with room for the menu's kept copy and on one without,
 * and the end `bootctl config` gives a menu. bootmenu_hosttest.c has the copy.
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
#include <sys/types.h>
#include <unistd.h>

static ssize_t slot_write(int fd, const void *buf, size_t len);

#define main  bootctl_main
#define write slot_write
#include "../../utils/bootctl.c"
#undef write
#undef main

#include "command_host.h"
#include "fixdir_host.h"

/* The menu slot as each write of one sector left it, while `kept_on`, which a
 * loss of power behind that write leaves too. */
#define SLOT_BYTES 8192
#define KEPT_MAX   256
static uint8_t kept[KEPT_MAX][SLOT_BYTES];
static int kept_count, kept_on;

/** The write that `bootctl.c` calls: keeps the slot behind it. */
static ssize_t slot_write(int fd, const void *buf, size_t len)
{
    ssize_t n = write(fd, buf, len);
    uint32_t i, each = bs.cluster_sectors;

    if (!kept_on || len != BOOTSLOT_SECTOR || kept_count == KEPT_MAX) {
        return n;
    }
    for (i = 0; i < SLOT_BYTES / BOOTSLOT_SECTOR; i++) {
        off_t lba = bs.data_start + (bs.menu.chain[i / each] - 2) * each + i % each;

        if (pread(fd, kept[kept_count] + i * BOOTSLOT_SECTOR, BOOTSLOT_SECTOR,
                  lba * BOOTSLOT_SECTOR) != BOOTSLOT_SECTOR) {
            return -1;
        }
    }
    kept_count++;
    return n;
}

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

/** The `if`s and entries that the first `len` bytes of `text`, lines as
 *  `bootctl` writes them, leave open. */
static int menu_open(const char *text, uint32_t len)
{
    const char *line, *end = text + len, *next;
    int open = 0;

    for (line = text; line < end; line = next) {
        next = memchr(line, '\n', (size_t)(end - line));
        next = next != NULL ? next + 1 : end;
        open += next - line > 6 && memcmp(next - 6, " then\n", 6) == 0;
        open += next - line > 3 && memcmp(next - 3, " {\n", 3) == 0;
        open -= next - line == 3 && memcmp(line, "fi\n", 3) == 0;
        open -= next - line == 2 && memcmp(line, "}\n", 2) == 0;
    }
    return open;
}

/** Put the trial root's block into `menu`'s slot, or with `check` that of
 *  recovery's check, and read the menu back. Returns 0, or -1. */
static int block_put(int check)
{
    static const char list[] = "01234567-89ab-cdef-0123-456789abcdef";
    char tokens[400];

    snprintf(tokens, sizeof(tokens), " %0*d", 380, 0);
    if ((check ? write_fsck_menu("1766650000", "\"${next_entry}\" = \"fsck\"",
                                 "next_entry=", "ABCD-1234", list, tokens)
               : write_trial_menu("UUID=ABCD-1234:/root.img", "ABCD-1234", tokens)) != 0) {
        return -1;
    }
    return menu_load();
}

/**
 * Cut the menu with one of bootctl's two blocks, that of recovery's check with
 * `check`, at every sector, as a loss of power in its write leaves it, and put
 * the other block in: what is before that block must leave no `if` or entry
 * open, since GRUB would then run nothing of it. A block cut short is none.
 * Returns how many of the checks failed.
 */
static int cut_rows(int check)
{
    static const char user[] = "set timeout=5\n";
    static uint8_t whole[MENU_MAX];
    const char *argv[] = {host_tool_path("mkfatfixture"), boot_partition, NULL};
    uint32_t len, cut, from, to;
    int bad = 0, cuts = 0;

    if (host_command(argv, NULL, NULL, NULL, 0) != 0 || open_slot() != 0 ||
        bootslot_write_menu(&bs, (const uint8_t *)user, sizeof(user) - 1, errbuf, sizeof(errbuf)) !=
            0 ||
        menu_load() != 0 || block_put(check) != 0) {
        fprintf(stderr, "bootreturn_hosttest: the menu was not made\n");
        exit(1);
    }
    len = menu_len;
    memcpy(whole, menu, len);
    bad += menu_open((const char *)whole, len) != 0;
    for (cut = BOOTSLOT_SECTOR; cut < len; cut += BOOTSLOT_SECTOR) {
        cuts += menu_open((const char *)whole, cut) > 0;
        bad += bootslot_write_menu(&bs, whole, cut, errbuf, sizeof(errbuf)) != 0;
        bad += menu_load() != 0 || (check ? fsck_block(&from, &to) : trial_block(&from, &to));
        bad += block_put(!check) != 0;
        bad += !(check ? trial_block(&from, &to) : fsck_block(&from, &to)) || to != menu_len ||
               menu_open((const char *)menu, from) != 0 || memcmp(menu, user, sizeof(user) - 1);
    }
    bad += cuts == 0;
    close(devfd);
    devfd = -1;
    if (bad) {
        fprintf(stderr, "  FAIL: a block behind %s that was cut short: %d\n",
                check ? "recovery's check" : "a trial root", bad);
    }
    return bad;
}

/* Menus of a user's own. The first has every kind of command that GRUB reads on
 * for past its line, and words that only look like one; the second has lines
 * that GRUB leaves out inside a command, and faulty ones, each of which it
 * drops to go on at the next. The marks are not their text: a top-level command
 * begins at each \1, and is open where a cut falls at a \2 or behind it, up to
 * the next \3. */
static const char *const marked_menus[] = {
    "# the user's menu; it isn't one of {bootctl's}\n"
    "\1set timeout=5; \1set a=x#${b}\n"
    "\1echo if '\2while\\'\3 \"\2a \\\" {\"\3 for then\n"
    "\1insmod\\\2\n \3gzio\n"
    "\1if\2 [ \"$grub_platform\" = pc ]; then\n"
    "    if true; then echo fi; else echo done; fi\n"
    "elif ! [ -n \"it's\" ]; then set b=1\n"
    "fi\3\n"
    "\1menuentry \"\2It's {\"\3 --id mine {\2\n"
    "    linux /vmlinuz root=${r}\n"
    "    for i in a b; do echo $i; done\n"
    "    boot\n"
    "}\3\n"
    "\1function\2 later\n"
    "{\n"
    "    while false; do echo \\}; done\n"
    "}\3\n"
    "\1until\2 true; do echo; done\3\n"
    "fi; if true; then\n"
    "\1later; \1set default=mine\n",
    "\1menuentry '\2one\n"
    "# isn't in the title\n"
    "'\3 {\2\n"
    "    linux /vmlinuz a=1 \\\n"
    "# don't use b=2 {\n"
    "        c=3\n"
    "}\3\n"
    "\1linux /vmlinuz root=${root\n"
    "\1test -f /it && echo it's {\n"
    "\1echo \"\2costs $ 5\"\3 {\n"
    "[[ a = a ]]; if true; then\n"
    "case a in {\n"
    "\1for\2 i of a; do\n\3"
    "\1function\2 none\n"
    "set b=1 {\n\3"
    "\1menuentry two {\2\n"
    "    boot\n"
    "}\3\n",
};

/** Put the first `cut` bytes of the text of `marked`, its marks left out, in
 *  `text`, or all of them, with a carriage return before each newline when
 *  `cr` is set. Returns how many there are, with `*whole` as many as no open
 *  command has: all, or those before the command the cut leaves open. */
static uint32_t user_text(const char *marked, int cr, char *text, uint32_t cut, uint32_t *whole)
{
    const char *p;
    uint32_t n = 0, begin = 0;
    int open = 0;

    for (p = marked; *p != '\0' && (n < cut || *p <= 3); p++) {
        if (*p == 1) {
            begin = n;
        } else if (*p <= 3) {
            open = *p == 2;
        } else {
            if (cr && *p == '\n') {
                text[n++] = '\r';
                if (n == cut) {
                    break;
                }
            }
            text[n++] = *p;
        }
    }
    *whole = open ? begin : n;
    return n;
}

/**
 * Cut the menu `marked` of a user's own short: at each of its bytes, what is
 * whole of it is what the marks say; and with some of the cuts in the slot,
 * each of bootctl's two blocks goes in behind that much and no more, and is
 * found again. The whole menu is read back as it was, and keeps both blocks.
 * With `cr` its lines end as Windows ends them. Returns how many of the checks
 * failed.
 */
static int user_rows(const char *marked, int cr)
{
    static char text[2048];
    uint32_t whole, cut, from, to, len = user_text(marked, cr, text, sizeof(text), &whole);
    int bad = 0, check;

    for (cut = 0; cut <= len; cut++) {
        (void)user_text(marked, cr, text, cut, &whole);
        memcpy(menu, text, cut);
        menu_len = cut;
        if (script_read(0, 0) != whole) {
            fprintf(stderr, "  FAIL: a user's menu cut at %u is whole to %u, not %u\n",
                    (unsigned)cut, (unsigned)script_read(0, 0), (unsigned)whole);
            bad++;
        }
    }
    if (open_slot() != 0) {
        return bad + 1;
    }
    for (cut = 40; cut < len + 60; cut += 60) {
        for (check = 0; check < 2; check++) {
            uint32_t n = user_text(marked, cr, text, cut, &whole);
            int wrong =
                bootslot_write_menu(&bs, (const uint8_t *)text, n, errbuf, sizeof(errbuf)) != 0 ||
                menu_load() != 0 || menu_len != whole || block_put(check) != 0 ||
                !(check ? fsck_block(&from, &to) : trial_block(&from, &to)) ||
                memcmp(menu, text, whole) != 0 || from > whole + 1 || to != menu_len;

            if (wrong) {
                fprintf(stderr, "  FAIL: %s behind a user's menu cut at %u\n",
                        check ? "recovery's check" : "a trial root", (unsigned)n);
                bad++;
            }
        }
    }
    if (block_put(0) != 0 || !trial_block(&from, &to) || !fsck_block(&from, &to) ||
        memcmp(menu, text, len) != 0) {
        fprintf(stderr, "  FAIL: both blocks behind a user's whole menu\n");
        bad++;
    }
    close(devfd);
    devfd = -1;
    return bad;
}

/** Make the volume anew, and with `room` at 0 give it an empty /boot/boot.bak,
 *  so that `bootctl` cannot make the menu's copy and writes the slot in
 *  place. */
static void volume_make(int room)
{
    const char *argv[] = {host_tool_path("mkfatfixture"), boot_partition, NULL};
    uint8_t dir[BOOTSLOT_SECTOR];
    off_t at;
    int fd, i, done;

    done = host_command(argv, NULL, NULL, NULL, 0) == 0 && open_volume() == 0;
    at = (off_t)bs.menu_dir * BOOTSLOT_SECTOR;
    close(devfd);
    devfd = -1;
    fd = open(boot_partition, O_RDWR);
    done = done && pread(fd, dir, sizeof(dir), at) == (ssize_t)sizeof(dir);
    for (i = 0; i + 32 < BOOTSLOT_SECTOR && dir[i] != 0; i += 32) {
    }
    memcpy(dir + i, "BOOT    BAK\x20", 12);
    done = done && (room || pwrite(fd, dir, sizeof(dir), at) == (ssize_t)sizeof(dir));
    if (close(fd) != 0 || !done) {
        fprintf(stderr, "bootreturn_hosttest: the volume was not made\n");
        exit(1);
    }
}

/* The text of a row and its length, which a NUL in it does not end. */
#define TEXT(s) s, sizeof(s) - 1

#define USER      "set timeout=5\n"
#define MINE      "menuentry mine {\n    boot\n}\n"
#define IF_FSCK   "if [ \"${next_entry}\" = \"fsck\" ]; then\n"
#define FSCK_HEAD "# bootctl fsck: armed at 1766650000\n"
#define FSCK_TAIL "    boot\nfi\n# bootctl fsck: end\n"
#define ROOT_HEAD                                               \
    "# bootctl rootimage: one boot of a root image\n"           \
    "menuentry \"Rach2 once from the root image A\" --id t {\n" \
    "    boot\n"                                                \
    "}\n"
#define ROOT_IF  "if [ \"${next_entry}\" = \"trialroot\" ]; then\n    boot\nfi\n"
#define ROOT_END "# bootctl rootimage: end\n"
#define ROOT     ROOT_HEAD ROOT_IF ROOT_END
#define MINE_IF  "if\n    true; then\n    boot\nfi\n"

/* The blocks' lines as `bootctl` writes them, for the menus that have a part of
 * a block only, and comments that put a cut in one at a sector's start. */
#define LOAD_REST    "payload=auto; fi\n    boot\n"
#define TRIAL_NAME   "# bootctl rootimage: one boot of a root image\n"
#define TRIAL_SEARCH "    search --no-floppy --fs-uuid --set=root A-1\n"
#define TRIAL_LOAD                                                                     \
    TRIAL_SEARCH                                                                       \
    "    multiboot2 /boot/kernel rach2.rootimage=UUID=A-1:/r.img rach2.slot=trialroot" \
    " a=1\n    if [ \"$grub_platform\" = pc ]; then set gfx" LOAD_REST
#define TRIAL_ENTRY                                                                              \
    "menuentry \"Rach2 once from the root image UUID=A-1:/r.img\" --id trialroot {\n" TRIAL_LOAD \
    "}\n"
#define TRIAL_IF                                       \
    "if [ \"${next_entry}\" = \"trialroot\" ]; then\n" \
    "    set next_entry=\n    save_env next_entry\n" TRIAL_LOAD "fi\n"
#define CHECK_LOAD                                                                                 \
    TRIAL_SEARCH "    multiboot2 /boot/recovery rach2.root=ram rach2.slot=recovery rach2.fsck=A\n" \
                 "    module2 /boot/recovery.krffs\n"                                              \
                 "    if [ \"$grub_platform\" = pc ]; then set gfx" LOAD_REST                      \
                 "fi\n# bootctl fsck: end\n"
#define CHECK_SET "    set next_entry=\n    save_env next_entry\n" CHECK_LOAD
#define PAD8      "########"
#define PAD64     PAD8 PAD8 PAD8 PAD8 PAD8 PAD8 PAD8 PAD8
#define PAD384    PAD64 PAD64 PAD64 PAD64 PAD64 PAD64

/* Menus as a write that was cut off, or a person, may have left them in the
 * slot, and what is read of each. */
static const struct {
    const char *name;
    const char *text;
    uint32_t len;
    const char *left;
    uint32_t left_len;
} left_rows[] = {
    {"a block with its last line and an open if",
     TEXT(USER FSCK_HEAD IF_FSCK "    set next_entry=\n" IF_FSCK FSCK_TAIL), TEXT(USER)},
    {"an entry behind a block without its last line", TEXT(USER ROOT_HEAD ROOT_IF MINE),
     TEXT(USER MINE)},
    {"an entry behind a block without its if", TEXT(USER ROOT_HEAD MINE), TEXT(USER MINE)},
    {"a block with one letter of its if", TEXT(USER ROOT_HEAD "i"), TEXT(USER)},
    {"a block without its last line before a whole one", TEXT(USER ROOT_HEAD MINE ROOT),
     TEXT(USER MINE ROOT)},
    {"an entry behind two whole blocks", TEXT(USER ROOT ROOT MINE), TEXT(USER ROOT ROOT MINE)},
    {"an entry behind a block, with Windows line ends",
     TEXT("# bootctl fsck: armed at 1\r\n# bootctl fsck: end\r\nset a=1\r\n"),
     TEXT("# bootctl fsck: armed at 1\r\n# bootctl fsck: end\r\nset a=1\r\n")},
    {"a quote behind a NUL", TEXT("echo it\0's\n" USER), TEXT("echo it\0's\n" USER)},
    {"an if whose line a NUL ends", TEXT(USER "if true; then\0; fi\n" MINE), TEXT(USER)},
    {"a line of NULs behind a backslash", TEXT("echo a \\\n\0\0\0"), TEXT("echo a \\\n\0\0\0")},
    {"a line with no indent in a block without its last line",
     TEXT(USER FSCK_HEAD IF_FSCK "arch a\n    multiboot2 /boot/recovery\n    boot\nfi\n" MINE),
     TEXT(USER MINE)},
    {"a person's if, alone on its line, behind a block without its last line",
     TEXT(USER ROOT_HEAD ROOT_IF MINE_IF), TEXT(USER MINE_IF)},
    {"a person's comment behind a block without its last line",
     TEXT(USER ROOT_HEAD ROOT_IF "# mine\n" MINE), TEXT(USER "# mine\n" MINE)},
    {"a command behind the last one of a block without its last line",
     TEXT(USER ROOT_HEAD "if [ \"${next_entry}\" = \"trialroot\" ]; then\n    boot\nfi; echo b\n"),
     TEXT(USER " echo b\n")},
    {"the start of one block and the end of the other",
     TEXT(USER PAD384 PAD8 PAD8 PAD8 "\n" FSCK_HEAD IF_FSCK "    save_env ne" LOAD_REST
                                     "}\n" TRIAL_IF ROOT_END MINE),
     TEXT(USER PAD384 PAD8 PAD8 PAD8 "\n" MINE)},
    {"a person's entry between the two",
     TEXT(USER FSCK_HEAD IF_FSCK "    boot\nfi\n" MINE ROOT_IF ROOT_END), TEXT(USER MINE)},
    {"a last line alone", TEXT(USER ROOT_END MINE), TEXT(USER MINE)},
    {"a last line that has no newline", TEXT(USER ROOT_HEAD "# bootctl rootimage: end"),
     TEXT(USER ROOT_HEAD "# bootctl rootimage: end")},
    {"a line joined to a whole block", TEXT(USER "echo a \\\n" ROOT), TEXT(USER ROOT)},
    {"the end of a line joined to a whole block, and an entry behind it",
     TEXT("set a=1; echo a \\\n" FSCK_HEAD IF_FSCK FSCK_TAIL MINE),
     TEXT("set a=1; \n#######\n" FSCK_HEAD IF_FSCK FSCK_TAIL MINE)},
    {"an if of a person's around a whole block", TEXT(USER "if true; then\n" ROOT "fi\n" MINE),
     TEXT(USER "if true; then\n" ROOT "fi\n" MINE)},
    {"a line joined to a block without its last line",
     TEXT(USER "echo a \\\n" FSCK_HEAD IF_FSCK "    boot\nfi\n"), TEXT(USER)},
};

/** How many lines of `menu` begin with `line`. */
static int menu_count(const char *line)
{
    uint32_t at;
    int n = 0;

    for (at = menu_line(0, line); at < menu_len; at = menu_line(menu_next(at), line)) {
        n++;
    }
    return n;
}

/** Whether no command is open in `menu` before its first line that begins with
 *  `line`, so that GRUB runs what stands there. */
static int menu_clear(const char *line)
{
    uint32_t len = menu_len, at = menu_line(0, line);
    int clear;

    menu_len = at;
    clear = script_read(0, 0) == at;
    menu_len = len;
    return clear;
}

/** Whether GRUB runs a `boot` of `menu` as it reads it, one that is in no `if`,
 *  entry or function, so that each start goes there and shows no menu. */
static int menu_boots(void)
{
    uint32_t at = 0, next, p;

    while (at < menu_len && (next = script_read(at, 1)) > at) {
        for (p = at; p < next && (menu[p] == '#' || isspace(menu[p]));) {
            p = menu[p] == '#' ? menu_next(p) : p + 1;
        }
        if (next - p > 4 && memcmp(menu + p, "boot", 4) == 0 && !isalnum(menu[p + 4])) {
            return 1;
        }
        at = next;
    }
    return 0;
}

/** Read each menu of `left_rows` from the slot, and put both of bootctl's
 *  blocks in, of which the menu then has one each, whatever it had before, and
 *  the last lines that had no block. Returns how many rows failed. */
static int read_rows(void)
{
    uint32_t i;
    int bad = 0, trial, check;

    if (open_slot() != 0) {
        return 1;
    }
    for (i = 0; i < sizeof(left_rows) / sizeof(left_rows[0]); i++) {
        if (bootslot_write_menu(&bs, (const uint8_t *)left_rows[i].text, left_rows[i].len, errbuf,
                                sizeof(errbuf)) != 0 ||
            menu_load() != 0) {
            fprintf(stderr, "  FAIL: %s: the menu was not read\n", left_rows[i].name);
            bad++;
            continue;
        }
        menu_pack(); /* the comments in place of what was taken out */
        trial = 1 + menu_count(TRIAL_END) - menu_count(TRIAL_BEGIN);
        check = 1 + menu_count(FSCK_END) - menu_count(FSCK_BEGIN);
        if (menu_len != left_rows[i].left_len || memcmp(menu, left_rows[i].left, menu_len) != 0 ||
            menu_load() != 0 || block_put(0) != 0 || block_put(1) != 0 ||
            menu_count(TRIAL_BEGIN) != 1 || menu_count(TRIAL_END) != trial ||
            menu_count(FSCK_BEGIN) != 1 || menu_count(FSCK_END) != check ||
            !menu_clear(TRIAL_BEGIN) || !menu_clear(FSCK_BEGIN) ||
            menu_open((const char *)menu, menu_len) != 0) {
            fprintf(stderr, "  FAIL: %s\n", left_rows[i].name);
            bad++;
        }
    }
    close(devfd);
    devfd = -1;
    return bad;
}

/* Menus in which GRUB runs a part of a block at every start, and what the next
 * command that writes the disk leaves of each in the slot, without the comments
 * that say what was taken out. */
static const struct {
    const char *name;
    const char *text, *left;
    int notes;
} mend_rows_of[] = {
    {"a line joined to recovery's check", USER "echo a \\\n" FSCK_HEAD IF_FSCK FSCK_TAIL,
     USER FSCK_HEAD IF_FSCK FSCK_TAIL, 1},
    {"the same with an entry behind it", USER "echo a \\\n" FSCK_HEAD IF_FSCK FSCK_TAIL MINE,
     USER "########\n" FSCK_HEAD IF_FSCK FSCK_TAIL MINE, 1},
    {"the end of a trial root", USER MINE "    save_env next_entry\n" TRIAL_LOAD "fi\n" ROOT_END,
     USER MINE, 1},
    {"the end of a check", USER MINE CHECK_LOAD, USER MINE, 1},
    {"the end of a block in front of an entry", USER CHECK_LOAD MINE, USER MINE, 1},
    {"the end of a block behind the start of a comment",
     USER PAD384 PAD64 PAD8 PAD8 PAD8 PAD8 PAD8
     "#######\n# h2 once from the root image UUID=A-1:/r.img\" --id trialroot {\n" TRIAL_LOAD
     "}\n" TRIAL_IF ROOT_END MINE,
     USER PAD384 PAD64 PAD8 PAD8 PAD8 PAD8 PAD8 "#######\n# \n" MINE, 1},
    {"the end of a block that ends a person's entry",
     USER "menuentry two {\n    linux /v\n" TRIAL_SEARCH "    boot\n}\n" TRIAL_IF ROOT_END, USER,
     1},
    {"a trial root without its first line", USER TRIAL_ENTRY TRIAL_IF ROOT_END, USER TRIAL_ENTRY,
     2},
    {"a check behind three letters of an entry",
     USER PAD384 PAD64 "\n" TRIAL_NAME "men"
                       "entry}\" = \"fsck\" ]; then\n" CHECK_SET,
     USER PAD384 PAD64 "\n", 1},
    {"a check cut in its first line",
     USER PAD384 PAD64 PAD8 PAD8
     "####\n# bootctl fsck: armed at 1766ve_env next_entry\n" CHECK_LOAD,
     USER PAD384 PAD64 PAD8 PAD8 "####\n", 1},
    {"the end of an entry of a person's", USER "    linux /v\n    boot\n}\n" MINE,
     USER "    linux /v\n    boot\n}\n" MINE, 1},
    {"the same with no kernel", USER "    boot\n}\n" MINE, USER "    boot\n}\n" MINE, 0},
    {"a person's kernel started at once", USER "linux /v\nboot\n" MINE,
     USER "linux /v\nboot\n" MINE, 0},
    {"whole blocks", USER TRIAL_NAME TRIAL_ENTRY TRIAL_IF ROOT_END FSCK_HEAD IF_FSCK CHECK_SET MINE,
     USER TRIAL_NAME TRIAL_ENTRY TRIAL_IF ROOT_END FSCK_HEAD IF_FSCK CHECK_SET MINE, 0},
    {"a whole menu", USER FSCK_HEAD IF_FSCK FSCK_TAIL MINE, USER FSCK_HEAD IF_FSCK FSCK_TAIL MINE,
     0},
};

/** Whether GRUB would run the entry MINE in every slot that `kept` has, each as
 *  a loss of power behind one write leaves it. */
static int kept_mine(void)
{
    int i, clear = 1;

    for (i = 0; i < kept_count; i++) {
        memcpy(menu, kept[i], SLOT_BYTES);
        for (menu_len = SLOT_BYTES; menu_len > 0 && menu[menu_len - 1] == '#'; menu_len--) {
        }
        clear &= menu_count("menuentry mine {") == 1 && menu_clear("menuentry mine {");
    }
    return clear;
}

/** With each menu of `mend_rows_of` in the slot, open the disk for `status`,
 *  which leaves it, and for a command that writes, which mends it, and run
 *  `mend`, which does that alone. A whole menu is not written. An entry behind
 *  what is taken out is there after each write. Returns how many rows fail. */
static int mend_rows(void)
{
    static const char *const ways[] = {"read", "opened for a command", "mended"};
    uint32_t i, size;
    int bad = 0, way, wrong;

    for (i = 0; i < 3 * sizeof(mend_rows_of) / sizeof(mend_rows_of[0]); i++) {
        const char *text = mend_rows_of[i / 3].text, *left = mend_rows_of[i / 3].left;

        way = (int)(i % 3);
        size = (uint32_t)strlen(text);
        wrong = open_volume() != 0 ||
                bootslot_write_menu(&bs, (const uint8_t *)text, size, errbuf, sizeof(errbuf)) != 0;
        close(devfd);
        kept_count = 0;
        kept_on = 1;
        wrong |= way == 0   ? open_partition(O_RDONLY) != 0 || slot_read() != 0 || menu_read() != 0
                 : way == 1 ? open_slot() != 0
                            : cmd_mend() != 0;
        kept_on = 0;
        wrong |= note_count != mend_rows_of[i / 3].notes ||
                 (strcmp(text, left) == 0 && kept_count != 0) ||
                 (strstr(text, "menuentry mine {") != NULL && !kept_mine()) ||
                 bootslot_read_menu(&bs, menu, errbuf, sizeof(errbuf)) != 0;
        close(devfd);
        devfd = -1;
        for (menu_len = bs.menu.size; menu_len > 0 && menu[menu_len - 1] == '#'; menu_len--) {
        }
        menu_pack();
        left = way == 0 ? text : left;
        if (wrong || menu_len != strlen(left) || memcmp(menu, left, menu_len) != 0) {
            fprintf(stderr, "  FAIL: %s, %s\n", mend_rows_of[i / 3].name, ways[way]);
            bad++;
        }
    }
    return bad;
}

/** Put `text` at the end of the menu slot, as a person's edit does. Returns 0,
 *  or -1. */
static int person_put(const char *text)
{
    return menu_load() != 0 || menu_add(text, strlen(text), "a person's entry") != 0 ||
                   bootslot_write_menu(&bs, menu, menu_len, errbuf, sizeof(errbuf)) != 0
               ? -1
               : 0;
}

/* How each thing of a person's begins that `behind_rows` has in the slot: one
 * in front of the blocks, and three pieces behind them. */
static const char *const heads[] = {"set timeout=5\n", "menuentry 'my", "menuentry two",
                                    "set mine=2\n", "menuentry three"};
#define HEADS 5

/** Make the slot of `behind_rows`: a line, the trial root's block, an entry,
 *  recovery's check, another, the line of the volumes left with faults, and a
 *  third. Returns 0, or -1. */
static int behind_put(void)
{
    static const char left[] = "01234567-89ab-cdef-0123-456789abcdef";

    if (open_slot() != 0 || bootslot_write_menu(&bs, (const uint8_t *)USER, sizeof(USER) - 1,
                                                errbuf, sizeof(errbuf)) != 0) {
        return -1;
    }
    if (menu_load() != 0 || block_put(0) != 0 ||
        person_put(
            "menuentry 'my \"one\"' {\n    linux /vmlinuz a=1 \\\n        b=2\n    boot\n}\n") !=
            0 ||
        menu_load() != 0 || block_put(1) != 0 ||
        person_put("menuentry two {\n    boot\n}\nset mine=2\n") != 0) {
        return -1;
    }
    return menu_load() != 0 || left_put(left) != 0 || menu_store() != 0
               ? -1
               : person_put("menuentry three { boot; }\n");
}

/** Check the slot as each write kept it: GRUB would run each of `heads`, once,
 *  and start no block by itself. Returns how many checks failed. */
static int kept_rows(void)
{
    int n, i, bad = 0;

    for (n = 0; n < kept_count; n++) {
        memcpy(menu, kept[n], SLOT_BYTES);
        menu_len = SLOT_BYTES;
        if (menu_boots()) {
            fprintf(stderr, "  FAIL: a loss of power behind write %d starts a block\n", n + 1);
            bad++;
        }
        for (i = 0; i < HEADS; i++) {
            if (menu_count(heads[i]) != 1 || !menu_clear(heads[i])) {
                fprintf(stderr, "  FAIL: a loss of power behind write %d loses %s\n", n + 1,
                        heads[i]);
                bad++;
            }
        }
    }
    return bad;
}

/** How many of `menu`'s two blocks are not in it once, for GRUB to run. */
static int block_faults(void)
{
    return (menu_count(TRIAL_BEGIN) != 1 || !menu_clear(TRIAL_BEGIN)) +
           (menu_count(FSCK_BEGIN) != 1 || !menu_clear(FSCK_BEGIN));
}

/**
 * Replace both of bootctl's blocks and take the line of the volumes left with
 * faults out, where a person has put an entry behind each: no write loses an
 * entry (`kept_rows`), and all end where they were. Then replace them with one
 * more line behind each time, until the slot has no room for the comments left
 * in the blocks' places: the comments go, and the blocks and lines are there.
 * Returns how many checks failed.
 */
static int behind_rows(void)
{
    uint32_t at[HEADS];
    int i, bad = behind_put() != 0;

    for (i = 0; i < HEADS; i++) {
        at[i] = menu_line(0, heads[i]);
    }
    kept_on = 1;
    bad += menu_load() != 0 || left_put("") != 0 || block_put(0) != 0 || block_put(1) != 0 ||
           block_put(1) != 0 || block_put(0) != 0;
    kept_on = 0;
    for (i = 0; i < HEADS; i++) {
        bad += menu_line(0, heads[i]) != at[i];
    }
    bad += block_faults() + (kept_count < 20) + kept_rows();
    bad += menu_load() != 0;
    for (i = 0; i < 6; i++) {
        bad += block_put(i % 2) != 0 || person_put("set mine=3\n") != 0 || menu_load() != 0;
    }
    bad += block_faults() + (menu_count("set mine=3\n") != 6);
    close(devfd);
    devfd = -1;
    if (bad) {
        fprintf(stderr, "  FAIL: entries of a person's behind blocks: %d\n", bad);
    }
    return bad;
}

/** `bootctl config` of a menu whose last line has no newline: one is added
 * between its last word and the slot's padding, and a menu that fills the slot,
 * behind which there is no padding, is written as it is. Returns how many
 * checks failed. */
static int config_rows(void)
{
    static const char text[] = "if true; then\n  set a=1\nfi";
    static uint8_t full[MENU_MAX];
    const char *path = fix_path("menu.cfg");
    size_t len = sizeof(text) - 1, size, put;
    int whole, bad = 0;
    FILE *f;

    memset(full, 'x', sizeof(full));
    for (whole = 0; whole < 2; whole++) {
        size = whole ? bs.menu.size : len;
        f = fopen(path, "wb");
        put = f ? fwrite(whole ? (const char *)full : text, 1, size, f) : 0;
        if (!f || fclose(f) != 0 || put != size || cmd_config(path, 0) != 0 ||
            bootslot_read_menu(&bs, menu, errbuf, sizeof(errbuf)) != 0 ||
            memcmp(menu, whole ? (const char *)full : text, size) != 0 ||
            (!whole && (menu[len] != '\n' || menu[len + 1] != '#'))) {
            fprintf(stderr, "  FAIL: config of a menu %s\n",
                    whole ? "that fills the slot" : "without a last newline");
            bad++;
        }
        close(devfd);
        devfd = -1;
    }
    return bad;
}

/**
 * Put each block behind the longest menu this tool reads, which has no newline
 * at its end. Both are refused, and the sanitizer sees a write past the buffer.
 * Returns the number of blocks that went in.
 */
static int full_rows(void)
{
    int check, bad = 0;

    for (check = 0; check < 2; check++) {
        memset(menu, 'x', MENU_MAX);
        menu_len = MENU_MAX;
        if (block_put(check) == 0) {
            fprintf(stderr, "  FAIL: a full menu took a block: %d\n", check);
            bad++;
        }
    }
    return bad;
}

/** What `bootctl status` prints of a block's boot words is the word alone, with
 *  either kind of line end behind it. Returns how many checks failed. */
static int word_rows(void)
{
    static const char *const texts[] = {"    multiboot2 /k rach2.fsck=U,V\r\n    boot\r\n",
                                        "    multiboot2 /k rach2.fsck=U,V\n    boot\n",
                                        "    multiboot2 /k rach2.fsck=U,V a=1\n",
                                        "    multiboot2 /k rach2.fsck=U,V"};
    uint32_t i, at;
    int len, bad = 0;

    for (i = 0; i < sizeof(texts) / sizeof(texts[0]); i++) {
        menu_len = (uint32_t)strlen(texts[i]);
        memcpy(menu, texts[i], menu_len);
        if (!menu_boot_word("rach2.fsck=", 0, menu_len, &at, &len) || at != 18 || len != 14) {
            fprintf(stderr, "  FAIL: a boot word that status prints: %u\n", (unsigned)i);
            bad++;
        }
    }
    return bad + menu_boot_word("rach2.rootimage=", 0, menu_len, &at, &len);
}

/** Run the rows. Returns 1 when a check failed, else 0. */
int main(void)
{
    unsigned i;
    int fails = 0, room;

    boot_partition = fix_path("boot.img");
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fails += run(&rows[i]);
    }
    fails += cut_rows(0) + cut_rows(1);
    for (i = 0; i < 4; i++) {
        fails += user_rows(marked_menus[i / 2], (int)(i % 2));
    }
    fails += read_rows();
    for (room = 0; room < 2; room++) {
        volume_make(room);
        fails += mend_rows();
        fails += behind_rows();
        fails += (open_volume() != 0) + (bs.have_spare != (room ? 1 : -1));
        close(devfd);
        devfd = -1;
    }
    fails += word_rows();
    fails += full_rows();
    fails += config_rows();
    if (fails == 0) {
        fix_passed();
    }
    printf("bootreturn_hosttest: %s\n", fails ? "FAIL" : "pass");
    return fails != 0;
}

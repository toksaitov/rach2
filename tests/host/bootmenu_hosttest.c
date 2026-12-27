/**
 * bootmenu_hosttest.c: the boot menu at each write of `bootctl`, as a loss of
 * power there leaves it: an update of a menu, of a full one and of one with a
 * kept copy, the making of that copy, and a damaged menu that is put back from
 * it.
 *
 * host-tools: mkfatfixture
 * host-deps: tests/host/compat/command_host.c tools/etude/capture.c
 * host-deps: tools/etude/posix/exec.c tools/etude/posix/keeper.c
 * host-deps: tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include -DFIXTURE_NO_MAIN
 * host-deps: utils/bootslot.c utils/bootverb.c utils/grubslot.c
 * host-deps: tests/host/mkfatfixture.c
 * host-deps: tests/host/compat/fixdir_host.c
 *
 * `utils/bootctl.c` is included whole and works on a FAT32 image in a file.
 * Each write it makes is kept, sector by sector, and the image is then built
 * again as it was behind each of them. There the menu is read as GRUB reads it,
 * by its name through the first FAT, by a reader of this file's own; the volume
 * is judged by mkfatfixture's checker; and the command is run once more, which
 * must end as if nothing had happened.
 */
#include <sys/types.h>
#include <unistd.h>

static ssize_t image_write(int fd, const void *buf, size_t len);

#define main  bootctl_main
#define write image_write
#include "../../utils/bootctl.c"
#undef write
#undef main

#include "command_host.h"
#include "fixdir_host.h"
#include "mkfatfixture.h"

#define IMAGE_BYTES (8192 * 512)
#define SLOT_BYTES  8192
#define WRITES_MAX  512

/* The menu slot and its kept copy, as their directory entries have them. */
#define MENU_NAME "BOOT    CFG"
#define COPY_NAME "BOOT    BAK"

/* The writes of one sector since `write_count` was 0, which are kept in
 * `writes` while `keeping`, and what becomes of the one numbered `fault_at`,
 * from 1: FAULT_DROP reports it done and FAULT_FAIL reports an error, neither
 * storing anything. */
enum { FAULT_NONE, FAULT_DROP, FAULT_FAIL };
static struct {
    uint32_t lba;
    uint8_t data[BOOTSLOT_SECTOR];
} writes[WRITES_MAX];
static int write_count, keeping, fault_at, fault;

static int fails;

/** Count a failed check of the case `name` and print it. */
static void failed(const char *name, const char *what, int at)
{
    fprintf(stderr, "  FAIL: %s: %s (write %d)\n", name, what, at);
    fails++;
}

/** The write that `bootctl.c` calls. */
static ssize_t image_write(int fd, const void *buf, size_t len)
{
    off_t at = lseek(fd, 0, SEEK_CUR);
    size_t done;

    for (done = 0; done < len; done += BOOTSLOT_SECTOR, write_count++) {
        const uint8_t *from = (const uint8_t *)buf + done;

        if (fault != FAULT_NONE && write_count + 1 == fault_at) {
            if (fault == FAULT_DROP) {
                lseek(fd, BOOTSLOT_SECTOR, SEEK_CUR);
                continue;
            }
            write_count++;
            errno = EIO;
            return -1;
        }
        if (write(fd, from, BOOTSLOT_SECTOR) != BOOTSLOT_SECTOR) {
            return -1;
        }
        if (keeping && write_count < WRITES_MAX) {
            writes[write_count].lba = (uint32_t)(at / BOOTSLOT_SECTOR + done / BOOTSLOT_SECTOR);
            memcpy(writes[write_count].data, from, BOOTSLOT_SECTOR);
        }
    }
    return (ssize_t)len;
}

/** Read the image file into `image`, or write it from there with `put`. */
static void image_move(uint8_t *volume, int put)
{
    int fd = open(boot_partition, put ? O_WRONLY : O_RDONLY);
    ssize_t n = fd < 0 ? -1 : put ? write(fd, volume, IMAGE_BYTES) : read(fd, volume, IMAGE_BYTES);

    if (n != IMAGE_BYTES || close(fd) != 0) {
        fprintf(stderr, "bootmenu_hosttest: the image was not read or written\n");
        exit(1);
    }
}

/** Make the image anew with mkfatfixture's option `option`. */
static void fixture(const char *option)
{
    const char *argv[] = {host_tool_path("mkfatfixture"), boot_partition, option, NULL};

    if (host_command(argv, NULL, NULL, NULL, 0) != 0) {
        fprintf(stderr, "bootmenu_hosttest: the fixture was not made\n");
        exit(1);
    }
}

/** The byte of `image` at which `cluster` begins. */
static uint32_t cluster_at(const uint8_t *volume, uint32_t cluster)
{
    uint32_t reserved = volume[14] + 256u * volume[15], fat = volume[36] + 256u * volume[37];

    return (reserved + 2 * fat + (cluster - 2) * volume[13]) * BOOTSLOT_SECTOR;
}

/** The first cluster of the directory entry `e`. */
static uint32_t entry_first(const uint8_t *e)
{
    return e[26] + 256u * e[27] + 65536u * e[20];
}

/** The place in `image` of the entry `name` in the directory of one cluster at
 *  `cluster`, or 0 when it has none. */
static uint32_t entry_at(const uint8_t *volume, uint32_t cluster, const char *name)
{
    uint32_t at = cluster_at(volume, cluster), end = at + volume[13] * BOOTSLOT_SECTOR;

    for (; at < end && volume[at] != 0; at += 32) {
        if (memcmp(volume + at, name, 11) == 0) {
            return at;
        }
    }
    return 0;
}

/** Read the file `name` of /BOOT into `out`, SLOT_BYTES of it, as GRUB finds
 *  it: by its name and the first FAT. Returns whether it is there, of that size
 *  and with a chain as long. */
static int file_get(const uint8_t *volume, const char *name, uint8_t *out)
{
    uint32_t boot = entry_at(volume, 2, "BOOT       "), at, cluster, n, each;
    const uint8_t *fat = volume + (volume[14] + 256u * volume[15]) * BOOTSLOT_SECTOR, *e;

    at = boot ? entry_at(volume, entry_first(volume + boot), name) : 0;
    if (!at || volume[at + 28] + 256u * volume[at + 29] != SLOT_BYTES) {
        return 0;
    }
    each = volume[13] * BOOTSLOT_SECTOR;
    cluster = entry_first(volume + at);
    for (n = 0; n < SLOT_BYTES; n += each) {
        if (cluster < 2 || cluster >= 0x0FFFFFF8u) {
            return 0;
        }
        memcpy(out + n, volume + cluster_at(volume, cluster), each);
        e = fat + cluster * 4;
        cluster = e[0] + 256u * e[1] + 65536u * e[2] + 16777216u * (e[3] & 15u);
    }
    return cluster >= 0x0FFFFFF8u;
}

/** Whether the slot's bytes `slot` have `text`, as whole lines of it. */
static int menu_text_has(const uint8_t *slot, const char *text)
{
    size_t n = strlen(text), at;

    for (at = 0; at + n <= SLOT_BYTES; at++) {
        if ((at == 0 || slot[at - 1] == '\n') && memcmp(slot + at, text, n) == 0) {
            return 1;
        }
    }
    return 0;
}

/** Whether the file `name` of `image` is the menu `text`, `size` bytes, and `#`
 *  behind it. */
static int file_is(const uint8_t *volume, const char *name, const char *text, size_t size)
{
    static uint8_t have[SLOT_BYTES];
    size_t n;

    if (!file_get(volume, name, have) || memcmp(have, text, size) != 0) {
        return 0;
    }
    for (n = size; n < SLOT_BYTES && have[n] == '#'; n++) {
    }
    return n == SLOT_BYTES;
}

/** Put `text`, `size` bytes, in the clusters of the file `name`, as an older
 *  `bootctl` or another system leaves the menu. */
static void file_put(uint8_t *volume, const char *name, const char *text, size_t size)
{
    uint32_t boot = entry_at(volume, 2, "BOOT       "), cluster;
    uint32_t each = volume[13] * BOOTSLOT_SECTOR, n;
    uint8_t slot[SLOT_BYTES];

    memset(slot, '#', sizeof(slot));
    memcpy(slot, text, size);
    cluster = entry_first(volume + entry_at(volume, entry_first(volume + boot), name));
    for (n = 0; n < SLOT_BYTES; n += each, cluster++) {
        memcpy(volume + cluster_at(volume, cluster), slot + n, each);
    }
}

/* What a case runs: a command that puts the trial root's block in the menu,
 * `booted`, `mend` or `status`. Each returns 0 when the command did. */
static int run_trial(void)
{
    char tokens[400];

    snprintf(tokens, sizeof(tokens), " %0*d", 380, 0);
    return open_slot() != 0 || menu_load() != 0 ||
           write_trial_menu("UUID=ABCD-1234:/root.img", "ABCD-1234", tokens) != 0;
}

/* What the last command that `quiet` ran has printed. */
static char said[65536];

/** Run `run` with its output in `said`, and close the partition that it opened.
 *  Returns what it did. */
static int quiet(int (*run)(void))
{
    const char *path = fix_path("said");
    int out, err, fd, rc;
    ssize_t n;

    fflush(stdout);
    fflush(stderr);
    out = dup(1);
    err = dup(2);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    dup2(fd, 1);
    dup2(fd, 2);
    rc = run();
    fflush(stdout);
    fflush(stderr);
    dup2(out, 1);
    dup2(err, 2);
    close(out);
    close(err);
    n = pread(fd, said, sizeof(said) - 1, 0);
    said[n > 0 ? n : 0] = '\0';
    close(fd);
    if (devfd >= 0) {
        close(devfd);
    }
    devfd = -1;
    return rc;
}

/** Whether the checker finds nothing in `image` but what a loss of power in the
 *  making of the copy may leave: clusters that no file has, and with `cut` the
 *  FATs different and the count of free clusters behind. */
static int volume_ok(const uint8_t *volume, int cut)
{
    static char out[4096];
    const char *line, *next;

    if (mkfatfixture_check(volume, IMAGE_BYTES, 0, out, sizeof(out)) == 0) {
        return 1;
    }
    for (line = out; *line != '\0'; line = next) {
        next = strchr(line, '\n') + 1;
        if (strncmp(line, "check: lost: ", 13) != 0 && strncmp(line, "check: FAIL: ", 13) != 0 &&
            strncmp(line, "check: fsinfo: free count ", 26) != 0 &&
            (!cut || strncmp(line, "check: mirrors differ: ", 23) != 0)) {
            fprintf(stderr, "%.*s", (int)(next - line), line);
            return 0;
        }
    }
    return 1;
}

#define USER "set timeout=5\n"
#define MINE "menuentry mine {\n    linux /vmlinuz root=/dev/sda2 quiet\n    boot\n}\n"
#define LAST "menuentry last {\n    linux /last\n    boot\n}\n"

/** Put in `text` the menu of a person who has entries behind the trial root's
 *  block. With `full` there are as many that the block, as long as it is now,
 *  has room only where the comment of an earlier one stands. Returns its
 *  size. */
static size_t person_menu(char *text, int full)
{
    size_t n = (size_t)sprintf(text, USER);
    int i;

    for (i = 0; full && n < 4500; i++) {
        n += (size_t)sprintf(text + n, "menuentry before%d {\n    linux /v a=%0100d\n    boot\n}\n",
                             i, i);
    }
    if (full) {
        n += (size_t)sprintf(text + n, "%s", TAKEN_BEGIN);
        memset(text + n, '#', 2000);
        n += 2000;
        n += (size_t)sprintf(text + n, "\n");
        for (i = 0; n < 7600; i++) {
            n += (size_t)sprintf(text + n, "menuentry behind%d {\n    linux /b\n    boot\n}\n", i);
        }
    } else {
        n += (size_t)sprintf(text + n,
                             "%smenuentry \"Rach2 once from the root image A\" --id trialroot {\n"
                             "    boot\n}\nif [ \"${next_entry}\" = \"trialroot\" ]; then\n"
                             "    boot\nfi\n%s",
                             TRIAL_BEGIN, TRIAL_END);
    }
    return n + (size_t)sprintf(text + n, MINE);
}

/* The cases of a menu that is written: the volume, the menu, what runs before,
 * and what is cut. A `booted` that cannot make the copy says so and does not
 * fail. */
static const struct cut_case {
    const char *name, *option;
    int full;
    int (*before)(void), (*run)(void);
} cut_cases[] = {
    {"a menu without a copy", "--fsinfo", 0, NULL, run_trial},
    {"a full menu without a copy", "--fsinfo", 1, NULL, run_trial},
    {"a full menu with its copy", "--fsinfo", 1, cmd_booted, run_trial},
    {"a full menu in clusters of 4 KiB", "--junk8", 1, NULL, run_trial},
    {"the copy that a start makes", "--junk8", 0, NULL, cmd_booted},
};
#define CUT_CASES ((int)(sizeof(cut_cases) / sizeof(cut_cases[0])))

/* The volume and the menu of the case under test, before its command and
 * after. */
static uint8_t first[IMAGE_BYTES], volume[IMAGE_BYTES], again[IMAGE_BYTES];
static uint8_t was[SLOT_BYTES], is[SLOT_BYTES];

/** Whether GRUB has the old menu or the new one in `on`, whole. */
static int menu_either(const uint8_t *on)
{
    static uint8_t have[SLOT_BYTES];

    return file_get(on, MENU_NAME, have) &&
           (memcmp(have, was, SLOT_BYTES) == 0 || memcmp(have, is, SLOT_BYTES) == 0);
}

/** Run the command of `c` once more on the volume that the image file has.
 *  Returns whether it ends with the new menu, a kept copy of it and no fault in
 *  the volume. */
static int runs_again(const struct cut_case *c)
{
    static uint8_t have[SLOT_BYTES];
    int rc = quiet(c->run);

    image_move(again, 0);
    return rc == 0 && file_get(again, MENU_NAME, have) && memcmp(have, is, SLOT_BYTES) == 0 &&
           file_get(again, COPY_NAME, have) && memcmp(have, is, SLOT_BYTES) == 0 &&
           volume_ok(again, 0);
}

/**
 * Run the case `c` whole, and then judge the volume as a loss of power behind
 * each of its writes leaves it: GRUB has the old menu or the new one, whole;
 * the checker finds no fault of a file; and the command run on it ends with the
 * new menu and a kept copy of it. Then run it with each of its writes in turn
 * lost or refused: it says so, GRUB has either menu, and the next run ends
 * well.
 */
static void cut_rows(const struct cut_case *c)
{
    static char text[SLOT_BYTES + 512];
    size_t size = person_menu(text, c->full);
    int count, n;

    fixture(c->option);
    image_move(first, 0);
    file_put(first, MENU_NAME, text, size);
    image_move(first, 1);
    if (c->before && quiet(c->before) != 0) {
        failed(c->name, "the command before it fails", 0);
    }
    image_move(first, 0);
    write_count = 0;
    keeping = 1;
    if (quiet(c->run) != 0) {
        failed(c->name, "the command fails", 0);
    }
    keeping = 0;
    count = write_count < WRITES_MAX ? write_count : WRITES_MAX;
    image_move(volume, 0);
    if (count < 16 || !file_get(first, MENU_NAME, was) || !file_get(volume, MENU_NAME, is) ||
        !menu_text_has(is, MINE) || !file_is(volume, COPY_NAME, (char *)is, SLOT_BYTES)) {
        failed(c->name, "the menu lacks an entry or a kept copy", count);
    }
    if (mkfatfixture_check(volume, IMAGE_BYTES, 0, said, sizeof(said)) != 0) {
        failed(c->name, said, count);
    }

    memcpy(volume, first, IMAGE_BYTES);
    for (n = 0; n <= count; n++) {
        if (n > 0) {
            memcpy(volume + writes[n - 1].lba * (size_t)BOOTSLOT_SECTOR, writes[n - 1].data,
                   BOOTSLOT_SECTOR);
        }
        if (!menu_either(volume) || !volume_ok(volume, 1)) {
            failed(c->name, "a loss of power leaves GRUB neither menu whole", n);
        }
        image_move(volume, 1);
        if (!runs_again(c)) {
            failed(c->name, "a loss of power, and the next command does not end well", n);
        }
    }
    for (n = 2; n <= 2 * count + 1; n++) {
        image_move(first, 1);
        write_count = 0;
        fault_at = n / 2;
        fault = n % 2 ? FAULT_DROP : FAULT_FAIL;
        if (quiet(c->run) == 0 && strstr(said, "bootctl: ") == NULL) {
            failed(c->name, "nothing is said of a write that was not made", fault_at);
        }
        fault = FAULT_NONE;
        image_move(volume, 0);
        if (!menu_either(volume) || !volume_ok(volume, 1)) {
            failed(c->name, "a write that is not made leaves GRUB neither menu whole", fault_at);
        }
        if (!runs_again(c)) {
            failed(c->name, "a write that is not made, and the next command does not end well",
                   fault_at);
        }
    }
}

/* A person's menu, whose first sector ends in the line `set mine=2` and whose
 * second ends behind the first line of an entry. */
static char person[2 * SLOT_BYTES];

/** Fill `person`. */
static void person_make(void)
{
    size_t n = (size_t)sprintf(person, "%s%s", USER, MINE);

    memset(person + n, '#', 507 - n);
    n = 507 + (size_t)sprintf(person + 507, "\nset mine=2\nset yours=3\n%s", LAST);
    memset(person + n, '#', 1006 - n);
    sprintf(person + 1006, "\nmenuentry more {\n    linux /more\n    boot\n}\n");
}

#define REST "    linux /vmlinuz root=/dev/sda2 quiet\n    boot\n}\n"
#define END_OF_BLOCK                                              \
    "    search --no-floppy --fs-uuid --set=root A-1\n"           \
    "    multiboot2 /boot/kernel rach2.rootimage=UUID=A-1:/r.img" \
    " rach2.slot=trialroot a=1\n"                                 \
    "    if [ \"$grub_platform\" = pc ]; then set gfxpayload=auto; fi\n    boot\nfi\n"

/* What becomes of the menu at the next start: it is put back from its copy, it
 * stays and becomes the copy, or it stays and the copy too. */
enum { PUT_BACK, KEPT, LEFT };

/* Menus as the slot may have them beside a kept copy of `person`, or with none,
 * or one that a loss of power cut, what the next start does, and what it says.
 * With a `size` the text is that much of `person`. */
static const struct damage_case {
    const char *name, *text;
    size_t size;
    int copy; /* 1 for a whole one, 0 for none, -1 for one that was cut */
    int then;
    const char *says, *lost; /* a line that the copy has not, or NULL */
} damage_cases[] = {
    {"the rest of an entry", USER REST LAST, 0, 1, PUT_BACK, "at \"linux /vmlinuz", NULL},
    {"the rest of an entry behind a new one", USER "menuentry new {\n    boot\n}\n" REST LAST, 0, 1,
     PUT_BACK, "at \"linux /vmlinuz", "not in the kept copy: menuentry new {\n"},
    {"the rest of a block", USER MINE END_OF_BLOCK "# bootctl rootimage: end\n", 0, 1, PUT_BACK,
     "at \"search --no-floppy ", NULL},
    {"a line joined to a block",
     USER "echo a \\\n# bootctl fsck: armed at 1\nif [ \"${next_entry}\" = \"fsck\" ]; then\n"
          "    boot\nfi\n# bootctl fsck: end\n",
     0, 1, PUT_BACK, "at \"echo a", "not in the kept copy: echo a \\\n"},
    {"a menu cut in a line", person, 512, 1, PUT_BACK, "at \"set \"", NULL},
    {"a menu cut in an entry", person, 1024, 1, PUT_BACK, "at \"menuentry more {\"", NULL},
    {"a person's shorter menu", USER MINE, 0, 1, KEPT, "", NULL},
    {"a person's entry without an end", USER "menuentry open {\n    linux /x\n", 0, 1, LEFT,
     "\"menuentry open {\" has no end", NULL},
    {"the rest of an entry and a copy that was cut", USER REST LAST, 0, -1, LEFT,
     "is started at every start", NULL},
    {"the rest of an entry and no copy", USER REST LAST, 0, 0, LEFT, "is started at every start",
     NULL},
    {"the menu of a new disk", "# no menu staged\n", 0, 0, LEFT, "", NULL},
};

/** Make the volume of the case `c` in `first`: its menu in the slot, beside a
 *  copy that is whole, cut or absent. */
static void damage_volume(const struct damage_case *c, size_t size)
{
    fixture("--fsinfo");
    image_move(first, 0);
    file_put(first, MENU_NAME, person, strlen(person));
    image_move(first, 1);
    if (c->copy != 0 && quiet(cmd_booted) != 0) {
        failed(c->name, "the copy was not made", 0);
    }
    image_move(first, 0);
    file_put(first, MENU_NAME, c->text, size);
    if (c->copy < 0) {
        file_put(first, COPY_NAME, "# bootctl: a loss of power cut the write of this copy\n", 54);
    }
    image_move(first, 1);
}

/** Judge what the command numbered `way` said and left of the menu of case `c`;
 *  `damage_rows` has the commands. */
static void damage_menu(const struct damage_case *c, int way)
{
    const char *left = c->then == PUT_BACK ? person : c->text;
    int back = strstr(said, "its kept copy, boot.bak") != NULL, wrong;

    if (back != (c->then == PUT_BACK) || strstr(said, c->says) == NULL ||
        (way > 0 && c->lost && strstr(said, c->lost) == NULL) ||
        (way > 0 && !c->lost && strstr(said, "not in the kept copy: ") != NULL)) {
        failed(c->name, said, way);
    }
    if (way == 0) {
        wrong = write_count != 0 || memcmp(volume, first, IMAGE_BYTES) != 0;
    } else if (way < 3) {
        wrong = !file_is(volume, MENU_NAME, left, strlen(left));
    } else {
        wrong = !file_get(volume, MENU_NAME, is) || !menu_text_has(is, TRIAL_END) ||
                (back && memcmp(is, person, strlen(person)) != 0);
    }
    if (wrong) {
        failed(c->name, "the menu is not what it was to be", way);
    }
}

/**
 * With each menu of `damage_cases` in the slot, run `status`, which says what
 * is to come and writes nothing; `booted` and `mend`; and the command that puts
 * a block in. The menu is put back from its copy where that is what the case
 * says, and each line that the copy lacks is said.
 */
static void damage_rows(void)
{
    static int (*const runs[])(void) = {cmd_status, cmd_booted, cmd_mend, run_trial};
    static uint8_t copy[SLOT_BYTES];
    unsigned i;

    for (i = 0; i < 4 * sizeof(damage_cases) / sizeof(damage_cases[0]); i++) {
        const struct damage_case *c = &damage_cases[i / 4];
        size_t size = c->size ? c->size : strlen(c->text);
        int kept, way = i % 4;

        damage_volume(c, size);
        kept = file_get(first, COPY_NAME, copy);
        write_count = 0;
        if (quiet(runs[way]) != 0) {
            failed(c->name, "the command fails", way);
        }
        image_move(volume, 0);
        damage_menu(c, way);
        if ((way == 1 && c->then == KEPT && !file_is(volume, COPY_NAME, c->text, size)) ||
            (way == 1 && c->then == LEFT &&
             (file_get(volume, COPY_NAME, is) != kept ||
              (kept && memcmp(is, copy, SLOT_BYTES) != 0)))) {
            failed(c->name, "the copy is not what it was to be", way);
        }
        if (way == 3 && strstr(c->says, "has no end") != NULL &&
            strstr(said, "taken out:     linux /x\n") == NULL) {
            failed(c->name, "an entry goes in silence", way);
        }
    }
}

/** Set the entry of `cluster` in the FAT `which` of `image`, 0 or 1. */
static void fat_put(uint8_t *volume, int which, uint32_t cluster, uint32_t value)
{
    uint8_t *e = volume + (32 + which * 64) * BOOTSLOT_SECTOR + cluster * 4;
    int i;

    for (i = 0; i < 4; i++) {
        e[i] = (uint8_t)(value >> (8 * i));
    }
}

/**
 * Put a block in the menu of a volume that has no room for the copy: every
 * cluster taken, no place in the directory's sector, or an empty file of the
 * copy's name. The menu is written in place and nothing else is, and a
 * full menu says what a loss of power may do.
 */
static void room_rows(void)
{
    static const char *const names[] = {"no free cluster", "a full directory", "an empty boot.bak"};
    static char text[SLOT_BYTES + 512];
    uint32_t dir, c, at, n;
    int i, full;

    for (i = 0; i < 6; i++) {
        size_t size = person_menu(text, full = i % 2);

        fixture("--fsinfo");
        image_move(first, 0);
        file_put(first, MENU_NAME, text, size);
        dir = cluster_at(first, entry_first(first + entry_at(first, 2, "BOOT       ")));
        for (c = 2; i / 2 == 0 && c < 8034; c++) {
            if (memcmp(first + 32 * BOOTSLOT_SECTOR + c * 4, "\0\0\0", 4) == 0) {
                fat_put(first, 0, c, 0x0FFFFFFFu);
                fat_put(first, 1, c, 0x0FFFFFFFu);
            }
        }
        for (at = dir, n = 0; i / 2 > 0 && at < dir + BOOTSLOT_SECTOR; at += 32) {
            if (first[at] != 0 || (i / 2 == 2 && n > 0)) {
                continue;
            }
            memset(first + at, 0, 32);
            sprintf((char *)first + at, "EMPTY%c     ", 'A' + (int)n++);
            first[at + 11] = 0x20;
            if (i / 2 == 2) {
                memcpy(first + at, COPY_NAME, 11);
            }
        }
        image_move(first, 1);
        if (quiet(run_trial) != 0) {
            failed(names[i / 2], "the command fails", full);
        }
        image_move(volume, 0);
        if (!file_get(volume, MENU_NAME, is) || !menu_text_has(is, TRIAL_END) ||
            !menu_text_has(is, MINE) ||
            (strstr(said, "the disk has no room for a copy") != NULL) != full) {
            failed(names[i / 2], "the menu is not written in place", full);
        }
        file_put(first, MENU_NAME, (char *)is, SLOT_BYTES);
        if (memcmp(volume, first, IMAGE_BYTES) != 0) {
            failed(names[i / 2], "something but the menu was written", full);
        }
    }
}

/**
 * Open a volume whose second FAT has clusters taken that the first has free, in
 * one sector, which a command that writes makes the same again and one that
 * reads leaves, and in two, which is refused.
 */
static void fat_rows(void)
{
    int two, way;

    for (way = 0; way < 4; way++) {
        two = way / 2;
        fixture("--fsinfo");
        image_move(first, 0);
        fat_put(first, 1, 7000, 0x0FFFFFFFu);
        fat_put(first, 1, 7001, 0x0FFFFFFFu);
        if (two) {
            fat_put(first, 1, 7300, 0x0FFFFFFFu);
        }
        image_move(first, 1);
        if ((quiet(way % 2 ? cmd_mend : cmd_status) != 0) != two ||
            (strstr(said, "the two FAT copies disagree") != NULL) != two) {
            failed("FATs that differ", said, way);
        }
        image_move(volume, 0);
        if (way == 1 ? mkfatfixture_check(volume, IMAGE_BYTES, 0, said, sizeof(said)) != 0
                     : memcmp(volume, first, IMAGE_BYTES) != 0) {
            failed("FATs that differ", "the FATs are not what they were to be", way);
        }
    }
}

/** Run the rows. Returns 1 when a check failed, else 0. */
int main(void)
{
    int i;

    boot_partition = fix_path("boot.img");
    strcpy(cmdline, "a=1\n");
    cmdline_ready = 1;
    person_make();
    for (i = 0; i < CUT_CASES; i++) {
        cut_rows(&cut_cases[i]);
    }
    damage_rows();
    room_rows();
    fat_rows();
    if (fails == 0) {
        fix_passed();
    }
    printf("bootmenu_hosttest: %s\n", fails ? "FAIL" : "pass");
    return fails != 0;
}

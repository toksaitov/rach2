/**
 * bootslot_hosttest.c: the kernel checks and the fallback copy of
 * utils/bootslot.c: load address bounds, an x86-64 kernel's a.out kludge,
 * the multiboot2 header, the disk policy, a chain's cluster count, the
 * kernel slots' size, the sector the environment block's lines must fit, the
 * menu slot at each cut of its write, and copy failures over resolved files.
 *
 * The sector model starts after FAT discovery, which bootctl_hosttest.c
 * tests. It drops a payload write beyond the 8192-byte header prefix, fails
 * a payload read, and drops or tears the final header write. The source is
 * included, so that the count a chain must have is checked at a size no
 * fixture reaches: a chain past 4 GiB.
 */

#include <stdio.h>
#include <string.h>

#include "bootslot.c"

#define SLOT_SECTORS 32
#define SLOT_BYTES   (SLOT_SECTORS * BOOTSLOT_SECTOR)
#define ENV_SECTOR   (2 * SLOT_SECTORS)
#define BAD_SECTOR   20

static struct bootslot bs;
static uint8_t disk[ENV_SECTOR + 2][BOOTSLOT_SECTOR];
static uint8_t kernel[SLOT_BYTES];
static char err[128];
/* The faults of the model: the numbers, counted from 1, of the write to drop,
   the write to tear and the write before which the power goes, 0 for none,
   and the sector that fails to read, -1 for none. */
static unsigned writes, drop_write, tear_write, cut_write;
static int bad_read;
static int fails;

/** Count a failed check and print `message`, without stopping the
 *  remaining cases. */
static void check(int ok, const char *message)
{
    if (!ok) {
        fprintf(stderr, "bootslot-hosttest: fail: %s\n", message);
        fails++;
    }
}

/** Read `count` sectors of the model from `lba` into `out`. Returns 0, or
 *  -1 for a run that holds the sector `bad_read` names or one past the
 *  model. */
static int read_sector(void *ctx, uint32_t lba, uint32_t count, void *out)
{
    uint8_t *to = out;

    (void)ctx;
    for (; count > 0; count--, lba++, to += BOOTSLOT_SECTOR) {
        if (lba >= ENV_SECTOR + 2 || (int)lba == bad_read) {
            return -1;
        }
        memcpy(to, disk[lba], BOOTSLOT_SECTOR);
    }
    return 0;
}

/** Write `count` sectors of the model from `lba`, counting each sector as
 *  one write, first to last. Write number `drop_write` is dropped and
 *  reported done; write number `tear_write` stores 16 bytes and fails the
 *  run there; write number `cut_write` and those after it store nothing and
 *  fail; others store the whole sector. Returns 0, or -1 for a torn or cut
 *  write and for a sector past the model. */
static int write_sector(void *ctx, uint32_t lba, uint32_t count, const void *in)
{
    const uint8_t *from = in;

    (void)ctx;
    for (; count > 0; count--, lba++, from += BOOTSLOT_SECTOR) {
        if (lba >= ENV_SECTOR + 2) {
            return -1;
        }
        writes++;
        if (cut_write != 0 && writes >= cut_write) {
            return -1;
        }
        if (writes == drop_write) {
            continue;
        }
        if (writes == tear_write) {
            memcpy(disk[lba], from, 16);
            return -1;
        }
        memcpy(disk[lba], from, BOOTSLOT_SECTOR);
    }
    return 0;
}

/** Store `value` little-endian in the four bytes at `out`, whatever the
 *  host's byte order. */
static void put32(uint8_t *out, uint32_t value)
{
    unsigned i;

    for (i = 0; i < 4; i++) {
        out[i] = (uint8_t)(value >> (8 * i));
    }
}

/**
 * Build in `kernel` an i386 kernel the checks take: an ELF32 executable
 * with one load of the whole file at 1 MiB, entered at 1 MiB; a Multiboot
 * header at offset 96 with the flags ALIGN|MEMINFO; the multiboot2 header
 * the disk menus load by at offset 112, with only its end tag; a pattern in
 * the rest; and the read-write policy banner at offset 200. An image
 * without a banner names no policy, and the check refuses it.
 */
static void make_kernel(void)
{
    unsigned i;

    memset(kernel, 0, sizeof(kernel));
    memcpy(kernel, "\177ELF\1\1", 6);
    kernel[16] = 2;
    kernel[18] = 3;
    put32(kernel + 24, 0x100000u);
    put32(kernel + 28, 52);
    kernel[42] = 32;
    kernel[44] = 1;
    put32(kernel + 52, 1);
    put32(kernel + 60, 0x100000u);
    put32(kernel + 64, 0x100000u);
    put32(kernel + 68, sizeof(kernel));
    put32(kernel + 72, sizeof(kernel));
    put32(kernel + 96, 0x1BADB002u);
    put32(kernel + 100, 3);
    put32(kernel + 104, 0u - 0x1BADB005u);
    for (i = 128; i < sizeof(kernel); i++) {
        kernel[i] = (uint8_t)(i * 7);
    }
    put32(kernel + 112, 0xE85250D6u);
    put32(kernel + 116, 0);
    put32(kernel + 120, 24);
    put32(kernel + 124, 0u - (0xE85250D6u + 24u));
    put32(kernel + 128, 0);
    put32(kernel + 132, 8);
    memcpy(kernel + 200, "rach2: disk policy: read-write", 31);
}

/**
 * Build an x86-64 kernel as the x86-64 link lays one out: an ELF64 header
 * and a Multiboot header at 0x1000 whose a.out kludge copies the file from
 * the header on to 1 MiB, the bytes up to 0x3000 past it, and zeroes the
 * memory to 0x5000 past it; then the multiboot2 header at 0x1020, whose
 * address and entry tags give the same load.
 */
static void make_kernel64(void)
{
    make_kernel();
    memset(kernel, 0, 136);
    memcpy(kernel, "\177ELF\2\1", 6);
    kernel[16] = 2;
    kernel[18] = 62;
    put32(kernel + 0x1000, 0x1BADB002u);
    put32(kernel + 0x1004, 0x10003u);
    put32(kernel + 0x1008, 0u - (0x1BADB002u + 0x10003u));
    put32(kernel + 0x100C, 0x100000u);
    put32(kernel + 0x1010, 0x100000u);
    put32(kernel + 0x1014, 0x103000u);
    put32(kernel + 0x1018, 0x105000u);
    put32(kernel + 0x101C, 0x100020u);
    put32(kernel + 0x1020, 0xE85250D6u);
    put32(kernel + 0x1024, 0);
    put32(kernel + 0x1028, 0x40u);
    put32(kernel + 0x102C, 0u - (0xE85250D6u + 0x40u));
    put32(kernel + 0x1030, 2);
    put32(kernel + 0x1034, 24);
    put32(kernel + 0x1038, 0x100020u);
    put32(kernel + 0x103C, 0x100000u);
    put32(kernel + 0x1040, 0x103000u);
    put32(kernel + 0x1044, 0x105000u);
    put32(kernel + 0x1048, 3);
    put32(kernel + 0x104C, 12);
    put32(kernel + 0x1050, 0x100020u);
    put32(kernel + 0x1054, 0);
    put32(kernel + 0x1058, 0);
    put32(kernel + 0x105C, 8);
}

/** Check that an x86-64 kernel's load is judged by its a.out kludge: the
 *  kernel of `make_kernel64` is taken, and each of the faults the messages
 *  name is refused with its own diagnostic. */
static void check_kludge(void)
{
    uint32_t whole = sizeof(kernel);

    make_kernel64();
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == 0,
          "an x86-64 kernel with the a.out kludge is taken");
    put32(kernel + 0x1004, 3);
    put32(kernel + 0x1008, 0u - 0x1BADB005u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "not ALIGN|MEMINFO|AOUT_KLUDGE") != NULL,
          "an x86-64 kernel without the a.out kludge is refused");
    make_kernel64();
    kernel[18] = 3;
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "not an x86-64 executable") != NULL,
          "an ELF64 i386 executable is refused");
    make_kernel64();
    put32(kernel + 0x100C, 0xFF000u);
    put32(kernel + 0x1010, 0xFF000u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "below the megabyte") != NULL,
          "an x86-64 load below 1 MiB is refused");
    make_kernel64();
    put32(kernel + 0x1010, 0xFE000u + 0x2000u);
    put32(kernel + 0x100C, 0x100000u + 0x2000u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "outside its load") != NULL,
          "a load that starts before the file is refused");
    make_kernel64();
    put32(kernel + 0x1014, 0x100000u + whole);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "leaves the file") != NULL,
          "an x86-64 load past the file is refused");
    make_kernel64();
    put32(kernel + 0x1018, 0x102000u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "ends inside the load") != NULL,
          "zeroed memory ending inside the load is refused");
    make_kernel64();
    put32(kernel + 0x101C, 0x103000u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "outside the load") != NULL,
          "an entry past the copied bytes is refused");
    make_kernel64();
    put32(kernel + 0x1014, 0);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "which the slot pads") != NULL,
          "a load to the end of the file, which the slot pads, is refused");
    make_kernel64();
    memset(kernel + 0x1000, 0, 32);
    put32(kernel + 0x1FF0, 0x1BADB002u);
    put32(kernel + 0x1FF4, 0x10003u);
    put32(kernel + 0x1FF8, 0u - (0x1BADB002u + 0x10003u));
    put32(kernel + 0x1FFC, 0x100FF0u);
    put32(kernel + 0x2000, 0x100000u);
    put32(kernel + 0x2004, 0x103000u);
    put32(kernel + 0x2008, 0x105000u);
    put32(kernel + 0x200C, 0x100020u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "first 8192 bytes") != NULL,
          "a Multiboot header that ends past the 8192 bytes the slot checks read is refused");
}

/** Check that the multiboot2 header the disk menus load by is required and
 * judged: its tags, and an x86-64 kernel's load from them. */
static void check_multiboot2(void)
{
    uint32_t whole = sizeof(kernel);

    make_kernel();
    put32(kernel + 112, 0);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "no multiboot2 header") != NULL,
          "an i386 kernel without a multiboot2 header is refused");
    make_kernel();
    put32(kernel + 120, 25);
    put32(kernel + 124, 0u - (0xE85250D6u + 25u));
    put32(kernel + 128, 4);
    put32(kernel + 132, 9);
    put32(kernel + 144, 0);
    put32(kernel + 148, 8);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "no end tag") != NULL,
          "a multiboot2 tag padded past the header's end is refused");
    make_kernel64();
    put32(kernel + 0x1020, 0);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "no multiboot2 header") != NULL,
          "an x86-64 kernel without a multiboot2 header is refused");
    make_kernel64();
    put32(kernel + 0x1030, 0x10005u);
    put32(kernel + 0x1048, 0x10004u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "lacks the address tag") != NULL,
          "an x86-64 multiboot2 header without its address and entry tags is refused");
    make_kernel64();
    put32(kernel + 0x1048, 0x10004u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "one of its address and entry tags") != NULL,
          "a multiboot2 address tag without an entry tag is refused");
    make_kernel64();
    put32(kernel + 0x1030, 6);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "changes how the loader reads") != NULL,
          "a multiboot2 tag the loader must honour and the check does not know is refused");
    make_kernel64();
    put32(kernel + 0x105C, 0x10u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "leaves its header") != NULL,
          "a multiboot2 tag past its header is refused");
    make_kernel64();
    put32(kernel + 0x1040, 0x100000u + whole);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "leaves the file") != NULL,
          "a multiboot2 load past the file is refused");
    make_kernel64();
    put32(kernel + 0x1040, 0);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "which the slot pads") != NULL,
          "a multiboot2 load to the end of the file is refused");
    make_kernel64();
    put32(kernel + 0x1050, 0x103000u);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "outside the load") != NULL,
          "a multiboot2 entry past the copied bytes is refused");
}

/** Check a chain's cluster count against its file's size at clusters of
 * 64 KiB, where the chain's bytes pass 32 bits. */
static void check_chain(void)
{
    memset(&bs, 0, sizeof(bs));
    bs.cluster_sectors = 128;
    check(chain_fits(&bs, 1, 65536) && chain_fits(&bs, 2, 65537) && chain_fits(&bs, 0, 0),
          "a chain of as many clusters as its file fills fits");
    check(!chain_fits(&bs, 1, 0) && !chain_fits(&bs, 2, 65536),
          "a chain longer than its file fills does not fit");
    check(!chain_fits(&bs, 65537, 65536),
          "a chain of 4 GiB and 64 KiB does not fit a file of 64 KiB");
}

/** Check that a volume whose kernel slots are smaller than this version's,
 *  as a disk built before the slots grew has them, is refused with the
 *  command that moves it, and one whose slots have that size is taken. */
static void check_layout(void)
{
    memset(&bs, 0, sizeof(bs));
    bs.kernel.size = bs.fallback.size = BOOTSLOT_SLOT_BYTES;
    check(bootslot_layout_current(&bs, err, sizeof(err)) == 0,
          "slots of this version's size are taken");
    bs.fallback.size = 4194304;
    check(bootslot_layout_current(&bs, err, sizeof(err)) == -1 &&
              strstr(err, "rach2-install --slots DISK") != NULL,
          "a 4 MiB fallback slot is refused, naming the command that moves the disk");
    bs.fallback.size = BOOTSLOT_SLOT_BYTES;
    bs.kernel.size = 4194304;
    check(bootslot_layout_current(&bs, err, sizeof(err)) == -1,
          "a 4 MiB candidate slot is refused");
    check(BOOTSLOT_MAX_FILE_CLUSTERS * BOOTSLOT_SECTOR >= BOOTSLOT_SLOT_BYTES,
          "the walk holds a slot's chain at one sector per cluster");
}

/** Make `bs` a volume with three resolved files over the model: the kernel
 *  slot in sectors 0 to 31 and the fallback in 32 to 63, both holding the
 *  kernel of `make_kernel`, and an environment block in sectors 64 and 65
 *  that permits copying. Sector `BAD_SECTOR` of the fallback is 0xEE, so
 *  the fallback differs from the kernel until a copy writes that sector.
 *  Clears the faults. */
static void setup(void)
{
    const char env[] = "# GRUB Environment Block\nsaved_entry=candidate\nnext_entry=\n";
    unsigned i;

    memset(&bs, 0, sizeof(bs));
    bs.io.read = read_sector;
    bs.io.write = write_sector;
    bs.cluster_sectors = 1;
    bs.kernel.size = bs.fallback.size = SLOT_BYTES;
    bs.kernel.chain_len = bs.fallback.chain_len = SLOT_SECTORS;
    bs.grubenv.size = BOOTSLOT_ENV_BYTES;
    bs.grubenv.chain_len = 2;
    for (i = 0; i < SLOT_SECTORS; i++) {
        bs.kernel.chain[i] = 2 + i;
        bs.fallback.chain[i] = 2 + SLOT_SECTORS + i;
    }
    bs.grubenv.chain[0] = 2 + ENV_SECTOR;
    bs.grubenv.chain[1] = 3 + ENV_SECTOR;
    make_kernel();
    memcpy(disk, kernel, SLOT_BYTES);
    memcpy(disk + SLOT_SECTORS, kernel, SLOT_BYTES);
    memset(disk + ENV_SECTOR, '#', BOOTSLOT_ENV_BYTES);
    memcpy(disk[ENV_SECTOR], env, sizeof(env) - 1);
    memset(disk[SLOT_SECTORS + BAD_SECTOR], 0xEE, BOOTSLOT_SECTOR);
    writes = drop_write = tear_write = cut_write = 0;
    bad_read = -1;
}

/** Check that an install refuses an unverified fallback before it writes
 *  any sector. */
static void check_retry(void)
{
    unsigned before = writes;

    check(bootslot_install(&bs, kernel, sizeof(kernel), err, sizeof(err)) == -1 &&
              strstr(err, "fallback file is not a bootable kernel") != NULL,
          "install refuses the unverified fallback");
    check(writes == before, "refused install writes no sectors");
}

/**
 * Check `bootslot_fallback`, the copy of the kernel slot into the fallback,
 * against a dropped payload write, a failed payload read, and a dropped or
 * torn final header write. Each fails the copy, and after each but the torn
 * write the fallback's header stays invalid, so an install refuses the
 * fallback (`check_retry`). After the dropped payload write a retry copies
 * every byte and the install is taken.
 */
static void check_fallback(void)
{
    static const uint8_t zero[BOOTSLOT_SECTOR];

    setup();
    drop_write = 1 + BAD_SECTOR;
    check(bootslot_fallback(&bs, err, sizeof(err)) == -1 &&
              strstr(err, "do not match the candidate's") != NULL,
          "dropped payload write fails readback");
    drop_write = 0;
    check(memcmp(disk[SLOT_SECTORS], zero, sizeof(zero)) == 0,
          "payload mismatch leaves the header invalid");
    check_retry();
    check(bootslot_fallback(&bs, err, sizeof(err)) == 0, "fallback retry succeeds");
    check(memcmp(disk, disk + SLOT_SECTORS, SLOT_BYTES) == 0, "fallback retry copies every byte");
    check(bootslot_install(&bs, kernel, sizeof(kernel), err, sizeof(err)) == 0,
          "install accepts the verified fallback");

    setup();
    bad_read = SLOT_SECTORS + BAD_SECTOR;
    check(bootslot_fallback(&bs, err, sizeof(err)) == -1 &&
              strstr(err, "does not read back") != NULL,
          "failed payload read stops the copy");
    bad_read = -1;
    check_retry();

    setup();
    drop_write = SLOT_SECTORS + 1;
    check(bootslot_fallback(&bs, err, sizeof(err)) == -1 &&
              strstr(err, "do not match the candidate's") != NULL,
          "dropped final header fails readback");
    drop_write = 0;
    check_retry();

    setup();
    tear_write = SLOT_SECTORS + 1;
    check(bootslot_fallback(&bs, err, sizeof(err)) == -1 && strstr(err, "does not write") != NULL,
          "torn final header reports failure");
}

/**
 * Check that the environment block's lines stay in its first sector, which a
 * power cut leaves whole: the keys bootctl and the menu write, each with its
 * longest value, fit it together; a line that would pass it is refused before
 * any write; and a block that another tool filled further can lose a line.
 */
static void check_env(void)
{
    static const struct bootslot_env_change keys[] = {
        {"next_entry", "candidate"},
        {"rach2_kiosk", "kkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkk"},
        {"rach2_rootimage", "GPTID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001,12:"
                            "/iiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiiii"},
        {"rach2_generation", "candidate"},
        {"rach2_record", "candidate"},
        {"recordfail", "generation"},
        {"rach2_returns", "3"},
        {"rach2_repairs", "1"},
        {"rach2_fsck", "armed-3"},
        {"rach2_fsck_at", "4294967295"}};
    static const char lines[] =
        "# GRUB Environment Block\n"
        "# WARNING: Do not edit this file by tools other than grub-editenv!!!\n"
        "saved_entry=candidate\n";
    struct bootslot_env_change more = {"more", NULL};
    uint8_t pad[BOOTSLOT_SECTOR];
    char value[BOOTSLOT_SECTOR];
    unsigned before, used = BOOTSLOT_SECTOR;

    setup();
    memset(pad, '#', sizeof(pad));
    memcpy(disk[ENV_SECTOR], pad, sizeof(pad));
    memcpy(disk[ENV_SECTOR], lines, sizeof(lines) - 1);
    check(strlen(keys[2].value) == 95, "the root image's place is as long as one may be");
    check(bootslot_env_edit(&bs, keys, (int)(sizeof(keys) / sizeof(keys[0])), err, sizeof(err)) ==
              0,
          "every key at its longest fits the block");
    check(memcmp(disk[ENV_SECTOR + 1], pad, sizeof(pad)) == 0, "and its first sector");

    /* `more=`, a value and a newline that fill the sector, and one more. */
    while (used > 0 && disk[ENV_SECTOR][used - 1] != '\n') {
        used--;
    }
    memset(value, 'v', sizeof(value));
    value[BOOTSLOT_SECTOR - used - 5] = '\0';
    more.value = value;
    before = writes;
    check(bootslot_env_edit(&bs, &more, 1, err, sizeof(err)) == -1 &&
              strstr(err, "first sector has no room") != NULL && writes == before,
          "a line one byte past the sector is refused before any write");
    value[BOOTSLOT_SECTOR - used - 6] = '\0';
    check(bootslot_env_edit(&bs, &more, 1, err, sizeof(err)) == 0 &&
              disk[ENV_SECTOR][BOOTSLOT_SECTOR - 1] == '\n' &&
              memcmp(disk[ENV_SECTOR + 1], pad, sizeof(pad)) == 0,
          "a line that ends with the sector is taken");

    memcpy(disk[ENV_SECTOR + 1], "other=1\n", 8);
    more.value = NULL;
    check(bootslot_env_edit(&bs, &more, 1, err, sizeof(err)) == 0 &&
              memcmp(disk[ENV_SECTOR + 1], pad, sizeof(pad)) == 0,
          "a block another tool filled past it can lose a line");
}

#define MENU_SECTORS 16
#define MENU_BYTES   (MENU_SECTORS * BOOTSLOT_SECTOR)

/** Append to the text in `out`, `*n` bytes, a block as bootctl writes one,
 *  named `name`: an `if`, `lines` lines and a `boot` in it, and its `fi`. */
static void menu_add(char *out, uint32_t *n, const char *name, unsigned lines)
{
    unsigned i;

    *n += (uint32_t)sprintf(out + *n, "if [ \"${next_entry}\" = \"%s\" ]; then\n", name);
    for (i = 0; i < lines; i++) {
        *n += (uint32_t)sprintf(out + *n, "    multiboot2 /boot/%s line=%u\n", name, i);
    }
    *n += (uint32_t)sprintf(out + *n, "    boot\nfi\n");
}

/** Whether the menu slot of the model, less the `#` at its end, is the
 *  beginning of the `size` bytes at `text`. */
static int menu_begins(const char *text, uint32_t size)
{
    const uint8_t *slot = disk[0];
    uint32_t n = MENU_BYTES;

    while (n > 0 && slot[n - 1] == '#') {
        n--;
    }
    return n <= size && memcmp(slot, text, n) == 0;
}

/**
 * Cut the write of the menu slot, sectors 0 to 15 of the model, before each of
 * its sectors in turn, as a block goes, comes, and moves up and down over
 * another. GRUB runs the slot as far as it reads, so what a cut leaves must be
 * the old menu or the new one, whole or cut short: the end of a block behind
 * the start of another text has its `boot` with no `if` before it. A write
 * that is not cut leaves the new menu alone, and one of the menu that is there
 * writes nothing.
 */
static void check_menu(void)
{
    static char menus[4][MENU_BYTES];
    static const int moves[][2] = {{1, 0}, {0, 1}, {3, 2}, {2, 3}, {3, 0}, {1, 2}};
    uint32_t size[4] = {0, 0, 0, 0}, i;
    size_t m;
    unsigned cut;
    int rc, whole = 1, ended = 1, same = 1;

    for (i = 0; i < 4; i++) {
        size[i] = (uint32_t)sprintf(menus[i], "# a menu%0440d\n", 0);
        if (i & 1) {
            menu_add(menus[i], &size[i], "fsck", 30);
        }
        if (i & 2) {
            menu_add(menus[i], &size[i], "trialroot", 60);
        }
    }
    setup();
    bs.have_menu = 1;
    bs.menu.size = MENU_BYTES;
    bs.menu.chain_len = MENU_SECTORS;
    for (i = 0; i < MENU_SECTORS; i++) {
        bs.menu.chain[i] = 2 + i;
    }
    for (m = 0; m < sizeof(moves) / sizeof(moves[0]); m++) {
        const char *was = menus[moves[m][0]], *is = menus[moves[m][1]];
        uint32_t was_size = size[moves[m][0]], is_size = size[moves[m][1]];

        for (cut = 1, rc = -1; rc != 0 && cut <= 4 * MENU_SECTORS; cut++) {
            memset(disk, '#', MENU_BYTES);
            memcpy(disk, was, was_size);
            writes = 0;
            cut_write = cut;
            rc = bootslot_write_menu(&bs, (const uint8_t *)is, is_size, err, sizeof(err));
            whole &= menu_begins(was, was_size) || menu_begins(is, is_size);
        }
        ended &=
            rc == 0 && menu_begins(is, is_size) && ((const uint8_t *)disk)[is_size - 1] == '\n';
        writes = 0;
        cut_write = 1;
        same &= bootslot_write_menu(&bs, (const uint8_t *)is, is_size, err, sizeof(err)) == 0;
    }
    cut_write = 0;
    check(whole, "a cut write of the menu leaves the old one or the new one, whole or cut short");
    check(ended, "a write of the menu that is not cut leaves the new menu alone");
    check(same, "a menu that is there already is not written");
}

/** Check an i386 load's memory end against the 32-bit address space: a load
 *  ending at 0xffffffff is taken from a 512-byte header prefix, and one
 *  ending at 4 GiB or crossing it is refused. */
static void check_bounds(void)
{
    make_kernel();
    put32(kernel + 24, 0xFFFFF000u);
    put32(kernel + 60, 0xFFFFF000u);
    put32(kernel + 64, 0xFFFFF000u);
    put32(kernel + 68, 512);
    put32(kernel + 72, 0xFFF);
    check(bootslot_validate_kernel(kernel, 512, sizeof(kernel), err, sizeof(err)) == 0,
          "load ending at 0xffffffff is accepted from a header prefix");
    put32(kernel + 72, 0x1000);
    check(bootslot_validate_kernel(kernel, 512, sizeof(kernel), err, sizeof(err)) == -1 &&
              strstr(err, "leaves the 32-bit address space") != NULL,
          "load end at 4 GiB is refused");
    put32(kernel + 72, 0x2000);
    check(bootslot_validate_kernel(kernel, 512, sizeof(kernel), err, sizeof(err)) == -1 &&
              strstr(err, "leaves the 32-bit address space") != NULL,
          "load crossing 4 GiB is refused");
}

/**
 * Check the disk policy a whole image names.
 *
 * The read-only build issues no write command to a disk, so a machine booted
 * from it cannot mount its disk root and stops with nothing mounted. The
 * read-write build is taken; the read-only build and an image with no
 * banner are refused.
 */
static void check_policy(void)
{
    uint32_t whole = sizeof(kernel);

    make_kernel();
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == 0,
          "the read-write build is taken");
    memcpy(kernel + 200, "rach2: disk policy: read-only", 30);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "read-only disk build") != NULL,
          "the read-only build is refused as a machine's kernel");
    make_kernel();
    memset(kernel + 200, 0, 31);
    check(bootslot_validate_kernel(kernel, whole, whole, err, sizeof(err)) == -1 &&
              strstr(err, "names no one disk policy") != NULL,
          "an image with no policy banner is refused");
}

/** Run the groups of rows above. Returns 0 when every check passed and 1
 *  otherwise. */
int main(void)
{
    check_fallback();
    check_env();
    check_menu();
    check_bounds();
    check_policy();
    check_kludge();
    check_multiboot2();
    check_chain();
    check_layout();
    printf("bootslot-hosttest: result: %s: %d failures\n", fails ? "fail" : "pass", fails);
    return fails != 0;
}

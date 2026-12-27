#ifndef BOOTSLOT_H
#define BOOTSLOT_H

#include <stddef.h>
#include <stdint.h>

/*
 * bootslot: the kernel slots, the menu slot and GRUB's environment block of
 * the boot partition's FAT32 volume, read and written through sector
 * callbacks the caller supplies.
 *
 * bootctl binds the callbacks to the boot partition's node, growboot to a
 * backup of the partition in a file, and the host test to an image in
 * memory, where a write can be dropped, torn or stopped. `bootslot_open`
 * checks the volume before it uses a field of it and finds the four files
 * of the install contract: /boot/kernel, /boot/fallback, /boot/grub/grubenv
 * and /boot/boot.cfg, the last of which a volume may lack. A malformed
 * volume fails with a diagnostic that names its fault, and an install
 * writes in the order of the interruption matrix in
 * dev-log/23-install/plan.md.
 *
 * Every file keeps its clusters, but for the menu. GRUB finds /boot/boot.cfg
 * by its name, so a new menu is written whole to a second file of the same
 * size, /boot/boot.bak, and one write of the sector that has both directory
 * entries makes the two change places. `bootslot_make_spare` makes that file,
 * the one thing here that writes the FATs.
 */

/* The sector size the volume must have and the callbacks move. */
#define BOOTSLOT_SECTOR 512

/* The size of GRUB's environment block, which `bootslot_open` requires of
 * /boot/grub/grubenv and which neither GRUB nor this library changes;
 * `bootslot_read_env` fills that many bytes, so a caller sizes its buffer
 * from it. */
#define BOOTSLOT_ENV_BYTES 1024

/* The size of each kernel slot, /boot/kernel and /boot/fallback, on the
 * disks this version builds: 16 MiB, four times the x86-64 kernel of
 * milestone 78. This line is the one place it is set. rach2/Makefile reads
 * it for the link's size check, tools/image/mkdisk_grub.sh for the files it
 * makes, and `bootctl status` prints it for rach2-install. Two slots, the
 * menu, the environment block and GRUB's EFI image fit a boot partition of
 * 40 MiB; the 64 MiB one of an installed disk also holds a grown slot's copy
 * beside the slot while rach2-install moves an older disk to this size.
 * `bootslot_layout_current` refuses a disk whose slots are smaller. */
#define BOOTSLOT_SLOT_BYTES 16777216

/* Bounds on what the walk accepts: enough for an EFI system partition of up
 * to 64 MiB at 512-byte clusters (1016-sector FATs, about 130000 clusters),
 * since UEFI firmware reads a FAT32 volume only when it has at least 65525
 * clusters, and for a slot of BOOTSLOT_SLOT_BYTES at that cluster size;
 * small enough that every array in `struct bootslot` has a fixed size. */
#define BOOTSLOT_FAT_MAX_SECTORS   1024
#define BOOTSLOT_MAX_CLUSTERS      131072
#define BOOTSLOT_MAX_FILE_CLUSTERS (BOOTSLOT_SLOT_BYTES / BOOTSLOT_SECTOR)

/* The most sectors one call of the caller's I/O moves: 1 MiB, the most a
 * write to a Rach2 disk node moves in one driver command, which ends with one
 * flush of the drive's cache (DEVFS_RAW_BATCH_SECTORS, rach2/sys/fs/devfs.h).
 * A slot written a sector a call would cost a flush per sector, 32768 for a
 * 16 MiB slot, which under QEMU are as many fdatasyncs of the image. */
#define BOOTSLOT_RUN_SECTORS 2048

/** Sector I/O over the boot partition, supplied by the caller: `count`
 *  sectors, 1 to BOOTSLOT_RUN_SECTORS, from `lba`, which is
 *  partition-relative. Both return 0, or -1 when any sector of the run
 *  failed; a write that fails may have stored some of its sectors. */
struct bootslot_io {
    int (*read)(void *ctx, uint32_t lba, uint32_t count, void *buf);
    int (*write)(void *ctx, uint32_t lba, uint32_t count, const void *buf);
    void *ctx;
};

/** One resolved file: its directory size and its walked cluster chain. */
struct bootslot_file {
    uint32_t size;      /* bytes, from the directory entry */
    uint32_t chain_len; /* clusters in `chain` */
    uint32_t chain[BOOTSLOT_MAX_FILE_CLUSTERS];
};

/* Room for a menu id and its NUL: `candidate`, the longest id an install
   writes, takes ten bytes, and the block's keys are short. */
#define BOOTSLOT_ENTRY_MAX 24

/** The opened volume: checked geometry, one FAT, the named files. */
struct bootslot {
    struct bootslot_io io;
    uint32_t total_sectors;
    uint32_t cluster_sectors;
    uint32_t data_start;    /* the sector of cluster 2, partition-relative */
    uint32_t cluster_count; /* data clusters, numbered from 2 */
    uint32_t fat_start;
    uint32_t fat_sectors; /* the sectors of one FAT */
    /* The first FAT, which `bootslot_open` has compared with the second and
     * GRUB reads. */
    uint8_t fat[BOOTSLOT_FAT_MAX_SECTORS * BOOTSLOT_SECTOR];
    struct bootslot_file kernel;   /* /boot/kernel, the candidate slot */
    struct bootslot_file fallback; /* /boot/fallback */
    struct bootslot_file grubenv;  /* /boot/grub/grubenv */
    struct bootslot_file menu;     /* /boot/boot.cfg, when `have_menu` */
    int have_menu;                 /* 0 for a volume with no /boot/boot.cfg */
    struct bootslot_file spare;    /* /boot/boot.bak, when `have_spare` is 1 */
    int have_spare;                /* 0 for a volume with no /boot/boot.bak, -1 for
                                    * one that cannot take the menu's place */
    uint32_t menu_dir;             /* the sector of /boot/boot.cfg's directory entry, */
    uint32_t menu_entry;           /* the entry's place in it, in bytes, */
    uint32_t spare_entry;          /* and that of /boot/boot.bak's */
    uint32_t fsinfo;               /* the FSInfo sector, or 0 for a volume with none */
    uint32_t fat_ahead;            /* the sector of the FATs in which the second has
                                    * clusters taken that the first has free, or
                                    * `fat_sectors` when the two are the same */
    struct bootslot_file stub;     /* /boot/grub/grub.cfg, when `have_stub` */
    int have_stub;                 /* 0 for a volume with none, or an empty one */
    /* The walk's bitmap, a bit for each cluster. */
    uint8_t visited[BOOTSLOT_MAX_CLUSTERS / 8];
};

/*
 * Every entry point returns 0 on success or -1 with one lowercase diagnostic
 * in `err` (always NUL-terminated, `errlen` its capacity) naming the cause.
 * The library keeps its sector buffers in static storage, so one call runs
 * at a time.
 */

/**
 * Whether both kernel slots of the opened volume are at least
 * BOOTSLOT_SLOT_BYTES long, the size this version's disks have.
 *
 * A disk built before the slots grew has 4 MiB ones, which `bootctl` would
 * write in place and never grow, so the kernel's growth would end its use
 * without warning. `bootctl kernel` and `bootctl fallback` call this first
 * and refuse such a disk; `rach2-install --slots DISK` moves it. Returns 0,
 * or -1 with a diagnostic that names that command.
 */
int bootslot_layout_current(const struct bootslot *bs, char *err, size_t errlen);

/** Read and check the volume into `bs`, which keeps a copy of `io`: the BPB,
 *  both FATs (compared whole), and the namespace walk that resolves the four
 *  files and requires every reachable chain legal, loop-free and disjoint.
 *  Fails for a volume without /boot/kernel, /boot/fallback or a 1024-byte
 *  /boot/grub/grubenv, and for a /boot/boot.cfg that is empty or not a whole
 *  number of sectors. Two FATs that differ fail it too, but for the state that
 *  `bootslot_make_spare` leaves when it is cut off, which `fat_ahead` tells. */
int bootslot_open(struct bootslot *bs, const struct bootslot_io *io, char *err, size_t errlen);

/** Give the second FAT the sector of the first in which `bs->fat_ahead` says
 *  they differ, which frees the clusters that a cut `bootslot_make_spare` took
 *  in the second alone. Writes nothing when they are the same. */
int bootslot_settle(struct bootslot *bs, char *err, size_t errlen);

/**
 * Make /boot/boot.bak, a copy of the menu slot that can take its place, when
 * the volume has no file of that name.
 *
 * The copy gets free clusters that one sector of the FAT has the entries of,
 * and a free entry of the directory sector that has /boot/boot.cfg's. Written
 * in turn are the clusters, that sector of the second FAT and of the first,
 * the count of free clusters, and the directory's sector. A power cut leaves
 * at worst those clusters taken by no file, and between the two FATs a
 * difference that `bootslot_open` bears and `bootslot_settle` ends.
 *
 * Returns 0 and sets `bs->have_spare` to 1, or leaves that 0 and writes
 * nothing when the volume has no menu slot or no room for the copy: the menu
 * is then written in place. Returns -1 with `err` set when a sector does not
 * read or write.
 */
int bootslot_make_spare(struct bootslot *bs, char *err, size_t errlen);

/**
 * Read /boot/boot.bak, `bs->menu.size` bytes, into `out`. Returns 1, 0 when the
 * volume has no such file that can take the menu's place or when a power cut
 * ended the last write of it, or -1 with `err` set when it does not read.
 */
int bootslot_read_spare(struct bootslot *bs, uint8_t *out, char *err, size_t errlen);

/**
 * Check the headers of a kernel a Multiboot loader can load, without changing
 * the image: an ELF32 i386 kernel, whose program headers the loader follows,
 * or an ELF64 x86-64 kernel, whose Multiboot header gives the load's
 * addresses through the a.out kludge.
 *
 * `image` holds the first `present` bytes of a file of `size` bytes. The ELF
 * header, an i386 kernel's program headers and both Multiboot headers must
 * fit `present`, and the Multiboot headers must lie in the first 8192 bytes.
 * The Multiboot header must be four-byte aligned with a valid checksum and
 * the flags ALIGN|MEMINFO, with AOUT_KLUDGE as well for an x86-64 kernel.
 * The multiboot2 header must be eight-byte aligned with a valid checksum.
 * Of its tags, an address tag and an entry tag come together and give the
 * load by address, which an x86-64 kernel's must do; a console or
 * framebuffer tag changes only the display; any other tag must be optional.
 * Load file ranges must fit `size`, load memory ranges the 32-bit address
 * space at or above 1 MiB, and the entry point must lie in a load's
 * file-backed bytes; an i386 load's physical address must equal its virtual
 * one.
 *
 * When `present` covers the whole image the disk-policy banner is judged as
 * well: the image must have the read-write banner and not the read-only one.
 * The read-only build issues no write command to a disk, so a machine booted
 * from it cannot mount its disk root and stops with nothing mounted; that
 * costs a boot and a trip to the machine, and the check catches it here
 * instead. A caller that passes a prefix is checking a slot it has already
 * installed, and the banner may lie past what it read, so the policy is not
 * judged there.
 */
int bootslot_validate_kernel(const uint8_t *image, uint32_t present, uint32_t size, char *err,
                             size_t errlen);

/**
 * Install the kernel `image` of `size` bytes into the candidate slot for one
 * trial boot, in the interruption-matrix order: check the image; read and
 * check the fallback file's headers; write `saved_entry=fallback` and drop
 * any `next_entry` in one write of the block; write the slot in runs of
 * consecutive sectors, from its start, zeros to its end; read the whole slot
 * back and compare byte for byte; then write `next_entry=candidate`.
 *
 * Fails with nothing written for an image that does not check or does not
 * fit the slot, a slot that is not a whole number of sectors, or a fallback
 * that is not a bootable kernel.
 */
int bootslot_install(struct bootslot *bs, const uint8_t *image, uint32_t size, char *err,
                     size_t errlen);

/**
 * Write `saved_entry=candidate` when the block has an empty `next_entry` and
 * no nonempty one.
 *
 * GRUB saves this marker before loading the trial kernel; it does not prove
 * a completed boot. The caller must check `rach2.slot=candidate`. Fails for
 * a nonempty `next_entry`, a trial not yet booted, and for a block with no
 * empty one.
 */
int bootslot_commit(struct bootslot *bs, char *err, size_t errlen);

/**
 * Copy the candidate slot into the fallback file and read the copy back.
 *
 * Requires `saved_entry=candidate`, no nonempty `next_entry`, both files a
 * whole number of sectors, a fallback file at least as long as the candidate
 * slot, and a candidate whose headers check. These environment values do
 * not establish which kernel ran, so boot the copied fallback once before
 * relying on it.
 *
 * The fallback's first sector is zeroed first, the remaining sectors are
 * copied in runs from the second on and compared, and only then is the
 * first sector restored and compared. A failure before that final write
 * leaves no valid ELF header; a failure during it may leave a partial
 * header.
 */
int bootslot_fallback(struct bootslot *bs, char *err, size_t errlen);

/**
 * Make `size` bytes of `text` the menu, padded to the slot's size, and keep a
 * copy of it in /boot/boot.bak.
 *
 * With `bs->have_spare` at 1 the text is written to /boot/boot.bak and read
 * back, the two files change places by one write of the directory's sector,
 * and the text is then written to the other, so that the kept copy is of this
 * menu. A power cut leaves GRUB the old menu or the new one, whole, and a copy
 * that was not written whole says so in its first sector. A menu that is there
 * already is not written, and its copy only when it differs.
 *
 * Without that file the slot's bytes are overwritten in place. Each sector
 * that changes is read back and compared before the next. The sectors after
 * the first that changes are filled with '#' from the last back, and the new
 * text is then written in order, so a write that is cut off leaves the old
 * menu or the new one, whole or cut short, and never the end of one block
 * behind the start of another. What stands behind the cut is lost.
 *
 * The padding is '#' rather than zeros because GRUB reads the whole file, and
 * to GRUB a tail of '#' is a comment. The stub defines the required entries
 * before sourcing this file. The file is unrestricted GRUB script and can
 * change the variables used to select the default or boot a kernel directly.
 *
 * Fails with nothing written for text larger than the slot and for a volume
 * that has no slot at all. When the directory's sector does not read back as
 * written, `bs->have_menu` becomes 0, since which file is the menu is then
 * unknown until the volume is opened again.
 */
int bootslot_write_menu(struct bootslot *bs, const uint8_t *text, uint32_t size, char *err,
                        size_t errlen);

/**
 * Set one key in the environment block, preserving every other line.
 *
 * The block is 1024 bytes with no checksum, which GRUB parses at boot with no
 * recourse if it is malformed, so the write is read back and compared. This
 * imposes no policy on which keys may be set; the caller decides that, because
 * the allowlist belongs with the tool a person types at, not with the
 * library. Fails for a block without GRUB's header line and for a line that
 * does not fit the block's first sector.
 */
int bootslot_env_set(struct bootslot *bs, const char *key, const char *value, char *err,
                     size_t errlen);

/**
 * Remove one key from the environment block, preserving every other line.
 *
 * An empty `next_entry` is the marker `bootslot_commit` requires. GRUB saves
 * it before loading a trial kernel. Removing the key cancels the trial
 * without supplying that marker.
 */
int bootslot_env_drop(struct bootslot *bs, const char *key, char *err, size_t errlen);

/** One change `bootslot_env_edit` makes: `key=value`, or the key removed
 *  when `value` is NULL. */
struct bootslot_env_change {
    const char *key;
    const char *value;
};

/**
 * Make the `count` changes of `changes`, each to a different key, in one
 * write of the environment block, preserving every other line.
 *
 * The block's lines fit its first sector, so a power cut leaves all of the
 * changes or none. A line that would pass that sector fails the call with
 * nothing written; a block that another tool filled further can still lose
 * lines, in a write of two sectors. Returns 0, or -1 with `err` set for a
 * block that does not read, lacks GRUB's header or a line, has no room for
 * the new lines, or does not read back as written.
 */
int bootslot_env_edit(struct bootslot *bs, const struct bootslot_env_change *changes, int count,
                      char *err, size_t errlen);

/** Read the menu slot whole, `bs->menu.size` bytes, into `out`; fails for a
 *  volume that has no slot. */
int bootslot_read_menu(struct bootslot *bs, uint8_t *out, char *err, size_t errlen);

/**
 * Whether the fixed menu, /boot/grub/grub.cfg, has the text `needle`, which
 * is shorter than a sector: 1 or 0, 0 too for a volume with no such file, or
 * -1 with `err` set when it does not read. Nothing here writes that file.
 */
int bootslot_stub_has(struct bootslot *bs, const char *needle, char *err, size_t errlen);

/** Read the environment block, BOOTSLOT_ENV_BYTES bytes, into `out`. */
int bootslot_read_env(struct bootslot *bs, uint8_t *out, char *err, size_t errlen);

#endif /* BOOTSLOT_H */

#ifndef EXT2_VOLUME_HOST_H
#define EXT2_VOLUME_HOST_H

/*
 * The whole ext2 driver on a volume of ext3 in memory, for the host tests that
 * link its sources (ext2_volume_host.c): the kernel around it, the disk, a
 * model of the journal in place of ext2_tx.c, a reader of the volume that
 * shares no code with the driver, and e2fsck as the judge.
 *
 * In the model a handle counts the blocks it changes and releases against the
 * room it asked for, and refuses one too many. Its end is a moment at which the
 * machine may stop, since a commit holds whole handles, so the volume can be
 * copied there.
 */
#include "../../../rach2/sys/fs/ext2_internal.h"
#include "ext2_journal_model.h"

extern int printf(const char *fmt, ...);
extern int snprintf(char *s, unsigned long n, const char *fmt, ...);
extern int vsnprintf(char *s, unsigned long n, const char *fmt, __builtin_va_list ap);
extern int mkdir(const char *path, unsigned mode);
extern int symlink(const char *target, const char *path);
extern int remove(const char *path);
extern int setenv(const char *name, const char *value, int overwrite);
extern void exit(int status) __attribute__((noreturn));
extern void *fopen(const char *path, const char *mode);
extern int fseek(void *f, long off, int whence);
extern long ftell(void *f);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);
extern char *strstr(const char *s, const char *needle);
extern unsigned long strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern int strncmp(const char *a, const char *b, unsigned long n);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);
extern void *malloc(unsigned long n);
extern void *calloc(unsigned long n, unsigned long size);
extern void free(void *p);

/** Count and print a failed row; `fails` is their number. */
void check(int ok, const char *fmt, ...);
extern int fails;

/* The driver's records since a row, or a mount, last emptied them. */
#define RECORDS 4096
extern char records[RECORDS];

/* The allocations that may still succeed, or -1 for all, and those asked. */
extern long heap_left, heap_asked;

/* The time of day, in seconds, which stands still until a row moves it. */
extern int64_t clock_now;

/* The device and its bytes, and the reads of it that may still succeed, -1 for
 * all, and those made. One read fails, and the next ones do not. */
extern block_device_t dev;
extern uint8_t *disk;
extern uint64_t disk_bytes;
extern long reads_left, reads_made;

/* A block of the volume, of 4 KiB, that the disk does not give, or 0. */
extern uint64_t bad_block;

#define SB          1024 /* the superblock's place on the volume */
#define HAS_JOURNAL 4    /* the bit of its compatible features, at 92 */

/** Memory that a test cannot go on without. */
void *memory(unsigned long bytes);

/** The mounted volume as a stop now would leave it, from malloc. */
uint8_t *disk_copy(void);

#define TX_BLOCKS 256

/* The caller's handle: how deep it is joined, the blocks and the releases it
 * asked room for, and the blocks it changed and the number it released. */
struct tx_model {
    int depth;
    uint32_t room, used, revokes, forgot;
    uint64_t blocks[TX_BLOCKS];
};
extern struct tx_model tx;

/* The handles ended that changed a block, since a row last set it to 0; those
 * that asked for too little room, and the changes made in none; the rounds of a
 * release refused to a handle that is shared; the blocks released as metadata;
 * and the files whose tails were given to a commit. */
extern int tx_ended, tx_short, tx_none, tx_refused, tx_forgot, data_told;

/* The leaves to change a block that may still be had, or -1 for all, and those
 * asked. One is refused with `leaves_error`: ENOMEM, as a journal refuses it
 * that has no memory for a frozen copy, unless a test sets another. The next
 * ones are not refused. With `leaves_new` a block that the handle has leave
 * for already is neither counted nor refused, as the journal gives it without
 * asking for memory. */
extern long leaves_left, leaves_asked;
extern int leaves_new, leaves_error;

/* The calls that note a handle in a node and those that wait for a commit. The
 * ID a node is given is the number of its handle, of all since the start. */
extern int tx_noted, tx_waits;

/* The writers that the mount counted when the last handle began. */
extern uint32_t tx_writers;

/* The last puts of removed inodes, and those made while the mount counted a
 * writer. */
extern int last_puts, last_puts_counted;

/* A block released in a handle may be given out again after that handle, or
 * with `tx_holds` only after a wait for a commit, as when one transaction has
 * many handles. */
extern int tx_holds;

/* A copy of the volume that a row makes with `disk_copy`, or 0: the model then
 * compares it with the volume at both ends of each handle, and counts in
 * `tx_loose` the blocks that changed in none, or in one that had no leave for
 * them. */
extern uint8_t *tx_watch;
extern int tx_loose;

/* A volume at a moment the machine may stop, and the blocks that the handle
 * which ended there had changed. */
struct shot {
    uint8_t *bytes;
    uint32_t used;
};

/* The copies made at the ends of handles, of one in `shots_of`, or of none for
 * 0; or, for a volume without a journal, with `shots_written` after each write
 * of the disk. `shots_waited` of them were made before the last wait for a
 * commit. */
#define SHOTS 512
extern int shots_of, shots_written, shot_count, shots_waited;
extern struct shot shots[SHOTS];

/** Forget the copies. */
void shots_clear(void);

/** The 16 or the 32 bits at `p`, and a store of 32. */
uint32_t rd16(const uint8_t *p);
uint32_t rd32(const uint8_t *p);
void wr32(uint8_t *p, uint32_t v);

/** The block size of the volume `v`. */
uint32_t v_block(const uint8_t *v);

/** The slot of inode `ino` in the volume `v`. */
uint8_t *v_inode(uint8_t *v, uint32_t ino);

/** Whether inode `ino` is taken in its bitmap; with `clear` it is freed
 * there. */
int v_taken(uint8_t *v, uint32_t ino, int clear);

/** The place in the volume `v` where the pointer to block `i` of the inode in
 * `slot` stands, in the slot or in its first indirect block. */
uint8_t *v_pointer(uint8_t *v, uint8_t *slot, uint32_t i);

/** Block `i` of the orphan file of `v`. */
uint8_t *v_file_block(uint8_t *v, uint32_t i);

/** The orphans the volume `v` names, each once: `listed` of them from the list
 * into `out` in its order, then those of the file. Their count, or -1 for a
 * list or a file that is not whole. */
int v_orphans(uint8_t *v, uint32_t *out, int cap, int *listed);

/** Read the file `path` whole into new memory, its length into `*bytes`. */
uint8_t *file_read(const char *path, uint64_t *bytes);

/** Write the `bytes` bytes of the volume `v` to `path`, its zeros as holes. */
void file_write(const char *path, const uint8_t *v, uint64_t bytes);

/** Run e2fsck with `flags` on the volume `v` and have its words in `said`: its
 * exit status. With `back` the volume it leaves is read back into `v`. */
int fsck(uint8_t *v, const char *flags, char *said, unsigned long size, int back);

/** Whether e2fsck finds nothing wrong with the volume `v`. */
int sound(uint8_t *v, const char *what);

/* The blocks of a group of the next volume made, or 0 for all it can have, and
 * the bytes of an inode of it, 256 or 128. */
extern int group_blocks, inode_bytes;

/** A volume of `mib` MiB of the fixture directory's `tree`, with blocks of
 * `block` bytes, the features `features` beside ext3's and an orphan file of
 * `file` blocks. It becomes the size of the disk. */
uint8_t *volume_make(int block, const char *features, int file, int mib);

/** The CRC-32C of `len` bytes at `p` from `crc`, a bit at a time. */
uint32_t slow_crc(uint32_t crc, const uint8_t *p, uint32_t len);

/** The checksum that Linux's `ext4_group_desc_csum` gives the descriptor `gd`
 * of `bytes` bytes, group `g`'s of the volume `v` with `uninit_bg` and without
 * `metadata_csum`: a CRC-16, taken a bit at a time. */
uint32_t slow_desc_crc16(const uint8_t *v, uint32_t g, const uint8_t *gd, uint32_t bytes);

/* The mount, its driver's part, and the journal, whose address alone counts:
 * a row gives it to the mount or takes it away with `ext2_journal_model`. */
extern struct vfs_mount mnt;
extern struct ext2_mount *em;
extern struct jbd2 journal;

#define OPS (vfs_ext2_type.ops)

/* The allocations and the reads that succeed in the end of the orphans in
 * `volume_mount` before one fails, or -1 for all. */
extern long fault_heap, fault_read;

/** Mount the volume `v`, which was not unmounted, as its journal has left it.
 * Its orphans are read, and with `end` ended. What the two calls answer. */
int volume_mount(const uint8_t *v, int end);

/** Unmount, all files closed, and leave the volume in `disk`. */
void volume_unmount(void);

/** Mount the copy `v` after a stop, end its orphans, and judge what is left: no
 * orphan named, nothing in memory, no old byte past a file's end, a sound
 * volume. */
void recovered(const uint8_t *v, const char *what);

#endif /* EXT2_VOLUME_HOST_H */

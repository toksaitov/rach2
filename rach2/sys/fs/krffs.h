#ifndef _KRFFS_H_
#define _KRFFS_H_

/*
 * KRFFS, the K&R first-fit file system: the node format, the offset
 * interface that works on any mount through a backend, and the boot root's
 * pointer interface over its mapped image.
 */

#include "../lib/kint.h"
#include "../lib/kdef.h"
#include "../lib/kstring.h"

/* File system magic number: "KR" in little-endian. */
#define KRFFS_FILE_SYSTEM_MAGIC 0x4B52

/* Maximum file name length, including the NUL terminator. */
#define KRFFS_FILE_NAME_BUFFER_SIZE 256

/* The root node's name is the empty string (it represents the "/"
 * directory). */
#define KRFFS_FILE_SYSTEM_ROOT_NODE_NAME ""

/* Default root node permissions (rwxr-xr-x). */
#define KRFFS_FILE_SYSTEM_ROOT_NODE_MODE 0755

/*
 * The type bits of a node's mode, with the POSIX values. A node's directory
 * is the one whose id is in its `parent_id`, KRFFS_ROOT_ID for the root
 * directory, and a directory is a reserved node whose mode has S_IFDIR. A
 * directory's id is its parent's id mixed with the hash of its name, so
 * that its children can name it; krffs.Readme.md gives the rules.
 */
#define KRFFS_S_IFMT   0170000u /* file-type mask within mode */
#define KRFFS_S_IFDIR  0040000u /* directory */
#define KRFFS_S_IFREG  0100000u /* regular file */
#define KRFFS_S_IFIFO  0010000u /* FIFO: a node with no data */
#define KRFFS_S_IFSOCK 0140000u /* socket file: a node with no data */

/* The dirty flag, a bit of the root node's mode: set while a writable mount
 * may have changes that are not yet on the medium, so that an image found
 * with it set is owed a check. A writable volume sets it as the last step of
 * its mount and clears it at its unmount, after a flush (krffsmount.c). A
 * disk root sets it at boot, written through, and `kernel_shutdown` clears
 * it when the debug shell's `halt`, `poweroff` or `reboot`, or `reboot(2)`,
 * stops the machine, and only if the write-back of the whole page cache
 * before it succeeded: a write-back walks the cache by slot and fails whole,
 * so a clear written first could reach the disk while another frame's write
 * failed, and leave an image that reads clean with data missing. A machine
 * that was killed, or whose flush failed, leaves it set. `sync` writes the
 * cache and leaves the flag. The bit lies above the nine permission bits
 * and below the 0170000 type field. No masked mode comparison sees it on
 * the root: stat reports the root with a fixed mode, chmod does not change
 * the root's mode, and the access check uses a fixed 0755 for the root. */
#define KRFFS_MODE_DIRTY 0004000u

/* The set-id and sticky bits of a node other than the root, stored and
 * reported in the 07777 width of the mode. `execve` applies the set-id bits
 * and the system call layer clears them after a modification; KRFFS only
 * stores them. KRFFS_MODE_SUID is the dirty flag's position, which is safe
 * because the dirty flag is only on the root node, and every permission
 * answer and every set-id clear tells the root by its identity rather than
 * by its mode. On a directory with the sticky bit, only an entry's owner,
 * the directory's owner or a privileged caller may remove or rename that
 * entry away. */
#define KRFFS_MODE_SUID      0004000u
#define KRFFS_MODE_SGID      0002000u
#define KRFFS_MODE_STICKY    0001000u
#define KRFFS_ROOT_ID        0u /* the parent_id of a node of the root directory */
#define KRFFS_PATH_MAX_DEPTH 64 /* max directory nesting krffs_node_path reconstructs */

/* A directory's mode is S_IFDIR with its permission bits; a regular file's
 * has no type bits, which `krffs_mode_type` reports as S_IFREG. A FIFO and
 * a socket have their own type bits and no data. */
#define KRFFS_IS_DIR(mode) (((mode) & KRFFS_S_IFMT) == KRFFS_S_IFDIR)

/**
 * The S_IF type bits a node's `mode` stands for: a directory's, a FIFO's or
 * a socket's own, and S_IFREG for a mode with none. The root's stored mode
 * has no type bits, so a caller answers for the root by identity.
 */
uint32_t krffs_mode_type(uint16_t mode);

/* Node types in the file system. */
typedef enum {
    KRFFS_ROOT_NODE,     /* The first node, which is the root directory */
    KRFFS_FREE_NODE,     /* Free space (available for allocation) */
    KRFFS_RESERVED_NODE, /* A file, a directory, a FIFO or a socket file */
    KRFFS_RESIZING_NODE  /* A field changes under the record in previous_node_size */
} krffs_node_type_t;

/* The record in `previous_node_size` of a KRFFS_RESIZING_NODE: the value of
 * one field in bits 0 to 31, the ordinary type in bits 32 to 39, and from
 * bit 40 the kind, which says the field. A size's is the target, and the
 * value of the others is the old one, which the repair puts back. */
#define KRFFS_RECORD_KIND_SHIFT 40
#define KRFFS_RECORD_SIZE       0u
#define KRFFS_RECORD_MODE       1u
#define KRFFS_RECORD_UID        2u
#define KRFFS_RECORD_GID        3u

/* Node timestamp, packed for on-disk compatibility. */
#pragma pack(push, 1)
typedef struct {
    int64_t seconds;
    int64_t nanoseconds;
} krffs_node_time_t;
#pragma pack(pop)

/*
 * On-disk KRFFS node, little-endian. Every node shares this header; its data
 * follows it immediately. Layout: [node header (357 bytes)][data (variable)].
 * A directory's `id` is its parent's id mixed with the DJB hash of its name
 * (`krffs_mix_hash`); a regular file's is a hash of its name that no node
 * refers to.
 */
#pragma pack(push, 1)
typedef struct krffs_node {
    uint16_t magic;                            /* Magic number 0x4B52 "KR" */
    uint8_t type;                              /* Node type (see krffs_node_type_t) */
    uint64_t id;                               /* Name hash, or a directory's mixed id */
    uint8_t name[KRFFS_FILE_NAME_BUFFER_SIZE]; /* Null-terminated name; empty for an orphan */
    uint16_t mode;                             /* Type, set-id, sticky and permission bits */
    uint32_t uid;                              /* Owner user ID */
    uint32_t gid;                              /* Owner group ID */
    krffs_node_time_t access_time;             /* Last access time */
    krffs_node_time_t modification_time;       /* Last modification time */
    krffs_node_time_t attribute_change_time;   /* Last attribute change time */
    uint64_t size;                             /* Total node size (header + data space) */
    uint64_t previous_node_size;               /* Backward link, or a marker's record */
    uint64_t data_size;                        /* Actual data bytes used */
    uint64_t parent_id; /* id of the containing directory (KRFFS_ROOT_ID at the root) */
} krffs_node_t;
#pragma pack(pop)

/* The boot root: its image in memory and its extent. */
typedef struct krffs_file_system {
    krffs_node_t *node; /* root node, the start of the file system */
    uint32_t size;      /* total size of the file system in bytes */
} krffs_file_system_t;

/*
 * How a mount reaches its image.
 *
 * The format is walked in offsets from the first byte of the region, and a
 * backend moves bytes between those offsets and wherever the image is.
 * `read` and `write` answer 0 on success and -1 on a failure. Writes may
 * reach the medium in any order until the next `sync`, so the order that
 * survives a stop is the caller's, and it is written down in
 * krffs.Readme.md. `sync` makes everything written so far durable, and
 * answers 0 or -1.
 *
 * `unit` is the size, a power of two, of the aligned pieces, from offset 0
 * of the region, that `write` stores whole or not at all, or 0 when it
 * stores every write whole: a write that fails part way may have stored
 * the pieces before the one that failed. A file's bytes go in such pieces,
 * so that a write that fails part way answers how many bytes went in, as
 * Linux's short write does, and never leaves bytes a reader sees that the
 * writer was told were not written.
 *
 * Each backend stores a single header or field whole in its cache, even
 * across a unit boundary. Power loss follows the on-disk order above.
 * The memory backend is one memcpy either way and never fails; the boot
 * root in memory uses it. The boot root on a disk uses the page cache's
 * copies, which answer a read the disk fails (`init_krffs_disk_root`).
 */
typedef struct krffs_backend {
    int (*read)(void *ctx, uint64_t offset, void *buffer, uint32_t size);
    int (*write)(void *ctx, uint64_t offset, const void *buffer, uint32_t size);
    int (*sync)(void *ctx);
    uint32_t unit;
} krffs_backend_t;

/* A mounted region: what reaches it, and how many bytes it has. A region is
 * addressed in 32 bits, which is the largest image this kernel can map or
 * cache and the largest file offset it has. */
typedef struct krffs_mount {
    const krffs_backend_t *backend;
    void *ctx; /* the backend's: the image's address, or the volume */
    uint32_t size;
    /* How many bytes the backend puts on the medium at a time, or 0 for one
     * that has no such unit. A field whose changed bytes fall in two of these
     * reaches the medium in two pieces, and a stop between them leaves a
     * value that was never written; the core fails such a write rather
     * than publish something no reader could make sense of. */
    uint32_t grain;
    /* How many bytes the device writes whole, 0 for memory: a 512-byte
     * sector. A block of `grain` bytes reaches the device as several of
     * these, and a stop can land between them, so a size that publishes a
     * change to the chain must change bytes of one sector only. */
    uint32_t sector;
    /* Offset of byte zero within the medium's first sector, below sector. */
    uint32_t sector_phase;
    /* A failed backward-link write forces removals to walk forward. */
    int stale_links;
    /* A check is owed, so the dirty flag stays set at unmount: the repair
     * left a search to fsck.krffs, or a rename's write failed with the file
     * perhaps in no directory. */
    int check_owed;
    /* A barrier or a size's store failed, so what the cache holds may reach
     * the medium in any order, a size that gave a node room among it; or a
     * shrink left its shorter length in the cache, where the old one on the
     * medium still counts the bytes it gave up. Until a barrier succeeds, no
     * operation writes into a node's room. */
    int unsettled;
    /* A failed repair or publication stopped the mount. Every write and
     * barrier fails until the next mount. */
    int halted;
    /* The offset of a copy that is not the file's node, which lookups and
     * listings pass over: a move's from its publication until the old node's
     * type is stored as free, and the one a halted mount could not withdraw.
     * 0, the root's, for none. */
    uint64_t withdrawn;
    /* Nodes without a name this mount made and has not freed or named
     * since: those it took the name off for a holder (`krffs_orphan_at`),
     * new nodes before their name, and copies of such nodes. An unmount or
     * a shutdown keeps the dirty flag while it is not 0, for the next mount
     * to free them, without reading the ring. */
    uint32_t orphans;
    /* Called once when the mount halts, for its owner to turn the mounts
     * that show it read-only; NULL for none. */
    void (*on_halt)(struct krffs_mount *mount);
    /* Called with the ring held alone when the bytes the node at `from` had
     * may become another's: with `to` its new place in the hold that frees
     * the old one, and with `to` `from` once a shorter length is stored, before
     * a byte past it is written. For the owner to point the node's record at
     * `to` and to have a read that began before made again. NULL for none. */
    void (*on_move)(struct krffs_mount *mount, uint64_t from, uint64_t to);
    /* Take the ring alone (`take` 1) or give it back (0), for a mount whose
     * readers run beside its changes: every store of a header is made so, in
     * a hold of its own or in one the caller has, and a reader shares the ring
     * from the first header it reads to the last. It nests, and may sleep. A
     * file's bytes are written without it. NULL for a mount whose caller lets
     * no reader in beside a change. */
    void (*ring)(struct krffs_mount *mount, int take);
    void *owner; /* the owner's, for the three calls above */
} krffs_mount_t;

/** The sector phase of the first data byte of the file at `offset`. */
uint32_t krffs_file_phase(const krffs_mount_t *mount, uint64_t offset);

/* The offset that is no node, since every real one is a byte of the region. */
#define KRFFS_NO_NODE ((uint64_t)-1)

/* Byte offsets of the fields a write publishes, for the backend's writes. */
#define KRFFS_FIELD_TYPE      2u
#define KRFFS_FIELD_ID        3u
#define KRFFS_FIELD_NAME      11u
#define KRFFS_FIELD_MODE      267u
#define KRFFS_FIELD_UID       269u
#define KRFFS_FIELD_GID       273u
#define KRFFS_FIELD_ATIME     277u
#define KRFFS_FIELD_MTIME     293u
#define KRFFS_FIELD_CTIME     309u
#define KRFFS_FIELD_SIZE      325u
#define KRFFS_FIELD_PREVIOUS  333u
#define KRFFS_FIELD_DATA_SIZE 341u
#define KRFFS_FIELD_PARENT    349u

/*
 * The fields every walk reads, which is the header without its name.
 *
 * The two runs of bytes are contiguous on the medium, so this is two reads:
 * the type and the id, then everything from the mode to the end of the
 * header. The layout follows the node's, so a read fills it directly.
 */
#pragma pack(push, 1)
typedef struct krffs_brief {
    uint8_t type;
    uint64_t id;
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    krffs_node_time_t access_time;
    krffs_node_time_t modification_time;
    krffs_node_time_t attribute_change_time;
    uint64_t size;
    uint64_t previous_node_size;
    uint64_t data_size;
    uint64_t parent_id;
} krffs_brief_t;
#pragma pack(pop)

/*
 * The offset interface: the format itself, on a mount.
 *
 * These address nodes by their offset from the first byte of the region and
 * reach the medium through the mount's backend, so one implementation
 * serves the boot root in memory and a volume on a device. `KRFFS_NO_NODE`
 * is the answer that is no node, and offset 0 is always the root. Two calls
 * that change one mount's image must not run at once, and krffsmount.c makes
 * such calls under the mount's namespace lock. A change takes the ring alone
 * for each header it stores (`ring` in krffs_mount_t); a call that only reads
 * takes nothing, and its caller shares the ring, or has the lock the changes
 * are made under. A call may sleep in the backend. The pointer interface below
 * is the boot root's, and it is these with the conversion done for it.
 */

/**
 * Read the header at `offset` into `out`, resolving a marked size.
 *
 * Returns 0, or -1 for a null argument, for a header that would not fit
 * inside the region, which is what a walk that has left the ring reaches,
 * or for a read of the backend that failed.
 */
int krffs_head(krffs_mount_t *mount, uint64_t offset, krffs_node_t *out);

/**
 * The inode number `stat` and `getdents64` report for a node of the boot
 * root: 1 for the root node, a directory's id, and for any other node its
 * `parent_id` mixed with its `id` (`krffs_mix_hash`).
 *
 * A directory's id is unique among directories, so it serves. A regular
 * file's id is a hash of its name, which files of one name in different
 * directories share, so the parent goes into the number; the number does
 * not change when KRFFS moves the file's bytes. Two files of one directory
 * whose names have one hash share a number. A volume reports offsets
 * instead (krffsmount.c).
 */
uint64_t krffs_node_ino(const krffs_node_t *node);

/**
 * The whole check of the ring: every node inside the region with the magic
 * number, a known type, a size of at least one header, a `data_size` that
 * fits (a free node's excepted) and, if reserved, a name that ends within
 * its field; the sizes tiling the region exactly; and each backward link
 * the size of the node before it. Every step is bounded by
 * `krffs_max_steps`. 1 when the ring passes, 0 when it does not or a read
 * fails.
 */
int krffs_chain_is_valid(krffs_mount_t *mount);

enum { KRFFS_WALK_FORWARD, KRFFS_WALK_LINKS, KRFFS_WALK_RECOVERY };

/** Validate the ring. Only a dirty mount preparing to repair accepts shadows.
 * Return 1 for a sound ring, 0 for bad format or -EIO for a failed read. */
int krffs_chain_walk(krffs_mount_t *mount, int mode);

/**
 * `krffs_chain_is_valid` without the backward links.
 *
 * What a mount requires of a volume it does not repair: the links are
 * derived from the forward chain, nothing that only reads follows them, and
 * a machine that stopped inside a change can have left them behind. A
 * mount that writes repairs them and then requires the whole check.
 */
int krffs_chain_is_walkable(krffs_mount_t *mount);

/* Which of the attributes a caller is setting. */
#define KRFFS_SET_UID   1
#define KRFFS_SET_GID   2
#define KRFFS_SET_ATIME 4
#define KRFFS_SET_MTIME 8
#define KRFFS_SET_MODE  16

/* The values of a `krffs_set_attrs_at`. */
typedef struct krffs_attrs {
    uint16_t mode; /* the permission, set-id and sticky bits */
    uint32_t uid;
    uint32_t gid;
    krffs_node_time_t atime;
    krffs_node_time_t mtime;
} krffs_attrs_t;

/**
 * Store the attributes of `set` that the KRFFS_SET_ bits of `what` select in
 * the reserved node at `offset`, wherever its header lies, keep the mode's
 * type bits, so a directory stays a directory, and stamp the change time.
 * The caller does not pass the root, whose mode has the dirty flag. Return
 * 0, or -1 when the header cannot be read, the medium fails or the node is
 * free. A call with a field whose changed bytes a sector's or a block's edge
 * cuts, the mode and the owner counting as one field, stores all or, on a
 * failure, none, and halts the mount when part of a change may have reached
 * the medium; in any other the stores before a failed one stay. A cut among
 * the owner and mode bytes sleeps in barriers.
 */
int krffs_set_attrs_at(krffs_mount_t *mount, uint64_t offset, int what, const krffs_attrs_t *set);

/**
 * `krffs_set_attrs_at` as the boot root stores them: the mode, which a caller
 * leaves out for the root node, the uid, the gid, the access and the
 * modification time, and then the change time, each one store wherever its
 * bytes lie. 0, or -1 for a header that cannot be read and at the first store
 * that fails, with those before it made: set-id bits a call clears are gone
 * before the owner changes.
 */
int krffs_store_attrs_at(krffs_mount_t *mount, uint64_t offset, int what, const krffs_attrs_t *set);

/**
 * Give the node at `offset`, which the boot root has just made as root's, the
 * uid, the gid and the mode bits of `set`, in that order and with no new change
 * time. 0, or -1 as in `krffs_store_attrs_at`.
 */
int krffs_set_new_owner(krffs_mount_t *mount, uint64_t offset, const krffs_attrs_t *set);

/**
 * The most nodes the region can hold, which bounds every walk: its size in
 * headers, and one more. It comes from the region, since a fixed bound
 * would stop a walk short of a node on a large volume.
 */
uint64_t krffs_max_steps(krffs_mount_t *mount);

/**
 * The offset of the node after the one at `offset` whose header is `head`,
 * 0 after the last. A size smaller than a header, which fails the mount's
 * check, answers 0 as well, so a walk that stops at the root ends there
 * instead of looping.
 */
uint64_t krffs_next_offset(krffs_mount_t *mount, uint64_t offset, const krffs_node_t *head);

/** `krffs_walk_err` with no error code. */
uint64_t krffs_walk(krffs_mount_t *mount, const char *path);

/**
 * The offset of the child named `name` of the directory at `dir`, one step
 * of a walk, or KRFFS_NO_NODE when there is none, `dir` is no directory,
 * or a read fails.
 *
 * `dir` 0, or KRFFS_NO_NODE, is the root directory. `name` is one component
 * of at least one byte, since an empty name matches an orphan; `.` and `..`
 * are the caller's.
 */
uint64_t krffs_child_at(krffs_mount_t *mount, uint64_t dir, const char *name);

/**
 * `krffs_child_at` with an error code in `*err`, when not NULL: 0 when the
 * child is found, -ENOENT when there is none or `dir` is no directory, and
 * -EIO for a read that failed before it was found.
 */
uint64_t krffs_child_at_err(krffs_mount_t *mount, uint64_t dir, const char *name, int *err);

/**
 * Resolve `path` to a node offset, honoring `.` and `..`.
 *
 * Slashes before and between components are skipped, and "/", "" or a NULL
 * `path` is the root, offset 0. A `..` whose directory cannot be found goes
 * to the root. A missing component answers KRFFS_NO_NODE with `*err`
 * -ENOENT, a read that fails before its node is found, a name's among
 * them, KRFFS_NO_NODE with -EIO, since the name it could not read may be
 * the one sought, and a component before the last that is not a directory
 * KRFFS_NO_NODE with -ENOTDIR; `err` may be NULL, and is 0 on success. The
 * walk checks no search permission; the mount table does (vfs.c).
 */
uint64_t krffs_walk_err(krffs_mount_t *mount, const char *path, int *err);

/**
 * The offset of the directory the node at `offset` is in, 0 for the root
 * directory. KRFFS_NO_NODE for KRFFS_NO_NODE, for a header that cannot be
 * read, and for a `parent_id` no reserved node has, which an orphan whose
 * directory was removed, or a damaged image, gives.
 */
uint64_t krffs_parent_offset(krffs_mount_t *mount, uint64_t offset);

/**
 * `krffs_parent_offset` with `*err` -EIO for a read that failed, which
 * a lookup of `..` must not take for no directory, and 0 otherwise.
 */
uint64_t krffs_parent_offset_err(krffs_mount_t *mount, uint64_t offset, int *err);

/**
 * Write the absolute, canonical path of the node at `offset` into `buf` of
 * `size` bytes, "/" for the root. 0; -EIO for a read that fails; or -1
 * for a null `buf`, a `size` of 0 or KRFFS_NO_NODE, a path that does not
 * fit, a node deeper than KRFFS_PATH_MAX_DEPTH, or a parent link no node
 * answers.
 */
int krffs_node_path_at(krffs_mount_t *mount, uint64_t offset, char *buf, uint32_t size);

/**
 * Read up to `size` bytes of the data of the node at `node`, starting `at`
 * bytes in, into `buffer`.
 *
 * Returns the number of bytes read, 0 at or past the end of the data, or -1
 * for KRFFS_NO_NODE, a null `buffer`, a read that fails, or a node that is
 * not reserved, so that a handle to a node since freed reads nothing rather
 * than what the space now holds.
 */
int krffs_read_at(krffs_mount_t *mount, uint64_t node, char *buffer, uint32_t size, uint32_t at);

/**
 * The two halves of `krffs_read_at`, for a reader that shares the ring for the
 * first alone. `krffs_reach_at` answers how many of `size` bytes, `at` bytes
 * in, the header of the node at `node` counts, 0 at or past the end, or -1 as
 * `krffs_read_at` does. `krffs_bytes_at` then copies them: 0, or -1 for a read
 * that failed. What it copied is the file's only when the node neither moved
 * nor was cut meanwhile (`on_move`).
 */
int krffs_reach_at(krffs_mount_t *mount, uint64_t node, uint32_t size, uint32_t at);
int krffs_bytes_at(krffs_mount_t *mount, uint64_t node, char *buffer, uint32_t size, uint32_t at);

/**
 * Write `size` bytes from `buffer` into the data of the reserved node at
 * `*node`, `at` bytes in, growing the node when the data would pass its
 * room.
 *
 * Decide whether to move before writing any data. The node moves if it
 * cannot grow in place, its new length has no safe store order, or either
 * timestamp would change bytes in two cache blocks. The copy includes the
 * bytes before and after an overwrite and is published with its final
 * length before the old node is freed. `*node` is the node's place on
 * return, on an error too. The bytes between the old end of the
 * data and `at` are zeroed, since they hold whatever the free space held,
 * and they and the bytes written reach the medium before `data_size` is
 * raised to count them, by `krffs_store_length`. Set the modification and
 * change times before writing in place or publishing a copy. A failed stamp
 * leaves the file's data and length intact. A write of 0 bytes changes
 * nothing and answers 0, as POSIX has it for a regular file. After a failed
 * barrier, no byte is written until one succeeds.
 *
 * The bytes go in pieces the backend stores whole (`unit`), so a write in
 * place that fails part way knows how many went in, and answers as Linux's
 * short write does: the bytes stored, when some were, and the length is
 * raised to count them; and when a later step fails, the barrier, the
 * length's store or the sync, the bytes stored inside the old length,
 * which readers see, when there are any.
 *
 * Returns `size`, or fewer as above; KRFFS_EBAD for a null argument or
 * KRFFS_NO_NODE or a node that is not reserved; KRFFS_ENOSPACE when the
 * node had to move and no free node held
 * the copy, with no byte of the file changed; or KRFFS_EIO when a read, a
 * write, a sync or a barrier failed and no byte a reader sees changed.
 */
int krffs_write_at(krffs_mount_t *mount, uint64_t *node, const char *buffer, uint32_t size,
                   uint32_t at);

/**
 * `krffs_create_node_at` of a regular file, mode 0644, owned by root. An
 * existing name, of a file or a directory, answers 0 and is left as it is.
 */
int krffs_create_at(krffs_mount_t *mount, const char *path);

/**
 * Create an empty node at `path` with `mode`, which has the type bits of a
 * FIFO or a socket, or none for a regular file, owned by `uid` and `gid`.
 *
 * The node is allocated with an empty name. Its id, the DJB hash of its
 * name, its parent, the mode, the owner and the three times reach the
 * medium before the name does, so the node is never found with fields it
 * was not made with. The parent's modification and change times are then
 * stamped. An existing name answers 0 and is left as it is.
 *
 * Returns 0; KRFFS_EBAD for a path with no last name or whose directory is
 * not found; KRFFS_ENOSPACE when no free node can hold the node; or
 * KRFFS_EIO when a read, a write or a sync the creation needed failed,
 * which a device removed on the way causes, so a caller can tell a
 * full volume from a failing one. A node published before such a failure
 * has no name, and the repair or `fsck.krffs` reclaims it.
 */
int krffs_create_node_at(krffs_mount_t *mount, const char *path, uint16_t mode, uint32_t uid,
                         uint32_t gid);

/**
 * Set the data of the node at `node` to `new_size` bytes, zeroing any
 * growth. Set its modification and change times before changing data or
 * length in place, or as part of the unpublished copy if the node moves.
 *
 * It takes the node and not a path, because a file whose name has been
 * taken away is still a file its holder may truncate, and there is no path
 * that names it. `*node_out`, when `node_out` is not NULL, is where the
 * node is afterwards, whatever the answer: the new offset once a move has
 * stored the old node's type as free, even when the removal then failed,
 * and the old one otherwise. A grow decides whether the node moves before
 * it zeroes anything, as `krffs_write_at` does, and its zeroes reach the
 * medium before the length that counts them.
 *
 * Returns 0; KRFFS_EBAD for KRFFS_NO_NODE, the root, a directory or a node
 * that is not reserved; KRFFS_ENOSPACE when the file had to move and no
 * free node held the copy; or KRFFS_EIO when a read, write, sync or
 * barrier failed.
 */
int krffs_truncate_node_at(krffs_mount_t *mount, uint64_t node, uint32_t new_size,
                           uint64_t *node_out);

/** Resize as krffs_truncate_node_at, preserving the times on an equal size
 * when stamp_times is zero, as for pathname truncate. */
int krffs_resize_node_at(krffs_mount_t *mount, uint64_t node, uint32_t new_size, uint64_t *node_out,
                         int stamp_times);

/**
 * `krffs_truncate_node_at` of the node `path` names, with a log record for
 * KRFFS_EBAD and KRFFS_ENOSPACE.
 */
int krffs_truncate_at(krffs_mount_t *mount, const char *path, uint32_t new_size,
                      uint64_t *node_out);

/**
 * Remove the node `path` names, which is not a directory, and stamp its
 * directory's modification and change times. 0, or -1 for a path that
 * names nothing, the root or a directory, or a removal that fails
 * (`krffs_remove_at`). The node is freed at once, so a caller whose node has
 * holders orphans it instead (`krffs_orphan_at`).
 */
int krffs_unlink_at(krffs_mount_t *mount, const char *path);

/**
 * Give the file `old_path` names the directory and the name of `new_path`.
 *
 * Neither the source nor an existing destination may be a directory, since
 * a directory's id is its parent's mixed with its name and its children
 * refer to it by that id. A rename to the name the file already has does
 * nothing at all, as POSIX requires. Everything that can refuse is settled
 * before the first write, the lookups of every name the rename's halfway
 * states could meet among them, so that a refusal leaves both names as
 * they were. Then an existing destination is removed, or orphaned
 * (`krffs_orphan_at`) when `held`, given `arg` and its offset, says its
 * caller holds it, which `*orphaned` then names; and a barrier puts that,
 * and any earlier removal of the name, on the medium before the file takes
 * the name. The node takes the new parent and the new name, with the DJB
 * hash of the name as its id, each followed by a barrier, in the order
 * whose halfway states meet no name already there, by way of a spare name
 * when both orders would. A field whose changed bytes a sector's or a
 * grain's edge cuts is written in pieces: a name's in the order whose
 * halfway names the directory does not have, a parent's in the order whose
 * halfway parents no directory has, the root included, after the new
 * parent is written into the id field, which nothing else reads of a file,
 * so that the repair (`krffs_repair_at`) can put the file into the
 * directory its id names if a stop leaves its parent naming none. The
 * directories left and entered get new modification and change times, and
 * the node a new change time.
 *
 * Returns 0, or -1 for a missing source, the root, a directory, a
 * destination path with no last name or whose directory is not found, a
 * read that failed, a rename with no order whose every halfway state
 * shows a name the directory does not have, a parent field an edge cuts
 * while a grain's edge cuts the id field or whose every order of pieces
 * shows a directory's id, a destination that is a directory or cannot be
 * removed, or a write that failed, which halts the mount until the next
 * mount's repair. `held` may be
 * NULL for a caller with no holders, and `orphaned` NULL when `held` is.
 */
int krffs_rename_err(krffs_mount_t *mount, const char *old_path, const char *new_path,
                     int (*held)(void *arg, uint64_t offset), void *arg, uint64_t *orphaned);

/** `krffs_rename_err` with no holders to keep a destination for: 0 or -1. */
int krffs_rename_at(krffs_mount_t *mount, const char *old_path, const char *new_path);

/**
 * Make an empty directory at `path` with S_IFDIR and the permission, set-id
 * and sticky bits of `mode`, owned by `uid` and `gid`, written as
 * `krffs_create_node_at` writes a node. Its id is its parent's mixed with
 * the hash of its name, which its children will have as their `parent_id`.
 *
 * Returns 0; KRFFS_EBAD for a name that is taken, or a path with no last
 * name or whose directory is not found; KRFFS_ETAKEN for a directory whose
 * id another directory has; or KRFFS_ENOSPACE or KRFFS_EIO as
 * `krffs_create_node_at` does.
 */
int krffs_mkdir_at(krffs_mount_t *mount, const char *path, uint16_t mode, uint32_t uid,
                   uint32_t gid);

/**
 * Remove the directory `path` names when no named node is in it, and stamp
 * its parent's modification and change times. An orphan does not keep the
 * directory, since it keeps its parent id but no path reaches it, so a
 * directory that holds only orphans is empty as POSIX means it. 0, or -1
 * for a path that is the root or not a directory, a named child, a read
 * that fails, or a removal that fails (`krffs_remove_at`). Whether the
 * directory is in use is the caller's question.
 */
int krffs_rmdir_at(krffs_mount_t *mount, const char *path);

/**
 * The `index`-th named child, in ring order, of the directory `path` names,
 * for a listing.
 *
 * Copies the child's name into `name_out`, cut to `buf_size` - 1 bytes and
 * ended with a NUL, and sets `*is_dir_out`, when `is_dir_out` is not NULL,
 * to 1 for a directory and 0 otherwise. Returns 1 for a child, 0 past the
 * last, and -1 for a null `name_out`, a `buf_size` of 0, a path that names
 * no directory, or a read that fails. Each call walks the ring from the
 * start, a teaching simplification.
 */
int krffs_readdir_at(krffs_mount_t *mount, const char *path, uint32_t index, char *name_out,
                     uint32_t buf_size, int *is_dir_out);

/**
 * Take the node at `offset` out of the namespace without freeing it, by
 * storing an empty name.
 *
 * No walk reaches a node with an empty name, and the scans that list or
 * count the children of a directory, or look for any, skip one, so it is in
 * no path, listing or count. It keeps its type, its data and its
 * parent id, so it is still a live file for whoever has it open and an
 * ordinary reserved node to the allocator. The caller frees it with
 * `krffs_remove_at` when its last holder lets it go. Returns 0, or -1 with
 * nothing changed for the root and KRFFS_NO_NODE, and -1 for a write that
 * fails, after which the name may still be there.
 */
int krffs_orphan_at(krffs_mount_t *mount, uint64_t offset);

/** Whether the node at `offset` is a copy that is not the file's node
 * (`withdrawn`), which lookups and listings pass over. */
int krffs_hidden(krffs_mount_t *mount, uint64_t offset);

/**
 * Free every orphan on the medium. Only a mount calls it, since no node has
 * a holder then.
 *
 * An orphan is kept by its holders and freed by the last of them, so a stop
 * between the two leaves one on the medium with nobody left to free it, and
 * since nothing else looks for a node with no name, its space would be lost
 * for good. At a mount there are no descriptors, so every reserved node
 * without a name is garbage. Returns how many it freed. The first read or
 * removal that fails, a neighbour's read inside a removal included, ends
 * the scan and halts the mount (`halted`), which owes the check and so
 * keeps the dirty flag, as a write that fails among a rename's does.
 */
uint32_t krffs_reap_orphans_at(krffs_mount_t *mount);

/**
 * Stamp the node at `offset` with the current real time: the modification
 * and change times for `what` KRFFS_STAMP_DATA, what a write does, and the
 * change time alone for any other `what`, what a chmod does. KRFFS_NO_NODE
 * is left alone. Return 0 on success or for KRFFS_NO_NODE, and a nonzero
 * result, with a log record, on the first failed store. A completed
 * modification-time store stands if the change-time store fails, unless an
 * edge cuts either on a volume, when they are one store.
 *
 * The access time is never stamped. KRFFS is reached through a write-back
 * cache, the page cache under a root in the window and the buffer cache
 * under a volume, so a stamp on every read would dirty a page on every read
 * and turn a reading workload into a writing one. An access time set
 * through `utimensat` is kept and reported, and nothing advances it, as on
 * a `noatime` mount; krffs.Readme.md states the rule.
 */
int krffs_stamp_at(krffs_mount_t *mount, uint64_t offset, int what);

/** Stamp the directory of the node at `offset`, whose entries a caller
 * changes, as `krffs_stamp_at` does with KRFFS_STAMP_DATA. A failure leaves
 * the directory's times and is logged. */
void krffs_stamp_parent(krffs_mount_t *mount, uint64_t offset);

/**
 * Allocate a reserved node with room for `size` bytes of data, first fit,
 * splitting the free node it takes when the rest can hold a header.
 *
 * With `original` a node, the new node is a copy of it, the move half of a
 * resize: its name, ids, mode, owner, times, data and `data_size`, the data
 * cut to `size`. With KRFFS_NO_NODE it has an empty name and a `data_size`
 * of `size`. The node is published by its type, written last and synced,
 * and on the disk root each step is flushed to the disk. Returns its
 * offset, or KRFFS_NO_NODE when no free node fits or a read, a write or a
 * sync failed.
 */
uint64_t krffs_allocate_at(krffs_mount_t *mount, uint64_t size, uint64_t original);

/**
 * Give the reserved node at `offset` room for `size` bytes of data.
 *
 * Growing takes room from the free node after it when that is large
 * enough, at least a header's worth, and otherwise moves the node to a new
 * allocation and frees the old one, so the answer may be another offset.
 * Shrinking returns the surplus to the free list, merged with a free node
 * after it. Both operations allow padding to place the free header or to
 * preserve the old low size byte. A remainder too small for a header stays
 * in the node. A grow changes the node's room and
 * not its length: `data_size` stays, and the caller stores the new length
 * once the bytes are written. A shrink below `data_size` stores the shorter
 * length first, since the surplus's header is written inside bytes the old
 * length counts, in an order that leaves a length between the two at every
 * stop; a length that crosses a sector where no such order exists moves the
 * node instead.
 *
 * Returns the node's offset, or KRFFS_NO_NODE for a `size` larger than the
 * region, an offset that is no reserved node, a move that found no room, a
 * write that failed, or a move whose old node could not be freed. The last
 * leaves one name on two nodes, or the old offset inside a free node when
 * the removal failed after the type was stored.
 */
uint64_t krffs_resize_at(krffs_mount_t *mount, uint64_t offset, uint64_t size);

/**
 * Free the reserved node at `offset` and merge it with its free neighbours
 * where each change of size can reach the medium whole.
 *
 * The type is stored as free first, and each merge is published by one
 * size, so a machine that stops between them leaves a ring that can still
 * be walked; the backward link of the node after the merged one is repaired
 * last, and a sync ends the call. Returns the sync's answer, or -1 for an
 * offset that is no reserved node, a read of its header or a neighbour's
 * that fails, or a store of the type that failed, each of which leaves the
 * node reserved, or for a merge's size whose store failed, which
 * marks the links stale. A merge whose size would change bytes of two
 * sectors or two blocks leaves the free nodes side by side.
 */
int krffs_remove_at(krffs_mount_t *mount, uint64_t offset);

/** Free a last holder's orphan. Return -1 and halt on a failed removal. */
int krffs_reap_at(krffs_mount_t *mount, uint64_t offset);

/**
 * The named reserved nodes of the region, files and directories. An orphan
 * is not counted, since no path names it. A read that fails ends the count.
 */
uint32_t krffs_count_at(krffs_mount_t *mount);

/**
 * Set the root's dirty flag, or clear it for a `dirty` of 0, and sync. 0
 * when the flag already had that value or the store and the sync succeed,
 * -1 otherwise.
 */
int krffs_set_dirty(krffs_mount_t *mount, int dirty);

/**
 * 1 when the root's dirty flag is set, which says that a check is owed and
 * not what is wrong; 0 when it is clear or the root cannot be read.
 */
int krffs_is_dirty(krffs_mount_t *mount);

/**
 * 1 when the boot root owes a check (`check_owed`), so that the shutdown
 * keeps its dirty flag; 0 otherwise.
 */
int krffs_root_check_owed(void);

/**
 * 1 when the boot root is halted (`halted`): a write that failed left it
 * in a state only the next mount's repair undoes, so a file's sync answers
 * EIO; 0 otherwise.
 */
int krffs_root_halted(void);

/** Halt the disk root and retain the dirty flag for recovery. */
void krffs_root_halt(void);

/** Whether writes on the disk root are part of a last-holder removal. */
int krffs_root_reaping(void);

/** The boot root's region, for its VFS mount (krffsmount.c), which sets `owner`
 * and the calls that go with it; NULL before `init_krffs` or
 * `init_krffs_disk_root` succeeds. */
krffs_mount_t *krffs_root_region(void);

/** `krffs_reap_at` on the boot root, for the last holder of the node at
 * `offset`; `krffs_root_reaping` answers 1 meanwhile. */
int krffs_root_reap(uint64_t offset);

/**
 * 1 when the boot root has made a node without a name and not freed or
 * named it since (`orphans`): a file unlinked while open or whose free
 * failed, or a new node whose name was not stored, which `fsck.krffs
 * --strict` would count as a repair owed; 0
 * otherwise. It reads nothing, so a shutdown can ask it of a disk that
 * no longer reads. The shutdown keeps the dirty flag then, and the next
 * mount frees the node.
 */
int krffs_root_has_orphans(void);

/**
 * Repair what a machine that stopped inside a change can leave.
 *
 * Finish marked sizes from their shadows first. Then repair the faults an
 * interrupted update can leave: a stale backward link, rebuilt from the
 * forward walk; a file whose parent names no directory, a rename between
 * the pieces of its parent field, which is put into the directory its id
 * names; one name on two nodes of a directory, an interrupted move or
 * rename, where the loser's name is cleared; and reserved nodes with no
 * name, freed by `krffs_reap_orphans_at`. Of two nodes with one name, a
 * directory keeps it over a file, since its children name it by its id,
 * and otherwise the node with more data keeps it, then the larger: the copy
 * of a grow holds the original's bytes and what was added, and the
 * original of a shrink holds the bytes its copy left out.
 * The counts go to `links`, `orphans` and `doubles`, any of which may be
 * NULL.
 *
 * The forward chain must already pass the KRFFS_WALK_RECOVERY check. The
 * search for one name on two nodes sorts an index of the named nodes, 16
 * bytes each and at most 262144 of them (KRFFS_REPAIR_NAMES in krffs.c), in
 * passes when there are more; with more nodes of one name hash than the
 * index holds, or no memory for it, `fsck.krffs` is left the search and
 * `check_owed` is set. A file is put back by its parent's pieces, in an
 * order whose halfway parents name no directory, with a barrier after
 * each; with no memory for the sorted directory ids, each id is tested by
 * a walk. Returns the last sync's answer, or -1 for a read or a write
 * that failed, or a parent no order puts back.
 */
int krffs_repair_at(krffs_mount_t *mount, uint32_t *links, uint32_t *orphans, uint32_t *doubles);

/**
 * The bytes still free in the region: the size of each free node less its
 * header, which is what a write can use. A region with no free node has 0.
 * A read that fails ends the sum.
 */
uint32_t krffs_free_at(krffs_mount_t *mount);

/*
 * The pointer interface of the boot root.
 *
 * The descriptor table, the system call layer and the boot code keep
 * `krffs_node_t` pointers into the root's mapped image, so these take and
 * answer with pointers and call the offset interface above on the root's
 * mount. A pointer outside the image is no node. A pointer is a name for a
 * node and is never read through: its fields are read with
 * `krffs_node_head` and stored with the setters, so that a read the disk
 * fails is an error and not a fault in the window. None of them takes a
 * lock of its own.
 */

/* The boot root, or NULL before `init_krffs` succeeds. */
extern krffs_file_system_t *krffs_fs;

/* Called on the boot root after each KRFFS_THROTTLE_BYTES that a write, a
 * fill or a copy of a node's data puts through the backend, with the
 * caller's lock on the root held, so that a disk page cache whose dirty
 * pages pass their limit writes them back before a fault must; NULL calls
 * nothing. It may sleep. */
extern void (*krffs_throttle)(void);
#define KRFFS_THROTTLE_BYTES (128u * 1024u)

/**
 * The node after `node` in the ring of `fs`, the root after the last, read
 * through the pointer: for an image wholly in memory, as the host tools
 * keep one, and never for the boot root, whose walks use `krffs_next_node`.
 *
 * A node smaller than its own header, which fails the mount's check,
 * answers the root, so a walk that stops at `fs->node` ends instead of
 * looping or reading out of bounds. NULL for a null argument.
 */
krffs_node_t *krffs_get_next_node(krffs_file_system_t *fs, krffs_node_t *node);

/**
 * `node` folded back into the region of `fs` by one region size when it
 * lies past either end of it; NULL for a null argument.
 */
krffs_node_t *krffs_wrap_node_position(krffs_file_system_t *fs, krffs_node_t *node);

/**
 * Copy the header of `node`, a node of the boot root, into `out`: 0, or -1
 * before the mount, for a pointer outside the image, or for a read that
 * fails, which a system call answers with EIO. On a disk root the header's
 * page may have to be read from the disk, and the pointer itself is read
 * only through here: a fault in the window whose read fails would panic.
 */
int krffs_node_head(const krffs_node_t *node, krffs_node_t *out);

/** Whether `node` of the boot root is a directory: 1 for the root, whose
 * stored mode has no type bits, and for a directory, 0 for any other node,
 * and -1 when its header cannot be read. */
int krffs_node_is_dir(const krffs_node_t *node);

/** `krffs_node_ino` of `node`, a node of the boot root, whose header is read
 * with `krffs_node_head`: 1 for the root, and 0, which no node has, when the
 * header cannot be read. */
uint64_t krffs_ino_of(const krffs_node_t *node);

/** The offset of `node` in the boot root's image, or KRFFS_NO_NODE for
 * NULL, before the mount, or for a pointer outside the image. */
uint64_t krffs_node_place(const krffs_node_t *node);

/**
 * The node after `node`, whose header is `head`, in the boot root's ring:
 * the root after the last, and for a size smaller than a header, so a walk
 * that stops at the root ends. The root for a pointer outside the image,
 * NULL before the mount.
 */
krffs_node_t *krffs_next_node(const krffs_node_t *node, const krffs_node_t *head);

/**
 * Store a field of `node`, a node of the boot root, through its backend, as
 * the system call layer changes a file's attributes: the whole `mode`, type
 * bits included, which the caller keeps; `uid`, `gid` or both, as the
 * KRFFS_SET_UID and KRFFS_SET_GID bits of `which` select; or the time at
 * `field`, KRFFS_FIELD_ATIME, KRFFS_FIELD_MTIME or KRFFS_FIELD_CTIME. Each
 * is one store, as the root's attribute changes are, and is not held to the
 * rule of a field that publishes a change (`krffs_put`). 0, or -1 before the
 * mount, for a pointer outside the image, for the root's mode, which holds
 * the dirty flag, on a halted root, or when the store fails, a page that
 * cannot be read in included.
 */
int krffs_node_set_mode(krffs_node_t *node, uint16_t mode);
int krffs_node_set_owner(krffs_node_t *node, uint32_t uid, uint32_t gid, int which);
int krffs_node_set_time(krffs_node_t *node, uint32_t field, int64_t seconds, int64_t nanoseconds);

/**
 * The child of `dir` named `name`, one step of a walk, for the VFS lookup.
 * `dir` NULL or the root node is the root directory; `name` is one
 * component of at least one byte. NULL when absent, when `dir` is no
 * directory, before the mount, or when a read fails, which `*err`, when
 * not NULL, tells apart: 0 when found, -ENOENT, or -EIO for a read that
 * failed before the child was found (`krffs_child_at_err`).
 */
krffs_node_t *krffs_child_err(krffs_node_t *dir, const char *name, int *err);

/** `krffs_child_err` for a caller that needs no error. */
krffs_node_t *krffs_child(krffs_node_t *dir, const char *name);

/**
 * The boot root's lookup count, which moves once a write that can change
 * what a lookup finds is made, read whole for a caller without the big
 * lock: one that read it under the big lock before a `krffs_child_err` and
 * reads the same count later knows that no such write has been made since,
 * though one may be under way. The count is 64 bits and never comes round
 * again. The VFS walk sequence covers a change of a name under way. Any
 * context; takes a spinlock that is last in the lock order.
 */
uint64_t krffs_names_stamp(void);

/**
 * Resolve `path` to its node, the root node for "/", as `krffs_walk` does.
 * NULL before the mount, or for a missing component or one before the last
 * that is not a directory, or a read that fails, which `*err`, when not
 * NULL, tells apart as `krffs_walk_err` does: 0 when found, -ENOENT,
 * -ENOTDIR or -EIO. Callers read the node's header for its type
 * (`krffs_node_head`).
 */
krffs_node_t *krffs_resolve_err(const char *path, int *err);

/** `krffs_resolve_err` for a caller that needs no error. */
krffs_node_t *krffs_resolve(const char *path);

/**
 * `krffs_reap_orphans_at` on the boot root, which the disk root runs at
 * every mount, before any descriptor exists. Returns the count, 0 before
 * the mount.
 */
uint32_t krffs_reap_orphans(void);

/**
 * `krffs_orphan_at` on the boot root: take `node` out of the namespace
 * without freeing it, for a file somebody still holds. A null `node`, the
 * root and a pointer outside the image are left alone. The release of the
 * last holder frees it (syscall_fs.c). 0, or -1 when the name was not
 * taken off: before the mount, for a null `node`, on a halted root or a
 * write that failed.
 */
int krffs_orphan_node(krffs_node_t *node);

/**
 * Take the name off `node`, which somebody still holds, and stamp the
 * modification and change times of the directory it left.
 *
 * The stamp is here rather than at the two callers, the `unlink` path of
 * the system call layer and the debug shell's `rm`, so that neither can
 * leave it out: removing a name changes the directory whether or not the
 * file it named goes with it. Returns `krffs_orphan_node`'s answer.
 */
int krffs_unlink_held(krffs_node_t *node);

/** Build the absolute, canonical path of `node` into buf: 0; -EIO for a
 * read that fails; -1 before the mount, for a null or foreign `node`, or
 * when it does not fit (`krffs_node_path_at`). */
int krffs_node_path(krffs_node_t *node, char *buf, uint32_t size);

/* The errors of the offset interface, negative so that a byte count is
 * never one. A write returns the bytes written, `KRFFS_EBAD` for an
 * argument it cannot use or a write of the medium that failed, or
 * `KRFFS_ENOSPACE` when the file had to grow and the file system had no
 * room. The two are
 * separate because the second is an ordinary full disk, which a program is
 * expected to handle. */
#define KRFFS_EBAD     (-1)
#define KRFFS_ENOSPACE (-2)
/* What a creation answers, beside those two, when a read, a write or a sync
 * it needed failed: a failing or removed device, not a full one. */
#define KRFFS_EIO      (-3)
/* What mkdir answers for a directory whose identifier, its parent's mixed
 * with the hash of its name, another directory already has: two names can
 * have one hash, and a name the format cannot hold beside the other is
 * neither a full volume nor a failing one. */
#define KRFFS_ETAKEN   (-4)

/**
 * `krffs_read_at` on a node of the boot root, for a caller that has the
 * node and so need not resolve a path again. -1 for a null argument.
 */
int krffs_read_node(krffs_node_t *node, char *buffer, uint32_t size, uint32_t offset);

/**
 * `krffs_write_at` on a node of the boot root. `*nodep` is updated when a
 * grow moves the node. KRFFS_EBAD before the mount or for a null argument.
 */
int krffs_write_node(krffs_node_t **nodep, const char *buffer, uint32_t size, uint32_t offset);

/**
 * `krffs_truncate_node_at` on a node of the boot root. `*nodep` is where
 * the node is afterwards, NULL when a failed move freed it. KRFFS_EBAD
 * before the mount or for a null argument.
 */
int krffs_truncate_node(krffs_node_t **nodep, uint32_t new_size, int stamp_times);

/* Read operations by path. */

/**
 * 0 when `path` names a node of the boot root other than the root and not
 * a directory; -1 otherwise, or before the mount. It keeps no state: a
 * descriptor resolves and keeps the node itself.
 */
int krffs_open(const char *path);

/**
 * `krffs_read_node` on the node `path` names; -1 for the root, a
 * directory, a missing path, a null `buffer`, or before the mount.
 */
int krffs_read(const char *path, char *buffer, uint32_t size, uint32_t offset);

/** The `data_size` of the node `path` names, 0 for the root, a missing
 * path, or before the mount. */
uint32_t krffs_get_file_size(const char *path);

/* Write operations by path. */
/* What krffs_stamp writes: data changed, or only the node's attributes. */
#define KRFFS_STAMP_DATA 1
#define KRFFS_STAMP_ATTR 2

/** `krffs_stamp_at` on a node of the boot root; a null `node` is left
 * alone. */
void krffs_stamp(krffs_node_t *node, int what);

/**
 * The directory `node` of the boot root is in, the root node for the root
 * directory. NULL before the mount, for a null `node`, and where
 * `krffs_parent_offset_err` finds no directory, with `*err`, when not NULL,
 * -EIO for a read that failed and 0 otherwise.
 */
krffs_node_t *krffs_parent_node_err(krffs_node_t *node, int *err);

/** `krffs_parent_node_err` for a caller that needs no error. */
krffs_node_t *krffs_parent_node(krffs_node_t *node);

/** `krffs_create_at` on the boot root; -1 before the mount. */
int krffs_create(const char *path);

/** `krffs_create_node_at` on the boot root, owned by root; -1 before the
 * mount. */
int krffs_create_node(const char *path, uint16_t mode);

/**
 * `krffs_write_node` on the node `path` names; -1 for the root, a
 * directory, a missing path, a null `buffer`, or before the mount. A move
 * of the node is not reported.
 */
int krffs_write(const char *path, const char *buffer, uint32_t size, uint32_t offset);

/**
 * `krffs_truncate_at` on the boot root, with only 0 or -1 for an answer.
 * A descriptor's truncation uses `krffs_truncate_node`, which also reports
 * a move.
 */
int krffs_truncate(const char *path, uint32_t new_size);

/** `krffs_unlink_at` on the boot root; -1 before the mount. */
int krffs_unlink(const char *path);

/** `krffs_rename_at` on the boot root; -1 before the mount. */
int krffs_rename(const char *old_path, const char *new_path);

/**
 * `krffs_rename_err` on the boot root, for a caller with holders: a
 * destination `held` says is held keeps its node without a name. 0, or -1,
 * also before the mount.
 */
int krffs_rename_node(const char *old_path, const char *new_path,
                      int (*held)(const krffs_node_t *node));

/**
 * Where a sector of the medium falls in the boot root's file `node`: how
 * many bytes into a sector its first data byte lies, the phase a loop
 * device over the file reports (`krffs_mount_t`'s `phase`). The image
 * starts on a sector.
 */
uint32_t krffs_node_phase(const krffs_node_t *node);

/* Directory operations: create, remove (must be empty), and enumerate
 * children. */

/** `krffs_mkdir_at` on the boot root, mode 0755 owned by root; -1 before the
 * mount. */
int krffs_mkdir(const char *path);

/** `krffs_rmdir_at` on the boot root; -1 before the mount. */
int krffs_rmdir(const char *path);

/** `krffs_readdir_at` on the boot root; -1 before the mount. */
int krffs_readdir(const char *path, uint32_t index, char *name_out, uint32_t buf_size,
                  int *is_dir_out);

/**
 * `krffs_resize_at` on the boot root; NULL before the mount, when `fs` is
 * not `krffs_fs`, for a null `node`, or when the resize fails.
 */
krffs_node_t *krffs_resize_reserved_node(krffs_file_system_t *fs, krffs_node_t *node,
                                         uint64_t size);

/**
 * `krffs_remove_at` on the boot root, whose answer is not reported;
 * nothing before the mount, when `fs` is not `krffs_fs` or when `node` is
 * NULL.
 */
void krffs_remove_reserved_node(krffs_file_system_t *fs, krffs_node_t *node);

/**
 * Bernstein's DJB hash of the NUL-terminated `str`, `h = h * 33 ^ c` from
 * 5381 in 64 bits; NULL hashes to 5381. It is the id the kernel gives a
 * regular file, and the name's part of a directory's id.
 */
uint64_t krffs_calculate_djb_hash(const uint8_t *str);

/**
 * Mount the boot root: the KRFFS image of `ramdisk_size` bytes whose first
 * byte is at `ramdisk_base`, reached through the memory backend.
 *
 * The base is wherever the image can be addressed: the Multiboot module in
 * place, or `PCWIN_BASE`, where the page-cache window maps the module
 * (`rach2.fswindow`). The first node must
 * have KRFFS_FILE_SYSTEM_MAGIC and the type KRFFS_ROOT_NODE, and the ring
 * must pass `krffs_chain_is_valid`. On success `krffs_fs` is the mounted
 * file system. Returns 0, or -1 with a log record for an image that is
 * missing, smaller than a header or malformed.
 */
int init_krffs(void *ramdisk_base, uint32_t ramdisk_size);

/**
 * Mount the disk boot root at `base`, a page-cache window of `size` bytes.
 * As `init_krffs`, but a dirty image with a valid forward chain can have
 * its backward links repaired before publication. The caller writes them
 * back when marking the mount dirty. `sector_bytes` is what the disk
 * writes whole, which no size that publishes a change to the chain may
 * cross with the bytes it changes. `flush` writes the page cache to disk
 * and returns 0 on success; it is the root's barrier, which an
 * allocation, a resize, a shrink and a write that raises a length call
 * between a write and the size, type or length that publishes it, and
 * before they write inside free space. `backend` reaches the image at
 * `base`, the page cache's copies on the disk root (`krffs_window_backend`
 * in kernel.c), so that a read the disk fails is an error the walks answer,
 * and not the panic of a fault in the window; NULL is the memory backend.
 */
int init_krffs_disk_root(void *base, uint32_t size, uint32_t sector_bytes, int (*flush)(void),
                         const krffs_backend_t *backend);

/** `krffs_count_at` on the boot root: its named reserved nodes, 0 before the
 * mount. */
uint32_t krffs_count_files(void);

/**
 * Record what the boot root was mounted from, and with what options, for
 * `/proc/mounts`.
 *
 * The boot code calls it at the moment a mount succeeds rather than derive
 * it afterwards, since the image does not say whether it came from a
 * module, the window over one or a disk. `source` is kept to 23 bytes and
 * `options` to 31, and NULL is the empty string.
 */
void krffs_set_mount(const char *source, const char *options);

/** The source `krffs_set_mount` recorded, "none" before it. */
const char *krffs_mount_source(void);

/** The options `krffs_set_mount` recorded, "ro" before it. */
const char *krffs_mount_options(void);

/** Bytes the boot root's region holds, for `statfs`; zero before a mount. */
uint32_t krffs_total_bytes(void);

/** Bytes still free in the boot root's region (`krffs_free_at`), for
 * `statfs`; zero before a mount. */
uint32_t krffs_free_bytes(void);

#endif /* _KRFFS_H_ */

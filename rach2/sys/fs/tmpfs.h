#ifndef _TMPFS_H_
#define _TMPFS_H_

/*
 * tmpfs: a file system whose files live in memory and go when it is
 * unmounted, as Linux's tmpfs. It has every kind of node: regular files,
 * directories, symbolic links, hard links, FIFOs, sockets and device nodes.
 * A regular file's bytes are a struct shmem (mm/shmem.h), which a shared
 * mapping maps page for page. /dev/shm is one, and the files of
 * memfd_create and the segments of System V shared memory are on another,
 * which no path reaches.
 */

#include "vfs.h"

extern const struct vfs_type vfs_tmpfs_type;

struct shmem;

/** The bytes of the regular file `node` of a tmpfs mount, for a shared
 * mapping of it; NULL for any other node. */
struct shmem *tmpfs_shmem(void *node);

/* The seals of a tmpfs file, with the values of fcntl's F_SEAL_ bits, in
 * order: no seal added, no smaller size, no larger size, no write, no write
 * from now on, which here is the same as no write, and no change of the
 * execute bits. A file made in a directory starts with TMPFS_SEAL_SEAL
 * alone, and a memfd with the seals `tmpfs_memfd` is given. */
#define TMPFS_SEAL_SEAL         0x01u
#define TMPFS_SEAL_SHRINK       0x02u
#define TMPFS_SEAL_GROW         0x04u
#define TMPFS_SEAL_WRITE        0x08u
#define TMPFS_SEAL_FUTURE_WRITE 0x10u
#define TMPFS_SEAL_EXEC         0x20u
#define TMPFS_SEAL_ALL          0x3Fu

/**
 * A regular file of `mnt` that no directory names, for memfd_create and for
 * a System V shared memory segment: `name` is kept for /proc/PID/fd, `mode`
 * has its permission bits and `seals` its first seals. The node comes back
 * in `*node` with one hold, and goes with its last: it has no name that
 * would keep it. 0, or -ENOMEM.
 */
int tmpfs_memfd(struct vfs_mount *mnt, const char *name, uint32_t mode, uint32_t seals,
                void **node);

/** The seals of the tmpfs file `node`. No shared mapping of a file with
 * TMPFS_SEAL_WRITE or TMPFS_SEAL_FUTURE_WRITE may be written, which mmap(2)
 * refuses with EPERM; one made before TMPFS_SEAL_FUTURE_WRITE goes on
 * writing, and one made before TMPFS_SEAL_WRITE refuses that seal. A reader
 * without the file's locks sees the seals of before a change or after it. */
uint32_t tmpfs_seals(void *node);

/* The chunk a write to a file sealed against growth is cut at: 2 MiB, the
 * largest folio of Linux's shmem with CONFIG_TRANSPARENT_HUGEPAGE. */
#define TMPFS_GROW_CHUNK 0x200000u

/**
 * The bytes of a write of `count` at `pos` that F_SEAL_GROW lets into a
 * file of `size` bytes: all of them when the write ends at or before the
 * end, and otherwise those before the last TMPFS_GROW_CHUNK boundary at or
 * below the end. Linux's generic_perform_write takes a write in chunks of
 * the mapping's largest folio, aligned to it, which for shmem under a
 * kernel with transparent huge pages, as Debian's, is 2 MiB, and
 * shmem_write_begin refuses the first chunk that would pass the end. 0 when
 * no byte fits, which the write answers -EPERM.
 */
uint32_t tmpfs_grow_room(uint64_t pos, uint32_t count, uint64_t size);

/**
 * Add `seals` to the tmpfs file `node`, as F_ADD_SEALS does: 0, -EINVAL for
 * a bit that is no seal, -EPERM when the file has TMPFS_SEAL_SEAL, or -EBUSY
 * for TMPFS_SEAL_WRITE while a shared mapping may write the file or a device
 * holds a page of it (`shmem_deny_writable`). A file with execute bits that
 * is sealed against their change is sealed against a change of size and
 * against writing too, as on Linux. The caller holds the file's write lock
 * and its node lock, so that no write and no change of size is under way. May
 * give way during the look at a large file's pages.
 */
int tmpfs_add_seals(void *node, uint32_t seals);

/**
 * A file of memfd_secret on `mnt`: a regular file of mode 0600 that no
 * directory names, owned by the caller, whose bytes only its shared mappings
 * reach. Its pages are counted for the caller's real user, as Linux counts them
 * in the user's locked_vm, against the RLIMIT_MEMLOCK of the process that
 * touches each, with no exception for privilege, and not in the committed
 * memory, which Linux's secretmem leaves them out of; a touch past the limit is
 * SIGBUS. read and write are -EINVAL, a size is set only while it is 0, else
 * -EINVAL, fallocate is -EOPNOTSUPP and fcntl's seal commands EINVAL, as on
 * Linux. The node comes back in `*node` with one hold. 0, or -ENOMEM.
 */
int tmpfs_secret_file(struct vfs_mount *mnt, void **node);

/** Whether the tmpfs node `node` is a file of memfd_secret. */
int tmpfs_secret(void *node);

/** The name `tmpfs_memfd` was given for the file `node`, or NULL for a file
 * made in a directory. */
const char *tmpfs_label(void *node);

/**
 * The directory the directory `node` of `mnt`, which the caller holds, is in,
 * its inode number into `*dir_ino`, and the name it has there, into `leaf` of
 * VFS_NAME_MAX + 1 bytes, both of one moment: 0, or 1 for the root and a
 * removed directory, which are in none. Takes no lock but a spinlock of the
 * mount's.
 */
int tmpfs_dir_entry(struct vfs_mount *mnt, const void *node, uint64_t *dir_ino, char *leaf);

/**
 * A new inode number of `mnt`, which no node of it is given, for an object
 * of the mount that has no node: shared anonymous memory takes one of the
 * mount `vfs_memfd_mount` has, as Linux's shmem_zero_setup makes its file's
 * inode on shm_mnt (mm/shmem.c:5383-5389). Takes no lock but a spinlock of
 * the mount's.
 */
uint64_t tmpfs_new_ino(struct vfs_mount *mnt);

#endif /* _TMPFS_H_ */

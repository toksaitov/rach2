/**
 * Fuzz harness for the ext2 driver (sys/fs/ext2.c): the input is the
 * volume. The seed is a 64 KiB volume mke2fs made; the format carries no
 * checksum in this revision, so a mutation reaches the parser as it is.
 *
 * fuzz-deps: rach2/sys/fs/ext2xattr.c
 * fuzz-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * fuzz-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * fuzz-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * fuzz-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * fuzz-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * fuzz-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * fuzz-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * fuzz-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * fuzz-deps: rach2/sys/fs/ext2_tx.c rach2/sys/fs/ext2_orphan.c
 * fuzz-deps: rach2/sys/fs/crc32c.c
 * fuzz-deps: rach2/sys/fs/jbd2_tx.c rach2/sys/fs/jbd2_commit.c
 * fuzz-deps: rach2/sys/fs/jbd2_revoke.c rach2/sys/fs/jbd2_checkpoint.c
 * fuzz-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * fuzz-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * fuzz-deps: rach2/sys/fs/posixacl.c
 * fuzz-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * fuzz-deps: tests/host/compat/buffer_kernel.c
 * fuzz-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c rach2/sys/fs/fatcommon.c
 * fuzz-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * fuzz-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * fuzz-deps: tests/host/compat/kheap_host.c tests/host/compat/blockmax_host.c
 * fuzz-deps: tests/host/compat/pressure_host.c tests/host/compat/atomic_host.c
 * fuzz-deps: tests/host/compat/frames_host.c
 * fuzz-deps: tests/host/compat/mutex_none.c tests/host/compat/kirq_on.c
 * fuzz-deps: tests/host/compat/kirq_none.c tests/host/compat/fsize_none.c
 * fuzz-deps: tests/host/compat/spin_none.c tests/host/compat/spinlock_host.c
 * fuzz-deps: tests/host/compat/rcu_none.c
 * fuzz-deps: tests/host/compat/dcache_none.c
 * fuzz-deps: tests/host/compat/psi_none.c
 */
#include "../../rach2/sys/fs/ext2.h"
#include "fs_common.h"
#include "../../rach2/sys/fs/ext2xattr.h"
#include "fuzz.h"

/** 0: no input closes the mount, whose wait for its writers alone reads the
 * clock. */
uint64_t tick_count(void)
{
    return 0;
}

/** Nothing: there is no scheduler here. */
void sched_service_point(void)
{}

/** Return 0: no hold of a sleeping lock is timed here. */
uint32_t timer_now_us(void)
{
    return 0;
}

/** No VM reclaim in the model. */
void mem_balance(void)
{}

/** Reclaim gives nothing back: the model's memory never runs short. */
uint32_t mem_reclaim_room(size_t frames)
{
    (void)frames;
    return 0;
}

/** The service point, as the kernel's with interrupts on: the code under
 * test runs with them on here. */
void sched_give_way(void)
{
    sched_service_point();
}

/** Return 0: the cycle counter does not run here. */
uint64_t arch_cycles(void)
{
    return 0;
}

/** A cycle is a microsecond here. */
uint64_t timer_cycles_us(uint64_t cycles)
{
    return cycles;
}

/** The cycles here are the clock's microseconds, the same on every
 * processor. */
int timer_cycles_agree(void)
{
    return 1;
}

/** Return 1: nothing the walk passes is ever absent. */
int vm_prefault_range(uintptr_t addr, uintptr_t len, int write)
{
    (void)addr;
    (void)len;
    (void)write;
    return 1;
}

/** Change the flags `mask` of the mount to those of `flags`, as the VFS
 * does. */
void vfs_mount_flags_set(struct vfs_mount *m, uint32_t mask, uint32_t flags)
{
    m->flags = (m->flags & ~mask) | (flags & mask);
}

/** Make the mount read-only for a fault and keep its first error, as the VFS
 * does. Returns whether it was writable. */
int vfs_mount_stop(struct vfs_mount *base, int error)
{
    int wrote = !(base->flags & VFS_MS_RDONLY);

    base->flags |= VFS_MS_RDONLY;
    base->stops++;
    if (!base->write_error) {
        base->write_error = error;
    }
    return wrote;
}

/** A write-back error recorded for the syncs to report: ignored, since
 * no input syncs through the VFS. */
void vfs_wb_err_set(struct vfs_mount *mnt, int rc)
{
    (void)mnt;
    (void)rc;
}

/** A file given to the volume, for which a removal on another waits: none
 * does, since an input has one volume. */
void vfs_given(struct vfs_mount *mnt)
{
    (void)mnt;
}

/** Whether the mount's device has gone, by the device's own mark. */
int vfs_mount_gone(const struct vfs_mount *m)
{
    return m->dev && (m->dev->flags & BLOCK_GONE);
}

/** The free of a file's own write-back error sequence: nothing, since no
 * input records one. */
void vfs_ino_forget(struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    (void)ino;
}

/** The put of an unlinked file a shared mapping's record holds: nothing,
 * since no input maps a file. */
void filemap_evict_unlinked(struct vfs_mount *mnt, uint64_t ino, void *node)
{
    (void)mnt;
    (void)ino;
    (void)node;
}

/** Take the check's progress tick, which draws nothing here. */
void klog_boot_progress_tick(void)
{}

/** Exercise the driver over the input, cut to `FS_IMAGE_MAX` bytes and
 * padded with zeros to a whole sector. */
int LLVMFuzzerTestOneInput(const unsigned char *data, unsigned long size)
{
    if (size > FS_IMAGE_MAX) {
        size = FS_IMAGE_MAX;
    }
    __builtin_memcpy(fs_image, data, size);
    __builtin_memset(fs_image + size, 0, FS_IMAGE_MAX - size);
    fs_image_bytes = (size + 511) & ~511ul;
    {
        unsigned char parsed[4096], replacement[4096], value[4096] = {0};
        struct vfs_xattr arg = {VFS_XATTR_SET, "DOSATTRIB", value, 1, 0};
        unsigned long used = size > sizeof(parsed) ? sizeof(parsed) : size;

        __builtin_memset(parsed, 0, sizeof(parsed));
        __builtin_memcpy(parsed, data, used);
        (void)ext2_xattr_check(parsed, sizeof(parsed));
        (void)ext2_xattr_read(parsed, sizeof(parsed), EXT2_XATTR_USER, "DOSATTRIB", value,
                              sizeof(value));
        (void)ext2_xattr_list(parsed, sizeof(parsed), 1, value, sizeof(value));
        (void)ext2_xattr_edit(parsed, replacement, sizeof(parsed), EXT2_XATTR_USER, &arg);
    }
    fs_exercise(&vfs_ext2_type);
    return 0;
}

#ifndef _EXT2_COMMON_H_
#define _EXT2_COMMON_H_

/*
 * What the harnesses of the ext2 driver share beside `fs_common.h`: the kernel
 * calls that driver alone makes, stubbed as the host tests stub them, and the
 * checksums of a volume that was laid out without them.
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/crc32c.h"
#include "fs_common.h"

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
int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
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

/** Nothing, as `vfs_wb_err_set`. */
void vfs_ino_err_set(struct vfs_mount *mnt, uint64_t ino, int rc)
{
    (void)mnt;
    (void)ino;
    (void)rc;
}

/** A file given to the volume, for which a removal on another waits: none
 * does, since an input has one volume. */
void vfs_given(struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    (void)ino;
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

/** The checksum of the first `bits` bits of the bitmap in block `at` of the
 * mounted volume `em`. */
static uint32_t bits_sum(const struct ext2_mount *em, ext2_blk_t at, uint32_t bits)
{
    return crc32c(em->csum.seed, fs_image + at * em->block_size, bits / 8);
}

/** Have the mounted volume `em` of one group, which was laid out without
 * checksums, go on with them, from the 16 bytes at `uuid`. Those of the two
 * bitmaps are made, without which nothing is allocated or freed. The harness
 * makes the others that its rows need. */
void ext2_sums_begin(struct ext2_mount *em, const uint8_t *uuid)
{
    uint8_t *gd = ext2_gd(em, 0);

    em->csum.on = 1;
    em->csum.seed = crc32c(~0u, uuid, 16);
    LE16_PUT(gd + 24, bits_sum(em, ext2_gd_place(em, 0, EXT2_BLOCK_BITMAP), em->bpg));
    LE16_PUT(gd + 26, bits_sum(em, ext2_gd_place(em, 0, EXT2_INODE_BITMAP), em->ipg));
}

#endif

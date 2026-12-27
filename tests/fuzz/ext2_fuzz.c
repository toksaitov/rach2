/**
 * Fuzz harness for the ext2 driver (sys/fs/ext2.c): the input is the
 * volume. The seed is a 64 KiB volume mke2fs made; the format carries no
 * checksum in this revision, so a mutation reaches the parser as it is.
 *
 * fuzz-deps: rach2/sys/fs/ext2xattr.c
 * fuzz-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * fuzz-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * fuzz-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * fuzz-deps: rach2/sys/fs/ext2_fresh.c
 * fuzz-deps: rach2/sys/fs/ext2_seek.c
 * fuzz-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * fuzz-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * fuzz-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * fuzz-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * fuzz-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/jbd2_recover.c
 * fuzz-deps: tests/host/compat/disks_one.c tests/host/compat/work_none.c
 * fuzz-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * fuzz-deps: rach2/sys/fs/ext2_tx.c rach2/sys/fs/ext2_orphan.c
 * fuzz-deps: rach2/sys/fs/ext2_refused.c
 * fuzz-deps: rach2/sys/fs/crc32c.c
 * fuzz-deps: rach2/sys/fs/jbd2_tx.c rach2/sys/fs/jbd2_revoke.c
 * fuzz-deps: tests/host/compat/jbd2_commit_none.c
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
 * fuzz-deps: tests/host/compat/filemap_none.c
 * fuzz-deps: tests/host/compat/psi_none.c
 * fuzz-deps: tests/host/compat/filecache_none.c
 * fuzz-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 */
#include "../../rach2/sys/fs/ext2.h"
#include "ext2_common.h"
#include "../../rach2/sys/fs/ext2xattr.h"
#include "fuzz.h"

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
        struct ext2_xattrs at = {parsed, sizeof(parsed), 0};
        unsigned long used = size > sizeof(parsed) ? sizeof(parsed) : size;
        int inside;

        __builtin_memset(parsed, 0, sizeof(parsed));
        __builtin_memcpy(parsed, data, used);
        for (inside = 0; inside < 2; inside++) {
            at.inside = inside;
            at.bytes = inside ? 96 : sizeof(parsed);
            (void)ext2_xattr_check(&at);
            (void)ext2_xattr_read(&at, EXT2_XATTR_USER, "DOSATTRIB", value, sizeof(value));
            (void)ext2_xattr_same(&at, EXT2_XATTR_USER, "DOSATTRIB", value, 1);
            (void)ext2_xattr_list(&at, 3, value, sizeof(value));
            (void)ext2_xattr_edit(&at, replacement, EXT2_XATTR_USER, &arg);
        }
    }
    fs_exercise(&vfs_ext2_type);
    return 0;
}

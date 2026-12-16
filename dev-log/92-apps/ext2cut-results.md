# Ext2 power cuts on i686 and on a loop device

Task [#6327](https://github.com/toksaitov/rach2/issues/6327) used candidate `e3b3f5b8d5` on the testing host under QEMU with KVM.

## Small volumes

The candidate mounts ext2 with 1 KiB or 2 KiB blocks read-only because the buffer cache writes a whole 4 KiB buffer. Two dependent metadata blocks in one buffer cannot be written in order. This rule is independent of inode size, `filetype` and `sparse_super`. All eight mount probes returned `EROFS` from `mkdir`: 1 KiB and 2 KiB blocks crossed with 128-byte and 256-byte inodes on both architectures, with `filetype` and `sparse_super` disabled. The kernel logged the block-size rule in each boot. The requested `ops` seeds 1 to 3 could not run on those shapes.

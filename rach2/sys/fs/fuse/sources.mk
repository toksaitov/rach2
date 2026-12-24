# sys/fs/fuse/sources.mk: FUSE: /dev/fuse, its protocol and its mounts, for
# rach2/sources.mk, which every architecture compiles.

FUSE_C_SRC = sys/fs/fuse/fuse.c sys/fs/fuse/connection.c sys/fs/fuse/device.c sys/fs/fuse/cache.c \
	sys/fs/fuse/inode.c sys/fs/fuse/file.c sys/fs/fuse/mount.c sys/fs/fuse/control.c \
	sys/fs/fuse/xattr.c sys/fs/fuse/uring.c sys/fs/fuse/passthrough.c sys/fs/fuse/writeback.c \
	sys/fs/fuse/ops.c

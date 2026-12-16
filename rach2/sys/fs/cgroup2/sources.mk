# sys/fs/cgroup2/sources.mk: the cgroup2 file system that shows the hierarchy
# of sys/proc/cgroup, for rach2/sources.mk, which every architecture compiles.

CGROUP2_C_SRC = sys/fs/cgroup2/mount.c sys/fs/cgroup2/control.c

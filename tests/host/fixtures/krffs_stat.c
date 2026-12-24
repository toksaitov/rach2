/*
 * krffs_stat.c: the inode number the KRFFS root gives to the old and the
 * wide stat calls, through the stat functions of rach2/sys/syscall_fs.c and
 * vfs.c's kfs_getattr, over krffs_hosttest.c's core and image.
 *
 * The rules of mk/host-fixtures.mk extract the functions unchanged with
 * extract.c: krffs_stat_types.inc has the stat structures of
 * arch/i686/uabi.h, fs/vfs.h and syscall_fs.c, and krffs_stat_funcs.inc the
 * stat functions of syscall_fs.c, the walk that both stats share among them,
 * and kfs_getattr. This file supplies the user copies, a walk without the big
 * lock that leaves every path to the one under it, and a resolver backed by
 * the KRFFS walk. It runs krffs_hosttest.c's rows first, and passes only when
 * they pass.
 */
#define main core_main
#include "../krffs_hosttest.c"
#undef main

#include "krffs_stat_types.inc"

#define __user
#define EFAULT            14
#define EOVERFLOW         75
#define NS_OVERFLOW_ID    65534u
#define S_IFMT            0170000
#define S_IFDIR           0040000
#define ENOTDIR           20
#define S_IFREG           0100000
#define VFS_S_IFDIR       S_IFDIR
#define VFS_S_IFREG       S_IFREG
#define VFS_WALK_NOFOLLOW 1
#define VFS_WALK_LOCK     2
#define PATH_END_SLASH    1
#define PATH_END_DOT      2
#define PATH_END_DOTDOT   3

/* The kernel's interfaces the stat functions call, reduced to one root mount
 * whose walk is krffs_resolve. */
static int current_proc = 1;
struct vfs_mount {
    int unused;
};
struct vfs_ref {
    struct vfs_mount *mnt;
    void *node;
};

static void vfs_walk_unlock(struct vfs_mount *m)
{
    (void)m;
}
struct vpath {
    int unused;
};
#define AT_FDCWD (-100)
static char path_page[4096];

/** Copy the path `in` to the one page, `*out`: 0, or -1 for a longer one. */
static int user_text(const char *in, char **out)
{
    unsigned n = k_strlen(in) + 1;
    if (n > sizeof(path_page)) {
        return -1;
    }
    k_memcpy(path_page, in, n);
    *out = path_page;
    return 0;
}
static int path_names_dir(const char *raw, int len);

/** The text is canonical already; `*dir` is whether its end names a
 * directory. */
static int path_from_text_dir(int dirfd, char *text, char **out, int *dir)
{
    (void)dirfd;
    *dir = path_names_dir(text, (int)k_strlen(text));
    *out = text;
    return 0;
}

#define AT_SYMLINK_NOFOLLOW 0x100
#define CALL_LOCKED         1

/** The rows call without the big lock. */
static int bkl_held(void)
{
    return 0;
}

/** The rows run on one thread, so the walk has nothing to lock. */
static int vfs_names_lock(void)
{
    return 0;
}

/** Give back what `vfs_names_lock` took, nothing. */
static void vfs_names_unlock(int how)
{
    (void)how;
}

/** Every path goes to the walk under the big lock. */
static int32_t stat_at_unlocked(int dirfd, const char *raw, int flags, struct kstat *kst, int *root)
{
    (void)dirfd;
    (void)raw;
    (void)flags;
    (void)kst;
    (void)root;
    return CALL_LOCKED;
}

static void path_buf_put(char *buf)
{
    (void)buf;
}

static int copy_to_user(void *out, const void *in, unsigned n)
{
    k_memcpy(out, in, n);
    return 0;
}

static int vfs_resolve(int a, const char *p, int f, struct vfs_ref *r, int b, int c)
{
    (void)a;
    (void)f;
    (void)b;
    (void)c;
    r->mnt = 0;
    r->node = krffs_resolve(p);
    return r->node ? 0 : -1;
}

static const struct vpath *vfs_synth_vpath(struct vfs_mount *m, void *n)
{
    (void)m;
    (void)n;
    return 0;
}

static int mnt_is_root(struct vfs_mount *m)
{
    (void)m;
    return 1;
}

static void vfs_ref_release(struct vfs_ref *r)
{
    (void)r;
}

static int synth_stat(const struct vpath *p, struct kstat *s, int f)
{
    (void)p;
    (void)s;
    (void)f;
    return -1;
}

static int vfs_fill_stat64(struct kstat *s, const struct vfs_ref *r)
{
    (void)s;
    (void)r;
    return -1;
}

static void stat64_boot_times(struct kstat *s)
{
    (void)s;
}

static uint32_t uid_seen(uint32_t kid)
{
    return kid;
}

static uint32_t gid_seen(uint32_t kid)
{
    return kid;
}

#include "krffs_stat_funcs.inc"

int main(void)
{
    const char *paths[] = {"/", "/tmp/.."};
    unsigned i;
    if (core_main(0, NULL)) {
        return 1;
    }
    make_image(image, IMAGE_SIZE);
    ((krffs_node_t *)image)->mode = 0755;
    check(init_krffs(image, IMAGE_SIZE) == 0 && krffs_mkdir("/tmp") == 0, "root stat fixture");
    for (i = 0; i < 2; i++) {
        struct linux_stat old;
        struct user_stat wide;
        struct kstat node, found;
        struct vfs_stat attr;
        check(do_old_stat(paths[i], &old, 1) == 0 && old.st_ino == 1 &&
                  (old.st_mode & 0170000) == S_IFDIR,
              "root old stat inode is 1");
        check(stat64_locked(paths[i], 0, 1, &found) == 0 && stat64_put(&wide, &found) == 0 &&
                  wide.st_ino == 1 && wide.__st_ino == 1,
              "root stat64 inode is 1");
        krffs_fill_stat64(&node, krffs_resolve(paths[i]));
        check(node.st_ino == 1, "root node stat64 inode is 1");
        check(kfs_getattr(0, krffs_resolve(paths[i]), &attr) == 0 && attr.ino == 1,
              "root VFS inode is 1");
    }
    if (fails) {
        return 1;
    }
    printf("krffs-stat: root stat paths pass\n");
    return 0;
}

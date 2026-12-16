/*
 * filecap.c: file capabilities, the security.capability attribute through
 * which a program holds a few of root's rights without being set-user-ID, as
 * Linux 6.12's security/commoncap.c reads and removes them. execve applies
 * them (`exec_ids` in syscall_proc.c).
 */

#include "filecap.h"

#include "ns.h"
#include "process.h"
#include "../fs/vfs.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"

/* The attribute, Linux's struct vfs_ns_cap_data: little-endian words, the
 * first of the revision and the effective flag, then each half's permitted
 * and inheritable words, and in the third revision the user id that is root
 * in the namespace the capabilities are for. */
#define CAP_REVISION_MASK 0xFF000000u
#define CAP_REVISION_1    0x01000000u
#define CAP_REVISION_2    0x02000000u
#define CAP_REVISION_3    0x03000000u
#define CAP_FLAG_EFF      0x000001u

#define CAP_SIZE_1 12u
#define CAP_SIZE_2 20u
#define CAP_SIZE_3 24u

/** Whether the strings `a` and `b` are the same. */
static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

int filecap_named(const char *name)
{
    return same(name, FILECAP_NAME);
}

/** The number of halves an attribute of `size` bytes that begins with
 * `magic` gives each set, or 0 for one of no known form. */
static uint32_t filecap_halves(uint32_t magic, uint32_t size)
{
    switch (magic & CAP_REVISION_MASK) {
    case CAP_REVISION_1:
        return size == CAP_SIZE_1 ? 1u : 0u;
    case CAP_REVISION_2:
        return size == CAP_SIZE_2 ? 2u : 0u;
    case CAP_REVISION_3:
        return size == CAP_SIZE_3 ? 2u : 0u;
    default:
        return 0;
    }
}

int filecap_check(const void *value, uint32_t size)
{
    uint32_t magic;

    if (size < sizeof(magic)) {
        return -EINVAL;
    }
    k_memcpy(&magic, value, sizeof(magic));
    if ((magic & ~CAP_REVISION_MASK & ~CAP_FLAG_EFF) != 0 || filecap_halves(magic, size) < 2u) {
        return -EINVAL;
    }
    return 0;
}

/** Whether kernel user id `root` is root in `ns` or in a namespace above. */
static int root_over(const struct userns *ns, uint32_t root)
{
    for (; ns; ns = ns->parent) {
        if (ns_uid_from_kernel(ns, root) == 0) {
            return 1;
        }
    }
    return root == 0;
}

void filecap_read(const struct vfs_ref *ref, const struct userns *ns, struct filecap *fc)
{
    uint32_t w[CAP_SIZE_3 / 4u];
    struct vfs_xattr arg;
    uint32_t halves, i;
    int got;

    k_memset(fc, 0, sizeof(*fc));
    k_memset(&arg, 0, sizeof(arg));
    arg.op = VFS_XATTR_GET;
    arg.name = FILECAP_NAME;
    arg.value = w;
    arg.size = sizeof(w);
    vfs_node_lock(ref);
    got = vfs_xattr(ref->mnt, ref->node, &arg);
    vfs_node_unlock(ref);
    if (got < (int)CAP_SIZE_1) {
        return;
    }
    halves = filecap_halves(w[0], (uint32_t)got);
    if (halves == 0 || !root_over(ns, (uint32_t)got == CAP_SIZE_3 ? w[5] : 0u)) {
        return;
    }
    for (i = 0; i < halves; i++) {
        fc->prm[i] = w[1u + 2u * i] & CAP_FULL_WORD(i);
        fc->inh[i] = w[2u + 2u * i] & CAP_FULL_WORD(i);
    }
    fc->effective = (w[0] & CAP_FLAG_EFF) != 0;
    fc->held = 1;
}

int filecap_kill(struct vfs_mount *mnt, void *node)
{
    struct vfs_xattr arg;
    int rc;

    /* A FUSE daemon's own system drops them at its write or chown, and here
     * each question would be a request to the daemon. */
    if (!mnt->type->ops->xattr || same(mnt->type->name, "fuse")) {
        return 0;
    }
    k_memset(&arg, 0, sizeof(arg));
    arg.op = VFS_XATTR_GET;
    arg.name = FILECAP_NAME;
    if (vfs_xattr(mnt, node, &arg) < 0) {
        return 0;
    }
    arg.op = VFS_XATTR_REMOVE;
    rc = vfs_xattr(mnt, node, &arg);
    return rc == -ENODATA ? 0 : rc;
}

/* The capabilities a program's file gives it, its security.capability. */

#ifndef _FILECAP_H_
#define _FILECAP_H_

#include "../lib/kint.h"

struct userns;
struct vfs_mount;
struct vfs_ref;

#define FILECAP_NAME "security.capability"

/* A file's capability sets, as `filecap_read` finds them. */
struct filecap {
    int held;      /* the file has them; the rest is zero when it has not */
    int effective; /* the program's effective set is its whole permitted one */
    uint32_t prm[2];
    uint32_t inh[2];
};

/**
 * Read the capabilities of the file at `ref` into `*fc` for a program that
 * user namespace `ns`, NULL for the first, is to run, as Linux's
 * `get_vfs_caps_from_disk` does: none for a file without the attribute, with
 * one of no known form, or whose attribute names the root of a namespace
 * that is neither `ns` nor above it. The caller holds the reference.
 */
void filecap_read(const struct vfs_ref *ref, const struct userns *ns, struct filecap *fc);

/** Whether the attribute's full name `name` is that of file capabilities. */
int filecap_named(const char *name);

/** Whether `value` of `size` bytes is an attribute Linux would store: 0, or
 * -EINVAL. */
int filecap_check(const void *value, uint32_t size);

/**
 * Remove the capabilities of `node` of `mnt` before its data or its owner
 * changes, as Linux's `security_inode_killpriv` does, whoever the caller is.
 * The caller holds the node's lock where its type has one. Returns 0, or the
 * error of the removal.
 */
int filecap_kill(struct vfs_mount *mnt, void *node);

#endif /* _FILECAP_H_ */

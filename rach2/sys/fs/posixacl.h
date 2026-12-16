/* POSIX ACLs in memory and their rules, shared by the file systems that keep
 * them: ext2 in its attribute blocks and tmpfs in its nodes. */
#ifndef _FS_POSIXACL_H_
#define _FS_POSIXACL_H_

#include "../lib/kint.h"

/* The tags of an ACL's entries and its permission bits, Linux's values. */
#define ACL_USER_OBJ  0x01u
#define ACL_USER      0x02u
#define ACL_GROUP_OBJ 0x04u
#define ACL_GROUP     0x08u
#define ACL_MASK      0x10u
#define ACL_OTHER     0x20u
#define ACL_RWX       7u

/* The id an entry without one carries in the xattr form. */
#define ACL_UNDEFINED_ID 0xFFFFFFFFu

/* The two ACLs of a file, by the name indexes ext2 stores them under. */
#define POSIX_ACL_ACCESS  2
#define POSIX_ACL_DEFAULT 3

#define POSIX_ACL_ACCESS_NAME  "system.posix_acl_access"
#define POSIX_ACL_DEFAULT_NAME "system.posix_acl_default"

struct vfs_xattr;

/* One entry of a POSIX ACL in memory, Linux's `struct posix_acl_entry`. */
struct posix_acl_entry {
    uint32_t tag;  /* ACL_USER_OBJ to ACL_OTHER */
    uint32_t perm; /* 4 read, 2 write, 1 execute */
    uint32_t id;   /* the kernel's user or group id of a named entry */
};

/* A POSIX ACL in memory: `count` entries at `e`, from the heap; none when
 * `count` is 0. */
struct posix_acl {
    uint32_t count;
    struct posix_acl_entry *e;
};

/* The ACLs a new inode takes from its directory's default ACL
 * (`posix_acl_inherit`), each empty for none. */
struct posix_acl_new {
    struct posix_acl access;
    struct posix_acl dflt;
};

/** Free the entries of `a` and leave it empty, which is no ACL. */
void posix_acl_free(struct posix_acl *a);
/** Make `a` an ACL of `count` entries, uninitialised; 0 or -ENOMEM. */
int posix_acl_alloc(struct posix_acl *a, uint32_t count);
/** Make `to` a copy of `from`, empty for an empty one; 0 or -ENOMEM. */
int posix_acl_copy(struct posix_acl *to, const struct posix_acl *from);
/** Whether an entry of `tag` has no id: the owner's, the owning group's, the
 * mask's and the others'. */
int posix_acl_short(uint32_t tag);

/** POSIX_ACL_ACCESS or POSIX_ACL_DEFAULT for the ACL whose full attribute
 * name is `name`, or 0 for a name that is not an ACL's, or for NULL. */
int posix_acl_index(const char *name);
/** Decode the xattr form `v` of `size` bytes into `a` and check its order,
 * as Linux's `posix_acl_from_xattr` and `posix_acl_valid`: 0, -EOPNOTSUPP
 * for another version, -EINVAL for a malformed value, an id the caller's
 * namespace does not map or an ACL out of order, or -ENOMEM, with `a` empty
 * but for 0. */
int posix_acl_from_xattr(const uint8_t *v, uint32_t size, struct posix_acl *a);
/** Encode `a` in the xattr form into `out` of `size` bytes, as Linux's
 * `posix_acl_to_xattr`: its bytes, which `size` 0 only asks for, or
 * -ERANGE when they do not fit. */
int posix_acl_to_xattr(const struct posix_acl *a, uint8_t *out, uint32_t size);
/**
 * The ACL a setxattr or removexattr `arg` of the ACL `index` gives a file of
 * `mode` owned by `uid`, into `a`, empty for a removal, as Linux's
 * `do_set_acl` and `set_posix_acl`: a value is decoded first; then a file
 * system that keeps none (`kept` 0) and a symbolic link are -EOPNOTSUPP, a
 * default ACL of anything but a directory is -EACCES, or 1, nothing to do,
 * for a removal, a caller who neither owns the file nor holds CAP_FOWNER
 * over it -EPERM, and an ACL out of order -EINVAL. An empty value removes
 * the ACL, and the flags are not read. `a` is empty but for 0.
 */
int posix_acl_take(const struct vfs_xattr *arg, int index, int kept, uint32_t mode, uint32_t uid,
                   struct posix_acl *a);
/**
 * Fit `*mode` of a file of `uid` and `gid` to its new access ACL `a`, as
 * Linux's `posix_acl_update_mode`: an ACL the mode says all of is freed, and
 * the set-group-ID bit is cleared for a caller outside the file's group
 * without CAP_FSETID over it. 0 or -EINVAL.
 */
int posix_acl_update_mode(struct posix_acl *a, uint32_t uid, uint32_t gid, uint32_t *mode);
/**
 * Judge the `want` bits of a file of `owner` and `group` by its access ACL
 * `a`, as Linux's `posix_acl_permission`: the owner by its entry, a named
 * user by theirs under the mask, and a member of the owning group or of
 * named groups by the first such entry that grants all of `want`, under the
 * mask, else refused; anyone else by the others' entry. `use_real` judges by
 * the real ids. 0, -EACCES, or -EIO for an ACL without the others' entry or
 * with a tag Linux does not know.
 */
int posix_acl_permission(uint32_t owner, uint32_t group, const struct posix_acl *a, uint32_t want,
                         int use_real);
/**
 * Before a creation of mode `*mode`, its type included, in a directory whose
 * default ACL `acls->dflt` is a copy of, with `acls->access` empty: give
 * `acls` the ACLs the new inode takes and fit `*mode` to them, or apply the
 * umask where the directory has no default ACL, as Linux's
 * `posix_acl_create`. 0, or -errno with `acls` empty.
 */
int posix_acl_inherit(struct posix_acl_new *acls, uint32_t *mode);
/** Free the ACLs `posix_acl_inherit` gave. */
void posix_acl_new_free(struct posix_acl_new *acls);
/** Give the owner's, the mask's, or the owning group's without a mask, and
 * the others' entries of `a` the bits of `mode`, as Linux's
 * `__posix_acl_chmod` does. 0, or -EIO for an ACL without the entries this
 * needs. */
int posix_acl_chmod_masq(struct posix_acl *a, uint32_t mode);

#endif

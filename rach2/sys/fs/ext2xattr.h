/* The checked codec of an inode's extended attributes, in the block outside it
 * and in the bytes behind its fields; buffers belong to its caller. */
#ifndef _EXT2XATTR_H_
#define _EXT2XATTR_H_

#include "vfs.h"

/* The attributes in one place: `bytes` bytes at `b`, a whole attribute block,
 * or with `inside` what an inode's slot has behind the fields its
 * `i_extra_isize` covers. NULL for a place that has none. */
struct ext2_xattrs {
    const uint8_t *b;
    uint32_t bytes;
    int inside;
};

/* The fewest bytes behind an inode's fields that hold attributes: the magic
 * number and the four zeros that end the entries. */
#define EXT2_XATTR_INSIDE_MIN 8u

/* Attribute name indexes. A POSIX ACL's name is empty. */
#define EXT2_XATTR_USER        1
#define EXT2_XATTR_ACL_ACCESS  2
#define EXT2_XATTR_ACL_DEFAULT 3
#define EXT2_XATTR_TRUSTED     4
#define EXT2_XATTR_SECURITY    6

#define EXT2_XATTR_LIST_ACL     1
#define EXT2_XATTR_LIST_TRUSTED 2

/** Whether the `bytes` bytes at `b` behind an inode's fields begin with the
 * magic number: without it the inode has no attributes there. */
int ext2_xattr_inside(const uint8_t *b, uint32_t bytes);
/** Check the attributes of one place, before anything else reads them: each
 * name inside it, each value too and behind the names, and no two values over
 * each other. 0, or -EIO for a bad layout. */
int ext2_xattr_check(const struct ext2_xattrs *x);
/** Read the value of the entry `name` of index `index` into a kernel
 * buffer; return its bytes or -errno. `size` zero asks only for the size,
 * and a buffer too small is -ERANGE. A place without attributes answers
 * -ENODATA for every name. */
int ext2_xattr_read(const struct ext2_xattrs *x, int index, const char *name, void *value,
                    uint32_t size);
/** Whether the entry `name` of index `index` has the `size` bytes `value`. */
int ext2_xattr_same(const struct ext2_xattrs *x, int index, const char *name, const void *value,
                    uint32_t size);
/** List user and security attributes, and the namespaces selected by
 * `flags` (EXT2_XATTR_LIST_*), each full name with its NUL, in the
 * place's order.
 * Return the bytes or -errno; `size` zero asks only for the size, and a
 * buffer too small is -ERANGE. A place without attributes lists nothing. */
int ext2_xattr_list(const struct ext2_xattrs *x, int flags, void *value, uint32_t size);
/** Repack the attributes of `x` into `out`, distinct and of `x->bytes` bytes,
 * preserving the other entries.
 * `arg->name` excludes the prefix of `index` and may be empty only for an
 * index of a POSIX ACL; REMOVE removes it, flags are CREATE=1
 * and REPLACE=2. Returns 1 for an entry or more, 0 for none, with a place
 * inside an inode zeroed, or -errno, -ENOSPC for a value that does not fit. */
int ext2_xattr_edit(const struct ext2_xattrs *x, uint8_t *out, int index,
                    const struct vfs_xattr *arg);
#endif

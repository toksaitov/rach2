/*
 * posixacl.c: the rules of POSIX ACLs that every file system with them
 * shares, as Linux's fs/posix_acl.c: the xattr form, the permission check,
 * inheritance at a creation and the update at a chmod.
 */

#include "posixacl.h"

#include "permission.h"
#include "vfs.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"

/* The version of the xattr form's header. */
#define ACL_XATTR_VERSION 2u

#define MODE_TYPE 0170000u
#define MODE_LNK  0120000u
#define MODE_DIR  0040000u
#define MODE_SGID 0002000u

/** The little-endian 16-bit number at `p`. */
static uint32_t get16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

/** The little-endian 32-bit number at `p`. */
static uint32_t get32(const uint8_t *p)
{
    return get16(p) | get16(p + 2) << 16;
}

/** Store the low 16 bits of `v` at `p`, little-endian. */
static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/** Store `v` at `p`, little-endian. */
static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

void posix_acl_free(struct posix_acl *a)
{
    kfree(a->e);
    a->e = NULL;
    a->count = 0;
}

int posix_acl_alloc(struct posix_acl *a, uint32_t count)
{
    a->e = kmalloc(count * sizeof(*a->e));
    a->count = a->e ? count : 0;
    return a->e ? 0 : -ENOMEM;
}

int posix_acl_short(uint32_t tag)
{
    return tag == ACL_USER_OBJ || tag == ACL_GROUP_OBJ || tag == ACL_MASK || tag == ACL_OTHER;
}

/** The kernel's id of the id `id` of the caller's user namespace, or -1
 * where its map does not cover it, as Linux's `make_kuid` answers. */
static int64_t acl_id_in(uint32_t id, uint32_t tag)
{
    process_t *p = current_proc;

    if (id == ACL_UNDEFINED_ID)
        return -1;
    if (!p || !p->cred->userns)
        return id;
    return tag == ACL_USER ? ns_uid_to_kernel(p->cred->userns, id)
                           : ns_gid_to_kernel(p->cred->userns, id);
}

/** The id in the caller's user namespace of the kernel's id `kid`, or -1
 * where its map does not cover it, as Linux's `from_kuid` answers. */
static uint32_t acl_id_out(uint32_t kid, uint32_t tag)
{
    process_t *p = current_proc;
    uint32_t id;

    if (!p || !p->cred->userns)
        return kid;
    id = tag == ACL_USER ? ns_uid_from_kernel(p->cred->userns, kid)
                         : ns_gid_from_kernel(p->cred->userns, kid);
    return acl_id_in(id, tag) == (int64_t)kid ? id : ACL_UNDEFINED_ID;
}

/**
 * Decode the xattr form `v` of `size` bytes, as setfacl writes it, into `a`,
 * as Linux's `posix_acl_from_xattr`: a version-2 header, then eight-byte
 * entries of a tag, the permissions and an id, a named user's or group's in
 * the caller's user namespace. A header alone is no ACL. 0, -EOPNOTSUPP for
 * another version, -EINVAL for a malformed value, a tag Linux does not know
 * or an id the namespace does not map, or -ENOMEM.
 */
static int acl_from_xattr(const uint8_t *v, uint32_t size, struct posix_acl *a)
{
    uint32_t i;
    int rc;

    a->count = 0;
    a->e = NULL;
    if (size < 4)
        return -EINVAL;
    if (get32(v) != ACL_XATTR_VERSION)
        return -EOPNOTSUPP;
    if ((size - 4) % 8)
        return -EINVAL;
    if (size == 4)
        return 0;
    rc = posix_acl_alloc(a, (size - 4) / 8);
    if (rc)
        return rc;
    for (i = 0; i < a->count; i++) {
        struct posix_acl_entry *e = &a->e[i];
        const uint8_t *p = v + 4 + i * 8;
        int64_t kid;

        e->tag = get16(p);
        e->perm = get16(p + 2);
        e->id = ACL_UNDEFINED_ID;
        if (posix_acl_short(e->tag))
            continue;
        kid = e->tag == ACL_USER || e->tag == ACL_GROUP ? acl_id_in(get32(p + 4), e->tag) : -1;
        if (kid < 0) {
            posix_acl_free(a);
            return -EINVAL;
        }
        e->id = (uint32_t)kid;
    }
    return 0;
}

int posix_acl_to_xattr(const struct posix_acl *a, uint8_t *out, uint32_t size)
{
    uint32_t i, need = 4 + a->count * 8;

    if (!size)
        return (int)need;
    if (size < need)
        return -ERANGE;
    put32(out, ACL_XATTR_VERSION);
    for (i = 0; i < a->count; i++) {
        const struct posix_acl_entry *e = &a->e[i];
        uint8_t *p = out + 4 + i * 8;

        put16(p, e->tag);
        put16(p + 2, e->perm);
        put32(p + 4, posix_acl_short(e->tag) ? ACL_UNDEFINED_ID : acl_id_out(e->id, e->tag));
    }
    return (int)need;
}

/**
 * Check the order of `a`, as Linux's `posix_acl_valid`: the owner's entry,
 * the named users', the owning group's, the named groups', the mask, which
 * any named entry needs, and the others', each tag once but the named ones,
 * with no permission bit beyond read, write and execute. 0 or -EINVAL.
 */
static int acl_valid(const struct posix_acl *a)
{
    uint32_t i, state = ACL_USER_OBJ;
    int needs_mask = 0;

    for (i = 0; i < a->count; i++) {
        uint32_t tag = a->e[i].tag;

        if (a->e[i].perm & ~ACL_RWX)
            return -EINVAL;
        if (tag == ACL_USER_OBJ && state == ACL_USER_OBJ)
            state = ACL_USER;
        else if ((tag == ACL_USER && state == ACL_USER) || (tag == ACL_GROUP && state == ACL_GROUP))
            needs_mask = 1;
        else if (tag == ACL_GROUP_OBJ && state == ACL_USER)
            state = ACL_GROUP;
        else if (tag == ACL_MASK && state == ACL_GROUP)
            state = ACL_OTHER;
        else if (tag == ACL_OTHER && (state == ACL_OTHER || (state == ACL_GROUP && !needs_mask)))
            state = 0;
        else
            return -EINVAL;
    }
    return state == 0 ? 0 : -EINVAL;
}

int posix_acl_from_xattr(const uint8_t *v, uint32_t size, struct posix_acl *a)
{
    int rc = acl_from_xattr(v, size, a);

    if (!rc && a->count)
        rc = acl_valid(a);
    if (rc)
        posix_acl_free(a);
    return rc;
}

/**
 * The permission bits `a` gives the owner, the group class and the others,
 * into those of `*mode`, as Linux's `posix_acl_equiv_mode`: 1 when the mode
 * cannot say all `a` says, since it has named entries or a mask, 0 when it
 * can, or -EINVAL for a tag Linux does not know.
 */
static int acl_equiv_mode(const struct posix_acl *a, uint32_t *mode)
{
    uint32_t i, bits = 0;
    int not_equiv = 0;

    for (i = 0; i < a->count; i++) {
        uint32_t perm = a->e[i].perm & ACL_RWX;

        switch (a->e[i].tag) {
        case ACL_USER_OBJ:
            bits |= perm << 6;
            break;
        case ACL_GROUP_OBJ:
            bits |= perm << 3;
            break;
        case ACL_OTHER:
            bits |= perm;
            break;
        case ACL_MASK:
            bits = (bits & ~0070u) | (perm << 3);
            not_equiv = 1;
            break;
        case ACL_USER:
        case ACL_GROUP:
            not_equiv = 1;
            break;
        default:
            return -EINVAL;
        }
    }
    *mode = (*mode & ~0777u) | bits;
    return not_equiv;
}

/** Whether the entry `i` of `a` grants `want`, limited by the mask that
 * follows it, as Linux's `posix_acl_permission` ends at its `mask` label. */
static int acl_masked(const struct posix_acl *a, uint32_t i, uint32_t want)
{
    uint32_t j;

    for (j = i + 1; j < a->count; j++)
        if (a->e[j].tag == ACL_MASK)
            return (a->e[i].perm & a->e[j].perm & want) == want ? 0 : -EACCES;
    return (a->e[i].perm & want) == want ? 0 : -EACCES;
}

int posix_acl_permission(uint32_t owner, uint32_t group, const struct posix_acl *a, uint32_t want,
                         int use_real)
{
    process_t *p = current_proc;
    uint32_t i, uid = use_real ? p->cred->ruid : cred_fsuid(p->cred);
    int found = 0;

    want &= ACL_RWX;
    for (i = 0; i < a->count; i++) {
        const struct posix_acl_entry *e = &a->e[i];

        switch (e->tag) {
        case ACL_USER_OBJ:
            if (owner == uid)
                return (e->perm & want) == want ? 0 : -EACCES;
            break;
        case ACL_USER:
            if (e->id == uid)
                return acl_masked(a, i, want);
            break;
        case ACL_GROUP_OBJ:
        case ACL_GROUP:
            if (inode_in_group(e->tag == ACL_GROUP ? e->id : group, use_real)) {
                found = 1;
                if ((e->perm & want) == want)
                    return acl_masked(a, i, want);
            }
            break;
        case ACL_MASK:
            break;
        case ACL_OTHER:
            if (found)
                return -EACCES;
            return (e->perm & want) == want ? 0 : -EACCES;
        default:
            return -EIO;
        }
    }
    return -EIO;
}

/**
 * Fit the access ACL `a` a new inode inherits, and the inode's `*mode`, to
 * each other, as Linux's `posix_acl_create_masq`: the owner's and the
 * others' entries and the mode's bits each keep only what both grant, and
 * the mask's entry, or the owning group's without one, does the same with
 * the group bits. 1 when the ACL says more than the mode, 0 when the mode
 * says it all, or -EIO for an ACL without the entries this needs.
 */
static int acl_create_masq(struct posix_acl *a, uint32_t *mode)
{
    struct posix_acl_entry *group_obj = NULL, *mask_obj = NULL;
    uint32_t i, m = *mode;
    int not_equiv = 0;

    for (i = 0; i < a->count; i++) {
        struct posix_acl_entry *e = &a->e[i];

        switch (e->tag) {
        case ACL_USER_OBJ:
            e->perm &= (m >> 6) | ~ACL_RWX;
            m &= (e->perm << 6) | ~0700u;
            break;
        case ACL_USER:
        case ACL_GROUP:
            not_equiv = 1;
            break;
        case ACL_GROUP_OBJ:
            group_obj = e;
            break;
        case ACL_OTHER:
            e->perm &= m | ~ACL_RWX;
            m &= e->perm | ~0007u;
            break;
        case ACL_MASK:
            mask_obj = e;
            not_equiv = 1;
            break;
        default:
            return -EIO;
        }
    }
    if (!mask_obj && !group_obj)
        return -EIO;
    if (!mask_obj)
        mask_obj = group_obj;
    mask_obj->perm &= (m >> 3) | ~ACL_RWX;
    m &= (mask_obj->perm << 3) | ~0070u;
    *mode = (*mode & ~0777u) | (m & 0777u);
    return not_equiv;
}

int posix_acl_chmod_masq(struct posix_acl *a, uint32_t mode)
{
    struct posix_acl_entry *group_obj = NULL, *mask_obj = NULL;
    uint32_t i;

    for (i = 0; i < a->count; i++) {
        struct posix_acl_entry *e = &a->e[i];

        switch (e->tag) {
        case ACL_USER_OBJ:
            e->perm = (mode & 0700u) >> 6;
            break;
        case ACL_USER:
        case ACL_GROUP:
            break;
        case ACL_GROUP_OBJ:
            group_obj = e;
            break;
        case ACL_MASK:
            mask_obj = e;
            break;
        case ACL_OTHER:
            e->perm = mode & 0007u;
            break;
        default:
            return -EIO;
        }
    }
    if (!mask_obj && !group_obj)
        return -EIO;
    (mask_obj ? mask_obj : group_obj)->perm = (mode & 0070u) >> 3;
    return 0;
}

/** Whether the strings `a` and `b` are equal. */
static int name_is(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

int posix_acl_index(const char *name)
{
    if (!name)
        return 0;
    if (name_is(name, POSIX_ACL_ACCESS_NAME))
        return POSIX_ACL_ACCESS;
    if (name_is(name, POSIX_ACL_DEFAULT_NAME))
        return POSIX_ACL_DEFAULT;
    return 0;
}

int posix_acl_take(const struct vfs_xattr *arg, int index, int kept, uint32_t mode, uint32_t uid,
                   struct posix_acl *a)
{
    int rc = 0;

    a->count = 0;
    a->e = NULL;
    if (arg->op == VFS_XATTR_SET && arg->size)
        rc = acl_from_xattr(arg->value, arg->size, a);
    if (!rc && (!kept || (mode & MODE_TYPE) == MODE_LNK))
        rc = -EOPNOTSUPP;
    else if (!rc && index == POSIX_ACL_DEFAULT && (mode & MODE_TYPE) != MODE_DIR)
        rc = a->count ? -EACCES : 1;
    else if (!rc && !inode_owner_or_capable(uid))
        rc = -EPERM;
    else if (!rc && a->count)
        rc = acl_valid(a);
    if (rc)
        posix_acl_free(a);
    return rc;
}

int posix_acl_update_mode(struct posix_acl *a, uint32_t uid, uint32_t gid, uint32_t *mode)
{
    uint32_t m = *mode;
    int rc = acl_equiv_mode(a, &m);

    if (rc < 0)
        return rc;
    if (rc == 0)
        posix_acl_free(a);
    if (current_proc && !inode_in_group(gid, 0) && !inode_capable(uid, gid, CAP_FSETID))
        m &= ~MODE_SGID;
    *mode = m;
    return 0;
}

int posix_acl_copy(struct posix_acl *to, const struct posix_acl *from)
{
    int rc;

    to->count = 0;
    to->e = NULL;
    if (!from->count)
        return 0;
    rc = posix_acl_alloc(to, from->count);
    if (!rc)
        k_memcpy(to->e, from->e, from->count * sizeof(*from->e));
    return rc;
}

int posix_acl_inherit(struct posix_acl_new *acls, uint32_t *mode)
{
    int rc;

    if (!acls->dflt.count) {
        *mode &= ~(current_proc ? current_proc->fs->umask : 0u);
        return 0;
    }
    rc = posix_acl_copy(&acls->access, &acls->dflt);
    if (!rc)
        rc = acl_create_masq(&acls->access, mode);
    if (rc <= 0)
        posix_acl_free(&acls->access);
    if (rc < 0 || (*mode & MODE_TYPE) != MODE_DIR)
        posix_acl_free(&acls->dflt);
    return rc < 0 ? rc : 0;
}

void posix_acl_new_free(struct posix_acl_new *acls)
{
    posix_acl_free(&acls->access);
    posix_acl_free(&acls->dflt);
}

/*
 * The tmpfs of tmpfs.h, a file system in memory. Each file and directory has a
 * sleeping lock of its own, which the common layer takes for a change
 * (`file_locked`), and spinlocks keep what callers with no such lock in common
 * read and change (`struct tmpfs_node`, `struct tmpfs_mount`).
 */

#include "tmpfs.h"

#include "../arch/arch.h"
#include "../irq.h"
#include "../io/inotify.h"
#include "fd.h"
#include "krffs.h"
#include "permission.h"
#include "posixacl.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/shmem.h"
#include "../proc/ns.h"
#include "../proc/process.h"
#include "../proc/refusal.h"
#include "../proc/mutex.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/spinlock.h"
#include "../lib/kuser.h"
#include "../syscall_internal.h"
#include "sleeplock.h"

#define T_IFMT   0170000u
#define T_IFSOCK 0140000u
#define T_IFLNK  0120000u
#define T_IFREG  0100000u
#define T_IFBLK  0060000u
#define T_IFDIR  0040000u
#define T_IFCHR  0020000u
#define T_IFIFO  0010000u
#define T_ISGID  0002000u

#define TMPFS_MAGIC 0x01021994u

/* Format: the size Linux's tmpfs gives each name in a directory's size. */
#define DIRENT_BYTES 20u

/* The inode flags of FS_IOC_SETFLAGS a tmpfs keeps, as Linux 6.12's
 * SHMEM_FL_USER_MODIFIABLE: immutable, append-only, no dump and no access
 * time. A new node takes the last two from its directory
 * (SHMEM_FL_INHERITED). */
#define FL_NODUMP     0x00000040u
#define FL_NOATIME    0x00000080u
#define FL_MODIFIABLE (VFS_FL_IMMUTABLE | VFS_FL_APPEND | FL_NODUMP | FL_NOATIME)
#define FL_INHERITED  (FL_NODUMP | FL_NOATIME)

/* What a node, and each name of a file past its first, takes of the space
 * nr_inodes= gives a mount: Linux's BOGO_INODE_SIZE. An extended attribute
 * takes XATTR_SPACE and the bytes of its name and value, as Linux's
 * simple_xattr_space counts it, on 32-bit and 64-bit machines alike. */
#define INODE_SPACE 1024u
#define XATTR_SPACE 40u

/* The chains of the table of names: the least, and the most a machine with
 * more memory gets, one for each NAMES_FRAMES of its frames, both powers of
 * two. */
#define NAMES_LEAST  1024u
#define NAMES_MOST   (1u << 18)
#define NAMES_FRAMES 64u

struct tmpfs_node;
struct tmpfs_mount;

/* An extended attribute of a node: its full name, with its namespace's
 * prefix, and `size` bytes of value, in the one block from the heap the
 * record heads. */
struct tmpfs_xattr {
    struct tmpfs_xattr *next;
    char *name;
    unsigned char *value;
    uint32_t size;
};

/* A name in a directory. `off` is its place there, which readdir's cursor
 * counts: 2 on, rising along the list, and kept while the name is there, so
 * a name removed during a listing moves no other. A lookup finds it on a chain
 * of the table of names (`find`) by its directory and the name. */
struct tmpfs_dirent {
    struct rcu_head rcu;       /* first, so that the callback's head is the block */
    struct tmpfs_dirent *next; /* the directory's list, in order */
    struct tmpfs_dirent *prev;
    struct tmpfs_dirent *hnext; /* the chain, left as it was once out, for a walk on it */
    struct tmpfs_dirent **hat;  /* the link of the chain that points at the entry */
    struct tmpfs_node *dir;
    struct tmpfs_node *node;
    char *name;
    uint32_t hash; /* `name_hash` of the two */
    uint32_t off;
};

/*
 * A node. `refs` counts the holds of lookups, descriptions, working
 * directories and mounts, and for a directory the hold each subdirectory has
 * on it through `parent`; `links` the names that name it. It is freed when
 * both are gone. A directory's names are in `entries`, in the order they
 * were made or renamed into it; a symbolic link's target is in `target`,
 * NULL for any other node, and does not change once the link has a name.
 *
 * `lock` is Linux's `i_rwsem` of the inode. It covers a directory's list of
 * names, whose readers share it, and a file's size, seals, inode flags and
 * `linkable`, and a change of its extended attributes and ACLs, which are read
 * under `attrs`; whoever adds or removes a name of a node holds the lock of the
 * directory and then the node's (`vfs_child_lock`), so that an empty directory
 * being removed gets no name meanwhile. `write_lock`
 * comes before it and keeps a file's writes, truncations and fallocates in
 * order while a writer lets `lock` go to bring a page of its buffer in. The
 * pages have a lock of their own (shmem.h), under which a fault finds them:
 * it takes neither of the two.
 *
 * The mount's `walk` covers `links`, `parent`, `self` and the counts of names,
 * and the first hold and the last, so that of a name's end and a hold's end
 * that meet the later one frees the node (`node_put`); `refs` changes in atomic
 * steps (`node_ref`). It guards the changes of the mount's list of the nodes
 * that are held and have no name, `unnamed`, too, which a handle's search reads
 * under RCU (`tmpfs_by_number`). `attrs` covers the mode, the owners, the ACLs
 * and the times, which a read of the file stamps with no other lock, and the
 * list of extended attributes with their values, as the lock of Linux's
 * `simple_xattrs` does (fs/xattr.c in 6.18). A stat takes none: it reads the
 * first whole by `moves` (`tmpfs_getattr`), and the rest a word each. A walk
 * finds a name in the table under RCU with no lock (`find`), and judges by the
 * mode and the owners, and under `attrs` by the ACL when the node has one.
 */
struct tmpfs_node {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    struct sleep_lock lock;
    struct sleep_lock write_lock;
    struct spinlock attrs;
    struct tmpfs_node *parent; /* a directory's own, held; the root's is itself */
    struct tmpfs_dirent *self; /* a directory's own name; NULL for the root and one removed */
    struct tmpfs_dirent *entries, *last;
    uint32_t nentries;
    uint32_t subdirs;  /* the directories among the names */
    uint32_t next_off; /* a directory's place for its next name, 0 for 2 */
    uint32_t refs;
    uint32_t links;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t moves; /* of its mode, owners, access ACL and times; odd during one (`attrs_begin`) */
    uint32_t rdev;  /* a device node's number, in the kernel's encoding */
    uint32_t seals; /* the TMPFS_SEAL_ bits a regular file has */
    uint32_t fsflags; /* the inode flags it has, of FL_MODIFIABLE */
    uint64_t ino;
    int64_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    int64_t btime, btime_ns; /* when it was made, set once */
    struct shmem data;       /* a regular file's bytes */
    char *target;
    char *label;                /* a memfd's name, for /proc/PID/fd; NULL for a named file */
    struct secret_user *secret; /* memfd_secret's: its pages' count; or NULL */
    struct tmpfs_xattr *xattrs; /* in the order they were made */
    struct posix_acl_new acl;   /* its access ACL and, for a directory, its default one */
    struct tmpfs_mount *tm;     /* the mount's state, which its space goes back to */
    struct tmpfs_node *unnamed_next, **unnamed_at; /* on `unnamed`; at NULL when not there */
    int linkable; /* an O_TMPFILE file a hard link may name, until one does */
};

/*
 * The pages the files of memfd_secret that a real user made hold, as Linux
 * counts them in the user's locked_vm, against the RLIMIT_MEMLOCK of the
 * process that touches a page (`secret_cap`). A record lives while a file
 * of its user's does; `files` counts them, under `secret_lock`.
 */
struct secret_user {
    struct shmem_quota quota;
    uint32_t uid;
    uint32_t files;
    struct secret_user *next;
};
static struct secret_user *secret_users;
static struct spinlock secret_lock = SPINLOCK_INIT_NAMED("tmpfs secret");

/* The records of every node's two locks (sleeplock.h). */
static struct sleep_lock_record node_lock_record = SLEEP_LOCK_RECORD("tmpfs node");
static struct sleep_lock_record write_lock_record = SLEEP_LOCK_RECORD("tmpfs write");

/*
 * The table of names: every name of every tmpfs, on the chain of its hash, as
 * Linux finds a tmpfs's names in the one table of its dentries
 * (`dentry_hashtable`, fs/dcache.c in 6.18). `table_lock` guards its writers. A
 * lookup takes no lock and reads a chain under RCU, since an entry is whole
 * before a chain has it, keeps its `hnext` when it is taken out and is freed
 * a grace period later. The first mount replaces the table in the image by one
 * sized by the machine's memory (`names_init`).
 */
static struct spinlock table_lock = SPINLOCK_INIT_NAMED("tmpfs names");
static struct tmpfs_dirent *first_names[NAMES_LEAST];
static struct tmpfs_dirent **name_table = first_names;
static uint32_t names_mask = NAMES_LEAST - 1u;

/* Held while the first mount sizes the table (`names_init`). */
static struct mutex tmpfs_starting = {0,
                                      -1,
                                      0,
                                      {0}
#ifdef RACH2_LOCKDEP
                                      ,
                                      LOCKDEP_MAP_STATIC("tmpfs_starting")
#endif
};

/*
 * The state of a mount, in its `priv`. `max_inodes` is nr_inodes=, 0 for no
 * limit, and `free_ispace` the bytes of its INODE_SPACE each that no node,
 * extra name or extended attribute has taken, which statfs gives as free
 * inodes; it means nothing while there is no limit, as in Linux's
 * shmem_sb_info. `space` is Linux's `stat_lock`, over the two and `next_ino`.
 */
struct tmpfs_mount {
    struct rcu_head rcu;  /* first, so that the callback's head is the block */
    struct spinlock walk; /* the tree above each node, and its first and last holds */
    struct spinlock space;
    struct tmpfs_node *root;
    struct tmpfs_node *unnamed; /* the removed nodes and O_TMPFILE files something holds */
    uint64_t next_ino;          /* the last inode number given; the root's is 1 */
    struct shmem_quota quota;   /* the pages its files hold, against size= */
    uint32_t mount_mode;        /* initial mode from mode= */
    uint32_t mount_uid;         /* the root's first owner when uid= gave it, else 0 */
    uint32_t mount_gid;         /* its group when gid= did */
    int noswap;                 /* given: no page of its files goes to swap */
    uint64_t max_inodes;
    uint64_t free_ispace;
};

/** Take `bytes` of the space nr_inodes= gives `tm`: 0, or -ENOSPC when
 * less is left, as Linux's shmem_reserve_inode answers. A mount with no
 * limit gives every request. */
static int ispace_take(struct tmpfs_mount *tm, uint64_t bytes)
{
    uint32_t flags = spin_lock_irqsave(&tm->space);
    int rc = 0;

    if (tm->max_inodes != 0) {
        if (tm->free_ispace < bytes) {
            rc = -ENOSPC;
        } else {
            tm->free_ispace -= bytes;
        }
    }
    spin_unlock_irqrestore(&tm->space, flags);
    return rc;
}

/** Give back `bytes` that `ispace_take` took of `tm`. */
static void ispace_give(struct tmpfs_mount *tm, uint64_t bytes)
{
    uint32_t flags = spin_lock_irqsave(&tm->space);

    if (tm->max_inodes != 0) {
        tm->free_ispace += bytes;
    }
    spin_unlock_irqrestore(&tm->space, flags);
}

/** The next inode number of `tm`. */
static uint64_t new_ino(struct tmpfs_mount *tm)
{
    uint32_t flags = spin_lock_irqsave(&tm->space);
    uint64_t ino = ++tm->next_ino;

    spin_unlock_irqrestore(&tm->space, flags);
    return ino;
}

/** What the attribute `xa` takes of its mount's inode space. */
static uint64_t xattr_space(const struct tmpfs_xattr *xa)
{
    return XATTR_SPACE + (uint64_t)xa->size + k_strlen(xa->name);
}

/* The times `stamp` sets: access, modification and change. */
#define STAMP_A 1
#define STAMP_M 2
#define STAMP_C 4

/**
 * Take `attrs` of `n` for a change of the mode, the owners, the access ACL or
 * the times, counted by `moves`, which is odd until `attrs_end`, which takes
 * the flags this returns. A reader with no lock keeps what it read only when
 * the count was even and is still the same, as a reader of Linux's seqcount
 * does; x86 keeps the order of the stores. What one call changes of them
 * changes in one hold.
 */
static uint32_t attrs_begin(struct tmpfs_node *n)
{
    uint32_t flags = spin_lock_irqsave(&n->attrs);

    (*(volatile uint32_t *)&n->moves)++;
    k_barrier();
    return flags;
}

/** End the change that `attrs_begin` began, and let go of `attrs`. */
static void attrs_end(struct tmpfs_node *n, uint32_t flags)
{
    k_barrier();
    (*(volatile uint32_t *)&n->moves)++;
    spin_unlock_irqrestore(&n->attrs, flags);
}

/** Set the times of `n` that `which`, of the STAMP_ bits, chooses to `s`
 * seconds and `ns` nanoseconds. */
static void stamp_at(struct tmpfs_node *n, int which, int64_t s, int64_t ns)
{
    uint32_t flags = attrs_begin(n);

    if (which & STAMP_A) {
        n->atime = s;
        n->atime_ns = ns;
    }
    if (which & STAMP_M) {
        n->mtime = s;
        n->mtime_ns = ns;
    }
    if (which & STAMP_C) {
        n->ctime = s;
        n->ctime_ns = ns;
    }
    attrs_end(n, flags);
}

/** Set the times of `n` that `which` chooses to the current time. */
static void stamp(struct tmpfs_node *n, int which)
{
    int64_t s, ns;

    get_current_time(&s, &ns);
    stamp_at(n, which, s, ns);
}

/** Add `delta` to the holds of `n` in one atomic step, since holds are taken
 * and given back with no lock in common, and return the new count. */
static uint32_t node_ref(struct tmpfs_node *n, int delta)
{
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int old;

    do {
        old = *p;
    } while (arch_atomic_cmpxchg(p, old, old + (unsigned int)delta) != old);
    return old + (unsigned int)delta;
}

/** Whether `n` is a directory. */
static int is_dir(const struct tmpfs_node *n)
{
    return (n->mode & T_IFMT) == T_IFDIR;
}

/** Whether the directory `d` has been removed: no name is left for it, while
 * the root has the one link `tmpfs_mount` gives it. No name is made in such
 * a directory, as Linux makes none in a directory it marks dead; the lock of
 * `d`, which its removal takes, keeps the answer. */
static int removed(const struct tmpfs_node *d)
{
    return d->links == 0;
}

/** Make in `*node` a new node of `mode` for the directory `dir`, or of no
 * directory for the root and a memfd, with no hold, no name, the next inode
 * number, the seal TMPFS_SEAL_SEAL and the inode flags of `dir` that
 * FL_INHERITED names, whose pages are charged to the committed memory one by
 * one as they are taken, as Linux's shmem inodes have VM_NORESERVE (shmem.h).
 * It is owned as Linux's `inode_init_owner` owns one: by the caller's
 * file-system ids, but with the group of a setgid directory, which passes the
 * bit on to a new directory. A node that gets no name goes with `discard`.
 * Returns 0, or with nothing taken -ENOSPC when the mount has no inode left
 * (`ispace_take`) or -ENOMEM when the heap has no room. */
static int new_node(struct vfs_mount *mnt, const struct tmpfs_node *dir, uint32_t mode,
                    struct tmpfs_node **node)
{
    struct tmpfs_mount *tm = (struct tmpfs_mount *)mnt->priv;
    struct tmpfs_node *n;

    if (ispace_take(tm, INODE_SPACE) != 0) {
        return -ENOSPC;
    }
    n = kzalloc(sizeof(*n));
    if (!n) {
        ispace_give(tm, INODE_SPACE);
        return -ENOMEM;
    }
    n->tm = tm;
    sleep_lock_init(&n->lock, &node_lock_record, SLEEP_LOCK_FILE);
    sleep_lock_init(&n->write_lock, &write_lock_record, 0);
    spin_lock_init(&n->attrs, "tmpfs attrs");
    n->fsflags = dir ? dir->fsflags & FL_INHERITED : 0u;
    n->uid = current_proc ? current_fsuid() : 0u;
    n->gid = current_proc ? current_fsgid() : 0u;
    if (dir && (dir->mode & T_ISGID)) {
        n->gid = dir->gid;
        if ((mode & T_IFMT) == T_IFDIR) {
            mode |= T_ISGID;
        }
    }
    n->mode = mode;
    n->seals = TMPFS_SEAL_SEAL;
    n->ino = new_ino(tm);
    shmem_init(&n->data);
    n->data.quota = &tm->quota;
    n->data.commit_each = 1;
    shmem_set_swap(&n->data, (mode & T_IFMT) == T_IFREG && !tm->noswap);
    stamp(n, STAMP_A | STAMP_M | STAMP_C);
    n->btime = n->ctime;
    n->btime_ns = n->ctime_ns;
    *node = n;
    return 0;
}

/** `new_node` for a node that is to have a name, or for an O_TMPFILE file. A
 * heap with no room is -ENOSPC too, as Linux's shmem_get_inode answers for an
 * inode (mm/shmem.c), but only once the call has waited for reclaim
 * (`call_refused_as`), as Linux's allocator does. */
static int new_inode(struct vfs_mount *mnt, const struct tmpfs_node *dir, uint32_t mode,
                     struct tmpfs_node **node)
{
    int rc = new_node(mnt, dir, mode, node);

    return rc == -ENOMEM ? call_refused_as(-ENOSPC) : rc;
}

/** Free a node, with its ACLs and the text of a link, which a walk reads
 * beside it, a grace period after its last hold and its last name went
 * (`node_put`). */
static void node_memory_free(struct rcu_head *head)
{
    struct tmpfs_node *n = (struct tmpfs_node *)head;

    posix_acl_new_free(&n->acl);
    kfree(n->target);
    kfree(n);
}

/** Free an entry and its name a grace period after it left its directory. */
static void entry_memory_free(struct rcu_head *head)
{
    struct tmpfs_dirent *e = (struct tmpfs_dirent *)head;

    kfree(e->name);
    kfree(e);
}

/** Free the node `n` of `new_node` that got no name, no hold and no
 * pages, and give back its inode. */
static void discard(struct tmpfs_node *n)
{
    shmem_set_swap(&n->data, 0);
    ispace_give(n->tm, INODE_SPACE);
    posix_acl_new_free(&n->acl);
    kfree(n->target);
    kfree(n->label);
    kfree(n);
}

/**
 * `new_node` of `mode`, which no umask has been applied to, for a name or an
 * O_TMPFILE file in `dir`: it takes the ACLs `dir`'s default ACL gives it,
 * or loses the umask's bits where `dir` has none, as Linux's
 * `simple_acl_create`. 0 with the node in `*node`; the error of `new_inode`; or
 * that of the ACLs, -ENOMEM when the heap has no room for them.
 */
static int new_child(struct vfs_mount *mnt, const struct tmpfs_node *dir, uint32_t mode,
                     struct tmpfs_node **node)
{
    struct tmpfs_node *n;
    int rc = new_inode(mnt, dir, mode, &n);

    if (rc != 0) {
        return rc;
    }
    rc = posix_acl_copy(&n->acl.dflt, &dir->acl.dflt);
    if (rc == 0) {
        rc = posix_acl_inherit(&n->acl, &n->mode);
    }
    if (rc != 0) {
        discard(n);
        return rc;
    }
    *node = n;
    return 0;
}

/** The pages of memfd_secret the current process lets its user hold: its
 * soft RLIMIT_MEMLOCK in pages, as Linux reads it, with no exception for
 * privilege. */
static size_t secret_cap(void)
{
    return current_proc ? (size_t)(current_proc->rlim[RLIM_MEMLOCK].cur >> 12) : 0u;
}

/** The record of the current process's real user, with one more file counted,
 * made when the user has none; NULL when the heap has no room. */
static struct secret_user *secret_get(void)
{
    uint32_t uid = current_proc ? current_proc->cred->ruid : 0u;
    struct secret_user *fresh = kzalloc(sizeof(*fresh)), *u;
    uint32_t flags;

    if (fresh) {
        fresh->uid = uid;
        fresh->quota.cap = secret_cap;
    }
    flags = spin_lock_irqsave(&secret_lock);
    for (u = secret_users; u && u->uid != uid; u = u->next) {
    }
    if (!u && fresh) {
        u = fresh;
        fresh = NULL;
        u->next = secret_users;
        secret_users = u;
    }
    if (u) {
        u->files++;
    }
    spin_unlock_irqrestore(&secret_lock, flags);
    kfree(fresh);
    return u;
}

/** Let go of a file's hold on the record `u`, which goes with its last file,
 * whose pages are freed by then. */
static void secret_put(struct secret_user *u)
{
    uint32_t flags = spin_lock_irqsave(&secret_lock);
    struct secret_user **link = &secret_users;
    int last = --u->files == 0;

    if (last) {
        while (*link != u) {
            link = &(*link)->next;
        }
        *link = u->next;
    }
    spin_unlock_irqrestore(&secret_lock, flags);
    if (last) {
        kfree(u);
    }
}

/** Put `n`, which is held and has no name, on its mount's list of such nodes.
 * The caller holds the mount's `walk`. */
static void unnamed_in(struct tmpfs_node *n)
{
    struct tmpfs_node **list = &n->tm->unnamed;

    n->unnamed_next = *list;
    n->unnamed_at = list;
    if (n->unnamed_next) {
        n->unnamed_next->unnamed_at = &n->unnamed_next;
    }
    rcu_assign_pointer(*list, n);
}

/** Take `n` off the list `unnamed_in` put it on, if it is there: it gets a name
 * or is freed. `unnamed_next` stays, for a search that stands on `n`. The
 * caller holds the mount's `walk`. */
static void unnamed_out(struct tmpfs_node *n)
{
    if (!n->unnamed_at) {
        return;
    }
    rcu_assign_pointer(*n->unnamed_at, n->unnamed_next);
    if (n->unnamed_next) {
        n->unnamed_next->unnamed_at = n->unnamed_at;
    }
    n->unnamed_at = NULL;
}

/** Give back one hold on `n`, the last under the mount's `walk`, under which
 * the last name goes too: 1 when `n` has neither left, and the caller frees
 * it, else 0. */
static int node_drop(struct tmpfs_node *n)
{
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int old;
    uint32_t flags;
    int last;

    do {
        old = *p;
    } while (old > 1 && arch_atomic_cmpxchg(p, old, old - 1u) != old);
    if (old > 1) {
        return 0;
    }
    flags = spin_lock_irqsave(&n->tm->walk);
    last = node_ref(n, -1) == 0 && n->links == 0;
    if (last) {
        unnamed_out(n);
    }
    spin_unlock_irqrestore(&n->tm->walk, flags);
    return last;
}

/**
 * Give back a hold on `n`, or on nothing for NULL, and free the node when no
 * hold and no name is left (`node_drop`), and with a directory the hold it has
 * on its parent, which may free the parent in turn. A removed directory some
 * process still holds keeps its removed parent this way, so its `..` stays a
 * directory to list and to walk. The climb is a loop, since a chain of removed
 * directories may be as deep as a tree. With no name left a walk finds no way
 * to the node, and with no hold no other put does, so the thread that drops
 * the last of the two has the node to itself. A file's pages are freed giving
 * way every leaf (`shmem_free_yielding`): no mapping reaches them, since a
 * mapping holds its file. May sleep, and may run under the locks of other
 * nodes; a caller that changes two names puts the node they leave once both
 * are in place, since that may take long. The watches of a freed node end, on
 * the mount `mnt`, NULL at an unmount, which has ended them.
 */
static void node_put(struct vfs_mount *mnt, struct tmpfs_node *n)
{
    while (n && node_drop(n)) {
        struct tmpfs_node *up = is_dir(n) && n->parent != n ? n->parent : NULL;

        if (mnt && inotify_mount_watched(mnt)) {
            inotify_gone(mnt, n->ino);
        }
        shmem_free_yielding(&n->data);
        if (n->secret) {
            secret_put(n->secret);
        }
        while (n->xattrs) {
            struct tmpfs_xattr *xa = n->xattrs;

            n->xattrs = xa->next;
            ispace_give(n->tm, xattr_space(xa));
            kfree(xa);
        }
        ispace_give(n->tm, INODE_SPACE);
        kfree(n->label);
        call_rcu(&n->rcu, node_memory_free);
        n = up;
    }
}

/** Whether the names `a` and `b` are the same. */
static int same_name(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Give the table of names the chains the machine's memory asks for, once, at
 * the first mount, before there is a name; it stays as it is when the heap has
 * no room for more. Under `tmpfs_starting`, for which another mount waits,
 * since a name on a chain of the old table would be lost. */
static void names_init(void)
{
    static volatile int done;
    size_t want = frame_total_count() / NAMES_FRAMES;
    uint32_t size = NAMES_LEAST;
    struct tmpfs_dirent **table;

    if (done) {
        return;
    }
    mutex_lock(&tmpfs_starting);
    if (!done) {
        while (size < NAMES_MOST && size < want) {
            size *= 2;
        }
        table = size > NAMES_LEAST ? kzalloc(size * sizeof(*table)) : NULL;
        if (table) {
            name_table = table;
            names_mask = size - 1u;
        }
        done = 1;
    }
    mutex_unlock(&tmpfs_starting);
}

/** The hash of the name `name` in the directory `d`. */
static uint32_t name_hash(const struct tmpfs_node *d, const char *name)
{
    uint32_t h = (uint32_t)((uintptr_t)d >> 5) * 0x9E3779B1u;

    while (*name) {
        h = (h ^ (unsigned char)*name++) * 0x01000193u;
    }
    return h ^ h >> 15;
}

/** The entry of the name `name` in the directory `d`, or NULL when there is
 * none. The lock of `d`, or an RCU read section of the caller's, keeps the
 * entry; those of other directories, which the chain has too, are read in a
 * section of its own. */
static struct tmpfs_dirent *find(const struct tmpfs_node *d, const char *name)
{
    uint32_t hash = name_hash(d, name);
    struct tmpfs_dirent *e;

    rcu_read_lock();
    for (e = rcu_dereference(struct tmpfs_dirent, name_table[hash & names_mask]);
         e && (e->hash != hash || e->dir != d || !same_name(e->name, name));
         e = rcu_dereference(struct tmpfs_dirent, e->hnext)) {
    }
    rcu_read_unlock();
    return e;
}

/** Put the whole entry `e` at the head of its chain. */
static void hash_in(struct tmpfs_dirent *e)
{
    struct tmpfs_dirent **chain = &name_table[e->hash & names_mask];
    uint32_t flags = spin_lock_irqsave(&table_lock);

    e->hnext = *chain;
    e->hat = chain;
    if (e->hnext) {
        e->hnext->hat = &e->hnext;
    }
    rcu_assign_pointer(*chain, e);
    spin_unlock_irqrestore(&table_lock, flags);
}

/** Take the entry `e` off its chain. */
static void hash_out(struct tmpfs_dirent *e)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);

    rcu_assign_pointer(*e->hat, e->hnext);
    if (e->hnext) {
        e->hnext->hat = e->hat;
    }
    spin_unlock_irqrestore(&table_lock, flags);
}

/** An entry for the name `name`, from the heap and in no directory yet; NULL
 * when the heap has no room for it. */
static struct tmpfs_dirent *new_entry(const char *name)
{
    struct tmpfs_dirent *e = kzalloc(sizeof(*e));
    uint32_t len = (uint32_t)k_strlen(name);

    if (!e) {
        return NULL;
    }
    e->name = kmalloc(len + 1u);
    if (!e->name) {
        kfree(e);
        return NULL;
    }
    k_memcpy(e->name, name, len + 1u);
    return e;
}

/**
 * Give the names of `d` new places, 2 on, in their order, when its next place
 * would be 0xFFFFFFFF: a listing's cursor goes one past the place of the name
 * it returns, and could not go past that one. A listing in progress may then
 * see a name twice or miss one, as it may when names are made or removed
 * during it; it takes about four billion names made in one directory.
 */
static void renumber(struct tmpfs_node *d)
{
    struct tmpfs_dirent *e;
    uint32_t off = 2;

    for (e = d->entries; e; e = e->next) {
        e->off = off++;
    }
    d->next_off = off;
}

/**
 * Put the entry `e` for `n` at the end of `d`, so a directory lists its
 * names in the order they were made, at the directory's next place. `n`
 * gains a link, unless the name is one `moved` (`remove_entry`), and `d` new
 * modification and change times. A directory takes a hold on `d` as its
 * parent and lets go of the one on the parent it had, which a rename moves it
 * from. The entry is whole, and `n` has its link, before a walk beside this
 * can find it, and a directory moved has its old name and parent until it has
 * the new ones, both in one hold of `walk` (`tmpfs_path`). Under the lock of
 * `d`.
 */
static void link_entry(struct tmpfs_node *d, struct tmpfs_dirent *e, struct tmpfs_node *n,
                       int moved)
{
    struct tmpfs_node *was = NULL;
    uint32_t flags;

    sleep_lock_assert(&d->lock, "tmpfs: a name made outside its directory's lock");
    if (d->next_off == 0xFFFFFFFFu) {
        renumber(d);
    }
    if (d->next_off < 2) {
        d->next_off = 2;
    }
    e->off = d->next_off++;
    e->node = n;
    e->dir = d;
    e->hash = name_hash(d, e->name);
    e->prev = d->last;
    *(d->last ? &d->last->next : &d->entries) = e;
    d->last = e;
    flags = spin_lock_irqsave(&d->tm->walk);
    d->nentries++;
    n->links += !moved;
    unnamed_out(n);
    if (is_dir(n)) {
        was = n->parent;
        d->subdirs++;
        (void)node_ref(d, 1);
        n->parent = d;
        n->self = e;
    }
    spin_unlock_irqrestore(&d->tm->walk, flags);
    hash_in(e);
    node_put(NULL, was);
    stamp(d, STAMP_M | STAMP_C);
}

/** Add the name `name` for `n` at the end of `d`: 0, or -ENOMEM when the
 * heap has no room for the entry, as Linux answers when it has none for a
 * dentry (d_alloc, fs/dcache.c). */
static int add_entry(struct tmpfs_node *d, const char *name, struct tmpfs_node *n)
{
    struct tmpfs_dirent *e = new_entry(name);

    if (!e) {
        return -ENOMEM;
    }
    link_entry(d, e, n, 0);
    return 0;
}

/**
 * Take the name `e` out of `d` and free its entry. The node it named loses a
 * link and is returned held, for the caller to put once it has made every
 * change (`node_put`); both have new change times, and `d` a new modification
 * time. A file that keeps another name gives back the inode this one took past
 * the first (`tmpfs_link`), as Linux's shmem_unlink does. A node that is
 * `moved` keeps the link for the name `link_entry` gives it next, as Linux's
 * `shmem_rename2` leaves the count of the inode it moves alone, since a stat,
 * which takes no lock, may read the count between the two; it gets no hold,
 * and the caller frees the entry once a directory has its new name. Under the
 * lock of `d`, and of a node that is not `moved`.
 */
static struct tmpfs_node *remove_entry(struct tmpfs_node *d, struct tmpfs_dirent *e, int moved)
{
    struct tmpfs_node *n = e->node;
    int64_t s, ns;
    uint32_t flags;
    int more = 0;

    sleep_lock_assert(&d->lock, "tmpfs: a name removed outside its directory's lock");
    hash_out(e);
    *(e->prev ? &e->prev->next : &d->entries) = e->next;
    *(e->next ? &e->next->prev : &d->last) = e->prev;
    flags = spin_lock_irqsave(&d->tm->walk);
    d->nentries--;
    d->subdirs -= is_dir(n);
    if (!moved) {
        (void)node_ref(n, 1);
        more = --n->links > 0;
        n->self = NULL;
        if (!more) {
            unnamed_in(n);
        }
    }
    spin_unlock_irqrestore(&d->tm->walk, flags);
    if (!moved) {
        call_rcu(&e->rcu, entry_memory_free);
    }
    if (more && !is_dir(n)) {
        ispace_give(n->tm, INODE_SPACE);
    }
    get_current_time(&s, &ns);
    stamp_at(d, STAMP_M | STAMP_C, s, ns);
    stamp_at(n, STAMP_C, s, ns);
    return n;
}

/** The directory `dir`, or the root of `mnt` for NULL. */
static struct tmpfs_node *dir_of(struct vfs_mount *mnt, void *dir)
{
    return dir ? (struct tmpfs_node *)dir : ((struct tmpfs_mount *)mnt->priv)->root;
}

/** The `lookup` of tmpfs: `.`, `..`, the parent, which at the root is the
 * root, or a name in the directory, held; -ENOTDIR for a node that is no
 * directory, or -ENOENT. A name is looked up with the directory's lock shared,
 * as Linux's `lookup_slow` does, so that a rename in the directory is not seen
 * half made; and so is `..`, whose directory a rename holds locked until the
 * walks can tell that it moved (`names_after_call`), so that a walk that must
 * stay below a directory does not climb out by a parent it has just got. */
static int tmpfs_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct tmpfs_node *d = dir_of(mnt, dir);
    struct tmpfs_node *found = d;
    const struct tmpfs_dirent *e;
    uint32_t flags;

    if (!is_dir(d)) {
        return -ENOTDIR;
    }
    if (name[0] == '.' && name[1] == '\0') {
        (void)node_ref(d, 1);
    } else if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
        sleep_lock_share(&d->lock);
        flags = spin_lock_irqsave(&d->tm->walk);
        found = d->parent;
        (void)node_ref(found, 1);
        spin_unlock_irqrestore(&d->tm->walk, flags);
        sleep_lock_unshare(&d->lock);
    } else {
        sleep_lock_share(&d->lock);
        e = find(d, name);
        found = e ? e->node : NULL;
        if (found) {
            (void)node_ref(found, 1);
        }
        sleep_lock_unshare(&d->lock);
    }
    *node = found;
    return found ? 0 : -ENOENT;
}

/**
 * The `lookup_rcu` of tmpfs: the name `name` in the directory `dir`, read
 * with no lock (`find`). 0 with the node, not held; -ENOENT; or -EAGAIN, for
 * `tmpfs_lookup`, for a node that is no directory.
 */
static int tmpfs_lookup_rcu(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    const struct tmpfs_node *d = (const struct tmpfs_node *)dir;
    const struct tmpfs_dirent *e;

    (void)mnt;
    if (!is_dir(d)) {
        return -EAGAIN;
    }
    e = find(d, name);
    if (!e) {
        return -ENOENT;
    }
    *node = rcu_dereference(struct tmpfs_node, e->node);
    return 0;
}

/**
 * The `hold_unless_gone` of tmpfs. A node with a name lives with no hold, so
 * the first hold is taken under the mount's `walk`, under which the last
 * name goes (`remove_entry`), and only while the node has a name; one beside
 * another hold takes no lock. 1, or 0 for a node with neither, which
 * `node_put` frees.
 */
static int tmpfs_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int old;
    uint32_t flags;
    int live;

    (void)mnt;
    do {
        old = *p;
    } while (old > 0 && arch_atomic_cmpxchg(p, old, old + 1u) != old);
    if (old > 0) {
        return 1;
    }
    flags = spin_lock_irqsave(&n->tm->walk);
    live = n->links > 0;
    if (live) {
        (void)node_ref(n, 1);
    }
    spin_unlock_irqrestore(&n->tm->walk, flags);
    return live;
}

/** The `hold` of tmpfs: one more hold on `node`, which something holds. */
static void tmpfs_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node_ref((struct tmpfs_node *)node, 1);
}

/**
 * The `put_unless_last` of tmpfs: a hold given back when another stays or the
 * node has a name, without a sleep. 1; or 0 with nothing changed for the last
 * hold on a node with no name, whose `put` frees it.
 */
static int tmpfs_put_unless_last(struct vfs_mount *mnt, void *node)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    volatile unsigned int *p = (volatile unsigned int *)&n->refs;
    unsigned int old;
    uint32_t flags;
    int put;

    (void)mnt;
    do {
        old = *p;
    } while (old > 1 && arch_atomic_cmpxchg(p, old, old - 1u) != old);
    if (old > 1) {
        return 1;
    }
    flags = spin_lock_irqsave(&n->tm->walk);
    put = n->links > 0;
    if (put) {
        (void)node_ref(n, -1);
    }
    spin_unlock_irqrestore(&n->tm->walk, flags);
    return put;
}

/** The `put` of tmpfs (`node_put`). */
static void tmpfs_put(struct vfs_mount *mnt, void *node)
{
    node_put(mnt, (struct tmpfs_node *)node);
}

/** The `walk_attrs` of tmpfs, for a walk's questions of a node's type and of
 * who owns a link and its directory, and a change's of the inode flags. Each
 * field is one word, read with no lock; the search permission is
 * `tmpfs_permission`'s. */
static void tmpfs_walk_attrs(void *node, struct vfs_stat *st)
{
    const volatile struct tmpfs_node *n = (const volatile struct tmpfs_node *)node;

    st->mode = n->mode;
    st->uid = n->uid;
    st->gid = n->gid;
    st->flags = n->fsflags;
    st->flags_known = 1;
}

/** The answer of `n`'s access ACL for the `want` bits, as `check_acl` gives
 * it. The caller holds `attrs`. */
static int acl_judge(const struct tmpfs_node *n, int want, int use_real)
{
    if (!n->acl.access.count) {
        return -EAGAIN;
    }
    return posix_acl_permission(n->uid, n->gid, &n->acl.access, (uint32_t)want, use_real);
}

/** The `check_acl` of tmpfs, for an overlay on it: `vfs_may_access` asks
 * `tmpfs_permission`. */
static int tmpfs_check_acl(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    uint32_t flags = spin_lock_irqsave(&n->attrs);
    int rc = acl_judge(n, want, use_real);

    (void)mnt;
    spin_unlock_irqrestore(&n->attrs, flags);
    return rc;
}

/**
 * The `permission` of a tmpfs mount: `vfs_may_access`'s rule over the mode,
 * the owner, the group and the access ACL. The group bits of a node with an
 * ACL are its mask, so a walk that read the mode of one state and the ACL of
 * another could let in the owning group, which neither state does. A node with
 * an ACL is judged by one hold of `attrs`. One without is judged by its mode
 * with no lock, unless a change was under way or came while the four were read
 * (`attrs_begin`).
 */
static int tmpfs_permission(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    const volatile struct tmpfs_node *now = n;
    uint32_t caller = use_real ? current_proc->cred->ruid : current_fsuid();
    uint32_t moves = now->moves;
    int plain = now->acl.access.count == 0;
    uint32_t mode = now->mode, uid = now->uid, gid = now->gid;
    uint32_t flags;
    int rc = -EAGAIN;

    (void)mnt;
    if (!plain || (moves & 1u) || now->moves != moves) {
        flags = spin_lock_irqsave(&n->attrs);
        mode = n->mode;
        uid = n->uid;
        gid = n->gid;
        if (caller != uid && (mode & 0070u)) {
            rc = acl_judge(n, want, use_real);
        }
        spin_unlock_irqrestore(&n->attrs, flags);
    }
    if (rc == -EAGAIN) {
        return inode_may_access(uid, gid, mode, (uint32_t)want, use_real) ? 0 : -EACCES;
    }
    if (rc == -EACCES && inode_dac_override(uid, gid, mode, (uint32_t)want, use_real)) {
        return 0;
    }
    return rc;
}

/** The mode, the owners and the times of `n` into `st`, all of one state, for
 * a caller with no lock: read again while a change is under way or came
 * meanwhile (`attrs_begin`), which is a few stores long. */
static void rights_times(const struct tmpfs_node *n, struct vfs_stat *st)
{
    const volatile struct tmpfs_node *now = (const volatile struct tmpfs_node *)n;
    uint32_t moves;

    for (;;) {
        moves = now->moves;
        k_barrier();
        st->mode = now->mode;
        st->uid = now->uid;
        st->gid = now->gid;
        st->atime_sec = now->atime;
        st->atime_nsec = now->atime_ns;
        st->mtime_sec = now->mtime;
        st->mtime_nsec = now->mtime_ns;
        st->ctime_sec = now->ctime;
        st->ctime_nsec = now->ctime_ns;
        k_barrier();
        if (!(moves & 1u) && now->moves == moves) {
            return;
        }
        arch_relax();
    }
}

/** The `getattr` of tmpfs. A directory has two links and one for each
 * subdirectory, or none once it is removed, and a size of DIRENT_BYTES for
 * each name and for `.` and `..`; a symbolic link's size is its target's
 * length; any other node has the size of its bytes and the 512-byte blocks
 * of the pages that hold them, but a file of memfd_secret one link and no
 * blocks, as Linux's anonymous inode has. Every node has its inode flags,
 * and none a generation, which Linux's tmpfs does not give
 * FS_IOC_GETVERSION. Takes no lock and needs none held, as Linux's
 * shmem_getattr. */
static int tmpfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    const struct tmpfs_node *n = (const struct tmpfs_node *)node;

    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    rights_times(n, st);
    if (n->secret) {
        st->nlink = 1;
    } else if (!is_dir(n)) {
        st->nlink = n->links;
    } else {
        st->nlink = removed(n) ? 0u : 2u + n->subdirs;
    }
    st->btime_sec = n->btime;
    st->btime_nsec = n->btime_ns;
    st->btime_known = 1;
    st->ino = n->ino;
    st->rdev = n->rdev;
    if (is_dir(n)) {
        st->size = (uint64_t)(n->nentries + 2u) * DIRENT_BYTES;
    } else if (n->target) {
        st->size = k_strlen(n->target);
    } else {
        st->size = shmem_size(&n->data);
        st->blocks = n->secret ? 0u : (uint64_t)n->data.held * (PAGE_SIZE / 512u);
        st->blocks_known = 1;
    }
    st->flags = n->fsflags;
    st->flags_known = 1;
    return 0;
}

/**
 * Whether the seals of `n` allow its size to become `size`: F_SEAL_SHRINK
 * forbids a smaller one and F_SEAL_GROW a larger one, as on Linux. 0 or
 * -EPERM, which the lock of `n` keeps to the change.
 */
static int seals_allow_size(const struct tmpfs_node *n, uint64_t size)
{
    if ((size < n->data.size && (n->seals & TMPFS_SEAL_SHRINK)) ||
        (size > n->data.size && (n->seals & TMPFS_SEAL_GROW))) {
        return -EPERM;
    }
    return 0;
}

/**
 * The `setattr` of tmpfs. A change of the execute bits under
 * TMPFS_SEAL_EXEC is -EPERM. A size change is -EISDIR on a directory,
 * -EINVAL on any other node but a regular file and on a file of
 * memfd_secret whose size is set already, -EPERM where the seals
 * forbid the size, or what `shmem_truncate` answers, and on success sets
 * the modification time. New inode flags with one outside FL_MODIFIABLE
 * are -EOPNOTSUPP, as Linux's shmem_fileattr_set answers, before anything
 * changes. A change of the mode gives the access ACL its bits, as Linux's
 * posix_acl_chmod, which cannot fail on an ACL this file system took. Every
 * call that succeeds sets the change time.
 */
static int tmpfs_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    uint32_t flags;

    (void)mnt;
    if ((what & VFS_SET_FLAGS) && (st->flags & ~FL_MODIFIABLE)) {
        return -EOPNOTSUPP;
    }
    if ((what & VFS_SET_MODE) && (n->seals & TMPFS_SEAL_EXEC) && ((st->mode ^ n->mode) & 0111u)) {
        return -EPERM;
    }
    if (what & VFS_SET_SIZE) {
        int rc;

        if (is_dir(n)) {
            return -EISDIR;
        }
        if ((n->mode & T_IFMT) != T_IFREG || (n->secret && n->data.size != 0)) {
            return -EINVAL;
        }
        rc = seals_allow_size(n, st->size);
        if (rc == 0) {
            rc = shmem_truncate(&n->data, st->size);
        }
        if (rc != 0) {
            return rc;
        }
        stamp(n, STAMP_M);
    }
    flags = attrs_begin(n);
    if (what & VFS_SET_MODE) {
        n->mode = (n->mode & T_IFMT) | (st->mode & 07777u);
        if (n->acl.access.count) {
            (void)posix_acl_chmod_masq(&n->acl.access, n->mode);
        }
    }
    if (what & VFS_SET_UID) {
        n->uid = st->uid;
    }
    if (what & VFS_SET_GID) {
        n->gid = st->gid;
    }
    if (what & VFS_SET_ATIME) {
        n->atime = st->atime_sec;
        n->atime_ns = st->atime_nsec;
    }
    if (what & VFS_SET_MTIME) {
        n->mtime = st->mtime_sec;
        n->mtime_ns = st->mtime_nsec;
    }
    attrs_end(n, flags);
    if (what & VFS_SET_FLAGS) {
        n->fsflags = st->flags;
    }
    stamp(n, STAMP_C);
    return 0;
}

/** The `open` of tmpfs: the node, held once more, is the handle. -ENXIO for
 * a device node, which open(2) opens as the /dev device of its number
 * without calling the type. */
static int tmpfs_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;

    (void)mnt;
    (void)flags;
    if ((n->mode & T_IFMT) == T_IFCHR || (n->mode & T_IFMT) == T_IFBLK) {
        return -ENXIO;
    }
    (void)node_ref(n, 1);
    *handle = node;
    return 0;
}

/** The `release` of tmpfs: the open's hold put back. */
static void tmpfs_release(struct vfs_mount *mnt, void *handle)
{
    tmpfs_put(mnt, handle);
}

/** The `read` of tmpfs: bytes of a regular file (`shmem_read`), which sets
 * its access time unless it has FL_NOATIME; -EISDIR for a directory,
 * -EINVAL for any other node and for a file of memfd_secret. */
static int32_t tmpfs_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                          uint64_t offset)
{
    struct tmpfs_node *n = (struct tmpfs_node *)handle;

    (void)mnt;
    if (is_dir(n)) {
        return -EISDIR;
    }
    if ((n->mode & T_IFMT) != T_IFREG || n->secret) {
        return -EINVAL;
    }
    if (!(n->fsflags & FL_NOATIME)) {
        stamp(n, STAMP_A);
    }
    return shmem_read(&n->data, buf, count, offset);
}

/** The `write` of tmpfs: bytes of a regular file (`shmem_write`), which sets
 * its modification and change times; -EISDIR for a directory, -EINVAL for
 * any other node and for a file of memfd_secret. A write under
 * F_SEAL_WRITE or F_SEAL_FUTURE_WRITE is -EPERM, and one past the end under
 * F_SEAL_GROW writes the whole 2 MiB chunks before the end
 * (`tmpfs_grow_room`) and is -EPERM when none fits, as on Linux. It runs under
 * the file's lock, and so brings no page of `buf` in (`file_write_pieces`). */
static int32_t tmpfs_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                           uint64_t offset)
{
    struct tmpfs_node *n = (struct tmpfs_node *)handle;

    (void)mnt;
    if (is_dir(n)) {
        return -EISDIR;
    }
    if ((n->mode & T_IFMT) != T_IFREG || n->secret) {
        return -EINVAL;
    }
    if (n->seals & (TMPFS_SEAL_WRITE | TMPFS_SEAL_FUTURE_WRITE)) {
        return -EPERM;
    }
    if ((n->seals & TMPFS_SEAL_GROW) && count) {
        count = tmpfs_grow_room(offset, count, n->data.size);
        if (count == 0) {
            return -EPERM;
        }
    }
    stamp(n, STAMP_M | STAMP_C);
    return shmem_write(&n->data, buf, count, offset);
}

/** The `truncate` of tmpfs: a regular file's new size (`shmem_truncate`),
 * which sets its modification and change times; -EISDIR for a directory,
 * -EINVAL for any other node and for a file of memfd_secret whose size is
 * set already, -EPERM where the seals forbid the size, or the error of
 * `shmem_truncate`. */
static int tmpfs_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct tmpfs_node *n = (struct tmpfs_node *)handle;

    int rc;
    int changed = size != n->data.size;

    (void)mnt;
    if ((n->mode & T_IFMT) != T_IFREG) {
        return is_dir(n) ? -EISDIR : -EINVAL;
    }
    if (n->secret && n->data.size != 0) {
        return -EINVAL;
    }
    if (seals_allow_size(n, size) != 0) {
        return -EPERM;
    }
    rc = shmem_truncate(&n->data, size);
    if (rc == 0 && (changed || stamp_times)) {
        stamp(n, STAMP_M | STAMP_C);
    }
    return rc;
}

/** The `fsync` of tmpfs, which has nothing to write: 0. */
static int tmpfs_fsync(struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    (void)handle;
    return 0;
}

/** Fill `ent` with the entry of the name `e` of the directory `d`, or, when `e`
 * is NULL, with that at place `at`: 0 is "." and 1 is "..". The lock of `d`
 * keeps the entry and its node, and `walk` the parent, which a rename of `d`
 * may change. */
static void entry_fill(struct tmpfs_node *d, uint32_t at, const struct tmpfs_dirent *e,
                       struct vfs_dirent *ent)
{
    const char *name = e ? e->name : at == 0 ? "." : "..";
    uint32_t flags = spin_lock_irqsave(&d->tm->walk);
    const struct tmpfs_node *n = e ? e->node : at == 0 ? d : d->parent;

    k_memset(ent, 0, sizeof(*ent));
    ent->ino = n->ino;
    ent->is_dir = is_dir(n);
    ent->type = (int)VFS_DT_OF(n->mode);
    spin_unlock_irqrestore(&d->tm->walk, flags);
    k_strncpy(ent->name, name, VFS_NAME_MAX);
}

/**
 * Give `put` the names at or after `*cursor` in the directory `d`, until
 * it refuses one: 0 is ".", 1 is "..", and the names follow at their places,
 * which removing a name does not change, so a program that removes names while
 * it lists them, as `rm -r` does, misses none. The cursor goes past the place
 * of each name taken. The names are in one list in the order of their places,
 * which is walked once a call. 0, or -ENOENT for a removed directory, as Linux
 * lists a directory it marks dead. The caller shares the lock of `d`.
 */
static int list_names(struct tmpfs_node *d, uint32_t *cursor, vfs_dirent_put put, void *arg)
{
    struct tmpfs_dirent *e;
    struct vfs_dirent ent;

    if (removed(d)) {
        return -ENOENT;
    }
    for (; *cursor < 2; (*cursor)++) {
        entry_fill(d, *cursor, NULL, &ent);
        if (put(arg, &ent, *cursor + 1u)) {
            return 0;
        }
    }
    for (e = d->entries; e; e = e->next) {
        if (e->off < *cursor) {
            continue;
        }
        entry_fill(d, e->off, e, &ent);
        if (put(arg, &ent, e->off + 1u)) {
            break;
        }
        *cursor = e->off + 1u;
    }
    return 0;
}

/** The `iterate` of tmpfs: `list_names` in one hold of the directory's lock,
 * which other readers share, or -ENOTDIR. */
static int tmpfs_iterate(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                         void *arg)
{
    struct tmpfs_node *d = (struct tmpfs_node *)handle;
    int rc;

    (void)mnt;
    if (!is_dir(d)) {
        return -ENOTDIR;
    }
    sleep_lock_share(&d->lock);
    rc = list_names(d, cursor, put, arg);
    sleep_lock_unshare(&d->lock);
    return rc;
}

/* The one entry of a `readdir`. */
struct one_entry {
    struct vfs_dirent *ent;
    int got;
};

/** The `vfs_dirent_put` that takes one entry. */
static int take_one(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    struct one_entry *one = arg;

    (void)next;
    if (one->got) {
        return 1;
    }
    *one->ent = *ent;
    one->got = 1;
    return 0;
}

/** The `readdir` of tmpfs, the first entry of `tmpfs_iterate`: 1 with `ent`
 * filled, 0 at the end, or a negative errno. */
static int tmpfs_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                         struct vfs_dirent *ent)
{
    struct one_entry one;
    int rc;

    one.ent = ent;
    one.got = 0;
    rc = tmpfs_iterate(mnt, handle, cursor, take_one, &one);
    return rc ? rc : one.got;
}

/**
 * Make `name` in `dir` a node of the type the S_IF bits of `mode` give, a
 * regular file for none, with the device number `rdev` for a device. The
 * node comes back held. A directory and a symbolic link have operations of
 * their own and are -EINVAL here; a removed `dir` is -ENOENT, a name
 * already there -EEXIST, and no node -ENOSPC or -ENOMEM (`new_child`,
 * `add_entry`).
 */
static int make_node(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                     uint32_t rdev, void **node)
{
    struct tmpfs_node *d = dir_of(mnt, dir);
    struct tmpfs_node *n;
    uint32_t type = mode & T_IFMT;
    int rc;

    if (removed(d)) {
        return -ENOENT;
    }
    if (find(d, name)) {
        return -EEXIST;
    }
    if (type == 0) {
        type = T_IFREG;
    }
    if (type == T_IFDIR || type == T_IFLNK) {
        return -EINVAL;
    }
    rc = new_child(mnt, d, type | (mode & 07777u), &n);
    if (rc != 0) {
        return rc;
    }
    if (type == T_IFCHR || type == T_IFBLK) {
        n->rdev = rdev;
    }
    rc = add_entry(d, name, n);
    if (rc != 0) {
        discard(n);
        return rc;
    }
    (void)node_ref(n, 1);
    *node = n;
    return 0;
}

/** The `create` of tmpfs: `make_node` with no device number. */
static int tmpfs_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                        void **node)
{
    return make_node(mnt, dir, name, mode, 0, node);
}

/** The `mknod` of tmpfs: `make_node`. */
static int tmpfs_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                       uint32_t rdev, void **node)
{
    return make_node(mnt, dir, name, mode, rdev, node);
}

/** The `unlink` of tmpfs: the name `name` taken out of `dir`, and its node
 * freed when nothing holds it; -ENOENT, or -EISDIR for a directory. */
static int tmpfs_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct tmpfs_node *d = dir_of(mnt, dir);
    struct tmpfs_dirent *e = find(d, name);

    if (!e) {
        return -ENOENT;
    }
    if (is_dir(e->node)) {
        return -EISDIR;
    }
    node_put(mnt, remove_entry(d, e, 0));
    return 0;
}

/** The `mkdir` of tmpfs: a new directory `name` in `dir` with the permission
 * bits of `mode`, owned as `new_node` says; -ENOENT for a removed `dir`,
 * -EEXIST, or -ENOSPC or -ENOMEM for no node (`new_child`, `add_entry`). */
static int tmpfs_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct tmpfs_node *d = dir_of(mnt, dir);
    struct tmpfs_node *n;
    int rc;

    if (removed(d)) {
        return -ENOENT;
    }
    if (find(d, name)) {
        return -EEXIST;
    }
    rc = new_child(mnt, d, T_IFDIR | (mode & 07777u), &n);
    if (rc != 0) {
        return rc;
    }
    rc = add_entry(d, name, n);
    if (rc != 0) {
        discard(n);
    }
    return rc;
}

/** The `rmdir` of tmpfs: the empty directory `name` taken out of `dir`, and
 * freed when nothing holds it; -ENOENT, -ENOTDIR, or -ENOTEMPTY. The VFS has
 * locked the directory that goes, and this takes its lock again by depth; an
 * overlay that removes a name here has not (`ovl_remove_real`). */
static int tmpfs_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct tmpfs_node *d = dir_of(mnt, dir);
    struct tmpfs_dirent *e = find(d, name);
    struct tmpfs_node *n;
    int full;

    if (!e) {
        return -ENOENT;
    }
    n = e->node;
    if (!is_dir(n)) {
        return -ENOTDIR;
    }
    sleep_lock_subclass(2);
    sleep_lock_take(&n->lock);
    sleep_lock_subclass(0);
    full = n->entries != 0;
    if (!full) {
        (void)remove_entry(d, e, 0);
    }
    sleep_lock_give(&n->lock);
    if (full) {
        return -ENOTEMPTY;
    }
    node_put(mnt, n);
    return 0;
}

/** Whether directory `a` is `d` or one of the directories above it. The
 * mount's rename lock, which every move of a directory takes
 * (`vfs_rename_lock`), keeps the answer. */
static int is_above(const struct tmpfs_node *a, const struct tmpfs_node *d)
{
    struct spinlock *walk = &a->tm->walk;
    uint32_t flags = spin_lock_irqsave(walk);

    while (d != a && d->parent != d) {
        d = d->parent;
    }
    spin_unlock_irqrestore(walk, flags);
    return d == a;
}

/**
 * Move the name `oldname` in `olddir` to `newname` in `newdir`, replacing a
 * file or an empty directory there, for `tmpfs_rename` and
 * `tmpfs_rename_flags`; a rename of a name to another name of the same node
 * does nothing. The new name's entry is taken from the heap before either
 * directory changes, so a rename the heap cannot serve answers -ENOMEM with
 * both names as they were. The replaced node, or NULL, is left held in
 * `*replaced` for the caller to put once every name it changes is in
 * place, as Linux frees the target's pages at its last iput
 * (fs/namei.c:5123,5132), after d_move. The caller holds the locks
 * `vfs_rename_lock` takes. -ENOENT for a missing name or a removed
 * `newdir`, -ENOTDIR or -EISDIR for a directory and a file in each other's
 * place, -ENOTEMPTY, and -EINVAL for a directory moved below itself.
 */
static int move_name(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                     const char *newname, struct tmpfs_node **replaced)
{
    struct tmpfs_node *od = dir_of(mnt, olddir);
    struct tmpfs_node *nd = dir_of(mnt, newdir);
    struct tmpfs_dirent *from = find(od, oldname);
    struct tmpfs_dirent *to = find(nd, newname);
    struct tmpfs_dirent *e;
    struct tmpfs_node *n;

    *replaced = NULL;
    if (!from || removed(nd)) {
        return -ENOENT;
    }
    n = from->node;
    if (to) {
        struct tmpfs_node *old = to->node;

        if (old == n) {
            return 0;
        }
        if (is_dir(n) && !is_dir(old)) {
            return -ENOTDIR;
        }
        if (!is_dir(n) && is_dir(old)) {
            return -EISDIR;
        }
        if (is_dir(old) && old->entries) {
            return -ENOTEMPTY;
        }
    }
    if (is_dir(n) && is_above(n, nd)) {
        return -EINVAL;
    }
    e = new_entry(newname);
    if (!e) {
        return -ENOMEM;
    }
    (void)remove_entry(od, from, 1);
    *replaced = to ? remove_entry(nd, to, 0) : NULL;
    link_entry(nd, e, n, 1);
    call_rcu(&from->rcu, entry_memory_free);
    return 0;
}

/** The `rename` of tmpfs: `move_name`, and the replaced node put. */
static int tmpfs_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                        const char *newname)
{
    struct tmpfs_node *replaced;
    int rc = move_name(mnt, olddir, oldname, newdir, newname, &replaced);

    node_put(mnt, replaced);
    return rc;
}

/** Move the directory `n` from its parent to the directory `d`, where `e` is
 * its name: it takes a hold on `d` and lets go of the one on the old parent, as
 * `link_entry` moves one; the counts of subdirectories follow. The old
 * parent is held by the caller, so it is not freed here. Under `walk`. */
static void reparent(struct tmpfs_node *n, struct tmpfs_node *d, struct tmpfs_dirent *e)
{
    struct tmpfs_node *was = n->parent;

    n->self = e;
    if (was == d) {
        return;
    }
    was->subdirs--;
    (void)node_ref(was, -1);
    d->subdirs++;
    (void)node_ref(d, 1);
    n->parent = d;
}

/**
 * Swap the nodes the names `oldname` in `od` and `newname` in `nd` name,
 * for renameat2's RENAME_EXCHANGE, as Linux's
 * `simple_offset_rename_exchange` swaps them for tmpfs (fs/libfs.c in
 * 6.12): each name keeps its place in its directory, a directory moved
 * changes its parent, both directories have new modification and change
 * times and both nodes new change times. -ENOENT when either name is
 * missing, and -EINVAL for a directory moved below itself. The caller holds the
 * locks `vfs_rename_lock` takes.
 */
static int exchange(struct tmpfs_node *od, const char *oldname, struct tmpfs_node *nd,
                    const char *newname)
{
    struct tmpfs_dirent *from = find(od, oldname);
    struct tmpfs_dirent *to = find(nd, newname);
    struct tmpfs_node *n, *m;
    uint32_t flags;

    if (!from || !to) {
        return -ENOENT;
    }
    n = from->node;
    m = to->node;
    if (n == m) {
        return 0;
    }
    if ((is_dir(n) && is_above(n, nd)) || (is_dir(m) && is_above(m, od))) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&od->tm->walk);
    from->node = m;
    to->node = n;
    if (is_dir(n)) {
        reparent(n, nd, to);
    }
    if (is_dir(m)) {
        reparent(m, od, from);
    }
    spin_unlock_irqrestore(&od->tm->walk, flags);
    stamp(od, STAMP_M | STAMP_C);
    stamp(nd, STAMP_M | STAMP_C);
    stamp(n, STAMP_C);
    stamp(m, STAMP_C);
    return 0;
}

/**
 * The `rename_flags` of tmpfs. RENAME_EXCHANGE swaps the two names
 * (`exchange`). RENAME_WHITEOUT renames as `tmpfs_rename` does and puts at
 * the old name a whiteout, a character device of number 0:0 and mode 0
 * owned as a new node is, before the replaced node is put, as Linux's
 * `shmem_whiteout` makes it before the move (mm/shmem.c:3497-3525 in
 * 6.12), so that no walk finds the old name missing. The whiteout, with an
 * inode of the mount, and its entry are taken first, so that a rename that
 * gets no node (`new_inode`) or no entry, -ENOMEM, changes nothing. A rename
 * of a name to another name of the same node does nothing and leaves no
 * whiteout. -EINVAL for any other flag; else the errors of `exchange` or
 * `move_name`.
 */
static int tmpfs_rename_flags(struct vfs_mount *mnt, void *olddir, const char *oldname,
                              void *newdir, const char *newname, uint32_t flags)
{
    struct tmpfs_node *od = dir_of(mnt, olddir);
    struct tmpfs_node *nd = dir_of(mnt, newdir);
    struct tmpfs_node *w, *replaced;
    struct tmpfs_dirent *from, *to, *e;
    int rc;

    if (flags & VFS_RENAME_EXCHANGE) {
        return (flags & ~VFS_RENAME_EXCHANGE) ? -EINVAL : exchange(od, oldname, nd, newname);
    }
    if (!(flags & VFS_RENAME_WHITEOUT) || (flags & ~(VFS_RENAME_WHITEOUT | VFS_RENAME_NOREPLACE))) {
        return -EINVAL;
    }
    from = find(od, oldname);
    to = find(nd, newname);
    if (from && to && from->node == to->node) {
        return 0;
    }
    rc = new_inode(mnt, od, T_IFCHR, &w);
    if (rc != 0) {
        return rc;
    }
    e = new_entry(oldname);
    if (!e) {
        discard(w);
        return -ENOMEM;
    }
    rc = move_name(mnt, olddir, oldname, newdir, newname, &replaced);
    if (rc != 0) {
        kfree(e->name);
        kfree(e);
        discard(w);
        return rc;
    }
    link_entry(od, e, w, 0);
    node_put(mnt, replaced);
    return 0;
}

/** The `link` of tmpfs: a new name `name` in `dir` for the file `node`,
 * which has a new change time; -ENOENT for a removed `dir` and for a file
 * with no name left that is not an O_TMPFILE file still `linkable`, as
 * Linux's `vfs_link` refuses one (fs/namei.c in 6.12), -EPERM for a
 * directory, -EEXIST, or -ENOMEM (`add_entry`). A name past the file's first
 * takes an inode of the mount, as in Linux's shmem_link, since each pins memory
 * until it is removed, and is -ENOSPC when none is left; the first name of a
 * file that has none does not.
 * The link ends `linkable`. */
static int tmpfs_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct tmpfs_node *d = dir_of(mnt, dir);
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    int rc;

    if (removed(d)) {
        return -ENOENT;
    }
    if (is_dir(n)) {
        return -EPERM;
    }
    if (n->links == 0 && !n->linkable) {
        return -ENOENT;
    }
    if (find(d, name)) {
        return -EEXIST;
    }
    if (n->links > 0 && ispace_take(n->tm, INODE_SPACE) != 0) {
        return -ENOSPC;
    }
    rc = add_entry(d, name, n);
    if (rc == 0) {
        n->linkable = 0;
        stamp(n, STAMP_C);
    } else if (n->links > 0) {
        ispace_give(n->tm, INODE_SPACE);
    }
    return rc;
}

/** The `tmpfile` of tmpfs: a regular file with the permission bits of
 * `mode` and no name, owned as `new_node` says, held once, and `linkable`
 * as asked; or -ENOSPC or -ENOMEM for no node (`new_child`). A removed `dir`
 * does as well, since the file gets no name in it. Its last put frees it
 * (`node_put`), as Linux's `shmem_tmpfile` leaves the inode to its file
 * (mm/shmem.c in 6.18). */
static int tmpfs_tmpfile(struct vfs_mount *mnt, void *dir, uint32_t mode, int linkable, void **node)
{
    struct tmpfs_node *d = dir_of(mnt, dir);
    struct tmpfs_node *n;
    uint32_t flags;
    int rc = new_child(mnt, d, T_IFREG | (mode & 07777u), &n);

    if (rc != 0) {
        return rc;
    }
    n->refs = 1;
    n->linkable = linkable != 0;
    flags = spin_lock_irqsave(&n->tm->walk);
    unnamed_in(n);
    spin_unlock_irqrestore(&n->tm->walk, flags);
    *node = n;
    return 0;
}

/** The `readlink` of tmpfs: the target into `buf`, cut to `cap` bytes, with
 * no terminator; its length, or -EINVAL for a node that is no link. */
static int tmpfs_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    uint32_t len;

    (void)mnt;
    if (!n->target) {
        return -EINVAL;
    }
    len = (uint32_t)k_strlen(n->target);
    if (len > cap) {
        len = cap;
    }
    k_memcpy(buf, n->target, len);
    return (int)len;
}

/** The `readlink_cached` of tmpfs: the target, which stays as it is while
 * the caller holds the node; its length, or -1 for a node that is no link
 * and a target that does not fit `cap` bytes with its NUL. */
static int tmpfs_readlink_cached(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const char *target = ((const struct tmpfs_node *)node)->target;
    uint32_t len = target ? (uint32_t)k_strlen(target) : cap;

    (void)mnt;
    if (len >= cap) {
        return -1;
    }
    k_memcpy(buf, target, len + 1u);
    return (int)len;
}

/**
 * The `statfs` of tmpfs, in blocks of a page. The mount's limit is its
 * blocks and the pages its files hold the blocks in use, as Linux counts a
 * tmpfs's use, so that df shows an empty /dev/shm empty; a mount without a
 * limit has the machine's frames as its blocks. Its inodes are nr_inodes=
 * and the free ones what is left of their space in whole INODE_SPACE, as
 * Linux's shmem_statfs gives them; a mount without that limit gives 0 for
 * both.
 */
static int tmpfs_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    struct tmpfs_mount *tm = (struct tmpfs_mount *)mnt->priv;
    size_t limit = *(volatile const size_t *)&tm->quota.limit;
    size_t used = *(volatile const size_t *)&tm->quota.used;
    size_t total = limit ? limit : frame_total_count();
    uint32_t flags;

    st->magic = TMPFS_MAGIC;
    st->bsize = PAGE_SIZE;
    st->blocks = total;
    st->bfree = used < total ? total - used : 0;
    st->namelen = VFS_NAME_MAX;
    flags = spin_lock_irqsave(&tm->space);
    if (tm->max_inodes != 0) {
        st->files = tm->max_inodes;
        st->ffree = tm->free_ispace / INODE_SPACE;
    }
    spin_unlock_irqrestore(&tm->space, flags);
    return 0;
}

/* fallocate's flags that a tmpfs takes: the size kept, a hole punched. */
#define FALLOC_KEEP_SIZE  0x01u
#define FALLOC_PUNCH_HOLE 0x02u

/**
 * fallocate(2), as Linux's tmpfs takes it: the pages of the range made, the
 * size grown to its end unless FALLOC_FL_KEEP_SIZE, and with
 * FALLOC_FL_PUNCH_HOLE the range made to read as zeros and its whole pages
 * freed. An allocation past the size and the caller's RLIMIT_FSIZE, with
 * the size kept or not, is -EFBIG with SIGXFSZ (`vfs_newsize_ok`), judged
 * after the mode and never for a hole, as in Linux's shmem_fallocate
 * (mm/shmem.c:3459-3498 in 6.12); the file's lock keeps the size current. An
 * allocation past the size of a file sealed
 * against growth, with the size kept or not, or a hole in a file sealed
 * against writing, is -EPERM, any other mode -EOPNOTSUPP, as is every call
 * on a file of memfd_secret, and a node that is not a regular file -ENODEV;
 * a failed allocation answers the error of `shmem_allocate`, and a hole
 * that of `shmem_punch`.
 */
static int tmpfs_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset,
                           uint64_t len)
{
    struct tmpfs_node *n = (struct tmpfs_node *)handle;
    uint64_t end = offset + len;
    int rc;

    (void)mnt;
    if (n->secret) {
        return -EOPNOTSUPP;
    }
    if ((n->mode & T_IFMT) != T_IFREG) {
        return -ENODEV;
    }
    if (mode == (FALLOC_PUNCH_HOLE | FALLOC_KEEP_SIZE)) {
        if (n->seals & (TMPFS_SEAL_WRITE | TMPFS_SEAL_FUTURE_WRITE)) {
            return -EPERM;
        }
        rc = shmem_punch(&n->data, offset, len);
        stamp(n, STAMP_M | STAMP_C);
        return rc;
    }
    if (mode & ~FALLOC_KEEP_SIZE) {
        return -EOPNOTSUPP;
    }
    rc = vfs_newsize_ok(n->data.size, end);
    if (rc != 0) {
        return rc;
    }
    if (end > n->data.size && (n->seals & TMPFS_SEAL_GROW)) {
        return -EPERM;
    }
    rc = shmem_allocate(&n->data, offset, len);
    if (rc != 0) {
        return rc;
    }
    if (!(mode & FALLOC_KEEP_SIZE) && end > n->data.size) {
        shmem_size_set(&n->data, end);
        stamp(n, STAMP_M | STAMP_C);
    }
    return 0;
}

/** The `sync` of tmpfs, which has nothing to write: 0. */
static int tmpfs_sync(struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/** The first half of a tmpfs unmount, which has nothing to write: 0. */
static int tmpfs_prepare_unmount(struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/**
 * Free the tree under `top`, the unmount's end: nothing holds a node of it,
 * since the VFS answers EBUSY to an unmount while anything does.
 *
 * The walk is a loop over the parent links and not a recursion, since a tree
 * may be as deep as a path is long and the kernel stack is 16 KiB. It goes
 * down into a first name that is a directory with names of its own, frees a
 * first name that is anything else, and goes back up from a directory it has
 * emptied, which is then the first name of its parent.
 */
static void free_tree(struct tmpfs_node *top)
{
    struct tmpfs_node *d = top;

    while (d != top || d->entries) {
        struct tmpfs_node *n;

        if (!d->entries) {
            d = d->parent;
            continue;
        }
        n = d->entries->node;
        if (is_dir(n) && n->entries) {
            d = n;
            continue;
        }
        sleep_lock_take(&d->lock);
        (void)remove_entry(d, d->entries, 0);
        sleep_lock_give(&d->lock);
        n->refs = 1;
        node_put(NULL, n);
    }
}

/** Free a mount's state a grace period after its unmount, since a walk that
 * came on the mount before may still take its `walk`. */
static void state_memory_free(struct rcu_head *head)
{
    kfree(head);
}

/** The second half of a tmpfs unmount: the tree, the root and the mount's
 * state freed. */
static void tmpfs_unmount(struct vfs_mount *mnt)
{
    struct tmpfs_mount *tm = (struct tmpfs_mount *)mnt->priv;

    free_tree(tm->root);
    tm->root->refs = 1;
    tm->root->links = 0;
    node_put(NULL, tm->root);
    call_rcu(&tm->rcu, state_memory_free);
    mnt->priv = NULL;
    mnt->root = NULL;
}

/** The `path` of tmpfs: the path of the directory `node` from the mount's
 * root, built from the end of `buf`, each directory's name in front of the
 * path so far, and moved to its start. -ENOENT for a directory taken out of
 * its parent, -ENOTDIR for another kind of node, or -ENAMETOOLONG when
 * the path does not fit `cap`. All of it is read in one hold of `walk`, which
 * a rename takes to give a directory its new parent and name, so that the path
 * is one the directory had. */
static int tmpfs_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct tmpfs_mount *tm = (struct tmpfs_mount *)mnt->priv;
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    uint32_t len = 1, nl, flags;
    int rc = 0;

    if (!is_dir(n)) {
        return -ENOTDIR;
    }
    if (cap < 2) {
        return -ENAMETOOLONG;
    }
    buf[cap - 1] = '\0';
    flags = spin_lock_irqsave(&tm->walk);
    for (; n != tm->root; n = n->parent) {
        if (!n->self) {
            rc = -ENOENT;
            break;
        }
        nl = (uint32_t)k_strlen(n->self->name);
        if (len + nl + 1u > cap) {
            rc = -ENAMETOOLONG;
            break;
        }
        len += nl + 1u;
        k_memcpy(buf + cap - len + 1u, n->self->name, nl);
        buf[cap - len] = '/';
    }
    spin_unlock_irqrestore(&tm->walk, flags);
    if (rc != 0) {
        return rc;
    }
    if (len == 1) {
        buf[0] = '/';
        buf[1] = '\0';
        return 0;
    }
    k_memmove(buf, buf + cap - len, len);
    return 0;
}

int tmpfs_dir_entry(struct vfs_mount *mnt, const void *node, void **dir, char *leaf)
{
    struct tmpfs_mount *tm = (struct tmpfs_mount *)mnt->priv;
    const struct tmpfs_node *n = (const struct tmpfs_node *)node;
    uint32_t flags = spin_lock_irqsave(&tm->walk);
    int rc = n->self ? 0 : 1;

    if (rc == 0) {
        (void)node_ref(n->parent, 1);
        *dir = n->parent;
        k_memcpy(leaf, n->self->name, k_strlen(n->self->name) + 1u);
    }
    spin_unlock_irqrestore(&tm->walk, flags);
    return rc;
}

/** The `symlink` of tmpfs: a link `name` in `dir`, mode 0777, to a copy of
 * `target`; -ENOENT for a removed `dir`, -EEXIST, the error of `new_inode`, or
 * -ENOMEM when the heap has no room for the text or the entry. */
static int tmpfs_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    struct tmpfs_node *d = dir_of(mnt, dir);
    struct tmpfs_node *n;
    uint32_t len = (uint32_t)k_strlen(target);
    int rc;

    if (removed(d)) {
        return -ENOENT;
    }
    if (find(d, name)) {
        return -EEXIST;
    }
    rc = new_inode(mnt, d, T_IFLNK | 0777u, &n);
    if (rc != 0) {
        return rc;
    }
    n->target = kmalloc(len + 1u);
    if (!n->target) {
        discard(n);
        return -ENOMEM;
    }
    k_memcpy(n->target, target, len + 1u);
    rc = add_entry(d, name, n);
    if (rc != 0) {
        discard(n);
    }
    return rc;
}

/** The value of the last option `name=` in `options`, which counts when it
 * is given twice, as on Linux, or NULL; the value ends at the next comma. */
static const char *option(const char *options, const char *name)
{
    const char *p = options, *found = NULL;

    while (p && *p) {
        uint32_t i = 0;

        while (name[i] && p[i] == name[i]) {
            i++;
        }
        if (!name[i] && p[i] == '=') {
            found = p + i + 1;
        }
        while (*p && *p != ',') {
            p++;
        }
        if (*p == ',') {
            p++;
        }
    }
    return found;
}

/** The root's permission bits, in octal from mode=, or 1777. */
static uint32_t root_mode(const char *options)
{
    const char *p = option(options, "mode");
    uint32_t mode = 0;

    if (!p) {
        return 01777u;
    }
    for (; *p >= '0' && *p <= '7'; p++) {
        mode = mode * 8u + (uint32_t)(*p - '0');
    }
    return mode & 07777u;
}

/**
 * A count at `p`, an option's value, as Linux's memparse reads it: digits,
 * then k, m, g, t, p or e for a power of 1024, then the end of the option.
 * -EINVAL for no number, for anything after it, or for a count above
 * `most`.
 */
static int64_t count_value(const char *p, uint64_t most)
{
    const char *units = "kmgtpe";
    uint64_t n = 0;
    int i, k;

    if (*p < '0' || *p > '9') {
        return -EINVAL;
    }
    for (; *p >= '0' && *p <= '9'; p++) {
        if (n > (most - (uint64_t)(*p - '0')) / 10u) {
            return -EINVAL;
        }
        n = n * 10u + (uint64_t)(*p - '0');
    }
    for (i = 0; units[i] && *p != units[i] && *p != units[i] - ('a' - 'A'); i++) {
    }
    if (units[i]) {
        for (k = 0; k <= i; k++) {
            if (n > most >> 10) {
                return -EINVAL;
            }
            n <<= 10;
        }
        p++;
    }
    if (*p != '\0' && *p != ',') {
        return -EINVAL;
    }
    return (int64_t)n;
}

/**
 * The pages the mount's files may hold, from size= or nr_blocks=, the later
 * of the two when both are given, as Linux takes them. size= is bytes, with
 * k, m or g after them for KiB, MiB or GiB, or a percentage of the machine's
 * memory with %, rounded up to whole pages; nr_blocks= is pages, a count as
 * `count_value` reads it, of at most LONG_MAX, which runc gives the tmpfs
 * that masks a directory. 0 is no limit. Without either the limit is half
 * the machine's memory, as Linux's default is. -EINVAL for a value that is
 * no number.
 */
static int64_t size_pages(const char *options)
{
    const char *p = option(options, "size");
    const char *blocks = option(options, "nr_blocks");
    uint64_t n = 0;
    size_t total = frame_total_count();
    int shift = 0;

    if (blocks && (!p || blocks > p)) {
        int64_t pages = count_value(blocks, (uint64_t)(~0ul >> 1));

        return pages >= 0 && (uint64_t)pages > (size_t)~(size_t)0 ? (int64_t)(size_t)~(size_t)0
                                                                  : pages;
    }
    if (!p) {
        return (int64_t)(total / 2u);
    }
    if (*p < '0' || *p > '9') {
        return -EINVAL;
    }
    for (; *p >= '0' && *p <= '9' && n < (1ull << 40); p++) {
        n = n * 10u + (uint64_t)(*p - '0');
    }
    if (*p == '%') {
        n = n > 1000u ? 1000u : n;
        return (int64_t)((size_t)n * (total / 100u) + (size_t)n * (total % 100u) / 100u);
    }
    if (*p == 'k' || *p == 'K') {
        shift = 10;
    } else if (*p == 'm' || *p == 'M') {
        shift = 20;
    } else if (*p == 'g' || *p == 'G') {
        shift = 30;
    }
    p += shift != 0;
    if (*p != '\0' && *p != ',') {
        return -EINVAL;
    }
    if (n > (~0ull - (PAGE_SIZE - 1u)) >> shift) {
        n = (~0ull - (PAGE_SIZE - 1u)) >> shift;
    }
    n = ((n << shift) + PAGE_SIZE - 1u) >> 12;
    return (int64_t)(n > (size_t)~(size_t)0 ? (size_t)~(size_t)0 : n);
}

/**
 * The inodes a mount may have, from nr_inodes=: a count, with k, m, g, t, p
 * or e after it for a power of 1024, as Linux's memparse reads it; 0, for
 * nr_inodes=0, is no limit. Without nr_inodes= the limit is half the
 * machine's pages, as Linux's shmem_default_max_inodes gives it on a
 * machine with no high memory. -EINVAL for a value that is no number or
 * whose space, INODE_SPACE for each, passes what an unsigned long holds, as
 * Linux refuses it. `*seen` is set when the option is given.
 */
static int64_t inode_count(const char *options, int *seen)
{
    const char *p = option(options, "nr_inodes");

    *seen = p != NULL;
    if (!p) {
        return (int64_t)(frame_total_count() / 2u);
    }
    return count_value(p, (uint64_t)(unsigned long)~0ul / INODE_SPACE);
}

/** The id of the option `name`, "uid" or "gid", in `options`, a number of
 * the caller's user namespace, as the kernel's, or `none` without it;
 * -EINVAL for a value that is no number or that the namespace maps to
 * nothing. */
static int64_t owner_id(const char *options, const char *name, uint32_t none)
{
    const char *p = option(options, name);
    uint64_t n = 0;
    int64_t id;

    if (!p) {
        return (int64_t)none;
    }
    if (*p < '0' || *p > '9') {
        return -EINVAL;
    }
    for (; *p >= '0' && *p <= '9' && n <= 0xffffffffull; p++) {
        n = n * 10u + (uint64_t)(*p - '0');
    }
    if ((*p != '\0' && *p != ',') || n >= 0xffffffffull) {
        return -EINVAL;
    }
    id = name[0] == 'u' ? uid_named((uint32_t)n) : gid_named((uint32_t)n);
    return id < 0 ? -EINVAL : id;
}

/** Whether the option at `p`, which a comma or the end of the text ends, is
 * one tmpfs has: a name with a value, one of the bare ones, or `huge=never`,
 * the one value of `huge=` that Linux's tmpfs takes on a kernel whose tmpfs
 * has no huge pages, as NixOS mounts /tmp with it. An empty one is taken, as
 * on Linux. */
static int option_known(const char *p)
{
    static const char *const names[] = {"mode=", "size=",  "nr_blocks=", "nr_inodes=", "uid=",
                                        "gid=",  "noswap", "inode64",    "huge=never"};
    uint32_t i, n;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        for (n = 0; names[i][n] && p[n] == names[i][n]; n++) {
        }
        if (!names[i][n] && (names[i][n - 1u] == '=' || p[n] == '\0' || p[n] == ',')) {
            return 1;
        }
    }
    return *p == '\0' || *p == ',';
}

/** Whether the bare option `name` is in `options`. */
static int option_set(const char *options, const char *name)
{
    const char *p = options;

    while (p && *p) {
        uint32_t i = 0;

        while (name[i] && p[i] == name[i]) {
            i++;
        }
        if (!name[i] && (p[i] == ',' || p[i] == '\0')) {
            return 1;
        }
        while (*p && *p != ',') {
            p++;
        }
        p += *p == ',';
    }
    return 0;
}

/** Whether `options` has only options of tmpfs, with values that can be: 0
 * or -EINVAL. */
static int options_check(const char *options)
{
    const char *p = options;
    const char *mode = option(options, "mode");
    int seen;

    while (p && *p) {
        if (!option_known(p)) {
            return -EINVAL;
        }
        while (*p && *p != ',') {
            p++;
        }
        p += *p == ',';
    }
    if (mode) {
        for (p = mode; *p >= '0' && *p <= '7'; p++) {
        }
        if (p == mode || (*p != '\0' && *p != ',')) {
            return -EINVAL;
        }
    }
    return size_pages(options) < 0 || inode_count(options, &seen) < 0 ||
                   owner_id(options, "uid", 0) < 0 || owner_id(options, "gid", 0) < 0
               ? -EINVAL
               : 0;
}

/** Judge one option for fsconfig(2), as `options_check` judges it in a
 * list. */
static int tmpfs_option(const char *key, const char *value)
{
    uint32_t kl = (uint32_t)k_strlen(key), vl = value ? (uint32_t)k_strlen(value) : 0u;
    char *text = kmalloc(kl + vl + 2u);
    int rc;

    if (!text) {
        return -ENOMEM;
    }
    k_memcpy(text, key, kl);
    text[kl] = value ? '=' : '\0';
    if (value) {
        k_memcpy(text + kl + 1u, value, vl);
        text[kl + 1u + vl] = '\0';
    }
    rc = kl == 0 ? -EINVAL : options_check(text);
    kfree(text);
    return rc;
}

/** Emit the current limits and the mode given at mount time. */
static void tmpfs_options(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    const struct tmpfs_mount *tm = mnt->priv;
    uint64_t def = frame_total_count() / 2u;

    if (tm->quota.limit != def) {
        emit(out, "size", (uint64_t)tm->quota.limit * (PAGE_SIZE / 1024u), VFS_OPT_KIB);
    }
    if (tm->max_inodes != def) {
        emit(out, "nr_inodes", tm->max_inodes, VFS_OPT_DEC);
    }
    if (tm->mount_mode != 01777u) {
        emit(out, "mode", tm->mount_mode, VFS_OPT_OCT3);
    }
    if (tm->mount_uid != 0) {
        emit(out, "uid", uid_seen(tm->mount_uid), VFS_OPT_DEC);
    }
    if (tm->mount_gid != 0) {
        emit(out, "gid", gid_seen(tm->mount_gid), VFS_OPT_DEC);
    }
    if (tm->noswap) {
        emit(out, "noswap", 0, VFS_OPT_WORD);
    }
}

/** The constructor of tmpfs: a mount whose files may hold the pages size=
 * gives and which may have the inodes nr_inodes= gives, the root's among
 * them, with a root directory of the mode mode= gives, owned by the user
 * uid= gives and the group gid= gives, the caller's without them; -EINVAL
 * for an option it does not have or a value that cannot be
 * (`options_check`), or the error of `new_node`. */
static int tmpfs_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                       const char *options)
{
    struct tmpfs_mount *tm;
    struct tmpfs_node *root;
    int rc, seen;

    (void)dev;
    (void)flags;
    if (options_check(options) != 0) {
        return -EINVAL;
    }
    names_init();
    tm = kzalloc(sizeof(*tm));
    if (!tm) {
        return -ENOMEM;
    }
    spin_lock_init(&tm->walk, "tmpfs_walk");
    spin_lock_init(&tm->space, "tmpfs space");
    tm->quota.limit = (size_t)size_pages(options);
    tm->max_inodes = (uint64_t)inode_count(options, &seen);
    tm->noswap = option_set(options, "noswap");
    tm->free_ispace = tm->max_inodes * INODE_SPACE;
    mnt->priv = tm;
    tm->mount_mode = root_mode(options);
    rc = new_node(mnt, NULL, T_IFDIR | tm->mount_mode, &root);
    if (rc != 0) {
        kfree(tm);
        mnt->priv = NULL;
        return rc;
    }
    if (option(options, "uid")) {
        root->uid = tm->mount_uid = (uint32_t)owner_id(options, "uid", 0);
    }
    if (option(options, "gid")) {
        root->gid = tm->mount_gid = (uint32_t)owner_id(options, "gid", 0);
    }
    root->parent = root;
    root->links = 1;
    root->refs = 1;
    tm->root = root;
    mnt->root = root;
    mnt->sb_posixacl = 1;
    mnt->names_after_call = 1; /* an unlink may free a file's pages, giving way */
    mnt->permission = tmpfs_permission;
    mnt->show_options = tmpfs_options;
    return 0;
}

struct shmem *tmpfs_shmem(void *node)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;

    return (n->mode & T_IFMT) == T_IFREG ? &n->data : NULL;
}

int tmpfs_memfd(struct vfs_mount *mnt, const char *name, uint32_t mode, uint32_t seals, void **node)
{
    uint32_t len = (uint32_t)k_strlen(name);
    struct tmpfs_node *n;
    int rc = new_node(mnt, NULL, T_IFREG | (mode & 07777u), &n);

    if (rc != 0) {
        return rc;
    }
    n->label = kmalloc(len + 1u);
    if (!n->label) {
        discard(n);
        return -ENOMEM;
    }
    k_memcpy(n->label, name, len + 1u);
    n->seals = seals;
    n->refs = 1;
    *node = n;
    return 0;
}

uint64_t tmpfs_new_ino(struct vfs_mount *mnt)
{
    return new_ino((struct tmpfs_mount *)mnt->priv);
}

int tmpfs_secret_file(struct vfs_mount *mnt, void **node)
{
    struct tmpfs_node *n;
    int rc = new_node(mnt, NULL, T_IFREG | 0600u, &n);

    if (rc != 0) {
        return rc;
    }
    n->secret = secret_get();
    if (!n->secret) {
        discard(n);
        return -ENOMEM;
    }
    n->data.quota = &n->secret->quota;
    n->data.commit_each = 0;
    shmem_set_swap(&n->data, 0); /* secret memory never leaves memory */
    n->refs = 1;
    *node = n;
    return 0;
}

int tmpfs_secret(void *node)
{
    return ((struct tmpfs_node *)node)->secret != NULL;
}

uint32_t tmpfs_seals(void *node)
{
    return ((struct tmpfs_node *)node)->seals;
}

uint32_t tmpfs_grow_room(uint64_t pos, uint32_t count, uint64_t size)
{
    uint64_t end = size & ~(uint64_t)(TMPFS_GROW_CHUNK - 1u);

    if (pos <= size && count <= size - pos) {
        return count;
    }
    return end > pos ? (uint32_t)(end - pos) : 0u;
}

int tmpfs_add_seals(void *node, uint32_t seals)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;

    if (seals & ~TMPFS_SEAL_ALL) {
        return -EINVAL;
    }
    if (n->seals & TMPFS_SEAL_SEAL) {
        return -EPERM;
    }
    if ((seals & TMPFS_SEAL_EXEC) && (n->mode & 0111u)) {
        seals |= TMPFS_SEAL_SHRINK | TMPFS_SEAL_GROW | TMPFS_SEAL_WRITE | TMPFS_SEAL_FUTURE_WRITE;
    }
    if ((seals & TMPFS_SEAL_WRITE) && !(n->seals & TMPFS_SEAL_WRITE) &&
        shmem_deny_writable(&n->data) != 0) {
        return -EBUSY;
    }
    n->seals |= seals;
    return 0;
}

const char *tmpfs_label(void *node)
{
    return ((struct tmpfs_node *)node)->label;
}

/** Count allocated pages, skipping absent shmem leaves, and the pages in
 * swap as evicted, as Linux's cachestat counts a shmem swap entry. Linux's
 * shmem folios may be dirty, but have no PAGECACHE_TAG_DIRTY mark, which is
 * what cachestat counts; secret-memory pages likewise count as clean. */
static void tmpfs_cachestat(struct vfs_mount *mnt, void *node, uint64_t first, uint64_t last,
                            struct vfs_cachestat *cs)
{
    struct tmpfs_node *n = node;

    (void)mnt;
    if (first > 0xFFFFFFFFu) {
        return;
    }
    if (last > 0xFFFFFFFFu) {
        last = 0xFFFFFFFFu;
    }
    cs->cache = shmem_count(&n->data, (uint32_t)first, (uint32_t)last);
    cs->evicted = shmem_swapped_in(&n->data, (uint32_t)first, (uint32_t)last);
}

/** The `seek_extent` of tmpfs: a page the file has is data, unless fallocate
 * set it aside and nobody has written it (`shmem_seek`). The file's lock keeps
 * its writes out from the first look to the last, as Linux's
 * `shmem_file_llseek` holds the inode's. */
static int tmpfs_seek_extent(struct vfs_mount *mnt, void *handle, int hole, uint64_t from,
                             uint64_t *at)
{
    struct tmpfs_node *n = handle;
    int rc;

    (void)mnt;
    sleep_lock_take(&n->lock);
    rc = shmem_seek(&n->data, hole, from, at);
    sleep_lock_give(&n->lock);
    return rc;
}

/** Whether `name` begins with `prefix`; the part after it in `*rest`. */
static int has_prefix(const char *name, const char *prefix, const char **rest)
{
    while (*prefix && *name == *prefix) {
        name++;
        prefix++;
    }
    *rest = name;
    return *prefix == '\0';
}

/**
 * Whether a tmpfs keeps the attribute `name`, as Linux's has handlers for
 * it: 0 for a name of the user, trusted or security namespace,
 * -EOPNOTSUPP for any other, and -EINVAL for a prefix with no name after
 * it, as Linux's xattr_resolve_name answers.
 */
static int xattr_name_ok(const char *name)
{
    const char *rest;

    if (!has_prefix(name, "user.", &rest) && !has_prefix(name, "trusted.", &rest) &&
        !has_prefix(name, "security.", &rest)) {
        return -EOPNOTSUPP;
    }
    return *rest ? 0 : -EINVAL;
}

/** The link in the attributes of `n` that points at the one named `name`,
 * or the link at the end of the list when there is none. The caller holds
 * `attrs`, or the node lock, under which nobody else changes the list. */
static struct tmpfs_xattr **xattr_find(struct tmpfs_node *n, const char *name)
{
    struct tmpfs_xattr **link = &n->xattrs;

    while (*link && !same_name((*link)->name, name)) {
        link = &(*link)->next;
    }
    return link;
}

/** Add `name` with its NUL to the listing of `*used` bytes in `buf` of
 * `size`, or only its length for a `size` of 0; 0, or -ERANGE when it does
 * not fit. */
static int list_name(const char *name, char *buf, uint32_t size, uint32_t *used)
{
    uint32_t len = (uint32_t)k_strlen(name) + 1u;

    if (size != 0) {
        if (size - *used < len) {
            return -ERANGE;
        }
        k_memcpy(buf + *used, name, len);
    }
    *used += len;
    return 0;
}

/**
 * The names of the attributes of `n`, each with its NUL, into `buf` of
 * `size` bytes, as Linux's simple_xattr_list gives them: its ACLs' first,
 * then the others', those of the trusted namespace only to a privileged
 * caller, CAP_SYS_ADMIN's, as `trusted` says. Their length; with `size` 0 the
 * length alone, and -ERANGE when they do not fit. The caller holds `attrs`.
 */
static int xattr_list(const struct tmpfs_node *n, int trusted, char *buf, uint32_t size)
{
    const struct tmpfs_xattr *xa;
    uint32_t used = 0;

    if ((n->acl.access.count && list_name(POSIX_ACL_ACCESS_NAME, buf, size, &used) != 0) ||
        (n->acl.dflt.count && list_name(POSIX_ACL_DEFAULT_NAME, buf, size, &used) != 0)) {
        return -ERANGE;
    }
    for (xa = n->xattrs; xa; xa = xa->next) {
        const char *rest;

        if (!trusted && has_prefix(xa->name, "trusted.", &rest)) {
            continue;
        }
        if (list_name(xa->name, buf, size, &used) != 0) {
            return -ERANGE;
        }
    }
    return (int)used;
}

/**
 * GET of the attribute `arg->name` of `n`, an ACL's among them (`acl`, its
 * index, or 0), or LIST of them all. It takes `attrs` alone, as Linux's
 * `simple_xattr_get` and `simple_xattr_list` take the lock of the list alone,
 * so that a change frees no value and no ACL that is being read. The answer of
 * `tmpfs_xattr`.
 */
static int xattr_read(struct tmpfs_node *n, int acl, const struct vfs_xattr *arg)
{
    int trusted = current_proc && proc_privileged(current_proc);
    const struct posix_acl *kept = acl == POSIX_ACL_ACCESS ? &n->acl.access : &n->acl.dflt;
    const struct tmpfs_xattr *xa;
    uint32_t flags = spin_lock_irqsave(&n->attrs);
    int rc;

    if (arg->op == VFS_XATTR_LIST) {
        rc = xattr_list(n, trusted, (char *)arg->value, arg->size);
    } else if (acl) {
        rc = kept->count ? posix_acl_to_xattr(kept, arg->value, arg->size) : -ENODATA;
    } else {
        xa = *xattr_find(n, arg->name);
        rc = !xa ? -ENODATA : arg->size != 0 && arg->size < xa->size ? -ERANGE : (int)xa->size;
        if (rc > 0 && arg->size != 0) {
            k_memcpy(arg->value, xa->value, xa->size);
        }
    }
    spin_unlock_irqrestore(&n->attrs, flags);
    return rc;
}

/**
 * Set or remove the attribute `arg->name` of `n`, as Linux's
 * shmem_xattr_handler_set and simple_xattr_set do: a new value first takes
 * its space of a mount with nr_inodes= (`xattr_space`), -ENOSPC when less is
 * left, and then replaces the old one or is added after the others, the old
 * one's space given back; -EEXIST with XATTR_CREATE for a name there,
 * -ENODATA with XATTR_REPLACE, and for a removal, for one that is not, and
 * -ENOMEM when the heap has no room, each giving back what was taken. A
 * change sets the change time. The caller holds the node lock; the list changes
 * under `attrs`, and the old one is freed once no reader has it.
 */
static int xattr_set(struct tmpfs_node *n, const struct vfs_xattr *arg)
{
    struct tmpfs_xattr **link = xattr_find(n, arg->name);
    struct tmpfs_xattr *old = *link, *xa = NULL;
    uint32_t len = (uint32_t)k_strlen(arg->name), flags;
    uint64_t space = 0;

    if (arg->op == VFS_XATTR_SET) {
        space = XATTR_SPACE + (uint64_t)arg->size + len;
        if (ispace_take(n->tm, space) != 0) {
            return -ENOSPC;
        }
    }
    if ((old && (arg->flags & 1)) || (!old && ((arg->flags & 2) || arg->op == VFS_XATTR_REMOVE))) {
        ispace_give(n->tm, space);
        return old ? -EEXIST : -ENODATA;
    }
    if (arg->op == VFS_XATTR_SET) {
        xa = kmalloc(sizeof(*xa) + len + 1u + arg->size);
        if (!xa) {
            ispace_give(n->tm, space);
            return -ENOMEM;
        }
        xa->name = (char *)(xa + 1);
        xa->value = (unsigned char *)xa->name + len + 1u;
        xa->size = arg->size;
        k_memcpy(xa->name, arg->name, len + 1u);
        k_memcpy(xa->value, arg->value, arg->size);
        xa->next = old ? old->next : NULL;
    }
    flags = spin_lock_irqsave(&n->attrs);
    *link = xa ? xa : old ? old->next : NULL;
    spin_unlock_irqrestore(&n->attrs, flags);
    if (old) {
        ispace_give(n->tm, xattr_space(old));
        kfree(old);
    }
    stamp(n, STAMP_C);
    return 0;
}

/**
 * getxattr, setxattr and removexattr of the ACL `index` of `n`, which Linux's
 * tmpfs keeps beside the attributes and counts in no limit: a GET gives the
 * xattr form (`xattr_read`), -ENODATA for none and -EOPNOTSUPP on a symbolic
 * link, and a change is judged by `posix_acl_take`, fits the mode to a new
 * access ACL (`posix_acl_update_mode`) and sets the change time, as
 * simple_set_acl. The mode and the ACL change as one (`attrs_begin`), under the
 * node lock, which the caller holds.
 */
static int acl_xattr(struct tmpfs_node *n, int index, const struct vfs_xattr *arg)
{
    struct posix_acl *kept = index == POSIX_ACL_ACCESS ? &n->acl.access : &n->acl.dflt;
    struct posix_acl a, was;
    uint32_t flags, mode = n->mode;
    int rc;

    if (arg->op == VFS_XATTR_GET) {
        return (n->mode & T_IFMT) == T_IFLNK ? -EOPNOTSUPP : xattr_read(n, index, arg);
    }
    rc = posix_acl_take(arg, index, 1, n->mode, n->uid, &a);
    if (rc == 0 && index == POSIX_ACL_ACCESS && a.count) {
        rc = posix_acl_update_mode(&a, n->uid, n->gid, &mode);
    }
    if (rc != 0) {
        posix_acl_free(&a);
        return rc == 1 ? 0 : rc;
    }
    flags = attrs_begin(n);
    was = *kept;
    *kept = a;
    n->mode = mode;
    attrs_end(n, flags);
    posix_acl_free(&was);
    stamp(n, STAMP_C);
    return 0;
}

/**
 * The `xattr` of tmpfs: the attributes of the user, trusted and security
 * namespaces on every kind of node, kept in memory as Linux's tmpfs keeps
 * them, and the POSIX ACLs (`acl_xattr`). The caller has checked the access,
 * the namespace's rules among it, and holds the node lock for a change. A GET
 * answers the value's length, -ERANGE when `arg->size` is not 0 and is smaller,
 * or -ENODATA; LIST answers as `xattr_list`, SET and REMOVE as `xattr_set`; a
 * name of another namespace is -EOPNOTSUPP.
 */
static int tmpfs_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    struct tmpfs_node *n = (struct tmpfs_node *)node;
    int rc;

    (void)mnt;
    if (arg->op == VFS_XATTR_LIST) {
        return xattr_read(n, 0, arg);
    }
    if (posix_acl_index(arg->name) != 0) {
        return acl_xattr(n, posix_acl_index(arg->name), arg);
    }
    rc = xattr_name_ok(arg->name);
    if (rc != 0) {
        return rc;
    }
    return arg->op == VFS_XATTR_GET ? xattr_read(n, 0, arg) : xattr_set(n, arg);
}

/**
 * The `remount` of tmpfs takes a new size= or nr_blocks= and nr_inodes=,
 * as Linux's shmem_reconfigure does, and changes neither unless both hold:
 * each is -EINVAL when it is no number, when it sets a limit on a mount
 * that has none, or when it is smaller than what the files hold, their
 * pages or the space their inodes and attributes take. 0 for either lifts
 * its limit for good. A tmpfs has nothing on a device to settle, and the
 * wrappers answer EROFS to every write to a read-only mount, so the flags
 * change nothing here.
 */
static int tmpfs_remount(struct vfs_mount *mnt, uint32_t flags, const char *options)
{
    struct tmpfs_mount *tm = (struct tmpfs_mount *)mnt->priv;
    int sized = option(options, "size") != NULL || option(options, "nr_blocks") != NULL;
    int64_t limit = sized ? size_pages(options) : 0;
    int counted, rc = 0;
    int64_t inodes = inode_count(options, &counted);
    uint64_t used;
    uint32_t held;

    (void)flags;
    if (options_check(options) != 0 || (!tm->noswap && option_set(options, "noswap"))) {
        return -EINVAL;
    }
    held = spin_lock_irqsave(&tm->space);
    used = tm->max_inodes * INODE_SPACE - tm->free_ispace;
    if ((sized && limit != 0 && (tm->quota.limit == 0 || (size_t)limit < tm->quota.used)) ||
        (counted && inodes != 0 &&
         (tm->max_inodes == 0 || (uint64_t)inodes * INODE_SPACE < used))) {
        rc = -EINVAL;
    }
    if (rc == 0 && sized) {
        tm->quota.limit = (size_t)limit;
    }
    if (rc == 0 && counted) {
        tm->max_inodes = (uint64_t)inodes;
        tm->free_ispace = inodes != 0 ? (uint64_t)inodes * INODE_SPACE - used : 0u;
    }
    spin_unlock_irqrestore(&tm->space, held);
    return rc;
}

/** The `dir_removed` of `vfs_ops` (`removed`). */
static int tmpfs_dir_removed(const void *dir)
{
    return removed(dir);
}

/** The `lock_node` of `vfs_ops`: take the lock of the held node `node`. */
static void tmpfs_lock_node(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_take(&((struct tmpfs_node *)node)->lock);
}

/** The `unlock_node` of `vfs_ops`: give back a take of `tmpfs_lock_node`. */
static void tmpfs_unlock_node(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_give(&((struct tmpfs_node *)node)->lock);
}

/** The `node_lock` of `vfs_ops`: the lock `tmpfs_lock_node` takes. */
static struct sleep_lock *tmpfs_node_lock_of(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return &((struct tmpfs_node *)node)->lock;
}

/** The `lock_write` of `vfs_ops`: take the write lock of the held node
 * `node`, before its lock. */
static void tmpfs_lock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_take(&((struct tmpfs_node *)node)->write_lock);
}

/** The `unlock_write` of `vfs_ops`: give back a take of `tmpfs_lock_write`. */
static void tmpfs_unlock_write(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    sleep_lock_give(&((struct tmpfs_node *)node)->write_lock);
}

/** The node `ino` of `mnt` among those that something holds and that have no
 * name, held, or NULL. */
static struct tmpfs_node *unnamed_find(struct vfs_mount *mnt, uint64_t ino)
{
    struct tmpfs_node *n;

    rcu_read_lock();
    for (n = rcu_dereference(struct tmpfs_node, ((struct tmpfs_mount *)mnt->priv)->unnamed);
         n && n->ino != ino; n = rcu_dereference(struct tmpfs_node, n->unnamed_next)) {
    }
    if (n && !tmpfs_hold_unless_gone(mnt, n)) {
        n = NULL;
    }
    rcu_read_unlock();
    return n;
}

/**
 * The `by_number` of tmpfs: the root; or the node that an entry of the table of
 * names gives, each chain read in an RCU section of its own; or last, since a
 * node goes there from the table, a removed node or an O_TMPFILE file that
 * something holds (`unnamed_find`), as Linux finds an inode for as long as it
 * is in memory (`shmem_fh_to_dentry`, mm/shmem.c in 6.18). A name that is moved
 * or made meanwhile may be passed by, so the caller looks again when one has
 * changed. The numbers of a mount are never given again, so the generation is
 * always 0.
 */
static int tmpfs_by_number(struct vfs_mount *mnt, uint64_t ino, uint32_t gen, void **node,
                           void **dir, char *leaf)
{
    struct tmpfs_mount *tm = (struct tmpfs_mount *)mnt->priv;
    struct tmpfs_dirent *e;
    uint32_t i;

    *dir = NULL;
    *node = NULL;
    if (gen == 0 && ino == tm->root->ino) {
        (void)node_ref(tm->root, 1);
        *node = tm->root;
        return 0;
    }
    for (i = 0; gen == 0 && !*node && i <= names_mask; i++) {
        rcu_read_lock();
        for (e = rcu_dereference(struct tmpfs_dirent, name_table[i]); e && !*node;
             e = rcu_dereference(struct tmpfs_dirent, e->hnext)) {
            if (e->node->tm == tm && e->node->ino == ino && tmpfs_hold_unless_gone(mnt, e->node)) {
                *node = e->node;
                if (tmpfs_hold_unless_gone(mnt, e->dir)) {
                    *dir = e->dir;
                    k_memcpy(leaf, e->name, k_strlen(e->name) + 1u);
                }
            }
        }
        rcu_read_unlock();
    }
    if (gen == 0 && !*node) {
        *node = unnamed_find(mnt, ino);
    }
    return *node ? 0 : -ESTALE;
}

static const struct vfs_ops tmpfs_ops = {
    tmpfs_lookup,
    0, /* lookup_rest */
    tmpfs_hold,
    tmpfs_put,
    tmpfs_getattr,
    tmpfs_setattr,
    tmpfs_open,
    tmpfs_release,
    tmpfs_read,
    tmpfs_write,
    tmpfs_truncate,
    tmpfs_fsync,
    tmpfs_readdir,
    tmpfs_iterate,
    tmpfs_create,
    tmpfs_unlink,
    tmpfs_mkdir,
    tmpfs_rmdir,
    tmpfs_rename,
    tmpfs_link,
    tmpfs_readlink,
    tmpfs_statfs,
    tmpfs_sync,
    tmpfs_prepare_unmount,
    0, /* abort_unmount */
    tmpfs_unmount,
    tmpfs_path,
    tmpfs_symlink,
    tmpfs_mknod,
    0, /* pin: a hold keeps a node */
    0, /* unpin */
    tmpfs_remount,
    tmpfs_fallocate,
    0, /* fdatasync */
    tmpfs_lock_node,
    tmpfs_unlock_node,
    0, /* shutdown */
    tmpfs_xattr,
    tmpfs_cachestat,
    tmpfs_put_unless_last,
    tmpfs_readlink_cached,
    0, /* read_frames */
    0, /* handle_node */
    0, /* writeback */
    tmpfs_lock_write,
    tmpfs_unlock_write,
    tmpfs_rename_flags,
    tmpfs_tmpfile,
    0, /* uncache */
    0, /* phase */
    0, /* data_at */
    tmpfs_check_acl,
    tmpfs_walk_attrs,
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    tmpfs_node_lock_of,
    tmpfs_lookup_rcu,
    tmpfs_hold_unless_gone,
    tmpfs_dir_removed,
    0, /* lookup_name */
    0, /* give */
    0, /* removal_takes */
    0, /* append */
    tmpfs_seek_extent,
    0, /* write_data */
    0, /* known_ino */
    0, /* write_range */
    0, /* data_error */
    tmpfs_by_number,
};

const struct vfs_type vfs_tmpfs_type = {"tmpfs", tmpfs_mount,    &tmpfs_ops,   1, 0, 1,
                                        0,       VFS_DIRECT_ANY, tmpfs_option, 1};

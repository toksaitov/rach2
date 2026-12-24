/*
 * The VFS of vfs.h: the mount table, the resolver, the wrappers, mount(2),
 * binds and umount2(2), and the operations of the KRFFS root and of the
 * three synthetic types, /dev, /proc and /sys.
 */

#include "../mm/kheap.h"
#include "vfs.h"
#include "vfs_tree.h"
#include "walkseq.h"
#include "name.h"

#include "../arch/arch.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/pagecache.h"
#include "../panic.h"
#include "../proc/process.h"
#include "../proc/ns.h"
#include "permission.h"
#include "../proc/smp.h"
#include "../syscall.h"
#include "../lib/spinlock.h"
#include "../tty/pty.h"
#include "bcache.h"
#include "dcache.h"
#include "devfs.h"
#include "devtree.h"
#include "fat32.h"
#include "exfat.h"
#include "ext2.h"
#include "krffs.h"
#include "../block/loop.h"
#include "krffsmount.h"
#include "lock.h"
#include "pathbuf.h"
#include "nsfs.h"
#include "overlay/overlay.h"
#include "procfs.h"
#include "synthfs.h"
#include "synthopt.h"
#include "sysfs.h"
#include "tmpfs.h"
#include "../ipc/mqueue.h"
#include "debugfs.h"
#include "../pstore/pstore.h"
#include "../mm/filecache.h"
#include "../timer.h"
#include "../mm/filemap.h"
#include "../mm/usercopy.h"
#include "../io/inotify.h"

#define VFS_S_IFMT       0170000u
#define VFS_S_IFDIR      0040000u
#define VFS_S_IFREG      0100000u
#define VFS_S_IFLNK      0120000u
#define VFS_IS_DIR(mode) (((mode) & VFS_S_IFMT) == VFS_S_IFDIR)

/*
 * The mounts, by number: an array of pointers that grows, each record
 * allocated from the heap when the mount is made and freed when it is
 * unmounted; a NULL slot is free. The first VFS_PERMANENT entries are made
 * at boot and last the life of the kernel, seen or not.
 *
 * The tree the mounts make changes under two locks, as Linux's does
 * (fs/namespace.c in 6.18). A change holds the tree lock (`vfs_tree_lock`),
 * Linux's `namespace_sem`, from the checks it rests on to its end, and whoever
 * holds it reads the table as it stands. `mount_table_lock`, Linux's
 * `mount_lock`, is a spinlock taken under it around each store of the array,
 * a slot, a record's `covered_path`, its `flags`, the namespaces that see it,
 * and a link of the hash's chains or of a list of children, so that a caller
 * that may not sleep reads those under it.
 *
 * A reader with neither lock is in a read section of RCU, as every thread is
 * while it does not sleep: an array, a record and a string it finds are freed
 * a grace period after they left the table. It sees each word as it was before
 * a change or after, and an answer it draws from more than one stands only
 * when the walk sequence says that nothing has moved (walkseq.h), or after
 * another look under the tree lock.
 */
static struct vfs_mount **mounts;
static int mount_slots;
static struct spinlock mount_table_lock = SPINLOCK_INIT;

static struct mutex tree_lock = {0,
                                 -1,
                                 0,
                                 {0}
#ifdef RACH2_LOCKDEP
                                 ,
                                 LOCKDEP_MAP_STATIC("mount_tree")
#endif
};
/* The records of KRFFS mounts, and whether who holds the tree lock took the big
 * lock with it. A node of KRFFS moves as the volume is written, and the records
 * that name it are brought up to date under the big lock (`vfs_repoint`), so
 * while there is such a record the tree lock takes the big lock too. Both under
 * the tree lock. */
static uint32_t krffs_mounts;
static int tree_big;

void vfs_tree_lock(void)
{
    mutex_lock(&tree_lock);
    if (krffs_mounts > 0) {
        bkl_enter();
        tree_big = 1;
    }
}

void vfs_tree_unlock(void)
{
    int big = tree_big;

    tree_big = 0;
    mutex_unlock(&tree_lock);
    if (big) {
        bkl_exit();
    }
}

uint32_t vfs_table_lock(void)
{
    return spin_lock_irqsave(&mount_table_lock);
}

void vfs_table_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&mount_table_lock, flags);
}

/** Whether the nodes of `type` move: of the KRFFS root and its volumes. */
static int type_moves(const struct vfs_type *type)
{
    return type && (type == &vfs_krffs_type || type == &vfs_krffs_volume_type);
}

/** Set the type of the record `m`, under the tree lock or at boot. */
static void mount_type_set(struct vfs_mount *m, const struct vfs_type *type)
{
    krffs_mounts += (uint32_t)type_moves(type) - (uint32_t)type_moves(m->type);
    m->type = type;
}

/** Whether a record of KRFFS is in the table, so that the tree lock takes the
 * big lock. The answer may be old once it is read. */
static int mounts_big(void)
{
    return *(const volatile uint32_t *)&krffs_mounts > 0;
}

/* The unmounts that wait for their mount's operations to drain and have not
 * yet found whether it stays (`unmount_mount`): a mount of theirs is
 * VFS_UNMOUNTING and may yet go back to VFS_ACTIVE. The making of a mount
 * namespace waits on the queue until there are none (`vfs_tree_settle`), and
 * sync(2), a removal of a file given to another volume and a power off until
 * the unmount of a mount they are to write has ended (`vfs_ending_wait`,
 * `vfs_unmounts_wait`): an unmount wakes it when it has found that out, when it
 * waits for operations again, and when its record leaves the table. Under the
 * tree lock; a zeroed queue needs no
 * init. A call that found a mount being made in the way of its own waits there
 * too, until that one has its place or is given up (`walk_again`). */
static uint32_t unmounts_draining;
static wait_queue_t unmounts_wq;

/* The `seq` of the last mount made; the permanent entries have their own
 * indexes. */
static uint32_t mount_seq = VFS_PERMANENT;

int vfs_mount_slots(void)
{
    int n = *(volatile int *)&mount_slots;

    k_barrier(); /* the array is read after its length, which grows after it */
    return n;
}

/** The record in slot `i`, below a number `vfs_mount_slots` gave, or NULL.
 * Under the tree lock or in a read section of RCU. */
static struct vfs_mount *mount_slot(int i)
{
    struct vfs_mount **at = rcu_dereference(struct vfs_mount *, mounts);

    return rcu_dereference(struct vfs_mount, at[i]);
}

/* The table's array with the head its free waits a grace period by. */
struct mount_array {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    struct vfs_mount *at[1];
};
#define MOUNT_ARRAY_AT offsetof(struct mount_array, at)

/** An array of `n` empty slots, or NULL when the heap has no room. */
static struct vfs_mount **mount_array_new(int n)
{
    struct mount_array *a = kzalloc(MOUNT_ARRAY_AT + sizeof(struct vfs_mount *) * (size_t)n);

    return a ? a->at : NULL;
}

/** Free an array a grace period after it was the table's. */
static void mount_array_free(struct rcu_head *head)
{
    kfree(head);
}

/** Make the array of eight slots, once: both root installers of the boot,
 * `vfs_init` and `vfs_init_root`, need it, and either can run first. Panics
 * when the heap has no room. */
static void mount_table_init(void)
{
    if (mounts) {
        return;
    }
    mount_slots = 8;
    mounts = mount_array_new(mount_slots);
    if (!mounts) {
        k_panic("vfs: no memory for the mount table");
    }
    dcache_init(kheap_region_pages());
    vfs_names_init();
}

const char vfs_text_none[] = "";
const char vfs_text_root[] = "/";

/* A record's string on the heap; the record has the address of `s`. Every
 * string `vfs_text_free` may meet is in one, since it finds `rcu` before it. */
struct vfs_text {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    char s[1];
};
#define VFS_TEXT_AT offsetof(struct vfs_text, s)

const char *vfs_text_join(const char *a, const char *b)
{
    uint32_t al = (uint32_t)k_strlen(a), bl;
    struct vfs_text *t;

    if (al && b[0] == '/' && b[1] == '\0') {
        b = "";
    }
    bl = (uint32_t)k_strlen(b);
    if (al + bl == 0 || (al + bl == 1 && (al ? a[0] : b[0]) == '/')) {
        return vfs_text_root;
    }
    if (al + bl >= VFS_COVERED_PATH_MAX) {
        return NULL;
    }
    t = kmalloc(VFS_TEXT_AT + al + bl + 1);
    if (!t) {
        return NULL;
    }
    k_memcpy(t->s, a, al);
    k_memcpy(t->s + al, b, bl + 1);
    return t->s;
}

const char *vfs_text_copy(const char *s)
{
    return s[0] == '\0' ? vfs_text_none : vfs_text_join("", s);
}

/** Free a string a grace period after no record has it. */
static void text_memory_free(struct rcu_head *head)
{
    kfree(head);
}

void vfs_text_free(const char *s)
{
    if (s && s != vfs_text_none && s != vfs_text_root) {
        call_rcu((struct rcu_head *)((uintptr_t)s - VFS_TEXT_AT), text_memory_free);
    }
}

/* The most of a path that a record of the log takes, two of which fit in
 * one with their counts (KLOG_RECORD_MAX). */
#define LOG_PATH_MAX 96

/** `path` for a record of the log: the whole of it, or the last names of one
 * over LOG_PATH_MAX bytes, then without the slash before them. */
static const char *log_path(const char *path)
{
    size_t len = k_strlen(path);
    const char *end = path + len, *p;

    if (len <= LOG_PATH_MAX) {
        return path;
    }
    for (p = end - LOG_PATH_MAX; p < end - 1; p++) {
        if (p[0] == '/') {
            return p + 1;
        }
    }
    return end - LOG_PATH_MAX;
}

/* The record in entry 0 of the table, the root's, for a reader that takes no
 * lock: the array moves as the table grows. Whatever changes entry 0 changes
 * this in the same hold of the lock; after the boot nothing does, and the
 * record stays for good. */
static struct vfs_mount *root_record;

/* The record of the tmpfs of memfd_create (`vfs_memfd_mount`), for the same
 * reader: set once at the boot. */
static struct vfs_mount *memfd_record;

/** Clear the record `m` of the mount numbered `id`, new from the heap or
 * whose strings are no one's. */
static void mount_clear(struct vfs_mount *m, uint32_t id)
{
    k_memset(m, 0, sizeof(*m));
    m->id = id;
    m->covered_path = vfs_text_none;
    m->source = vfs_text_none;
    m->bind_root = vfs_text_none;
    m->subtype = vfs_text_none;
}

/** Give the record `m` a line of visits for each processor online
 * (`struct vfs_visits`), when there is more than one. Without room in the
 * heap all share the record's own, which is slower and no less right. */
static void mount_visits_new(struct vfs_mount *m)
{
    uint32_t n = (uint32_t)smp_cpu_count(), line = sizeof(struct vfs_visits);

    m->visits_block = n > 1 ? kzalloc((n + 1) * line) : NULL;
    if (m->visits_block) {
        m->visits =
            (struct vfs_visits *)(((uintptr_t)m->visits_block + line - 1) & ~(uintptr_t)(line - 1));
        k_barrier(); /* a reader takes the number first (`mount_line`) */
        m->visit_lines = n;
    }
}

/** Free the record `m` with its visits. */
static void mount_record_free(struct vfs_mount *m)
{
    if (m) {
        kfree(m->visits_block);
    }
    kfree(m);
}

void vfs_cpus_started(void)
{
    int i;

    vfs_tree_lock();
    for (i = 0; i < mount_slots; i++) {
        if (mounts[i] && !mounts[i]->visits) {
            mount_visits_new(mounts[i]);
        }
    }
    vfs_tree_unlock();
}

/** Give back the string `*text` of a record, which has none from then on. */
static void text_drop(const char **text)
{
    const char *was = *text;

    rcu_assign_pointer(*text, vfs_text_none);
    vfs_text_free(was);
}

/** Give back the strings of the record `m`. */
static void mount_texts_free(struct vfs_mount *m)
{
    text_drop(&m->covered_path);
    text_drop(&m->source);
    text_drop(&m->bind_root);
    text_drop(&m->subtype);
}

/* The chains of the mounts that cover a node, by the pair of their parent and
 * that node (`vfs_mount_chain`), so that a walk finds the mount it enters
 * without a search of the table. A power of two. The chains and the lists of
 * children change under the tree lock and `mount_table_lock` both, so that
 * either keeps them. A walk reads both under RCU, as Linux's `__lookup_mnt`
 * reads a chain (fs/namespace.c:808), and checks the walk sequence, which every
 * change of either moves. */
#define MOUNT_HASH 1024u
static struct vfs_mount *mount_hash[MOUNT_HASH];

/** The head of the chain of the mounts covering `covered` on `parent`. */
static struct vfs_mount **mount_chain(const struct vfs_mount *parent, const void *covered)
{
    uint32_t h = (uint32_t)((uintptr_t)parent >> 4) * 2654435761u +
                 (uint32_t)((uintptr_t)covered >> 4) * 2246822519u;

    return &mount_hash[h >> 22];
}

struct vfs_mount *vfs_mount_chain(const struct vfs_mount *parent, const void *covered)
{
    return *mount_chain(parent, covered);
}

/** Take `m` off its chain of the hash, if it is on one. Under the tree lock
 * and the table's lock. Its own link stays as it was, for a walk on it. */
static void chain_off(struct vfs_mount *m)
{
    if (!m->hash_at) {
        return;
    }
    rcu_assign_pointer(*m->hash_at, m->hash_next);
    if (m->hash_next) {
        m->hash_next->hash_at = m->hash_at;
    }
    m->hash_at = NULL;
}

/** Take `m` off the list of children it is on, if it is on one. Under the tree
 * lock and the table's lock. Its own link stays as it was, for a walk on
 * it. */
static void list_off(struct vfs_mount *m)
{
    struct vfs_mount *on = m->listed_on;

    if (!on) {
        return;
    }
    if (m->sibling_prev) {
        rcu_assign_pointer(m->sibling_prev->sibling, m->sibling);
    } else {
        rcu_assign_pointer(on->children, m->sibling);
    }
    if (m->sibling) {
        m->sibling->sibling_prev = m->sibling_prev;
    } else {
        on->children_last = m->sibling_prev;
    }
    on->nameless -= !m->covered;
    m->sibling_prev = NULL;
    m->listed_on = NULL;
}

/** Take `m` off its chain of the hash, if it is on one. Under the tree
 * lock. */
static void mount_unhash(struct vfs_mount *m)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);

    chain_off(m);
    spin_unlock_irqrestore(&mount_table_lock, flags);
}

/** Take `m` off the list of children it is on, if it is on one. Under the
 * tree lock. */
static void mount_unlist(struct vfs_mount *m)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);

    list_off(m);
    spin_unlock_irqrestore(&mount_table_lock, flags);
}

/** Put `m` on `parent`, or on none, over the node `covered`, or none: last on
 * the parent's list of children when it was not on it already, and on the
 * chain of the pair in the hash. Under the tree lock; the links change under
 * the table's lock too. A move of a mount must change the walk sequence, since
 * a walk can see the empty hash bucket between the removal and the
 * insertion. */
static void mount_attach(struct vfs_mount *m, struct vfs_mount *parent, void *covered)
{
    struct vfs_mount **chain;
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);

    chain_off(m);
    if (m->listed_on != parent || !m->covered != !covered) {
        list_off(m);
    }
    m->parent = parent;
    m->covered = covered;
    if (parent && m->listed_on != parent) {
        m->sibling = NULL;
        m->sibling_prev = parent->children_last;
        if (parent->children_last) {
            rcu_assign_pointer(parent->children_last->sibling, m);
        } else {
            rcu_assign_pointer(parent->children, m);
        }
        parent->children_last = m;
        parent->nameless += !covered;
        m->listed_on = parent;
    }
    if (parent && covered) {
        chain = mount_chain(parent, covered);
        m->hash_next = *chain;
        if (*chain) {
            (*chain)->hash_at = &m->hash_next;
        }
        rcu_assign_pointer(*chain, m);
        m->hash_at = chain;
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
}

/** The record in slot `idx`, allocated if the slot is empty; NULL when the
 * heap has no room. Under the tree lock or at boot. */
static struct vfs_mount *mount_record(int idx)
{
    struct vfs_mount *m;
    uint32_t flags;

    if (!mounts[idx]) {
        m = kmalloc(sizeof(struct vfs_mount));
        if (!m) {
            return NULL;
        }
        mount_clear(m, (uint32_t)idx + 1);
        mount_visits_new(m);
        flags = spin_lock_irqsave(&mount_table_lock);
        rcu_assign_pointer(mounts[idx], m);
        root_record = idx == 0 ? m : root_record;
        spin_unlock_irqrestore(&mount_table_lock, flags);
    }
    return mounts[idx];
}

/** The first free slot past the permanent ones, the array grown by doubling
 * when every slot is taken, with a record in it; -1 when the heap has no
 * room. Under the tree lock. */
static int mount_new_slot(void)
{
    struct vfs_mount **grown, **old = mounts;
    int i, had = mount_slots;
    uint32_t flags;

    for (i = VFS_PERMANENT; i < had; i++) {
        if (!mounts[i]) {
            return mount_record(i) ? i : -1;
        }
    }
    grown = mount_array_new(had * 2);
    if (!grown) {
        return -1;
    }
    k_memcpy(grown, old, sizeof(*grown) * (size_t)had);
    flags = spin_lock_irqsave(&mount_table_lock);
    rcu_assign_pointer(mounts, grown);
    k_barrier();
    *(volatile int *)&mount_slots = had * 2; /* after the array itself */
    spin_unlock_irqrestore(&mount_table_lock, flags);
    call_rcu((struct rcu_head *)(void *)((char *)old - MOUNT_ARRAY_AT), mount_array_free);
    return mount_record(had) ? had : -1;
}

static void ino_errs_free(struct vfs_mount *m);

/** Free a mount's record a grace period after it left the table. */
static void mount_memory_free(struct rcu_head *head)
{
    mount_record_free((struct vfs_mount *)(void *)head);
}

/** Free the record `m` of a mount placed by mount(2), and empty its slot; a
 * record outside those slots is marked VFS_FREE instead. The record goes a
 * grace period later, since a walk that found it in the hash may still read
 * it, as Linux frees a mount by `call_rcu` (fs/namespace.c:1337). No walk is to
 * go again for it, since the mount left every view before or was never active,
 * unless mounts are still on it. Under the tree lock. */
static void mount_release(struct vfs_mount *m)
{
    uint32_t flags;
    int i;

    if (m->children) {
        vfs_mounts_changed();
    }
    vfs_mount_leave(m, 0);
    vfs_mount_view_free(m);
    ino_errs_free(m);
    mount_unhash(m);
    mount_unlist(m);
    while (m->children) {
        mount_unlist(m->children);
    }
    for (i = VFS_PERMANENT; i < mount_slots; i++) {
        if (mounts[i] == m) {
            flags = spin_lock_irqsave(&mount_table_lock);
            mounts[i] = NULL;
            spin_unlock_irqrestore(&mount_table_lock, flags);
            krffs_mounts -= (uint32_t)type_moves(m->type);
            wq_wake_all(&unmounts_wq);
            mount_texts_free(m);
            call_rcu(&m->rcu, mount_memory_free);
            return;
        }
    }
    m->state = VFS_FREE;
    mount_texts_free(m);
}

struct vfs_mount *vfs_mount_at(int idx)
{
    struct vfs_mount *m = idx < 0 || idx >= vfs_mount_slots() ? NULL : mount_slot(idx);

    return m && m->state != VFS_FREE ? m : NULL;
}

/** The mount whose file system `m` shows, as `vfs_mount_base` gives it, for
 * the callers that change it. */
static struct vfs_mount *mount_base(struct vfs_mount *m)
{
    struct vfs_mount *of = rcu_dereference(struct vfs_mount, m->bind_of);

    return of ? of : m;
}

void vfs_type_visit(const struct vfs_type *type, void (*visit)(struct vfs_mount *mnt, void *arg),
                    void *arg)
{
    struct vfs_mount *m;
    uint32_t flags;
    int i, more = 1;

    for (i = 0; more; i++) {
        rcu_read_lock();
        flags = spin_lock_irqsave(&mount_table_lock);
        more = i < mount_slots;
        m = more ? mounts[i] : NULL;
        spin_unlock_irqrestore(&mount_table_lock, flags);
        if (m && m->state != VFS_FREE && m->type == type && mount_base(m) == m) {
            visit(m, arg);
        }
        rcu_read_unlock();
    }
}

int vfs_mount_index(const struct vfs_mount *m)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);
    int i, at = -1;

    for (i = 0; m && i < mount_slots && at < 0; i++) {
        if (mounts[i] == m && m->state != VFS_FREE) {
            at = i;
        }
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
    return at;
}

/* Read with no lock, by the unlocked close among others, from a word of its
 * own and not from the table, which a mount may grow and free meanwhile. The
 * record is permanent. */
struct vfs_mount *vfs_root_mount(void)
{
    return rcu_dereference(struct vfs_mount, root_record);
}

int vfs_mount_gone(const struct vfs_mount *mnt)
{
    block_device_t *dev = rcu_dereference(block_device_t, mnt->dev);

    return dev && ((dev->flags | block_flags(dev)) & BLOCK_GONE);
}

void vfs_mount_place_set(struct vfs_mount *m, const char *path)
{
    const char *was = m->covered_path;
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);

    m->covered_path = path;
    spin_unlock_irqrestore(&mount_table_lock, flags);
    vfs_text_free(was);
}

const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    const struct vfs_mount *of = rcu_dereference(struct vfs_mount, m->bind_of);

    return of ? of : m;
}

int vfs_attrs_unlocked(const struct vfs_mount *m)
{
    const struct vfs_type *t = vfs_mount_base(m)->type;

    return t->reads_unlocked || t->ops->lookup_rcu != NULL;
}

void vfs_mount_watches(const struct vfs_mount *m, int delta)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);
    int i;

    for (i = 0; i < mount_slots; i++) {
        if (mounts[i] == m) {
            mounts[i]->inotify_watched += delta;
            break;
        }
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
}

/* A base mount stores the superblock flags together with the mount flags,
 * except for its own read-only bit, which it keeps in mnt_rdonly. */
#define VFS_MS_MOUNT                                                                     \
    (VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC | VFS_MS_NOATIME | VFS_MS_NODIRATIME | \
     VFS_MS_RELATIME | VFS_MS_NOSYMFOLLOW)
#define VFS_MS_SUPER (VFS_MS_RDONLY | VFS_MS_SYNCHRONOUS | VFS_MS_DIRSYNC)
#define VFS_MS_KNOWN (VFS_MS_MOUNT | VFS_MS_SUPER | VFS_MS_SILENT)

uint32_t vfs_mount_flags(const struct vfs_mount *m)
{
    if (m->bind_of) {
        return m->flags & (VFS_MS_MOUNT | VFS_MS_RDONLY);
    }
    return (m->flags & VFS_MS_MOUNT) | (m->mnt_rdonly ? VFS_MS_RDONLY : 0);
}

int vfs_sb_rdonly(const struct vfs_mount *m)
{
    return (vfs_mount_base(m)->flags & VFS_MS_RDONLY) != 0;
}

int vfs_mount_rdonly(const struct vfs_mount *m)
{
    return (vfs_mount_flags(m) & VFS_MS_RDONLY) || vfs_sb_rdonly(m);
}

/** Whether a write through `mnt` is refused for a read-only mount
 * (`vfs_mount_rdonly`). */
static int mount_rdonly(struct vfs_mount *mnt)
{
    return vfs_mount_rdonly(mnt);
}

/* Reference and transient counts. */

/** Whether the names and the attributes of the nodes of `mnt` need the big
 * lock: of KRFFS alone, whose nodes move under it and count no holds. Every
 * other type counts its nodes' holds with no lock or one of its own. */
static int nodes_big(const struct vfs_mount *mnt)
{
    return type_moves(mnt->type);
}

/** Take the big lock when the nodes of `mnt` need it (`nodes_big`) and the
 * caller does not hold it: 1 when this took it, for `node_unlock`. */
static int node_lock(const struct vfs_mount *mnt)
{
    int big = nodes_big(mnt) && !bkl_held();

    if (big) {
        bkl_enter();
    }
    return big;
}

/** Give back what `node_lock` took. */
static void node_unlock(int big)
{
    if (big) {
        bkl_exit();
    }
}

/** One more hold on `node`, which something holds, on a type that counts
 * holds. Does not sleep. */
static void node_hold(struct vfs_mount *mnt, void *node)
{
    if (mnt->type->ops->hold) {
        mnt->type->ops->hold(mount_base(mnt), node);
    }
}

/** Put a node a lookup returned, on a type that counts holds. */
static void node_put(struct vfs_mount *mnt, void *node)
{
    if (mnt->type->ops->put) {
        mnt->type->ops->put(mount_base(mnt), node);
    }
}

void vfs_desc_hold(const struct vfs_ref *r)
{
    if (r->mnt) {
        node_hold(r->mnt, r->node);
        vfs_mount_get(r->mnt);
    }
}

void vfs_ref_hold(const struct vfs_ref *r)
{
    node_hold(r->mnt, r->node);
}

void vfs_ref_put(struct vfs_ref *r)
{
    if (r->mnt) {
        node_put(r->mnt, r->node);
    }
    r->mnt = 0;
    r->node = 0;
}

void vfs_mounts_changed(void)
{
    vfs_seq_begin();
    vfs_seq_end();
}

/** Set the state of the mount `m` in one atomic step, a full barrier, and then,
 * for a mount that some namespace sees, move the walk sequence, so that a walk
 * that read the old state starts again. No walk comes to a mount that has left
 * every view, and one that was on it then goes again for that. */
static void mount_state_set(struct vfs_mount *m, int state)
{
    arch_atomic_xchg((volatile unsigned int *)(void *)&m->state, (unsigned int)state);
    if (!vfs_mount_unseen(m)) {
        vfs_mounts_changed();
    }
}

void vfs_replay(int magic, struct vfs_mount *xdev, const struct vfs_found *found)
{
    current_proc->walk_replay = VFS_REPLAY_ON | (magic ? VFS_REPLAY_MAGIC : 0u);
    current_proc->walk_replay_mnt = xdev;
    current_proc->walk_replay_found = found;
}

int vfs_replay_end(void)
{
    int tripped = (current_proc->walk_replay & VFS_REPLAY_TRIPPED) != 0;

    current_proc->walk_replay = 0;
    current_proc->walk_replay_mnt = NULL;
    current_proc->walk_replay_found = NULL;
    return tripped;
}

/**
 * Add `delta` to the mount count at `count` in one atomic step and return
 * the new value. The counts of a mount change so, since a call on a
 * descriptor whose operations run without the big lock (`file_ops_lock`)
 * may take or give one beside a caller that holds it.
 */
static uint32_t mount_count_add(uint32_t *count, int delta)
{
    volatile unsigned int *p = (volatile unsigned int *)count;
    unsigned int old;

    do {
        old = *p;
    } while (arch_atomic_cmpxchg(p, old, old + (unsigned int)delta) != old);
    return old + (unsigned int)delta;
}

/** Whether an operation may still enter `mnt`, which is not active: its
 * unmount waits for the operations on it, and has done so for less than a
 * second, so that new work does not hold an unmount up for ever. The unmount
 * takes `draining` back in one atomic step before it looks whether the last
 * operation has left (`unmount_drained`), and the caller has counted its own
 * before it reads the word here, so either this finds it gone or the unmount
 * finds the operation and waits on. */
static int enter_draining(const struct vfs_mount *mnt)
{
    return *(const volatile unsigned int *)&mnt->draining != 0 &&
           (uint32_t)kernel_ticks - *(const volatile uint32_t *)&mnt->drain_since < TICK_HZ;
}

/** The visits of `mnt` that this processor counts on. A caller that moves
 * to another processor before it counts is still right: each count changes
 * in one atomic step, and only the sums are read. */
static struct vfs_visits *mount_line(struct vfs_mount *mnt)
{
    uint32_t cpu = arch_cpu_id();

    if (cpu < *(volatile uint32_t *)&mnt->visit_lines) {
        k_barrier();
        return &mnt->visits[cpu];
    }
    return &mnt->visits_shared;
}

/** Count an operation on `mnt` whatever its state, for a caller with the
 * tree lock and `vfs_enter`; the atomic step is a full barrier. The thread that
 * begins it ends it (`vfs_leave`), and counts it among its own. */
static void mount_visit(struct vfs_mount *mnt)
{
    if (current_proc) {
        current_proc->mount_ops++;
    }
    mount_count_add(&mount_line(mnt)->entered, 1);
}

/** The sum over every processor of one count of `mnt`, the word at the offset
 * `at` of `struct vfs_visits`. */
static uint32_t lines_sum(const struct vfs_mount *mnt, size_t at)
{
    const struct vfs_visits *v = &mnt->visits_shared;
    uint32_t i, sum = 0;

    for (i = 0;; v = &mnt->visits[i++]) {
        sum += *(const volatile uint32_t *)(const void *)((const char *)v + at);
        if (i == mnt->visit_lines) {
            return sum;
        }
    }
}

/**
 * How many of what the count at `began` counts on `mnt` have not ended, by the
 * count at `ended`. The ends are read before the beginnings, as Linux's SRCU
 * reads its unlocks before its locks (`srcu_readers_active_idx_check`,
 * kernel/rcu/srcutree.c): each whose end was read had begun by then, so its
 * beginning is read too, and the difference is never less than what was there
 * between the two readings. Below 0 the kernel stops with `wrong`.
 */
static uint32_t lines_open(const struct vfs_mount *mnt, size_t began, size_t ended,
                           const char *wrong)
{
    uint32_t over = lines_sum(mnt, ended), open;

    k_barrier();
    open = lines_sum(mnt, began) - over;
    if ((int32_t)open < 0) {
        k_panic(wrong);
    }
    return open;
}

uint32_t vfs_mount_visits(const struct vfs_mount *mnt)
{
    return lines_open(mnt, offsetof(struct vfs_visits, entered), offsetof(struct vfs_visits, left),
                      "vfs: an operation left a mount it never entered");
}

uint32_t vfs_mount_refs(const struct vfs_mount *mnt)
{
    return lines_open(mnt, offsetof(struct vfs_visits, taken), offsetof(struct vfs_visits, given),
                      "vfs: a mount's last reference was put twice");
}

void vfs_mount_get(struct vfs_mount *mnt)
{
    mount_count_add(&mount_line(mnt)->taken, 1);
}

/**
 * The put is counted before the namespaces that see the mount are, and both
 * under RCU, since an unmount or another closer's reap may free the record as
 * soon as nothing holds it. The atomic step is a full barrier, and so is the
 * end of the change that takes the last namespace off a mount
 * (`vfs_mount_unsee`), after which its maker looks for mounts to reap: either
 * this finds the mount unseen, or that finds nothing holding it. A mount that
 * a namespace sees is not summed, as Linux's `mntput_no_expire` does not
 * (fs/namespace.c:1405-1430). One with mounts on it is left to the caller's
 * look under the tree lock, since those may not keep it (`mount_loose`).
 */
int vfs_mount_put(struct vfs_mount *mnt)
{
    int last;

    rcu_read_lock();
    mount_count_add(&mount_line(mnt)->given, 1);
    last = vfs_mount_unseen(mnt) &&
           (*(struct vfs_mount *const volatile *)&mnt->children || vfs_mount_refs(mnt) == 0);
    rcu_read_unlock();
    return last;
}

/**
 * The visit is counted before the state is read, and the unmount stores its
 * state with a full barrier before it reads the visits (`unmount_mount`), so
 * either this sees the unmount and leaves, or the unmount sees the visit
 * and waits, as Linux's `__legitimize_mnt` pairs with `mnt_make_shortterm`.
 * A mount whose unmount is not decided is entered too (`enter_draining`),
 * since an error there would name a mount that may stay or a directory that
 * may come back into view, and Linux's walk finds one of the two. A copy that
 * an unmount of another mount may take along is refused only while that
 * decides (`shut`).
 */
int vfs_enter(struct vfs_mount *mnt)
{
    mount_visit(mnt);
    if ((*(volatile int *)&mnt->state != VFS_ACTIVE && !enter_draining(mnt)) ||
        *(volatile unsigned int *)&mnt->shut != 0) {
        vfs_leave(mnt);
        return -EBUSY;
    }
    return 0;
}

/** An unmount decides in one hold of the tree lock, in which it lets nobody
 * enter, and finds the caller's hold there. Under that lock the mount is
 * therefore active again, or still waits for its operations. */
int vfs_enter_held(struct vfs_mount *mnt)
{
    int rc = vfs_enter(mnt);

    if (rc != 0) {
        vfs_tree_lock();
        rc = vfs_enter(mnt);
        vfs_tree_unlock();
    }
    return rc;
}

/** Whether `mnt`, which the caller found and could not enter, may be entered
 * now that no unmount is deciding: it stays, or its unmount waits for the
 * operations on it. The caller need not hold it, since the record is read only
 * once the table still has it (`vfs_mount_index`), and then finds it anew. May
 * sleep. */
static int enter_again(const struct vfs_mount *mnt)
{
    int again;

    vfs_tree_lock();
    again = vfs_mount_index(mnt) >= 0 && (mnt->state == VFS_ACTIVE || enter_draining(mnt));
    vfs_tree_unlock();
    return again;
}

/** `mount_visit` for the kernel's own work, which `vfs_leave_own` ends. */
static void mount_visit_own(struct vfs_mount *mnt)
{
    mount_count_add(&mnt->own_visits, 1);
    mount_visit(mnt);
}

int vfs_enter_own(struct vfs_mount *mnt)
{
    int rc;

    mount_count_add(&mnt->own_visits, 1);
    rc = vfs_enter(mnt);
    if (rc != 0) {
        mount_count_add(&mnt->own_visits, -1);
    }
    return rc;
}

/** The visit is counted before the state is read, as in `vfs_enter`, and before
 * `draining`, which the unmount takes back in one atomic step before it reads
 * the visits (`unmount_drained`): either this finds that word gone, or the
 * unmount finds the visit and waits for it. The unmount thus writes nothing
 * and decides nothing before the caller has left, however long it has waited
 * already. */
int vfs_enter_sync(struct vfs_mount *mnt, struct vfs_ending *end)
{
    int state;

    mount_visit_own(mnt);
    state = *(const volatile int *)&mnt->state;
    if (state == VFS_ACTIVE ||
        (state == VFS_UNMOUNTING && *(const volatile int *)&mnt->draining != 0)) {
        return 0;
    }
    vfs_leave_own(mnt);
    end->mnt = state == VFS_UNMOUNTING ? mnt : NULL;
    end->slot = vfs_mount_index(mnt);
    return -EBUSY;
}

/** The count in `own_visits` is taken before the visit and given back after it,
 * in a read section of RCU, which keeps the record of a mount that ends at the
 * leave. */
void vfs_leave_own(struct vfs_mount *mnt)
{
    rcu_read_lock();
    vfs_leave(mnt);
    mount_count_add(&mnt->own_visits, -1);
    rcu_read_unlock();
}

/** Whether an operation of a program is on `m`, one that is not the kernel's
 * own, and lasts. One of the kernel's that comes or goes meanwhile is in one of
 * the two readings of `own_visits`, and two of them in turn, which one look may
 * take for a program's, do not deceive three looks. */
static int mount_worked(const struct vfs_mount *m)
{
    const volatile uint32_t *own = &m->own_visits;
    uint32_t before, visits, looks;

    for (looks = 0; looks < 3; looks++) {
        before = *own;
        k_barrier();
        visits = vfs_mount_visits(m);
        k_barrier();
        if (visits <= before || visits <= *own) {
            return 0;
        }
    }
    return 1;
}

/** The wait condition for an unmount that lets nobody enter: the mount of the
 * `struct vfs_ending` at `arg` has left its slot, is active again, or waits
 * for operations again; or the thread is to end. */
static int mount_ended(void *arg)
{
    const struct vfs_ending *e = arg;
    const struct vfs_mount *m;
    int over;

    rcu_read_lock();
    m = e->slot < 0 ? NULL : mount_slot(e->slot);
    over = m != e->mnt || *(const volatile int *)&m->state != VFS_UNMOUNTING ||
           *(const volatile int *)&m->draining != 0;
    rcu_read_unlock();
    return over || signal_kill_pending();
}

int vfs_ending_wait(struct vfs_ending *end)
{
    wq_wait_event_killable(&unmounts_wq, mount_ended, end, "vfs_ending_wait");
    return signal_kill_pending() ? -EINTR : 0;
}

/** The wait condition of `vfs_unmounts_wait`: the tick at `arg` has come, or no
 * mount of a disk is being unmounted. */
static int unmounts_over(void *arg)
{
    int i, n, busy = 0;

    if (kernel_ticks >= *(const uint64_t *)arg) {
        return 1;
    }
    rcu_read_lock();
    n = vfs_mount_slots();
    for (i = VFS_PERMANENT; i < n && !busy; i++) {
        const struct vfs_mount *m = mount_slot(i);

        busy = m && m->dev && !m->bind_of && *(const volatile int *)&m->state == VFS_UNMOUNTING;
    }
    rcu_read_unlock();
    return !busy;
}

int vfs_unmounts_wait(uint64_t deadline)
{
    if (!current_proc) {
        return 0;
    }
    current_proc->wakeup_tick = deadline;
    (void)wq_wait_event_nointr(&unmounts_wq, unmounts_over, &deadline);
    current_proc->wakeup_tick = 0;
    return kernel_ticks < deadline;
}

/* The threads that wait for the operations on a mount to end, and the queue
 * they wait on. The count in slot 0 is of those that wait for any mount, each
 * for a second at most (`reap_waiting`), and the others of those that wait for
 * one mount (`unmount_drained`, `volume_settle`), by its number (`drain_slot`),
 * so that an unmount that waits for a server that is gone is not woken by each
 * operation on the other mounts. They are not in the record, since the unmount
 * may free it as soon as the last operation has left. A zeroed queue needs no
 * init. */
#define DRAIN_SLOTS 64u
static uint32_t drain_waiters[DRAIN_SLOTS];
static wait_queue_t drain_wq;

/** The slot of `drain_waiters` for the waits for `mnt`. */
static uint32_t drain_slot(const struct vfs_mount *mnt)
{
    return 1 + mnt->id % (DRAIN_SLOTS - 1);
}

/** A waiter counts itself with a full barrier before it reads the visits,
 * and this counts the end with one before it reads the waiters, so either
 * the waiter sees the end or this sees the waiter. Whether it was the last
 * only the waiter finds out, which sums the visits. */
void vfs_leave(struct vfs_mount *mnt)
{
    const volatile uint32_t *waiters = drain_waiters;
    uint32_t slot = drain_slot(mnt);

    if (current_proc) {
        current_proc->mount_ops--;
    }
    mount_count_add(&mount_line(mnt)->left, 1);
    if (waiters[slot] != 0 || waiters[0] != 0) {
        wq_wake_all(&drain_wq);
    }
}

/* The namespace lock. */

/* The records of the mounts' namespace locks (sleeplock.h): an overlay's, which
 * is taken before those of its layers and is a layer of none, and any
 * other's. */
static struct sleep_lock_record overlay_lock_record = SLEEP_LOCK_RECORD("overlay mount");
static struct sleep_lock_record mount_lock_record = SLEEP_LOCK_RECORD("mount");

/** Make the namespace and rename locks of `m`, whose type is set, free ones. */
static void mount_lock_init(struct vfs_mount *m)
{
    int overlay = m->type == &vfs_overlay_type;

    sleep_lock_init(&m->ns, overlay ? &overlay_lock_record : &mount_lock_record, SLEEP_LOCK_NS);
    rwsem_init(&m->name_walk, "name_walk");
    vfs_rename_lock_init(m);
}

int vfs_ns_held_by_caller(void)
{
    int i;

    if (current_proc) {
        return current_proc->file_locks > 0 || current_proc->ns_locks > 0;
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);

        if (m && sleep_lock_held(&m->ns)) {
            return 1;
        }
    }
    return 0;
}

int vfs_ns_held_other(const struct vfs_mount *mnt)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    int i;

    if (current_proc) {
        return current_proc->file_locks > 0 || current_proc->ns_locks > 1 ||
               (current_proc->ns_locks == 1 && !sleep_lock_held(&base->ns));
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);

        if (m && m != base && sleep_lock_held(&m->ns)) {
            return 1;
        }
    }
    return 0;
}

/** A bind's lock is its base's (`mount_base`); the lock itself is
 * sleeplock.h's. */
void vfs_ns_lock(struct vfs_mount *mnt)
{
    struct sleep_lock *ns = &mount_base(mnt)->ns;

    if (vfs_served(mnt)) {
        (void)sleep_lock_take_killable(ns);
    } else {
        sleep_lock_take(ns);
    }
}

void vfs_ns_unlock(struct vfs_mount *mnt)
{
    struct sleep_lock *ns = &mount_base(mnt)->ns;

    if (!vfs_served(mnt) || sleep_lock_held(ns)) {
        sleep_lock_give(ns);
    }
}

/* The permission the resolver checks. */

/** Read only the mode, the owner IDs and the flags the walk and a change of a
 * name use, or return getattr's error. The caller holds the node. */
static int walk_attrs(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    const struct vfs_ops *ops = mnt->type->ops;

    if (ops->walk_attrs) {
        ops->walk_attrs(node, st);
        return 0;
    }
    return ops->getattr(mount_base(mnt), node, st);
}

/**
 * Whether the caller may search the directory `node` of `mnt`: 0, -EACCES,
 * -ENOTDIR for a node that is not a directory, or the error of `getattr`.
 *
 * The rule is `vfs_may_access`'s over the attributes the type reports: one
 * identity class is chosen, or the node's POSIX ACL judges, then the DAC
 * capabilities are checked for an inode whose IDs are mapped. The ids are the
 * file-system ones (`cred_fsuid`, `cred_fsgid`); `use_real` judges by the
 * real ids, for access(2). A node of a type without `getattr` is
 * searchable, and so is every directory to the kernel when no process
 * runs. With `mode` given, record the directory mode used for the check.
 * `want` is 1, with VFS_MAY_NOT_BLOCK for a caller that may not sleep, for
 * whom an ACL that must be read is -ECHILD, and so is every directory of a
 * file system that a program serves, whose attributes are asked of it once
 * the time it gave for them is over.
 */
static int may_search_as(struct vfs_mount *mnt, void *node, int want, int use_real, uint32_t *mode)
{
    const struct vpath *vp = mnt->type->ops->lookup_rest ? vfs_synth_vpath(mnt, node) : NULL;
    struct vfs_stat st;
    int rc;

    if (vp && synth_dir_of_proc(vp->kind)) {
        struct vfs_ref ref;
        const struct synth_owner *own;
        ref.mnt = mnt;
        ref.node = node;
        own = vfs_proc_dir_owner(&ref);
        if (own)
            return proc_held_dir_permission(vp, own, 1, use_real);
    }
    if (vp && (vp->kind == VNODE_PROC_FD_DIR || vp->kind == VNODE_PROC_FDINFO_DIR)) {
        return procfs_fd_dir_access(vp->kind, procfs_resolve_id(vp), 1, use_real);
    }
    if (!mnt->type->ops->getattr) {
        return 0;
    }
    if (!vfs_served(mnt)) {
        rc = walk_attrs(mnt, node, &st);
    } else if (want & VFS_MAY_NOT_BLOCK) {
        rc = -ECHILD;
    } else {
        rc = mnt->type->ops->getattr(mount_base(mnt), node, &st);
    }
    if (rc != 0) {
        return rc;
    }
    if (!VFS_IS_DIR(st.mode)) {
        return -ENOTDIR;
    }
    if (mode) {
        *mode = st.mode;
    }
    if (!current_proc) {
        return 0;
    }
    return vfs_may_access(mnt, node, &st, want, use_real);
}

/** `may_search_as` for a caller that may sleep. */
static int may_search(struct vfs_mount *mnt, void *node, int use_real, uint32_t *mode)
{
    return may_search_as(mnt, node, 1, use_real, mode);
}

int vfs_may_access(struct vfs_mount *mnt, void *node, const struct vfs_stat *st, int want,
                   int use_real)
{
    process_t *p = current_proc;
    uint32_t uid = use_real ? p->cred->ruid : cred_fsuid(p->cred);
    int lazy = want & VFS_MAY_NOT_BLOCK;
    int rc;

    want &= ~VFS_MAY_NOT_BLOCK;
    if (mount_base(mnt)->permission) {
        return mount_base(mnt)->permission(mount_base(mnt), node, want, use_real);
    }
    if (uid != st->uid && (st->mode & 0070u) && mount_base(mnt)->sb_posixacl &&
        mnt->type->ops->check_acl) {
        rc = mnt->type->ops->check_acl(mount_base(mnt), node, want | lazy, use_real);
        if (rc == -EACCES)
            return inode_dac_override(st->uid, st->gid, st->mode, (uint32_t)want, use_real)
                       ? 0
                       : -EACCES;
        if (rc != -EAGAIN)
            return rc;
    }
    return inode_may_access(st->uid, st->gid, st->mode, (uint32_t)want, use_real) ? 0 : -EACCES;
}

/* The protections of /proc/sys/fs, at the values Debian and Ubuntu set at
 * boot; Linux's own are 0 (fs/namei.c:1042-1045). */
int vfs_protected_hardlinks = 1;
int vfs_protected_symlinks = 1;
int vfs_protected_fifos = 1;
int vfs_protected_regular = 2;

/**
 * Whether the walk may follow the symbolic link of attributes `lst`, the
 * last name of a path, found in the directory `dir` of `mnt`, as Linux's
 * may_follow_link (fs/namei.c:1112-1140): 0, or -EACCES under
 * fs.protected_symlinks for a link in a sticky directory that others may
 * write, owned by neither the follower nor the directory's owner. Root is
 * refused too, since the rule guards it against a link another user plants
 * in /tmp. The follower is the file-system uid, or the real uid with
 * `use_real`, for access(2).
 */
static int may_follow_link(struct vfs_mount *mnt, void *dir, const struct vfs_stat *lst,
                           int use_real)
{
    struct vfs_stat dst;
    uint32_t uid;
    int rc;

    if (!vfs_protected_symlinks || !current_proc) {
        return 0;
    }
    uid = use_real ? current_proc->cred->ruid : current_fsuid();
    if (lst->uid == uid) {
        return 0;
    }
    rc = walk_attrs(mnt, dir, &dst);
    if (rc != 0) {
        return rc;
    }
    if ((dst.mode & 01002u) != 01002u || dst.uid == lst->uid) {
        return 0;
    }
    return -EACCES;
}

/* The resolver. */

/**
 * Whether a walk on the parent of the mount `m` crosses or enters `m`: when
 * the caller's mount namespace sees `m`, and on a parent it does not see,
 * which a walk from a descriptor or a working directory on another
 * namespace's mount stands on (`path_buf_set_dir`), when `m` is seen by the
 * namespaces that see its parent, the tree that parent is in, as Linux's
 * walk follows the mounts attached to the one it is on. A caller without the
 * tree lock or the mount table's is in a read section of RCU, and checks the
 * places' sequence, which each change of a view moves, before it uses the
 * answer.
 */
static int mount_in_view(const struct vfs_mount *m)
{
    const struct vfs_mount *parent;

    if (vfs_mount_seen(m)) {
        return 1;
    }
    parent = rcu_dereference(const struct vfs_mount, m->parent);
    return parent && !vfs_mount_seen(parent) && idset_same(&m->ns_seen, &parent->ns_seen);
}

/**
 * The mount whose root replaces `node` when the walk arrives at it: a child
 * of `mnt` covering that node in the walk's view (`mount_in_view`). A
 * mount being made is not, so that a walk finds the covered directory until
 * the mount is made whole and becomes active, in one change of what paths
 * name (`mount_state_set`), as a Linux mount is attached only once its
 * super block is filled. A mount being unmounted is returned, which the
 * walk enters while the unmount is not decided (`vfs_enter`); once it is,
 * the mount is active again or out of view. A nameless mount covers no node;
 * it is entered by name instead (`mount_named_at`).
 */
static struct vfs_mount *mount_covering(struct vfs_mount *mnt, void *node)
{
    struct vfs_mount *m;

    for (m = node ? *mount_chain(mnt, node) : NULL; m; m = m->hash_next) {
        if (m->state != VFS_FREE && m->state != VFS_MOUNTING && m->parent == mnt &&
            m->covered == node && mount_in_view(m)) {
            return m;
        }
    }
    return 0;
}

/** Whether the strings `a` and `b` are equal. */
static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Whether `path` is below the directory whose path is `dir[0..len)`. */
static int path_under(const char *path, const char *dir, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (path[i] != dir[i]) {
            return 0;
        }
    }
    return path[len] == '/';
}

/** The last component of a mount's recorded path: for a nameless mount, the
 * name it is entered by from its parent's root directory. */
static const char *path_last(const char *path)
{
    const char *last = path;

    for (; *path; path++) {
        if (*path == '/') {
            last = path + 1;
        }
    }
    return last;
}

/**
 * The name a nameless mount is entered by from its parent's root directory:
 * its recorded path below its parent's, such as "shm" for /dev/shm, or
 * "kernel/debug", of more than one name, for /sys/kernel/debug inside /sys;
 * the last component of its path when that is not below its parent's, or its
 * parent has ended. A caller without the big lock is where `mount_in_view`
 * says.
 */
static const char *mount_entry_name(const struct vfs_mount *m)
{
    const struct vfs_mount *parent = rcu_dereference(const struct vfs_mount, m->parent);
    const char *above = parent ? rcu_dereference(const char, parent->covered_path) : "/";
    const char *path = rcu_dereference(const char, m->covered_path);
    uint32_t pl = above[0] == '/' && above[1] == '\0' ? 0 : (uint32_t)k_strlen(above);

    return parent && path_under(path, above, pl) && path[pl + 1] != '\0' ? path + pl + 1
                                                                         : path_last(path);
}

/** Whether a nameless mount's entry name has more than one name in it. */
static int mount_deep(const struct vfs_mount *m)
{
    const char *c;

    for (c = mount_entry_name(m); *c; c++) {
        if (*c == '/') {
            return 1;
        }
    }
    return 0;
}

/** The nameless mount, active or with an unmount that is not decided
 * (`vfs_enter`), of those in the walk's view (`mount_in_view`), entered by
 * the name comp[0..len) from the root directory of `mnt`, as /dev, /proc
 * and /sys are from the root's and /dev/shm and /dev/mqueue from /dev's, or
 * by the names comp[0..len) when `len` spans several, as /sys/kernel/debug
 * is from /sys's; or NULL. */
static struct vfs_mount *mount_named_at(struct vfs_mount *mnt, const char *comp, uint32_t len)
{
    struct vfs_mount *m;

    for (m = mnt->nameless ? mnt->children : NULL; m; m = m->sibling) {
        const char *name;
        uint32_t n;

        if ((m->state != VFS_ACTIVE && !m->draining) || m->covered || !mount_in_view(m)) {
            continue;
        }
        name = mount_entry_name(m);
        for (n = 0; n < len && name[n] == comp[n]; n++) {
        }
        if (n == len && name[n] == '\0') {
            return m;
        }
    }
    return 0;
}

int vfs_named_mount(const struct vfs_mount *parent, int n, char name[VFS_NAME_MAX + 1],
                    uint64_t *ino)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);
    struct vfs_mount *m;
    struct vfs_stat st;
    int entered = 0;

    for (m = parent->nameless ? parent->children : NULL; m; m = m->sibling) {
        if (m->state == VFS_ACTIVE && !m->covered && vfs_mount_seen(m) && !mount_deep(m) &&
            n-- == 0) {
            break;
        }
    }
    if (m && ino) {
        k_strncpy(name, mount_entry_name(m), VFS_NAME_MAX);
        name[VFS_NAME_MAX] = '\0';
        entered = vfs_enter(m) == 0;
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
    if (m && ino) {
        *ino = entered && m->type->ops->getattr && vfs_getattr(m, m->root, &st) == 0 ? st.ino : 0;
    }
    if (entered) {
        vfs_leave(m);
    }
    return m != NULL;
}

/** Whether a mount on `mnt` that the caller sees stands over the node
 * `covered`, one being made included, or with NULL is a nameless one that
 * `name` enters from the root directory (`mount_named_at`). A change of what a
 * namespace sees holds the table's lock too, so the sets are read as they
 * stand. Under no spinlock. */
static int leaf_mounted(struct vfs_mount *mnt, const char *name, const void *covered)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);
    struct vfs_mount *m = covered ? *mount_chain(mnt, covered) : mnt->children;
    int is = 0;

    for (; m && is == 0; m = covered ? m->hash_next : m->sibling) {
        int at = covered ? m->state != VFS_FREE && m->parent == mnt && m->covered == covered
                         : (m->state == VFS_ACTIVE || m->draining) && !m->covered &&
                               streq(mount_entry_name(m), name);

        if (at) {
            is = mount_in_view(m);
        }
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
    return is;
}

/** Whether a mount on `mnt` covers a node, and is not nameless. */
static int mount_covers_any(const struct vfs_mount *mnt)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);
    const struct vfs_mount *m = mnt->children;

    while (m && !m->covered) {
        m = m->sibling;
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
    return m != NULL;
}

int vfs_leaf_named(struct vfs_mount *mnt, const void *node, const char *name)
{
    return node == mnt->root && *(const volatile uint32_t *)&mnt->nameless &&
           leaf_mounted(mnt, name, NULL);
}

int vfs_leaf_mount(struct vfs_mount *mnt, void *node, const char *name)
{
    void *found;
    int is;

    if (!*(struct vfs_mount *const volatile *)&mnt->children) {
        return 0;
    }
    if (vfs_leaf_named(mnt, node, name)) {
        return 1;
    }
    if (!mount_covers_any(mnt) || !mnt->type->ops->lookup ||
        mnt->type->ops->lookup(mount_base(mnt), node, name, &found) != 0) {
        return 0;
    }
    is = leaf_mounted(mnt, name, found);
    node_put(mnt, found);
    return is;
}

int vfs_dir_removed(const struct vfs_mount *mnt, const void *dir)
{
    return dir && mnt->type->ops->dir_removed && mnt->type->ops->dir_removed(dir);
}

/** Whether a bind shows the file system of `mnt` from `node`. */
static int bind_rooted_at(struct vfs_mount *mnt, const void *node)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);

        if (m && m->bind_of == mount_base(mnt) && m->root == node) {
            return 1;
        }
    }
    return 0;
}

/* A bind's source from its lookup to the bind's publication or failure,
 * taken under the lookup's namespace lock (`bind_hold_take`): on the KRFFS
 * root a record on `bind_holds`, which counts among the node's holders
 * (`vfs_bind_holds`) and which `vfs_repoint` moves with the node; on mounted
 * KRFFS the type's pin, which follows the node itself; nothing on another
 * type, whose walk reference holds the node. */
struct bind_hold {
    struct bind_hold *next;
    void *node; /* the KRFFS root's node, where it is now; NULL off the list */
    void *pin;  /* the pin of mounted KRFFS, or NULL */
};

/* What a bind knows of its source besides the place: the path the walk
 * recorded (`vfs_resolve_real`) and the hold on it. */
struct bind_source {
    const char *real;
    struct bind_hold hold;
    struct vfs_stamp stamp; /* the source walk's, checked under the cover lock */
};

/* The holds of the KRFFS root's bind sources, under `bind_holds_lock`. */
static struct bind_hold *bind_holds;
static struct spinlock bind_holds_lock = SPINLOCK_INIT;

int vfs_bind_holds(const void *node)
{
    const struct bind_hold *h;
    uint32_t flags;
    int i, held = 0;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);

        if (m && !m->bind_released && m->bind_of == mounts[0] && m->type == &vfs_krffs_type &&
            m->root == node) {
            return 1;
        }
    }
    flags = spin_lock_irqsave(&bind_holds_lock);
    for (h = bind_holds; h && !held; h = h->next) {
        held = h->node == node;
    }
    spin_unlock_irqrestore(&bind_holds_lock, flags);
    return held;
}

int vfs_leaf_root(struct vfs_mount *mnt, void *node, const char *name)
{
    void *found;
    int is, big;

    if (mnt->type->ops->hold || !mnt->type->ops->lookup ||
        mnt->type->ops->lookup(mount_base(mnt), node, name, &found) != 0) {
        return 0;
    }
    big = !bkl_held();
    if (big) {
        bkl_enter();
    }
    is = proc_dir_held(mnt, found, 1) || bind_rooted_at(mnt, found);
    if (big) {
        bkl_exit();
    }
    return is;
}

/* Which mount `place_read` read the place of. */
#define PLACE_ROOT  1 /* the root mount */
#define PLACE_MEMFD 2 /* the tmpfs of memfd_create's files */

/** Copy the place of `mnt` into `out` of `cap` bytes under the mount table's
 * lock, under which it changes, and say in `*which` whether `mnt` is one of
 * the two above, or 0. The length, or -ENAMETOOLONG. */
static int place_read(const struct vfs_mount *mnt, char *out, uint32_t cap, int *which)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);
    uint32_t len = (uint32_t)k_strlen(mnt->covered_path);
    int rc = -ENAMETOOLONG;

    *which = mnt == mounts[0] ? PLACE_ROOT : mnt == mounts[4] ? PLACE_MEMFD : 0;
    if (len + 1 <= cap) {
        k_memcpy(out, mnt->covered_path, len + 1);
        rc = (int)len;
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
    return rc;
}

/** The path of `node` on the KRFFS volume into `out` of `cap` bytes. 0, -EIO,
 * or -ENAMETOOLONG for any other failure. */
static int krffs_path_out(void *node, char *out, uint32_t cap)
{
    int r = krffs_node_path((krffs_node_t *)node, out, cap);

    return r == 0 || r == -EIO ? r : -ENAMETOOLONG;
}

/** Take the root of the bind `mnt` off the front of `path`, a path of its
 * base's type, which is "/" for the root itself. 0, or -ENOENT for a path
 * outside the bind. */
static int bind_path_cut(const struct vfs_mount *mnt, char *path)
{
    uint32_t bl = (uint32_t)k_strlen(mnt->bind_root);

    if (!path_under(path, mnt->bind_root, bl) && !streq(path, mnt->bind_root)) {
        return -ENOENT;
    }
    k_memmove(path, path + bl, k_strlen(path + bl) + 1);
    if (path[0] == '\0') {
        path[0] = '/';
        path[1] = '\0';
    }
    return 0;
}

/**
 * The recorded path of the root mount, "/", goes in front of nothing, since
 * the type's path is already the whole. Through a bind, the bind's root is
 * taken off the front of the type's path. The path of a mount's root is the
 * path of the directory it covers, with no slash after it.
 */
int vfs_node_path(struct vfs_mount *mnt, void *node, char *out, uint32_t cap)
{
    int root_krffs = mnt->type == &vfs_krffs_type && mount_base(mnt) == mounts[0];
    int which, len, r;
    uint32_t ml;

    if (root_krffs && mnt == mounts[0]) {
        return krffs_path_out(node, out, cap);
    }
    len = place_read(mnt, out, cap, &which);
    if (which == PLACE_MEMFD) {
        return -ENOENT;
    }
    if (node == mnt->root && which != PLACE_ROOT) {
        /* A mount's root, a file's among them, is its place, for a type
         * that names no other node of its own as well. */
        return len < 0 ? len : 0;
    }
    if (!root_krffs && !mnt->type->ops->path) {
        return -ENOENT;
    }
    ml = len <= 1 ? 0 : (uint32_t)len;
    if (len < 0 || ml + 2 > cap) {
        return -ENAMETOOLONG;
    }
    r = root_krffs ? krffs_path_out(node, out + ml, cap - ml)
                   : mnt->type->ops->path(mount_base(mnt), node, out + ml, cap - ml);
    if (r == 0 && mnt->bind_of && mnt->bind_root[1] != '\0') {
        r = bind_path_cut(mnt, out + ml);
    }
    if (r != 0) {
        return r;
    }
    if (ml > 0 && out[ml + 1] == '\0') {
        out[ml] = '\0';
    }
    return 0;
}

int vfs_node_path_unlocked(struct vfs_mount *mnt, void *node, char *out, uint32_t cap)
{
    int big = !bkl_held() && node != mnt->root && !mount_base(mnt)->type->reads_unlocked;
    int rc;

    if (big) {
        bkl_enter();
    }
    rc = vfs_node_path(mnt, node, out, cap);
    if (big) {
        bkl_exit();
    }
    return rc;
}

/** `vfs_node_path` for a caller that checks after it, by its walk's stamp, that
 * no name has changed since its walk: of the types whose nodes need the big
 * lock alone (`nodes_big`) under it, and of a tmpfs without, which reads its
 * names in a read section of RCU (`tmpfs_path`). */
static int node_path_checked(struct vfs_mount *mnt, void *node, char *out, uint32_t cap)
{
    int big = node_lock(mnt);
    int rc = vfs_node_path(mnt, node, out, cap);

    node_unlock(big);
    return rc;
}

/**
 * Take the namespace lock of `mnt` for a locked walk, VFS_WALK_LOCK, on a
 * type that sets `ns_serialised` only. KRFFS moves a file's bytes while they
 * are open and ext2 keeps a batch of dirty blocks between calls, so an open
 * of either must register its description under the lock or it can land on
 * an offset another file has taken. On a type without the bit the lock would
 * serialise lookups that are meant to run together: two processes opening
 * one cold file on a FAT volume must both reach the buffer cache, which is
 * what `tests/run mount` counts.
 */
static void walk_lock(struct vfs_mount *mnt, int locked)
{
    if (locked && mnt->type->ns_serialised) {
        vfs_ns_lock(mnt);
    }
}

/** The release that matches `walk_lock`. */
static void walk_unlock(struct vfs_mount *mnt, int locked)
{
    if (locked && mnt->type->ns_serialised) {
        vfs_ns_unlock(mnt);
    }
}

void vfs_walk_unlock(struct vfs_mount *mnt)
{
    walk_unlock(mnt, 1);
    if (mnt->type->ns_serialised && current_proc && current_proc->walk_keeps) {
        walk_gate(WALK_GATE_KEPT);
    }
}

/** The mount covering `node` of `mnt` (`mount_covering`), entered, into `*m`,
 * or NULL there for none: 0, or -EBUSY, with it there, for one that cannot be
 * entered. The caller has entered `mnt` and holds `node`. An unmount that finds
 * that its mount goes takes it from view in the same hold of the tree lock, so
 * a mount that is going is looked for again under that lock, and -EBUSY is left
 * for one whose unmount has waited a second for its operations. One that binds
 * keep may be entered again once it is out of view, so without that lock the
 * mount is looked for once more after the entry. May sleep. */
static int covering_enter(struct vfs_mount *mnt, void *node, struct vfs_mount **m)
{
    int rc;

    rcu_read_lock();
    *m = mount_covering(mnt, node);
    rc = *m ? vfs_enter(*m) : 0;
    if (*m && rc == 0 && mount_covering(mnt, node) != *m) {
        vfs_leave(*m);
        rc = -EBUSY;
    }
    rcu_read_unlock();
    if (rc != 0) {
        vfs_tree_lock();
        *m = mount_covering(mnt, node);
        rc = *m ? vfs_enter(*m) : 0;
        vfs_tree_unlock();
    }
    return rc;
}

/** The nameless mount that the names name[0..len) enter from the root directory
 * of `mnt` (`mount_named_at`), entered, into `*m`, as `covering_enter` enters
 * the mount over a node. May sleep. */
static int named_enter(struct vfs_mount *mnt, const char *name, uint32_t len, struct vfs_mount **m)
{
    int rc;

    rcu_read_lock();
    *m = mount_named_at(mnt, name, len);
    rc = *m ? vfs_enter(*m) : 0;
    if (*m && rc == 0 && mount_named_at(mnt, name, len) != *m) {
        vfs_leave(*m);
        rc = -EBUSY;
    }
    rcu_read_unlock();
    if (rc != 0) {
        vfs_tree_lock();
        *m = mount_named_at(mnt, name, len);
        rc = *m ? vfs_enter(*m) : 0;
        vfs_tree_unlock();
    }
    return rc;
}

/** Whether the name comp[0..len) enters a nameless mount from the root
 * directory of `mnt` (`mount_named_at`), for a caller that holds no lock. */
static int mount_named(struct vfs_mount *mnt, const char *comp, uint32_t len)
{
    int is;

    rcu_read_lock();
    is = mount_named_at(mnt, comp, len) != NULL;
    rcu_read_unlock();
    return is;
}

/**
 * Move `cur`, a held node of a mount that is entered, onto the root of the
 * mount that covers it, and on through each mount over that root in turn, to
 * the last, which is the one a path through this place reaches. With `locked`
 * the caller holds the namespace lock of the mount it stands on as `walk_lock`
 * takes it, and holds the last mount's in its place afterwards: each goes back
 * before the next is awaited. 0, or -EBUSY for a mount that is not active, with
 * `cur` on the last one reached. May sleep.
 */
static int ref_cross(struct vfs_ref *cur, int locked)
{
    struct vfs_mount *m;
    int rc;

    while ((rc = covering_enter(cur->mnt, cur->node, &m)) == 0 && m) {
        struct vfs_mount *was = cur->mnt;
        struct vfs_ref next;

        next.mnt = m;
        next.node = m->root;
        vfs_ref_hold(&next);
        vfs_ref_put(cur);
        walk_unlock(was, locked);
        vfs_leave(was);
        walk_lock(m, locked);
        *cur = next;
    }
    return rc;
}

/** Where an absolute path starts, into `r`: the calling process's root,
 * which chroot set, or the root of the root mount. Neither is held, and for a
 * caller without the big lock the two words of either belong together only
 * while no change of them has begun since (`walk_seen_places_still`). */
static void walk_root(struct vfs_ref *r)
{
    const struct fs_struct *fs = current_proc ? current_proc->fs : NULL;

    r->mnt = fs ? rcu_dereference(struct vfs_mount, fs->root_mnt) : NULL;
    r->node = fs ? rcu_dereference(void, fs->root_node) : NULL;
    if (!r->mnt) {
        r->mnt = rcu_dereference(struct vfs_mount, root_record);
        r->node = rcu_dereference(void, r->mnt->root);
    }
}

/** The calling process's working directory into `r`, as `walk_root` gives its
 * root; a NULL mount for one kept by its path alone. */
static void own_cwd(struct vfs_ref *r)
{
    r->mnt = rcu_dereference(struct vfs_mount, current_proc->fs->cwd_mnt);
    r->node = rcu_dereference(void, current_proc->fs->cwd_node);
}

/** One attempt of `own_dir_take`, which an unmount that decides may refuse. */
static int own_dir_enter(struct vfs_ref *r, void (*own)(struct vfs_ref *))
{
    struct fs_struct *fs = current_proc ? current_proc->fs : NULL;
    uint32_t flags = 0;
    int rc;

    rcu_read_lock();
    if (fs) {
        flags = spin_lock_irqsave(&fs->lock);
    }
    own(r);
    rc = r->mnt ? vfs_enter(r->mnt) : 0;
    if (rc == 0 && r->mnt) {
        node_hold(r->mnt, r->node);
    }
    if (fs) {
        spin_unlock_irqrestore(&fs->lock, flags);
    }
    rcu_read_unlock();
    return rc;
}

/**
 * Take the root `walk_root` gives, or the directory `own_cwd` gives, by `own`,
 * into `r`, its mount entered and its node held, for `vfs_ref_release`. The two
 * words are read and the holds taken in one hold of the lock they change
 * under. The directory keeps its mount, so a refusal is asked again under the
 * tree lock,
 * as in `vfs_enter_held`. 0, with nothing held for a NULL mount, or -EBUSY for
 * a mount that cannot be entered. The caller does not hold the tree lock. May
 * sleep.
 */
static int own_dir_take(struct vfs_ref *r, void (*own)(struct vfs_ref *))
{
    int rc = own_dir_enter(r, own);

    if (rc != 0) {
        vfs_tree_lock();
        rc = own_dir_enter(r, own);
        vfs_tree_unlock();
    }
    return rc;
}

int vfs_root_take(struct vfs_ref *r)
{
    return own_dir_take(r, walk_root);
}

void vfs_root_forget_names(void)
{
    struct vfs_ref root;

    if (vfs_root_mounted() && vfs_root_take(&root) == 0) {
        dcache_forget_mount(mount_base(root.mnt));
        vfs_ref_release(&root);
    }
}

void vfs_cwd_hold(char *text, struct vfs_ref *at)
{
    struct fs_struct *fs = current_proc->fs;
    const char *cwd;
    uint32_t flags = spin_lock_irqsave(&fs->lock);

    own_cwd(at);
    vfs_desc_hold(at);
    if (text) {
        cwd = fs_cwd(fs);
        k_memcpy(text, cwd, k_strlen(cwd) + 1);
    }
    spin_unlock_irqrestore(&fs->lock, flags);
}

/** Ask for the calling thread's call to run again from its start once it
 * has let go of everything: -EINTR with RESTART_NOINTR, as Linux restarts
 * a call with -ERESTARTNOINTR, or -EAGAIN for a kernel thread, which no
 * call restarts. */
static int walk_call_again(void)
{
    if (proc_is_kthread(current_proc)) {
        return -EAGAIN;
    }
    current_proc->restart_kind = RESTART_NOINTR;
    return -EINTR;
}

int vfs_call_again(void)
{
    return walk_call_again();
}

static int walk_keep_spare(void);

/**
 * Begin `seen` for a walk under the big lock that asks the one sequence
 * (`walk_seen_begin_all`), once the thread has a spare keep for the answer
 * (`walk_keep_spare`), which may sleep until no other thread's change is under
 * way (`vfs_seq_wait`): 0, -ENOMEM, or, for a caller that may not wait since
 * it holds what such a change may wait for, a namespace or file lock or a
 * change of its own, -EINTR with the call marked to run again from the start
 * once it has let go of everything (RESTART_NOINTR), as Linux restarts a call
 * with -ERESTARTNOINTR; a kernel thread, which no call restarts, is answered
 * -EAGAIN. `page`, when not NULL, is the path page the walk takes its start
 * from, whose working directory is taken again here when it moved
 * (`path_buf_cwd_retake`), once the sequence is read, so that the walk takes
 * the root and the working directory together; a move from or to a working
 * directory with no pair, whose walk is the text the call joined, asks for the
 * call to run again, which joins its path to the new one.
 */
static int walk_seen_take(struct walk_seen *seen, const char *page)
{
    int rc = walk_keep_spare();

    if (rc != 0) {
        return rc;
    }
    (void)vfs_stamp_failed();
    if (!walk_seen_begin_all(seen)) {
        if (vfs_seq_mine() || vfs_ns_held_by_caller()) {
            return walk_call_again();
        }
        vfs_seq_wait(&seen->seq);
    }
    return path_buf_cwd_retake(page) == 0 ? 0 : walk_call_again();
}

/** Count in `*lost` that a walk starts again, for the walk gate and for the
 * changes that made it (`vfs_seq_lost`). */
static void walk_goes_again(uint32_t *lost)
{
    walk_gate(WALK_GATE_RESTART);
    vfs_seq_lost(++*lost);
}

/** Whether the walk that read `seen` may give its answer, a node or an error:
 * nothing it has read has changed since (`walk_seen_still`), and then its stamp
 * is left with the thread (`vfs_stamp_set`); 0 sends it again. */
static int walk_answer(struct walk_seen *seen)
{
    if (!walk_seen_still(seen)) {
        return 0;
    }
    walk_seen_stamp(seen);
    return 1;
}

static int walk_keep_take(const struct vfs_ref *ref, int locked, struct walk_seen *seen);
static int walk_keeps_hold(const struct vfs_mount *mnt, const void *node);

/** Register `r`, a reference in the calling thread's walk, among its walk's
 * holders (`walk_holds` in process.h); a thread whose slots are all taken,
 * which nesting deeper than WALK_HOLDS references would make, registers
 * none, and the walk relies on its check alone. */
static void walk_hold_add(struct vfs_ref *r)
{
    int i;

    for (i = 0; current_proc && i < WALK_HOLDS; i++) {
        if (!current_proc->walk_holds[i]) {
            current_proc->walk_holds[i] = r;
            return;
        }
    }
}

/** Take `r` off the calling thread's walk holders. */
static void walk_hold_drop(struct vfs_ref *r)
{
    int i;

    for (i = 0; current_proc && i < WALK_HOLDS; i++) {
        if (current_proc->walk_holds[i] == r) {
            current_proc->walk_holds[i] = NULL;
        }
    }
}

int vfs_walk_holds(const struct vfs_mount *mnt, const void *node)
{
    const process_t *pr;
    uint32_t flags;
    int i, held = 0;

    if (path_bufs_hold(mnt, node) || walk_keeps_hold(mnt, node)) {
        return 1;
    }
    flags = tasklist_read_lock();
    proc_for_each(pr)
    {
        for (i = 0; i < WALK_HOLDS && !held; i++) {
            const struct vfs_ref *r = pr->walk_holds[i];

            held = r && r->mnt && r->node == node && vfs_mount_base(r->mnt) == vfs_mount_base(mnt);
        }
        if (held) {
            break;
        }
    }
    tasklist_read_unlock(flags);
    return held;
}

/**
 * The top of the tree of mounts the caller's mount namespace sees, where a
 * path that begins "//" starts, as a directory outside the process's root
 * names itself (`fd_dir_path`): the root mount, or the copy the namespace
 * made of it (`vfs_mntns_copy`), which shows the namespace's own mounts.
 */
static struct vfs_mount *walk_top(void)
{
    int i;

    if (vfs_mount_seen(mounts[0])) {
        return mounts[0];
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *c = mount_slot(i);

        if (c && c->state == VFS_ACTIVE && c->origin == mounts[0] && vfs_mount_seen(c)) {
            return c;
        }
    }
    return mounts[0];
}

/** Replace the node `cur` holds with `node`, held already, on the same mount:
 * the put clears the reference, so the mount is kept across it. */
static void ref_move_node(struct vfs_ref *cur, void *node)
{
    struct vfs_mount *stay = cur->mnt;

    vfs_ref_put(cur);
    cur->mnt = stay;
    cur->node = node;
}

/**
 * Move the walk at `cur` to the root directory of its mount, where a type
 * that takes the rest of a path leaves the walk with its VFS_CLIMB or
 * VFS_ROOT: the `..` or the nameless mount's name it left is taken there by
 * the ordinary step (`climbs`, `named_in_rest`), which a walk left on
 * another directory of the mount would hand the type again, round and round.
 * Afterwards `cur` is at the mount's root, and a hand-back there that uses
 * up nothing is the type's fault, which `walk_rest_back` answers with -EIO.
 */
static void walk_to_mount_root(struct vfs_ref *cur)
{
    struct vfs_ref top;

    if (cur->node == cur->mnt->root) {
        return;
    }
    top.mnt = cur->mnt;
    top.node = cur->mnt->root;
    vfs_ref_hold(&top);
    ref_move_node(cur, top.node);
}

/**
 * Whether the path at `p` names a nameless mount first, when the walk is at
 * the root directory of a type that takes the rest of a path in one call:
 * such a mount, /dev/shm in /dev, is entered by the ordinary step of one
 * name, before that type sees the rest.
 */
static int named_in_rest(const struct vfs_ref *cur, const char *p)
{
    uint32_t len = 0;

    while (p[len] != '\0' && p[len] != '/') {
        len++;
    }
    return cur->node == cur->mnt->root && mount_named(cur->mnt, p, len);
}

/** Whether the path at `p` begins with `..` at the root directory of a type
 * that takes the rest of a path in one call: the ordinary step takes that
 * `..`, as at the root of any other mount. */
static int climbs(const struct vfs_ref *cur, const char *p)
{
    return cur->node == cur->mnt->root && p[0] == '.' && p[1] == '.' &&
           (p[2] == '\0' || p[2] == '/');
}

/** For a VFS_WALK_PARENT walk, copy the last component of `path`, trailing
 * slashes passed over, into `leaf` of `leafcap` bytes, and point `*last` at
 * it in `path`. 0, -EINVAL for a path with no component, or
 * -ENAMETOOLONG. */
static int walk_leaf(const char *path, char *leaf, uint32_t leafcap, const char **last)
{
    const char *end = path + k_strlen(path);
    const char *start;

    while (end > path && end[-1] == '/') {
        end--;
    }
    if (end == path) {
        return -EINVAL;
    }
    start = end;
    while (start > path && start[-1] != '/') {
        start--;
    }
    if ((uint32_t)(end - start) + 1 > leafcap) {
        return -ENAMETOOLONG;
    }
    k_memcpy(leaf, start, (uint32_t)(end - start));
    leaf[end - start] = '\0';
    *last = start;
    return 0;
}

/** Take the two path pages a walk follows links in, `*linkpath` and
 * `*target`, at its first link: 0, or -ENOMEM. */
static int walk_pages(char **linkpath, char **target)
{
    if (!*linkpath) {
        *linkpath = path_buf_get();
        *target = path_buf_get();
    }
    return *linkpath && *target ? 0 : -ENOMEM;
}

/**
 * Put the `tlen` bytes of `target` in front of `rest`, the part of the path
 * after a link, in `linkpath`. The rest may already be inside `linkpath`,
 * from a link followed before, so it moves before the target is written over
 * it. 1 when the target is absolute, 0 when it is relative, -ENOENT for an
 * empty target, or -ENAMETOOLONG.
 */
static int walk_splice(char *linkpath, const char *target, int tlen, const char *rest)
{
    uint32_t rlen = (uint32_t)k_strlen(rest);
    uint32_t join = rlen != 0 ? 1u : 0u;

    if (tlen == 0) {
        return -ENOENT;
    }
    if ((uint32_t)tlen + join + rlen + 1 > VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    k_memmove(linkpath + tlen + join, rest, rlen + 1);
    k_memcpy(linkpath, target, (uint32_t)tlen);
    if (join) {
        linkpath[tlen] = '/';
    }
    return target[0] == '/';
}

static int synth_object_link(const struct vpath *vp);
static int synth_dir_kind(int kind);

/* Flags of `resolve_path` beside the VFS_WALK_ ones: for an unmount's
 * walk, and for a scoped walk through an anchor of a type that takes the
 * rest of a path (`walk_rules`). */
#define WALK_UNMOUNT 0x100
#define WALK_SYNTH   0x200

/* What `walk_rest_kind` finds a node of a type that takes the rest of a
 * path to be. */
#define WALK_REST_OBJECT  1
#define WALK_REST_THROUGH 2
#define WALK_REST_LINK    3

/** The start of the last component of `path`, trailing slashes passed over:
 * the leaf a parent walk returns once a link's target is spliced into its
 * path. */
static const char *walk_last_comp(const char *path)
{
    const char *end = path + k_strlen(path);

    while (end > path && end[-1] == '/') {
        end--;
    }
    while (end > path && end[-1] != '/') {
        end--;
    }
    return end;
}

/** Whether `node` on `mnt` is a symbolic link its type can read. */
static int walk_is_link(struct vfs_mount *mnt, void *node)
{
    struct vfs_stat st;

    return mnt->type->ops->readlink && mnt->type->ops->getattr &&
           mnt->type->ops->getattr(mount_base(mnt), node, &st) == 0 &&
           (st.mode & VFS_S_IFMT) == VFS_S_IFLNK;
}

/** Whether a type taking the rest of a path answered `rc`, VFS_LINK, with
 * `found` a text link the walk goes on past, as a link made under /dev. */
static int walk_rest_through(int rc, struct vfs_mount *mnt, void *found)
{
    return rc == VFS_LINK && walk_is_link(mnt, found);
}

/** The length of the rest of the path at `p` that a type taking the rest
 * is handed: all of it, or for a parent walk the part before the leaf at
 * `last`, without the slashes after it; 0 when that part is empty. */
static uint32_t walk_rest_len(const char *p, const char *last)
{
    uint32_t len;

    if (!last) {
        return (uint32_t)k_strlen(p);
    }
    len = (uint32_t)(last - p);
    while (len > 0 && p[len - 1] == '/') {
        len--;
    }
    return len;
}

/**
 * Whether the walk goes on from the object of the synthetic node `vp`, which
 * `lookup_rest` returned with `rc`: a link followed to its object
 * (`synth_object_link`) with more of the path after it (VFS_LINK), before
 * the leaf of a parent walk (`parent`), or at the end of the path for cwd
 * and root unless `flags` has VFS_WALK_NOFOLLOW. A /proc/PID/fd/N at the end
 * stays the link's node, for the system call layer.
 */
static int walk_to_object(const struct vpath *vp, int rc, int parent, int flags)
{
    if (!synth_object_link(vp)) {
        return 0;
    }
    return rc == VFS_LINK || parent ||
           (!(flags & VFS_WALK_NOFOLLOW) && vp->kind != VNODE_PROC_FD_LINK);
}

/* The path a walk took from its root, its symbolic links resolved, which
 * `vfs_resolve_real` gives: `len` bytes at `buf`, with no terminator until the
 * walk ends; `len` is -1 while nothing is recorded, for no buffer or for a
 * path past VFS_PATH_MAX. */
struct walk_name {
    char *buf;
    int len;
    int anchored; /* it starts at a scoped walk's anchor, and not at the root */
};

/** Start the record `wn` in `buf`, which may be NULL, again at the walk's
 * root, as a walk and an absolute link's target do. */
static void walk_name_root(struct walk_name *wn, char *buf)
{
    wn->buf = buf;
    wn->len = buf ? 0 : -1;
    wn->anchored = 0;
}

/**
 * Apply the component `c` of `clen` bytes to the record `wn`: `..` drops its
 * last name, `.` and an empty component change nothing, and any other name is
 * appended. A path that would not fit VFS_PATH_MAX ends the record.
 */
static void walk_name_add(struct walk_name *wn, const char *c, uint32_t clen)
{
    if (wn->len < 0 || clen == 0 || (clen == 1 && c[0] == '.')) {
        return;
    }
    if (clen == 2 && c[0] == '.' && c[1] == '.') {
        while (wn->len > 0 && wn->buf[wn->len - 1] != '/') {
            wn->len--;
        }
        wn->len -= wn->len > 0;
        return;
    }
    if ((uint32_t)wn->len + 1 + clen + 1 > VFS_PATH_MAX) {
        wn->len = -1;
        return;
    }
    wn->buf[wn->len] = '/';
    k_memcpy(wn->buf + wn->len + 1, c, clen);
    wn->len += 1 + (int)clen;
}

/** Apply each component of the text from `p` to `end`, which a type that
 * takes the rest of a path used up, to the record `wn`. */
static void walk_name_text(struct walk_name *wn, const char *p, const char *end)
{
    while (wn->len >= 0 && p < end) {
        const char *c = p;

        while (p < end && *p != '/') {
            p++;
        }
        walk_name_add(wn, c, (uint32_t)(p - c));
        p += p < end;
    }
}

/** Copy into `out` of `cap` bytes, unless it is NULL or they do not fit, the
 * names before the last of those the nameless mount `m` is entered by, with no
 * NUL: their length, 0 for one name. The text is read in one read section of
 * RCU, since a move of the mount gives it another, and a detached mount's
 * parent may end. */
static uint32_t nameless_above(const struct vfs_mount *m, char *out, uint32_t cap)
{
    const char *entry;
    uint32_t up;

    rcu_read_lock();
    entry = mount_entry_name(m);
    up = (uint32_t)k_strlen(entry);
    while (up > 0 && entry[up - 1] != '/') {
        up--;
    }
    up -= up > 0;
    if (out && up < cap) {
        k_memcpy(out, entry, up);
    }
    rcu_read_unlock();
    return up;
}

/**
 * Prepare `..` at the root of the nameless mount `m`, which the walk takes
 * to its parent's root directory: for a mount entered by more than one
 * name, as /sys/kernel/debug is from /sys, put the names before its last in
 * front of the rest of the path at `*p`, in the path page `*linkpath`, as a
 * link's target goes, so that the parent's type takes them from there. The
 * record `wn` drops a name for each name the mount is entered by, since the
 * walk records those it takes again. 0 for a mount entered by one name,
 * whose `..` ends at the parent's root; 1 with the names put in front;
 * -ENOMEM or -ENAMETOOLONG.
 */
static int nameless_up(const struct vfs_mount *m, struct walk_name *wn, const char **p,
                       const char **last_comp, char **linkpath, char **target)
{
    uint32_t up = nameless_above(m, NULL, 0), i;
    int rc;

    walk_name_add(wn, "..", 2);
    if (up == 0) {
        return 0;
    }
    if (walk_pages(linkpath, target) != 0) {
        return -ENOMEM;
    }
    up = nameless_above(m, *target, VFS_PATH_MAX);
    if (up == 0 || up >= VFS_PATH_MAX) {
        return up == 0 ? 0 : -ENAMETOOLONG;
    }
    walk_name_add(wn, "..", 2);
    for (i = 0; i < up; i++) {
        if ((*target)[i] == '/') {
            walk_name_add(wn, "..", 2);
        }
    }
    rc = walk_splice(*linkpath, *target, (int)up, *p);
    if (rc < 0) {
        return rc;
    }
    *p = *linkpath;
    if (*last_comp) {
        *last_comp = walk_last_comp(*linkpath);
    }
    return 1;
}

/** End the record `wn` of a walk that succeeded: its path, "/" for the root,
 * or an empty string when nothing was recorded. */
static void walk_name_end(struct walk_name *wn)
{
    if (!wn->buf) {
        return;
    }
    if (wn->len < 0) {
        wn->len = 0;
    } else if (wn->len == 0) {
        wn->buf[wn->len++] = '/';
    }
    wn->buf[wn->len] = '\0';
}

struct walk_record {
    char *real;
    struct vfs_name **entry;
    const struct vfs_scope *scope; /* an openat2's, or NULL */
    /* The attributes of the directory the last name was looked up in, or
     * NULL; a mode of 0 when no name was (`vfs_resolve_entry`). */
    struct vfs_stat *dir;
};

/* The restrictions one walk applies: an openat2's scope (`vfs_resolve_scoped`)
 * and the calling thread's replay (`vfs_replay`). */
struct walk_rules {
    const struct vfs_scope *scope; /* NULL for any other walk */
    uint32_t resolve;              /* the scope's VFS_RESOLVE_*, or 0 */
    int scoped;                    /* BENEATH or IN_ROOT */
    /* The anchor is inside a type that takes the rest of a path from its
     * mount's root, so the walk goes from the caller's root through the
     * anchor's real path, whose `..`s the scope has checked in the text
     * (`scope_text`). */
    int synth;
    uint32_t replay;        /* the thread's VFS_REPLAY_* */
    struct vfs_mount *xdev; /* the mount NO_XDEV keeps the walk on */
    int xdev_armed;         /* the walk has reached `xdev` */
};

/**
 * Set `rules` for a walk of `flags` with `record`, and return where a
 * relative path starts: a scoped walk's anchor, unless it goes through the
 * anchor's real path (`synth`), or `start`.
 */
static const struct vfs_ref *walk_rules_init(struct walk_rules *rules,
                                             const struct walk_record *record, int flags,
                                             const struct vfs_ref *start)
{
    rules->scope = record ? record->scope : NULL;
    rules->resolve = rules->scope ? rules->scope->resolve : 0;
    rules->scoped = (rules->resolve & (VFS_RESOLVE_BENEATH | VFS_RESOLVE_IN_ROOT)) != 0;
    rules->synth = (flags & WALK_SYNTH) != 0;
    rules->replay = !rules->scope && current_proc ? current_proc->walk_replay : 0;
    if (rules->replay && current_proc->walk_replay_mnt) {
        rules->resolve |= VFS_RESOLVE_NO_XDEV;
    }
    rules->xdev = NULL;
    rules->xdev_armed = 0;
    return rules->scope && !rules->synth ? &rules->scope->anchor : start;
}

/** Whether the synthetic node `vp` is a link of /proc to an object, which
 * Linux calls a magic link: a descriptor, a working directory, a root, a
 * program or a namespace. */
static int walk_magic(const struct vpath *vp)
{
    return vp && (vp->kind == VNODE_PROC_FD_LINK || vp->kind == VNODE_PROC_CWD ||
                  vp->kind == VNODE_PROC_ROOT || vp->kind == VNODE_PROC_EXE ||
                  vp->kind == VNODE_PROC_NS_LINK);
}

/**
 * Whether the walk under `rules` may follow a link, a magic one when
 * `magic`: 0, or -ELOOP under NO_SYMLINKS, and for a magic link under
 * NO_MAGICLINKS; -EXDEV for a magic link of a scoped walk; -EAGAIN in a
 * replay for any link but a magic one it allows.
 */
static int walk_link_ok(const struct walk_rules *rules, int magic)
{
    if ((rules->resolve & VFS_RESOLVE_NO_SYMLINKS) ||
        (magic && (rules->resolve & VFS_RESOLVE_NO_MAGICLINKS))) {
        return -ELOOP;
    }
    if (magic && rules->scoped) {
        return -EXDEV;
    }
    if (rules->replay && !(magic && (rules->replay & VFS_REPLAY_MAGIC))) {
        current_proc->walk_replay |= VFS_REPLAY_TRIPPED;
        return -EAGAIN;
    }
    return 0;
}

/** -ELOOP for a link of a mount with MS_NOSYMFOLLOW, and 0 for another, as
 * Linux's pick_link answers. */
static int mount_link_ok(const struct vfs_mount *mnt)
{
    return vfs_mount_flags(mnt) & VFS_MS_NOSYMFOLLOW ? -ELOOP : 0;
}

/**
 * Whether the walk under `rules` may follow the symbolic link of attributes
 * `lst` that it found in the directory `cur`: the last name of the path
 * unless `more` comes after it, which fs.protected_symlinks judges first
 * (`may_follow_link`), as Linux's pick_link does, then the mount's own rule
 * (`mount_link_ok`) and then the link rules of `walk_link_ok`. 0 or a
 * negative errno.
 */
static int walk_follow_ok(const struct walk_rules *rules, const struct vfs_ref *cur,
                          const struct vfs_stat *lst, int more, int use_real)
{
    int rc = more ? 0 : may_follow_link(cur->mnt, cur->node, lst, use_real);

    rc = rc != 0 ? rc : mount_link_ok(cur->mnt);
    return rc != 0 ? rc : walk_link_ok(rules, 0);
}

/** Start the record `wn` at the anchor of the walk `rules` has, or at the
 * root when `rules` is NULL or has no scope, as `walk_name_root` does. */
static void walk_name_anchor(struct walk_name *wn, char *buf, const struct walk_rules *rules)
{
    walk_name_root(wn, buf);
    if (buf && rules && rules->scope) {
        k_memcpy(buf, rules->scope->anchor_real, rules->scope->anchor_len);
        wn->len = (int)rules->scope->anchor_len;
        wn->anchored = 1;
    }
}

/** Whether a scoped walk under `rules` has its anchor as its root. */
static int walk_anchor_root(const struct walk_rules *rules)
{
    return rules->scoped && !rules->synth;
}

/** Start the record `wn` of the walk under `rules` of the path `p` at the
 * anchor when the path starts there: a relative one, and every one of a scoped
 * walk, whose root the anchor is. */
static void walk_scope_begin(const struct walk_rules *rules, struct walk_name *wn, const char *p)
{
    if (rules->scope && !rules->synth && (p[0] != '/' || rules->scoped)) {
        walk_name_anchor(wn, wn->buf, rules);
    }
}

/** Set the mount NO_XDEV keeps the walk under `rules` on: the one it starts
 * on, `mnt`, or for a walk through the anchor's real path, the anchor's,
 * from when the walk reaches it. Nothing for a walk without NO_XDEV. */
static void walk_xdev_begin(struct walk_rules *rules, struct vfs_mount *mnt)
{
    if (!(rules->resolve & VFS_RESOLVE_NO_XDEV)) {
        return;
    }
    if (rules->replay && current_proc->walk_replay_mnt) {
        rules->xdev = current_proc->walk_replay_mnt;
        rules->xdev_armed = 0;
    } else {
        rules->xdev = rules->synth ? rules->scope->anchor.mnt : mnt;
        rules->xdev_armed = !rules->synth;
    }
}

/** Note that the walk under `rules` is on `mnt`: -EXDEV under NO_XDEV once
 * it has left its mount, else 0. */
static int walk_xdev(struct walk_rules *rules, struct vfs_mount *mnt)
{
    if (!(rules->resolve & VFS_RESOLVE_NO_XDEV)) {
        return 0;
    }
    rules->xdev_armed |= mnt == rules->xdev;
    return rules->xdev_armed && mnt != rules->xdev ? -EXDEV : 0;
}

/**
 * Whether the walk under `rules` may take `..` from `cur`, whose root is
 * `root`, `still` when nothing it has read has changed since it began: -EXDEV
 * for a walk through the anchor's real path, which met a `..` the text did not
 * have, and at the anchor under BENEATH; for a scoped walk that is not
 * `still`, -EAGAIN, which the check of the walk's answer turns into another
 * attempt (`walk_answer`), so that the `..` never climbs past the anchor by a
 * path that no longer exists; else 0.
 */
static int walk_dotdot_ok(const struct walk_rules *rules, const struct vfs_ref *cur,
                          const struct vfs_ref *root, int still)
{
    if (!rules->scoped) {
        return 0;
    }
    if (rules->synth || ((rules->resolve & VFS_RESOLVE_BENEATH) && cur->mnt == root->mnt &&
                         cur->node == root->node)) {
        return -EXDEV;
    }
    return still ? 0 : -EAGAIN;
}

/**
 * The end of a walk under `rules` on `mnt` that found its node: -EXDEV under
 * NO_XDEV off the walk's mount, else 0.
 */
static int walk_end_ok(const struct walk_rules *rules, struct vfs_mount *mnt)
{
    if ((rules->resolve & VFS_RESOLVE_NO_XDEV) && mnt != rules->xdev) {
        return -EXDEV;
    }
    return 0;
}

/** Whether the text `t` has a `..` component. */
static int text_climbs(const char *t)
{
    while (*t) {
        if (t[0] == '.' && t[1] == '.' && (t[2] == '/' || t[2] == '\0')) {
            return 1;
        }
        while (*t && *t != '/') {
            t++;
        }
        while (*t == '/') {
            t++;
        }
    }
    return 0;
}

/**
 * Prepare the jump of the walk under `rules` to its root for an absolute
 * link's target, which is now at the start of `linkpath`: -EXDEV under
 * BENEATH; under IN_ROOT, the anchor is the root, which a walk through an
 * anchor of a type that takes the rest of a path reaches by its real path
 * put in front of the target, with the target's `..`s -EXDEV; 0 with the
 * record `wn` started at the root the walk goes to.
 */
static int walk_jump(const struct walk_rules *rules, struct walk_name *wn, char *linkpath)
{
    uint32_t tl;

    if (rules->resolve & VFS_RESOLVE_BENEATH) {
        return -EXDEV;
    }
    if (rules->scoped && rules->synth) {
        if (text_climbs(linkpath)) {
            return -EXDEV;
        }
        tl = (uint32_t)k_strlen(linkpath);
        if (rules->scope->anchor_len + tl + 1 > VFS_PATH_MAX) {
            return -ENAMETOOLONG;
        }
        k_memmove(linkpath + rules->scope->anchor_len, linkpath, tl + 1);
        k_memcpy(linkpath, rules->scope->anchor_real, rules->scope->anchor_len);
    }
    walk_name_anchor(wn, wn->buf, walk_anchor_root(rules) ? rules : 0);
    return 0;
}

/**
 * Check the target of a link the walk under `rules` follows, now at the
 * start of `linkpath`: an absolute one as `walk_jump` does; a relative one
 * with a `..` is -EXDEV for a scoped walk through the anchor's real path,
 * whose text it was not checked in.
 */
static int walk_target(const struct walk_rules *rules, struct walk_name *wn, char *linkpath,
                       int absolute)
{
    if (absolute) {
        return walk_jump(rules, wn, linkpath);
    }
    return rules->synth && rules->scoped && text_climbs(linkpath) ? -EXDEV : 0;
}

/** Whether nothing but slashes follows `p`: the name before it is the
 * path's last. */
static int walk_at_end(const char *p)
{
    while (*p == '/') {
        p++;
    }
    return *p == '\0';
}

/** Whether the walk of `flags` ends at the missing name it creates: the
 * lookup gave `rc`, and `p` follows the name. */
static int walk_creates(int rc, int flags, const char *p)
{
    return rc == -ENOENT && (flags & VFS_WALK_CREATE) && walk_at_end(p);
}

/**
 * Whether the walk of `flags` stays at the link of /sys that a type's
 * `lookup_rest` handed over with `rc`, whose meaning is `vp`, with `rest`
 * the path after it: at the end of the path of a walk that does not follow
 * its last link, so that lstat(2), readlink(2) and O_NOFOLLOW find the link
 * itself. A parent walk never ends on one, since its leaf is not handed
 * over.
 */
static int walk_sys_link_kept(const struct vpath *vp, int rc, int flags, const char *rest)
{
    return rc == VFS_LINK && vp->kind == VNODE_SYS_LINK && rest[0] == '\0' &&
           (flags & VFS_WALK_NOFOLLOW);
}

/**
 * How the walk of `flags` goes on from the node `found` of `mnt` that a
 * type's `lookup_rest` gave with `rc`, whose /proc meaning is `vp`, before
 * the leaf of a parent walk (`parent`): WALK_REST_OBJECT to the object of a
 * /proc link, WALK_REST_THROUGH or WALK_REST_LINK through a link it
 * follows, a link of /sys the type handed over among them, or 0 when it
 * stays at the node.
 */
static int walk_rest_kind(const struct vpath *vp, int rc, struct vfs_mount *mnt, void *found,
                          int parent, int flags)
{
    if (walk_to_object(vp, rc, parent, flags)) {
        return WALK_REST_OBJECT;
    }
    if (walk_rest_through(rc, mnt, found) || (rc == VFS_LINK && vp->kind == VNODE_SYS_LINK)) {
        return WALK_REST_THROUGH;
    }
    if (!parent && !(flags & VFS_WALK_NOFOLLOW) && walk_is_link(mnt, found)) {
        return WALK_REST_LINK;
    }
    return 0;
}

/**
 * Whether the walk of `flags` under `rules` may go on as `walk_rest_kind`
 * said, `kind`, from the node of `vp`: 0, `walk_link_ok`'s refusal of a
 * link, or -ELOOP when the links are past VFS_LINK_MAX for the attempt,
 * counted in `*links` as a link `walk_link` follows is, so that one
 * allowance covers every link a walk follows: a jump to the object or the
 * program of a link of /proc, the links of /sys the type went through
 * (`links` of the vpath), and a /proc/PID/fd/N at the end that the system
 * call layer follows, as Linux counts its jump (`nd_jump_link`). `mnt` is
 * the mount the links are on (`mount_link_ok`).
 */
static int walk_rest_follow_ok(const struct walk_rules *rules, const struct vfs_mount *mnt,
                               const struct vpath *vp, int kind, int flags, int *links)
{
    int jumps = vp && !kind && vp->kind == VNODE_PROC_FD_LINK && !(flags & VFS_WALK_NOFOLLOW);
    int rc = kind || (vp && vp->links) ? walk_link_ok(rules, walk_magic(vp)) : 0;

    if (rc == 0 && (kind || jumps || (vp && vp->links))) {
        rc = mount_link_ok(mnt);
    }
    if (rc == 0 && vp) {
        *links += vp->links;
        *links += jumps || kind == WALK_REST_OBJECT ||
                  (kind == WALK_REST_LINK && vp->kind == VNODE_PROC_EXE);
        rc = *links > VFS_LINK_MAX ? -ELOOP : 0;
    }
    return rc;
}

/** Release an unsuccessful walk's entry, or initialize its empty slot, and
 * mark its directory's attributes as not read. */
static void walk_record_clear(struct walk_record *record, int release)
{
    if (record && record->dir) {
        record->dir->mode = 0;
    }
    if (record && record->entry) {
        if (release) {
            vfs_name_put(*record->entry);
        }
        *record->entry = NULL;
    }
}

/* How a step of a walk ends that neither did what it is for, 0, nor found an
 * error: */
#define WALK_AGAIN 16 /* the walk cannot go on from here, and must begin again */
#define WALK_ENDS  17 /* the walk has reached the end of its path */
#define WALK_OTHER 18 /* nothing was done, and another step takes the name */

/** Whether `mnt` is of a type of tables whose names a walk without the big lock
 * looks up one at a time (`lookup_name`): proc, sysfs or devtmpfs. */
static int walk_by_table(const struct vfs_mount *mnt)
{
    return mnt->type->ops->lookup_name && mnt->type->name_cache;
}

/** Whether a walk without the big lock may stand on `mnt`: a type whose names
 * the name cache keeps or counts, which a walk needs no namespace lock for and
 * which looks names up one at a time, and whose `lookup`, `walk_attrs`, `hold`
 * and `put` run without the big lock (`reads_unlocked`), since the walk calls
 * them without it; or a type that looks a name up for such a walk itself, tmpfs
 * (`lookup_rcu`), or proc, sysfs and devtmpfs (`lookup_name`), where the walk
 * goes on so only as `walk_tables` says. */
static int walk_cacheable(const struct vfs_mount *mnt)
{
    const struct vfs_type *t = mnt->type;

    if (t->ops->lookup_rcu || walk_by_table(mnt)) {
        return 1;
    }
    return t->name_cache && t->reads_unlocked && !t->ns_serialised && !t->ops->lookup_rest &&
           t->ops->hold && t->ops->hold_unless_gone && t->ops->put && t->ops->put_unless_last &&
           t->ops->walk_attrs;
}

/** Whether a walk without the big lock may start at `node` of `mnt`, or enter
 * the mount there: on a type of tables at the mount's root, since only from
 * there does it look for a nameless mount deeper than the root's names
 * (`cached_named`), or in /proc anywhere while no such mount is on it, as a
 * name below the directory of a process is looked up. */
static int walk_starts(const struct vfs_mount *mnt, const void *node)
{
    return walk_cacheable(mnt) &&
           (!walk_by_table(mnt) || node == mnt->root ||
            (mnt->type == &vfs_procfs_type && !*(volatile const uint32_t *)&mnt->nameless));
}

/** Whether a walk that never takes the big lock, under `flags`, may give its
 * caller a node of `mnt`: not one of a type that sets `ns_serialised` to a
 * caller that asks for the namespace lock or, with `record`, for the name's
 * entry, since the walk takes no such lock and the caller goes on to use the
 * file; and one of proc, sysfs or devtmpfs only to a caller that asks for it
 * (VFS_WALK_TABLES). */
static int cached_end_ok(const struct vfs_mount *mnt, int flags, int record)
{
    if (walk_by_table(mnt)) {
        return (flags & VFS_WALK_TABLES) != 0;
    }
    return !mnt->type->ns_serialised || (!(flags & VFS_WALK_LOCK) && !record);
}

/** Whether a walk for a file's attributes (`vfs_resolve_attrs`) that ends on
 * `mnt` leaves the namespace lock with its caller: on a type whose attributes
 * are read under it, KRFFS and its boot root among them, and not on /sys and
 * /dev, whose nodes never change. */
static int attrs_ns_locked(const struct vfs_mount *mnt)
{
    return mnt->type->ns_serialised && !walk_by_table(mnt);
}

void vfs_attrs_unlock(struct vfs_mount *mnt)
{
    if (attrs_ns_locked(mnt)) {
        vfs_walk_unlock(mnt);
    }
}

/** Drop a hold on `node` of `mnt` that a walk without the big lock took: the
 * last of a type whose `put` needs the big lock (`ends_unlocked`) under it,
 * and any other without. May sleep. */
static void cached_put(struct vfs_mount *mnt, void *node)
{
    const struct vfs_type *type = mnt->type;

    if (type->ends_unlocked) {
        type->ops->put(mount_base(mnt), node);
    } else if (!type->ops->put_unless_last(mount_base(mnt), node)) {
        bkl_enter();
        type->ops->put(mount_base(mnt), node);
        bkl_exit();
    }
}

int vfs_dir_entry(struct vfs_mount *mnt, const void *node, uint64_t *dir_ino, char *leaf)
{
    struct vfs_stat st;
    void *dir;
    int rc;

    if (node == mount_base(mnt)->root) {
        return 1;
    }
    if (mnt->type == &vfs_tmpfs_type) {
        return tmpfs_dir_entry(mount_base(mnt), node, dir_ino, leaf);
    }
    if (dcache_parent_of(mount_base(mnt), node, &dir, leaf, VFS_NAME_MAX + 1) < 0) {
        return -1;
    }
    rc = vfs_getattr(mnt, dir, &st);
    cached_put(mnt, dir);
    if (rc != 0) {
        return -1;
    }
    *dir_ino = st.ino;
    return 0;
}

/** Enter `mnt` and hold `node` on it for a walk without the big lock, into
 * `cur`, when the walk may stand there: 0, or WALK_AGAIN with nothing taken.
 * The caller holds a lock or a hold that keeps both while this runs, and may
 * hold a spinlock: nothing here sleeps. */
static int cached_take(struct vfs_mount *mnt, void *node, struct vfs_ref *cur)
{
    if (!mnt || !node || !walk_starts(mnt, node) || vfs_enter(mnt) != 0) {
        return WALK_AGAIN;
    }
    mnt->type->ops->hold(mount_base(mnt), node);
    cur->mnt = mnt;
    cur->node = node;
    return 0;
}

/** Whether `mnt` with its node `node` is the root directory of the KRFFS boot
 * root at the top of the mount table, or of a namespace's copy or a bind of
 * it, where a walk without the big lock steps to a mount by itself
 * (`cached_hop`). The caller holds a lock that keeps `mnt`. */
static int cached_hop_root(const struct vfs_mount *mnt, const void *node)
{
    return mnt->type == &vfs_krffs_type && node == mnt->root && node == krffs_fs->node &&
           vfs_place_len(mnt) == 0;
}

/* `cached_hop_take`'s answer when no nameless mount takes the name and a
 * mount covers a node of the root directory, so that the name's node must
 * be looked up for the search to answer. */
#define HOP_LOOKUP 2

/*
 * What `cached_hop_node` has looked up: at the boot root's lookup count
 * `stamp` (`krffs_names_stamp`), the name `name` in the root directory
 * named `node`, which stands while the count reads the same, since every
 * write that can change what a lookup finds moves it. Under the mount
 * table's lock, which `cached_hop_take` holds when it reads an entry.
 */
#define HOP_MEMOS    8u  /* entries, a power of two */
#define HOP_NAME_MAX 31u /* the longest name an entry holds */

struct hop_memo {
    uint64_t stamp;
    void *node; /* NULL for an empty entry */
    char name[HOP_NAME_MAX + 1];
};

static struct hop_memo hop_memos[HOP_MEMOS];

/** The entry of `hop_memos` for the name `comp`, by a hash of it, or NULL
 * for a name longer than an entry holds. */
static struct hop_memo *hop_memo_slot(const char *comp)
{
    uint32_t h = 5381u;
    uint32_t i;

    for (i = 0; comp[i] != '\0'; i++) {
        if (i == HOP_NAME_MAX) {
            return NULL;
        }
        h = (h * 33u) ^ (uint8_t)comp[i];
    }
    return &hop_memos[h & (HOP_MEMOS - 1u)];
}

/** The node an entry of `hop_memos` made at the lookup count `stamp` gives
 * the name `comp`, or NULL. Under the mount table's lock. */
static void *hop_memo_find(const char *comp, uint64_t stamp)
{
    const struct hop_memo *e = hop_memo_slot(comp);

    return e && e->node && e->stamp == stamp && streq(e->name, comp) ? e->node : NULL;
}

/** Whether a mount covers the root of `over`. Under the mount table's
 * lock. */
static int mount_stacked(const struct vfs_mount *over)
{
    int i;

    for (i = 1; i < mount_slots; i++) {
        if (mounts[i] && mounts[i]->state != VFS_FREE && mounts[i]->parent == over &&
            mounts[i]->covered == over->root) {
            return 1;
        }
    }
    return 0;
}

/** Whether `m` is a mount `cached_hop` may enter from `root` by the name
 * `comp`: a nameless one entered by it, or, when `node` is not NULL, one
 * covering `node`, the node that name names now in the root directory.
 * Under the mount table's lock. */
static int cached_hop_match(const struct vfs_mount *m, const struct vfs_mount *root,
                            const char *comp, const void *node)
{
    if (!m || m->state == VFS_FREE || m->parent != root) {
        return 0;
    }
    if (m->covered) {
        return node && m->covered == node;
    }
    return m->state == VFS_ACTIVE && streq(mount_entry_name(m), comp);
}

/**
 * `cached_hop`'s search of the mount table, under its lock: the mount the
 * name `comp` enters from `root`, a nameless one before one that covers the
 * node of that name, entered and held into `cur`, with `*stacked` set when
 * a mount is over its root. The node is `node`, which the caller looked
 * up, or when that is NULL the one an entry of `hop_memos` made at the
 * lookup count that reads now gives. 0; HOP_LOOKUP with nothing taken, when
 * neither gives the node, no nameless mount takes the name and a mount
 * covers a node of the root directory; or WALK_AGAIN with nothing taken.
 */
static int cached_hop_take(struct vfs_mount *root, const char *comp, const void *node,
                           struct vfs_ref *cur, int *stacked)
{
    struct vfs_mount *named = NULL, *over = NULL;
    uint64_t stamp = krffs_names_stamp();
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);
    int covers = 0;
    int i, rc;

    node = node ? node : hop_memo_find(comp, stamp);
    for (i = 1; i < mount_slots && !named; i++) {
        struct vfs_mount *m = mounts[i];

        covers |= m && m->state != VFS_FREE && m->parent == root && m->covered;
        if (cached_hop_match(m, root, comp, node) && mount_in_view(m)) {
            *(m->covered ? &over : &named) = m;
        }
    }
    over = named ? named : over;
    *stacked = over && mount_stacked(over);
    if (over) {
        rc = cached_take(over, over->root, cur);
    } else {
        rc = !node && covers ? HOP_LOOKUP : WALK_AGAIN;
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
    return rc;
}

/**
 * The node the name `comp`, of `len` bytes, names now in the root directory
 * of `root`, the KRFFS boot root, looked up under the big lock, which the
 * core needs, and kept in `hop_memos` with the lookup count read before the
 * lookup; or NULL for a name that is not there or a lookup that failed. The
 * boot root's lookup cache answers without a walk of the ring. KRFFS counts
 * no holds (`kfs_lookup`), so the node is compared, not held. May sleep.
 */
static void *cached_hop_node(struct vfs_mount *root, const char *comp, uint32_t len)
{
    struct hop_memo *e = hop_memo_slot(comp);
    void *found = NULL;
    uint64_t stamp;
    uint32_t flags;

    bkl_enter();
    stamp = krffs_names_stamp();
    if (root->type->ops->lookup(mount_base(root), root->root, comp, &found) != 0) {
        found = NULL;
    }
    bkl_exit();
    if (e && found) {
        flags = spin_lock_irqsave(&mount_table_lock);
        e->stamp = stamp;
        e->node = found;
        k_memcpy(e->name, comp, len + 1);
        spin_unlock_irqrestore(&mount_table_lock, flags);
    }
    return found;
}

static int cached_cross(struct vfs_ref *cur, int held);

/**
 * The first step of a walk without the big lock from `root`, the root
 * directory of the KRFFS boot root (`cached_hop_root`), whose names the name
 * cache does not keep: into the mount that `*path`, past its first slashes,
 * begins with the name of, as a lookup of that name would, with `*path` moved
 * past the name. That is a nameless mount entered by the name, as
 * `cached_named` finds one, or else the mount that covers the node the name
 * names now, which an entry of `hop_memos` gives while no name of the boot
 * root has changed since its lookup, and which is looked up
 * (`cached_hop_node`) only when no entry does and some mount covers a node of
 * the root directory; then the mounts over its root in turn (`cached_cross`),
 * which the hash, under the table's lock, finds whether there are. A mount's
 * recorded path is not trusted, since a rename through a namespace that does
 * not see the mount, or through a bind of the root, can move the node it
 * covers. The search check of the root directory, whose mode is 0755 whatever
 * its header says (`kfs_getattr`), passes for every caller. `root`, the
 * caller's root mount, a namespace's copy or a bind of the boot root among
 * them, is entered by the caller (`vfs_enter`), which keeps it from being
 * freed. 0 with `cur` entered and held, or WALK_AGAIN with nothing taken, for
 * a name no mount takes, `.` and `..` among them, a mount the walk may not
 * stand on (`cached_take`), and what `cached_cross` gives up. The caller
 * checks the places' sequence, which a change of a name of the boot root moves
 * too, before using the answer. May sleep (`cached_hop_node`, `cached_put`).
 */
static int cached_hop(struct vfs_mount *root, const char **path, struct vfs_ref *cur)
{
    const char *p = *path;
    char comp[VFS_NAME_MAX + 1];
    uint32_t len = 0;
    void *node;
    int stacked, rc;

    while (p[len] != '\0' && p[len] != '/') {
        len++;
    }
    if (len == 0 || len > VFS_NAME_MAX) {
        return WALK_AGAIN;
    }
    k_memcpy(comp, p, len);
    comp[len] = '\0';
    if (streq(comp, ".") || streq(comp, "..")) {
        return WALK_AGAIN;
    }
    rc = cached_hop_take(root, comp, NULL, cur, &stacked);
    if (rc == HOP_LOOKUP) {
        node = cached_hop_node(root, comp, len);
        rc = node ? cached_hop_take(root, comp, node, cur, &stacked) : WALK_AGAIN;
    }
    if (rc != 0) {
        return WALK_AGAIN;
    }
    if (stacked && cached_cross(cur, 1) != 0) {
        cached_put(cur->mnt, cur->node);
        vfs_leave(cur->mnt);
        return WALK_AGAIN;
    }
    *path = p + len;
    return 0;
}

/** Whether the walk may stand on `at`, found in its RCU read section: a node
 * of an active mount of a type `walk_cacheable` admits. */
static int cached_stands(const struct vfs_ref *at)
{
    return at->mnt && at->node && walk_starts(at->mnt, at->node) &&
           *(volatile const int *)&at->mnt->state == VFS_ACTIVE;
}

/** Move onto the root of `mnt`, found under a lock or in an RCU read section
 * that keeps the record, into `next`: entered and held with `held` set
 * (`cached_take`), and only looked at otherwise. 0, or WALK_AGAIN with
 * nothing taken for a mount the walk may not stand on, one being made or
 * unmounted among them. */
static int cached_reach(struct vfs_mount *mnt, int held, struct vfs_ref *next)
{
    void *root = rcu_dereference(void, mnt->root);

    if (held) {
        return cached_take(mnt, root, next);
    }
    next->mnt = mnt;
    next->node = root;
    return cached_stands(next) ? 0 : WALK_AGAIN;
}

/**
 * Move a walk without the big lock from `cur` onto the root of the mount
 * covering its node, and on through each mount made over that root in turn, as
 * Linux's `__follow_mount_rcu` does (fs/namei.c:1521-1563). The mount is found
 * on the chain of the hash for its parent and node (`mount_chain`), as
 * `mount_covering` finds it, with no lock: the read section keeps the records
 * of the chain, and with `held` set, for a walk that holds `cur`, the one it
 * moves to stays because it is entered (`cached_reach`). A chain that changed
 * meanwhile, or an empty one, is no answer until the places' sequence has been
 * checked. 0, with `cur` where a path through this place arrives; or
 * WALK_AGAIN, with `cur` on the last mount reached, for a mount the walk may
 * not stand on, one being unmounted among them, and for two that the caller's
 * namespace sees, between which `mount_covering` chooses under the big lock.
 * The caller checks that sequence before using the answer. With `held` it may
 * sleep, to drop a hold it moved off (`cached_put`).
 */
static int cached_cross(struct vfs_ref *cur, int held)
{
    for (;;) {
        struct vfs_mount *m, *over = NULL;
        struct vfs_ref next = {NULL, NULL};
        int rc = 0;

        rcu_read_lock();
        for (m = rcu_dereference(struct vfs_mount, *mount_chain(cur->mnt, cur->node)); m && rc == 0;
             m = rcu_dereference(struct vfs_mount, m->hash_next)) {
            if (m->state == VFS_FREE || m->state == VFS_MOUNTING || m->parent != cur->mnt ||
                m->covered != cur->node || !mount_in_view(m)) {
                continue;
            }
            rc = over ? WALK_AGAIN : 0;
            over = m;
        }
        if (over && rc == 0) {
            rc = cached_reach(over, held, &next);
        }
        rcu_read_unlock();
        if (rc != 0 || !over) {
            return rc;
        }
        if (held) {
            cached_put(cur->mnt, cur->node);
            vfs_leave(cur->mnt);
        }
        *cur = next;
    }
}

/** Copy one component, advance the path and return its length or an error. */
static int walk_component(const char **path, char *comp)
{
    const char *p = *path;
    uint32_t len = (uint32_t)k_part_len(p);

    if (len > VFS_NAME_MAX)
        return -ENAMETOOLONG;
    k_memcpy(comp, p, len);
    comp[len] = '\0';
    *path = p + len;
    return (int)len;
}

/* How a walk keeps the mounts and nodes it looks at: */
#define WALK_READS 0 /* by its RCU read section, which writes nothing and may not sleep */
#define WALK_KEEPS 1 /* each by a hold, with its mount entered, so that it may sleep */
#define WALK_BIG   2 /* so too, one step at a time, and asking the one sequence */
#define WALK_DONE  3 /* not at all: the walk has ended or given up, and holds nothing */

/* How many of the directories above it a walk keeps for `..`. */
#define WALK_DOTS 24

/* The directories a walk came down through without the big lock, nearest last,
 * so that a `..` climbs to the one it came from, as Linux's walk under RCU
 * climbs to `d_parent` (fs/namei.c:1968-2006). The oldest is let go when there
 * is no room. */
struct walk_dots {
    int n;
    struct vfs_ref up[WALK_DOTS];
};

/* What a walk keeps while it follows links: the two path pages, taken at the
 * first link (`walk_pages`), and the count of links. */
struct walk_links {
    char *linkpath;
    char *target;
    int count;
};

/*
 * One attempt at a path (`walk_run`): where it stands, what is left of the
 * path, and what it keeps. It begins under RCU and takes no hold and no lock,
 * as Linux's walk with LOOKUP_RCU does; it goes on with holds from a step that
 * may sleep (`walk_unlazy`), as Linux's does after `try_to_unlazy`
 * (fs/namei.c:840); and it goes in WALK_BIG for a step on a type that
 * `walk_cacheable` does not admit (`walk_big`), until it stands on one that it
 * does (`walk_small`). In WALK_BIG it has the big lock while a KRFFS is mounted
 * (`mounts_big`), whose nodes move under that lock and count no holds, and
 * without it stands on none. Nothing keeps a name, a mount or a root as the
 * walk found it: `seen` tells of their changes, and each answer, an error too,
 * stands only if there was none.
 */
struct walk {
    struct vfs_ref cur; /* where it stands; no mount before it has started */
    int mode;           /* WALK_READS, WALK_KEEPS, WALK_BIG or WALK_DONE */
    int big;            /* it began in WALK_BIG and stays there */
    int locked;         /* in WALK_BIG, it has the big lock (`walk_lock_big`) */
    int plain;          /* `walk_plain` may take steps for it */
    int cwd;            /* its relative path starts at the working directory */
    int cached;         /* it never takes the big lock (`vfs_resolve_cached`) */
    int no_page;        /* its path is known to be no page (`path_buf_start`) */
    int *kept_big;      /* 1 there when its answer leaves the big lock with the
                         * caller (`vfs_resolve_attrs`), or NULL */
    int flags;          /* VFS_WALK_ flags, WALK_UNMOUNT and WALK_SYNTH */
    int real;           /* judge the search checks by the real ids */
    int missing;        /* it ends at the missing name in `leaf` (VFS_WALK_CREATE) */
    struct walk_seen *seen;
    const char *p;    /* the path that is left */
    const char *last; /* in it, the leaf a parent walk ends before, or NULL */
    /* The directory of a table the path starts from, while the walk comes down
     * to it from its mount's root, and where its own names end in the path
     * (`walk_from_table`); else NULL. */
    const struct vfs_ref *down;
    const char *landing;
    char *leaf; /* the caller's room for a leaf or a missing name, or NULL */
    uint32_t leafcap;
    char comp[VFS_NAME_MAX + 1]; /* the name of the step under way (`walk_step`) */
    uint32_t dir_mode;           /* of the directory it stands on, from its search check */
    uint32_t hits;               /* the answers of the name cache, counted when it ends */
    struct walk_record *record;  /* or NULL */
    struct walk_rules rules;
    struct walk_name name;
    struct walk_links links;
    struct walk_dots dots;
};

/** Let go of `node`, on `mnt`, when the walk holds what it keeps. May sleep
 * then. */
static void walk_put(const struct walk *w, struct vfs_mount *mnt, void *node)
{
    if (w->mode == WALK_BIG) {
        node_put(mnt, node);
    } else if (w->mode == WALK_KEEPS) {
        cached_put(mnt, node);
    }
}

/** Let go of `at`, its node's hold and its mount's entry, when the walk holds
 * what it keeps, or do nothing for no mount. May sleep then. */
static void walk_drop(const struct walk *w, const struct vfs_ref *at)
{
    if (at->mnt && (w->mode == WALK_BIG || w->mode == WALK_KEEPS)) {
        walk_put(w, at->mnt, at->node);
        vfs_leave(at->mnt);
    }
}

/** Let go of the directories the walk holds for `..`. May sleep. */
static void walk_dots_put(struct walk *w)
{
    while (w->dots.n > 0) {
        w->dots.n--;
        walk_drop(w, &w->dots.up[w->dots.n]);
    }
}

/** Let go of every directory the walk keeps for `..`. May sleep when it holds
 * what it keeps. */
static void walk_dots_drop(struct walk *w)
{
    if (w->mode == WALK_READS) {
        w->dots.n = 0;
    } else if (w->dots.n > 0) {
        walk_dots_put(w);
    }
}

/** Let go of the oldest directory the walk keeps for `..`. May sleep. */
static void walk_dots_shift(struct walk *w)
{
    struct walk_dots *dd = &w->dots;

    walk_drop(w, &dd->up[0]);
    k_memmove(&dd->up[0], &dd->up[1], sizeof(dd->up[0]) * (WALK_DOTS - 1));
    dd->n--;
}

/** Keep where the walk stands, with its hold and its mount's entry if it has
 * them, for a `..`, letting the oldest go when there is no room. May
 * sleep. */
static __inline__ void walk_dots_push(struct walk *w)
{
    if (w->dots.n == WALK_DOTS) {
        walk_dots_shift(w);
    }
    w->dots.up[w->dots.n] = w->cur;
    w->dots.n++;
}

/** Enter the mount of `at` and hold its node, both found in the caller's RCU
 * read section, as Linux's `legitimize_path` does (fs/namei.c:768): 1, or 0
 * with nothing taken for a mount being unmounted or a node that is going. */
static int walk_grab(const struct vfs_ref *at)
{
    if (vfs_enter(at->mnt) != 0) {
        return 0;
    }
    if (!at->mnt->type->ops->hold_unless_gone(mount_base(at->mnt), at->node)) {
        vfs_leave(at->mnt);
        return 0;
    }
    return 1;
}

/**
 * `walk_unlazy`, which with `check` 0 leaves the check of what the walk has
 * read to a caller that makes it before it uses anything but the holds.
 */
static int walk_take_holds(struct walk *w, void *found, int check)
{
    struct walk_dots *dd = &w->dots;
    int stands, kept = 0, all;

    if (w->mode != WALK_READS) {
        return 0;
    }
    stands = !w->cur.mnt || walk_grab(&w->cur);
    while (stands && kept < dd->n && walk_grab(&dd->up[kept])) {
        kept++;
    }
    all = stands && kept == dd->n &&
          (!found || w->cur.mnt->type->ops->hold_unless_gone(mount_base(w->cur.mnt), found));
    rcu_read_unlock();
    w->mode = WALK_KEEPS;
    if (all && (!check || walk_seen_still(w->seen))) {
        return 0;
    }
    if (all && found) {
        walk_put(w, w->cur.mnt, found);
    }
    dd->n = kept;
    walk_dots_drop(w);
    if (stands) {
        walk_drop(w, &w->cur);
    }
    w->mode = WALK_DONE;
    return WALK_AGAIN;
}

/**
 * Take the walk `w` out of RCU: hold where it stands, each directory it keeps
 * for `..` and, when not NULL, `found`, a node it found on the mount it stands
 * on, and check that nothing the walk has read has changed since
 * (`walk_seen_still`), as Linux's `try_to_unlazy` does (fs/namei.c:840). 0,
 * with the walk in WALK_KEEPS, or where it was when it held them already; or
 * WALK_AGAIN, with the walk in WALK_DONE and `found` let go of. Nothing before
 * the last hold sleeps, and nothing after it relies on the read section. May
 * sleep, to let go of what it took.
 */
static int walk_unlazy(struct walk *w, void *found)
{
    return walk_take_holds(w, found, 1);
}

/** Put the walk `w` in WALK_BIG: while a KRFFS is mounted under the big lock,
 * with where it stands among the thread's walk holders (`walk_hold_add`). */
static void walk_lock_big(struct walk *w)
{
    w->locked = mounts_big();
    if (w->locked) {
        bkl_enter();
        walk_hold_add(&w->cur);
    }
    w->mode = WALK_BIG;
}

/** Give back what `walk_lock_big` took, but the big lock itself with `keep`:
 * whether that stays with the caller. */
static int walk_unlock_big(struct walk *w, int keep)
{
    if (!w->locked) {
        return 0;
    }
    walk_hold_drop(&w->cur);
    if (!keep) {
        bkl_exit();
    }
    return keep;
}

/**
 * Put the walk `w` in WALK_BIG (`walk_lock_big`), with holds on where it stands
 * and on `found` as `walk_unlazy` takes them; the directories it keeps for `..`
 * go, since in that mode it climbs by the type's own `..`. A keep is at hand
 * for an answer on a KRFFS (`walk_keep_spare`). What the walk has read is asked
 * for once, after that, and only by the one sequence, since every answer asks
 * in full (`walk_answer`). 0, at once for a walk in that mode; WALK_AGAIN for
 * one that never takes the big lock, which stays as it was, and when
 * something it has read changed while it waited; or -ENOMEM. A walk that still
 * comes down to its start (`walk_from_table`) goes again too. `found` stays
 * held but when the walk is in WALK_DONE. May sleep.
 */
static int walk_big(struct walk *w, void *found)
{
    int rc;

    if (w->mode == WALK_BIG) {
        return 0;
    }
    if (w->cached || w->down) {
        return WALK_AGAIN;
    }
    walk_dots_drop(w);
    rc = walk_take_holds(w, found, 0);
    if (rc != 0) {
        return rc;
    }
    walk_lock_big(w);
    rc = walk_keep_spare();
    return rc != 0 ? rc : walk_seen_calm(w->seen) ? 0 : WALK_AGAIN;
}

/** Take the walk out of WALK_BIG when it went there for a step (`walk_big`) and
 * now stands on a type that needs it no more, but on a type of tables, where a
 * name sent it there. */
static void walk_small(struct walk *w)
{
    if (!w->big && walk_cacheable(w->cur.mnt) && !walk_by_table(w->cur.mnt)) {
        (void)walk_unlock_big(w, 0);
        w->mode = WALK_KEEPS;
    }
}

/** Before a step of a walk that may be in WALK_BIG, which it leaves when it can
 * (`walk_small`): whether it must go again, since something changed while the
 * last step slept, or since it stands on a KRFFS that was mounted after it
 * asked for one (`walk_lock_big`), of whose nodes it may read nothing. */
static __inline__ int walk_big_moved(struct walk *w)
{
    if (w->mode != WALK_BIG) {
        return 0;
    }
    walk_small(w);
    return w->mode == WALK_BIG &&
           ((!w->locked && nodes_big(w->cur.mnt)) || !walk_seen_calm(w->seen));
}

/** Send the walk round again in WALK_BIG, to ask the one sequence
 * (`walk_seen_begin_all`), since what it is about to read has no count:
 * WALK_AGAIN. */
static int walk_whole(struct walk *w)
{
    w->seen->full = 1;
    return WALK_AGAIN;
}

/**
 * The walk gate's `event`, for a walk that may take the big lock; one that the
 * gate may stop takes its holds first, on `found` too (`walk_unlazy`). 0, or
 * WALK_AGAIN as that returns it. May sleep for a thread the gate is armed for.
 */
static int walk_event(struct walk *w, void *found, int event)
{
    if (!walk_gate_set() || w->cached || !walk_gate_armed()) {
        return 0;
    }
    if (walk_unlazy(w, found) != 0) {
        return WALK_AGAIN;
    }
    walk_gate(event);
    return 0;
}

/** Move a walk under the big lock to `node` of `mnt`, which it has entered:
 * hold the node, then let go of where the walk stood, whose put may sleep. */
static void walk_go_entered(struct walk *w, struct vfs_mount *mnt, void *node)
{
    struct vfs_ref was = w->cur, next;

    next.mnt = mnt;
    next.node = node;
    vfs_ref_hold(&next);
    w->cur = next;
    walk_drop(w, &was);
}

/** Move a walk under the big lock to `node` of `mnt`, which the caller keeps:
 * enter the mount and go there (`walk_go_entered`). 0; or with the walk
 * where it was WALK_AGAIN when an unmount was deciding about the mount
 * (`enter_again`) or something the walk read has changed, and else -EBUSY for a
 * mount that is not active. */
static int walk_go(struct walk *w, struct vfs_mount *mnt, void *node)
{
    if (vfs_enter(mnt) != 0) {
        return enter_again(mnt) || !walk_seen_calm(w->seen) ? WALK_AGAIN : -EBUSY;
    }
    walk_go_entered(w, mnt, node);
    return 0;
}

/** Move a walk under the big lock from the root of its mount to what that
 * mount is on, as the tree stands now: the directory it covers, or for a
 * nameless one the root directory of its parent. Under the tree lock the mount
 * keeps its parent and holds the directory. 0; -EBUSY for a parent that is not
 * active; or WALK_AGAIN when the mount has moved to where no walk climbs. May
 * sleep. */
static int walk_go_up(struct walk *w)
{
    struct vfs_ref was = w->cur, next;
    int rc = WALK_AGAIN;

    vfs_tree_lock();
    next.mnt = was.mnt->parent;
    if (next.mnt) {
        next.node = was.mnt->covered ? was.mnt->covered : next.mnt->root;
        rc = vfs_enter(next.mnt);
    }
    if (rc == 0) {
        vfs_ref_hold(&next);
        w->cur = next;
    }
    vfs_tree_unlock();
    if (rc == 0) {
        walk_drop(w, &was);
    }
    return rc;
}

/** `walk_cross` from the first mount that the walk may not judge or stand on
 * without the big lock: under it. */
static int walk_cross_big(struct walk *w)
{
    struct vfs_mount *m;
    int rc = walk_big(w, NULL);

    while (rc == 0 && (rc = covering_enter(w->cur.mnt, w->cur.node, &m)) == 0 && m) {
        walk_go_entered(w, m, m->root);
    }
    return rc;
}

/**
 * Move the walk, on a node it has just arrived at, onto the root of the mount
 * that covers it, and on through each mount over that root in turn, as Linux's
 * `__follow_mount_rcu` and `__traverse_mounts` do (fs/namei.c:1521-1563):
 * without the big lock while it can (`cached_cross`), and else under it. 0,
 * WALK_AGAIN, or -EBUSY for a mount that is not active.
 */
static __inline__ int walk_cross(struct walk *w)
{
    if (w->mode != WALK_BIG && cached_cross(&w->cur, w->mode == WALK_KEEPS) == 0) {
        return 0;
    }
    return walk_cross_big(w);
}

/** The root of the walk into `root`, not held: its anchor for a scoped walk,
 * else the caller's (`walk_root`). */
static void walk_root_of(const struct walk *w, struct vfs_ref *root)
{
    if (walk_anchor_root(&w->rules)) {
        *root = w->rules.scope->anchor;
    } else {
        walk_root(root);
    }
}

/** Whether `walk_hop` may take the next name of the walk, on the caller's root
 * `root`, found in its RCU read section: that is the KRFFS boot root, on which
 * only a walk under the big lock stands, and the walk has no rules, which judge
 * each step, is not at a parent walk's leaf, and is not made by a caller that
 * holds the big lock anyway. */
static int walk_hops(const struct walk *w, const struct vfs_ref *root)
{
    const char *p = w->p;

    if (!cached_hop_root(root->mnt, root->node) || w->rules.scope || w->rules.replay) {
        return 0;
    }
    while (*p == '/') {
        p++;
    }
    return !(w->last && p >= w->last) && !bkl_held();
}

/**
 * Step from the KRFFS boot root into the mount that the first name of an
 * absolute path enters (`cached_hop`). `root`, the caller's root mount, which
 * `walk_hops` allowed, is entered, and is left here. 0 with the walk moved
 * there; WALK_OTHER for a name that no mount takes; or WALK_AGAIN. May sleep.
 */
static int walk_hop(struct walk *w, struct vfs_mount *root)
{
    const char *p = w->p;
    struct vfs_ref next = {NULL, NULL};
    int rc = walk_take_holds(w, NULL, 0); /* `walk_seen_still` is asked at the end */

    while (*p == '/') {
        p++;
    }
    if (rc == 0) {
        rc = cached_hop(root, &p, &next) == 0 ? 0 : WALK_OTHER;
    }
    vfs_leave(root);
    if (rc != 0) {
        return rc;
    }
    walk_dots_drop(w);
    walk_drop(w, &w->cur);
    w->cur = next;
    walk_name_text(&w->name, w->p, p);
    w->p = p;
    return 0;
}

/**
 * Put the walk at its root, for an absolute path or link, with what it kept for
 * `..` let go, since a `..` climbs from the root now. The root's mount and node
 * are two words, read with no lock and taken only when neither the count of the
 * process's directories nor the places' sequence, one of which every change of
 * a root moves before it stores either, has moved since the walk began
 * (`walk_seen_places_still`), as Linux's `set_root` reads `fs->root` under
 * `fs->seq` (fs/namei.c:943-965); so every absolute link of a walk finds the
 * same root, as Linux's jumps to the `nd->root` it began with
 * (fs/namei.c:970-1000). 0, WALK_AGAIN, or -EBUSY. May sleep.
 */
static int walk_to_root(struct walk *w)
{
    struct vfs_ref root, was;
    int hop, rc = WALK_OTHER;

    if (w->mode != WALK_BIG) {
        rcu_read_lock();
        walk_root_of(w, &root);
        if (!walk_seen_places_still(w->seen)) {
            rc = WALK_AGAIN;
        } else if (cached_stands(&root)) {
            rc = w->mode == WALK_READS || walk_grab(&root) ? 0 : WALK_AGAIN;
        }
        hop = rc == WALK_OTHER && walk_hops(w, &root);
        if (hop && vfs_enter(root.mnt) != 0) {
            hop = 0;
            rc = WALK_AGAIN;
        }
        rcu_read_unlock();
        if (rc == 0) {
            walk_dots_drop(w);
            walk_drop(w, &w->cur);
            w->cur = root;
        } else if (hop) {
            rc = walk_hop(w, root.mnt);
        }
        if (rc != WALK_OTHER) {
            return rc;
        }
        rc = walk_big(w, NULL);
        if (rc != 0) {
            return rc;
        }
    }
    if (walk_anchor_root(&w->rules)) {
        return walk_go(w, w->rules.scope->anchor.mnt, w->rules.scope->anchor.node);
    }
    rc = vfs_root_take(&root);
    if (rc != 0) {
        return rc;
    }
    if (!walk_seen_places_still(w->seen)) {
        vfs_ref_release(&root);
        return WALK_AGAIN;
    }
    was = w->cur;
    w->cur = root;
    walk_drop(w, &was);
    return 0;
}

/** Put a walk under the big lock at the root of the mount table (`walk_top`),
 * found and entered in one read section, which keeps its record: 0, or
 * WALK_AGAIN or -EBUSY as `walk_go` answers. May sleep. */
static int walk_to_top(struct walk *w)
{
    struct vfs_mount *top;
    int rc;

    rcu_read_lock();
    top = walk_top();
    rc = vfs_enter(top);
    rcu_read_unlock();
    if (rc != 0) {
        return enter_again(top) || !walk_seen_calm(w->seen) ? WALK_AGAIN : -EBUSY;
    }
    walk_go_entered(w, top, top->root);
    return 0;
}

/** Put the walk, which reads, at the working directory of its process, two
 * words read as `walk_to_root` reads the root's, as Linux's `path_init` reads
 * `fs->pwd` under `fs->seq`: 0, or WALK_AGAIN for one that such a walk may not
 * stand on. */
static int walk_from_cwd(struct walk *w)
{
    const struct fs_struct *fs = current_proc ? current_proc->fs : NULL;
    struct vfs_ref at;

    at.mnt = fs ? rcu_dereference(struct vfs_mount, fs->cwd_mnt) : NULL;
    at.node = fs ? rcu_dereference(void, fs->cwd_node) : NULL;
    if (!walk_seen_places_still(w->seen) || !cached_stands(&at)) {
        return WALK_AGAIN;
    }
    w->cur = at;
    return 0;
}

static int table_dir_path(const struct vfs_ref *at, char *out);
static int table_dir_is(const struct vfs_ref *at, void *node);

/**
 * Start the walk of a path below `start`, a directory of /proc, /sys or /dev
 * that it may not stand on from the beginning (`walk_starts`), at the root of
 * the directory's mount, with the directory's own path there in front of the
 * path, in the page a link's target goes into (`walk_splice`). A `..`, a link
 * that climbs and a nameless mount below the directory are then found as in any
 * walk from that root, and `walk_landed` asks on the way whether the walk came
 * to that directory. 0; WALK_AGAIN; -ENOMEM; or WALK_OTHER, for a walk that
 * takes no names of a table by itself, one with rules or with a record of its
 * path, a path with no name in it, and a directory with no such path
 * (`table_dir_path`). May sleep.
 */
static int walk_from_table(struct walk *w, const struct vfs_ref *start)
{
    struct walk_links *lk = &w->links;
    struct vfs_ref root;
    int len;

    root.mnt = start->mnt;
    root.node = start->mnt->root;
    if (w->mode != WALK_READS || !(w->cached || (w->flags & VFS_WALK_TABLES)) ||
        !walk_by_table(root.mnt) || !cached_stands(&root) || w->rules.scope || w->rules.replay ||
        w->name.buf || vfs_path_names_start(w->p)) {
        return WALK_OTHER;
    }
    w->cur = root;
    if (!path_buf_ready(2) && walk_unlazy(w, NULL) != 0) {
        return WALK_AGAIN;
    }
    if (walk_pages(&lk->linkpath, &lk->target) != 0) {
        return -ENOMEM;
    }
    if (table_dir_path(start, lk->target) != 0) {
        return WALK_OTHER;
    }
    len = (int)k_strlen(lk->target);
    if (walk_splice(lk->linkpath, lk->target, len, w->p) != 0) {
        return WALK_OTHER;
    }
    w->p = lk->linkpath;
    w->last = w->last ? walk_last_comp(w->p) : NULL;
    w->down = start;
    w->landing = w->p + len;
    w->plain = 0;
    return 0;
}

/** Once the walk has come as far as its start's own names go
 * (`walk_from_table`): 0 when it stands on that directory, and WALK_AGAIN when
 * another has its path by now, or a mount. */
static int walk_landed(struct walk *w)
{
    const struct vfs_ref *start = w->down;

    if (!start || w->p < w->landing) {
        return 0;
    }
    w->down = NULL;
    return w->cur.mnt == start->mnt && table_dir_is(start, w->cur.node) ? 0 : WALK_AGAIN;
}

/**
 * Put the walk where its path starts: at `start`, which the caller holds, for a
 * relative path when that is given, or on its way there (`walk_from_table`), or
 * at the working directory (`w->cwd`), at the root of the mount table for one
 * that begins with two slashes (`walk_to_top`), and else at the walk's root
 * (`walk_to_root`). 0, WALK_AGAIN, -ENOMEM, or -EBUSY. May sleep.
 */
static int walk_start(struct walk *w, const struct vfs_ref *start)
{
    int top = w->p[0] == '/' && w->p[1] == '/' && !w->rules.scope;
    int rc;

    if (w->cwd) {
        return walk_from_cwd(w);
    }
    if (!top && (w->p[0] == '/' || !start)) {
        return walk_to_root(w);
    }
    if (!top && w->mode == WALK_READS && cached_stands(start)) {
        w->cur = *start;
        return 0;
    }
    rc = top ? WALK_OTHER : walk_from_table(w, start);
    rc = rc == WALK_OTHER ? walk_big(w, NULL) : rc;
    if (rc != 0 || w->down) {
        return rc;
    }
    return top ? walk_to_top(w) : walk_go(w, start->mnt, start->node);
}

/** `walk_search` once the walk holds where it stands. */
static int walk_search_held(struct walk *w)
{
    int rc = walk_unlazy(w, NULL);

    return rc != 0 ? rc : may_search(w->cur.mnt, w->cur.node, w->real, &w->dir_mode);
}

/** The search check of the directory the walk stands on (`may_search`), whose
 * mode goes into `w->dir_mode`: 0, its error, or WALK_AGAIN. An ACL that must
 * be read from the disk takes the walk out of RCU first. */
static __inline__ int walk_search(struct walk *w)
{
    int rc = -ECHILD;

    if (w->mode == WALK_READS) {
        rc = may_search_as(w->cur.mnt, w->cur.node, 1 | VFS_MAY_NOT_BLOCK, w->real, &w->dir_mode);
    }
    return rc != -ECHILD ? rc : walk_search_held(w);
}

/**
 * The name `comp` in the directory a walk without the big lock stands on, noted
 * in `w->seen` before it is read: by the type's `lookup_rcu`, or from the name
 * cache, whose answers `w->hits` counts, or for a name the cache does not have
 * from the type's `lookup`, whose answer the cache then keeps
 * (`dcache_lookup`), but under CACHED. That lookup may sleep, so the walk takes
 * its holds first and goes on with them, as Linux's leaves RCU before
 * `lookup_slow` (fs/namei.c `lookup_fast`). 0 with the node in `*found`, held
 * when the walk holds what it keeps; -ENOENT, another errno of the lookup, or
 * -EAGAIN for a name not in memory under CACHED and for one of a table
 * that the walk cannot take by itself (`lookup_name`); or WALK_AGAIN for a name
 * that is being changed (`dcache_seen`). May sleep.
 */
static int walk_lookup_free(struct walk *w, const char *comp, void **found)
{
    struct vfs_mount *base = mount_base(w->cur.mnt);
    const struct vfs_ops *ops = base->type->ops;
    int rc;

    rcu_read_lock();
    if (ops->lookup_rcu) {
        rc = dcache_seen(w->seen, base, w->cur.node, comp)
                 ? ops->lookup_rcu(base, w->cur.node, comp, found)
                 : -EBUSY;
    } else {
        rc = dcache_lookup_rcu(base, w->cur.node, comp, found, w->seen);
        w->hits += rc == 0 || rc == -ENOENT;
    }
    if (rc == 0 && w->mode == WALK_KEEPS && !ops->hold_unless_gone(base, *found)) {
        rc = -EAGAIN;
    }
    rcu_read_unlock();
    if (rc == 0 || rc == -ENOENT) {
        return rc;
    }
    if (rc != -EAGAIN || ops->lookup_rcu) {
        return WALK_AGAIN;
    }
    if (w->rules.resolve & VFS_RESOLVE_CACHED) {
        return -EAGAIN;
    }
    rc = walk_unlazy(w, NULL);
    return rc != 0 ? rc : dcache_lookup(base, w->cur.node, comp, found);
}

/** The name `comp` in the directory a walk under the big lock stands on, from
 * the name cache or the type, from the cache alone under CACHED
 * (`dcache_lookup_cached`), noted in `w->seen` before it is read, a name of the
 * KRFFS root by its changes, which are of WALK_PLACES. As `walk_lookup_free`
 * returns. May sleep. */
static int walk_lookup_big(struct walk *w, const char *comp, void **found)
{
    struct vfs_mount *base = mount_base(w->cur.mnt);
    int noted = base->type == &vfs_krffs_type ||
                (walk_cacheable(base) ? dcache_seen(w->seen, base, w->cur.node, comp)
                                      : walk_seen_others(w->seen));

    if (!noted) {
        return WALK_AGAIN;
    }
    return (w->rules.resolve & VFS_RESOLVE_CACHED)
               ? dcache_lookup_cached(base, w->cur.node, comp, found)
               : dcache_lookup(base, w->cur.node, comp, found);
}

/** Look the name `comp` up where the walk stands, `walk_lookup_free` or
 * `walk_lookup_big`, with the walk gate's WALK_GATE_LOOKUP after it. Under the
 * big lock the answer is used only when nothing changed while the type
 * slept. */
static int walk_lookup(struct walk *w, const char *comp, void **found)
{
    int rc =
        w->mode == WALK_BIG ? walk_lookup_big(w, comp, found) : walk_lookup_free(w, comp, found);

    if (rc == WALK_AGAIN || walk_event(w, rc == 0 ? *found : NULL, WALK_GATE_LOOKUP) != 0) {
        return WALK_AGAIN;
    }
    if (w->mode == WALK_BIG && !walk_seen_calm(w->seen)) {
        if (rc == 0) {
            walk_put(w, w->cur.mnt, *found);
        }
        return WALK_AGAIN;
    }
    return rc;
}

/**
 * Go on at the path in `w->links.linkpath`, a link's target in front of the
 * path after the link, from the walk's root for an `absolute` target, with the
 * walk gate's WALK_GATE_FOLLOW before the jump, and else from where the walk
 * stands. A walk that still comes down to its start (`walk_from_table`), whose
 * path has no links, goes again. 0, WALK_AGAIN, or the errors of `walk_target`
 * and `walk_to_root`.
 */
static int walk_spliced(struct walk *w, int absolute)
{
    int rc = w->down ? WALK_AGAIN : walk_target(&w->rules, &w->name, w->links.linkpath, absolute);

    if (rc != 0) {
        return rc;
    }
    w->p = w->links.linkpath;
    if (w->last) {
        w->last = walk_last_comp(w->p);
    }
    if (!absolute) {
        return 0;
    }
    rc = walk_event(w, NULL, WALK_GATE_FOLLOW);
    return rc != 0 ? rc : walk_to_root(w);
}

/**
 * The target of the link `found`, on the mount the walk stands on, into the
 * path page `w->links.target`, its length into `*len`: from the node when it
 * holds the target (`readlink_cached`), as Linux's walk under RCU reads
 * `i_link`, and otherwise by the type's `readlink`, for which the walk takes
 * its holds, as Linux's leaves RCU for a link that is not in memory
 * (fs/namei.c:1860-1870), and the big lock for a type that needs it. 0,
 * WALK_AGAIN, or a negative errno; `found` stays kept but when the walk is in
 * WALK_DONE. May sleep.
 */
static int walk_link_text(struct walk *w, void *found, int *len)
{
    struct vfs_mount *mnt = w->cur.mnt;
    const struct vfs_type *t = mnt->type;
    int n = -1, rc;

    if (w->mode != WALK_BIG && t->ops->readlink_cached) {
        n = t->ops->readlink_cached(mount_base(mnt), found, w->links.target, VFS_PATH_MAX);
    }
    if (n < 0) {
        rc = t->reads_unlocked ? walk_unlazy(w, found) : walk_big(w, found);
        if (rc != 0) {
            return rc;
        }
        n = t->ops->readlink(mount_base(mnt), found, w->links.target, VFS_PATH_MAX);
    }
    *len = n;
    return n < 0 ? n : 0;
}

/**
 * Put the target of the link `found`, on the mount the walk stands on, in front
 * of `rest`, the path after the link, in `w->links.linkpath`, with the walk's
 * path pages taken at its first link; `found` is let go of. The walk takes its
 * holds before a page it must ask the heap for and before a gate that may stop
 * it. 1 when the target is absolute, 0 when it is relative; WALK_AGAIN; or
 * -ELOOP past VFS_LINK_MAX links, -ENOENT for an empty target, -ENAMETOOLONG,
 * -ENOMEM, or the type's error. May sleep.
 */
static int walk_link_read(struct walk *w, void *found, const char *rest)
{
    struct walk_links *lk = &w->links;
    int len = 0, rc = 0;

    if (++lk->count > VFS_LINK_MAX) {
        rc = -ELOOP;
    } else if (walk_gate_armed() || (!lk->linkpath && !path_buf_ready(2))) {
        rc = walk_unlazy(w, found);
    }
    if (rc == 0 && walk_pages(&lk->linkpath, &lk->target) != 0) {
        rc = -ENOMEM;
    }
    rc = rc != 0 ? rc : walk_link_text(w, found, &len);
    walk_put(w, w->cur.mnt, found);
    return rc != 0 ? rc : walk_splice(lk->linkpath, lk->target, len, rest);
}

/** Follow the symbolic link `found` of attributes `st`, which the walk found
 * where it stands and named in its record, with `rest` the path after it, when
 * the walk's rules let it (`walk_follow_ok`). The walk gate's WALK_GATE_CACHED
 * comes once a walk that never takes the big lock has followed it. 0,
 * WALK_AGAIN, or a negative errno, with `found` let go of. May sleep. */
static int walk_follow(struct walk *w, void *found, const struct vfs_stat *st, const char *rest)
{
    int rc = walk_follow_ok(&w->rules, &w->cur, st, *rest != '\0', w->real);

    if (rc != 0) {
        walk_put(w, w->cur.mnt, found);
        return rc;
    }
    rc = walk_link_read(w, found, rest);
    if (rc != 0 && rc != 1) {
        return rc;
    }
    walk_name_add(&w->name, "..", 2);
    rc = walk_spliced(w, rc);
    if (rc == 0 && w->cached) {
        walk_gate(WALK_GATE_CACHED);
    }
    return rc;
}

/**
 * Keep what the caller asked for of the path's last name `leaf`, which is
 * `found` in the directory the walk stands on, with the attributes `st` when
 * the walk has read them: the entry of a file that is neither a directory nor
 * a link, a regular file, FIFO, socket or device node, whose descriptor
 * rebuilds its path from the entry, as an O_PATH one that a bind names through
 * /proc/self/fd does, and the attributes of the directory. A directory has its
 * own path (`vfs_node_path`), and a link is followed past or names no file. A
 * walk that never takes the big lock leaves an entry on a type that sets
 * `ns_serialised` (`cached_end_ok`) to one that may, keeps none of a type of
 * tables, whose open files have none, and of a file O_CREAT
 * opens in a sticky directory it notes that directory's mode and owner. The
 * entry comes from the heap and holds the directory, so the walk takes its
 * holds first, but none for a `..`, which no path has after its last name. 0,
 * WALK_AGAIN, or a negative errno, with `found` kept but when the walk is in
 * WALK_DONE. May sleep.
 */
static int walk_keep_last(struct walk *w, void *found, const char *leaf, const struct vfs_stat *st)
{
    const struct walk_record *r = w->record;
    struct vfs_mount *mnt = w->cur.mnt;
    struct vfs_stat own;
    int boot = mnt->type == &vfs_krffs_type && mount_base(mnt) == vfs_root_mount();
    int entry = r && r->entry && !boot;
    int rc = 0;

    if (entry && !st) {
        rc = walk_attrs(mnt, found, &own);
        st = &own;
    }
    entry = entry && rc == 0 && !VFS_IS_DIR(st->mode) && (st->mode & VFS_S_IFMT) != VFS_S_IFLNK;
    if (entry && w->cached) {
        entry = !walk_by_table(mnt) && cached_end_ok(mnt, w->flags, 1);
    }
    if (rc != 0 || (!entry && !(r && r->dir))) {
        return rc;
    }
    walk_dots_drop(w);
    rc = walk_take_holds(w, found, !entry); /* the capture checks */
    if (rc == 0 && entry) {
        rc = vfs_name_capture_at(&w->cur, leaf, w->seen, r->entry);
        rc = rc == -EAGAIN ? WALK_AGAIN : rc;
    }
    if (rc == 0 && r->dir) {
        rc = vfs_getattr(mnt, w->cur.node, r->dir);
    }
    if (rc == 0 && w->cached && (w->flags & VFS_WALK_CREATE) && (w->dir_mode & 01000u)) {
        rc = vfs_getattr(mnt, w->cur.node, &own);
        w->seen->dir_mode = own.mode;
        w->seen->dir_uid = own.uid;
    }
    return rc;
}

static int proc_walk_dot(const struct vfs_ref *cur, const char *p);
static int proc_walk_parent(struct walk *w);
static int walk_leaves_link(const struct walk *w, const void *found);
static int proc_walk_rest(const struct vfs_ref *cur, const char *p, uint32_t len, void **node,
                          const char **left, int real);

/**
 * Move the walk to `found`, which it keeps, on the mount it stands on, and
 * across the mounts over it (`walk_cross`). The directory it leaves is kept for
 * a `..` when `more` of the path comes and the walk has not the big lock, and
 * let go of otherwise. A file bound over the last name is the bind's root, on
 * another mount, which the entry recorded for the name does not name, so a
 * crossing drops what was recorded, as Linux's `__follow_mount_rcu` replaces
 * the mount and the dentry together (fs/namei.c:1544-1556). 0, or as
 * `walk_cross` returns, with `found` let go of when the walk could not move.
 */
static int walk_down(struct walk *w, void *found, int more)
{
    struct vfs_mount *from = w->cur.mnt;
    int rc;

    if (!more || w->mode == WALK_BIG) {
        walk_put(w, from, w->cur.node);
    } else if (w->mode == WALK_KEEPS && vfs_enter(from) != 0) {
        walk_put(w, from, found);
        return WALK_AGAIN;
    } else {
        walk_dots_push(w);
    }
    w->cur.node = found;
    rc = walk_cross(w);
    if (rc == 0 && w->cur.mnt != from) {
        walk_record_clear(w->record, 1);
    }
    return rc;
}

/** Whether the walk looks up the names of the tables of /proc, /sys or /dev it
 * stands on by itself, one at a time and without the big lock (`lookup_name`),
 * until a name sends it to that lock (`walk_step`): for a caller that takes a
 * node of theirs (VFS_WALK_TABLES), and in a walk that never takes that lock
 * (`vfs_resolve_cached`), which may go through them to a mount below, as the
 * path of a file in /dev/shm does, and still ends on none of their nodes for
 * any other caller (`cached_end_ok`). */
static int walk_tables(const struct walk *w)
{
    return w->mode != WALK_BIG && (w->cached || (w->flags & VFS_WALK_TABLES)) &&
           walk_by_table(w->cur.mnt);
}

static int synth_walk_mode(struct vfs_mount *mnt, void *node, struct vfs_stat *st);

/**
 * Go on from `found`, the node of the name `comp` that the walk looked up
 * where it stands: through a symbolic link when more of the path comes after
 * it, or at the end unless the walk has VFS_WALK_NOFOLLOW (`walk_follow`), and
 * else to the node, once what the caller asked for of the last name is kept
 * (`walk_keep_last`). 0, WALK_AGAIN, or a negative errno, with `found` let go
 * of.
 */
static int walk_found(struct walk *w, const char *comp, void *found)
{
    const struct vfs_ops *ops = w->cur.mnt->type->ops;
    const struct vfs_stat *known = NULL;
    const char *rest = w->p;
    struct vfs_stat st;
    int rc = 0;

    while (*rest == '/') {
        rest++;
    }
    if (ops->readlink && ops->getattr) {
        rc = walk_tables(w) ? synth_walk_mode(w->cur.mnt, found, &st)
                            : walk_attrs(w->cur.mnt, found, &st);
        known = &st;
        if (rc == 0 && (st.mode & VFS_S_IFMT) == VFS_S_IFLNK &&
            (*rest || !(w->flags & VFS_WALK_NOFOLLOW))) {
            return walk_follow(w, found, &st, rest);
        }
    }
    if (rc == 0 && !*rest) {
        rc = walk_keep_last(w, found, comp, known);
    }
    if (rc != 0) {
        walk_put(w, w->cur.mnt, found);
        return rc;
    }
    return walk_down(w, found, *rest != '\0');
}

/* `cached_named`'s answer for a nameless mount it found. */
#define WALK_NAMED 3

/** Whether a name of the path `p` is `.` or `..`. */
static int path_has_dots(const char *p)
{
    while (*p) {
        while (*p == '/') {
            p++;
        }
        if (p[0] == '.' && (!p[1] || p[1] == '/' || (p[1] == '.' && (!p[2] || p[2] == '/')))) {
            return 1;
        }
        while (*p && *p != '/') {
            p++;
        }
    }
    return 0;
}

/**
 * Whether the name `at` a nameless mount is entered by is `comp`, or for one of
 * several names, as kernel/debug is in /sys, `comp` and the first names of
 * `rest`, the path that is left: 1, with what is left after them in `*left`; 0
 * when the path names something else; or -1 when it begins with `comp` and may
 * come to the mount by a `.` or a `..` later on, which is not judged here. No
 * link of /sys leads to such a name through a `..`.
 */
static int name_enters(const char *at, const char *comp, const char *rest, const char **left)
{
    const char *p = rest;

    while (*comp && *at == *comp) {
        at++;
        comp++;
    }
    if (*comp || (*at && *at != '/')) {
        return 0;
    }
    while (*at == '/') {
        for (at++; *p == '/'; p++) {
        }
        while (*at && *at != '/' && *at == *p) {
            at++;
            p++;
        }
        if ((*at && *at != '/') || (*p && *p != '/')) {
            return path_has_dots(rest) ? -1 : 0;
        }
    }
    *left = p;
    return 1;
}

/**
 * Find the nameless mount that `comp`, with the names after it for one of
 * several (`name_enters`), names from the root directory `w` stands on, as
 * `mount_named` does, for a walk without the big lock: the mount and its root,
 * into `next` as `cached_reach` gives them, and the path left after its names
 * into `*left`. The mounts on that one are read from its list with no lock, and
 * only when it has a nameless one: the read section keeps the records and their
 * names, and the places' sequence, which the caller checks before using the
 * answer, moves with each change of the list, a name or a view. WALK_NAMED with
 * `next` given; 0 when no such mount is there, and the name is looked up as any
 * other; or WALK_AGAIN, with nothing taken, for a mount the walk may not stand
 * on, one being unmounted among them, which may stay, for two that the caller's
 * namespace sees, between which `mount_named` chooses, and for a walk that ends
 * before a leaf, which may be the mount's name.
 */
static int cached_named(const struct walk *w, const char *comp, struct vfs_ref *next,
                        const char **left)
{
    const struct vfs_mount *mnt = w->cur.mnt;
    struct vfs_mount *m, *found = NULL;
    int rc = 0;

    if (!*(volatile const uint32_t *)&mnt->nameless) {
        return 0;
    }
    rcu_read_lock();
    for (m = rcu_dereference(struct vfs_mount, mnt->children); m && rc == 0;
         m = rcu_dereference(struct vfs_mount, m->sibling)) {
        int state = *(volatile const int *)&m->state;
        int takes = m->covered ? 0 : name_enters(mount_entry_name(m), comp, w->p, left);

        if (state == VFS_FREE || state == VFS_MOUNTING || m->parent != mnt || !takes ||
            !mount_in_view(m)) {
            continue;
        }
        rc = found || takes < 0 || (*left != w->p && w->last) ? WALK_AGAIN : 0;
        found = m;
    }
    if (found && rc == 0) {
        rc = cached_reach(found, w->mode == WALK_KEEPS, next) == 0 ? WALK_NAMED : WALK_AGAIN;
    }
    rcu_read_unlock();
    return rc;
}

/**
 * Go on from the root `next` of the nameless mount that `comp` and the names
 * before `left` enter from the root directory the walk stands on
 * (`cached_named`). That directory is kept for a `..`, but for a mount of
 * several names, whose `..` is the directory of the last of them, which the
 * walk has not been to: it keeps none, and such a `..` goes to `walk_up_mount`.
 * 0, or `walk_cross`'s error. May sleep.
 */
static int walk_into_named(struct walk *w, const char *comp, const struct vfs_ref *next,
                           const char *left)
{
    const char *p = w->p;

    walk_name_add(&w->name, comp, (uint32_t)k_strlen(comp));
    if (left == p) {
        walk_dots_push(w);
    } else {
        walk_dots_drop(w);
        walk_drop(w, &w->cur);
    }
    while (p < left) {
        const char *part = p;

        while (p < left && *p != '/') {
            p++;
        }
        walk_name_add(&w->name, part, (uint32_t)(p - part));
        while (p < left && *p == '/') {
            p++;
        }
    }
    w->p = left;
    w->cur = *next;
    return walk_cross(w);
}

/**
 * Enter the nameless mount that `comp` names from its parent's root directory,
 * when the walk stands on one, and cross the mounts over its root, as /dev/shm
 * is entered from /dev: without the big lock while it can (`cached_named`), and
 * under it (`named_enter`) for one the walk may not judge or stand on so. 0;
 * WALK_OTHER for a name of no such mount; -EAGAIN for one that the walk of a
 * table cannot take by itself; WALK_AGAIN; or -EBUSY.
 */
static int walk_named(struct walk *w, const char *comp)
{
    struct vfs_ref next = {NULL, NULL};
    const char *left = w->p;
    struct vfs_mount *m;
    int rc;

    if (w->cur.node != w->cur.mnt->root) {
        return WALK_OTHER;
    }
    if (w->mode != WALK_BIG) {
        rc = cached_named(w, comp, &next, &left);
        if (rc == 0) {
            return WALK_OTHER;
        }
        if (rc == WALK_NAMED) {
            return walk_into_named(w, comp, &next, left);
        }
        rc = walk_tables(w) ? -EAGAIN : walk_big(w, NULL);
        if (rc != 0) {
            return rc;
        }
    }
    rc = named_enter(w->cur.mnt, comp, (uint32_t)k_strlen(comp), &m);
    if (rc != 0 || !m) {
        return rc != 0 ? rc : WALK_OTHER;
    }
    walk_name_add(&w->name, comp, (uint32_t)k_strlen(comp));
    walk_go_entered(w, m, m->root);
    return walk_cross(w);
}

/**
 * Take a `..` at the root of a mount that is not the walk's root and that the
 * walk did not come to from above. At a mount over a directory the `..` runs
 * again at that directory, in the parent mount, since the mount's root replaces
 * it; the names above the directory are not among those the walk has read, so
 * the walk goes under the big lock and asks the one sequence (`walk_whole`). A
 * nameless mount is entered by name from its parent's root directory, so `..`
 * at its root is that directory and is used up there: the walk crosses the
 * mounts over it, as Linux's `handle_dots` steps into the parent through
 * `handle_mounts` (fs/namei.c:2040-2056), but for a mount entered by more than
 * one name, whose names before its last the parent's type takes from there
 * (`nameless_up`). 0, WALK_AGAIN, or a negative errno.
 */
static int walk_up_mount(struct walk *w)
{
    struct vfs_mount *m = w->cur.mnt;
    int rc, spliced;

    if (m->covered) {
        if (!w->big) {
            return walk_whole(w);
        }
        w->p -= 2;
        return walk_go_up(w);
    }
    rc = walk_big(w, NULL);
    if (rc != 0) {
        return rc;
    }
    spliced = nameless_up(m, &w->name, &w->p, &w->last, &w->links.linkpath, &w->links.target);
    if (spliced < 0) {
        return spliced;
    }
    rc = walk_go_up(w);
    return rc != 0 || spliced ? rc : walk_cross(w);
}

/**
 * Take a `..`, which the walk's rules may refuse (`walk_dotdot_ok`), with the
 * walk gate's WALK_GATE_DOTDOT before it: stay at the walk's root, and at the
 * root of a mount with no parent, the root mount or a mount namespace's copy of
 * it, above which there is nothing, whatever root the walk has; climb to the
 * directory the walk came down from and cross the mounts over it, as Linux's
 * `handle_dots` does (fs/namei.c:2040-2056), or with none to the parent a
 * directory of /proc keeps (`proc_walk_parent`); or leave a mount by its root
 * (`walk_up_mount`). A kept directory is the parent only while neither the name
 * the walk came down by nor a mount has changed since, which the walk's end
 * checks with the rest of what it has read, as Linux checks the directory's
 * sequence and `mount_lock` (fs/namei.c:1994). 0; WALK_AGAIN; a negative errno;
 * or WALK_OTHER for a `..` the caller looks up as a name, which only a walk
 * that asks the one sequence does, since the names above where a walk began are
 * not among those it has read.
 */
static int walk_up(struct walk *w)
{
    struct vfs_ref root;
    int rc = walk_event(w, NULL, WALK_GATE_DOTDOT);

    if (rc != 0) {
        return rc;
    }
    walk_root_of(w, &root);
    if (!walk_seen_places_still(w->seen)) {
        return WALK_AGAIN;
    }
    rc = walk_dotdot_ok(&w->rules, &w->cur, &root, !w->rules.scoped || walk_seen_still(w->seen));
    if (rc != 0) {
        return rc;
    }
    if ((w->cur.mnt == root.mnt && w->cur.node == root.node) ||
        (!w->cur.mnt->parent && w->cur.node == w->cur.mnt->root)) {
        return 0;
    }
    if (w->dots.n == 0 && proc_walk_parent(w)) {
        walk_name_add(&w->name, "..", 2);
        return 0;
    }
    if (w->dots.n > 0) {
        walk_name_add(&w->name, "..", 2);
        walk_drop(w, &w->cur);
        w->dots.n--;
        w->cur = w->dots.up[w->dots.n];
        return walk_cross(w);
    }
    if (w->cur.node == w->cur.mnt->root) {
        return walk_up_mount(w);
    }
    return w->big ? WALK_OTHER : walk_whole(w);
}

static int synth_past_present(const struct vpath *vp);

/** The error of a path that goes on past the file of a table the walk
 * stands on: -ENOTDIR, or -ENOENT for a file that is not there, since a name of
 * /dev is looked up as a device's whether or not the device is there. */
static int walk_past_file(const struct walk *w)
{
    return synth_past_present(vfs_synth_vpath(w->cur.mnt, w->cur.node)) ? -ENOTDIR : -ENOENT;
}

/**
 * Take one name of the path, after the search check of the directory the walk
 * stands on: `.`, `..` (`walk_up`), a nameless mount (`walk_named`), or a name
 * the walk looks up and goes on from (`walk_found`). A last name that is not
 * there ends a walk that may create it, with the name in `w->leaf`. A name of a
 * table that the walk cannot take by itself, a link of /proc to follow to its
 * object among them (`walk_leaves_link`), is left to the type, which takes it
 * with the rest of the path under the big lock (`walk_rest`). 0, WALK_ENDS,
 * WALK_AGAIN, or a negative errno.
 */
static int walk_step(struct walk *w)
{
    char *comp = w->comp;
    void *found = NULL;
    int len, rc = walk_search(w);

    if (rc != 0) {
        return rc == -ENOTDIR && walk_tables(w) ? walk_past_file(w) : rc;
    }
    len = walk_component(&w->p, comp);
    if (len < 0) {
        return len;
    }
    if (comp[0] == '.' && comp[1] == '\0') {
        return 0;
    }
    rc = comp[0] == '.' && comp[1] == '.' && comp[2] == '\0' ? walk_up(w) : walk_named(w, comp);
    if (rc != WALK_OTHER && !(rc == -EAGAIN && walk_tables(w))) {
        return rc;
    }
    rc = rc == WALK_OTHER ? walk_lookup(w, comp, &found) : rc;
    if (rc == 0 && walk_tables(w) && walk_leaves_link(w, found)) {
        walk_put(w, w->cur.mnt, found);
        rc = -EAGAIN;
    }
    if (rc == -EAGAIN && walk_tables(w)) {
        w->p -= len;
        return walk_big(w, NULL);
    }
    if (w->leaf && walk_creates(rc, w->flags, w->p)) {
        k_memcpy(w->leaf, comp, (uint32_t)len + 1); /* VFS_NAME_MAX + 1 bytes */
        w->missing = 1;
        return WALK_ENDS;
    }
    if (rc != 0) {
        return rc;
    }
    if (w->name.buf) {
        walk_name_add(&w->name, comp, (uint32_t)len);
    }
    return walk_found(w, comp, found);
}

static int walk_exe(struct walk *w, void *found);
static int walk_object(struct walk *w, void *found);

/**
 * Judge the answer `*rc` a type that takes the rest of a path gave for the
 * path that is left, with the node `found` held for 0, VFS_STEP and VFS_LINK,
 * and the mount `found` entered for VFS_ENTER: 1, with `found` let go of, when
 * something the walk has read changed while the type slept, as it may in its
 * page allocation, for the walk to start again; else 0, with `*rc` VFS_CLIMB,
 * `*left` at what is left and `found` let go of when the walk gate's fault is
 * armed for the caller at its mount's root (`walk_gate_fault`),
 * which `walk_rest_back` then answers with -EIO.
 */
static int walk_rest_judge(const struct walk *w, int *rc, void *found, const char **left)
{
    int stale;

    if (*rc < 0) {
        return 0;
    }
    stale = !walk_seen_calm(w->seen);
    if (!stale && (w->cur.node != w->cur.mnt->root || !walk_gate_fault())) {
        return 0;
    }
    if (*rc == VFS_ENTER) {
        vfs_leave(found);
    } else if (*rc == 0 || *rc == VFS_STEP || *rc == VFS_LINK) {
        node_put(w->cur.mnt, found);
    }
    if (stale) {
        return 1;
    }
    *rc = VFS_CLIMB;
    *left = w->p;
    return 0;
}

/**
 * Go on at `left`, which a type that takes the rest of a path handed back
 * with VFS_CLIMB or VFS_ROOT, from the root of its mount
 * (`walk_to_mount_root`): 0, or -EIO when the walk was at that root already and
 * the type used up nothing, a fault of the type that would hand the same back
 * for ever.
 */
static int walk_rest_back(struct walk *w, const char *left)
{
    if (left == w->p && w->cur.node == w->cur.mnt->root) {
        return -EIO;
    }
    w->p = left;
    walk_to_mount_root(&w->cur);
    return 0;
}

/**
 * Follow the text link `found` that a type taking the rest of a path found in
 * the part of it from `from` to where the path that is left begins. The walk
 * goes on from where it handed that part over, so a relative target, which
 * Linux reads from the link's directory, gets the part before the link's name
 * in front of it, as a link made under /dev, /dev/char/13:64 to
 * ../input/event0, needs. 0, WALK_AGAIN, or the errors of `walk_link_read` and
 * `walk_spliced`.
 */
static int walk_rest_link(struct walk *w, void *found, const char *from)
{
    char dir[256];
    const char *s = w->p;
    char *linkpath;
    uint32_t dlen, tl;
    int rc;

    while (s > from && s[-1] == '/') {
        s--;
    }
    while (s > from && s[-1] != '/') {
        s--;
    }
    dlen = (uint32_t)(s - from);
    if (dlen >= sizeof(dir)) {
        node_put(w->cur.mnt, found);
        return -ENAMETOOLONG;
    }
    k_memcpy(dir, from, dlen);
    rc = walk_link_read(w, found, w->p);
    if (rc != 0 && rc != 1) {
        return rc;
    }
    linkpath = w->links.linkpath;
    if (rc == 0) {
        tl = (uint32_t)k_strlen(linkpath);
        if (dlen + tl + 1 > VFS_PATH_MAX) {
            return -ENAMETOOLONG;
        }
        k_memmove(linkpath + dlen, linkpath, tl + 1);
        k_memcpy(linkpath, dir, dlen);
    }
    return walk_spliced(w, rc);
}

/**
 * Go on from the node `found` that a type taking the rest of a path gave with
 * `how`, 0 or VFS_LINK, for the part of it from `from` to where the path that
 * is left begins: to the object or the program of a link of /proc, through a
 * link the walk follows, or to the node, where the walk ends
 * (`walk_rest_kind`). 0, WALK_ENDS, WALK_AGAIN, or a negative errno, with
 * `found` let go of.
 */
static int walk_rest_found(struct walk *w, const char *from, void *found, int how)
{
    struct vfs_mount *mnt = w->cur.mnt;
    const struct vpath *vp = vfs_synth_vpath(mnt, found);
    int kept = walk_sys_link_kept(vp, how, w->flags, w->p);
    int kind = kept ? 0 : walk_rest_kind(vp, how, mnt, found, w->last != NULL, w->flags);
    int program = kind == WALK_REST_LINK && vp->kind == VNODE_PROC_EXE;
    int rc = walk_rest_follow_ok(&w->rules, mnt, vp, kind, w->flags, &w->links.count);

    if (rc != 0) {
        node_put(mnt, found);
        return rc;
    }
    if (kind == WALK_REST_THROUGH || (kind == WALK_REST_LINK && !program)) {
        return walk_rest_link(w, found, from);
    }
    walk_name_text(&w->name, from, w->p);
    if (kind == WALK_REST_OBJECT) {
        return walk_object(w, found);
    }
    if (program) {
        rc = walk_exe(w, found);
        return rc != 0 ? rc : WALK_ENDS;
    }
    ref_move_node(&w->cur, found);
    return WALK_ENDS;
}

/**
 * Hand what is left of the path to the type the walk stands on, which takes it
 * in one call: all of it, or for a parent walk the part before the leaf, and
 * when that part is empty the walk ends where it stands. On the type's
 * VFS_CLIMB or VFS_ROOT the walk goes on at the mount's root directory with
 * what the type left: a `..` that climbs, or the name of a nameless mount
 * there. 0, WALK_ENDS, WALK_AGAIN, or a negative errno.
 */
static int walk_rest(struct walk *w)
{
    const char *from = w->p, *left = NULL;
    uint32_t len = walk_rest_len(from, w->last);
    struct vfs_mount *m;
    void *found;
    int rc;

    if (len == 0) {
        return WALK_ENDS;
    }
    rc = proc_walk_rest(&w->cur, from, len, &found, &left, w->real);
    if (walk_rest_judge(w, &rc, found, &left)) {
        return WALK_AGAIN;
    }
    if (rc < 0) {
        return rc;
    }
    if (rc == VFS_CLIMB || rc == VFS_ROOT) {
        return walk_rest_back(w, left);
    }
    if (rc == VFS_STEP || rc == VFS_ENTER) {
        walk_name_text(&w->name, from, left);
        w->p = left;
        if (rc == VFS_STEP) {
            ref_move_node(&w->cur, found);
            return 0;
        }
        m = found;
        walk_go_entered(w, m, m->root);
        return walk_cross(w);
    }
    w->p = rc == VFS_LINK ? left : from + len;
    return walk_rest_found(w, from, found, rc);
}

/** Whether the type the walk stands on takes what is left of the path in one
 * call: not the name of a nameless mount or a `..` at its mount's root, nor a
 * `.` or `..` in a directory of /proc, which the ordinary step takes. */
static int walk_takes_rest(const struct walk *w)
{
    return w->cur.mnt->type->ops->lookup_rest && !walk_tables(w) && !named_in_rest(&w->cur, w->p) &&
           !climbs(&w->cur, w->p) && !proc_walk_dot(&w->cur, w->p);
}

/** Whether every caller may search the directory `node` of `base`, a mount's
 * base, with the attributes `st`: each class of its mode has the bit and it
 * has no access list that takes it from one, as Linux's
 * `acl_permission_check` asks first. */
static int search_by_all(struct vfs_mount *base, void *node, const struct vfs_stat *st)
{
    int (*check)(struct vfs_mount *, void *, int, int) = base->type->ops->check_acl;

    return (st->mode & (VFS_S_IFMT | 0111u)) == (VFS_S_IFDIR | 0111u) &&
           (!base->sb_posixacl || !check || check(base, node, 1 | VFS_MAY_NOT_BLOCK, 0) == -EAGAIN);
}

/** Whether a mount may stand on the node `node` of `mnt`, in an RCU read
 * section. */
static int node_covered(const struct vfs_mount *mnt, const void *node)
{
    const struct vfs_mount *m = rcu_dereference(struct vfs_mount, *mount_chain(mnt, node));

    while (m && (m->parent != mnt || m->covered != node)) {
        m = rcu_dereference(struct vfs_mount, m->hash_next);
    }
    return m != NULL;
}

/** Whether a walk that reads may take plain steps where it stands
 * (`walk_plain`): on a type whose attributes and names are read in the RCU
 * section, with no armed gate, and not at a root that a nameless mount is
 * entered from. */
static __inline__ int walk_plain_here(const struct vfs_mount *mnt, const void *node)
{
    return mnt->type->ops->walk_attrs && !mnt->type->ops->lookup_name && current_proc &&
           !walk_gate_set() && (node != mnt->root || !*(volatile const uint32_t *)&mnt->nameless);
}

/** Whether the walk may search the directory it stands on, with the attributes
 * `st`, by what is in memory; 0 also when that does not say. */
static __inline__ int walk_plain_search(const struct walk *w, struct vfs_mount *base,
                                        const struct vfs_stat *st)
{
    return (!base->permission && search_by_all(base, w->cur.node, st)) ||
           may_search_as(w->cur.mnt, w->cur.node, 1 | VFS_MAY_NOT_BLOCK, w->real, NULL) == 0;
}

/** Whether a plain step may go to a node with the attributes `st`: a directory,
 * or for the path's `last` name anything but a link to follow, for which
 * `follow` is set. */
static __inline__ int walk_plain_to(const struct vfs_stat *st, int last, int follow)
{
    return last ? !follow || (st->mode & VFS_S_IFMT) != VFS_S_IFLNK : VFS_IS_DIR(st->mode);
}

/** The name p[0..len) of the path in the directory where the walk stands, on
 * the mount `base`, for `walk_plain`: from the name cache, where it stands in
 * the path, or by the type's `lookup_rcu`, which takes a copy. As
 * `dcache_step_rcu` answers and notes it. */
static __inline__ int walk_plain_name(struct walk *w, struct vfs_mount *base, const char *p,
                                      size_t len, void **found)
{
    const struct vfs_ops *ops = base->type->ops;
    uint32_t n = w->seen->n;
    int rc;

    if (!ops->lookup_rcu) {
        return dcache_step_rcu(base, w->cur.node, p, (uint32_t)len, found, w->seen);
    }
    k_memcpy(w->comp, p, len);
    w->comp[len] = '\0';
    rc = dcache_seen(w->seen, base, w->cur.node, w->comp)
             ? ops->lookup_rcu(base, w->cur.node, w->comp, found)
             : -EBUSY;
    if (rc != 0 && rc != -ENOENT) {
        w->seen->n = n;
    }
    return rc;
}

/** The plain step to `found`, with the attributes `st`, the path's last name
 * p[0..len), of which the caller keeps something: as `walk_found` ends a
 * path. */
static int walk_plain_last(struct walk *w, void *found, const char *p, size_t len,
                           const struct vfs_stat *st)
{
    int rc;

    k_memcpy(w->comp, p, len);
    w->comp[len] = '\0';
    rc = walk_keep_last(w, found, w->comp, st);
    if (rc != 0) {
        walk_put(w, w->cur.mnt, found);
        return rc;
    }
    return walk_down(w, found, 0);
}

/**
 * The plain steps of a walk that reads, which are nearly all of a path's: down
 * through directories whose names are in memory (`walk_plain_name`), on one
 * mount, and to the last name. Each reads and notes what `walk_step` does. It
 * stops before a step with something to it: a link, `.` or `..`, a name that is
 * not in memory, a search that memory does not allow; and once it is on another
 * mount. For a walk that has no rules and records no path (`w->plain`), with
 * the path at the beginning of a name. 0 with the path there again, after its
 * slashes or at its end; -ENOENT for a name known to be absent; or what
 * `walk_keep_last` and `walk_down` return.
 */
static int walk_plain(struct walk *w)
{
    struct vfs_mount *mnt = w->cur.mnt, *base = mount_base(mnt);
    const struct vfs_ops *ops = mnt->type->ops;
    const struct walk_record *r = w->record;
    int keeps = r && (r->entry || r->dir), follow = !(w->flags & VFS_WALK_NOFOLLOW);
    int cached = !ops->lookup_rcu, rc;
    struct vfs_stat st;
    void *found;

    if (!walk_plain_here(mnt, w->cur.node)) {
        return 0;
    }
    ops->walk_attrs(w->cur.node, &st);
    do {
        const char *p = w->p, *rest;
        size_t len = k_part_len(p);

        for (rest = p + len; *rest == '/'; rest++) {
        }
        if ((w->last && p >= w->last) || len > VFS_NAME_MAX || w->dots.n == WALK_DOTS ||
            (p[0] == '.' && (len == 1 || (len == 2 && p[1] == '.'))) ||
            !walk_plain_search(w, base, &st)) {
            return 0;
        }
        w->dir_mode = st.mode;
        rc = walk_plain_name(w, base, p, len, &found);
        if (rc != 0) {
            rc = rc == -ENOENT && !w->leaf ? rc : 0;
            w->hits += rc != 0 && cached;
            return rc;
        }
        ops->walk_attrs(found, &st);
        if (!walk_plain_to(&st, !*rest, follow)) {
            w->seen->n--;
            return 0;
        }
        w->hits += cached;
        w->p = rest;
        if (!*rest && keeps) {
            return walk_plain_last(w, found, p, len, &st);
        }
        w->dots.up[w->dots.n++] = w->cur;
        w->cur.node = found;
        if (node_covered(mnt, found)) {
            return walk_cross(w);
        }
    } while (*w->p != '\0');
    return 0;
}

/** Walk from where the walk starts to the end of its path, by `walk_plain`
 * where it can and by one step of `walk_rest` or `walk_step` at a time where
 * not: 0, WALK_AGAIN, or a negative errno. In WALK_BIG each step begins only
 * while nothing has changed in the sleeps of the last, and a type that takes
 * the rest of a path is asked in it. */
static int walk_path(struct walk *w)
{
    const struct vfs_mount *mnt;
    int rc = 0;

    while (rc == 0) {
        if (walk_big_moved(w) || walk_landed(w) != 0) {
            return WALK_AGAIN;
        }
        while (*w->p == '/') {
            w->p++;
        }
        rc = walk_xdev(&w->rules, w->cur.mnt);
        if (rc != 0 || *w->p == '\0' || (w->last && w->p >= w->last)) {
            return rc;
        }
        if (vfs_mount_gone(w->cur.mnt)) {
            return -EIO;
        }
        if (w->plain && w->mode == WALK_READS) {
            mnt = w->cur.mnt;
            rc = walk_plain(w);
            if (rc != 0 || *w->p == '\0' || (w->last && w->p >= w->last)) {
                return rc;
            }
            if (w->cur.mnt != mnt || w->mode != WALK_READS) {
                continue;
            }
        }
        if (w->cur.mnt->type->ops->lookup_rest && !walk_tables(w)) {
            rc = walk_big(w, NULL);
        }
        rc = rc != 0 ? rc : walk_takes_rest(w) ? walk_rest(w) : walk_step(w);
    }
    return rc == WALK_ENDS ? 0 : rc;
}

/**
 * End the walk where it stands, with the walk gate's WALK_GATE_DONE first: the
 * search check of a directory that is the answer of a parent walk or of one
 * that ends at a missing name, the namespace lock VFS_WALK_LOCK asks for on a
 * type that sets `ns_serialised`, or a walk for attributes
 * (`attrs_ns_locked`), with WALK_GATE_NSLOCK before it, and the last check,
 * with nothing after it that sleeps but the keep of a KRFFS answer, which is
 * taken with it (`walk_keep_take`). 0 with the walk holding where it stands
 * and, when it took it, the lock; WALK_AGAIN; or a negative errno. May sleep.
 */
static int walk_end(struct walk *w)
{
    struct vfs_mount *mnt = w->cur.mnt;
    int lock =
        w->kept_big ? attrs_ns_locked(mnt) : (w->flags & VFS_WALK_LOCK) && mnt->type->ns_serialised;
    int rc = walk_event(w, NULL, WALK_GATE_DONE);

    if (w->cached && !cached_end_ok(mnt, w->flags, w->record && w->record->entry)) {
        return WALK_AGAIN;
    }
    if (rc == 0 && vfs_mount_gone(mnt) && !(w->flags & WALK_UNMOUNT)) {
        return -EIO;
    }
    if (rc == 0 && ((w->flags & VFS_WALK_PARENT) || w->missing)) {
        rc = walk_search(w);
    }
    rc = rc == 0 ? walk_end_ok(&w->rules, mnt) : rc;
    if (rc != 0) {
        return rc;
    }
    walk_dots_drop(w);
    if (w->mode == WALK_READS && !lock) {
        rc = walk_unlazy(w, NULL);
        if (rc == 0) {
            walk_seen_stamp(w->seen);
        }
        return rc;
    }
    if (w->mode == WALK_KEEPS && !lock) { /* never on a KRFFS */
        return walk_answer(w->seen) ? 0 : WALK_AGAIN;
    }
    if (lock) {
        rc = walk_big(w, NULL);
        if (rc != 0) {
            return rc;
        }
        walk_gate(WALK_GATE_NSLOCK);
        vfs_ns_lock(mnt);
    }
    rc = walk_keep_take(&w->cur, lock, w->seen);
    if (rc != 0 && lock) {
        vfs_ns_unlock(mnt);
    }
    return rc;
}

/**
 * Begin the walk `w` of `path` and what it reads: in WALK_BIG, to ask the one
 * sequence, with `big` (`walk_seen_take`), else in an RCU read section
 * with `w->seen` begun by the caller. The path starts at `*start`, or when that
 * is NULL and `path` is a page that keeps a directory at that one, which goes
 * into `*held`, with the path after the directory's own; a scoped walk's starts
 * at its anchor. Finds the leaf of a parent walk. 0 with the start in `*start`,
 * or an errno the call returns as it is. May sleep with `big`.
 */
static int walk_open(struct walk *w, const struct vfs_ref **start, const char *path, int big,
                     struct vfs_ref *held)
{
    struct walk_record *r = w->record;
    const char *from = path;
    int rc = 0;

    w->mode = WALK_READS;
    w->big = big;
    w->locked = 0;
    w->missing = 0;
    w->last = NULL;
    w->down = NULL;
    w->dir_mode = 0;
    w->hits = 0;
    w->dots.n = 0;
    w->links.linkpath = w->links.target = NULL;
    w->links.count = 0;
    w->cur.mnt = held->mnt = NULL;
    w->cur.node = held->node = NULL;
    if (big) {
        walk_lock_big(w);
        rc = walk_seen_take(w->seen, *start ? NULL : path);
        if (rc == 0 && !*start) {
            held->mnt = path_buf_mount(&path, &held->node);
        }
    } else {
        rcu_read_lock();
        if (!*start && !w->no_page) {
            (void)path_buf_start(path, held, &path);
        }
    }
    *start = walk_rules_init(&w->rules, r, w->flags, held->mnt ? held : *start);
    if (rc == 0 && (w->flags & VFS_WALK_PARENT)) {
        rc = walk_leaf(path, w->leaf, w->leafcap, &w->last);
    }
    w->p = path;
    walk_name_root(&w->name, r ? r->real : NULL);
    walk_scope_begin(&w->rules, &w->name, path);
    if (held->mnt) {
        walk_name_text(&w->name, from, path);
    }
    w->plain = !big && !w->rules.scope && !w->rules.replay && !w->name.buf;
    return rc;
}

/** End the walk `w`: let go of what it keeps, of where it stands too unless
 * `answered`, of its path pages, and of the read section or the big lock, which
 * an answer leaves with a caller that asks for it (`kept_big`). May sleep when
 * it holds what it keeps. */
static void walk_close(struct walk *w, int answered)
{
    int big;

    if (w->mode == WALK_READS) {
        rcu_read_unlock();
    }
    walk_dots_drop(w);
    if (!answered) {
        walk_drop(w, &w->cur);
    }
    path_buf_put(w->links.linkpath);
    path_buf_put(w->links.target);
    if (w->mode == WALK_BIG) {
        big = walk_unlock_big(w, answered && w->kept_big);
        if (big) {
            *w->kept_big = 1;
        }
    }
    w->mode = WALK_DONE;
}

/**
 * Walk `path` once from `start`, as `walk_open` takes both, with the walk's
 * flags, record, leaf, `cached` and `seen` set by the caller. 0 with the answer
 * in `w->cur`, held and its mount entered, and with `w->missing` for a missing
 * name; a negative errno; or WALK_AGAIN with nothing held, when something the
 * walk has read has changed or it could not go on. Each answer is checked and
 * leaves its stamp with the thread (`walk_answer`). May sleep.
 */
static int walk_run(struct walk *w, const struct vfs_ref *start, const char *path, int big)
{
    struct vfs_ref held;
    int rc = walk_open(w, &start, path, big, &held);

    if (rc != 0) {
        walk_close(w, 0);
        return rc;
    }
    rc = walk_start(w, start);
    if (rc == 0) {
        walk_xdev_begin(&w->rules, w->cur.mnt);
        rc = walk_event(w, NULL, WALK_GATE_FULL);
    }
    rc = rc != 0 ? rc : walk_path(w);
    rc = rc != 0 ? rc : walk_end(w);
    if (rc < 0 && (w->down || !walk_answer(w->seen))) {
        rc = WALK_AGAIN;
    }
    if (rc != WALK_AGAIN) {
        dcache_count_hits(w->hits);
    }
    if (rc == 0) {
        walk_name_end(&w->name);
    } else {
        walk_record_clear(w->record, 1);
    }
    walk_close(w, rc == 0);
    return rc;
}

int vfs_path_names_start(const char *path)
{
    while (*path == '/' || (*path == '.' && (path[1] == '/' || path[1] == '\0'))) {
        path++;
    }
    return *path == '\0';
}

int vfs_walk_begin(struct walk_seen *seen)
{
    const struct fs_struct *fs = current_proc ? current_proc->fs : NULL;
    int calm = walk_seen_begin(seen, fs ? &fs->dirs : NULL);

    return !vfs_stamp_failed() && calm;
}

int vfs_names_lock(void)
{
    if (bkl_held() || (current_proc && current_proc->walk_free)) {
        return VFS_NAMES_HELD;
    }
    if (mounts_big() || !current_proc) {
        bkl_enter();
        return VFS_NAMES_LOCKED;
    }
    current_proc->walk_free = 1;
    return VFS_NAMES_FREE;
}

void vfs_names_unlock(int how)
{
    if (how == VFS_NAMES_LOCKED) {
        bkl_exit();
    } else if (how == VFS_NAMES_FREE) {
        current_proc->walk_free = 0;
    }
}

/** Whether the walk of `flags` that answered `ref` ended on a KRFFS that was
 * mounted since its call found none and went on without the big lock
 * (`vfs_names_lock`): 1 with the answer and its namespace lock let go of. */
static int walk_unlocked_end(struct vfs_ref *ref, int flags)
{
    if (!current_proc || !current_proc->walk_free || !nodes_big(ref->mnt) || bkl_held()) {
        return 0;
    }
    if (flags & VFS_WALK_LOCK) {
        vfs_walk_unlock(ref->mnt);
    }
    vfs_ref_release(ref);
    return 1;
}

/**
 * Resolve one path, as `vfs_resolve` says; with WALK_UNMOUNT, for an unmount,
 * the walk may end on a mount whose device has gone, though it looks up no name
 * inside one, so that the unmount can release that mount.
 *
 * The walk takes the path from its left, one name at a time (`walk_step`), and
 * on a type that takes the rest of a path in one call, /proc's, /sys's and
 * /dev's, as much as that call uses up (`walk_rest`). It is one walk for every
 * caller and every type, as Linux's `link_path_walk` is, and goes on in the
 * cheapest way each step allows (`struct walk`): as a reader under RCU that
 * writes to nothing another walk reads; with holds, from a step that may sleep;
 * and in WALK_BIG for a step on a type that needs it, under the big lock while
 * a KRFFS is mounted.
 *
 * On a type with symbolic links, a name that is one is followed when more of
 * the path comes after it, and at the end unless the caller passed
 * VFS_WALK_NOFOLLOW, where fs.protected_symlinks may refuse it
 * (`may_follow_link`). Its target replaces the name, an absolute one starting
 * at the root again and a relative one going on from the directory the link
 * was found in. A mount covers a directory, so a link is never a covered node.
 * /proc/PID/exe is followed to the program's file itself (`walk_exe`) rather
 * than by its text, and /proc/PID/fd/N, cwd and root to the file or directory
 * they refer to (`walk_object`): when more of the path comes after the link
 * and for the last name of a parent walk, and cwd and root also at the end
 * unless VFS_WALK_NOFOLLOW. A /proc/PID/fd/N at the end stays the link's node,
 * which the system call layer opens and reports itself. The walk goes on from
 * the object as from a directory it looked up, though a mount over it is not
 * crossed, as Linux crosses none there.
 *
 * Each attempt reads the root anew and notes the count of whatever else it
 * reads (`struct walk_seen`), and its answer, an error too, stands only while
 * none of it has changed: a mount, a name it came through, a chroot or chdir, a
 * KRFFS relocation or a change of /dev or /sys. The first attempt asks of its
 * own path alone, so that no change elsewhere sends it round. When a change on
 * its path did, or it must read what no count tells of, a `..` above its start
 * or more than WALK_SEEN_NAMES names, or the caller's last stamp no longer held
 * (`vfs_stamp_failed`), the next begins in WALK_BIG, once no change is under
 * way anywhere, and asks the one sequence, as Linux's walk goes again with
 * references and then under `rename_lock`'s. The two take turns while each
 * loses, which the walk gate counts as WALK_GATE_RESTART, and a walk that loses
 * often keeps the changes of names back (`vfs_seq_lost`). The stamp of the
 * attempt that finishes, with a node or an error, is left with the thread
 * (`vfs_stamp_set`) for the call that consumes the answer, as a creation
 * consumes a missing name.
 *
 * The walk is bounded as Linux's is, by the links it follows: each one, a jump
 * through a link of /proc to its object or program among them, counts toward
 * VFS_LINK_MAX for the attempt, and the 41st is -ELOOP; a final link left
 * unfollowed counts none. No other bound is needed: every other step uses up a
 * name of the text, climbs from the root of a mount to the directory it
 * covers, which ends since a mount's parent was attached before it, or moves
 * to the root of a type that takes the rest of a path, where the ordinary step
 * uses the name up. A hand-back at that root that uses up nothing would go
 * round for ever, and is -EIO, a fault of the type.
 *
 * With `record->real` not NULL the walk records the path it takes in it, as
 * `vfs_resolve_real` says. Each name is recorded when it is looked up or
 * entered, and a symbolic link found so is dropped again for its target, whose
 * names are recorded as the walk takes them. What a type that takes the rest
 * uses up is recorded as text: its links of /proc are objects or names, not
 * paths of files, so the record keeps the names that named them, and a text
 * link it follows goes on at the mount's root, as the walk does.
 */
static int resolve_path(const struct vfs_ref *start, const char *path, int flags,
                        struct vfs_ref *out, char *leaf, uint32_t leafcap,
                        struct walk_record *record)
{
    struct walk_seen seen;
    struct vfs_ref held;
    const char *rest;
    struct walk w;
    uint32_t lost = 0;
    int big, full, rc;

    walk_record_clear(record, 0);
    if (!path || !out) {
        return -EINVAL;
    }
    if (!vfs_root_mounted()) {
        return -ENOENT;
    }
    w.seen = &seen;
    w.cwd = 0;
    w.cached = 0;
    w.no_page = 0;
    w.kept_big = NULL;
    w.flags = flags;
    w.real = (flags & VFS_WALK_REAL_IDS) != 0;
    w.leaf = leaf;
    w.leafcap = leafcap;
    w.record = record;
    full = !start && path_buf_start(path, &held, &rest) < 0;
    big = 0;
    for (;;) {
        big = full || big || !vfs_walk_begin(&seen) || path_buf_cwd_moved(path);
        rc = walk_run(&w, start, path, big);
        if (rc != WALK_AGAIN) {
            break;
        }
        walk_goes_again(&lost);
        full |= seen.full;
        big = !big;
    }
    if (rc == 0 && walk_unlocked_end(&w.cur, flags)) {
        walk_record_clear(record, 1);
        rc = walk_call_again();
    }
    if (rc == 0) {
        *out = w.cur;
    }
    return rc == 0 && w.missing ? VFS_MISSING : rc;
}

int vfs_cwd_take(char *text, struct vfs_ref *start)
{
    struct fs_struct *fs = current_proc->fs;
    uint32_t flags = spin_lock_irqsave(&fs->lock);
    const char *cwd = fs->cwd_long ? fs->cwd_long : fs->cwd;
    int rc;

    k_memcpy(text, cwd, k_strlen(cwd) + 1);
    rc = fs->cwd_mnt ? cached_take(fs->cwd_mnt, fs->cwd_node, start) : WALK_AGAIN;
    spin_unlock_irqrestore(&fs->lock, flags);
    if (rc != 0) {
        start->mnt = NULL;
        start->node = NULL;
    }
    return rc == 0 ? 0 : -1;
}

int vfs_root_path_unlocked(char *out, uint32_t cap)
{
    struct fs_struct *fs = current_proc->fs;
    struct vfs_ref root = {NULL, NULL};
    uint32_t flags = spin_lock_irqsave(&fs->lock);
    int top = fs->root_mnt && fs->root_node == fs->root_mnt->root;
    int rc = 0;

    if (top) {
        root.mnt = fs->root_mnt;
        root.node = fs->root_node;
        rc = vfs_enter(root.mnt);
    } else if (fs->root_mnt) {
        rc = cached_take(fs->root_mnt, fs->root_node, &root);
    }
    spin_unlock_irqrestore(&fs->lock, flags);
    if (rc != 0) {
        return -1;
    }
    if (!root.mnt) {
        k_memcpy(out, "/", 2);
        return 0;
    }
    rc = vfs_node_path_unlocked(root.mnt, root.node, out, cap);
    if (!top) {
        cached_put(root.mnt, root.node);
    }
    vfs_leave(root.mnt);
    return rc == 0 ? 0 : -1;
}

void vfs_cached_release(struct vfs_ref *ref)
{
    if (ref->mnt) {
        cached_put(ref->mnt, ref->node);
        vfs_leave(ref->mnt);
        ref->mnt = NULL;
        ref->node = NULL;
    }
}

/** One attempt at `path`, as `vfs_resolve_cached` says and with its arguments,
 * by the walk `w`, whose `seen`, `cached`, `kept_big`, `leaf` and `record` the
 * caller has set. A text too long to go on with after a link is a miss, since
 * it may have slashes and dots that the canonical path has not. */
static __inline__ int resolve_once(struct walk *w, const struct vfs_ref *start, const char *path,
                                   int flags, struct vfs_ref *out)
{
    struct vfs_ref held;
    const char *rest;
    int rc;

    if (!path || !vfs_root_mounted() || (!start && path_buf_start(path, &held, &rest) != 0) ||
        (flags & ~(VFS_WALK_NOFOLLOW | VFS_WALK_REAL_IDS | VFS_WALK_LOCK | VFS_WALK_CREATE |
                   VFS_WALK_TABLES)) ||
        (current_proc && current_proc->walk_replay)) {
        return VFS_CACHED_MISS;
    }
    w->flags = flags;
    w->cwd = !start && path[0] != '/';
    w->no_page = 1;
    w->real = (flags & VFS_WALK_REAL_IDS) != 0;
    w->leafcap = 0;
    rc = walk_run(w, start, path, 0);
    if (rc == 0) {
        *out = w->cur;
    }
    return rc == WALK_AGAIN || rc == -ENAMETOOLONG ? VFS_CACHED_MISS : rc;
}

/** Set the record of a walk of `resolve_once` that follows no rules and keeps
 * the entry of the last name in `entry`, or with NULL none. */
static __inline__ void record_entry(struct walk_record *record, struct vfs_name **entry)
{
    record->real = NULL;
    record->entry = entry;
    record->scope = NULL;
    record->dir = NULL;
}

int vfs_resolve_cached(const struct vfs_ref *start, struct walk_seen *seen, const char *path,
                       int flags, struct vfs_ref *out, struct vfs_name **entry)
{
    struct walk_record record;
    struct walk w;

    if (entry) {
        *entry = NULL;
    }
    record_entry(&record, entry);
    w.seen = seen;
    w.cached = 1;
    w.kept_big = NULL;
    w.leaf = NULL;
    w.record = &record;
    return resolve_once(&w, start, path, flags, out);
}

int vfs_resolve_cached_scoped(const struct vfs_scope *scope, struct walk_seen *seen,
                              const char *path, int flags, struct vfs_ref *out,
                              struct vfs_scoped *end)
{
    struct walk_record record;
    struct walk w;
    int rc;

    if (end->entry) {
        *end->entry = NULL;
    }
    if (end->leaf) {
        end->leaf[0] = '\0';
    }
    record_entry(&record, end->entry);
    record.real = end->real;
    record.scope = scope;
    w.seen = seen;
    w.cached = 1;
    w.kept_big = NULL;
    w.leaf = end->leaf;
    w.record = &record;
    rc = resolve_once(&w, &scope->anchor, path, flags, out);
    if (rc == 0) {
        end->anchored = w.name.anchored;
    }
    return rc == -EAGAIN && !(scope->resolve & VFS_RESOLVE_CACHED) ? VFS_CACHED_MISS : rc;
}

int vfs_resolve_attrs(const struct vfs_ref *start, struct walk_seen *seen, const char *path,
                      int flags, struct vfs_ref *out, int *big)
{
    struct walk_record record;
    struct walk w;

    *big = 0;
    record_entry(&record, NULL);
    w.seen = seen;
    w.cached = 0;
    w.kept_big = big;
    w.leaf = NULL;
    w.record = &record;
    return resolve_once(&w, start, path,
                        (flags & (VFS_WALK_NOFOLLOW | VFS_WALK_REAL_IDS)) | VFS_WALK_TABLES, out);
}

int vfs_resolve(const struct vfs_ref *start, const char *path, int flags, struct vfs_ref *out,
                char *leaf, uint32_t leafcap)
{
    return resolve_path(start, path, flags & ~VFS_WALK_CREATE, out, leaf, leafcap, 0);
}

/* `cwd_take`'s answer for a working directory with no pair, which must
 * differ from WALK_AGAIN's. */
#define CWD_NO_PAIR 2

/** One attempt of `vfs_resolve_cwd`, whose reads `seen` checks: hold the pair
 * in `ref`, with the namespace lock of a serialised type, and make the last
 * check with the keep of a KRFFS answer (`walk_keep_take`). 0, CWD_NO_PAIR
 * when the pair is NULL, WALK_AGAIN when the pair or the sequence moved, which
 * lets go of all it took, or an error. */
static int cwd_take(int flags, struct vfs_ref *ref, struct walk_seen *seen)
{
    int rc = own_dir_take(ref, own_cwd);

    if (rc != 0) {
        return rc;
    }
    if (!ref->mnt) {
        return CWD_NO_PAIR;
    }
    walk_lock(ref->mnt, 1);
    rc = walk_keep_take(ref, 1, seen);
    if (rc != 0) {
        walk_unlock(ref->mnt, 1);
        vfs_ref_release(ref);
    } else if (!(flags & VFS_WALK_LOCK)) {
        vfs_walk_unlock(ref->mnt);
    }
    return rc;
}

int vfs_resolve_cwd(int flags, struct vfs_ref *ref)
{
    struct walk_seen seen;
    int rc;

    do {
        rc = walk_seen_take(&seen, NULL);
        if (rc != 0) {
            return rc;
        }
        rc = cwd_take(flags, ref, &seen);
    } while (rc == WALK_AGAIN);
    if (rc == 0 && walk_unlocked_end(ref, flags)) {
        return walk_call_again();
    }
    return rc == CWD_NO_PAIR ? 1 : rc;
}

/**
 * Put in the path page `out` the anchor's real path joined to `path`, for a
 * walk through an anchor of a type that takes the rest of a path: under
 * BENEATH and IN_ROOT with the path's `..`s applied in the text, where one
 * that would climb above the anchor is -EXDEV under BENEATH and stays at it
 * under IN_ROOT, and an absolute path is taken from the anchor; otherwise
 * as written. 0, or -ENAMETOOLONG.
 */
static int scope_text(const struct vfs_scope *scope, const char *path, char *out)
{
    int scoped = (scope->resolve & (VFS_RESOLVE_BENEATH | VFS_RESOLVE_IN_ROOT)) != 0;
    uint32_t len = scope->anchor_len;
    const char *from = path;

    k_memcpy(out, scope->anchor_real, len);
    while (*path) {
        const char *c;
        uint32_t clen;

        while (*path == '/') {
            path++;
        }
        c = path;
        while (*path && *path != '/') {
            path++;
        }
        clen = (uint32_t)(path - c);
        if (clen == 0 || (scoped && clen == 1 && c[0] == '.')) {
            continue;
        }
        if (scoped && clen == 2 && c[0] == '.' && c[1] == '.') {
            if (len == scope->anchor_len) {
                if (scope->resolve & VFS_RESOLVE_BENEATH) {
                    return -EXDEV;
                }
                continue;
            }
            while (out[len - 1] != '/') {
                len--;
            }
            len--;
            continue;
        }
        if (len + 1 + clen + 1 > VFS_PATH_MAX) {
            return -ENAMETOOLONG;
        }
        out[len] = '/';
        k_memcpy(out + len + 1, c, clen);
        len += 1 + clen;
    }
    if (path > from && path[-1] == '/' && len + 2 <= VFS_PATH_MAX) {
        out[len++] = '/';
    }
    out[len] = '\0';
    return 0;
}

int vfs_resolve_scoped(const struct vfs_scope *scope, const char *path, int flags,
                       struct vfs_ref *out, char *leaf, char *real, struct vfs_found *found)
{
    int scoped = (scope->resolve & (VFS_RESOLVE_BENEATH | VFS_RESOLVE_IN_ROOT)) != 0;
    struct walk_record record;
    char *joined;
    int rc;

    k_memset(found, 0, sizeof(*found));
    record.real = real;
    record.entry = &found->entry;
    record.scope = scope;
    record.dir = &found->dir;
    flags &= VFS_WALK_NOFOLLOW | VFS_WALK_LOCK | VFS_WALK_CREATE;
    if (path[0] == '/' && (scope->resolve & VFS_RESOLVE_BENEATH)) {
        return -EXDEV;
    }
    if (!scope->anchor.mnt->type->ops->lookup_rest ||
        scope->anchor.node == scope->anchor.mnt->root || vfs_proc_dir_owner(&scope->anchor) ||
        (path[0] == '/' && !scoped)) {
        rc = resolve_path(0, path, flags, out, leaf, VFS_NAME_MAX + 1, &record);
    } else if ((joined = path_buf_get()) == NULL) {
        rc = -ENOMEM;
    } else {
        rc = scope_text(scope, path, joined);
        if (rc == 0) {
            path_buf_set_mount(joined, scope->anchor.mnt);
            rc = resolve_path(0, joined, flags | WALK_SYNTH, out, leaf, VFS_NAME_MAX + 1, &record);
        }
        path_buf_put(joined);
    }
    if (rc == 0) {
        found->node = *out;
    }
    return rc;
}

int vfs_resolve_real(const char *path, int flags, struct vfs_ref *out, char *real)
{
    return vfs_resolve_entry(path, flags, out, real, NULL, NULL);
}

/**
 * Give a walk of an openat2's replay that ended at `out`, when that is the
 * node the checked walk found (`vfs_replay`), what the checked walk
 * recorded there and this walk did not: the file's entry into `*entry`,
 * held, and its directory's attributes into `*dir`, each where it is asked
 * for. The replay starts at that node and looks no name up, so this is
 * how the open keeps the entry and judges the directory as an open that
 * looked the name up does.
 */
static void replay_found(const struct vfs_ref *out, struct vfs_name **entry, struct vfs_stat *dir)
{
    const struct vfs_found *f = current_proc ? current_proc->walk_replay_found : NULL;

    if (!f || out->mnt != f->node.mnt || out->node != f->node.node) {
        return;
    }
    if (entry && !*entry) {
        *entry = vfs_name_ref(f->entry);
    }
    if (dir && dir->mode == 0) {
        *dir = f->dir;
    }
}

int vfs_resolve_entry(const char *path, int flags, struct vfs_ref *out, char *real,
                      struct vfs_name **entry, struct vfs_stat *dir)
{
    struct walk_record record;
    int rc;

    record.real = real;
    record.entry = entry;
    record.scope = NULL;
    record.dir = dir;
    rc = resolve_path(0, path, flags & ~(VFS_WALK_PARENT | VFS_WALK_CREATE), out, 0, 0, &record);
    if (rc == 0) {
        replay_found(out, entry, dir);
    }
    return rc;
}

void vfs_ref_release(struct vfs_ref *r)
{
    struct vfs_mount *mnt = r->mnt;

    vfs_ref_put(r);
    if (mnt) {
        vfs_leave(mnt);
    }
}

void vfs_desc_open(struct vfs_mount *mnt)
{
    vfs_mount_get(mnt);
}

static void mount_put_reap(struct vfs_mount *mnt);
static void reap_waiting(void);

void vfs_desc_drop(struct vfs_mount *mnt)
{
    mount_put_reap(mnt);
}

void vfs_desc_close(struct vfs_mount *mnt, void *node, void *handle)
{
    struct vfs_ref r;

    if (handle) {
        vfs_release(mnt, handle);
    }
    r.mnt = mnt;
    r.node = node;
    vfs_ref_put(&r);
    mount_put_reap(mnt);
}

/*
 * The bind trace, /sys/kernel/debug/vfs/bind_trace. Once armed, it records
 * in order each bind's copy of a descriptor source's node, its hold on its
 * source and each judgement of it, with the node each had, and each KRFFS
 * move of a node, so that the mount suite's `reloc` rows read from the
 * kernel which came first and which node the bind judged. Disarmed, a hook
 * costs one load.
 */

#define BIND_TRACE_SLOTS 64

enum { BIND_TRACE_COPY, BIND_TRACE_HOLD, BIND_TRACE_JUDGE, BIND_TRACE_MOVE };

/* One event of the bind trace. */
struct bind_trace_event {
    uint32_t kind;  /* BIND_TRACE_* */
    uint32_t pid;   /* the caller's thread group ID */
    uintptr_t a, b; /* the node, or a move's from and to */
};

static struct bind_trace_event bind_trace_ring[BIND_TRACE_SLOTS];
static uint32_t bind_trace_count; /* events since the arming, those past
                                     the ring among them */
static volatile int bind_trace_armed;
static struct spinlock bind_trace_lock = SPINLOCK_INIT;

/** Record an event of kind `kind` with `a` and `b` when the trace is armed.
 * Any context; takes `bind_trace_lock`. */
static void bind_trace(uint32_t kind, const void *a, const void *b)
{
    struct bind_trace_event *e;
    uint32_t flags;

    if (!bind_trace_armed) {
        return;
    }
    flags = spin_lock_irqsave(&bind_trace_lock);
    if (bind_trace_armed && bind_trace_count < BIND_TRACE_SLOTS) {
        e = &bind_trace_ring[bind_trace_count];
        e->kind = kind;
        e->pid = current_proc ? current_proc->tgid : 0;
        e->a = (uintptr_t)a;
        e->b = (uintptr_t)b;
    }
    if (bind_trace_armed) {
        bind_trace_count++;
    }
    spin_unlock_irqrestore(&bind_trace_lock, flags);
}

/** Append the decimal `v` and then `end` to the `cap` bytes at `buf`, at
 * `*at`, counting what does not fit. */
static void bind_trace_put(char *buf, uint32_t cap, uint32_t *at, uintptr_t v, char end)
{
    char digits[24];
    int n = 0;

    do {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);
    while (n > 0) {
        if (*at < cap) {
            buf[*at] = digits[n - 1];
        }
        n--;
        (*at)++;
    }
    if (*at < cap) {
        buf[*at] = end;
    }
    (*at)++;
}

/**
 * The trace's text: a line `SEQ KIND PID A B` for each event recorded, the
 * first 0, where KIND is copy, hold or judge, with the node in A and 0 in B,
 * or move, from A to B; then `lost N` for the events past the ring. A node
 * is the pointer the type gives, a mounted KRFFS volume's its inode number.
 * The show of `debugfs_create_text`.
 */
static int32_t bind_trace_show(void *data, char *buf, uint32_t cap)
{
    static const char *const kinds[] = {"copy ", "hold ", "judge ", "move "};
    const char *k;
    uint32_t flags, i, n, at = 0;

    (void)data;
    flags = spin_lock_irqsave(&bind_trace_lock);
    n = bind_trace_count < BIND_TRACE_SLOTS ? bind_trace_count : BIND_TRACE_SLOTS;
    for (i = 0; i < n; i++) {
        bind_trace_put(buf, cap, &at, i, ' ');
        for (k = kinds[bind_trace_ring[i].kind]; *k; k++, at++) {
            if (at < cap) {
                buf[at] = *k;
            }
        }
        bind_trace_put(buf, cap, &at, bind_trace_ring[i].pid, ' ');
        bind_trace_put(buf, cap, &at, bind_trace_ring[i].a, ' ');
        bind_trace_put(buf, cap, &at, bind_trace_ring[i].b, '\n');
    }
    for (k = "lost "; *k; k++, at++) {
        if (at < cap) {
            buf[at] = *k;
        }
    }
    bind_trace_put(buf, cap, &at, bind_trace_count - n, '\n');
    spin_unlock_irqrestore(&bind_trace_lock, flags);
    return (int32_t)at;
}

/** A write of `arm` empties the trace and arms it, and `off` empties and
 * disarms it; each may end in a newline. Anything else is EINVAL. The store of
 * `debugfs_create_text`. */
static int32_t bind_trace_store(void *data, const char __user *buf, uint32_t len)
{
    char word[5];
    uint32_t n = len, flags;
    int arm;

    (void)data;
    if (len < 3 || len > 4) {
        return -EINVAL;
    }
    if (copy_from_user(word, buf, len) != 0) {
        return -EFAULT;
    }
    if (word[n - 1] == '\n') {
        n--;
    }
    arm = n == 3 && word[0] == 'a' && word[1] == 'r' && word[2] == 'm';
    if (!arm && !(n == 3 && word[0] == 'o' && word[1] == 'f' && word[2] == 'f')) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&bind_trace_lock);
    bind_trace_count = 0;
    bind_trace_armed = arm;
    spin_unlock_irqrestore(&bind_trace_lock, flags);
    return (int32_t)len;
}

static const struct debugfs_text_ops bind_trace_ops = {bind_trace_show, bind_trace_store};

void vfs_bind_trace_init(void)
{
    if (debugfs_create_text("vfs/bind_trace", 0600u, &bind_trace_ops, NULL) != 0) {
        klog(KLOG_WARN, "vfs", "debugfs: bind_trace not registered");
    }
}

/* Repointing, for a KRFFS relocation. */

/** `vfs_repoint` for one mount that shows the moving file system: each
 * thread's walk holders and path pages' starts, the working directories and
 * roots on it, the mounts over its directories, its own root, and its
 * descriptions, loop devices and locks. */
static void repoint_one(struct vfs_mount *mnt, const void *from, void *to)
{
    process_t *pr;
    uint32_t list = tasklist_read_lock(), flags;
    int i;

    proc_for_each(pr)
    {
        for (i = 0; i < WALK_HOLDS; i++) {
            struct vfs_ref *r = pr->walk_holds[i];

            if (r && r->mnt == mnt && r->node == from) {
                r->node = to;
            }
        }
        for (i = 0; pr->paths_on_mounts && i < PATH_BUFS; i++) {
            if (pr->path_mount[i] == mnt && pr->path_node[i] == from) {
                pr->path_node[i] = to;
            }
        }
        flags = task_lock(pr);
        if (pr->fs) {
            spin_lock(&pr->fs->lock);
            if (pr->fs->cwd_mnt == mnt && pr->fs->cwd_node == from) {
                pr->fs->cwd_node = to;
            }
            if (pr->fs->root_mnt == mnt && pr->fs->root_node == from) {
                pr->fs->root_node = to;
            }
            spin_unlock(&pr->fs->lock);
        }
        task_unlock(pr, flags);
    }
    tasklist_read_unlock(list);
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m && m->parent == mnt && m->covered == from) {
            mount_attach(m, mnt, to);
        }
    }
    if (mnt->root == from) {
        mnt->root = to;
    }
    vfs_name_repoint(mnt, from, to);
    fd_ofd_repoint(mnt, from, to);
    loop_repoint(mnt, from, to);
    lock_repoint(mnt, (uint64_t)(uintptr_t)from, (uint64_t)(uintptr_t)to);
}

void vfs_repoint(struct vfs_mount *mnt, const void *from, void *to)
{
    process_t *pr;
    uint32_t list;
    int i;

    bind_trace(BIND_TRACE_MOVE, from, to);
    if (mnt == mounts[0]) {
        list = tasklist_read_lock();
        proc_for_each(pr)
        {
            fd_table_repoint(pr, from, to);
        }
        tasklist_read_unlock(list);
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m && (m == mnt || m->bind_of == mnt)) {
            repoint_one(m, from, to);
        }
    }
    if (mnt == mounts[0]) {
        struct bind_hold *h;
        uint32_t flags = spin_lock_irqsave(&bind_holds_lock);

        for (h = bind_holds; h; h = h->next) {
            if (h->node == from) {
                h->node = to;
            }
        }
        spin_unlock_irqrestore(&bind_holds_lock, flags);
    }
}

/* The default-answer wrappers. */

/* The most bytes a read or a write of the caller's memory moves by one call
 * of a type that takes kernel buffers alone (`bounce_get`). */
#define VFS_BOUNCE_BYTES (16u * PAGE_SIZE)

/* A kernel buffer that stands for the caller's memory in a type's read or
 * write (`user_buffers`). */
struct bounce {
    uint8_t *at;
    uint32_t size;
    uint8_t small[256]; /* the buffer when the heap has no room */
};

/** Have a buffer for a move of `count` bytes: as many, VFS_BOUNCE_BYTES at
 * most, or a page, or the bytes in `b` itself, so that a full heap makes a
 * move slow and never fails it. `bounce_put` gives it back. */
static void bounce_get(struct bounce *b, uint32_t count)
{
    b->size = count < VFS_BOUNCE_BYTES ? count : VFS_BOUNCE_BYTES;
    b->at = b->size > sizeof(b->small) ? kmalloc(b->size) : NULL;
    if (!b->at && b->size > PAGE_SIZE) {
        b->size = PAGE_SIZE;
        b->at = kmalloc(b->size);
    }
    if (!b->at) {
        b->at = b->small;
        b->size = b->size < sizeof(b->small) ? b->size : (uint32_t)sizeof(b->small);
    }
}

/** Give back the buffer of `bounce_get`. */
static void bounce_put(struct bounce *b)
{
    if (b->at != b->small) {
        kfree(b->at);
    }
}

/** `vfs_read` into `buf`, `count` bytes of the caller's memory, for a type
 * that takes kernel buffers alone. */
static int32_t read_bounced(struct vfs_mount *mnt, void *handle, uint8_t *buf, uint32_t count,
                            uint64_t offset)
{
    struct bounce b;
    uint32_t done = 0, take, left = 0;
    int32_t n;

    bounce_get(&b, count);
    do {
        take = count - done < b.size ? count - done : b.size;
        n = mnt->type->ops->read(mount_base(mnt), handle, b.at, take, offset + done);
        if (n > 0) {
            left = (uint32_t)copy_to_buffer(buf + done, b.at, (uint32_t)n, BUFFER_FAULT);
            done += (uint32_t)n - left;
        }
    } while (n == (int32_t)take && left == 0 && done < count);
    bounce_put(&b);
    if (done > 0) {
        return (int32_t)done;
    }
    return left != 0 ? -EFAULT : n;
}

/** `vfs_write` of `buf`, `count` bytes of the caller's memory, for a type
 * that takes kernel buffers alone. A caller that holds the file's locks gets no
 * page of `buf` brought in, but the bytes before the first that is not there, 0
 * when that is the first, as from a type that takes user buffers. */
static int32_t write_bounced(struct vfs_mount *mnt, void *handle, const uint8_t *buf,
                             uint32_t count, uint64_t offset)
{
    int locked = mnt->type->file_locked || mnt->type->reads_unlocked;
    struct bounce b;
    uint32_t done = 0, take, left;
    int32_t n;

    bounce_get(&b, count);
    do {
        take = count - done < b.size ? count - done : b.size;
        left = (uint32_t)copy_from_buffer(b.at, buf + done, take,
                                          locked ? BUFFER_NOFAULT : BUFFER_FAULT);
        take -= left;
        n = take == 0 ? (locked ? 0 : -EFAULT)
                      : mnt->type->ops->write(mount_base(mnt), handle, b.at, take, offset + done);
        if (n > 0) {
            done += (uint32_t)n;
        }
    } while (n == (int32_t)take && left == 0 && done < count);
    bounce_put(&b);
    return done > 0 ? (int32_t)done : n;
}

/** Whether a read or a write of `count` bytes at `buf` through `mnt` goes by
 * a kernel buffer: `buf` is the caller's memory and the type does not copy
 * to and from that itself (`user_buffers`). */
static int bounced(const struct vfs_mount *mnt, const void *buf, uint32_t count)
{
    return count > 0 && !mnt->type->user_buffers && buffer_is_user((uintptr_t)buf);
}

int32_t vfs_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset)
{
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (!mnt->type->ops->read) {
        return -EINVAL;
    }
    if (bounced(mnt, buf, count)) {
        return read_bounced(mnt, handle, buf, count, offset);
    }
    return mnt->type->ops->read(mount_base(mnt), handle, buf, count, offset);
}

int32_t vfs_read_frames(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                        const uintptr_t *frames, const struct block_frames_done *done)
{
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (!mnt->type->ops->read_frames) {
        return -ENOSYS;
    }
    return mnt->type->ops->read_frames(mount_base(mnt), handle, first, count, frames, done);
}

/** The node behind `handle`, a handle the open of a file on `mnt` gave:
 * the type's `handle_node`, or the handle for a type whose handle is its
 * node. */
static void *handle_node(struct vfs_mount *mnt, void *handle)
{
    return mnt->type->ops->handle_node ? mnt->type->ops->handle_node(handle) : handle;
}

int32_t vfs_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                  uint64_t offset)
{
    struct filecache_was was;
    int32_t n;

    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt) || !mnt->type->ops->write) {
        return -EROFS;
    }
    filecache_before(mnt, handle_node(mnt, handle), &was);
    n = bounced(mnt, buf, count)
            ? write_bounced(mnt, handle, buf, count, offset)
            : mnt->type->ops->write(mount_base(mnt), handle, buf, count, offset);
    filecache_changed(mnt, handle_node(mnt, handle), &was, offset < was.size ? offset : was.size,
                      offset + (count ? count : 1u));
    return n;
}

int vfs_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct filecache_was was;
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (loop_backs(mnt, handle_node(mnt, handle))) {
        return -EBUSY;
    }
    if (mount_rdonly(mnt) || !mnt->type->ops->truncate) {
        return -EROFS;
    }
    filecache_before(mnt, handle_node(mnt, handle), &was);
    rc = mnt->type->ops->truncate(mount_base(mnt), handle, size, stamp_times);
    filecache_changed(mnt, handle_node(mnt, handle), &was, size < was.size ? size : was.size,
                      ~(uint64_t)0);
    return rc;
}

static uint32_t guard_node(struct vfs_mount *mnt, void *node);

void vfs_cachestat(struct vfs_mount *mnt, void *node, uint64_t first, uint64_t last,
                   struct vfs_cachestat *cs)
{
    struct vfs_stat st;

    k_memset(cs, 0, sizeof(*cs));
    if (vfs_mount_gone(mnt) || !mnt->type->ops->cachestat || vfs_getattr(mnt, node, &st) != 0 ||
        st.size == 0) {
        return;
    }
    if (last > (st.size - 1u) >> 12) {
        last = (st.size - 1u) >> 12;
    }
    if (first <= last) {
        mnt->type->ops->cachestat(mount_base(mnt), node, first, last, cs);
    }
}

int vfs_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset, uint64_t len)
{
    int rc;

    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (loop_backs(mnt, handle_node(mnt, handle))) {
        return -EBUSY;
    }
    if (mount_rdonly(mnt)) {
        return -EROFS;
    }
    if (!mnt->type->ops->fallocate) {
        return -EOPNOTSUPP;
    }
    if ((guard_node(mnt, handle_node(mnt, handle)) & VFS_FL_IMMUTABLE) ||
        ((guard_node(mnt, handle_node(mnt, handle)) & VFS_FL_APPEND) && (mode & ~1u))) {
        return -EPERM; /* vfs_fallocate's rule */
    }
    rc = mnt->type->ops->fallocate(mount_base(mnt), handle, mode, offset, len);
    filecache_forget(mnt, handle_node(mnt, handle));
    return rc;
}

/* The fields of a write-back error sequence, Linux's errseq_t
 * (lib/errseq.c): the errno below MAX_ERRNO's 4096, the bit set once a
 * sync has reported it, and the step of the count above them. */
#define WB_ERR_MASK 0xfffu
#define WB_ERR_SEEN 0x1000u
#define WB_ERR_STEP 0x2000u

/* Guards every mount's `wb_err`, `sb_wb_err` and files' sequences
 * (`ino_errs`) and every description's cursors into them, so that two
 * syncs of one description at once report an error once, as Linux's
 * `file_check_and_advance_wb_err` takes the file's `f_lock`. A leaf, taken
 * with interrupts off. */
static struct spinlock wb_err_lock = SPINLOCK_INIT_NAMED("wb_err_lock");

/** Record `rc` in the sequence `seq`, as Linux's errseq_set: the errno
 * replaced, and the count moved when the last error has been reported, so
 * that every cursor that saw it sees this one. The caller holds
 * `wb_err_lock`. */
static void wb_err_record(uint32_t *seq, int rc)
{
    uint32_t next = (*seq & ~(WB_ERR_MASK | WB_ERR_SEEN)) | ((uint32_t)-rc & WB_ERR_MASK);

    if (*seq & WB_ERR_SEEN) {
        next += WB_ERR_STEP;
    }
    *seq = next;
}

/** The errno of the sequence `seq` when it has moved since the cursor
 * `*seen` last looked, with the sequence marked reported and the cursor
 * moved to it, else 0, as Linux's errseq_check_and_advance. The caller
 * holds `wb_err_lock`. */
static int wb_err_check(uint32_t *seq, uint32_t *seen)
{
    if (*seq == *seen) {
        return 0;
    }
    *seq |= WB_ERR_SEEN;
    *seen = *seq;
    return -(int)(*seq & WB_ERR_MASK);
}

void vfs_wb_err_set(struct vfs_mount *mnt, int rc)
{
    struct vfs_mount *base = mount_base(mnt);
    uint32_t flags;

    if (rc >= 0 || -rc > (int)WB_ERR_MASK) {
        rc = -EIO;
    }
    flags = spin_lock_irqsave(&wb_err_lock);
    wb_err_record(&base->wb_err, rc);
    wb_err_record(&base->sb_wb_err, rc);
    spin_unlock_irqrestore(&wb_err_lock, flags);
}

/* The write-back error sequence of one file, as Linux keeps one in the
 * file's mapping (`wb_err`, include/linux/fs.h), on its base mount's list
 * (`ino_errs`): made at the first failed write-back of the file's mapped
 * pages (`vfs_ino_err_set`), and freed only with its inode number, at the
 * free of the unlinked inode (`vfs_ino_forget`) or with the mount
 * (`ino_errs_free`), so that a description opened at any time before then
 * samples it. Under `wb_err_lock`. */
struct vfs_ino_err {
    struct vfs_ino_err *next;
    uint64_t ino;
    uint32_t seq; /* as `wb_err` */
};

/** The sequence of the file `ino` of the base mount `base`, or NULL. The
 * caller holds `wb_err_lock`. */
static struct vfs_ino_err *ino_err_find(const struct vfs_mount *base, uint64_t ino)
{
    struct vfs_ino_err *e;

    for (e = base->ino_errs; e && e->ino != ino; e = e->next) {
    }
    return e;
}

/* The record is made before the lock is taken, since the heap may sleep,
 * and given back when another caller made one meanwhile. With no room for
 * one the error goes in the file system's `wb_err`, which every
 * description of the file system then reports: more descriptions hear of
 * it than should, and none that should does not. */
void vfs_ino_err_set(struct vfs_mount *mnt, uint64_t ino, int rc)
{
    struct vfs_mount *base = mount_base(mnt);
    struct vfs_ino_err *spare = NULL, *e;
    uint32_t flags;

    if (rc >= 0 || -rc > (int)WB_ERR_MASK) {
        rc = -EIO;
    }
    flags = spin_lock_irqsave(&wb_err_lock);
    e = ino_err_find(base, ino);
    spin_unlock_irqrestore(&wb_err_lock, flags);
    if (!e) {
        spare = kzalloc(sizeof(*spare));
    }
    flags = spin_lock_irqsave(&wb_err_lock);
    e = ino_err_find(base, ino);
    if (!e && spare) {
        spare->ino = ino;
        spare->next = base->ino_errs;
        base->ino_errs = spare;
        e = spare;
        spare = NULL;
    }
    wb_err_record(e ? &e->seq : &base->wb_err, rc);
    wb_err_record(&base->sb_wb_err, rc);
    spin_unlock_irqrestore(&wb_err_lock, flags);
    kfree(spare);
}

/** The lock is taken only on a file system that has had an error in some
 * file, since each open asks. */
uint32_t vfs_ino_err_sample(struct vfs_mount *mnt, uint64_t ino)
{
    const struct vfs_mount *base = mount_base(mnt);
    struct vfs_ino_err *e;
    uint32_t flags, seq;

    if (!*(struct vfs_ino_err *const volatile *)&base->ino_errs) {
        return 0;
    }
    flags = spin_lock_irqsave(&wb_err_lock);
    e = ino_err_find(base, ino);
    seq = e && (e->seq & WB_ERR_SEEN) ? e->seq : 0u;
    spin_unlock_irqrestore(&wb_err_lock, flags);
    return seq;
}

int vfs_ino_err_check(struct vfs_mount *mnt, uint64_t ino, uint32_t *seen)
{
    uint32_t flags = spin_lock_irqsave(&wb_err_lock);
    struct vfs_ino_err *e = ino_err_find(mount_base(mnt), ino);
    int rc = e ? wb_err_check(&e->seq, seen) : 0;

    spin_unlock_irqrestore(&wb_err_lock, flags);
    return rc;
}

void vfs_ino_forget(struct vfs_mount *mnt, uint64_t ino)
{
    struct vfs_mount *base = mount_base(mnt);
    struct vfs_ino_err **pp, *gone = NULL;
    uint32_t flags = spin_lock_irqsave(&wb_err_lock);

    for (pp = &base->ino_errs; *pp; pp = &(*pp)->next) {
        if ((*pp)->ino == ino) {
            gone = *pp;
            *pp = gone->next;
            break;
        }
    }
    spin_unlock_irqrestore(&wb_err_lock, flags);
    kfree(gone);
    if (inotify_mount_watched(base)) {
        inotify_gone(base, ino);
    }
}

/** Free the files' error sequences of `m` at the release of its record,
 * when no description of it is left (`mount_release`). */
static void ino_errs_free(struct vfs_mount *m)
{
    uint32_t flags = spin_lock_irqsave(&wb_err_lock);
    struct vfs_ino_err *e = m->ino_errs;

    m->ino_errs = NULL;
    spin_unlock_irqrestore(&wb_err_lock, flags);
    while (e) {
        struct vfs_ino_err *next = e->next;

        kfree(e);
        e = next;
    }
}

/** Each sequence is one word, read with no lock, as Linux's errseq_sample
 * reads it. */
void vfs_wb_err_sample(struct vfs_mount *mnt, uint32_t *file, uint32_t *fs)
{
    const struct vfs_mount *base = mount_base(mnt);
    uint32_t err = *(const volatile uint32_t *)&base->wb_err;

    *file = (err & WB_ERR_SEEN) ? err : 0u;
    err = *(const volatile uint32_t *)&base->sb_wb_err;
    *fs = (err & WB_ERR_SEEN) ? err : 0u;
}

int vfs_syncfs_error(struct vfs_mount *mnt, uint32_t *seen)
{
    uint32_t flags = spin_lock_irqsave(&wb_err_lock);
    int rc = wb_err_check(&mount_base(mnt)->sb_wb_err, seen);

    spin_unlock_irqrestore(&wb_err_lock, flags);
    return rc;
}

int vfs_fsync_error(struct vfs_mount *mnt, uint32_t *seen)
{
    uint32_t flags = spin_lock_irqsave(&wb_err_lock);
    int rc = wb_err_check(&mount_base(mnt)->wb_err, seen);

    spin_unlock_irqrestore(&wb_err_lock, flags);
    return rc;
}

/** The body of `vfs_fsync` and `vfs_fdatasync`: the type's operation `op`, or
 * the device's sync for a type with neither, then the device's flush
 * (`bcache_flush`, which records a failure in the file system's `wb_err`, as
 * the cache and the types record theirs). Then the description's cursor
 * `seen` moves past what `wb_err` holds, whose error is the answer when the
 * sync's own is 0: a write the flusher or an eviction made and that failed
 * is recorded only there, and a later write of the same block that succeeds
 * would hide it, as Linux's fsync reports a mapping's recorded error once to
 * each file (`file_check_and_advance_wb_err`, mm/filemap.c:726). The cursor
 * moves past the sync's own failure too, which was recorded before it
 * returned, so the description is not told it twice. The big lock is taken
 * for the operation of KRFFS alone (`node_lock`). */
static int sync_handle(struct vfs_mount *mnt, void *handle,
                       int (*op)(struct vfs_mount *mnt, void *handle), uint32_t *seen)
{
    int rc, kept, big;

    if (!op) {
        rc = mnt->dev ? bcache_sync(mnt->dev) : 0;
    } else {
        big = node_lock(mnt);
        rc = op(mount_base(mnt), handle);
        node_unlock(big);
    }
    if (rc == 0 && mnt->dev) {
        rc = bcache_flush(mnt->dev);
    }
    kept = vfs_fsync_error(mnt, seen);
    return rc != 0 ? rc : kept;
}

int vfs_fsync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    return sync_handle(mnt, handle, mnt->type->ops->fsync, seen);
}

int vfs_fdatasync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    const struct vfs_ops *ops = mnt->type->ops;

    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    return sync_handle(mnt, handle, ops->fdatasync ? ops->fdatasync : ops->fsync, seen);
}

void vfs_mount_flags_set(struct vfs_mount *m, uint32_t mask, uint32_t flags)
{
    uint32_t irq = spin_lock_irqsave(&mount_table_lock);

    m->flags = (m->flags & ~mask) | (flags & mask);
    spin_unlock_irqrestore(&mount_table_lock, irq);
}

/** `vfs_mount_flags_set` of the file system's flags of the base mount `m` for
 * a remount, which leaves one read-only whose device has failed since the
 * remount asked (`remount_held`). */
static void mount_super_set(struct vfs_mount *m, uint32_t flags)
{
    uint32_t irq = spin_lock_irqsave(&mount_table_lock);

    if (m->write_error) {
        flags |= VFS_MS_RDONLY;
    }
    m->flags = (m->flags & ~VFS_MS_SUPER) | (flags & VFS_MS_SUPER);
    spin_unlock_irqrestore(&mount_table_lock, irq);
}

int vfs_mount_failed(struct vfs_mount *m, int rc)
{
    struct vfs_mount *base = mount_base(m);
    uint32_t irq = spin_lock_irqsave(&mount_table_lock);
    int wrote = !(base->flags & VFS_MS_RDONLY);

    if (!m->write_error) {
        m->write_error = rc;
    }
    base->flags |= VFS_MS_RDONLY; /* the file system's, as SB_RDONLY */
    spin_unlock_irqrestore(&mount_table_lock, irq);
    return wrote;
}

/** A mount made on the device meanwhile, a bind, may be passed by. Its base,
 * which it keeps in the table, is not, and has the failure for both. */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc)
{
    int i;

    vfs_seq_begin();
    rcu_read_lock();
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (!m || m->dev != dev) {
            continue;
        }
        (void)vfs_mount_failed(m, rc);
        if (!m->bind_of) {
            vfs_wb_err_set(m, rc); /* once for a base and its binds */
        }
        klog(KLOG_WARN, "vfs", "read-only: %s: write of sector %d failed (%d)",
             log_path(rcu_dereference(const char, m->covered_path)), (int)lba, rc);
    }
    rcu_read_unlock();
    vfs_seq_end();
}

void vfs_mount_halted(struct vfs_mount *base)
{
    int i;

    vfs_seq_begin();
    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);

        if (!m || vfs_mount_base(m) != base) {
            continue;
        }
        vfs_mount_flags_set(base, VFS_MS_RDONLY, VFS_MS_RDONLY); /* as SB_RDONLY */
        klog(KLOG_WARN, "vfs", "read-only: %s: the file system halted", log_path(m->covered_path));
    }
    vfs_seq_end();
}

int vfs_device_holds(block_device_t *dev)
{
    int i;
    int held = 0;

    rcu_read_lock();
    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);

        if (m && m->dev == dev) {
            held += 1 + (int)vfs_mount_refs(m) + (int)vfs_mount_visits(m);
        }
    }
    rcu_read_unlock();
    return held;
}

/** Whether sync(2) writes the mount `m`, or syncfs(2) of a file of the base
 * mount `base`. */
static int sync_writes(const struct vfs_mount *m, const struct vfs_mount *base)
{
    if (m->bind_of || vfs_mount_gone(m)) {
        return 0;
    }
    return m->dev || m->nodev_sync == VFS_NODEV_SYNC ||
           (m == base && m->nodev_sync != VFS_NODEV_NONE);
}

int vfs_type_sync(struct vfs_mount *base)
{
    int big, rc;

    if (!base->type->ops->sync) {
        return 0;
    }
    big = node_lock(base);
    rc = base->type->ops->sync(base);
    node_unlock(big);
    return rc;
}

/** Write what the file system of the base mount `m` holds in memory to its
 * medium, for a caller on it (`vfs_enter_sync`): the answer of the type's sync.
 * Sleeps. */
static int mount_write(struct vfs_mount *m)
{
    int rc = vfs_type_sync(m);

    if (m->dev && bcache_sync(m->dev) == 0) {
        (void)bcache_flush(m->dev);
    }
    return rc;
}

/* What `sync_enter` made of a slot. */
#define SYNC_PASSED  0 /* no mount there, or none to write */
#define SYNC_ENTERED 1 /* the mount is entered, for `vfs_leave_own` */
#define SYNC_REFUSED 2 /* it is being made or unmounted (`struct vfs_ending`) */

/** Enter the mount `m`, which the caller read from its slot, for a write of
 * what it holds (`vfs_enter_sync`) when `wanted` says it is one of those: a
 * SYNC_ value. In the read section of RCU in which the slot was read, which
 * keeps the record until the visit does (`writeback_enter`). */
static int sync_enter(struct vfs_mount *m, int wanted, struct vfs_ending *end)
{
    if (!wanted) {
        return SYNC_PASSED;
    }
    return vfs_enter_sync(m, end) == 0 ? SYNC_ENTERED : SYNC_REFUSED;
}

int vfs_sync_all(const struct vfs_mount *asked)
{
    const struct vfs_mount *base = asked ? vfs_mount_base(asked) : NULL;
    struct vfs_ending end;
    struct vfs_mount *m;
    int i = 0, rc, got, answer = 0;

    while (i < vfs_mount_slots()) {
        rcu_read_lock();
        m = mount_slot(i);
        got = sync_enter(m, m && sync_writes(m, base), &end);
        rcu_read_unlock();
        if (got == SYNC_REFUSED) {
            i += !end.mnt || vfs_ending_wait(&end) != 0;
            continue;
        }
        i++;
        if (got == SYNC_PASSED) {
            continue;
        }
        rc = mount_write(m);
        answer = m == base && !m->dev ? rc : answer;
        vfs_leave_own(m);
    }
    return answer;
}

/* Covers each mount's `aged`, 64 bits, which i686 reads in two. */
static struct spinlock aged_lock = SPINLOCK_INIT_NAMED("mount.aged");

/** Whether the age of `m` (`aged`) is at or before a nonzero `before`, the
 * age then cleared. */
static int aged_take(struct vfs_mount *m, uint64_t before)
{
    uint32_t flags = spin_lock_irqsave(&aged_lock);
    int due = before != 0 && m->aged != 0 && m->aged <= before;

    if (due) {
        m->aged = 0;
    }
    spin_unlock_irqrestore(&aged_lock, flags);
    return due;
}

/*
 * The files given to other volumes. A move between two volumes is a copy, or a
 * new symbolic link, and a removal, which nothing but their order keeps apart
 * from two calls that have nothing to do with each other. Within a volume its
 * file system keeps the order; between two of them the removal waits here, but
 * only for what programs of its own session gave another volume, so that a
 * browser's removal does not stand behind somebody else's copy to a slow disk.
 * Linux keeps no such order.
 */
static struct spinlock given_lock = SPINLOCK_INIT;
static wait_queue_t given_wq; /* those that wait for another's write (`giving`) */

/** The bit of the caller's session in `given_by`. Two sessions may share one,
 * and each then waits for the other's files too. */
static uint32_t given_bit(void)
{
    return current_proc ? 1u << (current_proc->sid % 32u) : 1u;
}

void vfs_given(struct vfs_mount *mnt)
{
    uint32_t bit = given_bit();
    uint32_t flags = spin_lock_irqsave(&given_lock);

    mnt->given_by |= bit;
    mnt->given_new |= bit;
    spin_unlock_irqrestore(&given_lock, flags);
}

/** Whether `m`, a record of the table or NULL, is the base mount of another
 * volume than that of `base`, to which the session of `bit` gave files. */
static int given_other(const struct vfs_mount *m, const struct vfs_mount *base, uint32_t bit)
{
    return m && m != base && !m->bind_of && (*(const volatile uint32_t *)&m->given_by & bit) != 0;
}

int vfs_removal_waits(struct vfs_mount *mnt, void *dir, void *node, const char *name)
{
    struct vfs_mount *base = mount_base(mnt);
    const struct vfs_ops *ops = mnt->type->ops;
    uint32_t bit = given_bit(), flags;
    struct vfs_stat st;
    void *found = NULL;
    int i, waits = 0;

    if (!mnt->dev) {
        return 0; /* what a power cut takes anyway */
    }
    flags = spin_lock_irqsave(&mount_table_lock);
    for (i = 0; !waits && i < mount_slots; i++) {
        waits = given_other(mounts[i], base, bit);
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
    if (!waits || (!node && ops->lookup(base, dir, name, &found) != 0)) {
        return 0;
    }
    node = node ? node : found;
    if (ops->removal_takes) {
        waits = ops->removal_takes(base, dir, node);
    } else {
        waits = ops->getattr(base, node, &st) == 0 && st.nlink <= 1 &&
                ((st.mode & VFS_S_IFMT) == VFS_S_IFLNK ||
                 ((st.mode & VFS_S_IFMT) == VFS_S_IFREG && st.size != 0));
    }
    if (found && ops->put) {
        ops->put(base, found);
    }
    return waits;
}

/** The wait condition of `given_write`: no write of the files given to the
 * mount `arg` is under way. */
static int given_idle(void *arg)
{
    return !*(const volatile int *)&((const struct vfs_mount *)arg)->giving;
}

/** Begin the write of what was given to `m` for the session `bit`: 1, 0 when
 * the medium has the session's files by now, or -EAGAIN while another thread
 * writes. */
static int given_begin(struct vfs_mount *m, uint32_t bit)
{
    uint32_t flags = spin_lock_irqsave(&given_lock);
    int rc = m->giving ? -EAGAIN : (m->given_by & bit) != 0;

    if (rc == 1) {
        m->giving = 1;
        m->given_new = 0;
    }
    spin_unlock_irqrestore(&given_lock, flags);
    return rc;
}

/** Put on the medium what was given to `m`, which the caller has entered, for
 * a removal of the session `bit`. The sessions that gave nothing since the
 * write began are let go; after a failure only the caller's own, so that each
 * other one is told by a write of its own. One thread writes at a time, and the
 * others wait for its end and look again. Sleeps. */
static int given_write(struct vfs_mount *m, uint32_t bit)
{
    uint32_t flags;
    int rc;

    while ((rc = given_begin(m, bit)) == -EAGAIN) {
        wq_wait_event_nointr(&given_wq, given_idle, m);
    }
    if (rc == 0) {
        return 0;
    }
    rc = vfs_mount_gone(m) || !m->type->ops->give ? -EIO : m->type->ops->give(m);
    flags = spin_lock_irqsave(&given_lock);
    m->given_by &= m->given_new | (rc == 0 ? 0 : ~bit);
    m->giving = 0;
    spin_unlock_irqrestore(&given_lock, flags);
    wq_wake_all(&given_wq);
    return rc;
}

int vfs_given_write(const struct vfs_mount *mnt)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);
    uint32_t bit = given_bit();
    struct vfs_ending end;
    struct vfs_mount *m;
    int i = 0, got, err, rc = 0;

    while (i < vfs_mount_slots()) {
        rcu_read_lock();
        m = mount_slot(i);
        got = sync_enter(m, given_other(m, base, bit), &end);
        rcu_read_unlock();
        if (got == SYNC_REFUSED) {
            err = end.mnt ? vfs_ending_wait(&end) : 0; /* its unmount writes all there is */
            if (err != 0) {
                return err;
            }
            i += !end.mnt;
            continue;
        }
        i++;
        if (got == SYNC_ENTERED) {
            err = given_write(m, bit);
            rc = rc != 0 ? rc : err;
            vfs_leave_own(m);
        }
    }
    return rc;
}

/**
 * Enter the mount in slot `i` for the flusher: `*m` set to it, or to NULL for
 * a slot whose mount has nothing of its own to write, a bind, one with no
 * device and one whose device has gone among them, or is not active. 1, or 0
 * past the table's end. The caller leaves it by `vfs_leave_own`. The big lock
 * need not be held. The slot is read and the mount entered in one RCU read
 * section, so that its record, freed a grace period after it leaves the table
 * (`mount_release`), is there until the visit keeps it, as Linux takes a
 * superblock off its list and a hold of it under `sb_lock`
 * (`iterate_supers`, fs/super.c).
 */
static int writeback_enter(int i, struct vfs_mount **m)
{
    int more;

    rcu_read_lock();
    more = i < vfs_mount_slots();
    *m = more ? mount_slot(i) : NULL;
    if (*m && ((*m)->state != VFS_ACTIVE || !(*m)->dev || (*m)->bind_of || vfs_mount_gone(*m) ||
               vfs_enter_own(*m) != 0)) {
        *m = NULL;
    }
    rcu_read_unlock();
    return more;
}

/** The type's `writeback` of the entered mount `m`, 0 for a type with none. */
static int type_writeback(struct vfs_mount *m, uint64_t before)
{
    return m->type->ops->writeback ? m->type->ops->writeback(m, before) : 0;
}

void vfs_writeback_all(uint64_t before, uint64_t since)
{
    struct vfs_mount *m;
    int i;

    for (i = 0; writeback_enter(i, &m); i++) {
        if (!m) {
            continue;
        }
        if (aged_take(m, before)) { /* before the writes, so an age kept meanwhile stays */
            (void)type_writeback(m, ~(uint64_t)0);
            (void)bcache_writeback(m->dev, bcache_marks());
        } else if (before != 0 && type_writeback(m, before) > 0) {
            (void)bcache_writeback(m->dev, bcache_marks());
        } else {
            (void)bcache_writeback(m->dev, since);
        }
        vfs_leave_own(m);
    }
}

void vfs_writeback_aged(struct vfs_mount *mnt, uint64_t born)
{
    struct vfs_mount *base = mount_base(mnt);
    uint32_t flags = spin_lock_irqsave(&aged_lock);

    born = born ? born : 1u;
    if (base->aged == 0 || born < base->aged) {
        base->aged = born;
    }
    spin_unlock_irqrestore(&aged_lock, flags);
}

/** Whether the attributes of `node` of `mnt` follow from its class alone
 * (`synth_getattr`), a node of /sys or a directory of /dev, or are read under
 * the lock of their own table, a device's or an entry's made under /dev. Those
 * of a terminal are in a table that the big lock guards. */
static int attrs_by_class(struct vfs_mount *mnt, void *node)
{
    const struct vpath *vp = walk_by_table(mnt) ? vfs_synth_vpath(mnt, node) : NULL;

    return vp &&
           (vp->kind == VNODE_SYS_DIR || vp->kind == VNODE_SYS_FILE || vp->kind == VNODE_SYS_LINK ||
            vp->kind == VNODE_DEV_DIR || vp->kind == VNODE_DEV_SUBDIR ||
            vp->kind == VNODE_DEV_MADE || (vp->kind == VNODE_DEV && !vp->view.pts));
}

/** The lock is taken for a node of a type that is not `vfs_attrs_unlocked`,
 * such as /proc, unless `attrs_by_class`. */
int vfs_getattr_any(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    int big = !vfs_attrs_unlocked(mnt) && !attrs_by_class(mnt, node) && !bkl_held();
    int rc;

    if (big) {
        bkl_enter();
    }
    rc = vfs_getattr(mnt, node, st);
    node_unlock(big);
    return rc;
}

int vfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (!mnt->type->ops->getattr) {
        return -EINVAL;
    }
    return mnt->type->ops->getattr(mount_base(mnt), node, st);
}

/* The attributes the wrappers read for inotify and for the inode flags.
 * Those inotify reports are read only while a watch exists
 * (`inotify_watches`). */

/** The attributes of `node`, into `st`; 0, or -1 when the type has no
 * `getattr` or it fails. */
static int watched_node(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    return mnt->type->ops->getattr && mnt->type->ops->getattr(mount_base(mnt), node, st) == 0 ? 0
                                                                                              : -1;
}

/** The attributes of the entry `name` of `dir`, into `st`; 0, or -1 when
 * there is none. */
static int watched_entry(struct vfs_mount *mnt, void *dir, const char *name, struct vfs_stat *st)
{
    void *found;
    int rc;

    if (!mnt->type->ops->lookup ||
        mnt->type->ops->lookup(mount_base(mnt), dir, name, &found) != 0) {
        return -1;
    }
    rc = watched_node(mnt, found, st);
    node_put(mnt, found);
    return rc;
}

/** The immutable and append-only flags among the attributes `st`, 0 for a type
 * that keeps no inode flags. */
static uint32_t guard_flags(const struct vfs_stat *st)
{
    return st->flags_known ? st->flags & (VFS_FL_IMMUTABLE | VFS_FL_APPEND) : 0u;
}

/** The immutable and append-only flags of `node`. */
static uint32_t guard_node(struct vfs_mount *mnt, void *node)
{
    struct vfs_stat st;

    if (mnt->type->ops->walk_attrs) {
        mnt->type->ops->walk_attrs(node, &st);
        return guard_flags(&st);
    }
    return watched_node(mnt, node, &st) == 0 ? guard_flags(&st) : 0u;
}

/** The immutable and append-only flags of the entry `name` of `dir`, whose
 * names the caller's lock keeps; 0 for no such entry. On a type a walk reads
 * without the big lock, the name's node is read where that walk would find it,
 * under RCU and with no hold taken. */
static uint32_t guard_entry(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct vfs_mount *base = mount_base(mnt);
    const struct vfs_ops *ops = base->type->ops;
    struct vfs_stat st;
    void *found;
    int rc = -EAGAIN;

    if (ops->walk_attrs) {
        rcu_read_lock();
        rc = ops->lookup_rcu ? ops->lookup_rcu(base, dir ? dir : base->root, name, &found)
                             : dcache_lookup_rcu(base, dir ? dir : base->root, name, &found, NULL);
        if (rc == 0) {
            ops->walk_attrs(found, &st);
        }
        rcu_read_unlock();
    }
    if (rc == -EAGAIN) {
        rc = watched_entry(mnt, dir, name, &st);
    }
    return rc == 0 ? guard_flags(&st) : 0u;
}

/** IN_ISDIR for the attributes `st` of a directory, else 0. */
static uint32_t watched_isdir(const struct vfs_stat *st)
{
    return (st->mode & 0170000u) == 0040000u ? IN_ISDIR : 0u;
}

/** Tell inotify, while a watch exists, that the entry `name` was made in
 * `dir`; `isdir` is IN_ISDIR for a directory, else 0. */
static void watch_made(struct vfs_mount *mnt, void *dir, const char *name, uint32_t isdir)
{
    struct vfs_stat st;

    if (inotify_watches && watched_node(mnt, dir, &st) == 0) {
        inotify_child(mnt, st.ino, name, IN_CREATE | isdir, 0);
    }
}

/**
 * Tell inotify that the entry `name` of the directory `dir_ino` is gone,
 * and `was` is what it named: a file's links changed, as Linux reports with
 * IN_ATTRIB, and a directory, or a file with no link left, is gone itself.
 * Linux reports that of a file at its last close; here it is at its last
 * link's removal.
 */
static void watch_removed(struct vfs_mount *mnt, uint64_t dir_ino, const char *name,
                          const struct vfs_stat *was)
{
    uint32_t isdir = watched_isdir(was);

    if (!isdir) {
        inotify_file(mnt, was->ino, IN_ATTRIB);
    }
    inotify_child(mnt, dir_ino, name, IN_DELETE | isdir, 0);
    if (isdir || was->nlink <= 1) {
        inotify_gone(mnt, was->ino);
    }
}

uint32_t vfs_setattr_events(int what)
{
    uint32_t mask = 0;

    if (what & (VFS_SET_MODE | VFS_SET_UID | VFS_SET_GID)) {
        mask |= IN_ATTRIB;
    }
    if (what & VFS_SET_SIZE) {
        mask |= IN_MODIFY;
    }
    if ((what & (VFS_SET_ATIME | VFS_SET_MTIME)) == (VFS_SET_ATIME | VFS_SET_MTIME)) {
        mask |= IN_ATTRIB;
    } else if (what & VFS_SET_ATIME) {
        mask |= IN_ACCESS;
    } else if (what & VFS_SET_MTIME) {
        mask |= IN_MODIFY;
    }
    return mask;
}

int vfs_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct vfs_stat now;
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if ((what & VFS_SET_SIZE) && loop_backs(mnt, node)) {
        return -EBUSY;
    }
    if (mount_rdonly(mnt) || !mnt->type->ops->setattr) {
        return -EROFS;
    }
    if ((what & ~(VFS_SET_FLAGS | VFS_SET_CTIME)) && guard_node(mnt, node)) {
        return -EPERM; /* notify_change's rule for an immutable or append-only file */
    }
    rc = mnt->type->ops->setattr(mount_base(mnt), node, what, st);
    if (what & VFS_SET_SIZE) {
        filecache_forget(mnt, node);
    }
    if (rc == 0 && inotify_watches) {
        uint32_t events = vfs_setattr_events(what);

        if (events && watched_node(mnt, node, &now) == 0) {
            inotify_file(mnt, now.ino, events);
        }
    }
    return rc;
}

int vfs_open_node(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    int rc;

    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mnt->type->ops->open) {
        rc = mnt->type->ops->open(mount_base(mnt), node, flags, handle);
        if (rc != 0) {
            return rc;
        }
    } else {
        *handle = node;
    }
    mount_count_add(&mount_line(mnt)->opens, 1);
    return 0;
}

int vfs_open_cut(const struct vfs_mount *mnt, void *handle)
{
    return mnt->type->ops->open_cut && mnt->type->ops->open_cut(handle);
}

void vfs_release(struct vfs_mount *mnt, void *handle)
{
    if (mnt->type->ops->release) {
        mnt->type->ops->release(mount_base(mnt), handle);
    }
    mount_count_add(&mount_line(mnt)->releases, 1);
}

int vfs_flush(struct vfs_mount *mnt, void *handle, const void *owner)
{
    return mnt->type->ops->flush ? mnt->type->ops->flush(mount_base(mnt), handle, owner) : 0;
}

int vfs_map_check(struct vfs_mount *mnt, void *handle, int shared, uint32_t prot)
{
    return mnt->type->ops->map ? mnt->type->ops->map(mount_base(mnt), handle, shared, prot) : 0;
}

void vfs_umount_begin(struct vfs_mount *mnt)
{
    if (mnt->type->ops->umount_begin) {
        mnt->type->ops->umount_begin(mount_base(mnt));
    }
}

int vfs_pin(struct vfs_mount *mnt, void *node, void **token)
{
    *token = NULL;
    return mnt->type->ops->pin ? mnt->type->ops->pin(mount_base(mnt), node, token) : 0;
}

void vfs_unpin(struct vfs_mount *mnt, void *token)
{
    if (token) {
        mnt->type->ops->unpin(mount_base(mnt), token);
    }
}

int vfs_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent)
{
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (!mnt->type->ops->readdir) {
        return -EINVAL;
    }
    k_memset(ent, 0, sizeof(*ent));
    return mnt->type->ops->readdir(mount_base(mnt), handle, cursor, ent);
}

int vfs_iterate(struct vfs_mount *mnt, void *handle, uint32_t *cursor, vfs_dirent_put put,
                void *arg)
{
    struct vfs_dirent ent;
    int rc;

    if (!vfs_mount_gone(mnt) && mnt->type->ops->iterate) {
        return mnt->type->ops->iterate(mount_base(mnt), handle, cursor, put, arg);
    }
    for (;;) {
        uint32_t next = *cursor;

        rc = vfs_readdir(mnt, handle, &next, &ent);
        if (rc <= 0) {
            return rc;
        }
        if (put(arg, &ent, next)) {
            return 0;
        }
        *cursor = next;
    }
}

/**
 * Begin the change of the name `name` in `dir` that a wrapper below makes on
 * `mnt`, for the walks without the big lock that come through it
 * (`dcache_change_begin`), on a type whose names they read: before the type's
 * call, `first`, and after it on a file system that a program serves, which
 * may walk that name itself before it answers. A wrapper calls it once with
 * `first` set and once without, and ends the change with `name_end` once the
 * name cache and the records of open files have it; one of two names begins
 * both first.
 */
static void name_begin(struct vfs_mount *mnt, const void *dir, const char *name, int first)
{
    if (!vfs_served(mnt) == !!first && walk_cacheable(mount_base(mnt))) {
        dcache_change_begin(mount_base(mnt), dir, name);
    }
}

/** End the change of a name `name_begin` began. */
static void name_end(struct vfs_mount *mnt, const void *dir, const char *name)
{
    if (walk_cacheable(mount_base(mnt))) {
        dcache_change_end(mount_base(mnt), dir, name);
    }
}

/** The kind of a change of a name on `mnt` that is `kind` where the names have
 * counts (`name_begin`): on another type also WALK_OTHERS, which a walk asks of
 * such a name (`walk_lookup_big`), and on the KRFFS root WALK_PLACES, since a
 * walk without the big lock crosses that root by its names (`cached_hop`). */
static int names_kind(struct vfs_mount *mnt, int kind)
{
    const struct vfs_mount *base = mount_base(mnt);

    return base->type == &vfs_krffs_type ? WALK_PLACES
           : walk_cacheable(base)        ? kind
                                         : kind | WALK_OTHERS;
}

/**
 * Begin the same change for every other walk, with the walk sequence: before
 * the type's call, `first`, and after it on a mount that sets
 * `names_after_call`, FUSE's, overlay's, ext2's, FAT32's, exFAT's and tmpfs's,
 * whose calls may wait for a process, a layer or the disk, or give way as they
 * free a file's pages, while every walk of a path would wait for the change.
 * The change then brackets only the VFS's own records, which it updates after
 * the call, and a walk that spans the call sees the sequence move; during the
 * call the directories' locks, or the volume's on FAT32 and exFAT, which the
 * call holds and the type's lookups take, keep a lookup there from its
 * intermediate states. Each wrapper calls it once with `first` set and once
 * without, and ends the change with `names_end`; `kind` is WALK_COUNTED or
 * WALK_RENAME. The names of KRFFS have no counts, and a walk without the big
 * lock crosses the boot root by them (`cached_hop`), so any change of one is of
 * WALK_PLACES.
 */
static void names_begin(struct vfs_mount *mnt, int first, int kind)
{
    if (!mount_base(mnt)->names_after_call == !!first) {
        vfs_seq_begin_as(names_kind(mnt, kind));
    }
}

/** End the change `names_begin` began. May sleep (`vfs_seq_end`). */
static void names_end(struct vfs_mount *mnt, int kind)
{
    vfs_seq_end_as(names_kind(mnt, kind));
}

/** Give the name cache what a call has left of the name `name` in `dir` when
 * that is `known`: `node`, or NULL for a name removed (`dcache_set`).
 * Otherwise, as after a failure, forget the name, and the next lookup asks
 * the type. The caller is inside the change of the name (`name_begin`). May
 * sleep. */
static void name_left(struct vfs_mount *mnt, void *dir, const char *name, void *node, int known)
{
    if (known) {
        dcache_set(mount_base(mnt), dir, name, node);
    } else {
        dcache_forget(mount_base(mnt), dir, name);
    }
}

/** The body of `vfs_create`, and of `vfs_create_open` when `flags` is not
 * NULL. */
static int create_named(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                        const int *flags, void **node)
{
    const struct vfs_ops *ops = mnt->type->ops;
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt) || !ops->create) {
        return -EROFS;
    }
    name_begin(mnt, dir, name, 1);
    names_begin(mnt, 1, WALK_COUNTED);
    if (flags && ops->create_open) {
        rc = ops->create_open(mount_base(mnt), dir, name, mode, *flags, node);
    } else {
        rc = ops->create(mount_base(mnt), dir, name, mode, node);
    }
    name_begin(mnt, dir, name, 0);
    names_begin(mnt, 0, WALK_COUNTED);
    name_left(mnt, dir, name, rc == 0 ? *node : NULL, rc == 0);
    name_end(mnt, dir, name);
    names_end(mnt, WALK_COUNTED);
    if (rc == 0) {
        watch_made(mnt, dir, name, 0);
    }
    return rc;
}

int vfs_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    return create_named(mnt, dir, name, mode, NULL, node);
}

int vfs_create_open(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, int flags,
                    void **node)
{
    return create_named(mnt, dir, name, mode, &flags, node);
}

int vfs_tmpfile(struct vfs_mount *mnt, void *dir, uint32_t mode, int flags, void **node)
{
    const struct vfs_ops *ops = mnt->type->ops;

    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt)) {
        return -EROFS;
    }
    if (guard_node(mnt, dir) & VFS_FL_IMMUTABLE) {
        return -EPERM; /* inode_permission's rule for MAY_WRITE */
    }
    if (ops->create_open) {
        return ops->create_open(mount_base(mnt), dir, NULL, mode, flags, node);
    }
    if (!ops->tmpfile) {
        return -EOPNOTSUPP;
    }
    return ops->tmpfile(mount_base(mnt), dir, mode, !(flags & VFS_O_EXCL), node);
}

void vfs_uncache(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t len)
{
    if (!vfs_mount_gone(mnt) && mnt->type->ops->uncache) {
        mnt->type->ops->uncache(mount_base(mnt), handle, offset, len);
    }
}

uint64_t vfs_data_at(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t end)
{
    if (vfs_mount_gone(mnt) || !mnt->type->ops->data_at || offset >= end) {
        return offset;
    }
    return mnt->type->ops->data_at(mount_base(mnt), handle, offset, end);
}

int vfs_unlink_name(struct vfs_mount *mnt, void *dir, const char *name, int missing)
{
    struct vfs_stat was, parent;
    int watched;
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt) || !mnt->type->ops->unlink) {
        return -EROFS;
    }
    if (guard_node(mnt, dir) || (!missing && guard_entry(mnt, dir, name))) {
        return -EPERM; /* may_delete's rule */
    }
    if (missing && mnt->type->ops->unlink_absent) {
        return mnt->type->ops->unlink_absent(mount_base(mnt));
    }
    watched = !missing && inotify_watches && watched_entry(mnt, dir, name, &was) == 0 &&
              watched_node(mnt, dir, &parent) == 0;
    name_begin(mnt, dir, name, 1);
    names_begin(mnt, 1, WALK_COUNTED);
    dcache_forget(mount_base(mnt), dir, name);
    rc = mnt->type->ops->unlink(mount_base(mnt), dir, name);
    name_begin(mnt, dir, name, 0);
    names_begin(mnt, 0, WALK_COUNTED);
    name_left(mnt, dir, name, NULL, rc == 0);
    if (rc == 0) {
        vfs_name_unlink(mnt, dir, name);
    }
    name_end(mnt, dir, name);
    names_end(mnt, WALK_COUNTED);
    if (rc == 0 && watched) {
        watch_removed(mnt, parent.ino, name, &was);
    }
    return rc;
}

int vfs_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt) || !mnt->type->ops->mkdir) {
        return -EROFS;
    }
    name_begin(mnt, dir, name, 1);
    names_begin(mnt, 1, WALK_COUNTED);
    rc = mnt->type->ops->mkdir(mount_base(mnt), dir, name, mode);
    name_begin(mnt, dir, name, 0);
    names_begin(mnt, 0, WALK_COUNTED);
    dcache_forget(mount_base(mnt), dir, name);
    name_end(mnt, dir, name);
    names_end(mnt, WALK_COUNTED);
    if (rc == 0) {
        watch_made(mnt, dir, name, IN_ISDIR);
    }
    return rc;
}

int vfs_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct vfs_stat was, parent;
    void *victim;
    int watched;
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt) || !mnt->type->ops->rmdir) {
        return -EROFS;
    }
    if (guard_node(mnt, dir) || guard_entry(mnt, dir, name)) {
        return -EPERM; /* may_delete's rule */
    }
    watched = inotify_watches && watched_entry(mnt, dir, name, &was) == 0 &&
              watched_node(mnt, dir, &parent) == 0;
    name_begin(mnt, dir, name, 1);
    names_begin(mnt, 1, WALK_COUNTED);
    victim = dcache_forget_victim(mount_base(mnt), dir, name);
    rc = mnt->type->ops->rmdir(mount_base(mnt), dir, name);
    name_begin(mnt, dir, name, 0);
    names_begin(mnt, 0, WALK_COUNTED);
    name_left(mnt, dir, name, NULL, rc == 0);
    dcache_forget_dir(mount_base(mnt), victim);
    name_end(mnt, dir, name);
    names_end(mnt, WALK_COUNTED);
    if (rc == 0 && watched) {
        watch_removed(mnt, parent.ino, name, &was);
    }
    return rc;
}

/**
 * Whether a rename may not take `oldname` out of `olddir` into `newname` of
 * `newdir`, Linux's may_delete and may_create: a flag on the old directory
 * or the name moved, an immutable new directory, or, when the new name has
 * a file, a flag on that file or an append-only new directory.
 */
static int rename_guarded(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                          const char *newname)
{
    struct vfs_stat st;
    uint32_t to = guard_node(mnt, newdir);

    if (guard_node(mnt, olddir) || guard_entry(mnt, olddir, oldname) || (to & VFS_FL_IMMUTABLE)) {
        return 1;
    }
    if (watched_entry(mnt, newdir, newname, &st) != 0) {
        return 0;
    }
    return (to & VFS_FL_APPEND) || guard_entry(mnt, newdir, newname);
}

/** Whether `c`, a slot of the table, is a mount over a node of the file
 * system `base` shows, one being made or unmounted too, whose place a rename
 * there may move. A record off the hash has given back its hold on the node
 * (`mount_remove`). Under the tree lock; or for a first look in a read section
 * of RCU, beside which the end of the parent takes `c` off it
 * (`vfs_mount_off`). */
static int place_on(const struct vfs_mount *c, const struct vfs_mount *base)
{
    const struct vfs_mount *parent = c ? rcu_dereference(const struct vfs_mount, c->parent) : NULL;

    return parent && c->hash_at && vfs_mount_base(parent) == base;
}

/** Whether a mount covers a node of the file system `base` shows, by a first
 * look for a caller without the tree lock. */
static int places_on(const struct vfs_mount *base)
{
    int i, on = 0;

    rcu_read_lock();
    for (i = 0; i < vfs_mount_slots() && !on; i++) {
        on = place_on(vfs_mount_at(i), base);
    }
    rcu_read_unlock();
    return on;
}

/** Whether mount `d` is `c` or a mount below it in the tree. */
static int mount_below(const struct vfs_mount *d, const struct vfs_mount *c)
{
    int depth;

    for (depth = 0; d && depth < 256; d = d->parent, depth++) {
        if (d == c) {
            return 1;
        }
    }
    return 0;
}

/** Give the mount `c` the place `now`, and each mount below it, whose place
 * begins with the old one, the same new front, in one change of what paths
 * name, so that a mount or a bind that has read an old place starts again
 * (`vfs_stamp_still`). A place that would be too long stays. Whether the
 * place of `c` itself moved. Under the tree lock. */
static int place_moved(const struct vfs_mount *c, const char *now)
{
    const char *was = vfs_text_copy(c->covered_path);
    uint32_t len = was ? (uint32_t)k_strlen(was) : 0;
    uint32_t front = (uint32_t)k_strlen(now);
    int j, moved = 0;

    if (!was) {
        return 0;
    }
    vfs_seq_begin();
    for (j = 0; j < mount_slots; j++) {
        struct vfs_mount *d = vfs_mount_at(j);
        const char *place;

        if (!d || !mount_below(d, c) ||
            (!streq(d->covered_path, was) && !path_under(d->covered_path, was, len)) ||
            front + (uint32_t)k_strlen(d->covered_path + len) >= VFS_COVERED_PATH_MAX) {
            continue;
        }
        place = vfs_text_join(now, d->covered_path + len);
        if (place) {
            vfs_mount_place_set(d, place);
            moved |= d == c;
        }
    }
    vfs_seq_end();
    vfs_text_free(was);
    return moved;
}

/** What the mount in slot `i` is over, when that is a node of the file system
 * `base` shows, held and its mount entered, into `at`: 1, or 0 for none.
 *
 * The parent is counted in use whatever its state (`vfs_enter` would refuse
 * one that an unmount drains): that unmount finds the mount on it, once the
 * count is given back, and leaves the parent as it was. */
static int place_hold(int i, const struct vfs_mount *base, struct vfs_ref *at)
{
    const struct vfs_mount *c;
    int on;

    vfs_tree_lock();
    c = vfs_mount_at(i);
    on = place_on(c, base);
    if (on) {
        at->mnt = c->parent;
        mount_visit(at->mnt);
        at->node = c->covered;
        vfs_ref_hold(at);
    }
    vfs_tree_unlock();
    return on;
}

/**
 * One pass of `vfs_places_renamed` over the table, with `now` of
 * VFS_COVERED_PATH_MAX bytes to work in: whether a place was moved. The path
 * may sleep, so the covered node is held over it and the slot read again after
 * it: whatever mount is over that node then has the path for its place. A place
 * whose path cannot be had stays.
 */
static int places_pass(const struct vfs_mount *base, char *now)
{
    int i, moved = 0;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *c;
        struct vfs_ref at;
        int rc;

        rcu_read_lock();
        rc = place_on(vfs_mount_at(i), base);
        rcu_read_unlock();
        if (!rc || !place_hold(i, base, &at)) {
            continue;
        }
        rc = vfs_node_path(at.mnt, at.node, now, VFS_COVERED_PATH_MAX);
        vfs_tree_lock();
        c = vfs_mount_at(i);
        if (rc == 0 && place_on(c, base) && c->parent == at.mnt && c->covered == at.node &&
            !streq(now, c->covered_path)) {
            moved |= place_moved(c, now);
        }
        vfs_tree_unlock();
        vfs_ref_release(&at);
    }
    return moved;
}

/**
 * Each mount that covers a node of the file system `base` shows, and whose
 * place, as its parent gives the covered node's path (`vfs_node_path`), is
 * no longer the one it records takes that path, and the mounts below it
 * follow (`place_moved`). The tables, the gathering of a recursive bind and
 * the propagation read the places as text, where Linux reads the dentries a
 * rename moves. A pass that moved a place is followed by another, since a
 * mount namespace copied while the pass slept may have the old place in a
 * slot the pass had left behind.
 */
void vfs_places_renamed(struct vfs_mount *base)
{
    char *now = kmalloc(VFS_COVERED_PATH_MAX);
    int big = !bkl_held();

    if (!now) {
        return;
    }
    if (big) {
        bkl_enter();
    }
    while (places_pass(base, now)) {
    }
    if (big) {
        bkl_exit();
    }
    kfree(now);
}

/** Whether the rename of `oldname` in `opar`, or with `swap` the exchange
 * with `newname` in `npar`, is to move a directory that may be above a
 * mount: by the nodes the rename's hold `h` has locked, or on a type whose
 * nodes have no locks by a lookup, once a mount covers a node there. */
static int rename_moves_dir(const struct vfs_ref *opar, const char *oldname,
                            const struct vfs_ref *npar, const char *newname, int swap,
                            const struct vfs_rename_hold *h)
{
    struct vfs_mount *mnt = opar->mnt;
    struct vfs_stat st;

    if (!h || vfs_file_locked(mnt)) {
        return h && h->dirs;
    }
    if (!places_on(mount_base(mnt))) {
        return 0;
    }
    if (watched_entry(mnt, opar->node, oldname, &st) == 0 && watched_isdir(&st)) {
        return 1;
    }
    return swap && watched_entry(mnt, npar->node, newname, &st) == 0 && watched_isdir(&st);
}

/** Note in the hold `h` of a rename on `mnt` that moved a directory, with
 * `dir` set, whether places of mounts may have moved with it, for
 * `vfs_rename_unlock`. Within the change of the names, and under the tree
 * lock: a mount checks its walk's stamp and enters the table in one hold of
 * that lock, so it is there by now, or it comes later, finds the stamp moved
 * and walks again. */
static void rename_note(struct vfs_mount *mnt, int dir, struct vfs_rename_hold *h)
{
    if (dir) {
        vfs_tree_lock();
        h->moved = places_on(mount_base(mnt));
        vfs_tree_unlock();
    }
}

/** Forget the two names of a rename before the type's call, and what is in
 * the directory it replaces, which is returned as `dcache_forget_victim`
 * returns it; NULL with `swap`, an exchange, which replaces nothing. */
static void *renamed_forget(const struct vfs_ref *opar, const char *oldname,
                            const struct vfs_ref *npar, const char *newname, int swap)
{
    struct vfs_mount *base = mount_base(opar->mnt);

    dcache_forget(base, opar->node, oldname);
    if (!swap) {
        return dcache_forget_victim(base, npar->node, newname);
    }
    dcache_forget(base, npar->node, newname);
    return NULL;
}

/**
 * `name_left` for the two names of a rename: the new one has the node the old
 * one had, and the old one is gone, or under VFS_RENAME_EXCHANGE has the
 * other's, as Linux's `d_move` and `d_exchange` change the dentries. `h` has
 * the nodes and is NULL after a failure. Both names are forgotten then, and
 * when they are two of one file, which a rename leaves as they are, and for
 * a whiteout, whose node the type does not give.
 */
static void renamed_left(const struct vfs_ref *opar, const char *oldname,
                         const struct vfs_ref *npar, const char *newname, uint32_t flags,
                         const struct vfs_rename_hold *h)
{
    struct vfs_mount *mnt = opar->mnt;
    int swap = (flags & VFS_RENAME_EXCHANGE) != 0;
    int known = h && h->from && (!swap || h->to) && !(flags & VFS_RENAME_WHITEOUT);

    name_left(mnt, opar->node, oldname, known && swap ? h->to : NULL, known);
    name_left(mnt, npar->node, newname, known ? h->from : NULL, known);
}

/**
 * The rename of `vfs_rename` and `vfs_rename_flags`: with `flags` 0 the
 * type's `rename`, and otherwise its `rename_flags`, which a type without
 * answers with -EINVAL after the read-only mount's -EROFS and the flags'
 * -EPERM, as Linux makes those checks before the file system sees the
 * flags. Under
 * VFS_RENAME_EXCHANGE nothing is replaced: both names keep their entries in
 * the name cache's eyes and the records of open files swap names
 * (`vfs_name_exchange`), and inotify is told of two moves, each with its
 * own cookie, as Linux's `vfs_rename` calls `fsnotify_move` once for each
 * name (fs/namei.c in 6.12). The whiteout of VFS_RENAME_WHITEOUT is told of
 * no creation, as Linux's tmpfs makes it without one.
 */
static int rename_names(const struct vfs_ref *opar, const char *oldname, const struct vfs_ref *npar,
                        const char *newname, uint32_t flags, struct vfs_rename_hold *h)
{
    struct vfs_mount *mnt = opar->mnt;
    void *olddir = opar->node, *newdir = npar->node;
    struct vfs_stat moved, replaced, from, to;
    int watched, had_target = 0, same, moves_dir;
    int swap = (flags & VFS_RENAME_EXCHANGE) != 0;
    void *victim;
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt) || !mnt->type->ops->rename) {
        return -EROFS;
    }
    if (rename_guarded(mnt, olddir, oldname, newdir, newname)) {
        return -EPERM;
    }
    if (flags && !mnt->type->ops->rename_flags) {
        return -EINVAL;
    }
    watched = inotify_watches && watched_entry(mnt, olddir, oldname, &moved) == 0 &&
              watched_node(mnt, olddir, &from) == 0 && watched_node(mnt, newdir, &to) == 0;
    if (watched) {
        had_target =
            watched_entry(mnt, newdir, newname, &replaced) == 0 && replaced.ino != moved.ino;
    }
    moves_dir = rename_moves_dir(opar, oldname, npar, newname, swap, h);
    name_begin(mnt, olddir, oldname, 1);
    name_begin(mnt, newdir, newname, 1);
    names_begin(mnt, 1, WALK_RENAME);
    same = vfs_name_same(mnt, olddir, oldname, newdir, newname);
    victim = renamed_forget(opar, oldname, npar, newname, swap);
    if (flags) {
        rc = mnt->type->ops->rename_flags(mount_base(mnt), olddir, oldname, newdir, newname, flags);
    } else {
        rc = mnt->type->ops->rename(mount_base(mnt), olddir, oldname, newdir, newname);
    }
    name_begin(mnt, olddir, oldname, 0);
    name_begin(mnt, newdir, newname, 0);
    names_begin(mnt, 0, WALK_RENAME);
    renamed_left(opar, oldname, npar, newname, flags, rc == 0 ? h : NULL);
    dcache_forget_dir(mount_base(mnt), victim);
    if (rc == 0 && !same) {
        if (swap) {
            vfs_name_exchange(mnt, olddir, oldname, newdir, newname);
        } else {
            vfs_name_rename(mnt, olddir, oldname, newdir, newname);
        }
        rename_note(mnt, moves_dir, h);
    }
    name_end(mnt, newdir, newname);
    name_end(mnt, olddir, oldname);
    names_end(mnt, WALK_RENAME);
    if (rc == 0 && watched) {
        uint32_t cookie = inotify_cookie();
        uint32_t isdir = watched_isdir(&moved);

        inotify_child(mnt, from.ino, oldname, IN_MOVED_FROM | isdir, cookie);
        inotify_child(mnt, to.ino, newname, IN_MOVED_TO | isdir, cookie);
        inotify_file(mnt, moved.ino, IN_MOVE_SELF);
        if (had_target && swap) {
            cookie = inotify_cookie();
            isdir = watched_isdir(&replaced);
            inotify_child(mnt, to.ino, newname, IN_MOVED_FROM | isdir, cookie);
            inotify_child(mnt, from.ino, oldname, IN_MOVED_TO | isdir, cookie);
            inotify_file(mnt, replaced.ino, IN_MOVE_SELF);
        } else if (had_target) {
            if (!watched_isdir(&replaced)) {
                inotify_file(mnt, replaced.ino, IN_ATTRIB);
            }
            if (watched_isdir(&replaced) || replaced.nlink <= 1) {
                inotify_gone(mnt, replaced.ino);
            }
        }
    }
    return rc;
}

int vfs_rename(const struct vfs_ref *opar, const char *oldname, const struct vfs_ref *npar,
               const char *newname, struct vfs_rename_hold *h)
{
    return rename_names(opar, oldname, npar, newname, 0, h);
}

int vfs_rename_flags(const struct vfs_ref *opar, const char *oldname, const struct vfs_ref *npar,
                     const char *newname, uint32_t flags, struct vfs_rename_hold *h)
{
    return rename_names(opar, oldname, npar, newname, flags, h);
}

int vfs_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct vfs_stat st;
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt)) {
        return -EROFS;
    }
    if (!mnt->type->ops->link) {
        return -EPERM;
    }
    if (guard_node(mnt, node) || (guard_node(mnt, dir) & VFS_FL_IMMUTABLE)) {
        return -EPERM; /* vfs_link's rule */
    }
    name_begin(mnt, dir, name, 1);
    names_begin(mnt, 1, WALK_COUNTED);
    rc = mnt->type->ops->link(mount_base(mnt), dir, name, node);
    name_begin(mnt, dir, name, 0);
    names_begin(mnt, 0, WALK_COUNTED);
    /* only a type that locks its files has one node for all names of a file */
    name_left(mnt, dir, name, node, rc == 0 && vfs_file_locked(mnt));
    name_end(mnt, dir, name);
    names_end(mnt, WALK_COUNTED);
    if (rc == 0 && inotify_watches && watched_node(mnt, node, &st) == 0) {
        inotify_file(mnt, st.ino, IN_ATTRIB);
        watch_made(mnt, dir, name, 0);
    }
    return rc;
}

int vfs_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt)) {
        return -EROFS;
    }
    if (!mnt->type->ops->symlink) {
        return -EPERM;
    }
    name_begin(mnt, dir, name, 1);
    names_begin(mnt, 1, WALK_COUNTED);
    rc = mnt->type->ops->symlink(mount_base(mnt), dir, name, target);
    name_begin(mnt, dir, name, 0);
    names_begin(mnt, 0, WALK_COUNTED);
    dcache_forget(mount_base(mnt), dir, name);
    name_end(mnt, dir, name);
    names_end(mnt, WALK_COUNTED);
    if (rc == 0) {
        watch_made(mnt, dir, name, 0);
    }
    return rc;
}

int vfs_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
              void **node)
{
    int rc;

    walk_gate(WALK_GATE_EFFECT);
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (mount_rdonly(mnt)) {
        return -EROFS;
    }
    if (!mnt->type->ops->mknod) {
        return -EPERM;
    }
    name_begin(mnt, dir, name, 1);
    names_begin(mnt, 1, WALK_COUNTED);
    rc = mnt->type->ops->mknod(mount_base(mnt), dir, name, mode, rdev, node);
    name_begin(mnt, dir, name, 0);
    names_begin(mnt, 0, WALK_COUNTED);
    name_left(mnt, dir, name, rc == 0 ? *node : NULL, rc == 0);
    name_end(mnt, dir, name);
    names_end(mnt, WALK_COUNTED);
    if (rc == 0) {
        watch_made(mnt, dir, name, 0);
    }
    return rc;
}

int vfs_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    if (vfs_mount_gone(mnt)) {
        return -EIO;
    }
    if (!mnt->type->ops->statfs) {
        return -EINVAL;
    }
    k_memset(st, 0, sizeof(*st));
    return mnt->type->ops->statfs(mount_base(mnt), st);
}

/* The operations of the KRFFS root, over the core in krffs.c. */

/* A node handle is the node's address in the mapped image, and the root
 * directory's is `krffs_fs->node`. Hold and put are NULL: the root counts no
 * holds, and the system call layer finds a node's holders by a scan
 * (`fd_node_holders` in syscall_fs.c). */

/** The `lookup` of the KRFFS root: `.`, `..`, which at the root directory
 * is the root directory, or a child by name, -ENOENT when there is none.
 * `dir` NULL is the root directory. A read that fails is -EIO, never taken
 * for a name that is not there or for `..` of a directory that has none,
 * which goes to the root. */
static int kfs_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    krffs_node_t *d = dir ? dir : krffs_fs->node;
    krffs_node_t *n;
    int rc;

    (void)mnt;
    if (name[0] == '.' && name[1] == '\0') {
        *node = d;
        return 0;
    }
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
        n = krffs_parent_node_err(d, &rc);
        if (rc != 0) {
            return rc;
        }
        *node = n ? n : krffs_fs->node;
        return 0;
    }
    n = krffs_child_err(d, name, &rc);
    if (!n) {
        return rc;
    }
    *node = n;
    return 0;
}

/** The `getattr` of the KRFFS root: a node's mode, owner, size and times,
 * one link, and the inode number `krffs_node_ino` gives, as
 * `krffs_fill_stat64` reports them for the boot root. The root directory
 * reports mode 0755 whatever its stored mode says. -EIO when the node's
 * header cannot be read. */
static int kfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    krffs_node_t h;

    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    if (krffs_node_head(node, &h) != 0) {
        return -EIO;
    }
    if (node == krffs_fs->node) {
        /* The root's stored mode has the dirty flag, KRFFS_MODE_DIRTY. */
        st->mode = VFS_S_IFDIR | 0755u;
    } else {
        st->mode = krffs_mode_type(h.mode) | (uint32_t)(h.mode & 07777u);
    }
    st->uid = h.uid;
    st->gid = h.gid;
    st->nlink = 1;
    st->ino = krffs_node_ino(&h);
    st->size = h.data_size;
    st->atime_sec = h.access_time.seconds;
    st->atime_nsec = h.access_time.nanoseconds;
    st->mtime_sec = h.modification_time.seconds;
    st->mtime_nsec = h.modification_time.nanoseconds;
    st->ctime_sec = h.attribute_change_time.seconds;
    st->ctime_nsec = h.attribute_change_time.nanoseconds;
    return 0;
}

/** The `statfs` of the KRFFS root: blocks of 1 KiB, the image's total and
 * free bytes in them, and the longest name the format keeps. */
static int kfs_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    (void)mnt;
    st->magic = 0x4B524646u; /* "KRFF" */
    st->bsize = 1024;
    st->blocks = krffs_total_bytes() / 1024u;
    st->bfree = krffs_free_bytes() / 1024u;
    st->namelen = KRFFS_FILE_NAME_BUFFER_SIZE - 1;
    return 0;
}

/** Record `rc`, a failed write of a page of the KRFFS root or a failed flush
 * of the disk's cache after its writes, in the root's write-back errors
 * (`vfs_wb_err_set`) for each description's next fsync and syncfs to report,
 * as the buffer cache records a failed block write of a mount's device
 * (`vfs_device_failed`): the root is on no mount's device. The page cache
 * keeps a page whose write failed dirty for a later write that may succeed;
 * after a failed flush the pages are clean and the next sync flushes again
 * without writing them.
 * The page cache calls it from any context (`pc_on_failure`), a page fault's
 * eviction among them, so entry zero is read under `mount_table_lock`. */
static void kfs_page_failed(int rc)
{
    uint32_t flags = spin_lock_irqsave(&mount_table_lock);

    if (mounts && mounts[0] && mounts[0]->state != VFS_FREE && mounts[0]->type == &vfs_krffs_type) {
        vfs_wb_err_set(mounts[0], rc);
    }
    spin_unlock_irqrestore(&mount_table_lock, flags);
}

/** The `sync` of the KRFFS root: write the dirty pages of the page cache and
 * wait for the writes in flight and the flush of the disk's cache after them
 * (`pc_sync_wait`), a failure of which is recorded as it happens
 * (`kfs_page_failed`); 0, or -EIO when a page's write or a flush failed
 * during the wait. */
static int kfs_sync(struct vfs_mount *mnt)
{
    (void)mnt;
    return pc_sync_wait() == 0 ? 0 : -EIO;
}

/** Read `count` bytes at `offset` of the file whose node is `handle`, with
 * the mount's lock held: the bytes read, 0 past the end, or -EIO. */
static int32_t kfs_read_locked(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                               uint64_t offset)
{
    int n;

    (void)mnt;
    if (offset > 0xFFFFFFFFu) {
        return 0; /* past the end of any KRFFS file */
    }
    n = krffs_read_node(handle, buf, count, (uint32_t)offset);
    return n < 0 ? -EIO : n;
}

/** Write `count` bytes at `offset` of the file whose node is `handle`, with
 * the mount's lock held: the bytes written, -EFBIG past 4 GiB, -ENOSPC, or
 * -EIO. A grow can relocate the node; every holder, this writer's
 * description included, is repointed before the answer returns, a failure
 * included, inside the move's change of what paths name (`kfs_moved`). */
static int32_t kfs_write_locked(struct vfs_mount *mnt, void *handle, const void *buf,
                                uint32_t count, uint64_t offset)
{
    krffs_node_t *n = handle;
    int written;

    (void)mnt;
    if (offset > 0xFFFFFFFFu || count > 0xFFFFFFFFu - offset) {
        return -EFBIG;
    }
    written = krffs_write_node(&n, buf, count, (uint32_t)offset);
    if (written == KRFFS_ENOSPACE) {
        return -ENOSPC;
    }
    if (written < 0) {
        return -EIO;
    }
    return written;
}

/** Truncate the file whose node is `handle` to `size`, with the mount's lock
 * held; a move of the node repoints its holders, even when the truncation
 * then fails (`kfs_moved`): 0, -EFBIG past 4 GiB, -ENOSPC, or -EIO. */
static int kfs_truncate_locked(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    krffs_node_t *n = handle;
    int rc;

    (void)mnt;
    if (size > 0xFFFFFFFFu) {
        return -EFBIG;
    }
    rc = krffs_truncate_node(&n, (uint32_t)size, stamp_times);
    if (rc == KRFFS_ENOSPACE) {
        return -ENOSPC;
    }
    return rc == 0 ? 0 : -EIO;
}

/** The `fsync` of the KRFFS root, with the mount's lock held: the page cache
 * has no write of one file, so every dirty page is written, and the writes
 * the flusher or reclaim has in flight are waited for, as `kfs_sync` does,
 * since a page another writer holds pinned is not a failure; 0, or -EIO,
 * which a file's sync on a halted root always answers, as on a volume
 * (`krffs_root_halted`), since its file may be in no directory. */
static int kfs_fsync_locked(struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    if (handle && krffs_root_halted()) {
        return -EIO;
    }
    return pc_sync_wait() == 0 ? 0 : -EIO;
}

/**
 * The entry of the directory `handle` at or after `*cursor`, with the
 * mount's lock held: 1 with `ent` filled, 0 at the end, or -EIO when a
 * header cannot be read.
 *
 * The cursor is the entry node's byte offset in the image plus one, so a
 * deletion between calls never renumbers the survivors; the traversal
 * visits nodes in ascending offsets, so the first match at or past the
 * cursor is the next entry. An orphan, a node unlinked while it is held,
 * keeps its parent id but has no name, and is left out, since no path
 * reaches it.
 */
static int kfs_readdir_locked(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                              struct vfs_dirent *ent)
{
    krffs_node_t *dirn = handle;
    krffs_node_t *node = krffs_fs->node;
    krffs_node_t h;
    uint64_t dir_id;
    uint32_t steps = 0;

    (void)mnt;
    if (dirn == krffs_fs->node) {
        dir_id = (uint64_t)KRFFS_ROOT_ID;
    } else if (krffs_node_head(dirn, &h) != 0) {
        return -EIO;
    } else {
        dir_id = h.id;
    }
    do {
        uint32_t node_off = (uint32_t)((uintptr_t)node - (uintptr_t)krffs_fs->node);

        if (krffs_node_head(node, &h) != 0) {
            return -EIO;
        }
        if (h.type == KRFFS_RESERVED_NODE && h.parent_id == dir_id && h.name[0] != '\0' &&
            node_off >= *cursor) {
            uint32_t nlen = 0;

            while (nlen < VFS_NAME_MAX && nlen < KRFFS_FILE_NAME_BUFFER_SIZE &&
                   h.name[nlen] != '\0') {
                nlen++;
            }
            k_memcpy(ent->name, h.name, nlen);
            ent->name[nlen] = '\0';
            ent->ino = krffs_node_ino(&h);
            ent->is_dir = KRFFS_IS_DIR(h.mode) ? 1 : 0;
            ent->type = (int)VFS_DT_OF(krffs_mode_type(h.mode));
            *cursor = node_off + 1;
            return 1;
        }
        node = krffs_next_node(node, &h);
    } while (node != krffs_fs->node && ++steps < krffs_fs->size / sizeof(krffs_node_t) + 1u);
    return 0;
}

/** The errno of a creation the core refused with `rc`: -ENOSPC when no free
 * node held the node, -EINVAL for a directory identifier another directory
 * has, and -EIO when a read, a write or a sync failed. */
static int kfs_made_errno(int rc)
{
    if (rc == KRFFS_ETAKEN) {
        return -EINVAL;
    }
    return rc == KRFFS_ENOSPACE ? -ENOSPC : -EIO;
}

/** Join `name` to the path of the directory `dir`, NULL for the root
 * directory, in `path` of `cap` bytes: the namespace operations call the
 * core by path. 0, -EIO when the directory's path cannot be read, or
 * -ENAMETOOLONG. */
static int kfs_join(void *dir, const char *name, char *path, uint32_t cap)
{
    krffs_node_t *d = dir ? dir : krffs_fs->node;
    uint32_t dlen, nlen;
    int rc = krffs_node_path(d, path, cap);

    if (rc != 0) {
        return rc == -EIO ? -EIO : -ENAMETOOLONG;
    }
    dlen = (uint32_t)k_strlen(path);
    nlen = (uint32_t)k_strlen(name);
    if (dlen == 0 || path[dlen - 1] != '/') {
        if (dlen + 1 >= cap) {
            return -ENAMETOOLONG;
        }
        path[dlen++] = '/';
    }
    if (dlen + nlen + 1 > cap) {
        return -ENAMETOOLONG;
    }
    k_memcpy(path + dlen, name, nlen + 1);
    return 0;
}

/** The `unlink` of the KRFFS root, of `name` in `dir` by its path: 0,
 * -ENAMETOOLONG, or -EIO when the core fails. */
static int kfs_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    char path[256];
    int rc = kfs_join(dir, name, path, sizeof(path));

    (void)mnt;
    if (rc != 0) {
        return rc;
    }
    return krffs_unlink(path + (path[0] == '/')) == 0 ? 0 : -EIO;
}

/**
 * The `mkdir` of the KRFFS root, of `name` in `dir`. The parent is resolved
 * and held, so the core fails for one of three reasons (`kfs_made_errno`):
 * a name whose directory identifier another directory has (`KRFFS_ETAKEN`),
 * which is EINVAL, the answer for a name the file system cannot hold; a
 * root with no room, ENOSPC; and a write or a flush that failed, EIO.
 * `mode` is not used: the system call layer sets the
 * new node's mode and owner afterwards (`krffs_stamp_new_node`).
 */
static int kfs_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    char path[256];
    int rc = kfs_join(dir, name, path, sizeof(path));

    (void)mnt;
    (void)mode;
    if (rc != 0) {
        return rc;
    }
    rc = krffs_mkdir(path);
    return rc == 0 ? 0 : kfs_made_errno(rc);
}

/** The `rmdir` of the KRFFS root, of `name` in `dir`: 0, -ENAMETOOLONG, or
 * -ENOTEMPTY. The caller has resolved the name to a directory, so emptiness
 * is the one thing left for the core to fail on. */
static int kfs_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    char path[256];
    int rc = kfs_join(dir, name, path, sizeof(path));

    (void)mnt;
    if (rc != 0) {
        return rc;
    }
    return krffs_rmdir(path) == 0 ? 0 : -ENOTEMPTY;
}

/**
 * The `rename` of the KRFFS root, by the two paths: 0, -ENAMETOOLONG, or
 * -EIO when the core fails. A destination somebody has open keeps its node
 * without a name (`krffs_rename_node`, asking `fs_node_is_held`).
 */
static int kfs_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                      const char *newname)
{
    char oldp[256];
    char newp[256];
    int rc;

    (void)mnt;
    rc = kfs_join(olddir, oldname, oldp, sizeof(oldp));
    if (rc == 0) {
        rc = kfs_join(newdir, newname, newp, sizeof(newp));
    }
    if (rc != 0) {
        return rc;
    }
    rc = krffs_rename_node(oldp + (oldp[0] == '/'), newp + (newp[0] == '/'), fs_node_is_held);
    return rc == 0 ? 0 : -EIO;
}

/** The `create` of the KRFFS root: the regular file `name` in `dir`, made by
 * its path, and its node in `*node`. 0, -ENAMETOOLONG, `kfs_made_errno`'s
 * answer when the core cannot make it, or -EIO when the name is not found
 * after. `mode` is not
 * used: the system call layer sets the new node's mode and owner afterwards
 * (`krffs_stamp_new_node`). */
static int kfs_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                      void **node)
{
    char path[256];
    krffs_node_t *n;
    int rc;

    (void)mnt;
    (void)mode;
    rc = kfs_join(dir, name, path, sizeof(path));
    if (rc != 0) {
        return rc;
    }
    rc = krffs_create(path + (path[0] == '/'));
    if (rc != 0) {
        return kfs_made_errno(rc);
    }
    n = krffs_child(dir ? dir : krffs_fs->node, name);
    if (!n) {
        return -EIO;
    }
    *node = n;
    return 0;
}

/**
 * The `mknod` of the KRFFS root: a FIFO or a socket, made as `kfs_create`
 * makes a file, with its type bits on the medium before its name. A device
 * node has a number KRFFS has no field for, and is -EPERM. A name already
 * there is -EEXIST, checked first, since the core's create succeeds for an
 * existing name and the node found after would be that name's.
 */
static int kfs_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode,
                     uint32_t rdev, void **node)
{
    uint32_t type = mode & KRFFS_S_IFMT;
    char path[256];
    krffs_node_t *n;
    int rc;

    (void)mnt;
    (void)rdev;
    if (type != KRFFS_S_IFIFO && type != KRFFS_S_IFSOCK) {
        return -EPERM;
    }
    if (krffs_child_err(dir ? dir : krffs_fs->node, name, &rc)) {
        return -EEXIST;
    }
    if (rc != -ENOENT) {
        return rc;
    }
    rc = kfs_join(dir, name, path, sizeof(path));
    if (rc != 0) {
        return rc;
    }
    rc = krffs_create_node(path + (path[0] == '/'), (uint16_t)(type | (mode & 07777u)));
    if (rc != 0) {
        return kfs_made_errno(rc);
    }
    n = krffs_child(dir ? dir : krffs_fs->node, name);
    if (!n) {
        return -EIO;
    }
    *node = n;
    return 0;
}

/*
 * The data operations take the mount's lock themselves; the namespace
 * operations are called with it held, and a description's lock
 * (`fd_ofd_lock`) may hold it already for a data operation, which then takes
 * it again. The disk driver sleeps for its commands inside a write, and a
 * second process that grows a file of its own meanwhile moves nodes under
 * the first: without the lock, a file whose node moved would be written at
 * the old place, over the header of the node after it. The lock is the same
 * one the namespace operations hold, so a create and a write cannot
 * interleave either.
 */

/** The `read` of the KRFFS root: `kfs_read_locked` under the lock. */
static int32_t kfs_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                        uint64_t offset)
{
    int32_t rc;

    vfs_ns_lock(mnt);
    rc = kfs_read_locked(mnt, handle, buf, count, offset);
    vfs_ns_unlock(mnt);
    return rc;
}

/** The throttle the KRFFS core calls inside a long write, fill or copy of
 * the root's data, with the mount's lock held (`krffs_throttle`). */
static void kfs_throttle(void)
{
    (void)pc_balance_dirty();
}

/** The `write` of the KRFFS root: `kfs_write_locked` under the lock, and
 * then the writer's throttle (`pc_balance_dirty`), as Linux's
 * `generic_perform_write` calls `balance_dirty_pages_ratelimited` with the
 * inode's lock held: a write through a description holds the mount's lock
 * from `fd_ofd_lock` across both. A long write also throttles between its
 * pieces (`krffs_throttle`). */
static int32_t kfs_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                         uint64_t offset)
{
    int32_t rc;

    vfs_ns_lock(mnt);
    rc = kfs_write_locked(mnt, handle, buf, count, offset);
    vfs_ns_unlock(mnt);
    (void)pc_balance_dirty();
    return rc;
}

/** The `truncate` of the KRFFS root: `kfs_truncate_locked` under the lock,
 * and then the writer's throttle, as `kfs_write` does; a long growth also
 * throttles as it fills (`krffs_throttle`). */
static int kfs_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    int rc;

    vfs_ns_lock(mnt);
    rc = kfs_truncate_locked(mnt, handle, size, stamp_times);
    vfs_ns_unlock(mnt);
    (void)pc_balance_dirty();
    return rc;
}

/** The `fsync` of the KRFFS root: `kfs_fsync_locked` under the lock. */
static int kfs_fsync(struct vfs_mount *mnt, void *handle)
{
    int rc;

    vfs_ns_lock(mnt);
    rc = kfs_fsync_locked(mnt, handle);
    vfs_ns_unlock(mnt);
    return rc;
}

/** The `readdir` of the KRFFS root: `kfs_readdir_locked` under the lock. */
static int kfs_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                       struct vfs_dirent *ent)
{
    int rc;

    vfs_ns_lock(mnt);
    rc = kfs_readdir_locked(mnt, handle, cursor, ent);
    vfs_ns_unlock(mnt);
    return rc;
}

/** The phase of the boot root's file `node` (`krffs_node_phase`); the
 * handle is the node. */
static uint32_t kfs_phase(struct vfs_mount *mnt, void *node, void *handle)
{
    (void)mnt;
    (void)handle;
    return krffs_node_phase((const krffs_node_t *)node);
}

static const struct vfs_ops krffs_ops = {
    kfs_lookup,  0, /* lookup_rest */
    0,              /* hold */
    0,              /* put */
    kfs_getattr, 0, /* setattr: the syscall layer sets KRFFS attributes */
    0,              /* open: the node is the handle */
    0,              /* release */
    kfs_read,    kfs_write,   kfs_truncate,
    kfs_fsync,   kfs_readdir, 0, /* iterate */
    kfs_create,  kfs_unlink,  kfs_mkdir,
    kfs_rmdir,   kfs_rename,  0, /* link: KRFFS has none */
    0,                           /* readlink: KRFFS has none */
    kfs_statfs,  kfs_sync,    0, /* prepare_unmount: the root is permanent */
    0,                           /* abort_unmount */
    0,                           /* unmount */
    0,                           /* path: vfs_node_path reads the core's */
    0,                           /* symlink */
    kfs_mknod,   0,              /* pin: the syscall layer's holders keep a node */
    0,                           /* unpin */
    0,                           /* remount */
    0,                           /* fallocate */
    0,                           /* fdatasync */
    0,                           /* lock_node */
    0,                           /* unlock_node */
    0,                           /* shutdown */
    0,                           /* xattr */
    0,                           /* cachestat */
    0,                           /* put_unless_last */
    0,                           /* readlink_cached */
    0,                           /* read_frames */
    0,                           /* handle_node */
    0,                           /* writeback */
    0,                           /* lock_write */
    0,                           /* unlock_write */
    0,                           /* rename_flags */
    0,                           /* tmpfile */
    0,                           /* uncache */
    kfs_phase,   0,              /* data_at */
    0,                           /* check_acl */
    0,                           /* walk_attrs */
    0,                           /* unlink_absent */
    0,                           /* flush */
    0,                           /* map */
    0,                           /* umount_begin */
    0,                           /* open_cut */
    0,                           /* create_open */
    0,                           /* bmap */
    0,                           /* node_lock */
    0,                           /* lookup_rcu */
    0,                           /* hold_unless_gone */
    0,                           /* dir_removed */
    0,                           /* lookup_name */
    0,                           /* give */
    0,                           /* removal_takes */
};

/* The mount of the KRFFS root, which `kfs_halted` turns read-only. */
static struct vfs_mount *kfs_root_mnt;

/** The `on_halt` of the KRFFS root: its mount and every bind of it turn
 * read-only (`vfs_mount_halted`), as a halted volume's do. */
static void kfs_halted(krffs_mount_t *fs)
{
    (void)fs;
    if (kfs_root_mnt) {
        vfs_mount_halted(kfs_root_mnt);
    }
}

/**
 * The `on_move` of the KRFFS root: a move of the node `from` is a change of
 * what paths name, begun before it moves, with `to` NULL, and ended once its
 * holders, those of the root's mount and its binds and copies, have its new
 * place `to` (`vfs_repoint`), so that a walk that may have held the old
 * place starts again.
 */
static void kfs_moved(krffs_node_t *from, krffs_node_t *to)
{
    if (!to) {
        vfs_seq_begin();
        return;
    }
    if (to != from && kfs_root_mnt) {
        vfs_repoint(kfs_root_mnt, from, to);
    }
    vfs_seq_end();
}

int vfs_krffs_root_busy(void)
{
    const struct process *owner;

    if (!kfs_root_mnt) {
        return 0;
    }
    owner = mount_base(kfs_root_mnt)->ns.owner;
    return owner != NULL && owner != current_proc;
}

/** The constructor of the root's entry: the mount's root is the image's root
 * directory; -ENOENT when no image is up. */
static int kfs_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                     const char *options)
{
    (void)dev;
    (void)flags;
    (void)options;
    if (!krffs_fs) {
        return -ENOENT;
    }
    mnt->root = krffs_fs->node;
    kfs_root_mnt = mnt;
    krffs_root_on_halt(kfs_halted);
    krffs_root_on_move(kfs_moved);
    if (krffs_root_halted()) {
        mnt->flags |= VFS_MS_RDONLY;
    }
    return 0;
}

const struct vfs_type vfs_krffs_type = {"krffs", kfs_mount, &krffs_ops,     1, 0, 0, 0, 0,
                                        0,       0,         VFS_DIRECT_ANY, 0, 0, 0};

/* The three synthetic types, of /dev, /proc and /sys. */

/*
 * A synthetic node is a classified path. The classification has a device
 * leaf name in it, which a value packed into the pointer cannot, so the
 * nodes are records from the heap and hold/put count references to them.
 * The open that follows a resolution sets up its descriptor from the
 * classification, so a node seldom outlives its system call; a mount's root
 * is held for the life of the mount.
 */
struct synth_node {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    struct vpath vp;
    struct pidns *pidns;       /* held by a proc mount root */
    int pts;                   /* the instance a devpts mount root holds, or 0 */
    struct synth_node *parent; /* held by a process directory reached by name */
    char *target;              /* a registered link's text, or NULL (`synth_target`) */
    int once;                  /* its name, or a directory's names, may not be kept */
    unsigned int refs;         /* the holds, which change without a lock; the last put
                                * frees the record */
};

/** A new node of the classification `vp`, with one hold, in `*node`: 0, or
 * -ENOMEM, with a record in the kernel log, when the heap has no room, or
 * -ENOENT for a directory of a process that has ended since `vp` was made, as a
 * node that kept no owner would pass to the next process with the number, or
 * for an entry made under /dev and removed since, which the node holds. */
static int synth_take(const struct vpath *vp, void **node)
{
    int task = synth_dir_of_proc(vp->kind);
    struct synth_node *n = kzalloc(sizeof(*n) + (task ? sizeof(struct synth_owner) : 0));

    if (!n) {
        klog(KLOG_WARN, "vfs", "synthetic node: no memory");
        return -ENOMEM;
    }
    n->vp = *vp;
    if (vp->kind == VNODE_DEV_MADE && devtree_hold(vp->syskey) != 0) {
        kfree(n);
        return -ENOENT;
    }
    if (task && !synth_self_link(vp)) {
        struct synth_owner *own = (struct synth_owner *)(n + 1);

        procfs_owner_keep(own, vp);
        if (!own->kept) {
            kfree(n);
            return -ENOENT;
        }
    }
    n->refs = 1;
    *node = n;
    return 0;
}

/** Add `by` to the holds of the node `n` while they are more than `least`: 1,
 * or 0 with nothing changed. Takes no lock. */
static int synth_count(struct synth_node *n, unsigned int least, int by)
{
    unsigned int old;

    do {
        old = *(volatile unsigned int *)&n->refs;
        if (old <= least) {
            return 0;
        }
    } while (arch_atomic_cmpxchg(&n->refs, old, old + (unsigned int)by) != old);
    return 1;
}

/** Give back one hold of the node `n`: whether it was the last. One step
 * counts and decides, since a walk without the big lock may take a hold on a
 * node that has one left, and the holder that comes after gives that back. */
static int synth_count_last(struct synth_node *n)
{
    unsigned int old;

    do {
        old = *(volatile unsigned int *)&n->refs;
        if (old == 0) {
            return 0;
        }
    } while (arch_atomic_cmpxchg(&n->refs, old, old - 1) != old);
    return old == 1;
}

/** The `hold` of the synthetic types: one more reference to `node`. */
static void synth_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)synth_count(node, 0, 1);
}

/** The `hold_unless_gone` of proc, sysfs and devtmpfs, whose nodes are freed a
 * grace period after their last put. */
static int synth_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return synth_count(node, 0, 1);
}

/** The `put_unless_last` of proc, sysfs and devtmpfs. */
static int synth_put_unless_last(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return synth_count(node, 1, -1);
}

/** Free a synthetic node with its link's text. */
static void synth_node_free(struct rcu_head *head)
{
    kfree(((struct synth_node *)(void *)head)->target);
    kfree(head);
}

/** Let go of the PID namespace and of the pty instance that the root `n` of a
 * mount holds. */
static void synth_root_drop(struct synth_node *n)
{
    if (n->pidns) {
        ns_put(&n->pidns->c);
    }
    if (n->pts) {
        pts_drop(n->pts);
    }
}

/** The `put` of the synthetic types: one reference fewer, and the record
 * freed with the last: a grace period later on a type a walk stands on without
 * the big lock, since one may still read it. It takes that lock, unless the
 * caller holds it, for a mount's root alone. */
static void synth_put(struct vfs_mount *mnt, void *node)
{
    struct synth_node *n = node;

    if (synth_count_last(n)) {
        if (synth_dir_of_proc(n->vp.kind)) {
            procfs_owner_drop((struct synth_owner *)(n + 1));
        }
        if (n->vp.kind == VNODE_DEV_MADE) {
            devtree_put(n->vp.syskey);
        }
        if (n->parent)
            synth_put(mnt, n->parent);
        if (n->pidns || n->pts) {
            synth_root_drop(n);
        }
        if (mnt->type->name_cache) {
            call_rcu(&n->rcu, synth_node_free);
        } else {
            synth_node_free(&n->rcu);
        }
    }
}

/**
 * Whether the file the VNODE_ENOTDIR path `vp` goes on past is there: its
 * process or thread, its pty, its device of /dev, or the device of its /sys
 * directory, as far as `vp` names one. A path past a file that is gone is
 * ENOENT, as on Linux, and not ENOTDIR.
 */
static int synth_past_present(const struct vpath *vp)
{
    struct pts_node pt;

    if (vp->pid != 0 && procfs_resolve_id(vp) < 0) {
        return 0;
    }
    if (vp->pts_index >= 0 && !pts_node_read(vp->pts_index, &pt)) {
        return 0;
    }
    if (vp->name[0] != '\0' && devfs_stat(vp->name, 0, 0, 0) != 0) {
        return 0;
    }
    return !SYSFS_KEYED(vp->sysent) || sysfs_device_exists(vp->sysent, vp->syskey);
}

/**
 * Give `vp`, the classification of the path `full`, the entry root made
 * under /dev that the path names (devtree.h), when the classifier gave the
 * path to a device devfs does not have, or to a path past a file that is
 * not there: VNODE_DEV_MADE with the entry's id in `syskey`. A path in
 * /dev/pts, a device that is there and a path past a file that is there
 * keep their classification, and a path that goes on past a made link,
 * which the walk follows before, is VNODE_ENOENT.
 */
static void synth_made(const char *full, struct vpath *vp)
{
    int id;

    if (full[0] != 'd' || full[1] != 'e' || full[2] != 'v' || full[3] != '/' ||
        (full[4] == 'p' && full[5] == 't' && full[6] == 's' &&
         (full[7] == '\0' || full[7] == '/')) ||
        (vp->kind != VNODE_DEV && vp->kind != VNODE_ENOTDIR) ||
        (vp->kind == VNODE_DEV && devfs_stat(vp->name, 0, 0, 0) == 0) ||
        (vp->kind == VNODE_ENOTDIR && synth_past_present(vp))) {
        return;
    }
    id = devtree_resolve(full + 4, (uint32_t)k_strlen(full + 4));
    if (id > 0) {
        vp->kind = VNODE_DEV_MADE;
        vp->syskey = id;
        vp->name[0] = '\0';
    } else if (id == -ENOTDIR) {
        vp->kind = VNODE_ENOENT;
    }
}

/**
 * Classify `full` into `vp` (`synth_classify`) as a path of the mount of
 * view `view`: a number in a devpts as that of its own slave, the ptmx of
 * one as its own, and with subset=pid a name of /proc other than a
 * process's as VNODE_ENOENT.
 */
static void synth_at(const struct synth_view *view, const char *full, struct vpath *vp)
{
    synth_classify(full, vp);
    vp->view = *view;
    if (vp->pts_index >= 0) {
        vp->pts_index = pts_index_in(view->pts, vp->pts_index);
        vp->kind = vp->pts_index < 0 ? VNODE_ENOENT : vp->kind;
    } else if (view->pts && vp->name[0] != '\0') {
        vp->kind = vp->kind == VNODE_DEV ? VNODE_PTS : vp->kind;
        vp->pts_index = PTS_PTMX(view->pts);
        vp->name[0] = '\0';
    } else if (view->only_pids && full[0] == 'p' && full[4] == '/' &&
               !synth_proc_of_pids(full + 5)) {
        vp->kind = VNODE_ENOENT;
    }
}

const struct synth_view *vfs_synth_view(const struct vfs_mount *mnt)
{
    return &((const struct synth_node *)vfs_mount_base(mnt)->root)->vp.view;
}

/** Whether the synthetic node `vp` is a link the walk follows to the object
 * it refers to, not to a text: /proc/PID/fd/N, which /dev/fd/N, /dev/stdin,
 * /dev/stdout and /dev/stderr are too, and /proc/PID/cwd and root. */
static int synth_object_link(const struct vpath *vp)
{
    return vp->kind == VNODE_PROC_FD_LINK || vp->kind == VNODE_PROC_CWD ||
           vp->kind == VNODE_PROC_ROOT;
}

/** The length of the first `out` bytes of `path` without their last name
 * and the slash before it: what `..` leaves of a path resolved as text. */
static uint32_t text_parent(const char *path, uint32_t out)
{
    while (out > 0 && path[out - 1] != '/') {
        out--;
    }
    return out > 0 ? out - 1 : 0;
}

/** Whether another path component follows the current synthetic name. */
static int synth_more(const char *p, const char *end)
{
    while (p < end && *p == '/') {
        p++;
    }
    return p < end;
}

/**
 * Whether the part of a path classified so far, the `out` bytes of `full`,
 * names a link the walk follows: to its object (`synth_object_link`) or to
 * its text, a link made under /dev, when more of the rest comes after it
 * (`more`); or by its text, whether or not more comes, a link of /sys a
 * driver added (VNODE_SYS_LINK), so that the walk follows every such link
 * itself, counts it toward VFS_LINK_MAX and judges it by the walk's rules
 * (`walk_rest_follow_ok`), and a `..` after it climbs from the directory
 * its text names, as Linux's walk climbs from a link's target. VFS_LINK
 * with a new node of the link held in `*node`, 0 when it names none, or
 * -ENOMEM; the walk leaves a link of /sys at the end of the path to a walk
 * that does not follow it (`walk_rest_kind`). A node of /proc passed on the
 * way whose inode keeps its owner, a process's fd, fdinfo or task directory
 * or one of its links among them, gets its current owner
 * (`procfs_lookup_owner`), as Linux's lookup_fast revalidates each
 * component it reaches (Linux 6.12 fs/namei.c:1694-1706), with
 * pid_revalidate (fs/proc/base.c:2053-2066) or tid_fd_revalidate
 * (fs/proc/fd.c:145-161), before it follows a link and even when a later
 * lookup fails.
 */
static int synth_link_part(const struct synth_view *view, char *full, uint32_t out, int more,
                           void **node)
{
    struct vpath vp;
    int rc;

    full[out] = '\0';
    if (!more && !path_under(full, "sys", 3)) {
        return 0;
    }
    synth_at(view, full, &vp);
    synth_made(full, &vp);
    rc = procfs_lookup_owner(&vp);
    if (rc != 0) {
        return rc;
    }
    if (more && vp.kind == VNODE_PROC_FDINFO) {
        return -ENOTDIR;
    }
    if (vp.kind == VNODE_SYS_LINK) {
        return synth_take(&vp, node) != 0 ? -ENOMEM : VFS_LINK;
    }
    if (!more || (!synth_object_link(&vp) && !synth_self_link(&vp) &&
                  !(vp.kind == VNODE_DEV_MADE && devtree_is_dir(vp.syskey) == 0))) {
        return 0;
    }
    rc = synth_take(&vp, node);
    return rc != 0 ? rc : VFS_LINK;
}

/** The attributes of the entry `id` root made under /dev that the walk uses,
 * into `st`, which is zeroed: 0, or -ENOENT for one that is gone. */
static int made_getattr(int id, struct vfs_stat *st)
{
    struct devtree_attr a;

    if (devtree_attr(id, &a) != 0) {
        return -ENOENT;
    }
    st->mode = a.mode;
    st->nlink = a.nlink;
    st->uid = a.uid;
    st->gid = a.gid;
    return 0;
}

/** Whether the caller may search the directory of `mnt` at the first `len`
 * bytes of `full` for the next name, where its class does not say yes: 0 or a
 * negative errno. A process's descriptor directory and one made under /dev
 * are such. */
static int synth_search(struct vfs_mount *mnt, char *full, uint32_t len, int use_real)
{
    struct vfs_stat st;
    struct vpath vp;
    int rc;

    full[len] = '\0';
    synth_at(vfs_synth_view(mnt), full, &vp);
    synth_made(full, &vp);
    if (vp.kind == VNODE_DEV_MADE) {
        k_memset(&st, 0, sizeof(st));
        rc = made_getattr(vp.syskey, &st);
        return rc != 0 || !current_proc ? rc : vfs_may_access(mnt, mnt->root, &st, 1, use_real);
    }
    if (vp.kind != VNODE_PROC_FD_DIR && vp.kind != VNODE_PROC_FDINFO_DIR) {
        return 0;
    }
    return procfs_fd_dir_access(vp.kind, procfs_resolve_id(&vp), 1, use_real);
}

/* The pathname suffix passed to a synthetic lookup and its credentials. */
struct synth_tail {
    const char *start;
    const char *end;
    int use_real;
    uint32_t root_len; /* length of the mount root in the synthetic tree */
    void *dir;         /* held directory in which this lookup starts */
};

/** Enter a process directory by name, retaining the parent for dot-dot.
 * Return VFS_STEP with the new inode, zero for another kind, or an error,
 * -ENOENT for a process the mount hides. */
static int proc_child(struct vfs_mount *mnt, void *parent, const char *full, int more, void **node)
{
    struct vpath vp;
    int rc;

    if (mnt->type != &vfs_procfs_type)
        return 0;
    synth_at(vfs_synth_view(mnt), full, &vp);
    if (synth_self_link(&vp))
        return 0;
    if (!synth_dir_of_proc(vp.kind)) {
        if (!synth_dir_of_proc(((struct synth_node *)parent)->vp.kind))
            return 0;
        if (vp.kind == VNODE_ENOENT)
            return -ENOENT;
        if (more && !synth_dir_kind(vp.kind) && !synth_object_link(&vp) &&
            vp.kind != VNODE_PROC_EXE && vp.kind != VNODE_PROC_NS_LINK &&
            vp.kind != VNODE_PROC_FDINFO)
            return -ENOTDIR;
        return 0;
    }
    rc = procfs_resolve_id(&vp);
    if (rc < 0 || procfs_hides(&vp.view, rc, PROC_HIDE_INVISIBLE, 0))
        return -ENOENT;
    rc = synth_take(&vp, node);
    if (rc)
        return rc;
    ((struct synth_node *)*node)->parent = parent;
    synth_hold(mnt, parent);
    return VFS_STEP;
}

/** Finish a synthetic lookup by classifying the last name and holding it. */
static int synth_final(char *full, const struct synth_view *view, void **node)
{
    struct vpath vp;
    int kind;

    synth_at(view, full, &vp);
    synth_made(full, &vp);
    kind = vp.kind;
    if (kind == VNODE_ENOENT) {
        return -ENOENT;
    }
    if (kind == VNODE_ENOTDIR) {
        return synth_past_present(&vp) ? -ENOTDIR : -ENOENT;
    }
    if (kind == VNODE_DEV_SUBDIR && !devfs_subdir_present(vp.devdir)) {
        return -ENOENT;
    }
    kind = procfs_lookup_owner(&vp);
    return kind != 0 ? kind : synth_take(&vp, node);
}

/**
 * The rest of a path through a synthetic namespace whose root directory
 * `prefix` names, "dev", "proc" or "sys", through the end of `tail`. A `..`
 * inside it is resolved by the text, since the namespace is a table
 * classified by string. A `..` that would climb above the mount root returns
 * VFS_CLIMB with `*left` at that `..`, which the walk takes at the mount
 * root. A name at the mount root that a nameless mount is entered by, as
 * `shm` in /dev after `pts/..`, returns VFS_ROOT with `*left` at that name;
 * the names of one entered by more than one, as `kernel/debug` in /sys,
 * return VFS_ENTER with that mount, entered, in `*node` and `*left` past them,
 * or -EBUSY for one that cannot be entered.
 * A part that names a link the walk follows to its object and has more of
 * the rest after it returns VFS_LINK (`synth_link_part`), with a new node of
 * the link held and `*left` after its name, so that a `..` after the link
 * climbs from the object; so does every link a driver added to /sys, which
 * the VFS follows by its text, so that the classification passes through
 * no link and a `..` here is only the text's parent. Otherwise the whole
 * path,
 * `prefix` and the rest without its `.` and `..`, is classified
 * (`synth_classify`): 0 with a new node held, -ENOENT, also for a
 * directory of /dev that is absent (`devfs_subdir_present`), -ENOTDIR for a
 * path past a file that is there (`synth_past_present`), -ENAMETOOLONG for
 * a path of VFS_PATH_MAX bytes or more, or -ENOMEM. The node found last gets
 * its current owner as each one passed on the way does (`synth_link_part`),
 * so that readlink(2) and a stat or open that follows a /proc link update
 * the link's kept owner, as Linux's walk revalidates its last component.
 * The path is built in a path page of the caller's (pathbuf.h), since a
 * name of /dev, such as a port's alias in /dev/virtio-ports, may be
 * NAME_MAX bytes after its directory.
 */
static int synth_rest(struct vfs_mount *mnt, const char *prefix, const struct synth_tail *tail,
                      void **node, const char **left)
{
    struct vfs_mount *deep;
    uint32_t plen = tail->root_len;
    const struct synth_view *view = vfs_synth_view(mnt);
    uint32_t out;
    const char *p = tail->start;
    const char *end = tail->end;
    char *full = path_buf_get();
    int kind;

    if (!full) {
        return -ENOMEM;
    }
    out = (uint32_t)k_strlen(prefix);
    k_memcpy(full, prefix, out);

    while (p < end) {
        const char *comp;
        uint32_t len;

        while (p < end && *p == '/') {
            p++;
        }
        comp = p;
        while (p < end && *p != '/') {
            p++;
        }
        len = (uint32_t)(p - comp);
        if (len == 0) {
            break;
        }
        kind = synth_search(mnt, full, out, tail->use_real);
        if (kind != 0) {
            goto done;
        }
        if (out == plen && mount_named(mnt, comp, len)) {
            *left = comp;
            kind = VFS_ROOT;
            goto done;
        }
        if (len == 1 && comp[0] == '.') {
            continue;
        }
        if (len == 2 && comp[0] == '.' && comp[1] == '.') {
            if (out <= plen) {
                *left = comp;
                kind = VFS_CLIMB;
                goto done;
            }
            out = text_parent(full, out);
            continue;
        }
        if (out + 1 + len + 1 > VFS_PATH_MAX) {
            kind = -ENAMETOOLONG;
            goto done;
        }
        full[out++] = '/';
        k_memcpy(full + out, comp, len);
        out += len;
        kind = named_enter(mnt, full + plen + 1, out - plen - 1, &deep);
        if (deep) {
            *node = deep;
            *left = p;
            kind = kind == 0 ? VFS_ENTER : kind;
            goto done;
        }
        full[out] = '\0';
        kind = proc_child(mnt, tail->dir, full, synth_more(p, end), node);
        if (!kind)
            kind = synth_link_part(view, full, out, synth_more(p, end), node);
        if (kind != 0) {
            *left = p;
            goto done;
        }
    }
    full[out] = '\0';
    kind = synth_final(full, view, node);
done:
    path_buf_put(full);
    return kind;
}

static int synth_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st);
static int synth_remount(struct vfs_mount *mnt, uint32_t flags, const char *options);

/** The path of the root directory of the synthetic file system `mnt` shows,
 * as `synth_classify` takes it: "dev", "dev/pts" for a devpts mount, whose
 * root is that directory, "proc" or "sys". */
static const char *synth_base(struct vfs_mount *mnt)
{
    struct vfs_mount *base = mount_base(mnt);

    if (base->type == &vfs_procfs_type) {
        return "proc";
    }
    if (base->type == &vfs_sysfs_type) {
        return "sys";
    }
    return base->type == &vfs_devpts_type ? "dev/pts" : "dev";
}

/* The longest path of a place within a synthetic file system, with its NUL,
 * that a mount is put at or shows. */
#define SYNTH_PLACE_MAX 256

/**
 * Put in `out`, of `cap` bytes, the path `synth_classify` takes of the place
 * `inner` within the synthetic file system of `mnt`, a path as a bind keeps
 * it: `synth_base` and `inner` after it, "/" being nothing. 0, or
 * -ENAMETOOLONG.
 */
static int synth_place(struct vfs_mount *mnt, const char *inner, char *out, uint32_t cap)
{
    const char *base = synth_base(mnt);
    uint32_t bl = (uint32_t)k_strlen(base);

    if (inner[0] == '/' && inner[1] == '\0') {
        inner = "";
    }
    if (bl + k_strlen(inner) + 1 > cap) {
        return -ENAMETOOLONG;
    }
    k_memcpy(out, base, bl);
    k_strncpy(out + bl, inner, cap - bl);
    return 0;
}

/** Whether the classes `a` and `b` name one node of a synthetic file
 * system. */
static int synth_same(const struct vpath *a, const struct vpath *b)
{
    return a->kind == b->kind && a->pid == b->pid && a->tid == b->tid && a->procfd == b->procfd &&
           a->procfile == b->procfile && a->pts_index == b->pts_index && a->sysent == b->sysent &&
           a->syskey == b->syskey && streq(a->name, b->name);
}

int vfs_synth_is_root(const struct vfs_mount *mnt, const void *node)
{
    return node == mnt->root || synth_same(&((const struct synth_node *)node)->vp,
                                           &((const struct synth_node *)mnt->root)->vp);
}

/**
 * Whether the place `inner` within the synthetic file system of `mnt`, as
 * `synth_place` takes it, is classified as the node `node` of that file
 * system is, an entry made under /dev as the lookup takes it (`synth_made`).
 * The walk's record of a place reached through a link to an object, such as
 * /proc/PID/root, names some other place.
 */
static int synth_names(struct vfs_mount *mnt, const void *node, const char *inner)
{
    const struct vpath *a = &((const struct synth_node *)node)->vp;
    char path[SYNTH_PLACE_MAX];
    struct vpath b;

    if (synth_place(mnt, inner, path, sizeof(path)) != 0) {
        return 0;
    }
    synth_at(vfs_synth_view(mnt), path, &b);
    synth_made(path, &b);
    return synth_same(a, &b);
}

/**
 * The `lookup_rest` of the synthetic types: `synth_rest` below the root of
 * the mount `mnt`, under the root directory of its file system, or, for a
 * bind of a directory inside it, such as /proc/sys, under the directory the
 * bind shows, at its `bind_root` (`synth_place`). ENOTDIR below a bind of a
 * file, a device of /dev among them, which has nothing below it;
 * ENAMETOOLONG for a directory whose path leaves no room in a classified
 * path.
 */
static int synth_lookup_rest(struct vfs_mount *mnt, const char *rest, uint32_t len, void **node,
                             const char **left, int use_real)
{
    char prefix[SYNTH_PLACE_MAX];
    struct vfs_stat st;
    struct synth_tail tail;
    int rc;

    synth_getattr(mnt, mnt->root, &st);
    if (!VFS_IS_DIR(st.mode)) {
        return -ENOTDIR;
    }
    rc = synth_place(mnt, mnt->bind_of ? mnt->bind_root : "", prefix, sizeof(prefix));
    if (rc != 0)
        return rc;
    tail.root_len = (uint32_t)k_strlen(prefix);
    tail.dir = mnt->root;
    tail.start = rest;
    tail.end = rest + len;
    tail.use_real = use_real;
    return synth_rest(mnt, prefix, &tail, node, left);
}

/** Let the VFS handle dot and dot-dot on a retained process directory. */
static int proc_walk_dot(const struct vfs_ref *cur, const char *p)
{
    if (p[0] != '.' || !vfs_proc_dir_owner(cur))
        return 0;
    return !p[1] || p[1] == '/' || (p[1] == '.' && (!p[2] || p[2] == '/'));
}

/** Move the walk to the parent that the directory of a process it stands on
 * has held since its lookup, unless this is a mount root: 1, or 0 with nothing
 * done. A walk that reads takes no hold: the parent's record goes a grace
 * period after its last hold, as the directory's own does. */
static int proc_walk_parent(struct walk *w)
{
    struct vfs_ref *cur = &w->cur;
    struct synth_node *dir = cur->node;

    if (cur->mnt->type != &vfs_procfs_type || dir == cur->mnt->root || !dir->parent)
        return 0;
    if (w->mode == WALK_READS) {
        cur->node = dir->parent;
        return 1;
    }
    synth_hold(cur->mnt, dir->parent);
    ref_move_node(cur, dir->parent);
    return 1;
}

/** Whether the walk by the tables leaves the node `found` of /proc, which it
 * has looked up by the name before `w->p`, to the type: a link to an object,
 * to a process's program, directory, descriptor or namespace, that is followed
 * past, or at the end of the path (`walk_rest_found`), and whose object is
 * reached under the big lock. A namespace's at the end of the path is the
 * answer itself. */
static int walk_leaves_link(const struct walk *w, const void *found)
{
    const struct vpath *vp = &((const struct synth_node *)found)->vp;
    const char *rest = w->p;

    while (*rest == '/') {
        rest++;
    }
    if (vp->kind == VNODE_PROC_NS_LINK) {
        return *rest != '\0';
    }
    return (vp->kind == VNODE_PROC_EXE || synth_object_link(vp)) &&
           (*rest != '\0' || !(w->flags & VFS_WALK_NOFOLLOW));
}

/** Whether the directory `cur` holds on a synthetic mount, of class `vp`,
 * is gone: a directory made under /dev and since removed, a /sys directory
 * whose device is gone, or a process directory with no kept owner or whose
 * process has gone, which another process may have the number of by now. */
static int synth_held_gone(const struct vfs_ref *cur, const struct vpath *vp)
{
    const struct synth_owner *own = vfs_proc_dir_owner(cur);

    return (vp->kind == VNODE_DEV_MADE && devtree_is_dir(vp->syskey) < 0) ||
           ((vp->kind == VNODE_SYS_DIR || vp->kind == VNODE_SYS_LINK) && SYSFS_KEYED(vp->sysent) &&
            !sysfs_device_exists(vp->sysent, vp->syskey)) ||
           (synth_dir_of_proc(vp->kind) && (!own || procfs_held_pid(own) < 0));
}

/** Put in `out`, a path page, the path of the directory `cur` holds, of
 * class `vp`, as `synth_classify` takes it, with no leading '/': a process
 * directory by the number its kept owner was reached by, any other by its
 * class (`synth_vpath_dir`), a /sys directory of a device by its key. */
static void synth_held_text(const struct vfs_ref *cur, const struct vpath *vp, char *out)
{
    if (vfs_proc_dir_owner(cur))
        synth_dir_path(vp->kind, vp->pid, vp->tid, out, VFS_PATH_MAX);
    else
        synth_vpath_dir(vp, out, VFS_PATH_MAX);
    k_memmove(out, out + 1, k_strlen(out));
}

/** Whether the directory `cur` holds, of class `vp`, is still there and
 * still has the path `was` (`synth_held_text`), with nothing between the
 * two checks that sleeps: 1 or 0, or -ENOMEM when no path page is left for
 * the second path. */
static int synth_held_same(const struct vfs_ref *cur, const struct vpath *vp, const char *was)
{
    char *now = path_buf_get();
    int same;

    if (!now)
        return -ENOMEM;
    same = !synth_held_gone(cur, vp);
    if (same) {
        synth_held_text(cur, vp, now);
        same = streq(now, was);
    }
    path_buf_put(now);
    return same;
}

/**
 * Continue the synthetic lookup of `tail` at the directory `cur` holds: at
 * its mount's root by `synth_lookup_rest`, and at any other directory from
 * that directory's own place in the mount, the path its classification
 * gives (`synth_held_text`), as Linux walks a relative name from the held
 * `f_path` or `fs->pwd` (fs/namei.c `path_init` in 6.12): the directory's
 * path is not walked again from the mount's root, so a mount made over it
 * since, as a bind over /dev/pts, is not entered. -ENOENT for a directory
 * that is gone (`synth_held_gone`) or whose place has left the directory
 * the mount shows; -ENOMEM; or `synth_rest`'s.
 *
 * The rest is classified by text below the directory's path, and the
 * classification may sleep, in its page's allocation among others, while a
 * device or a process goes and another comes, unseen by the walk sequence.
 * So the directory is checked to be there and its path built with no sleep
 * between, and checked again, its path rebuilt and compared, once the
 * classification has answered; a change sends the lookup round again. A
 * device's key, a network interface's index and a process's kept owner, is
 * never given to another, and a device's name stays its own while it is
 * there, so a directory there both times with the same path had that path
 * all through, and no other directory could have it meanwhile. An interface
 * alone may be renamed, away and back between the two checks at worst.
 */
static int synth_lookup_at(const struct vfs_ref *cur, struct synth_tail *tail, void **node,
                           const char **left)
{
    struct vfs_mount *mnt = cur->mnt;
    const struct vpath *vp = vfs_synth_vpath(mnt, cur->node);
    char prefix[SYNTH_PLACE_MAX];
    char *full;
    uint32_t plen;
    int rc, same;

    if (cur->node == mnt->root || !vp)
        return synth_lookup_rest(mnt, tail->start, (uint32_t)(tail->end - tail->start), node, left,
                                 tail->use_real);
    rc = synth_place(mnt, mnt->bind_of ? mnt->bind_root : "", prefix, sizeof(prefix));
    if (rc)
        return rc;
    full = path_buf_get();
    if (!full)
        return -ENOMEM;
    for (;;) {
        if (synth_held_gone(cur, vp)) {
            rc = -ENOENT;
            break;
        }
        synth_held_text(cur, vp, full);
        plen = 0;
        while (prefix[plen] && full[plen] == prefix[plen])
            plen++;
        if (prefix[plen] || (full[plen] != '\0' && full[plen] != '/')) {
            rc = -ENOENT;
            break;
        }
        tail->root_len = plen;
        tail->dir = cur->node;
        rc = synth_rest(mnt, full, tail, node, left);
        same = synth_held_same(cur, vp, full);
        if (same == 1)
            break;
        if (rc == 0 || rc == VFS_STEP || rc == VFS_LINK)
            node_put(mnt, *node);
        if (same < 0) {
            rc = same;
            break;
        }
    }
    path_buf_put(full);
    return rc;
}

/** Whether a nameless mount on `mnt` stands at the place `path` below its root
 * or above it, whether or not the caller sees it. */
static int named_covers(const struct vfs_mount *mnt, const char *path)
{
    const struct vfs_mount *m;
    int covers = 0;

    rcu_read_lock();
    for (m = rcu_dereference(struct vfs_mount, mnt->children); m && !covers;
         m = rcu_dereference(struct vfs_mount, m->sibling)) {
        const char *at = mount_entry_name(m);

        covers = !m->covered && (streq(path, at) || path_under(path, at, (uint32_t)k_strlen(at)));
    }
    rcu_read_unlock();
    return covers;
}

/**
 * Put in `out`, a path page, the path of the directory `at` of a table below
 * the root of its mount, both held by the caller, with no slash before it, for
 * a walk that comes down to the directory by it (`walk_from_table`). 0; or
 * -ENOENT for a directory that is gone, one the mount does not show, a card's
 * of /proc/asound, whose names the big lock guards, and one that a mount made
 * since covers, which such a walk would enter. It does not sleep.
 */
static int table_dir_path(const struct vfs_ref *at, char *out)
{
    const struct vpath *vp = vfs_synth_vpath(at->mnt, at->node);
    struct vfs_mount *mnt = at->mnt;
    char prefix[SYNTH_PLACE_MAX];
    uint32_t n = 0;

    if (vp->kind == VNODE_PROC_ASOUND_DIR ||
        synth_place(mnt, mnt->bind_of ? mnt->bind_root : "", prefix, sizeof(prefix)) != 0 ||
        synth_held_gone(at, vp)) {
        return -ENOENT;
    }
    synth_held_text(at, vp, out);
    while (prefix[n] && out[n] == prefix[n]) {
        n++;
    }
    if (prefix[n] || out[n] != '/') {
        return -ENOENT;
    }
    k_memmove(out, out + n + 1, k_strlen(out + n));
    return named_covers(mnt, out) ? -ENOENT : 0;
}

/** Whether the node `node` of `at->mnt`, found by the path `table_dir_path`
 * gave for the directory `at`, which the caller has held since, is that
 * directory: it is of its class, and the directory is still there, so that its
 * device's key or its process's number is its own (`synth_lookup_at`). It does
 * not sleep. */
static int table_dir_is(const struct vfs_ref *at, void *node)
{
    const struct vpath *vp = vfs_synth_vpath(at->mnt, at->node);

    return synth_same(vp, vfs_synth_vpath(at->mnt, node)) && !synth_held_gone(at, vp);
}

/** Whether the names in the directory of /sys or /dev of class `dir` may be
 * kept: they are fixed, spell a device's number, or are entries whose table
 * tells of its changes (WALK_TABLES). The network interfaces, the disks, the
 * radios and the backlights are looked up in tables that tell of none, and a
 * directory not listed here is taken for one of those. */
static int synth_names_stand(const struct vpath *dir)
{
    if (dir->kind != VNODE_SYS_DIR) {
        return dir->kind == VNODE_DEV_DIR || dir->kind == VNODE_DEV_SUBDIR ||
               dir->kind == VNODE_DEV_MADE;
    }
    switch (dir->sysent) {
    case SYSFS_ROOT:
    case SYSFS_BUS:
    case SYSFS_BUS_PCI:
    case SYSFS_PCI_LINKS:
    case SYSFS_DEVICES:
    case SYSFS_PCI_ROOT:
    case SYSFS_PCI_DEVICE:
    case SYSFS_CLASS:
    case SYSFS_CLASS_DRM:
    case SYSFS_DEV:
    case SYSFS_DEV_CHAR:
    case SYSFS_SYSTEM:
    case SYSFS_CPU:
    case SYSFS_CPUN:
    case SYSFS_CPU_TOPOLOGY:
    case SYSFS_CPU_CACHE:
    case SYSFS_CPU_CACHE_INDEX:
    case SYSFS_CLASS_DMI:
    case SYSFS_DMI_ID:
    case SYSFS_KERNEL:
    case SYSFS_PLATFORM:
    case SYSFS_REG:
        return 1;
    default:
        return 0;
    }
}

/** Whether a walk without the big lock may have a node of class `vp`: a
 * directory, a file or a link of /sys, or a device or a directory of /dev or
 * what root made there. The links of /dev to a process's descriptors and the
 * terminals are looked up under it. */
static int synth_walk_kind(const struct vpath *vp)
{
    return vp->kind == VNODE_SYS_DIR || vp->kind == VNODE_SYS_FILE || vp->kind == VNODE_SYS_LINK ||
           vp->kind == VNODE_DEV || vp->kind == VNODE_DEV_DIR || vp->kind == VNODE_DEV_SUBDIR ||
           vp->kind == VNODE_DEV_MADE;
}

/** Keep in the node `n` the text of the link of /sys, or made under /dev, it
 * is, for the walks that follow it, which stands while no table changes, as the
 * node's name does. Without memory, or for a device or a link that is not
 * there, the link is read under the big lock. */
static void synth_target(struct synth_node *n)
{
    int made = n->vp.kind == VNODE_DEV_MADE;
    char *text = made || n->vp.kind == VNODE_SYS_LINK ? path_buf_get() : NULL;
    int len = !text  ? -1
              : made ? devtree_readlink(n->vp.syskey, text, VFS_PATH_MAX - 1)
                     : synth_sys_readlink(&n->vp, text, VFS_PATH_MAX - 1);

    if (len > 0 && len < VFS_PATH_MAX && (n->target = kmalloc((uint32_t)len + 1)) != NULL) {
        k_memcpy(n->target, text, (uint32_t)len);
        n->target[len] = '\0';
    }
    path_buf_put(text);
}

/** The `lookup_name` of devtmpfs: `synth_lookup_at` of the one name, by the
 * path of the directory. */
static int dev_lookup_name(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct synth_tail tail;
    struct synth_node *n;
    struct vfs_ref cur;
    const char *left;
    int rc;

    cur.mnt = mnt;
    cur.node = dir;
    tail.start = name;
    tail.end = name + k_strlen(name);
    tail.use_real = 0;
    rc = synth_lookup_at(&cur, &tail, node, &left);
    if (rc == 0 || rc == VFS_LINK) {
        n = *node;
        if (synth_walk_kind(&n->vp)) {
            n->once = ((struct synth_node *)dir)->once ||
                      !synth_names_stand(&((struct synth_node *)dir)->vp);
            synth_target(n);
            rc = n->once ? VFS_NAME_ONCE : 0;
        } else {
            synth_put(mnt, n);
            rc = -EAGAIN;
        }
    } else if (rc != -ENOENT) {
        rc = -EAGAIN;
    }
    return rc;
}

/** The names of the directories of /proc that the name cache may keep: those of
 * the root but a process's, and those of /proc/sys, the pressure files and
 * System V IPC, which are constants, but for the directories of the
 * interfaces. */
static int proc_name_stands(const struct vpath *dir, const struct vpath *vp)
{
    switch (dir->kind) {
    case VNODE_PROC_DIR:
        return synth_self_link(vp) || !synth_dir_of_proc(vp->kind);
    case VNODE_PROC_SYS_DIR:
        return !synth_sys_of_interfaces(dir->sysent);
    case VNODE_PROC_PRESSURE_DIR:
    case VNODE_PROC_SYSVIPC_DIR:
        return 1;
    default:
        return 0;
    }
}

/** Whether the first `len` bytes of `was` are no longer the path of the
 * directory `cur` holds, of class `at`: that of a network interface, which a
 * rename gives another name and its name to another. */
static int synth_text_moved(const struct vfs_ref *cur, const struct vpath *at, const char *was,
                            uint32_t len)
{
    char *now;
    int moved;

    if (at->kind != VNODE_SYS_DIR ||
        (at->sysent != SYSFS_NET_IF && at->sysent != SYSFS_NET_STATS)) {
        return 0;
    }
    now = path_buf_get();
    if (!now) {
        return 0;
    }
    synth_held_text(cur, at, now);
    moved = k_strlen(now) != len || !path_under(was, now, len);
    path_buf_put(now);
    return moved;
}

/**
 * Look the one name `name` up in the directory `dir` of /proc or /sys, by the
 * class of its path, as `synth_rest` finds the last name of one, after the
 * search check of the directory, which the walk has made (`may_search_as`), as
 * it has looked for a nameless mount (`cached_named`). A directory of a process
 * or of a device is checked to be its own before the lookup and after it, so
 * that another that took the number meanwhile gives none of its files
 * (`synth_lookup_at`), and the lookup is made again when the directory has
 * another path by then. 0 with the node held in `*node`, or a negative errno.
 * It takes no big lock; what the classes read has a lock of its own or takes
 * that lock for the step (synthfs.h).
 */
static int synth_name_at(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    const struct vpath *at = &((const struct synth_node *)dir)->vp;
    uint32_t len, n = (uint32_t)k_strlen(name);
    struct vfs_ref cur;
    char *full = path_buf_get();
    int rc, gone;

    if (!full) {
        return -ENOMEM;
    }
    cur.mnt = mnt;
    cur.node = dir;
    for (;;) {
        synth_held_text(&cur, at, full);
        len = (uint32_t)k_strlen(full);
        rc = synth_held_gone(&cur, at) ? -ENOENT : len + n + 2 > VFS_PATH_MAX ? -ENAMETOOLONG : 0;
        if (rc == 0) {
            full[len] = '/';
            k_memcpy(full + len + 1, name, n + 1);
            rc = proc_child(mnt, dir, full, 0, node);
            rc = rc != 0 ? rc : synth_final(full, vfs_synth_view(mnt), node);
        }
        gone = synth_held_gone(&cur, at);
        if (gone || !synth_text_moved(&cur, at, full, len)) {
            break;
        }
        if (rc >= 0) {
            synth_put(mnt, *node);
        }
    }
    path_buf_put(full);
    if (rc < 0) {
        return rc;
    }
    if (gone) {
        synth_put(mnt, *node);
        return -ENOENT;
    }
    return 0;
}

/** The `lookup_name` of proc, `synth_name_at`. */
static int proc_lookup_name(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    const struct vpath *at = &((const struct synth_node *)dir)->vp;
    int rc = synth_name_at(mnt, dir, name, node);

    if (rc != 0) {
        return rc;
    }
    return proc_name_stands(at, &((const struct synth_node *)*node)->vp) ? 0 : VFS_NAME_ONCE;
}

/** The `lookup_name` of sysfs, `synth_name_at`, with a link's text kept in its
 * node (`synth_target`). A name below a directory whose own may not be kept is
 * not kept either. */
static int sysfs_lookup_name(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    const struct synth_node *at = dir;
    int rc = synth_name_at(mnt, dir, name, node);
    struct synth_node *n;

    if (rc == 0) {
        n = *node;
        n->once = at->once || !synth_names_stand(&at->vp);
        synth_target(n);
        rc = n->once ? VFS_NAME_ONCE : 0;
    }
    return rc;
}

/** The `readlink_cached` of the types of tables: the text a node of /sys keeps
 * (`synth_target`), for a device's fixed link too, whose readlink(2) asks
 * besides whether the device is there, or the caller's own number for
 * /proc/self and /proc/thread-self. */
static int synth_readlink_cached(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const struct synth_node *n = node;
    const char *text = n->target;
    uint32_t len = text ? (uint32_t)k_strlen(text) : 0;

    (void)mnt;
    if (synth_self_link(&n->vp)) {
        return procfs_readlink_self(&n->vp, buf, (int)cap);
    }
    if (len == 0 || len + 1 > cap) {
        return -1;
    }
    k_memcpy(buf, text, len + 1);
    return (int)len;
}

/** What a walk by the tables asks of the node `node` of `mnt`, a proc, sysfs or
 * devtmpfs: whether it is a directory or a link the walk follows, by its class
 * alone, or by its own attributes for an entry made under /dev, whose owner
 * the rule for links in a sticky directory asks for: 0, or -ENOENT for one that
 * is gone. A link of /proc to an object that comes here is the end of the path
 * (`walk_leaves_link`). */
static int synth_walk_mode(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    const struct vpath *vp = &((const struct synth_node *)node)->vp;
    int link = vp->kind == VNODE_SYS_LINK || synth_self_link(vp) || vp->kind == VNODE_PROC_EXE ||
               vp->kind == VNODE_PROC_CWD || vp->kind == VNODE_PROC_ROOT;

    if (vp->kind == VNODE_DEV_MADE) {
        return synth_getattr(mnt, node, st);
    }
    k_memset(st, 0, sizeof(*st));
    st->mode = link                                                        ? VFS_S_IFLNK | 0777u
               : vp->kind == VNODE_DEV_DIR || vp->kind == VNODE_DEV_SUBDIR ? VFS_S_IFDIR | 0755u
               : synth_dir_kind(vp->kind)                                  ? VFS_S_IFDIR | 0555u
                                                                           : VFS_S_IFREG | 0444u;
    return 0;
}

/**
 * Look up the rest `p`, its first `len` bytes, below the directory `cur`
 * holds on a mount of a synthetic type (`synth_lookup_at`), after the search
 * permission of a process directory, judged by its kept owner, and with
 * -ENOENT once that process has gone. Another type that takes the rest of a
 * path is handed it from its mount's root.
 */
static int proc_walk_rest(const struct vfs_ref *cur, const char *p, uint32_t len, void **node,
                          const char **left, int real)
{
    const struct synth_owner *own;
    struct synth_tail tail;

    if (!vfs_synth_vpath(cur->mnt, cur->node))
        return cur->mnt->type->ops->lookup_rest(cur->mnt, p, len, node, left, real);
    own = vfs_proc_dir_owner(cur);
    if (own) {
        const struct vpath *vp = vfs_synth_vpath(cur->mnt, cur->node);
        int rc = proc_held_dir_permission(vp, own, 1, real);
        if (rc)
            return rc;
    }
    tail.start = p;
    tail.end = p + len;
    tail.use_real = real;
    return synth_lookup_at(cur, &tail, node, left);
}

/** Whether the synthetic kind denotes a directory for the resolver. */
static int synth_dir_kind(int kind)
{
    return kind == VNODE_DEV_DIR || kind == VNODE_PTS_DIR || kind == VNODE_PROC_DIR ||
           kind == VNODE_PROC_NET_DIR || kind == VNODE_PROC_PID || kind == VNODE_PROC_FD_DIR ||
           kind == VNODE_PROC_TASK_DIR || kind == VNODE_SYS_DIR || kind == VNODE_SYS_LINK ||
           kind == VNODE_PROC_SYSVIPC_DIR || kind == VNODE_PROC_NET_STAT_DIR ||
           kind == VNODE_PROC_NS_DIR || kind == VNODE_PROC_FDINFO_DIR || kind == VNODE_DEV_SUBDIR ||
           kind == VNODE_PROC_IRQ_DIR || kind == VNODE_PROC_ACPI_DIR || kind == VNODE_PROC_FS_DIR ||
           kind == VNODE_PROC_SYS_DIR || kind == VNODE_PROC_ASOUND_DIR ||
           kind == VNODE_PROC_BUS_DIR || kind == VNODE_PROC_PRESSURE_DIR;
}

/** The part of `synth_getattr` for a device of /dev, a pseudo-terminal's
 * slave among them, and for the directories they are in: the type, mode,
 * owner and number of the device, and the inode number stat reports, by
 * which inotify knows the node. 1 with `*st` filled, or 0 for any other
 * node and for a device that has gone. */
static int synth_dev_getattr(const struct vpath *vp, struct vfs_stat *st)
{
    struct pts_node pt;
    struct pts_numbers n;
    uint32_t ino = 0;

    switch (vp->kind) {
    case VNODE_DEV_DIR:
        (void)devfs_stat("", &st->mode, NULL, &ino);
        break;
    case VNODE_PTS_DIR:
        st->mode = VFS_S_IFDIR | 0755u;
        ino = PTS_INO_DIR;
        break;
    case VNODE_DEV_SUBDIR:
        st->mode = VFS_S_IFDIR | 0755u;
        ino = synth_dev_dir_at(vp->devdir)->ino;
        break;
    case VNODE_DEV:
        if (devfs_stat(vp->name, &st->mode, &st->rdev, &ino) != 0 ||
            devfs_owner(vp->name, &st->uid, &st->gid) != 0) {
            return 0;
        }
        break;
    case VNODE_PTS:
        if (!pts_node_read(vp->pts_index, &pt)) {
            return 0;
        }
        st->mode = 0020000u | (uint32_t)(pt.mode & 0777u);
        st->uid = pt.uid;
        st->gid = pt.gid;
        pts_numbers_of(vp->pts_index, &n);
        st->rdev = n.rdev;
        ino = n.ino;
        break;
    default:
        return 0;
    }
    st->ino = ino;
    st->nlink = 1;
    return 1;
}

/** The `getattr` of the synthetic types, what the resolver needs of a node:
 * whether it is a directory or a link it follows, /proc/<pid>/exe, cwd and
 * root, and a link made under /dev, and the mode the search rule
 * reads (a device's and its directory's own, `synth_dev_getattr`, 0555
 * under /proc and /sys, root's, and an entry's own mode and owner made under
 * /dev, which is -ENOENT once it is removed). /proc/self and
 * /proc/thread-self are text links to the caller's process and thread
 * directories. A device's link under /sys is classified as the directory it
 * leads to. The system call layer reports the full attributes itself. */
static int synth_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    const struct synth_node *sn = node;
    int kind = sn->vp.kind;

    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    if (kind == VNODE_DEV_MADE) {
        return made_getattr(sn->vp.syskey, st);
    }
    if (synth_dev_getattr(&sn->vp, st)) {
        return 0;
    }
    if (synth_self_link(&sn->vp)) {
        st->mode = 0120000u | 0777u;
    } else if (synth_dir_kind(kind)) {
        st->mode = VFS_S_IFDIR | 0555u;
    } else if (kind == VNODE_PROC_EXE || kind == VNODE_PROC_CWD || kind == VNODE_PROC_ROOT) {
        st->mode = 0120000u | 0777u;
    } else {
        st->mode = VFS_S_IFREG | 0444u;
    }
    st->nlink = 1;
    return 0;
}

/** The `readlink` of the synthetic types, the target of a link as text:
 * /proc/self's and /proc/thread-self's (`procfs_readlink_self`); a link's
 * made under /dev, as it was written; a /sys link's, a driver's as kernfs
 * writes it or a device's fixed one (`synth_sys_readlink`);
 * /proc/<pid>/exe's, the path of the program the process
 * runs (`procfs_readlink_exe`); and /proc/<pid>/cwd's and root's, the paths
 * of its directories (`procfs_readlink_dir`). -ENOENT for a process that is
 * gone, -EINVAL for a node that is no link. The resolver goes on from exe's
 * program file itself (`walk_exe`), from the directories of cwd and root
 * themselves (`walk_object`), and readlink(2) reads the text through
 * procfs. */
static int synth_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const struct synth_node *sn = node;
    int pid;

    (void)mnt;
    if (sn->vp.kind == VNODE_DEV_MADE) {
        int n = devtree_readlink(sn->vp.syskey, buf, cap);

        return n > (int)cap ? (int)cap : n;
    }
    if (sn->vp.kind == VNODE_SYS_LINK) {
        return synth_sys_readlink(&sn->vp, buf, (int)cap);
    }
    if (synth_self_link(&sn->vp)) {
        return procfs_readlink_self(&sn->vp, buf, (int)cap);
    }
    pid = procfs_resolve_id(&sn->vp);
    if (pid < 0 && (sn->vp.kind == VNODE_PROC_EXE || sn->vp.kind == VNODE_PROC_CWD ||
                    sn->vp.kind == VNODE_PROC_ROOT)) {
        return -ENOENT;
    }
    if (sn->vp.kind == VNODE_PROC_CWD || sn->vp.kind == VNODE_PROC_ROOT) {
        return procfs_readlink_dir(pid, sn->vp.kind == VNODE_PROC_ROOT, buf, (int)cap);
    }
    if (sn->vp.kind != VNODE_PROC_EXE) {
        return -EINVAL;
    }
    return procfs_readlink_exe(pid, buf, (int)cap);
}

/** Move the walk to the root of the mount of `to`, an object that a link of
 * /proc gave held, or with a NULL node its mount alone, and give the object
 * back: 0, or WALK_AGAIN or -EBUSY with the walk where it was (`walk_go`). The
 * mount's count keeps it until the walk has entered it. */
static int walk_to_mount(struct walk *w, struct vfs_ref *to)
{
    struct vfs_mount *mnt = to->mnt;
    int rc;

    if (to->node) {
        vfs_ref_put(to);
    }
    rc = walk_go(w, mnt, mnt->root);
    mount_put_reap(mnt);
    return rc;
}

/** Move the walk to the node of `to`, an object on the mount it stands on that
 * a link of /proc gave held: the walk takes its hold over, and the mount's
 * count, which the walk's entry makes needless, is given back. */
static void walk_take_node(struct walk *w, struct vfs_ref *to)
{
    ref_move_node(&w->cur, to->node);
    mount_put_reap(to->mnt);
}

/**
 * Go on from the file the /proc/<pid>/exe link `found`, where the walk
 * stands, reaches: the program the process runs, which its address space
 * keeps (`mm_exe_open`), wherever a rename or a relocation has put the file
 * and whether a path reaches it still, as Linux's link reaches the file and
 * not a path. `found` is put. The walk first moves to the root of the file's
 * mount and reads the file again there, since letting go of where it stood may
 * sleep and let the file move or the process run another program. The node
 * comes held, and the walk takes that hold over. 0, or -ENOENT for a process
 * with no program, -EACCES for a caller that may not read its memory
 * (`procfs_exe_file`), WALK_AGAIN, or -EBUSY.
 */
static int walk_exe(struct walk *w, void *found)
{
    struct vpath vp = ((struct synth_node *)found)->vp;
    int named = w->record && w->record->entry;
    struct vfs_name *name = NULL;
    struct vfs_ref exe;
    int rc, pid;

    node_put(w->cur.mnt, found);
    for (;;) {
        pid = procfs_resolve_id(&vp);

        rc = pid < 0 ? -ENOENT : procfs_exe_file(pid, &exe, named ? &name : NULL, w->real);
        if (rc != 0 || exe.mnt == w->cur.mnt) {
            break;
        }
        vfs_name_put(name);
        name = NULL;
        rc = walk_to_mount(w, &exe);
        if (rc != 0) {
            return rc;
        }
    }
    if (rc == 0) {
        if (named) {
            *w->record->entry = name;
        }
        walk_take_node(w, &exe);
    }
    return rc;
}

/**
 * Go on from the object the link `found` of /proc, where the walk stands,
 * refers to (`synth_object_link`), as Linux's walk goes to it and does not
 * read its text: the file or directory a descriptor is open on, or a process's
 * working directory or root (`procfs_link_target`), wherever a rename has put
 * it and whether a path reaches it still. `found` is put. The walk moves to a
 * node as `walk_exe` moves to a program's file: to the root of the node's mount
 * first, and reads the object again there. A directory of /dev, /proc or /sys,
 * and a working directory with no node, has only a path from the root, which is
 * put in front of the path that is left, as an absolute link's target is
 * (`walk_spliced`), with the walk's pages taken at its first link
 * (`walk_pages`). The caller counts the jump against VFS_LINK_MAX, as Linux
 * counts a magic link's (fs/namei.c `pick_link` in 6.12). 0, WALK_AGAIN, or a
 * negative errno: -ENOMEM, -ENAMETOOLONG, -EBUSY, or `procfs_link_target`'s.
 */
static int walk_object(struct walk *w, void *found)
{
    struct vpath vp = ((struct synth_node *)found)->vp;
    struct walk_links *lk = &w->links;
    const char *rest = w->p;
    struct vfs_ref to;
    int rc;

    node_put(w->cur.mnt, found);
    if (walk_pages(&lk->linkpath, &lk->target) != 0) {
        return -ENOMEM;
    }
    for (;;) {
        rc = procfs_link_target(&vp, &to, lk->target, VFS_PATH_MAX, w->real);
        if (rc < 0 || !to.mnt || to.mnt == w->cur.mnt) {
            break;
        }
        rc = walk_to_mount(w, &to);
        if (rc != 0) {
            return rc;
        }
    }
    if (rc > 0) {
        if (to.mnt) {
            mount_put_reap(to.mnt);
            walk_to_mount_root(&w->cur);
        }
        while (*rest == '/') {
            rest++;
        }
        rc = walk_splice(lk->linkpath, lk->target, rc, rest);
        return rc < 0 ? rc : walk_spliced(w, !to.mnt);
    }
    if (rc == 0) {
        walk_take_node(w, &to);
    }
    return rc;
}

/** Dispatch xattrs on a devfs device, whose access ACL lasts until removal.
 * Other synthetic nodes have no attributes to list. */
static int devfs_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    const struct vpath *vp = vfs_synth_vpath(mnt, node);

    if (mnt->type == &vfs_devfs_type && vp->kind == VNODE_DEV)
        return devfs_node_xattr(vp->name, arg);
    return arg->op == VFS_XATTR_LIST ? 0 : -EOPNOTSUPP;
}

/** The devfs ACL permission hook. Directories use their mode. */
static int devfs_check_acl(struct vfs_mount *mnt, void *node, int want, int real)
{
    const struct vpath *vp = vfs_synth_vpath(mnt, node);

    return vp->kind == VNODE_DEV ? devfs_node_acl(vp->name, want, real) : -EAGAIN;
}

static const struct vfs_ops devfs_vops = {
    0,
    synth_lookup_rest,
    synth_hold,
    synth_put,
    synth_getattr,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0, /* iterate */
    0,
    0,
    0,
    0,
    0,
    0,
    synth_readlink,
    0,
    0,
    0,
    0,
    0,
    0, /* abort_unmount */
    0, /* symlink */
    0, /* mknod */
    0, /* pin */
    0, /* unpin */
    synth_remount,
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    devfs_xattr,
    0, /* cachestat */
    synth_put_unless_last,
    synth_readlink_cached,
    0, /* read_frames */
    0, /* handle_node */
    0, /* writeback */
    0, /* lock_write */
    0, /* unlock_write */
    0, /* rename_flags */
    0, /* tmpfile */
    0, /* uncache */
    0, /* phase */
    0, /* data_at */
    devfs_check_acl,
    0, /* walk_attrs */
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    0, /* node_lock */
    0, /* lookup_rcu */
    synth_hold_unless_gone,
    0, /* dir_removed */
    dev_lookup_name,
    0, /* give */
    0, /* removal_takes */
};

static const struct vfs_ops procfs_vops = {
    0,
    synth_lookup_rest,
    synth_hold,
    synth_put,
    synth_getattr,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0, /* iterate */
    0,
    0,
    0,
    0,
    0,
    0,
    synth_readlink,
    0,
    0,
    0,
    0,
    0,
    0, /* abort_unmount */
    0, /* symlink */
    0, /* mknod */
    0, /* pin */
    0, /* unpin */
    synth_remount,
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    0, /* xattr */
    0, /* cachestat */
    synth_put_unless_last,
    synth_readlink_cached,
    0, /* read_frames */
    0, /* handle_node */
    0, /* writeback */
    0, /* lock_write */
    0, /* unlock_write */
    0, /* rename_flags */
    0, /* tmpfile */
    0, /* uncache */
    0, /* phase */
    0, /* data_at */
    0, /* check_acl */
    0, /* walk_attrs */
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    0, /* node_lock */
    0, /* lookup_rcu */
    synth_hold_unless_gone,
    0, /* dir_removed */
    proc_lookup_name,
    0, /* give */
    0, /* removal_takes */
};

static const struct vfs_ops sysfs_vops = {
    0,
    synth_lookup_rest,
    synth_hold,
    synth_put,
    synth_getattr,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0,
    0, /* iterate */
    0,
    0,
    0,
    0,
    0,
    0,
    synth_readlink,
    0,
    0,
    0,
    0,
    0,
    0, /* abort_unmount */
    0, /* symlink */
    0, /* mknod */
    0, /* pin */
    0, /* unpin */
    synth_remount,
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    0, /* xattr */
    0, /* cachestat */
    synth_put_unless_last,
    synth_readlink_cached,
    0, /* read_frames */
    0, /* handle_node */
    0, /* writeback */
    0, /* lock_write */
    0, /* unlock_write */
    0, /* rename_flags */
    0, /* tmpfile */
    0, /* uncache */
    0, /* phase */
    0, /* data_at */
    0, /* check_acl */
    0, /* walk_attrs */
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    0, /* node_lock */
    0, /* lookup_rcu */
    synth_hold_unless_gone,
    0, /* dir_removed */
    sysfs_lookup_name,
    0, /* give */
    0, /* removal_takes */
};

/** The constructor of a synthetic mount: its root is a node of the directory
 * `dir` of the namespace, held for the life of the mount. 0, or -ENOMEM. */
static int synth_mount_root(struct vfs_mount *mnt, const char *dir)
{
    struct vpath vp;

    synth_classify(dir, &vp);
    return synth_take(&vp, &mnt->root);
}

/** The constructor of /dev and of a mount of devtmpfs, which shows the same
 * devices, as on Linux. */
static int devfs_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                       const char *options)
{
    int rc = devtmpfs_options_take(options);

    (void)dev;
    (void)flags;
    mnt->sb_posixacl = 1;
    return rc != 0 ? rc : synth_mount_root(mnt, "dev");
}

/** The options of a mount of proc, for the mount tables. */
static void procfs_show(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    proc_options_emit(vfs_synth_view(mnt), emit, out);
}

/** The constructor of /proc, a view of the processes of the caller's PID
 * namespace by the options `options`. */
static int procfs_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                        const char *options)
{
    struct synth_view view;
    struct synth_node *root;
    int rc;

    (void)dev;
    (void)flags;
    k_memset(&view, 0, sizeof(view));
    rc = proc_options_take(options, &view);
    rc = rc != 0 ? rc : synth_mount_root(mnt, "proc");
    if (rc != 0) {
        return rc;
    }
    root = mnt->root;
    root->pidns = pidns_get(proc_pidns(current_proc));
    view.pidns_ino = root->pidns->c.inum;
    root->vp.view = view;
    mnt->show_options = procfs_show;
    return 0;
}

/** The constructor of /sys, which has no options, as on Linux. */
static int sysfs_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                       const char *options)
{
    (void)dev;
    (void)flags;
    return options && *options ? -EINVAL : synth_mount_root(mnt, "sys");
}

/** The options of a mount of devpts, for the mount tables. */
static void devpts_show(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    struct pts_options o;

    pts_options_of(vfs_synth_view(mnt)->pts, &o);
    devpts_options_emit(&o, emit, out);
}

/** The constructor of a mount of devpts: a new instance with the options
 * `options` (`pts_make`), which the mount's root holds, and whose device the
 * record keeps in `source_dev`. */
static int devpts_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                        const char *options)
{
    struct pts_options o;
    struct synth_node *root;
    int rc = devpts_options_take(options, &o);
    int id = rc != 0 ? rc : pts_make(&o);

    (void)dev;
    (void)flags;
    if (id < 0) {
        return id;
    }
    rc = synth_mount_root(mnt, "dev/pts");
    if (rc != 0) {
        pts_drop(id);
        return rc;
    }
    root = mnt->root;
    root->pts = id;
    root->vp.view.pts = id;
    mnt->source_dev = pts_dev(id);
    mnt->show_options = devpts_show;
    return 0;
}

/** The `remount` of the synthetic types: proc changes the options named, and
 * devpts all of them, as on Linux. A path looked up before keeps the options
 * of proc it was looked up with. */
static int synth_remount(struct vfs_mount *mnt, uint32_t flags, const char *options)
{
    struct pts_options o;
    int rc;

    (void)flags;
    if (mnt->type == &vfs_procfs_type) {
        rc = proc_options_take(options, &((struct synth_node *)mnt->root)->vp.view);
        dcache_forget_mount(mount_base(mnt)); /* subset= hides names */
        return rc;
    }
    if (mnt->type == &vfs_devfs_type) {
        return devtmpfs_options_take(options);
    }
    if (mnt->type == &vfs_sysfs_type) {
        return options && *options ? -EINVAL : 0;
    }
    rc = devpts_options_take(options, &o);
    if (rc == 0) {
        pts_options_set(vfs_synth_view(mnt)->pts, &o);
    }
    return rc;
}

/** The `option` of sysfs, which has none. */
static int sysfs_option(const char *key, const char *value)
{
    (void)key;
    (void)value;
    return -EINVAL;
}

/* /dev's type, by Linux's name for it, which the mount tables show: systemd
 * reads it there to judge whether udev's events will come. */
const struct vfs_type vfs_devfs_type = {
    "devtmpfs", devfs_mount,     &devfs_vops,     0, 1, 1, 0, 0, 0,
    0,          VFS_DIRECT_NONE, devtmpfs_option, 1, 0};
const struct vfs_type vfs_devpts_type = {"devpts", devpts_mount,    &devfs_vops,   0, 1, 0, 0, 0, 0,
                                         0,        VFS_DIRECT_NONE, devpts_option, 1, 0};
const struct vfs_type vfs_procfs_type = {"proc", procfs_mount,    &procfs_vops, 0, 1, 1, 0, 0, 0,
                                         0,      VFS_DIRECT_NONE, proc_option,  1, 0};
const struct vfs_type vfs_sysfs_type = {"sysfs", sysfs_mount,     &sysfs_vops,  0, 1, 1, 0, 0, 0,
                                        0,       VFS_DIRECT_NONE, sysfs_option, 1, 0};
const struct vfs_type vfs_debugfs_type = {"debugfs",
                                          debugfs_mount,
                                          &debugfs_vops,
                                          0,
                                          1,
                                          0,
                                          0,
                                          1,
                                          1,
                                          0,
                                          VFS_DIRECT_NONE,
                                          0,
                                          VFS_ENDS_MOUNTS,
                                          0};

const struct vpath *vfs_synth_vpath(struct vfs_mount *mnt, void *node)
{
    if (mnt->type != &vfs_devfs_type && mnt->type != &vfs_procfs_type &&
        mnt->type != &vfs_sysfs_type && mnt->type != &vfs_devpts_type) {
        return 0;
    }
    return &((struct synth_node *)node)->vp;
}

const struct synth_owner *vfs_proc_dir_owner(const struct vfs_ref *ref)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    const struct synth_node *n = ref->node;

    if (vp && !synth_self_link(vp) && synth_dir_of_proc(vp->kind)) {
        const struct synth_owner *own = (const struct synth_owner *)(n + 1);

        if (own->kept)
            return own;
    }
    return NULL;
}

/* The permanent entries. */

/** Whether `m` is one of the permanent mounts, whose records and file systems
 * stay when an unmount takes them from every namespace's view. */
static int mount_permanent(const struct vfs_mount *m)
{
    int i;

    for (i = 0; i < VFS_PERMANENT; i++) {
        if (mount_slot(i) == m) {
            return 1;
        }
    }
    return 0;
}

/**
 * Drop what a failed mount read of device `dev` from the cache, as an
 * unmount does. The device nodes of /dev read and write a device past the
 * cache, so a block the failed constructor left there would be stale once
 * a program wrote the device, as mkfs does, and the next mount would read
 * it. A NULL `dev` has nothing to drop.
 */
static void mount_refused(block_device_t *dev)
{
    if (dev) {
        (void)bcache_invalidate(dev);
    }
}

/** Construct the permanent mount `idx` of `type` at `path`, under `parent`,
 * NULL for none, from `source`, with `options` for the constructor, and make
 * it active. The
 * root, /dev and /proc have relatime, as Linux mounts by default. A failure
 * panics. */
static void install(int idx, const struct vfs_type *type, const char *path, const char *source,
                    struct vfs_mount *parent, const char *options)
{
    struct vfs_mount *m = mount_record(idx);

    if (!m) {
        k_panic("vfs: no memory for a mount the kernel needs");
        return;
    }

    mount_type_set(m, type);
    m->dev = 0;
    m->flags = 0;
    m->mnt_rdonly = 0;
    mount_attach(m, parent, NULL);
    m->seq = (uint32_t)idx;
    mount_texts_free(m);
    m->covered_path = vfs_text_copy(path);
    m->source = vfs_text_copy(source);
    mount_lock_init(m);
    m->priv = 0;
    m->claim = -1;
    if (!m->covered_path || !m->source || vfs_mount_view_new(m) != 0 ||
        type->mount(m, 0, 0, options) != 0) {
        k_panic("vfs: a permanent mount refused to construct");
    }
    if (idx < 3) {
        m->flags |= VFS_MS_RELATIME; /* as Linux mounts by default */
    }
    m->state = VFS_ACTIVE;
}

struct vfs_mount *vfs_kernel_mount(const struct vfs_type *type, void *root, uint32_t flags)
{
    struct vfs_mount *m;
    int i;

    vfs_tree_lock();
    i = mount_new_slot();
    m = i < 0 ? NULL : mounts[i];
    if (m) {
        mount_type_set(m, type);
        m->flags = flags;
        m->root = root;
        m->source = vfs_text_copy(type->name);
        if (!m->source) {
            m->source = vfs_text_none;
        }
        m->claim = -1;
        m->seq = ++mount_seq;
        mount_lock_init(m);
        vfs_mount_get(m);
        m->state = VFS_ACTIVE;
    }
    vfs_tree_unlock();
    return m;
}

/**
 * The permanent mounts over a root just installed: /dev and /proc in the
 * root directory, and in /dev's root directory the tmpfs /dev/shm, with
 * `nosuid` and `nodev` as Linux systems mount it and mode 1777. No lookup
 * finds a synthetic type's node again, so /dev/shm is a nameless mount
 * entered by its path, as /dev and /proc are. Then the tmpfs of
 * memfd_create, with no parent and no path, which nothing enters by name,
 * and whose root, mode 0555, stays empty, since its files have no names;
 * chroot to a /proc/PID/fdinfo makes that root the process's root. Then /sys,
 * nosuid, nodev and noexec, entered by name as /dev and /proc
 * are, the mqueue file system at /dev/mqueue, which lists the first IPC
 * namespace's POSIX queues and is entered by its name in /dev as /dev/shm
 * is, and last debugfs, nosuid, nodev and noexec, entered from /sys's root
 * directory by the names kernel/debug, where Linux systems mount it.
 */
static void install_permanent(void)
{
    install(1, &vfs_devfs_type, "/dev", "", mounts[0], 0);
    install(2, &vfs_procfs_type, "/proc", "", mounts[0], 0);
    install(3, &vfs_tmpfs_type, "/dev/shm", "tmpfs", mounts[1], 0);
    mounts[3]->flags = VFS_MS_NOSUID | VFS_MS_NODEV;
    install(4, &vfs_tmpfs_type, "", "", 0, "mode=0555,size=0,nr_inodes=0");
    mounts[4]->flags = VFS_MS_NOSUID | VFS_MS_NODEV;
    rcu_assign_pointer(memfd_record, mounts[4]);
    install(5, &vfs_sysfs_type, "/sys", "sysfs", mounts[0], 0);
    mounts[5]->flags = VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC;
    install(6, &vfs_mqueue_type, "/dev/mqueue", "mqueue", mounts[1], 0);
    mounts[6]->flags = VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC;
    install(7, &vfs_debugfs_type, "/sys/kernel/debug", "debugfs", mounts[5], 0);
    mounts[7]->flags = VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC;
}

struct vfs_mount *vfs_memfd_mount(void)
{
    return memfd_record;
}

static int root_installed;

/**
 * The root's record is read from its own word and not from the table, since a
 * caller without the big lock, a walk and getdents64 among them, may run while
 * a mount grows the array and frees the old one (`mount_new_slot`) or a new
 * root takes entry zero (`vfs_root_over_image`).
 */
int vfs_root_mounted(void)
{
    const struct vfs_mount *root = rcu_dereference(struct vfs_mount, root_record);

    return root && *(const volatile int *)&root->state == VFS_ACTIVE;
}

void vfs_init(void)
{
    if (root_installed) {
        if (mounts[0]->type == &vfs_krffs_type) {
            mounts[0]->root = krffs_fs->node;
        }
        return;
    }
    root_installed = 1;
    mount_table_init();
    install(0, &vfs_krffs_type, "/", "", 0, 0);
    pc_on_failure(kfs_page_failed);
    krffs_throttle = kfs_throttle;
    install_permanent();
}

/** Install `dev` and record its number once, as Linux's superblock keeps
 * `s_dev`. A mount with no named block device keeps a zero in `source_dev`. */
static void mount_device(struct vfs_mount *m, block_device_t *dev)
{
    uint32_t major, minor;

    m->dev = dev;
    if (dev && devfs_numbers(m->source, &major, &minor)) {
        m->source_dev = (minor & 0xFFu) | major << 8 | (minor & ~0xFFu) << 12;
    }
}

int vfs_init_root(const struct vfs_type *type, struct block_device *dev, const char *source,
                  int claim)
{
    struct vfs_mount *m;
    int rc;

    if (root_installed) {
        return -EBUSY;
    }
    mount_table_init();
    m = mount_record(0);
    if (!m) {
        return -ENOMEM;
    }
    mount_clear(m, m->id);
    vfs_mount_view_new(m);
    mount_type_set(m, type);
    m->state = VFS_MOUNTING;
    mount_lock_init(m);
    m->claim = claim;
    m->covered_path = vfs_text_root;
    m->source = vfs_text_copy(source);
    if (!m->source) {
        mount_clear(m, m->id);
        return -ENOMEM;
    }
    mount_device(m, dev);
    rc = type->mount(m, dev, 0, 0);
    if (rc != 0) {
        mount_texts_free(m);
        mount_clear(m, m->id);
        mount_refused(dev);
        return rc;
    }
    m->mnt_rdonly = (m->flags & VFS_MS_RDONLY) != 0; /* a root its type made read-only */
    m->flags |= VFS_MS_RELATIME;                     /* as Linux mounts by default */
    m->state = VFS_ACTIVE;
    root_installed = 1;
    install_permanent();
    return 0;
}

/*
 * The new root takes entry zero and the old one a slot past the permanent
 * mounts, where an unmount would look for it, with its sequence after the
 * permanent ones so that /proc/PID/mountinfo lists it below the root. Each
 * takes the number of its new slot. No process runs yet, so no process root
 * or descriptor names either record, nobody waits for either by its number
 * (`drain_slot`), and the loop device keeps its own pointer to the old one.
 */
int vfs_root_over_image(const struct vfs_type *type, struct block_device *dev, const char *source,
                        const char *place, struct vfs_mount **host)
{
    struct vfs_mount *old, *m;
    const char *at;
    uint32_t flags;
    int i, j, rc;

    if (!vfs_root_mounted()) {
        return -ENOENT;
    }
    if (place[0] != '/' || place[1] == '\0' || path_last(place) != place + 1 ||
        k_strlen(place) >= VFS_COVERED_PATH_MAX) {
        return -EINVAL;
    }
    i = mount_new_slot();
    if (i < 0) {
        return -ENOMEM;
    }
    m = mounts[i];
    vfs_mount_view_new(m);
    mount_type_set(m, type);
    m->state = VFS_MOUNTING;
    mount_lock_init(m);
    m->claim = -1;
    m->covered_path = vfs_text_root;
    m->source = vfs_text_copy(source);
    at = vfs_text_copy(place);
    if (!m->source || !at) {
        vfs_text_free(at);
        mount_release(m);
        return -ENOMEM;
    }
    mount_device(m, dev);
    rc = type->mount(m, dev, 0, 0);
    if (rc != 0) {
        vfs_text_free(at);
        mount_release(m);
        mount_refused(dev);
        return rc;
    }
    m->mnt_rdonly = (m->flags & VFS_MS_RDONLY) != 0; /* a root its type made read-only */
    m->flags |= VFS_MS_RELATIME;                     /* as Linux mounts by default */
    vfs_seq_begin();
    m->state = VFS_ACTIVE;
    old = mounts[0];
    flags = spin_lock_irqsave(&mount_table_lock);
    mounts[0] = m;
    mounts[i] = old;
    m->id = 1;
    old->id = (uint32_t)i + 1;
    rcu_assign_pointer(root_record, m);
    spin_unlock_irqrestore(&mount_table_lock, flags);
    for (j = 1; j < VFS_PERMANENT; j++) {
        if (mounts[j] && mounts[j]->parent == old) {
            mount_attach(mounts[j], m, mounts[j]->covered);
        }
    }
    mount_attach(old, m, NULL);
    old->on_parent = 1;
    old->seq = ++mount_seq;
    vfs_mount_place_set(old, at);
    vfs_seq_end();
    vfs_mount_get(m);
    *host = old;
    return 0;
}

/* mount(2) and umount2(2). */

/* The built-in types of `mount_types`. */
#define VFS_BUILTIN_TYPES 10

/* The types mount(2) finds by name, in the order /proc/filesystems lists
 * them: the built-in ones, then those registered (`vfs_register_type`). The
 * root's adapter, proc and /dev's type are not here: `mount_type_named`
 * takes the names proc and devtmpfs itself. */
static const struct vfs_type *mount_types[VFS_BUILTIN_TYPES + VFS_REGISTERED_TYPES] = {
    &vfs_vfat_type,  &vfs_exfat_type,  &vfs_ext2_type,    &vfs_krffs_volume_type,
    &vfs_tmpfs_type, &vfs_mqueue_type, &vfs_debugfs_type, &vfs_pstore_type,
    &vfs_sysfs_type, &vfs_devpts_type};

/* The entries of `mount_types` in use. */
static int mount_type_count = VFS_BUILTIN_TYPES;
#define VFS_MOUNT_TYPES mount_type_count

/** The type of `mount_types` named `name`, or NULL. */
static const struct vfs_type *type_named(const char *name)
{
    int i;

    for (i = 0; i < VFS_MOUNT_TYPES; i++) {
        if (mount_types[i] && streq(mount_types[i]->name, name)) {
            return mount_types[i];
        }
    }
    return 0;
}

/** The text after the first dot of the type name `name`, or NULL for a
 * name with none. */
static const char *type_subtype(const char *name)
{
    for (; *name; name++) {
        if (*name == '.') {
            return name + 1;
        }
    }
    return NULL;
}

/**
 * The type mount(2) names `name`, or NULL. A name with a dot names the type
 * before it with the subtype after it, as "fuse.sshfs", when that type takes
 * a subtype, which it shows by taking the option "subtype" (`option` of
 * struct vfs_type), as Linux's `get_fs_type` takes such a name only for a
 * type with FS_HAS_SUBTYPE and passes the rest as that option.
 */
static const struct vfs_type *mount_type_named(const char *name)
{
    const char *sub = type_subtype(name);
    const struct vfs_type *t;
    char head[32];
    uint32_t n;

    if (!sub) {
        return streq(name, "proc")       ? &vfs_procfs_type
               : streq(name, "devtmpfs") ? &vfs_devfs_type
                                         : type_named(name);
    }
    n = (uint32_t)(sub - 1 - name);
    if (n == 0 || n >= sizeof(head) || sub[0] == '\0') {
        return 0;
    }
    k_memcpy(head, name, n);
    head[n] = '\0';
    t = type_named(head);
    return t && t->option && t->option("subtype", sub) == 0 ? t : 0;
}

const struct vfs_type *vfs_type_at(int idx)
{
    if (idx < 0 || idx >= VFS_MOUNT_TYPES) {
        return 0;
    }
    return mount_types[idx];
}

int vfs_register_type(const struct vfs_type *type)
{
    if (mount_type_named(type->name)) {
        return -EEXIST;
    }
    if (mount_type_count >= VFS_BUILTIN_TYPES + VFS_REGISTERED_TYPES) {
        return -ENOSPC;
    }
    mount_types[mount_type_count++] = type;
    return 0;
}

/** Set only the attributes of the named mount, as one change of what paths
 * name (`vfs_seq_begin`), since the walk reads them. */
static void set_mount_attrs(struct vfs_mount *m, uint32_t flags)
{
    vfs_seq_begin();
    if (m->bind_of) {
        vfs_mount_flags_set(m, ~0u, flags & (VFS_MS_MOUNT | VFS_MS_RDONLY));
    } else {
        vfs_mount_flags_set(m, VFS_MS_MOUNT, flags);
        m->mnt_rdonly = (flags & VFS_MS_RDONLY) != 0;
    }
    vfs_seq_end();
}

/** Count a change of the mount `m` for who reads the mounts of the namespace
 * that sees it (`mntns_touch`). */
static void mount_touch(const struct vfs_mount *m)
{
    vfs_tree_lock();
    mntns_touch((uint32_t)vfs_mount_ns_id(m));
    vfs_tree_unlock();
}

/**
 * The body of `vfs_remount`, with the remount held (`vfs_mntns_hold`), so
 * that the flags its checks read stay as they found them through the
 * sleeps before the store: the file system of the base `m` changes, and the
 * attributes of the mount `named`, NULL for a change of no mount.
 */
static int remount_held(struct vfs_mount *m, struct vfs_mount *named, uint32_t flags,
                        const char *options)
{
    uint32_t changed = (flags ^ m->flags) & VFS_MS_SUPER;
    int rc, closing = (changed & flags & VFS_MS_RDONLY) != 0;

    if ((named && named->state != VFS_ACTIVE) || m->state != VFS_ACTIVE) {
        return -EBUSY;
    }
    if (vfs_mount_gone(m)) {
        return -EIO;
    }
    if ((changed & VFS_MS_RDONLY) && !m->type->ops->remount) {
        return -EINVAL;
    }
    if ((changed & VFS_MS_RDONLY) && !(flags & VFS_MS_RDONLY) &&
        ((m->dev && (m->dev->flags & BLOCK_READ_ONLY)) || m->write_error)) {
        return -EROFS;
    }
    rc = 0;
    if (closing) {
        rc = fd_mount_readonly_begin(m, 0);
        if (rc == 0) {
            rc = filemap_sync_mount(m);
            if (rc != 0) {
                fd_mount_readonly_end(m);
            }
        }
    }
    if (rc == 0 && m->type->ops->remount) {
        rc = m->type->ops->remount(m, flags, options);
        if (rc != 0 && closing) {
            fd_mount_readonly_end(m);
        }
    }
    if (rc != 0) {
        return rc;
    }
    vfs_seq_begin();
    mount_super_set(m, flags);
    if (named) {
        set_mount_attrs(named, flags);
    }
    vfs_seq_end();
    if (closing) {
        fd_mount_readonly_end(m);
    }
    return 0;
}

int vfs_remount(struct vfs_mount *named, uint32_t flags, const char *options)
{
    return vfs_remount_walked(named, flags, options, NULL);
}

/** Whether the mount `m`, which a walk of the stamp `st` gave and which is
 * still in the table, may be changed for that walk: nothing has changed since,
 * or `m` is active and in the caller's view or a detached tree, which is all
 * that Linux asks once it has `namespace_sem` (`check_mnt` and `is_anon_ns`,
 * fs/namespace.c). A record of KRFFS moves the nodes a walk gave, so with one
 * the stamp alone answers. 0 sends the call to walk again. Under the tree lock,
 * or with the mounts' namespaces held. */
static int mount_still(const struct vfs_stamp *st, const struct vfs_mount *m)
{
    return vfs_stamp_holds(st) ||
           (m->state == VFS_ACTIVE && (vfs_mount_seen(m) || vfs_mount_detached(m)) &&
            !mounts_big()) ||
           vfs_stamp_still(st);
}

/** Whether `path`, the place of a node on `m` that a walk of the stamp `st`
 * gave, still names it and `m` may be changed (`mount_still`): nothing has
 * changed since, or no directory was renamed and `m` is where the path has it.
 * Under the tree lock. */
static int place_still(const struct vfs_stamp *st, const struct vfs_mount *m, const char *path)
{
    if (vfs_stamp_holds(st)) {
        return 1;
    }
    if (vfs_stamp_named(st) && mount_still(st, m) &&
        (streq(path, m->covered_path) || path_under(path, m->covered_path, vfs_place_len(m)))) {
        return 1;
    }
    return vfs_stamp_still(st);
}

int vfs_remount_walked(struct vfs_mount *named, uint32_t flags, const char *options,
                       const struct vfs_stamp *st)
{
    int rc;

    if (flags & ~VFS_MS_KNOWN) {
        return -EINVAL;
    }
    vfs_mntns_hold();
    rc = st && !mount_still(st, named) ? 1 : remount_held(mount_base(named), named, flags, options);
    vfs_mntns_release();
    if (rc == 0) {
        mount_touch(named);
        klog(KLOG_INFO, "vfs", "remounted: %s (%s)", log_path(named->covered_path),
             (flags & VFS_MS_RDONLY) ? "read-only" : "writable");
    }
    return rc;
}

int vfs_fs_reconfigure(struct vfs_mount *base, uint32_t flags, uint32_t mask, const char *options)
{
    int i, rc;

    vfs_mntns_hold();
    rc = remount_held(base, NULL, (base->flags & ~mask) | (flags & mask), options);
    vfs_mntns_release();
    vfs_tree_lock();
    for (i = 0; rc == 0 && i < mount_slots; i++) {
        if (mounts[i] && mounts[i]->state == VFS_ACTIVE && !vfs_mount_unseen(mounts[i]) &&
            mount_base(mounts[i]) == base) {
            mntns_touch((uint32_t)vfs_mount_ns_id(mounts[i]));
        }
    }
    vfs_tree_unlock();
    return rc;
}

/* What an unmount waits for: the end of the operations on the mount `on` of the
 * slot `slot`, which may go meanwhile when it is a copy of the one unmounted,
 * or the tick `end`, 0 for none. */
struct drain_wait {
    const struct vfs_mount *on;
    int slot;
    uint64_t end;
};

/** The wait condition of an unmount, for the `struct drain_wait` at `arg`. */
static int drained(void *arg)
{
    const struct drain_wait *w = arg;
    int over;

    if (w->end != 0 && kernel_ticks >= w->end) {
        return 1;
    }
    rcu_read_lock();
    over = mount_slot(w->slot) != w->on || vfs_mount_visits(w->on) == 0;
    rcu_read_unlock();
    return over;
}

/** The wait condition of `vfs_tree_settle`: no unmount is draining. */
static int none_draining(void *arg)
{
    (void)arg;
    return *(volatile uint32_t *)&unmounts_draining == 0;
}

/**
 * Linux copies a namespace's tree under `namespace_sem`, which an unmount
 * holds from its check of the mount's users to the mount's removal
 * (`copy_mnt_ns` and `do_umount`, fs/namespace.c in 6.12), so the copy
 * finds the mount either kept or gone. Here the unmount lets go of the lock
 * between the two while it waits for the operations on the mount, and a copy
 * made meanwhile would leave out a mount the unmount then keeps.
 */
void vfs_tree_settle(void)
{
    vfs_tree_lock();
    while (current_proc && !none_draining(NULL)) {
        vfs_tree_unlock();
        wq_wait_event_nointr(&unmounts_wq, none_draining, NULL);
        vfs_tree_lock();
    }
}

/**
 * The device `source` names for a mount of `t`, into `*dev`, with its claim
 * in `*claim`: a partition window, a stick or a loop device under /dev, its
 * sectors claimed, and `*flags` made read-only for a read-only device
 * (BLOCK_READ_ONLY). A type with no device takes any source string, claims
 * nothing and has a NULL device. Returns 0, or the errno with nothing
 * claimed: that of `devfs_window_of`, or EBUSY for a claimed range. The caller
 * looks for a mount of the device where it takes the slot (`device_mounted`).
 */
static int mount_source(const struct vfs_type *t, const char *source, block_device_t **dev,
                        uint32_t *flags, int *claim)
{
    block_device_t *backing;
    uint64_t first, count;
    int rc;

    *dev = 0;
    *claim = -1;
    if (t->nodev) {
        return 0;
    }
    rc = devfs_window_of(source, dev, &backing, &first, &count);
    if (rc != 0) {
        return rc;
    }
    if ((*dev)->flags & BLOCK_READ_ONLY) {
        *flags |= VFS_MS_RDONLY;
    }
    if (backing) {
        rc = devfs_claim(backing, first, first + count - 1);
        if (rc < 0) {
            return rc;
        }
        *claim = rc;
    }
    return 0;
}

/** Whether a mount, or one being made, is on `dev`, NULL for none. Under the
 * tree lock. */
static int device_mounted(const block_device_t *dev)
{
    int i;

    for (i = 0; dev && i < mount_slots; i++) {
        if (mounts[i] && mounts[i]->state != VFS_FREE && mounts[i]->dev == dev) {
            return 1;
        }
    }
    return 0;
}

uint32_t vfs_place_len(const struct vfs_mount *m)
{
    return (m->covered_path[0] == '/' && m->covered_path[1] == '\0')
               ? 0
               : (uint32_t)k_strlen(m->covered_path);
}

/**
 * Whether the place `real`, a path from the root of the mount table, is
 * below the synthetic mount `mnt` and names its node `node`
 * (`synth_names`): a place a nameless mount may be entered by.
 */
static int synth_child(struct vfs_mount *mnt, const void *node, const char *real)
{
    const char *in = mnt->bind_of && mnt->bind_root[1] != '\0' ? mnt->bind_root : "";
    uint32_t ml = vfs_place_len(mnt), il = (uint32_t)k_strlen(in);
    char inner[SYNTH_PLACE_MAX];

    if (!real || (ml > 0 && !path_under(real, mnt->covered_path, ml)) || real[ml] != '/' ||
        real[ml + 1] == '\0' || il + k_strlen(real + ml) + 1 > sizeof(inner)) {
        return 0;
    }
    k_memcpy(inner, in, il);
    k_strncpy(inner + il, real + ml, sizeof(inner) - il);
    return synth_names(mnt, node, inner);
}

/**
 * Check that the node `tref` holds may take a mount, and put its path from
 * the root of the mount table in `canon`, of VFS_COVERED_PATH_MAX bytes: a
 * directory when `dir`, and otherwise not one, ENOTDIR, as Linux answers a
 * bind of a file over a directory or the other way round. The root of a
 * mount may take one, which goes over it, as on Linux. A file's path is
 * `real`, its path from the root of the mount table as the walk that found
 * it took it (`table_path`), since a type gives the path of a directory
 * only; a file with none, NULL, is ENOTDIR. On an error `tref` is released.
 *
 * A place below the root of a type that takes the rest of a path in one
 * call, whose nodes are classifications that no lookup finds again, is taken
 * by its path, `real`, which must name the node (`synth_child`): so a devpts
 * is mounted at /dev/pts and a container's /proc/kcore hidden. The mount
 * there is nameless, and the walk enters it by that path (`mount_deep_at`),
 * and `*nameless` is set. A path that names some other place, as one
 * through /proc/PID/root does, is EINVAL.
 */
static int target_check(struct vfs_ref *tref, char *canon, int dir, const char *real, int *nameless)
{
    int at_root = tref->node == tref->mnt->root;
    struct vfs_stat st;
    int rc = 0;

    *nameless = tref->mnt->type->ops->lookup_rest != 0 && !at_root;
    if (*nameless && !synth_child(tref->mnt, tref->node, real)) {
        rc = -EINVAL;
    } else if ((rc = vfs_getattr_any(tref->mnt, tref->node, &st)) == 0 &&
               !VFS_IS_DIR(st.mode) != !dir) {
        rc = -ENOTDIR;
    }
    if (rc == 0 && at_root) {
        rcu_read_lock();
        k_strncpy(canon, rcu_dereference(const char, tref->mnt->covered_path),
                  VFS_COVERED_PATH_MAX);
        rcu_read_unlock();
    } else if (rc == 0 && (!dir || *nameless)) {
        rc = !real ? -ENOTDIR : k_strlen(real) >= VFS_COVERED_PATH_MAX ? -ENAMETOOLONG : 0;
        if (rc == 0) {
            k_strncpy(canon, real, VFS_COVERED_PATH_MAX);
        }
    } else if (rc == 0) {
        rc = node_path_checked(tref->mnt, tref->node, canon, VFS_COVERED_PATH_MAX);
    }
    if (rc != 0) {
        vfs_ref_release(tref);
    }
    return rc;
}

/** Whether the caller's mount namespace leaves the node `tref` holds free for
 * a mount, or the place `canon` of a nameless one: 0; 1 for one that a mount
 * covers since the walk of the stamp `st`, which the caller's next walk crosses
 * onto; 1 too for a mount being made there, whose number goes into `*making`
 * and which the caller waits for first (`walk_again`), since its own belongs on
 * top of it; or -EBUSY for a mount that the walk did not cross. Under the
 * node's lock and the tree lock. */
static int covered_already(const struct vfs_ref *tref, int nameless, const char *canon,
                           const struct vfs_stamp *st, uint32_t *making)
{
    const void *covered = nameless ? NULL : tref->node;
    const struct vfs_mount *m = covered ? *mount_chain(tref->mnt, covered) : tref->mnt->children;

    for (; m; m = covered ? m->hash_next : m->sibling) {
        if (m->state != VFS_FREE && m->covered == covered && m->parent == tref->mnt &&
            vfs_mount_seen(m) && (covered || streq(m->covered_path, canon))) {
            *making = m->state == VFS_MOUNTING ? m->seq : 0;
            return *making || !vfs_stamp_still(st) ? 1 : -EBUSY;
        }
    }
    return 0;
}

/* The flags `resolve_fd_path` takes for a descriptor link alone. */
#define WALK_FD_FLAGS (VFS_WALK_MOUNT | VFS_WALK_COVER | VFS_WALK_SOURCE | VFS_WALK_TREE)

/* What `resolve_fd_path` gives of a descriptor link: its node's mount-table
 * path, into `path` of VFS_PATH_MAX bytes when it is not NULL, and the
 * descriptor's copy, which the caller gives to `fd_unkeep`. */
struct fd_walk {
    char *path;
    struct fd_kept *kept;
};

/** How a walk of `flags` takes a descriptor's object (`procfs_fd_ref`). */
static int fd_how(int flags)
{
    return (flags & VFS_WALK_SOURCE)  ? PROCFS_FD_SOURCE
           : (flags & VFS_WALK_TREE)  ? PROCFS_FD_TREE
           : (flags & VFS_WALK_MOUNT) ? PROCFS_FD_MOUNT
                                      : PROCFS_FD_DIR;
}

/**
 * Finish a walk of `flags` at `object`, what a descriptor is open on, whose
 * copy `fw` keeps: its lock and the mounts over it, as the flags ask. The
 * node is read again from the kept description once the object's lock is
 * held (`fd_kept_node`), since a KRFFS relocation while the lock was
 * awaited moves the description and not the copy. 1 with the place in
 * `ref`, or an errno with nothing held or kept.
 */
static int fd_walk_end(struct vfs_ref *object, int flags, struct vfs_ref *ref, struct fd_walk *fw)
{
    int locked = (flags & VFS_WALK_LOCK) != 0;
    int rc = 0;

    if (flags & VFS_WALK_SOURCE) {
        bind_trace(BIND_TRACE_COPY, object->node, NULL);
    }
    walk_lock(object->mnt, locked);
    object->node = fd_kept_node(fw->kept, object->mnt, object->node);
    if (flags & VFS_WALK_COVER) {
        rc = ref_cross(object, locked);
    }
    if (rc == 0 && (flags & VFS_WALK_MOUNT) && !vfs_mount_seen(object->mnt) &&
        !((flags & VFS_WALK_TREE) && vfs_mount_detached(object->mnt))) {
        rc = -EINVAL;
    }
    if (rc != 0) {
        walk_unlock(object->mnt, locked);
        vfs_ref_release(object);
        fd_unkeep(fw->kept);
        fw->kept = NULL;
        return rc;
    }
    *ref = *object;
    return 1;
}

/**
 * Walk `path`, following a final proc descriptor link as vfs_resolve_fd
 * does, into `fw`. The bind walk also records the path it took in `record`,
 * and lazy unmount may start at a working directory outside the process
 * root. The names of /proc, /sys and /dev are looked up without the big lock,
 * and a node of theirs is given with no lock held.
 */
static int resolve_fd_path(const struct vfs_ref *start, const char *path, int flags,
                           struct vfs_ref *ref, struct walk_record *record, struct fd_walk *fw)
{
    int rc =
        resolve_path(start, path, (flags & ~WALK_FD_FLAGS) | VFS_WALK_TABLES, ref, 0, 0, record);
    const int kept = VFS_WALK_MOUNT | VFS_WALK_NOFOLLOW;
    const struct vpath *vp;
    struct vfs_ref object;

    fw->kept = NULL;
    if (rc != 0) {
        return rc;
    }
    vp = vfs_synth_vpath(ref->mnt, ref->node);
    if (!vp || vp->kind != VNODE_PROC_FD_LINK || (flags & kept) == kept) {
        return 0;
    }
    walk_unlock(ref->mnt, (flags & VFS_WALK_LOCK) != 0);
    rc = procfs_fd_ref(vp, &object, fw->path, fd_how(flags), &fw->kept);
    vfs_ref_release(ref);
    return rc != 0 ? rc : fd_walk_end(&object, flags, ref, fw);
}

/** Walk to the place `at`, with the flags of `resolve_fd_path` and its
 * answers; a descriptor's own number is taken as a link of /proc to it is.
 * No path is walked for one, so the stamp a walk would leave with the thread
 * is the sequence from before the object was taken. */
static int place_walk(const struct vfs_place *at, int flags, struct vfs_ref *ref,
                      struct walk_record *record, struct fd_walk *fw)
{
    struct vfs_ref object;
    uint64_t seq;
    int rc;

    if (at->path) {
        return resolve_fd_path(NULL, at->path, flags | (at->nofollow ? VFS_WALK_NOFOLLOW : 0), ref,
                               record, fw);
    }
    vfs_seq_wait(&seq);
    rc = procfs_own_fd_ref(at->fd, &object, fw->path, fd_how(flags), &fw->kept);
    if (rc == 0) {
        rc = fd_walk_end(&object, flags, ref, fw);
    }
    vfs_stamp_set(seq, 1);
    return rc;
}

int vfs_resolve_fd(const char *path, int flags, struct vfs_ref *out, char *fd_path,
                   struct fd_kept **kept)
{
    struct fd_walk fw;
    int rc;

    fw.path = fd_path;
    rc = resolve_fd_path(NULL, path, flags, out, NULL, &fw);
    *kept = fw.kept;
    return rc;
}

int vfs_place_resolve(const struct vfs_place *at, int flags, struct vfs_ref *out,
                      struct fd_kept **kept)
{
    struct fd_walk fw;
    int rc;

    fw.path = NULL;
    rc = place_walk(at, flags, out, NULL, &fw);
    *kept = fw.kept;
    return rc;
}

/** The place the path `path` names, its last link followed. */
static struct vfs_place place_of(const char *path)
{
    struct vfs_place at;

    at.path = path;
    at.fd = -1;
    at.nofollow = 0;
    return at;
}

/**
 * A record in a free slot for a mount of `t` over the node `covered` of
 * `parent`, recorded at `canon` and from `source`, with `flags`, mounting
 * and seen in the caller's mount namespace: the parts every mount has.
 * It counts on its parent and keeps the covered node's hold, which the
 * caller has taken. NULL when the heap has no room. Under the covered node's
 * lock (`vfs_node_lock`), the parent's namespace lock on a type without
 * `file_locked`, and the tree lock. A NULL `parent` is for a mount that has no
 * place.
 */
static struct vfs_mount *mount_place(struct vfs_mount *parent, void *covered,
                                     const struct vfs_type *t, const char *canon,
                                     const char *source, uint32_t flags)
{
    int i = mount_new_slot();
    struct vfs_mount *m = i < 0 ? NULL : mounts[i];

    if (!m) {
        return NULL;
    }
    m->covered_path = vfs_text_copy(canon);
    m->source = vfs_text_copy(source);
    if (!m->covered_path || !m->source || vfs_mount_view_new(m) != 0) {
        mount_release(m);
        return NULL;
    }
    mount_type_set(m, t);
    m->flags = flags;
    m->mnt_rdonly = (flags & VFS_MS_RDONLY) != 0;
    m->state = VFS_MOUNTING;
    mount_attach(m, parent, covered);
    m->on_parent = parent != NULL;
    mount_lock_init(m);
    m->claim = -1;
    m->seq = ++mount_seq;
    if (parent) {
        vfs_mount_get(parent);
    }
    return m;
}

/** Take the record `m`, whose mount has ended or was not made, from the table,
 * with its counts on its parent and, for a bind, on its base, and then give
 * back its hold on the node it covers, whose put may sleep while it frees a
 * directory removed since the mount left the view. No walk and no rename
 * (`place_on`) finds the node by the record any more, and an operation on the
 * parent keeps it until the put is done. The caller reaps the detached mounts
 * afterwards, since either count may have been the last on one. May sleep. */
static void mount_remove(struct vfs_mount *m)
{
    struct vfs_mount *parent;
    void *covered;

    vfs_tree_lock();
    parent = m->parent;
    covered = m->covered;
    if (covered) {
        mount_visit_own(parent);
    }
    if (m->on_parent) {
        vfs_mount_put(parent);
    }
    if (m->bind_of) {
        vfs_mount_put(m->bind_of);
    }
    mount_release(m);
    vfs_tree_unlock();
    if (covered) {
        node_put(parent, covered);
        vfs_leave_own(parent);
    }
}

struct vfs_mount *vfs_mount_off(struct vfs_mount *c, struct vfs_mount *off)
{
    struct vfs_mount *from = c->parent;
    void *covered = c->covered;

    mount_attach(c, NULL, NULL);
    if (c->on_parent) {
        c->on_parent = 0;
        vfs_mount_put(from);
    }
    if (!covered) {
        return off;
    }
    mount_visit_own(from);
    mount_visit_own(c);
    c->off_from = from;
    c->off_node = covered;
    c->off_next = off;
    return c;
}

void vfs_places_put(struct vfs_mount *off)
{
    while (off) {
        struct vfs_mount *next = off->off_next, *from = off->off_from;

        node_put(from, off->off_node);
        vfs_leave_own(from);
        vfs_leave_own(off);
        off = next;
    }
}

/** Take back `mount_place` in the hold of the tree lock it was made in; the
 * covered node's hold is the caller's again. */
static void mount_unplace(struct vfs_mount *m)
{
    if (m->parent) {
        vfs_mount_put(m->parent);
    }
    mount_release(m);
}

/** Stop at the walk gate's WALK_GATE_HANDOFF, for a mount or a bind that
 * has the walks of its target on `mnt` and has not yet taken its cover
 * lock, unless the walk keeps the mount's namespace lock, as `walk_taken`
 * in syscall_fs.c does for the other changes. */
static void mount_gate(const struct vfs_mount *mnt)
{
    if (!mnt->type->ns_serialised) {
        walk_gate(WALK_GATE_HANDOFF);
    }
}

/* What one mount(2) asks: the two names, the type and its options, and the
 * pages for the target's path as the walk took it and as the mount records
 * it. */
struct mount_ask {
    const char *source;
    const char *target;
    const struct vfs_type *type;
    const char *subtype; /* after the type's name and a dot, or NULL */
    const char *options;
    char *real;
    char *canon;
    uint32_t flags;      /* read-only for a read-only device (`mount_source`) */
    block_device_t *dev; /* what the source names, or NULL */
    int claim;           /* the claim on its sectors until a record has it, or -1 */
    uint32_t making;     /* the mount being made in its way (`covered_already`), or 0 */
};

/** Whether the mounts of `type` are all in memory, so that no file of them has
 * the pages of a disk's file (filemap.h). */
static int type_in_memory(const struct vfs_type *type)
{
    return type == &vfs_tmpfs_type || type == &vfs_procfs_type || type == &vfs_sysfs_type ||
           type == &vfs_devfs_type || type == &vfs_devpts_type;
}

/** Whether mounts of `type` are made and unmounted without the big lock: those
 * that are all in memory, whose records have locks of their own, and those of a
 * type that says so (VFS_ENDS_MOUNTS), the overlay, FUSE and virtiofs. Every
 * other type's constructor and end run under it, the volumes' above all. */
static int type_unlocked(const struct vfs_type *type)
{
    return type->ends_unlocked == VFS_ENDS_MOUNTS || type_in_memory(type);
}

/** Take the big lock for the making of a mount of `type`, unless the caller
 * has it or neither the type nor a node of the table needs it
 * (`mounts_big`): whether this took it. */
static int mount_big(const struct vfs_type *type)
{
    int big = !bkl_held() && (!type_unlocked(type) || mounts_big());

    if (big) {
        bkl_enter();
    }
    return big;
}

/** Make the record of the mount `ask`, whose source is claimed
 * (`mount_source`), over the node `covered` of `parent`, by `mount_place`: 0
 * with it in `*made`, which has the claim, or an errno, -EBUSY for a device
 * with a mount already. Under the tree lock. */
static int mount_sourced(struct mount_ask *ask, struct vfs_mount *parent, void *covered,
                         struct vfs_mount **made)
{
    struct vfs_mount *m;

    if (device_mounted(ask->dev)) {
        return -EBUSY;
    }
    m = mount_place(parent, covered, ask->type, ask->canon, ask->source, ask->flags);
    if (m && ask->subtype) {
        m->subtype = vfs_text_copy(ask->subtype);
        if (!m->subtype) {
            m->subtype = vfs_text_none;
            mount_unplace(m);
            m = NULL;
        }
    }
    if (!m) {
        return -ENOMEM;
    }
    m->claim = ask->claim;
    ask->claim = -1;
    mount_device(m, ask->dev);
    *made = m;
    return 0;
}

/** Give the directory `tref` holds, at the place `ask->canon`, a mount
 * (`mount_sourced`): 0 with the record in `*made`, and the references of
 * `tref` taken over, the node's by the record; or, with them still the
 * caller's, an errno or 1, for the caller to walk again, when what a path names
 * changed since the walk of the stamp `st` or a mount is being made there.
 * Under the directory's lock. */
static int mount_begin(struct mount_ask *ask, struct vfs_ref *tref, int nameless,
                       const struct vfs_stamp *st, struct vfs_mount **made)
{
    int rc;

    vfs_tree_lock();
    if (!(nameless ? vfs_stamp_still(st) : place_still(st, tref->mnt, ask->canon))) {
        rc = 1;
    } else if (!vfs_mount_seen(tref->mnt)) {
        rc = -EINVAL;
    } else {
        rc = covered_already(tref, nameless, ask->canon, st, &ask->making);
    }
    if (rc == 0) {
        rc = mount_sourced(ask, tref->mnt, nameless ? NULL : tref->node, made);
    }
    vfs_tree_unlock();
    return rc;
}

/** Run the constructor of the mount `m`, a record of `mount_sourced`: 0, or
 * an errno with `m` let go of. */
static int mount_construct(struct vfs_mount *m, uint32_t flags, const char *options)
{
    int rc;

    sleep_lock_take(&m->ns);
    rc = m->type->mount(m, m->dev, flags, options);
    if (rc == 0 && m->type == &vfs_debugfs_type) {
        vfs_tree_lock();
        m->bind_of = mounts[7];
        m->bind_root = vfs_text_root;
        vfs_mount_get(m->bind_of);
        vfs_tree_unlock();
    }
    sleep_lock_give(&m->ns);
    if (rc != 0) {
        block_device_t *dev = m->dev;
        int claim = m->claim;

        mount_remove(m);
        mount_refused(dev);
        devfs_release_claim(claim);
        vfs_reap_detached();
        return rc;
    }
    m->mnt_rdonly = (m->flags & VFS_MS_RDONLY) != 0; /* a mount its type made read-only */
    return 0;
}

/* How often a bind that finds nothing at a path a change has made old walks to
 * it again. */
#define WALK_TRIES 4

/** Count in `*lost` that a mount, a bind or an unmount lost its walks to a
 * change of what a path names and walks again (`vfs_seq_lost`), and take the
 * big lock once a KRFFS is mounted, with `*big` set when this took it. */
static void walk_lost(int *lost, int *big)
{
    if (mounts_big() && !bkl_held()) {
        bkl_enter();
        *big = 1;
    }
    vfs_seq_lost((uint32_t)++*lost);
}

/** The wait condition of `walk_again`: the mount of the number at `arg` is not
 * being made any more, or the thread is to end. */
static int mount_made(void *arg)
{
    const uint32_t *seq = arg;
    int i, n, making = 0;

    rcu_read_lock();
    n = vfs_mount_slots();
    for (i = VFS_PERMANENT; i < n && !making; i++) {
        const struct vfs_mount *m = mount_slot(i);

        making = m && m->seq == *seq && m->state == VFS_MOUNTING;
    }
    rcu_read_unlock();
    return !making || signal_kill_pending();
}

/** Before a call that puts a mount at a place walks again: wait until the mount
 * of the number `*making`, which it found being made there, is made or given
 * up, as Linux puts the later of two mounts on the earlier (`lock_mount`,
 * fs/namespace.c), and set it to 0; or, for a 0 there, count a loss
 * (`walk_lost`). 1, or -EINTR for a thread that is to end. The caller holds no
 * lock but the big one. Sleeps. */
static int walk_again(uint32_t *making, int *lost, int *big)
{
    if (!*making) {
        walk_lost(lost, big);
        return 1;
    }
    wq_wait_event_killable(&unmounts_wq, mount_made, making, "lock_mount");
    *making = 0;
    return signal_kill_pending() ? -EINTR : 1;
}

static int bind_resolve(const struct vfs_place *at, int flags, struct vfs_ref *ref, char *real,
                        struct fd_kept **kept, struct bind_hold *h);

/**
 * vfs_do_mount of `ask`, with the copy a descriptor target keeps in `*kept`.
 *
 * The covered check and the reservation of the slot are made in one hold of
 * the tree lock, under the covered directory's lock (`vfs_node_lock`), so that
 * no namespace change there runs between them: the parent's namespace lock, or
 * on a type that sets `file_locked` the directory's own, under which its
 * `rmdir` looks for a mount on it and a mount looks for its removal
 * (`vfs_cover_lock`).
 * The slot is taken before the constructor runs, because the constructor
 * may sleep on the device and another process could remove or rename the
 * target meanwhile: the slot keeps the covered node's hold, which the walk
 * took, and counts on the parent, and the walk's count of operations in
 * progress is given back. The target is recorded by the path
 * `vfs_node_path` gives rather than by the path that named it, which may
 * pass through a link or start at a root chroot gave the caller.
 *
 * A loop device has no disk under it and claims nothing, since the device
 * itself is what a second mount of it collides with (`mount_source`). A
 * read-only device, a write-protected stick or a loop device attached
 * read-only, makes the mount read-only, and the type learns it from the
 * flags. A proc mount shows the PID namespace of its mounter.
 */
static int mount_new(struct mount_ask *ask, struct fd_kept **kept)
{
    struct vfs_place at = place_of(ask->target);
    struct vfs_ref tref;
    struct vfs_mount *m = 0;
    struct vfs_stamp st;
    int nameless, rc;

    rc = bind_resolve(&at, VFS_WALK_COVER, &tref, ask->real, kept, NULL);
    if (rc != 0) {
        return rc;
    }
    vfs_stamp_get(&st);
    mount_gate(tref.mnt);
    rc = target_check(&tref, ask->canon, 1, ask->real, &nameless);
    if (rc != 0) {
        return rc;
    }
    rc = vfs_cover_lock(&tref);
    if (rc == 0 || nameless) {
        rc = mount_begin(ask, &tref, nameless, &st, &m);
    }
    vfs_node_unlock(&tref);
    if (rc != 0) {
        vfs_ref_release(&tref);
        return rc;
    }
    if (nameless) {
        node_put(tref.mnt, tref.node);
    }
    vfs_leave(tref.mnt);
    rc = mount_construct(m, ask->flags, ask->options);
    if (rc == 0) {
        walk_gate(WALK_GATE_EFFECT);
        rc = vfs_tree_attach(m);
        wq_wake_all(&unmounts_wq);
    }
    if (rc == 0) {
        klog(KLOG_INFO, "vfs", "mounted: %s on %s (%s%s)", log_path(ask->source),
             log_path(ask->canon), ask->type->name,
             (ask->flags & VFS_MS_RDONLY) ? ", read-only" : "");
    }
    return rc;
}

/** The device of the source of `ask`, claimed for its mount
 * (`mount_source`): 0 or an errno. */
static int mount_claim(struct mount_ask *ask)
{
    return mount_source(ask->type, ask->source, &ask->dev, &ask->flags, &ask->claim);
}

int vfs_do_mount(const char *source, const char *target, const char *type, uint32_t flags,
                 const char *options)
{
    const void *keeps = vfs_walk_keeps_mark();
    struct fd_kept *kept = NULL;
    struct mount_ask ask;
    char *pages;
    int big, rc, lost = 0;

    ask.type = mount_type_named(type);
    if (!ask.type) {
        return -ENODEV;
    }
    if (flags & ~VFS_MS_KNOWN) {
        return -EINVAL;
    }
    pages = kmalloc(VFS_PATH_MAX + VFS_COVERED_PATH_MAX);
    if (!pages) {
        return -ENOMEM;
    }
    ask.source = source;
    ask.target = target;
    ask.subtype = type_subtype(type);
    ask.options = options;
    ask.flags = flags;
    ask.real = pages;
    ask.canon = pages + VFS_PATH_MAX;
    ask.making = 0;
    big = mount_big(ask.type);
    rc = mount_claim(&ask);
    if (rc == 0) {
        do {
            vfs_walk_keeps_back(keeps);
            rc = mount_new(&ask, &kept);
            fd_unkeep(kept);
            kept = NULL;
        } while (rc == 1 && (rc = walk_again(&ask.making, &lost, &big)) == 1);
        devfs_release_claim(ask.claim);
    }
    node_unlock(big);
    kfree(pages);
    return rc;
}

int vfs_type_options(const char *type, int (**option)(const char *key, const char *value))
{
    const struct vfs_type *t = mount_type_named(type);

    if (!t) {
        return -ENODEV;
    }
    *option = t->option;
    return 0;
}

int vfs_fs_make(const char *type, const char *source, uint32_t flags, const char *options,
                struct vfs_mount **base)
{
    char top[] = "/";
    struct mount_ask ask;
    struct vfs_mount *m = NULL;
    int big, rc;

    ask.type = mount_type_named(type);
    if (!ask.type) {
        return -ENODEV;
    }
    ask.source = source;
    ask.target = NULL;
    ask.subtype = type_subtype(type);
    ask.options = options;
    ask.flags = flags;
    ask.real = NULL;
    ask.canon = top;
    big = mount_big(ask.type);
    rc = mount_claim(&ask);
    if (rc == 0) {
        vfs_tree_lock();
        rc = mount_sourced(&ask, NULL, NULL, &m);
        vfs_tree_unlock();
        devfs_release_claim(ask.claim);
    }
    rc = rc != 0 ? rc : mount_construct(m, ask.flags, options);
    if (rc == 0) {
        vfs_mount_get(m);
        vfs_tree_lock();
        (void)vfs_mount_view_move(m, VFS_NO_VIEW);
        mount_state_set(m, VFS_ACTIVE);
        vfs_tree_unlock();
        *base = m;
    }
    node_unlock(big);
    return rc;
}

int vfs_pts_beside(const struct vfs_ref *dir)
{
    struct vfs_ref at;
    int id = 0;

    if (vfs_resolve(dir, "pts", VFS_WALK_NOFOLLOW, &at, NULL, 0) != 0) {
        return 0;
    }
    if (mount_base(at.mnt)->type == &vfs_devpts_type && at.node == at.mnt->root) {
        id = vfs_synth_view(at.mnt)->pts;
        pts_hold(id);
    }
    vfs_ref_release(&at);
    return id;
}

int vfs_pts_peer(struct vfs_mount *mnt, int number, struct vfs_ref *out, char **path)
{
    char name[16]; /* "pts/" and up to ten digits */
    struct vfs_ref dir;
    const char *place, *digits;
    uint32_t n = (uint32_t)number, len;
    int at = (int)sizeof(name) - 1;
    int rc;

    name[at] = '\0';
    do {
        name[--at] = (char)('0' + n % 10u);
        n /= 10u;
    } while (n != 0);
    digits = name + at;
    if (mount_base(mnt)->type != &vfs_devpts_type) {
        at -= 4;
        k_memcpy(name + at, "pts/", 4);
    }
    dir.mnt = mnt;
    dir.node = mnt->root;
    rc = vfs_resolve(&dir, name + at, VFS_WALK_NOFOLLOW, out, NULL, 0);
    if (rc == 0 && mount_base(out->mnt)->type != &vfs_devpts_type) {
        vfs_ref_release(out);
        rc = -ENOENT;
    }
    if (rc != 0) {
        return rc;
    }
    place = rcu_dereference(const char, out->mnt->covered_path); /* the heap does not sleep */
    len = (uint32_t)k_strlen(place);
    len -= len > 0 && place[len - 1] == '/';
    *path = kmalloc(len + 1 + (uint32_t)k_strlen(digits) + 1);
    if (*path) {
        k_memcpy(*path, place, len);
        (*path)[len] = '/';
        k_memcpy(*path + len + 1, digits, (uint32_t)k_strlen(digits) + 1);
    }
    return 0;
}

struct vfs_mount *vfs_fs_pick(struct vfs_mount *m)
{
    struct vfs_mount *base = mount_base(m);

    vfs_tree_lock();
    vfs_mount_get(base);
    base->picks++;
    vfs_tree_unlock();
    return base;
}

void vfs_fs_put(struct vfs_mount *base, int picked)
{
    if (picked) {
        vfs_tree_lock();
        base->picks--;
        vfs_tree_unlock();
    }
    mount_put_reap(base);
}

int vfs_fs_mount(struct vfs_mount *base, uint32_t flags, struct mntns *ns, struct vfs_mount **made)
{
    struct vfs_mount *m;
    int rc = -ENOMEM;

    vfs_tree_lock();
    m = vfs_mount_clone(base, NULL, NULL, vfs_text_copy("/"), ns->id);
    if (m) {
        m->flags = flags & (VFS_MS_MOUNT | VFS_MS_RDONLY);
        rc = vfs_tree_join(m);
    }
    vfs_tree_unlock();
    if (m && rc != 0) {
        vfs_reap_detached();
    }
    *made = m;
    return rc;
}

int vfs_mount_in_sys(const struct vfs_type *t, const char *path, const char *source, uint32_t flags)
{
    struct vfs_mount *sys, *m;
    int rc;

    if (!vfs_root_mounted()) {
        return -EINVAL;
    }
    sys = mounts[5];
    if (!sys || sys->state != VFS_ACTIVE ||
        !path_under(path, sys->covered_path, vfs_place_len(sys)) ||
        path[vfs_place_len(sys)] != '/' || k_strlen(path) >= VFS_COVERED_PATH_MAX) {
        return -EINVAL;
    }
    vfs_tree_lock();
    m = mount_place(sys, NULL, t, path, source, flags);
    vfs_tree_unlock();
    if (!m) {
        return -ENOMEM;
    }
    rc = t->mount(m, 0, flags, 0);
    if (rc != 0) {
        mount_remove(m);
        vfs_reap_detached();
        return rc;
    }
    rc = vfs_tree_attach(m);
    if (rc == 0) {
        klog(KLOG_INFO, "vfs", "mounted: %s on %s (%s)", log_path(source), log_path(path), t->name);
    }
    return rc;
}

int vfs_mount_within(const struct vfs_mount *c, const struct vfs_mount *top)
{
    for (; c; c = c->parent) {
        if (c == top) {
            return 1;
        }
    }
    return 0;
}

/** The path within its file system of the place `sref`, whose path from the
 * root of the mount table is `full`, into `inner`: 0, -ENAMETOOLONG, or -EINVAL
 * for a `full` that is not on the mount, as one a move of the mount has made
 * old, or that does not name the node of the synthetic type's `vp`. */
static int bind_inner(const struct vfs_ref *sref, const struct vpath *vp, const char *full,
                      char *inner)
{
    const char *prefix = sref->mnt->bind_of ? sref->mnt->bind_root : "";
    /* One reading of the place, which may change until the tree is locked. */
    const char *place = rcu_dereference(const char, sref->mnt->covered_path);
    uint32_t len = place[0] == '/' && place[1] == '\0' ? 0 : (uint32_t)k_strlen(place);
    const char *rest = full + len;

    if (len > 0 && !streq(full, place) && !path_under(full, place, len)) {
        return -EINVAL;
    }
    if (prefix[0] == '/' && prefix[1] == '\0') {
        prefix = "";
    }
    if (k_strlen(prefix) + k_strlen(rest) + 2 > VFS_COVERED_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    k_strncpy(inner, prefix, VFS_COVERED_PATH_MAX);
    k_strncpy(inner + k_strlen(inner), rest, VFS_COVERED_PATH_MAX - k_strlen(inner));
    if (inner[0] == '\0') {
        inner[0] = '/';
        inner[1] = '\0';
    }
    if (vp && sref->node != sref->mnt->root && !synth_names(sref->mnt, sref->node, inner)) {
        return -EINVAL;
    }
    return 0;
}

/** Whether the bind source `sref` is a directory, into `*dir`: 0, or the error
 * of `getattr`. `vp` is its path on a synthetic type, NULL on another; the root
 * of such a type is one, and is not asked, since the attributes of /proc need
 * the big lock. */
static int source_is_dir(const struct vfs_ref *sref, const struct vpath *vp, int *dir)
{
    struct vfs_stat st;
    int rc;

    if (vp && sref->node == vfs_mount_base(sref->mnt)->root) {
        *dir = 1;
        return 0;
    }
    rc = vfs_getattr_any(sref->mnt, sref->node, &st);
    if (rc == 0) {
        *dir = VFS_IS_DIR(st.mode);
    }
    return rc;
}

/**
 * Whether the node `sref` holds may be a bind's root, with its path from
 * the root of the mount table in `full` and its path within its file system
 * in `inner`, and set `*dir` to whether it is a directory. A file's path is
 * `real`, as `target_check` takes it, and so is the path of a place inside
 * a type that takes the rest of a path in one call, which gives no path of
 * a node; a node with none, NULL, is ENOTDIR or EINVAL. 0, or the error of
 * `getattr`, ENOTDIR, EINVAL for a descriptor held on a proc descriptor
 * link itself, or ENAMETOOLONG.
 *
 * A place inside a synthetic type, such as /proc/sys, which bubblewrap
 * binds read-only over itself, may be one as on Linux: its nodes are
 * classifications of a path, so a lookup below the bind is the type's own
 * of the rest under the bind's `inner` (`synth_lookup_rest`), which is the
 * walk's record of the place with its `.` and `..` resolved; a record that
 * names some other place, as one through /proc/PID/root does, is EINVAL
 * (`synth_names`). A mount below the bind is entered by its path from the
 * bind's root (`target_check`). A bind of KRFFS, whose nodes move, is moved
 * with them by `vfs_repoint`.
 */
static int bind_source(const struct vfs_ref *sref, char *full, char *inner, const char *real,
                       int *dir)
{
    const struct vfs_mount *base = vfs_mount_base(sref->mnt);
    const struct vpath *vp;
    int rc;

    bind_trace(BIND_TRACE_JUDGE, sref->node, NULL);
    if (base->type == &vfs_nsfs_type) {
        *dir = 0;
        k_strncpy(full, real ? real : rcu_dereference(const char, sref->mnt->covered_path),
                  VFS_COVERED_PATH_MAX);
        ns_link_name(nsfs_node_ns(sref->node), inner);
        return 0;
    }
    vp = vfs_synth_vpath(sref->mnt, sref->node);
    rc = source_is_dir(sref, vp, dir);
    if (rc != 0) {
        return rc;
    }
    if (vp && vp->kind == VNODE_PROC_FD_LINK) {
        return -EINVAL;
    }
    if (sref->node == sref->mnt->root) {
        k_strncpy(full, rcu_dereference(const char, sref->mnt->covered_path), VFS_COVERED_PATH_MAX);
    } else if (!*dir || base->type->ops->lookup_rest) {
        if (!real) {
            return *dir ? -EINVAL : -ENOTDIR;
        }
        if (k_strlen(real) >= VFS_COVERED_PATH_MAX) {
            return -ENAMETOOLONG;
        }
        k_strncpy(full, real, VFS_COVERED_PATH_MAX);
    } else if ((rc = node_path_checked(sref->mnt, sref->node, full, VFS_COVERED_PATH_MAX)) != 0) {
        return rc;
    }
    return bind_inner(sref, vp, full, inner);
}

/** Make `m`, placed already, a bind showing the file system of `from` from
 * its node `root`, held for it, at `inner` within that file system, in the
 * peer group of `from` and receiving from where it does. The bind is a
 * reference on the base, so the file system it shows lives while it does. 0,
 * or -ENOMEM with nothing made. */
static int bind_fill(struct vfs_mount *m, struct vfs_mount *from, void *root, const char *inner)
{
    struct vfs_mount *base = mount_base(from);

    m->bind_root = vfs_text_copy(inner);
    if (!m->bind_root) {
        m->bind_root = vfs_text_none;
        return -ENOMEM;
    }
    m->dev = base->dev;
    m->priv = base->priv;
    m->root = root;
    m->bind_of = base;
    m->group = from->group;
    m->master = from->master;
    vfs_mount_get(base);
    return 0;
}

void vfs_mount_put_on(struct vfs_mount *m, struct vfs_mount *parent, void *covered,
                      struct vfs_ref *was)
{
    was->mnt = m->on_parent ? m->parent : NULL;
    was->node = m->covered;
    if (covered) {
        node_hold(parent, covered);
    }
    vfs_mount_get(parent);
    vfs_seq_begin();
    mount_attach(m, parent, covered);
    vfs_seq_end();
    m->on_parent = 1;
}

void vfs_place_put(struct vfs_ref *was)
{
    if (was->mnt) {
        if (was->node) {
            node_put(was->mnt, was->node);
        }
        vfs_mount_put(was->mnt);
    }
}

/**
 * The covered node needs no lock: a mount covers it already, the one copied
 * or the one attached whose place this copy takes on another mount, so no
 * `rmdir` removes it. A bind of a file of mounted KRFFS keeps its root by a
 * pin, and the copy takes its own.
 */
struct vfs_mount *vfs_mount_clone(struct vfs_mount *c, struct vfs_mount *parent, void *covered,
                                  const char *path, uint32_t id)
{
    int i = path ? mount_new_slot() : -1;
    struct vfs_mount *m = i < 0 ? NULL : mounts[i];

    if (!m) {
        vfs_text_free(path);
        return NULL;
    }
    m->covered_path = path;
    m->source = vfs_text_copy(mount_base(c)->source);
    if (!m->source || vfs_mount_view_add(m, id) != 0 ||
        (c->bind_pin && vfs_pin(c, c->root, &m->bind_pin) != 0) ||
        bind_fill(m, c, c->root, c->bind_of ? c->bind_root : "/") != 0) {
        vfs_unpin(c, m->bind_pin);
        mount_release(m);
        return NULL;
    }
    mount_type_set(m, c->type);
    m->flags = vfs_mount_flags(c);
    m->state = VFS_MOUNTING;
    mount_attach(m, parent, covered);
    mount_lock_init(m);
    m->claim = -1;
    m->seq = ++mount_seq;
    m->unbindable = c->unbindable;
    m->locked = c->locked;
    if (parent) {
        vfs_mount_get(parent);
        m->on_parent = 1;
    }
    if (covered) {
        node_hold(parent, covered);
    }
    node_hold(c, c->root);
    return m;
}

const struct vfs_mount *vfs_mount_seen_as(const struct vfs_mount *m, int immediate)
{
    int i;

    if (!m || vfs_mount_seen(m)) {
        return m;
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *c = mount_slot(i);

        if (c && c->state == VFS_ACTIVE && (immediate ? c->copy_of : c->origin) == m &&
            vfs_mount_seen(c)) {
            return c;
        }
    }
    return NULL;
}

static int hold_take(struct bind_hold *h, const struct vfs_ref *ref);

/**
 * Take `h` on the bind source `ref` names, under the namespace lock of
 * `ref->mnt` that the source's lookup returned with, so that no unlink or
 * relocation comes between them: on the KRFFS root a record that counts
 * among the node's holders, on mounted KRFFS a pin (`struct bind_hold`).
 * The bind's publication takes it over (`bind_hold_publish`); otherwise
 * `bind_hold_drop` gives it back. 0 or -ENOMEM.
 */
static int bind_hold_take(struct bind_hold *h, const struct vfs_ref *ref)
{
    bind_trace(BIND_TRACE_HOLD, ref->node, NULL);
    return hold_take(h, ref);
}

/** `bind_hold_take` without the bind trace, which a walk's keep
 * (`walk_keep_take`) takes too. */
static int hold_take(struct bind_hold *h, const struct vfs_ref *ref)
{
    struct vfs_mount *base = mount_base(ref->mnt);
    uint32_t flags;

    h->node = NULL;
    h->pin = NULL;
    if (base == mounts[0] && base->type == &vfs_krffs_type) {
        flags = spin_lock_irqsave(&bind_holds_lock);
        h->node = ref->node;
        h->next = bind_holds;
        bind_holds = h;
        spin_unlock_irqrestore(&bind_holds_lock, flags);
        return 0;
    }
    return base == mounts[0] ? 0 : vfs_pin(ref->mnt, ref->node, &h->pin);
}

/** Take `h` off the list of the KRFFS root's bind sources, giving the node
 * it held, or NULL for a hold that is not on it. */
static void *bind_hold_unlist(struct bind_hold *h)
{
    struct bind_hold **link;
    uint32_t flags;
    void *node;

    flags = spin_lock_irqsave(&bind_holds_lock);
    node = h->node;
    if (node) {
        for (link = &bind_holds; *link != h; link = &(*link)->next) {
        }
        *link = h->next;
        h->node = NULL;
    }
    spin_unlock_irqrestore(&bind_holds_lock, flags);
    return node;
}

/**
 * Give back a hold `bind_hold_take` took on a source of `mnt` that no bind
 * took over, or nothing for one that a bind did: the pin, or the record, and
 * then the node, when it lost its name meanwhile and nothing else holds it
 * (`fs_bind_root_gone`), both under the namespace lock.
 */
static void bind_hold_drop(struct bind_hold *h, struct vfs_mount *mnt)
{
    void *node;

    if (h->pin) {
        vfs_ns_lock(mnt);
        vfs_unpin(mnt, h->pin);
        vfs_ns_unlock(mnt);
        h->pin = NULL;
    }
    if (h->node) {
        vfs_ns_lock(mounts[0]);
        node = bind_hold_unlist(h);
        fs_bind_root_gone(node);
        vfs_ns_unlock(mounts[0]);
    }
}

/*
 * A walk's answer on a KRFFS, kept for the rest of the calling thread's
 * system call (`walk_keep_take`): a record on `bind_holds` on the KRFFS
 * root, which counts among the node's holders, so that an unlink leaves it
 * nameless and a removal of a directory answers EBUSY, and which a
 * relocation moves (`vfs_repoint`); or a pin on mounted KRFFS, which does
 * the same in the volume's open records. KRFFS counts no holds on its
 * nodes, so without it a node a call has found could be freed and its
 * place reused while the call sleeps before it uses it, as in a chdir's
 * permission check or an open's allocation. The thread's keeps go at the
 * end of its call (`vfs_walk_keeps_end`), so a keep lasts through every
 * use and release of the answer.
 */
struct walk_keep {
    struct walk_keep *next;
    struct vfs_mount *mnt; /* the answer's mount, counted as a descriptor counts it */
    void *given;           /* the node the walk answered */
    struct bind_hold hold;
};

/** Whether a walk's answer on `mnt` is kept (`struct walk_keep`): on a
 * KRFFS, for a thread that makes system calls. */
static int walk_keeps_needed(const struct vfs_mount *mnt)
{
    const struct vfs_mount *base = vfs_mount_base(mnt);

    return ((base == mounts[0] && base->type == &vfs_krffs_type) || mnt->type->ops->pin) &&
           current_proc && !proc_is_kthread(current_proc);
}

/**
 * Make sure the calling thread has a spare keep (`walk_spare` in
 * process.h), allocated before its walk finds anything, so that the keep of
 * the answer is taken without a sleep after the walk's last check
 * (`walk_keep_take`). A kernel thread keeps nothing. 0, or -ENOMEM. May
 * sleep.
 */
static int walk_keep_spare(void)
{
    if (!current_proc || proc_is_kthread(current_proc) || current_proc->walk_spare) {
        return 0;
    }
    current_proc->walk_spare = kzalloc(sizeof(struct walk_keep));
    return current_proc->walk_spare ? 0 : -ENOMEM;
}

/**
 * Make the last check of `seen`, a walk of the calling thread whose answer is
 * `ref`, and keep that answer for the rest of the call (`struct walk_keep`)
 * in the thread's spare (`walk_keep_spare`). Nothing between the check and
 * the hold sleeps: a node the check finds in place cannot be removed, and
 * its place reused, before the keep counts among its holders, so no
 * removal has to count the walk's own registration of it. A pin of mounted
 * KRFFS is taken under the namespace lock of `ref->mnt`, which `locked`
 * says the walk holds and which this takes otherwise, with the check made
 * under it. 0, WALK_AGAIN when the check fails, or -ENOMEM.
 */
static int walk_keep_take(const struct vfs_ref *ref, int locked, struct walk_seen *seen)
{
    struct walk_keep *k = current_proc ? current_proc->walk_spare : NULL;
    int lock;
    int rc;

    if (!ref->mnt || !walk_keeps_needed(ref->mnt) || ref->node == ref->mnt->root) {
        return walk_answer(seen) ? 0 : WALK_AGAIN;
    }
    if (!k) {
        return -ENOMEM;
    }
    lock = !(locked && ref->mnt->type->ns_serialised) && ref->mnt->type->ops->pin;
    if (lock) {
        vfs_ns_lock(ref->mnt);
    }
    rc = walk_answer(seen) ? hold_take(&k->hold, ref) : WALK_AGAIN;
    if (lock) {
        vfs_ns_unlock(ref->mnt);
    }
    if (rc != 0) {
        return rc;
    }
    current_proc->walk_spare = NULL;
    k->mnt = ref->mnt;
    k->given = ref->node;
    vfs_desc_open(ref->mnt);
    k->next = current_proc->walk_keeps;
    current_proc->walk_keeps = k;
    return 0;
}

/** The node the keep `k` has now, which a relocation may have moved; the
 * caller holds the namespace lock of `k->mnt`. */
static void *walk_keep_node(const struct walk_keep *k)
{
    if (k->hold.node) {
        return k->hold.node;
    }
    if (k->hold.pin && k->mnt->type->ops->handle_node) {
        return k->mnt->type->ops->handle_node(k->hold.pin);
    }
    return k->given;
}

void vfs_ref_now(struct vfs_ref *ref)
{
    const struct walk_keep *k;

    for (k = current_proc ? current_proc->walk_keeps : NULL; k; k = k->next) {
        if (k->mnt == ref->mnt && (k->given == ref->node || walk_keep_node(k) == ref->node)) {
            ref->node = walk_keep_node(k);
            return;
        }
    }
}

/** Whether a walk of any thread keeps `node` of the file system of `mnt`
 * (`struct walk_keep`). */
static int walk_keeps_hold(const struct vfs_mount *mnt, const void *node)
{
    uint32_t flags = tasklist_read_lock();
    const process_t *pr;
    const struct walk_keep *k = NULL;

    proc_for_each(pr)
    {
        for (k = pr->walk_keeps; k; k = k->next) {
            if (vfs_mount_base(k->mnt) == vfs_mount_base(mnt) && walk_keep_node(k) == node) {
                break;
            }
        }
        if (k) {
            break;
        }
    }
    tasklist_read_unlock(flags);
    return k != NULL;
}

uint32_t vfs_walk_keep_place(uint32_t pid)
{
    process_t *pr;
    const struct walk_keep *k = NULL;
    uint32_t place = 0;
    void *node;
    int big = !bkl_held();

    if (big) {
        bkl_enter();
    }
    pr = get_process_ref(pid);
    if (pr) {
        k = pr->walk_keeps;
    }
    node = k ? walk_keep_node(k) : NULL;
    if (k && vfs_mount_base(k->mnt) == mounts[0] && k->mnt->type == &vfs_krffs_type) {
        uint64_t at = krffs_node_place((const krffs_node_t *)node);

        place = at == KRFFS_NO_NODE || at >= 0xFFFFFFFFu ? 0 : (uint32_t)at + 1u;
    } else if (k && k->hold.pin && k->mnt->type == &vfs_krffs_volume_type) {
        /* A node of a mounted KRFFS is its offset plus 1 (krffsmount.c). */
        place = (uint32_t)(uintptr_t)node;
    }
    proc_ref_put(pr);
    if (big) {
        bkl_exit();
    }
    return place;
}

/** Give back the keeps of the calling thread newer than `mark`, newest
 * first, as `vfs_walk_keeps_back` says. They are of types whose nodes need the
 * big lock. */
static void walk_keeps_drop(const struct walk_keep *mark)
{
    struct walk_keep *k;
    int big = !bkl_held();

    if (big) {
        bkl_enter();
    }
    while ((k = current_proc->walk_keeps) != NULL && k != mark) {
        current_proc->walk_keeps = k->next;
        bind_hold_drop(&k->hold, k->mnt);
        mount_put_reap(k->mnt);
        kfree(k);
    }
    node_unlock(big);
}

const void *vfs_walk_keeps_mark(void)
{
    return current_proc ? current_proc->walk_keeps : NULL;
}

void vfs_walk_keeps_back(const void *mark)
{
    if (current_proc && current_proc->walk_keeps != mark) {
        walk_keeps_drop((const struct walk_keep *)mark);
    }
}

void vfs_walk_keeps_end(void)
{
    if (!current_proc) {
        return;
    }
    if (current_proc->walk_spare) {
        kfree(current_proc->walk_spare);
        current_proc->walk_spare = NULL;
    }
    if (current_proc->walk_keeps) {
        walk_keeps_drop(NULL);
    }
    if (current_proc->mounts_due) {
        current_proc->mounts_due = 0;
        reap_waiting();
    }
    if (current_proc->walk_crowd) {
        vfs_seq_lost_end();
    }
}

/** Release the source reference `sref` of a bind that failed, giving back
 * first the hold `h` on it, NULL being none. */
static void bind_fail(struct vfs_ref *sref, struct bind_hold *h)
{
    if (h) {
        bind_hold_drop(h, sref->mnt);
    }
    vfs_ref_release(sref);
}

/**
 * Check the bind source `sref` as `bind_source` does, at the node where the
 * hold `h` has it now, under the namespace lock of `sref->mnt`, so that a
 * KRFFS relocation since the lookup, which moves the hold and not
 * `sref->node`, is followed and none comes during the check: a file whose
 * old offset another node took would otherwise be judged as that node. A
 * NULL `h`, or one that holds nothing, checks `sref->node` unlocked.
 * `bind_source`'s answers.
 */
static int bind_source_held(struct vfs_ref *sref, const struct bind_hold *h, char *full,
                            char *inner, const char *real, int *dir)
{
    int rc;

    if (!h || (!h->node && !h->pin)) {
        return bind_source(sref, full, inner, real, dir);
    }
    vfs_ns_lock(sref->mnt);
    if (h->node) {
        sref->node = h->node;
    } else if (sref->mnt->type->ops->handle_node) {
        sref->node = sref->mnt->type->ops->handle_node(h->pin);
    }
    rc = bind_source(sref, full, inner, real, dir);
    vfs_ns_unlock(sref->mnt);
    return rc;
}

/**
 * Give the bind `m`, placed and filled, the hold `h` on its source of `mnt`
 * under that namespace lock: its root is the node where it is now, which a
 * relocation since the lookup moved, the pin becomes the bind's
 * (`bind_pin`), and on the KRFFS root the bind counts among the node's
 * holders as the record leaves the list, with no gap between them. A NULL
 * `h`, or one that holds nothing, gives nothing. `m` is still VFS_MOUNTING,
 * which no operation enters and no unmount takes.
 */
static void bind_hold_publish(struct bind_hold *h, struct vfs_mount *m, struct vfs_mount *mnt)
{
    void *node;

    walk_gate(WALK_GATE_EFFECT);
    if (!h || (!h->node && !h->pin)) {
        return;
    }
    vfs_ns_lock(mnt);
    node = bind_hold_unlist(h);
    if (node) {
        m->root = node;
    } else if (h->pin && mnt->type->ops->handle_node) {
        m->root = mnt->type->ops->handle_node(h->pin);
    }
    m->bind_pin = h->pin;
    h->pin = NULL;
    vfs_ns_unlock(mnt);
}

/**
 * Let go of what the bind `m`, unmounted, kept its root by besides the
 * type's hold: its pin on mounted KRFFS, and on the KRFFS root, whose binds
 * count among a node's holders (`vfs_bind_holds`) through their unmount's
 * drain, that status, and then the node itself when it lost its name and
 * nothing else holds it (`fs_bind_root_gone`), both under the root's
 * namespace lock, as a release of a descriptor frees its orphan.
 */
static void bind_let_go(struct vfs_mount *m)
{
    if (m->bind_pin) {
        vfs_ns_lock(m);
        vfs_unpin(m, m->bind_pin);
        vfs_ns_unlock(m);
        m->bind_pin = NULL;
    } else if (m->bind_of == mounts[0] && m->type == &vfs_krffs_type) {
        vfs_ns_lock(mounts[0]);
        m->bind_released = 1;
        fs_bind_root_gone(m->root);
        vfs_ns_unlock(mounts[0]);
    }
}

/* The paths of a bind, each of VFS_COVERED_PATH_MAX bytes: the source's from
 * the root of the mount table and within its file system, and the target's
 * from the root of the mount table. `making` is the number of a mount being
 * made at the target (`covered_already`), or 0. */
struct bind_paths {
    uint32_t making;
    char full[VFS_COVERED_PATH_MAX];
    char inner[VFS_COVERED_PATH_MAX];
    char canon[VFS_COVERED_PATH_MAX];
};

/** Whether a mount that the caller's user namespace may not take off is at
 * or below the place `full` on the mount `from`: a bind that left it out
 * would show what it hides, so Linux's `do_loopback` refuses one. Under the
 * tree lock. */
static int hides_locked(const struct vfs_mount *from, const char *full)
{
    uint32_t len = full[1] == '\0' ? 0 : (uint32_t)k_strlen(full);
    int i;

    for (i = 0; i < mount_slots; i++) {
        const struct vfs_mount *c = mounts[i];

        if (c && c->state == VFS_ACTIVE && c->parent == from && c->locked && vfs_mount_seen(c) &&
            (path_under(c->covered_path, full, len) || streq(c->covered_path, full))) {
            return 1;
        }
    }
    return 0;
}

/** Whether a bind may show the place `sref`, at the path `full`, the whole
 * tree there with `rec`. pivot_root's bind of the old root does not ask. */
static int bind_allowed(const struct vfs_ref *sref, const char *full, int rec)
{
    return (vfs_mount_seen(sref->mnt) || nsfs_is_kernel(sref->mnt)) && !sref->mnt->unbindable &&
           (rec || !hides_locked(sref->mnt, full));
}

/** Make a bind of `sref`, the place `bp->inner` of its file system, over the
 * node `covered` of `parent` at the place `canon`: 0 with the record in
 * `*made`, which has the source's node for its root, or -ENOMEM. */
static int bind_record(const struct vfs_ref *sref, const struct bind_paths *bp,
                       struct vfs_mount *parent, void *covered, const char *canon,
                       struct vfs_mount **made)
{
    struct vfs_mount *m =
        mount_place(parent, covered, sref->mnt->type, canon, vfs_mount_base(sref->mnt)->source,
                    vfs_mount_flags(sref->mnt));

    if (!m) {
        return -ENOMEM;
    }
    if (bind_fill(m, sref->mnt, sref->node, bp->inner) != 0) {
        mount_unplace(m);
        return -ENOMEM;
    }
    *made = m;
    return 0;
}

/* What pivot_root(2) changes, from its walks to the change: the new root and
 * the place of the old one, the caller's root, and the stamp the change begins
 * at. */
struct pivot_ask {
    struct vfs_ref nref, oref, rref;
    const struct vfs_stamp *since;
    const char *opath; /* the path of `oref` */
    int same;          /* `oref` is the new root itself */
};

static int pivot_begin(const struct pivot_ask *pv);
static void pivot_finish(const struct pivot_ask *pv);

/* A bind asked for, from its operands' walks to its place in the tree. */
struct bind_ask {
    struct vfs_ref *sref, *tref;   /* what the walks hold */
    int rec;                       /* the mounts below the source too */
    struct bind_source *src;       /* NULL for pivot_root's */
    const struct vfs_stamp *since; /* the stamp of pivot_root's walks, or NULL */
    const struct pivot_ask *pivot; /* pivot_root's change, or NULL */
    struct bind_paths *bp;
    int nameless;
};

/** Place the bind `ask` at its target, whose lock the caller holds with the
 * answer `gone` of `vfs_cover_lock`: 0 with the record in `*made`, which covers
 * the target's node unless `nameless`; 1 when what a path names changed since
 * the source's walk, or a mount is being made at the target; or an errno. Under
 * the tree lock. */
static int bind_place(const struct bind_ask *ask, int gone, struct vfs_mount **made)
{
    const struct vfs_ref *tref = ask->tref;
    struct bind_paths *bp = ask->bp;
    int rc;

    if (ask->src && !(ask->nameless ? vfs_stamp_still(&ask->src->stamp)
                                    : place_still(&ask->src->stamp, ask->sref->mnt, bp->full) &&
                                          place_still(&ask->src->stamp, tref->mnt, bp->canon))) {
        return 1;
    }
    if (gone && !ask->nameless) {
        return gone;
    }
    if (ask->src && !(vfs_mount_seen(tref->mnt) && bind_allowed(ask->sref, bp->full, ask->rec))) {
        return -EINVAL;
    }
    rc = covered_already(tref, ask->nameless, bp->canon, ask->src ? &ask->src->stamp : ask->since,
                         &bp->making);
    if (rc != 0) {
        return rc;
    }
    return bind_record(ask->sref, bp, tref->mnt, ask->nameless ? NULL : tref->node, bp->canon,
                       made);
}

/** Give the bind `m`, a record of `ask`, the mounts below its source with
 * `rec`, and make the whole active, at the same place wherever the target's
 * mounts are passed on (`vfs_tree_join`). EINVAL when a lazy unmount took the
 * mount it is on out of sight since the record was made in another hold
 * (`bind_in_two`), as `vfs_tree_attach` answers. Under the tree lock. */
static int bind_join(const struct bind_ask *ask, struct vfs_mount *m)
{
    const struct vfs_mount *skip = ask->pivot ? ask->pivot->nref.mnt : NULL;
    int rc = 0;

    if (m->parent && vfs_mount_unseen(m->parent)) {
        rc = -EINVAL;
    } else if (ask->rec) {
        rc = vfs_tree_bind(m, ask->sref->mnt, ask->bp->full, skip, skip != NULL);
    }
    if (rc != 0) {
        vfs_tree_drop(m);
        return rc;
    }
    return vfs_tree_join(m);
}

/** Whether the hold `h`, NULL for pivot_root's bind, has a node of KRFFS, which
 * a bind takes over under a namespace lock (`bind_hold_publish`), or the
 * calling thread is to stop at a walk gate between a bind's record and its
 * place in the tree: either sleeps, so the two then come in two holds of the
 * tree lock. */
static int bind_in_two(const struct bind_hold *h)
{
    return h && (h->node || h->pin || walk_gate_armed());
}

/** Put the bind `ask` in the tree, in one hold of the tree lock: its checks,
 * its record (`bind_place`) and, unless `two` says it comes later, its place
 * in the tree (`bind_join`), as Linux's `do_loopback` makes them under
 * `namespace_sem`. For pivot_root the whole change of the mounts is in the
 * hold (`pivot_begin`, `pivot_finish`), begun in the walk sequence on success.
 * `*made` has the record, NULL when none was made. */
static int bind_change(const struct bind_ask *ask, int gone, int two, struct vfs_mount **made)
{
    int rc;

    vfs_tree_lock();
    rc = ask->pivot ? pivot_begin(ask->pivot) : 0;
    if (rc != 0) {
        vfs_tree_unlock();
        return rc;
    }
    rc = bind_place(ask, gone, made);
    if (rc == 0 && !two) {
        rc = bind_join(ask, *made);
    }
    if (ask->pivot && rc == 0) {
        pivot_finish(ask->pivot);
    } else if (ask->pivot) {
        vfs_seq_end();
    }
    vfs_tree_unlock();
    return rc;
}

/**
 * Place a bind of the place `sref` holds over the one `tref` holds, both
 * walks' references taken over: the mounts below the source too with `rec`,
 * but for `skip` and those below it (`vfs_tree_bind`), and the whole at the
 * same place wherever the target's mounts are passed on. `src` has the
 * source's real path and its hold on KRFFS (`bind_hold_take`), which the
 * bind takes over once placed, and the stamp of the source's walk, checked
 * once the target's cover lock is held (`vfs_stamp_still`); NULL is none of
 * these. Once the bind is placed, the walks' counts of operations in
 * progress are given back; the hold on the covered node stays with the slot,
 * or is put back for a nameless bind, which covers no node (`target_check`),
 * and the hold on the source's node stays with the bind, as its root. On an
 * error both references are released and `h` is given back (`bind_fail`),
 * unless the bind was placed. 0, 1 when what a path names changed since the
 * walks, with everything given back for the call to walk again, or the
 * errors `vfs_do_bind` lists.
 */
static int bind_refs(struct vfs_ref *sref, struct vfs_ref *tref, int rec,
                     const struct pivot_ask *pivot, struct bind_source *src, const char *treal,
                     struct bind_paths *bp)
{
    struct bind_hold *h = src ? &src->hold : NULL;
    struct vfs_mount *m = NULL;
    struct bind_ask ask;
    int dir = 1, gone, two;
    int rc;

    ask.sref = sref;
    ask.tref = tref;
    ask.rec = rec;
    ask.pivot = pivot;
    ask.src = src;
    ask.since = pivot ? pivot->since : NULL;
    ask.bp = bp;
    ask.nameless = 0;
    rc = bind_source_held(sref, h, bp->full, bp->inner, src ? src->real : NULL, &dir);
    if (rc == 0) {
        rc = target_check(tref, bp->canon, dir, treal, &ask.nameless);
    } else {
        vfs_ref_release(tref);
    }
    if (rc != 0) {
        bind_fail(sref, h);
        return rc;
    }
    if (src) {
        mount_gate(tref->mnt);
    }
    gone = vfs_cover_lock(tref);
    two = bind_in_two(h);
    rc = bind_change(&ask, gone, two, &m);
    vfs_node_unlock(tref);
    if (!m) {
        vfs_ref_release(tref);
        bind_fail(sref, h);
        return rc;
    }
    if (two) {
        bind_hold_publish(h, m, sref->mnt);
        vfs_tree_lock();
        rc = bind_join(&ask, m);
        vfs_tree_unlock();
        wq_wake_all(&unmounts_wq);
    }
    if (ask.nameless) {
        node_put(tref->mnt, tref->node);
    }
    vfs_leave(tref->mnt);
    vfs_leave(sref->mnt);
    if (rc != 0) {
        vfs_reap_detached();
    }
    return rc;
}

/**
 * Make `path`, a path from the caller's root as `vfs_resolve_real` gives
 * it, of VFS_PATH_MAX bytes, a path from the root of the mount table, by
 * putting the root's own path in front of it. 0, -ENAMETOOLONG for an
 * empty path, which did not fit the walk's record, or one that does not fit
 * with the root's in front, -ENOMEM, or the error of `vfs_node_path` for the
 * root. The caller checks its walk's stamp after it, which a change of the
 * root moves too.
 */
static int table_path(char *path)
{
    char *prefix;
    uint32_t pl = 0, tl = (uint32_t)k_strlen(path);
    struct vfs_ref root;
    int top, rc = 0;

    if (tl == 0) {
        return -ENAMETOOLONG;
    }
    rcu_read_lock();
    walk_root(&root);
    top = root.node == root.mnt->root &&
          rcu_dereference(const char, root.mnt->covered_path)[1] == '\0';
    rcu_read_unlock();
    if (top) {
        return 0;
    }
    prefix = kmalloc(VFS_COVERED_PATH_MAX);
    if (!prefix) {
        return -ENOMEM;
    }
    rc = vfs_root_take(&root);
    if (rc == 0 && root.node == root.mnt->root) {
        rcu_read_lock(); /* a move gives the mount another string */
        k_strncpy(prefix, rcu_dereference(const char, root.mnt->covered_path),
                  VFS_COVERED_PATH_MAX);
        rcu_read_unlock();
    } else if (rc == 0) {
        rc = node_path_checked(root.mnt, root.node, prefix, VFS_COVERED_PATH_MAX);
    }
    if (rc == 0) {
        vfs_ref_release(&root);
    }
    pl = rc == 0 ? (uint32_t)k_strlen(prefix) : 0;
    if (pl > 1) {
        tl = tl == 1 ? 0 : tl;
        if (pl + tl + 1 > VFS_PATH_MAX) {
            rc = -ENAMETOOLONG;
        } else {
            k_memmove(path + pl, path, tl + 1);
            k_memcpy(path, prefix, pl);
            path[pl + tl] = '\0';
        }
    }
    kfree(prefix);
    return rc;
}

/**
 * Resolve and hold a bind operand, with its path from the mount table.
 * A final proc descriptor link gives the held object (`procfs_fd_ref`), and
 * for the source a final /proc/PID/ns/KIND link the namespace's own file
 * (`nsfs_source`), on which procfs takes no hold that `h` would keep.
 * With `h`, for the source, while a KRFFS is mounted, whose nodes alone move,
 * the walk returns with its last mount's lock held, under which `h` is taken
 * (`bind_hold_take`). 0 with `ref` to release and `h` to give back
 * (`bind_fail`) or to a bind (`bind_refs`); 1 with nothing held for a source on
 * a KRFFS mounted since the walk began, for the call to walk again; or an error
 * with nothing held.
 */
static int bind_resolve(const struct vfs_place *at, int flags, struct vfs_ref *ref, char *real,
                        struct fd_kept **kept, struct bind_hold *h)
{
    struct walk_record record;
    struct fd_walk fw;
    int lock = h && mounts_big(), link, rc;

    record.real = real;
    record.entry = NULL;
    record.scope = NULL;
    record.dir = NULL;
    fw.path = real;
    link = place_walk(at, VFS_WALK_MOUNT | (lock ? VFS_WALK_LOCK : 0) | flags, ref, &record, &fw);
    *kept = fw.kept;
    if (link < 0) {
        return link;
    }
    if (h) {
        rc = lock || !type_moves(ref->mnt->type) ? bind_hold_take(h, ref) : 1;
        if (lock) {
            vfs_walk_unlock(ref->mnt);
        }
        if (rc != 0) {
            vfs_ref_release(ref);
            return rc;
        }
        rc = link ? 0 : nsfs_source(ref);
        if (rc < 0) {
            return rc;
        }
    }
    if (link) {
        return 0;
    }
    rc = table_path(real);
    if (rc != 0) {
        bind_fail(ref, h);
    }
    return rc;
}

/** Make the bind `vfs_tree_open` is to give of the place `sref` holds, the
 * walk's reference taken over, with what is below it when `rec` is nonzero,
 * in the namespace of id `id`. 0 with it in `*made`, 1 as `bind_refs` gives
 * it, or an errno. */
static int tree_open_held(struct vfs_ref *sref, struct bind_source *src, int rec, uint32_t id,
                          struct bind_paths *bp, struct vfs_mount **made)
{
    struct vfs_mount *m = NULL;
    struct bind_ask ask;
    int dir, two, rc;

    ask.sref = sref;
    ask.tref = NULL;
    ask.rec = rec;
    ask.pivot = NULL;
    ask.src = src;
    ask.since = NULL;
    ask.bp = bp;
    ask.nameless = 1;
    rc = bind_source_held(sref, &src->hold, bp->full, bp->inner, src->real, &dir);
    if (rc != 0) {
        bind_fail(sref, &src->hold);
        return rc;
    }
    two = bind_in_two(&src->hold);
    vfs_tree_lock();
    if (!place_still(&src->stamp, sref->mnt, bp->full)) {
        rc = 1;
    } else if (!bind_allowed(sref, bp->full, rec)) {
        rc = -EINVAL;
    } else {
        rc = bind_record(sref, bp, NULL, NULL, "/", &m);
    }
    if (rc == 0 && (rc = vfs_mount_view_move(m, id)) != 0) {
        vfs_mount_put(m->bind_of);
        mount_unplace(m);
        m = NULL;
    }
    if (rc == 0 && !two) {
        rc = bind_join(&ask, m);
    }
    vfs_tree_unlock();
    if (!m) {
        bind_fail(sref, &src->hold);
        return rc;
    }
    if (two) {
        bind_hold_publish(&src->hold, m, sref->mnt);
        vfs_tree_lock();
        rc = bind_join(&ask, m);
        vfs_tree_unlock();
    }
    vfs_leave(sref->mnt);
    if (rc != 0) {
        vfs_reap_detached();
    }
    *made = m;
    return rc;
}

int vfs_tree_open(const struct vfs_place *source, int rec, struct mntns *ns,
                  struct vfs_mount **made)
{
    const void *keeps = vfs_walk_keeps_mark();
    struct bind_paths *bp = kmalloc(sizeof(*bp));
    char *real = kmalloc(VFS_PATH_MAX);
    struct fd_kept *kept;
    struct bind_source src;
    struct vfs_ref sref;
    int rc, lost = 0, big = 0;

    if (mounts_big() && !bkl_held()) {
        bkl_enter();
        big = 1;
    }
    src.real = real;
    do {
        vfs_walk_keeps_back(keeps);
        kept = NULL;
        rc = bp && real ? bind_resolve(source, VFS_WALK_SOURCE, &sref, real, &kept, &src.hold)
                        : -ENOMEM;
        if (rc == 0) {
            vfs_stamp_get(&src.stamp);
            vfs_rename_settle(sref.mnt);
            rc = tree_open_held(&sref, &src, rec, ns->id, bp, made);
        }
        fd_unkeep(kept);
        if (rc == 1) {
            walk_lost(&lost, &big);
        }
    } while (rc == 1);
    node_unlock(big);
    kfree(real);
    kfree(bp);
    return rc;
}

int vfs_do_bind(const char *source, const char *target, int rec)
{
    struct vfs_place from = place_of(source), to = place_of(target);
    const void *keeps;
    struct vfs_ref sref, tref;
    struct fd_kept *skept = NULL, *tkept = NULL;
    struct bind_source src;
    struct bind_paths *bp = kmalloc(sizeof(*bp));
    char *sreal = kmalloc(VFS_PATH_MAX), *treal = kmalloc(VFS_PATH_MAX);
    int dir, rc, lost = 0, big = 0;

    if (mounts_big() && !bkl_held()) {
        bkl_enter();
        big = 1;
    }
    src.real = sreal;
    if (bp) {
        bp->making = 0;
    }
    keeps = vfs_walk_keeps_mark();
again:
    vfs_walk_keeps_back(keeps);
    vfs_stamp_init(&src.stamp, 0, 0);
    rc = bp && sreal && treal
             ? bind_resolve(&from, VFS_WALK_SOURCE, &sref, sreal, &skept, &src.hold)
             : -ENOMEM;
    if (rc == 0) {
        vfs_stamp_get(&src.stamp);
        vfs_rename_settle(sref.mnt);
        rc = bind_source_held(&sref, &src.hold, bp->full, bp->inner, sreal, &dir);
        if (rc == 0) {
            rc = bind_resolve(&to, VFS_WALK_COVER, &tref, treal, &tkept, NULL);
        }
        if (rc != 0) {
            bind_fail(&sref, &src.hold);
        } else {
            rc = bind_refs(&sref, &tref, rec, NULL, &src, treal, bp);
        }
    }
    fd_unkeep(tkept);
    fd_unkeep(skept);
    if (rc == -EINVAL && bp && lost < WALK_TRIES && !vfs_stamp_holds(&src.stamp)) {
        rc = 1; /* perhaps for a path that a move has made old */
    }
    if (rc == 1) {
        tkept = NULL;
        skept = NULL;
        rc = walk_again(&bp->making, &lost, &big);
        if (rc == 1) {
            goto again;
        }
    }
    node_unlock(big);
    kfree(sreal);
    kfree(treal);
    kfree(bp);
    return rc;
}

/** Whether the mount `m` may be moved to `parent`, in Linux's order
 * (`do_move_mount`, fs/namespace.c in 6.12): 0, -EINVAL, or -ELOOP for a
 * place inside the mount itself. Of a detached tree only the root moves,
 * with all the tree. Under the tree lock. */
static int move_check(const struct vfs_mount *m, const struct vfs_mount *parent)
{
    int placed = m->parent ? vfs_mount_seen(m) : vfs_mount_detached(m);

    if (!placed || !vfs_mount_seen(parent) || m->state != VFS_ACTIVE || m->locked || m->ns_root ||
        (m->parent && m->parent->group) || (parent->group && vfs_tree_unbindable(m))) {
        return -EINVAL;
    }
    return vfs_mount_within(parent, m) ? -ELOOP : 0;
}

/** Move the mount whose root `sref` holds to the place `tref` holds, the
 * reference of `tref` taken over and `sref` left to the caller. `st` is the
 * stamp of the first walk. 0, 1 as `bind_refs` gives it, with `*making` as
 * `covered_already` sets it, or an errno. */
static int move_refs(const struct vfs_ref *sref, struct vfs_ref *tref, const char *treal,
                     const struct vfs_stamp *st, char *canon, uint32_t *making)
{
    struct vfs_stat dir;
    const char *was = NULL;
    struct vfs_ref old;
    int nameless, gone, rc;

    rc = sref->node != sref->mnt->root ? -EINVAL : vfs_getattr_any(sref->mnt, sref->node, &dir);
    if (rc != 0) {
        vfs_ref_release(tref);
        return rc;
    }
    rc = target_check(tref, canon, VFS_IS_DIR(dir.mode), treal, &nameless);
    if (rc != 0) {
        return rc == -ENOTDIR ? -EINVAL : rc;
    }
    mount_gate(tref->mnt);
    gone = vfs_cover_lock(tref);
    vfs_tree_lock();
    if (!(nameless ? vfs_stamp_still(st) : place_still(st, tref->mnt, canon))) {
        rc = 1;
    } else {
        rc = gone && !nameless ? gone : move_check(sref->mnt, tref->mnt);
    }
    if (rc == 0) {
        rc = covered_already(tref, nameless, canon, st, making);
    }
    if (rc == 0) {
        rc = vfs_tree_move(sref->mnt, tref->mnt, nameless ? NULL : tref->node, canon, &old, &was);
    }
    vfs_tree_unlock();
    vfs_node_unlock(tref);
    vfs_ref_release(tref);
    if (rc == 0) {
        vfs_place_put(&old);
        vfs_tree_moved(sref->mnt, was);
    }
    return rc;
}

int vfs_do_move(const struct vfs_place *source, const struct vfs_place *target)
{
    const void *keeps = vfs_walk_keeps_mark();
    struct vfs_ref sref, tref;
    struct fd_kept *skept = NULL, *tkept = NULL;
    struct vfs_stamp st;
    char *pages = kmalloc(VFS_PATH_MAX + VFS_COVERED_PATH_MAX);
    uint32_t making = 0;
    int rc, lost = 0, big = 0;

    if (!pages) {
        return -ENOMEM;
    }
    do {
        vfs_walk_keeps_back(keeps);
        rc = vfs_place_resolve(source, VFS_WALK_MOUNT | VFS_WALK_TREE, &sref, &skept);
        if (rc >= 0) {
            vfs_stamp_get(&st);
            rc = bind_resolve(target, VFS_WALK_COVER, &tref, pages, &tkept, NULL);
            if (rc == 0) {
                rc = move_refs(&sref, &tref, pages, &st, pages + VFS_PATH_MAX, &making);
            }
            if (rc == 0 && !sref.mnt->bind_of) {
                klog(KLOG_INFO, "vfs", "moved: %s",
                     log_path(rcu_dereference(const char, sref.mnt->covered_path)));
            }
            vfs_ref_release(&sref);
        }
        fd_unkeep(tkept);
        fd_unkeep(skept);
        tkept = NULL;
        skept = NULL;
    } while (rc == 1 && (rc = walk_again(&making, &lost, &big)) == 1);
    node_unlock(big);
    kfree(pages);
    vfs_reap_detached();
    return rc;
}

int vfs_remount_bind(struct vfs_mount *m, uint32_t flags, int privileged,
                     const struct vfs_stamp *st)
{
    int closing, rc;

    if (flags & ~VFS_MS_KNOWN) {
        return -EINVAL;
    }
    vfs_mntns_hold();
    vfs_tree_lock();
    if (st && !mount_still(st, m)) {
        rc = 1;
    } else if (!privileged && (vfs_mount_flags(m) & VFS_MS_LOCKED & ~flags)) {
        rc = -EPERM;
    } else {
        rc = m->state != VFS_ACTIVE ? -EBUSY : 0;
    }
    closing = (flags & VFS_MS_RDONLY) && !vfs_mount_rdonly(m);
    if (rc == 0 && closing) {
        rc = fd_mount_readonly_begin(m, 1);
    }
    if (rc == 0) {
        set_mount_attrs(m, flags);
        if (closing) {
            fd_mount_readonly_end(m);
        }
        mntns_touch((uint32_t)vfs_mount_ns_id(m));
        klog(KLOG_INFO, "vfs", "remounted: %s (%s)", log_path(m->covered_path),
             (flags & VFS_MS_RDONLY) ? "read-only" : "writable");
    }
    vfs_tree_unlock();
    vfs_mntns_release();
    return rc;
}

/** Whether the tree of `vfs_tree_list` at `m` may change as `ch` asks, with
 * every mount to be made read-only marked as closing
 * (`fd_mount_readonly_begin`): 0, or an errno with none marked. */
static int setattr_begin(struct vfs_mount *m, const struct vfs_attr_change *ch, int privileged)
{
    struct vfs_mount *t, *u;
    int rc = 0;

    for (t = m; t && rc == 0; t = t->tree_next) {
        if (t->state != VFS_ACTIVE) {
            rc = -EBUSY;
        } else if (!privileged && (vfs_mount_flags(t) & VFS_MS_LOCKED & ch->clear & ~ch->set)) {
            rc = -EPERM;
        }
    }
    for (t = m; t && rc == 0 && (ch->set & VFS_MS_RDONLY); t = t->tree_next) {
        rc = fd_mount_readonly_begin(t, 1);
        if (rc != 0) {
            for (u = m; u != t; u = u->tree_next) {
                fd_mount_readonly_end(u);
            }
        }
    }
    return rc;
}

/** The change of `vfs_mount_setattr`, all of it in the caller's hold of the
 * tree lock, so what the checks found holds. */
static int setattr_locked(struct vfs_mount *m, const struct vfs_attr_change *ch, int privileged)
{
    struct vfs_mount *t;
    int rc;

    vfs_tree_list(m, ch->rec);
    rc = setattr_begin(m, ch, privileged);
    if (rc == 0) {
        rc = ch->propagation ? vfs_tree_propagation(m, ch->propagation, ch->rec) : 0;
        vfs_seq_begin();
        for (t = m; t; t = t->tree_next) {
            if (rc == 0) {
                set_mount_attrs(t, (vfs_mount_flags(t) & ~ch->clear) | ch->set);
            }
            if (ch->set & VFS_MS_RDONLY) {
                fd_mount_readonly_end(t);
            }
        }
        vfs_seq_end();
    }
    if (rc == 0) {
        mntns_touch((uint32_t)vfs_mount_ns_id(m));
    }
    return rc;
}

int vfs_mount_setattr(struct vfs_mount *m, const struct vfs_attr_change *ch, int privileged,
                      const struct vfs_stamp *st)
{
    int rc;

    vfs_mntns_hold();
    vfs_tree_lock();
    rc = mount_still(st, m) ? setattr_locked(m, ch, privileged) : 1;
    vfs_tree_unlock();
    vfs_mntns_release();
    return rc;
}

/**
 * Return `m` to its type after an unmount that passed `prepare_unmount` and
 * then failed, so that the mount stays: the type wrote its last metadata for
 * a volume that was going away, and its `abort_unmount` puts back what that
 * changed. A type without one is left as its preparation left it, and a
 * mount whose device has gone, which was not prepared and takes no write, is
 * left alone.
 */
static void unmount_abandoned(struct vfs_mount *m)
{
    if (vfs_mount_gone(m)) {
        return;
    }
    if (m->type->ops->abort_unmount) {
        m->type->ops->abort_unmount(m);
    }
}

/**
 * `target`, a path from the calling process's root, as the path from the
 * root of the mount table that a mount records, into `out` of
 * VFS_COVERED_PATH_MAX bytes: the root's own path goes in front of it, so
 * the answer names a place at or below the caller's root. A root whose path
 * is "/", the root of the mount table's or of a mount namespace's copy of
 * it, adds nothing. The root is held while its path is rebuilt, since a
 * thread that shares it may chroot meanwhile. Returns 0; -EBUSY for a root
 * on a mount being unmounted; the error `vfs_node_path` gives; or
 * -ENAMETOOLONG for a path longer than a recorded one can be.
 */
static int unmount_target(const char *target, char *out)
{
    uint32_t tl = (uint32_t)k_strlen(target);
    struct vfs_ref root;
    uint32_t rl = 0;
    int rc;

    if (current_proc && current_proc->fs->root_mnt) {
        rc = vfs_root_take(&root);
        if (rc != 0) {
            return rc;
        }
        rc = node_path_checked(root.mnt, root.node, out, VFS_COVERED_PATH_MAX);
        vfs_ref_release(&root);
        if (rc != 0) {
            return rc;
        }
        rl = (uint32_t)k_strlen(out);
        if (tl == 1) {
            return 0;
        }
        rl = rl == 1 ? 0 : rl;
    }
    if (rl + tl + 1 > VFS_COVERED_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    k_memcpy(out + rl, target, tl + 1);
    return 0;
}

/**
 * The mount `target` names by its recorded path, for an unmount whose walk
 * met a removed device on the way: the one active mount the caller's mount
 * namespace sees with that path that has an ancestor whose device has gone.
 * 0 with it in `*out` and the tree lock held, or the walk's -EIO when there is
 * none or more than one. The copies other namespaces have of the mount record
 * the same path, and are theirs to unmount.
 *
 * Without it, a child mount's reference on a parent whose device has gone
 * could never be dropped, since no lookup on the missing medium is possible.
 * The caller names the target from its own root, and the name is put in the
 * mount table's terms before it is compared (`unmount_target`), so only a
 * mount at or below that root can match; a recorded path has no `.` or
 * `..`, so a target that climbs matches none. A mount whose ancestors are
 * all present is found only by the walk.
 */
static int unmount_below_gone(const char *target, struct vfs_mount **out)
{
    char *want = kmalloc(VFS_COVERED_PATH_MAX);
    struct vfs_mount *found = NULL;
    struct vfs_mount *m;
    struct vfs_mount *parent;
    int i, many = 0;

    if (!want || unmount_target(target, want) != 0) {
        kfree(want);
        return -EIO;
    }
    vfs_tree_lock();
    for (i = VFS_PERMANENT; i < mount_slots; i++) {
        m = mounts[i];
        if (!m || m->state != VFS_ACTIVE || !vfs_mount_seen(m) || !streq(m->covered_path, want)) {
            continue;
        }
        for (parent = m->parent; parent; parent = parent->parent) {
            if (vfs_mount_gone(parent)) {
                many |= found != NULL;
                found = m;
                break;
            }
        }
    }
    kfree(want);
    if (many || !found) {
        vfs_tree_unlock();
        return -EIO;
    }
    *out = found;
    return 0;
}

/**
 * The mount an unmount's walk found at `tref`, in `*out`: 0, -ENOTDIR for a
 * target that named a directory by its end, `dir`, and reached anything
 * else, or -EINVAL for a node that is no mount's root and for a mount the
 * caller's user namespace was given and may not take off (`locked`). The
 * reference is released.
 *
 * A mount's root is a directory, so a target that reached one needs no
 * attribute read, which is EIO on a mount whose device has gone. The caller
 * checks the walk's stamp, or by its number `*seq` that the table still has the
 * mount, after this and before it reads `*out`.
 */
static int unmount_found(struct vfs_ref *tref, int dir, struct vfs_mount **out, uint32_t *seq)
{
    struct vfs_stat st;
    int rc = 0;

    if (dir && tref->node != tref->mnt->root) {
        rc = vfs_getattr_any(tref->mnt, tref->node, &st);
        if (rc == 0 && !VFS_IS_DIR(st.mode)) {
            rc = -ENOTDIR;
        }
    }
    if (rc == 0 &&
        (tref->node != tref->mnt->root || !vfs_mount_seen(tref->mnt) || tref->mnt->locked)) {
        rc = -EINVAL;
    }
    *out = tref->mnt;
    *seq = tref->mnt->seq;
    vfs_ref_release(tref);
    return rc;
}

/* An unmount's walks: how they take the target, the working directory the last
 * one began at, a NULL mount for none, the copy a descriptor target keeps, how
 * often they lost to a change, and whether that took the big lock
 * (`walk_lost`). */
struct umount_walk {
    int how;
    struct vfs_ref cwd;
    struct fd_kept *kept;
    int lost, big;
};

/** Begin the walks of an unmount that takes its target as `how` says. */
static void umount_walk_begin(struct umount_walk *uw, int how)
{
    uw->how = how;
    uw->cwd.mnt = NULL;
    uw->cwd.node = NULL;
    uw->kept = NULL;
    uw->lost = 0;
    uw->big = 0;
}

/** Give back what the last walk of an unmount keeps. May sleep. */
static void umount_walk_drop(struct umount_walk *uw)
{
    vfs_ref_release(&uw->cwd);
    fd_unkeep(uw->kept);
    uw->kept = NULL;
}

/** End the walks of an unmount, which holds no lock of theirs any more. */
static void umount_walk_end(struct umount_walk *uw)
{
    umount_walk_drop(uw);
    node_unlock(uw->big);
}

/**
 * Walk to the mount that an unmount's `target` names, from the working
 * directory in `uw`, if any, or from where any path starts: 0 with the mount in
 * `*out` and the tree lock held; 1 when what a path names changed while the
 * checks slept, with what the walk kept given back, for the caller to walk
 * again; or an errno. The lock is held for a 0 alone.
 *
 * A target that named a directory by its end is checked by the walk that finds
 * the mount, before the EINVAL of a name that is no mount point, as on Linux.
 * The node checked is the node unmounted, so a symbolic link replaced between
 * two walks cannot change the answer. A target found by its recorded path
 * below a removed device is a mount's root, a directory.
 */
static int umount_walk(struct umount_walk *uw, const char *target, struct vfs_mount **out)
{
    const struct vfs_ref *start = uw->cwd.mnt ? &uw->cwd : NULL;
    int flags = WALK_UNMOUNT | VFS_WALK_MOUNT | VFS_WALK_COVER |
                (uw->how & VFS_UMOUNT_NOFOLLOW ? VFS_WALK_NOFOLLOW : 0);
    struct vfs_stamp st;
    struct vfs_ref tref;
    struct fd_walk fw;
    uint32_t seq;
    int rc;

    fw.path = NULL;
    rc = resolve_fd_path(start, target, flags, &tref, NULL, &fw);
    uw->kept = fw.kept;
    if (rc < 0) {
        return rc == -EIO ? unmount_below_gone(target, out) : rc;
    }
    vfs_stamp_get(&st);
    rc = unmount_found(&tref, uw->how & VFS_UMOUNT_DIR, out, &seq);
    if (rc != 0) {
        return rc;
    }
    vfs_tree_lock();
    if (vfs_mount_index(*out) >= 0 && (*out)->seq == seq ? mount_still(&st, *out)
                                                         : vfs_stamp_still(&st)) {
        return 0;
    }
    vfs_tree_unlock();
    umount_walk_drop(uw);
    walk_lost(&uw->lost, &uw->big);
    return 1;
}

/** Have the type of `m`, which a forced unmount is to take, end its requests in
 * flight (`vfs_umount_begin`), which may sleep: the tree lock, held at the call
 * and at the return, is let go of, and an operation on the mount keeps it. 0,
 * or -EBUSY for a mount that another unmount took meanwhile. */
static int umount_force(struct vfs_mount *m)
{
    int big;

    if (!m->type->ops->umount_begin) {
        return 0;
    }
    if (vfs_enter(m) != 0) {
        return -EBUSY;
    }
    vfs_tree_unlock();
    big = !bkl_held();
    if (big) {
        bkl_enter();
    }
    vfs_umount_begin(m);
    node_unlock(big);
    vfs_tree_lock();
    vfs_leave(m);
    return m->state != VFS_ACTIVE || !vfs_mount_seen(m) ? -EBUSY : 0;
}

static int unmount_mount(struct vfs_mount *m, uint32_t nr);

/** How many of the references of `m` are those of mounts on it that have left
 * the view (`loose`). They do not keep it, as on Linux no mount counts on its
 * parent and the end of the parent takes them off (`mntput_no_expire`,
 * fs/namespace.c). `*ending` gets one of them that a thread is ending, which
 * needs `m` until it has let go of its place there, or NULL. Under the tree
 * lock, or for a look that decides nothing in a read section of RCU. */
static uint32_t mount_loose(const struct vfs_mount *m, struct vfs_mount **ending)
{
    struct vfs_mount *c = rcu_dereference(struct vfs_mount, m->children);
    uint32_t n = 0;

    *ending = NULL;
    for (; c; c = rcu_dereference(struct vfs_mount, c->sibling)) {
        if (c->loose && c->on_parent) {
            *ending = c->state != VFS_ACTIVE ? c : *ending;
            n++;
        }
    }
    return n;
}

/** Whether something keeps `m`: a reference that is not of a loose mount on it,
 * or one of those that is being ended. Where `mount_loose` says. */
static int mount_kept(const struct vfs_mount *m)
{
    struct vfs_mount *ending;

    return vfs_mount_refs(m) != mount_loose(m, &ending) || ending;
}

/* The number of the last umount2(2) that took a mount from view (`taken_by`).
 * Under the tree lock. */
static uint32_t unmount_number;

/** Note that the unmount `nr` takes the mount `m` from view, and so answers for
 * its volume, unless another takes a mount of it later. A file system on no
 * device is not noted. In the hold of the tree lock that takes `m`, since an
 * unmount that began earlier may take its mount later, after a drain. */
static void volume_note(struct vfs_mount *m, uint32_t nr)
{
    struct vfs_mount *base = mount_base(m);

    if (base->dev) {
        base->taken_by = nr;
    }
}

/** The mount whose end that of `m` waits for: `m` itself, when it is out of
 * every view and is being ended or nothing but the operations on it and `binds`
 * binds keep it; a mount on it that a thread is ending, but for one that may
 * wait for a server that is gone; or NULL when something else keeps it. Under
 * the tree lock. */
static struct vfs_mount *mount_last(struct vfs_mount *m, uint32_t binds)
{
    struct vfs_mount *ending;
    uint32_t loose = mount_loose(m, &ending);

    if (!vfs_mount_unseen(m) || mount_permanent(m)) {
        return NULL;
    }
    if (m->state == VFS_UNMOUNTING) {
        return m;
    }
    if (m->state != VFS_ACTIVE || vfs_mount_refs(m) != binds + loose) {
        return NULL;
    }
    return !ending ? m : ending->type->ops->umount_begin ? NULL : ending;
}

/** The mount whose end the volume of `base` waits for: `base`, a bind of it
 * that is going as well, or a mount on one of them (`mount_last`); or NULL when
 * something keeps the volume, a mount in some view, a file, a directory or a
 * context of fspick(2). Under the tree lock. */
static struct vfs_mount *volume_last(struct vfs_mount *base)
{
    struct vfs_mount *going = NULL;
    uint32_t binds = 0;
    int i;

    for (i = VFS_PERMANENT; i < mount_slots; i++) {
        if (mounts[i] && mounts[i]->bind_of == base) {
            going = mount_last(mounts[i], 0);
            if (!going) {
                return NULL;
            }
            binds++;
        }
    }
    return !binds ? mount_last(base, 0) : mount_last(base, binds) ? going : NULL;
}

/** The mount whose end the unmount `nr` waits for next (`volume_last`), or NULL
 * when each volume it answers for has ended or is kept. Under the tree lock. */
static struct vfs_mount *volume_going(uint32_t nr)
{
    struct vfs_mount *going = NULL;
    int i;

    for (i = VFS_PERMANENT; i < mount_slots && !going; i++) {
        if (mounts[i] && mounts[i]->taken_by == nr) {
            going = volume_last(mounts[i]);
        }
    }
    return going;
}

/** The wait condition for the end of an unmount that another thread carries
 * out: the mount of the `struct drain_wait` at `arg` has left its slot, or is
 * active again. */
static int unmount_over(void *arg)
{
    const struct drain_wait *w = arg;
    int over;

    rcu_read_lock();
    over = mount_slot(w->slot) != w->on || *(const volatile int *)&w->on->state != VFS_UNMOUNTING;
    rcu_read_unlock();
    return over;
}

/** Wait for the end of `m` when another thread carries it out, and otherwise
 * for the operations on it to end, a second at most. 0 when one of a program is
 * there still, and else 1, for the caller to look again. Under the tree lock,
 * which it lets go of meanwhile. */
static int volume_wait(struct vfs_mount *m)
{
    uint32_t *waiters = &drain_waiters[drain_slot(m)];
    struct drain_wait w;

    w.on = m;
    w.slot = vfs_mount_index(m);
    w.end = m->state == VFS_UNMOUNTING ? 0 : kernel_ticks + TICK_HZ;
    mount_count_add(waiters, 1);
    vfs_tree_unlock();
    if (w.end == 0) {
        wq_wait_event_nointr(&unmounts_wq, unmount_over, &w);
    } else {
        current_proc->wakeup_tick = w.end;
        while (!drained(&w)) {
            wq_wait_event_nointr(&drain_wq, drained, &w);
        }
        current_proc->wakeup_tick = 0;
    }
    mount_count_add(waiters, -1);
    vfs_tree_lock();
    return w.end == 0 || kernel_ticks < w.end || mount_slot(w.slot) != w.on || !mount_worked(m);
}

/** Whether the volume of `base` has to wait for a mount on it that a thread is
 * ending and that may wait for a server that is gone (`mount_last`), and no
 * program is at work on it, whose locks a sync would wait for. Not one that has
 * such a server itself. Under the tree lock. */
static int volume_held_up(const struct vfs_mount *base)
{
    struct vfs_mount *ending;
    int i, held = 0;

    if (base->type->ops->umount_begin) {
        return 0;
    }
    for (i = VFS_PERMANENT; i < mount_slots; i++) {
        const struct vfs_mount *m = mounts[i];

        if (!m || vfs_mount_base(m) != base) {
            continue;
        }
        if (mount_worked(m)) {
            return 0;
        }
        (void)mount_loose(m, &ending);
        held |= ending && ending->type->ops->umount_begin;
    }
    return held;
}

/** The next volume of the unmount `nr` that is `volume_held_up`, entered for a
 * sync (`vfs_enter_sync`), or NULL. Its number is taken back, so that each is
 * given once. Under the tree lock. */
static struct vfs_mount *volume_to_write(uint32_t nr)
{
    struct vfs_ending end;
    int i;

    for (i = VFS_PERMANENT; i < mount_slots; i++) {
        struct vfs_mount *base = mounts[i];

        if (base && base->taken_by == nr && volume_held_up(base)) {
            base->taken_by = 0;
            if (vfs_enter_sync(base, &end) == 0) {
                return base;
            }
        }
    }
    return NULL;
}

static void reap_after_walks(void);

/**
 * Return once each volume that the unmount `nr` answers for is on its medium
 * and ended, or something keeps it (`volume_going`).
 *
 * The unmount of a mount that copies show leaves the end of the volume to the
 * reaper, which passes over a mount that the flusher or a sync(2) is on and
 * over one that another thread is ending. Linux writes the volume in the thread
 * that drops the last mount and waits there for the flusher
 * (`generic_shutdown_super`, fs/super.c), so an answer of 0 says that the disk
 * may be taken out. What is left is therefore ended here, and the kernel's own
 * operations on it and the thread that ends it are waited for however long the
 * disk takes. One of a program still there after a second, as a rename that
 * waits for the answer of a server that is gone, is a user, as each path in use
 * is on Linux. A volume that outlasts the call for a server is written before
 * the answer (`volume_to_write`): on Linux it does not wait for the mount on it
 * and has ended by then. The thread that ends the server's mount meanwhile
 * passes over a volume that is being written for longer than a second, so the
 * reaper runs once more after the write. The caller is on no mount, which such
 * a wait would have wait for itself, and holds no lock. Sleeps.
 */
static void volume_settle(uint32_t nr)
{
    struct vfs_mount *m;
    int wrote = 0;

    vfs_tree_lock();
    while ((m = volume_going(nr)) != NULL) {
        if (m->state != VFS_UNMOUNTING && vfs_mount_visits(m) == 0) {
            (void)unmount_mount(m, 0);
            vfs_tree_lock();
        } else if (!volume_wait(m) && mount_base(m)->taken_by == nr) {
            mount_base(m)->taken_by = 0; /* no later unmount has taken it */
        }
    }
    while ((m = volume_to_write(nr)) != NULL) {
        vfs_tree_unlock();
        (void)mount_write(m);
        vfs_leave_own(m);
        wrote = 1;
        vfs_tree_lock();
    }
    vfs_tree_unlock();
    if (wrote) {
        reap_after_walks();
    }
}

int vfs_do_umount(const char *target, int how)
{
    struct umount_walk uw;
    struct vfs_mount *m;
    uint32_t nr = 0;
    int rc;

    umount_walk_begin(&uw, how);
    do {
        rc = umount_walk(&uw, target, &m);
    } while (rc == 1);
    if (rc == 0) {
        nr = ++unmount_number;
        rc = m->state != VFS_ACTIVE || !m->parent ? -EBUSY : 0;
        if (rc == 0 && (how & VFS_UMOUNT_FORCE)) {
            rc = umount_force(m);
        }
        if (rc == 0) {
            rc = unmount_mount(m, nr);
        } else {
            vfs_tree_unlock();
        }
    }
    umount_walk_end(&uw);
    if (rc == 0) {
        vfs_reap_detached();
        volume_settle(nr);
    }
    return rc;
}

/** The mount the calling process's root is on: the root of the mount table
 * for a process chroot has not moved. Under the tree lock, without which the
 * record of a root that another thread changes could not go. */
static struct vfs_mount *root_mount_of_caller(void)
{
    struct vfs_ref root;

    walk_root(&root);
    return root.mnt;
}

/**
 * Whether a lazy unmount of `m` takes `c` from the caller's view: whether
 * `c` is `m` or below it, by the chain of parents, and that chain meets `m`
 * before it meets `root`, the mount of the caller's root. The root and what
 * is below it stay, as after pivot_root they are no longer below the old
 * root that is detached.
 */
static int detached_by(const struct vfs_mount *c, const struct vfs_mount *m,
                       const struct vfs_mount *root)
{
    for (; c; c = c->parent) {
        if (c == root) {
            return 0;
        }
        if (c == m) {
            return 1;
        }
    }
    return 0;
}

/** Mark for a lazy unmount `m` and the mounts below it whose chain of
 * parents meets it before `root`, the mount of the caller's root
 * (`detached_by`). With `old_root`, `m` a namespace's copy of the root that
 * `root` is below, a mount `root` is below leaves its peer group and stays
 * instead, as `pivot_hide` leaves it. The unmount `nr` answers for the volumes
 * of those marked, but for one whose operations may wait for a server that is
 * gone, which a lazy unmount is to be rid of. Under the tree lock. */
static void detach_mark(struct vfs_mount *m, const struct vfs_mount *root, int old_root,
                        uint32_t nr)
{
    int i;

    for (i = 0; i < mount_slots; i++) {
        struct vfs_mount *c = mounts[i];

        if (!c || c->state != VFS_ACTIVE || !vfs_mount_seen(c) || !detached_by(c, m, root)) {
            continue;
        }
        if (old_root && vfs_mount_within(root, c)) {
            vfs_mount_leave(c, 0);
        } else {
            vfs_umount_mark(c);
            if (!c->type->ops->umount_begin) {
                volume_note(c, nr);
            }
        }
    }
}

/** Whether `path` is that of a working directory outside the caller's root,
 * with the two slashes it begins with (`cwd_outside`), and the caller's own. */
static int names_outside_cwd(const char *path)
{
    struct fs_struct *fs = current_proc ? current_proc->fs : NULL;
    uint32_t flags;
    int same;

    if (!fs || path[0] != '/' || path[1] != '/') {
        return 0;
    }
    flags = spin_lock_irqsave(&fs->lock);
    same = fs->cwd_mnt && streq(path + (path[2] == '/'), fs_cwd(fs));
    spin_unlock_irqrestore(&fs->lock, flags);
    return same;
}

/** `umount_walk` for a lazy unmount, whose `target` may be the caller's working
 * directory outside its root: the walk then starts there. */
static int detach_walk(struct umount_walk *uw, const char *target, struct vfs_mount **out)
{
    if (!names_outside_cwd(target)) {
        return umount_walk(uw, target, out);
    }
    if (own_dir_take(&uw->cwd, own_cwd) != 0) {
        uw->cwd.mnt = NULL;
    }
    return uw->cwd.mnt && vfs_mount_seen(uw->cwd.mnt) ? umount_walk(uw, ".", out) : -EINVAL;
}

/** Take the mount `m` and what is below it from the caller's view, and their
 * copies where the unmount is passed on from theirs, in one change of what
 * paths name. 0, or an errno with nothing changed. Under the tree lock, which
 * a forced unmount lets go of meanwhile.
 *
 * A target with no parent, a namespace's copy of the root, is taken only
 * when the caller's root is below it, as pivot_root(".", ".") leaves it in
 * a new namespace, where runc lets go of it: the mounts the caller's root is
 * below leave their peer groups and stay, as `pivot_hide` leaves them, and
 * the rest are detached. The number of the unmount goes to `*nr`, and the
 * places to let go of to `*off` (`vfs_places_put`). */
static int detach_locked(struct vfs_mount *m, int how, uint32_t *nr, struct vfs_mount **off)
{
    struct vfs_mount *root;
    int rc = m->state != VFS_ACTIVE ? -EBUSY : 0;

    if (rc == 0 && (how & VFS_UMOUNT_FORCE)) {
        rc = umount_force(m);
    }
    if (rc != 0) {
        return rc;
    }
    root = root_mount_of_caller();
    if (!m->parent && (m == root || !vfs_mount_within(root, m))) {
        return -EINVAL;
    }
    klog(KLOG_INFO, "vfs", "detached: %s", log_path(m->covered_path));
    *nr = ++unmount_number;
    detach_mark(m, root, !m->parent, *nr);
    *off = vfs_umount_take();
    return 0;
}

/** Resolve a lazy unmount's target and detach its mount tree. See vfs.h. */
int vfs_do_detach(const char *target, int how)
{
    struct umount_walk uw;
    struct vfs_mount *m, *off = NULL;
    uint32_t nr = 0;
    int rc;

    umount_walk_begin(&uw, how);
    do {
        rc = detach_walk(&uw, target, &m);
    } while (rc == 1);
    if (rc == 0) {
        rc = detach_locked(m, how, &nr, &off);
        vfs_tree_unlock();
        vfs_places_put(off);
    }
    umount_walk_end(&uw);
    if (rc == 0) {
        reap_after_walks();
        volume_settle(nr);
    }
    return rc;
}

/** Whether no live namespace sees the mount `m` and nothing keeps it, so
 * that it goes once the operations on it have ended. Under the tree lock, or
 * for a look that decides nothing in a read section of RCU. */
static int detached_free(const struct vfs_mount *m)
{
    return m->state == VFS_ACTIVE && vfs_mount_unseen(m) && !mount_permanent(m) && !mount_kept(m);
}

/**
 * Unmount each mount that is `detached_free` and has no operation in
 * progress, until a pass unmounts nothing more. Returns whether the last
 * pass left one for its operations that no lazy unmount has waited a second
 * for (`reap_waiting`).
 *
 * Each candidate's view is read again as the loop reaches it, since an
 * unmount lets go of the tree lock: meanwhile a namespace can be made and a
 * mount made in it. `unmount_mount` sets VFS_UNMOUNTING in the hold of the
 * test, so that of two reapers one takes the mount; a namespace made after that
 * copies its parent's view, from which the mount is hidden, so nothing comes to
 * see it.
 */
static int reap_pass(void)
{
    int i, left, progress = 1;

    do {
        progress = 0;
        left = 0;
        vfs_tree_lock();
        for (i = VFS_PERMANENT; i < mount_slots; i++) {
            struct vfs_mount *m = mounts[i];

            if (!m || !detached_free(m)) {
                continue;
            }
            if (vfs_mount_visits(m) != 0) {
                left |= !m->outwaited;
                continue;
            }
            progress |= unmount_mount(m, 0) == 0;
            vfs_tree_lock();
        }
        vfs_tree_unlock();
    } while (progress);
    return left;
}

/** Reap the detached mounts, once the operations on them have ended
 * (`reap_after_walks`), since the name cache may be putting an old entry of a
 * mount as its last reference goes (`take_to_put` in dcache.c). See vfs.h. */
void vfs_reap_detached(void)
{
    reap_after_walks();
}

/** The wait condition of `reap_waiting`: the tick at `arg` has come, or
 * each mount that is `detached_free` and not outwaited has no operation in
 * progress. It reads the table in a read section of RCU, and the next pass
 * judges each mount again under the lock. */
static int walks_ended(void *arg)
{
    int i, n, busy = 0;

    if (kernel_ticks >= *(const uint64_t *)arg) {
        return 1;
    }
    rcu_read_lock();
    n = vfs_mount_slots();
    for (i = VFS_PERMANENT; i < n && !busy; i++) {
        const struct vfs_mount *m = mount_slot(i);

        busy = m && !m->outwaited && detached_free(m) && vfs_mount_visits(m) != 0;
    }
    rcu_read_unlock();
    return !busy;
}

/**
 * Reap the detached mounts, those a walk was on when they were detached once
 * it has left, since the leave, which may run anywhere, reaps nothing: a
 * mount left so would keep its device and the directory it covers until the
 * next change of the mounts. An operation still on its mount after a second,
 * as one that waits for a server that is gone, is waited for no more, by
 * this caller or another, and its mount is reaped by a later pass. The caller
 * is on no mount and does not hold the tree lock. Sleeps.
 */
static void reap_waiting(void)
{
    uint64_t end = kernel_ticks + TICK_HZ;
    int i;

    mount_count_add(&drain_waiters[0], 1);
    while (reap_pass()) {
        if (kernel_ticks >= end) {
            vfs_tree_lock();
            for (i = VFS_PERMANENT; i < mount_slots; i++) {
                if (mounts[i] && detached_free(mounts[i])) {
                    mounts[i]->outwaited = 1;
                }
            }
            vfs_tree_unlock();
        }
        current_proc->wakeup_tick = end;
        wq_wait_event_nointr(&drain_wq, walks_ended, &end);
        current_proc->wakeup_tick = 0;
    }
    mount_count_add(&drain_waiters[0], -1);
}

/**
 * `reap_waiting`, at once for a thread that is on no mount. One that is on a
 * mount, as a walk that drops a detached mount's last reference is, would wait
 * for its own operation, or two such threads for each other's: it leaves the
 * reaping to the end of its system call (`vfs_walk_keeps_end`), as Linux's
 * `mntput_no_expire` leaves a mount's cleanup to the task's return to user mode
 * (`task_work_add`, fs/namespace.c), and a kernel thread, which has no such
 * end, reaps what nobody is on. A big lock that the caller has is let go of
 * meanwhile, since the end of a mount takes what it needs by itself. The caller
 * does not hold the tree lock. May sleep.
 */
static void reap_after_walks(void)
{
    int depth = bkl_pause();

    if (!current_proc || current_proc->mount_ops == 0) {
        reap_waiting();
    } else if (proc_is_kthread(current_proc)) {
        (void)reap_pass();
    } else {
        current_proc->mounts_due = 1;
    }
    bkl_resume(depth);
}

/**
 * Drop a hold's or a description's reference on `mnt`, and reap the detached
 * mounts when it was the last on one no live namespace sees.
 *
 * The tree lock is taken only then (`vfs_mount_put`), so that the close of the
 * one file open on a mount asks nobody. Under it `mnt` is read only once the
 * table still has it (`vfs_mount_index`). A record freed and made again at the
 * same address is a live mount, judged on its own fields. The caller does not
 * hold the tree lock. May sleep.
 */
static void mount_put_reap(struct vfs_mount *mnt)
{
    int due;

    if (!vfs_mount_put(mnt)) {
        return;
    }
    vfs_tree_lock();
    due = vfs_mount_index(mnt) >= 0 && detached_free(mnt);
    vfs_tree_unlock();
    if (due) {
        vfs_reap_detached();
    }
}

/**
 * What pivot_root asks of `pv` before the tree is locked, since it may sleep:
 * the place the old root goes to must be a directory, whose path from the root
 * of the mount table goes to `opath`, a page, unless it is the new root itself.
 * 0, -ENOTDIR, or the error of `vfs_getattr` or `vfs_node_path`.
 */
static int pivot_prepare(struct pivot_ask *pv, char *opath)
{
    struct vfs_stat st;
    int rc = vfs_getattr_any(pv->oref.mnt, pv->oref.node, &st);

    if (rc == 0 && !VFS_IS_DIR(st.mode)) {
        rc = -ENOTDIR;
    }
    pv->same = pv->oref.mnt == pv->nref.mnt && pv->oref.node == pv->nref.node;
    pv->opath = opath;
    if (rc == 0 && !pv->same) {
        rc = node_path_checked(pv->oref.mnt, pv->oref.node, opath, VFS_COVERED_PATH_MAX);
    }
    return rc;
}

/**
 * The checks of pivot_root on the mounts of `pv`, in Linux's order, which
 * refuses a change that a shared mount would pass on. The old root's place
 * must be below the new root, and the new root below the caller's root, by
 * the chain of mounts, as Linux's `is_path_reachable` asks; a walk reaches
 * nothing else, but a descriptor opened before a chroot may name a mount
 * beside it. 0, -EINVAL or -EBUSY. Under the tree lock.
 */
static int pivot_check(const struct pivot_ask *pv)
{
    const struct vfs_mount *nmnt = pv->nref.mnt, *omnt = pv->oref.mnt, *rmnt = pv->rref.mnt;

    if (pv->nref.node != nmnt->root || nmnt->type->ops->lookup_rest || mount_permanent(nmnt) ||
        pv->rref.node != rmnt->root || !vfs_mount_seen(nmnt) || !vfs_mount_seen(omnt) ||
        nmnt->locked || omnt->group || (nmnt->parent && nmnt->parent->group) ||
        (rmnt->parent && rmnt->parent->group)) {
        return -EINVAL;
    }
    if (nmnt == rmnt || omnt == rmnt) {
        return -EBUSY;
    }
    if (!vfs_mount_within(omnt, nmnt) || !vfs_mount_within(nmnt, rmnt) ||
        !(pv->same ||
          path_under(pv->opath, nmnt->covered_path, (uint32_t)k_strlen(nmnt->covered_path)))) {
        return -EINVAL;
    }
    return 0;
}

/** Begin the change of `pv` in the walk sequence, when nothing has changed what
 * a path names since its stamp and `pivot_check` lets it: 0; 1 for a change
 * that came between; or the errno, with nothing begun. Under the tree lock. */
static int pivot_begin(const struct pivot_ask *pv)
{
    int rc;

    if (!vfs_stamp_begin(pv->since)) {
        return 1;
    }
    rc = pivot_check(pv);
    if (rc != 0) {
        vfs_seq_end();
    }
    return rc;
}

/**
 * Leave of the old root `rmnt` and the mounts below it only what the new
 * root `to` is below, through which a descriptor opened before still reaches
 * it, and cut that off from what it was passed. The bind made at `put_old`
 * stands for the rest, so the unmounts are passed on to no one. Under the tree
 * lock.
 */
static void pivot_hide(const struct vfs_mount *rmnt, const struct vfs_mount *to)
{
    int i;

    for (i = 0; i < mount_slots; i++) {
        struct vfs_mount *c = mounts[i];

        if (!c || c->state != VFS_ACTIVE || !vfs_mount_seen(c) || !vfs_mount_within(c, rmnt) ||
            vfs_mount_within(c, to)) {
            continue;
        }
        if (vfs_mount_within(to, c)) {
            vfs_mount_leave(c, 0);
        } else {
            vfs_mount_unsee(c);
        }
    }
}

/** Finish the change of the mounts of `pv`, whose old root has its bind where
 * it is to be shown: the originals go, and the new root is the namespace's own.
 * The change stays open in the walk sequence (`vfs_pivot_done`). Under the tree
 * lock. */
static void pivot_finish(const struct pivot_ask *pv)
{
    struct vfs_mount *nmnt = pv->nref.mnt, *rmnt = pv->rref.mnt;
    int i;

    if (!pv->same) {
        pivot_hide(rmnt, nmnt);
    }
    if (rmnt->locked) {
        nmnt->locked = 1;
        rmnt->locked = 0;
    }
    for (i = 0; i < mount_slots; i++) {
        if (mounts[i] && mounts[i]->state != VFS_FREE && vfs_mount_seen(mounts[i])) {
            mounts[i]->ns_root = mounts[i] == nmnt;
        }
    }
    mntns_touch((uint32_t)vfs_mount_ns_id(nmnt));
    klog(KLOG_INFO, "vfs", "pivoted: %s", log_path(nmnt->covered_path));
}

/* What one pivot_root needs while it runs: the change it asks for, the copies
 * its descriptor operands keep, the new root's and then put_old's, the old
 * root's paths and the page of put_old's. */
struct pivot_work {
    struct pivot_ask pv;
    struct fd_kept *kept[2];
    struct bind_paths paths;
    char opath[VFS_COVERED_PATH_MAX];
};

/** The change of the mounts that `w` asks for: with the old root shown at its
 * place by a bind (`bind_refs`), or alone. 0, 1 or an errno as
 * `vfs_pivot_mounts` gives them, with the hold on `oref` given back. */
static int pivot_change(struct pivot_work *w)
{
    struct pivot_ask *pv = &w->pv;
    struct vfs_ref sref = pv->rref, tref = pv->oref;
    int rc = pivot_prepare(pv, w->opath);

    if (rc == 0 && !pv->same) {
        rc = vfs_enter_held(sref.mnt);
        if (rc == 0) {
            vfs_ref_hold(&sref);
            return bind_refs(&sref, &tref, 1, pv, NULL, NULL, &w->paths);
        }
    } else if (rc == 0) {
        vfs_tree_lock();
        rc = pivot_begin(pv);
        if (rc == 0) {
            pivot_finish(pv);
        }
        vfs_tree_unlock();
    }
    vfs_ref_release(&tref);
    return rc;
}

/** vfs_pivot_mounts, with its scratch in `w` and the caller's root in `old`,
 * held. A descriptor naming `put_old` moves on to the last mount stacked over
 * it, as Linux's `lock_mount` does; one naming the new root stays on its own
 * mount. */
static int pivot_mounts(const char *new_root, const char *put_old, const struct vfs_stamp *since,
                        struct vfs_ref *out, const struct pivot_old *old, struct pivot_work *w)
{
    struct pivot_ask *pv = &w->pv;
    int rc = vfs_resolve_fd(new_root, VFS_WALK_MOUNT, &pv->nref, NULL, &w->kept[0]);

    if (rc < 0) {
        return rc;
    }
    rc = vfs_resolve_fd(put_old, VFS_WALK_MOUNT | VFS_WALK_COVER, &pv->oref, NULL, &w->kept[1]);
    if (rc >= 0) {
        pv->rref = old->root;
        pv->since = since;
        rc = pivot_change(w);
    }
    if (rc != 0) {
        vfs_ref_release(&pv->nref);
        return rc;
    }
    *out = pv->nref;
    return 0;
}

int vfs_pivot_mounts(const char *new_root, const char *put_old, struct vfs_ref *out,
                     struct pivot_old *old)
{
    struct pivot_work *w = kzalloc(sizeof(*w));
    struct vfs_stamp since;
    uint64_t seq;
    int rc = w ? 1 : -ENOMEM, lost = 0, big = 0;

    while (rc == 1) {
        vfs_seq_wait(&seq);
        vfs_stamp_init(&since, seq, 1);
        rc = vfs_root_take(&old->root);
        if (rc != 0) {
            break;
        }
        vfs_rename_settle(old->root.mnt);
        rc = node_path_checked(old->root.mnt, old->root.node, old->path, VFS_PATH_MAX);
        if (rc == 0) {
            rc = pivot_mounts(new_root, put_old, &since, out, old, w);
        }
        fd_unkeep(w->kept[1]);
        fd_unkeep(w->kept[0]);
        w->kept[0] = w->kept[1] = NULL;
        if (rc != 0) {
            vfs_ref_release(&old->root);
        }
        if (rc == 1) {
            rc = walk_again(&w->paths.making, &lost, &big);
        }
    }
    node_unlock(big);
    kfree(w);
    return rc;
}

int vfs_pivot_at(const struct pivot_old *old, const struct vfs_ref *at)
{
    const struct vfs_mount *top = vfs_root_mount();

    return at->mnt ? at->mnt == old->root.mnt && at->node == old->root.node
                   : top == old->root.mnt && top->root == old->root.node;
}

void vfs_pivot_done(struct pivot_old *old)
{
    vfs_seq_end();
    vfs_ref_release(&old->root);
    vfs_reap_detached();
}

/**
 * The end of a bind's unmount, after its operations drained and nothing
 * holds it: its root and covered node are put back and its parent, if any,
 * and base let go; the file system it showed is not written, since its base
 * still shows it. The root goes with no lock held, since the last reference to
 * a namespace unmounts what the namespace had. A namespace's copy of its root
 * has no parent. The log has a record of it only when its opens and releases
 * differ: a bind is made, moved and unmounted with no record, as on Linux,
 * since a sandbox of Nix makes one for each path its build depends on, over a
 * thousand. The nodes of KRFFS are let go of under the big lock, which the
 * type counts them under.
 */
static void unmount_bind(struct vfs_mount *m)
{
    uint32_t opens, releases;
    int big = type_moves(m->type) && !bkl_held();

    if (big) {
        bkl_enter();
    }
    node_put(m, m->root);
    bind_let_go(m);
    node_unlock(big);
    opens = lines_sum(m, offsetof(struct vfs_visits, opens));
    releases = lines_sum(m, offsetof(struct vfs_visits, releases));
    if (opens != releases) {
        klog(KLOG_INFO, "vfs", "unmounted %s: %d opens, %d releases", log_path(m->covered_path),
             (int)opens, (int)releases);
    }
    mount_remove(m);
}

/**
 * The writes of the unmount of `m`, whose device has not gone, under its
 * namespace lock: the type's `sync`, then, unless it failed or the device's
 * earlier write did (BLOCK_WRITE_FAILED), the type's `prepare_unmount` and
 * the cache's writeback of the device, and the device's flush in any case,
 * since a disk's own write cache reaches the medium only at a flush. A
 * writeback or a flush that fails after the preparation has the type put
 * the preparation back (`unmount_abandoned`). 0, or the first failure's
 * -errno, with `*what` naming its step.
 */
static int unmount_write(struct vfs_mount *m, const char **what)
{
    block_device_t *dev = m->dev;
    int rc = 0, prepared = 0;

    *what = "sync";
    if (m->type->ops->sync) {
        rc = m->type->ops->sync(m);
    }
    if (rc == 0 && dev && (dev->flags & BLOCK_WRITE_FAILED)) {
        rc = -EIO;
        *what = "earlier write";
    }
    if (rc == 0 && m->type->ops->prepare_unmount) {
        rc = m->type->ops->prepare_unmount(m);
        *what = "preparation";
        prepared = rc == 0;
    }
    if (rc == 0 && dev) {
        rc = bcache_sync(dev);
        *what = "writeback";
    }
    if (dev) {
        int flushed = bcache_flush(dev);

        if (rc == 0 && flushed != 0) {
            rc = flushed;
            *what = "flush";
        }
    }
    if (rc != 0 && prepared) {
        unmount_abandoned(m);
    }
    return rc;
}

/** Take `m`, an unmount of which nothing refuses, from view, and with a number
 * `nr` the mounts that go with it, for whose volume the unmount `nr` answers
 * then. Returns the places to let go of (`vfs_places_put`). Under the tree
 * lock. */
static struct vfs_mount *unmount_hide(struct vfs_mount *m, uint32_t nr)
{
    if (nr) {
        volume_note(m, nr);
        vfs_umount_mark(m);
        return vfs_umount_take();
    }
    if (!vfs_mount_unseen(m)) {
        vfs_mount_unsee(m);
    }
    return NULL;
}

/** A mount that an operation is on, of `m`, whose unmount has begun, and with
 * `spread` of the copies that go with it; or NULL, and then nobody enters any
 * of them until the caller opens them again. An operation may enter `m` while
 * `draining` is set (`enter_draining`), so that word is taken back in one
 * atomic step before the visits are read. Under the tree lock. */
static struct vfs_mount *unmount_shut(struct vfs_mount *m, int spread)
{
    struct vfs_mount *on;

    arch_atomic_xchg((volatile unsigned int *)(void *)&m->draining, 0);
    on = spread ? vfs_copies_shut(m) : NULL;
    return vfs_mount_visits(m) != 0 ? m : on;
}

/**
 * Have the operations on `m`, whose unmount has begun, leave it, and with
 * `spread` those on the copies that go with it, and return whether something
 * uses one of them then (`vfs_umount_busy`). Nobody enters them between that
 * answer and `vfs_copies_open`, which is left to the caller. The wait lets go
 * of the tree lock, held at the call and at the return.
 *
 * The kernel's own operations are waited for however long the disk takes. One
 * of a program that is there still after two seconds, as a rename that waits
 * for the answer of a server that is gone, is a user, as each path in use is on
 * Linux (`propagate_mount_busy`, fs/pnode.c).
 */
static int unmount_drained(struct vfs_mount *m, int spread)
{
    uint64_t limit = kernel_ticks + 2 * TICK_HZ;
    struct drain_wait w;

    while ((w.on = unmount_shut(m, spread)) != NULL) {
        uint32_t *waiters = &drain_waiters[drain_slot(w.on)];

        if (kernel_ticks >= limit) {
            if (mount_worked(w.on)) {
                return 1;
            }
            limit = kernel_ticks + TICK_HZ;
        }
        w.slot = vfs_mount_index(w.on);
        w.end = limit;
        vfs_copies_open();
        mount_count_add(waiters, 1);
        arch_atomic_xchg((volatile unsigned int *)(void *)&m->draining, 1);
        vfs_tree_unlock();
        wq_wake_all(&unmounts_wq); /* who was refused meanwhile may enter */
        current_proc->wakeup_tick = w.end;
        while (!drained(&w)) {
            wq_wait_event_nointr(&drain_wq, drained, &w);
        }
        current_proc->wakeup_tick = 0;
        vfs_tree_lock();
        mount_count_add(waiters, -1);
    }
    return vfs_umount_busy(m, spread);
}

/** The end of the unmount of `m`, no bind, after its operations drained and
 * nothing holds it: its file system is written out and ends, as
 * `unmount_mount` says. Under the big lock but for the types of
 * `type_unlocked`, which have no device; the pages in memory of the files of
 * one that is not all in memory go under it. */
static void unmount_whole(struct vfs_mount *m)
{
    const char *what = "sync";
    block_device_t *dev = m->dev;
    int rc, claim = m->claim, dropped = 0, big;

    if (!type_in_memory(m->type)) {
        /* The pages in memory of its files are written, or dropped. */
        big = !bkl_held();
        if (big) {
            bkl_enter();
        }
        filemap_unmount(m);
        node_unlock(big);
    }
    dcache_forget_mount(m);
    vfs_ns_lock(m);
    rc = vfs_mount_gone(m) ? 0 : unmount_write(m, &what);
    if (dev) {
        dropped = bcache_drop(dev);
    }
    if (rc != 0) {
        klog(KLOG_WARN, "vfs", "unmount: %s: %s failed (%d): %d dirty buffers dropped",
             log_path(m->covered_path), what, rc, dropped);
    } else if (dropped > 0) {
        klog(KLOG_WARN, "vfs", "unmount: %s: %d dirty buffers dropped", log_path(m->covered_path),
             dropped);
    }
    klog(KLOG_INFO, "vfs", "unmounted %s: %d opens, %d releases", log_path(m->covered_path),
         (int)lines_sum(m, offsetof(struct vfs_visits, opens)),
         (int)lines_sum(m, offsetof(struct vfs_visits, releases)));
    if (m->type->ops->put) {
        m->type->ops->put(m, m->root);
    }
    inotify_unmount(m);
    filecache_forget_mount(m);
    if (m->type->ops->unmount) {
        m->type->ops->unmount(m);
    }
    vfs_ns_unlock(m);
    devfs_release_claim(claim);
    m->dev = NULL;
    if (dev) {
        loop_unmounted(dev); /* its file's disk is free with the slot */
    }
    mount_remove(m);
}

/**
 * Unmount the active mount `m`, as `vfs_do_umount` describes, and for the
 * umount2(2) of the number `nr` take the mounts at its place on the mounts that
 * receive from its parent from view too; the reaper's `nr` is 0. Returns 0, or
 * -EBUSY for a mount something uses, which stays. The mounts still on `m` that
 * have left the view, held by a file or a directory, do not keep it: its end
 * takes them off. The caller found `m` in the hold of the tree lock it calls
 * this with, and this gives the lock back; the caller reaps the detached mounts
 * after a 0.
 *
 * A mount whose file system a bind still shows leaves the view and stays in
 * the table, since the binds have the file system through it, as a Linux
 * superblock lives while any mount of it does; the last bind's end lets the
 * reaper at it. A permanent mount stays there too, and does not wait for the
 * operations in progress on it, since nothing is torn down. Any other waits,
 * also when a user came after the look that found none, and for the operations
 * on the copies that go with it, so that the answer 0 says that nobody uses the
 * mount or one of those.
 *
 * A device that has gone takes nothing, so the sync, the preparation, the
 * writeback and the flush are skipped for it: each would fail, and an
 * unmount that failed on a stick that is no longer there would keep the
 * mount for good. Past the count of holds the unmount always completes, as
 * Linux's `generic_shutdown_super` ignores what `sync_filesystem` returns
 * and goes on to `put_super` (fs/super.c:618 and 638): a mount kept for a
 * write that keeps failing could never be unmounted. Once the type's sync
 * has failed, or on a device whose earlier write failed
 * (BLOCK_WRITE_FAILED), nothing more is asked of the device but its flush:
 * the preparation, which would mark the volume clean, and the writeback,
 * which would write blocks whose dependencies may not have landed, are
 * skipped. A writeback or a flush that fails after the preparation has the
 * type put back what the preparation wrote (`unmount_abandoned`), so the
 * volume stays marked in use. The cache then drops the device's buffers,
 * dirty and held ones too (`bcache_drop`), and one line logs a failure and
 * what was given up.
 */
static int unmount_mount(struct vfs_mount *m, uint32_t nr)
{
    int spread = nr != 0, busy = vfs_umount_busy(m, spread), stays, big;
    struct vfs_mount *off = NULL;

    if (busy || mount_permanent(m)) {
        if (!busy) {
            off = unmount_hide(m, nr);
        }
        vfs_tree_unlock();
        vfs_places_put(off);
        return busy ? -EBUSY : 0;
    }
    m->drain_since = (uint32_t)kernel_ticks;
    m->draining = 1;
    mount_state_set(m, VFS_UNMOUNTING);
    unmounts_draining++;
    busy = unmount_drained(m, spread);
    if (!busy) {
        off = unmount_hide(m, nr);
    }
    stays = busy || mount_kept(m);
    if (stays) {
        mount_state_set(m, VFS_ACTIVE);
    } else if (m->children) {
        vfs_seq_begin();
        while (m->children) {
            off = vfs_mount_off(m->children, off);
        }
        vfs_seq_end();
    }
    vfs_copies_open();
    unmounts_draining--;
    vfs_tree_unlock();
    wq_wake_all(&unmounts_wq);
    vfs_places_put(off);
    if (stays) {
        return busy ? -EBUSY : 0;
    }
    if (m->bind_of) {
        unmount_bind(m);
        return 0;
    }
    big = mount_big(m->type);
    unmount_whole(m);
    node_unlock(big);
    return 0;
}

/* The working directory's and the root's holds. */

/**
 * Let go of a working directory's or a root's hold on `node` of `mnt`: the
 * put, which may sleep, and then the mount's count, which keeps the mount
 * until the put is done. A NULL `mnt` holds nothing.
 */
static void hold_release(struct vfs_mount *mnt, void *node)
{
    if (mnt) {
        node_put(mnt, node);
        mount_put_reap(mnt);
    }
}

/** The bytes of `s` with its end, or 0 for NULL. */
static uint32_t text_size(const char *s)
{
    return s ? (uint32_t)k_strlen(s) + 1 : 0;
}

/** Exchange the directory `*mnt`, `*node` of a `fs_struct` for `*ref`. The
 * caller holds the record's lock. */
static void dir_exchange(struct vfs_mount **mnt, void **node, struct vfs_ref *ref)
{
    struct vfs_ref was;

    was.mnt = *mnt;
    was.node = *node;
    *mnt = ref->mnt;
    *node = ref->node;
    *ref = was;
}

/** Hold the directory `r` for a `fs_struct`, as `hold_release` lets go of it:
 * the node, and the mount's count. */
static void dir_hold(const struct vfs_ref *r)
{
    if (r->mnt) {
        node_hold(r->mnt, r->node);
        vfs_mount_get(r->mnt);
    }
}

/** The directory `r`, or for NULL and for the root of the mount table, which a
 * record keeps as no root of its own, none. */
static struct vfs_ref dir_kept(const struct vfs_ref *r, int root)
{
    struct vfs_ref dir = {NULL, NULL};

    if (r && r->mnt && !(root && r->mnt == vfs_root_mount() && r->node == r->mnt->root)) {
        dir = *r;
    }
    return dir;
}

/**
 * KRFFS, the boot root and a mounted volume, has no `hold`: the record takes
 * only the mount's count, and keeps the node for `rmdir`, which answers EBUSY
 * for a directory that is a working directory. The store is a change of the
 * walk sequence and of the record's count, so that a walk that began before it
 * goes again, but none without the big lock of a process with other
 * directories. A stamp of the one sequence is asked twice: where the change
 * begins, which counts the walks that lose (`vfs_stamp_begin_as`), and under
 * the lock.
 */
int vfs_dirs_store(struct fs_struct *fs, const struct vfs_dirs_new *to, const struct vfs_stamp *st)
{
    struct vfs_ref cwd = dir_kept(to->cwd, 0), root = dir_kept(to->root, 1);
    uint32_t len = text_size(to->path), flags;
    const char *name = to->root_name, *was;
    char *text = NULL, *old;
    int rc = len > VFS_PATH_MAX ? -ENAMETOOLONG : 0;

    if (rc == 0 && len > sizeof(fs->cwd)) {
        text = kmalloc(len);
        rc = text ? 0 : -ENOMEM;
    }
    if (rc != 0) {
        vfs_text_free(name);
        return rc;
    }
    if (text) {
        k_memcpy(text, to->path, len);
    }
    dir_hold(&cwd);
    dir_hold(&root);
    if (!st || st->path) {
        vfs_seq_begin_as(WALK_COUNTED);
    } else if (!vfs_stamp_begin_as(st, WALK_COUNTED)) {
        rc = -EAGAIN;
        goto out;
    }
    flags = spin_lock_irqsave(&fs->lock);
    if ((st && !vfs_stamp_holds(st)) || (to->since && fs->dirs.moves != *to->since)) {
        rc = -EAGAIN;
    } else {
        walk_count_begin(&fs->dirs);
        if (to->path) {
            if (!text) {
                k_memcpy(fs->cwd, to->path, len);
            }
            old = fs->cwd_long;
            fs->cwd_long = text;
            text = old;
        }
        if (to->cwd) {
            dir_exchange(&fs->cwd_mnt, &fs->cwd_node, &cwd);
        }
        if (to->root) {
            dir_exchange(&fs->root_mnt, &fs->root_node, &root);
            if (name || !root.mnt || !fs->root_mnt || root.node != fs->root_node ||
                mount_base(root.mnt) != mount_base(fs->root_mnt)) {
                was = fs->root_name;
                fs->root_name = name;
                name = was;
            }
        }
        walk_count_end(&fs->dirs);
    }
    spin_unlock_irqrestore(&fs->lock, flags);
    vfs_seq_end_as(WALK_COUNTED);
out:
    kfree(text);
    vfs_text_free(name);
    hold_release(cwd.mnt, cwd.node);
    hold_release(root.mnt, root.node);
    return rc;
}

/** Whether the directory of `mnt` in a `fs_struct` is copied under the big
 * lock alone: KRFFS counts no holds, and its `rmdir` asks the records under
 * that lock. */
static int dir_big(const struct vfs_mount *mnt)
{
    return mnt != NULL && nodes_big(mnt);
}

int vfs_dirs_copy(struct fs_struct *to, struct fs_struct *from)
{
    uint32_t path_room = 0, name_room = 0, path, name, flags;
    struct vfs_text *root_name = NULL;
    struct vfs_ref cwd, root;
    char *text = NULL;
    int rc = 0;

    for (;;) {
        flags = spin_lock_irqsave(&from->lock);
        path = text_size(from->cwd_long);
        name = text_size(from->root_name);
        if (path <= path_room && name <= name_room) {
            break;
        }
        spin_unlock_irqrestore(&from->lock, flags);
        kfree(text);
        kfree(root_name);
        path_room = path;
        name_room = name;
        text = path ? kmalloc(path) : NULL;
        root_name = name ? kmalloc(VFS_TEXT_AT + name) : NULL;
        if ((path && !text) || (name && !root_name)) {
            kfree(text);
            kfree(root_name);
            return -ENOMEM;
        }
    }
    if (!bkl_held() && (dir_big(from->cwd_mnt) || dir_big(from->root_mnt))) {
        rc = -EAGAIN;
    } else {
        cwd.mnt = to->cwd_mnt = from->cwd_mnt;
        cwd.node = to->cwd_node = from->cwd_node;
        root.mnt = to->root_mnt = from->root_mnt;
        root.node = to->root_node = from->root_node;
        vfs_desc_hold(&cwd);
        vfs_desc_hold(&root);
        to->umask = from->umask;
        k_memcpy(to->cwd, from->cwd, sizeof(to->cwd));
        if (path) {
            k_memcpy(text, from->cwd_long, path);
            to->cwd_long = text;
            text = NULL;
        }
        if (name) {
            k_memcpy(root_name->s, from->root_name, name);
            to->root_name = root_name->s;
            root_name = NULL;
        }
    }
    spin_unlock_irqrestore(&from->lock, flags);
    kfree(text);
    kfree(root_name);
    return rc;
}

void vfs_dirs_put(struct fs_struct *fs)
{
    hold_release(fs->cwd_mnt, fs->cwd_node);
    hold_release(fs->root_mnt, fs->root_node);
    vfs_text_free(fs->root_name);
}

int vfs_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    struct vfs_stat st;
    int rc;

    if (vfs_mount_gone(mnt))
        return -EIO;
    if (!mnt->type->ops->xattr)
        return arg->op == VFS_XATTR_LIST ? 0 : -EOPNOTSUPP;
    if (arg->op >= VFS_XATTR_SET) {
        if (mount_rdonly(mnt))
            return -EROFS;
        if (guard_node(mnt, node))
            return -EPERM;
    }
    rc = mnt->type->ops->xattr(mount_base(mnt), node, arg);
    if (rc == 0 && arg->op >= VFS_XATTR_SET && inotify_watches && watched_node(mnt, node, &st) == 0)
        inotify_file(mnt, st.ino, IN_ATTRIB);
    return rc;
}

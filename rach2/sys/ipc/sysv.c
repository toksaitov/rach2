/*
 * sysv.c: System V interprocess communication, as sysv.h and ipc/Readme.md
 * describe it.
 *
 * Each kind has a table of SYSV_SLOTS places. An object's id is its place
 * plus its sequence number times 32768, as Linux builds it, so an id refers
 * to one object and not a later one in the same place. Every object begins
 * with its permissions, `struct sysv_perm`, which the lookup, the
 * permission check and the control calls share. A segment's memory is a
 * file on the tmpfs of memfd_create, which shmat maps shared; a set and a
 * queue are in the heap. A caller that uses an object holds a reference to
 * it, so removing it wakes a sleeper with EIDRM rather than freeing what it
 * waits on.
 *
 * The locks are those of Linux's ipc/util.c: `ids_lock`, a mutex, over what
 * enters and leaves the tables, and a spinlock in each object over all of it
 * that changes. A lookup reads its place under RCU and takes the object's lock
 * alone, so two calls meet only at one object. No copy to or from a user's
 * memory, and no allocation, is made under an object's lock.
 */

#include "../arch/uabi.h"
#include "ipc32.h"
#include "sysv.h"
#include "mqueue.h"

#include "../irq.h"
#include "../rtc.h"
#include "../proc/process.h"
#include "../proc/tgroup.h"
#include "../proc/ns.h"
#include "../proc/mutex.h"
#include "../proc/wait_queue.h"
#include "../mm/mm.h"
#include "../fs/fd.h"
#include "../fs/krffs.h"
#include "../fs/vfs.h"
#include "../fs/tmpfs.h"
#include "../mm/commit.h"
#include "../mm/kheap.h"
#include "../mm/shmem.h"
#include "../mm/usercopy.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/lockdep.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../lib/spinlock.h"
#include "../timer.h"
#include "../syscall.h"
#include "../syscall_internal.h"

/* The flags of every get and control call, and the bit the C library adds
 * to a command to ask for the 64-bit layouts; ipc(2) gives a command
 * without it the old ones (`sysv_rec`). */
#define IPC_PRIVATE 0
#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_NOWAIT  04000
#define IPC_RMID    0
#define IPC_SET     1
#define IPC_STAT    2
#define IPC_INFO    3
#define IPC_64      0x100

#define SYSV_SLOTS 64
#define SYSV_SEQ   32768

/* The limits, Linux's defaults but for the number of objects. SHMMAX is
 * Linux's ULONG_MAX less 16 MiB on each width: 0xFEFFFFFF on i686, and on
 * x86-64 more than a tmpfs file holds, so there a larger segment fails with
 * ENOMEM at the file's own limit, SHMEM_MAX_SIZE. */
#define SHMMAX (~0UL - (1UL << 24))
#define SHMMIN 1u
#define SEMMSL 32000u
#define SEMOPM 500u
#define SEMVMX 32767
#define SEMAEM 32767
#define MSGMAX 8192u
#define MSGMNB 16384u

/* The permissions every object begins with. `lock` is over all of the object
 * that changes, these members among it but for `seq` and `place`, which make
 * the id (`sysv_id`), and `refs`, the table's reference and one of each caller
 * that uses the object (`sysv_put`). `mode` has the nine bits and, for a
 * segment, SHM_DEST once it is removed. `removed` is set when the object
 * leaves its table, and never cleared. `ns` is the IPC namespace it was made
 * in (proc/ns.h), which alone sees it, and `ipc_gone` for a segment its
 * namespace's end left attached. The record is freed a grace period after its
 * last reference (`rcu`), since a lookup takes its lock before it knows
 * whether it is still in the table. */
struct sysv_perm {
    struct spinlock lock;
    int32_t key;
    uint32_t uid, gid, cuid, cgid;
    uint32_t mode;
    uint32_t seq;
    int place;
    volatile unsigned int refs;
    int removed;
    const struct ipcns *ns;
    struct rcu_head rcu;
};

/* The namespace of the segments an IPC namespace's end left attached, which
 * no process is in. */
static struct ipcns ipc_gone;

/* The objects of each kind by place, and each kind's next sequence number.
 * `ids_lock` is held to change them and to choose by key, as Linux holds
 * `ids->rwsem` to write (ipc/util.c); a place is read under it or under RCU. */
static struct mutex ids_lock = {0,
                                -1,
                                0,
                                {0}
#ifdef RACH2_LOCKDEP
                                ,
                                LOCKDEP_MAP_STATIC("sysv_ids")
#endif
};
static struct sysv_perm *tables[3][SYSV_SLOTS];
static uint16_t seqs[3];

/** The current time in seconds since the epoch. */
static int64_t sysv_now(void)
{
    int64_t sec, nsec;

    get_current_time(&sec, &nsec);
    return sec;
}

/** Whether the caller's effective or supplementary groups have `gid`. */
static int sysv_in_group(uint32_t gid)
{
    uint32_t i;

    if (gid == current_proc->cred->egid) {
        return 1;
    }
    for (i = 0; i < current_proc->cred->ngroups; i++) {
        if (current_proc->cred->groups[i] == gid) {
            return 1;
        }
    }
    return 0;
}

/**
 * Whether the caller may use `p`, whose lock it holds, as the low nine bits of
 * `flag` ask, Linux's ipcperms: the owner's or the creator's bits for either
 * user, else the group's for either group, else the others'; a caller holding
 * CAP_IPC_OWNER may always.
 */
static int sysv_may(const struct sysv_perm *p, uint32_t flag)
{
    uint32_t want = (flag >> 6 | flag >> 3 | flag) & 7u;
    uint32_t bits = p->mode;

    if (current_proc->cred->euid == p->uid || current_proc->cred->euid == p->cuid) {
        bits >>= 6;
    } else if (sysv_in_group(p->gid) || sysv_in_group(p->cgid)) {
        bits >>= 3;
    }
    return (want & ~bits & 7u) == 0 || proc_capable(current_proc, CAP_IPC_OWNER);
}

/** Whether the caller owns or made `p`, whose lock it holds, or is
 * privileged: who may set and remove it. */
static int sysv_owner(const struct sysv_perm *p)
{
    return current_proc->cred->euid == p->uid || current_proc->cred->euid == p->cuid ||
           proc_privileged(current_proc);
}

/** Whether `p` is in the caller's IPC namespace. */
static int sysv_mine(const struct sysv_perm *p)
{
    return p->ns == proc_ipcns(current_proc);
}

/** The id of `p`. */
static int32_t sysv_id(const struct sysv_perm *p)
{
    return (int32_t)(p->seq * SYSV_SEQ + (uint32_t)p->place);
}

/** Take the lock of `p`, with interrupts off: the flags `sysv_unlock` is
 * given. */
static uint32_t sysv_lock(struct sysv_perm *p)
{
    return spin_lock_irqsave(&p->lock);
}

/** Give back the lock of `p`. */
static void sysv_unlock(struct sysv_perm *p, uint32_t flags)
{
    spin_unlock_irqrestore(&p->lock, flags);
}

/** Free the record of an object a grace period after its last reference. */
static void sysv_free_rcu(struct rcu_head *head)
{
    kfree((char *)head - offsetof(struct sysv_perm, rcu));
}

static void sysv_end(int kind, struct sysv_perm *p);

/** Drop a reference to `p`, of `kind`, and with the last free what it has.
 * The caller holds no lock of it and may sleep. */
static void sysv_put(int kind, struct sysv_perm *p)
{
    if (ref_put(&p->refs)) {
        sysv_end(kind, p);
        call_rcu(&p->rcu, sysv_free_rcu);
    }
}

/**
 * The object of `kind` in place `place`, with its lock taken, its flags in
 * `*flags`, and a reference the caller drops with `sysv_put`; NULL when the
 * place is empty, and unless `any` when its object is of another namespace
 * than the caller's. As Linux's ipc_obtain_object_check and ipc_valid_object:
 * the record found stays while the section lasts, and one that left the table
 * before its lock was had says so.
 */
static struct sysv_perm *sysv_at(int kind, int place, int any, uint32_t *flags)
{
    struct sysv_perm *p;

    rcu_read_lock();
    p = rcu_dereference(struct sysv_perm, tables[kind][place]);
    if (p) {
        *flags = sysv_lock(p);
        if (p->removed || !(any || sysv_mine(p))) {
            sysv_unlock(p, *flags);
            p = NULL;
        } else {
            ref_get(&p->refs);
        }
    }
    rcu_read_unlock();
    return p;
}

/** The object of `kind` whose id is `id` in the caller's IPC namespace, locked
 * and held as `sysv_at` gives it, or NULL. */
static struct sysv_perm *sysv_find(int kind, int32_t id, uint32_t *flags)
{
    struct sysv_perm *p;

    if (id < 0 || (uint32_t)id % SYSV_SEQ >= SYSV_SLOTS) {
        return NULL;
    }
    p = sysv_at(kind, (int)((uint32_t)id % SYSV_SEQ), 0, flags);
    if (p && sysv_id(p) != id) {
        sysv_unlock(p, *flags);
        sysv_put(kind, p);
        p = NULL;
    }
    return p;
}

/** The object of `kind` with key `key` in the caller's IPC namespace, not
 * removed, or NULL. It stays while the caller has `ids_lock`. */
static struct sysv_perm *sysv_find_key(int kind, int32_t key)
{
    int i;

    for (i = 0; i < SYSV_SLOTS; i++) {
        struct sysv_perm *p = tables[kind][i];

        if (p && p->key == key && sysv_mine(p)) {
            return p;
        }
    }
    return NULL;
}

/** Enter `p`, of `kind`, made by the caller with key `key` and the nine
 * bits of `flag`, in a free place, whose reference is the record's first; its
 * id, or -ENOSPC with none free. The caller has `ids_lock`, and `p` is whole
 * but for its permissions, since a lookup finds it at once. */
static int32_t sysv_enter(int kind, struct sysv_perm *p, int32_t key, uint32_t flag)
{
    int i;

    for (i = 0; i < SYSV_SLOTS && tables[kind][i]; i++) {
    }
    if (i == SYSV_SLOTS) {
        return -ENOSPC;
    }
    p->key = key;
    p->uid = p->cuid = current_proc->cred->euid;
    p->gid = p->cgid = current_proc->cred->egid;
    p->mode = flag & 0777u;
    p->seq = seqs[kind]++ % (0x7FFFFFFFu / SYSV_SEQ);
    p->place = i;
    p->ns = proc_ipcns(current_proc);
    rcu_assign_pointer(tables[kind][i], p);
    return sysv_id(p);
}

/** Take `p` out of its kind's table, whose reference the caller drops once it
 * has let go of the lock of `p`, held here with `ids_lock`. */
static void sysv_leave(int kind, struct sysv_perm *p)
{
    tables[kind][p->place] = NULL;
    p->removed = 1;
}

/** Make `p`, zeroed, a record of its own with one reference. */
#define SYSV_PERM_INIT(p, name)             \
    do {                                    \
        spin_lock_init(&(p)->lock, (name)); \
        (p)->refs = 1;                      \
    } while (0)

/**
 * The lookup the three get calls share, Linux's ipcget: an existing object
 * of `key` unless the key is IPC_PRIVATE, refused with EEXIST under
 * IPC_CREAT|IPC_EXCL and EACCES when `flag` asks more than the caller may;
 * NULL with -ENOENT in `*rc` when there is none and IPC_CREAT is not given,
 * and NULL with 0 when one is to be made. The caller has `ids_lock` until it
 * has made it, so that a key names one object.
 */
static struct sysv_perm *sysv_lookup(int kind, int32_t key, uint32_t flag, int32_t *rc)
{
    struct sysv_perm *p = key == IPC_PRIVATE ? NULL : sysv_find_key(kind, key);
    uint32_t flags;

    *rc = 0;
    if (!p) {
        if (key != IPC_PRIVATE && !(flag & IPC_CREAT)) {
            *rc = -ENOENT;
        }
        return NULL;
    }
    if ((flag & IPC_CREAT) && (flag & IPC_EXCL)) {
        *rc = -EEXIST;
        return p;
    }
    flags = sysv_lock(p);
    if (!sysv_may(p, flag)) {
        *rc = -EACCES;
    }
    sysv_unlock(p, flags);
    return p;
}

/** The pid `pid` of an object's record as the caller sees it, 0 kept. */
static int32_t sysv_pid_seen(int32_t pid)
{
    return pid > 0 ? (int32_t)pid_seen((uint32_t)pid) : pid;
}

/** Fill the 64-bit permissions `out` from `p`, with the ids as the caller
 * sees them. */
static void sysv_perm_out(const struct sysv_perm *p, struct ipc64_perm *out)
{
    k_memset(out, 0, sizeof(*out));
    out->key = p->key;
    out->uid = uid_seen(p->uid);
    out->gid = gid_seen(p->gid);
    out->cuid = uid_seen(p->cuid);
    out->cgid = gid_seen(p->cgid);
    out->mode = (uint16_t)p->mode;
    out->seq = (uint16_t)p->seq;
}

/** IPC_SET's change of `p`, locked, from `in`: the owner, the group and the
 * nine bits. 0, or -EINVAL for an id the caller's user namespace does not
 * map. */
static int32_t sysv_perm_set(struct sysv_perm *p, const struct ipc64_perm *in)
{
    int64_t uid = uid_named(in->uid);
    int64_t gid = gid_named(in->gid);

    if (uid < 0 || gid < 0) {
        return -EINVAL;
    }
    p->uid = (uint32_t)uid;
    p->gid = (uint32_t)gid;
    p->mode = (p->mode & ~0777u) | (in->mode & 0777u);
    return 0;
}

/*
 * The record a control command reads or writes has one of three layouts:
 * the caller's own (arch/uabi.h); the IPC_64 one of an i386 call on x86-64,
 * whose times are split in two words (ipc32.h); and the old one of a
 * command without IPC_64, with 16-bit ids, which only ipc(2), an i386 call
 * on either kernel, takes, as Linux's ipc_parse_version and
 * compat_ipc_parse_version have it on x86.
 */
#define REC_NATIVE 0
#define REC_I386   1
#define REC_OLD    2

/* Whether the call is an i386 call on x86-64, whose records and message
 * types have 32-bit longs. */
#define sysv_compat() (sizeof(long) > 4u && in_compat_syscall())

/** The layout of the record of a control command of `version`, IPC_64 or
 * 0 for the old one. */
static int sysv_rec(int version)
{
    if (version != IPC_64) {
        return REC_OLD;
    }
    return sysv_compat() ? REC_I386 : REC_NATIVE;
}

/** The id `id` in a 16-bit field, Linux's high2lowuid: past 65535 it is
 * the overflow id, 65534. */
static uint16_t sysv_id16(uint32_t id)
{
    return id > 0xFFFFu ? (uint16_t)65534u : (uint16_t)id;
}

/** The time `t` as an IPC_64 record of an i386 call holds it, the low word
 * in `f` and the high in `f`_high. */
#define REC_TIME64(v, f, t) \
    ((v)->f = (uint32_t)(uint64_t)(t), (v)->f##_high = (uint32_t)((uint64_t)(t) >> 32))

/** The permissions `in` in the IPC_64 record of an i386 call. */
static void sysv_perm64_out(const struct ipc64_perm *in, struct ipc32_perm64 *out)
{
    out->key = in->key;
    out->uid = in->uid;
    out->gid = in->gid;
    out->cuid = in->cuid;
    out->cgid = in->cgid;
    out->mode = in->mode;
    out->seq = in->seq;
}

/** The permissions `in` in an old record, as Linux's
 * ipc64_perm_to_ipc_perm cuts them. */
static void sysv_perm_old_out(const struct ipc64_perm *in, struct ipc32_perm *out)
{
    out->key = in->key;
    out->uid = sysv_id16(in->uid);
    out->gid = sysv_id16(in->gid);
    out->cuid = sysv_id16(in->cuid);
    out->cgid = sysv_id16(in->cgid);
    out->mode = in->mode;
    out->seq = in->seq;
}

/**
 * Read IPC_SET's record of `kind` at `buf`, in the layout `rec`, into the
 * owner, group and bits of `perm`, and for a queue its byte limit into
 * `*qbytes`. An old record's ids are taken as they are, and its 16-bit
 * byte limit, when 0, gives way to the whole one beside it, as i386's
 * kernel reads it; Linux's compat call reads the 16-bit limit alone. 0 or
 * -EFAULT.
 */
static int32_t sysv_set_in(int kind, int rec, const void __user *buf, struct ipc64_perm *perm,
                           unsigned long *qbytes)
{
    union {
        struct shmid64_ds shm;
        struct semid64_ds sem;
        struct msqid64_ds msg;
        struct ipc32_shmid64_ds shm32;
        struct ipc32_semid64_ds sem32;
        struct ipc32_msqid64_ds msg32;
        struct ipc32_shmid_ds shm_old;
        struct ipc32_semid_ds sem_old;
        struct ipc32_msqid_ds msg_old;
    } u;
    static const uint32_t sizes[3][3] = {
        {sizeof(struct shmid64_ds), sizeof(struct ipc32_shmid64_ds), sizeof(struct ipc32_shmid_ds)},
        {sizeof(struct semid64_ds), sizeof(struct ipc32_semid64_ds), sizeof(struct ipc32_semid_ds)},
        {sizeof(struct msqid64_ds), sizeof(struct ipc32_msqid64_ds),
         sizeof(struct ipc32_msqid_ds)}};

    k_memset(&u, 0, sizeof(u));
    if (copy_from_user(&u, buf, sizes[kind][rec]) != 0) {
        return -EFAULT;
    }
    k_memset(perm, 0, sizeof(*perm));
    *qbytes = 0;
    switch (rec) {
    case REC_NATIVE:
        *perm = u.shm.perm; /* each record begins with its permissions */
        if (kind == SYSV_MSG) {
            *qbytes = u.msg.qbytes;
        }
        break;
    case REC_I386:
        perm->uid = u.shm32.perm.uid;
        perm->gid = u.shm32.perm.gid;
        perm->mode = u.shm32.perm.mode;
        if (kind == SYSV_MSG) {
            *qbytes = u.msg32.qbytes;
        }
        break;
    default:
        perm->uid = u.shm_old.perm.uid;
        perm->gid = u.shm_old.perm.gid;
        perm->mode = u.shm_old.perm.mode;
        if (kind == SYSV_MSG) {
            *qbytes = u.msg_old.qbytes;
            if (u.msg_old.qbytes == 0 && !sysv_compat()) {
                *qbytes = u.msg_old.lqbytes;
            }
        }
        break;
    }
    return 0;
}

/** The highest place of `kind`'s table that the caller's IPC namespace
 * uses, which IPC_INFO and the kinds' INFO commands return, or 0. */
static int32_t sysv_highest(int kind)
{
    const struct sysv_perm *p;
    int32_t i;

    rcu_read_lock();
    for (i = SYSV_SLOTS - 1; i > 0; i--) {
        p = rcu_dereference(struct sysv_perm, tables[kind][i]);
        if (p && sysv_mine(p)) {
            break;
        }
    }
    rcu_read_unlock();
    return i;
}

/**
 * The object a control command is for: by id, or by place for the STAT
 * commands that take one (`by_place`), which the caller may read unless
 * `any`; locked and held as `sysv_at` gives it. NULL with the error in `*rc`:
 * EINVAL for an id or a place with no object, EACCES when the caller may not
 * read it.
 */
static struct sysv_perm *sysv_target(int kind, int32_t id, int by_place, int any, int32_t *rc,
                                     uint32_t *flags)
{
    struct sysv_perm *p;

    if (by_place) {
        p = id >= 0 && id < SYSV_SLOTS ? sysv_at(kind, id, 0, flags) : NULL;
    } else {
        p = sysv_find(kind, id, flags);
    }
    *rc = !p ? -EINVAL : 0;
    if (p && !any && !sysv_may(p, 0444)) {
        *rc = -EACCES;
        sysv_unlock(p, *flags);
        sysv_put(kind, p);
        p = NULL;
    }
    return p;
}

/**
 * IPC_RMID of the set or the queue `id` of `kind`, for its owner or its maker:
 * it leaves the table and `wq`, the queue in it at `at` bytes, is woken, whose
 * sleepers find it removed. 0, -EINVAL or -EPERM.
 */
static int32_t sysv_remove(int kind, int32_t id, size_t at)
{
    struct sysv_perm *p;
    uint32_t flags;
    int32_t rc = 0;

    mutex_lock(&ids_lock);
    p = sysv_find(kind, id, &flags);
    if (!p) {
        rc = -EINVAL;
    } else {
        if (sysv_owner(p)) {
            sysv_leave(kind, p);
        } else {
            rc = -EPERM;
        }
        sysv_unlock(p, flags);
    }
    mutex_unlock(&ids_lock);
    if (rc == 0) {
        wq_wake_all((wait_queue_t *)(void *)((char *)p + at));
        sysv_put(kind, p); /* the table's */
    }
    if (p) {
        sysv_put(kind, p);
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* Shared memory */

#define SHM_RDONLY    010000
#define SHM_RND       020000
#define SHM_REMAP     040000
#define SHM_EXEC      0100000
#define SHM_DEST      01000
#define SHM_LOCKED    02000
/* shmget's: charge the segment's pages one by one as they are touched, and
 * not its size when it is made, unless overcommit_memory is 2. */
#define SHM_NORESERVE 010000
#define SHM_STAT      13
#define SHM_INFO      14
#define SHM_STAT_ANY  15
#define SHM_LOCK      11
#define SHM_UNLOCK    12

/* A segment: its size in bytes and the open file description of its tmpfs
 * file, both set when it is made, its attach, detach and change times in
 * seconds, and the pids of its creator and its last operator. */
struct shm_seg {
    struct sysv_perm perm;
    size_t size;
    struct open_file *ofd;
    int64_t atime, dtime, ctime;
    int32_t cpid, lpid;
    /* The callers that are attaching it, whose mappings may not count yet: a
     * segment marked SHM_DEST is not freed before they have done
     * (`shm_reap`). */
    uint32_t attaching;
};

/* How many segments are marked SHM_DEST, under `ids_lock`: with none, a call
 * has nothing to look for and takes no lock for it. */
static volatile uint32_t shm_doomed;

/* IPC_INFO's struct shminfo64 and SHM_INFO's struct shm_info. */
struct shminfo64 {
    unsigned long shmmax, shmmin, shmmni, shmseg, shmall;
    unsigned long unused[4];
};

struct shm_info {
    int32_t used_ids;
    unsigned long shm_tot, shm_rss, shm_swp, swap_attempts, swap_successes;
};

/** The shared-memory record of the segment's tmpfs file, which its
 * mappings point at. */
static struct shmem *shm_mem(const struct shm_seg *s)
{
    return tmpfs_shmem(s->ofd->vnode);
}

/** Mark `s`, whose lock and `ids_lock` the caller holds, to be freed once
 * nothing is attached, with a key that names nothing. */
static void shm_doom(struct shm_seg *s)
{
    if (!(s->perm.mode & SHM_DEST)) {
        s->perm.mode |= SHM_DEST;
        shm_doomed++;
    }
    s->perm.key = IPC_PRIVATE;
}

/**
 * Free each removed segment that has no attachment left. Linux frees one at
 * its last detach; here no hook runs when an address space ends, so the
 * segment is freed at the next call that reads the table. None is left when
 * no mapping of its memory is, in whatever region, and no caller is making
 * one: a new one needs the segment's lock, held here for both looks, and a
 * fork's copy a mapping that counts.
 */
static void shm_reap(void)
{
    int i;

    if (shm_doomed == 0) {
        return;
    }
    mutex_lock(&ids_lock);
    for (i = 0; i < SYSV_SLOTS; i++) {
        struct shm_seg *s = (struct shm_seg *)tables[SYSV_SHM][i];
        uint32_t flags;
        int gone;

        if (!s) {
            continue;
        }
        flags = sysv_lock(&s->perm);
        gone = (s->perm.mode & SHM_DEST) && s->attaching == 0 && shm_mem(s)->maps == 0;
        if (gone) {
            sysv_leave(SYSV_SHM, &s->perm);
            shm_doomed--;
        }
        sysv_unlock(&s->perm, flags);
        if (gone) {
            sysv_put(SYSV_SHM, &s->perm);
        }
    }
    mutex_unlock(&ids_lock);
}

/**
 * A new segment of `size` bytes in a tmpfs file, whose size is charged to
 * the committed memory unless shmget's `flag` has SHM_NORESERVE and
 * overcommit_memory is not 2, as Linux's newseg charges it
 * (`shmem_commit`); NULL with no memory, when the overcommit policy
 * refuses the charge, or when tmpfs cannot give the file that size. The
 * open file description takes the node and its open once the node is
 * opened, so a failure to set the size after that gives both back through
 * the description's release, and a node not yet opened is put alone.
 */
static struct shm_seg *shm_new(size_t size, uint32_t flag)
{
    struct shm_seg *s = kzalloc(sizeof(*s));
    struct vfs_mount *mnt = vfs_memfd_mount();
    struct vfs_stat st;
    void *node;

    if (!s || tmpfs_memfd(mnt, "SYSV", 0600u, 0u, &node) != 0) {
        kfree(s);
        return NULL;
    }
    s->ofd = fd_ofd_new();
    if (!s->ofd || vfs_open_node(mnt, node, 2, &s->ofd->fhandle) != 0) {
        fd_ofd_unref(s->ofd);
        mnt->type->ops->put(mnt, node);
        kfree(s);
        return NULL;
    }
    s->ofd->vmnt = mnt;
    vfs_wb_err_sample(mnt, &s->ofd->wb_seen, &s->ofd->sb_seen);
    s->ofd->vnode = node;
    vfs_desc_open(mnt);
    k_memset(&st, 0, sizeof(st));
    st.size = size;
    if (vfs_setattr(mnt, node, VFS_SET_SIZE, &st) != 0 ||
        ((!(flag & SHM_NORESERVE) || vm_overcommit_memory == OVERCOMMIT_NEVER) &&
         shmem_commit(tmpfs_shmem(node), (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE)) != 0)) {
        fd_ofd_unref(s->ofd);
        kfree(s);
        return NULL;
    }
    s->ofd->ino = vfs_getattr(mnt, node, &st) == 0 ? st.ino : 0;
    s->ofd->ino_seen = vfs_ino_err_sample(mnt, s->ofd->ino);
    SYSV_PERM_INIT(&s->perm, "sysv_shm");
    s->size = size;
    s->cpid = (int32_t)current_proc->tgid;
    s->ctime = sysv_now();
    return s;
}

/**
 * shmget: the segment of `key`, or a new one of `size` bytes made with
 * IPC_CREAT or for IPC_PRIVATE. EINVAL for a size outside SHMMIN to SHMMAX,
 * or past an existing segment's; ENOSPC with no place free; ENOMEM with no
 * memory; and the refusals of `sysv_lookup`.
 */
static int32_t shm_get(int32_t key, size_t size, uint32_t flag)
{
    struct shm_seg *s;
    int32_t rc;

    shm_reap();
    mutex_lock(&ids_lock);
    s = (struct shm_seg *)sysv_lookup(SYSV_SHM, key, flag, &rc);
    if (rc == 0 && s) {
        rc = size > s->size ? -EINVAL : sysv_id(&s->perm);
    } else if (rc == 0 && (size < SHMMIN || size > SHMMAX)) {
        rc = -EINVAL;
    } else if (rc == 0) {
        s = shm_new(size, flag);
        rc = s ? sysv_enter(SYSV_SHM, &s->perm, key, flag) : -ENOMEM;
        if (s && rc < 0) {
            sysv_put(SYSV_SHM, &s->perm);
        }
    }
    mutex_unlock(&ids_lock);
    return rc;
}

/** The name /proc/PID/maps gives a segment of key `key`, as Linux's:
 * "/SYSV" and the key in eight hex digits, deleted; in the heap, or NULL. */
static char *shm_path(int32_t key)
{
    static const char hex[] = "0123456789abcdef";
    char *path = kmalloc(sizeof("/SYSV00000000 (deleted)"));
    int i;

    if (path) {
        k_memcpy(path, "/SYSV00000000 (deleted)", sizeof("/SYSV00000000 (deleted)"));
        for (i = 0; i < 8; i++) {
            path[5 + i] = hex[((uint32_t)key >> (28 - 4 * i)) & 15u];
        }
    }
    return path;
}

/**
 * shmat: map segment `id` into the caller at `addr`, or where the kernel
 * finds room when it is 0, and store the address in `*base`. Returns 0, or
 * -EINVAL for no such segment. `addr` must be page aligned unless SHM_RND
 * rounds it down, and may not cover a mapping unless SHM_REMAP replaces it,
 * which needs an address; each is EINVAL. SHM_RDONLY maps it read-only,
 * which mprotect cannot undo, and SHM_EXEC executable; the caller must be
 * allowed to read the segment, and to write it without SHM_RDONLY, else
 * EACCES. -ENOMEM without memory, its name's (`shm_path`) too; -EAGAIN when
 * mlockall's MCL_FUTURE would lock more than RLIMIT_MEMLOCK lets. A removed
 * segment may still be attached, as on Linux.
 */
static int32_t shm_at(int32_t id, uintptr_t addr, uint32_t flag, uintptr_t *base)
{
    uint32_t flags;
    struct shm_seg *s = (struct shm_seg *)sysv_find(SYSV_SHM, id, &flags);
    char *path;
    int32_t key, rc = 0;
    int doomed;
    long at;

    if (!s) {
        return -EINVAL;
    }
    if (!sysv_may(&s->perm, (flag & SHM_RDONLY) ? 0444u : 0666u)) {
        rc = -EACCES;
    } else if (((addr & (PAGE_SIZE - 1)) != 0 && !(flag & SHM_RND)) ||
               ((addr & ~(uintptr_t)(PAGE_SIZE - 1)) == 0 && (flag & SHM_REMAP))) {
        rc = -EINVAL;
    }
    if (rc == 0) {
        s->attaching++;
    }
    key = s->perm.key;
    sysv_unlock(&s->perm, flags);
    if (rc != 0) {
        sysv_put(SYSV_SHM, &s->perm);
        return rc;
    }
    addr &= ~(uintptr_t)(PAGE_SIZE - 1);
    path = shm_path(key);
    at = !path ? -ENOMEM
               : mmap_shm(s->ofd, addr, s->size,
                          ((flag & SHM_RDONLY) ? 0u : SHM_MAP_WRITE) |
                              ((flag & SHM_EXEC) ? SHM_MAP_EXEC : 0u),
                          addr == 0            ? 0
                          : (flag & SHM_REMAP) ? 2
                                               : 1,
                          path);
    flags = sysv_lock(&s->perm);
    s->attaching--;
    doomed = (s->perm.mode & SHM_DEST) != 0;
    if (!USER_ADDR_ERRNO(at)) {
        s->atime = sysv_now();
        s->lpid = (int32_t)current_proc->tgid;
    }
    sysv_unlock(&s->perm, flags);
    sysv_put(SYSV_SHM, &s->perm);
    if (doomed) {
        shm_reap();
    }
    if (USER_ADDR_ERRNO(at)) {
        return at == -EEXIST ? -EINVAL : (int32_t)at;
    }
    *base = (uintptr_t)at;
    return 0;
}

/** shmdt: unmap the segment attached at `addr`. EINVAL when no attachment
 * begins there; the regions of an attachment that mseal sealed stay, as
 * Linux's shmdt ignores the unmap's EPERM, the others go, and a detach is
 * recorded when one went; when every one is sealed the call gives 0 and
 * records none. Other unmap errors are returned without recording a
 * detach. */
static int32_t shm_dt(uintptr_t addr)
{
    int i;

    if ((addr & (PAGE_SIZE - 1)) != 0) {
        return -EINVAL;
    }
    for (i = 0; i < SYSV_SLOTS; i++) {
        uint32_t flags;
        struct shm_seg *s = (struct shm_seg *)sysv_at(SYSV_SHM, i, 1, &flags);
        int32_t rc;

        if (!s) {
            continue;
        }
        sysv_unlock(&s->perm, flags);
        rc = munmap_shm(addr, shm_mem(s), s->size);
        if (rc == 0) {
            flags = sysv_lock(&s->perm);
            s->dtime = sysv_now();
            s->lpid = (int32_t)current_proc->tgid;
            sysv_unlock(&s->perm, flags);
        }
        sysv_put(SYSV_SHM, &s->perm);
        if (rc == -EINVAL) {
            continue;
        }
        if (rc == 0) {
            shm_reap();
        }
        return rc == -EPERM ? 0 : rc; /* all sealed: Linux's shmdt leaves them and answers 0 */
    }
    return -EINVAL;
}

/* A segment's record in each of the layouts of `sysv_rec`. */
union shm_rec {
    struct shmid64_ds ds;
    struct ipc32_shmid64_ds v;
    struct ipc32_shmid_ds o;
};

/** Fill `r` with the record of `s`, locked, in the layout `rec`, `nattch`
 * attachments among it; its bytes. */
static uint32_t shm_stat_fill(const struct shm_seg *s, uint32_t nattch, int rec, union shm_rec *r)
{
    struct ipc64_perm perm;
    int32_t cpid = sysv_pid_seen(s->cpid), lpid = sysv_pid_seen(s->lpid);

    k_memset(r, 0, sizeof(*r));
    sysv_perm_out(&s->perm, &perm);
    if (rec == REC_I386) {
        sysv_perm64_out(&perm, &r->v.perm);
        r->v.segsz = (uint32_t)s->size;
        REC_TIME64(&r->v, atime, s->atime);
        REC_TIME64(&r->v, dtime, s->dtime);
        REC_TIME64(&r->v, ctime, s->ctime);
        r->v.cpid = cpid;
        r->v.lpid = lpid;
        r->v.nattch = nattch;
        return sizeof(r->v);
    }
    if (rec == REC_OLD) {
        sysv_perm_old_out(&perm, &r->o.perm);
        r->o.segsz = (int32_t)s->size;
        r->o.atime = (int32_t)s->atime;
        r->o.dtime = (int32_t)s->dtime;
        r->o.ctime = (int32_t)s->ctime;
        r->o.cpid = (uint16_t)cpid;
        r->o.lpid = (uint16_t)lpid;
        r->o.nattch = (uint16_t)nattch;
        return sizeof(r->o);
    }
    r->ds.perm = perm;
    r->ds.segsz = s->size;
    IPC_TIME_SET(&r->ds, atime, s->atime);
    IPC_TIME_SET(&r->ds, dtime, s->dtime);
    IPC_TIME_SET(&r->ds, ctime, s->ctime);
    r->ds.cpid = cpid;
    r->ds.lpid = lpid;
    r->ds.nattch = nattch;
    return sizeof(r->ds);
}

/** Copy the record of `s`, held and not locked, to `buf` in the layout `rec`.
 * The attachments are counted first, since the count may sleep. 0 or
 * -EFAULT. */
static int32_t shm_stat_put(struct shm_seg *s, void __user *buf, int rec)
{
    uint32_t nattch = shm_attaches(shm_mem(s)), n, flags;
    union shm_rec r;

    flags = sysv_lock(&s->perm);
    n = shm_stat_fill(s, nattch, rec, &r);
    sysv_unlock(&s->perm, flags);
    return copy_to_user(buf, &r, n) != 0 ? -EFAULT : 0;
}

/** IPC_INFO, in the layout `rec`, and SHM_INFO into `buf`; the highest
 * place in use. An i386 record's shmmax is at most 0x7FFFFFFF, as Linux's
 * old record and its compat call cut it. */
static int32_t shm_info_out(int cmd, void __user *buf, int rec)
{
    struct shminfo64 info;
    struct shm_info used;
    struct ipc32_shm_info used32;
    int i;

    if (cmd == IPC_INFO) {
        k_memset(&info, 0, sizeof(info));
        info.shmmax = SHMMAX;
        info.shmmin = SHMMIN;
        info.shmmni = SYSV_SLOTS;
        info.shmseg = SYSV_SLOTS;
        info.shmall = SHMMAX;
        if (rec != REC_NATIVE) {
            struct ipc32_shminfo64 v;
            struct ipc32_shminfo o;

            k_memset(&v, 0, sizeof(v));
            v.shmmax = info.shmmax > 0x7FFFFFFFul ? 0x7FFFFFFFu : (uint32_t)info.shmmax;
            v.shmmin = (uint32_t)info.shmmin;
            v.shmmni = (uint32_t)info.shmmni;
            v.shmseg = (uint32_t)info.shmseg;
            v.shmall = (uint32_t)info.shmall;
            o.shmmax = (int32_t)v.shmmax;
            o.shmmin = (int32_t)v.shmmin;
            o.shmmni = (int32_t)v.shmmni;
            o.shmseg = (int32_t)v.shmseg;
            o.shmall = (int32_t)v.shmall;
            if ((rec == REC_I386 ? copy_to_user(buf, &v, sizeof(v))
                                 : copy_to_user(buf, &o, sizeof(o))) != 0) {
                return -EFAULT;
            }
            return sysv_highest(SYSV_SHM);
        }
        return copy_to_user(buf, &info, sizeof(info)) != 0 ? -EFAULT : sysv_highest(SYSV_SHM);
    }
    k_memset(&used, 0, sizeof(used));
    for (i = 0; i < SYSV_SLOTS; i++) {
        uint32_t flags;
        struct shm_seg *s = (struct shm_seg *)sysv_at(SYSV_SHM, i, 0, &flags);

        if (s) {
            used.used_ids++;
            used.shm_tot += (s->size + 4095u) / 4096u;
            used.shm_rss += shm_mem(s)->held;
            used.shm_swp += shm_mem(s)->swapped;
            sysv_unlock(&s->perm, flags);
            sysv_put(SYSV_SHM, &s->perm);
        }
    }
    if (sysv_compat()) {
        k_memset(&used32, 0, sizeof(used32));
        used32.used_ids = used.used_ids;
        used32.shm_tot = (uint32_t)used.shm_tot;
        used32.shm_rss = (uint32_t)used.shm_rss;
        used32.shm_swp = (uint32_t)used.shm_swp;
        return copy_to_user(buf, &used32, sizeof(used32)) != 0 ? -EFAULT : sysv_highest(SYSV_SHM);
    }
    return copy_to_user(buf, &used, sizeof(used)) != 0 ? -EFAULT : sysv_highest(SYSV_SHM);
}

/** IPC_RMID of segment `id`, for its owner or its maker: it is marked
 * SHM_DEST and loses its key, and goes at once when nothing is attached. 0,
 * -EINVAL or -EPERM. */
static int32_t shm_remove(int32_t id)
{
    struct shm_seg *s;
    uint32_t flags;
    int32_t rc = 0;

    mutex_lock(&ids_lock);
    s = (struct shm_seg *)sysv_find(SYSV_SHM, id, &flags);
    if (!s) {
        rc = -EINVAL;
    } else {
        if (sysv_owner(&s->perm)) {
            shm_doom(s);
        } else {
            rc = -EPERM;
        }
        sysv_unlock(&s->perm, flags);
    }
    mutex_unlock(&ids_lock);
    if (s) {
        sysv_put(SYSV_SHM, &s->perm);
    }
    if (rc == 0) {
        shm_reap();
    }
    return rc;
}

/** IPC_SET of `s`, held and not locked: its owner, group and bits from the
 * record at `buf`, of the layout `rec`. -EFAULT, -EPERM for a caller that
 * neither owns nor made it, -EINVAL for an id with no mapping. */
static int32_t shm_set(struct shm_seg *s, const void __user *buf, int rec)
{
    struct ipc64_perm perm;
    unsigned long qbytes;
    uint32_t flags;
    int32_t rc;

    if (sysv_set_in(SYSV_SHM, rec, buf, &perm, &qbytes) != 0) {
        return -EFAULT;
    }
    flags = sysv_lock(&s->perm);
    rc = s->perm.removed ? -EIDRM : !sysv_owner(&s->perm) ? -EPERM : sysv_perm_set(&s->perm, &perm);
    if (rc == 0) {
        s->ctime = sysv_now();
    }
    sysv_unlock(&s->perm, flags);
    return rc;
}

/**
 * shmctl: IPC_STAT, SHM_STAT and SHM_STAT_ANY copy a segment's record out,
 * the last two by place, returning its id; IPC_SET changes its owner, group
 * and bits; IPC_RMID removes it, at once when nothing is attached and else
 * once the last attachment goes (`shm_reap`), giving it the key IPC_PRIVATE
 * meanwhile; IPC_INFO and SHM_INFO give the limits and the use, the
 * pages in memory and in swap among it. SHM_LOCK keeps the segment's pages
 * out of swap until SHM_UNLOCK, with SHM_LOCKED in its mode, as Linux's
 * shmem_lock; a page already in swap stays there until it is touched.
 * EPERM for a caller that neither owns nor made the segment, EINVAL for
 * another command. The records have the layout of `version` (`sysv_rec`).
 */
static int32_t shm_ctl(int32_t id, int cmd, void __user *buf, int version)
{
    struct shm_seg *s;
    int rec = sysv_rec(version);
    uint32_t flags;
    int32_t rc;

    cmd &= ~IPC_64;
    shm_reap();
    if (cmd == IPC_INFO || cmd == SHM_INFO) {
        return shm_info_out(cmd, buf, rec);
    }
    if (cmd == IPC_RMID) {
        return shm_remove(id);
    }
    s = (struct shm_seg *)sysv_target(SYSV_SHM, id, cmd == SHM_STAT || cmd == SHM_STAT_ANY,
                                      cmd != IPC_STAT && cmd != SHM_STAT, &rc, &flags);
    if (!s) {
        return rc;
    }
    switch (cmd) {
    case IPC_STAT:
    case SHM_STAT:
    case SHM_STAT_ANY:
        sysv_unlock(&s->perm, flags);
        rc = shm_stat_put(s, buf, rec);
        if (rc == 0 && cmd != IPC_STAT) {
            rc = sysv_id(&s->perm);
        }
        break;
    case IPC_SET:
        sysv_unlock(&s->perm, flags);
        rc = shm_set(s, buf, rec);
        break;
    case SHM_LOCK:
    case SHM_UNLOCK:
        if (!sysv_owner(&s->perm)) {
            rc = -EPERM;
        } else {
            shm_mem(s)->locked = cmd == SHM_LOCK;
            if (cmd == SHM_LOCK) {
                s->perm.mode |= SHM_LOCKED;
            } else {
                s->perm.mode &= ~(uint32_t)SHM_LOCKED;
            }
        }
        sysv_unlock(&s->perm, flags);
        break;
    default:
        sysv_unlock(&s->perm, flags);
        rc = -EINVAL;
        break;
    }
    sysv_put(SYSV_SHM, &s->perm);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Semaphores */

#define SEM_UNDO     0x1000
#define GETPID       11
#define GETVAL       12
#define GETALL       13
#define GETNCNT      14
#define GETZCNT      15
#define SETVAL       16
#define SETALL       17
#define SEM_STAT     18
#define SEM_INFO     19
#define SEM_STAT_ANY 20

/* A semaphore: its value, the callers waiting for it to rise and for it to
 * reach 0, and the pid of the last process to operate on it. */
struct sem {
    uint16_t val;
    uint16_t ncnt, zcnt;
    int32_t pid;
};

/* A set: its semaphores, `nsems` for as long as it lasts, the times of its
 * last operation and its last change in seconds, the processes' adjustments
 * of it, the queue its waiters sleep on with how many there are, and a count
 * that every change of a value raises, which a sleeper compares (`struct
 * sysv_wait`). */
struct sem_set {
    struct sysv_perm perm;
    uint32_t nsems;
    struct sem *sems;
    int64_t otime, ctime;
    struct sem_undo *undos;
    wait_queue_t wq;
    uint32_t waiting;
    uint32_t gen;
};

/* A process's adjustments of one set, which its end applies, as Linux's
 * struct sem_undo on two lists: the process's (`tg->sem_undo`), under
 * `tg->sem_undo_lock`, and the set's, under the set's lock, by which SETVAL
 * and SETALL clear them. `adj` is under the set's lock too. The record holds
 * its set. It goes with the process, or once the set is removed, after which
 * nobody who has the set's lock looks at it. */
struct sem_undo {
    struct sem_undo *next;
    struct sem_undo *set_next;
    struct sem_set *set;
    int16_t *adj;
};

/* IPC_INFO's and SEM_INFO's struct seminfo. */
struct seminfo {
    int32_t semmap, semmni, semmns, semmnu, semmsl, semopm, semume, semusz, semvmx, semaem;
};

/* A semaphore operation as semop takes it. */
struct sembuf {
    uint16_t num;
    int16_t op;
    int16_t flg;
};

/** A new set of `nsems` semaphores, each 0, or NULL with no memory. */
static struct sem_set *sem_new(uint32_t nsems)
{
    struct sem_set *set = kzalloc(sizeof(*set));

    if (set) {
        set->sems = kzalloc(nsems * sizeof(struct sem));
    }
    if (!set || !set->sems) {
        kfree(set);
        return NULL;
    }
    SYSV_PERM_INIT(&set->perm, "sysv_sem");
    set->nsems = nsems;
    set->ctime = sysv_now();
    wait_queue_init(&set->wq);
    return set;
}

/** semget: the set of `key`, or a new one of `nsems` semaphores, each 0.
 * EINVAL for a count past SEMMSL, 0 for a new set, or past an existing
 * set's; ENOSPC and ENOMEM as for shmget. */
static int32_t sem_get(int32_t key, int32_t nsems, uint32_t flag)
{
    struct sem_set *set;
    int32_t rc;

    if (nsems < 0 || (uint32_t)nsems > SEMMSL) {
        return -EINVAL;
    }
    mutex_lock(&ids_lock);
    set = (struct sem_set *)sysv_lookup(SYSV_SEM, key, flag, &rc);
    if (rc == 0 && set) {
        rc = (uint32_t)nsems > set->nsems ? -EINVAL : sysv_id(&set->perm);
    } else if (rc == 0 && nsems == 0) {
        rc = -EINVAL;
    } else if (rc == 0) {
        set = sem_new((uint32_t)nsems);
        rc = set ? sysv_enter(SYSV_SEM, &set->perm, key, flag) : -ENOMEM;
        if (set && rc < 0) {
            sysv_put(SYSV_SEM, &set->perm);
        }
    }
    mutex_unlock(&ids_lock);
    return rc;
}

/** Take the adjustments of removed sets off the list of the process `tg`,
 * whose lock the caller holds: the list of them. */
static struct sem_undo *sem_undo_stale(struct tgroup *tg)
{
    struct sem_undo **link = &tg->sem_undo, *stale = NULL, *u;

    while ((u = *link) != NULL) {
        if (!u->set->perm.removed) {
            link = &u->next;
            continue;
        }
        *link = u->next;
        u->next = stale;
        stale = u;
    }
    return stale;
}

/** Free the adjustments on the list `u`, which nobody else can reach, each
 * with its hold of its set. */
static void sem_undo_free(struct sem_undo *u)
{
    while (u) {
        struct sem_undo *next = u->next;

        sysv_put(SYSV_SEM, &u->set->perm);
        kfree(u->adj);
        kfree(u);
        u = next;
    }
}

/** The adjustments of `set` that the process `tg` has, whose list's lock the
 * caller holds, or NULL. */
static struct sem_undo *sem_undo_find(const struct tgroup *tg, const struct sem_set *set)
{
    struct sem_undo *u;

    for (u = tg->sem_undo; u && u->set != set; u = u->next) {
    }
    return u;
}

/** The caller's adjustments of `set`, held and not locked, made empty when it
 * has none, into `*undo`: 0, -ENOMEM, or -EIDRM for a set removed meanwhile.
 * Two threads of a process may both make them: the second to enter its own
 * finds the first's. */
static int32_t sem_undo_of(struct sem_set *set, struct sem_undo **undo)
{
    struct tgroup *tg = current_proc->tg;
    uint32_t flags = spin_lock_irqsave(&tg->sem_undo_lock);
    struct sem_undo *u = sem_undo_find(tg, set), *mine, *stale;
    int32_t rc = 0;

    spin_unlock_irqrestore(&tg->sem_undo_lock, flags);
    if (u) {
        *undo = u;
        return 0;
    }
    mine = kzalloc(sizeof(*mine));
    if (mine) {
        mine->adj = kzalloc(set->nsems * sizeof(int16_t));
    }
    if (!mine || !mine->adj) {
        kfree(mine);
        return -ENOMEM;
    }
    flags = spin_lock_irqsave(&tg->sem_undo_lock);
    stale = sem_undo_stale(tg);
    u = sem_undo_find(tg, set);
    if (!u) {
        spin_lock(&set->perm.lock);
        if (set->perm.removed) {
            rc = -EIDRM;
        } else {
            ref_get(&set->perm.refs);
            mine->set = set;
            mine->set_next = set->undos;
            set->undos = mine;
            mine->next = tg->sem_undo;
            tg->sem_undo = u = mine;
        }
        spin_unlock(&set->perm.lock);
    }
    spin_unlock_irqrestore(&tg->sem_undo_lock, flags);
    if (u != mine) {
        kfree(mine->adj);
        kfree(mine);
    }
    sem_undo_free(stale);
    *undo = u;
    return rc;
}

const void *sysv_sem_undo_list(const struct tgroup *tg)
{
    return tg->sem_undo ? tg : NULL;
}

/** Clear every process's adjustment of semaphore `num` of `set`, locked, or of
 * all its semaphores when `num` is negative, as SETVAL and SETALL do. */
static void sem_undo_clear(const struct sem_set *set, int num)
{
    struct sem_undo *u;

    for (u = set->undos; u; u = u->set_next) {
        if (num < 0) {
            k_memset(u->adj, 0, set->nsems * sizeof(int16_t));
        } else {
            u->adj[num] = 0;
        }
    }
}

/**
 * Try `ops` on `set`, locked, at once, Linux's perform_atomic_semop: each in
 * order, an increment, a decrement that leaves no negative value, or a wait for
 * 0.
 * 0 when every one was applied; 1 when one must wait, with its index in
 * `*blocked` and nothing applied; -ERANGE for a value past SEMVMX or an
 * adjustment past SEMAEM, with nothing applied. An operation with SEM_UNDO
 * moves its adjustment in `u` with the value, so that the next one on the same
 * semaphore is judged from the sum.
 */
static int sem_try(struct sem_set *set, const struct sembuf *ops, uint32_t n, struct sem_undo *u,
                   uint32_t *blocked)
{
    uint32_t i;
    int rc = 0;

    for (i = 0; i < n && rc == 0; i++) {
        struct sem *s = &set->sems[ops[i].num];
        int16_t *undo = u && (ops[i].flg & SEM_UNDO) ? &u->adj[ops[i].num] : NULL;
        int32_t v = (int32_t)s->val + ops[i].op;
        int32_t adj = undo ? *undo - ops[i].op : 0;

        if ((ops[i].op == 0 && s->val != 0) || v < 0) {
            *blocked = i;
            rc = 1;
        } else if (v > SEMVMX || adj < -SEMAEM - 1 || adj > SEMAEM) {
            rc = -ERANGE;
        } else {
            s->val = (uint16_t)v;
            if (undo) {
                *undo = (int16_t)adj;
            }
            continue;
        }
        break;
    }
    while (rc != 0 && i-- > 0) {
        set->sems[ops[i].num].val = (uint16_t)(set->sems[ops[i].num].val - ops[i].op);
        if (u && (ops[i].flg & SEM_UNDO)) {
            u->adj[ops[i].num] = (int16_t)(u->adj[ops[i].num] + ops[i].op);
        }
    }
    return rc;
}

/** Note a change of the values of `set`, locked: 1 when somebody waits, whom
 * the caller wakes with `wq` once it has let the lock go. A caller that begins
 * to wait counts itself and reads `gen` in one hold of the lock, so it is
 * counted here or sees the change when it tests before it sleeps. */
static int sem_changed(struct sem_set *set)
{
    set->gen++;
    return set->waiting != 0;
}

/** Record the success of `ops` on `set`, locked: the caller's pid on each
 * semaphore and the time; whether to wake (`sem_changed`). */
static int sem_done(struct sem_set *set, const struct sembuf *ops, uint32_t n)
{
    uint32_t i;
    int moved = 0;

    for (i = 0; i < n; i++) {
        set->sems[ops[i].num].pid = (int32_t)current_proc->tgid;
        moved |= ops[i].op != 0;
    }
    set->otime = sysv_now();
    return moved && sem_changed(set);
}

/* What a sleeper on a set or a queue waits for: a change, the object's
 * removal or the deadline. `gen` points at the object's count of changes
 * and `from` is its value when the caller let the object's lock go; `target`
 * is the deadline, a tick count, when `timed`. */
struct sysv_wait {
    const struct sysv_perm *perm;
    const uint32_t *gen;
    uint32_t from;
    int timed;
    uint64_t target;
};

/** The wait condition of the `struct sysv_wait` at `arg`. */
static int sysv_wait_done(void *arg)
{
    const struct sysv_wait *w = arg;

    return *w->gen != w->from || w->perm->removed || (w->timed && tick_count() >= w->target);
}

/**
 * Sleep on `wq`, of an object held and not locked, until what `w` waits for: 0
 * for a change, -EIDRM when the object was removed, -EAGAIN at the deadline,
 * as semtimedop reports it, and -EINTR for a signal.
 */
static int32_t sysv_sleep(wait_queue_t *wq, struct sysv_wait *w)
{
    int rc;

    current_proc->wakeup_tick = w->timed ? (w->target != 0 ? w->target : 1u) : 0;
    rc = wq_wait_event(wq, sysv_wait_done, w);
    current_proc->wakeup_tick = 0;
    if (w->perm->removed) {
        return -EIDRM;
    }
    if (*w->gen != w->from) {
        return 0;
    }
    return rc != 0 ? -EINTR : -EAGAIN;
}

/** `sysv_sleep` for a message queue's wait, which a signal ends as Linux's
 * ERESTARTNOHAND: a signal that runs no handler restarts the call, and a
 * handler gives EINTR. A semaphore's wait gives EINTR in every case
 * (`sysv_ipc_restartable`). */
static int32_t msg_sleep(wait_queue_t *wq, struct sysv_wait *w)
{
    int32_t rc = sysv_sleep(wq, w);

    if (rc == -EINTR) {
        current_proc->restart_kind = RESTART_NOHAND;
    }
    return rc;
}

/** Count the caller in or out, by `by`, of those that wait on `set`, locked,
 * for the operation `op`. */
static void sem_wait_count(struct sem_set *set, const struct sembuf *op, int by)
{
    struct sem *s = &set->sems[op->num];

    if (op->op == 0) {
        s->zcnt = (uint16_t)(s->zcnt + by);
    } else {
        s->ncnt = (uint16_t)(s->ncnt + by);
    }
    set->waiting += (uint32_t)by;
}

/** Apply `ops` to `set`, sleeping while one must wait as `sem_op` says,
 * with the waiting semaphore's count of waiters raised meanwhile. The caller
 * holds the set and has its lock, with `flags`, which is let go here. */
static int32_t sem_wait_apply(struct sem_set *set, const struct sembuf *ops, uint32_t n,
                              struct sem_undo *u, struct sysv_wait *w, uint32_t flags)
{
    uint32_t blocked;
    int32_t rc;
    int wake = 0;

    for (;;) {
        rc = sem_try(set, ops, n, u, &blocked);
        if (rc == 0) {
            wake = sem_done(set, ops, n);
        }
        if (rc > 0 && (ops[blocked].flg & IPC_NOWAIT)) {
            rc = -EAGAIN;
        }
        if (rc <= 0) {
            break;
        }
        sem_wait_count(set, &ops[blocked], 1);
        w->from = set->gen;
        sysv_unlock(&set->perm, flags);
        rc = sysv_sleep(&set->wq, w);
        flags = sysv_lock(&set->perm);
        sem_wait_count(set, &ops[blocked], -1);
        if (set->perm.removed) {
            rc = -EIDRM;
        }
        if (rc != 0) {
            break;
        }
    }
    sysv_unlock(&set->perm, flags);
    if (wake) {
        wq_wake_all(&set->wq);
    }
    return rc;
}

/** Look up set `id` for `ops` and judge them in Linux's order: the set held
 * and locked with `*flags`, and `*undo` 1 when one has SEM_UNDO; NULL with
 * EINVAL, EFBIG or EACCES in `*rc`, as `sem_op` says. */
static struct sem_set *sem_op_begin(int32_t id, const struct sembuf *ops, uint32_t n, int *undo,
                                    int32_t *rc, uint32_t *flags)
{
    struct sem_set *set = (struct sem_set *)sysv_find(SYSV_SEM, id, flags);
    uint32_t i;
    int alter = 0;

    *undo = 0;
    *rc = set ? 0 : -EINVAL;
    for (i = 0; set && i < n; i++) {
        alter |= ops[i].op != 0;
        *undo |= (ops[i].flg & SEM_UNDO) != 0;
        if (ops[i].num >= set->nsems) {
            *rc = -EFBIG;
        }
    }
    if (*rc == 0 && !sysv_may(&set->perm, alter ? 0222u : 0444u)) {
        *rc = -EACCES;
    }
    if (set && *rc != 0) {
        sysv_unlock(&set->perm, *flags);
        sysv_put(SYSV_SEM, &set->perm);
        set = NULL;
    }
    return set;
}

/**
 * semop and semtimedop: apply the `n` operations at `uops` to set `id` at
 * once, waiting while one cannot be applied unless its IPC_NOWAIT gives
 * EAGAIN, and at most `ticks` ticks when `timed`, EAGAIN after. E2BIG for
 * more than SEMOPM, EINVAL for none or an unknown set, EFBIG for a
 * semaphore past the set's, EACCES for an alteration the caller may not
 * write or a wait it may not read, EIDRM when the set is removed meanwhile,
 * ERANGE and ENOMEM as `sem_try` and `sem_undo_of` give them.
 */
static int32_t sem_op(int32_t id, const void __user *uops, uint32_t n, int timed, uint64_t ticks)
{
    struct sysv_wait w;
    struct sembuf *ops;
    struct sem_set *set;
    struct sem_undo *u = NULL;
    uint32_t flags;
    int32_t rc;
    int undo;

    if (n == 0) {
        return -EINVAL;
    }
    if (n > SEMOPM) {
        return -E2BIG;
    }
    ops = kmalloc(n * sizeof(*ops));
    if (!ops) {
        return -ENOMEM;
    }
    if (copy_from_user(ops, uops, n * sizeof(*ops)) != 0) {
        kfree(ops);
        return -EFAULT;
    }
    w.timed = timed;
    w.target = rtc_ticks_now() + ticks + 1u;
    set = sem_op_begin(id, ops, n, &undo, &rc, &flags);
    if (set && undo) {
        sysv_unlock(&set->perm, flags);
        rc = sem_undo_of(set, &u);
        flags = sysv_lock(&set->perm);
        if (rc == 0 && set->perm.removed) {
            rc = -EIDRM;
        }
        if (rc != 0) {
            sysv_unlock(&set->perm, flags);
        }
    }
    if (rc == 0) {
        w.perm = &set->perm;
        w.gen = &set->gen;
        rc = sem_wait_apply(set, ops, n, u, &w, flags);
    }
    if (set) {
        sysv_put(SYSV_SEM, &set->perm);
    }
    kfree(ops);
    return rc;
}

/* A set's record in each of the layouts of `sysv_rec`. */
union sem_rec {
    struct semid64_ds ds;
    struct ipc32_semid64_ds v;
    struct ipc32_semid_ds o;
};

/** Fill `r` with the record of `set`, locked, in the layout `rec`; its
 * bytes. */
static uint32_t sem_stat_fill(const struct sem_set *set, int rec, union sem_rec *r)
{
    struct ipc64_perm perm;

    k_memset(r, 0, sizeof(*r));
    sysv_perm_out(&set->perm, &perm);
    if (rec == REC_I386) {
        sysv_perm64_out(&perm, &r->v.perm);
        REC_TIME64(&r->v, otime, set->otime);
        REC_TIME64(&r->v, ctime, set->ctime);
        r->v.nsems = set->nsems;
        return sizeof(r->v);
    }
    if (rec == REC_OLD) {
        sysv_perm_old_out(&perm, &r->o.perm);
        r->o.otime = (int32_t)set->otime;
        r->o.ctime = (int32_t)set->ctime;
        r->o.nsems = (uint16_t)set->nsems;
        return sizeof(r->o);
    }
    r->ds.perm = perm;
    IPC_TIME_SET(&r->ds, otime, set->otime);
    IPC_TIME_SET(&r->ds, ctime, set->ctime);
    r->ds.nsems = set->nsems;
    return sizeof(r->ds);
}

/** IPC_INFO and SEM_INFO into `buf`, SEM_INFO with the sets in use as
 * `semusz` and their semaphores as `semaem`; the highest place in use. */
static int32_t sem_info_out(int cmd, void __user *buf)
{
    struct seminfo info;
    int i;

    k_memset(&info, 0, sizeof(info));
    info.semmni = SYSV_SLOTS;
    info.semmsl = (int32_t)SEMMSL;
    info.semmns = SYSV_SLOTS * (int32_t)SEMMSL;
    info.semopm = (int32_t)SEMOPM;
    info.semvmx = SEMVMX;
    info.semaem = SEMAEM;
    info.semmnu = info.semmns;
    info.semume = (int32_t)SEMOPM;
    info.semmap = info.semmns;
    info.semusz = 20;
    for (i = 0; cmd != IPC_INFO && i < SYSV_SLOTS; i++) {
        uint32_t flags;
        struct sem_set *set = (struct sem_set *)sysv_at(SYSV_SEM, i, 0, &flags);

        if (i == 0) {
            info.semusz = info.semaem = 0;
        }
        if (set) {
            info.semusz++;
            info.semaem += (int32_t)set->nsems;
            sysv_unlock(&set->perm, flags);
            sysv_put(SYSV_SEM, &set->perm);
        }
    }
    return copy_to_user(buf, &info, sizeof(info)) != 0 ? -EFAULT : sysv_highest(SYSV_SEM);
}

/** Finish SETVAL or SETALL on `set`, locked with `flags`: the adjustment of
 * semaphore `num`, or of every one when it is negative, is cleared in each
 * process, and once the lock is let go every waiter is woken. */
static void sem_set_done(struct sem_set *set, int num, uint32_t flags)
{
    int wake;

    sem_undo_clear(set, num);
    set->ctime = sysv_now();
    wake = sem_changed(set);
    sysv_unlock(&set->perm, flags);
    if (wake) {
        wq_wake_all(&set->wq);
    }
}

/** Copy the values of `set`, held and not locked, into `vals`, or with `store`
 * set them from it, each with the caller's pid. 0, or -EIDRM for a set that
 * was removed. */
static int32_t sem_values(struct sem_set *set, uint16_t *vals, int store)
{
    uint32_t flags = sysv_lock(&set->perm), i;

    if (set->perm.removed) {
        sysv_unlock(&set->perm, flags);
        return -EIDRM;
    }
    for (i = 0; i < set->nsems; i++) {
        if (store) {
            set->sems[i].val = vals[i];
            set->sems[i].pid = (int32_t)current_proc->tgid;
        } else {
            vals[i] = set->sems[i].val;
        }
    }
    if (store) {
        sem_set_done(set, -1, flags);
    } else {
        sysv_unlock(&set->perm, flags);
    }
    return 0;
}

/** GETALL and SETALL of `set`, held and not locked: every value into the array
 * at `uarr`, or from it. ENOMEM, EFAULT, ERANGE for a value past SEMVMX, and
 * EIDRM for a set removed meanwhile. */
static int32_t sem_all(struct sem_set *set, int cmd, void __user *uarr)
{
    uint32_t bytes = set->nsems * (uint32_t)sizeof(uint16_t), i;
    uint16_t *vals = kmalloc(bytes);
    int32_t rc = 0;

    if (!vals) {
        return -ENOMEM;
    }
    if (cmd == SETALL) {
        rc = copy_from_user(vals, uarr, bytes) != 0 ? -EFAULT : 0;
        for (i = 0; rc == 0 && i < set->nsems; i++) {
            rc = vals[i] > SEMVMX ? -ERANGE : 0;
        }
    }
    if (rc == 0) {
        rc = sem_values(set, vals, cmd == SETALL);
    }
    if (rc == 0 && cmd == GETALL) {
        rc = copy_to_user(uarr, vals, bytes) != 0 ? -EFAULT : 0;
    }
    kfree(vals);
    return rc;
}

/** The per-semaphore commands of semctl on semaphore `num` of `set`, locked
 * with `flags`, which are given back: its value, the last pid and the counts
 * of waiters, and SETVAL, which is ERANGE for a value past SEMVMX. EINVAL for
 * a semaphore past the set's, EACCES for one the caller may not read, or with
 * SETVAL write. */
static int32_t sem_ctl_one(struct sem_set *set, int num, int cmd, uintptr_t arg, uint32_t flags)
{
    struct sem *s;
    int32_t rc;

    if (num < 0 || (uint32_t)num >= set->nsems) {
        rc = -EINVAL;
    } else if (!sysv_may(&set->perm, cmd == SETVAL ? 0222u : 0444u)) {
        rc = -EACCES;
    } else {
        s = &set->sems[num];
        switch (cmd) {
        case GETVAL:
            rc = s->val;
            break;
        case GETPID:
            rc = sysv_pid_seen(s->pid);
            break;
        case GETNCNT:
            rc = s->ncnt;
            break;
        case GETZCNT:
            rc = s->zcnt;
            break;
        default:
            if ((int32_t)arg < 0 || (int32_t)arg > SEMVMX) {
                rc = -ERANGE;
                break;
            }
            s->val = (uint16_t)arg;
            s->pid = (int32_t)current_proc->tgid;
            sem_set_done(set, num, flags);
            return 0;
        }
    }
    sysv_unlock(&set->perm, flags);
    return rc;
}

/** IPC_SET of `set`, held and not locked, for its owner or its maker: the
 * owner, group and bits from the record at `buf`, of the layout `rec`. */
static int32_t sem_set_perm(struct sem_set *set, const void __user *buf, int rec)
{
    struct ipc64_perm perm;
    unsigned long qbytes;
    uint32_t flags;
    int32_t rc;

    if (sysv_set_in(SYSV_SEM, rec, buf, &perm, &qbytes) != 0) {
        return -EFAULT;
    }
    flags = sysv_lock(&set->perm);
    rc = set->perm.removed         ? -EIDRM
         : !sysv_owner(&set->perm) ? -EPERM
                                   : sysv_perm_set(&set->perm, &perm);
    if (rc == 0) {
        set->ctime = sysv_now();
    }
    sysv_unlock(&set->perm, flags);
    return rc;
}

/**
 * semctl: the per-semaphore commands (`sem_ctl_one`), GETALL and SETALL
 * through the array `arg` points at, IPC_STAT, SEM_STAT and SEM_STAT_ANY
 * into the record it points at, the last two by place and returning the
 * id, IPC_SET (`sem_set_perm`), IPC_RMID (`sysv_remove`), and IPC_INFO and
 * SEM_INFO. EINVAL for another command. The records have the layout of
 * `version` (`sysv_rec`).
 */
static int32_t sem_ctl(int32_t id, int num, int cmd, uintptr_t arg, int version)
{
    struct sem_set *set;
    union sem_rec r;
    int rec = sysv_rec(version);
    uint32_t flags, n;
    int32_t rc;

    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == SEM_INFO) {
        return sem_info_out(cmd, (void __user *)arg);
    }
    if (cmd == IPC_RMID) {
        return sysv_remove(SYSV_SEM, id, offsetof(struct sem_set, wq));
    }
    set = (struct sem_set *)sysv_target(SYSV_SEM, id, cmd == SEM_STAT || cmd == SEM_STAT_ANY,
                                        cmd != IPC_STAT && cmd != SEM_STAT, &rc, &flags);
    if (!set) {
        return rc;
    }
    switch (cmd) {
    case IPC_STAT:
    case SEM_STAT:
    case SEM_STAT_ANY:
        n = sem_stat_fill(set, rec, &r);
        sysv_unlock(&set->perm, flags);
        if (copy_to_user((void __user *)arg, &r, n) != 0) {
            rc = -EFAULT;
        } else if (cmd != IPC_STAT) {
            rc = sysv_id(&set->perm);
        }
        break;
    case IPC_SET:
        sysv_unlock(&set->perm, flags);
        rc = sem_set_perm(set, (const void __user *)arg, rec);
        break;
    case GETALL:
    case SETALL:
        rc = sysv_may(&set->perm, cmd == SETALL ? 0222u : 0444u) ? 0 : -EACCES;
        sysv_unlock(&set->perm, flags);
        if (rc == 0) {
            rc = sem_all(set, cmd, (void __user *)arg);
        }
        break;
    case GETVAL:
    case GETPID:
    case GETNCNT:
    case GETZCNT:
    case SETVAL:
        rc = sem_ctl_one(set, num, cmd, arg, flags);
        break;
    default:
        sysv_unlock(&set->perm, flags);
        rc = -EINVAL;
        break;
    }
    sysv_put(SYSV_SEM, &set->perm);
    return rc;
}

/** Move the values of `set` by the adjustments `u` of the ending process
 * `tg`, and take `u` off the set's list, unless the set was removed. */
static void sem_undo_apply(struct sem_set *set, const struct sem_undo *u, const struct tgroup *tg)
{
    struct sem_undo **link;
    uint32_t flags = sysv_lock(&set->perm), i;
    int wake = 0;

    if (!set->perm.removed) {
        for (link = &set->undos; *link != u; link = &(*link)->set_next) {
        }
        *link = u->set_next;
        for (i = 0; i < set->nsems; i++) {
            int32_t v = (int32_t)set->sems[i].val + u->adj[i];

            if (u->adj[i] != 0) {
                set->sems[i].val = (uint16_t)(v < 0 ? 0 : v > SEMVMX ? SEMVMX : v);
                set->sems[i].pid = (int32_t)tg->leader->tgid;
            }
        }
        wake = sem_changed(set);
    }
    sysv_unlock(&set->perm, flags);
    if (wake) {
        wq_wake_all(&set->wq);
    }
}

/** The process's one thread left has the list to itself, but for kcmp's look
 * at its head. */
void sysv_exit(struct tgroup *tg)
{
    struct sem_undo *u;

    while ((u = tg->sem_undo) != NULL) {
        tg->sem_undo = u->next;
        u->next = NULL;
        sem_undo_apply(u->set, u, tg);
        sem_undo_free(u);
    }
}

/* ------------------------------------------------------------------ */
/* Message queues */

#define MSG_NOERROR  010000
#define MSG_EXCEPT   020000
#define MSG_COPY     040000
#define MSG_STAT     11
#define MSG_INFO     12
#define MSG_STAT_ANY 13

/* A message: its type and `size` bytes of text, which follow the record. */
struct msg {
    struct msg *next;
    long type;
    uint32_t size;
};

/* A queue: its messages, oldest first, and the link the next one is stored
 * in; the bytes of text queued, the count of messages and the limit `qbytes`
 * on both; its send, receive and change times in seconds; the pids of the last
 * sender and receiver; and, as a set has, the queue its waiters sleep on, how
 * many there are and a count of changes. */
struct msg_queue {
    struct sysv_perm perm;
    struct msg *head, **tail;
    uint32_t cbytes, qnum, qbytes;
    int64_t stime, rtime, ctime;
    int32_t lspid, lrpid;
    wait_queue_t wq;
    uint32_t waiting;
    uint32_t gen;
};

/* IPC_INFO's and MSG_INFO's struct msginfo. */
struct msginfo {
    int32_t msgpool, msgmap, msgmax, msgmnb, msgmni, msgssz, msgtql;
    uint16_t msgseg;
};

/** Free what the object `p` of `kind` has, whose last reference is gone; its
 * record follows a grace period later (`sysv_put`). */
static void sysv_end(int kind, struct sysv_perm *p)
{
    struct msg *m;

    if (kind == SYSV_SHM) {
        fd_ofd_unref(((struct shm_seg *)p)->ofd);
    } else if (kind == SYSV_SEM) {
        kfree(((struct sem_set *)p)->sems);
    } else {
        while ((m = ((struct msg_queue *)p)->head) != NULL) {
            ((struct msg_queue *)p)->head = m->next;
            kfree(m);
        }
    }
}

/** msgget: the queue of `key`, or a new empty one of MSGMNB bytes made with
 * IPC_CREAT or for IPC_PRIVATE. ENOSPC and ENOMEM as for shmget, and the
 * refusals of `sysv_lookup`. */
static int32_t msg_get(int32_t key, uint32_t flag)
{
    struct msg_queue *q;
    int32_t rc;

    mutex_lock(&ids_lock);
    q = (struct msg_queue *)sysv_lookup(SYSV_MSG, key, flag, &rc);
    if (rc == 0 && q) {
        rc = sysv_id(&q->perm);
    } else if (rc == 0 && !(q = kzalloc(sizeof(*q)))) {
        rc = -ENOMEM;
    } else if (rc == 0) {
        SYSV_PERM_INIT(&q->perm, "sysv_msg");
        q->tail = &q->head;
        q->qbytes = MSGMNB;
        q->ctime = sysv_now();
        wait_queue_init(&q->wq);
        rc = sysv_enter(SYSV_MSG, &q->perm, key, flag);
        if (rc < 0) {
            sysv_put(SYSV_MSG, &q->perm);
        }
    }
    mutex_unlock(&ids_lock);
    return rc;
}

/** The queue whose id is `id`, held and locked with `*flags`, when the caller
 * may use it as `flag` asks; NULL with EINVAL or EACCES in `*rc`. */
static struct msg_queue *msg_hold(int32_t id, uint32_t flag, int32_t *rc, uint32_t *flags)
{
    struct msg_queue *q = (struct msg_queue *)sysv_find(SYSV_MSG, id, flags);

    *rc = !q ? -EINVAL : !sysv_may(&q->perm, flag) ? -EACCES : 0;
    if (q && *rc != 0) {
        sysv_unlock(&q->perm, *flags);
        sysv_put(SYSV_MSG, &q->perm);
        q = NULL;
    }
    return q;
}

/** Note a change of what `q`, locked, holds or may hold: whether somebody
 * waits, whom the caller wakes once it has let the lock go, as `sem_changed`
 * has it. */
static int msg_changed(struct msg_queue *q)
{
    q->gen++;
    return q->waiting != 0;
}

/** Wait for a change of `q`, locked with `*flags`, which the wait lets go and
 * takes back. 0 for a change, -EIDRM when the queue was removed, and -EACCES
 * when the caller may no longer use it as `flag` asks, which Linux judges at
 * each turn (do_msgsnd, do_msgrcv); -EINTR. */
static int32_t msg_wait(struct msg_queue *q, uint32_t flag, uint32_t *flags)
{
    struct sysv_wait w;
    int32_t rc;

    w.perm = &q->perm;
    w.gen = &q->gen;
    w.from = q->gen;
    w.timed = 0;
    w.target = 0;
    q->waiting++;
    sysv_unlock(&q->perm, *flags);
    rc = msg_sleep(&q->wq, &w);
    *flags = sysv_lock(&q->perm);
    q->waiting--;
    if (q->perm.removed) {
        return -EIDRM;
    }
    return rc == 0 && !sysv_may(&q->perm, flag) ? -EACCES : rc;
}

/** Let go of `q`, held and locked with `flags`, and wake its waiters when
 * `wake`. */
static void msg_done(struct msg_queue *q, uint32_t flags, int wake)
{
    sysv_unlock(&q->perm, flags);
    if (wake) {
        wq_wake_all(&q->wq);
    }
    sysv_put(SYSV_MSG, &q->perm);
}

/** The bytes of the type before a message's text in the caller's
 * msgbuf: a long, which an i386 call on x86-64 has in 32 bits. */
static uint32_t msg_type_bytes(void)
{
    if (sysv_compat()) {
        return (uint32_t)sizeof(struct ipc32_msgbuf);
    }
    return (uint32_t)sizeof(long);
}

/** Read the type of the caller's message at `umsg` into `*type`, an i386
 * call's sign-extended. 0 or -EFAULT. */
static int32_t msg_type_get(const void __user *umsg, long *type)
{
    struct ipc32_msgbuf head;

    if (!sysv_compat()) {
        return copy_from_user(type, umsg, sizeof(*type)) != 0 ? -EFAULT : 0;
    }
    if (copy_from_user(&head, umsg, sizeof(head)) != 0) {
        return -EFAULT;
    }
    *type = head.mtype;
    return 0;
}

/**
 * msgsnd: append the message at `umsg`, a long type of at least 1 and
 * `size` bytes of text, to queue `id`, waiting while the queue's bytes or
 * its count of messages would pass its limit, unless IPC_NOWAIT gives
 * EAGAIN. EINVAL for a size past MSGMAX, a type below 1 or no such queue,
 * EACCES when the caller may not write the queue, EIDRM when it is removed
 * meanwhile, EINTR for a signal, and ENOMEM and EFAULT.
 */
static int32_t msg_snd(int32_t id, const void __user *umsg, uint32_t size, uint32_t flag)
{
    struct msg_queue *q;
    struct msg *m;
    uint32_t flags = 0;
    int32_t rc = 0;
    int wake = 0;

    if (size > MSGMAX) {
        return -EINVAL;
    }
    m = kmalloc(sizeof(*m) + size);
    if (!m) {
        return -ENOMEM;
    }
    if (msg_type_get(umsg, &m->type) != 0 ||
        copy_from_user(m + 1, (const char __user *)umsg + msg_type_bytes(), size) != 0) {
        kfree(m);
        return -EFAULT;
    }
    m->size = size;
    m->next = NULL;
    q = m->type < 1 ? NULL : msg_hold(id, 0222u, &rc, &flags);
    if (!q) {
        kfree(m);
        return rc != 0 ? rc : -EINVAL;
    }
    while (rc == 0 && (q->cbytes + size > q->qbytes || q->qnum + 1 > q->qbytes)) {
        rc = (flag & IPC_NOWAIT) ? -EAGAIN : msg_wait(q, 0222u, &flags);
    }
    if (rc == 0) {
        *q->tail = m;
        q->tail = &m->next;
        q->cbytes += size;
        q->qnum++;
        q->lspid = (int32_t)current_proc->tgid;
        q->stime = sysv_now();
        wake = msg_changed(q);
    }
    msg_done(q, flags, wake);
    if (rc != 0) {
        kfree(m);
    }
    return rc;
}

/** The link to the message of `q`, locked, that msgrcv takes for `type` and
 * `flag`: the first for 0, the first of `type` or with MSG_EXCEPT not of it for
 * a positive one, and the first of the lowest type up to -`type` for a negative
 * one; NULL for none. */
static struct msg **msg_pick(struct msg_queue *q, long type, uint32_t flag)
{
    struct msg **link, **best = NULL;

    for (link = &q->head; *link; link = &(*link)->next) {
        long t = (*link)->type;

        if (type == 0 || (type > 0 && ((flag & MSG_EXCEPT) ? t != type : t == type))) {
            return link;
        }
        if (type < 0 && t <= -type && (!best || t < (*best)->type)) {
            best = link;
        }
    }
    return best;
}

/** Copy `m` out to `umsg`, its text cut to `size` bytes; the bytes of text
 * copied, or -EFAULT. */
static int32_t msg_copy_out(const struct msg *m, void __user *umsg, uint32_t size)
{
    uint32_t n = m->size < size ? m->size : size;
    struct ipc32_msgbuf head;
    int32_t rc;

    head.mtype = (int32_t)m->type;
    rc = sysv_compat() ? copy_to_user(umsg, &head, sizeof(head))
                       : copy_to_user(umsg, &m->type, sizeof(m->type));
    if (rc != 0 || copy_to_user((char __user *)umsg + msg_type_bytes(), m + 1, n) != 0) {
        return -EFAULT;
    }
    return (int32_t)n;
}

/**
 * msgrcv: take the message `msg_pick` finds in queue `id`, its type and at
 * most `size` bytes of its text, into `umsg`, waiting while there is none
 * unless IPC_NOWAIT gives ENOMSG. A longer message is E2BIG and stays
 * unless MSG_NOERROR cuts it. MSG_COPY is ENOSYS, as from a Linux built
 * without checkpoint and restore. Returns the bytes of text, or -EINVAL for
 * a negative size or no such queue, -EACCES when the caller may not read
 * the queue, -EIDRM when it is removed meanwhile, -EINTR, or -EFAULT for a
 * buffer that cannot be written, with the message taken all the same, since
 * the copy comes after the queue is let go, as in Linux's do_msgrcv.
 */
static int32_t msg_rcv(int32_t id, void __user *umsg, int32_t size, long type, uint32_t flag)
{
    struct msg_queue *q;
    struct msg **link = NULL, *m = NULL;
    uint32_t flags = 0;
    int32_t rc = 0;
    int wake = 0;

    if (size < 0) {
        return -EINVAL;
    }
    if (flag & MSG_COPY) {
        return -ENOSYS;
    }
    q = msg_hold(id, 0444u, &rc, &flags);
    if (!q) {
        return rc;
    }
    while (rc == 0 && !(link = msg_pick(q, type, flag))) {
        rc = (flag & IPC_NOWAIT) ? -ENOMSG : msg_wait(q, 0444u, &flags);
    }
    if (rc == 0 && (*link)->size > (uint32_t)size && !(flag & MSG_NOERROR)) {
        rc = -E2BIG;
    }
    if (rc == 0) {
        m = *link;
        *link = m->next;
        if (!m->next) {
            q->tail = link;
        }
        q->cbytes -= m->size;
        q->qnum--;
        q->lrpid = (int32_t)current_proc->tgid;
        q->rtime = sysv_now();
        wake = msg_changed(q);
    }
    msg_done(q, flags, wake);
    if (m) {
        rc = msg_copy_out(m, umsg, (uint32_t)size);
        kfree(m);
    }
    return rc;
}

/* A queue's record in each of the layouts of `sysv_rec`. */
union msg_rec {
    struct msqid64_ds ds;
    struct ipc32_msqid64_ds v;
    struct ipc32_msqid_ds o;
};

/** Fill the old record `o` of `q`. Its 16-bit counts are cut at 65535 and the
 * whole ones put beside them, as i386's kernel writes it; Linux's compat call
 * cuts them to their low bits and leaves the whole ones 0. */
static void msg_stat_old(const struct msg_queue *q, struct ipc32_msqid_ds *o)
{
    o->stime = (int32_t)q->stime;
    o->rtime = (int32_t)q->rtime;
    o->ctime = (int32_t)q->ctime;
    o->cbytes = (uint16_t)q->cbytes;
    o->qnum = (uint16_t)q->qnum;
    o->qbytes = (uint16_t)q->qbytes;
    if (!sysv_compat()) {
        o->cbytes = q->cbytes > 0xFFFFu ? 0xFFFFu : (uint16_t)q->cbytes;
        o->qnum = q->qnum > 0xFFFFu ? 0xFFFFu : (uint16_t)q->qnum;
        o->qbytes = q->qbytes > 0xFFFFu ? 0xFFFFu : (uint16_t)q->qbytes;
        o->lcbytes = q->cbytes;
        o->lqbytes = q->qbytes;
    }
}

/** Fill `r` with the record of `q`, locked, in the layout `rec`; its bytes. */
static uint32_t msg_stat_fill(const struct msg_queue *q, int rec, union msg_rec *r)
{
    struct ipc64_perm perm;
    int32_t lspid = sysv_pid_seen(q->lspid), lrpid = sysv_pid_seen(q->lrpid);

    k_memset(r, 0, sizeof(*r));
    sysv_perm_out(&q->perm, &perm);
    if (rec == REC_I386) {
        sysv_perm64_out(&perm, &r->v.perm);
        REC_TIME64(&r->v, stime, q->stime);
        REC_TIME64(&r->v, rtime, q->rtime);
        REC_TIME64(&r->v, ctime, q->ctime);
        r->v.cbytes = q->cbytes;
        r->v.qnum = q->qnum;
        r->v.qbytes = q->qbytes;
        r->v.lspid = lspid;
        r->v.lrpid = lrpid;
        return sizeof(r->v);
    }
    if (rec == REC_OLD) {
        sysv_perm_old_out(&perm, &r->o.perm);
        msg_stat_old(q, &r->o);
        r->o.lspid = (uint16_t)lspid;
        r->o.lrpid = (uint16_t)lrpid;
        return sizeof(r->o);
    }
    r->ds.perm = perm;
    IPC_TIME_SET(&r->ds, stime, q->stime);
    IPC_TIME_SET(&r->ds, rtime, q->rtime);
    IPC_TIME_SET(&r->ds, ctime, q->ctime);
    r->ds.cbytes = q->cbytes;
    r->ds.qnum = q->qnum;
    r->ds.qbytes = q->qbytes;
    r->ds.lspid = lspid;
    r->ds.lrpid = lrpid;
    return sizeof(r->ds);
}

/** IPC_INFO and MSG_INFO into `buf`, MSG_INFO with the queues in use as
 * `msgpool`, their messages as `msgmap` and their bytes as `msgtql`; the
 * highest place in use. */
static int32_t msg_info_out(int cmd, void __user *buf)
{
    struct msginfo info;
    int i;

    k_memset(&info, 0, sizeof(info));
    info.msgmax = (int32_t)MSGMAX;
    info.msgmnb = (int32_t)MSGMNB;
    info.msgmni = SYSV_SLOTS;
    info.msgssz = 16;
    info.msgseg = 0xFFFF;
    info.msgpool = SYSV_SLOTS * (int32_t)MSGMNB / 1024;
    info.msgmap = info.msgtql = (int32_t)MSGMNB;
    for (i = 0; cmd != IPC_INFO && i < SYSV_SLOTS; i++) {
        uint32_t flags;
        struct msg_queue *q = (struct msg_queue *)sysv_at(SYSV_MSG, i, 0, &flags);

        if (i == 0) {
            info.msgpool = info.msgmap = info.msgtql = 0;
        }
        if (q) {
            info.msgpool++;
            info.msgmap += (int32_t)q->qnum;
            info.msgtql += (int32_t)q->cbytes;
            msg_done(q, flags, 0);
        }
    }
    return copy_to_user(buf, &info, sizeof(info)) != 0 ? -EFAULT : sysv_highest(SYSV_MSG);
}

/** IPC_SET of `q`, held and not locked, for its owner or its maker: the owner,
 * group, bits and byte limit from the record at `buf`, of the layout `rec`, a
 * limit past MSGMNB needing CAP_SYS_RESOURCE. The waiters are woken, as Linux
 * wakes them for the new limit and rights. */
static int32_t msg_set(struct msg_queue *q, const void __user *buf, int rec)
{
    struct ipc64_perm perm;
    unsigned long qbytes = 0;
    uint32_t flags;
    int32_t rc;
    int wake = 0;

    if (sysv_set_in(SYSV_MSG, rec, buf, &perm, &qbytes) != 0) {
        return -EFAULT;
    }
    flags = sysv_lock(&q->perm);
    if (q->perm.removed) {
        rc = -EIDRM;
    } else if (!sysv_owner(&q->perm) ||
               (qbytes > MSGMNB && !proc_capable(current_proc, CAP_SYS_RESOURCE))) {
        rc = -EPERM;
    } else {
        rc = sysv_perm_set(&q->perm, &perm);
    }
    if (rc == 0) {
        q->qbytes = USER_LEN32(qbytes);
        q->ctime = sysv_now();
        wake = msg_changed(q);
    }
    sysv_unlock(&q->perm, flags);
    if (wake) {
        wq_wake_all(&q->wq);
    }
    return rc;
}

/** msgctl: IPC_STAT, MSG_STAT and MSG_STAT_ANY, IPC_SET and IPC_RMID, and
 * IPC_INFO and MSG_INFO, as semctl has them, with records of the layout of
 * `version` (`sysv_rec`). */
static int32_t msg_ctl(int32_t id, int cmd, void __user *buf, int version)
{
    struct msg_queue *q;
    union msg_rec r;
    int rec = sysv_rec(version);
    uint32_t flags, n;
    int32_t rc;

    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == MSG_INFO) {
        return msg_info_out(cmd, buf);
    }
    if (cmd == IPC_RMID) {
        return sysv_remove(SYSV_MSG, id, offsetof(struct msg_queue, wq));
    }
    q = (struct msg_queue *)sysv_target(SYSV_MSG, id, cmd == MSG_STAT || cmd == MSG_STAT_ANY,
                                        cmd != IPC_STAT && cmd != MSG_STAT, &rc, &flags);
    if (!q) {
        return rc;
    }
    switch (cmd) {
    case IPC_STAT:
    case MSG_STAT:
    case MSG_STAT_ANY:
        n = msg_stat_fill(q, rec, &r);
        sysv_unlock(&q->perm, flags);
        if (copy_to_user(buf, &r, n) != 0) {
            rc = -EFAULT;
        } else if (cmd != IPC_STAT) {
            rc = sysv_id(&q->perm);
        }
        break;
    case IPC_SET:
        sysv_unlock(&q->perm, flags);
        rc = msg_set(q, buf, rec);
        break;
    default:
        sysv_unlock(&q->perm, flags);
        rc = -EINVAL;
        break;
    }
    sysv_put(SYSV_MSG, &q->perm);
    return rc;
}

/* ------------------------------------------------------------------ */
/* The calls */

/* ipc(2)'s calls. */
#define SEMOP      1
#define SEMGET     2
#define SEMCTL     3
#define SEMTIMEDOP 4
#define MSGSND     11
#define MSGRCV     12
#define MSGGET     13
#define MSGCTL     14
#define SHMAT      21
#define SHMDT      22
#define SHMGET     23
#define SHMCTL     24

/** The ticks of the relative 32-bit timespec at `uts`, the form ipc's
 * semtimedop takes, into `*ticks`; EINVAL for a negative or malformed one. */
static int32_t sysv_ticks32(const void __user *uts, uint64_t *ticks)
{
    int32_t ts[2];

    if (copy_from_user(ts, uts, sizeof(ts)) != 0) {
        return -EFAULT;
    }
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) {
        return -EINVAL;
    }
    *ticks = tick_span(ts[0], (uint32_t)ts[1]);
    return 0;
}

/** ipc's SEMTIMEDOP and SEMOP: the operations and the optional relative
 * timeout at `uts`. */
static int32_t sem_timed(int32_t id, const void __user *uops, uint32_t n, const void __user *uts)
{
    uint64_t ticks = 0;
    int32_t rc = uts ? sysv_ticks32(uts, &ticks) : 0;

    return rc != 0 ? rc : sem_op(id, uops, n, uts != NULL, ticks);
}

/** ipc's SHMAT, which stores the address at `third`, a 32-bit word, and
 * returns 0. */
static int32_t shm_at_ipc(int32_t id, uintptr_t addr, uint32_t flag, void __user *third)
{
    uintptr_t base;
    uint32_t base32;
    int32_t rc = shm_at(id, addr, flag, &base);

    base32 = (uint32_t)base;
    if (rc == 0 && copy_to_user(third, &base32, sizeof(base32)) != 0) {
        rc = -EFAULT;
    }
    return rc;
}

/** ipc's MSGRCV: version 0 has the buffer and the type in a pair at `ptr`,
 * Linux's ipc_kludge of two 32-bit words, version 1 the buffer at `ptr`
 * and the type in `fifth`. */
static int32_t msg_rcv_ipc(int version, int32_t id, int32_t size, uint32_t flag, void __user *ptr,
                           long fifth)
{
    struct ipc32_kludge kludge;

    if (version != 0) {
        return msg_rcv(id, ptr, size, fifth, flag);
    }
    if (!ptr) {
        return -EINVAL;
    }
    if (copy_from_user(&kludge, ptr, sizeof(kludge)) != 0) {
        return -EFAULT;
    }
    return msg_rcv(id, (void __user *)(uintptr_t)kludge.msgp, size, kludge.msgtyp, flag);
}

/**
 * ipc(2), i386's one call to every System V object, on i686 and from an
 * i386 program on x86-64. The low 16 bits of the first argument choose the
 * operation and the high 16 bits its version; the rest, `first`, `second`,
 * `third`, `ptr` and `fifth` as Linux names them, are the operation's, as
 * the C library passes them, 32-bit words. SEMCTL reads its last argument,
 * a 32-bit word, through `ptr`; SHMAT stores the address as a 32-bit word
 * at `third`, and its version 1, Linux's iBCS2 entry, is EINVAL; MSGRCV's
 * versions are `msg_rcv_ipc`'s. A control command without IPC_64 reads and
 * writes the old records (`sysv_rec`). ENOSYS for an unknown operation.
 */
long sys_ipc(struct isr_params *params)
{
    uint32_t call = SC_ARG(params, 0) & 0xFFFFu;
    int version = (int)(SC_ARG(params, 0) >> 16);
    int32_t first = (int32_t)SC_ARG(params, 1);
    uint32_t second = (uint32_t)SC_ARG(params, 2);
    uintptr_t third = SC_ARG(params, 3), ptr = SC_ARG(params, 4);
    uint32_t arg;

    switch (call) {
    case SEMOP:
        return sem_timed(first, (const void __user *)ptr, second, NULL);
    case SEMTIMEDOP:
        return sem_timed(first, (const void __user *)ptr, second,
                         (const void __user *)SC_ARG(params, 5));
    case SEMGET:
        return sem_get(first, (int32_t)second, (uint32_t)third);
    case SEMCTL:
        if (!ptr) {
            return -EINVAL;
        }
        if (copy_from_user(&arg, (const void __user *)ptr, sizeof(arg)) != 0) {
            return -EFAULT;
        }
        return sem_ctl(first, (int)second, (int)third, arg, (int)third & IPC_64);
    case MSGSND:
        return msg_snd(first, (const void __user *)ptr, second, (uint32_t)third);
    case MSGRCV:
        return msg_rcv_ipc(version, first, (int32_t)second, (uint32_t)third, (void __user *)ptr,
                           (int32_t)SC_ARG(params, 5));
    case MSGGET:
        return msg_get(first, second);
    case MSGCTL:
        return msg_ctl(first, (int)second, (void __user *)ptr, (int)second & IPC_64);
    case SHMAT:
        return version == 1 ? -EINVAL : shm_at_ipc(first, ptr, second, (void __user *)third);
    case SHMDT:
        return shm_dt(ptr);
    case SHMGET:
        return shm_get(first, second, (uint32_t)third);
    case SHMCTL:
        return shm_ctl(first, (int)second, (void __user *)ptr, (int)second & IPC_64);
    default:
        return -ENOSYS;
    }
}

int sysv_ipc_restartable(const struct isr_params *params)
{
    uint32_t call = SC_ARG(params, 0) & 0xFFFFu;

    return call != SEMOP && call != SEMTIMEDOP;
}

/** semop(2), which x86-64 alone has, takes the set, the operations and their
 * count, and waits with no time limit (`sem_op`). */
long sys_semop(struct isr_params *params)
{
    return sem_op((int32_t)SC_ARG(params, 0), (const void __user *)SC_ARG(params, 1),
                  USER_LEN32(SC_ARG(params, 2)), 0, 0);
}

/** semget(2) takes the key, the count and the flags (`sem_get`). */
long sys_semget(struct isr_params *params)
{
    return sem_get((int32_t)SC_ARG(params, 0), (int32_t)SC_ARG(params, 1),
                   (uint32_t)SC_ARG(params, 2));
}

/** semctl(2) takes the set, the semaphore, the command and the semun value
 * (`sem_ctl`). */
long sys_semctl(struct isr_params *params)
{
    return sem_ctl((int32_t)SC_ARG(params, 0), (int)SC_ARG(params, 1), (int)SC_ARG(params, 2),
                   SC_ARG(params, 3), IPC_64);
}

/** shmget(2) takes the key, the size and the flags (`shm_get`). */
long sys_shmget(struct isr_params *params)
{
    return shm_get((int32_t)SC_ARG(params, 0), (size_t)SC_ARG(params, 1),
                   (uint32_t)SC_ARG(params, 2));
}

/** shmctl(2) takes the segment, the command and the buffer (`shm_ctl`). */
long sys_shmctl(struct isr_params *params)
{
    return shm_ctl((int32_t)SC_ARG(params, 0), (int)SC_ARG(params, 1),
                   (void __user *)SC_ARG(params, 2), IPC_64);
}

/** shmat(2) takes the segment, the address and the flags, and returns the
 * address of the attachment or -errno (`shm_at`). */
long sys_shmat(struct isr_params *params)
{
    uintptr_t base;
    int32_t rc =
        shm_at((int32_t)SC_ARG(params, 0), SC_ARG(params, 1), (uint32_t)SC_ARG(params, 2), &base);

    return rc != 0 ? rc : (long)base;
}

/** shmdt(2) takes the address of the attachment (`shm_dt`). */
long sys_shmdt(struct isr_params *params)
{
    return shm_dt(SC_ARG(params, 0));
}

/** msgget(2) takes the key and the flags (`msg_get`). */
long sys_msgget(struct isr_params *params)
{
    return msg_get((int32_t)SC_ARG(params, 0), (uint32_t)SC_ARG(params, 1));
}

/** msgsnd(2) takes the queue, the message, the size of its text and the
 * flags (`msg_snd`); a size past 32 bits saturates and is EINVAL. */
long sys_msgsnd(struct isr_params *params)
{
    return msg_snd((int32_t)SC_ARG(params, 0), (const void __user *)SC_ARG(params, 1),
                   USER_LEN32(SC_ARG(params, 2)), (uint32_t)SC_ARG(params, 3));
}

/** msgrcv(2) takes the queue, the buffer, the capacity of its text, the
 * type and the flags (`msg_rcv`). The capacity is a `size_t`: one whose
 * long is negative is EINVAL, as Linux has it, and one past the int's range
 * is the most an int holds, since no message is that long. An i386 call on
 * x86-64 has the capacity and the type in 32 bits, sign-extended. */
long sys_msgrcv(struct isr_params *params)
{
    long size = (long)SC_ARG(params, 2);
    long type = (long)SC_ARG(params, 3);

    if (sysv_compat()) {
        size = (int32_t)SC_ARG(params, 2);
        type = (int32_t)SC_ARG(params, 3);
    }
    return msg_rcv((int32_t)SC_ARG(params, 0), (void __user *)SC_ARG(params, 1),
                   size < 0             ? -1
                   : size > 0x7FFFFFFFL ? 0x7FFFFFFF
                                        : (int32_t)size,
                   type, (uint32_t)SC_ARG(params, 4));
}

/** msgctl(2) takes the queue, the command and the buffer (`msg_ctl`). */
long sys_msgctl(struct isr_params *params)
{
    return msg_ctl((int32_t)SC_ARG(params, 0), (int)SC_ARG(params, 1),
                   (void __user *)SC_ARG(params, 2), IPC_64);
}

/**
 * semtimedop with a 64-bit timespec: i686's semtimedop_time64 and x86-64's
 * semtimedop, and the semtimedop_time64 of an i386 program on x86-64, whose
 * nanoseconds' high word is ignored, as Linux's get_timespec64 ignores it.
 * It takes the set, the operations, their count and a relative timeout,
 * none when NULL (`sem_op`); EINVAL for a negative or malformed timeout,
 * EFAULT for one it cannot read.
 */
long sys_semtimedop_time64(struct isr_params *params)
{
    int64_t ts[2];
    uint64_t ticks = 0;

    if (SC_ARG(params, 3)) {
        if (copy_from_user(ts, (const void __user *)SC_ARG(params, 3), sizeof(ts)) != 0) {
            return -EFAULT;
        }
        if (sysv_compat()) {
            ts[1] = (int64_t)(uint32_t)ts[1];
        }
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) {
            return -EINVAL;
        }
        ticks = tick_span(ts[0], (uint32_t)ts[1]);
    }
    /* A count past 32 bits saturates, past SEMOPM as it is, and is E2BIG. */
    return sem_op((int32_t)SC_ARG(params, 0), (const void __user *)SC_ARG(params, 1),
                  USER_LEN32(SC_ARG(params, 2)), SC_ARG(params, 3) != 0, ticks);
}

int sysv_row_at(int kind, int i, struct sysv_row *row)
{
    struct sysv_perm *p;
    uint32_t flags;

    if (i >= SYSV_SLOTS) {
        return -1;
    }
    if (kind == SYSV_SHM && i == 0) {
        shm_reap();
    }
    p = sysv_at(kind, i, 0, &flags);
    if (!p) {
        return 0;
    }
    k_memset(row, 0, sizeof(*row));
    row->key = p->key;
    row->id = sysv_id(p);
    row->mode = p->mode;
    row->uid = uid_seen(p->uid);
    row->gid = gid_seen(p->gid);
    row->cuid = uid_seen(p->cuid);
    row->cgid = gid_seen(p->cgid);
    if (kind == SYSV_SHM) {
        const struct shm_seg *s = (const struct shm_seg *)p;

        row->a = (uint32_t)s->size == s->size ? (uint32_t)s->size : 0xFFFFFFFFu;
        row->rss = (uint64_t)shm_mem(s)->held * 4096u;
        row->swap = (uint64_t)shm_mem(s)->swapped * 4096u;
        row->b = (uint32_t)sysv_pid_seen(s->cpid);
        row->c = (uint32_t)sysv_pid_seen(s->lpid);
        row->t0 = s->atime;
        row->t1 = s->dtime;
        row->t2 = s->ctime;
    } else if (kind == SYSV_SEM) {
        const struct sem_set *set = (const struct sem_set *)p;

        row->a = set->nsems;
        row->t0 = set->otime;
        row->t1 = set->ctime;
    } else {
        const struct msg_queue *q = (const struct msg_queue *)p;

        row->a = q->cbytes;
        row->b = q->qnum;
        row->c = (uint32_t)sysv_pid_seen(q->lspid);
        row->e = (uint32_t)sysv_pid_seen(q->lrpid);
        row->t0 = q->stime;
        row->t1 = q->rtime;
        row->t2 = q->ctime;
    }
    sysv_unlock(p, flags);
    if (kind == SYSV_SHM) {
        row->d = shm_attaches(shm_mem((const struct shm_seg *)p));
    }
    sysv_put(kind, p);
    return 1;
}

/**
 * The namespace's segments are marked removed and moved to `ipc_gone`,
 * where no lookup finds them, and `shm_reap` frees each once no attachment
 * is left; its sets and queues are removed as IPC_RMID removes one, their
 * sleepers woken with EIDRM; and its POSIX queues lose their names
 * (`mq_ns_gone`).
 */
void ipc_ns_gone(struct ipcns *ns)
{
    static const size_t queues[3] = {0, offsetof(struct sem_set, wq),
                                     offsetof(struct msg_queue, wq)};
    struct sysv_perm *p;
    uint32_t flags;
    int kind, i;

    mutex_lock(&ids_lock);
    for (kind = SYSV_SHM; kind <= SYSV_MSG; kind++) {
        for (i = 0; i < SYSV_SLOTS; i++) {
            p = tables[kind][i];
            if (!p || p->ns != ns) {
                continue;
            }
            flags = sysv_lock(p);
            if (kind == SYSV_SHM) {
                shm_doom((struct shm_seg *)p);
                p->ns = &ipc_gone;
            } else {
                sysv_leave(kind, p);
            }
            sysv_unlock(p, flags);
            if (kind != SYSV_SHM) {
                wq_wake_all((wait_queue_t *)(void *)((char *)p + queues[kind]));
                sysv_put(kind, p);
            }
        }
    }
    mutex_unlock(&ids_lock);
    shm_reap();
    mq_ns_gone(ns);
}

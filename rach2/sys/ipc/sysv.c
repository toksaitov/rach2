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
 * queue are in the heap. A caller that sleeps on a set or a queue holds a
 * reference to it, so removing it wakes the sleeper with EIDRM rather than
 * freeing what it waits on.
 */

#include "../arch/uabi.h"
#include "ipc32.h"
#include "sysv.h"
#include "mqueue.h"

#include "../irq.h"
#include "../rtc.h"
#include "../proc/process.h"
#include "../proc/smp.h"
#include "../proc/tgroup.h"
#include "../proc/ns.h"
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

/* The permissions every object begins with. `mode` has the nine bits and,
 * for a segment, SHM_DEST once it is removed. `seq` and `place` make the id
 * (`sysv_id`). `refs` counts the table's reference to a set or a queue and
 * each sleeper's; `removed` is set when the object leaves its table. `ns`
 * is the IPC namespace it was made in (proc/ns.h), which alone sees it, and
 * `ipc_gone` for a segment its namespace's end left attached. */
struct sysv_perm {
    int32_t key;
    uint32_t uid, gid, cuid, cgid;
    uint32_t mode;
    uint32_t seq;
    int place;
    uint32_t refs;
    int removed;
    const struct ipcns *ns;
};

/* The namespace of the segments an IPC namespace's end left attached, which
 * no process is in. */
static struct ipcns ipc_gone;

/* The objects of each kind by place, and each kind's next sequence
 * number. */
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
 * Whether the caller may use `p` as the low nine bits of `flag` ask, Linux's
 * ipcperms: the owner's or the creator's bits for either user, else the
 * group's for either group, else the others'; a caller holding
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

/** Whether the caller owns or made `p`, or is privileged: who may set and
 * remove it. */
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

/** The object of `kind` whose id is `id` in the caller's IPC namespace, or
 * NULL. */
static struct sysv_perm *sysv_find(int kind, int32_t id)
{
    struct sysv_perm *p;

    if (id < 0) {
        return NULL;
    }
    p = tables[kind][(uint32_t)id % SYSV_SEQ < SYSV_SLOTS ? (uint32_t)id % SYSV_SEQ : 0];
    return p && (uint32_t)id % SYSV_SEQ < SYSV_SLOTS && sysv_id(p) == id && sysv_mine(p) ? p : NULL;
}

/** The object of `kind` with key `key` in the caller's IPC namespace, not
 * removed, or NULL. */
static struct sysv_perm *sysv_find_key(int kind, int32_t key)
{
    int i;

    for (i = 0; i < SYSV_SLOTS; i++) {
        struct sysv_perm *p = tables[kind][i];

        if (p && !p->removed && p->key == key && sysv_mine(p)) {
            return p;
        }
    }
    return NULL;
}

/** Enter `p`, of `kind`, made by the caller with key `key` and the nine
 * bits of `flag`, in a free place; its id, or -ENOSPC with none free. */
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
    tables[kind][i] = p;
    return sysv_id(p);
}

/** Take `p` out of its kind's table; it is freed by whoever drops its last
 * reference, the table's included. */
static void sysv_leave(int kind, struct sysv_perm *p)
{
    tables[kind][p->place] = NULL;
    p->removed = 1;
}

/**
 * The lookup the three get calls share, Linux's ipcget: an existing object
 * of `key` unless the key is IPC_PRIVATE, refused with EEXIST under
 * IPC_CREAT|IPC_EXCL and EACCES when `flag` asks more than the caller may;
 * NULL with -ENOENT in `*rc` when there is none and IPC_CREAT is not given,
 * and NULL with 0 when one is to be made.
 */
static struct sysv_perm *sysv_lookup(int kind, int32_t key, uint32_t flag, int32_t *rc)
{
    struct sysv_perm *p = key == IPC_PRIVATE ? NULL : sysv_find_key(kind, key);

    *rc = 0;
    if (!p) {
        if (key != IPC_PRIVATE && !(flag & IPC_CREAT)) {
            *rc = -ENOENT;
        }
        return NULL;
    }
    if ((flag & IPC_CREAT) && (flag & IPC_EXCL)) {
        *rc = -EEXIST;
    } else if (!sysv_may(p, flag)) {
        *rc = -EACCES;
    }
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

/** IPC_SET's change of `p` from `in`: the owner, the group and the nine
 * bits. 0, or -EINVAL for an id the caller's user namespace does not map. */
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
    int32_t i;

    for (i = SYSV_SLOTS - 1; i > 0 && !(tables[kind][i] && sysv_mine(tables[kind][i])); i--) {
    }
    return i;
}

/**
 * The object a control command is for: by id, or by place for the STAT
 * commands that take one (`by_place`), which the caller may read unless
 * `any`. NULL with the error in `*rc`: EINVAL for an id or a place with no
 * object, EACCES when the caller may not read it.
 */
static struct sysv_perm *sysv_target(int kind, int32_t id, int by_place, int any, int32_t *rc)
{
    struct sysv_perm *p;

    if (by_place) {
        p = id >= 0 && id < SYSV_SLOTS ? tables[kind][id] : NULL;
        p = p && sysv_mine(p) ? p : NULL;
    } else {
        p = sysv_find(kind, id);
    }
    *rc = !p ? -EINVAL : !any && !sysv_may(p, 0444) ? -EACCES : 0;
    return *rc == 0 ? p : NULL;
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

/* A segment: its size in bytes, the open file description of its tmpfs
 * file, its attach, detach and change times in seconds, and the pids of its
 * creator and its last operator. */
struct shm_seg {
    struct sysv_perm perm;
    size_t size;
    struct open_file *ofd;
    int64_t atime, dtime, ctime;
    int32_t cpid, lpid;
    /* The callers counting the segment's attachments, which may sleep and
     * let the big lock go (`shm_nattch`); the segment is not freed while
     * any counts. */
    uint32_t counting;
};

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

/** The attachments of `s` (`shm_attaches`), with `s` kept from a free
 * across the count, which may sleep: the caller may use `s` after. */
static uint32_t shm_nattch(struct shm_seg *s)
{
    uint32_t n;

    s->counting++;
    n = shm_attaches(shm_mem(s));
    s->counting--;
    return n;
}

/** Free `s`, which no table and no caller has. */
static void shm_free(struct shm_seg *s)
{
    fd_ofd_unref(s->ofd);
    kfree(s);
}

/**
 * Free each removed segment that has no attachment left. Linux frees one at
 * its last detach; here no hook runs when an address space ends, so the
 * segment is freed at the next call that reads the table.
 */
static void shm_reap(void)
{
    int i;

    for (i = 0; i < SYSV_SLOTS; i++) {
        struct shm_seg *s = (struct shm_seg *)tables[SYSV_SHM][i];

        if (s && (s->perm.mode & SHM_DEST) && shm_nattch(s) == 0 && s->counting == 0) {
            sysv_leave(SYSV_SHM, &s->perm);
            shm_free(s);
        }
    }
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
    s = (struct shm_seg *)sysv_lookup(SYSV_SHM, key, flag, &rc);
    if (rc != 0) {
        return rc;
    }
    if (s) {
        return size > s->size ? -EINVAL : sysv_id(&s->perm);
    }
    if (size < SHMMIN || size > SHMMAX) {
        return -EINVAL;
    }
    s = shm_new(size, flag);
    if (!s) {
        return -ENOMEM;
    }
    rc = sysv_enter(SYSV_SHM, &s->perm, key, flag);
    if (rc < 0) {
        shm_free(s);
    }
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
 * EACCES. A removed segment may still be attached, as on Linux.
 */
static int32_t shm_at(int32_t id, uintptr_t addr, uint32_t flag, uintptr_t *base)
{
    struct shm_seg *s = (struct shm_seg *)sysv_find(SYSV_SHM, id);
    char *path;
    long at;

    if (!s) {
        return -EINVAL;
    }
    if (!sysv_may(&s->perm, (flag & SHM_RDONLY) ? 0444u : 0666u)) {
        return -EACCES;
    }
    if ((addr & (PAGE_SIZE - 1)) != 0) {
        if (!(flag & SHM_RND)) {
            return -EINVAL;
        }
        addr &= ~(uintptr_t)(PAGE_SIZE - 1);
    }
    if (addr == 0 && (flag & SHM_REMAP)) {
        return -EINVAL;
    }
    path = shm_path(s->perm.key);
    at = mmap_shm(s->ofd, addr, s->size,
                  ((flag & SHM_RDONLY) ? 0u : SHM_MAP_WRITE) |
                      ((flag & SHM_EXEC) ? SHM_MAP_EXEC : 0u),
                  addr == 0            ? 0
                  : (flag & SHM_REMAP) ? 2
                                       : 1,
                  path);
    if (USER_ADDR_ERRNO(at)) {
        return at == -EEXIST ? -EINVAL : (int32_t)at;
    }
    *base = (uintptr_t)at;
    s->atime = sysv_now();
    s->lpid = (int32_t)current_proc->tgid;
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
        struct shm_seg *s = (struct shm_seg *)tables[SYSV_SHM][i];
        int32_t rc;

        if (s) {
            rc = munmap_shm(addr, shm_mem(s), s->size);
            if (rc == -EINVAL) {
                continue;
            }
            if (rc == -EPERM) {
                return 0; /* all sealed: Linux's shmdt leaves them and answers 0 */
            }
            if (rc != 0) {
                return rc;
            }
            s->dtime = sysv_now();
            s->lpid = (int32_t)current_proc->tgid;
            shm_reap();
            return 0;
        }
    }
    return -EINVAL;
}

/** IPC_STAT and the STAT commands' record of `s`. */
static void shm_stat_out(struct shm_seg *s, struct shmid64_ds *ds)
{
    k_memset(ds, 0, sizeof(*ds));
    sysv_perm_out(&s->perm, &ds->perm);
    ds->segsz = s->size;
    IPC_TIME_SET(ds, atime, s->atime);
    IPC_TIME_SET(ds, dtime, s->dtime);
    IPC_TIME_SET(ds, ctime, s->ctime);
    ds->cpid = sysv_pid_seen(s->cpid);
    ds->lpid = sysv_pid_seen(s->lpid);
    ds->nattch = shm_nattch(s);
}

/** Copy the record of `s` to `buf` in the layout `rec`. 0 or -EFAULT. */
static int32_t shm_stat_put(struct shm_seg *s, void __user *buf, int rec)
{
    struct shmid64_ds ds;
    struct ipc32_shmid64_ds v;
    struct ipc32_shmid_ds o;

    shm_stat_out(s, &ds);
    if (rec == REC_I386) {
        k_memset(&v, 0, sizeof(v));
        sysv_perm64_out(&ds.perm, &v.perm);
        v.segsz = (uint32_t)s->size;
        REC_TIME64(&v, atime, s->atime);
        REC_TIME64(&v, dtime, s->dtime);
        REC_TIME64(&v, ctime, s->ctime);
        v.cpid = ds.cpid;
        v.lpid = ds.lpid;
        v.nattch = (uint32_t)ds.nattch;
        return copy_to_user(buf, &v, sizeof(v)) != 0 ? -EFAULT : 0;
    }
    if (rec == REC_OLD) {
        k_memset(&o, 0, sizeof(o));
        sysv_perm_old_out(&ds.perm, &o.perm);
        o.segsz = (int32_t)s->size;
        o.atime = (int32_t)s->atime;
        o.dtime = (int32_t)s->dtime;
        o.ctime = (int32_t)s->ctime;
        o.cpid = (uint16_t)ds.cpid;
        o.lpid = (uint16_t)ds.lpid;
        o.nattch = (uint16_t)ds.nattch;
        return copy_to_user(buf, &o, sizeof(o)) != 0 ? -EFAULT : 0;
    }
    return copy_to_user(buf, &ds, sizeof(ds)) != 0 ? -EFAULT : 0;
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
        const struct shm_seg *s = (const struct shm_seg *)tables[SYSV_SHM][i];

        if (s && sysv_mine(&s->perm)) {
            used.used_ids++;
            used.shm_tot += (s->size + 4095u) / 4096u;
            used.shm_rss += shm_mem(s)->held;
            used.shm_swp += shm_mem(s)->swapped;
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
    struct ipc64_perm perm;
    unsigned long qbytes;
    struct shm_seg *s;
    int rec = sysv_rec(version);
    int32_t rc;

    cmd &= ~IPC_64;
    shm_reap();
    if (cmd == IPC_INFO || cmd == SHM_INFO) {
        return shm_info_out(cmd, buf, rec);
    }
    s = (struct shm_seg *)sysv_target(SYSV_SHM, id, cmd == SHM_STAT || cmd == SHM_STAT_ANY,
                                      cmd != IPC_STAT && cmd != SHM_STAT, &rc);
    if (!s) {
        return rc;
    }
    switch (cmd) {
    case IPC_STAT:
    case SHM_STAT:
    case SHM_STAT_ANY:
        if (shm_stat_put(s, buf, rec) != 0) {
            return -EFAULT;
        }
        return cmd == IPC_STAT ? 0 : sysv_id(&s->perm);
    case IPC_SET:
        if (sysv_set_in(SYSV_SHM, rec, buf, &perm, &qbytes) != 0) {
            return -EFAULT;
        }
        if (!sysv_owner(&s->perm)) {
            return -EPERM;
        }
        if (sysv_perm_set(&s->perm, &perm) != 0) {
            return -EINVAL;
        }
        s->ctime = sysv_now();
        return 0;
    case IPC_RMID:
        if (!sysv_owner(&s->perm)) {
            return -EPERM;
        }
        s->perm.mode |= SHM_DEST;
        s->perm.key = IPC_PRIVATE;
        shm_reap();
        return 0;
    case SHM_LOCK:
    case SHM_UNLOCK:
        if (!sysv_owner(&s->perm)) {
            return -EPERM;
        }
        shm_mem(s)->locked = cmd == SHM_LOCK;
        if (cmd == SHM_LOCK) {
            s->perm.mode |= SHM_LOCKED;
        } else {
            s->perm.mode &= ~(uint32_t)SHM_LOCKED;
        }
        return 0;
    default:
        return -EINVAL;
    }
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

/* A set: its semaphores, the times of its last operation and its last
 * change in seconds, the queue its waiters sleep on, and a count that every
 * change of a value raises, which a sleeper compares (`struct sysv_wait`). */
struct sem_set {
    struct sysv_perm perm;
    uint32_t nsems;
    struct sem *sems;
    int64_t otime, ctime;
    wait_queue_t wq;
    uint32_t gen;
};

/* A process's adjustments of one set, which its end applies: kept in one
 * list for every process, so SETVAL and SETALL can clear them. */
struct sem_undo {
    struct sem_undo *next;
    struct tgroup *tg;
    int32_t semid;
    uint32_t nsems;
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

static struct sem_undo *undos;

/** Drop a reference to `set`, freeing it with the last. */
static void sem_put(struct sem_set *set)
{
    if (--set->perm.refs == 0) {
        kfree(set->sems);
        kfree(set);
    }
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
    set = (struct sem_set *)sysv_lookup(SYSV_SEM, key, flag, &rc);
    if (rc != 0) {
        return rc;
    }
    if (set) {
        return (uint32_t)nsems > set->nsems ? -EINVAL : sysv_id(&set->perm);
    }
    if (nsems == 0) {
        return -EINVAL;
    }
    set = kzalloc(sizeof(*set));
    if (set) {
        set->sems = kzalloc((uint32_t)nsems * sizeof(struct sem));
    }
    if (!set || !set->sems) {
        kfree(set);
        return -ENOMEM;
    }
    set->nsems = (uint32_t)nsems;
    set->perm.refs = 1;
    set->ctime = sysv_now();
    wait_queue_init(&set->wq);
    rc = sysv_enter(SYSV_SEM, &set->perm, key, flag);
    if (rc < 0) {
        sem_put(set);
    }
    return rc;
}

/** The caller's adjustments of `set`, made empty when it has none; NULL
 * with no memory. */
static struct sem_undo *sem_undo_of(struct sem_set *set)
{
    struct sem_undo *u;
    int32_t id = sysv_id(&set->perm);

    for (u = undos; u; u = u->next) {
        if (u->tg == current_proc->tg && u->semid == id) {
            return u;
        }
    }
    u = kzalloc(sizeof(*u));
    if (u) {
        u->adj = kzalloc(set->nsems * sizeof(int16_t));
    }
    if (!u || !u->adj) {
        kfree(u);
        return NULL;
    }
    u->tg = current_proc->tg;
    u->tg->sem_undo = 1;
    u->semid = id;
    u->nsems = set->nsems;
    u->next = undos;
    undos = u;
    return u;
}

const void *sysv_sem_undo_list(const struct tgroup *tg)
{
    const struct sem_undo *u;

    for (u = undos; u; u = u->next) {
        if (u->tg == tg) {
            return tg;
        }
    }
    return NULL;
}

/** Clear every process's adjustment of semaphore `num` of `set`, or of all
 * its semaphores when `num` is negative, as SETVAL and SETALL do. */
static void sem_undo_clear(const struct sem_set *set, int num)
{
    struct sem_undo *u;
    int32_t id = sysv_id(&set->perm);
    uint32_t i;

    for (u = undos; u; u = u->next) {
        for (i = 0; u->semid == id && i < u->nsems; i++) {
            if (num < 0 || i == (uint32_t)num) {
                u->adj[i] = 0;
            }
        }
    }
}

/**
 * Try `ops` on `set` at once, Linux's perform_atomic_semop: each in order,
 * an increment, a decrement that leaves no negative value, or a wait for 0.
 * 0 when every one was applied; 1 when one must wait, with its index in
 * `*blocked` and nothing applied; -ERANGE for a value past SEMVMX or an
 * adjustment past SEMAEM, with nothing applied.
 */
static int sem_try(struct sem_set *set, const struct sembuf *ops, uint32_t n, struct sem_undo *u,
                   uint32_t *blocked)
{
    uint32_t i;
    int rc = 0;

    for (i = 0; i < n && rc == 0; i++) {
        struct sem *s = &set->sems[ops[i].num];
        int32_t v = (int32_t)s->val + ops[i].op;
        int32_t adj = u && (ops[i].flg & SEM_UNDO) ? u->adj[ops[i].num] - ops[i].op : 0;

        if ((ops[i].op == 0 && s->val != 0) || v < 0) {
            *blocked = i;
            rc = 1;
        } else if (v > SEMVMX || adj < -SEMAEM - 1 || adj > SEMAEM) {
            rc = -ERANGE;
        } else {
            s->val = (uint16_t)v;
            continue;
        }
        break;
    }
    while (i-- > 0) {
        if (rc != 0) {
            set->sems[ops[i].num].val = (uint16_t)(set->sems[ops[i].num].val - ops[i].op);
        }
    }
    return rc;
}

/** Record the success of `ops`: the caller's pid on each semaphore, its
 * adjustments, the time, and a wake for every waiter when a value moved. */
static void sem_done(struct sem_set *set, const struct sembuf *ops, uint32_t n, struct sem_undo *u)
{
    uint32_t i;
    int moved = 0;

    for (i = 0; i < n; i++) {
        set->sems[ops[i].num].pid = (int32_t)current_proc->tgid;
        if (u && (ops[i].flg & SEM_UNDO)) {
            u->adj[ops[i].num] = (int16_t)(u->adj[ops[i].num] - ops[i].op);
        }
        moved |= ops[i].op != 0;
    }
    set->otime = sysv_now();
    if (moved) {
        set->gen++;
        wq_wake_all(&set->wq);
    }
}

/* What a sleeper on a set or a queue waits for: a change, the object's
 * removal or the deadline. `gen` points at the object's count of changes
 * and `from` is its value when the sleep began; `target` is the deadline,
 * a tick count, when `timed`. */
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
 * Sleep on `wq` until what `w` waits for: 0 for a change, -EIDRM when the
 * object was removed, -EAGAIN at the deadline, as semtimedop reports it,
 * and -EINTR for a signal.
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

/** Apply `ops` to `set`, sleeping while one must wait as `sem_op` says,
 * with the waiting semaphore's count of waiters raised meanwhile. */
static int32_t sem_wait_apply(struct sem_set *set, const struct sembuf *ops, uint32_t n,
                              struct sem_undo *u, struct sysv_wait *w)
{
    uint32_t blocked;
    int32_t rc;

    for (;;) {
        struct sem *s;

        rc = sem_try(set, ops, n, u, &blocked);
        if (rc == 0) {
            sem_done(set, ops, n, u);
        }
        if (rc <= 0) {
            return rc;
        }
        if (ops[blocked].flg & IPC_NOWAIT) {
            return -EAGAIN;
        }
        s = &set->sems[ops[blocked].num];
        if (ops[blocked].op == 0) {
            s->zcnt++;
        } else {
            s->ncnt++;
        }
        w->from = set->gen;
        rc = sysv_sleep(&set->wq, w);
        if (ops[blocked].op == 0) {
            s->zcnt--;
        } else {
            s->ncnt--;
        }
        if (rc != 0) {
            return rc;
        }
    }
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
    uint32_t i, alter = 0, undo = 0;
    int32_t rc = 0;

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
    set = (struct sem_set *)sysv_find(SYSV_SEM, id);
    for (i = 0; set && i < n; i++) {
        alter |= ops[i].op != 0;
        undo |= (ops[i].flg & SEM_UNDO) != 0;
        if (ops[i].num >= set->nsems) {
            rc = -EFBIG;
        }
    }
    if (!set) {
        rc = -EINVAL;
    }
    if (rc == 0 && !sysv_may(&set->perm, alter ? 0222u : 0444u)) {
        rc = -EACCES;
    }
    if (rc == 0 && undo && !(u = sem_undo_of(set))) {
        rc = -ENOMEM;
    }
    if (rc == 0) {
        set->perm.refs++;
        w.perm = &set->perm;
        w.gen = &set->gen;
        w.timed = timed;
        w.target = rtc_ticks_now() + ticks + 1u;
        rc = sem_wait_apply(set, ops, n, u, &w);
        sem_put(set);
    }
    kfree(ops);
    return rc;
}

/** IPC_STAT and the STAT commands' record of `set`. */
static void sem_stat_out(const struct sem_set *set, struct semid64_ds *ds)
{
    k_memset(ds, 0, sizeof(*ds));
    sysv_perm_out(&set->perm, &ds->perm);
    IPC_TIME_SET(ds, otime, set->otime);
    IPC_TIME_SET(ds, ctime, set->ctime);
    ds->nsems = set->nsems;
}

/** Copy the record of `set` to `buf` in the layout `rec`. 0 or -EFAULT. */
static int32_t sem_stat_put(const struct sem_set *set, void __user *buf, int rec)
{
    struct semid64_ds ds;
    struct ipc32_semid64_ds v;
    struct ipc32_semid_ds o;

    sem_stat_out(set, &ds);
    if (rec == REC_I386) {
        k_memset(&v, 0, sizeof(v));
        sysv_perm64_out(&ds.perm, &v.perm);
        REC_TIME64(&v, otime, set->otime);
        REC_TIME64(&v, ctime, set->ctime);
        v.nsems = set->nsems;
        return copy_to_user(buf, &v, sizeof(v)) != 0 ? -EFAULT : 0;
    }
    if (rec == REC_OLD) {
        k_memset(&o, 0, sizeof(o));
        sysv_perm_old_out(&ds.perm, &o.perm);
        o.otime = (int32_t)set->otime;
        o.ctime = (int32_t)set->ctime;
        o.nsems = (uint16_t)set->nsems;
        return copy_to_user(buf, &o, sizeof(o)) != 0 ? -EFAULT : 0;
    }
    return copy_to_user(buf, &ds, sizeof(ds)) != 0 ? -EFAULT : 0;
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
        const struct sem_set *set = (const struct sem_set *)tables[SYSV_SEM][i];

        if (i == 0) {
            info.semusz = info.semaem = 0;
        }
        if (set && sysv_mine(&set->perm)) {
            info.semusz++;
            info.semaem += (int32_t)set->nsems;
        }
    }
    return copy_to_user(buf, &info, sizeof(info)) != 0 ? -EFAULT : sysv_highest(SYSV_SEM);
}

/** SETVAL and SETALL: semaphore `num` of `set` to `val`, or every one from
 * the array at `uarr` when `num` is negative; each process's adjustment of
 * what changed is cleared and every waiter woken. ERANGE for a value past
 * SEMVMX, and ENOMEM or EFAULT for SETALL's array. */
static int32_t sem_set_values(struct sem_set *set, int num, int32_t val, const void __user *uarr)
{
    uint16_t *vals = NULL;
    uint32_t i;

    if (num < 0) {
        vals = kmalloc(set->nsems * sizeof(uint16_t));
        if (!vals) {
            return -ENOMEM;
        }
        if (copy_from_user(vals, uarr, set->nsems * sizeof(uint16_t)) != 0) {
            kfree(vals);
            return -EFAULT;
        }
    }
    for (i = 0; i < set->nsems; i++) {
        if ((num < 0 && vals[i] > SEMVMX) || (num >= 0 && (val < 0 || val > SEMVMX))) {
            kfree(vals);
            return -ERANGE;
        }
    }
    for (i = 0; i < set->nsems; i++) {
        if (num < 0 || i == (uint32_t)num) {
            set->sems[i].val = (uint16_t)(num < 0 ? vals[i] : (uint16_t)val);
            set->sems[i].pid = (int32_t)current_proc->tgid;
        }
    }
    kfree(vals);
    sem_undo_clear(set, num);
    set->ctime = sysv_now();
    set->gen++;
    wq_wake_all(&set->wq);
    return 0;
}

/** The per-semaphore commands of semctl on semaphore `num` of `set`: its
 * value, the last pid and the counts of waiters, and SETVAL. EINVAL for a
 * semaphore past the set's, EACCES for one the caller may not read, or with
 * SETVAL write. */
static int32_t sem_ctl_one(struct sem_set *set, int num, int cmd, uintptr_t arg)
{
    const struct sem *s;

    if (num < 0 || (uint32_t)num >= set->nsems) {
        return -EINVAL;
    }
    if (!sysv_may(&set->perm, cmd == SETVAL ? 0222u : 0444u)) {
        return -EACCES;
    }
    s = &set->sems[num];
    switch (cmd) {
    case GETVAL:
        return s->val;
    case GETPID:
        return sysv_pid_seen(s->pid);
    case GETNCNT:
        return s->ncnt;
    case GETZCNT:
        return s->zcnt;
    default:
        return sem_set_values(set, num, (int32_t)arg, NULL);
    }
}

/** GETALL: every value of `set` into the array at `uarr`. EACCES when the
 * caller may not read the set, ENOMEM, EFAULT. */
static int32_t sem_get_all(const struct sem_set *set, void __user *uarr)
{
    uint16_t *vals;
    uint32_t i;
    int32_t rc;

    if (!sysv_may(&set->perm, 0444u)) {
        return -EACCES;
    }
    vals = kmalloc(set->nsems * sizeof(uint16_t));
    if (!vals) {
        return -ENOMEM;
    }
    for (i = 0; i < set->nsems; i++) {
        vals[i] = set->sems[i].val;
    }
    rc = copy_to_user(uarr, vals, set->nsems * sizeof(uint16_t)) != 0 ? -EFAULT : 0;
    kfree(vals);
    return rc;
}

/** IPC_SET and IPC_RMID on `set`, for its owner or its maker: the owner,
 * group and bits from the record at `buf`, of the layout `rec`, or the
 * set's removal, which wakes every waiter with EIDRM. */
static int32_t sem_ctl_owner(struct sem_set *set, int cmd, void __user *buf, int rec)
{
    struct ipc64_perm perm;
    unsigned long qbytes;

    if (cmd == IPC_SET && sysv_set_in(SYSV_SEM, rec, buf, &perm, &qbytes) != 0) {
        return -EFAULT;
    }
    if (!sysv_owner(&set->perm)) {
        return -EPERM;
    }
    if (cmd == IPC_SET) {
        if (sysv_perm_set(&set->perm, &perm) != 0) {
            return -EINVAL;
        }
        set->ctime = sysv_now();
        return 0;
    }
    sysv_leave(SYSV_SEM, &set->perm);
    wq_wake_all(&set->wq);
    sem_put(set);
    return 0;
}

/**
 * semctl: the per-semaphore commands (`sem_ctl_one`), GETALL and SETALL
 * through the array `arg` points at, IPC_STAT, SEM_STAT and SEM_STAT_ANY
 * into the record it points at, the last two by place and returning the
 * id, IPC_SET and IPC_RMID (`sem_ctl_owner`), and IPC_INFO and SEM_INFO.
 * EINVAL for another command. The records have the layout of `version`
 * (`sysv_rec`).
 */
static int32_t sem_ctl(int32_t id, int num, int cmd, uintptr_t arg, int version)
{
    struct sem_set *set;
    int rec = sysv_rec(version);
    int32_t rc;

    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == SEM_INFO) {
        return sem_info_out(cmd, (void __user *)arg);
    }
    set = (struct sem_set *)sysv_target(SYSV_SEM, id, cmd == SEM_STAT || cmd == SEM_STAT_ANY,
                                        cmd != IPC_STAT && cmd != SEM_STAT, &rc);
    if (!set) {
        return rc;
    }
    switch (cmd) {
    case IPC_STAT:
    case SEM_STAT:
    case SEM_STAT_ANY:
        if (sem_stat_put(set, (void __user *)arg, rec) != 0) {
            return -EFAULT;
        }
        return cmd == IPC_STAT ? 0 : sysv_id(&set->perm);
    case IPC_SET:
    case IPC_RMID:
        return sem_ctl_owner(set, cmd, (void __user *)arg, rec);
    case GETALL:
        return sem_get_all(set, (void __user *)arg);
    case SETALL:
        return sysv_may(&set->perm, 0222u) ? sem_set_values(set, -1, 0, (const void __user *)arg)
                                           : -EACCES;
    case GETVAL:
    case GETPID:
    case GETNCNT:
    case GETZCNT:
    case SETVAL:
        return sem_ctl_one(set, num, cmd, arg);
    default:
        return -EINVAL;
    }
}

void sysv_exit(struct tgroup *tg)
{
    struct sem_undo **link = &undos;

    if (!tg->sem_undo) {
        return;
    }
    bkl_enter();
    while (*link) {
        struct sem_undo *u = *link;
        struct sem_set *set;
        uint32_t i;

        if (u->tg != tg) {
            link = &u->next;
            continue;
        }
        *link = u->next;
        set = (struct sem_set *)sysv_find(SYSV_SEM, u->semid);
        for (i = 0; set && i < u->nsems; i++) {
            int32_t v = (int32_t)set->sems[i].val + u->adj[i];

            set->sems[i].val = (uint16_t)(v < 0 ? 0 : v > SEMVMX ? SEMVMX : v);
            set->sems[i].pid = (int32_t)tg->leader->tgid;
        }
        if (set) {
            set->gen++;
            wq_wake_all(&set->wq);
        }
        kfree(u->adj);
        kfree(u);
    }
    bkl_exit();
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

/* A queue: its messages, oldest first; the bytes of text queued, the count
 * of messages and the limit `qbytes` on both; its send, receive and change
 * times in seconds; the pids of the last sender and receiver; and, as a set
 * has, the queue its waiters sleep on and a count of changes. */
struct msg_queue {
    struct sysv_perm perm;
    struct msg *head;
    uint32_t cbytes, qnum, qbytes;
    int64_t stime, rtime, ctime;
    int32_t lspid, lrpid;
    wait_queue_t wq;
    uint32_t gen;
};

/* IPC_INFO's and MSG_INFO's struct msginfo. */
struct msginfo {
    int32_t msgpool, msgmap, msgmax, msgmnb, msgmni, msgssz, msgtql;
    uint16_t msgseg;
};

/** Drop a reference to `q`, freeing it and its messages with the last. */
static void msg_put(struct msg_queue *q)
{
    if (--q->perm.refs == 0) {
        while (q->head) {
            struct msg *m = q->head;

            q->head = m->next;
            kfree(m);
        }
        kfree(q);
    }
}

/** msgget: the queue of `key`, or a new empty one of MSGMNB bytes made with
 * IPC_CREAT or for IPC_PRIVATE. ENOSPC and ENOMEM as for shmget, and the
 * refusals of `sysv_lookup`. */
static int32_t msg_get(int32_t key, uint32_t flag)
{
    struct msg_queue *q;
    int32_t rc;

    q = (struct msg_queue *)sysv_lookup(SYSV_MSG, key, flag, &rc);
    if (rc != 0 || q) {
        return rc != 0 ? rc : sysv_id(&q->perm);
    }
    q = kzalloc(sizeof(*q));
    if (!q) {
        return -ENOMEM;
    }
    q->qbytes = MSGMNB;
    q->perm.refs = 1;
    q->ctime = sysv_now();
    wait_queue_init(&q->wq);
    rc = sysv_enter(SYSV_MSG, &q->perm, key, flag);
    if (rc < 0) {
        msg_put(q);
    }
    return rc;
}

/** The queue whose id is `id`, held, when the caller may use it as `flag`
 * asks; NULL with EINVAL or EACCES in `*rc`. */
static struct msg_queue *msg_hold(int32_t id, uint32_t flag, int32_t *rc)
{
    struct msg_queue *q = (struct msg_queue *)sysv_find(SYSV_MSG, id);

    *rc = !q ? -EINVAL : !sysv_may(&q->perm, flag) ? -EACCES : 0;
    if (*rc != 0) {
        return NULL;
    }
    q->perm.refs++;
    return q;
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
    struct sysv_wait w;
    struct msg_queue *q;
    struct msg *m, **tail;
    int32_t rc = 0;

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
    q = m->type < 1 ? NULL : msg_hold(id, 0222u, &rc);
    if (!q) {
        kfree(m);
        return rc != 0 ? rc : -EINVAL;
    }
    w.perm = &q->perm;
    w.gen = &q->gen;
    w.timed = 0;
    while (rc == 0 && (q->cbytes + size > q->qbytes || q->qnum + 1 > q->qbytes)) {
        w.from = q->gen;
        rc = (flag & IPC_NOWAIT) ? -EAGAIN : msg_sleep(&q->wq, &w);
    }
    if (rc == 0) {
        for (tail = &q->head; *tail; tail = &(*tail)->next) {
        }
        *tail = m;
        q->cbytes += size;
        q->qnum++;
        q->lspid = (int32_t)current_proc->tgid;
        q->stime = sysv_now();
        q->gen++;
        wq_wake_all(&q->wq);
    } else {
        kfree(m);
    }
    msg_put(q);
    return rc;
}

/** The link to the message of `q` msgrcv takes for `type` and `flag`: the
 * first for 0, the first of `type` or with MSG_EXCEPT not of it for a
 * positive one, and the first of the lowest type up to -`type` for a
 * negative one; NULL for none. */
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
 * the queue, -EIDRM when it is removed meanwhile, -EINTR, -EFAULT.
 */
static int32_t msg_rcv(int32_t id, void __user *umsg, int32_t size, long type, uint32_t flag)
{
    struct sysv_wait w;
    struct msg_queue *q;
    struct msg **link = NULL;
    int32_t rc = 0;

    if (size < 0) {
        return -EINVAL;
    }
    if (flag & MSG_COPY) {
        return -ENOSYS;
    }
    q = msg_hold(id, 0444u, &rc);
    if (!q) {
        return rc;
    }
    w.perm = &q->perm;
    w.gen = &q->gen;
    w.timed = 0;
    while (rc == 0 && !(link = msg_pick(q, type, flag))) {
        w.from = q->gen;
        rc = (flag & IPC_NOWAIT) ? -ENOMSG : msg_sleep(&q->wq, &w);
    }
    if (rc == 0 && (*link)->size > (uint32_t)size && !(flag & MSG_NOERROR)) {
        rc = -E2BIG;
    }
    if (rc == 0) {
        struct msg *m = *link;

        rc = msg_copy_out(m, umsg, (uint32_t)size);
        if (rc >= 0) {
            *link = m->next;
            q->cbytes -= m->size;
            q->qnum--;
            q->lrpid = (int32_t)current_proc->tgid;
            q->rtime = sysv_now();
            q->gen++;
            wq_wake_all(&q->wq);
            kfree(m);
        }
    }
    msg_put(q);
    return rc;
}

/** IPC_STAT and the STAT commands' record of `q`. */
static void msg_stat_out(const struct msg_queue *q, struct msqid64_ds *ds)
{
    k_memset(ds, 0, sizeof(*ds));
    sysv_perm_out(&q->perm, &ds->perm);
    IPC_TIME_SET(ds, stime, q->stime);
    IPC_TIME_SET(ds, rtime, q->rtime);
    IPC_TIME_SET(ds, ctime, q->ctime);
    ds->cbytes = q->cbytes;
    ds->qnum = q->qnum;
    ds->qbytes = q->qbytes;
    ds->lspid = sysv_pid_seen(q->lspid);
    ds->lrpid = sysv_pid_seen(q->lrpid);
}

/**
 * Copy the record of `q` to `buf` in the layout `rec`. An old record's
 * 16-bit counts are cut at 65535 and the whole ones put beside them, as
 * i386's kernel writes it; Linux's compat call cuts them to their low bits
 * and leaves the whole ones 0. 0 or -EFAULT.
 */
static int32_t msg_stat_put(const struct msg_queue *q, void __user *buf, int rec)
{
    struct msqid64_ds ds;
    struct ipc32_msqid64_ds v;
    struct ipc32_msqid_ds o;

    msg_stat_out(q, &ds);
    if (rec == REC_I386) {
        k_memset(&v, 0, sizeof(v));
        sysv_perm64_out(&ds.perm, &v.perm);
        REC_TIME64(&v, stime, q->stime);
        REC_TIME64(&v, rtime, q->rtime);
        REC_TIME64(&v, ctime, q->ctime);
        v.cbytes = q->cbytes;
        v.qnum = q->qnum;
        v.qbytes = q->qbytes;
        v.lspid = ds.lspid;
        v.lrpid = ds.lrpid;
        return copy_to_user(buf, &v, sizeof(v)) != 0 ? -EFAULT : 0;
    }
    if (rec == REC_OLD) {
        k_memset(&o, 0, sizeof(o));
        sysv_perm_old_out(&ds.perm, &o.perm);
        o.stime = (int32_t)q->stime;
        o.rtime = (int32_t)q->rtime;
        o.ctime = (int32_t)q->ctime;
        o.cbytes = (uint16_t)q->cbytes;
        o.qnum = (uint16_t)q->qnum;
        o.qbytes = (uint16_t)q->qbytes;
        if (!sysv_compat()) {
            o.cbytes = q->cbytes > 0xFFFFu ? 0xFFFFu : (uint16_t)q->cbytes;
            o.qnum = q->qnum > 0xFFFFu ? 0xFFFFu : (uint16_t)q->qnum;
            o.qbytes = q->qbytes > 0xFFFFu ? 0xFFFFu : (uint16_t)q->qbytes;
            o.lcbytes = q->cbytes;
            o.lqbytes = q->qbytes;
        }
        o.lspid = (uint16_t)ds.lspid;
        o.lrpid = (uint16_t)ds.lrpid;
        return copy_to_user(buf, &o, sizeof(o)) != 0 ? -EFAULT : 0;
    }
    return copy_to_user(buf, &ds, sizeof(ds)) != 0 ? -EFAULT : 0;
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
        const struct msg_queue *q = (const struct msg_queue *)tables[SYSV_MSG][i];

        if (i == 0) {
            info.msgpool = info.msgmap = info.msgtql = 0;
        }
        if (q && sysv_mine(&q->perm)) {
            info.msgpool++;
            info.msgmap += (int32_t)q->qnum;
            info.msgtql += (int32_t)q->cbytes;
        }
    }
    return copy_to_user(buf, &info, sizeof(info)) != 0 ? -EFAULT : sysv_highest(SYSV_MSG);
}

/** IPC_SET and IPC_RMID on `q`, for its owner or its maker: the owner,
 * group, bits and byte limit from the record at `buf`, of the layout `rec`,
 * a limit past MSGMNB needing CAP_SYS_RESOURCE, or the queue's removal,
 * which wakes every waiter with EIDRM. */
static int32_t msg_ctl_owner(struct msg_queue *q, int cmd, void __user *buf, int rec)
{
    struct ipc64_perm perm;
    unsigned long qbytes = 0;

    if (cmd == IPC_SET && sysv_set_in(SYSV_MSG, rec, buf, &perm, &qbytes) != 0) {
        return -EFAULT;
    }
    if (!sysv_owner(&q->perm) ||
        (cmd == IPC_SET && qbytes > MSGMNB && !proc_capable(current_proc, CAP_SYS_RESOURCE))) {
        return -EPERM;
    }
    if (cmd == IPC_SET) {
        if (sysv_perm_set(&q->perm, &perm) != 0) {
            return -EINVAL;
        }
        q->qbytes = USER_LEN32(qbytes);
        q->ctime = sysv_now();
        q->gen++;
        wq_wake_all(&q->wq);
        return 0;
    }
    sysv_leave(SYSV_MSG, &q->perm);
    wq_wake_all(&q->wq);
    msg_put(q);
    return 0;
}

/** msgctl: IPC_STAT, MSG_STAT and MSG_STAT_ANY, IPC_SET and IPC_RMID, and
 * IPC_INFO and MSG_INFO, as semctl has them, with records of the layout of
 * `version` (`sysv_rec`). */
static int32_t msg_ctl(int32_t id, int cmd, void __user *buf, int version)
{
    struct msg_queue *q;
    int rec = sysv_rec(version);
    int32_t rc;

    cmd &= ~IPC_64;
    if (cmd == IPC_INFO || cmd == MSG_INFO) {
        return msg_info_out(cmd, buf);
    }
    q = (struct msg_queue *)sysv_target(SYSV_MSG, id, cmd == MSG_STAT || cmd == MSG_STAT_ANY,
                                        cmd != IPC_STAT && cmd != MSG_STAT, &rc);
    if (!q) {
        return rc;
    }
    switch (cmd) {
    case IPC_STAT:
    case MSG_STAT:
    case MSG_STAT_ANY:
        if (msg_stat_put(q, buf, rec) != 0) {
            return -EFAULT;
        }
        return cmd == IPC_STAT ? 0 : sysv_id(&q->perm);
    case IPC_SET:
    case IPC_RMID:
        return msg_ctl_owner(q, cmd, buf, rec);
    default:
        return -EINVAL;
    }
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
    const struct sysv_perm *p;

    if (i >= SYSV_SLOTS) {
        return -1;
    }
    if (kind == SYSV_SHM && i == 0) {
        shm_reap();
    }
    p = tables[kind][i];
    if (!p || !sysv_mine(p)) {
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
        struct shm_seg *s = (struct shm_seg *)tables[kind][i];

        row->a = (uint32_t)s->size == s->size ? (uint32_t)s->size : 0xFFFFFFFFu;
        row->rss = (uint64_t)shm_mem(s)->held * 4096u;
        row->swap = (uint64_t)shm_mem(s)->swapped * 4096u;
        row->b = (uint32_t)sysv_pid_seen(s->cpid);
        row->c = (uint32_t)sysv_pid_seen(s->lpid);
        row->d = shm_nattch(s);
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
    int i;

    for (i = 0; i < SYSV_SLOTS; i++) {
        struct shm_seg *s = (struct shm_seg *)tables[SYSV_SHM][i];
        struct sem_set *set = (struct sem_set *)tables[SYSV_SEM][i];
        struct msg_queue *q = (struct msg_queue *)tables[SYSV_MSG][i];

        if (s && s->perm.ns == ns) {
            s->perm.mode |= SHM_DEST;
            s->perm.key = IPC_PRIVATE;
            s->perm.ns = &ipc_gone;
        }
        if (set && set->perm.ns == ns) {
            sysv_leave(SYSV_SEM, &set->perm);
            wq_wake_all(&set->wq);
            sem_put(set);
        }
        if (q && q->perm.ns == ns) {
            sysv_leave(SYSV_MSG, &q->perm);
            wq_wake_all(&q->wq);
            msg_put(q);
        }
    }
    shm_reap();
    mq_ns_gone(ns);
}

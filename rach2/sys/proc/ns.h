#ifndef _NS_H_
#define _NS_H_

#include "../lib/kint.h"
#include "../irq.h"
#include "process.h"
#include "wait_queue.h"

/*
 * Namespaces: the views of the system a process has, as Linux divides them
 * and unshare(1) and the browser's sandbox ask for them. A user namespace
 * maps user and group ids and scopes privilege; a PID namespace numbers its
 * processes from 1; a mount namespace has its own mount table; a network
 * namespace its own sockets and interfaces, a loopback among them; a UTS
 * namespace its own host and domain names; an IPC namespace its own System V
 * objects and POSIX message queues; and a cgroup namespace its own root of
 * the cgroup hierarchy, below which its processes see their groups. See
 * ns.Readme.md.
 *
 * A process's ids, privilege checks and file owners stay the kernel's, those
 * of the first namespaces, throughout; a user namespace changes what the
 * calls that report or take ids see. A record whose pointer is NULL is in
 * the first namespace of that kind.
 */

#define NS_USER   0
#define NS_PID    1
#define NS_MNT    2
#define NS_NET    3
#define NS_UTS    4
#define NS_IPC    5
#define NS_CGROUP 6
#define NS_KINDS  7

/* The id extents a map of a user namespace may have, as /proc/PID/uid_map
 * takes them since Linux 4.15; and those a map keeps in the namespace's
 * record, searched in the order written, as Linux keeps its first five. */
#define NS_EXTENTS      340
#define NS_BASE_EXTENTS 5

/* The id a map does not cover reads as at boot, Linux's overflowuid and gid. */
#define NS_OVERFLOW_ID 65534u

/* What every namespace has, its first member: its references, its inode number
 * in nsfs, its kind, and the user namespace that owns it, NULL for the first.
 */
struct ns_common {
    volatile unsigned int refs; /* refcount.h */
    uint32_t inum;
    uint32_t kind;
    struct userns *owner;
    struct rcu_head rcu; /* for its free (`ns_put`) */
};

/* `count` ids from `first` in the namespace are the kernel's from `lower`. */
struct ns_extent {
    uint32_t first;
    uint32_t lower;
    uint32_t count;
};

/* A map of a user namespace: up to NS_BASE_EXTENTS extents in `base`, in
 * the order written; past that, as on Linux, two copies from the heap, one
 * sorted by the first id in the namespace and one by the first kernel id,
 * each searched by halves. */
struct ns_idmap {
    uint32_t extents; /* 0 until the map is written; written once */
    struct ns_extent base[NS_BASE_EXTENTS];
    struct ns_extent *forward; /* by `first`, NULL up to NS_BASE_EXTENTS */
    struct ns_extent *reverse; /* by `lower`, NULL up to NS_BASE_EXTENTS */
};

struct userns {
    struct ns_common c;
    struct userns *parent;
    /* 0 for the first, and one more for each level below; under NS_LEVELS. */
    uint32_t level;
    /* The effective ids of the process that made it, the kernel's. */
    uint32_t owner_uid;
    uint32_t owner_gid;
    struct ns_idmap uid_map;
    struct ns_idmap gid_map;
    /* Whether setgroups is denied, as /proc/PID/setgroups's "deny" sets it,
     * which an unprivileged writer of gid_map must do first; a namespace
     * below one that denies it denies it too, whatever this says. */
    uint32_t setgroups_denied;
    /* Its user.max_mnt_namespaces: the mount namespaces a user may own at
     * once in it and in those below it (`mntns_charge_ok`). The first's is
     * NS_LIMIT_UNSET until first read, then half the threads Linux would
     * allow the machine's memory; the others' start at 0x7FFFFFFF. */
    int32_t max_mnt;
    /* Its user.max_user_namespaces: the user namespaces a user may make
     * at once in it and in those below it (`userns_charge_ok`), from the
     * same start as `max_mnt`. */
    int32_t max_user;
    /* The list of the live user namespaces but the first. */
    struct userns *next;
    struct userns *prev;
};

/* The first user namespace's max_mnt before it is first read. */
#define NS_LIMIT_UNSET (-1)

/*
 * A PID namespace. `last`, `reaper`, `allocated` and `adding` change under
 * the list lock (`tasklist_write_lock`), as every number of a process does.
 * Its memory goes a grace period after its last reference, so whoever finds
 * a process in a read section of RCU may read the namespace it is in.
 */
struct pidns {
    struct ns_common c;
    struct pidns *parent;
    /* 0 for the first, and one more for each level below; under NS_LEVELS. */
    uint32_t level;
    /* The last number given out in it, 0 before its first process; and the
     * kernel's id of that process, its init, 0 before it is made and after
     * it ends. */
    uint32_t last;
    uint32_t reaper;
    /* Allocated PIDs, including unfinished forks and IDs kept for groups;
     * the first namespace uses the kernel's allocator and leaves this 0. */
    uint32_t allocated;
    /* PID allocation is open, as Linux's PIDNS_ADDING, even before init
     * is published; cleared at init's death or the last PID's release. */
    int adding;
    /* The records with a number in it, in the order of the numbers, as
     * Linux's `idr` holds them: `pid_order` of its level in each
     * (`pid_order_from`). Under the list lock (process.h). */
    struct rb_root pids;
    /* The list of the live PID namespaces but the first, under its lock. */
    struct pidns *next;
    struct pidns *prev;
};

struct mntns {
    struct ns_common c;
    /* Its id in a mount's view (`ns_seen` in vfs.h), the lowest free when
     * it was made; the first's is 0. */
    uint32_t id;
    /* The effective uid of its maker, the kernel's, whom it is charged to
     * in its owner and the owner's ancestors (`mntns_charge_ok`). */
    uint32_t maker_uid;
    /* The changes of its table of mounts so far, which a poll of
     * /proc/PID/mountinfo compares with what it saw, and where it waits. */
    uint32_t changes;
    /* Nonzero for the namespace of a tree of mounts that is in no process's
     * view yet, Linux's anonymous one (`mntns_detached`). */
    int detached;
    /* The list of the live mount namespaces but the first. */
    struct mntns *next;
    struct mntns *prev;
    wait_queue_t changed;
};

struct netdev;

struct netns {
    struct ns_common c;
    /* The namespace's own `lo` (netif_lo_of), from the heap; NULL in the
     * first, whose interfaces are the machine's. */
    struct netdev *lo;
};

struct utsns {
    struct ns_common c;
    /* Each at most 64 bytes and a NUL, as uname(2) returns them. */
    char hostname[65];
    char domainname[65];
};

/** Guards the names of every UTS namespace, as Linux's uts_sem does: a
 * sethostname writes one beside a uname that copies it (`uts_names`). */
extern struct spinlock uts_lock;

struct ipcns {
    struct ns_common c;
    struct vfs_mount *mq; /* the namespace's private mqueue mount */
};

struct cgroup;

struct cgroupns {
    struct ns_common c;
    /* The group its maker was in when it was made, held, which its
     * processes see as the root of the hierarchy; NULL in the first, whose
     * root is the hierarchy's. */
    struct cgroup *root;
};

/* The namespaces of a process besides its user and PID namespaces, shared by
 * the processes that inherit them and changed by a copy, as Linux's nsproxy
 * is: `pid_children` is the PID namespace its next children are made in. */
struct nsset {
    volatile unsigned int refs; /* refcount.h */
    struct mntns *mnt;
    struct netns *net;
    struct utsns *uts;
    struct ipcns *ipc;
    struct pidns *pid_children;
    struct cgroupns *cgroup;
};

/* The first namespace of each kind, static and never freed. */
extern struct userns init_userns;
extern struct pidns init_pidns;
extern struct mntns init_mntns;
extern struct netns init_netns;
extern struct utsns init_utsns;
extern struct ipcns init_ipcns;
extern struct cgroupns init_cgroupns;

/** The namespaces of `p`, the first of their kinds where `p` has none of
 * its own. The user namespace of another thread is good while the caller,
 * in a read section of RCU, sleeps nowhere (`proc_cred`). */
struct userns *proc_userns(const process_t *p);
struct pidns *proc_pidns(const process_t *p);
struct mntns *proc_mntns(const process_t *p);

/** Whether `p`, any thread, is in the mount namespace `ns` and has not let go
 * of its namespaces (`ns_exit`). */
int proc_in_mntns(const process_t *p, const struct mntns *ns);

/** The live mount namespace of id `id` (`struct mntns`), or NULL. It stays
 * while the caller has the tree lock (fs/vfs_tree.h) and some mount is seen by
 * it, since its end takes the id from every mount first. */
struct mntns *mntns_of_id(uint32_t id);

/** Whether the live mount namespace of id `id` is a detached one
 * (`mntns_detached`). */
int mntns_id_detached(uint32_t id);

/** The user namespace that owns `ns`. */
struct userns *mntns_owner(const struct mntns *ns);

/**
 * A mount namespace with no mounts and no processes, owned as the caller's
 * is and charged to no one, for a tree of mounts that open_tree(2) or
 * fsmount(2) makes outside every view. The descriptor of the tree holds it,
 * and the end of it (`ns_put`) unmounts what move_mount(2) has not taken
 * elsewhere. NULL when the heap has no room.
 */
struct mntns *mntns_detached(void);

/** Count a change of the table of mounts of the namespace of id `id`, and
 * wake who polls it; nothing for an id no namespace has yet. */
void mntns_touch(uint32_t id);

/** `ns`, with a reference, which `ns_put` drops. */
struct mntns *mntns_get(struct mntns *ns);
struct netns *proc_netns(const process_t *p);
struct utsns *proc_utsns(const process_t *p);
struct ipcns *proc_ipcns(const process_t *p);
struct cgroupns *proc_cgroupns(const process_t *p);

/**
 * Whether `p` has privilege in the user namespace `ns`, NULL for the first,
 * as Linux's `cap_capable` answers for CAP_SYS_ADMIN. `p` has it when `ns`
 * is its own user namespace or one below it and `p` is privileged in its
 * own; or when `ns` is below `p`'s own and the namespace on the way up from
 * `ns` whose parent is `p`'s own was made by a process of `p`'s effective
 * uid. In its own namespace `p` is privileged while it holds CAP_SYS_ADMIN
 * there (`cap_word`). A namespace that is not `p`'s own or below it gives 0.
 */
int ns_privileged(const process_t *p, const struct userns *ns);

/** Check namespace ancestry using the caller's selected capability bit. */
int ns_capable_with(const process_t *p, const struct userns *ns, int held);

/** Whether `p` holds the capability `cap` in the user namespace `ns`, NULL
 * for the first, as Linux's `cap_capable` answers: as `ns_privileged`
 * says for CAP_SYS_ADMIN, with `cap` in place of it. */
int ns_capable(const process_t *p, const struct userns *ns, uint32_t cap);

/** Whether `p` has privilege over the namespace `c`: privilege in the user
 * namespace that owns it, the first for none. */
int ns_owner_privileged(const process_t *p, const struct ns_common *c);

/** The kernel's id of the id `id` of the namespace `ns`, or -1 when its map
 * does not cover it. */
int64_t ns_uid_to_kernel(const struct userns *ns, uint32_t id);
int64_t ns_gid_to_kernel(const struct userns *ns, uint32_t id);

/* kernel.overflowuid and overflowgid: the user and group ids an id a map
 * does not cover reads as, NS_OVERFLOW_ID at boot, from 0 to 65535. */
extern int ns_overflowuid;
extern int ns_overflowgid;

/** The id in `ns` of the kernel's id `kid`, `ns_overflowuid` or
 * `ns_overflowgid` when its map does not cover it. */
uint32_t ns_uid_from_kernel(const struct userns *ns, uint32_t kid);
uint32_t ns_gid_from_kernel(const struct userns *ns, uint32_t kid);

/** Whether ns maps the kernel user ID uid. */
int ns_uid_mapped(const struct userns *ns, uint32_t uid);

/** Whether the maps of `ns` cover both the kernel's user id `uid` and its
 * group id `gid`, as an exec needs before it applies a file's set-id bits. */
int ns_ids_mapped(const struct userns *ns, uint32_t uid, uint32_t gid);

/* The files of /proc/PID that show a user namespace's maps. */
#define NS_MAP_UID       0
#define NS_MAP_GID       1
#define NS_MAP_SETGROUPS 2

/* The bytes the text of the longest map takes, its NUL among them: a line
 * of three ten-column numbers for each extent. */
#define NS_MAP_TEXT_MAX (NS_EXTENTS * 33 + 1)

/**
 * The text of /proc/PID/uid_map, gid_map or setgroups, `which`, of the user
 * namespace `ns`, as `reader` reads it: a line of ten-column numbers for
 * each extent, the ids in `ns`, the kernel's ids as the reader's namespace
 * sees them, or as `ns`'s parent sees them when the reader is in `ns`, and
 * the count, in the order written, or by the first id for a map of more
 * than NS_BASE_EXTENTS extents, as Linux lists one; or "allow" or "deny".
 * Into `out` of `cap` bytes, cut short
 * where it does not fit, NUL-terminated; its length.
 */
int ns_map_text(const struct userns *ns, int which, const process_t *reader, char *out, int cap);

/**
 * A write by `writer` of the `len` bytes of `text` to the file `which` of `ns`,
 * as Linux takes it: a map is written once, by a process in `ns` or its parent
 * holding CAP_SYS_ADMIN in `ns`, and maps ids its parent maps; a writer without
 * CAP_SETUID in the parent, for the user map, or CAP_SETGID, for the group map,
 * maps one id, its own effective id, when it is the owner of `ns`, and for the
 * groups only after setgroups was denied. setgroups takes "deny", or "allow"
 * when it was not denied, before the group map is written, from a writer
 * privileged in `ns`. The first namespace's files are not written. The length,
 * or -EPERM, -ENOMEM, or -EINVAL, for more than NS_EXTENTS lines among others.
 * It may sleep.
 */
int32_t ns_map_write(struct userns *ns, int which, const char *text, uint32_t len,
                     const process_t *writer);

/** Whether setgroups(2) is allowed in `ns`, the running thread's namespace, as
 * Linux's userns_may_setgroups: once the group map is written, unless `ns` or
 * an ancestor denies it. Before the map is written nobody has said which
 * groups may be let go, and a user who could drop one there would pass a file
 * whose mode shuts that group out. It may sleep. */
int ns_may_setgroups(const struct userns *ns);

/** The same for the current process's user namespace: what it sees of a
 * kernel id, and the kernel id of what it names, -1 for none. The first two
 * take no lock: only the process itself changes its namespace, which its
 * record holds, and a map is written once. */
uint32_t uid_seen(uint32_t kid);
uint32_t gid_seen(uint32_t kid);
int64_t uid_named(uint32_t id);
int64_t gid_named(uint32_t id);

/**
 * The PID of the process or thread whose kernel id is `kid` as the current
 * process sees it: its number in the current PID namespace, 0 when it is
 * not in that namespace or below it. A reaped process's id that a group or
 * a session still has reads as the process's number did.
 */
uint32_t pid_seen(uint32_t kid);

/** The PID of the thread whose record is `p` as the current process sees it,
 * as `pid_seen` gives it, read from the record alone with no lookup and no
 * lock. The caller keeps the record, and its numbers change only at an exec
 * that gives a thread its leader's (`proc_exchange_pids`). */
uint32_t pid_seen_of(const process_t *p);

/** The PID namespace whose file has the inode number `ino`, as a view of
 * /proc names it (`struct synth_view`), with a reference for the caller to
 * drop (`ns_put`): the caller's own for 0, and NULL when it has ended. */
struct pidns *pidns_of_ino(uint32_t ino);

/** The number of the record `p` in the PID namespace `ns`, 0 when `p` is not
 * in `ns` or below it. The caller holds the list lock, under which an exec
 * exchanges the numbers of two threads. */
uint32_t pidns_number(const process_t *p, const struct pidns *ns);

/** The kernel id of the process or thread the current process names `pid`,
 * or of the reaped process whose id a group or a session still has, as
 * Linux's find_vpid finds it; 0 for none it can see; `pid` itself in the
 * first PID namespace. */
uint32_t pid_named(uint32_t pid);

/** `pid_named` for a caller that holds the list lock, under which the id
 * still names what it found: a group's signal, a move into a group. */
uint32_t pid_named_locked(uint32_t pid);

/** The process or thread the current process names `pid`, or NULL for none
 * it can see. No `pid` names the idle process, so 0 gives NULL. The caller
 * holds the list lock or is in a read section of RCU, and the record stays
 * while it does (`get_process`); `proc_named_ref` serves any other. */
process_t *proc_named(uint32_t pid);

/** The process or thread the current process names `pid`, as `proc_named`
 * finds it, with a reference the caller drops with `proc_ref_put`, as Linux's
 * find_get_task_by_vpid gives it (`get_process_ref`). */
process_t *proc_named_ref(uint32_t pid);

/** pid_seen for the viewer `viewer` in place of the current process, a record
 * the caller keeps. */
uint32_t pid_seen_by(const process_t *viewer, uint32_t kid);

/*
 * The numbers of an id in its PID namespace and in those above it, kept
 * apart from any record, as Linux's struct pid keeps them for whoever holds
 * a reference to it: a terminal's foreground group (`fg_nums` in tty.h),
 * whose number TIOCGPGRP gives once the group has ended. They do not keep
 * the number from being given out again.
 */
struct pid_nums {
    struct pidns *ns; /* held by a reference; NULL for none or the first */
    uint32_t nr[NS_LEVELS];
};

/** Make `*n` the numbers of the id `kid`, a record's or those a group or a
 * session keeps of a reaped one (`pid_seen`), and drop those `*n` had; none
 * for 0, an id in the first namespace, or one with no numbers. The caller
 * keeps other changes of `*n` out; readers need nothing. */
void pid_nums_set(struct pid_nums *n, uint32_t kid);

/** The number of `kid` whose numbers are `*n` as the current process sees
 * it, as `pid_seen` gives it, 0 when it is not in the current process's
 * namespace or below it. */
uint32_t pid_nums_seen(const struct pid_nums *n, uint32_t kid);

/** Take a reference to the PID namespace `ns`, which the caller drops with
 * `ns_put`, and return `ns`. */
struct pidns *pidns_get(struct pidns *ns);

/** Whether the PID namespace `ns` is the current process's or one below it,
 * those whose processes the current process may name, as Linux's
 * access_pidfd_pidns asks of a pidfd's namespace. */
int pidns_seen(const struct pidns *ns);

/** The last number the current process's PID namespace gave out, or the
 * one last written, 0 before either: what Linux's
 * /proc/sys/kernel/ns_last_pid reads. */
uint32_t pidns_last_pid(void);

/** Make `pid` the last number of the current process's PID namespace, so
 * that its next process takes the first free number above it, as a write
 * of Linux 6.12's ns_last_pid does (kernel/pid_namespace.c,
 * pid_ns_ctl_handler): 0, -EPERM unless the caller holds CAP_SYS_ADMIN or
 * CAP_CHECKPOINT_RESTORE in the user namespace that owns the namespace, as
 * checkpoint_restore_ns_capable asks, or -EINVAL for a number below 0 or
 * above `pid_max` (process.h). */
int32_t pidns_set_last_pid(int32_t pid);

/**
 * The child `child` takes `parent`'s namespaces, and new ones for the
 * CLONE_NEW flags of `flags`, and its numbers in the PID namespaces it is
 * in. 0, or -EINVAL for CLONE_NEWUSER or CLONE_NEWPID with CLONE_THREAD,
 * CLONE_NEWUSER with CLONE_FS, or CLONE_THREAD when the parent's next
 * children have a PID namespace other than its own; -EPERM for a namespace
 * the parent may not make, -EUSERS past NS_LEVELS, -ENOSPC for a mount
 * namespace past a user's max_mnt_namespaces, or -ENOMEM. A child that
 * failed may have taken some of the references, which the release of its
 * record drops (`ns_exit`, `ns_release`).
 */
int32_t ns_fork(process_t *child, const process_t *parent, uint32_t flags);

/**
 * Commit `child`'s PID namespace numbers after fork's other failure points,
 * in the hold of the list lock, the caller's, that publishes the child, so
 * that the end of a namespace finds it (`ns_reaper_gone`). Recheck that each
 * enclosing namespace still admits PIDs, then publish the first child as
 * reaper and unkillable, as Linux 6.12.115's copy_process does
 * (kernel/fork.c:2571-2583, 2601-2604). 0, or -ENOMEM with nothing committed
 * when a namespace closed.
 */
int32_t ns_fork_commit(process_t *child);

/** Release a failed fork's allocated PIDs just before freeing `child`,
 * under the list lock and with no intervening sleep. The last PID's release
 * closes allocation, as Linux 6.12.115's free_pid does after a failed first
 * fork (kernel/pid.c:143-155). Only a failure inside ns_number resets the
 * first-number cursor, as alloc_pid does (kernel/pid.c:301-303); files and
 * directories are copied before ns_fork, so their failure allocates no PID. */
void ns_fork_abort(process_t *child);

/** Free the numbers of `p`, which is PROC_UNUSED and leaves the indexes, in
 * the PID namespaces it is in, or keep them while a group or a session has
 * its ID. The caller holds the list lock to write, and takes `p` off the
 * indexes in the same hold. */
void ns_ids_release(process_t *p);

/** Drop the reference of the ending thread `self`, or of a record whose thread
 * never ran, to the set of its namespaces but the user and the PID namespace,
 * as Linux's exit_task_namespaces does; nothing for one that has dropped it.
 * From here on `ns_of` finds none of them for the thread, and `proc_mntns` and
 * its like answer with the first of each kind. May sleep, on the end of a
 * namespace whose last thread this was, which takes the big lock where it needs
 * it. */
void ns_exit(process_t *self);

/** Drop `p`'s reference to its PID namespace, at the end of its record,
 * which a holder of a reference may read until then. Any context but an
 * NMI: the namespace itself goes a grace period after its last reference. */
void ns_release(process_t *p);

/* The capabilities Linux names are in process.h, with the five sets of a
 * thread. Where a check of one is written out: CAP_DAC_OVERRIDE and
 * CAP_DAC_READ_SEARCH pass a file's mode bits, CAP_SETPCAP controls the
 * bounding set, the inheritable set and the securebits, CAP_SETUID and
 * CAP_SETGID the calls that set ids, CAP_SYS_CHROOT chroot, and
 * CAP_SYS_ADMIN namespace operations and the privilege no narrower one
 * names (`proc_privileged`); CAP_SYS_BOOT, held in the first user
 * namespace, controls KVM_CAP_VM_DISABLE_NX_HUGE_PAGES; CAP_SYS_TTY_CONFIG
 * controls vhangup; CAP_SYS_RAWIO, with CAP_SYS_ADMIN, both in the first
 * user namespace, a write of an IOMMU group's type; CAP_CHECKPOINT_RESTORE,
 * as CAP_SYS_ADMIN does, a write of kernel/ns_last_pid; CAP_NET_ADMIN, held
 * in the first user namespace, a write of /proc/sys/net, and CAP_NET_RAW or
 * CAP_NET_ADMIN, held in the user namespace that owns a socket's network
 * namespace, its SO_MARK and a SO_PRIORITY above 6; CAP_SYS_RESOURCE in a
 * user namespace, a write of its /proc/sys/user limits. */

/** Word `i`, 0 or 1, of `p`'s permitted set: the stored one once a call has
 * changed its capabilities (`caps_own`), and before that every capability
 * for an effective uid of root in its user namespace and none for another.
 * 0 past the two words. */
uint32_t cap_word(const process_t *p, uint32_t i);

/** Word `i` of `p`'s effective set, as `cap_word` gives the permitted one,
 * and `cred_cap_eff` in the first user namespace. */
uint32_t cap_eff_word(const process_t *p, uint32_t i);

/** Whether `p` holds the capability `cap`, 0 to CAP_LAST_CAP, in its
 * effective set (`cap_eff_word`), in its own user namespace. */
int cap_holds(const process_t *p, uint32_t cap);

/** Store the permitted and effective sets of the copy `c` as `cap_word` and
 * `cap_eff_word` give them, and set `caps_own`, before a call changes them;
 * nothing for credentials whose sets are stored already. */
void cap_own(struct cred *c);

/**
 * unshare(2) takes the flags. CLONE_NEWUSER gives the caller, which must be
 * a process of one thread, a new user namespace, in which it has every
 * capability, and needs no privilege. The other CLONE_NEW flags need
 * privilege in the caller's user namespace, or in the new one with
 * CLONE_NEWUSER, and give the caller new namespaces of those kinds, except
 * that CLONE_NEWPID's is the one its next children are made in, and is
 * -EINVAL when those already have a namespace other than the caller's.
 * CLONE_FILES and CLONE_FS give it a descriptor table and directories of its
 * own, and CLONE_NEWNS and CLONE_NEWUSER imply CLONE_FS. CLONE_SYSVSEM is
 * taken and does nothing, and CLONE_THREAD, CLONE_SIGHAND and CLONE_VM are
 * taken for a process of one thread. A cgroup or time namespace, or a flag
 * outside these, in the upper half of an x86-64 long too, is -EINVAL.
 * 0, or -EINVAL, -EPERM, -EUSERS, -ENOSPC or -ENOMEM.
 */
long sys_unshare(isr_params_t *params);

/**
 * setns(2) takes a descriptor open on a namespace, as an open of a
 * /proc/PID/ns file gives, and the namespace's CLONE_NEW flag or 0 for any
 * kind. Joining a user namespace other than its own needs a process of one
 * thread whose directories are its own, privileged in that namespace, and
 * gives it every capability there. Joining another kind needs privilege in
 * the caller's user namespace and in the one that owns the target. A PID
 * namespace must be the caller's or below it, and becomes the one its next
 * children are made in; a mount namespace needs directories of the
 * caller's own. A pidfd in place of the descriptor takes the CLONE_NEW
 * flags of one or more kinds, and the caller joins each of those namespaces
 * of its process or none: the user namespace first, the others then judged
 * with the capabilities it gives. 0, or -EBADF for no descriptor, -EINVAL
 * for one that is neither a namespace's nor a pidfd, a flag of another kind
 * or a caller these rules exclude, -EPERM without the privilege, -ESRCH for
 * a pidfd's process that has ended, or -ENOMEM.
 */
long sys_setns(isr_params_t *params);

/**
 * The init of the PID namespace of `p`, when `p` is not in the first: the
 * kernel id children are given to when their parent ends, 0 for the
 * system's init. A namespace whose init has ended has none, and a fork into
 * it fails with -ENOMEM.
 */
uint32_t ns_reaper(const process_t *p);

/** Called as `p` ends: when `p` is the init of its PID namespace, the
 * namespace loses its init, and every other process in it or below it that
 * has not ended is sent SIGKILL. Otherwise it does nothing. */
void ns_reaper_gone(const process_t *p);

/* The bits of CLONE_NEW flags clone and unshare take. */
#define CLONE_NEWNS     0x00020000u
#define CLONE_NEWCGROUP 0x02000000u
#define CLONE_NEWUTS    0x04000000u
#define CLONE_NEWIPC    0x08000000u
#define CLONE_NEWUSER   0x10000000u
#define CLONE_NEWPID    0x20000000u
#define CLONE_NEWNET    0x40000000u
#define CLONE_NEW_ANY                                                                          \
    (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET | \
     CLONE_NEWCGROUP)

/**
 * The namespace of kind `kind` of the process `p`, with a reference the
 * caller drops with `ns_put`, for /proc/PID/ns; NULL past the kinds, and for
 * a thread that has ended and let go of its namespaces (`ns_exit`), which
 * keeps its user and its PID namespace.
 */
struct ns_common *ns_of(const process_t *p, int kind);

/** Take a reference to `c`, which `ns_put` drops. */
void ns_get(struct ns_common *c);

/**
 * Drop a reference to `c`, which may be NULL. The last one frees the
 * namespace a grace period later, for a walk that stands on its file
 * (fs/nsfs.c), and does what the end of its kind does: a mount namespace's
 * mounts and bit go (`vfs_mntns_gone`), a network or IPC namespace's
 * objects are let go (`net_ns_gone`, `ipc_ns_gone`), and the references it
 * had to its owner, and to its parent for a user or PID namespace, are
 * dropped in turn. The first namespaces are never freed.
 */
void ns_put(struct ns_common *c);

/** The name of kind `kind` as /proc/PID/ns names its file, "user" to
 * "ipc"; NULL past them. */
const char *ns_kind_name(int kind);

/** Write "KIND:[INUM]", the target of a /proc/PID/ns link, for `c` into
 * `out`, of at least 24 bytes. */
void ns_link_name(const struct ns_common *c, char *out);

/** A descriptor of the current process open on `c`, read-only, with
 * O_CLOEXEC from `oflag`, as an open of a /proc/PID/ns file gives; or
 * -errno. The descriptor has a reference to `c` until it is closed. */
int32_t nsfs_open(struct ns_common *c, uint32_t oflag);

struct fd_entry;
/** The namespace the descriptor `e` is open on, NULL for another kind of
 * descriptor or none. */
struct ns_common *nsfs_ns(const struct fd_entry *e);

/* What the other subsystems do for their namespaces, defined with them. */

/** Take the lock of the tree of mounts once no unmount is between the drain of
 * its mount's operations and its finding whether the mount stays, as a
 * namespace's making does before it checks its limits, so that its copy
 * (`vfs_mntns_copy`) leaves out no mount an unmount then keeps. The caller
 * gives the lock back with `vfs_tree_unlock` (vfs.h); one with no process does
 * not wait for the unmounts (fs/vfs.c). */
void vfs_tree_settle(void);

/** Give the mount namespace of id `to` a copy of each mount that of id
 * `from` sees, sharing their file systems (`vfs_mount_copy`); the memfd
 * mount, which no walk reaches, it sees as it is. In the caller's hold of the
 * lock (`vfs_tree_settle`): 0, or -ENOMEM with some made, which the end of the
 * namespace unmounts (`vfs_mntns_gone`). With `less`, for a namespace of
 * another user namespace, a copy of a shared mount only receives from it,
 * and the copies cannot be taken apart there (`locked` in vfs.h), as on
 * Linux (fs/vfs_ns.c). */
int vfs_mntns_copy(uint32_t from, uint32_t to, int less);

/** Move the root and the working directory of `p`, which has just entered
 * a mount namespace copied from the one it was in, to the copies of the
 * mounts they were on; a place on a mount the namespace did not copy stays
 * where it is. The puts may sleep (fs/vfs_ns.c). */
void vfs_mntns_moved(process_t *p);

/** Give `p`, which has just joined a mount namespace by setns, the root of
 * that namespace's tree, with the mounts stacked on it crossed, as its root
 * and its working directory, as Linux's `mntns_install` does. The puts may
 * sleep (fs/vfs_ns.c). */
void vfs_mntns_joined(process_t *p);

/** The end of the mount namespace of id `id`: unmount what it alone saw,
 * and take the id from every mount's view. May sleep (fs/vfs_ns.c). */
void vfs_mntns_gone(uint32_t id);

/** The user.max_mnt_namespaces of `ns`, as /proc/sys/user shows it to a
 * process of `ns`. */
int32_t ns_max_mnt(struct userns *ns);

/** Set the user.max_mnt_namespaces of `ns` to `v`, from 0 to 0x7FFFFFFF:
 * 0, or -EINVAL out of that range. It limits the namespaces made after. */
int ns_set_max_mnt(struct userns *ns, int32_t v);

/** The user.max_user_namespaces of `ns`, as /proc/sys/user shows it to a
 * process of `ns`. */
int32_t ns_max_user(struct userns *ns);

/** Set the user.max_user_namespaces of `ns` to `v`, from 0 to 0x7FFFFFFF:
 * 0, or -EINVAL out of that range. It limits the namespaces made after. */
int ns_set_max_user(struct userns *ns, int32_t v);

/** Register the namespaces' files of /proc/sys/user that the table of
 * synthfs.c does not have: max_user_namespaces (component.h). */
void ns_start(void);

/** The end of the network namespace `ns`: its sockets and connections,
 * which have no reference to it, move to a namespace no process is in,
 * nothing is closed, its interfaces leave it, and the datagrams on their way
 * to it, its unfinished ones, its path MTUs, its tracked connections and its
 * filter's rules are dropped (network/socket/socket.c). */
void net_ns_gone(struct netns *ns);

/** The `lo` of `ns`, a new network namespace, down and with no address, as
 * Linux makes one, from the heap, with the namespace's first routing rules
 * and its own IPv4 and IPv6 settings of `all` and `default`
 * (`netconf_ns_start`, `nd6_ns_start`): the namespace frees it with `kfree`
 * when it ends. NULL when memory is short (network/netif.c). */
struct netdev *netif_ns_lo_new(const struct netns *ns);

/** The end of the IPC namespace `ns`: its semaphore sets and message queues
 * are removed, its shared memory segments are marked for removal, and its
 * POSIX message queues lose their names (ipc/sysv.c). */
void ipc_ns_gone(struct ipcns *ns);

#endif /* _NS_H_ */

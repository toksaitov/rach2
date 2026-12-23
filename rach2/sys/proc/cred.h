/* A process's rights: its ids, groups, capabilities and user namespace, in a
 * record of their own that is replaced whole. */
#ifndef _CRED_H_
#define _CRED_H_

#include "../lib/kdef.h"
#include "../lib/kint.h"
#include "../lib/rcu.h"

struct process;
struct userns;

/* The supplementary groups setgroups takes at most, Linux's NGROUPS_MAX. */
#define NGROUPS_MAX 65536

/*
 * A list of supplementary groups, sorted, which the credentials that name it
 * share, as Linux's group_info: a copy of a record takes a reference and
 * setgroups makes a new list, so a list never changes once made. `gid` has
 * `n` entries; it is declared with one so that the list is one allocation.
 */
struct group_list {
    volatile unsigned int refs;
    uint32_t n;
    uint32_t gid[1];
};

/*
 * The credentials of a thread, as Linux's struct cred: the V7 model with
 * POSIX saved ids, the capabilities and the user namespace they hold in.
 *
 * A record never changes once a thread has it (`cred_set`). A change is made
 * to a copy (`cred_prepare`), which then takes the old record's place in one
 * store (`cred_commit`), so a reader finds the ids and the capabilities of
 * one moment. Only the thread itself replaces its record, so it reads its own
 * with no lock. Another thread reads it in a read section of RCU
 * (`proc_cred`), since a record is freed a grace period after its last
 * reference goes.
 */
struct cred {
    volatile unsigned int refs; /* the one member that changes */
    /* The identity of the credentials, which stands for the pointer Linux
     * compares: new in each copy, never 0. A thread made with CLONE_THREAD
     * shares its creator's record; any other new process, an exec and each
     * call that changes a credential take a copy. linkat's AT_EMPTY_PATH
     * compares it with a description's opener's
     * (`fd_ofd_opener_is_current`). */
    uint64_t id;
    /* The real, effective and saved ids. An exec passes the real ones
     * through, applies the file's set-id bits to the effective ones and sets
     * the saved ones to those; the id calls change them by the POSIX rules: a
     * privileged caller sets any, and another only moves among its own
     * three. */
    uint32_t ruid;
    uint32_t euid;
    uint32_t suid;
    uint32_t rgid;
    uint32_t egid;
    uint32_t sgid;
    /* The file-system ids, which the file access checks and the owner of a
     * new file go by (`cred_fsuid`, `cred_fsgid`). While its bit of `fs_own`
     * is clear an id is the effective one; setfsuid and setfsgid store an id
     * here and set its bit, and every call that sets user ids, or group ids,
     * and an exec clear it, as Linux sets the id to the effective one
     * there. */
    uint32_t fsuid;
    uint32_t fsgid;
    uint32_t fs_own; /* PROC_FSUID_OWN, PROC_FSGID_OWN */
    /* The capabilities, in Linux's five sets of capget's two words each (the
     * CAP_ numbers in process.h), which the thread holds in its user
     * namespace. `cap_prm` and `cap_eff` are the permitted and effective sets
     * while `caps_own` is set. Until a call first changes them it is clear,
     * and the thread holds what its effective uid gives it, every capability
     * for root and none for another (`cap_word`), as the kernel's first
     * record holds them. `bset_lost` are those dropped from the bounding set,
     * which no exec gives back; `cap_inh` and `cap_amb` the inheritable and
     * ambient sets, the ambient one within the inheritable and the permitted
     * sets; and `securebits` the SECBIT_ flags. An exec, the calls that set
     * user ids and capset change them as Linux's commoncap.c does
     * (syscall_proc.c), and making or joining a user namespace gives every
     * capability there (ns.c). */
    uint32_t caps_own;
    uint32_t cap_prm[2];
    uint32_t cap_eff[2];
    uint32_t bset_lost[2];
    uint32_t cap_inh[2];
    uint32_t cap_amb[2];
    uint32_t securebits;
    /* The user namespace, with a reference; NULL for the first. */
    struct userns *userns;
    /* The supplementary groups: `ngroups` gids, sorted, at `groups`, which
     * points into the shared list `group_list`, NULL with it for none
     * (`cred_groups_set`). */
    uint32_t ngroups;
    const uint32_t *groups;
    struct group_list *group_list;
    struct rcu_head rcu;
};

/* The credentials the kernel's own threads and the first process begin with:
 * root, with every capability. */
extern struct cred init_cred;

/** Take a reference to `c` and return it. */
const struct cred *cred_get(const struct cred *c);

/** The credentials of thread `p` with a reference, for a reader that may sleep
 * before it is done with them, as Linux's get_task_cred. */
const struct cred *proc_cred_get(const struct process *p);

/** Drop a reference to `c`, which may be NULL: a thread's, or that of a copy
 * no thread was given. The last frees the record after a grace period. Any
 * context. */
void cred_put(const struct cred *c);

/** A copy of `from`, with one reference and an identity of its own, for the
 * caller to change and then give to a thread; NULL when memory is short. */
struct cred *cred_copy(const struct cred *from);

/** A copy of the running thread's credentials (`cred_copy`), as Linux's
 * prepare_creds. */
struct cred *cred_prepare(void);

/** Give the thread `p`, which is the running one or has not run, the record
 * `c` with the caller's reference, and drop the one it had. `c` changes no
 * more. */
void cred_set(struct process *p, const struct cred *c);

/**
 * Give the running thread the changed copy `c`, as Linux's commit_creds.
 * When its effective or file-system ids move, its address space stops being
 * dumpable, for every thread that shares it, and it loses its parent-death
 * signal, so the parent it had cannot signal the identity it now has.
 */
void cred_commit(struct cred *c);

/**
 * A new list of `n` supplementary groups, at most NGROUPS_MAX, with one
 * reference and its `gid` for the caller to fill and then sort
 * (`proc_groups_sort`); NULL when memory is short or `n` is too many. `n`
 * of 0 gives a list with no entry.
 */
struct group_list *proc_groups_alloc(uint32_t n);

/** Sort the gids of `list`, which no thread uses yet. */
void proc_groups_sort(struct group_list *list);

/** Drop a reference to `list`, which may be NULL; the last frees it. Any
 * context. */
void proc_groups_put(struct group_list *list);

/** Make `list`, whose reference the caller gives, the supplementary groups of
 * the copy `c`, which no thread has yet. */
void cred_groups_set(struct cred *c, struct group_list *list);

#endif /* _CRED_H_ */

/* The cgroup tree and the cgroup2 file system's shared records. */
#ifndef RACH2_CGROUP_TREE_H
#define RACH2_CGROUP_TREE_H

#include "cgroup.h"

#define CGROUP_CONTROLLERS 8
#define CGROUP_NAME_MAX    255

struct cgroup_node {
    struct cgroup *group;
    unsigned int file; /* 0 for the directory, otherwise a file index. */
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
};

/* The one set of memberships for a group in the unified hierarchy. */
struct css_set {
    struct cgroup *group;
};

/*
 * A group. Three locks keep the hierarchy, as in Linux
 * (kernel/cgroup/cgroup.c:73-110), each taken inside the one before it:
 *
 * `cgroup_mutex` (`cgroup_lock`), which its holder may sleep with, is held by
 * every change of the tree, of a name and of the controllers given to the
 * children, and by whoever must find the tree still. A reader of the files has
 * a reference to its group alone: it goes through `children` and `next` in a
 * read section of RCU, compares names between `cgroup_names_begin` and
 * `cgroup_names_retry`, and reads a word of a group, as `subtree` or
 * `populated`, as it stands, as Linux's seq_show operations do.
 * `cgroup_threadgroup_rwsem` is held to read by a fork from its admission to
 * its success or failure (`group_can_fork`) and by a thread as it begins to end
 * (`cgroup_change_begin`), and to write by a migration (`cgroup_attach_lock`),
 * which so finds, moves and counts one set of threads.
 * `css_set_lock` (`css_set_lock_take`), a spinlock, keeps which group each
 * thread is in, the counts of threads and of groups below, the frozen state,
 * a name for a reader without the others, and the list of groups whose
 * events changed. The process list's lock is taken inside it.
 *
 * The scheduler reads a thread's group, the controllers and the CPU usage
 * under its own lock, which a change of them takes too. `refs` is atomic. A
 * group is freed a grace period of RCU after its last reference went, so that
 * whoever finds one through a thread's record in a read section may read it.
 */
struct cgroup {
    struct css_set css;
    struct cgroup *parent;
    struct cgroup *children;
    struct cgroup *next;
    struct cgroup_node *nodes;
    uint64_t ino;
    volatile unsigned int refs;  /* The holders, the tree among them. */
    struct cgroup *dead_next;    /* The next group to free (`dead_lock`). */
    struct cgroup *changed_next; /* The next group whose events changed. */
    unsigned int changed;        /* Which (CGROUP_TELL_*); 0 off that list. */
    unsigned int threads;        /* Threads here, by `cgroup_counted`. */
    unsigned int populated;      /* Those here and below. */
    unsigned int subdirs;        /* Direct children. */
    unsigned int descendants;    /* Direct and indirect children. */
    unsigned int dying;          /* Removed descendants still being held. */
    unsigned int subtree;        /* Controllers distributed to the children. */
    unsigned int frozen;         /* cgroup.events' frozen, which freezer.c sets. */
    int removed;
    void *psi; /* its pressure (mm/psi.c), NULL at the root, the machine's */
    void *states[CGROUP_CONTROLLERS];
    char name[CGROUP_NAME_MAX + 1];
    /* The run time of the group's own threads and of the groups removed from
     * below it, in nanoseconds (`cgroup_cpu_ns`), and whether its parent has
     * it since the group's own removal; under the scheduler's lock. Every
     * charge writes it, so it lies away from `parent` and `states`, which
     * the charges on every processor read. */
    uint64_t cpu_ns;
    int cpu_folded;
};

/** Take and give back `cgroup_mutex`. It may sleep, so a caller looks a group
 * up, or whether it is `removed`, after. */
void cgroup_lock(void);
void cgroup_unlock(void);

/** Keep every fork and every end of a thread out while a migration finds and
 * moves a process, as Linux's cgroup_attach_lock. The caller holds
 * `cgroup_mutex`. */
void cgroup_attach_lock(void);
void cgroup_attach_unlock(void);

/** Take `css_set_lock` with interrupts off, and give it back with the flags
 * the take returned. */
uint32_t css_set_lock_take(void);
void css_set_lock_give(uint32_t flags);

/* The files of a group whose change its watchers are told of. */
#define CGROUP_TELL_EVENTS     1u /* cgroup.events */
#define CGROUP_TELL_PIDS       2u /* pids.events */
#define CGROUP_TELL_PIDS_LOCAL 4u /* pids.events.local */

/** Note that the files `what` of the group changed, for `cgroup_events_tell`.
 * Under `css_set_lock`. */
void cgroup_events_mark(struct cgroup *group, unsigned int what);

/** Have the hierarchy's thread tell the watchers of each file noted by
 * `cgroup_events_mark`, as Linux leaves it to kernfs_notify's work. The caller
 * holds no spinlock. */
void cgroup_events_tell(void);

/** Compare a terminated name with len bytes of a name. */
int cgroup_name_eq(const char *name, const char *s, size_t len);

/** Construct a child of `parent`, not yet in the tree, which the caller then
 * puts there with `cgroup_link` or frees with `cgroup_discard`. Under
 * `cgroup_mutex`. */
int cgroup_create(struct cgroup *parent, const char *name, struct cgroup **out);

/** Put a group `cgroup_create` made, whose inodes are ready, in the tree,
 * where readers find it at once, and give the tree the first reference. Under
 * `cgroup_mutex`. */
void cgroup_link(struct cgroup *group);

/** Free a group `cgroup_create` made that was never in the tree. Under
 * `cgroup_mutex`. */
void cgroup_discard(struct cgroup *group);

/** Remove an empty leaf and drop the tree's reference. Under
 * `cgroup_mutex`. */
int cgroup_remove(struct cgroup *group);

/** The run time of the threads in `group` and below it since each began, in
 * nanoseconds, summed over the groups as Linux's cgroup_rstat_flush gathers
 * it for a reader, since a charge counts it in the thread's own group alone.
 * The caller holds the group. */
uint64_t cgroup_cpu_ns(const struct cgroup *group);

/** Give a group another name, which the caller has checked. Under
 * `cgroup_mutex`. */
void cgroup_rename(struct cgroup *group, const char *name);

/** Begin a read of groups' names beside a rename, and ask whether one came
 * between, after which the reader reads them again, as Linux's kernfs reads
 * names under `kernfs_rename_lock`. Any context. */
uint32_t cgroup_names_begin(void);
int cgroup_names_retry(uint32_t seq);

/** Return the closest common ancestor of two groups. */
struct cgroup *cgroup_common(struct cgroup *a, struct cgroup *b);

/** Return a private namespace root, or NULL in the initial namespace. */
struct cgroup *cgroup_private_root(const struct process *thread);

/** Return the namespace root of a process, or the unified root. */
struct cgroup *cgroup_ns_root(const struct process *thread);

/** Copy the path to group relative to root, including any leading '..'
 * needed for a group outside the namespace. Return 0 or -ENAMETOOLONG. The
 * caller holds the group, and `css_set_lock`. */
int cgroup_path(struct cgroup *group, struct cgroup *root, char *buf, uint32_t cap);

/** Whether the thread is a user's and has not begun to end, so that a move, a
 * freeze or a kill of its group is for it. */
int cgroup_live(const struct process *thread);

/** Whether the thread is a user's and still in the count of its group, which
 * it leaves late in its end, once its memory and files are gone
 * (`group_exit`). cgroup.threads lists it until then. */
int cgroup_counted(const struct process *thread);

/** Whether a thread of the process of `p` is still in the count of `group`.
 * cgroup.procs lists the process as long, so that a group whose list has
 * been read empty can be removed. The caller holds the list lock. */
int cgroup_counts_process(const struct cgroup *group, const struct process *p);

/** The first live thread (`cgroup_live`) of the process of `p`, or NULL
 * after its last exit. The caller holds the list lock or is in a read section
 * of RCU, which keeps the thread. */
struct process *cgroup_live_thread(const struct process *p);

/** `cgroup_live_thread` with a reference, which the caller drops with
 * `proc_ref_put`. The caller keeps `p`. */
struct process *cgroup_live_thread_ref(const struct process *p);

/** Move all live threads in the target process. The caller checks access and
 * holds `cgroup_mutex` and `cgroup_attach_lock`. */
int cgroup_move(struct cgroup *to, struct process *thread);

/** Pin a clone3 destination on an unpublished child. Under `cgroup_mutex`,
 * which the caller keeps to the end of the fork (`cgroup_clone_into`). */
int cgroup_fork_into(struct process *child, struct cgroup *dst);

/** Return the mask of controllers available to distribute from group. */
unsigned int cgroup_available(const struct cgroup *group);

/** Set the whole subtree mask, checking availability and populated groups.
 * Under `cgroup_mutex`. */
int cgroup_set_subtree(struct cgroup *group, unsigned int mask);

/** Return the controller at index, or NULL at the end of the registrations. */
const struct cgroup_controller *cgroup_controller_at(unsigned int index);

/** Set the callback that tells the watchers of a group's cgroup.events, which
 * its caller holds, in the hierarchy's thread. Called once at boot. */
void cgroup_set_population_notify(void (*notify)(struct cgroup *group));

#endif

/* The unified cgroup hierarchy and its controllers' interfaces. */
#ifndef RACH2_CGROUP_H
#define RACH2_CGROUP_H

#include "../../lib/kdef.h"
#include "../../lib/kint.h"

struct cgroup;
struct process;
struct cgroup_controller;

/* A registered file. A read supplies the requested slice of the file, as
 * vfs_ops.read does, and a write consumes a whole record in a kernel buffer,
 * each beside other reads and writes and beside changes of the tree: the caller
 * holds the group, and the controller's own locks cover what takes more than
 * one word. A write may still run as its group is removed, whose state stays
 * until the caller's reference goes. The state belongs to the cgroup, even if
 * the caller opened the file through a bind mount. */
struct cgroup_file {
    const char *name;
    unsigned int mode;
    int32_t (*read)(struct cgroup *group, void *state, void *buf, uint32_t count, uint64_t offset);
    int32_t (*write)(struct cgroup *group, void *state, const void *buf, uint32_t count);
};

/*
 * A controller and its files. The cgroup core calls can_fork, cancel_fork,
 * fork, exit and attach with css_set_lock held (tree.h), so they do not
 * sleep, and what they keep is under it; charge_time with only the scheduler
 * lock; online and can_attach under cgroup_mutex; and charge_memory with
 * whatever its caller holds. Each cgroup has zeroed, controller-private storage
 * of state_size bytes. online initializes it, and offline releases it a grace
 * period after the last reference to the removed group has been dropped, in the
 * hierarchy's thread.
 *
 * Fork admission may reserve resources. If it succeeds, exactly one of
 * cancel_fork and fork follows. Exit follows fork when the thread ends.
 * The initial task starts in the root group without a fork callback.
 *
 * Migration moves the live threads of one process together. can_attach
 * validates the whole move without reserving anything. If every controller
 * agrees, attach is called with the old and new group and the thread group
 * representative, after all membership pointers have changed.
 *
 * A positive memory charge may fail. A negative charge must succeed. A
 * controller that retains allocation ownership gets a cgroup reference
 * while the allocation is charged to it and drops it on uncharge.
 *
 * A NULL name denotes a controller available in every group, omitted from
 * cgroup.controllers. For named controllers, the parent's subtree_control
 * makes the controller's files available. State exists in every group
 * independently of whether the files are visible there. Optional hooks
 * may be NULL.
 */
struct cgroup_controller {
    const char *name;
    const struct cgroup_file *files;
    unsigned int file_count;
    size_t state_size;
    int (*online)(struct cgroup *group, void *state);
    void (*offline)(struct cgroup *group, void *state);
    int (*can_fork)(struct cgroup *group, struct process *child);
    void (*cancel_fork)(struct cgroup *group, struct process *child);
    void (*fork)(struct cgroup *group, struct process *child);
    void (*exit)(struct cgroup *group, struct process *thread);
    int (*can_attach)(struct cgroup *from, struct cgroup *to, struct process *thread);
    void (*attach)(struct cgroup *from, struct cgroup *to, struct process *thread);
    void (*charge_time)(struct cgroup *group, struct process *thread, uint64_t ns);
    int (*charge_memory)(struct cgroup *group, struct process *thread, long pages);
};

/** Register a controller at boot. The definition and files must last
 * until shutdown. Return 0 or a negative errno. */
int cgroup_register(const struct cgroup_controller *controller);

/** Return the unified hierarchy's permanent root. */
struct cgroup *cgroup_root(void);

/** Return the thread's current group, or the root for a thread without
 * explicit membership. The group stays while the caller holds css_set_lock or
 * the scheduler lock, or is in a read section of RCU, and the caller's own
 * while a fork or a move of it is kept out (`cgroup_change_begin`,
 * `cgroup_mutex`). */
struct cgroup *cgroup_member(const struct process *thread);

/** cgroup_member with a reference, which the caller drops with cgroup_put.
 * The caller holds the thread's record. */
struct cgroup *cgroup_member_get(const struct process *thread);

/** Begin and end a change of a thread group's live threads that a migration
 * must not meet half done, as Linux's cgroup_threadgroup_change_begin and
 * _end: a fork, which the hooks bracket, and the mark of a thread that begins
 * to end. The beginning may sleep. */
void cgroup_change_begin(void);
void cgroup_change_end(void);

/** Borrow the group's parent, or NULL at the root. The parent lives at
 * least as long as this group. */
struct cgroup *cgroup_parent(const struct cgroup *group);

/** Take another reference to a group that the caller holds, or that a lock
 * or a read section keeps with its last reference not gone. Any context. */
void cgroup_get(struct cgroup *group);

/** Take a reference to a group found under a lock that keeps its record,
 * unless its last one has gone, as Linux's css_tryget: 1 when taken, or 0. Any
 * context. */
int cgroup_get_live(struct cgroup *group);

/** Drop a reference. The last one leaves the group to the hierarchy's
 * thread, which frees it, as Linux's css_release leaves it to work. Any
 * context, an interrupt among them. */
void cgroup_put(struct cgroup *group);

/** Return nonzero if group is at or below ancestor. */
int cgroup_contains(const struct cgroup *ancestor, const struct cgroup *group);

/** Return the registered controller's private state for a held group.
 * The controller provides any locking required for access to its state. */
void *cgroup_state(const struct cgroup *group, const struct cgroup_controller *controller);

/** Return whether the controller is enabled for this group. Hold
 * cgroup_mutex or the scheduler lock, or a reference to the group, whose answer
 * may then be the one a change under way replaces. */
int cgroup_enabled(const struct cgroup *group, const struct cgroup_controller *controller);

/** Select a clone3 destination by directory descriptor, before admitting
 * the new child to the controllers. Return 0 or a negative errno. A success
 * leaves cgroup_mutex held until the fork hooks end the admission, as
 * Linux's cgroup_css_set_fork does, so that the group stays in the tree. */
int cgroup_clone_into(struct process *child, int fd);

/** Register the namespace root lookup at boot. The callback borrows the
 * root retained by the process's cgroup namespace, or returns NULL for
 * the initial namespace. It is asked of the caller's own process alone, whose
 * namespaces no other thread changes. */
void cgroup_register_namespace(struct cgroup *(*root_of)(const struct process *thread));

#endif

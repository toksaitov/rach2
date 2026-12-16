#ifndef _NSFS_H_
#define _NSFS_H_

/*
 * nsfs: the files of namespaces, whose node is a namespace itself, as
 * Linux's nsfs has them. A bind of /proc/PID/ns/KIND shows one and holds its
 * namespace for as long as it lasts, which is how `ip netns add` and Docker
 * keep a network namespace with no process in it.
 */

struct vfs_mount;
struct vfs_ref;
struct ns_common;

extern const struct vfs_type vfs_nsfs_type;

/** NSFS_MAGIC, which statfs(2) gives for a namespace's file, Linux's. */
#define NSFS_MAGIC 0x6e736673u

/**
 * Make `ref`, a bind's source that the walk found and holds, the file of
 * the namespace it names when it is a /proc/PID/ns/KIND link, as Linux's
 * walk follows that link to the namespace's own file: the walk's reference
 * is let go, and `ref` holds the namespace's node on the kernel's mount of
 * nsfs instead, with an operation counted on it, as a walk leaves one
 * (`vfs_enter`). 0 with `ref` unchanged for any other node, 1 with it
 * replaced, or -errno with it released: those of following the link
 * (`procfs_ns_hold`), -ENOMEM, or -EINVAL for a mount namespace no newer
 * than the caller's, whose bind could make a loop of namespaces that hold
 * each other, which Linux refuses too (`mnt_ns_loop`). Under the big lock.
 */
int nsfs_source(struct vfs_ref *ref);

/** Whether `m` is the kernel's mount of nsfs, which no namespace sees and
 * every bind of a namespace shows. */
int nsfs_is_kernel(const struct vfs_mount *m);

/** The namespace the node `node` of a mount of nsfs is, which the mount's
 * hold keeps. */
struct ns_common *nsfs_node_ns(void *node);

#endif

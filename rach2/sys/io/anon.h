#ifndef _ANON_H_
#define _ANON_H_

/*
 * The header of the objects behind descriptors that name no file: an
 * eventfd, an epoll set, a timerfd, an inotify instance, a signalfd, a
 * message queue and a namespace file. Such a descriptor has type
 * FD_TYPE_ANON and a `priv` that points at an object beginning with this
 * header. /proc/PID/fd shows its link as "anon_inode:NAME", as Linux does;
 * a message queue's as "/NAME", the path of its file in the mqueue file
 * system, with " (deleted)" once mq_unlink has taken the name; a
 * namespace file's as its NAME alone, "KIND:[INUM]", as nsfs's; and that of
 * an object opened with O_PATH (pathobj.h) alone too, where `whole` is set.
 */
struct anon_obj {
    const char *name;
    int whole; /* 1 for a name that is the link's whole text */
};

#endif /* _ANON_H_ */

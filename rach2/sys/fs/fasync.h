#ifndef _FASYNC_H_
#define _FASYNC_H_

/*
 * The signal a program asks for with O_ASYNC when a descriptor can be read or
 * written, Linux's fasync: fcntl's F_SETFL and ioctl's FIOASYNC turn it on for
 * an open file description, and the description's owner (fowner.h) is sent
 * SIGIO, or the signal F_SETSIG chose.
 *
 * Linux has each object call kill_fasync beside the wake of its waiters. Here
 * the record of a description with O_ASYNC stands on the wait queue that poll
 * names for the object, as an epoll registration's does (io/epoll.c), so the
 * wakes that tell a poller of a change have the signal sent too, and an object
 * takes part by a flag of its operations (FILE_OPS_ASYNC). A wake runs under
 * locks that come after a signal's, so the record starts a timer whose time has
 * passed, and the timer's interrupt sends the signal with no lock held.
 */

#include "../lib/kint.h"

struct fd_entry;
struct open_file;

/** Whether the object of `e` sends signals for O_ASYNC: the console, a socket
 * of the network, and one whose operations have FILE_OPS_ASYNC. For any other,
 * as on Linux for a file with no `fasync`, F_SETFL passes over the flag and
 * FIOASYNC is ENOTTY. */
int fasync_has(const struct fd_entry *e);

/** Whether `ofd` has O_ASYNC. */
int fasync_on(const struct open_file *ofd);

/**
 * Turn O_ASYNC of the description of `e` on or off. A signal set by F_SETSIG
 * then names `fd`, the caller's number for it. A terminal whose description has
 * no owner gets one, its foreground group or else the calling process, as
 * Linux's __tty_fasync gives, and a tap device the calling process, as its
 * tun_chr_fasync. Returns 0, -ENOTTY for an object that sends none
 * (`fasync_has`) or a terminal hung up since the open, -EPERM for a /dev/fuse
 * that serves no mount yet, whose queue is not settled before
 * (`device_clone`), or -ENOMEM. May sleep.
 */
int32_t fasync_set(struct fd_entry *e, int fd, int on);

/** Turn O_ASYNC of `ofd` off as its last descriptor closes, before the object
 * it names is released. May wait for a signal being sent. */
void fasync_release(struct open_file *ofd);

/** The result `rc` of a write of `asked` bytes to `e`, returned as it is. One
 * that found no room for all of them has the owner told when there is room
 * (`fasync_no_room`). The caller holds no lock. */
int32_t fasync_wrote(struct fd_entry *e, int32_t rc, uint32_t asked);

/**
 * Have the owner of the description of `e` told of the next room, if it has
 * O_ASYNC, since a write found none. A terminal and a socket tell of room only
 * after this, as Linux's do by TTY_DO_WRITE_WAKEUP and SOCKWQ_ASYNC_NOSPACE:
 * each write to them ends with a wake for room, and a handler that writes would
 * otherwise signal itself for ever. The caller holds no lock.
 */
void fasync_no_room(struct fd_entry *e);

#endif /* _FASYNC_H_ */

#ifndef _FOWNER_H_
#define _FOWNER_H_

/*
 * The owner of an open file description, whom the kernel signals for it,
 * Linux's struct fown_struct: a thread, a process or a process group that
 * fcntl's F_SETOWN and F_SETOWN_EX or a socket's FIOSETOWN and SIOCSPGRP name.
 * It is sent SIGURG when urgent data comes to a TCP connection
 * (network/tcp/tcp.c), and SIGIO, or the signal F_SETSIG chose, when a
 * description with O_ASYNC can be read or written (fasync.h).
 *
 * An owner is kept by its kernel id and the serial of the id's lifetime, as a
 * pidfd keeps its process (proc/pidfd.c), so a later process given the same id
 * is not taken for it. The record is made at a description's first owner and
 * lasts until the description and, for a network socket, the socket have let
 * it go; each has a reference.
 */

#include "../lib/kint.h"

struct open_file;
struct fown;

/* What an owner names, by Linux's F_OWNER_ numbers, which F_SETOWN_EX takes. */
#define FOWN_THREAD  0
#define FOWN_PROCESS 1
#define FOWN_GROUP   2

/**
 * Make the thread, process or group that the caller names `who` the owner of
 * the description `ofd`, or take away its owner for a `who` of 0, as Linux's
 * __f_setown does. The caller's real and effective user ids are kept, by which
 * a signal is allowed. Returns 0, -ESRCH for a `who` that names nothing, with
 * the owner as it was, or -ENOMEM.
 */
int32_t fown_set(struct open_file *ofd, int type, int who);

/**
 * Make the process group `group`, by its kernel id and `serial`, or for 0 the
 * calling process, the owner of `ofd` if it has none, as a terminal's O_ASYNC
 * does on Linux (__f_setown without `force`). 0 or -ENOMEM.
 */
int32_t fown_set_default(struct open_file *ofd, uint32_t group, uint64_t serial);

/** Have the owner of `ofd` sent `signo` in place of SIGIO, or SIGIO again for
 * 0, as F_SETSIG does: 0, -EINVAL for a number that is no signal's, or -ENOMEM.
 */
int32_t fown_signo_set(struct open_file *ofd, uintptr_t signo);

/** The signal F_SETSIG chose for `ofd`, or 0. */
int fown_signo(const struct open_file *ofd);

/**
 * Send the owner of `ofd`, if it has one, the signal of O_ASYNC, as Linux's
 * send_sigio: a SIGIO from the kernel, or the signal F_SETSIG chose, whose
 * siginfo has the reason `code`, one of Linux's POLL_ codes, the poll events
 * `band` and the descriptor `fd`. Any context, with no lock held that comes
 * after the process list's.
 */
void fown_signal_io(const struct open_file *ofd, int fd, int code, uint32_t band);

/** The owner of `ofd` as the caller sees it: its id, or 0 when there is none,
 * when it has ended, and when the caller's PID namespace does not see it; and
 * its FOWN_ type in `*type`, FOWN_THREAD before the first owner. */
uint32_t fown_read(const struct open_file *ofd, int *type);

/** Take one more reference to `f`, and drop one, or none for NULL. */
struct fown *fown_get(struct fown *f);
void fown_put(struct fown *f);

/**
 * Owe the owner `f` a SIGURG: a segment brought urgent data. The caller is in
 * the network's bracket (network/net.h) with its socket's lock, after which
 * no signal may be posted, so the record waits on the processor's list, with a
 * reference, until the outermost bracket ends (`fown_post`).
 */
void fown_owe_urgent(struct fown *f);

/** Wait until every signal owed to `f` has been posted, for a reader that has
 * come up to the urgent byte and is to be stopped by its signal: the segment's
 * processor lets the socket go before it posts, a moment later and with
 * interrupts off all the while. The caller has the socket, so that no segment
 * owes another meanwhile, holds no lock and has interrupts on. */
void fown_wait_sent(const struct fown *f);

/** Send SIGURG to each owner on `owed`, a list the processor's record had, and
 * drop the list's references. The caller has interrupts off and holds none of
 * the network's locks and none that comes after the process list's. */
void fown_post(struct fown *owed);

#endif /* _FOWNER_H_ */

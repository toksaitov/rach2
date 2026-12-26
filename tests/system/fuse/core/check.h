/* What check.c and user.c share in the FUSE boot. */

#ifndef FUSE_CHECK_H
#define FUSE_CHECK_H

#include <sys/types.h>

/** End a failing check and power off if this is init. */
void require(int ok, const char *name);

/** Send `fd`, or receive and return a descriptor when `receive`, with one
 * byte on the Unix socket `channel`. */
int pass_descriptor(int channel, int fd, int receive);

/** Whether process `pid` sleeps in the wait `name`, by /proc/PID/wchan. */
int sleeps_in(pid_t pid, const char *name);

/** Mount a passthrough file system as an ordinary user through a helper
 * that does what fusermount3 does, with default_permissions and
 * allow_other when `policy`, and check it from both users. */
void user_exercise(int policy);

/** Mount fuseblk over a loop device and check that its unmount waits for
 * DESTROY's answer. */
void blk_exercise(void);

/** Check that no bind of a FUSE mount becomes read-only while a change of a
 * name, or a cut of a file by its path, waits for its daemon. */
void writers_exercise(void);

/** Detach a fuseblk mount beside a look-up that sleeps for its daemon, and
 * check that the look-up's end ends the mount. */
void blk_outlast(void);

#endif

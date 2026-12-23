/*
 * kmsg.h: /dev/kmsg (kmsg(4)), the kernel log a record at a time, which
 * systemd-journald and `dmesg --follow` read and systemd writes.
 */
#ifndef _KMSG_H_
#define _KMSG_H_

#include "file.h"

struct kernel_iovec;

/** Place the open `e`, whose open flags are `flags`, at the oldest record
 * held. Returns 0, -EPERM when it would read and the caller may not read
 * the log (`syslog_allowed`), or -ENOMEM. */
int32_t kmsg_open(fd_entry_t *e, int flags);

/**
 * Take the next record, as Linux writes one: the priority, the sequence
 * number, the microseconds since the boot and the flag `-`, with commas
 * between, then a semicolon, the text and a newline. A byte of the text
 * that is not printable ASCII, and a backslash, is `\xNN`. With no record to
 * take the call waits, or is -EAGAIN under O_NONBLOCK. Returns the length;
 * -EPIPE once when the log has dropped the next record, which puts the open
 * at the oldest held; -EINVAL, and takes nothing, when the record does not
 * fit `count`; -EINTR or -EFAULT.
 */
int32_t kmsg_read(fd_entry_t *e, char __user *buf, uint32_t count);

/**
 * Add the `count` bytes at `buf` to the log as one record. `<N>` before the
 * text gives its priority, the level in the low three bits and the facility
 * above them; the facility is user's when that says the kernel's or is
 * absent, and the level a warning's. Returns `count`, -EINVAL for more than
 * KMSG_WRITE_MAX bytes, -ENOMEM or -EFAULT.
 */
int32_t kmsg_write(fd_entry_t *e, const char __user *buf, uint32_t count);

/** `kmsg_write` of the `count` elements at `iov` as one record, which
 * writev(2) gives it, since systemd writes a line in pieces. */
int32_t kmsg_writev(const struct kernel_iovec *iov, int count);

/** Whether `e` is an open of /dev/kmsg. */
int kmsg_is(const fd_entry_t *e);

/** Readable while a record is there to take, with POLLERR and POLLPRI when
 * the log has dropped the next one; always writable. */
short kmsg_poll(fd_entry_t *e, short events, struct wait_queue **wq);

/** Move to the oldest record held for SEEK_SET, past the last for SEEK_END,
 * and to the first after syslog(2)'s last clear for SEEK_DATA. Returns 0,
 * -ESPIPE for an `offset` other than 0, or -EINVAL. */
int64_t kmsg_llseek(fd_entry_t *e, int64_t offset, int whence);

/** -ENOTTY: the device has no controls. */
int32_t kmsg_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg);

/** Free the open's place. */
void kmsg_close(fd_entry_t *e);

/** Wake the readers when the log has grown since the last call. Each
 * processor's tick and idle entry call it, since a record may come from any
 * context and so wakes no one itself. No lock is wanted; interrupts are off. */
void kmsg_tick(void);

#endif /* _KMSG_H_ */

/*
 * pty.h: pseudo-terminals, the /dev/ptmx and /dev/pts/N pairs a network login
 * (dropbear) uses to give a remote user a terminal, and the instances of
 * devpts the pairs belong to.
 *
 * A pty is a pair of ends:
 *
 *   * the slave is a full tty (a struct tty with the N_TTY line discipline): a
 *     process opens /dev/pts/N, makes it its controlling terminal, and reads
 *     cooked lines and writes output as it would on the console;
 *   * the master is the end the login server holds: it opens /dev/ptmx,
 *     writes the bytes the remote user typed (which the slave discipline cooks
 *     and echoes) and reads back the slave's output (and that echo).
 *
 * Data flow:
 *   master write(b) -> tty_input_char(&slave, b)   (discipline cooks + echoes)
 *   slave  read     <- the cooked line
 *   slave  write(b) -> tty_write(&slave)           (OPOST/ONLCR output)
 *   master read     <- the slave output + the echo (the m_buf ring below)
 * Both the slave's echo and its output leave through the slave's sink, which
 * pushes into m_buf; the master reads m_buf. The slave has no polled input
 * source (pump == NULL); it is fed by master writes, not a serial port, so the
 * console's interrupt-side drain never touches a pty.
 *
 * Each endpoint is a descriptor whose ops are its file_ops and whose priv is
 * the struct pty; read/write block on wait queues, and the pair is freed only
 * when the master and every slave description have closed. The slave reuses
 * every tty service (termios, winsize, ISIG, sessions/job-control) on its
 * struct tty.
 *
 * Both ends are read, written and polled without the big lock. The slave's
 * lock (`tty_lock`) is the pair's: over the ring, its counts, the packet
 * status, `k_held` and the master's `m_writing` and `m_stopped`. A read holds
 * its end's mutex, `m_read` or `s_read`, across its copies and its wait, as
 * Linux's n_tty_read holds atomic_read_lock, so that two reads of one end do
 * not share a line or a piece of output.
 *
 * The opens, the last closes and the list of the pairs are under `tty_mutex`
 * (tty.h), as Linux's are. `master_open`, `slave_opens` and `hung_up` change
 * under it and the pair's lock, so that a holder of either reads them;
 * `opening` is under the mutex alone, and `locked` is one word, which an open
 * reads there. The list is walked in a read section of RCU too, and a pair
 * found so stays until the section ends. A chown or a chmod of `node` judges
 * and stores under the mutex; a stat copies the node with no lock, as Linux's
 * reads an inode's owner and mode, and the times, a word each, are stored by a
 * read and a write of the slave under none.
 *
 * The pair lives while a description of either end is open, so a call on one
 * needs no more to keep it; the closes that free it take the mutex.
 */
#ifndef _PTY_H_
#define _PTY_H_

#include "../lib/kint.h"
#include "../lib/rcu.h"
#include "../proc/mutex.h"
#include "../proc/wait_queue.h"
#include "tty.h"

#define PTY_BUF_SIZE 4096 /* slave->master ring; power of two for the mask */

/* The group of a new slave of the system's own instance, `tty`, as Linux's
 * devpts gives it with gid=5. */
#define PTY_GID 5

/*
 * The instances of devpts. Each mount of devpts makes one, as on Linux, with
 * terminals, numbers, a ptmx and options of its own, and instance 0, the
 * system's, is the one /dev/pts shows where no devpts is mounted. A pair
 * belongs to the instance whose ptmx made it, and an instance lasts while a
 * mount shows it or a pair of it lives.
 *
 * A pair's `index` names it among all: its instance's id times
 * PTS_PER_INSTANCE and its number within the instance, N in /dev/pts/N.
 * Programs see the number alone.
 */
#define PTS_PER_INSTANCE 0x200000
#define PTS_INSTANCES    1024

/** N in /dev/pts/N of the pair `index`. */
#define PTS_NUMBER(index) ((index) % PTS_PER_INSTANCE)

/** The id of the instance the pair `index` belongs to. */
#define PTS_INSTANCE(index) ((index) / PTS_PER_INSTANCE)

/* What a mount of devpts asks of its instance: the owner and the group of a
 * new slave, or -1 for those of the process that opens the ptmx, the mode of
 * a slave and of the ptmx, and the most pairs at once, at most
 * PTY_KERNEL_INDEX. */
struct pts_options {
    int64_t uid;
    int64_t gid;
    uint16_t mode;
    uint16_t ptmxmode;
    uint32_t max;
};

/* A node of an instance: a slave, the state a login server sets with chown
 * and chmod before it hands the terminal to the user, or its ptmx. */
struct pts_node {
    uint32_t uid;
    uint32_t gid;
    uint16_t mode; /* permission bits only; the type is S_IFCHR */
    /* The second a slave last read input and last wrote output, which stat
     * reports as its access and modification times: `w` takes a session's
     * idle time from the first. */
    uint32_t atime;
    uint32_t mtime;
};

struct pty {
    struct pty *next;    /* the list of live ptys, which readers walk under RCU */
    struct rcu_head rcu; /* frees the record a grace period after it left the list */
    int index;           /* its instance's id and N in /dev/pts/N, above */
    struct tty slave;    /* the slave end: a full tty + N_TTY discipline */

    unsigned char m_buf[PTY_BUF_SIZE]; /* slave output + echo, read by the master */
    uint32_t m_head;                   /* bytes consumed by the master read end */
    uint32_t m_tail;                   /* bytes produced by the slave sink */
    /* The master's readers, writers and pollers; the slave's space_wq. */
    wait_queue_t m_read_wq;
    struct mutex m_read; /* one read of the master at a time */
    struct mutex s_read; /* one read of the slave */

    int master_open;   /* the master descriptor is open */
    int slave_opens;   /* count of open slave descriptions (distinct OFDs) */
    int opening;       /* slave opens between choosing the pair and binding it */
    int hung_up;       /* every slave description has closed since one opened */
    int locked;        /* TIOCSPTLCK: 1 until unlockpt() writes 0 */
    int packet;        /* TIOCPKT: each master read begins with a status byte */
    uint8_t pktstatus; /* pending TIOCPKT_* bits for the next packet read */
    int m_writing;     /* a master write is in progress, which no other enters */
    int m_stopped;     /* TCOOFF on the master: its writes wait for TCOON */

    /* The slave's node, set at the allocation as its instance's options
     * say. */
    struct pts_node node;
    /* For a pair whose master the kernel holds (`pty_kernel_make`): the
     * slave's node in /dev, as "hvc1", and its device number, major << 8 |
     * minor. NULL and 0 for a pair of /dev/ptmx. */
    const char *knode;
    uint32_t kdev;
    /* The bytes the holder of a kernel-held pair has taken from `m_buf`
     * (`pty_kernel_take`) and not yet handed to its device
     * (`pty_kernel_sent`); with the bytes in `m_buf` they are the slave's
     * output queue (`outq` in tty.h). 0 for a pair of /dev/ptmx. */
    uint32_t k_held;
};

/* The first index of the pairs whose master the kernel holds, past any
 * /dev/pts/N: they are not listed there and take none of its numbers. They
 * are in the system's instance; in any other this number is its ptmx's
 * (PTS_PTMX). */
#define PTY_KERNEL_INDEX 0x100000

/* The inode of /dev/pts, apart from devfs's numbers, and that of slave 0:
 * slave N's is PTS_INO_BASE + N at every stat, so that the comparison of
 * (st_dev, st_ino) ttyname makes matches. A ptmx's is Linux's. */
#define PTS_INO_DIR  3u
#define PTS_INO_PTMX 2u
#define PTS_INO_BASE 0x1000u

/** Make an instance of devpts with the options `o`, held once by the mount
 * that shows it: its id, at least 1, -ENOSPC for more than PTS_INSTANCES, or
 * -ENOMEM. */
int pts_make(const struct pts_options *o);
/** Hold the instance `id` once more, which something holds already; the
 * system's, 0, is there always, and neither this nor `pts_drop` changes
 * it. */
void pts_hold(int id);
/** Let go of one hold of the instance `id`, whose last frees it. */
void pts_drop(int id);
/** Copy the options of the instance `id`, which the caller holds, into
 * `*out`. Any context. */
void pts_options_of(int id, struct pts_options *out);
/** Give the instance `id` the options `o`, for new pairs and its ptmx. */
void pts_options_set(int id, const struct pts_options *o);
/** The st_dev of the nodes of the instance `id`: /dev's for the system's. */
uint32_t pts_dev(int id);
/** Whether `dev` is the `pts_dev` of an instance other than the system's. */
int pts_dev_is(uint64_t dev);
/** The index of the slave N of the instance `id`, or -1 for a number no
 * slave of /dev/pts has. */
int pts_index_in(int id, int n);

/** The index of the ptmx of the instance `id`, not the system's. */
#define PTS_PTMX(id) ((id) * PTS_PER_INSTANCE + PTY_KERNEL_INDEX)

/** The node of the slave `index` while its master is open, or of the ptmx
 * of an instance other than the system's, which the caller holds; or NULL. For
 * a change of it, under `tty_mutex`, which keeps the pair. */
struct pts_node *pts_node_at(int index);

/** Copy the node `pts_node_at` finds into `*out`: 1, or 0 with none there.
 * Any context. */
int pts_node_read(int index, struct pts_node *out);

/* What stat reports of the node `index` besides its `struct pts_node`. */
struct pts_numbers {
    uint32_t dev;
    uint32_t ino;
    uint32_t rdev;
};

/** The numbers of the node `index`: a slave's device is 136:N in each
 * instance, as on Linux, and a ptmx's 5:2. */
void pts_numbers_of(int index, struct pts_numbers *out);

/** Empty the list of live ptys; called once at boot. Each pair is allocated
 * from the heap when its master opens. */
void pty_init_pool(void);

/**
 * open("/dev/ptmx"): allocate a pair of the instance `pts` and install the
 * master end on a fresh descriptor (locked until unlockpt). Returns the
 * master fd (>= 0), or -errno (-ESRCH with no current process, -ENFILE if the
 * heap has no room for a pair, -ENOSPC if the instance has as many pairs as
 * its `max`, -EMFILE if the fd table is full, -ENOMEM if the heap has no room
 * for the descriptor). The caller holds the instance and has asked the device
 * policy. Sleeps.
 */
int pty_open_master(int pts, int flags);

/**
 * open("/dev/pts/N"): install the slave end of pty N on a fresh descriptor.
 * `want`, CRED_R and CRED_W (syscall_internal.h), is the access the slave's
 * node must give the caller, judged in the step that chooses the pair, or 0
 * for a caller judged by another node. Returns the slave fd (>= 0), or -errno
 * (-ESRCH with no current process, -ENXIO if no pty N has its master open,
 * -EACCES for a node that refuses the access, -EIO if the pair is still locked,
 * the device policy's refusal of 136:N (`devfs_check`),
 * -EMFILE if the fd table is full, -ENOMEM if the heap has no room for the
 * descriptor, VFS_AGAIN when what the open's walk found changed while the
 * descriptor was allocated). The pair is chosen before the allocation, which
 * may sleep, and counted in `opening` until it is bound, so that its
 * master's close cannot free it meanwhile; the master's state and the walk's
 * stamp (`vfs_consume_still`) are checked again after the allocation. The
 * descriptor has only the access of its open mode, also
 * when /dev/tty resolves to the slave. As on Linux, a session leader
 * without a controlling terminal that opens a slave no session has, without
 * O_NOCTTY, makes it its controlling terminal, with its own group in the
 * foreground; BusyBox's telnetd relies on this, where an ssh server uses
 * TIOCSCTTY. Sleeps.
 */
int pty_open_slave(int index, int flags, int want);

/** open("/dev/tty") by a process whose session `sid` has a slave of /dev/pts
 * for its controlling terminal: `pty_open_slave` of that slave, whose node is
 * not asked, or -ENXIO when the session has none, always for `sid` 0. */
int pty_open_session_slave(int sid, int flags);

/*
 * A terminal whose master end the kernel holds, as a console driver holds
 * the far end of Linux's hvc terminals: the slave is a pair's slave in
 * every way but its name, a node of /dev the holder registers (devfs.h)
 * with `pty_slave_ops` and an open that calls `pty_kernel_slave_open`, and
 * the holder moves the bytes itself. Each wake of the master's queue,
 * `m_read_wq`, with WQ_DATA says the slave has output or echo to take and
 * with WQ_ROOM that its discipline has room for input again. The holder makes
 * and lets go of a pair and moves its bytes from process context, one call at
 * a time; the first two and the slave's open may sleep, for `tty_mutex`.
 */

struct file_ops;

/** Make a pair whose master the kernel holds, unlocked, its slave named
 * `node` in /dev, a string the caller keeps while the pair lives, with the
 * device number `dev`, major << 8 | minor, which /proc reports for a
 * process the slave controls. NULL when the heap has no room. */
struct pty *pty_kernel_make(uint32_t dev, const char *node);

/** The holder lets go of `p` as a master's close does: the slave's
 * foreground group takes SIGHUP, the slave is hung up, and the pair is
 * freed once no slave description is open. The holder does not use `p`
 * after the call. */
void pty_kernel_close(struct pty *p);

/**
 * Feed the `n` bytes at `bytes` to the slave's discipline as a master's
 * write does, without waiting: the bytes it has room for, with a signal
 * character and a VSTOP or VSTART among those that wait acting at once.
 * Returns the bytes taken; the rest are fed again once the master's queue
 * is woken for room.
 */
uint32_t pty_kernel_feed(struct pty *p, const unsigned char *bytes, uint32_t n);

/** Take up to `n` bytes of the slave's output and echo into `out`, and wake
 * a slave writer that waits for room. Returns the bytes taken, which count
 * in the slave's output queue until the holder reports them handed to its
 * device (`pty_kernel_sent`). */
uint32_t pty_kernel_take(struct pty *p, unsigned char *out, uint32_t n);

/** The holder has handed `n` of the bytes it took to its device: they leave
 * the slave's output queue, and a drain waiting on the slave
 * (`tty_wait_until_sent`) is woken once the queue is empty. */
void pty_kernel_sent(struct pty *p, uint32_t n);

/** The open of the slave's node: bind the slave whose device number is `dev`,
 * as `pty_kernel_make` took it, to the descriptor `e`, being opened with the
 * flags `flags`, as `pty_open_slave` binds one. 0, -ESRCH with no current
 * process, or -ENXIO once the holder let go. */
int32_t pty_kernel_slave_open(uint32_t dev, struct fd_entry *e, int flags);

/** The slave's file operations, for the node of a kernel-held pair. */
const struct file_ops *pty_slave_ops(void);

/** The node in /dev of the kernel-held slave that is session `sid`'s
 * controlling terminal, or NULL: /dev/tty opens it by that name. Any
 * context. */
const char *pty_session_node(int sid);

struct kernel_iovec;

/** Read the slave's output from the held master descriptor `e` into an
 * imported vector, `iov` as for `pty_master_writev`: one read, whose bytes, a
 * packet's status byte among them, go on from element to element, as Linux's
 * tty_read gives its iterator to one read. Returns the bytes copied, as the
 * master's read(2) does, whose vector has one element. May sleep. */
int32_t pty_master_readv(struct fd_entry *e, const struct kernel_iovec *iov, int count);

/** Write an imported vector to the held master descriptor `e`, with the
 * master's write lock held across every element and user copy. `iov` has
 * `count` kernel-owned elements, range-checked and capped at USER_RW_MAX
 * in total by `iov_import`. Returns the bytes fed before a short write or
 * fault, or a negative errno when none were fed, as the master's write
 * does. No bytes returns 0 without taking the lock. May sleep. */
int32_t pty_master_writev(struct fd_entry *e, const struct kernel_iovec *iov, int count);

/** Write an imported vector to the held slave descriptor `e` (FD_TYPE_PTS,
 * or a device's of a kernel-held slave), with the slave's write lock held
 * across every element, as for a write(2) of one element. `iov` is as for
 * `pty_master_writev`. Returns the bytes queued before a short write or
 * fault, or a negative errno when none were. No bytes returns 0 without
 * taking the lock. May sleep. */
int32_t pty_slave_writev(struct fd_entry *e, const struct kernel_iovec *iov, int count);

/**
 * Make `keep` the sole controlling terminal of session `sid`, with `pgid` of
 * the lifetime `serial` (`pgrp_serial` in process.h) in the foreground, and
 * release every other terminal the session controls (the
 * console and any other pty slave), in one interrupts-off region. Does
 * nothing when `sid` is 0 or `keep` is NULL. The caller has authorized the
 * claim: TIOCSCTTY checks leadership and ownership, and the implicit claims
 * by a read or an open require the terminal to be free and the caller a
 * session leader. Under `tty_mutex`, which the caller took before those
 * checks.
 */
void tty_make_sole_ctty(struct tty *keep, int sid, int pgid, uint64_t serial);

/** The slave tty behind a FD_TYPE_PTS descriptor, or behind a device's
 * whose node is a kernel-held slave (for the shared tty ioctls), or NULL if
 * e is not a pty slave. */
struct tty *pty_slave_tty(struct fd_entry *e);

/** The slave tty of the pair whose master descriptor is `e`, which the
 * master's termios requests read and set, or NULL if e is not a pty
 * master. */
struct tty *pty_master_link(struct fd_entry *e);

/** The index of the slave behind a FD_TYPE_PTS descriptor, or -1 if
 * e is not a pty slave; lets /proc/<pid>/fd readlink and fstat report the
 * right name. */
int pty_slave_index(struct fd_entry *e);

/** The number of the `n`-th slave of the instance `pts` whose master is
 * open, in the order of the numbers, for a listing; or -1 past the last. Any
 * context. */
int pts_nth(int pts, int n);

/**
 * The controlling terminal of the process of `proc` (`tty_is_ctty`): 1 with
 * its device number in `*dev`, in the encoding /proc/PID/stat's tty_nr has,
 * and its foreground process group in `*fg_pgid` as the current process
 * sees it (`tty_fg_seen`), 0 for none; 0 when the process has no
 * controlling terminal. The console is /dev/console, 5:1, and a pty's slave
 * /dev/pts/N, 136:N in each instance.
 */
int tty_controlling(const process_t *proc, uint32_t *dev, int *fg_pgid);

/** The controlling terminal of the session `sid`, the console or a pty's
 * slave, or NULL when the session has none (always for `sid` 0). Under
 * `tty_mutex`, which keeps the pair it is of. */
struct tty *tty_session_tty(int sid);

/**
 * Release every pty slave whose session is `sid` when `sid` is `pid`, a
 * session leader that is ending, after SIGHUP to the slave's foreground
 * group (`tty_disassociate`), so a later session can claim the same
 * /dev/pts/N with TIOCSCTTY instead of finding a dead owner. The exit paths
 * call it beside the console's release. Under `tty_mutex`.
 */
void pty_release_leader(int sid, int pid);

#endif /* _PTY_H_ */

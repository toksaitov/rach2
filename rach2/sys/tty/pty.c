/*
 * pty.c: pseudo-terminals, the /dev/ptmx and /dev/pts/N master and slave pairs
 * a network login gives a remote user as a terminal; pty.h has the data flow.
 *
 * The slave is a full struct tty (the N_TTY discipline plus sessions and job
 * control), so it reuses every terminal service; the master reads a byte ring
 * (m_buf) of the slave's output and the discipline's echo. Each endpoint is a
 * descriptor with its own file_ops.
 */

#include "pty.h"
#include "../fs/devfs.h"
#include "../fs/fd.h"
#include "../fs/file.h"
#include "../fs/krffs.h"
#include "../fs/permission.h"
#include "../fs/vfs.h"
#include "../fs/walkseq.h"
#include "../proc/process.h"
#include "../proc/tgroup.h"
#include "../proc/ns.h"
#include "../mm/usercopy.h"
#include "../mm/kheap.h"
#include "../io/poll.h"
#include "../lib/kstring.h"
#include "../lib/kerrno.h"
#include "../lib/ksignal.h"
#include "../lib/kirq.h"
#include "../rtc.h"
#include "../syscall_internal.h"

/* Linux ioctls. The pty-number requests have the exact values musl uses. */
#define FIONREAD           0x541B
#define TCSBRK             0x5409 /* drain output, then a break unless arg: tcdrain(3) */
#define TCSBRKP            0x5425 /* drain output, then a break of arg tenths */
#define TIOCOUTQ           0x5411 /* bytes of output the device has not taken */
#define TIOCGWINSZ         0x5413
#define TIOCSWINSZ         0x5414
#define TIOCGPGRP          0x540F     /* the slave's foreground group (arg int*) */
#define TIOCGSID           0x5429     /* the slave's session (arg int*) */
#define TIOCGPTN           0x80045430 /* master: get the slave's number N (arg int*) */
#define TIOCGPTPEER        0x5441     /* master: open the slave (arg its open flags) */
#define TIOCSPTLCK         0x40045431 /* master: set/clear the slave lock (arg int*, 0 = unlock) */
#define TIOCPKT_FLUSHREAD  1
#define TIOCPKT_FLUSHWRITE 2
#define TIOCPKT_STOP       4          /* the slave's output stopped */
#define TIOCPKT_START      8          /* and restarted */
#define TIOCPKT_NOSTOP     16         /* the slave's IXON with ^S and ^Q went off */
#define TIOCPKT_DOSTOP     32         /* and came on */
#define TIOCPKT            0x5420     /* master: packet mode on or off (arg int*) */
#define TIOCGPKT           0x80045438 /* master: whether packet mode is on (arg int*) */
#define TCFLSH             0x540B     /* flush the queues: arg 0 input, 1 output, 2 both */
#define TCXONC             0x540A     /* tcflow(3): arg TCOOFF, TCOON, TCIOFF or TCION */

/* O_* flags honored on open (mirror syscall.c / fd.h). */
#define O_CLOEXEC_FLAG 02000000
#define O_NOCTTY_FLAG  0400

/* The live ptys, each allocated from the heap at its master's open and
 * freed when both ends are gone. The index is the lowest one no live pty of
 * its instance has, so `/dev/pts` names stay small and are reused as Unix98
 * reuses them. The list changes under `tty_mutex` and is walked under it, or
 * in a read section of RCU. */
static struct pty *ptys;

/* An instance of devpts, held by the mounts' file system and by each pair of
 * it. The list of them, their references and their options are under
 * `pts_lock`; `pairs` is under `tty_mutex`, as is a change of `ptmx` that rests
 * on what the node has, a remount's store of its mode being one of `pts_lock`.
 * Whoever uses an instance outside `pts_lock` holds it, by a mount or a pair of
 * it. */
struct pts {
    struct pts *next;
    int id;
    uint32_t refs;
    uint32_t pairs;
    struct pts_options options;
    struct pts_node ptmx; /* unused in the system's, whose ptmx is /dev's */
};

/* The system's instance, which ends the list of them all. */
static struct pts pts_system = {
    NULL, 0, 1, 0, {-1, PTY_GID, 0620, 0666, PTY_KERNEL_INDEX}, {0, 0, 0666, 0, 0}};
static struct pts *instances = &pts_system;
static struct spinlock pts_lock = SPINLOCK_INIT;

void pty_init_pool(void)
{
    ptys = NULL;
}

/** The instance `id`, or NULL. Under `pts_lock`. */
static struct pts *pts_find(int id)
{
    struct pts *s;

    for (s = instances; s && s->id != id; s = s->next) {
    }
    return s;
}

/** The instance `id`, which something of the caller's holds, or NULL. */
static struct pts *pts_by_id(int id)
{
    uint32_t flags = spin_lock_irqsave(&pts_lock);
    struct pts *s = pts_find(id);

    spin_unlock_irqrestore(&pts_lock, flags);
    return s;
}

/** Give the instance `s` the options `o`. Under `pts_lock`, or before `s` is
 * on the list. */
static void pts_options_take(struct pts *s, const struct pts_options *o)
{
    s->options = *o;
    s->ptmx.mode = o->ptmxmode;
}

void pts_options_set(int id, const struct pts_options *o)
{
    uint32_t flags = spin_lock_irqsave(&pts_lock);

    pts_options_take(pts_find(id), o);
    spin_unlock_irqrestore(&pts_lock, flags);
}

void pts_options_of(int id, struct pts_options *out)
{
    uint32_t flags = spin_lock_irqsave(&pts_lock);

    *out = pts_find(id)->options;
    spin_unlock_irqrestore(&pts_lock, flags);
}

void pts_hold(int id)
{
    uint32_t flags;

    if (id == 0) {
        return;
    }
    flags = spin_lock_irqsave(&pts_lock);
    pts_find(id)->refs++;
    spin_unlock_irqrestore(&pts_lock, flags);
}

void pts_drop(int id)
{
    struct pts **link = &instances;
    struct pts *s;
    uint32_t flags;
    int last;

    if (id == 0) {
        return;
    }
    flags = spin_lock_irqsave(&pts_lock);
    while ((*link)->id != id) {
        link = &(*link)->next;
    }
    s = *link;
    last = --s->refs == 0;
    if (last) {
        *link = s->next;
    }
    spin_unlock_irqrestore(&pts_lock, flags);
    if (last) {
        kfree(s);
    }
}

uint32_t pts_dev(int id)
{
    uint32_t minor = 0x80000u + (uint32_t)id;

    return id == 0 ? DEVFS_FSID : (minor & 0xFFu) | (minor & ~0xFFu) << 12;
}

int pts_dev_is(uint64_t dev)
{
    uint32_t low = (uint32_t)dev;

    return dev == low && (low & 0x800FFF00u) == 0x80000000u;
}

int pts_index_in(int id, int n)
{
    return n < 0 || n >= PTY_KERNEL_INDEX ? -1 : id * PTS_PER_INSTANCE + n;
}

void pts_numbers_of(int index, struct pts_numbers *out)
{
    uint32_t n = (uint32_t)PTS_NUMBER(index);

    out->dev = pts_dev(PTS_INSTANCE(index));
    out->ino = PTS_INO_BASE + n;
    out->rdev = (136u << 8) | (n & 0xFFu) | ((n & ~0xFFu) << 12);
    if (n == PTY_KERNEL_INDEX) {
        out->ino = PTS_INO_PTMX;
        out->rdev = (5u << 8) | 2u;
    }
}

/** The first pair of the list, or NULL: for a walk under `tty_mutex` or in a
 * read section of RCU. */
static struct pty *pty_first(void)
{
    return rcu_dereference(struct pty, ptys);
}

/** The pair after `p` in the list, or NULL, for the same walk. */
static struct pty *pty_after(const struct pty *p)
{
    return rcu_dereference(struct pty, p->next);
}

/** The live pty with index `index`, or NULL. Under `tty_mutex` or in a read
 * section of RCU. */
static struct pty *pty_by_index(int index)
{
    struct pty *p;

    for (p = pty_first(); p && p->index != index; p = pty_after(p)) {
    }
    return p;
}

/** The pair whose slave controls the session `sid`, or NULL, always for `sid`
 * 0. As `pty_by_index`. */
static struct pty *pty_of_session(int sid)
{
    struct pty *p;

    if (sid == 0) {
        return NULL;
    }
    for (p = pty_first(); p && p->slave.sid != sid; p = pty_after(p)) {
    }
    return p;
}

/** The callback of RCU that frees the pty of `head`, which no list names. */
static void pty_free_rcu(struct rcu_head *head)
{
    kfree((char *)head - offsetof(struct pty, rcu));
}

/** Unlink `p` from the list of live ptys and free it once no reader of the
 * list can have it; no descriptor may refer to it any more. Under
 * `tty_mutex`. */
static void pty_free(struct pty *p)
{
    struct pty **link = &ptys;

    while (*link && *link != p) {
        link = &(*link)->next;
    }
    if (*link) {
        rcu_assign_pointer(*link, p->next);
    }
    pid_nums_set(&p->slave.fg_nums, 0);
    pts_by_id(PTS_INSTANCE(p->index))->pairs--;
    pts_drop(PTS_INSTANCE(p->index));
    call_rcu(&p->rcu, pty_free_rcu);
}

/** Free `p` unless its master, a description of its slave or an open under way
 * still has it. Under `tty_mutex`, which keeps this to one of two closes. */
static void pty_free_unused(struct pty *p)
{
    if (!p->master_open && p->slave_opens == 0 && p->opening == 0) {
        pty_free(p);
    }
}

/** The bytes in the master ring that the master has not read. */
static uint32_t pty_m_avail(const struct pty *p)
{
    return p->m_tail - p->m_head;
}

/** The bytes the master ring can still take. */
static uint32_t pty_m_room(const struct pty *p)
{
    return PTY_BUF_SIZE - pty_m_avail(p);
}

/** The room one byte of the slave's output is given in the ring: 2 under
 * OPOST, where n_tty_output makes at most two bytes of one (ONLCR's CR LF),
 * and 1 for raw output, which is a byte for a byte. */
static uint32_t pts_growth(const struct pty *p)
{
    return (p->slave.ldisc.tio.c_oflag & OPOST) ? 2u : 1u;
}

/**
 * Push one byte from the slave's output into the master ring.
 *
 * Drops the byte when the ring is full, which echo and output never find,
 * since both stop at the slave's `room` (`pty_room`); a TCIOFF or TCION
 * character is dropped there, as Linux's pty_write drops what finds no
 * room. The caller wakes master readers
 * once per write op (ptm_write echo, pts_write output), not per byte. Runs
 * in thread context, since no IRQ feeds a pty, with the pair's lock held.
 */
static void pty_slave_sink(void *ctx, unsigned char c)
{
    struct pty *p = (struct pty *)ctx;

    if (p->m_tail - p->m_head < PTY_BUF_SIZE) {
        p->m_buf[p->m_tail & (PTY_BUF_SIZE - 1)] = c;
        p->m_tail++;
    }
}

/** The slave `t`'s `room`: the bytes the master ring can still take. */
static unsigned int pty_room(struct tty *t)
{
    return pty_m_room((const struct pty *)t->sink_ctx);
}

/** The wall clock's second, which a pty's times record. */
static uint32_t pty_now(void)
{
    int64_t sec, nsec;

    rtc_coarse_realtime(&sec, &nsec);
    return (uint32_t)sec;
}

/** The ptmx is root's of the mounter's user namespace, as on Linux. */
int pts_make(const struct pts_options *o)
{
    struct pts *s = kzalloc(sizeof(*s));
    int64_t root;
    uint32_t flags;
    int id = 1;

    if (!s) {
        return -ENOMEM;
    }
    s->refs = 1;
    root = uid_named(0);
    s->ptmx.uid = root < 0 ? 0 : (uint32_t)root;
    root = gid_named(0);
    s->ptmx.gid = root < 0 ? 0 : (uint32_t)root;
    s->ptmx.atime = s->ptmx.mtime = pty_now();
    pts_options_take(s, o);
    flags = spin_lock_irqsave(&pts_lock);
    while (id < PTS_INSTANCES && pts_find(id)) {
        id++;
    }
    if (id < PTS_INSTANCES) {
        s->id = id;
        s->next = instances;
        instances = s;
    }
    spin_unlock_irqrestore(&pts_lock, flags);
    if (id == PTS_INSTANCES) {
        kfree(s);
        return -ENOSPC;
    }
    return id;
}

/**
 * Wake the master's queue after slave output or echo: a change of data when
 * the slave's sink has put bytes in m_buf since the count `*from`, which moves
 * on to the present one, and of no kind otherwise, as input written with echo
 * off, or output the full ring dropped, gives the master nothing to read.
 */
static void wake_master(struct pty *p, uint32_t *from)
{
    wq_wake(&p->m_read_wq, p->m_tail != *from ? WQ_DATA : 0u);
    *from = p->m_tail;
}

/**
 * The slave `t`'s flush, `what` a set of TTY_FLUSH_* bits (tty.h), as Linux's
 * pty_flush_buffer and n_tty_packet_mode_flush: TTY_FLUSH_OUT and
 * TTY_FLUSH_HANGUP discard the output in `m_buf`, and in packet mode
 * TTY_FLUSH_IN sets TIOCPKT_FLUSHREAD and TTY_FLUSH_OUT TIOCPKT_FLUSHWRITE for
 * the master's next read, while TTY_FLUSH_HANGUP clears every pending bit.
 * Wakes the master's readers when a status bit is set
 * and the slave's writers when output was discarded. The pair's lock is held.
 */
static void pty_flush(struct tty *t, int what)
{
    struct pty *p = t->sink_ctx;

    if (what & (TTY_FLUSH_OUT | TTY_FLUSH_HANGUP)) {
        p->m_head = p->m_tail;
        wq_wake(&t->input_wq, WQ_ROOM);
    }
    if (what & TTY_FLUSH_HANGUP) {
        p->pktstatus = 0;
    } else if (p->packet) {
        if (what & TTY_FLUSH_IN) {
            p->pktstatus |= TIOCPKT_FLUSHREAD;
        }
        if (what & TTY_FLUSH_OUT) {
            p->pktstatus |= TIOCPKT_FLUSHWRITE;
        }
        wq_wake(&p->m_read_wq, WQ_DATA);
    }
}

/**
 * The slave `t`'s change of output flow, `what` a set of TTY_FLOW_* bits
 * (tty.h), as Linux's pty_stop, pty_start and pty_set_termios: in packet
 * mode TTY_FLOW_STOP sets TIOCPKT_STOP and clears TIOCPKT_START,
 * TTY_FLOW_START the reverse, and TTY_FLOW_DOSTOP and TTY_FLOW_NOSTOP set
 * their bit and clear the other, for the master's next read, whose readers
 * are woken; TTY_FLOW_DATA wakes them for bytes put in `m_buf` outside a
 * write. The pair's lock is held.
 */
static void pty_flow(struct tty *t, int what)
{
    struct pty *p = t->sink_ctx;

    if (p->packet &&
        (what & (TTY_FLOW_STOP | TTY_FLOW_START | TTY_FLOW_DOSTOP | TTY_FLOW_NOSTOP))) {
        if (what & TTY_FLOW_STOP) {
            p->pktstatus = (uint8_t)((p->pktstatus & ~TIOCPKT_START) | TIOCPKT_STOP);
        }
        if (what & TTY_FLOW_START) {
            p->pktstatus = (uint8_t)((p->pktstatus & ~TIOCPKT_STOP) | TIOCPKT_START);
        }
        if (what & TTY_FLOW_DOSTOP) {
            p->pktstatus = (uint8_t)((p->pktstatus & ~TIOCPKT_NOSTOP) | TIOCPKT_DOSTOP);
        }
        if (what & TTY_FLOW_NOSTOP) {
            p->pktstatus = (uint8_t)((p->pktstatus & ~TIOCPKT_DOSTOP) | TIOCPKT_NOSTOP);
        }
        wq_wake(&p->m_read_wq, WQ_DATA);
    } else if (what & TTY_FLOW_DATA) {
        wq_wake(&p->m_read_wq, WQ_DATA);
    }
}

/**
 * Allocate a pair of the instance `s`, its master open, at the lowest number
 * free, with its slave's node as the instance's options say, or return NULL
 * when the heap has no room. `knode` is the slave's node in /dev for a pair
 * whose master the kernel holds, numbered from PTY_KERNEL_INDEX on and
 * unlocked, and NULL for one of a ptmx, whose slave opens only after
 * unlockpt() (TIOCSPTLCK 0). The caller has checked the instance's `max`,
 * which keeps a ptmx's pairs below PTY_KERNEL_INDEX. One queue serves the
 * master's readers, writers and pollers; the slave's `space_wq` points at
 * it, so a flush, a termios change, or a signal char or an erase the master
 * wrote wakes a master writer waiting for room. Under `tty_mutex`; the pair is
 * whole when a reader of the list first finds it.
 */
static struct pty *pty_alloc(struct pts *s, const char *knode)
{
    struct pty *p = kzalloc(sizeof(*p));
    struct pts_options o;
    int i;

    if (!p) {
        return NULL;
    }
    i = s->id * PTS_PER_INSTANCE + (knode ? PTY_KERNEL_INDEX : 0);
    while (pty_by_index(i)) {
        i++;
    }
    pts_hold(s->id);
    pts_options_of(s->id, &o);
    s->pairs++;
    p->index = i;
    p->master_open = 1;
    p->locked = !knode;
    p->knode = knode;
    p->node.uid = o.uid >= 0 ? (uint32_t)o.uid : current_proc ? current_fsuid() : 0;
    p->node.gid = o.gid >= 0 ? (uint32_t)o.gid : current_proc ? current_fsgid() : 0;
    p->node.atime = p->node.mtime = pty_now();
    p->node.mode = o.mode;
    tty_init(&p->slave, pty_slave_sink, p);
    p->slave.room = pty_room;
    p->slave.flush = pty_flush;
    p->slave.flow = pty_flow;
    wait_queue_init(&p->m_read_wq);
    mutex_init(&p->m_read, "pty_master_read");
    mutex_init(&p->s_read, "pty_slave_read");
    p->slave.space_wq = &p->m_read_wq;
    p->next = ptys;
    rcu_assign_pointer(ptys, p);
    return p;
}

/** Whether `e`'s open file description is non-blocking. */
static int fd_is_nonblock(fd_entry_t *e)
{
    return e->ofd && (e->ofd->status_flags & OFD_NONBLOCK);
}

/** Take `m`, the lock of an end's readers, for a read through `e`: 0,
 * -EAGAIN for a nonblocking description while another read has it, or -EINTR
 * when a signal ends the wait. */
static int pty_read_lock(struct mutex *m, fd_entry_t *e)
{
    if (fd_is_nonblock(e)) {
        return mutex_trylock(m) ? 0 : -EAGAIN;
    }
    return mutex_lock_interruptible(m);
}

/* the master end */

/** Whether a master read has something to give: output or packet status.
 * The pair's lock is held. */
static int ptm_ready(const struct pty *p)
{
    return pty_m_avail(p) != 0 || (p->packet && p->pktstatus);
}

/** A master reader can stop blocking: output or packet status is ready,
 * or the slave has hung up, its last description closed since one opened
 * (`hung_up`). A pair whose slave has never been opened is not hung up. */
static int ptm_readable(void *arg)
{
    struct pty *p = (struct pty *)arg;
    uint32_t flags = tty_lock(&p->slave);
    int go = ptm_ready(p) || p->hung_up;

    tty_unlock(&p->slave, flags);
    return go;
}

/** Take up to `n` bytes of the master ring into `out`, and wake a slave
 * writer that waits for room, or a drain, when some went. Returns the bytes
 * taken, fewer when the ring holds fewer. The pair's lock is held. */
static uint32_t pty_m_take(struct pty *p, unsigned char *out, uint32_t n)
{
    uint32_t i, have = pty_m_avail(p);

    if (n > have) {
        n = have;
    }
    for (i = 0; i < n; i++) {
        out[i] = p->m_buf[p->m_head & (PTY_BUF_SIZE - 1)];
        p->m_head++;
    }
    if (n > 0) {
        wq_wake(&p->slave.input_wq, WQ_ROOM);
    }
    return n;
}

/* The place in a reader's vector where its next byte goes. */
struct ptm_place {
    const struct kernel_iovec *iov; /* the element */
    uint32_t off;                   /* the bytes it has */
};

/** Copy the `n` bytes at `from` to the user from `at` on, which moves past
 * them; the elements have room for them. Returns the bytes copied, fewer
 * when an element cannot be written. */
static uint32_t ptm_put(struct ptm_place *at, const uint8_t *from, uint32_t n)
{
    uint32_t done = 0;

    while (done < n) {
        uint32_t part = (uint32_t)at->iov->iov_len - at->off;

        if (part == 0) {
            at->iov++;
            at->off = 0;
            continue;
        }
        if (part > n - done) {
            part = n - done;
        }
        if (copy_to_user((void __user *)(at->iov->iov_base + at->off), from + done, part) != 0) {
            break;
        }
        at->off += part;
        done += part;
    }
    return done;
}

/**
 * Read the slave's output from the master ring into the vector `iov`, which
 * has room for `count` bytes, above 0, with the readers' lock held.
 *
 * Blocks until the ring has a byte or the slave has hung up. Once the last
 * slave description has closed and the ring is drained, a read is -EIO, as
 * Linux's is after the slave hangs up; before any slave has opened it
 * waits, as Linux's does, since a program may open the master before it
 * starts the one that opens the slave. -EAGAIN when non-blocking, -EINTR on
 * a signal.
 * The ring is drained into a stack buffer under the pair's lock and copied to
 * user memory, which may fault, without it. The first piece is taken in the
 * hold that found the ring filled, and each later one is what the ring holds
 * then, since a flush may come during a copy; the read ends where it finds
 * nothing, or with the bytes there were at its start. In packet mode
 * (TIOCPKT) the bytes follow a status byte, TIOCPKT_DATA, 0, as on Linux,
 * or a pending status byte alone, the TIOCPKT_FLUSHREAD and
 * TIOCPKT_FLUSHWRITE of the slave's flushes (`pty_flush`). Each piece taken
 * from the ring wakes a slave writer waiting for room (`pty_m_take`).
 */
static int32_t ptm_read_in(fd_entry_t *e, const struct kernel_iovec *iov, uint32_t count)
{
    struct pty *p = (struct pty *)e->priv;
    struct ptm_place at;
    uint8_t kbuf[512];
    uint32_t flags, lead, piece, to_read, got = 0;
    uint8_t status = 0;

    for (;;) {
        int hung;

        flags = tty_lock(&p->slave);
        if (ptm_ready(p)) {
            break;
        }
        hung = p->hung_up;
        tty_unlock(&p->slave, flags);
        if (hung) {
            return -EIO;
        }
        if (fd_is_nonblock(e)) {
            return -EAGAIN;
        }
        if (wq_wait_event(&p->m_read_wq, ptm_readable, p) < 0) {
            return -EINTR;
        }
    }
    lead = p->packet ? 1u : 0u;
    if (lead != 0) {
        status = p->pktstatus;
        p->pktstatus = 0;
    }
    to_read = status != 0 ? 0u : pty_m_avail(p);
    if (to_read > count - lead) {
        to_read = count - lead;
    }
    piece = pty_m_take(p, kbuf, to_read < sizeof(kbuf) ? to_read : sizeof(kbuf));
    tty_unlock(&p->slave, flags);
    at.iov = iov;
    at.off = 0;
    if (lead != 0 && ptm_put(&at, &status, 1) != 1) {
        return -EFAULT;
    }
    while (piece > 0) {
        uint32_t put = ptm_put(&at, kbuf, piece);

        got += put;
        if (put < piece) {
            return (got > 0) ? (int32_t)(lead + got) : -EFAULT;
        }
        piece = to_read - got;
        if (piece > sizeof(kbuf)) {
            piece = sizeof(kbuf);
        }
        if (piece > 0) {
            flags = tty_lock(&p->slave);
            piece = pty_m_take(p, kbuf, piece);
            tty_unlock(&p->slave, flags);
        }
    }
    return (int32_t)(lead + got);
}

int32_t pty_master_readv(fd_entry_t *e, const struct kernel_iovec *iov, int count)
{
    struct pty *p = (struct pty *)e->priv;
    uint32_t want = 0;
    int32_t rc;
    int i;

    for (i = 0; i < count; i++) {
        if (!user_range_ok(iov[i].iov_base, iov[i].iov_len)) {
            return -EFAULT;
        }
        want += (uint32_t)iov[i].iov_len;
    }
    if (want == 0) {
        return 0;
    }
    rc = pty_read_lock(&p->m_read, e);
    if (rc == 0) {
        rc = ptm_read_in(e, iov, want);
        mutex_unlock(&p->m_read);
    }
    return rc;
}

/** read(2) on a master: a vector of one element (`pty_master_readv`). */
static int32_t ptm_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct kernel_iovec one;

    one.iov_base = (__force uintptr_t)buf;
    one.iov_len = count;
    return pty_master_readv(e, &one, 1);
}

/** Whether the master can feed the slave a byte: no TCOOFF stopped it and
 * the slave's discipline can take a line. Whether a slave description is
 * open does not matter, as on Linux, where the master holds a count of the
 * slave's own and its writes fill the slave's buffer after the slave
 * closes. The pair's lock is held. */
static int ptm_can_feed(const struct pty *p)
{
    return !p->m_stopped && n_tty_has_room(&p->slave.ldisc);
}

/** A master writer's wait predicate: it can feed the slave
 * (`ptm_can_feed`). */
static int ptm_has_room(void *arg)
{
    struct pty *p = (struct pty *)arg;
    uint32_t flags = tty_lock(&p->slave);
    int go = ptm_can_feed(p);

    tty_unlock(&p->slave, flags);
    return go;
}

/** The offset of the first signal character in `bytes` that flushes the
 * input, or -1: VINTR, VQUIT or VSUSP with ISIG on and NOFLSH off, a
 * disabled (zero) one never matching. */
static int signal_char_at(const struct n_tty *ld, const uint8_t *bytes, int n)
{
    int i;

    if (!(ld->tio.c_lflag & ISIG) || (ld->tio.c_lflag & NOFLSH)) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        unsigned char c = bytes[i];

        if ((ld->tio.c_cc[VINTR] && c == ld->tio.c_cc[VINTR]) ||
            (ld->tio.c_cc[VQUIT] && c == ld->tio.c_cc[VQUIT]) ||
            (ld->tio.c_cc[VSUSP] && c == ld->tio.c_cc[VSUSP])) {
            return i;
        }
    }
    return -1;
}

/* A master write's place: the piece of it copied in and where it stands. */
struct ptm_feed {
    fd_entry_t *e; /* NULL for the kernel's feed */
    struct pty *p;
    const uint8_t *kbuf; /* the piece copied from the user */
    uint32_t chunk;      /* its bytes */
    uint32_t done;       /* the bytes of the write before it */
    uint32_t prior;      /* the bytes of a vector's elements before the write */
    uint32_t at;         /* the bytes of the piece fed, or discarded for a signal */
    uint32_t pushed;     /* m_tail when the master's readers were last woken */
    uint32_t ahead;      /* the bytes of the piece the look ahead has seen */
    uint32_t acted;      /* those up to the last one that stopped or restarted output */
};

/**
 * Feed the bytes of the master write `f`'s piece from `f->at` up to
 * `f->acted`, the last whose look ahead stopped or restarted output, though
 * the slave's discipline has no room for a line, and move `f->at` past them. A
 * write that returns has thereby taken every byte it acted on, as Linux's flip
 * buffer holds the bytes its look ahead reads; the read queue stores them,
 * since the look ahead stops where it would be full (`ptm_look_end`), unless a
 * canonical line is full, whose bytes are dropped as any byte past its end.
 */
static void ptm_take_acted(struct ptm_feed *f)
{
    while (f->at < f->acted) {
        tty_receive(&f->p->slave, f->kbuf[f->at++], 1);
    }
}

/**
 * The end of the look ahead of the master write `f` from byte `f->at` of its
 * piece: the piece's end, or sooner where the bytes from there would pass what
 * the slave's read queue can still store beside the bytes the discipline
 * holds. Every byte up to the last that acts is fed (`ptm_take_acted`), so a
 * write never acts on, feeds and counts a byte the discipline would drop, as
 * Linux's look ahead reads only the bytes its flip buffer has taken.
 */
static uint32_t ptm_look_end(const struct ptm_feed *f)
{
    unsigned int held = n_tty_held(&f->p->slave.ldisc);
    uint32_t room = held < N_TTY_READ_MAX ? N_TTY_READ_MAX - held : 0;

    return room < f->chunk - f->at ? f->at + room : f->chunk;
}

/**
 * Feed the master write `f`'s piece from `f->at` on, as far as the slave's
 * discipline takes it (`ptm_can_feed`), and wake the slave's readers. Where it
 * takes no more, a signal character that flushes is fed
 * at once, the bytes before it discarded, and the
 * VSTOP and VSTART from `f->ahead` on act at once (`tty_lookahead`),
 * `f->ahead` moving to the piece's end or as far as the read queue can store
 * (`ptm_look_end`), and the bytes acted on are fed (`ptm_take_acted`), while
 * the space measured is still this hold's. The hold ends too once a signal is
 * due, so that no reader has the bytes behind it first. Returns whether the
 * piece ended or is to go on in another hold, and 0 when it must wait for
 * room. The pair's lock is held: the settings each byte is judged by are those
 * it is fed under.
 */
static int ptm_feed_held(struct ptm_feed *f)
{
    struct pty *p = f->p;
    struct tty *t = &p->slave;
    unsigned int held = n_tty_held(&t->ldisc);
    int go = 1;

    while (go && f->at < f->chunk && t->sig_due == 0) {
        int sig;

        if (ptm_can_feed(p)) {
            tty_receive(t, f->kbuf[f->at], f->at < f->ahead);
            f->at++;
            continue;
        }
        sig =
            p->m_stopped ? -1 : signal_char_at(&t->ldisc, f->kbuf + f->at, (int)(f->chunk - f->at));
        if (sig >= 0) {
            t->ldisc.counters.flush_bytes += (unsigned int)sig;
            f->at += (uint32_t)sig;
            tty_receive(t, f->kbuf[f->at++], 0);
            continue;
        }
        if (!p->m_stopped) {
            uint32_t end = ptm_look_end(f);

            for (f->ahead = f->ahead > f->at ? f->ahead : f->at; f->ahead < end; f->ahead++) {
                if (tty_lookahead(t, f->kbuf[f->ahead], 1)) {
                    f->acted = f->ahead + 1;
                }
            }
        }
        ptm_take_acted(f);
        go = 0;
    }
    tty_input_wake(t, held);
    return go;
}

/**
 * Feed the whole piece of the master write `f` (`ptm_feed_held`), waiting for
 * room while the write has fed nothing. Returns 0 once it is fed, or what
 * `ptm_write_in` returns: the bytes fed with `f->prior` among them, -EAGAIN or
 * -EINTR. A feed with no descriptor, the kernel's (`pty_kernel_feed`), never
 * waits; `f->at` then says how far it came.
 */
static int32_t ptm_feed_piece(struct ptm_feed *f)
{
    struct pty *p = f->p;

    f->at = f->ahead = f->acted = 0;
    while (f->at < f->chunk) {
        uint32_t flags = tty_lock(&p->slave);
        int go = ptm_feed_held(f);
        uint32_t fed = f->prior + f->done + f->at;

        tty_unlock(&p->slave, flags);
        if (go) {
            continue;
        }
        wake_master(p, &f->pushed);
        if (fed > 0 || !f->e || fd_is_nonblock(f->e)) {
            return fed > 0 ? (int32_t)fed : -EAGAIN;
        }
        if (wq_wait_event(&p->m_read_wq, ptm_has_room, p) < 0) {
            return -EINTR;
        }
    }
    return 0;
}

/**
 * Feed what the remote user typed to the slave's line discipline, which cooks
 * it, echoes into m_buf through the slave's sink, and wakes a slave reader
 * once a line is ready (`ptm_feed_piece`).
 *
 * The discipline takes input only while a whole line more fits
 * (`n_tty_has_room`), and none while TCOOFF on the master stops it. A write
 * that fills it returns short; one that has fed nothing waits for the slave
 * to read or for TCOON, or fails with -EAGAIN when non-blocking, as Linux's
 * n_tty_write. It goes on after every slave description has closed, as on
 * Linux, until the discipline fills. A signal character among the waiting
 * bytes is fed at once and the bytes before it are discarded, since the
 * signal would discard them, unless NOFLSH keeps them; a VSTOP or VSTART
 * among them acts at once (`tty_lookahead`) and is fed later without acting
 * again, as Linux looks ahead in its flip buffer. The bytes up to the last
 * that acted are fed before any wait (`ptm_take_acted`), so that another
 * writer cannot take their space, and the write returns that prefix.
 * Master readers are woken before every return that fed bytes, a failed
 * copy included, so they see the echo. `prior` is the bytes a vector's
 * earlier elements fed, which the result counts: a write after them that
 * fills the input returns short, though it fed none, where one with nothing
 * before it would wait or fail, so that a vector returns as one write of the
 * same bytes does.
 */
static int32_t ptm_write_in(fd_entry_t *e, const char __user *buf, uint32_t count, uint32_t prior)
{
    struct ptm_feed f;
    uint8_t kbuf[256];

    if (count == 0) {
        return 0;
    }
    if (!user_range_ok((__force uintptr_t)buf, count)) {
        return -EFAULT;
    }
    f.e = e;
    f.p = (struct pty *)e->priv;
    f.kbuf = kbuf;
    f.done = 0;
    f.prior = prior;
    f.pushed = f.p->m_tail;
    while (f.done < count) {
        int32_t rc;

        f.chunk = count - f.done;
        if (f.chunk > sizeof(kbuf)) {
            f.chunk = sizeof(kbuf);
        }
        if (copy_from_user(kbuf, (const void __user *)(buf + f.done), f.chunk) != 0) {
            wake_master(f.p, &f.pushed);
            return (prior + f.done > 0) ? (int32_t)(prior + f.done) : -EFAULT;
        }
        rc = ptm_feed_piece(&f);
        if (rc != 0) {
            return rc;
        }
        f.done += f.chunk;
    }
    wake_master(f.p, &f.pushed);
    return (int32_t)(prior + f.done);
}

/** Whether the preceding master write has released the pair: a look without
 * the lock, which the taker's own test follows. */
static int ptm_write_free(void *arg)
{
    return !((const struct pty *)arg)->m_writing;
}

/** Take the master's write lock: 0, -EAGAIN when `nonblock` while
 * another holds it, or -EINTR when a signal ends a blocking caller's wait.
 * The caller releases it with `ptm_write_unlock` after the whole write. */
static int32_t ptm_write_lock(struct pty *p, int nonblock)
{
    for (;;) {
        uint32_t flags = tty_lock(&p->slave);
        int busy = p->m_writing;

        p->m_writing = 1;
        tty_unlock(&p->slave, flags);
        if (!busy) {
            return 0;
        }
        if (nonblock) {
            return -EAGAIN;
        }
        if (wq_wait_event(&p->m_read_wq, ptm_write_free, p) < 0) {
            return -EINTR;
        }
    }
}

/** Release the master's write lock and wake the next writer. */
static void ptm_write_unlock(struct pty *p)
{
    uint32_t flags = tty_lock(&p->slave);

    p->m_writing = 0;
    wq_wake(&p->m_read_wq, 0);
    tty_unlock(&p->slave, flags);
}

/** Feed one master write before another enters, including across a user
 * copy or a wait for input room, as Linux's tty_write_lock does. Return
 * the bytes fed or the lock's or transfer's error. */
static int32_t ptm_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    int32_t rc;

    if (count == 0) {
        return 0;
    }
    rc = ptm_write_lock((struct pty *)e->priv, fd_is_nonblock(e));
    if (rc == 0) {
        rc = ptm_write_in(e, buf, count, 0);
        ptm_write_unlock((struct pty *)e->priv);
    }
    return rc;
}

/** Feed the imported vector with one lock, as defined in pty.h. */
int32_t pty_master_writev(fd_entry_t *e, const struct kernel_iovec *iov, int count)
{
    int32_t rc, fed, total = 0;
    int i;

    for (i = 0; i < count && iov[i].iov_len == 0; i++) {
    }
    if (i == count) {
        return 0;
    }
    rc = ptm_write_lock((struct pty *)e->priv, fd_is_nonblock(e));
    if (rc != 0) {
        return rc;
    }
    for (; i < count; i++) {
        if (iov[i].iov_len == 0) {
            continue;
        }
        rc = ptm_write_in(e, (const char __user *)iov[i].iov_base, (uint32_t)iov[i].iov_len,
                          (uint32_t)total);
        if (rc < 0) {
            break;
        }
        fed = rc - total;
        total = rc;
        if ((unsigned long)fed < iov[i].iov_len) {
            break;
        }
    }
    ptm_write_unlock((struct pty *)e->priv);
    return total > 0 ? total : rc;
}

/** Report the master's readiness, all on m_read_wq, as Linux's n_tty_poll:
 * POLLIN and POLLRDNORM when the ring has output; POLLHUP once the slave has
 * hung up, its last description closed since one opened (`hung_up`), which
 * makes nothing readable; POLLIN, POLLRDNORM and POLLPRI for pending packet
 * status; and POLLOUT and POLLWRNORM while the slave's discipline has room for
 * a line and no TCOOFF stopped the master. */
static short ptm_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct pty *p = (struct pty *)e->priv;
    short revents = 0;
    uint32_t flags;

    if (wq) {
        *wq = &p->m_read_wq;
    }
    flags = tty_lock(&p->slave);
    if (pty_m_avail(p) != 0) {
        revents |= (short)(events & (POLLIN | POLLRDNORM));
    }
    if (p->packet && p->pktstatus) {
        revents |= (short)(events & (POLLIN | POLLRDNORM | POLLPRI));
    }
    if (p->hung_up) {
        revents |= POLLHUP;
    }
    if (ptm_can_feed(p)) {
        revents |= (short)(events & (POLLOUT | POLLWRNORM));
    }
    tty_unlock(&p->slave, flags);
    return revents;
}

/**
 * TCFLSH on the master, whose input is the slave's output and whose output
 * the slave's input: `which` 0 drops the first, 1 the second, 2 both, as on
 * Linux; anything else is -EINVAL.
 */
static int32_t ptm_flush(struct pty *p, unsigned long which)
{
    uint32_t flags;

    if (which > 2) {
        return -EINVAL;
    }
    if (which != 1) {
        flags = tty_lock(&p->slave);
        p->m_head = p->m_tail;
        wq_wake(&p->slave.input_wq, WQ_ROOM);
        tty_unlock(&p->slave, flags);
    }
    if (which != 0) {
        tty_flush_input(&p->slave);
    }
    return 0;
}

/**
 * tcflow(3) on the master, whose output is the slave's input: TCOOFF stops
 * the master's writes until TCOON, and TCIOFF and TCION write ^S and ^Q, the
 * master's VSTOP and VSTART, to the slave's input unless TCOOFF stopped it,
 * as Linux's tty_send_xchar does through pty_write. Both wait for the
 * master write lock even on a nonblocking descriptor, with -EINTR when a
 * signal ends the wait, and hold it while feeding. Another action is -EINVAL.
 */
static int32_t ptm_tcflow(struct pty *p, unsigned long action)
{
    uint32_t flags, pushed;
    int32_t rc;

    switch (action) {
    case TTY_TCOOFF:
    case TTY_TCOON:
        flags = tty_lock(&p->slave);
        if (p->m_stopped && action == TTY_TCOON) {
            wq_wake(&p->m_read_wq, WQ_ROOM);
        }
        p->m_stopped = action == TTY_TCOOFF;
        tty_unlock(&p->slave, flags);
        return 0;
    case TTY_TCIOFF:
    case TTY_TCION:
        rc = ptm_write_lock(p, 0);
        if (rc != 0) {
            return rc;
        }
        pushed = p->m_tail;
        if (!p->m_stopped) {
            tty_input_char(&p->slave, action == TTY_TCIOFF ? 023 : 021);
            wake_master(p, &pushed);
        }
        ptm_write_unlock(p);
        return 0;
    default:
        return -EINVAL;
    }
}

/** Set or read packet mode (TIOCPKT, TIOCGPKT) through the int at `arg`. */
static int32_t ptm_packet(struct pty *p, uint32_t request, uintptr_t arg)
{
    uint32_t flags;
    int on = p->packet;

    if (request == TIOCGPKT) {
        return copy_to_user((void __user *)arg, &on, sizeof(on)) != 0 ? -EFAULT : 0;
    }
    if (copy_from_user(&on, (const void __user *)arg, sizeof(on)) != 0) {
        return -EFAULT;
    }
    flags = tty_lock(&p->slave);
    if (on && !p->packet) {
        p->pktstatus = 0;
    }
    p->packet = on != 0;
    tty_unlock(&p->slave, flags);
    return 0;
}

/* Which slave an open takes (`pty_open_ask`): that of `held`, a pair the
 * caller's descriptor of the master keeps; or, with none, of the pair that
 * controls the session `sid`; or, with 0 there, of the pair `index`. With
 * `want`, CRED_R and CRED_W, the slave's node must give the caller that access.
 * `node` and `path` are what the new description names, or NULL. */
struct pts_ask {
    struct pty *held;
    int sid;
    int index;
    int want;
    const struct vfs_ref *node;
    const char *path;
};

static int pty_open_ask(const struct pts_ask *ask, int flags);

/**
 * TIOCGPTPEER: open the slave of `p` from its master `m` with `flags`, its
 * description naming the slave's node in the devpts the master was opened
 * through (`vfs_pts_peer`), as Linux's peer has the master's mount, so that
 * /proc/PID/fd/N leads a bind to it: runc binds the peer over a container's
 * /dev/console so. A master that names no devpts gives a slave that names
 * no node. The descriptor or a negative errno, -ENOMEM with nothing opened.
 */
static int32_t pty_open_peer(const fd_entry_t *m, struct pty *p, int flags)
{
    struct pts_ask ask;
    struct vfs_ref node;
    char *path = NULL;
    int32_t fd = m->ofd && m->ofd->synth_mnt
                     ? vfs_pts_peer(m->ofd->synth_mnt, PTS_NUMBER(p->index), &node, &path)
                     : -ENOENT;
    int named = fd == 0;

    if (fd == -ENOMEM) {
        return fd;
    }
    k_memset(&ask, 0, sizeof(ask));
    ask.held = p;
    ask.node = named ? &node : NULL;
    ask.path = path;
    fd = pty_open_ask(&ask, flags);
    if (named) {
        vfs_ref_release(&node);
    }
    kfree(path);
    return fd;
}

/**
 * The master's ioctls: TIOCGPTN, TIOCSPTLCK, TIOCGPTPEER, which opens the
 * slave without a walk, so that a caller outside the mount of its devpts may
 * (`pty_open_peer`), the window size (TIOCSWINSZ
 * sends SIGWINCH to the slave's foreground group when the size changes,
 * `tty_resize`), TIOCPKT and TIOCGPKT, TCFLSH, TCXONC, FIONREAD, the bytes of
 * the ring not yet read, and the slave's foreground group and session,
 * TIOCGPGRP and TIOCGSID, which Linux answers on the master without the
 * caller's controlling terminal: the group's number, which stays once the
 * group has ended, or 0 for none, and the session's, or -ENOTTY for none.
 * The master's writes go into the slave's input at once, so TIOCOUTQ gives
 * 0 and TCSBRK and TCSBRKP wait for nothing (`tty_tcsbrk`), as Linux's pty
 * has no chars_in_buffer. The termios requests never reach here: ioctl(2)
 * gives them the slave (`pty_master_link`). A bad user pointer is -EFAULT,
 * and any other request -ENOTTY.
 */
static int32_t ptm_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    struct pty *p = (struct pty *)e->priv;

    switch (request) {
    case TIOCGPTPEER:
        return pty_open_peer(e, p, (int)arg);
    case TIOCGPTN: {
        int n = PTS_NUMBER(p->index);
        if (copy_to_user((void __user *)arg, &n, sizeof(n)) != 0) {
            return -EFAULT;
        }
        return 0;
    }
    case TIOCSPTLCK: {
        int lock;
        if (copy_from_user(&lock, (const void __user *)arg, sizeof(lock)) != 0) {
            return -EFAULT;
        }
        p->locked = lock ? 1 : 0;
        return 0;
    }
    case TIOCGWINSZ: {
        struct tty_winsize ws;

        tty_winsize_of(&p->slave, &ws);
        return copy_to_user((void __user *)arg, &ws, sizeof(ws)) != 0 ? -EFAULT : 0;
    }
    case TIOCSWINSZ: {
        struct tty_winsize ws;

        /* Read whole before the size changes, as Linux's tiocswinsz does. */
        if (copy_from_user(&ws, (const void __user *)arg, sizeof(ws)) != 0) {
            return -EFAULT;
        }
        tty_resize(&p->slave, &ws);
        return 0;
    }
    case TIOCGPGRP: {
        int pgrp = (int)tty_fg_seen(&p->slave);

        return copy_to_user((void __user *)arg, &pgrp, sizeof(pgrp)) != 0 ? -EFAULT : 0;
    }
    case TIOCGSID: {
        int sid = tty_session_of(&p->slave);

        if (sid == 0) {
            return -ENOTTY;
        }
        sid = (int)pid_seen((uint32_t)sid);
        return copy_to_user((void __user *)arg, &sid, sizeof(sid)) != 0 ? -EFAULT : 0;
    }
    case TIOCPKT:
    case TIOCGPKT:
        return ptm_packet(p, request, arg);
    case TCFLSH:
        return ptm_flush(p, arg);
    case TCXONC:
        return ptm_tcflow(p, arg);
    case FIONREAD: {
        uint32_t flags = tty_lock(&p->slave);
        int n = (int)pty_m_avail(p);

        tty_unlock(&p->slave, flags);
        if (copy_to_user((void __user *)arg, &n, sizeof(n)) != 0) {
            return -EFAULT;
        }
        return 0;
    }
    case TIOCOUTQ: {
        int n = 0;

        return copy_to_user((void __user *)arg, &n, sizeof(n)) != 0 ? -EFAULT : 0;
    }
    case TCSBRK:
    case TCSBRKP:
        return tty_tcsbrk(NULL, NULL);
    default:
        return -ENOTTY;
    }
}

/**
 * Mark the master of `p` closed and hang up the slave (`tty_other_closed`),
 * which signals its session and wakes its readers; free the pair when no slave
 * description is open. Takes `tty_mutex`, which keeps the foreground group as
 * it is and the pair until the hangup is made. Sleeps.
 */
static void pty_master_gone(struct pty *p)
{
    uint32_t flags;

    mutex_lock(&tty_mutex);
    flags = tty_lock(&p->slave);
    p->master_open = 0;
    tty_unlock(&p->slave, flags);
    tty_other_closed(&p->slave);
    pty_free_unused(p);
    mutex_unlock(&tty_mutex);
}

/** The master's close (`pty_master_gone`). */
static void ptm_close(fd_entry_t *e)
{
    if (e->priv) {
        pty_master_gone((struct pty *)e->priv);
    }
}

static const struct file_ops ptm_ops = {ptm_read,  ptm_write, ptm_poll, ptm_ioctl,
                                        ptm_close, NULL,      NULL,     FILE_OPS_ASYNC};

/* the slave end */

/** Whether the slave description `e` of `p` is one that a vhangup(2) since its
 * open, or the master's close, has hung up (`tty_desc_hung`). */
static int pts_hung(const fd_entry_t *e, const struct pty *p)
{
    return e->ofd && tty_desc_hung(&p->slave, e->ofd->tty_hangups);
}

/**
 * Read slave input.
 *
 * A read makes the slave no one's controlling terminal, as on Linux, where
 * only an open without O_NOCTTY and TIOCSCTTY do. A background reader takes
 * SIGTTIN, or EIO when SIGTTIN is blocked or ignored or its group is
 * orphaned (`tty_job_check`).
 * The wait is `tty_read`'s, which honours VMIN and VTIME and ends with EIO at
 * the master's close (`tty_other_closed`). A raw read returns at most
 * N_TTY_READ_CHUNK bytes, and a canonical one its whole line, copied a chunk
 * at a time (`tty_read_rest`); each chunk wakes a master writer waiting for
 * room. A vhangup(2) of the description ends the read with 0, or with the
 * bytes already copied when it comes during a copy to the user. The readers'
 * lock is held.
 */
static int32_t pts_read_in(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct pty *p = (struct pty *)e->priv;
    unsigned char kbuf[N_TTY_READ_CHUNK];
    uint32_t want, done;
    uint32_t opened = e->ofd ? e->ofd->tty_hangups : p->slave.vhangups;
    int n;

    want = count;
    if (want > sizeof(kbuf)) {
        want = sizeof(kbuf);
    }
    n = tty_read(&p->slave, kbuf, (int)want, fd_is_nonblock(e), opened);
    if (n < 0) {
        return n;
    }
    done = 0;
    while (n > 0) {
        wq_wake(&p->m_read_wq, WQ_ROOM);
        if (copy_to_user(buf + done, kbuf, (uint32_t)n) != 0) {
            return -EFAULT;
        }
        done += (uint32_t)n;
        p->node.atime = pty_now();
        want = count - done;
        if (want > sizeof(kbuf)) {
            want = sizeof(kbuf);
        }
        n = tty_read_rest(&p->slave, kbuf, (int)want, opened);
    }
    return (int32_t)done;
}

/** read(2) on a slave (`pts_read_in`): the job-control check, then one read at
 * a time. */
static int32_t pts_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct pty *p = (struct pty *)e->priv;
    int32_t rc;

    if (!(e->flags & FD_FLAG_READ)) {
        return -EBADF;
    }
    if (count == 0 || pts_hung(e, p)) {
        return 0;
    }
    rc = tty_job_check(&p->slave, SIGTTIN);
    if (rc != 0) {
        return rc;
    }
    rc = pty_read_lock(&p->s_read, e);
    if (rc != 0) {
        return rc;
    }
    rc = pts_read_in(e, buf, count);
    mutex_unlock(&p->s_read);
    return rc;
}

/* A slave writer's wait: its pty and the count of vhangups its description
 * was opened at, which a vhangup(2) since ends the wait, as Linux's
 * n_tty_write looks at tty_hung_up_p on every turn. */
struct pts_waiter {
    struct pty *p;
    int has_desc; /* the description keeps a count to compare */
    uint32_t opened;
};

/** Whether the description of the writer `w` has been hung up since it was
 * opened (`tty_desc_hung`). */
static int pts_waiter_hung(const struct pts_waiter *w)
{
    return w->has_desc && tty_desc_hung(&w->p->slave, w->opened);
}

/** The bytes of slave output `p`'s ring can take now: none while output is
 * stopped, and otherwise as many as fit at their largest (`pts_growth`). The
 * pair's lock is held. */
static uint32_t pts_fit(const struct pty *p)
{
    return p->slave.ldisc.stopped ? 0u : pty_m_room(p) / pts_growth(p);
}

/** Whether the slave writer `w` can write no more: the master has closed, or
 * its description has been hung up. The pair's lock is held. */
static int pts_waiter_over(const struct pts_waiter *w)
{
    return !w->p->master_open || pts_waiter_hung(w);
}

/** A slave writer `arg`, a struct pts_waiter, can go on: output runs and the
 * ring has room for a byte of it at its largest, the master has closed, or
 * its description has been hung up. */
static int pts_has_room(void *arg)
{
    const struct pts_waiter *w = (const struct pts_waiter *)arg;
    uint32_t flags = tty_lock(&w->p->slave);
    int go = pts_waiter_over(w) || pts_fit(w->p) > 0;

    tty_unlock(&w->p->slave, flags);
    return go;
}

/**
 * Copy `count` bytes of slave output into m_buf, through OPOST processing by
 * way of the slave's sink, a piece at a time that fits the ring at its
 * largest (`pts_growth`): a writer the ring has no room for, or whose output
 * is stopped (VSTOP or TCOOFF), waits until the master reads or output
 * restarts, as on Linux, or takes -EAGAIN, or returns what it wrote, when
 * non-blocking. A vhangup(2) of the description of the writer `w`, before a
 * piece or during its wait, ends the write with EIO or the bytes written, as
 * Linux's n_tty_write does. Master readers are woken even if a later copy
 * fails. The copy from the user may sleep on a page fault, so after it the
 * hangup and the master's close are tested again, as n_tty_write tests
 * tty_hung_up_p just before it writes, in the hold of the pair's lock that
 * writes the piece. The echo held goes out ahead of each piece as far as the
 * ring has room (`tty_write_held`), which then writes only what still fits,
 * since echo of the master's input may have filled the ring meanwhile; the
 * rest of the piece waits for room, as Linux's n_tty_write writes only into
 * pty_write_room, and is never dropped.
 */
static int32_t pts_write_out(fd_entry_t *e, struct pts_waiter *w, const char __user *buf,
                             uint32_t count)
{
    struct pty *p = w->p;
    uint8_t kbuf[256];
    uint32_t done = 0;
    uint32_t pushed = p->m_tail;

    while (done < count) {
        uint32_t chunk = count - done;
        uint32_t fit, flags;
        int over;

        for (;;) {
            int32_t stop;

            flags = tty_lock(&p->slave);
            over = pts_waiter_over(w);
            fit = over ? 0u : pts_fit(p);
            tty_unlock(&p->slave, flags);
            if (fit > 0) {
                break;
            }
            stop = over ? -EIO : fd_is_nonblock(e) ? -EAGAIN : 0;
            wake_master(p, &pushed);
            if (stop == 0 && wq_wait_event(&p->slave.input_wq, pts_has_room, w) < 0) {
                stop = -EINTR;
            }
            if (stop != 0) {
                return done > 0 ? (int32_t)done : stop;
            }
        }
        if (chunk > fit) {
            chunk = fit;
        }
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        if (copy_from_user(kbuf, (const void __user *)(buf + done), chunk) != 0) {
            wake_master(p, &pushed);
            return (done > 0) ? (int32_t)done : -EFAULT;
        }
        flags = tty_lock(&p->slave);
        over = pts_waiter_over(w);
        if (!over) {
            done += (uint32_t)tty_write_held(&p->slave, kbuf, (int)chunk);
        }
        tty_unlock(&p->slave, flags);
        if (over) {
            wake_master(p, &pushed);
            return (done > 0) ? (int32_t)done : -EIO;
        }
    }
    wake_master(p, &pushed); /* output pushed into m_buf: wake the master */
    p->node.mtime = pty_now();
    return (int32_t)done;
}

/**
 * Queue slave output for the master (`pts_write_out`), the whole of one
 * write before any other writer's, under the slave's write lock
 * (`tty_write_lock`), as Linux's tty_write holds `atomic_write_lock` over
 * its whole iterator: a writer that finds another write in progress waits
 * for it, or takes -EAGAIN when non-blocking, and a termios change that
 * waits for output lands before or after the vector, never between its
 * elements. Once the master has closed, or a vhangup(2) has hung up the
 * description, the write fails with EIO. Before each 2 KiB chunk of the
 * vector, the write checks TOSTOP under the lock, as Linux's n_tty_write
 * does. With TOSTOP set, a background writer takes SIGTTOU, or EIO when
 * its group is orphaned, and writes when it blocks or ignores SIGTTOU
 * (`tty_job_check`). If a later chunk fails, return the bytes written.
 */
int32_t pty_slave_writev(fd_entry_t *e, const struct kernel_iovec *iov, int count)
{
    struct pty *p = (struct pty *)e->priv;
    struct pts_waiter w;
    int32_t rc, total = 0;
    int i;

    if (!(e->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
    if (pts_hung(e, p)) {
        return -EIO;
    }
    for (i = 0; i < count && iov[i].iov_len == 0; i++) {
    }
    if (i == count) {
        return 0;
    }
    w.p = p;
    w.has_desc = e->ofd != NULL;
    w.opened = e->ofd ? e->ofd->tty_hangups : 0u;
    if (!p->master_open) {
        return -EIO;
    }
    rc = tty_write_lock(&p->slave, fd_is_nonblock(e), e->ofd ? &e->ofd->tty_hangups : NULL);
    if (rc != 0) {
        return rc;
    }
    if (p->slave.ldisc.tio.c_lflag & TOSTOP) {
        rc = tty_job_check(&p->slave, SIGTTOU);
        if (rc != 0) {
            tty_write_unlock(&p->slave);
            return rc;
        }
    }
    for (; i < count; i++) {
        uint32_t offset = 0;

        while (offset < iov[i].iov_len) {
            uint32_t used = (uint32_t)total % TTY_WRITE_CHUNK;
            uint32_t chunk = TTY_WRITE_CHUNK - used;
            uint32_t left = (uint32_t)iov[i].iov_len - offset;

            if (total > 0 && used == 0 && (p->slave.ldisc.tio.c_lflag & TOSTOP)) {
                rc = tty_job_check(&p->slave, SIGTTOU);
                if (rc != 0) {
                    goto out;
                }
            }
            if (chunk > left) {
                chunk = left;
            }
            rc = p->master_open
                     ? pts_write_out(e, &w, (const char __user *)(iov[i].iov_base + offset), chunk)
                     : -EIO;
            if (rc > 0) {
                total += rc;
            }
            if (rc < (int32_t)chunk) {
                goto out;
            }
            offset += chunk;
        }
    }
out:
    tty_write_unlock(&p->slave);
    return total > 0 ? total : rc;
}

/** write(2) on a slave: a vector of one element (`pty_slave_writev`). */
static int32_t pts_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct kernel_iovec one;

    one.iov_base = (__force uintptr_t)buf;
    one.iov_len = count;
    return pty_slave_writev(e, &one, 1);
}

/**
 * Report the slave's readiness. While the master is open, POLLOUT
 * requires running output, a free write lock and room for a byte in the
 * master ring. A closed master gives POLLHUP.
 *
 * tty_poll parks every poller on the slave's input queue, which a master
 * close (tty_other_closed) and a master read with room wake too, so a poller
 * waiting only for the hangup or for room wakes for ptm_close or the read.
 */
static short pts_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct pty *p = (struct pty *)e->priv;
    uint32_t flags;
    short revents;

    if (pts_hung(e, p)) {
        return (short)TTY_HUNG_POLL;
    }
    revents = tty_poll(&p->slave, events, wq);
    flags = tty_lock(&p->slave);
    if (!p->master_open) {
        revents |= POLLHUP;
    } else if (pts_fit(p) == 0) {
        revents &= (short)~POLLOUT;
    }
    tty_unlock(&p->slave, flags);
    return revents;
}

/**
 * Drop one slave description. When the last one closes, the pair is hung
 * up and master readers are woken to read -EIO once the ring drains
 * (`ptm_read_in`), and the pair is freed if the master is closed too. The owner
 * of the master's O_ASYNC hears nothing, as from Linux's pty_close.
 */
static void pts_close(fd_entry_t *e)
{
    struct pty *p = (struct pty *)e->priv;
    uint32_t flags;

    if (!p) {
        return;
    }
    mutex_lock(&tty_mutex);
    flags = tty_lock(&p->slave);
    if (p->slave_opens > 0) {
        p->slave_opens--;
    }
    if (p->slave_opens == 0) {
        p->hung_up = 1;
        wq_wake(&p->m_read_wq, WQ_ALL | WQ_TELL(0));
    }
    tty_unlock(&p->slave, flags);
    pty_free_unused(p);
    mutex_unlock(&tty_mutex);
}

static const struct file_ops pts_ops = {pts_read,  pts_write, pts_poll, NULL,
                                        pts_close, NULL,      NULL,     FILE_OPS_ASYNC};

/* open paths */

/** Make a pair of the instance `pts` for a ptmx's open: 0 with it in `*out`,
 * -ENOSPC when the instance has as many as its `max`, or -ENOMEM when the heap
 * has no room. The count and the pair are one hold of `tty_mutex`. */
static int pty_make(int pts, struct pty **out)
{
    struct pts_options o;
    struct pts *s = pts_by_id(pts);
    int rc = -ENOSPC;

    pts_options_of(pts, &o);
    mutex_lock(&tty_mutex);
    if (s->pairs < o.max) {
        *out = pty_alloc(s, NULL);
        rc = *out ? 0 : -ENOMEM;
    }
    mutex_unlock(&tty_mutex);
    return rc;
}

/** The pair is made before the descriptor, whose allocation may sleep. No
 * slave of it can be open when that fails, since only the master unlocks it. */
int pty_open_master(int pts, int flags)
{
    struct pty *p = NULL;
    int fd;
    fd_entry_t *e;

    if (!current_proc) {
        return -ESRCH;
    }
    fd = pty_make(pts, &p);
    if (fd != 0) {
        return fd;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        mutex_lock(&tty_mutex);
        pty_free(p);
        mutex_unlock(&tty_mutex);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PTM;
    e->sock = NULL;
    e->ops = &ptm_ops;
    e->priv = p;
    e->flags = FD_FLAG_READ | FD_FLAG_WRITE;
    if (flags & O_CLOEXEC_FLAG) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    if (e->ofd) {
        e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

/** Whether session `sid` has a controlling terminal: the console or a slave.
 * Under `tty_mutex`. */
static int session_has_ctty(int sid)
{
    return console_tty.sid == sid || pty_of_session(sid);
}

/**
 * Give the descriptor `e`, which is being opened with the open flags
 * `flags`, the slave of `p`: the pair counts one more slave description,
 * which remembers the slave's count of hangups, and a session leader
 * without a controlling terminal that opens a slave no session has, without
 * O_NOCTTY, takes it as its controlling terminal. Under `tty_mutex`, so that
 * the look at who has which terminal and the claim are one step.
 */
static void pts_bind(struct pty *p, fd_entry_t *e, int flags)
{
    uint32_t irq = tty_lock(&p->slave);

    e->priv = p;
    if (e->ofd) {
        e->ofd->tty_hangups = p->slave.vhangups;
    }
    p->slave_opens++;
    p->hung_up = 0;
    tty_unlock(&p->slave, irq);
    if (!(flags & O_NOCTTY_FLAG) && p->slave.sid == 0 && current_proc->sid == current_proc->tgid &&
        !session_has_ctty((int)current_proc->sid)) {
        tty_make_sole_ctty(&p->slave, (int)current_proc->sid, (int)current_proc->pgid,
                           current_proc->pgrp_serial);
    }
}

/** The pair `ask` names, whose slave the caller may open: 0 with it in
 * `*out`; -EACCES when its node keeps the caller out; -ENXIO with no such pair,
 * or none whose master is open; or -EIO while it is locked. The slave of a
 * kernel-held pair opens by its own node (`pty_kernel_slave_open`). Under
 * `tty_mutex`, so that the node judged is the opened pair's and no later one's
 * of its number, as Linux finds a slave by the devpts node it judged. */
static int pts_choose(const struct pts_ask *ask, struct pty **out)
{
    struct pty *p = ask->held       ? ask->held
                    : ask->sid != 0 ? pty_of_session(ask->sid)
                                    : pty_by_index(ask->index);

    if (!p || !p->master_open || p->knode) {
        return -ENXIO;
    }
    if (ask->want &&
        !inode_may_access(p->node.uid, p->node.gid, p->node.mode & 0777u, (uint32_t)ask->want, 0)) {
        return -EACCES;
    }
    if (p->locked) {
        return -EIO;
    }
    *out = p;
    return 0;
}

/** Let the open under way of a slave of `p` go on or end: with `fd`, the
 * descriptor allocated for it, bind the slave to it (`pts_bind`), unless the
 * master closed or locked the pair meanwhile or, with `still` 0, what the
 * open's walk found has changed; and with an error in `fd`, only give the pair
 * back. 0, `fd`'s error, -ENXIO, -EIO or VFS_AGAIN. */
static int pts_open_end(struct pty *p, int fd, int flags, int still)
{
    int rc;

    mutex_lock(&tty_mutex);
    p->opening--;
    rc = fd < 0 ? fd : !p->master_open ? -ENXIO : p->locked ? -EIO : !still ? VFS_AGAIN : 0;
    if (rc == 0) {
        pts_bind(p, fd_slot(current_proc->fds, fd), flags);
    } else {
        pty_free_unused(p);
    }
    mutex_unlock(&tty_mutex);
    return rc;
}

/** Open the slave `ask` names on a new descriptor, as `pty_open_slave` says.
 * With `ask->node` the description names that node, with a hold of its own on
 * the node and its mount, as a path open records a synthetic node
 * (`synth_mount_record`), and a copy of `ask->path`, unless that is NULL, which
 * a bind of /proc/PID/fd/N names it by; the caller's reference and path stay
 * the caller's. */
static int pty_open_ask(const struct pts_ask *ask, int flags)
{
    static const unsigned access[4] = {DEVFS_ACC_READ, DEVFS_ACC_WRITE,
                                       DEVFS_ACC_READ | DEVFS_ACC_WRITE,
                                       DEVFS_ACC_READ | DEVFS_ACC_WRITE};
    const struct vfs_ref *node = ask->node;
    struct pty *p = NULL;
    int fd, rc;
    fd_entry_t *e;

    if (!current_proc) {
        return -ESRCH;
    }
    mutex_lock(&tty_mutex);
    rc = pts_choose(ask, &p);
    if (rc == 0) {
        p->opening++;
    }
    mutex_unlock(&tty_mutex);
    if (rc != 0) {
        return rc;
    }
    fd = devfs_check(0, 136, (uint32_t)PTS_NUMBER(p->index), access[flags & 3]);
    if (fd == 0) {
        fd = fd_alloc(current_proc->fds);
    }
    if (fd >= 0 && node && ask->path &&
        fd_opened_set(fd_slot(current_proc->fds, fd)->ofd, NULL, ask->path + 1,
                      (uint32_t)k_strlen(ask->path + 1)) != 0) {
        fd_free(current_proc->fds, fd);
        fd = -ENOMEM;
    }
    rc = pts_open_end(p, fd, flags, fd < 0 || vfs_consume_still());
    if (rc != 0) {
        if (fd >= 0) {
            fd_free(current_proc->fds, fd);
        }
        return rc;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PTS;
    e->sock = NULL;
    e->ops = &pts_ops;
    if ((flags & 3) == 1) {
        e->flags = FD_FLAG_WRITE;
    } else if ((flags & 3) == 2) {
        e->flags = FD_FLAG_READ | FD_FLAG_WRITE;
    } else {
        e->flags = FD_FLAG_READ;
    }
    if (flags & O_CLOEXEC_FLAG) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    if (e->ofd) {
        e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    }
    if (node && e->ofd) {
        vfs_ref_hold(node);
        vfs_desc_open(node->mnt);
        e->ofd->synth_mnt = node->mnt;
        e->ofd->synth_node = node->node;
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

int pty_open_slave(int index, int flags, int want)
{
    struct pts_ask ask;

    k_memset(&ask, 0, sizeof(ask));
    ask.index = index;
    ask.want = want;
    return pty_open_ask(&ask, flags);
}

int pty_open_session_slave(int sid, int flags)
{
    struct pts_ask ask;

    if (sid == 0) {
        return -ENXIO;
    }
    k_memset(&ask, 0, sizeof(ask));
    ask.sid = sid;
    return pty_open_ask(&ask, flags);
}

/** A kernel-held slave `t`'s `outq`: the bytes in `m_buf` and those its
 * holder has taken and not handed to its device, or 0 once the holder has
 * let go, as Linux's hvc_hangup drops its buffer. The pair's lock is held. */
static unsigned int pty_kernel_outq(struct tty *t)
{
    const struct pty *p = (const struct pty *)t->sink_ctx;

    return p->master_open ? pty_m_avail(p) + p->k_held : 0u;
}

struct pty *pty_kernel_make(uint32_t dev, const char *node)
{
    struct pty *p;

    mutex_lock(&tty_mutex);
    p = pty_alloc(&pts_system, node);
    if (p) {
        p->node.uid = 0;
        p->kdev = dev;
        p->slave.outq = pty_kernel_outq;
    }
    mutex_unlock(&tty_mutex);
    return p;
}

void pty_kernel_close(struct pty *p)
{
    pty_master_gone(p);
}

uint32_t pty_kernel_feed(struct pty *p, const unsigned char *bytes, uint32_t n)
{
    struct ptm_feed f;

    f.e = NULL;
    f.p = p;
    f.kbuf = bytes;
    f.chunk = n;
    f.done = f.prior = 0;
    f.pushed = p->m_tail;
    if (ptm_feed_piece(&f) == 0) {
        wake_master(p, &f.pushed);
    }
    return f.at;
}

uint32_t pty_kernel_take(struct pty *p, unsigned char *out, uint32_t n)
{
    uint32_t flags = tty_lock(&p->slave);

    n = pty_m_take(p, out, n);
    p->k_held += n;
    tty_unlock(&p->slave, flags);
    return n;
}

void pty_kernel_sent(struct pty *p, uint32_t n)
{
    uint32_t flags = tty_lock(&p->slave);

    p->k_held -= n < p->k_held ? n : p->k_held;
    if (n > 0 && p->k_held == 0 && pty_m_avail(p) == 0) {
        wq_wake(&p->slave.input_wq, WQ_ROOM);
    }
    tty_unlock(&p->slave, flags);
}

/** The pair is found by its number under the mutex, since the holder may let
 * go of it while the open waits. */
int32_t pty_kernel_slave_open(uint32_t dev, struct fd_entry *e, int flags)
{
    struct pty *p;

    if (!current_proc) {
        return -ESRCH;
    }
    mutex_lock(&tty_mutex);
    for (p = pty_first(); p && (p->kdev != dev || !p->master_open); p = pty_after(p)) {
    }
    if (p) {
        pts_bind(p, e, flags);
    }
    mutex_unlock(&tty_mutex);
    return p ? 0 : -ENXIO;
}

const struct file_ops *pty_slave_ops(void)
{
    return &pts_ops;
}

const char *pty_session_node(int sid)
{
    const struct pty *p;
    const char *node;

    rcu_read_lock();
    p = pty_of_session(sid);
    node = p ? p->knode : NULL;
    rcu_read_unlock();
    return node;
}

/** The list of ptys is walked in a read section, so that a reader of
 * /proc/PID/stat takes no lock; a terminal's session and foreground group
 * are words, each read once, as Linux's do_task_stat reads them under the
 * reader's siglock while tty_struct stays. */
int tty_controlling(const process_t *proc, uint32_t *dev, int *fg_pgid)
{
    struct pty *p;
    int found = 0;

    if (tty_is_ctty(&console_tty, proc)) {
        *dev = (5u << 8) | 1u;
        *fg_pgid = (int)tty_fg_seen(&console_tty);
        return 1;
    }
    rcu_read_lock();
    for (p = pty_first(); p && !found; p = pty_after(p)) {
        if (tty_is_ctty(&p->slave, proc)) {
            struct pts_numbers n;

            pts_numbers_of(p->index, &n);
            *dev = p->kdev ? p->kdev : n.rdev;
            *fg_pgid = (int)tty_fg_seen(&p->slave);
            found = 1;
        }
    }
    rcu_read_unlock();
    return found;
}

struct tty *tty_session_tty(int sid)
{
    struct pty *p;

    if (sid == 0) {
        return NULL;
    }
    if (console_tty.sid == sid) {
        return &console_tty;
    }
    p = pty_of_session(sid);
    return p ? &p->slave : NULL;
}

/**
 * The claim and the release are one step to the console's interrupt-side
 * drain, which drains only while console_tty.sid is nonzero. That drain must
 * not run between the claim of the new terminal and the release of the
 * console, or it would drain serial input or deliver a signal for a terminal
 * the session no longer uses, so interrupts are off across both; each
 * terminal's lock is taken alone, and `tty_mutex`, which the caller holds,
 * keeps every other claim out. The function is in this file because
 * it reaches both console_tty and the list of ptys.
 */
void tty_make_sole_ctty(struct tty *keep, int sid, int pgid, uint64_t serial)
{
    uint32_t flags;
    struct pty *p;

    if (sid == 0 || !keep) {
        return;
    }
    current_proc->tg->tty_old_pgid = 0;
    flags = kirq_save();
    tty_set_owner(keep, sid, pgid, serial);
    if (&console_tty != keep && console_tty.sid == sid) {
        tty_set_owner(&console_tty, 0, 0, 0);
    }
    for (p = ptys; p; p = p->next) {
        if (&p->slave != keep && p->slave.sid == sid) {
            tty_set_owner(&p->slave, 0, 0, 0);
        }
    }
    kirq_restore(flags);
    pid_nums_set(&keep->fg_nums, (uint32_t)pgid);
    if (console_tty.fg_pgid == 0) {
        pid_nums_set(&console_tty.fg_nums, 0);
    }
    for (p = ptys; p; p = p->next) {
        if (p->slave.fg_pgid == 0) {
            pid_nums_set(&p->slave.fg_nums, 0);
        }
    }
}

struct tty *pty_slave_tty(struct fd_entry *e)
{
    if (!e || (e->type != FD_TYPE_PTS && e->type != FD_TYPE_DEVICE) || e->ops != &pts_ops ||
        !e->priv) {
        return NULL;
    }
    return &((struct pty *)e->priv)->slave;
}

struct tty *pty_master_link(struct fd_entry *e)
{
    if (!e || e->ops != &ptm_ops || !e->priv) {
        return NULL;
    }
    return &((struct pty *)e->priv)->slave;
}

struct pts_node *pts_node_at(int index)
{
    struct pty *p = index < 0 ? NULL : pty_by_index(index);

    if (index > PTS_PER_INSTANCE && PTS_NUMBER(index) == PTY_KERNEL_INDEX) {
        struct pts *s = pts_by_id(PTS_INSTANCE(index));

        return s ? &s->ptmx : NULL;
    }
    return p && p->master_open && !p->knode ? &p->node : NULL;
}

/** A pair found in the read section stays until its end, and an instance is
 * held by the mount of whoever asks for its ptmx. */
int pts_node_read(int index, struct pts_node *out)
{
    const struct pts_node *n;

    rcu_read_lock();
    n = pts_node_at(index);
    if (n) {
        *out = *n;
    }
    rcu_read_unlock();
    return n != NULL;
}

int pts_nth(int pts, int n)
{
    int least = -1;

    rcu_read_lock();
    for (; n >= 0; n--) {
        const struct pty *p, *found = NULL;

        for (p = pty_first(); p; p = pty_after(p)) {
            if (PTS_INSTANCE(p->index) == pts && !p->knode && p->master_open &&
                PTS_NUMBER(p->index) > least && (!found || p->index < found->index)) {
                found = p;
            }
        }
        least = found ? PTS_NUMBER(found->index) : -1;
        if (!found) {
            break;
        }
    }
    rcu_read_unlock();
    return least;
}

int pty_slave_index(struct fd_entry *e)
{
    if (!e || e->type != FD_TYPE_PTS || !e->priv) {
        return -1;
    }
    return ((struct pty *)e->priv)->index;
}

/**
 * POSIX releases a session leader's controlling terminal when the leader
 * exits, and Linux's disassociate_ctty sends the slave's foreground group
 * SIGHUP then (`tty_disassociate`). A pty has no interrupt-side drain, so
 * the release matters for a later claim of the same slave and for the
 * identity of a later session given the leader's id.
 */
void pty_release_leader(int sid, int pid)
{
    struct pty *p;

    if (sid == 0 || sid != pid) {
        return;
    }
    for (p = ptys; p; p = p->next) {
        if (p->slave.sid == sid) {
            tty_disassociate(&p->slave, 1);
        }
    }
}

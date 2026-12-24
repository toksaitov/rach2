/*
 * kmsg.c: /dev/kmsg, the kernel log a record at a time, with Linux 6.12's
 * text and errors (kernel/printk/printk.c, devkmsg_*).
 */

#include "kmsg.h"

#include "fd.h"
#include "krffs.h"
#include "../io/poll.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstd.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../mm/usercopy.h"
#include "../proc/mutex.h"
#include "../proc/wait_queue.h"
#include "../syscall.h"
#include "../syscall_internal.h"

/* Linux's PRINTKRB_RECORD_MAX, the most a write takes. */
#define KMSG_WRITE_MAX 1024u

/* The longest text of one read: each byte of a record's text as `\xNN`,
 * after a priority, a sequence number and a time. */
#define KMSG_READ_MAX (64u + 4u * KLOG_RECORD_MAX)

#define LOG_USER_FACILITY 8u /* syslog's LOG_USER */

#define SEEK_TO_SET  0
#define SEEK_TO_END  2
#define SEEK_TO_DATA 3

/* An open's place: the byte its next record begins at, as `klog_written`
 * counts, and that record's sequence number, a pair under `kmsg_lock`. One
 * read of an open at a time has `reading`, its wait too, so that two never
 * give one record twice, as Linux's `user->lock` keeps them apart; a seek does
 * not wait for it. */
struct kmsg_place {
    struct mutex reading;
    volatile uint32_t at;
    uint32_t seq;
};

static wait_queue_t kmsg_wq;

/* The places of the opens, and how many there are; a leaf. */
static struct spinlock kmsg_lock = SPINLOCK_INIT_NAMED("kmsg");
static volatile uint32_t kmsg_opens;

/* How much the log had when the readers were last woken. */
static volatile uint32_t kmsg_told;

/** Put the place `p` at `at`, whose record's number is `seq`. */
static void place_set(struct kmsg_place *p, uint32_t at, uint32_t seq)
{
    uint32_t flags = spin_lock_irqsave(&kmsg_lock);

    p->at = at;
    p->seq = seq;
    spin_unlock_irqrestore(&kmsg_lock, flags);
}

/** Count one open more or less, by `by`. */
static void opens_add(int by)
{
    uint32_t flags = spin_lock_irqsave(&kmsg_lock);

    kmsg_opens += (uint32_t)by;
    spin_unlock_irqrestore(&kmsg_lock, flags);
}

int32_t kmsg_open(fd_entry_t *e, int flags)
{
    struct kmsg_place *p;
    uint32_t at, seq;

    if ((flags & 3) != 1 && !syslog_allowed()) {
        return -EPERM;
    }
    p = (struct kmsg_place *)kzalloc(sizeof(*p));
    if (!p) {
        return -ENOMEM;
    }
    mutex_init(&p->reading, "kmsg_read");
    klog_sync();
    klog_seek(klog_written() - klog_len(), &at, &seq);
    place_set(p, at, seq);
    e->priv = p;
    opens_add(1);
    return 0;
}

void kmsg_close(fd_entry_t *e)
{
    if (e->priv) {
        kfree(e->priv);
        e->priv = NULL;
        opens_add(-1);
    }
}

/** Write the decimal digits of `n` at `out`; returns their number. */
static uint32_t put_num(char *out, uint32_t n)
{
    char digits[10];
    uint32_t i = 0, len = 0;

    do {
        digits[i++] = (char)('0' + n % 10u);
        n /= 10u;
    } while (n);
    while (i > 0) {
        out[len++] = digits[--i];
    }
    return len;
}

/** Copy the digits of the stamp `S.UUUUUU]` at `*text` as one number of
 * microseconds, leaving `*text` past it and its space. Returns the length. */
static uint32_t put_stamp(char *out, const char **text, const char *end)
{
    const char *s = *text;
    uint32_t len = 0;

    for (; s < end && *s != ']'; s++) {
        if (*s != '.' && (*s != '0' || len > 0)) {
            out[len++] = *s;
        }
    }
    if (len == 0) {
        out[len++] = '0';
    }
    *text = end - s > 2 ? s + 2 : end;
    return len;
}

/** Write the ring's record `rec` of `len` bytes, `<N>[S.UUUUUU] text` and a
 * newline, at `out` as a read gives it. Returns the length. */
static uint32_t kmsg_format(char *out, const char *rec, uint32_t len, uint32_t seq)
{
    static const char hex[] = "0123456789abcdef";
    const char *end = rec + len - 1u;
    uint32_t n = 0;

    for (rec++; rec < end && *rec != '>'; rec++) {
        out[n++] = *rec;
    }
    out[n++] = ',';
    n += put_num(out + n, seq);
    out[n++] = ',';
    rec = end - rec > 2 ? rec + 2 : end;
    n += put_stamp(out + n, &rec, end);
    out[n++] = ',';
    out[n++] = '-';
    out[n++] = ';';
    for (; rec < end; rec++) {
        uint8_t c = (uint8_t)*rec;

        if (c < ' ' || c >= 127u || c == '\\') {
            out[n++] = '\\';
            out[n++] = 'x';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15u];
        } else {
            out[n++] = (char)c;
        }
    }
    out[n++] = '\n';
    return n;
}

/** The wait condition of a read: the log has more than the place. */
static int kmsg_more(void *arg)
{
    return ((struct kmsg_place *)arg)->at != klog_written();
}

/** `kmsg_read` for the reader that has `p->reading`. */
static int32_t place_read(struct kmsg_place *p, int nonblock, char __user *buf, uint32_t count)
{
    char rec[KLOG_RECORD_MAX];
    char *out;
    uint32_t n, at, seq, was, flags;
    int len;

    klog_sync();
    while (!kmsg_more(p)) {
        if (nonblock) {
            return -EAGAIN;
        }
        if (wq_wait_event_as(&kmsg_wq, kmsg_more, p, "devkmsg_read") < 0) {
            return -EINTR;
        }
    }
    flags = spin_lock_irqsave(&kmsg_lock);
    at = p->at;
    was = seq = p->seq;
    spin_unlock_irqrestore(&kmsg_lock, flags);
    len = klog_record(rec, &at, &seq);
    if (len <= 0) {
        place_set(p, at, seq);
        return len == 0 ? -EAGAIN : -EPIPE;
    }
    out = (char *)kmalloc(KMSG_READ_MAX);
    if (!out) {
        return -ENOMEM;
    }
    n = kmsg_format(out, rec, (uint32_t)len, was);
    if (n > count) {
        kfree(out);
        return -EINVAL;
    }
    place_set(p, at, seq);
    len = copy_to_user(buf, out, n) != 0 ? -EFAULT : (int)n;
    kfree(out);
    return len;
}

int32_t kmsg_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct kmsg_place *p = (struct kmsg_place *)e->priv;
    int32_t rc = mutex_lock_interruptible(&p->reading);

    if (rc != 0) {
        return rc;
    }
    rc = place_read(p, (e->ofd->status_flags & OFD_NONBLOCK) != 0, buf, count);
    mutex_unlock(&p->reading);
    return rc;
}

/** Read the priority `<N>` that may begin the text at `*text`, and leave
 * `*text` past it. Returns the record's priority. */
static uint32_t kmsg_priority(const char **text)
{
    const char *s = *text;
    uint32_t prio = 0;

    if (*s++ != '<' || *s < '0' || *s > '9') {
        return LOG_USER_FACILITY | KLOG_WARN;
    }
    for (; *s >= '0' && *s <= '9' && prio < 1000u; s++) {
        prio = prio * 10u + (uint32_t)(*s - '0');
    }
    if (*s != '>') {
        return LOG_USER_FACILITY | KLOG_WARN;
    }
    *text = s + 1;
    return prio < LOG_USER_FACILITY ? prio | LOG_USER_FACILITY : prio;
}

int kmsg_is(const fd_entry_t *e)
{
    return e && e->type == FD_TYPE_DEVICE && e->ops && e->ops->write == kmsg_write;
}

int32_t kmsg_writev(const struct kernel_iovec *iov, int count)
{
    const char *text;
    char *line;
    uint32_t prio, len = 0;
    int i;

    for (i = 0; i < count; i++) {
        if (iov[i].iov_len > KMSG_WRITE_MAX - len) {
            return -EINVAL;
        }
        len += (uint32_t)iov[i].iov_len;
    }
    line = (char *)kmalloc(len + 1u);
    if (!line) {
        return -ENOMEM;
    }
    len = 0;
    for (i = 0; i < count; i++) {
        uint32_t n = (uint32_t)iov[i].iov_len;

        if (copy_from_user(line + len, (const void __user *)iov[i].iov_base, n) != 0) {
            kfree(line);
            return -EFAULT;
        }
        len += n;
    }
    line[len] = '\0';
    text = line;
    prio = kmsg_priority(&text);
    klog_hold();
    klog_user(prio, text);
    klog_let_go();
    kfree(line);
    return (int32_t)len;
}

int32_t kmsg_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct kernel_iovec one;

    (void)e;
    one.iov_base = (__force uintptr_t)buf;
    one.iov_len = count;
    return kmsg_writev(&one, 1);
}

short kmsg_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    uint32_t at = ((const struct kmsg_place *)e->priv)->at;
    short got = POLLOUT;

    if (wq) {
        *wq = &kmsg_wq;
    }
    if (at != klog_written()) {
        got |= POLLIN;
    }
    got &= events;
    return (short)(klog_clamp(at) != at ? got | POLLERR | (events & POLLPRI) : got);
}

int64_t kmsg_llseek(fd_entry_t *e, int64_t offset, int whence)
{
    struct kmsg_place *p = (struct kmsg_place *)e->priv;
    uint32_t to, at, seq;

    if (offset != 0) {
        return -ESPIPE;
    }
    klog_sync();
    switch (whence) {
    case SEEK_TO_SET:
        to = klog_written() - klog_len();
        break;
    case SEEK_TO_DATA:
        to = syslog_cleared();
        break;
    case SEEK_TO_END:
        to = klog_written();
        break;
    default:
        return -EINVAL;
    }
    klog_seek(to, &at, &seq);
    place_set(p, at, seq);
    return 0;
}

int32_t kmsg_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    (void)e;
    (void)request;
    (void)arg;
    return -ENOTTY;
}

/** Two processors that find the same record both wake the readers, and one
 * that puts back an older reading has the next call wake them again. */
void kmsg_tick(void)
{
    uint32_t now = klog_written();

    if (kmsg_opens != 0 && now != kmsg_told) {
        kmsg_told = now;
        wq_wake(&kmsg_wq, WQ_DATA);
    }
}

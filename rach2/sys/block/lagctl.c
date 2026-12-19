/*
 * lagctl.c: the lag wrapper's control file, /sys/kernel/debug/block/lag,
 * through which a test changes the lag, holds the answers and fails the
 * transfers it chooses while the system runs (lag.c).
 */

#include "block.h"

#include "../cmdline.h"
#include "../fs/debugfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/spinlock.h"
#include "../mm/usercopy.h"
#include "../proc/process.h"

/* The choices of the transfers to fail and the counts of those failed,
 * taken with interrupts off. */
static struct spinlock ctl_lock = SPINLOCK_INIT_NAMED("block_lag_ctl_lock");
static uint32_t fail_writes; /* every Nth write fails; 0 for none */
static uint32_t writes_counted;
static uint32_t fail_reads; /* the process whose reads fail; 0 for none */
static uint32_t writes_failed;
static uint32_t reads_failed;

/**
 * The wrapper's choice (`block_lag_fail_fn`): every `fail_writes`th write
 * since the count was set, and every read a thread of process `fail_reads`
 * submits, as Linux's fail_make_request limits its failures to the tasks
 * whose make-it-fail is set.
 */
static int ctl_fail(int write)
{
    uint32_t flags = spin_lock_irqsave(&ctl_lock);
    int fail = 0;

    if (write && fail_writes != 0) {
        fail = ++writes_counted % fail_writes == 0;
        writes_failed += (uint32_t)fail;
    } else if (!write && fail_reads != 0 && current_proc && current_proc->tgid == fail_reads) {
        fail = 1;
        reads_failed++;
    }
    spin_unlock_irqrestore(&ctl_lock, flags);
    return fail;
}

/** Put the line `NAME VALUE` at `*at` of `buf`, of `cap` bytes, as far as it
 * fits, and advance `*at` by its whole length. */
static void put_row(char *buf, uint32_t cap, uint32_t *at, const char *name, uint32_t value)
{
    char digits[10];
    int n = 0;

    for (; *name; name++, (*at)++) {
        if (*at < cap) {
            buf[*at] = *name;
        }
    }
    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0);
    if (*at < cap) {
        buf[*at] = ' ';
    }
    (*at)++;
    while (n > 0) {
        if (*at < cap) {
            buf[*at] = digits[--n];
        } else {
            n--;
        }
        (*at)++;
    }
    if (*at < cap) {
        buf[*at] = '\n';
    }
    (*at)++;
}

/**
 * The file's text, a line `NAME VALUE` for each of: the lag in hundredths
 * of a second, whether the answers are held, the transfers and flushes
 * whose answer is not delivered, the reads and the writes submitted, the
 * answers delivered, the two choices of the transfers to fail, and the
 * writes and the reads failed. -ENODEV with no wrapper. The show of
 * `debugfs_create_text`.
 */
static int32_t ctl_show(void *data, char *buf, uint32_t cap)
{
    struct block_lag_stats s;
    uint32_t at = 0, flags, fw, fr, wf, rf;

    (void)data;
    if (block_lag_stats(&s) != 0) {
        return -ENODEV;
    }
    flags = spin_lock_irqsave(&ctl_lock);
    fw = fail_writes;
    fr = fail_reads;
    wf = writes_failed;
    rf = reads_failed;
    spin_unlock_irqrestore(&ctl_lock, flags);
    put_row(buf, cap, &at, "lag", s.delay);
    put_row(buf, cap, &at, "held", (uint32_t)s.held);
    put_row(buf, cap, &at, "waiting", s.waiting);
    put_row(buf, cap, &at, "reads", s.reads);
    put_row(buf, cap, &at, "writes", s.writes);
    put_row(buf, cap, &at, "completions", s.completions);
    put_row(buf, cap, &at, "fail_writes", fw);
    put_row(buf, cap, &at, "fail_reads", fr);
    put_row(buf, cap, &at, "writes_failed", wf);
    put_row(buf, cap, &at, "reads_failed", rf);
    return (int32_t)at;
}

/** Whether `word` begins `line` and is followed by a space. */
static int command_is(const char *line, const char *word, uint32_t *value_at)
{
    uint32_t i;

    for (i = 0; word[i]; i++) {
        if (line[i] != word[i]) {
            return 0;
        }
    }
    if (line[i] != ' ') {
        return 0;
    }
    *value_at = i + 1;
    return 1;
}

/**
 * A write of one command, which may end in a newline: `lag N` sets the lag
 * to N hundredths of a second, from 1 to 1000000; `hold 1` holds the
 * answers and `hold 0` lets them come due after the lag; `fail_writes N`
 * fails every Nth write from now on, 0 none; `fail_reads PID` fails every
 * read a thread of process PID submits, 0 none. `len`, -EINVAL for another
 * text, -EFAULT, or -ENODEV with no wrapper. The store of
 * `debugfs_create_text`.
 */
static int32_t ctl_store(void *data, const char __user *buf, uint32_t len)
{
    struct block_lag_stats s;
    char line[32];
    uint32_t n = len, i, at, value = 0, flags;
    int rc;

    (void)data;
    if (len == 0 || len >= sizeof(line)) {
        return -EINVAL;
    }
    if (copy_from_user(line, buf, len) != 0) {
        return -EFAULT;
    }
    if (line[n - 1] == '\n') {
        n--;
    }
    line[n] = '\0';
    if (!command_is(line, "lag", &at) && !command_is(line, "hold", &at) &&
        !command_is(line, "fail_writes", &at) && !command_is(line, "fail_reads", &at)) {
        return -EINVAL;
    }
    for (i = at; i < n && line[i] >= '0' && line[i] <= '9' && value <= 1000000u; i++) {
        value = value * 10u + (uint32_t)(line[i] - '0');
    }
    if (i == at || i != n || value > 1000000u) {
        return -EINVAL;
    }
    switch (line[0]) {
    case 'l':
        rc = block_lag_set_delay(value);
        break;
    case 'h':
        rc = value > 1u ? -EINVAL : block_lag_hold((int)value);
        break;
    default:
        rc = block_lag_stats(&s);
        if (rc != 0) {
            break;
        }
        flags = spin_lock_irqsave(&ctl_lock);
        if (line[5] == 'w') {
            fail_writes = value;
            writes_counted = 0;
        } else {
            fail_reads = value;
        }
        spin_unlock_irqrestore(&ctl_lock, flags);
        break;
    }
    return rc != 0 ? rc : (int32_t)len;
}

static const struct debugfs_text_ops ctl_ops = {ctl_show, ctl_store};

void block_lag_ctl_init(void)
{
    char value[16];

    if (!kcmdline_value("rach2.blocklag", value, sizeof(value))) {
        return;
    }
    block_lag_set_fail(ctl_fail);
    if (debugfs_create_text("block/lag", 0600u, &ctl_ops, NULL) != 0) {
        klog(KLOG_WARN, "block", "lag: debugfs: control file not registered");
    }
}

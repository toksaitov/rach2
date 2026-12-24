/*
 * cpu.c: the CPU controller, which gives each group a share of the
 * processors by cpu.weight and caps its time in each period by cpu.max, as
 * Linux's kernel/sched/core.c and the bandwidth control of fair.c do.
 */

#include "controllers.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstd.h"
#include "../../rtc.h"
#include "../../timer.h"
#include "../autogroup.h"
#include "../cgroup/tree.h"
#include "../fair.h"
#include "../mutex.h"
#include "../process.h"
#include "../sched.h"
#include "../tgroup.h"
#include "../wait_queue.h"

/* cpu.weight's default and range, and the share of cpu.idle's groups,
 * Linux's WEIGHT_IDLEPRIO. */
#define CPU_WEIGHT_DFL  100u
#define CPU_WEIGHT_MAX  10000u
#define CPU_IDLE_SHARES 3ul

/* cpu.max's default period and the bounds Linux's tg_set_cfs_bandwidth
 * takes, in microseconds. */
#define CPU_PERIOD_DFL 100000u
#define CPU_PERIOD_MIN 1000u
#define CPU_PERIOD_MAX 1000000u
#define CPU_QUOTA_MIN  1000u

/*
 * A group's share and cap. `shares_mutex` covers the weight and the idleness,
 * which a reader takes a word at a time; `sched_lock` covers the cap and the
 * period's account, which the scheduler charges and a throttled thread reads.
 */
struct cpu_state {
    struct task_group *tg; /* the scheduler's group, NULL at the root */
    uint32_t weight;       /* cpu.weight, 1 to 10000 */
    uint32_t idle;         /* cpu.idle */
    uint64_t quota_ns;     /* cpu.max's time, CTL_MAX for none */
    uint32_t period_us;    /* cpu.max's period */
    uint64_t period_end;   /* the monotonic time the period ends, ns */
    uint64_t used;         /* the time run in the period, ns, with the debt
                            * of the earlier ones carried in */
    int throttled;         /* `used` has reached `quota_ns` */
    int ran;               /* the group was charged in this period */
    uint64_t throttled_at; /* the monotonic time `throttled` was set, ns */
    uint64_t throttled_ns; /* time throttled in the periods counted, ns */
    uint32_t nr_periods;   /* periods counted that the group ran in */
    uint32_t nr_throttled; /* of those, the ones it ran its quota in */
};

static const struct cgroup_controller cpu_controller;

/* The threads that wait out their group's period (`cpu_park`). */
static wait_queue_t throttle_wq;

/* Held to set a group's weight or idleness and the share the two give its
 * scheduler's group, as Linux's shares_mutex (kernel/sched/fair.c), so that the
 * share is that of the last of two writes. Taken before `css_set_lock`. */
static struct mutex shares_mutex;

/** A group's state. */
static struct cpu_state *cpu_of(const struct cgroup *group)
{
    return cgroup_state(group, &cpu_controller);
}

/** The scheduler's group of the threads in `group`: that of the nearest
 * group at or above it whose parent gives it the controller, or NULL at
 * the root. */
static struct task_group *cpu_tg(struct cgroup *group)
{
    while (cgroup_parent(group) && !cgroup_enabled(group, &cpu_controller)) {
        group = cgroup_parent(group);
    }
    return cpu_of(group)->tg;
}

/** Give each live thread whose group is at or below `top` the scheduler's
 * group its own cgroup now calls for, as after a change of the groups the
 * controller is enabled in. `css_set_lock` keeps a thread that ends from
 * leaving its group (`cpu_exit`) between the look at it and the move. */
static void cpu_resync(struct cgroup *top)
{
    struct process *p;
    struct task_group *tg;
    uint32_t flags = css_set_lock_take(), list = tasklist_read_lock();

    proc_for_each(p)
    {
        if (!cgroup_live(p) || !cgroup_contains(top, cgroup_member(p))) {
            continue;
        }
        tg = cpu_tg(cgroup_member(p));
        if (p->cgroup_task_group != tg) {
            tg_set_cgroup(p, tg);
        }
    }
    tasklist_read_unlock(list);
    css_set_lock_give(flags);
}

/** Give a group the default share and no cap, and the scheduler's group
 * of its own below the root. -ENOMEM without memory for it. */
static int cpu_online(struct cgroup *group, void *state)
{
    struct cpu_state *s = state;

    s->weight = CPU_WEIGHT_DFL;
    s->quota_ns = CTL_MAX;
    s->period_us = CPU_PERIOD_DFL;
    if (cgroup_parent(group)) {
        s->tg = tg_create();
        if (!s->tg) {
            return -ENOMEM;
        }
    }
    return 0;
}

/** Free the scheduler's group of a removed group, which no thread is in:
 * a thread leaves it when it moves or ends. */
static void cpu_offline(struct cgroup *group, void *state)
{
    struct cpu_state *s = state;

    (void)group;
    if (s->tg) {
        tg_free(s->tg);
        s->tg = NULL;
    }
}

/** Put a new thread in its group's scheduler's group before it first runs,
 * as Linux's sched_cgroup_fork. */
static void cpu_fork(struct cgroup *group, struct process *child)
{
    tg_set_cgroup(child, cpu_tg(group));
}

/** Take an ending thread out of its group, as `autogroup_exit` does, so
 * that the group's queues may go before the thread is reaped. */
static void cpu_exit(struct cgroup *group, struct process *thread)
{
    (void)group;
    tg_set_cgroup(thread, NULL);
}

/** Move the live threads of a migrated process to the new group's queues,
 * as Linux's cpu_cgroup_attach. */
static void cpu_attach(struct cgroup *from, struct cgroup *to, struct process *thread)
{
    struct task_group *tg = cpu_tg(to);
    struct process *t;

    (void)from;
    rcu_read_lock();
    tgroup_for_each(t, thread->tg)
    {
        if (cgroup_live(t)) {
            tg_set_cgroup(t, tg);
        }
    }
    rcu_read_unlock();
}

/** Count the period of `s` that ends at the monotonic time `end` in
 * cpu.stat's figures: a period the group ran in, one it ran its quota in,
 * and the time from its throttle to `end`, as Linux's period timer counts
 * nr_periods and nr_throttled and the unthrottle adds to throttled_time.
 * With `sched_lock` held. */
static void period_count(struct cpu_state *s, uint64_t end)
{
    if (s->ran) {
        s->nr_periods++;
    }
    if (s->throttled) {
        s->nr_throttled++;
        if (end > s->throttled_at) {
            s->throttled_ns += end - s->throttled_at;
        }
    }
    s->ran = 0;
}

/**
 * Start the period of `s` that holds the monotonic time `now` once `now`
 * has passed the end of the current one, the periods following each other
 * at the period's length, as Linux's period timer runs, with the time run
 * past the quotas of the periods that have ended carried in whole as a
 * debt, which each period's quota pays, so that a tick's overrun of a quota
 * shorter than the tick is paid back over as many periods as it takes, as
 * Linux's runtime_remaining stays below 0 until the refills cover it. A
 * period whose quota the debt takes whole is throttled from its start and
 * counts as a period the group ran in: each that has ended is counted
 * whole, and the one that holds `now` starts throttled. With `sched_lock`
 * held.
 */
static void period_roll(struct cpu_state *s, uint64_t now)
{
    uint64_t period = (uint64_t)s->period_us * 1000u, ended, whole, paid;

    if (now < s->period_end) {
        return;
    }
    period_count(s, s->period_end);
    ended = 1u + tick_div64(now - s->period_end, period, NULL);
    whole = tick_div64(s->used, s->quota_ns, NULL);
    /* The ended periods whose quotas the run and its debt took whole, of
     * which `period_count` counted the first. */
    paid = whole < ended ? whole : ended;
    if (paid > 1u) {
        s->nr_periods += (uint32_t)(paid - 1u);
        s->nr_throttled += (uint32_t)(paid - 1u);
        s->throttled_ns += (paid - 1u) * period;
    }
    s->period_end += ended * period;
    s->used = ended > whole ? 0 : s->used - ended * s->quota_ns;
    s->throttled = s->used >= s->quota_ns;
    if (s->throttled) {
        s->throttled_at = s->period_end - period;
        s->ran = 1;
    }
}

/** Charge `ns` of `thread`'s run time to its group and each above it that
 * has a cap, and send the thread to the park at its return to user mode
 * when one of them has run its quota, as Linux's account_cfs_rq_runtime
 * throttles the group. With `sched_lock` held. */
static void cpu_charge_time(struct cgroup *group, struct process *thread, uint64_t ns)
{
    struct cgroup *g;
    uint64_t now = 0;
    int throttle = 0;

    for (g = group; cgroup_parent(g); g = cgroup_parent(g)) {
        struct cpu_state *s = cpu_of(g);

        if (s->quota_ns == CTL_MAX || !cgroup_enabled(g, &cpu_controller)) {
            continue;
        }
        if (!now) {
            now = (uint64_t)rtc_monotonic_ns();
        }
        period_roll(s, now);
        s->used += ns;
        s->ran = 1;
        if (s->used >= s->quota_ns) {
            if (!s->throttled) {
                s->throttled = 1;
                s->throttled_at = now;
            }
            throttle = 1;
        }
    }
    if (throttle && !thread->cgroup_throttle) {
        thread->cgroup_throttle = 1;
        proc_work_set(thread, WORK_SIGNAL);
    }
}

/** The latest end of a period that a group at or above `group` has run its
 * quota in, or 0 when none has. With `sched_lock` held. */
static uint64_t throttle_end(struct cgroup *group)
{
    uint64_t now = (uint64_t)rtc_monotonic_ns(), end = 0;
    struct cgroup *g;

    for (g = group; cgroup_parent(g); g = cgroup_parent(g)) {
        struct cpu_state *s = cpu_of(g);

        if (s->quota_ns == CTL_MAX || !cgroup_enabled(g, &cpu_controller)) {
            continue;
        }
        period_roll(s, now);
        if (s->throttled && s->period_end > end) {
            end = s->period_end;
        }
    }
    return end;
}

/** The end of a throttled thread's wait: its tick, or a SIGKILL. */
static int throttle_over(void *arg)
{
    return tick_count() >= *(const uint64_t *)arg || signal_kill_pending();
}

/**
 * The park of a thread whose group ran its quota: wait to the end of the
 * period, and of each period after it whose quota the group's debt takes whole
 * (`period_roll`), then let the thread go back to user mode, which charges it
 * again. Returns 1 when it waited, 0 when the period had ended already. At the
 * thread's return to user mode, with no lock held: a reference keeps the group,
 * and those above it, while their accounts are read, since a write of
 * cgroup.procs may move the thread meanwhile.
 */
int cpu_park(void)
{
    struct process *self = current_proc;
    struct cgroup *group;
    uint64_t end, now, due;
    uint32_t irq;
    int waited = 0;

    if (!self->cgroup_throttle) {
        return 0;
    }
    for (;;) {
        group = cgroup_member_get(self);
        irq = sched_lock_take();
        end = throttle_end(group);
        self->cgroup_throttle = 0;
        sched_lock_give(irq);
        cgroup_put(group);
        now = (uint64_t)rtc_monotonic_ns();
        if (end <= now || signal_kill_pending()) {
            return waited;
        }
        due = tick_count() + tick_div64(end - now, TICK_NS, NULL) + 1u;
        self->wakeup_tick = due;
        (void)wq_wait_event_killable(&throttle_wq, throttle_over, &due, "throttle_cfs_rq");
        self->wakeup_tick = 0;
        waited = 1;
    }
}

/** cpu.weight. */
static int32_t weight_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                           uint64_t offset)
{
    struct ctl_text t;

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    ctl_num(&t, ((struct cpu_state *)state)->weight);
    ctl_put(&t, "\n");
    return (int32_t)t.used;
}

/** Set `*setting`, the weight or the idleness of `s`, the state of `group`, to
 * `v`, give the scheduler's group the share the two call for, as Linux's
 * sched_group_set_shares and sched_group_set_idle, and move the threads below
 * it to their groups. */
static void cpu_apply(struct cgroup *group, struct cpu_state *s, uint32_t *setting, uint32_t v)
{
    mutex_lock(&shares_mutex);
    *setting = v;
    if (s->tg) {
        tg_set_shares(s->tg, s->idle ? CPU_IDLE_SHARES : (s->weight * NICE_0_LOAD + 50u) / 100u);
    }
    mutex_unlock(&shares_mutex);
    cpu_resync(group);
}

/** Set cpu.weight, 1 to 10000, which scales nice 0's weight by a hundredth
 * each, as Linux's sched_weight_from_cgroup. The root has none. */
static int32_t weight_write(struct cgroup *group, void *state, const void *buf, uint32_t count)
{
    struct cpu_state *s = state;
    long long v;

    if (!cgroup_parent(group) || k_strtoll(buf, count, &v) || v < 1 || v > CPU_WEIGHT_MAX) {
        return -EINVAL;
    }
    cpu_apply(group, s, &s->weight, (uint32_t)v);
    return (int32_t)count;
}

/** The nice level whose weight is nearest `weight` in cpu.weight's units,
 * as Linux's cpu_weight_nice_read. */
static int weight_nice(uint32_t weight)
{
    unsigned long shares = (weight * NICE_0_LOAD + 50u) / 100u;
    int nice = 19, i;

    for (i = 0; i < 40; i++) {
        if (sched_prio_to_weight[i] <= shares) {
            nice = i - 20;
            if (i > 0 && sched_prio_to_weight[i - 1] - shares < shares - sched_prio_to_weight[i]) {
                nice = i - 21;
            }
            break;
        }
    }
    return nice;
}

/** cpu.weight.nice. */
static int32_t nice_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                         uint64_t offset)
{
    struct ctl_text t;
    int nice = weight_nice(((struct cpu_state *)state)->weight);

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    if (nice < 0) {
        ctl_put(&t, "-");
    }
    ctl_num(&t, (uint64_t)(nice < 0 ? -nice : nice));
    ctl_put(&t, "\n");
    return (int32_t)t.used;
}

/** Set cpu.weight.nice, -20 to 19, as the weight of that nice level, as
 * Linux's cpu_weight_nice_write. */
static int32_t nice_write(struct cgroup *group, void *state, const void *buf, uint32_t count)
{
    struct cpu_state *s = state;
    long long v;
    uint32_t w;

    if (!cgroup_parent(group) || k_strtoll(buf, count, &v) || v < -20 || v > 19) {
        return -EINVAL;
    }
    w = (uint32_t)((sched_prio_to_weight[v + 20] * 100u + NICE_0_LOAD / 2u) / NICE_0_LOAD);
    cpu_apply(group, s, &s->weight, w < 1u ? 1u : w);
    return (int32_t)count;
}

/** cpu.idle. */
static int32_t idle_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                         uint64_t offset)
{
    struct ctl_text t;

    (void)group;
    ctl_text_init(&t, buf, count, offset);
    ctl_num(&t, ((struct cpu_state *)state)->idle);
    ctl_put(&t, "\n");
    return (int32_t)t.used;
}

/** Set cpu.idle, 0 or 1: an idle group has the least share. */
static int32_t idle_write(struct cgroup *group, void *state, const void *buf, uint32_t count)
{
    struct cpu_state *s = state;
    long long v;

    if (!cgroup_parent(group) || k_strtoll(buf, count, &v) || v < 0 || v > 1) {
        return -EINVAL;
    }
    cpu_apply(group, s, &s->idle, (uint32_t)v);
    return (int32_t)count;
}

/** cpu.max: the quota in microseconds, or "max", and the period. */
static int32_t max_read(struct cgroup *group, void *state, void *buf, uint32_t count,
                        uint64_t offset)
{
    const struct cpu_state *s = state;
    struct ctl_text t;
    uint32_t period, irq = sched_lock_take();
    uint64_t quota = s->quota_ns;

    period = s->period_us;
    sched_lock_give(irq);
    (void)group;
    ctl_text_init(&t, buf, count, offset);
    if (quota == CTL_MAX) {
        ctl_put(&t, "max");
    } else {
        ctl_num(&t, tick_div64(quota, 1000u, NULL));
    }
    ctl_put(&t, " ");
    ctl_num(&t, period);
    ctl_put(&t, "\n");
    return (int32_t)t.used;
}

/** Split a cpu.max record into its words: the first ends at a space, a
 * newline or the end; the second, if any, ends at a newline or the end.
 * Returns the number of words, or -EINVAL for a malformed record. */
static int max_words(const char *s, uint32_t len, uint32_t *first, uint32_t *second_at,
                     uint32_t *second)
{
    uint32_t i = 0, j;

    if (len && s[len - 1] == '\n') {
        len--;
    }
    while (i < len && s[i] != ' ') {
        i++;
    }
    *first = i;
    if (i == len) {
        return i ? 1 : -EINVAL;
    }
    for (j = i + 1; j < len && s[j] != ' '; j++) {
    }
    if (j != len || j == i + 1 || i == 0) {
        return -EINVAL;
    }
    *second_at = i + 1;
    *second = len - i - 1;
    return 2;
}

/** Set cpu.max, "QUOTA [PERIOD]" in microseconds or "max [PERIOD]", with
 * a period of 1 ms to 1 s and a quota of at least 1 ms, as Linux's
 * cpu_max_write and tg_set_cfs_bandwidth take them; a period left out
 * stays as it was. The next charge judges the group by the new values. */
static int32_t max_write(struct cgroup *group, void *state, const void *buf, uint32_t count)
{
    struct cpu_state *s = state;
    const char *text = buf;
    uint32_t first = 0, at = 0, second = 0, irq;
    uint64_t quota, period = s->period_us;
    int words = max_words(text, count, &first, &at, &second);

    if (!cgroup_parent(group) || words < 0 || ctl_parse_max(text, first, &quota)) {
        return -EINVAL;
    }
    if (words == 2 && (ctl_parse_max(text + at, second, &period) || period == CTL_MAX)) {
        return -EINVAL;
    }
    if (period < CPU_PERIOD_MIN || period > CPU_PERIOD_MAX ||
        (quota != CTL_MAX && quota < CPU_QUOTA_MIN)) {
        return -EINVAL;
    }
    if (quota != CTL_MAX && quota > (CTL_MAX >> 10) / 1000u) {
        return -EINVAL;
    }
    irq = sched_lock_take();
    period_count(s, (uint64_t)rtc_monotonic_ns());
    s->quota_ns = quota == CTL_MAX ? CTL_MAX : quota * 1000u;
    s->period_us = (uint32_t)period;
    s->period_end = 0;
    s->used = 0;
    s->throttled = 0;
    sched_lock_give(irq);
    cpu_resync(group);
    return (int32_t)count;
}

static const struct cgroup_file cpu_files[] = {
    {"cpu.idle", 0644, idle_read, idle_write},
    {"cpu.max", 0644, max_read, max_write},
    {"cpu.weight", 0644, weight_read, weight_write},
    {"cpu.weight.nice", 0644, nice_read, nice_write},
};

static const struct cgroup_controller cpu_controller = {"cpu",
                                                        cpu_files,
                                                        sizeof(cpu_files) / sizeof(cpu_files[0]),
                                                        sizeof(struct cpu_state),
                                                        cpu_online,
                                                        cpu_offline,
                                                        NULL,
                                                        NULL,
                                                        cpu_fork,
                                                        cpu_exit,
                                                        NULL,
                                                        cpu_attach,
                                                        cpu_charge_time,
                                                        NULL};

int cpu_bandwidth_stat(struct cgroup *group, uint32_t *periods, uint32_t *throttled,
                       uint64_t *throttled_usec)
{
    struct cpu_state *s;
    uint64_t now, ns;
    uint32_t irq;

    if (!cgroup_enabled(group, &cpu_controller)) {
        return -1;
    }
    s = cpu_of(group);
    irq = sched_lock_take();
    now = (uint64_t)rtc_monotonic_ns();
    if (s->quota_ns != CTL_MAX) {
        period_roll(s, now);
    }
    ns = s->throttled_ns + (s->throttled && now > s->throttled_at ? now - s->throttled_at : 0);
    *periods = s->nr_periods;
    *throttled = s->nr_throttled;
    sched_lock_give(irq);
    *throttled_usec = tick_div64(ns, 1000u, NULL);
    return 0;
}

int cpu_register(void)
{
    wait_queue_init_named(&throttle_wq, "throttle_wq");
    mutex_init(&shares_mutex, "shares_mutex");
    return cgroup_register(&cpu_controller);
}

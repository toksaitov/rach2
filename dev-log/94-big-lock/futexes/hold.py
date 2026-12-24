# hold.py: turn the tree's sources into a test kernel with a hold at each race
# of the futexes with priority inheritance, for races.c. futex(2) takes two
# operations more: 100 arms the race whose letter is `val`, for a hold of `val2`
# microseconds that happens once, and with the letter's capital takes the race's
# protection away too; 101 says whether the hold runs. Never committed.
def sub(path, pairs):
    s = open(path).read()
    for a, b in pairs:
        assert s.count(a) == 1, (path, s.count(a), a[:80])
        s = s.replace(a, b)
    open(path, 'w').write(s)


sub('rach2/sys/proc/pi_mutex.h', [('#endif /* _PI_MUTEX_H_ */', '''/** Hold here once when the race `c` is armed. */
void race_hold(int c);
/** Whether the protection of the race `c` is taken away. */
int race_off(int c);

#endif /* _PI_MUTEX_H_ */''')])

sub('rach2/sys/proc/pi_mutex.c', [
    ('#include "../lib/kerrno.h"\n', '#include "../lib/kerrno.h"\n#include "../klog.h"\n'),
    # h: a donation is chosen and given in one hold of the owner's lock
    ('''    sched_set_inherited(task, w ? w->gift.prio : 0);
''', '''    unsigned int prio = w ? w->gift.prio : 0;

    if (race_off('h')) {
        spin_unlock(&task->pi_lock);
        race_hold('h');
        spin_lock(&task->pi_lock);
    } else {
        race_hold('h');
    }
    sched_set_inherited(task, prio);
'''),
    # i: a step of the walk goes on only while its thread waits for the mutex
    ('''        for (;;) {
            flags = spin_lock_irqsave(&task->pi_lock);
            wait = task->pi_blocked;
''', '''        race_hold('i');
        for (;;) {
            flags = spin_lock_irqsave(&task->pi_lock);
            wait = task->pi_blocked;
            if (race_off('i') && (!wait || wait->mutex != next)) {
                klog(3, "race", "i: the walk would go on with a mutex that its thread left");
            }
'''),
    # l: a circle is looked for after the wait is filed
    ('''    int rc = 0;

    if (!owner || owner == task) {
''', '''    int rc = 0, looked = race_off('l'), circle = 0;

    if (looked && owner) {
        spin_lock(&owner->pi_lock);
        circle = task_waits_for(owner) != NULL;
        spin_unlock(&owner->pi_lock);
    }
    race_hold('l');
    if (!owner || owner == task) {
'''),
    ('''    rc = 0;
    if (next) {
        rc = pi_chain(owner, next, m, w, task);
''' if False else '''        rc = pi_chain(owner, next, m, w, task);
''', '''        rc = pi_chain(owner, next, m, looked && !circle ? NULL : w, task);
'''),
    # g: the priority is read and the wait made known in one hold
    ('''    w->node.prio = sched_priority(task);
    node_add(&m->waiters, &w->node);
''', '''    w->node.prio = sched_priority(task);
    if (race_off('g')) {
        spin_unlock(&task->pi_lock);
        race_hold('g');
        spin_lock(&task->pi_lock);
    } else {
        race_hold('g');
    }
    node_add(&m->waiters, &w->node);
'''),
])

sub('rach2/sys/proc/futex.c', [
    ('#include "../timer.h"\n', '#include "../timer.h"\n#include "../udelay.h"\n'),
    ('''/* PI state exists''' if False else '''/** Drop a waiter's reference to `pi`, or none for NULL.''', '''static volatile unsigned int race_armed, race_without, race_runs, race_us;

void race_hold(int c)
{
    if (race_armed == (unsigned int)c && ref_cmpxchg(&race_armed, (unsigned int)c, 0) == (unsigned int)c) {
        race_runs = 1;
        k_udelay(race_us);
        race_runs = 0;
    }
}

int race_off(int c)
{
    return race_without == (unsigned int)c;
}

/** Drop a waiter's reference to `pi`, or none for NULL.'''),
    # k: an owner's end takes no reference to a state whose last one has gone
    ('''    flags = spin_lock_irqsave(&pi->mutex.wait_lock);
    (void)pi_mutex_pass(&pi->mutex);
''', '''    race_hold('k');
    flags = spin_lock_irqsave(&pi->mutex.wait_lock);
    (void)pi_mutex_pass(&pi->mutex);
'''),
    ('''        live = pi && ref_get_live(&pi->refs);
''', '''        live = pi && (race_off('k') ? (ref_get(&pi->refs), 1) : ref_get_live(&pi->refs));
'''),
    # c: the word is read again when a state is found
    ('''    if (rc == 0 && now != word) {
        rc = -EAGAIN;
''', '''    if (rc == 0 && now != word && !race_off('c')) {
        rc = -EAGAIN;
'''),
    ('''        return pi_attach_state(l, word, filed->pi);
''', '''        race_hold('c');
        return pi_attach_state(l, word, filed->pi);
'''),
    # b: the word is read again when its owner has gone
    ('''    return now != word ? -EAGAIN : -ESRCH;
''', '''    return now != word && !race_off('b') ? -EAGAIN : -ESRCH;
'''),
    ('''        return pi_attach_owner(l, value);
''', '''        race_hold('b');
        return pi_attach_owner(l, value);
'''),
    # a: the owner is asked for its end and given the state in one hold
    ('''    } else {
        pi_new(l, p);
    }
''', '''    } else {
        if (race_off('a')) {
            spin_unlock(&p->pi_lock);
            race_hold('a');
            spin_lock(&p->pi_lock);
        } else {
            race_hold('a');
        }
        pi_new(l, p);
    }
'''),
    # f: a mutex that came with the deadline is the waiter's
    ('''    if (!pi_mutex_leave(&q->pi->mutex, &q->pw->w)) {
''', '''    race_hold('f');
    if (!pi_mutex_leave(&q->pi->mutex, &q->pw->w) && !race_off('f')) {
'''),
    # e: an unlock takes a waiter that has given up off the bucket
    ('''    (void)futex_unqueue_q(q);
    pi_put(pi);
''', '''    race_hold('e');
    (void)futex_unqueue_q(q);
    pi_put(pi);
'''),
    ('''        futex_unlink(filed);
        filed->hb = NULL;
    }
    rc = cmpxchg''', '''        if (race_off('e')) {
            break;
        }
        futex_unlink(filed);
        filed->hb = NULL;
    }
    rc = cmpxchg'''),
    # d: a taker has the mutex's lock before it lets the bucket's go
    ('''    spin_lock(&m->wait_lock);
    spin_unlock(&hb->lock); /* it has no wakes to make */
''', '''    if (race_off('d')) {
        spin_unlock(&hb->lock);
        race_hold('d');
        spin_lock(&m->wait_lock);
    } else {
        spin_lock(&m->wait_lock);
        race_hold('d');
        spin_unlock(&hb->lock);
    }
'''),
    # j: a waiter whose sleep ended looks at its move under the bucket's lock
    ('''    int moved;

    for (;;) {
''', '''    int moved;

    if (race_off('j') && !q->pi) {
        return 0;
    }
    for (;;) {
'''),
    ('''    ref_get(&pi->refs);
    q->pi = pi;
''', '''    race_hold('j');
    ref_get(&pi->refs);
    q->pi = pi;
'''),
    ('''    if (!current_proc) {
        return -ESRCH;
    }
    if ((op & FUTEX_CLOCK_REALTIME) &&''', '''    if (cmd == 100) {
        race_us = (uint32_t)SC_ARG(params, 3);
        race_without = val < 'a' ? val + 32u : 0;
        race_armed = val | 32u;
        return 0;
    }
    if (cmd == 101) {
        return (long)race_runs;
    }
    if (!current_proc) {
        return -ESRCH;
    }
    if ((op & FUTEX_CLOCK_REALTIME) &&'''),
])

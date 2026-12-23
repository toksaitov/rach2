# hold.py: run at the top of the tree, has the kernel wait 200 us, one pass in
# four, at the places where the clock's setting and a timer's start, end and
# cancelling let a lock go or have let it go. For a test kernel, in no commit.
def sub(f,a,b,n=1):
    s=open(f).read(); assert s.count(a)==n,(f,a[:70],s.count(a)); open(f,'w').write(s.replace(a,b))
sub('rach2/sys/timer.h','#endif /* _TIMER_H_ */','''#include "arch/arch.h"
extern volatile uint32_t hold_count[16];
static __inline__ void hold_open(int site)
{
    uint64_t t0;
    uint32_t n = ++hold_count[site];

    if (((n * 2654435761u) >> 30) != 0) {
        return;
    }
    t0 = arch_cycles();
    while (arch_cycles() - t0 < 800000u) {
    }
}
#endif /* _TIMER_H_ */''')
c='rach2/sys/clock.c'
sub(c,'''    rc = rtc_step_locked(msec, mnsec, seconds, nanoseconds, 1);
    spin_unlock_irqrestore(&rtc_realtime_lock, flags);
    timerfd_clock_was_set();
''','''    rc = rtc_step_locked(msec, mnsec, seconds, nanoseconds, 1);
    spin_unlock_irqrestore(&rtc_realtime_lock, flags);
    hold_open(1);
    timerfd_clock_was_set();
    hold_open(2);
''')
t='rach2/sys/io/timerfd.c'
sub(t,'''    int64_t clock;

    spin_lock(&timer_lock);
    if (t->started && clock_ns''','''    int64_t clock;

    hold_open(3);
    spin_lock(&timer_lock);
    if (t->started && clock_ns''')
sub(t,'''        rc = clock_ns(base, &clock);
    }
    if (rc != 0) {''','''        rc = clock_ns(base, &clock);
        hold_open(9);
    }
    if (rc != 0) {''')
sub(t,'''    if (on_real && clock_ns(CLOCK_REALTIME, &clock) == 0) {
''','''    if (on_real && clock_ns(CLOCK_REALTIME, &clock) == 0) {
        hold_open(10);
''')
sub(t,'''    (void)hrtimer_cancel(&t->hr);
    kfree(t);''','''    hold_open(13);
    (void)hrtimer_cancel(&t->hr);
    kfree(t);''')
h='rach2/sys/hrtimer.c'
sub(h,'''        spin_unlock(&base->lock);
        fn(timer);
        ran = 1;
''','''        spin_unlock(&base->lock);
        hold_open(4);
        fn(timer);
        hold_open(5);
        ran = 1;
''')
sub(h,'''    spin_unlock(&base->lock);
    timer_queue_at(soft, next);
''','''    spin_unlock(&base->lock);
    hold_open(6);
    timer_queue_at(soft, next);
''')
sub(h,'''        spin_unlock(&base->lock);
        spin_lock(&here->lock);
''','''        spin_unlock(&base->lock);
        hold_open(7);
        spin_lock(&here->lock);
''')
sub(h,'''    if (first && base == here && !here->pass) {
''','''    hold_open(8);
    if (first && base == here && !here->pass) {
''')
sub(h,'int hrtimer_try_to_cancel(','volatile uint32_t hold_count[16];\n\nint hrtimer_try_to_cancel(')
p='rach2/sys/proc/process.c'
sub(p,'''offsetof(process_t, sleep_timer));
    uint32_t flags = sched_lock_take();
    int kick = sleep_wake(p);
''','''offsetof(process_t, sleep_timer));
    uint32_t flags;
    int kick;

    hold_open(11);
    flags = sched_lock_take();
    kick = sleep_wake(p);
''')
sub(p,'''    steps_seen = steps;
''','''    steps_seen = steps;
    hold_open(12);
''')

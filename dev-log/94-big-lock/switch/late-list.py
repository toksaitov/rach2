# late-list.py: in the tree of the current directory, a test kernel that waits
# 2 ms between a list's claim of a thread and its wake where the program is
# named "init" or "late-list", counts what each late wake finds, and checks the
# running count of the threads that can run against the sum at every switch.
# Never committed.
p = 'rach2/sys/proc/sched.c'
s = open(p).read()
def sub(a, b):
    global s
    assert s.count(a) == 1, (s.count(a), a[:80])
    s = s.replace(a, b)
sub('void sched_wake_list(const struct wake_list *l)\n{\n', '''void k_udelay(uint32_t us);
static unsigned int late_found[8], sums_off, sums_ok;
void sched_wake_list(const struct wake_list *l)
{
''')
sub('        p->wake_next = NULL;\n        kick = sched_wake_blocked(p);\n', '''        if (l->first != NULL && current_proc && current_proc->pid != 0) {
            k_udelay(2000);
        }
        late_found[p->state & 7]++;
        if (p->state == PROC_BLOCKED && p->wchan && p->wchan[0] != 'f') {
            late_found[7]++;
        }
        p->wake_next = NULL;
        kick = sched_wake_blocked(p);
''')
sub('    bkl_trace_sched(BKL_TRACE_SELECT, next->pid, old->pid);\n', '''    {
        unsigned int c, sum = 0;
        for (c = 0; c < NR_CPUS; c++) {
            sum += run_queues[c].count + sched_fair_runnable((int)c);
        }
        if (sum != fair_nr_runnable + ready_queued) { sums_off++; } else { sums_ok++; }
        if ((sums_ok + sums_off) % 500 == 0) {
            klog(KLOG_WARN, "late", "found: state 0..6: %u %u %u %u %u %u %u; blocked elsewhere %u; sums right %u wrong %u rt %u",
                 late_found[0], late_found[1], late_found[2], late_found[3], late_found[4], late_found[5], late_found[6], late_found[7], sums_ok, sums_off, rt_running);
        }
    }
    bkl_trace_sched(BKL_TRACE_SELECT, next->pid, old->pid);
''')
open(p, 'w').write(s)

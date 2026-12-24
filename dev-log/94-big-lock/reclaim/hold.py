# hold.py TREE: holds in the windows of reclaim, of the choice of a victim and
# of the calls on memory that left the big lock. A prctl of 0x52414346 with 1,
# OFF, SPOT arms the caller: its first visit of SPOT waits until one with 3, or
# 1.2e9 cycles; one with 2 says 1 while it waits, 2 once let go, 3 once timed
# out. The other commands are `race_ctl`'s. OFF undoes a protection for each
# bit, and the holds have the bits' order: 1 the one hold in which a victim's
# word and its place on the list change, 2 the look at the count of victims once
# the choice is had, 4 the choice's mutex, 8 the wait of a shrinker's unregister
# for the walks that call it, 16 the one step that counts a batch whose flush
# waits, 32 the look for such a flush after an unmap's walk, 64 the lock of
# reclaim's 64-bit counts, 128 the lock of the page lists as a scan takes a
# page, 256 the child's space in its record before a fork lets the parent's
# lock go, 512 the one step that numbers a walk of the spaces, 1024 the lock of
# the rows of /proc/swaps, 2048 the lock of a file's memory policies, 4096 the
# one hold in which an area stops taking pages and the lists are told. Test only.
import sys
t = sys.argv[1] + '/rach2/sys/'


def edit(f, start, pairs):
    """Replace in the function of `f` that begins with `start`."""
    s = open(t + f).read()
    assert s.count(start) == 1, (f, start, s.count(start))
    i = s.index(start)
    j = s.index('\n}\n', i) + 1
    b = s[i:j]
    for a, c in pairs:
        assert b.count(a) == 1, (f, start, b.count(a), a[:80])
        b = b.replace(a, c)
    open(t + f, 'w').write(s[:i] + b + s[j:])


def append(f, text):
    s = open(t + f).read()
    open(t + f, 'w').write(s + text)


s = open(t + 'proc/process.h').read()
i = s.rindex('#endif')
open(t + 'proc/process.h', 'w').write(s[:i] + '''extern volatile unsigned int race_off;
void race_spot(int spot);
long race_ctl(long cmd, long a, long b);
long race_oom(long cmd);
long race_late(long cmd, long a);
long race_list(long cmd, long a);
long race_row(void);

''' + s[i:])
append('proc/process.c', '''
volatile unsigned int race_off;
static volatile int race_at, race_pid, race_state, race_go;

static uint64_t race_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void race_spot(int spot)
{
    uint64_t t0;

    if (race_at != spot || !current_proc || (int)current_proc->pid != race_pid) {
        return;
    }
    race_at = 0;
    t0 = race_tsc();
    race_state = 1;
    while (!race_go && race_tsc() - t0 < 1200000000u) {
        if (spot == 4) {
            schedule(); /* a shrinker may sleep in its call */
        } else {
            __asm__ volatile("pause");
        }
    }
    race_state = race_go ? 2 : 3;
}

long race_ctl(long cmd, long a, long b)
{
    if (cmd == 1) {
        race_off = (unsigned int)a;
        race_go = 0;
        race_state = 0;
        race_pid = (int)current_proc->pid;
        race_at = (int)b;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd >= 10 && cmd < 20) {
        return race_oom(cmd);
    } else if (cmd >= 20 && cmd < 30) {
        return race_late(cmd, a);
    } else if (cmd >= 30 && cmd < 40) {
        return race_list(cmd, a);
    } else if (cmd == 40) {
        return race_row();
    }
    return race_state;
}
''')
edit('syscall_proc.c', '\nlong sys_prctl(isr_params_t *params)\n', [
    ('    long rc;\n', '''    long rc;

    if (SC_ARG(params, 0) == 0x52414346u) {
        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3));
    }
''')])

# 1: a victim's word is written, its place on the list is not
edit('mm/pressure.c', '\nstatic void oom_kill(const struct oom_choice *c, int reason)\n', [
    ('    flags = spin_lock_irqsave(&oom_spaces_lock);\n',
     '    flags = 0;\n    if (!(race_off & 1u)) {\n        flags = spin_lock_irqsave(&oom_spaces_lock);\n    }\n'),
    ('        mm_hold(mm);\n',
     '        race_spot(1);\n        if (race_off & 1u) {\n            flags = spin_lock_irqsave(&oom_spaces_lock);\n        }\n        mm_hold(mm);\n'),
    ('        oom_spaces = mm;\n    }\n    spin_unlock_irqrestore(&oom_spaces_lock, flags);\n',
     '        oom_spaces = mm;\n        if (race_off & 1u) {\n            spin_unlock_irqrestore(&oom_spaces_lock, flags);\n        }\n    }\n    if (!(race_off & 1u)) {\n        spin_unlock_irqrestore(&oom_spaces_lock, flags);\n    }\n')])
# 2: no victim is dying, and the choice is not had yet; 4 leaves the mutex out
edit('mm/pressure.c', '\nint mem_oom_begin(int (*member)(int group, const void *arg), const void *arg)\n', [
    ('    if (oom_dying_in(member, arg) || !mutex_trylock(&oom_lock)) {\n        return 0;\n    }\n',
     '    if (oom_dying_in(member, arg)) {\n        return 0;\n    }\n    race_spot(2);\n    if (race_off & 4u) {\n        return 1;\n    }\n    if (!mutex_trylock(&oom_lock)) {\n        return 0;\n    }\n'),
    ('    if (oom_chosen != chosen) {', '    if (!(race_off & 2u) && oom_chosen != chosen) {')])
edit('mm/pressure.c', '\nvoid mem_oom_end(void)\n', [
    ('    mutex_unlock(&oom_lock);\n', '    if (!(race_off & 4u)) {\n        mutex_unlock(&oom_lock);\n    }\n')])
# 3: a victim is chosen and not ended yet
edit('mm/pressure.c', '\nint mem_oom_kill_in(int reason,', [
    ('    lockdep_assert_held(&oom_lock);\n', '    if (!(race_off & 4u)) {\n        lockdep_assert_held(&oom_lock);\n    }\n'),
    ('    oom_kill(&c, reason);\n', '    race_spot(3);\n    oom_kill(&c, reason);\n')])
# 4: in a shrinker's call (`race_scan`)
edit('mm/pressure.c', '\nvoid mem_shrinker_unregister(struct mem_shrinker *s)\n', [
    ('    (void)wq_wait_event_nointr(&shrinkers_wq, shrinker_idle, s);\n',
     '    if (!(race_off & 8u)) {\n        (void)wq_wait_event_nointr(&shrinkers_wq, shrinker_idle, s);\n    }\n')])
# 5: the count of batches read and not written; one step has no such window
edit('mm/paging.c', '\nstatic void take_late(struct mm *mm, pte_t old, int emptied)\n', [
    ('        ref_get(&late_batches);\n',
     '''        if (race_off & 16u) {
            unsigned int n = late_batches;

            race_spot(5);
            late_batches = n + 1u;
        } else {
            race_spot(5);
            ref_get(&late_batches);
        }
''')])
# 6: an unmap under the lock to read, before its walk
edit('mm/paging.c', '\nvoid unmap_user_range_as(struct mm *mm, uintptr_t start, uintptr_t end, const struct vma *like)\n', [
    ('        zap_mark(&z, most);\n        batch_late(&z.b, mm);\n',
     '''        if (race_off & 32u) {
            batch_late(&z.b, mm);
        }
        race_spot(6);
        zap_mark(&z, most);
        if (!(race_off & 32u)) {
            batch_late(&z.b, mm);
        }
''')])
# 7: a 64-bit count read and not written
s = open(t + 'mm/pressure.c').read()
i = s.index('/** Add 1 to `*n`, one of the counts under `counts_lock`. */')
j = s.index('\n}\n', i)
b = s[i:j]
for a, c in [('    uint32_t flags = spin_lock_irqsave(&counts_lock);\n',
              '    uint32_t flags = 0;\n    uint64_t was;\n\n    if (!(race_off & 64u)) {\n        flags = spin_lock_irqsave(&counts_lock);\n    }\n'),
             ('    ++*n;\n    spin_unlock_irqrestore(&counts_lock, flags);',
              '    was = *n;\n    race_spot(7);\n    *n = was + 1u;\n    if (!(race_off & 64u)) {\n        spin_unlock_irqrestore(&counts_lock, flags);\n    }')]:
    assert b.count(a) == 1, a
    b = b.replace(a, c)
open(t + 'mm/pressure.c', 'w').write(s[:i] + b + s[j:])
# 8: the last page of a list seen and not taken off
edit('mm/lru.c', '\nstatic uint32_t take_tail(int l, int *referenced)\n', [
    ('    uint32_t flags = spin_lock_irqsave(&lru_lock);\n    uint32_t f = _lists[l].tail, s;\n\n',
     '    uint32_t flags = 0, f, s;\n\n    if (!(race_off & 128u)) {\n        flags = spin_lock_irqsave(&lru_lock);\n    }\n    f = _lists[l].tail;\n    race_spot(8);\n'),
    ('    spin_unlock_irqrestore(&lru_lock, flags);\n',
     '    if (!(race_off & 128u)) {\n        spin_unlock_irqrestore(&lru_lock, flags);\n    }\n')])
# 9: a fork's copy is made, and its space not yet or just in the child's record
edit('syscall_proc.c', '\nstatic int fork_mm(process_t *child, struct mm *mm, uint32_t flags)\n', [
    ('    if (!failed) {\n        (void)proc_set_mm(child, copy);\n    }\n    mmap_unlock(mm);\n',
     '''    if (!failed && !(race_off & 256u)) {
        (void)proc_set_mm(child, copy);
        race_spot(9);
    }
    mmap_unlock(mm);
    if (!failed && (race_off & 256u)) {
        race_spot(9);
        (void)proc_set_mm(child, copy);
    }
''')])
# 10: the last walk's number read and the next one not written
edit('mm/paging.c', '\nstatic uint32_t walk_number(volatile unsigned int *last)\n', [
    ('        was = *last;\n',
     '        was = *last;\n        race_spot(10);\n        if (race_off & 512u) {\n            *last = SPACE_MARK_NEXT(was);\n            break;\n        }\n')])
# 11: a row's slot seen in use and its path not copied
edit('mm/swapfile.c', '\nint swap_area_row(int i, struct swap_row *row)\n', [
    ('    flags = spin_lock_irqsave(&_rows_lock);\n    used = _files[i].used;\n    if (used) {\n',
     '    flags = 0;\n    if (!(race_off & 1024u)) {\n        flags = spin_lock_irqsave(&_rows_lock);\n    }\n    used = _files[i].used;\n    if (used) {\n        race_spot(11);\n'),
    ('    spin_unlock_irqrestore(&_rows_lock, flags);\n',
     '    if (!(race_off & 1024u)) {\n        spin_unlock_irqrestore(&_rows_lock, flags);\n    }\n')])
# 12: a policy's record has its place in the file's list and is not in it
edit('mm/mempolicy.c', '\nstatic void shared_set(struct shmem *sh,', [
    ('    uint32_t flags = spin_lock_irqsave(&sh->policy_lock);\n    struct shmem_policy **link = &sh->policies;\n\n',
     '    uint32_t flags = 0;\n    struct shmem_policy **link = &sh->policies;\n\n    if (!(race_off & 2048u)) {\n        flags = spin_lock_irqsave(&sh->policy_lock);\n    }\n'),
    ('        n->next = *link;\n        *link = n;\n', '        n->next = *link;\n        race_spot(12);\n        *link = n;\n'),
    ('    spin_unlock_irqrestore(&sh->policy_lock, flags);\n',
     '    if (!(race_off & 2048u)) {\n        spin_unlock_irqrestore(&sh->policy_lock, flags);\n    }\n')])
# 13: an area takes no more pages, and the lists are not told
edit('mm/swap.c', '\nstatic void area_write(int index, int write)\n', [
    ('    lru_set_anon_reclaim(_active ? swap_reclaim : NULL);\n    spin_unlock_irqrestore(&swap_lock, flags);\n',
     '''    if (race_off & 4096u) {
        int (*was)(uintptr_t phys, int *freed) = _active ? swap_reclaim : NULL;

        spin_unlock_irqrestore(&swap_lock, flags);
        race_spot(13);
        lru_set_anon_reclaim(was);
    } else {
        race_spot(13);
        lru_set_anon_reclaim(_active ? swap_reclaim : NULL);
        spin_unlock_irqrestore(&swap_lock, flags);
    }
''')])

append('mm/pressure.c', '''
static volatile int race_in;
static uint64_t race_n;

/* The scan of a shrinker that frees nothing and says when it is in a call. */
static uint32_t race_scan(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    (void)s;
    (void)sc;
    race_in = 1;
    race_spot(4);
    race_in = 0;
    return 0;
}

static struct mem_shrinker race_shrinker = MEM_SHRINKER_INIT("race", NULL, race_scan, NULL);

/* 10 chooses and ends a victim as a fault that found no memory does; 11 counts
 * the spaces on the list of victims whose pages are back; 12 the victims since
 * boot; 13 registers a shrinker, 14 walks the shrinkers and calls that one, 15
 * unregisters it and says whether its call goes on; 16 adds 1 to a count of 64
 * bits and 17 reads it. */
long race_oom(long cmd)
{
    struct mem_shrink_control sc;
    struct mem_shrinker *s;
    struct mm *mm;
    uint32_t flags;
    long n = 0;

    if (cmd == 10) {
        if (!mem_oom_begin(NULL, NULL)) {
            return 0;
        }
        n = mem_oom_kill_in(OOM_NO_PROGRESS, NULL, NULL, NULL);
        mem_oom_end();
    } else if (cmd == 11) {
        flags = spin_lock_irqsave(&oom_spaces_lock);
        for (mm = oom_spaces; mm; mm = mm->oom_next) {
            n += mm->oom_victim == MM_OOM_ENDED;
        }
        spin_unlock_irqrestore(&oom_spaces_lock, flags);
    } else if (cmd == 12) {
        n = (long)oom_kills;
    } else if (cmd == 13) {
        mem_shrinker_register(&race_shrinker);
    } else if (cmd == 14) {
        k_memset(&sc, 0, sizeof(sc));
        for (s = shrinker_first(); s; s = shrinker_next(s)) {
            if (s == &race_shrinker) {
                (void)s->scan(s, &sc);
            }
        }
    } else if (cmd == 15) {
        mem_shrinker_unregister(&race_shrinker);
        n = race_in;
    } else if (cmd == 16) {
        count_one(&race_n);
    } else if (cmd == 17) {
        n = (long)race_n;
    }
    return n;
}
''')
append('mm/paging.c', '''
static struct unmap_batch race_batch[2];
static struct mm *race_mm;

/* 20 takes a present entry of the space `race_mm`, or the caller's, as reclaim
 * takes one, and leaves its flush to the batch `a`; 21 ends that batch; 22 says
 * how many batches have a flush to make; 23 unmaps the page at `a` of the
 * caller's space with its regions' lock held to read, and says whether a flush
 * for a take was still due when the unmap answered. */
long race_late(long cmd, long a)
{
    struct mm *mm = race_mm ? race_mm : current_proc->mm;
    uint32_t lock;
    long due;

    if (cmd == 20) {
        current_proc->unmap_batch = &race_batch[a];
        lock = mm_ptl_lock(mm);
        take_late(mm, PTE_P, 0);
        mm_ptl_unlock(mm, lock);
        current_proc->unmap_batch = NULL;
    } else if (cmd == 21) {
        unmap_batch_flushed(&race_batch[a]);
    } else if (cmd == 23) {
        mm = current_proc->mm;
        race_mm = mm;
        mmap_read_lock(mm);
        unmap_user_range_as(mm, (uintptr_t)a, (uintptr_t)a + PAGE_SIZE, NULL);
        due = mm->late != mm->late_flushed;
        mmap_unlock(mm);
        race_mm = NULL;
        return due;
    }
    return (long)late_batches;
}
''')
append('mm/swapfile.c', '''
/* 40 copies the rows of /proc/swaps and counts those with no name. */
long race_row(void)
{
    struct swap_row row;
    long n = 0;
    int i;

    for (i = 0; i < SWAP_AREAS; i++) {
        n += swap_area_row(i, &row) && row.path[0] == 0;
    }
    return n;
}
''')
append('mm/lru.c', '''
/* 30 takes the last page of the inactive or else the active list of anonymous
 * pages, as a scan does, and says its frame; 31 puts the frame `a` back; 32 says
 * whether the scans of these lists are on. */
long race_list(long cmd, long a)
{
    int referenced = 0;

    if (cmd == 30) {
        lru_drain();
        return (long)take_tail(_lists[LRU_INACTIVE_ANON].count ? LRU_INACTIVE_ANON : LRU_ACTIVE_ANON,
                               &referenced);
    }
    if (cmd == 32) {
        return _anon_reclaim != NULL;
    }
    put_back((uint32_t)a, TO_INACTIVE, 0);
    return 0;
}
''')

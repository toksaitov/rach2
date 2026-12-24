# hold.py TREE: holds in the windows of the lists for each processor. A prctl of
# 0x52414346 with 1, OFF, SPOT, NTH arms the caller: its NTH visit of SPOT waits
# until one with 3, or 1.2e9 cycles; one with 2 says 1 while it waits, 2 once
# let go, 3 once timed out. 4 empties the lists of free frames, 5 the batches of
# the page lists, 6 and 7 take the last frame (`race_last`), 8 counts the frames
# that the page lists have wrong, and 9 says whether the page at OFF is on one.
# OFF undoes a protection for each bit: 1 the lock of a list of free frames,
# 2 the one step that claims a frame of a batch, 4 the look at its state, 8 the
# drain before an allocation is refused, 16 the look at the pool after a drain
# that gave nothing, 32 the second look at a page's mappings as it leaves its
# list. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def sub(f,pairs):
    s=open(t+f).read()
    for a,b in pairs:
        assert s.count(a)==1,(f,s.count(a),a[:80])
        s=s.replace(a,b)
    open(t+f,'w').write(s)
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c in pairs:
        assert b.count(a)==1,(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'''extern volatile unsigned int race_off;
void race_spot(int spot);
long race_ctl(long cmd, long off, long spot, long nth);
long race_last(int beside);
long race_lists_wrong(void);
long race_listed(uintptr_t phys);
long race_listed_at(uintptr_t va);

'''+s[i:])
s=open(t+'proc/process.c').read()+'''
volatile unsigned int race_off;
static volatile int race_at, race_pid, race_nth, race_state, race_go;

static uint64_t race_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void race_spot(int spot)
{
    uint64_t t0;

    if (race_at != spot || !current_proc || (int)current_proc->pid != race_pid || --race_nth > 0) {
        return;
    }
    race_at = 0;
    t0 = race_tsc();
    race_state = 1;
    while (!race_go && race_tsc() - t0 < 1200000000u) {
        __asm__ volatile("pause");
    }
    race_state = race_go ? 2 : 3;
}

extern uint32_t paging_lists_drain(void);
extern void lru_drain(void);

long race_ctl(long cmd, long off, long spot, long nth)
{
    if (cmd == 1) {
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_nth = (int)nth;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd == 4) {
        return (long)paging_lists_drain();
    } else if (cmd == 5) {
        lru_drain();
    } else if (cmd == 6 || cmd == 7) {
        return race_last(cmd == 7);
    } else if (cmd == 8) {
        return race_lists_wrong();
    } else if (cmd == 9) {
        return race_listed_at((uintptr_t)off);
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    long rc;\n','    long rc;\n\n    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));\n    }\n')])
# 1: a frame taken from a processor's list, between the look and the count
within('mm/paging.c','\nstatic uintptr_t list_take(void)\n',[
('        spin_lock(&l->lock);\n','        int locked = !(race_off & 1u);\n\n        if (locked) {\n            spin_lock(&l->lock);\n        }\n'),
('            frame = l->frame[--l->count];\n','            uint32_t n = l->count - 1u;\n\n            frame = l->frame[n];\n            race_spot(1);\n            l->count = n;\n'),
('        spin_unlock(&l->lock);\n','        if (locked) {\n            spin_unlock(&l->lock);\n        }\n')])
# 2: a frame of a batch, between the look at its state and the step that claims it
within('mm/lru.c','\nstatic void batch_settle(struct lru_batch *b)\n',[
('            l = list_for((s & LRU_ANON) != 0, (s & LRU_ACTIVATE) != 0);\n','''            l = list_for((s & LRU_ANON) != 0, (s & LRU_ACTIVATE) != 0);
            if (race_off & 4u) {
                s = (s & ~LRU_LIST_MASK) | LRU_BATCHED;
                break;
            }
            if ((s & LRU_LIST_MASK) == LRU_BATCHED) {
                race_spot(2);
                if (race_off & 2u) {
                    _state[f] = (uint8_t)((s & ~(LRU_LIST_MASK | LRU_ACTIVATE)) | (uint32_t)(l + 1));
                    break;
                }
            }
''')])
# the drain before a refusal, and the look after one that gave nothing
within('mm/paging.c','\nstatic int lists_gave(int *last)\n',[('    return paging_lists_drain() != 0 || (*last)++ == 0;\n','''    if (race_off & 8u) {
        return 0;
    }
    race_spot(5);
    return paging_lists_drain() != 0 || ((*last)++ == 0 && !(race_off & 16u));
''')])
within('mm/pressure.c','\nstatic int may_take(int user_page',[('    (void)paging_lists_drain();\n','    if (race_off & 8u) {\n        return 0;\n    }\n    (void)paging_lists_drain();\n')])
# 6: a page whose last mapping went, before the hold of the lists' lock
within('mm/lru.c','\nvoid lru_del_run(const uintptr_t *phys, uint32_t n)\n',[
('    flags = spin_lock_irqsave(&lru_lock);\n','    race_spot(6);\n    flags = spin_lock_irqsave(&lru_lock);\n'),
('|| rmap_mapped(phys[i])','|| (!(race_off & 32u) && rmap_mapped(phys[i]))')])
s=open(t+'mm/lru.c').read()+'''
/* The frames the lists have wrong: one that no program maps and no file holds,
 * one whose state names another list, one whose neighbours do not name it, and
 * the difference between a list and its count. */
long race_lists_wrong(void)
{
    uint32_t flags = spin_lock_irqsave(&lru_lock), f, prev;
    long wrong = 0;
    size_t n;
    int l;

    for (l = 0; l < LRU_LISTS; l++) {
        prev = 0;
        n = 0;
        for (f = _lists[l].head; f && n <= _lists[l].count + 64u; f = _links[f].next) {
            uint32_t s = state_of(f);

            wrong += list_of(s) != l || _links[f].prev != prev ||
                     (!(s & LRU_HELD) && !rmap_mapped((uintptr_t)f * PAGE_SIZE));
            prev = f;
            n++;
        }
        wrong += n > _lists[l].count ? (long)(n - _lists[l].count) : (long)(_lists[l].count - n);
    }
    spin_unlock_irqrestore(&lru_lock, flags);
    return wrong;
}

/* Whether the frame at `phys` is on a list or in a batch; -1 for none. */
long race_listed(uintptr_t phys)
{
    uint32_t f = frame_of(phys);

    return f ? (state_of(f) & LRU_LIST_MASK) != 0 : -1;
}
'''
open(t+'mm/lru.c','w').write(s)
s=open(t+'mm/paging.c').read()+'''
/* `race_listed` for the page the caller has at `va`. */
long race_listed_at(uintptr_t va)
{
    return race_listed(paging_user_phys(current_proc->page_dir, va));
}

/* Take frames until one is refused, or, `beside` another's drain, empty the
 * pool and this processor's list alone and then ask for one; give them all back.
 * Returns the frames above the window that lay free as the last was refused, on
 * any list or in the pool, over the reserve, or 0 when it was given. */
long race_last(int beside)
{
    uint32_t pages = (uint32_t)(_frames_number * sizeof(uint32_t) / PAGE_SIZE) + 1u, flags;
    uint32_t *t = kalloc_pages(pages, NULL);
    size_t n = 0;
    uintptr_t f;
    long left = 0;

    if (!t) {
        return -1;
    }
    if (beside) {
        while ((f = list_take()) < _frames_number) {
            _frames[f] = 1;
            t[n++] = (uint32_t)f;
        }
        for (;;) {
            flags = spin_lock_irqsave(&frame_lock);
            f = find_free_frame();
            if (f < _frames_number) {
                frame_take(f);
            }
            spin_unlock_irqrestore(&frame_lock, flags);
            if (f >= _frames_number) {
                break;
            }
            t[n++] = (uint32_t)f;
        }
        f = frame_any(0);
        if (f < _frames_number) {
            t[n++] = (uint32_t)f;
        } else {
            left = (long)frame_free_total() - (long)_free_window_frames;
        }
    } else {
        while ((f = alloc_frame()) != 0) {
            t[n++] = (uint32_t)(f / PAGE_SIZE);
        }
        left = (long)frame_free_total() - (long)frame_free_count();
    }
    while (n > 0) {
        free_frame((uintptr_t)t[--n] * PAGE_SIZE);
    }
    kfree_pages(t, pages);
    return left;
}
'''
open(t+'mm/paging.c','w').write(s)

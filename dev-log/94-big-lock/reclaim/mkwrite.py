# mkwrite.py TREE: a pause in the installed version's shared_mkwrite, where a
# store marks a page of a mapped file, between the read of the page's entry and
# the hold of its frame, or before both where one hold of the page-table lock
# has them. It ends once the page has gone, after 30 ms at most. A frame that is
# free by then gives no reference, though the code drops one after the mark: a
# second pause there ends once another page has the frame, after 30 ms at most.
# TREE is a throwaway copy of later/eighteenth-heap: 7b77a0d6d2 is without the
# repair and 99a4a2c3a5 with it. Row 3 of frames.c runs into it. Test only.
import sys
p = sys.argv[1] + '/rach2/sys/mm/paging.c'
s = open(p).read()
head = '''/**
 * Validate and mark the present page at `addr` of writable shared region
'''
pause = '''/* THROWAWAY: on one visit in three, by chance, wait until the entry of `addr`
 * leaves `phys`. */
int64_t rtc_monotonic_ns(void);
static void race_gone(struct mm *mm, uintptr_t addr, uintptr_t phys)
{
    static uint32_t chance, met;
    int64_t end = rtc_monotonic_ns() + 30000000;

    chance = chance * 1103515245u + 12345u;
    if (phys == 0 || mm->notify || (chance >> 16) % 3u != 0 || frame_pinned(phys)) {
        return;
    }
    while (rtc_monotonic_ns() < end) {
        pte_t *at = user_pte(mm->dir, addr), e = at ? *(volatile pte_t *)at : 0;

        if (!PTE_MAPPED(e) || PTE_ADDR(e) != phys) {
            met++;
            if ((met & (met - 1u)) == 0) {
                klog(KLOG_ERR, "race", "mkwrite: page gone in the window: %u times", (unsigned)met);
            }
            return;
        }
        arch_relax();
    }
}

/* THROWAWAY: the hold of the frame `phys`, as frame_ref: one not taken is
 * counted, and the frame's next owner waited for. */
static void race_hold(uintptr_t phys)
{
    static uint32_t none, owned;
    int64_t end = rtc_monotonic_ns() + 30000000;

    if (frame_get(phys)) {
        return;
    }
    none++;
    while (refs_word(phys / PAGE_SIZE) >= FRAME_REF_MAX && rtc_monotonic_ns() < end) {
        arch_relax();
    }
    if (refs_word(phys / PAGE_SIZE) < FRAME_REF_MAX) {
        owned++;
    }
    if ((none & (none - 1u)) == 0) {
        klog(KLOG_ERR, "race", "mkwrite: no reference: %u times, another's frame by then: %u",
             (unsigned)none, (unsigned)owned);
    }
}

'''
old = '''    before = *e;
    frame_ref(PTE_ADDR(before));
'''
new = '''    lock = mm_ptl_lock(mm);
    e = user_pte(mm->dir, page);
    before = e ? *(volatile pte_t *)e : 0;
    got = (before'''
assert s.count(head) == 1 and s.count(old) + s.count(new) == 1
without = old in s
hold = pause.index('/* THROWAWAY: the hold')
s = s.replace(head, (pause if without else pause[:hold]) + head)
s = s.replace(old, '''    before = *e;
    race_gone(mm, page, PTE_ADDR(before));
    race_hold(PTE_ADDR(before));
''')
s = s.replace(new, '''    e = user_pte(mm->dir, page);
    race_gone(mm, page, e ? PTE_ADDR(*(volatile pte_t *)e) : 0);
''' + new)
open(p, 'w').write(s)
print('mkwrite: pause added: ' + ('without' if without else 'with') + ' the repair')

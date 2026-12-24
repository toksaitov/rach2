# frames.py TREE: pauses in the windows between the read of a page's entry and
# the hold of its frame, and the old code of row N back with race.old=N on the
# kernel's command line: 1 a pin, 2 a copy by paging_access, 3 a store to a
# mapped file's page, 5 a page in swap taken for none; 4 is the new code with a
# reference in place of a store's pin. A pause ends once the page has gone. TREE
# is a throwaway copy at 36965b4e9b. Test only.
import sys
top=sys.argv[1]
p=top+'/rach2/sys/mm/paging.c'
s=open(p).read()
def sub(old,new,n=1):
    global s
    assert s.count(old)==n,(s.count(old),old[:90])
    s=s.replace(old,new)
sub('''/** The kernel directory's entry for the kernel address `addr`, or NULL. */
''','''/* THROWAWAY: race.old=N restores the old code of row N; row 4 is the new code
 * with a reference in place of a store's pin. */
int64_t rtc_monotonic_ns(void);
int race_row(int n);
static uint32_t race_met[8], race_tick[8];
int race_row(int n)
{
    static int row = -1;
    if (row < 0) {
        row = kcmdline_has("race.old=1") ? 1 : kcmdline_has("race.old=2") ? 2 : kcmdline_has("race.old=3") ? 3
            : kcmdline_has("race.old=4") ? 4 : kcmdline_has("race.old=5") ? 5 : 0;
    }
    return row == n;
}
/** On one visit in three, by chance, wait until the entry leaves `phys`, 100 ms at most. */
static void race_gone(struct mm *mm, uintptr_t addr, uintptr_t phys, int spot)
{
    int64_t end = rtc_monotonic_ns() + (spot == 2 || spot == 3 ? 120000000 : 30000000);
    race_tick[spot] = race_tick[spot] * 1103515245u + 12345u;
    if (mm->notify || (race_tick[spot] >> 16) % 3u != 0 || frame_pinned(phys)) {
        return;
    }
    phys &= ~(uintptr_t)(PAGE_SIZE - 1);
    while (rtc_monotonic_ns() < end) {
        pte_t e = user_entry(mm->dir, addr);
        if (!PTE_MAPPED(e) || PTE_ADDR(e) != phys) {
            uint32_t n = ++race_met[spot];
            if ((n & (n - 1u)) == 0) {
                klog(KLOG_ERR, "race", "spot %d: page gone in the window: %u times", spot, (unsigned)n);
            }
            return;
        }
        arch_relax();
    }
}

/** The kernel directory's entry for the kernel address `addr`, or NULL. */
''')
# 1: pin
sub('''    lock = mm_ptl_lock(mm);
    e = user_entry(mm->dir, page);
    phys = PTE_ADDR(e);
    if (!PTE_MAPPED(e) || ((flags & PIN_WRITE)''','''    if (!io && race_row(1)) {
        *frame = PTE_ADDR(user_entry(mm->dir, page));
        race_gone(mm, page, *frame, 1);
        return frame_pin(*frame) != 0 ? -ENOMEM : 0;
    }
    if (!io) {
        race_gone(mm, page, PTE_ADDR(user_entry(mm->dir, page)), 1);
    }
    lock = mm_ptl_lock(mm);
    e = user_entry(mm->dir, page);
    phys = PTE_ADDR(e);
    if (!PTE_MAPPED(e) || ((flags & PIN_WRITE)''')
# 2: access; 4: a reference for a store
sub('''    uintptr_t phys;
    uint8_t *map;
    int rc = access_hold(mm, vma, addr, write, &phys);

    if (rc != 0) {
        return rc;
    }
    map = kmap_temp(phys);
''','''    uintptr_t phys;
    uint8_t *map;
    int rc = 0, held = write;

    if (race_row(2)) {
        phys = paging_user_phys(mm->dir, addr) & ~(uintptr_t)(PAGE_SIZE - 1);
        race_gone(mm, addr, phys, 2);
    } else {
        race_gone(mm, addr, PTE_ADDR(user_entry(mm->dir, addr)), 2);
        rc = access_hold(mm, vma, addr, write, &phys);
        if (rc == 0 && write && race_row(4)) {
            frame_ref(phys);
            frame_unpin(phys);
            held = 0;
        }
        if (rc == 0) {
            race_gone(mm, addr, phys, 3);
        }
    }
    if (rc != 0) {
        return rc;
    }
    map = kmap_temp(phys);
''')
sub('''    access_drop(phys, write);
    return rc;
''','''    if (!race_row(2)) {
        access_drop(phys, held);
    }
    return rc;
''')
sub('''        if (PROT_NO_ACCESS(vma->prot) && !write && !vma->file &&
            !paging_user_backed(mm->dir, addr)) {''','''        if (PROT_NO_ACCESS(vma->prot) && !write && !vma->file &&
            (race_row(5) || !paging_user_backed(mm->dir, addr))) {''')
# 3: a store's mark of a shared file page
sub('''    lock = mm_ptl_lock(mm);
    before = user_entry(mm->dir, page);
    got = (before & PTE_P) ? frame_get(PTE_ADDR(before)) : -1;
    mm_ptl_unlock(mm, lock);
    if (got <= 0) {
        return got; /* -1: a cut or reclaim took it: fault it in again */
    }
''','''    if (race_row(3)) {
        before = user_entry(mm->dir, page);
        if (!(before & PTE_P)) {
            return -1;
        }
        race_gone(mm, page, PTE_ADDR(before), 4);
        if (!frame_get(PTE_ADDR(before))) {
            klog(KLOG_ERR, "race", "mkwrite: no reference on frame 0x%lx, which is dropped after",
                 (unsigned long)PTE_ADDR(before));
        }
    } else {
        race_gone(mm, page, PTE_ADDR(user_entry(mm->dir, page)), 4);
        lock = mm_ptl_lock(mm);
        before = user_entry(mm->dir, page);
        got = (before & PTE_P) ? frame_get(PTE_ADDR(before)) : -1;
        mm_ptl_unlock(mm, lock);
        if (got <= 0) {
            return got;
        }
    }
''')
open(p,'w').write(s)
p=top+'/rach2/sys/proc/coredump.c'
s=open(p).read()
sub('''    had = paging_user_backed(mm->dir, addr);
''','''    had = race_row(5) ? paging_user_phys(mm->dir, addr) != 0 : paging_user_backed(mm->dir, addr);
''')
sub('''/** Whether `mm` has a page at `addr`, in memory''','''int race_row(int n);
/** Whether `mm` has a page at `addr`, in memory''')
open(p,'w').write(s)

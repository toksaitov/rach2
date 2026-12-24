# look.py TREE: a kernel that reports what no kernel looks for: a reference
# dropped of a frame that is free, a frame freed while an entry maps it or a page
# list has it, and one given out while an entry maps it, the first twenty as
# `look: WHAT: frame N, word W`; and at each choice of a victim what the pool and
# the processors' lists have free. As the lists are set up it makes one fault of
# each of the first two kinds, `look: control`, so that a run with no more lines
# is one whose looks work. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/mm/'
def sub(f,pairs):
    s=open(t+f).read()
    for a,b in pairs:
        assert s.count(a)==1,(f,s.count(a),a[:80])
        s=s.replace(a,b)
    open(t+f,'w').write(s)
s=open(t+'lru.h').read(); i=s.rindex('#endif')
open(t+'lru.h','w').write(s[:i]+'int lru_look(uintptr_t phys);\n\n'+s[i:])
s=open(t+'lru.c').read()
open(t+'lru.c','w').write(s+'''
int lru_look(uintptr_t phys)
{
    uint32_t f = frame_of(phys);

    return f && (state_of(f) & LRU_LIST_MASK) != 0;
}
''')
sub('paging.c',[
('/** The word of `frame`, read once: an atomic step on it goes on from here. */\n',
'''static void look(const char *what, uintptr_t frame)
{
    static volatile unsigned int seen;
    unsigned int n;

    do {
        n = seen;
    } while (arch_atomic_cmpxchg(&seen, n, n + 1u) != n);
    if (n < 20u) {
        klog(KLOG_ERR, "look", "%s: frame %lu, word %x", what, (unsigned long)frame,
             (unsigned)_frames[frame]);
    }
}

/** The word of `frame`, read once: an atomic step on it goes on from here. */
'''),
('            return was == FRAME_LISTED ? 0 : was;\n',
'''            if (was != FRAME_ABSENT) {
                look("dropped while free", frame);
            }
            return was == FRAME_LISTED ? 0 : was;
'''),
('        lru_freed(frame[i] * PAGE_SIZE);\n',
'''        if (rmap_mapped(frame[i] * PAGE_SIZE) || lru_look(frame[i] * PAGE_SIZE)) {
            look("freed while mapped or listed", frame[i]);
        }
        lru_freed(frame[i] * PAGE_SIZE);
'''),
('    if (frame < _frames_number) {\n        (void)anon_mark(frame, anon);\n        _frames[frame] = 1;\n',
'''    if (frame < _frames_number) {
        if (rmap_mapped(frame * PAGE_SIZE)) {
            look("given while mapped", frame);
        }
        (void)anon_mark(frame, anon);
        _frames[frame] = 1;
'''),
('''    klog(KLOG_INFO, "memory", "frame lists: %u frames for each processor, %u at a time", _list_high,
         _list_batch);
''',
'''    klog(KLOG_INFO, "memory", "frame lists: %u frames for each processor, %u at a time", _list_high,
         _list_batch);
    {
        uintptr_t phys = alloc_frame();

        klog(KLOG_ERR, "look", "control: two lines follow");
        rmap_add((page_dir_t *)&_list_high, 0x1000, phys, RMAP_ANON);
        free_frame(phys);
        rmap_remove((page_dir_t *)&_list_high, 0x1000, phys);
        free_frame(phys);
    }
'''),
])
sub('pressure.c',[
('    if (!oom_choose(reason, member, arg, &c)) {\n        if (reason != OOM_STALL',
'''    klog(KLOG_ERR, "look", "victim: reason %d, pool %ld, lists %ld, min %ld", reason,
         (long)frame_free_count(), (long)(frame_free_total() - frame_free_count()), (long)wmark_min);
    if (!oom_choose(reason, member, arg, &c)) {
        if (reason != OOM_STALL'''),
])
